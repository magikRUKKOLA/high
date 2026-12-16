#include "tool_display.hpp"
#include "tool_config.hpp"

#include <cctype>
#include <cstdlib>

void ToolCallDisplay::set_tool(const std::string& name) { cur_tool_ = name; }

// Decode the JSON escape starting at `i` (a backslash). Returns how many bytes
// it consumed, or 0 when more input is needed - a fragment can end in the
// middle of "\u00", and those digits must wait for their turn.
size_t ToolCallDisplay::decode_escape(const std::string& s, size_t i,
                                      std::string& out) {
    if (i + 1 >= s.size()) return 0;
    char e = s[i + 1];
    switch (e) {
        case 'n':  out += '\n'; return 2;
        case 't':  out += '\t'; return 2;
        case 'r':  out += '\r'; return 2;
        case '"':  out += '"';  return 2;
        case '/':  out += '/';  return 2;
        case 'b':  out += '\b'; return 2;
        case 'f':  out += '\f'; return 2;
        case '\\': out += '\\'; return 2;
        case 'u': {
            if (i + 6 > s.size()) return 0;   // need \uXXXX
            unsigned cp = static_cast<unsigned>(
                strtoul(s.substr(i + 2, 4).c_str(), nullptr, 16));
            size_t used = 6;
            // A surrogate pair is two escapes for one character.
            if (cp >= 0xD800 && cp <= 0xDBFF && i + 12 <= s.size() &&
                s[i + 6] == '\\' && s[i + 7] == 'u') {
                unsigned lo = static_cast<unsigned>(
                    strtoul(s.substr(i + 8, 4).c_str(), nullptr, 16));
                if (lo >= 0xDC00 && lo <= 0xDFFF) {
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    used = 12;
                }
            }
            append_utf8(out, cp);
            return used;
        }
        default: out += e; return 2;
    }
}

void ToolCallDisplay::append_utf8(std::string& out, unsigned cp) {
    if (cp < 0x80) {
        out += static_cast<char>(cp);
    } else if (cp < 0x800) {
        out += static_cast<char>(0xC0 | (cp >> 6));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out += static_cast<char>(0xE0 | (cp >> 12));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (cp >> 18));
        out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    }
}

void ToolCallDisplay::feed_args(const std::string& fragment) {
    tool_args_ += fragment;

    for (;;) {
        if (!in_value_) {
            // Keys worth showing. Anything else (ids, flags) is noise.
            static const char* kKeys[] = {
                "command", "file_path", "path", "pattern",
                "old_string", "new_string", "content"};
            size_t at = std::string::npos;
            const char* which = nullptr;
            for (const char* k : kKeys) {
                std::string pat = "\"" + std::string(k) + "\"";
                size_t p = tool_args_.find(pat, scan_pos_);
                if (p == std::string::npos ||
                    (at != std::string::npos && p >= at))
                    continue;
                // Must really be a key: `"name"` followed by ':' and the
                // opening quote. Whitespace is allowed - some clients
                // pretty-print their arguments.
                size_t q = p + pat.size();
                while (q < tool_args_.size() &&
                       std::isspace(static_cast<unsigned char>(tool_args_[q])))
                    ++q;
                if (q >= tool_args_.size()) return;   // need more input
                if (tool_args_[q] != ':') continue;
                do { ++q; } while (
                    q < tool_args_.size() &&
                    std::isspace(static_cast<unsigned char>(tool_args_[q])));
                if (q >= tool_args_.size()) return;
                if (tool_args_[q] != '"') continue;   // non-string value
                at = q;
                which = k;
            }
            if (!which) return;   // nothing new yet
            cur_key_ = which;
            cur_key_streams_ =
                ToolConfig::instance().spec_for(cur_tool_).streams(cur_key_);
            val_pos_ = at + 1;    // just past the opening quote
            in_value_ = true;
        }

        // Decode as far as the escapes are complete - a fragment can end
        // mid-escape, and that byte must wait for the next one.
        std::string decoded;
        size_t i = val_pos_;
        for (; i < tool_args_.size(); ++i) {
            char c = tool_args_[i];
            if (c == '"') break;                    // value finished
            if (c != '\\') { decoded += c; continue; }
            size_t used = decode_escape(tool_args_, i, decoded);
            if (!used) break;      // escape still incomplete
            i += used - 1;
        }

        // Resume after what we just consumed - without this the same value is
        // decoded again on every following fragment.
        val_pos_ = i;

        if (!decoded.empty()) emit_arg(cur_key_, decoded);

        if (i < tool_args_.size() && tool_args_[i] == '"') {
            in_value_ = false;
            scan_pos_ = i + 1;   // resume after this value
            // The value is complete - the closing quote is the end of the
            // command, not the end of the call. Close the line here so the
            // highlighter renders it now: it only highlights complete lines,
            // so the command stayed plain (ghost text) until the block was
            // closed at the end of the call - the pause before the colours
            // appeared.
            if (cur_key_streams_ && block_line_open_) {
                emit_("\n");
                block_line_open_ = false;
            }
        } else {
            return;              // value still streaming
        }
    }
}

