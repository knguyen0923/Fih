# Building Fih — Project Takeaways

A retrospective on building Fih: an ESP32-based push-to-talk voice
assistant that's also a Bluetooth speaker with volume-reactive DC motors —
one device, one radio, switching cleanly between two jobs. Built solo,
2026-08-13 to 2026-12-05 (30 commits), from an empty repo through a full
board swap mid-project (PSRAM → no PSRAM), seven code review passes, a WiFi
setup hotspot, and the start of hardware bring-up.

## What it does

Press a button, talk, release, hear a Gemini-generated spoken reply — no
wake word, no relay server, no persistent connection, just two sequential
HTTPS calls to Gemini per interaction. WiFi details are entered from a phone
through a "Fih-Setup" hotspot instead of being compiled in. The rest of the time it's an A2DP
Bluetooth speaker: a phone streams music to two speakers, and two DC
motors react to whatever's currently playing (Bluetooth music or a TTS
reply) by speed.

The hard constraint underneath both halves: an ESP32 has one radio, and
WiFi and Bluetooth Classic don't reliably coexist on it. Every button
press has to fully tear down Bluetooth, bring up WiFi for the Gemini
round-trip, then reverse that — cleanly, every single time, for the life
of the device, not just once.

## Tech stack

| Layer | Choice | Why |
|---|---|---|
| MCU | ESP32-WROOM-32D (no PSRAM) | The board actually on hand — differs from the WROVER (PSRAM) module the firmware was originally designed against, forcing a rework (see below) |
| Framework | Arduino (via PlatformIO, `board = esp32dev`) | Familiar API surface over ESP-IDF, with PlatformIO's native-environment support making desktop unit testing possible |
| Audio I/O | Dual I2S (mic on I2S0, amp playback on I2S1) | Simultaneous capture and playback without one bus contending with the other |
| Bluetooth | `ESP32-A2DP` (pschatzmann) | A2DP sink with a raw PCM callback, wired straight into the existing I2S playback path and the motor driver |
| Cloud AI | Gemini (speech-to-text + text-to-speech, two sequential HTTPS calls) | No relay server or persistent connection needed — matches the "press, talk, release" interaction shape exactly |
| WiFi setup | Soft AP + `DNSServer` + `WebServer` captive portal, credentials in NVS (`Preferences`) | Sets WiFi from a phone without reflashing, using only libraries bundled with the Arduino core, so no new dependencies |
| Testing | Unity: a `native` desktop suite (43 cases) + an on-device suite (22 cases) | The desktop suite has zero hardware dependency by design, which works only because the pure logic (`*_core`, `wav`) is kept separate from Arduino/ESP-IDF code. The on-device suite covers what can't be faked: I2S, PWM, radio switching, live Gemini calls |

## Architecture

```
Idle: phone --(Bluetooth A2DP)--> ESP32 --(I2S1)--> 2 speakers
                                     |
                                     +--> motor.cpp (volume-reactive PWM)

Button press:
  bluetoothMute()  (instant flag flip — safe mid-recording)
  motorStop()
        |
        v
  I2S0 mic capture --> WAV buffer (SRAM, no PSRAM)
        |
  button release
        v
  bluetoothStop()  (real multi-second radio teardown — only now, never earlier)
  WiFi connect
        |
        v
  understandSpeech()  --streams base64 upload-->  Gemini STT
        |
  synthesizeSpeech()  <--streams decoded PCM--  Gemini TTS
        |
        v
  I2S1 playback (streamed, chunk by chunk) --> 2 speakers
        |
  exitVoiceMode(): motorStop() -> exit tone -> bluetoothStart() -> WiFi off
```

The pure-logic modules (`base64_core`, `volume_core`, `json_scan_core`,
`pcm_align_core`, `wifi_creds_core`, `wav`) have zero Arduino/ESP-IDF
dependency, so they're the only code the `native` test environment
exercises.

At boot, before any of the above, `setup()` can instead open the
"Fih-Setup" WiFi hotspot (talk button held, or no WiFi configured). It
always ends in a restart, so it never shares the radio with Bluetooth.

## What I actually learned, by area

### Designing around one shared radio

The single most consequential design decision was accepting "WiFi and
Bluetooth Classic can't both be live" as a hard constraint rather than
trying to work around it (true ducking — keeping music playing quietly
during a Gemini call — was discussed and explicitly rejected once
research confirmed simultaneous use is unreliable, not just slow). Once
that was accepted, the rest of the design fell out of it: mute (instant,
safe during recording) had to be a different operation from stop (a real
multi-second teardown, safe only after recording finishes) — conflating
the two was the root cause of the most severe bug the second review pass
found (see below).

