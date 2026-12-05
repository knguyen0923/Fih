#include "gemini.h"
#include "config.h"
#include "base64_core.h"
#include "json_scan_core.h"
#include "pcm_align_core.h"
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <Stream.h>
#include <ArduinoJson.h>

// All Gemini generateContent calls hit the same host, differing only by which
// model name follows it (see config.h for GEMINI_TEXT_MODEL/GEMINI_TTS_MODEL).
static const char* GEMINI_HOST = "https://generativelanguage.googleapis.com/v1beta/models/";

// Fixed instruction sent alongside the recorded audio in understandSpeech().
// This is deliberately a plain, punctuation-free literal we control ourselves
// (as opposed to user-generated text), so it's safe to splice directly into a
// hand-built JSON string without worrying about characters that would need
// escaping.
static const char* SPEECH_PROMPT = "Respond conversationally and briefly to this spoken question.";

// How long to wait before retrying once after an HTTP 429 (rate limited)
// response. A single fixed-delay retry is enough for a personal device that
// isn't hammering the API constantly — see the free-tier notes in the README.
static const unsigned long RETRY_DELAY_MS = 2000;

// Finds `"key":"..."` inside a JSON response string and extracts the raw
// (still-escaped) text between the quotes, without doing a full JSON parse.
//
// Used to pull the small `mimeType` field out of the (bounded) head of the
// TTS response -- see streamTtsResponse() below. Base64 text is guaranteed to
// only ever contain [A-Za-z0-9+/=] -- there's nothing in it that JSON would
// ever need to escape -- so this substring approach is also how the (much
// larger) `data` field is located, just via a streaming scan instead of this
// whole-string helper.
static bool extractJsonStringField(const String& json, const char* key, String& out) {
    // Tolerates whitespace around the colon -- Gemini pretty-prints its
    // responses ("mimeType": "..."), so an exact `"key":"` search misses.
    size_t startIdx;
    if (!jsonFindStringValueStart(json.c_str(), json.length(), key, &startIdx)) return false;
    int start = (int)startIdx;

    // Scan forward to the closing quote, skipping over any escaped character
    // (a backslash followed by anything) so an escaped quote inside the value
    // doesn't get mistaken for the end of the string.
    int end = start;
    while (end < (int)json.length()) {
        if (json[end] == '\\') { end += 2; continue; }
        if (json[end] == '"') break;
        end++;
    }
    if (end >= (int)json.length()) return false; // ran off the end without finding a closing quote

    out = json.substring(start, end);
    return true;
}

// Shared HTTP plumbing for small-body calls: opens a TLS connection, POSTs
// the given JSON body with the API key attached, and returns the raw response
// body as text. Retries once on a 429 (rate limit) response.
//
// Only used where both the request and response are small enough to hold
// in memory whole (textOnlyQuery(); understandSpeech()'s much larger audio
// upload uses postStreamed() below instead, and synthesizeSpeech()'s much
// larger audio response is read incrementally via its own HTTPClient call --
// see streamTtsResponse()).
// Builds the request URL for a given model -- every call site hits the same
// generateContent endpoint, differing only by which model name goes in.
static String geminiUrl(const char* model) {
    return String(GEMINI_HOST) + model + ":generateContent";
}

// Opens a TLS connection and attaches the headers every Gemini request needs
// (content type + API key). Shared by postJson(), postStreamed(), and
// synthesizeSpeech()'s own request loop -- factored out since it's identical
// across all three (unlike the send/response handling just after it, which
// differs enough between a String body, a streamed Stream body, and a
// response that has to stay open for streaming that forcing those into one
// shared function would need more indirection than it'd save). `client` and
// `https` are caller-owned (not returned by value) since `https.begin()`
// keeps a reference to `client` that must outlive it.
static bool beginGeminiRequest(WiFiClientSecure& client, HTTPClient& https, const String& url) {
    // setInsecure() skips TLS certificate validation entirely. This is a
    // deliberate simplicity tradeoff acceptable for a personal device (see
    // the security notes in the README) -- swap in a pinned Google root CA
    // here instead if you want stricter validation.
    client.setInsecure();
    if (!https.begin(client, url)) return false;
    https.addHeader("Content-Type", "application/json");
    // The API key travels as a request header rather than a URL query
    // parameter -- both are accepted by Gemini's API, but the header form
    // keeps the key out of any request logging that only captures URLs.
    https.addHeader("x-goog-api-key", GEMINI_API_KEY);
    // HTTPClient's default response timeout is ~5s, too short here: TTS
    // generateContent isn't streamed server-side, so Gemini sends nothing
    // until the whole reply audio is generated, and audio understanding can
    // be slow too. A timeout (HTTP -11) isn't retried by
    // shouldRetryGeminiRequest(), so it would just fail the interaction.
    https.setConnectTimeout(10000);
    https.setTimeout(30000);
    return true;
}

