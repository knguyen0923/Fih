// ============================================================================
// main.cpp — top-level state machine
// ============================================================================
//
// This is the orchestration layer that ties together audio.h (mic/speaker),
// gemini.h (the two API calls), bluetooth.h (Bluetooth speaker mode),
// motor.h (volume-reactive motors), and pins.h (hardware wiring) into the
// device's actual behavior:
//
//   IDLE (Bluetooth speaker: phone streams music, motors react to it)
//     -> (button pressed) -> RECORDING (mute Bluetooth output + stop the
//        motors immediately -- cheap flag flips, see bluetoothMute() --
//        then capture mic audio with zero delay)
//     -> (button released) -> ENTERING VOICE MODE (now, only now, actually
//        stop Bluetooth -- a real multi-second teardown -- and connect WiFi)
//     -> UPLOADING -> PROCESSING -> SYNTHESIZING (the existing Gemini
//        push-to-talk flow, unchanged; motors now also react to the TTS
//        reply's volume)
//     -> tear WiFi back down, resume Bluetooth speaker -> back to IDLE
//
// The reason for that radio dance: the ESP32 has one radio shared between
// WiFi and Bluetooth Classic, and the two don't reliably run at once (see
// enterVoiceMode()/exitVoiceMode() below) -- so Bluetooth is fully stopped
// before every voice interaction and restarted after, rather than the two
// ever being "on" at the same time. Fully stopping Bluetooth costs real
// time (see bluetoothStop() in bluetooth.cpp), which is why it deliberately
// happens *after* recording rather than before/during it -- doing it first
// would delay the start of mic capture by that same amount, silently
// losing the start of whatever the user says.
//
// Because the Gemini side of this makes blocking, sequential HTTPS calls (no
// persistent connection, no background tasks), the UPLOADING/PROCESSING/
// SYNTHESIZING states don't each get their own pass through loop() the way
// IDLE and RECORDING do. Instead, processInteraction() runs them back-to-back
// in one go, only updating `state` (and the LED) as a way to report progress
// -- the actual waiting happens inside the blocking calls to
// understandSpeech() and synthesizeSpeech(). synthesizeSpeech() itself
// streams the TTS reply and plays each decoded chunk as it arrives (see
// playTtsChunk() below) rather than decoding the whole reply first -- this
// board has no PSRAM to hold a whole reply's worth of audio in at once.
//
// WiFi credentials no longer have to be compiled in. At boot, setup() works
// out which network to use (wifiCredsLoad() in wifi_creds.h: credentials
// saved to flash by the setup hotspot win, then config.h's WIFI_SSID/
// WIFI_PASSWORD). Holding the talk button while powering on -- or booting
// with no usable credentials at all -- opens a "Fih-Setup" WiFi hotspot with
// a captive-portal page instead, where a phone can pick a network and type
// its password (see wifi_portal.h). The hotspot always ends in a restart, so
// normal boot below never has to share the radio or the heap with it.

#include <Arduino.h>
#include <WiFi.h>
#include "pins.h"
#include "config.h"
#include "audio.h"
#include "gemini.h"
#include "bluetooth.h"
#include "motor.h"
#include "volume_core.h"
#include "wifi_creds.h"
#include "wifi_portal.h"

enum State { IDLE, RECORDING, UPLOADING, PROCESSING, SYNTHESIZING, PLAYING, FATAL_ERROR };

static State state = IDLE;

// Worst-case size of a recording: MAX_RECORDING_SECONDS worth of 16-bit
// samples at SAMPLE_RATE_CAPTURE. This bounds how big wavBuf below needs to
// be, and is the hard ceiling the RECORDING loop enforces so a stuck/taped-
// down button can't grow memory use without limit. See MAX_RECORDING_SECONDS
// in pins.h for why this is sized the way it is on a PSRAM-less board.
//
// This is the *desired* size. malloc() needs one contiguous block, and on a
// classic ESP32 the largest free block is typically only ~110KB even with
// ~300KB free in total -- so a buffer much past ~6s at 8kHz (~96KB) won't fit -- so
// setup() shrinks maxPcmBytes to whatever actually fits (see there) rather
// than halting at boot.
static const size_t DESIRED_PCM_BYTES = (size_t)MAX_RECORDING_SECONDS * SAMPLE_RATE_CAPTURE * sizeof(int16_t);
static const size_t MIN_PCM_BYTES = (size_t)SAMPLE_RATE_CAPTURE * sizeof(int16_t); // 1s -- below this, recording is pointless
static size_t maxPcmBytes = DESIRED_PCM_BYTES; // actual recording cap; set in setup() once wavBuf is allocated

