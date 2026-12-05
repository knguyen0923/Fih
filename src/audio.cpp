#include "audio.h"
#include "pins.h"
#include <driver/i2s.h>
#include <math.h>

// INMP441 (and most I2S MEMS mics) deliver 24 significant bits of audio,
// left-justified inside a 32-bit I2S frame (i.e. the real data lives in the
// upper bits, with zeros/garbage in the low bits). Shifting right by this
// much both discards the padding bits and scales the result down to a
// reasonable 16-bit amplitude range.
//
// This value is a starting point, not a precisely derived constant — if
// Build Phase 1 (loopback) testing shows the recording is too quiet, decrease
// this shift (keeps more of the signal); if it's clipping/distorted, increase
// it (attenuates the signal more).
static constexpr int MIC_GAIN_SHIFT = 14;

// The mic is clocked at twice the capture rate and decimated 2:1 in
// audioReadChunk(). At 8 kHz the INMP441's bit clock (64 x 8 kHz = 512 kHz)
// sits right at its 0.5 MHz datasheet minimum -- below that the mic sleeps
// and outputs nothing. 16 kHz (1.024 MHz) is mid-range and the rate most
// INMP441 examples use. Everything downstream (WAV header, Gemini upload,
// loopback playback) still sees SAMPLE_RATE_CAPTURE.
static constexpr uint32_t MIC_OVERSAMPLE = 2;
static constexpr uint32_t MIC_I2S_RATE = SAMPLE_RATE_CAPTURE * MIC_OVERSAMPLE;

// Sets up I2S0 as a receive-only peripheral reading from the microphone.
static void configureMicI2S() {
    i2s_config_t cfg = {
        // MASTER means the ESP32 generates the clock signals (BCLK/WS) itself
        // rather than expecting an external device to drive them.
        .mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_RX),
        .sample_rate = MIC_I2S_RATE,
        // The mic outputs 32-bit frames even though only 24 bits are
        // meaningful — see MIC_GAIN_SHIFT above for how we account for that.
        .bits_per_sample = I2S_BITS_PER_SAMPLE_32BIT,
        // Stereo, not ONLY_LEFT. The legacy driver's mono modes have two
        // known uncertainties on the original ESP32: whether they still clock
        // the 64 bit-clocks per frame the INMP441 requires, and which physical
        // slot "LEFT" actually maps to (it has changed between ESP-IDF
        // versions). Reading both slots sidesteps both: the INMP441 drives
        // SD only during its own slot (chosen by its L/R pin) and tri-states
        // it during the other, and the pulldown set in configureMicI2S() makes
        // that idle slot read as exactly 0 -- so summing the two slots yields
        // the mic's signal whichever way L/R is strapped.
        .channel_format = I2S_CHANNEL_FMT_RIGHT_LEFT,
        .communication_format = I2S_COMM_FORMAT_STAND_I2S,
        .intr_alloc_flags = ESP_INTR_FLAG_LEVEL1,
        // DMA (Direct Memory Access) buffers let the I2S hardware fill memory
        // in the background without the CPU babysitting every sample.
        // 4 buffers x 256 frames = 64ms at 16 kHz, same headroom as before.
        .dma_buf_count = 4,
        .dma_buf_len = 256,
        .use_apll = false,          // the internal audio PLL clock isn't needed at these modest rates
        .tx_desc_auto_clear = false, // only relevant for TX; irrelevant here since this is RX-only
        .fixed_mclk = 0
    };
    i2s_pin_config_t pinCfg = {
        .bck_io_num = PIN_MIC_BCLK,
        .ws_io_num = PIN_MIC_WS,
        .data_out_num = I2S_PIN_NO_CHANGE, // this peripheral never transmits
        .data_in_num = PIN_MIC_DATA
    };
    esp_err_t err = i2s_driver_install(I2S_NUM_0, &cfg, 0, NULL);
    if (err != ESP_OK) Serial.printf("Mic I2S driver install failed: %d\n", err);
    err = i2s_set_pin(I2S_NUM_0, &pinCfg);
    if (err != ESP_OK) Serial.printf("Mic I2S pin setup failed: %d\n", err);
    // The INMP441 datasheet calls for a pulldown on SD so the line reads 0
    // while the mic tri-states it (the other slot) -- see channel_format above.
    // The ESP32's internal pulldown (~45k) is enough for this.
    gpio_pulldown_en((gpio_num_t)PIN_MIC_DATA);
    gpio_pullup_dis((gpio_num_t)PIN_MIC_DATA);
}

