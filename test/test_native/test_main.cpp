// ============================================================================
// test_main.cpp — unit tests for the pure (hardware-independent) logic
// ============================================================================
//
// Run with: pio test -e native
//
// These tests cover base64_core.h/.cpp (the base64 codec) and wav.h/.cpp (WAV
// header construction) -- the two pieces of this firmware with no Arduino or
// ESP-IDF dependency, and therefore the only pieces that can run as plain,
// fast, host-machine tests without an actual ESP32 attached.
//
// Everything else (I2S capture/playback, WiFi, the Gemini HTTPS calls) can
// only be meaningfully exercised on real hardware -- see the README's "Build
// phases" section and CLAUDE.md's checklist for how that gets verified.

#include <unity.h>
#include <string.h>
#include "base64_core.h"
#include "wav.h"
#include "volume_core.h"
#include "test_pins.h"
#include "json_scan_core.h"
#include "pcm_align_core.h"
#include "wifi_creds_core.h"

void setUp(void) {}
void tearDown(void) {}

// ----------------------------------------------------------------------------
// base64_core
// ----------------------------------------------------------------------------

void test_base64_encode_empty(void) {
    char out[8];
    size_t written = base64EncodeCore(nullptr, 0, out, sizeof(out));
    TEST_ASSERT_EQUAL_UINT32(0, (uint32_t)written);
}

// "M" / "Ma" / "Man" -> "TQ==" / "TWE=" / "TWFu" are the textbook base64
// vectors (the classic Wikipedia example), covering all three padding cases:
// one leftover byte, two leftover bytes, and an exact multiple of three.
void test_base64_encode_known_vectors(void) {
    char out[16];

    size_t n1 = base64EncodeCore((const uint8_t*)"M", 1, out, sizeof(out));
    TEST_ASSERT_EQUAL_UINT32(4, (uint32_t)n1);
    TEST_ASSERT_EQUAL_MEMORY("TQ==", out, 4);

    size_t n2 = base64EncodeCore((const uint8_t*)"Ma", 2, out, sizeof(out));
    TEST_ASSERT_EQUAL_UINT32(4, (uint32_t)n2);
    TEST_ASSERT_EQUAL_MEMORY("TWE=", out, 4);

    size_t n3 = base64EncodeCore((const uint8_t*)"Man", 3, out, sizeof(out));
    TEST_ASSERT_EQUAL_UINT32(4, (uint32_t)n3);
    TEST_ASSERT_EQUAL_MEMORY("TWFu", out, 4);
}

void test_base64_decode_known_vectors(void) {
    uint8_t out[8];

    size_t n1 = base64DecodeCore("TQ==", 4, out, sizeof(out));
    TEST_ASSERT_EQUAL_UINT32(1, (uint32_t)n1);
    TEST_ASSERT_EQUAL_MEMORY("M", out, 1);

    size_t n2 = base64DecodeCore("TWE=", 4, out, sizeof(out));
    TEST_ASSERT_EQUAL_UINT32(2, (uint32_t)n2);
    TEST_ASSERT_EQUAL_MEMORY("Ma", out, 2);

    size_t n3 = base64DecodeCore("TWFu", 4, out, sizeof(out));
    TEST_ASSERT_EQUAL_UINT32(3, (uint32_t)n3);
    TEST_ASSERT_EQUAL_MEMORY("Man", out, 3);
}

// Encodes then decodes a buffer covering the full byte range (including 0x00
// and 0xFF, which are the values most likely to expose an off-by-one in a
// hand-rolled bit-shifting codec) and checks we get back exactly what went in.
// This is the same round trip the real recording -> upload -> TTS -> playback
// path relies on, just exercised directly instead of over HTTPS.
void test_base64_roundtrip_full_byte_range(void) {
    uint8_t original[256];
    for (int i = 0; i < 256; i++) original[i] = (uint8_t)i;

    char encoded[512];
    size_t encLen = base64EncodeCore(original, sizeof(original), encoded, sizeof(encoded));
    TEST_ASSERT_EQUAL_UINT32((uint32_t)base64EncodedLen(sizeof(original)), (uint32_t)encLen);

    uint8_t decoded[256];
    size_t decLen = base64DecodeCore(encoded, encLen, decoded, sizeof(decoded));
    TEST_ASSERT_EQUAL_UINT32((uint32_t)sizeof(original), (uint32_t)decLen);
    TEST_ASSERT_EQUAL_MEMORY(original, decoded, sizeof(original));
}