// The one large buffer this firmware still holds in full: the raw recording,
// captured before understandSpeech() can be called at all (its final length
// isn't known until the button is released, and the WAV header needs an
// exact size). Allocated once in setup() and reused for every interaction,
// in plain internal heap -- there's no PSRAM on this board to put it in.
// Both the base64-encoded upload and the decoded TTS reply are streamed
// instead of buffered (see gemini.cpp), so neither needs a buffer here.
static uint8_t* pcmBuf = nullptr; // raw mic recording -- actually just points partway into wavBuf, see setup()
static uint8_t* wavBuf = nullptr; // WAV header + pcmBuf's data, contiguous in one allocation

// UI cue tones played around the Bluetooth/WiFi radio switch (see
// enterVoiceMode()/exitVoiceMode() below) -- the switch itself isn't
// instant (a full Bluetooth teardown costs real time, see bluetooth.cpp),
// so these turn an otherwise-silent, potentially multi-second gap into a
// deliberate-feeling "listening now" / "back to being a speaker" moment.
// Different pitches (rising vs falling) make the two cues distinguishable
// by ear without looking at the LED.
static const uint32_t TONE_ENTER_VOICE_HZ = 1200;
static const uint32_t TONE_EXIT_VOICE_HZ = 700;
static const uint32_t TONE_DURATION_MS = 150;

// --- Button debouncing ---
// A mechanical button's contacts don't cleanly go from "open" to "closed" --
// they bounce for a few milliseconds, which without debouncing would look
// like several rapid presses instead of one clean press. The fix: only trust
// a change in the raw reading once it's stayed the same for DEBOUNCE_MS.
static const unsigned long DEBOUNCE_MS = 30;
static bool lastButtonRaw = false;   // the most recent raw (un-debounced) reading
static bool buttonStable = false;    // the debounced reading everything else uses
static unsigned long lastDebounceChange = 0; // when lastButtonRaw last changed

// Returns the current debounced button state (true = pressed). Wired
// active-low with an internal pull-up, so a LOW reading means pressed.
static bool readButtonPressed() {
    bool raw = (digitalRead(PIN_BUTTON) == LOW);
    if (raw != lastButtonRaw) {
        // The raw reading just changed -- restart the debounce timer, but
        // don't trust this new value as "stable" yet.
        lastDebounceChange = millis();
        lastButtonRaw = raw;
    }
    if (millis() - lastDebounceChange > DEBOUNCE_MS) {
        // The raw reading has held steady long enough to trust it.
        buttonStable = raw;
    }
    return buttonStable;
}

// Blocks until the button is physically released, then resets the debounce
// state. Called after an interaction finishes: the recording loop can end
// because the buffer filled while the button is still held, and without this
// loop() would see the button still down and immediately start another
// recording and Gemini round trip -- forever, if it's held or stuck. It also
// clears the stale "pressed" reading left from before the (long, blocking)
// interaction, which would otherwise be reported as a fresh press for
// DEBOUNCE_MS after release.
static void waitForButtonRelease() {
    while (digitalRead(PIN_BUTTON) == LOW) delay(10);
    lastButtonRaw = false;
    buttonStable = false;
    lastDebounceChange = millis();
}

// True if the talk button is held down continuously for ~0.5s, checked once
// at boot to decide whether to open the WiFi setup hotspot (see
// wifi_portal.h). Returns immediately (no delay at all) if it isn't held
// right now, so a normal boot pays nothing for this check. The 0.5s hold
// requirement filters out a bounce or a brief accidental touch while
// plugging the board in. Reads the pin directly rather than through
// readButtonPressed(): that's a stateful debouncer meant to be polled from
// loop(), not a one-shot check.
#if !LOOPBACK_TEST_MODE // the only caller is setup()'s hotspot check, skipped in loopback mode
static bool buttonHeldAtBoot() {
    const unsigned long HOLD_MS = 500;
    unsigned long start = millis();
    while (millis() - start < HOLD_MS) {
        if (digitalRead(PIN_BUTTON) != LOW) return false; // active-low: LOW = pressed
        delay(10);
    }
    return true;
}
#endif