// Common handling for whatever an attempt's HTTP response code was, shared by
// postJson(), postStreamed(), and synthesizeSpeech(). Assumes the caller
// already handled `code == 200` itself (that's the one case whose next step
// differs per caller: a String response, vs. a stream handed to
// streamTtsResponse()) and already called https.end() before this runs.
// Returns true if the caller should retry (this function has already
// delayed accordingly) -- false means give up (this function has already
// logged why).
static bool shouldRetryGeminiRequest(int code, int attempt) {
    if (code == 429 && attempt == 0) {
        delay(RETRY_DELAY_MS);
        return true; // caller loops to its second and final attempt
    }
    Serial.printf("Gemini request failed, HTTP %d\n", code);
    return false;
}

// Prints the first part of an error response's body (Gemini puts the real
// reason there: bad model name, quota, invalid key, bad request shape) --
// the bare HTTP status alone isn't enough to tell those apart. Must be called
// before https.end(). Error bodies are small, so reading one into a String is
// safe here. The body never contains the API key.
static void logGeminiErrorBody(HTTPClient& https) {
    String body = https.getString();
    if (body.length() > 400) body = body.substring(0, 400) + "...";
    Serial.printf("Gemini error body: %s\n", body.c_str());
}

static bool postJson(const String& url, const String& body, String& responseOut) {
    for (int attempt = 0; attempt < 2; attempt++) {
        WiFiClientSecure client;
        HTTPClient https;
        if (!beginGeminiRequest(client, https, url)) return false;

        int code = https.POST((uint8_t*)body.c_str(), body.length());
        if (code == 200) {
            responseOut = https.getString();
            https.end();
            return true;
        }
        logGeminiErrorBody(https);
        https.end();

        if (!shouldRetryGeminiRequest(code, attempt)) return false;
    }
    return false;
}

// ============================================================================
// Streaming upload body for understandSpeech()
// ============================================================================
//
// A read-only Arduino Stream that lazily base64-encodes a WAV buffer as it's
// read, so HTTPClient's streaming-body upload (sendRequest(type, Stream*,
// size)) never needs the ~1.3x-larger encoded copy of it in memory at once --
// this board has no PSRAM to spare for that. Serves three segments in order:
//   [prefix literal]  [base64(wavData)]  [suffix literal]
// The prefix/suffix are small JSON literals the caller already fully built;
// wavData's length is known upfront (recording already finished by the time
// understandSpeech() is called), so the total served length -- and therefore
// an exact Content-Length -- can be computed without ever encoding it all at
// once.
class Base64AudioBodyStream : public Stream {
public:
    Base64AudioBodyStream(const char* prefix, size_t prefixLen,
                           const uint8_t* wavData, size_t wavLen,
                           const char* suffix, size_t suffixLen)
        : _prefix(prefix), _prefixLen(prefixLen),
          _wavData(wavData), _wavLen(wavLen),
          _suffix(suffix), _suffixLen(suffixLen) {
        _totalLen = prefixLen + base64EncodedLen(wavLen) + suffixLen;
        reset();
    }

    size_t totalLength() const { return _totalLen; }

    // Rewinds back to the start -- needed if a request has to be retried
    // (e.g. after a 429) since the stream is consumed by the first attempt.
    void reset() {
        _prefixPos = 0;
        _wavPos = 0;
        _suffixPos = 0;
        _stageLen = 0;
        _stageOff = 0;
        _remaining = _totalLen;
    }

    int available() override { return (int)_remaining; }
    int peek() override { return -1; } // not needed by HTTPClient's streamed-upload path
    int read() override {
        uint8_t b;
        return readBytes(&b, 1) == 1 ? (int)b : -1;
    }
    size_t write(uint8_t) override { return 0; } // read-only stream, never written to