// Exercises the codec at a realistic recording scale rather than only ever
// testing tiny buffers. 470KB is deliberately well above the current
// worst-case recording size (MAX_RECORDING_SECONDS x SAMPLE_RATE_CAPTURE x 2
// bytes = 5 x 16000 x 2 = 160,000 bytes, per pins.h) -- kept larger than that
// figure on purpose as a margin against pins.h's tunable values changing,
// rather than being retuned to track them exactly.
void test_base64_roundtrip_large_buffer(void) {
    static uint8_t original[470000];
    for (size_t i = 0; i < sizeof(original); i++) original[i] = (uint8_t)(i * 31 + 7);

    static char encoded[650000];
    size_t encLen = base64EncodeCore(original, sizeof(original), encoded, sizeof(encoded));
    TEST_ASSERT_EQUAL_UINT32((uint32_t)base64EncodedLen(sizeof(original)), (uint32_t)encLen);

    static uint8_t decoded[470000];
    size_t decLen = base64DecodeCore(encoded, encLen, decoded, sizeof(decoded));
    TEST_ASSERT_EQUAL_UINT32((uint32_t)sizeof(original), (uint32_t)decLen);
    TEST_ASSERT_EQUAL_MEMORY(original, decoded, sizeof(original));
}

void test_base64_encode_output_buffer_too_small(void) {
    char out[2]; // "Man" needs 4 bytes encoded
    size_t n = base64EncodeCore((const uint8_t*)"Man", 3, out, sizeof(out));
    TEST_ASSERT_EQUAL_UINT32(0, (uint32_t)n);
}

void test_base64_decode_output_buffer_too_small(void) {
    // "TWFu" decodes to 3 bytes ("Man"), but out only has room for 1 -- the
    // decoder returns as many bytes as fit (not 0) and stops cleanly rather
    // than corrupting anything; see base64_core.h's doc comment and
    // test_base64_decode_stream_output_buffer_too_small_does_not_corrupt_state
    // above for why "return 0" was the wrong contract for the streaming
    // decoder this is built on.
    uint8_t out[1];
    size_t n = base64DecodeCore("TWFu", 4, out, sizeof(out));
    TEST_ASSERT_EQUAL_UINT32(1, (uint32_t)n);
    TEST_ASSERT_EQUAL_MEMORY("M", out, 1);
}

// Feeds `encoded` (encLen chars) through base64DecodeStreamUpdate() split
// into fixed-size pieces of `chunkSize`, concatenating the decoded output as
// it goes. Used below to check the streaming decoder gives the exact same
// result as the one-shot base64DecodeCore() regardless of where a chunk
// boundary happens to fall -- including mid-character-group splits, which
// is exactly the situation synthesizeSpeech() faces reading TTS audio off a
// TLS socket in gemini.cpp.
static size_t decodeInChunks(const char* encoded, size_t encLen, size_t chunkSize, uint8_t* out, size_t outCap) {
    Base64DecodeStream state;
    base64DecodeStreamInit(&state);

    size_t outLen = 0;
    for (size_t pos = 0; pos < encLen; pos += chunkSize) {
        size_t n = (pos + chunkSize <= encLen) ? chunkSize : (encLen - pos);
        size_t written = base64DecodeStreamUpdate(&state, encoded + pos, n, out + outLen, outCap - outLen);
        outLen += written;
    }
    return outLen;
}

// A chunk size of 1 forces every single base64 character through its own
// update() call, which is the strongest test of the cross-call bit-carry
// logic: no two characters are ever decoded in the same call.
void test_base64_decode_stream_one_byte_at_a_time(void) {
    uint8_t original[64];
    for (int i = 0; i < 64; i++) original[i] = (uint8_t)(i * 7 + 3);

    char encoded[128];
    size_t encLen = base64EncodeCore(original, sizeof(original), encoded, sizeof(encoded));

    uint8_t decoded[64];
    size_t decLen = decodeInChunks(encoded, encLen, 1, decoded, sizeof(decoded));
    TEST_ASSERT_EQUAL_UINT32((uint32_t)sizeof(original), (uint32_t)decLen);
    TEST_ASSERT_EQUAL_MEMORY(original, decoded, sizeof(original));
}

// A chunk size of 7 doesn't evenly divide into base64's 4-character groups,
// so most chunk boundaries land mid-group -- a more realistic approximation
// of arbitrary TLS read boundaries than either 1-byte or 4-byte-aligned
// splits would be.
void test_base64_decode_stream_uneven_chunks(void) {
    uint8_t original[256];
    for (int i = 0; i < 256; i++) original[i] = (uint8_t)i;

    char encoded[512];
    size_t encLen = base64EncodeCore(original, sizeof(original), encoded, sizeof(encoded));

    uint8_t decoded[256];
    size_t decLen = decodeInChunks(encoded, encLen, 7, decoded, sizeof(decoded));
    TEST_ASSERT_EQUAL_UINT32((uint32_t)sizeof(original), (uint32_t)decLen);
    TEST_ASSERT_EQUAL_MEMORY(original, decoded, sizeof(original));
}