// Sets up I2S1 as a transmit-only peripheral driving the amplifier. Starts
// at SAMPLE_RATE_BLUETOOTH since Bluetooth speaker mode is this device's
// default idle state -- see audioSetPlaybackRate() for switching to
// SAMPLE_RATE_PLAYBACK during a Gemini TTS reply.
static void configureAmpI2S() {
    i2s_config_t cfg = {
        .mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_TX),
        .sample_rate = SAMPLE_RATE_BLUETOOTH,
        // Gemini's TTS output is already 16-bit PCM, so no bit-depth
        // conversion is needed on this side (unlike the mic's 32->16 shift).
        .bits_per_sample = I2S_BITS_PER_SAMPLE_16BIT,
        // True stereo now (2 MAX98357A boards, one per channel) -- Bluetooth
        // audio is natively stereo; mono Gemini TTS audio gets upmixed to
        // stereo before reaching I2S1 (see audioPlayMonoAsStereo()).
        .channel_format = I2S_CHANNEL_FMT_RIGHT_LEFT,
        .communication_format = I2S_COMM_FORMAT_STAND_I2S,
        .intr_alloc_flags = ESP_INTR_FLAG_LEVEL1,
        .dma_buf_count = 4,
        .dma_buf_len = 256,
        .use_apll = false,
        // Automatically zero out any leftover DMA buffer content between
        // writes, so silence plays as true silence instead of stale samples.
        .tx_desc_auto_clear = true,
        .fixed_mclk = 0
    };
    i2s_pin_config_t pinCfg = {
        .bck_io_num = PIN_AMP_BCLK,
        .ws_io_num = PIN_AMP_WS,
        .data_out_num = PIN_AMP_DATA,
        .data_in_num = I2S_PIN_NO_CHANGE // this peripheral never receives
    };
    i2s_driver_install(I2S_NUM_1, &cfg, 0, NULL);
    i2s_set_pin(I2S_NUM_1, &pinCfg);
}

void audioInit() {
    configureMicI2S();
    configureAmpI2S();
}

size_t audioReadChunk(uint8_t* buf, size_t chunkBytes) {
    const size_t samplesWanted = chunkBytes / sizeof(int16_t);
    int16_t* out = (int16_t*)buf;
    size_t samplesFilled = 0;

    // Each output sample consumes MIC_OVERSAMPLE stereo frames, i.e.
    // 2 * MIC_OVERSAMPLE raw 32-bit words. Small fixed stack buffer, looped
    // over as many times as needed.
    constexpr size_t WORDS_PER_OUT = 2 * MIC_OVERSAMPLE;
    constexpr size_t OUT_PER_READ = 32;
    int32_t rawBuf[OUT_PER_READ * WORDS_PER_OUT];
    while (samplesFilled < samplesWanted) {
        size_t outThisRead = min(samplesWanted - samplesFilled, OUT_PER_READ);
        size_t bytesWanted = outThisRead * WORDS_PER_OUT * sizeof(int32_t);
        size_t bytesRead = 0;
        // portMAX_DELAY means "block indefinitely until this many bytes are
        // available" — fine here since recording is meant to block anyway.
        // The legacy driver returns whole DMA reads, so bytesRead is always a
        // multiple of a full stereo frame; any partial tail is dropped below.
        i2s_read(I2S_NUM_0, rawBuf, bytesWanted, &bytesRead, portMAX_DELAY);
        size_t outRead = bytesRead / (WORDS_PER_OUT * sizeof(int32_t));
        if (outRead == 0) break; // avoid spinning forever on an I2S error

        for (size_t i = 0; i < outRead; i++) {
            // Sum both slots (the idle one reads 0 -- see configureMicI2S())
            // across MIC_OVERSAMPLE consecutive frames, then average the frames:
            // a simple 2:1 decimation with a box low-pass. Each word is shifted
            // first so the sum can't overflow 32 bits.
            int32_t acc = 0;
            for (size_t w = 0; w < WORDS_PER_OUT; w++) {
                acc += rawBuf[i * WORDS_PER_OUT + w] >> MIC_GAIN_SHIFT;
            }
            int32_t shifted = acc / (int32_t)MIC_OVERSAMPLE;
            // Saturate rather than letting the int16 cast wrap: an out-of-range
            // value would otherwise flip sign (e.g. 131071 -> -1), which sounds
            // far harsher than ordinary clipping and is easy to mistake for a
            // wiring fault when tuning MIC_GAIN_SHIFT.
            if (shifted > INT16_MAX) shifted = INT16_MAX;
            else if (shifted < INT16_MIN) shifted = INT16_MIN;
            out[samplesFilled + i] = (int16_t)shifted;
        }
        samplesFilled += outRead;
    }

    return samplesFilled * sizeof(int16_t);
}

