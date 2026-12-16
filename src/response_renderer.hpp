#ifndef RESPONSE_RENDERER_HPP
#define RESPONSE_RENDERER_HPP

#include "sse_parser.hpp"
#include "stream_display.hpp"
#include "sse_renderer.hpp"
#include "logger.hpp"
#include "json_utils.hpp"

#include <mutex>
#include <string>

#ifdef HIGH_HAVE_ZLIB
#include <zlib.h>
#endif

// Renders a proxied response (SSE or whole-body) to the terminal.
struct ResponseRenderer {
    explicit ResponseRenderer(std::mutex& print_mutex)
        : print_mutex_(print_mutex) {}

    std::mutex& print_mutex_;
    SSEParser parser;
    StreamDisplay display;   // the single renderer, shared with chat/history
    bool is_sse = false;
    bool chunked = false;     // Transfer-Encoding: chunked
    bool gzipped = false;     // Content-Encoding: gzip
    std::string raw;          // bodies buffered for parsing
    bool saw_content = false;
    // Assistant text as it streams, so Ctrl+C can still save the exchange.
    std::string captured;   // non-SSE bodies only; SSE text lives in sse_
    const std::string& answer_text() const {
        return sse_.captured().empty() ? captured : sse_.captured();
    }

    // SSE -> display + capture, shared with --watch (see sse_renderer.hpp).
    SseRenderer sse_{[this](const std::string& text, bool reasoning) {
        std::lock_guard<std::mutex> lk(print_mutex_);
        display.feed(text, reasoning);
    }};

#ifdef HIGH_HAVE_ZLIB
    z_stream zs{};
    bool z_started = false;
#endif
    std::string chunk_buf;      // pending chunked framing
    size_t chunk_remaining = 0;
    bool in_chunk_data = false;
    // The CRLF that ends a chunk has not arrived yet. It can be split across
    // reads (the data ends exactly at a chunk boundary), and parsing the
    // leftover "\r" as the next chunk's size line made the decoder give up on
    // the framing and emit the rest of the body - size lines and all - as
    // payload.
    bool awaiting_crlf = false;
    bool framing_invalid = false;   // server claimed chunked but did not frame
    // Set once the terminating (zero-length) chunk has been parsed. The relay
    // loop uses this to know a chunked response is complete instead of
    // scanning for "0\r\n\r\n" in the body, which truncated any payload that
    // happened to contain those bytes.
    bool saw_end_of_body = false;

    void begin(bool sse, bool is_chunked, bool is_gzip) {
        is_sse = sse;
        chunked = is_chunked;
        gzipped = is_gzip;
        Logger::debug("[mitm] response: sse=%d chunked=%d gzip=%d",
                      (int)sse, (int)is_chunked, (int)is_gzip);
        // Registered unconditionally: the body may turn out to be SSE even
        // when Content-Type does not say so (openresty answers with
        // application/octet-stream), and a parser without a callback
        // silently swallows everything.
        begin_sse();
    }

    // Use high's own SSE parser rather than a private copy - this is what
    // chat_controller uses, so mitm output matches a normal run exactly.
    void begin_sse() {
        parser.set_callback([this](const SSEParser::Event& ev) {
            if (sse_.feed_event(ev)) saw_content = true;
        });
    }

    void emit_text(const std::string& text) {
        if (text.empty()) return;
        saw_content = true;
        display.feed(text);
    }

    // Non-SSE bodies are only needed for display; cap what we keep so a huge
    // response cannot balloon memory (the client still gets every byte).
    void feed(const char* data, size_t n) {
        // Layering matters: transport framing first (chunked), then content
        // encoding (gzip), then the SSE parser. Feeding chunk headers into
        // inflate corrupts everything downstream.
        // Transport decoding first - chunked/gzip apply whatever the body
        // turns out to be. Gating these on is_sse meant a chunked JSON reply
        // kept its framing and never parsed.
        if (chunked && !framing_invalid) {
            feed_chunked(data, n);
            return;
        }
#ifdef HIGH_HAVE_ZLIB
        if (gzipped) {
            feed_gzip(data, n);
            return;
        }
#endif
        emit_payload(data, n);
    }

