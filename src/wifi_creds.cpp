// ============================================================================
// wifi_creds.cpp — see wifi_creds.h
// ============================================================================

#include "wifi_creds.h"
#include <Preferences.h>
#include <WiFi.h>
#include "config.h"

// WIFI_SSID/WIFI_PASSWORD are optional in config.h now (the setup hotspot
// can supply them instead) -- treat a config.h without them as "not set"
// rather than failing to compile.
#ifndef WIFI_SSID
#define WIFI_SSID ""
#endif
#ifndef WIFI_PASSWORD
#define WIFI_PASSWORD ""
#endif

// NVS namespace + key names. Namespaces and keys are each limited to 15
// characters by NVS itself.
static const char* NVS_NAMESPACE = "fih_wifi";
static const char* KEY_SSID = "ssid";
static const char* KEY_PASS = "pass";

// The credentials wifiCredsLoad() picked, kept for the rest of this boot.
// Both "" if nothing was found.
static String activeSsid;
static String activePass;

WifiCredsSource wifiCredsLoad() {
    String savedSsid, savedPass;
    Preferences prefs;
    // Read-only open fails (returns false) if the namespace has never been
    // written -- i.e. nothing has ever been saved. That's the normal
    // first-boot case, not an error: savedSsid just stays empty.
    if (prefs.begin(NVS_NAMESPACE, /*readOnly=*/true)) {
        savedSsid = prefs.getString(KEY_SSID, "");
        savedPass = prefs.getString(KEY_PASS, "");
        prefs.end();
    }

    const char* ssid;
    const char* pass;
    WifiCredsSource src = chooseWifiCreds(savedSsid.c_str(), savedPass.c_str(),
                                          WIFI_SSID, WIFI_PASSWORD, &ssid, &pass);
    // Copy before savedSsid/savedPass go out of scope -- ssid/pass may point
    // into them.
    activeSsid = ssid;
    activePass = pass;

    const char* from = (src == WIFI_CREDS_SAVED)  ? "saved by setup hotspot"
                     : (src == WIFI_CREDS_CONFIG) ? "config.h"
                                                  : "none";
    // SSID only -- the password is never logged, even over Serial.
    Serial.printf("WiFi credentials: %s (SSID \"%s\")\n", from, activeSsid.c_str());
    return src;
}

bool wifiCredsConfigured() {
    return !activeSsid.isEmpty();
}

void wifiCredsBeginStation() {
    WiFi.mode(WIFI_STA);
    // An empty password connects as an open network (the core only sets a
    // WPA2 security threshold when a password is given).
    WiFi.begin(activeSsid.c_str(), activePass.c_str());
}

bool wifiCredsSave(const String& ssid, const String& pass) {
    Preferences prefs;
    if (!prefs.begin(NVS_NAMESPACE, /*readOnly=*/false)) return false;
    // putString() returns the number of bytes written (0 on failure), so
    // "wrote every byte" is the success check -- which also covers an empty
    // password (open network): 0 bytes written == 0 bytes expected.
    bool ok = prefs.putString(KEY_SSID, ssid) == ssid.length() &&
              prefs.putString(KEY_PASS, pass) == pass.length();
    // The two keys are committed separately, so a failure part-way through
    // could leave the new SSID paired with the old password (or vice versa).
    // Wipe both instead, so the next boot falls back to config.h (or
    // "nothing configured") rather than silently using a mismatched pair.
    if (!ok) prefs.clear();
    prefs.end();
    return ok;
}
