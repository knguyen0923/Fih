#pragma once
#include <stddef.h>

// ============================================================================
// wifi_creds_core — WiFi credential selection + validation, no hardware deps
// ============================================================================
//
// Zero Arduino/ESP-IDF dependency, so it's unit-testable on a desktop (see
// test/test_native/), same as base64_core/wav/volume_core. The hardware-side
// pieces that use it are wifi_creds.cpp (loading/saving to flash) and
// wifi_portal.cpp (the "Fih-Setup" hotspot and its web form).
//
// Where WiFi credentials can come from, in priority order:
//   1. Saved in flash by the setup hotspot -- wins, so re-running setup
//      (e.g. after changing routers) always takes effect without reflashing.
//   2. WIFI_SSID / WIFI_PASSWORD in config.h -- a compiled-in fallback, used
//      only if nothing has been saved yet and WIFI_SSID isn't empty (empty
//      is config.h.example's default, meaning "use the setup hotspot").
//   3. Neither -- the setup hotspot opens automatically at boot.

enum WifiCredsSource {
    WIFI_CREDS_NONE,   // nothing usable anywhere -- *ssidOut/*passOut set to ""
    WIFI_CREDS_SAVED,  // from flash (set by the setup hotspot)
    WIFI_CREDS_CONFIG  // from config.h's WIFI_SSID / WIFI_PASSWORD
};

// Picks which credentials to connect with (see the priority list above).
// Any input pointer may be NULL, treated the same as "". On return,
// *ssidOut/*passOut point at whichever pair of inputs won (never NULL --
// "" when the result is WIFI_CREDS_NONE). A saved password of NULL/"" is
// valid (open network) as long as the saved SSID is non-empty.
WifiCredsSource chooseWifiCreds(const char* savedSsid, const char* savedPass,
                                const char* configSsid, const char* configPass,
                                const char** ssidOut, const char** passOut);

enum WifiFormError {
    WIFI_FORM_OK,
    WIFI_FORM_SSID_EMPTY,
    WIFI_FORM_SSID_TOO_LONG,     // > 32 bytes -- the 802.11 SSID limit
    WIFI_FORM_PASS_TOO_SHORT,    // 1-7 chars -- WPA2 passphrases are 8-63
    WIFI_FORM_PASS_TOO_LONG,     // > 64 chars
    WIFI_FORM_PASS_BAD_HEX_KEY   // exactly 64 chars but not all hex digits
};

// Validates what the user typed into the setup hotspot's form, before it's
// saved. Rejecting bad input here (and showing why) beats saving it,
// rebooting, and having the next voice interaction silently fail to connect.
// Password rules follow WPA2: empty (open network), an 8-63 character
// passphrase, or a raw 64-hex-digit key.
WifiFormError validateWifiForm(const char* ssid, const char* pass);

// Short human-readable explanation of a WifiFormError, shown on the form
// page. Never NULL.
const char* wifiFormErrorMessage(WifiFormError err);

// Whether setup() should open the setup hotspot this boot.
//   buttonHeldAtBoot -- the talk button was held down while powering on
//   haveCreds        -- chooseWifiCreds() found something (not NONE)
//   skipThisBoot     -- the previous boot was a setup hotspot that timed out
//                       unused; this boot must come up as a normal Bluetooth
//                       speaker instead of reopening the hotspot forever
// skipThisBoot wins over everything (otherwise a board with no WiFi
// configured would never be usable as a speaker at all); otherwise either of
// the other two triggers opens it.
bool shouldOpenWifiPortal(bool buttonHeldAtBoot, bool haveCreds, bool skipThisBoot);