### A board swap mid-project changes what "correct" means, not just what's slow

The firmware was originally designed against a PSRAM-equipped WROVER
module; the actual hardware turned out to be a PSRAM-less WROOM-32D.
That's not a performance tweak, it's a memory-budget rewrite: both Gemini
HTTPS payloads (the mic upload and the TTS reply) had to move from
buffered-whole to streamed-through, so only the raw recording buffer
needs to fit in the ~320KB of internal SRAM this board actually has. Base64
encoding/decoding, chunked-transfer parsing, and PCM playback all had to
become streaming operations instead of single-shot ones as a direct
consequence.

### Iterative review passes catch different bugs than a single pass does

Six separate `/code-review --level high` passes were run across this
project, each one specifically told what the prior passes had already
found so it wouldn't re-report them — and each one still found something
real, including the most severe bug of the whole project on pass six,
after five prior passes had already looked at the same file. The pattern
that kept recurring: a fix for one bug (e.g., `end(true)` correctly
freeing the radio for WiFi) gets reasoned about narrowly ("does this
achieve X") rather than broadly ("is this safe to call more than once in
the device's lifetime") — and it takes a differently-scoped pass, not a
sharper one, to catch that gap. The fifth and sixth passes were
deliberately diff-scoped vs. whole-tree-scoped respectively, which is
exactly why the sixth caught something the first five, all diff-scoped
against a moving `HEAD`, never landed on.

### A landmine you don't trigger is still a bug worth fixing

The third review pass found a state-corruption path in the base64
streaming decoder that wasn't actually reachable by any current call
site — the buffers involved happen to always be sized large enough. It
got fixed anyway (fail closed on overflow instead of corrupting decoder
state for the rest of the stream), because "not currently exploitable"
and "safe" are different claims, and the second one is what a future
caller — or a future buffer-size change — actually needs to be true.

### Reading the vendored library source beats trusting its docs or its name

Two of the most severe bugs found (`bluetoothStop()`'s `end(true)`
permanently disabling restart; `readWithDeadline()`'s TLS-error path
silently defeating its own timeout) were only caught by reading the
actual vendored source of a third-party library or the ESP32 core itself
— `ESP32-A2DP`'s `end(true)` path and `WiFiClientSecure::available()`'s
negative-on-error behavior, respectively — rather than trusting what the
function name or its documentation implied. A plausible-sounding library
call is still worth reading before relying on it for something that runs
once per interaction for the life of the device.

### A new feature has to respect the old constraints

The WiFi setup hotspot looked like a self-contained feature. But it is a
third user of the one radio, and it needs heap on a board where a ~96KB
recording buffer has to fit. Placement decided whether it was safe: it runs
in `setup()` before Bluetooth starts and before the buffer is allocated, and
always ends in `ESP.restart()`. That means it never has to coexist with
anything. The same thinking set its failure mode: if nobody uses it for 5
minutes, it restarts with a one-boot "skip" flag in RTC memory, which
survives a software restart but not a power cycle. Without that, a board
with no WiFi configured would loop between hotspot and restart and never
work as a speaker.

### Borrow the idea, not the code

The hotspot was inspired by a comparable open-source ESP32 voice assistant
(circuitsmiles/ai-chat-bot-v0.2). Its code is GPLv3, so it was kept in a
gitignored `reference/` folder for comparison only, and the feature was
written from scratch. Reading it side by side also surfaced bugs this
project had already fixed: no debounce, no wall-clock limit on streamed
playback, and (likely, though unconfirmed on hardware) display redraws long
enough to drop audio from the I2S DMA buffer. That was a useful check that the earlier review passes had found
real problems, not imagined ones.

### Working with an AI coding assistant deliberately

- **Re-scope the review, don't just re-run it.** The same reviewer
  re-running the same diff-scoped review converges on nothing new past a
  couple of passes; switching from diff-scoped to whole-tree-scoped (pass
  six) or splitting into parallel domain-specific sub-reviews (audio/
  codec, Gemini HTTP, Bluetooth/motor state machine, cleanup) surfaced
  real bugs the narrower framing had missed.
- **A "not real" finding still needs the same rigor as a real one.** One
  flagged concern (`bluetoothStop()` dereferencing a possibly-null
  address) was checked against the library's actual source and confirmed
  never null — worth recording as verified-not-real rather than silently
  dropped, so a future pass doesn't have to re-investigate the same
  question from scratch.
- **Run independent work in parallel, but keep the risky part.** For the
  hotspot, the `main.cpp` integration and the docs went to parallel agents
  with exact interface contracts, while the portal code itself stayed in
  the main session. The cleanup pass used four parallel reviewers, each
  with a single angle (reuse, simplification, efficiency, altitude). Their
  findings overlapped very little, and the altitude reviewer caught a
  layering problem (credential state leaking into `main.cpp`) that a bug
  review wouldn't flag.
- **Tests first, even for small modules.** `wifi_creds_core` started as a
  header plus 8 failing tests and was implemented until they passed. The
  later review still caught a test that cast an out-of-range enum value,
  undefined behavior that passed by luck.
- **Draw a hard line between reversible and not.** Local edits, tests,
  and builds happened freely; nothing here ever touched a production or
  live environment. The same rule (read anywhere, write only to
  non-production) is the standing instruction this project was built
  under.

## By the numbers

- **30 commits** from 2026-08-13 to 2026-12-05, including one full
  board-swap rework mid-project (WROVER/PSRAM design → WROOM-32D/no-PSRAM
  reality)
- **+5,746 / −1,124 lines** committed, plus ~1,000 lines for the WiFi setup
  hotspot (614 lines of new source, with tests and docs) not yet committed
- **2,522 lines of firmware source** (`src/*.cpp`), a 43-case native Unity
  suite that runs on desktop with no ESP32, and a 22-case on-device suite
- **WiFi setup hotspot:** 3 new modules (`wifi_creds_core`, `wifi_creds`,
  `wifi_portal`), written test-first (8 native tests), then a bug review
  (7 fixes) and a 4-angle cleanup pass. Cost: +1.5% flash, +0.2% static RAM.
  Moving the web/DNS server objects out of global scope won back ~680 bytes
  on every normal boot.
- **Test suite: 20 cases at initial hardware-targeted build → 24 cases**
  after the third review pass added regression coverage for the
  streaming-decoder state-corruption fix, a malformed-base64-tail case,
  `INT16_MIN` in the volume calc, and a corrected realistic max-recording-
  size roundtrip test — all 24 passing throughout every subsequent pass
- **6 code review passes on the core firmware** (a 7th covered the hotspot),
  each scoped to avoid re-reporting the prior passes' findings: found and
  fixed **1 most-severe + 3 high + 2 moderate
  + several minor/doc-only bugs**, plus one deliberately-left-partially-
  open race (documented, not silently dropped) and one duplication cleanup
  extracting 4 shared helper functions
- **1 permanent-outage-class bug** (pass six): `bluetoothStop()`'s
  `end(true)` call permanently disabled Bluetooth restart after the
  *first* voice interaction of the device's entire lifetime — invisible
  to five prior review passes because each reasoned about whether the
  call achieved its immediate goal, not whether it was safe to call more
  than once
- **Build footprint: RAM 18.5% → 18.7% of 327,680 bytes, Flash 54.6% →
  56.2% of 3,145,728 bytes** (measured statically, before the recording
  buffer is allocated at runtime). Stable across all six core review
  passes; the hotspot accounts for the latest increase.
- **20s → tightened to a genuinely-enforceable 20s**: the TTS stream
  wall-clock timeout was added in pass three, then found in pass four to
  only be checked *between* read calls (not within one, so a single call
  could still block far longer) — fixed by rewriting the read primitive
  to only ever consume already-available bytes, making the deadline
  actually per-call enforceable rather than best-effort
- **1 doc-accuracy correction with a ~6x error**: a comment claiming the
  TLS stream's per-character read timeout was "30s by default" was
  corrected to ~5s once pass five traced it to `HTTPClient`'s own
  override of `Stream::setTimeout()`'s default — the kind of gap that
  would have led a future reader to tune `TTS_STREAM_TIMEOUT_MS` against
  a number six times too large

## What's next

Hardware bring-up has started, and the first real-hardware result was a
reminder of what static review can't catch. The INMP441 mic read all
zeros (`rms 0 peak 0`) with two different mics, after soldering, with 3.3V
confirmed at VDD. In response, mic capture moved off the uncertain
`ONLY_LEFT` mode (the open question from pass six) to reading both I2S
slots with a pulldown on the data line, clocked at 16 kHz and decimated to
8 kHz. Whether that fixes it isn't confirmed yet.

Next: get the mic producing real audio (Build Phase 1, loopback), then
work up through WiFi and Gemini to the full voice loop. The WiFi setup
hotspot also still needs its first hardware test: the captive page popping
up on iOS and Android, save → restart → connect, and the 5-minute timeout.