// --- Status LED ---
// Gives a simple visual indicator of what the device is doing, without
// needing a display. Patterns:
//   IDLE               solid off
//   RECORDING          slow blink (300ms)
//   UPLOADING/         fast blink (120ms) -- lumped together since they're
//   PROCESSING/          all "the device is busy talking to Gemini" from the
//   SYNTHESIZING         user's perspective
//   PLAYING            solid on
//   FATAL_ERROR        very fast blink (80ms)
//
// Note the states reached only inside processInteraction() (UPLOADING through
// PLAYING) are set right before a blocking call starts, so the LED snaps to
// the new pattern's *level* immediately but won't actually animate/blink
// during the call itself (loop() isn't running to re-invoke this function).
// That's an acceptable simplification for v1 -- see the README's "Polish"
// notes for how you'd fix it with a non-blocking HTTP state machine instead.
static void updateLed() {
    static unsigned long lastToggle = 0;
    static bool ledOn = false;
    unsigned long now = millis();
    unsigned long interval;

    switch (state) {
        case IDLE:        digitalWrite(PIN_LED, LOW); return;
        case PLAYING:     digitalWrite(PIN_LED, HIGH); return;
        case RECORDING:   interval = 300; break;
        case FATAL_ERROR: interval = 80; break;
        default:          interval = 120; break; // UPLOADING / PROCESSING / SYNTHESIZING
    }

    if (now - lastToggle >= interval) {
        ledOn = !ledOn;
        digitalWrite(PIN_LED, ledOn ? HIGH : LOW);
        lastToggle = now;
    }
}

// A brief, blocking rapid-blink burst (about 1 second total) used to signal a
// recoverable failure -- a Gemini API call that failed, timed out, or got
// rate-limited. After this returns, the caller drops back to IDLE so the next
// button press just tries again; this is intentionally not treated as fatal.
static void flashError() {
    for (int i = 0; i < 6; i++) {
        digitalWrite(PIN_LED, HIGH);
        delay(80);
        digitalWrite(PIN_LED, LOW);
        delay(80);
    }
}

// Kicks off a WiFi connection attempt without blocking -- pairs with
// waitForWiFi() below. Split into two functions so a caller can start the
// connection and do other (brief) work before blocking on it, without ever
// calling WiFi.begin() a second time on top of an attempt already in
// progress -- doing that can restart the handshake from scratch on this
// core, silently undoing whatever time was meant to be saved.
//
// Joins whichever network wifiCredsLoad() picked at boot (saved by the setup
// hotspot, or config.h's WIFI_SSID/WIFI_PASSWORD as a fallback -- see
// wifi_creds.h), so credentials entered from a phone take effect without
// reflashing.
static void beginWiFiConnect() {
    wifiCredsBeginStation();
}

// Blocks until the connection kicked off by beginWiFiConnect() completes,
// or WIFI_CONNECT_TIMEOUT_MS elapses. Returns true if connected. Does not
// call WiFi.begin() itself -- see that function's comment.
//
// Bounded rather than infinite specifically because of what calls this now:
// enterVoiceMode() reaches here only after bluetoothStop() has *fully*
// released the radio (see bluetooth.cpp) -- if WiFi then never connected
// and this blocked forever, the device would be stuck with neither radio
// usable until a power cycle, unlike before Bluetooth existed here (a stuck
// WiFi wait never used to cost anything else).
static bool waitForWiFi() {
    static const unsigned long WIFI_CONNECT_TIMEOUT_MS = 15000;
    Serial.print("Connecting to WiFi");
    unsigned long start = millis();
    while (WiFi.status() != WL_CONNECTED) {
        if (millis() - start > WIFI_CONNECT_TIMEOUT_MS) {
            Serial.println(" timed out");
            return false;
        }
        delay(300);
        Serial.print(".");
    }
    Serial.print(" connected, IP ");
    Serial.println(WiFi.localIP());
    return true;
}

// Connects to WiFi from a cold start and blocks until done (or timed out) --
// used only by WIFI_TEXT_TEST_MODE's one-shot boot-time test.
static bool connectWiFi() {
    beginWiFiConnect();
    return waitForWiFi();
}

