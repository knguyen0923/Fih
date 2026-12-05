#pragma once

// ============================================================================
// wifi_portal.h — the "Fih-Setup" WiFi setup hotspot (captive portal)
// ============================================================================
//
// Lets you set (or change) which WiFi network Fih uses from your phone,
// without editing config.h and reflashing:
//
//   1. Hold the talk button while powering Fih on, until the LED starts
//      double-blinking (the hold check only begins once setup() reaches it,
//      a second or so after power-up, and then needs ~0.5s of hold) -- or
//      just power it on, if no WiFi is configured anywhere yet (it opens on
//      its own then). The LED double-blinks while setup is open.
//   2. On your phone, join the WiFi network "Fih-Setup" using the password
//      set as WIFI_SETUP_AP_PASSWORD in config.h.
//   3. A sign-in page should pop up on its own (the same "captive portal"
//      mechanism hotel WiFi uses). If it doesn't, open http://192.168.4.1
//   4. Enter your home network's name and password, tap Save. Fih saves
//      them to flash and restarts as a normal Bluetooth speaker; the next
//      voice question uses the new network.
//
// If nobody loads the page for 5 minutes, Fih gives up and restarts as a
// normal Bluetooth speaker (with a one-boot flag so it doesn't just reopen
// the hotspot again -- otherwise a board with no WiFi configured would
// never be usable as a speaker at all).
//
// Runs only from setup(), before Bluetooth starts and before the recording
// buffer is allocated, and always ends in a restart -- so the hotspot's WiFi
// use can never overlap with Bluetooth on the shared radio, and can't leave
// the heap fragmented for the recording buffer allocated afterward.

// Decides whether to open the setup hotspot this boot (rules in
// shouldOpenWifiPortal(), wifi_creds_core.h).
//   buttonHeld -- the talk button was held at boot (main.cpp checks this;
//                 it owns the button)
//   haveCreds  -- wifiCredsLoad() found a network to join
// Also consumes the one-boot "skip" flag left by a previous timed-out
// hotspot, so call it exactly once per boot, from setup().
bool wifiPortalShouldRun(bool buttonHeld, bool haveCreds);

// Runs the setup hotspot. Never returns -- always ends in ESP.restart(),
// either after credentials are saved or after the idle timeout.
[[noreturn]] void wifiPortalRun();