    // Route decoded payload bytes to the right consumer.
    //
    // Content-Type is not trustworthy here: openresty/nginx in front of
    // llama.cpp answers with "application/octet-stream" even for a streamed
    // SSE reply. Sniffing the body itself is what makes streaming work
    // through such a proxy - trusting the header meant buffering everything
    // and displaying nothing until the response ended.
    // Every payload goes to both the SSE parser and the raw buffer. The
    // parser handles streamed replies; `raw` is the fallback so a wrong
    // guess about the body shape can never lose content.
    //
    // The buffer is only replayed when the parser produced nothing (a body
    // that turned out to be SSE despite its Content-Type) or parsed as one
    // JSON answer, so once the parser has produced content the bytes are not
    // needed again - a long stream would otherwise be held in memory in
    // full. The cap bounds the rest: a non-SSE answer is one JSON document,
    // and 4 MB of it is far more than any answer.
    static constexpr size_t RAW_KEEP_BYTES = 4u * 1024 * 1024;

    void emit_payload(const char* data, size_t n) {
#ifdef HIGH_HAVE_ZLIB
        if (gzipped) { feed_gzip(data, n); return; }
#endif
        parser.feed(data, n);
        if (!saw_content && raw.size() < RAW_KEEP_BYTES) raw.append(data, n);
    }

    // Incremental HTTP chunked decoding: strips the size lines so only real
    // payload reaches inflate/SSE parsing. Written as a simple consume-from-
    // front loop - an earlier index-based version leaked framing bytes into
    // the body and corrupted non-SSE responses.
    void feed_chunked(const char* data, size_t n) {
        chunk_buf.append(data, n);

        for (;;) {
            // The CRLF that ends a chunk may arrive in its own read: consume
            // it here rather than parsing the leftover "\r" as a size line.
            if (awaiting_crlf) {
                if (chunk_buf.size() < 2) return;   // need more
                chunk_buf.erase(0, 2);
                awaiting_crlf = false;
            }
            if (!in_chunk_data) {
                size_t eol = chunk_buf.find('\n');
                if (eol == std::string::npos) return;   // need more

                std::string line = chunk_buf.substr(0, eol);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                size_t semi = line.find(';');           // chunk extensions
                if (semi != std::string::npos) line = line.substr(0, semi);

                bool valid_size = !line.empty();
                for (char c : line) {
                    if (!isxdigit(static_cast<unsigned char>(c))) {
                        valid_size = false;
                        break;
                    }
                }

                // A server that claims chunked but sends unframed data would
                // otherwise have its whole body eaten as bogus size lines.
                // Emit the buffer *including* this line - erasing it first
                // threw away the first SSE event of every such response.
                if (!valid_size) {
                    framing_invalid = true;
                    emit_payload(chunk_buf.data(), chunk_buf.size());
                    chunk_buf.clear();
                    return;
                }

                chunk_buf.erase(0, eol + 1);

                size_t sz = strtoul(line.c_str(), nullptr, 16);
                if (sz == 0) {                          // terminating chunk
                    saw_end_of_body = true;
                    return;
                }
                chunk_remaining = sz;
                in_chunk_data = true;
            } else {
                size_t take = std::min(chunk_remaining, chunk_buf.size());
                if (take == 0) return;                  // need more

                emit_payload(chunk_buf.data(), take);
                chunk_buf.erase(0, take);
                chunk_remaining -= take;

                if (chunk_remaining == 0) {
                    in_chunk_data = false;
                    awaiting_crlf = true;   // consumed at the top of the loop
                }
            }
        }
    }

#ifdef HIGH_HAVE_ZLIB
    // Streaming inflate: decompressed bytes go straight to the SSE parser.
    void feed_gzip(const char* data, size_t n) {
        if (!z_started) {
            // Initialise in place - copying a z_stream by value breaks
            // zlib's internal state (inflate then fails with Z_STREAM_ERROR).
            if (inflateInit2(&zs, 15 + 32) != Z_OK) return;   // gzip or zlib
            z_started = true;
        }

        zs.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(data));
        zs.avail_in = static_cast<uInt>(n);

        char out[16384];
        while (zs.avail_in > 0) {
            zs.next_out = reinterpret_cast<Bytef*>(out);
            zs.avail_out = sizeof(out);

            int rc = inflate(&zs, Z_NO_FLUSH);
            size_t produced = sizeof(out) - zs.avail_out;
            if (produced > 0) {
                parser.feed(out, produced);
                if (!saw_content && raw.size() < RAW_KEEP_BYTES)
                    raw.append(out, produced);
            }

            // A gzip stream may be followed by another member on the same
            // connection; reset and keep going instead of dropping the rest.
            if (rc == Z_STREAM_END) {
                inflateReset(&zs);
                continue;
            }
            if (rc != Z_OK && rc != Z_BUF_ERROR) break;
        }
    }

    void end_gzip() {
        if (z_started) {
            inflateEnd(&zs);
            z_started = false;
        }
    }