// Passed to synthesizeSpeech() as its per-chunk callback: plays each decoded
// piece of the TTS reply as soon as it arrives instead of waiting for the
// whole reply to be decoded first. Also nudges the LED so the busy-blink
// actually animates during this phase now, instead of only snapping to a
// fixed level the way a single blocking call would (see the file-level
// comment above and updateLed()'s own comment for why that used to be true).
// Gemini's TTS audio is mono, but I2S1 is always configured for stereo (2
// amps -- see audio.cpp), so this upmixes rather than writing raw bytes
// directly. Motors react to this audio's volume the same way they react to
// Bluetooth music (see bluetooth.cpp's onAudioData()).
static void playTtsChunk(const uint8_t* pcm, size_t len) {
    updateLed();
    audioPlayMonoAsStereo(pcm, len);
    motorUpdateFromPcm(pcm, len);
}

// Called once recording has finished (see loop()) to actually perform the
// radio switch: fully stops Bluetooth (freeing the radio -- cheap muting
// already happened at button-press, see bluetoothMute()'s comment for why
// the expensive teardown has to wait until now), plays the "listening" tone,
// starts connecting to WiFi, and reconfigures I2S1 for a voice reply's
// sample rate once connected.
//
// Returns false if WiFi never connected (see waitForWiFi()) -- callers must
// still call exitVoiceMode() in that case so Bluetooth resumes rather than
// leaving the device with neither radio usable.
static bool enterVoiceMode() {
    bluetoothStop();
    beginWiFiConnect(); // kick off immediately, non-blocking
    audioPlayTone(SAMPLE_RATE_BLUETOOTH, TONE_ENTER_VOICE_HZ, TONE_DURATION_MS); // overlaps with the connection attempt starting
    if (!waitForWiFi()) {
        return false;
    }
    audioSetPlaybackRate(SAMPLE_RATE_PLAYBACK);
    return true;
}

// Reverses enterVoiceMode(): tears WiFi down and resumes Bluetooth speaker
// mode. Called after a voice interaction finishes, successfully or not (see
// loop()) -- a button tap too brief to record anything is a separate,
// cheaper case (bluetoothUnmute(), not this) since Bluetooth was never
// actually stopped for it in the first place.
//
// The tone is played *before* bluetoothStart(), not after -- bluetoothStart()
// may reconnect quickly and start receiving audio on its own task
// (onAudioData() in bluetooth.cpp), which would otherwise race with this
// function's own i2s_write() calls (via audioPlayTone()) on the same I2S1
// peripheral from the main task.
static void exitVoiceMode() {
    // A successful interaction leaves the motors at whatever speed
    // playTtsChunk() last set them to (matching the TTS reply's final
    // volume) -- nothing else zeroes them afterward. If the reconnected
    // phone doesn't immediately resume streaming (paused, slow to notice
    // the speaker again), onAudioData() won't fire to correct this either,
    // so the motors would otherwise keep spinning at that stale level
    // indefinitely. Stopping them here, before Bluetooth (and therefore
    // fresh audio) can resume, closes that gap.
    motorStop();
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
    audioPlayTone(SAMPLE_RATE_BLUETOOTH, TONE_EXIT_VOICE_HZ, TONE_DURATION_MS);
    bluetoothStart(); // proactively reconnects to the last-paired phone, see bluetooth.cpp
}

// Runs the upload -> understand -> synthesize -> play sequence for one
// completed recording. `pcmLen` is how many bytes were actually captured
// (recordings shorter than the max buffer are common and expected).
//
// This is called once, synchronously, right after a recording finishes --
// see the comment at the top of this file for why it isn't spread across
// multiple loop() iterations the way RECORDING is.
static void processInteraction(size_t pcmLen) {
    state = UPLOADING;
    updateLed();
    // Wrap the raw PCM (already sitting in pcmBuf, which points into wavBuf --
    // see setup()) with a WAV header describing its format.
    size_t wavLen = wavWrap(pcmBuf, pcmLen, wavBuf, maxPcmBytes + WAV_HEADER_SIZE);
    if (wavLen == 0) {
        Serial.println("WAV wrap failed (buffer too small)");
        flashError();
        state = IDLE;
        return;
    }

    state = PROCESSING;
    updateLed();
    String reply;
    if (!understandSpeech(wavBuf, wavLen, reply)) {
        Serial.println("understandSpeech failed");
        flashError();
        state = IDLE;
        return;
    }
    Serial.print("Gemini reply: ");
    Serial.println(reply);

    // SYNTHESIZING and PLAYING are no longer two separate steps here --
    // synthesizeSpeech() calls playTtsChunk() once per decoded chunk as the
    // reply streams in, so decoding and playback happen interleaved. `state`
    // is set to SYNTHESIZING first since that's the more accurate label for
    // most of this call's duration (network wait dominates over the brief
    // per-chunk playback); playTtsChunk() bumps the LED on every call so the
    // busy-blink still animates throughout, unlike the old single blocking
    // synthesizeSpeech() + audioPlayFromBuffer() pair.
    state = SYNTHESIZING;
    updateLed();
    if (!synthesizeSpeech(reply, playTtsChunk)) {
        Serial.println("synthesizeSpeech failed");
        flashError();
        state = IDLE;
        return;
    }

    state = IDLE;
}

