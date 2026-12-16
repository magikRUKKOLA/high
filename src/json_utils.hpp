#ifndef JSON_UTILS_HPP
#define JSON_UTILS_HPP

#include <jansson.h>
#include <memory>
#include <string>

struct JSONDeleter { 
    void operator()(json_t* j) const noexcept { 
        if (j) json_decref(j); 
    } 
};

struct JsonStrDeleter { 
    void operator()(char* p) const noexcept { 
        if (p) free(p); 
    } 
};

using JsonPtr = std::unique_ptr<json_t, JSONDeleter>;
using JsonStrPtr = std::unique_ptr<char, JsonStrDeleter>;

// String value of obj[key], or nullptr when the key is absent / not a string.
inline const char* json_str(json_t* obj, const char* key) {
    if (!obj) return nullptr;
    json_t* v = json_object_get(obj, key);
    return json_is_string(v) ? json_string_value(v) : nullptr;
}

// Replace the bytes JSON cannot carry with '?'.
//
// jansson rejects a document that is not valid UTF-8, and the text we parse
// is not always ours: a tool result is whatever the tool printed (a file
// read of something binary, output cut at a byte boundary), and a model
// emits a multi-byte character across two SSE frames. One bad byte made the
// whole document unparseable - a request was dumped as raw JSON instead of
// its messages, a streamed chunk was dropped - so the undecodable bytes are
// replaced before parsing. A NUL byte does the same: json_loads() takes a C
// string and stops at it.
inline void sanitize_utf8_inplace(std::string& s) {
    size_t i = 0;
    while (i < s.size()) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c == 0) {                       // ends a C string
            s[i] = '?';
            ++i;
            continue;
        }
        if (c < 0x80) {
            ++i;
            continue;
        }
        // The sequence length, and the range the second byte may take: the
        // overlong forms (C0 80, E0 80 80, F0 80 80 80) and the surrogate
        // halves (ED A0 80) are not valid UTF-8 either, and jansson rejects
        // them just like a stray byte.
        size_t need = 0;
        unsigned char lo = 0x80, hi = 0xBF;
        if (c >= 0xC2 && c <= 0xDF) {
            need = 1;
        } else if (c >= 0xE0 && c <= 0xEF) {
            need = 2;
            if (c == 0xE0) lo = 0xA0;
            if (c == 0xED) hi = 0x9F;
        } else if (c >= 0xF0 && c <= 0xF4) {
            need = 3;
            if (c == 0xF0) lo = 0x90;
            if (c == 0xF4) hi = 0x8F;
        }
        bool ok = need > 0 && i + need < s.size();
        if (ok) {
            const unsigned char c1 = static_cast<unsigned char>(s[i + 1]);
            if (c1 < lo || c1 > hi) ok = false;
        }
        for (size_t k = 2; ok && k <= need; ++k) {
            const unsigned char cc = static_cast<unsigned char>(s[i + k]);
            if (cc < 0x80 || cc > 0xBF) ok = false;
        }
        if (ok) {
            i += need + 1;
            continue;
        }
        s[i] = '?';
        ++i;
    }
}

// Jansson rejects a literal \u0000 escape unless JSON_ALLOW_NUL is set.
// Tool output can contain one (binary data encoded as a JSON string), which
// made the whole request unparseable and dumped raw. Replace the escape with
// '?' before parsing. An escaped backslash (\\u0000) is left alone.
inline void sanitize_json_nul_escapes(std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\\' && i + 5 < s.size() &&
            s[i + 1] == 'u' && s[i + 2] == '0' && s[i + 3] == '0' &&
            s[i + 4] == '0' && s[i + 5] == '0') {
            size_t bs = 0;
            for (size_t j = i; j > 0 && s[j - 1] == '\\'; --j) ++bs;
            if (bs % 2 == 0) {
                out += '?';
                i += 5;
                continue;
            }
        }
        out += s[i];
    }
    s.swap(out);
}

inline std::string sanitize_utf8_for_json(const std::string& in) {
    std::string out = in;
    sanitize_utf8_inplace(out);
    sanitize_json_nul_escapes(out);
    return out;
}

#endif
