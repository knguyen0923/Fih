// ============================================================================
// wifi_creds_core.cpp — see wifi_creds_core.h for the full contract
// ============================================================================

#include "wifi_creds_core.h"
#include <ctype.h>
#include <string.h>

// NULL-safe "is this string empty?" -- every input here may be NULL.
static bool isEmpty(const char* s) {
    return s == NULL || s[0] == '\0';
}

WifiCredsSource chooseWifiCreds(const char* savedSsid, const char* savedPass,
                                const char* configSsid, const char* configPass,
                                const char** ssidOut, const char** passOut) {
    if (!isEmpty(savedSsid)) {
        *ssidOut = savedSsid;
        *passOut = isEmpty(savedPass) ? "" : savedPass; // "" = open network
        return WIFI_CREDS_SAVED;
    }
    if (!isEmpty(configSsid)) {
        *ssidOut = configSsid;
        *passOut = isEmpty(configPass) ? "" : configPass;
        return WIFI_CREDS_CONFIG;
    }
    *ssidOut = "";
    *passOut = "";
    return WIFI_CREDS_NONE;
}

WifiFormError validateWifiForm(const char* ssid, const char* pass) {
    if (isEmpty(ssid)) return WIFI_FORM_SSID_EMPTY;
    // strlen counts bytes, which is what the 32 limit is measured in -- an
    // SSID with multi-byte UTF-8 characters (emoji etc.) hits it sooner than
    // its visible character count suggests, matching how routers count it.
    if (strlen(ssid) > 32) return WIFI_FORM_SSID_TOO_LONG;

    if (isEmpty(pass)) return WIFI_FORM_OK; // open network
    size_t passLen = strlen(pass);
    if (passLen < 8) return WIFI_FORM_PASS_TOO_SHORT;
    if (passLen > 64) return WIFI_FORM_PASS_TOO_LONG;
    if (passLen == 64) {
        // 64 characters isn't a passphrase, it's a raw 256-bit key written as
        // hex -- the WiFi stack interprets it that way, so it must be hex.
        for (size_t i = 0; i < passLen; i++) {
            if (!isxdigit((unsigned char)pass[i])) return WIFI_FORM_PASS_BAD_HEX_KEY;
        }
    }
    return WIFI_FORM_OK;
}

const char* wifiFormErrorMessage(WifiFormError err) {
    switch (err) {
        case WIFI_FORM_OK:               return "OK";
        case WIFI_FORM_SSID_EMPTY:       return "Enter a network name.";
        case WIFI_FORM_SSID_TOO_LONG:    return "Network name is too long (32 bytes max).";
        case WIFI_FORM_PASS_TOO_SHORT:   return "Password must be at least 8 characters (or empty for an open network).";
        case WIFI_FORM_PASS_TOO_LONG:    return "Password is too long (63 characters max).";
        case WIFI_FORM_PASS_BAD_HEX_KEY: return "A 64-character password must be a hex key (0-9, a-f only).";
    }
    return "Invalid input.";
}

bool shouldOpenWifiPortal(bool buttonHeldAtBoot, bool haveCreds, bool skipThisBoot) {
    if (skipThisBoot) return false;
    return buttonHeldAtBoot || !haveCreds;
}