#ifndef MIC_LEVEL_TEST_MODE
#define MIC_LEVEL_TEST_MODE 0 // older config.h files predate this flag
#endif

#ifndef SPEAKER_BUTTON_TEST_MODE
#define SPEAKER_BUTTON_TEST_MODE 0 // older config.h files predate this flag
#endif

// How long SPEAKER_BUTTON_TEST_MODE's tone plays per press, in milliseconds.
// Override from the command line for a longer noise, e.g. -DSPEAKER_TEST_TONE_MS=10000
#ifndef SPEAKER_TEST_TONE_MS
#define SPEAKER_TEST_TONE_MS 500
#endif

#if SPEAKER_BUTTON_TEST_MODE
// Plays one 440 Hz tone on both speakers each time the button is pressed.
// Never returns. Waits for release before listening again, so holding the
// button gives one tone, not a stream of them.
static void speakerButtonMonitor() {
    Serial.println("SPEAKER_BUTTON_TEST_MODE: press the button to play a tone.");
    while (true) {
        if (digitalRead(PIN_BUTTON) == LOW) {
            delay(30); // debounce
            if (digitalRead(PIN_BUTTON) == LOW) {
                Serial.println("button pressed -> tone");
                digitalWrite(PIN_LED, HIGH);
                audioPlayTone(SAMPLE_RATE_PLAYBACK, 440, SPEAKER_TEST_TONE_MS);
                digitalWrite(PIN_LED, LOW);
                while (digitalRead(PIN_BUTTON) == LOW) delay(10); // wait for release
                delay(30);
            }
        }
        delay(5);
    }
}
#endif

#ifndef MIC_LED_TEST_MODE
#define MIC_LED_TEST_MODE 0 // older config.h files predate this flag
#endif

#if MIC_LED_TEST_MODE
// Lights the status LED while the mic hears a sound louder than a threshold,
// so the mic can be checked with no serial monitor: clap and watch the LED.
// Blinks 3 times at start so you know this mode is running. Never returns.
static void micLedMonitor() {
    static const int LED_PEAK_THRESHOLD = 3000; // ~9% of full scale; lower = more sensitive
    static int16_t samples[400];                // 50ms at 8kHz mono
    for (int i = 0; i < 3; i++) {
        digitalWrite(PIN_LED, HIGH);
        delay(150);
        digitalWrite(PIN_LED, LOW);
        delay(150);
    }
    Serial.println("MIC_LED_TEST_MODE: clap or talk near the mic; the LED lights when it hears you.");
    while (true) {
        size_t n = audioReadChunk((uint8_t*)samples, sizeof(samples)) / sizeof(int16_t);
        int peak = 0;
        for (size_t i = 0; i < n; i++) {
            int a = samples[i] < 0 ? -(int)samples[i] : samples[i];
            if (a > peak) peak = a;
        }
        digitalWrite(PIN_LED, peak > LED_PEAK_THRESHOLD ? HIGH : LOW);
    }
}
#endif