    // HTTPClient's streamed upload calls readBytes() in reasonably large
    // chunks -- this is the path that actually matters for throughput; read()
    // above only exists to satisfy Stream's interface.
    size_t readBytes(uint8_t* buf, size_t len) override {
        size_t written = 0;
        while (written < len && _remaining > 0) {
            if (_prefixPos < _prefixLen) {
                size_t chunk = min(len - written, _prefixLen - _prefixPos);
                memcpy(buf + written, _prefix + _prefixPos, chunk);
                _prefixPos += chunk; written += chunk; _remaining -= chunk;
                continue;
            }
            if (_wavPos < _wavLen || _stageOff < _stageLen) {
                // Refill the encoded staging buffer from a fixed 768-byte
                // (multiple-of-3) raw chunk whenever it's been fully drained
                // -- 768/3 divides evenly, so each refill encodes with no
                // leftover bits to carry, regardless of how small the
                // caller's requested `len` is.
                if (_stageOff >= _stageLen) {
                    size_t rawChunk = min((size_t)RAW_CHUNK, _wavLen - _wavPos);
                    _stageLen = base64EncodeCore(_wavData + _wavPos, rawChunk, _stage, STAGE_CAP);
                    _wavPos += rawChunk;
                    _stageOff = 0;
                }
                size_t chunk = min(len - written, _stageLen - _stageOff);
                memcpy(buf + written, _stage + _stageOff, chunk);
                _stageOff += chunk; written += chunk; _remaining -= chunk;
                continue;
            }
            if (_suffixPos < _suffixLen) {
                size_t chunk = min(len - written, _suffixLen - _suffixPos);
                memcpy(buf + written, _suffix + _suffixPos, chunk);
                _suffixPos += chunk; written += chunk; _remaining -= chunk;
                continue;
            }
            break; // nothing left in any segment
        }
        return written;
    }

private:
    static const size_t RAW_CHUNK = 768;  // multiple of 3 -- encodes with no leftover bits
    static const size_t STAGE_CAP = 1024; // base64EncodedLen(RAW_CHUNK)

    const char* _prefix; size_t _prefixLen, _prefixPos;
    const uint8_t* _wavData; size_t _wavLen, _wavPos;
    const char* _suffix; size_t _suffixLen, _suffixPos;
    char _stage[STAGE_CAP]; size_t _stageLen, _stageOff;
    size_t _totalLen, _remaining;
};

// Same TLS/retry plumbing as postJson(), but sends a pre-sized Stream body
// instead of a String -- see Base64AudioBodyStream above.
static bool postStreamed(const String& url, Base64AudioBodyStream& body, String& responseOut) {
    for (int attempt = 0; attempt < 2; attempt++) {
        WiFiClientSecure client;
        HTTPClient https;
        if (!beginGeminiRequest(client, https, url)) return false;

        int code = https.sendRequest("POST", &body, body.totalLength());
        if (code == 200) {
            responseOut = https.getString();
            https.end();
            return true;
        }
        logGeminiErrorBody(https);
        https.end();

        if (!shouldRetryGeminiRequest(code, attempt)) return false;
        body.reset(); // rewind the stream -- the first attempt consumed it
    }
    return false;
}

// Pulls the reply text out of a generateContent JSON response, shared by
// understandSpeech() and textOnlyQuery() -- both hit the same text-model
// endpoint and get back the identical response shape:
//   { "candidates": [ { "content": { "parts": [ { "text": "..." } ] } } ] }
// A full ArduinoJson parse (rather than a manual string search) is cheap
// here since the response is small (bounded by GEMINI_MAX_OUTPUT_TOKENS),
// and gets correct handling of any escaped characters in Gemini's
// natural-language reply (quotes, newlines, unicode, etc.).
static bool extractGeminiReplyText(const String& response, String& replyTextOut) {
    JsonDocument doc;
    DeserializationError err = deserializeJson(doc, response);
    if (err) {
        Serial.printf("Failed to parse Gemini response: %s\n", err.c_str());
        return false;
    }
    const char* text = doc["candidates"][0]["content"]["parts"][0]["text"];
    if (!text) {
        // HTTP 200 but no reply text: blocked by safety filters, cut off
        // (finishReason MAX_TOKENS), or an unexpected shape. Log what came back.
        String shown = response.length() > 400 ? response.substring(0, 400) + "..." : response;
        Serial.printf("Gemini response had no reply text: %s\n", shown.c_str());
        return false;
    }
    replyTextOut = text;
    return true;
}