void ToolCallDisplay::emit_arg(const std::string& key, const std::string& text) {
    // Which arguments are streamed rather than buffered is a rule from
    // tools.json, not a hardcoded name.
    if (ToolConfig::instance().spec_for(cur_tool_).streams(key)) {
        if (!command_block_open_) {
            emit_("```bash\n");
            command_block_open_ = true;
            call_printed_ = true;
        }
        // Fed as it arrives: StreamDisplay shows the partial line as ghost
        // text and swaps in the highlighted version, exactly like content.
        emit_(text);
        // Remember whether the line is still open: the highlighter renders a
        // line when its newline arrives, so the caller closes it as soon as
        // the value ends (see feed_args).
        block_line_open_ = !text.empty() && text.back() != '\n';
        return;
    }

    // Values arrive in pieces; append to the entry for this key rather than
    // starting a new one on every fragment.
    if (!args_.empty() && args_.back().first == key)
        args_.back().second += text;
    else
        args_.emplace_back(key, text);
}

std::vector<std::string> ToolCallDisplay::split_lines(const std::string& text) {
    std::vector<std::string> out;
    size_t start = 0;
    for (size_t i = 0; i <= text.size(); ++i) {
        if (i == text.size() || text[i] == '\n') {
            out.push_back(text.substr(start, i - start));
            start = i + 1;
        }
    }
    // A trailing newline does not make an extra empty line.
    if (!out.empty() && out.back().empty()) out.pop_back();
    return out;
}

void ToolCallDisplay::finish() {
    if (command_block_open_) {
        // The line was already closed when the command's value ended (see
        // feed_args); only an unterminated one needs the newline here.
        emit_(block_line_open_ ? "\n```\n" : "```\n");
        command_block_open_ = false;
        block_line_open_ = false;
    }

    std::string tool = cur_tool_;
    bool printed = call_printed_;
    cur_tool_.clear();
    call_printed_ = false;

    // A shell command was already streamed out as it arrived.
    if (args_.empty()) {
        // Nothing recognisable in the arguments - name the tool anyway, so a
        // call never passes by unseen.
        if (!tool.empty() && !printed) emit_("[" + tool + "]\n");
        return;
    }

    auto value_of = [this](const std::string& k) -> const std::string* {
        for (const auto& a : args_)
            if (a.first == k) return &a.second;
        return nullptr;
    };

    // The most identifying argument goes on the header line - which one that
    // is comes from tools.json ("header": [...]).
    const ToolSpec& spec = ToolConfig::instance().spec_for(tool);
    const std::string* path = nullptr;
    for (const auto& key : spec.header) {
        if ((path = value_of(key))) break;
    }

    std::string header =
        "[" + (tool.empty() ? std::string("tool") : tool) + "]";
    if (path && !path->empty()) header += " " + *path;
    emit_(header + "\n");

    // Only an edit has two sides to show. "content" alone is a Write, and
    // appears in unrelated tools too (a todo list), so it only counts as the
    // added side when there is also a file.
    const std::string* old_s =
        spec.diff_removed.empty() ? nullptr : value_of(spec.diff_removed);
    const std::string* new_s =
        spec.diff_added.empty() ? nullptr : value_of(spec.diff_added);
    if (!new_s && path) new_s = value_of("content");

    if (old_s || new_s) {
        emit_("```diff\n");
        for (const auto& line : split_lines(old_s ? *old_s : std::string()))
            emit_("-" + line + "\n");
        for (const auto& line : split_lines(new_s ? *new_s : std::string()))
            emit_("+" + line + "\n");
        emit_("```\n");
    } else {
        // Anything else: the remaining arguments, one per line.
        for (const auto& a : args_) {
            if (&a.second == path) continue;   // already in the header
            emit_(a.first + " = " + a.second + "\n");
        }
    }

    args_.clear();

    // Reset the argument scanner too: the next call's JSON is appended to
    // tool_args_, and a value left half-decoded would swallow its first key.
    tool_args_.clear();
    scan_pos_ = 0;
    in_value_ = false;
    cur_key_.clear();
    val_pos_ = 0;
}