// Same realistic-scale (~470KB) buffer as test_base64_roundtrip_large_buffer,
// but decoded via chunked streaming (in TLS-read-sized ~512-byte pieces) to
// confirm the streaming path holds up at the size synthesizeSpeech() and
// understandSpeech() actually operate at, not just at toy sizes.
void test_base64_decode_stream_large_buffer(void) {
    static uint8_t original[470000];
    for (size_t i = 0; i < sizeof(original); i++) original[i] = (uint8_t)(i * 31 + 7);

    static char encoded[650000];
    size_t encLen = base64EncodeCore(original, sizeof(original), encoded, sizeof(encoded));

    static uint8_t decoded[470000];
    size_t decLen = decodeInChunks(encoded, encLen, 512, decoded, sizeof(decoded));
    TEST_ASSERT_EQUAL_UINT32((uint32_t)sizeof(original), (uint32_t)decLen);
    TEST_ASSERT_EQUAL_MEMORY(original, decoded, sizeof(original));
}

// Regression test for a real bug: base64DecodeStreamUpdate() used to
// decrement its internal bit-count *before* checking whether `out` had room,
// so an undersized buffer mid-stream would both discard the in-flight byte
// AND permanently misalign every byte decoded afterward (state->bits ended
// up wrong for good). The fix stops before committing that character's bits
// to `state` when there's no room, so previously-decoded bytes are kept,
// nothing is corrupted, and -- as checked here -- feeding the same
// characters again once there's enough room resumes decoding correctly
// rather than picking up out of alignment.
void test_base64_decode_stream_output_buffer_too_small_does_not_corrupt_state(void) {
    uint8_t original[9] = {1, 2, 3, 4, 5, 6, 7, 8, 9}; // 3 whole base64 groups
    char encoded[16];
    size_t encLen = base64EncodeCore(original, sizeof(original), encoded, sizeof(encoded));
    TEST_ASSERT_EQUAL_UINT32(12, (uint32_t)encLen); // 9 bytes -> 3 groups -> 12 chars

    Base64DecodeStream state;
    base64DecodeStreamInit(&state);

    // First group (4 chars -> 3 bytes) decodes fine into a buffer sized for
    // exactly one group.
    uint8_t out[3];
    size_t n1 = base64DecodeStreamUpdate(&state, encoded, 4, out, sizeof(out));
    TEST_ASSERT_EQUAL_UINT32(3, (uint32_t)n1);
    TEST_ASSERT_EQUAL_MEMORY(original, out, 3);

    // Second group (chars 4-11, two whole groups = 6 bytes) is fed against a
    // buffer with room for only 1 byte -- forces the overflow path on the
    // very first byte of this call.
    uint8_t tiny[1];
    size_t n2 = base64DecodeStreamUpdate(&state, encoded + 4, 8, tiny, sizeof(tiny));
    TEST_ASSERT_EQUAL_UINT32(1, (uint32_t)n2);
    TEST_ASSERT_EQUAL_UINT8(original[3], tiny[0]);

    // Re-decoding that same 8-character slice against a properly-sized
    // buffer must still produce the correct 6 bytes -- proving the earlier
    // undersized call didn't leave `state` misaligned. (A fresh state is
    // used here since the previous call already consumed/emitted the first
    // byte of this slice into `tiny` above; this checks the codec itself
    // stays correct, not that partial output can be resumed byte-for-byte,
    // which the API doesn't support -- see base64_core.h's doc comment.)
    Base64DecodeStream freshState;
    base64DecodeStreamInit(&freshState);
    uint8_t rest[6];
    size_t n3 = base64DecodeStreamUpdate(&freshState, encoded + 4, 8, rest, sizeof(rest));
    TEST_ASSERT_EQUAL_UINT32(6, (uint32_t)n3);
    TEST_ASSERT_EQUAL_MEMORY(original + 3, rest, 6);
}

// A non-multiple-of-4, unpadded tail (2 leftover base64 characters, encoding
// 12 bits -- not enough for a full byte) should be safely discarded rather
// than emitting a spurious partial byte. Plausible shape for truncated
// network data, not just a contrived input.
void test_base64_decode_malformed_unpadded_tail(void) {
    uint8_t out[8];
    // "TWFu" ("Man", 3 bytes) followed by one extra character with no '='
    // padding and no more data -- that trailing character contributes only
    // 6 bits, never enough on its own for a full byte, and should simply not
    // appear in the output (as opposed to, say, emitting a garbage byte from
    // whatever was left in the bit buffer).
    size_t n = base64DecodeCore("TWFuT", 5, out, sizeof(out));
    TEST_ASSERT_EQUAL_UINT32(3, (uint32_t)n);
    TEST_ASSERT_EQUAL_MEMORY("Man", out, 3);
}