bool understandSpeech(const uint8_t* wavData, size_t wavLen, String& replyTextOut) {
    // Request body is built as prefix/suffix literals around the audio,
    // rather than one big concatenated string -- Base64AudioBodyStream
    // streams the (large) base64-encoded audio between them directly to the
    // socket, so the encoded copy of it never exists in memory all at once.
    //
    // Gemini's REST JSON uses camelCase field names (inlineData, mimeType),
    // not snake_case -- worth calling out since a lot of other Google API
    // documentation defaults to snake_case.
    String prefix = "{\"contents\":[{\"parts\":[{\"text\":\"";
    prefix += SPEECH_PROMPT;
    prefix += "\"},{\"inlineData\":{\"mimeType\":\"audio/wav\",\"data\":\"";

    String suffix = "\"}}]}],\"generationConfig\":{\"maxOutputTokens\":";
    suffix += String(GEMINI_MAX_OUTPUT_TOKENS);
    suffix += "}}";

    Base64AudioBodyStream body(prefix.c_str(), prefix.length(), wavData, wavLen, suffix.c_str(), suffix.length());

    String response;
    if (!postStreamed(geminiUrl(GEMINI_TEXT_MODEL), body, response)) return false;
    return extractGeminiReplyText(response, replyTextOut);
}

bool textOnlyQuery(const String& prompt, String& replyTextOut) {
    // Same shape as understandSpeech()'s request, just without the inlineData
    // audio part. Built via ArduinoJson (rather than hand-concatenated like
    // understandSpeech()'s body) since `prompt` here is arbitrary text that
    // may need JSON escaping, and this path is only used for one-off manual
    // testing where the extra safety margin costs nothing.
    JsonDocument doc;
    JsonArray contents = doc["contents"].to<JsonArray>();
    JsonObject content0 = contents.add<JsonObject>();
    JsonArray parts = content0["parts"].to<JsonArray>();
    parts.add<JsonObject>()["text"] = prompt;

    String body;
    serializeJson(doc, body);

    String response;
    if (!postJson(geminiUrl(GEMINI_TEXT_MODEL), body, response)) return false;
    return extractGeminiReplyText(response, replyTextOut);
}

// Feeds base64 text into the streaming decoder up to (but not including) the
// first quote -- base64 text never contains '"' or '\', so a bare quote
// always marks the end of the JSON string field it's inside, with no need to
// handle escaping the way extractJsonStringField() does for arbitrary text.
// Returns true if that closing quote was found in this call (i.e. the `data`
// field is now fully consumed).
static bool feedBase64UntilQuote(Base64DecodeStream* decodeState, PcmAligner* aligner,
                                  const char* data, size_t len,
                                  void (*onPcmChunk)(const uint8_t*, size_t)) {
    size_t i = 0;
    while (i < len && data[i] != '"') i++;

    if (i > 0) {
        uint8_t pcmScratch[400]; // room for base64DecodedLen() of one read's worth of input (<= 512 chars)
        size_t outLen = base64DecodeStreamUpdate(decodeState, data, i, pcmScratch, sizeof(pcmScratch));
        // Network reads split the stream at arbitrary bytes, so outLen can be
        // odd; playback only consumes whole 16-bit samples, so carry a stray
        // byte over to the next call instead of handing it on (see
        // pcm_align_core.h).
        uint8_t aligned[sizeof(pcmScratch) + 1];
        size_t alignedLen = pcmAlignPush(aligner, pcmScratch, outLen, aligned);
        if (alignedLen > 0) onPcmChunk(aligned, alignedLen);
    }
    return i < len;
}