#if MIC_LEVEL_TEST_MODE
// Live mic level meter: prints ~10 lines/second to Serial with an RMS number,
// the peak sample, and a bar, so you can watch it jump when you clap or talk.
// Never returns -- this mode only exists to answer "is the mic working, and
// how hot is the signal relative to MIC_GAIN_SHIFT?" See config.h.example.
static void micLevelMonitor() {
    static int16_t samples[800]; // 100ms at 8kHz mono
    Serial.println("MIC_LEVEL_TEST_MODE: clap or talk near the mic. Peak 32767 = clipping.");
    uint32_t lineCount = 0;
    while (true) {
        // Every 10th line (~1/s), also dump raw I2S data and the SD pin's
        // direct GPIO state -- see audioDebugPrintRaw().
        if (lineCount++ % 10 == 0) audioDebugPrintRaw();
        size_t bytes = audioReadChunk((uint8_t*)samples, sizeof(samples));
        size_t n = bytes / sizeof(int16_t);
        if (n == 0) {
            Serial.println("no samples from I2S -- check mic wiring/power");
            delay(500);
            continue;
        }
        int peak = 0;
        for (size_t i = 0; i < n; i++) {
            int a = samples[i] < 0 ? -(int)samples[i] : samples[i];
            if (a > peak) peak = a;
        }
        uint8_t rms = computeVolumeLevel(samples, n); // 0-255, same scale the motors use
        int bar = (peak * 40) / 32768;
        char line[41];
        for (int i = 0; i < 40; i++) line[i] = i < bar ? '#' : '.';
        line[40] = 0;
        Serial.printf("rms %3u  peak %5d  |%s|%s\n", rms, peak, line,
                      peak >= 32767 ? " CLIPPING" : (peak == 0 ? " SILENT (stuck at 0?)" : ""));
    }
}
#endif

void setup() {
    Serial.begin(115200);
    delay(300); // give the serial monitor a moment to attach before the first prints

    pinMode(PIN_BUTTON, INPUT_PULLUP);
    pinMode(PIN_LED, OUTPUT);

    // Logged so actual free-heap headroom can be compared against wavBuf's
    // size just below -- useful during hardware bring-up to confirm
    // MAX_RECORDING_SECONDS (pins.h) is actually a safe fit alongside
    // WiFi/TLS on your specific board, not just a guess.
    Serial.printf("Free heap at boot: %u bytes\n", ESP.getFreeHeap());

    audioInit();
    motorInit(); // configures PWM and leaves both motors at 0 speed
#if MIC_LEVEL_TEST_MODE
    micLevelMonitor(); // never returns
#endif
#if MIC_LED_TEST_MODE
    micLedMonitor(); // never returns
#endif
#if SPEAKER_BUTTON_TEST_MODE
    speakerButtonMonitor(); // never returns
#endif

#if !LOOPBACK_TEST_MODE
    // Work out which WiFi network to use, then decide whether to open the
    // "Fih-Setup" hotspot instead of booting normally (button held at power
    // on, or no usable credentials anywhere -- see wifiPortalShouldRun()).
    //
    // Placement matters here, on two counts:
    //   - Before the wavBuf allocation just below (~96KB at the current
    //     MAX_RECORDING_SECONDS/SAMPLE_RATE_CAPTURE). The hotspot brings
    //     up the full WiFi stack (soft-AP + DNS + web server), which needs a
    //     sizable chunk of heap of its own. wifiPortalRun() never returns --
    //     it always ESP.restart()s -- so the recording buffer then gets
    //     allocated on a clean, unfragmented heap on the next boot instead
    //     of competing with the hotspot for it now.
    //   - Before bluetoothStart() (further down). The ESP32's one radio is
    //     shared between WiFi and Bluetooth Classic (see enterVoiceMode()),
    //     so the hotspot must never overlap Bluetooth -- running it before
    //     Bluetooth has ever started guarantees that by construction.
    // Loopback mode skips all of this, since that mode uses no radio at all.
    WifiCredsSource credsSrc = wifiCredsLoad(); // also logs where they came from
    if (wifiPortalShouldRun(buttonHeldAtBoot(), credsSrc != WIFI_CREDS_NONE)) {
        wifiPortalRun(); // never returns -- always restarts the device
    }
#endif

    // Plain internal-heap allocation -- this board (ESP32-WROOM-32D) has no
    // PSRAM, so unlike the original WROVER design there's no MALLOC_CAP_SPIRAM
    // capability to request. wavBuf is the only large buffer left in this
    // firmware (the base64-encoded upload and the decoded TTS reply are both
    // streamed instead -- see gemini.cpp), which is what makes fitting it in
    // internal SRAM feasible at all.
    // Try the desired size first; if the heap is too fragmented/small for one
    // block that big, fall back to the largest block available (rounded down
    // to a whole chunk, minus a little slack) rather than failing outright.
    Serial.printf("Largest allocatable block: %u bytes\n", ESP.getMaxAllocHeap());
    wavBuf = (uint8_t*)malloc(DESIRED_PCM_BYTES + WAV_HEADER_SIZE);
    if (!wavBuf) {
        size_t avail = ESP.getMaxAllocHeap();
        size_t pcmBytes = (avail > WAV_HEADER_SIZE + 4096) ? ((avail - WAV_HEADER_SIZE - 4096) / 512) * 512 : 0;
        if (pcmBytes >= MIN_PCM_BYTES) {
            wavBuf = (uint8_t*)malloc(pcmBytes + WAV_HEADER_SIZE);
            if (wavBuf) {
                maxPcmBytes = pcmBytes;
                Serial.printf("Recording cap reduced to %.1fs (%u bytes) to fit the heap\n",
                              pcmBytes / (float)(SAMPLE_RATE_CAPTURE * sizeof(int16_t)), (unsigned)pcmBytes);
            }
        }
    }
    if (!wavBuf) {
        // Nothing useful can happen without this buffer -- this is the one
        // truly unrecoverable failure mode, unlike API/network errors below.
        Serial.println("Failed to allocate recording buffer -- halting");
        state = FATAL_ERROR;
        return;
    }
    // The recording is captured directly into the WAV buffer's payload
    // region (i.e. right after where the 44-byte header will later go),
    // so wavWrap() doesn't need to copy the PCM data anywhere -- it just
    // fills in the header in front of it.
    pcmBuf = wavBuf + WAV_HEADER_SIZE;

    Serial.printf("Free heap after buffer alloc: %u bytes\n", ESP.getFreeHeap());

#if LOOPBACK_TEST_MODE
    // Loopback mode intentionally skips WiFi and Bluetooth entirely -- it's
    // meant to validate audio hardware in isolation, with no radio involved
    // at all.
#elif WIFI_TEXT_TEST_MODE
    // One-shot sanity check: connect WiFi directly (skipping Bluetooth
    // speaker mode, since this test mode only validates WiFi/TLS/the API key
    // in isolation) and fire a trivial text query, printing whatever comes
    // back.
    if (!connectWiFi()) {
        Serial.println("WIFI_TEXT_TEST_MODE: WiFi connect failed -- check WIFI_SSID/WIFI_PASSWORD in config.h, "
                       "or hold the button while powering on to set WiFi via the Fih-Setup hotspot");
    } else {
        String reply;
        if (textOnlyQuery("Say hello in five words or fewer.", reply)) {
            Serial.print("Gemini replied: ");
            Serial.println(reply);
        } else {
            Serial.println("WIFI_TEXT_TEST_MODE query failed");
        }
    }
#else
    // Normal operation: Bluetooth speaker is the default idle behavior --
    // WiFi only comes up on-demand around a voice interaction (see loop()),
    // since this chip's one radio can't reliably run WiFi and Bluetooth
    // Classic at the same time.
    bluetoothStart();
#endif

    Serial.println("Ready. Press and hold the button to talk.");
}