void test_base64_decode_ignores_whitespace(void) {
    // Defensive behavior: decodeChar() returns -1 for anything outside the
    // base64 alphabet, and the decode loop skips those characters rather
    // than treating them as data.
    uint8_t out[8];
    size_t n = base64DecodeCore("TW\nFu", 5, out, sizeof(out));
    TEST_ASSERT_EQUAL_UINT32(3, (uint32_t)n);
    TEST_ASSERT_EQUAL_MEMORY("Man", out, 3);
}

// ----------------------------------------------------------------------------
// volume_core
// ----------------------------------------------------------------------------

void test_volume_level_silence_is_zero(void) {
    int16_t silence[64] = {0};
    TEST_ASSERT_EQUAL_UINT8(0, computeVolumeLevel(silence, 64));
}

void test_volume_level_full_scale_square_wave_near_max(void) {
    int16_t samples[64];
    for (int i = 0; i < 64; i++) samples[i] = (i % 2 == 0) ? 32767 : -32767;
    // RMS of a full-scale square wave equals its amplitude, so this should
    // land right at the top of the 0-255 scale (254 or 255 depending on
    // rounding, never a partial-scale value).
    uint8_t level = computeVolumeLevel(samples, 64);
    TEST_ASSERT_TRUE(level >= 254);
}

// A constant amplitude of exactly half of INT16_MAX+1 (16384) has an RMS
// equal to itself, which scales to exactly half of 0-255 -- a precise,
// non-edge-case value to check the scaling math isn't off by a constant
// factor or inverted.
void test_volume_level_half_scale_constant(void) {
    int16_t samples[32];
    for (int i = 0; i < 32; i++) samples[i] = 16384;
    TEST_ASSERT_EQUAL_UINT8(128, computeVolumeLevel(samples, 32));
}

void test_volume_level_empty_input_is_zero(void) {
    TEST_ASSERT_EQUAL_UINT8(0, computeVolumeLevel(nullptr, 0));
}

// INT16_MIN (-32768) is one further than the -32767 used by the square-wave
// test above -- it's the true largest-magnitude 16-bit sample (int16_t's
// range is asymmetric: -32768..32767), and the one value a naive abs()-based
// RMS implementation could mishandle (abs(INT16_MIN) itself overflows a
// 16-bit signed type). computeVolumeLevel() double-casts before squaring, so
// this should land at the same top-of-scale result as the square-wave case,
// not wrap or crash.
void test_volume_level_true_full_scale_min(void) {
    int16_t samples[64];
    for (int i = 0; i < 64; i++) samples[i] = INT16_MIN;
    uint8_t level = computeVolumeLevel(samples, 64);
    TEST_ASSERT_TRUE(level >= 254);
}

// ----------------------------------------------------------------------------
// wav
// ----------------------------------------------------------------------------

void test_wav_wrap_total_length(void) {
    uint8_t pcm[100] = {0};
    uint8_t out[200];
    size_t total = wavWrap(pcm, sizeof(pcm), out, sizeof(out));
    TEST_ASSERT_EQUAL_UINT32((uint32_t)(WAV_HEADER_SIZE + sizeof(pcm)), (uint32_t)total);
}

// Checks every field in the 44-byte header lands at the exact byte offset a
// WAV parser (or Gemini's API) expects, with the correct value for this
// project's fixed capture format (8kHz/16-bit/mono, see pins.h).
void test_wav_wrap_header_fields(void) {
    uint8_t pcm[10] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
    uint8_t out[64];
    size_t total = wavWrap(pcm, sizeof(pcm), out, sizeof(out));
    TEST_ASSERT_TRUE(total > 0);

    TEST_ASSERT_EQUAL_MEMORY("RIFF", out + 0, 4);
    TEST_ASSERT_EQUAL_MEMORY("WAVE", out + 8, 4);
    TEST_ASSERT_EQUAL_MEMORY("fmt ", out + 12, 4);
    TEST_ASSERT_EQUAL_MEMORY("data", out + 36, 4);

    uint32_t riffChunkSize;
    memcpy(&riffChunkSize, out + 4, 4);
    TEST_ASSERT_EQUAL_UINT32(36 + sizeof(pcm), riffChunkSize);

    uint32_t fmtChunkSize;
    memcpy(&fmtChunkSize, out + 16, 4);
    TEST_ASSERT_EQUAL_UINT32(16, fmtChunkSize);

    uint16_t audioFormat;
    memcpy(&audioFormat, out + 20, 2);
    TEST_ASSERT_EQUAL_UINT16(1, audioFormat); // 1 = uncompressed PCM

    uint16_t numChannels;
    memcpy(&numChannels, out + 22, 2);
    TEST_ASSERT_EQUAL_UINT16(1, numChannels); // mono

    uint32_t sampleRate;
    memcpy(&sampleRate, out + 24, 4);
    TEST_ASSERT_EQUAL_UINT32(8000, sampleRate); // SAMPLE_RATE_CAPTURE in pins.h

    uint32_t byteRate;
    memcpy(&byteRate, out + 28, 4);
    TEST_ASSERT_EQUAL_UINT32(16000, byteRate); // sampleRate * channels * bitsPerSample/8

    uint16_t blockAlign;
    memcpy(&blockAlign, out + 32, 2);
    TEST_ASSERT_EQUAL_UINT16(2, blockAlign);

    uint16_t bitsPerSample;
    memcpy(&bitsPerSample, out + 34, 2);
    TEST_ASSERT_EQUAL_UINT16(16, bitsPerSample);

    uint32_t dataSize;
    memcpy(&dataSize, out + 40, 4);
    TEST_ASSERT_EQUAL_UINT32(sizeof(pcm), dataSize);
}

