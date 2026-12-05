// ============================================================================
// wifi_portal.cpp — the "Fih-Setup" WiFi setup hotspot (see wifi_portal.h)
// ============================================================================
//
// How a "captive portal" works, in three pieces:
//   1. Access point: the ESP32 becomes its own little WiFi network
//      (WiFi.softAP) that your phone joins, with the ESP32 at 192.168.4.1.
//   2. DNS hijack: a tiny DNS server answers *every* hostname lookup with
//      192.168.4.1. When your phone joins any new network it immediately
//      tries to fetch a known "am I online?" URL (Apple:
//      captive.apple.com/hotspot-detect.html, Android:
//      connectivitycheck.gstatic.com/generate_204, Windows:
//      www.msftconnecttest.com/connecttest.txt). Thanks to the DNS hijack,
//      that request lands on us instead.
//   3. Web server: we answer those check URLs with a redirect to our own
//      setup page instead of the response the phone expects. The phone
//      concludes "this network needs a sign-in" and pops the page up on its
//      own -- no typing an IP address needed.
//
// Everything here is blocking and single-purpose: it runs from setup(),
// owns the whole device until it's done, and always ends in ESP.restart().

#include "wifi_portal.h"
#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <esp_attr.h>
#include "config.h"
#include "pins.h"
#include "wifi_creds.h"
#include "wifi_creds_core.h"

// The setup hotspot's own WiFi password, from config.h -- defaulted here like
// every other optional config.h setting, so an older config.h that predates
// it still builds. Its length is checked at compile time rather than at
// runtime: WiFi.softAP() silently refuses to start a WPA2 network with a
// password shorter than 8 characters, which would show up only as "the
// Fih-Setup network never appears" on real hardware -- a confusing symptom
// for a typo in a config file.
#ifndef WIFI_SETUP_AP_PASSWORD
#define WIFI_SETUP_AP_PASSWORD "fihsetup"
#endif
static_assert(sizeof(WIFI_SETUP_AP_PASSWORD) - 1 >= 8,
              "WIFI_SETUP_AP_PASSWORD in config.h must be at least 8 characters (WPA2 minimum)");
static_assert(sizeof(WIFI_SETUP_AP_PASSWORD) - 1 <= 63,
              "WIFI_SETUP_AP_PASSWORD in config.h must be at most 63 characters (WPA2 maximum)");

static const char* AP_SSID = "Fih-Setup";

// Give up and restart as a normal speaker after this long without anyone
// loading the setup page. Measured from the last *page load* (the form or a
// save attempt), not from when the hotspot started -- so someone slowly
// typing a long password on their phone never gets cut off mid-entry.
// Phones' background "am I online?" probes deliberately don't count (see
// handleNotFound()), or a phone left joined to Fih-Setup would keep the
// device stuck in setup mode forever.
static const unsigned long PORTAL_IDLE_TIMEOUT_MS = 5UL * 60UL * 1000UL;

// How long to keep serving after a successful save before restarting --
// long enough for the "Saved" page to actually reach the phone. Measured
// from lastPageLoad, which handleSave() sets. Restarting
// immediately inside the handler would cut the TCP connection before the
// response is sent, leaving the phone showing an error even though the save
// worked.
static const unsigned long RESTART_DELAY_MS = 1500;

// --- One-boot "skip the hotspot" flag ---
// RTC_NOINIT_ATTR puts this variable in a small block of RTC memory that the
// chip deliberately does NOT clear on a software restart (ESP.restart()),
// unlike normal RAM. That's how a value can survive from one boot to the
// next without writing to flash.
//
// On a real power-on, RTC memory holds random garbage instead -- so a plain
// bool would sometimes read as "true" by accident. Comparing against a
// specific 32-bit magic number makes an accidental match vanishingly
// unlikely (~1 in 4 billion).
static const uint32_t SKIP_PORTAL_MAGIC = 0xF15E7A9Bu;
RTC_NOINIT_ATTR static uint32_t skipPortalFlag;

// The web server, created by wifiPortalRun() only when the hotspot actually
// runs -- as globals, it and the DNS server would cost ~680 bytes of RAM on
// every normal boot for something used only on the rare setup boot. This
// pointer is how the request handlers below reach it.
static WebServer* server = nullptr;
static unsigned long lastPageLoad = 0;   // millis() of the last real page load
static bool restartPending = false;      // set once credentials are saved

// ----------------------------------------------------------------------------
// Boot-time decision
// ----------------------------------------------------------------------------

bool wifiPortalShouldRun(bool buttonHeld, bool haveCreds) {
    bool skip = (skipPortalFlag == SKIP_PORTAL_MAGIC);
    skipPortalFlag = 0; // consume it: only ever skips the one boot right after a timeout

    bool run = shouldOpenWifiPortal(buttonHeld, haveCreds, skip);
    if (skip) {
        Serial.println("WiFi setup: previous setup hotspot timed out -- starting as a normal speaker this boot");
    } else if (run) {
        Serial.println(buttonHeld ? "WiFi setup: button held at boot -- opening setup hotspot"
                            : "WiFi setup: no WiFi configured -- opening setup hotspot");
    }
    return run;
}