void loop() {
    updateLed();

    if (state == FATAL_ERROR) {
        // Recording buffer allocation failed in setup() -- nothing to do but
        // sit here blinking; a physical reset is required to try again.
        return;
    }

    // No background WiFi-reconnect check here any more -- at idle, WiFi
    // being disconnected is the *expected* state (Bluetooth owns the radio
    // then, see enterVoiceMode()/exitVoiceMode()), not a fault to correct.
    // WiFi is brought up fresh for each voice interaction instead.

    if (!readButtonPressed()) {
        return; // nothing to do this pass -- stay idle (Bluetooth speaker, if connected, keeps playing via its own task)
    }

#if WIFI_TEXT_TEST_MODE
    // This mode only validates the one-shot boot-time text query in
    // setup() -- Bluetooth is never started here, and I2S1 is never
    // switched to the voice-reply sample rate, so the button is
    // intentionally inert rather than partially exercising a radio-switch
    // path this mode never set up (bluetoothStop() would be tearing down a
    // Bluetooth stack that was never initialized).
    return;
#endif

#if !LOOPBACK_TEST_MODE
    // No WiFi network configured anywhere (nothing saved by the hotspot, and
    // config.h's values are empty/placeholders) -- a voice interaction can't
    // possibly succeed, so refuse it up front with an error flash instead.
    //
    // This has to come *before* the RECORDING setup below, not after: going
    // ahead would record, tear Bluetooth fully down in enterVoiceMode(), wait
    // out the whole 15s WiFi-connect timeout for a connection that can't
    // happen, and only then fail -- a long, silent, music-killing dead end on
    // every press. It also must not be moved to anywhere between
    // bluetoothMute() and its matching bluetoothUnmute()/exitVoiceMode(),
    // since returning there would leave the speaker muted indefinitely.
    if (!wifiCredsConfigured()) {
        Serial.println("No WiFi configured -- hold the button while powering on to open the Fih-Setup hotspot");
        flashError();
        waitForButtonRelease(); // one error flash per press, not a repeating one while held
        return;
    }
#endif

    // --- Button just pressed: record until it's released ---
    state = RECORDING;
    updateLed();
    Serial.println("Recording...");

#if !LOOPBACK_TEST_MODE
    // Mute Bluetooth output and stop the motors *immediately* -- both are
    // cheap flag flips, unlike bluetoothStop()'s multi-second teardown
    // (called later, in enterVoiceMode(), only once recording has
    // finished). Doing the expensive teardown here instead would delay the
    // start of mic capture below by that same multi-second amount, silently
    // losing the start of whatever the user says -- I2S0's DMA buffer only
    // holds ~64ms of audio, so anything said during that delay would
    // already be overwritten by the time audioReadChunk() first runs.
    // Muting first also keeps any currently-playing Bluetooth music from
    // bleeding into the recording while the user talks.
    bluetoothMute();
    motorStop();
#endif

    size_t recorded = 0;
    const size_t chunkBytes = 512; // ~32ms of audio per chunk at 8kHz/16-bit -- small enough for prompt release detection
    while (readButtonPressed() && recorded + chunkBytes <= maxPcmBytes) {
        size_t got = audioReadChunk(pcmBuf + recorded, chunkBytes);
        if (got == 0) break; // I2S read error -- stop early rather than spin forever
        recorded += got;
    }
    Serial.printf("Recorded %u bytes (%.1fs)\n", (unsigned)recorded,
                  recorded / (float)(SAMPLE_RATE_CAPTURE * sizeof(int16_t)));

    if (recorded == 0) {
        // Button was tapped so briefly nothing was actually captured -- no
        // interaction will run. Bluetooth was only muted, never actually
        // stopped (see above), so just unmute rather than paying for a full
        // bluetoothStop()/bluetoothStart() cycle for nothing.
#if !LOOPBACK_TEST_MODE
        bluetoothUnmute();
#endif
        state = IDLE;
        return;
    }

#if LOOPBACK_TEST_MODE
    // Play back exactly what was recorded, no radio involved at all -- this
    // is Build Phase 1: confirming the mic and amp work before anything
    // else. Upmixed to stereo and played at the capture rate (I2S1 is always
    // stereo now -- see audio.cpp -- and defaults to SAMPLE_RATE_BLUETOOTH,
    // which would otherwise play this back at the wrong pitch/speed).
    state = PLAYING;
    updateLed();
    audioSetPlaybackRate(SAMPLE_RATE_CAPTURE);
    audioPlayMonoAsStereo(pcmBuf, recorded);
    audioSetPlaybackRate(SAMPLE_RATE_BLUETOOTH);
    state = IDLE;
#else
    // Normal operation: perform the radio switch (bluetoothStop() -> WiFi),
    // run the full record -> understand -> speak -> play pipeline for what
    // was just captured, then switch back to being a Bluetooth speaker --
    // regardless of whether the interaction itself succeeded, so a failed
    // WiFi connect never leaves the device with neither radio usable.
#if PLAYBACK_RECORDING_DEBUG
    // Debug: let the user hear what was captured before it's uploaded.
    // Bluetooth is only muted here (not stopped), so I2S1 is free to use.
    Serial.println("Playing back recording (PLAYBACK_RECORDING_DEBUG)...");
    audioSetPlaybackRate(SAMPLE_RATE_CAPTURE);
    audioPlayMonoAsStereo(pcmBuf, recorded);
    audioSetPlaybackRate(SAMPLE_RATE_BLUETOOTH);
#endif
    if (enterVoiceMode()) {
        processInteraction(recorded);
    } else {
        Serial.println("WiFi connect failed -- aborting this interaction");
        flashError();
    }
    exitVoiceMode();
    state = IDLE;
#endif
    waitForButtonRelease();
}