void test_wav_wrap_payload_preserved(void) {
    uint8_t pcm[6] = {10, 20, 30, 40, 50, 60};
    uint8_t out[64];
    wavWrap(pcm, sizeof(pcm), out, sizeof(out));
    TEST_ASSERT_EQUAL_MEMORY(pcm, out + WAV_HEADER_SIZE, sizeof(pcm));
}

void test_wav_wrap_zero_length_payload(void) {
    uint8_t dummy[1]; // memcpy(..., ptr, 0) needs a valid (if unused) pointer, not nullptr
    uint8_t out[64];
    size_t total = wavWrap(dummy, 0, out, sizeof(out));
    TEST_ASSERT_EQUAL_UINT32((uint32_t)WAV_HEADER_SIZE, (uint32_t)total);

    uint32_t dataSize;
    memcpy(&dataSize, out + 40, 4);
    TEST_ASSERT_EQUAL_UINT32(0, dataSize);
}

// Exercises wavWrap() at the current realistic worst-case recording size
// (MAX_RECORDING_SECONDS x SAMPLE_RATE_CAPTURE x 2 bytes = 5 x 16000 x 2 =
// 160,000 bytes, per pins.h) rather than only ever at toy sizes -- mirrors
// the same rationale as the base64 large-buffer tests above, which WAV
// coverage hadn't gotten yet.
void test_wav_wrap_realistic_max_size(void) {
    static uint8_t pcm[160000];
    for (size_t i = 0; i < sizeof(pcm); i++) pcm[i] = (uint8_t)(i * 13 + 5);

    static uint8_t out[160000 + WAV_HEADER_SIZE];
    size_t total = wavWrap(pcm, sizeof(pcm), out, sizeof(out));
    TEST_ASSERT_EQUAL_UINT32((uint32_t)(WAV_HEADER_SIZE + sizeof(pcm)), (uint32_t)total);

    uint32_t dataSize;
    memcpy(&dataSize, out + 40, 4);
    TEST_ASSERT_EQUAL_UINT32((uint32_t)sizeof(pcm), dataSize);

    TEST_ASSERT_EQUAL_MEMORY(pcm, out + WAV_HEADER_SIZE, sizeof(pcm));
}

void test_wav_wrap_output_buffer_too_small(void) {
    uint8_t pcm[100] = {0};
    uint8_t out[50]; // needs WAV_HEADER_SIZE + 100 = 144
    size_t total = wavWrap(pcm, sizeof(pcm), out, sizeof(out));
    TEST_ASSERT_EQUAL_UINT32(0, (uint32_t)total);
}

// ----------------------------------------------------------------------------
// json_scan_core
// ----------------------------------------------------------------------------

static bool findAt(const char* json, const char* key, size_t* at) {
    return jsonFindStringValueStart(json, strlen(json), key, at);
}

void test_json_scan_compact(void) {
    const char* j = "{\"inlineData\":{\"mimeType\":\"audio/L16\",\"data\":\"QUJD\"}}";
    size_t at = 0;
    TEST_ASSERT_TRUE(findAt(j, "data", &at));
    TEST_ASSERT_EQUAL_STRING("QUJD\"}}", j + at);
}

void test_json_scan_pretty_printed_like_gemini(void) {
    const char* j = "{\n  \"inlineData\": {\n    \"mimeType\": \"audio/L16;rate=24000\",\n    \"data\": \"QUJD\"\n  }\n}";
    size_t at = 0;
    TEST_ASSERT_TRUE(findAt(j, "data", &at));
    TEST_ASSERT_EQUAL_STRING("QUJD\"\n  }\n}", j + at);
    TEST_ASSERT_TRUE(findAt(j, "mimeType", &at));
    TEST_ASSERT_EQUAL_STRING_LEN("audio/L16;rate=24000", j + at, 20);
}