#endif

#ifdef HIGH_HAVE_ZLIB
    // Inflate a gzip/zlib body. Returns the input unchanged on failure.
    static std::string gunzip(const std::string& in) {
        if (in.empty()) return in;

        z_stream strm{};
        if (inflateInit2(&strm, 15 + 32) != Z_OK) return in;   // gzip or zlib

        std::string out;
        char buf[16384];
        strm.next_in = reinterpret_cast<Bytef*>(
            const_cast<char*>(in.data()));
        strm.avail_in = static_cast<uInt>(in.size());

        int rc;
        do {
            strm.next_out = reinterpret_cast<Bytef*>(buf);
            strm.avail_out = sizeof(buf);
            rc = inflate(&strm, Z_NO_FLUSH);
            if (rc != Z_OK && rc != Z_STREAM_END && rc != Z_BUF_ERROR) break;
            out.append(buf, sizeof(buf) - strm.avail_out);
        } while (strm.avail_out == 0 || rc == Z_OK);

        inflateEnd(&strm);
        return out.empty() ? in : out;
    }
#else
    static std::string gunzip(const std::string& in) { return in; }
#endif

    // Undo HTTP chunked framing so the payload can be parsed as JSON.
    // Without this, a chunked (but non-SSE) reply never displays anything,
    // because json_loads() chokes on the size lines.
    static std::string dechunk(const std::string& in) {
        std::string out;
        size_t i = 0;
        while (i < in.size()) {
            size_t eol = in.find("\r\n", i);
            if (eol == std::string::npos) break;

            std::string len_str = in.substr(i, eol - i);
            size_t semi = len_str.find(';');   // chunk extensions
            if (semi != std::string::npos) len_str = len_str.substr(0, semi);

            long len = strtol(len_str.c_str(), nullptr, 16);
            if (len <= 0) break;

            i = eol + 2;
            size_t avail = in.size() - i;
            out.append(in, i, std::min<size_t>(static_cast<size_t>(len), avail));
            i += static_cast<size_t>(len) + 2;   // skip the trailing CRLF
        }
        return out;
    }

    // Pull the assistant text out of a non-streaming JSON response.
    static std::string extract_content(const std::string& body) {
        // The answer is model output: it can carry bytes that are not valid
        // UTF-8 (a character split across tokens), and jansson rejects the
        // whole document for one of them - the answer then displayed as
        // nothing at all.
        const std::string parseable = sanitize_utf8_for_json(body);
        json_error_t err;
        JsonPtr root(json_loads(parseable.c_str(), 0, &err));
        if (!root) return "";

        json_t* choices = json_object_get(root.get(), "choices");
        if (json_is_array(choices)) {
            json_t* first = json_array_get(choices, 0);
            if (first) {
                json_t* msg = json_object_get(first, "message");
                if (msg) {
                    const char* c =
                        json_string_value(json_object_get(msg, "content"));
                    if (c) return c;
                }
                const char* t =
                    json_string_value(json_object_get(first, "text"));
                if (t) return t;
            }
        }

        // llama.cpp /v1/completions style
        const char* content = json_string_value(
            json_object_get(root.get(), "content"));
        return content ? content : "";
    }

    void finish() {
        sse_.finish();
        // Transport framing first (chunked), then content encoding (gzip).
        // feed_chunked() already stripped the framing as bytes arrived, so
        // only de-chunk here when that path was not taken - doing it twice
        // corrupts the body and nothing parses.
        // feed_chunked() already removed the framing as bytes arrived, so
        // there is nothing to undo here - only gzip remains.
        std::string body = raw;
        if (gzipped) body = gunzip(body);

#ifdef HIGH_HAVE_ZLIB
        end_gzip();
#endif
        // Everything goes through StreamDisplay - the same renderer chat and
        // history use. No second formatter, no separate code path.
        Logger::debug("[mitm] finish: is_sse=%d saw_content=%d raw=%zu",
                      (int)is_sse, (int)saw_content, raw.size());
        // One path for SSE, whether the content already streamed through or
        // still needs replaying (compressed bodies arrive whole).
        if (is_sse) {
            if (!saw_content && !body.empty()) {
                parser.feed(body.data(), body.size());
                parser.flush();
            }
            std::lock_guard<std::mutex> lk(print_mutex_);
            display.finish();
            return;
        }

        std::string content = extract_content(body);
        if (!content.empty()) {
            captured += content;
            std::lock_guard<std::mutex> lk(print_mutex_);
            display.begin();
            display.feed(content);
            display.finish();
        }
    }
};

#endif
