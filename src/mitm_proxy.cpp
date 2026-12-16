#include "mitm_proxy.hpp"
#include "http_message.hpp"
#include "response_renderer.hpp"
#include "tool_config.hpp"
#include "chat_controller.hpp"
#include "codeblock_parser.hpp"   // language from a file extension
#include "config.hpp"
#include "conversation_manager.hpp"
#include "json_utils.hpp"
#include "logger.hpp"
#include "common.hpp"
#include "output_formatter.hpp"
#include "stream_display.hpp"
#include "tool_display.hpp"
#include "sse_renderer.hpp"
#include "sse_parser.hpp"

#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#ifdef HIGH_HAVE_ZLIB
#include <zlib.h>
#endif
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <ctime>
#include <cctype>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>
#include <vector>

using namespace MitmHttp;   // HTTP/socket layer (http_message.*)

namespace MitmProxy {

namespace {

std::mutex g_print_mutex;

// ---------------------------------------------------------------------------
// Per-client output
//
// Every connection runs on its own thread, but they all print to std::cout -
// two clients talking at once would interleave into one unreadable window.
// The first client keeps the terminal; each further concurrent client gets
// its own file under <config>/mitm/. Rather than teach every call site about
// that (the formatter, StreamDisplay and this file all write to std::cout),
// a streambuf is installed over std::cout which routes each write to the
// calling thread's sink.
struct OutputSink {
    std::ostream* out = nullptr;   // null == the real stdout
    std::mutex mtx;
};

thread_local OutputSink* t_sink = nullptr;

std::streambuf* g_console_buf = nullptr;   // saved std::cout buffer

class SinkBuf : public std::streambuf {
protected:
    int overflow(int c) override {
        if (c == EOF) return c;
        char ch = static_cast<char>(c);
        return xsputn(&ch, 1) == 1 ? c : EOF;
    }

    std::streamsize xsputn(const char* s, std::streamsize n) override {
        OutputSink* sink = t_sink;
        if (!sink || !sink->out)
            return g_console_buf ? g_console_buf->sputn(s, n) : n;
        std::lock_guard<std::mutex> lk(sink->mtx);
        sink->out->write(s, n);
        return n;
    }