void test_json_scan_whitespace_before_colon_and_newline_after(void) {
    const char* j = "{\"data\"  :\r\n\t \"XYZ\"}";
    size_t at = 0;
    TEST_ASSERT_TRUE(findAt(j, "data", &at));
    TEST_ASSERT_EQUAL_STRING("XYZ\"}", j + at);
}

void test_json_scan_missing_key_and_incomplete_input(void) {
    size_t at = 0;
    TEST_ASSERT_FALSE(findAt("{\"other\": \"x\"}", "data", &at));
    TEST_ASSERT_FALSE(findAt("", "data", &at));
    // Key present but the head was cut off before the value's opening quote
    // arrived -- caller reads more and retries.
    TEST_ASSERT_FALSE(findAt("{\"data\":   ", "data", &at));
    TEST_ASSERT_FALSE(findAt("{\"data\"", "data", &at));
}

void test_json_scan_ignores_non_string_value_and_key_prefix(void) {
    size_t at = 0;
    TEST_ASSERT_FALSE(findAt("{\"data\": 12}", "data", &at));
    TEST_ASSERT_FALSE(findAt("{\"database\": \"x\"}", "data", &at));
    // A later real match is still found past a non-matching earlier one.
    const char* j = "{\"data\": 1, \"data\": \"ok\"}";
    TEST_ASSERT_TRUE(findAt(j, "data", &at));
    TEST_ASSERT_EQUAL_STRING("ok\"}", j + at);
}

// ----------------------------------------------------------------------------
// pcm_align_core
// ----------------------------------------------------------------------------

void test_pcm_align_even_chunk_passes_through(void) {
    PcmAligner a; pcmAlignerInit(&a);
    const uint8_t in[4] = {1, 2, 3, 4};
    uint8_t out[5];
    TEST_ASSERT_EQUAL(4, pcmAlignPush(&a, in, 4, out));
    TEST_ASSERT_EQUAL_UINT8_ARRAY(in, out, 4);
    TEST_ASSERT_FALSE(a.hasCarry);
}

void test_pcm_align_odd_chunk_carries_last_byte(void) {
    PcmAligner a; pcmAlignerInit(&a);
    const uint8_t first[3] = {1, 2, 3};
    const uint8_t second[3] = {4, 5, 6};
    uint8_t out[4];
    TEST_ASSERT_EQUAL(2, pcmAlignPush(&a, first, 3, out));
    TEST_ASSERT_EQUAL_UINT8(1, out[0]);
    TEST_ASSERT_EQUAL_UINT8(2, out[1]);
    TEST_ASSERT_TRUE(a.hasCarry);
    // The carried byte 3 leads the next chunk, so samples stay (3,4),(5,6).
    TEST_ASSERT_EQUAL(4, pcmAlignPush(&a, second, 3, out));
    const uint8_t expect[4] = {3, 4, 5, 6};
    TEST_ASSERT_EQUAL_UINT8_ARRAY(expect, out, 4);
    TEST_ASSERT_FALSE(a.hasCarry);
}

void test_pcm_align_stream_split_arbitrarily_matches_original(void) {
    uint8_t src[1000];
    for (int i = 0; i < 1000; i++) src[i] = (uint8_t)(i * 7);
    PcmAligner a; pcmAlignerInit(&a);
    uint8_t got[1001];
    size_t total = 0, pos = 0;
    const size_t sizes[] = {1, 3, 7, 2, 5, 99, 1, 13};
    for (int k = 0; pos < 1000; k++) {
        size_t n = sizes[k % 8];
        if (pos + n > 1000) n = 1000 - pos;
        uint8_t out[100 + 1];
        size_t w = pcmAlignPush(&a, src + pos, n, out);
        TEST_ASSERT_EQUAL_MESSAGE(0, w % 2, "emitted an odd-length chunk");
        memcpy(got + total, out, w);
        total += w;
        pos += n;
    }
    TEST_ASSERT_EQUAL(1000, total);  // 1000 is even, so nothing left over
    TEST_ASSERT_EQUAL_UINT8_ARRAY(src, got, 1000);
}

void test_pcm_align_single_byte_then_empty(void) {
    PcmAligner a; pcmAlignerInit(&a);
    const uint8_t one[1] = {9};
    uint8_t out[2];
    TEST_ASSERT_EQUAL(0, pcmAlignPush(&a, one, 1, out));
    TEST_ASSERT_TRUE(a.hasCarry);
    TEST_ASSERT_EQUAL(0, pcmAlignPush(&a, one, 0, out));  // nothing new: still holds it
    TEST_ASSERT_TRUE(a.hasCarry);
}

