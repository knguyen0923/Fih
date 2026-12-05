#pragma once
#include <Arduino.h>
#include "wifi_creds_core.h"

// ============================================================================
// wifi_creds.h — which WiFi network to join: saved-in-flash storage + lookup
// ============================================================================
//
// The one owner of "which WiFi network does this device use". Everything
// else (main.cpp's voice-interaction flow, the on-device tests) goes through
// the functions below rather than touching the credentials directly, so the
// priority rules (see wifi_creds_core.h) live in exactly one place.
//
// Saved credentials are stored with the Arduino core's Preferences library
// -- a thin wrapper over ESP-IDF's NVS (non-volatile storage), a small
// key-value store in its own flash partition that survives power cycles
// *and* reflashing the firmware (uploading new code doesn't touch it; only a
// full flash erase does). The setup hotspot (wifi_portal.h) is what saves
// them.
//
// Note the password is stored in plain text in flash -- same as it already
// was compiled into the firmware via config.h. Anyone with physical access
// and a USB cable can read either. Fine for a personal device.

// Works out which credentials to use (saved-in-flash first, then config.h's
// WIFI_SSID/WIFI_PASSWORD -- see wifi_creds_core.h for the full rules),
// remembers them for wifiCredsConfigured()/wifiCredsBeginStation(), logs
// where they came from (SSID only -- never the password), and returns that
// source. Call once at boot, before using the other two functions.
WifiCredsSource wifiCredsLoad();

// True if wifiCredsLoad() found a network to join.
bool wifiCredsConfigured();

// Switches WiFi to station (client) mode and starts joining the network
// wifiCredsLoad() found. Non-blocking -- poll WiFi.status() for the result.
void wifiCredsBeginStation();

// Saves credentials to flash, replacing any previously saved ones. Returns
// false if the flash write failed (in which case nothing is left saved, see
// the .cpp). Doesn't validate -- callers should run validateWifiForm() first.
// Takes effect from the next boot's wifiCredsLoad().
bool wifiCredsSave(const String& ssid, const String& pass);