// How long streamTtsResponse() will wait, in total, for Gemini to finish
// sending the TTS reply body before giving up -- measured as elapsed time
// since the call started (millis() - callStart, the same overflow-safe
// pattern waitForWiFi() in main.cpp uses, correct even across millis()'s
// ~49-day wraparound). Deliberately NOT enforced via WiFiClientSecure's own
// per-character read timeout (HTTPClient applies its own TCP timeout to the
// stream -- 30s here, set in beginGeminiRequest() -- not Stream::setTimeout()'s
// default; see Stream::timedRead()):
// that timeout resets on every single byte, so it can't express "give up
// after 20s total" -- only readWithDeadline() below, by polling
// stream.available() itself instead of trusting a blocking library read to
// return in time, can actually make this deadline hold for a single call
// the way it's meant to.
static const unsigned long TTS_STREAM_TIMEOUT_MS = 20000;

// Reads up to `len` bytes into `out` from `stream`, waiting only while less
// than TTS_STREAM_TIMEOUT_MS has elapsed since `callStart`. Only reads bytes
// already confirmed present via stream.available() -- never calls
// Stream::readBytes()/timedRead() while nothing is available -- so a single
// call can't itself block for anywhere near as long as the stream's own
// internal timeout could stall for; that's what makes the deadline actually
// enforceable per-call rather than merely best-effort between calls (a real
// bug in an earlier version of this code). Returns the number of bytes
// read; 0 means the deadline passed or the connection dropped before
// anything arrived.
static size_t readWithDeadline(WiFiClient& stream, uint8_t* out, size_t len, unsigned long callStart) {
    while (millis() - callStart < TTS_STREAM_TIMEOUT_MS) {
        // available() returns int and is negative on a TLS error/close_notify
        // (confirmed against WiFiClientSecure's data_to_read()) -- comparing
        // as int first, before ever handing the value to readBytes()/min(),
        // is required so a negative reading can't wrap into a huge size_t
        // and defeat the whole point of this function (never calling
        // readBytes() while nothing is actually available).
        int avail = stream.available();
        if (avail > 0) {
            return stream.readBytes(out, min((size_t)avail, len));
        }
        if (avail < 0 || !stream.connected()) return 0;
        delay(2); // brief yield while waiting for more bytes, not a busy-spin
    }
    return 0;
}

// Reads one HTTP chunk-size line ("<hex digits>[;ext]\r\n", per RFC 7230)
// from `stream`, one byte at a time via readWithDeadline(). Byte-at-a-time
// is deliberate: the previous version of this used
// Stream::readStringUntil('\n'), which internally retries a per-character
// timedRead() and gives up returning whatever's accumulated so far either
// when '\n' arrives OR when that per-character wait times out -- the two
// cases are indistinguishable from the caller's side. A chunk-size line
// split across a slow TLS read could therefore get misread as a shorter,
// wrong size instead of correctly waiting for the rest of it. Reading (and
// checking for '\n') one byte at a time removes that ambiguity entirely.
// Returns the parsed chunk size, or -1 if the deadline passed, the
// connection dropped, or the line was implausibly long for a real chunk-size
// line (protocol violation -- bail rather than let it overflow `buf`).
static int32_t readChunkSizeLine(WiFiClient& stream, unsigned long callStart) {
    char buf[16];
    size_t len = 0;
    while (true) {
        uint8_t c;
        if (readWithDeadline(stream, &c, 1, callStart) != 1) return -1;
        if (c == '\n') break;
        if (c == '\r') continue; // drop CR, keep waiting for LF
        if (len >= sizeof(buf) - 1) return -1;
        buf[len++] = (char)c;
    }
    buf[len] = '\0';
    // Chunk extensions ("<size>;ext=value") aren't sent by anything this
    // firmware talks to, but strtol() naturally stops at the first
    // non-hex-digit character (';' included), so they're harmless if ever present.
    return (int32_t)strtol(buf, nullptr, 16);
}

// Tracks state for stripping HTTP chunked-transfer-encoding framing
// ("<hex-size>\r\n<data>\r\n", repeated, ended by a zero-size chunk) off a
// raw response stream. HTTPClient::getStream() hands back the transport
// socket completely unprocessed -- only HTTPClient's own writeToStream()/
// getString() do dechunking internally, and neither is used here: both make
// a single library-internal blocking call per chunk with no way to
// interleave a deadline check partway through, which would silently bring
// back the exact "can't actually enforce TTS_STREAM_TIMEOUT_MS" problem
// readWithDeadline() above exists to avoid. Left unstripped, chunk-size hex
// digits and CRLF framing would get scanned as if they were response bytes:
// at best that desyncs the "data" needle search below, and at worst --
// since hex digits are themselves valid base64 characters -- any that land
// inside the audio payload get silently decoded as bogus PCM instead of
// being recognized as framing, corrupting playback.
struct ChunkedReadState {
    bool chunked;
    uint32_t chunkRemaining;
    bool ended;
};