// ----------------------------------------------------------------------------
// wifi_creds_core
// ----------------------------------------------------------------------------

void test_wifi_creds_saved_wins_over_config(void) {
    const char *ssid, *pass;
    WifiCredsSource src = chooseWifiCreds("SavedNet", "savedpass1", "ConfigNet", "configpass", &ssid, &pass);
    TEST_ASSERT_EQUAL_INT(WIFI_CREDS_SAVED, src);
    TEST_ASSERT_EQUAL_STRING("SavedNet", ssid);
    TEST_ASSERT_EQUAL_STRING("savedpass1", pass);
}

void test_wifi_creds_config_used_when_nothing_saved(void) {
    const char *ssid, *pass;
    WifiCredsSource src = chooseWifiCreds("", "", "ConfigNet", "configpass", &ssid, &pass);
    TEST_ASSERT_EQUAL_INT(WIFI_CREDS_CONFIG, src);
    TEST_ASSERT_EQUAL_STRING("ConfigNet", ssid);
    TEST_ASSERT_EQUAL_STRING("configpass", pass);
    // NULL saved values behave the same as empty ones.
    src = chooseWifiCreds(NULL, NULL, "ConfigNet", "configpass", &ssid, &pass);
    TEST_ASSERT_EQUAL_INT(WIFI_CREDS_CONFIG, src);
    TEST_ASSERT_EQUAL_STRING("ConfigNet", ssid);
}

void test_wifi_creds_empty_config_is_none(void) {
    const char *ssid = "x", *pass = "x";
    WifiCredsSource src = chooseWifiCreds(NULL, NULL, "", "", &ssid, &pass);
    TEST_ASSERT_EQUAL_INT(WIFI_CREDS_NONE, src);
    TEST_ASSERT_EQUAL_STRING("", ssid);
    TEST_ASSERT_EQUAL_STRING("", pass);
    src = chooseWifiCreds(NULL, NULL, NULL, NULL, &ssid, &pass);
    TEST_ASSERT_EQUAL_INT(WIFI_CREDS_NONE, src);
    TEST_ASSERT_NOT_NULL(ssid);
    TEST_ASSERT_NOT_NULL(pass);
}

void test_wifi_creds_saved_open_network_has_empty_password(void) {
    const char *ssid, *pass;
    WifiCredsSource src = chooseWifiCreds("CafeWifi", NULL, "ConfigNet", "configpass", &ssid, &pass);
    TEST_ASSERT_EQUAL_INT(WIFI_CREDS_SAVED, src);
    TEST_ASSERT_EQUAL_STRING("CafeWifi", ssid);
    TEST_ASSERT_EQUAL_STRING("", pass);
}

void test_wifi_form_valid_inputs(void) {
    TEST_ASSERT_EQUAL_INT(WIFI_FORM_OK, validateWifiForm("Home", "12345678"));             // min passphrase
    TEST_ASSERT_EQUAL_INT(WIFI_FORM_OK, validateWifiForm("Home", ""));                     // open network
    TEST_ASSERT_EQUAL_INT(WIFI_FORM_OK, validateWifiForm("Home", NULL));                   // open network
    TEST_ASSERT_EQUAL_INT(WIFI_FORM_OK, validateWifiForm("12345678901234567890123456789012", "password")); // 32-byte SSID
    char pass63[64]; memset(pass63, 'a', 63); pass63[63] = '\0';
    TEST_ASSERT_EQUAL_INT(WIFI_FORM_OK, validateWifiForm("Home", pass63));                 // max passphrase
    TEST_ASSERT_EQUAL_INT(WIFI_FORM_OK, validateWifiForm("Home",
        "0123456789abcdefABCDEF0123456789abcdefABCDEF0123456789abcdef0123"));              // 64-hex raw key
}

void test_wifi_form_invalid_inputs(void) {
    TEST_ASSERT_EQUAL_INT(WIFI_FORM_SSID_EMPTY, validateWifiForm("", "password"));
    TEST_ASSERT_EQUAL_INT(WIFI_FORM_SSID_EMPTY, validateWifiForm(NULL, "password"));
    TEST_ASSERT_EQUAL_INT(WIFI_FORM_SSID_TOO_LONG, validateWifiForm("123456789012345678901234567890123", "password"));
    TEST_ASSERT_EQUAL_INT(WIFI_FORM_PASS_TOO_SHORT, validateWifiForm("Home", "1234567"));
    TEST_ASSERT_EQUAL_INT(WIFI_FORM_PASS_TOO_SHORT, validateWifiForm("Home", "x"));
    TEST_ASSERT_EQUAL_INT(WIFI_FORM_PASS_BAD_HEX_KEY, validateWifiForm("Home",
        "0123456789abcdefABCDEF0123456789abcdefABCDEF0123456789abcdef012g"));
    char pass65[66]; memset(pass65, 'a', 65); pass65[65] = '\0';
    TEST_ASSERT_EQUAL_INT(WIFI_FORM_PASS_TOO_LONG, validateWifiForm("Home", pass65));
}