    int sync() override {
        OutputSink* sink = t_sink;
        if (!sink || !sink->out)
            return g_console_buf ? g_console_buf->pubsync() : 0;
        std::lock_guard<std::mutex> lk(sink->mtx);
        sink->out->flush();
        return 0;
    }
};

// The most recent *completed* exchange. Ctrl+C can arrive when nothing is
// in flight (the client already got its answer and went quiet), so the last
// request/answer pair is kept here for save_captured().
//
// Kept as one pair, written together: two connections are served at once,
// and a prompt from one saved with another's answer would be worse than
// saving nothing (the shutdown path used to read them separately).
std::mutex g_capture_mutex;
struct LastExchange {
    std::string request;
    std::string answer;
    int status = -1;   // the response's HTTP status, for "was it refused?"
};
LastExchange g_last_exchange;
// Status of the last upstream response (-1 while none has arrived). An
// exchange the backend refused (4xx/5xx) has nothing worth keeping: saving
// it left a conversation holding only the prompt, which is how one config
// dir collected 90+ entries with no answer.
int g_last_status = -1;

// Saving happens from three places - the connection that was interrupted,
// an idle interrupt, and shutdown. They overlap (an interrupt during a
// request also ends in shutdown), so they are serialised here: each one
// saves, but all of them land on the same file (see find_saved_title).
std::mutex g_save_mutex;

void say(const std::string& line) {
    std::lock_guard<std::mutex> lk(g_print_mutex);
    std::cout << line << "\n" << std::flush;
}

// ---------------------------------------------------------------------------
// Display
// ---------------------------------------------------------------------------

std::string pretty_json(const std::string& raw) {
    json_error_t err;
    JsonPtr root(json_loads(raw.c_str(), 0, &err));
    if (!root) return "";
    char* dumped = json_dumps(root.get(), JSON_INDENT(2) | JSON_PRESERVE_ORDER);
    if (!dumped) return "";
    std::string out(dumped);
    free(dumped);
    return out;
}

// Message content comes in two shapes:
//   OpenAI:     "content": "text"
//   Anthropic:  "content": [{"type":"text","text":"..."}, {"type":"tool_use",...}]
// Only reading the string form is why agent traffic showed up as a bare
// "[user]" with nothing after it.
std::string extract_message_text(json_t* content,
                                 const std::map<std::string, std::string>* reads = nullptr) {
    if (json_is_string(content)) return json_string_value(content);

    if (!json_is_array(content)) return "";

    std::string out;
    size_t idx;
    json_t* block;
    json_array_foreach(content, idx, block) {
        const char* type = json_string_value(json_object_get(block, "type"));
        std::string kind = type ? type : "";

        if (kind == "text" || kind.empty()) {
            const char* t = json_string_value(json_object_get(block, "text"));
            if (!t) t = json_string_value(json_object_get(block, "content"));
            if (t) { out += t; out += ' '; }
        } else if (kind == "tool_use") {
            const char* name =
                json_string_value(json_object_get(block, "name"));
            out += "[tool_use: ";
            out += name ? name : "?";
            out += "] ";
        } else if (kind == "tool_result") {
            // A file read is printed as a highlighted block of its own
            // below; repeating the whole file here would print it twice.
            const char* id =
                json_string_value(json_object_get(block, "tool_use_id"));
            auto known = (reads && id) ? reads->find(id) : std::map<std::string,
                                                              std::string>::const_iterator();
            if (reads && id && known != reads->end()) {
                out += "[tool_result] ";
                out += known->second;
                out += ' ';
                continue;
            }
            std::string inner = extract_message_text(
                json_object_get(block, "content"));
            out += "[tool_result] ";
            out += inner;
            out += ' ';
        }
    }
    return out;
}

// A file an agent read: the tool call names a path and its result is that
// file's contents. Printing it as one long line of text loses everything
// about what kind of file it was - so these are collected separately and
// rendered as a highlighted code block instead.
struct FileRead {
    std::string path;
    std::string text;
};

bool looks_like_read_tool(const char* name) {
    if (!name) return false;
    std::string lower(name);
    for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    // "Read", "read_file", "file_read" - but not a tool that merely has
    // those letters in it ("spreadsheet", "thread"), which would render an
    // unrelated result as if it were a file.
    return lower == "read" ||
           lower.compare(0, 5, "read_") == 0 ||
           (lower.size() > 5 && lower.compare(lower.size() - 5, 5, "_read") == 0);
}

// tool_use id -> the path it read, for every call in this conversation.
void index_file_reads(json_t* msgs, std::map<std::string, std::string>& out) {
    if (!json_is_array(msgs)) return;
    size_t mi;
    json_t* m;
    json_array_foreach(msgs, mi, m) {
        json_t* content = json_object_get(m, "content");
        if (!json_is_array(content)) continue;
        size_t bi;
        json_t* block;
        json_array_foreach(content, bi, block) {
            const char* type = json_string_value(json_object_get(block, "type"));
            if (!type || strcmp(type, "tool_use") != 0) continue;
            if (!looks_like_read_tool(
                    json_string_value(json_object_get(block, "name"))))
                continue;
            const char* id = json_string_value(json_object_get(block, "id"));
            json_t* input = json_object_get(block, "input");
            const char* path =
                input ? json_string_value(json_object_get(input, "file_path"))
                      : nullptr;
            if (id && path) out[id] = path;
        }
    }
}

// The file contents a message carries back, for the reads indexed above.
std::vector<FileRead> collect_file_results(
        json_t* msg, const std::map<std::string, std::string>& reads) {
    std::vector<FileRead> out;
    if (reads.empty()) return out;

    json_t* content = json_object_get(msg, "content");
    if (!json_is_array(content)) return out;

    size_t bi;
    json_t* block;
    json_array_foreach(content, bi, block) {
        const char* type = json_string_value(json_object_get(block, "type"));
        if (!type || strcmp(type, "tool_result") != 0) continue;
        const char* id =
            json_string_value(json_object_get(block, "tool_use_id"));
        if (!id) continue;
        auto it = reads.find(id);
        if (it == reads.end()) continue;

        std::string text = extract_message_text(
            json_object_get(block, "content"));
        // The flattened form separates blocks with spaces; the file itself
        // keeps its own newlines.
        while (!text.empty() && text.back() == ' ') text.pop_back();
        if (text.empty()) continue;
        out.push_back({it->second, text});
    }
    return out;
}

// Tool calls: every client nests the shell command differently - Anthropic
// uses content[].input.command, OpenAI buries it in
// tool_calls[].function.arguments (a JSON string), and some agents just put
// {"command": ...} straight into a message object. Rather than guess which
// shape is in play, walk the whole structure and treat any "command" string
// as shell code.
void collect_commands(json_t* node, std::vector<std::string>& out) {
    if (!node) return;

    if (json_is_array(node)) {
        size_t idx;
        json_t* item;
        json_array_foreach(node, idx, item) collect_commands(item, out);
        return;
    }
    if (!json_is_object(node)) return;

    const char* cmd = json_string_value(json_object_get(node, "command"));
    if (cmd && *cmd &&
        std::find(out.begin(), out.end(), cmd) == out.end())
        out.emplace_back(cmd);

    // Recurse into every value: arguments is a JSON string holding the real
    // object, everything else nests further down.
    const char* key;
    json_t* value;
    json_object_foreach(node, key, value) {
        if (json_is_string(value)) {
            const char* sv = json_string_value(value);
            if (sv && *sv == '{') {
                const std::string parseable = sanitize_utf8_for_json(sv);
                JsonPtr parsed(json_loads(parseable.c_str(), 0, nullptr));
                if (parsed) collect_commands(parsed.get(), out);
            }
        } else {
            collect_commands(value, out);
        }
    }
}

// Print shell code exactly as a normal run would - through StreamDisplay,
// so --format/--preview highlighting applies here too.
void say_command_block(const std::string& command) {
    if (command.empty()) return;
    // The command is model output: an escape sequence in it would drive the
    // terminal rather than be shown.
    const std::string safe = sanitize_for_terminal(command);
    std::lock_guard<std::mutex> lk(g_print_mutex);
    StreamDisplay display;
    display.begin();
    display.feed("```bash\n" + safe + "\n```\n");
    display.finish();
}

// A file an agent read, rendered as code in the language its extension
// names - a .lua file highlighted as Lua, not dumped as plain text.
void say_file_block(const FileRead& file) {
    if (file.text.empty()) return;

    std::string lang = CodeBlockParser::language_for_path(file.path);
    // An unknown extension still gets the fence: it keeps the contents
    // visually separate from the conversation around them.
    if (lang.empty()) lang = "text";

    // say() takes the print mutex itself - holding it here would deadlock.
    say("\033[2m" + sanitize_for_terminal(file.path) + "\033[0m");

    // The contents are whatever the tool printed - a log with colours in it
    // would otherwise repaint the terminal.
    const std::string safe = sanitize_for_terminal(file.text);
    std::lock_guard<std::mutex> lk(g_print_mutex);
    StreamDisplay display;
    display.begin();
    display.feed("```" + lang + "\n" + safe + "\n```\n");
    display.finish();
}

// Claude Code resends the whole conversation every turn; only the tail is
// new. `shown` remembers what has already been printed on this connection so
// a replayed history is not dumped again.
// Claude Code resends the whole conversation every turn; only the tail is
// new. Remembering what has already been printed keeps a replayed history
// from being dumped again - across connections too, since each turn may open
// its own.
// Per connection: two clients have different conversations, so what has
// already been printed must not be shared between them.
// Keyed by the conversation's first user message: a new connection from the
// same conversation (Claude Code may open one per turn) must not reprint the
// whole history, while two different conversations must not share what has
// been printed. A thread_local vector was per connection - each connection
// runs on its own thread - so every reconnect reprinted everything.
std::map<size_t, std::vector<std::string>> g_shown_by_conversation;
std::mutex g_shown_mutex;

// Strip <system-reminder>...</system-reminder> blocks from a message line.
// Claude Code puts a reminder in the first user message; its contents can
// change between turns without the conversation changing.
std::string strip_system_reminders(const std::string& s) {
    static const std::string OPEN = "<system-reminder>";
    static const std::string CLOSE = "</system-reminder>";
    std::string out;
    size_t pos = 0;
    while (pos < s.size()) {
        size_t open = s.find(OPEN, pos);
        if (open == std::string::npos) {
            out.append(s, pos, std::string::npos);
            break;
        }
        out.append(s, pos, open - pos);
        size_t close = s.find(CLOSE, open + OPEN.size());
        if (close == std::string::npos) break;
        pos = close + CLOSE.size();
    }
    return out;
}

// Normalize a rendered message line for comparison: ignore system-reminder
// blocks and trailing whitespace, so a trivial change to an old message does
// not make the whole history look new.
std::string normalize_message_line(const std::string& line) {
    std::string s = strip_system_reminders(line);
    std::string out;
    out.reserve(s.size());
    size_t start = 0;
    while (start <= s.size()) {
        size_t nl = s.find('\n', start);
        size_t end = (nl == std::string::npos) ? s.size() : nl;
        size_t e = end;
        while (e > start &&
               (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r'))
            --e;
        out.append(s, start, e - start);
        if (nl == std::string::npos) break;
        out += '\n';
        start = nl + 1;
    }
    return out;
}

void display_request(const HttpRequest& req, const Options& opts) {
    // The request line comes from the client: an escape sequence in it
    // would repaint the terminal.
    say("\033[36m--> " + sanitize_for_terminal(req.method) + " " +
        sanitize_for_terminal(req.path) + "\033[0m");

    Logger::debug("[mitm] request: body=%zu decoded=%zu te=%s",
                  req.body.size(), req.decoded_body.size(),
                  header_value(req.head, "Transfer-Encoding").c_str());
    if (opts.show_bodies && !req.decoded_body.empty()) {
        // A tool result is whatever the tool printed, so the body may not be
        // valid UTF-8 (see sanitize_utf8_for_json). Parse a cleaned copy: the
        // bytes forwarded upstream are the ones the client sent.
        const std::string parseable = sanitize_utf8_for_json(req.decoded_body);
        // Parse once. pretty_json() used to run unconditionally, dumping the
        // whole body with indentation even when the messages array was used
        // instead - for a long conversation that is a second copy of the
        // entire history built and thrown away on every turn.
        json_error_t err;
        JsonPtr root(json_loads(parseable.c_str(), 0, &err));
        json_t* msgs = root ? json_object_get(root.get(), "messages") : nullptr;
        if (!root)
            Logger::debug("[mitm] request JSON parse failed: %s", err.text);
        else if (!json_is_array(msgs))
            Logger::debug("[mitm] request has no messages array");
        if (json_is_array(msgs)) {
                struct DisplayLine {
                    size_t msg_index;
                    std::string line;
                    std::string norm;
                };
                // Collect first, then print only what is new.
                std::vector<DisplayLine> lines;
                // Which tool call read which file: a result carries the
                // contents of that file, and its extension says how to
                // highlight them.
                std::map<std::string, std::string> reads;
                index_file_reads(msgs, reads);

                size_t idx;
                json_t* m;
                json_array_foreach(msgs, idx, m) {
                    const char* role =
                        json_string_value(json_object_get(m, "role"));
                    // No truncation: the whole message is shown.
                    std::string text = extract_message_text(
                        json_object_get(m, "content"), &reads);
                    std::string line = "    [" + std::string(role ? role : "?") +
                                       "] " + text;
                    // System prompts are context, not conversation: they are
                    // large and can change between turns (a trailing space, a
                    // date). Give them a constant comparison key so they are
                    // shown once with the first request and never reprinted
                    // just because their text changed.
                    const bool is_system = role && strcmp(role, "system") == 0;
                    lines.push_back({idx, line,
                                     is_system ? std::string("    [system]")
                                               : normalize_message_line(line)});
                }

                std::string conv_key;
                // Prefer the client's own conversation id when it sends one.
                json_t* metadata = json_object_get(root.get(), "metadata");
                if (json_is_object(metadata)) {
                    const char* uid = json_str(metadata, "user_id");
                    if (uid && *uid) conv_key = std::string("user:") + uid;
                }
                if (conv_key.empty()) {
                    for (const auto& l : lines) {
                        if (l.line.rfind("    [user] ", 0) == 0 &&
                            l.norm.find_first_not_of(" \t\r\n") !=
                                std::string::npos) {
                            conv_key = l.norm;
                            break;
                        }
                    }
                }
                if (conv_key.empty()) {
                    for (const auto& l : lines) {
                        if (l.norm.find_first_not_of(" \t\r\n") !=
                            std::string::npos) {
                            conv_key = l.norm;
                            break;
                        }
                    }
                }
                const size_t conv_hash = std::hash<std::string>{}(conv_key);

                size_t common = 0;
                {
                    std::lock_guard<std::mutex> lk(g_shown_mutex);
                    if (g_shown_by_conversation.size() > 64 &&
                        g_shown_by_conversation.find(conv_hash) ==
                            g_shown_by_conversation.end())
                        g_shown_by_conversation.clear();
                    auto& shown = g_shown_by_conversation[conv_hash];
                    while (common < shown.size() &&
                           common < lines.size() &&
                           shown[common] == lines[common].norm)
                        ++common;

                    for (size_t i = common; i < lines.size(); ++i) {
                        // Client-supplied text: keep it from driving the
                        // terminal with escape sequences.
                        say(sanitize_for_terminal(lines[i].line));
                        json_t* msg = json_array_get(msgs, lines[i].msg_index);
                        std::vector<std::string> commands;
                        collect_commands(msg, commands);
                        for (const auto& cmd : commands)
                            say_command_block(cmd);
                        // A file the agent read is shown as code in its own
                        // language rather than one long line of text.
                        for (const FileRead& f : collect_file_results(msg, reads))
                            say_file_block(f);
                    }
                    shown.clear();
                    shown.reserve(lines.size());
                    for (const auto& l : lines) shown.push_back(l.norm);
                }
        } else {
            Logger::debug("[mitm] request raw fallback: %zu bytes",
                          req.decoded_body.size());
            std::string pretty = pretty_json(parseable);
            if (!pretty.empty()) say(pretty);
            else say(req.decoded_body);
        }
    }
}

// Do these two histories describe the same exchange?
//
// The same conversation reaches save_captured() more than once - an
// interrupt during a request, then again on shutdown - and each call sees
// slightly more of the answer than the last. So one side may end in a
// half-streamed assistant message that is a prefix of the other's.
bool same_exchange(const ConversationHistory& saved,
                   const ConversationHistory& current) {
    if (saved.empty() || current.empty()) return false;

    size_t common = std::min(saved.size(), current.size());
    for (size_t i = 0; i < common; ++i) {
        if (saved[i].role != current[i].role) return false;
        // Only the final message may differ, and only by being unfinished.
        if (i + 1 == common) break;

        if (saved[i].content != current[i].content) return false;
    }

    const std::string& a = saved[common - 1].content;
    const std::string& b = current[common - 1].content;
    const std::string* shorter = &a;
    const std::string* longer = &b;
    if (a.size() > b.size()) {
        shorter = &b;
        longer = &a;
    }
    return longer->compare(0, shorter->size(), *shorter) == 0;
}

// Title of a conversation already holding this exchange, or "".
//
// generate_title() is millisecond-stamped, so every save would otherwise
// mint its own file and one interrupted chat ends up as three near-identical
// conversations. Reusing the title makes repeated saves overwrite instead.
std::string find_saved_title(const ConversationHistory& history) {
    namespace fs = std::filesystem;

    const std::string dir =
        Config::instance().get_config_dir() + "/conversations";
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) return "";

    // Only recent files are candidates. A conversation saved minutes ago is
    // the one being continued; an older file with the same text is a
    // different chat that merely starts alike.
    auto cutoff = fs::file_time_type::clock::now() - std::chrono::minutes(30);

    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        if (!entry.is_regular_file()) continue;
        if (entry.path().extension() != ".json") continue;

        std::error_code time_ec;
        auto mtime = fs::last_write_time(entry, time_ec);
        if (time_ec || mtime < cutoff) continue;

        std::string model;
        ConversationHistory saved = ConversationManager::load_conversation(
            entry.path().stem().string(), model);
        if (same_exchange(saved, history))
            return entry.path().stem().string();
    }
    return "";
}

// Ctrl+C during a proxied exchange: keep what we saw, in exactly the format
// high itself writes. The request body carries the history (the client sends
// it every turn), and `answer` is whatever streamed back before the
// interrupt - so `high -s TITLE` shows the conversation like any other.
void save_captured(const std::string& request_body, const std::string& answer) {
    // Serialised: an interrupt during a request also ends in shutdown, and
    // both paths may be saving at once. They agree on the title (see
    // find_saved_title), so they overwrite one file rather than race.
    std::lock_guard<std::mutex> once(g_save_mutex);

    ConversationHistory history;
    std::string model;

    // A tool result is whatever the tool printed, so the body may not be
    // valid UTF-8 - and jansson rejects the whole document for one bad byte,
    // which silently lost the save (see sanitize_utf8_for_json).
    const std::string parseable = sanitize_utf8_for_json(request_body);
    json_error_t err;
    JsonPtr root(json_loads(parseable.c_str(), 0, &err));
    if (root) {
        const char* m = json_string_value(json_object_get(root.get(), "model"));
        if (m) model = m;

        size_t idx;
        json_t* msg;
        json_t* msgs = json_object_get(root.get(), "messages");
        if (!json_is_array(msgs)) return;   // nothing to save
        json_array_foreach(msgs, idx, msg) {
            const char* role = json_string_value(json_object_get(msg, "role"));
            std::string text =
                extract_message_text(json_object_get(msg, "content"));
            // extract_message_text separates blocks with a space; the stored
            // form should not carry it.
            if (!text.empty() && text.back() == ' ') text.pop_back();
            history.push_back({role ? role : std::string("user"), text});
        }
    }

    // Only real chat traffic is saved: without the messages array there is
    // nothing to reconstruct (GETs, model listings and so on).
    if (history.empty()) return;
    if (!answer.empty()) history.push_back({"assistant", answer});

    std::string title = find_saved_title(history);
    const bool first_save = title.empty();
    if (first_save) title = ConversationManager::generate_title();

    ConversationManager::save_conversation(title, history, model, true);

    // Report only the first save of an exchange; later ones are updates to
    // the same file and would just repeat this line.
    if (first_save)
        say("\033[2m[Conversation saved (incomplete): " + title + "]\033[0m");
}

void display_response_head(const std::string& head) {
    size_t eol = head.find("\r\n");
    std::string status =
        (eol == std::string::npos) ? head : head.substr(0, eol);
    // The status line comes from the upstream server.
    say("\033[32m<-- " + sanitize_for_terminal(status) + "\033[0m");
}

} // namespace

bool parse_endpoint(const std::string& text, std::string& host, int& port) {
    if (text.empty()) return false;

    // Bare port: ":8081" or "8081"
    size_t colon = text.rfind(':');
    if (colon == std::string::npos) {
        char* end = nullptr;
        long p = strtol(text.c_str(), &end, 10);
        if (!end || *end != '\0' || p <= 0 || p > 65535) return false;
        port = static_cast<int>(p);
        host = "127.0.0.1";
        return true;
    }

    std::string h = text.substr(0, colon);
    std::string p = text.substr(colon + 1);

    // "[::1]:8080"
    if (!h.empty() && h.front() == '[' && h.back() == ']')
        h = h.substr(1, h.size() - 2);
    if (h.empty()) h = "127.0.0.1";

    char* end = nullptr;
    long parsed = strtol(p.c_str(), &end, 10);
    if (!end || *end != '\0' || parsed <= 0 || parsed > 65535) return false;

    host = h;
    port = static_cast<int>(parsed);
    return true;
}

namespace {

/*
 * Renders an upstream response through high's own output pipeline.
 *
 * This is the point of MITM mode: a streamed answer must look exactly like it
 * does when chatting directly - ghost text first, syntax highlighting swapped
 * in as lines complete. The bytes are still forwarded verbatim to the client;
 * this only affects what high prints on screen.
 */

// Handle one client connection: forward requests upstream and stream the
// responses back. Runs on its own thread so concurrent clients do not block.
//
// The response is relayed until HTTP framing says it is complete - waiting for
// the upstream to close would hang forever against a keep-alive server.
void handle_connection(int client_fd, const Options& opts) {
    // Give this connection its own output. The first client keeps the
    // terminal; every further concurrent one writes to
    // <config>/mitm/client-N.log so two conversations never interleave in one
    // window.
    //
    // Ownership is released when the connection that holds it ends. A plain
    // counter that only ever went up meant the terminal was never handed
    // back: one short-lived connection (a token count, a probe) that arrived
    // first kept it for the rest of the session, and every later connection -
    // the conversation the user is actually watching - was written to a file
    // instead. The slot numbers are reused for the same reason: a long
    // session would otherwise leave one log file behind per connection.
    static std::mutex g_terminal_mutex;
    static bool g_terminal_owned = false;
    static std::set<int> g_client_slots;

    OutputSink sink;
    std::ofstream sink_file;

    struct SinkGuard {
        OutputSink* prev;
        ~SinkGuard() { t_sink = prev; }
    } sink_guard{t_sink};

    // A connection only counts as a client once it has actually sent a
    // request. Counting on accept made a bare connect/close (a readiness
    // probe, or an idle keep-alive socket) look like a second concurrent
    // client - which diverted the real one's output to client-N.log.
    bool have_slot = false;
    bool owns_terminal = false;
    int slot = 0;
    struct ActiveGuard {
        bool* owns;
        int* slot;
        ~ActiveGuard() {
            std::lock_guard<std::mutex> lk(g_terminal_mutex);
            if (*owns) g_terminal_owned = false;
            if (*slot) g_client_slots.erase(*slot);
        }
    } active_guard{&owns_terminal, &slot};

    auto take_slot = [&]() {
        have_slot = true;
        {
            std::lock_guard<std::mutex> lk(g_terminal_mutex);
            if (!g_terminal_owned) {
                g_terminal_owned = true;
                owns_terminal = true;
            } else {
                // Lowest free slot (1 is the terminal): a long session would
                // otherwise leave one log file behind per connection.
                int n = 2;
                while (g_client_slots.count(n)) ++n;
                slot = n;
                g_client_slots.insert(n);
            }
        }
        if (owns_terminal) {
            t_sink = &sink;
            return;
        }

        const std::string dir = Config::instance().get_config_dir() + "/mitm";
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        char name[64];
        snprintf(name, sizeof(name), "/client-%d.log", slot);
        const std::string path = dir + name;
        // A slot is reused by whichever client comes next, so a log that has
        // been written to already gets a separator - otherwise two clients'
        // output runs together with nothing between them.
        std::error_code size_ec;
        const auto size = std::filesystem::file_size(path, size_ec);
        const bool fresh = size_ec || size == 0;
        sink_file.open(path, fresh ? std::ios::trunc : std::ios::app);
        if (sink_file.is_open()) {
            if (!fresh) {
                char stamp[32] = "";
                const std::time_t now = std::time(nullptr);
                struct tm tmv {};
                localtime_r(&now, &tmv);
                strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", &tmv);
                sink_file << "\n--- " << stamp << " ---\n";
            }
            // Announced before t_sink is set, so it lands on the terminal.
            say("[mitm] client " + std::to_string(slot) +
                ": output -> " + path);
            sink.out = &sink_file;
        }
        t_sink = &sink;
    };

    std::string carry;   // bytes read past the previous request
    std::string last_body;   // body of the most recent request
    while (true) {
        HttpRequest req;
        if (!read_request(client_fd, req, carry)) break;   // EOF or error
        if (!have_slot) take_slot();
        // A client using high as its HTTP proxy sends an absolute URL in the
        // request line; the upstream wants a path.
        normalize_request_target(req);
        last_body = req.decoded_body;

        display_request(req, opts);

        int upstream = connect_upstream(opts.upstream_host, opts.upstream_port);
        if (upstream < 0) {
            const char* msg =
                "HTTP/1.1 502 Bad Gateway\r\n"
                "Content-Length: 21\r\nConnection: close\r\n\r\n"
                "upstream unavailable\n";
            send_all(client_fd, msg, strlen(msg));
            say("\033[31m<-- upstream unreachable\033[0m");
            break;
        }

        {
            // No answer from this exchange yet: an interrupt before one
            // arrives is still worth keeping (the prompt was typed), while a
            // refusal below is not.
            std::lock_guard<std::mutex> lk(g_capture_mutex);
            g_last_status = -1;
        }
        std::string fwd_head = inject_auth(force_identity_encoding(req.head));
        if (!send_all(upstream, fwd_head.data(), fwd_head.size()) ||
            (!req.body.empty() &&
             !send_all(upstream, req.body.data(), req.body.size()))) {
            say("\033[31m<-- failed to forward request\033[0m");
            close(upstream);
            break;
        }

        // Stream the response straight back. Reading in small chunks and
        // writing immediately keeps SSE token streaming live.
        char buf[8192];
        bool head_done = false;
        std::string pending_head;
        ResponseRenderer renderer(g_print_mutex);

        long content_length = -1;   // -1 == unknown (chunked / until EOF)
        int response_status = -1;   // this exchange's HTTP status
        size_t body_sent = 0;
        bool chunked_body = false;
        // A response with neither Content-Length nor chunked framing ends
        // when the upstream closes the connection. The client can only see
        // that if we close ours too - otherwise it waits for a body end that
        // never arrives (curl sat there until its own timeout).
        bool close_delimited = false;
        // HEAD/204/304: headers only, no body to wait for.
        bool bodiless_response = false;

        while (true) {
            ssize_t n = recv_wait(upstream, buf, sizeof(buf));
            if (n <= 0) break;

            if (!head_done) {
                pending_head.append(buf, static_cast<size_t>(n));
                size_t end = pending_head.find("\r\n\r\n");
                if (end == std::string::npos) {
                    // Headers still incomplete - forward and keep reading.
                    if (!send_all(client_fd, buf, static_cast<size_t>(n)))
                        break;
                    continue;
                }

                display_response_head(pending_head.substr(0, end + 2));
                int resp_code = 0;
                {
                    // "HTTP/1.1 503 Service Unavailable" -> 503
                    const std::string& h = pending_head;
                    size_t sp = h.find(' ');
                    if (sp != std::string::npos) {
                        resp_code = atoi(h.c_str() + sp + 1);
                        response_status = resp_code;
                        std::lock_guard<std::mutex> lk(g_capture_mutex);
                        g_last_status = resp_code;
                    }
                }

                std::string head = pending_head.substr(0, end + 4);
                bool sse =
                    header_value(head, "Content-Type")
                        .find("text/event-stream") != std::string::npos;
                chunked_body =
                    header_value(head, "Transfer-Encoding").find("chunked") !=
                    std::string::npos;

                std::string cl = header_value(head, "Content-Length");
                if (!cl.empty()) {
                    // strtol() answers 0 for anything it cannot parse, and a
                    // length of 0 ends the relay right after the headers: a
                    // header like "Content-Length: abc" dropped the whole
                    // body. An unparseable length is an unknown one - the
                    // body ends when the upstream closes.
                    char* endp = nullptr;
                    const long parsed = strtol(cl.c_str(), &endp, 10);
                    const bool valid = endp && *endp == '\0' && parsed >= 0;
                    content_length = valid ? parsed : -1;
                }
                close_delimited = (content_length < 0 && !chunked_body);
                // A response to HEAD - and 204/304 - has no body at all,
                // whatever Content-Length says. Waiting for one blocked the
                // worker until the upstream closed, which a keep-alive
                // connection never does.
                //
                // Interim responses (1xx) are deliberately not in this list:
                // they are followed by the real response, so ending here
                // would drop it.
                bodiless_response =
                    req.method == "HEAD" || resp_code == 204 ||
                    resp_code == 304;

                bool gz =
                    header_value(head, "Content-Encoding").find("gzip") !=
                    std::string::npos;

                renderer.begin(sse, chunked_body, gz);

                // Body bytes that arrived alongside the headers.
                std::string rest = pending_head.substr(end + 4);
                if (!rest.empty()) {
                    renderer.feed(rest.data(), rest.size());
                    body_sent += rest.size();
                }
                head_done = true;
            } else {
                renderer.feed(buf, static_cast<size_t>(n));
                body_sent += static_cast<size_t>(n);
            }

            // Forward first: the client must never wait on our parsing.
            if (!send_all(client_fd, buf, static_cast<size_t>(n))) break;

            if (bodiless_response)
                break;   // HEAD/204/304: the headers were the whole response

            if (content_length >= 0 &&
                body_sent >= static_cast<size_t>(content_length))
                break;   // Content-Length framing complete

            // The renderer parses the chunk framing, so it knows exactly when
            // the terminating zero-length chunk arrived. Scanning the body for
            // "0\r\n\r\n" truncated any payload that happened to contain those
            // bytes.
            if (chunked_body && renderer.saw_end_of_body)
                break;   // chunked terminator seen
        }

        // The upstream closed without answering at all (a wedged server, or
        // one that dropped the connection): say so instead of leaving the
        // client waiting for a response that will never come.
        if (!head_done) {
            static const char kBadGateway[] =
                "HTTP/1.1 502 Bad Gateway\r\n"
                "Content-Length: 22\r\nConnection: close\r\n\r\n"
                "upstream closed early\n";
            send_all(client_fd, kBadGateway, sizeof(kBadGateway) - 1);
            say("\033[31m<-- upstream closed without answering\033[0m");
        }

        renderer.finish();
        close(upstream);

        {
            // Request and answer together: another connection may be
            // mid-request, and pairing its prompt with this answer would
            // save a conversation that never happened.
            std::lock_guard<std::mutex> lk(g_capture_mutex);
            g_last_exchange.request = req.decoded_body;
            g_last_exchange.answer = renderer.answer_text();
            // The status belongs to this exchange too: another connection's
            // 4xx must not decide whether this one is worth saving.
            g_last_exchange.status = response_status;
        }

        // Interrupted (Ctrl+C / SIGTERM): keep the exchange we just
        // proxied - same behaviour as a normal run being interrupted.
        if (g_interrupted.load() || g_terminate.load()) {
            // save_captured is once-only; the shutdown path will find
            // nothing left to do.
            if (response_status < 400)
                save_captured(req.decoded_body, renderer.answer_text());
            break;
        }

        // The upstream closed before finishing what it promised: a
        // Content-Length that was not delivered, or a chunked body without
        // its terminating chunk. Forwarding the part that arrived and
        // keeping the client connection open leaves it waiting for bytes
        // that will never come - EOF is how HTTP/1.x reports a truncated
        // response.
        //
        // A response that has no body at all is not short: HEAD carries the
        // Content-Length of the body it would have sent, and 204/304 never
        // have one. Counting those as truncated reported "upstream closed
        // mid-response" for every HEAD the client made.
        const bool short_body =
            !bodiless_response &&
            ((content_length >= 0 &&
              body_sent < static_cast<size_t>(content_length)) ||
             (chunked_body && !renderer.saw_end_of_body));
        if (short_body) {
            say("\033[31m<-- upstream closed mid-response\033[0m");
            break;
        }

        // A body framed by "until the upstream closes" ends here: close the
        // client connection so it sees the end of the response too.
        if (close_delimited) break;

        // Honour Connection: close / HTTP/1.0, otherwise serve the next
        // request on this same client connection.
        bool keep_alive = req.head.find("HTTP/1.0") == std::string::npos;
        if (header_value(req.head, "Connection").find("close") !=
            std::string::npos)
            keep_alive = false;

        if (!keep_alive) break;
    }

    // Interrupted while idle (between requests): the request we already saw
    // is still worth keeping - that is what "incomplete" means here. Not when
    // the backend refused it: there is no exchange to keep.
    int last_status;
    {
        std::lock_guard<std::mutex> lk(g_capture_mutex);
        last_status = g_last_status;
    }
    if (!last_body.empty() && last_status < 400 &&
        (g_interrupted.load() || g_terminate.load()))
        save_captured(last_body, std::string());

    close(client_fd);
}

} // namespace

void notify_shutdown() {
    if (g_shutdown_pipe[1] >= 0) {
        char c = 'x';
        ssize_t ignored = write(g_shutdown_pipe[1], &c, 1);
        (void)ignored;
    }
}

int run(const Options& options) {
    // Route every std::cout write through the per-client sink, so a second
    // concurrent client does not scribble into the first one's window.
    static SinkBuf sink_buf;
    g_console_buf = std::cout.rdbuf(&sink_buf);

    if (pipe(g_shutdown_pipe) != 0) {
        Logger::error("[mitm] cannot create shutdown pipe");
        return 1;
    }

    int listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) {
        Logger::error("[mitm] cannot create listening socket");
        return 1;
    }