// Reads up to `len` bytes of actual response payload from `stream` into
// `out`, transparently stripping chunk framing when `state->chunked` is
// set, with every read bounded by TTS_STREAM_TIMEOUT_MS (via
// readWithDeadline()/readChunkSizeLine() above). Returns 0 if the deadline
// passed, the connection dropped, or a chunked body's terminating
// zero-size chunk has been seen (state->ended is then left true so the
// caller can tell "give up" apart from "try again").
static size_t readDechunked(WiFiClient& stream, ChunkedReadState* state, uint8_t* out, size_t len, unsigned long callStart) {
    if (!state->chunked) {
        return readWithDeadline(stream, out, len, callStart);
    }
    if (state->ended) return 0;
    if (state->chunkRemaining == 0) {
        int32_t size = readChunkSizeLine(stream, callStart);
        if (size < 0) return 0; // timed out, disconnected, or a malformed line -- caller's outer loop decides what to do
        state->chunkRemaining = (uint32_t)size;
        if (state->chunkRemaining == 0) {
            state->ended = true;
            return 0;
        }
    }
    size_t want = min((size_t)state->chunkRemaining, len);
    size_t n = readWithDeadline(stream, out, want, callStart);
    state->chunkRemaining -= n;
    if (n > 0 && state->chunkRemaining == 0) {
        // Trailing CRLF after this chunk's data -- read one byte at a time
        // (the previous version used a single readBytes(...,2) call, which
        // blocks internally with no deadline of its own) instead of one
        // blocking 2-byte read. Each call's own return value is discarded:
        // if the deadline or a disconnect cuts a read short here, the next
        // readChunkSizeLine() call shares the same callStart, so it will
        // itself immediately return -1 (deadline already passed, or
        // stream.connected() now false) rather than misparsing a stray
        // '\r'/'\n' as part of a chunk-size line -- the caller's outer loop
        // then correctly treats that as "give up", not silent corruption.
        uint8_t discard;
        readWithDeadline(stream, &discard, 1, callStart);
        readWithDeadline(stream, &discard, 1, callStart);
    }
    return n;
}