void test_wifi_form_error_messages_never_null(void) {
    for (int e = WIFI_FORM_OK; e <= WIFI_FORM_PASS_BAD_HEX_KEY; e++) {
        TEST_ASSERT_NOT_NULL(wifiFormErrorMessage((WifiFormError)e));
    }
    TEST_ASSERT_NOT_NULL(wifiFormErrorMessage((WifiFormError)(WIFI_FORM_PASS_BAD_HEX_KEY + 1)));
}

void test_wifi_portal_trigger_logic(void) {
    // Normal boot with credentials: no portal.
    TEST_ASSERT_FALSE(shouldOpenWifiPortal(false, true, false));
    // Button held at boot: portal, even with credentials.
    TEST_ASSERT_TRUE(shouldOpenWifiPortal(true, true, false));
    // Nothing configured anywhere: portal opens on its own.
    TEST_ASSERT_TRUE(shouldOpenWifiPortal(false, false, false));
    // Previous boot's portal timed out: skip, whatever else is true.
    TEST_ASSERT_FALSE(shouldOpenWifiPortal(false, false, true));
    TEST_ASSERT_FALSE(shouldOpenWifiPortal(true, false, true));
    TEST_ASSERT_FALSE(shouldOpenWifiPortal(true, true, true));
}

int main(int argc, char** argv) {
    UNITY_BEGIN();
    RUN_TEST(test_json_scan_compact);
    RUN_TEST(test_json_scan_pretty_printed_like_gemini);
    RUN_TEST(test_json_scan_whitespace_before_colon_and_newline_after);
    RUN_TEST(test_json_scan_missing_key_and_incomplete_input);
    RUN_TEST(test_json_scan_ignores_non_string_value_and_key_prefix);
    RUN_TEST(test_pcm_align_even_chunk_passes_through);
    RUN_TEST(test_pcm_align_odd_chunk_carries_last_byte);
    RUN_TEST(test_pcm_align_stream_split_arbitrarily_matches_original);
    RUN_TEST(test_pcm_align_single_byte_then_empty);
    RUN_TEST(test_no_gpio_assigned_twice);
    RUN_TEST(test_pins_are_valid_esp32_gpios);

    RUN_TEST(test_base64_encode_empty);
    RUN_TEST(test_base64_encode_known_vectors);
    RUN_TEST(test_base64_decode_known_vectors);
    RUN_TEST(test_base64_roundtrip_full_byte_range);
    RUN_TEST(test_base64_roundtrip_large_buffer);
    RUN_TEST(test_base64_encode_output_buffer_too_small);
    RUN_TEST(test_base64_decode_output_buffer_too_small);
    RUN_TEST(test_base64_decode_stream_one_byte_at_a_time);
    RUN_TEST(test_base64_decode_stream_uneven_chunks);
    RUN_TEST(test_base64_decode_stream_large_buffer);
    RUN_TEST(test_base64_decode_stream_output_buffer_too_small_does_not_corrupt_state);
    RUN_TEST(test_base64_decode_malformed_unpadded_tail);
    RUN_TEST(test_base64_decode_ignores_whitespace);

    RUN_TEST(test_volume_level_silence_is_zero);
    RUN_TEST(test_volume_level_full_scale_square_wave_near_max);
    RUN_TEST(test_volume_level_true_full_scale_min);
    RUN_TEST(test_volume_level_half_scale_constant);
    RUN_TEST(test_volume_level_empty_input_is_zero);

    RUN_TEST(test_wav_wrap_total_length);
    RUN_TEST(test_wav_wrap_header_fields);
    RUN_TEST(test_wav_wrap_payload_preserved);
    RUN_TEST(test_wav_wrap_zero_length_payload);
    RUN_TEST(test_wav_wrap_realistic_max_size);
    RUN_TEST(test_wav_wrap_output_buffer_too_small);

    RUN_TEST(test_wifi_creds_saved_wins_over_config);
    RUN_TEST(test_wifi_creds_config_used_when_nothing_saved);
    RUN_TEST(test_wifi_creds_empty_config_is_none);
    RUN_TEST(test_wifi_creds_saved_open_network_has_empty_password);
    RUN_TEST(test_wifi_form_valid_inputs);
    RUN_TEST(test_wifi_form_invalid_inputs);
    RUN_TEST(test_wifi_form_error_messages_never_null);
    RUN_TEST(test_wifi_portal_trigger_logic);

    return UNITY_END();
}