    int one = 1;
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(options.listen_port));
    if (inet_pton(AF_INET, options.listen_host.c_str(), &addr.sin_addr) != 1)
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    if (bind(listen_fd, reinterpret_cast<struct sockaddr*>(&addr),
             sizeof(addr)) < 0) {
        Logger::error("[mitm] cannot bind %s:%d",
                      options.listen_host.c_str(), options.listen_port);
        close(listen_fd);
        return 1;
    }

    if (listen(listen_fd, 16) < 0) {
        Logger::error("[mitm] listen failed");
        close(listen_fd);
        return 1;
    }

    say("\033[2mhigh mitm: listening on " + options.listen_host + ":" +
        std::to_string(options.listen_port) + " -> " +
        options.upstream_host + ":" + std::to_string(options.upstream_port) +
        "\033[0m");

    // One thread per connection, reaped as they finish: keeping every
    // finished thread joinable until shutdown grew the process by ~12 KB
    // per connection it had ever served (measured over 3000 connections).
    struct Worker {
        std::thread thread;
        std::shared_ptr<std::atomic<bool>> done;
    };
    std::vector<Worker> workers;

    // Poll rather than block in accept() so SIGINT/SIGTERM shut the proxy
    // down promptly instead of waiting for the next connection.
    while (g_running.load()) {
        struct pollfd pfd{};
        pfd.fd = listen_fd;
        pfd.events = POLLIN;

        int ready = poll(&pfd, 1, 200);
        if (ready < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (ready == 0 || !(pfd.revents & POLLIN)) continue;

        struct sockaddr_in peer{};
        socklen_t plen = sizeof(peer);
        int client_fd =
            accept(listen_fd, reinterpret_cast<struct sockaddr*>(&peer), &plen);

        if (client_fd < 0) {
            if (errno == EINTR || errno == ECONNABORTED) continue;
            break;
        }

        auto done = std::make_shared<std::atomic<bool>>(false);
        workers.push_back({std::thread([client_fd, &options, done] {
                               handle_connection(client_fd, options);
                               done->store(true);
                           }),
                           done});
        for (auto it = workers.begin(); it != workers.end();) {
            if (it->done->load()) {
                it->thread.join();
                it = workers.erase(it);
            } else {
                ++it;
            }
        }
    }

    close(listen_fd);
    for (auto& w : workers)
        if (w.thread.joinable()) w.thread.join();

    // Ctrl+C with nothing in flight: the last exchange is still worth
    // keeping, so save it here rather than losing it. The lock is released
    // before saving - save_captured takes g_save_mutex itself.
    std::string request_body;
    std::string answer;
    {
        std::lock_guard<std::mutex> lk(g_capture_mutex);
        if (!g_last_exchange.request.empty() &&
            (g_interrupted.load() || g_terminate.load())) {
            request_body = g_last_exchange.request;
            answer = g_last_exchange.answer;
        }
    }
    int last_status;
    {
        std::lock_guard<std::mutex> lk(g_capture_mutex);
        last_status = g_last_exchange.status;
    }
    // An exchange the upstream refused (4xx/5xx) has no answer to keep.
    if (!request_body.empty() && last_status < 400)
        save_captured(request_body, answer);

    close(g_shutdown_pipe[0]);
    close(g_shutdown_pipe[1]);
    g_shutdown_pipe[0] = g_shutdown_pipe[1] = -1;

    return 0;
}

} // namespace MitmProxy