// Reads Gemini's TTS response incrementally instead of buffering the whole
// (potentially hundreds-of-KB) body first -- this board has no PSRAM to hold
// a reply-sized buffer in. Response shape:
//   { "candidates": [ { "content": { "parts": [ { "inlineData": {
//       "mimeType": "...", "data": "BASE64..." } } ] } } ] }
// (Gemini pretty-prints it, so expect `"data": "..."` -- whitespace after the
// colon; see json_scan_core.h.) Everything before "data" is small, fixed JSON metadata, so it's accumulated
// into a bounded head buffer (cheap to re-scan for the marker on every read);
// once "data" is found, its base64 text -- the large part -- is decoded and
// handed to onPcmChunk() a chunk at a time as it streams in.
static bool streamTtsResponse(HTTPClient& https, void (*onPcmChunk)(const uint8_t*, size_t)) {
    WiFiClient& stream = https.getStream();
    // Gemini sends either a Content-Length header or chunked encoding, never
    // both -- no Content-Length (getSize() < 0) means chunked. This response
    // is large and dynamically generated, exactly the case chunked encoding
    // exists for, so it's worth handling rather than assuming Content-Length.
    ChunkedReadState chunkState{ https.getSize() < 0, 0, false };

    static const size_t HEAD_CAP = 1024;
    char head[HEAD_CAP];
    size_t headLen = 0;
    int dataStart = -1;

    uint8_t readBuf[512];
    unsigned long callStart = millis();

    while (headLen < HEAD_CAP && dataStart < 0) {
        if (millis() - callStart > TTS_STREAM_TIMEOUT_MS) {
            Serial.println("TTS response: timed out waiting for \"data\" field");
            return false;
        }
        size_t want = min(sizeof(readBuf), HEAD_CAP - headLen);
        size_t n = readDechunked(stream, &chunkState, readBuf, want, callStart);
        if (n == 0) {
            // chunkState.ended means the body is over (chunked body's final
            // zero-size chunk already seen) -- without this check, a
            // chunked response that ends before ever containing "data"
            // would sit here retrying (stream.connected() can stay true on
            // a kept-alive connection) until the deadline above, instead of
            // failing immediately once it's clear there's nothing more to read.
            if ((!stream.connected() && !stream.available()) || chunkState.ended) break;
            continue;
        }
        memcpy(head + headLen, readBuf, n);
        headLen += n;

        // Re-scanned on every read: the key may arrive split across reads,
        // and the opening quote may not have arrived yet (whitespace after
        // the colon), in which case this just returns false until it does.
        size_t valueStart;
        if (jsonFindStringValueStart(head, headLen, "data", &valueStart)) {
            dataStart = (int)valueStart;
        }
    }

    if (dataStart < 0) {
        Serial.println("TTS response: \"data\" field not found");
        return false;
    }

    // Logged so the actual returned format can be spot-checked (see README)
    // against what audioPlayFromBuffer() assumes (raw 16-bit/24kHz/mono PCM,
    // no WAV wrapper) rather than only trusting that assumption blindly.
    String headStr(head, headLen);
    String mimeType;
    if (extractJsonStringField(headStr, "mimeType", mimeType)) {
        Serial.printf("TTS response mimeType: %s\n", mimeType.c_str());
    }

    Base64DecodeStream decodeState;
    base64DecodeStreamInit(&decodeState);
    PcmAligner aligner;
    pcmAlignerInit(&aligner);

    if (feedBase64UntilQuote(&decodeState, &aligner, head + dataStart, headLen - (size_t)dataStart, onPcmChunk)) {
        return true;
    }

    while (stream.connected() || stream.available()) {
        if (millis() - callStart > TTS_STREAM_TIMEOUT_MS) {
            Serial.println("TTS response: timed out mid-stream");
            return false;
        }
        size_t n = readDechunked(stream, &chunkState, readBuf, sizeof(readBuf), callStart);
        if (n == 0) {
            if (!stream.connected() || chunkState.ended) break;
            continue;
        }
        if (feedBase64UntilQuote(&decodeState, &aligner, (const char*)readBuf, n, onPcmChunk)) {
            return true;
        }
    }
    return false; // connection closed before the data field's closing quote arrived
}

bool synthesizeSpeech(const String& text, void (*onPcmChunk)(const uint8_t* pcm, size_t len)) {
    // Request shape:
    // {
    //   "contents": [{"parts": [{"text": "..."}]}],
    //   "generationConfig": {
    //     "responseModalities": ["AUDIO"],
    //     "speechConfig": {"voiceConfig": {"prebuiltVoiceConfig": {"voiceName": "..."}}}
    //   }
    // }
    // Built via ArduinoJson (not hand-concatenated) because `text` is
    // Gemini's own natural-language reply and may contain quotes or other
    // characters that need proper JSON escaping. This request body is small
    // (bounded by GEMINI_MAX_OUTPUT_TOKENS) so, unlike the response, it's
    // fine to build and send in one shot.
    JsonDocument doc;
    JsonArray contents = doc["contents"].to<JsonArray>();
    JsonObject content0 = contents.add<JsonObject>();
    JsonArray parts = content0["parts"].to<JsonArray>();
    parts.add<JsonObject>()["text"] = text;

    JsonObject genConfig = doc["generationConfig"].to<JsonObject>();
    // responseModalities tells Gemini we want audio back, not text.
    genConfig["responseModalities"].to<JsonArray>().add("AUDIO");
    genConfig["speechConfig"]["voiceConfig"]["prebuiltVoiceConfig"]["voiceName"] = GEMINI_TTS_VOICE;

    String body;
    serializeJson(doc, body);

    String url = geminiUrl(GEMINI_TTS_MODEL);

    for (int attempt = 0; attempt < 2; attempt++) {
        WiFiClientSecure client;
        HTTPClient https;
        if (!beginGeminiRequest(client, https, url)) return false;

        int code = https.POST((uint8_t*)body.c_str(), body.length());
        if (code == 200) {
            bool ok = streamTtsResponse(https, onPcmChunk);
            https.end();
            return ok;
        }
        https.end();

        if (!shouldRetryGeminiRequest(code, attempt)) return false;
    }
    return false;
}