void audioDebugPrintRaw() {
    // Raw stereo words, straight from the driver, no shift/decimation.
    int32_t raw[64];
    size_t bytesRead = 0;
    i2s_read(I2S_NUM_0, raw, sizeof(raw), &bytesRead, portMAX_DELAY);
    size_t n = bytesRead / sizeof(int32_t);
    int32_t mn[2] = {INT32_MAX, INT32_MAX}, mx[2] = {INT32_MIN, INT32_MIN};
    size_t nonzero[2] = {0, 0};
    for (size_t i = 0; i < n; i++) {
        size_t slot = i & 1;
        if (raw[i] < mn[slot]) mn[slot] = raw[i];
        if (raw[i] > mx[slot]) mx[slot] = raw[i];
        if (raw[i] != 0) nonzero[slot]++;
    }
    // Sample the SD pin directly. A working mic toggles it, so this should
    // land somewhere between 0% and 100%; a steady 0% means nothing is
    // arriving on this GPIO at all (wire, solder joint, or wrong pin).
    const int probes = 2000;
    int highs = 0;
    for (int i = 0; i < probes; i++) highs += gpio_get_level((gpio_num_t)PIN_MIC_DATA);
    Serial.printf("RAW words=%u | slot0 min %ld max %ld nonzero %u | slot1 min %ld max %ld nonzero %u | GPIO%d high %d%%\n",
                  (unsigned)n, (long)mn[0], (long)mx[0], (unsigned)nonzero[0],
                  (long)mn[1], (long)mx[1], (unsigned)nonzero[1],
                  PIN_MIC_DATA, highs * 100 / probes);
}

void audioPlayFromBuffer(const uint8_t* pcm, size_t len) {
    size_t offset = 0;
    while (offset < len) {
        // Write in bounded chunks rather than the whole buffer in one call —
        // i2s_write() may not accept an arbitrarily large buffer in a single
        // call, so this loop feeds it piece by piece until everything's sent.
        size_t chunk = min(len - offset, (size_t)2048);
        size_t written = 0;
        i2s_write(I2S_NUM_1, pcm + offset, chunk, &written, portMAX_DELAY);
        if (written == 0) break; // avoid spinning forever on an I2S error
        offset += written;
    }
}

void audioSetPlaybackRate(uint32_t sampleRate) {
    // Changes the sample rate on the fly -- channel format (stereo) stays
    // fixed, so this is far cheaper than a full i2s_driver_uninstall() +
    // configureAmpI2S() reinstall every time playback switches between
    // Bluetooth (SAMPLE_RATE_BLUETOOTH) and a Gemini TTS reply
    // (SAMPLE_RATE_PLAYBACK).
    i2s_set_sample_rates(I2S_NUM_1, sampleRate);
}

void audioPlayMonoAsStereo(const uint8_t* monoPcm, size_t len) {
    const int16_t* monoSamples = (const int16_t*)monoPcm;
    size_t sampleCount = len / sizeof(int16_t);

    // Small fixed-size stack buffer, processed in chunks -- same reasoning
    // as audioReadChunk()'s rawBuf, avoids needing an allocation sized to
    // the caller's chunk length.
    int16_t stereoBuf[256]; // 128 upmixed L+R sample-pairs per chunk
    const size_t samplesPerChunk = 128;

    size_t offset = 0;
    while (offset < sampleCount) {
        size_t n = min(sampleCount - offset, samplesPerChunk);
        for (size_t i = 0; i < n; i++) {
            stereoBuf[i * 2] = monoSamples[offset + i];     // left
            stereoBuf[i * 2 + 1] = monoSamples[offset + i]; // right -- same sample, upmixed mono
        }
        audioPlayFromBuffer((const uint8_t*)stereoBuf, n * 2 * sizeof(int16_t));
        offset += n;
    }
}

void audioPlayTone(uint32_t sampleRate, uint32_t freqHz, uint32_t durationMs) {
    // Sets the rate itself: the samples below are generated for `sampleRate`,
    // so they must also be clocked out at it, whatever I2S1 was last set to.
    audioSetPlaybackRate(sampleRate);
    const size_t totalSamples = (size_t)((uint64_t)sampleRate * durationMs / 1000);
    const size_t samplesPerChunk = 128;
    int16_t stereoBuf[samplesPerChunk * 2];

    size_t samplesDone = 0;
    while (samplesDone < totalSamples) {
        size_t n = min(totalSamples - samplesDone, samplesPerChunk);
        for (size_t i = 0; i < n; i++) {
            size_t sampleIndex = samplesDone + i;
            float phase = 2.0f * PI * freqHz * ((float)sampleIndex / (float)sampleRate);
            // Moderate amplitude (not full-scale) -- this is a gentle UI
            // cue, not an alarm.
            int16_t sample = (int16_t)(sinf(phase) * 8000.0f);
            stereoBuf[i * 2] = sample;
            stereoBuf[i * 2 + 1] = sample;
        }
        audioPlayFromBuffer((const uint8_t*)stereoBuf, n * 2 * sizeof(int16_t));
        samplesDone += n;
    }
}