// ----------------------------------------------------------------------------
// Web pages
// ----------------------------------------------------------------------------

// Escapes text for safe inclusion inside HTML (element content or a quoted
// attribute value). Only used to re-fill the network name after a
// validation error -- it's user-typed text, so a name containing `"` or `<`
// must not break the page's markup.
static String htmlEscape(const String& in) {
    String out;
    out.reserve(in.length() + 8);
    for (size_t i = 0; i < in.length(); i++) {
        char c = in[i];
        switch (c) {
            case '&':  out += "&amp;"; break;
            case '<':  out += "&lt;"; break;
            case '>':  out += "&gt;"; break;
            case '"':  out += "&quot;"; break;
            case '\'': out += "&#39;"; break;
            default:   out += c; break;
        }
    }
    return out;
}

// Shared <head> + styling for both pages. Kept small and self-contained (no
// external fonts/scripts) -- the phone has no internet while it's joined to
// Fih-Setup, so anything loaded from elsewhere would just fail.
static const char PAGE_HEAD[] = R"html(<!DOCTYPE html>
<html><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Fih WiFi setup</title>
<style>
body{font-family:system-ui,-apple-system,sans-serif;max-width:420px;margin:24px auto;padding:0 16px;background:#fff;color:#111}
h1{font-size:1.4em}
label{display:block;margin-top:16px;font-weight:600}
input[type=text],input[type=password]{width:100%;box-sizing:border-box;padding:10px;font-size:16px;margin-top:6px;border:1px solid #888;border-radius:6px;background:#fff;color:#111}
button{margin-top:20px;width:100%;padding:12px;font-size:16px;border:0;border-radius:6px;background:#1565c0;color:#fff}
.note{color:#555;font-size:14px;font-weight:normal}
.err{background:#fde8e8;color:#8a1c1c;padding:10px;border-radius:6px;margin-top:16px}
@media (prefers-color-scheme:dark){body{background:#111;color:#eee}input[type=text],input[type=password]{background:#222;color:#eee}.note{color:#aaa}.err{background:#4a1a1a;color:#fcc}}
</style></head><body>
)html";

// The setup form. %ERR% and %SSID% are filled in by formPage().
// autocapitalize/autocorrect are turned off on the network name because
// phones otherwise "helpfully" capitalize its first letter, and SSIDs are
// case-sensitive -- "myWifi" and "MyWifi" are different networks.
static const char FORM_BODY[] = R"html(<h1>Fih WiFi setup</h1>
<p class="note">Fih only works with 2.4&nbsp;GHz networks. After saving, Fih restarts and uses this network for voice questions.</p>
%ERR%
<form method="POST" action="/save">
<label>Network name
<input type="text" name="ssid" maxlength="32" autocapitalize="none" autocorrect="off" spellcheck="false" value="%SSID%" required></label>
<label>Password
<input type="password" name="pass" id="pw" maxlength="64" autocapitalize="none" autocorrect="off" spellcheck="false"></label>
<label class="note"><input type="checkbox" onclick="document.getElementById('pw').type=this.checked?'text':'password'"> Show password</label>
<p class="note">Leave the password empty for an open network.</p>
<button type="submit">Save and restart</button>
</form></body></html>
)html";

static const char SAVED_BODY[] = R"html(<h1>Saved</h1>
<p>Fih is restarting and will use the new network for voice questions.</p>
<p class="note">You can switch your phone back to your normal WiFi now.</p>
</body></html>
)html";

// Builds the form page, optionally with an error message shown above it and
// the previously-typed network name filled back in (the password is never
// echoed back).
static String formPage(const char* errorMsg, const String& ssid) {
    String body = FORM_BODY;
    // Replace %ERR% before %SSID%: the escaped SSID is user text and could
    // itself contain the characters "%ERR%", which must stay literal.
    body.replace("%ERR%", errorMsg ? String("<p class=\"err\">") + errorMsg + "</p>" : String(""));
    body.replace("%SSID%", htmlEscape(ssid));
    return String(PAGE_HEAD) + body;
}

// ----------------------------------------------------------------------------
// Request handlers
// ----------------------------------------------------------------------------

static void handleRoot() {
    lastPageLoad = millis();
    server->send(200, "text/html", formPage(nullptr, ""));
}

static void handleSave() {
    lastPageLoad = millis();
    String ssid = server->arg("ssid");
    String pass = server->arg("pass");

    WifiFormError err = validateWifiForm(ssid.c_str(), pass.c_str());
    if (err != WIFI_FORM_OK) {
        server->send(400, "text/html", formPage(wifiFormErrorMessage(err), ssid));
        return;
    }
    if (!wifiCredsSave(ssid, pass)) {
        server->send(500, "text/html", formPage("Couldn't save to flash -- please try again.", ssid));
        return;
    }

    // SSID logged (handy for confirming what was typed); password never is.
    Serial.printf("WiFi setup: saved network \"%s\" -- restarting\n", ssid.c_str());
    server->send(200, "text/html", String(PAGE_HEAD) + SAVED_BODY);
    restartPending = true; // lastPageLoad (set above) times the restart -- see RESTART_DELAY_MS
}

// Anything that isn't "/" or "/save" -- in practice, mostly phones' "am I
// online?" probes arriving via the DNS hijack (see the top of this file).
// Redirecting them to our page is what makes the sign-in page pop up on its
// own. Deliberately doesn't refresh lastPageLoad -- see
// PORTAL_IDLE_TIMEOUT_MS.
static void handleNotFound() {
    server->sendHeader("Location", String("http://") + WiFi.softAPIP().toString() + "/", true);
    server->send(302, "text/plain", "");
}

// ----------------------------------------------------------------------------
// Main loop
// ----------------------------------------------------------------------------

// Double-blink (on-off-on, then a long pause) -- distinct from every
// pattern main.cpp's updateLed() uses, so "setup mode" is recognizable at a
// glance.
static void updatePortalLed() {
    unsigned long phase = millis() % 1200;
    bool on = phase < 100 || (phase >= 250 && phase < 350);
    digitalWrite(PIN_LED, on ? HIGH : LOW);
}

[[noreturn]] static void restartWithSkipFlag(bool skipNextBoot) {
    if (skipNextBoot) skipPortalFlag = SKIP_PORTAL_MAGIC;
    digitalWrite(PIN_LED, LOW);
    WiFi.softAPdisconnect(true);
    delay(100);
    ESP.restart();
    while (true) {} // ESP.restart() doesn't return; this just satisfies [[noreturn]]
}

void wifiPortalRun() {
    // Don't let the Arduino WiFi library write the hotspot's own config into
    // its flash storage -- it would otherwise do that on every softAP() call,
    // wearing flash for no benefit (we never reuse it).
    WiFi.persistent(false);
    WiFi.mode(WIFI_AP);
    if (!WiFi.softAP(AP_SSID, WIFI_SETUP_AP_PASSWORD)) {
        Serial.println("WiFi setup: failed to start the setup hotspot -- restarting as a normal speaker");
        restartWithSkipFlag(true);
    }
    delay(100); // let the access point's network interface finish coming up before reading its IP
    IPAddress ip = WiFi.softAPIP();

    // Locals, not globals -- see `server` above. This function never
    // returns, so they live exactly as long as the hotspot does.
    WebServer webServer(80);
    DNSServer dnsServer;
    server = &webServer;

    // Answer every DNS lookup with our own IP (the "*" wildcard) -- see the
    // top of this file. NoError instead of the default "domain not found"
    // reply keeps some phones from giving up on the network before they
    // get as far as the captive-portal check.
    dnsServer.setErrorReplyCode(DNSReplyCode::NoError);
    if (!dnsServer.start(53, "*", ip)) {
        // Not fatal -- the form still works at the IP below -- but the
        // phone's sign-in page won't pop up on its own without the DNS hijack.
        Serial.println("WiFi setup: DNS server failed to start -- the setup page won't pop up by itself; browse to the IP below");
    }

    webServer.on("/", HTTP_GET, handleRoot);
    webServer.on("/save", HTTP_POST, handleSave);
    webServer.onNotFound(handleNotFound);
    webServer.begin();

    Serial.println("------------------------------------------------------------");
    Serial.printf("WiFi setup hotspot is open: join \"%s\" (password in config.h:\n", AP_SSID);
    Serial.println("WIFI_SETUP_AP_PASSWORD), then follow the page that pops up,");
    Serial.printf("or browse to http://%s/\n", ip.toString().c_str());
    Serial.printf("Closes after %lu minutes without a page load.\n", PORTAL_IDLE_TIMEOUT_MS / 60000UL);
    Serial.println("------------------------------------------------------------");

    lastPageLoad = millis();
    while (true) {
        dnsServer.processNextRequest();
        webServer.handleClient();
        updatePortalLed();

        if (restartPending && millis() - lastPageLoad > RESTART_DELAY_MS) {
            // Saved: restart normally (no skip flag). The next boot finds the
            // saved credentials, so the hotspot won't reopen on its own.
            restartWithSkipFlag(false);
        }
        if (millis() - lastPageLoad > PORTAL_IDLE_TIMEOUT_MS) {
            Serial.println("WiFi setup: timed out with nothing saved -- restarting as a normal speaker");
            restartWithSkipFlag(true);
        }
        delay(2); // yield to the WiFi stack's own tasks; also keeps the idle task (watchdog) fed
    }
}
