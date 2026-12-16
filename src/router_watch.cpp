#include "router_watch.hpp"

#include "chat_controller.hpp"
#include "common.hpp"      // get_terminal_width, trim_to_width
#include "config.hpp"   // g_running / g_interrupted (Ctrl-C)
#include "sse_parser.hpp"
#include "stream_display.hpp"
#include "tool_display.hpp"
#include "sse_renderer.hpp"
#include "tool_config.hpp"      // tool-call rendering rules (shared with mitm)
#include "terminal_guard.hpp"   // EchoGuard: raw-ish stdin so ^C arrives as a byte    // same renderer as chat/mitm: markdown,
                                 // syntax highlighting, -F/--preview

#include <algorithm>   // std::min in the session picker
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>   // free() for json_dumps
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <curl/curl.h>
#include <jansson.h>
#include "json_utils.hpp"
#include <csignal>
#include <fcntl.h>
#include <poll.h>      // the session picker reads keys without blocking
#include <termios.h>
#include <unistd.h>

namespace RouterWatch {

namespace {

std::mutex g_out_mutex;

// Watch installs its own SIGINT/SIGTERM handler: Ctrl-C must stop the view
// even if something else in high has replaced or ignored the global one.
std::atomic<bool> g_watch_stop{false};

extern "C" void watch_signal(int) {
    g_watch_stop.store(true);
}

bool interrupted() {
    return g_watch_stop.load() || g_interrupted.load();
}

bool use_color() {
    static const bool enabled = [] {
        if (getenv("NO_COLOR")) return false;
        return isatty(STDOUT_FILENO) != 0;
    }();
    return enabled;
}

const char* C(const char* code) { return use_color() ? code : ""; }

#define RESET   "\033[0m"
#define BOLD    "\033[1m"
#define DIM     "\033[2m"
#define RED     "\033[31m"
#define GREEN   "\033[32m"
#define YELLOW  "\033[33m"
#define BLUE    "\033[34m"
#define CYAN    "\033[36m"

size_t write_to_string(char* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* out = static_cast<std::string*>(userdata);
    out->append(ptr, size * nmemb);
    return size * nmemb;
}

// How long one /router/status fetch may take.
//
// The router answers in a few milliseconds when idle, but it also asks each
// backend for its slot state while building the snapshot, and a llama.cpp
// that is prefilling does not answer /health at all - measured over 3 s. Two
// such backends used to outlast this timeout, so watch reported "cannot
// reach ... HTTP 0" while the router was answering fine (the probes are
// bounded now, but a status poll can still take ~1 s under load).
constexpr long STATUS_TIMEOUT_MS = 4000;

// GET a URL into `out`.  Returns the HTTP status (0 on transport failure).
//
// On a transport failure `why` receives curl's own description of it.  "HTTP
// 0" alone told an operator nothing: a router that is slow to answer, one
// whose port is closed and one that is not running at all all printed the
// same thing.
long http_get(const std::string& url, std::string& out, long timeout_ms,
              std::string* why = nullptr) {
    CURL* curl = curl_easy_init();
    if (!curl) return 0;

    char errbuf[CURL_ERROR_SIZE] = {0};
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_to_string);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &out);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, timeout_ms);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 2000L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "high-watch/1.0");
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, errbuf);
    // Abort an in-flight status fetch as soon as Ctrl-C arrives: otherwise
    // the loop can sit here for the whole timeout before noticing.
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION,
                     +[](void*, curl_off_t, curl_off_t, curl_off_t, curl_off_t) -> int {
                         return interrupted() ? 1 : 0;
                     });

    const CURLcode rc = curl_easy_perform(curl);
    long status = 0;
    if (rc == CURLE_OK) {
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    } else if (why) {
        *why = errbuf[0] ? errbuf : curl_easy_strerror(rc);
    }
    curl_easy_cleanup(curl);
    return rc == CURLE_OK ? status : 0;
}

// How to describe a failed fetch: the HTTP status when there was one, and
// otherwise what went wrong on the wire.
std::string http_failure(long code, const std::string& why) {
    if (code != 0) return "HTTP " + std::to_string(code);
    return why.empty() ? "no response" : why;
}

std::string human_ms(json_t* v) {
    const double ms = json_number_value(v);
    char buf[32];
    if (ms >= 1000.0) snprintf(buf, sizeof(buf), "%.1fs", ms / 1000.0);
    else              snprintf(buf, sizeof(buf), "%dms", static_cast<int>(ms));
    return buf;
}

// One renderer per request, driven by high's own SSE parser - the same
// pipeline mitm uses (SSEParser -> StreamDisplay), so both modes format
// identically: think tags, code fences and highlighting included.
struct WatchStream {
    StreamDisplay display;
    SSEParser parser;
    bool started = false;

    // Shared SSE -> display pipeline (see sse_renderer.hpp): text, reasoning
    // and tool calls all render the same way mitm does.
    SseRenderer sse_{[this](const std::string& text, bool reasoning) {
        display.feed(text, reasoning);
    }};

    void begin() {
        display.begin();
        parser.set_callback([this](const SSEParser::Event& ev) {
            sse_.feed_event(ev);
        });
    }

    void feed(const std::string& raw) { parser.feed(raw.data(), raw.size()); }

    void end() { sse_.finish(); display.finish(); }
};

std::map<std::string, WatchStream> g_streams;   // guarded by g_out_mutex

// Only one client paints the terminal. The first stream keeps stdout; any
// concurrent one writes to <config>/watch/client-N.log - the same policy as
// --mitm, so two clients never interleave into one window.
std::string g_primary_id;

// Requests seen to start (or stream) and not yet ended: id -> last event.
//
// A request whose end never arrives - its events were missed while the
// stream was reconnecting, or an older router published a different id for
// one client request - used to hold stdout for good: every later answer went
// to a client-N.log file instead of the terminal and --watch looked like it
// had stopped printing. Knowing which requests are still alive lets
// sink_for() take the terminal back.
std::map<std::string, std::time_t> g_active_ids;

// How long a request may go silent before its claim on the terminal is
// dropped. A generation that produces no output at all (a long prefill) can
// be quiet for minutes, so this only has to beat "forever" - and it only
// applies to a request the router no longer lists as running (see sink_for).
// HIGH_WATCH_IDLE_TTL overrides it so a test can exercise the reclaim path
// without waiting two minutes.
int active_id_ttl_seconds() {
    static const int ttl = [] {
        const char* env = std::getenv("HIGH_WATCH_IDLE_TTL");
        const int v = env ? atoi(env) : 0;
        return v > 0 ? v : 120;
    }();
    return ttl;
}

// Highest event sequence number seen so far, from the "seq" field every
// event carries. A reconnect asks for what came after it (?since=), so an
// answer that spans one is not silently cut in half.
long long g_last_seq = 0;

// The requests /router/status reports as running right now: the authoritative
// answer to "is that request still alive?". An end event can be missed (the
// events stream reconnected in between), but the router's own list cannot.
std::set<std::string> g_router_active;
// Whether the request holding the terminal was ever listed as running. Only
// then does its absence from a later snapshot mean it is over: a router that
// reports no ids at all (or has not answered yet) must not cost an active
// client its terminal.
bool g_primary_seen_active = false;

struct Sink {
    std::unique_ptr<std::ofstream> file;
    int slot = 0;   // client-N.log number, reused once the request ends
};
std::map<std::string, Sink> g_sinks;

// Route std::cout to `out` for the duration of a render (RAII).
struct CoutTo {
    std::streambuf* prev;
    explicit CoutTo(std::ostream& out) : prev(std::cout.rdbuf(out.rdbuf())) {}
    ~CoutTo() { std::cout.rdbuf(prev); }
};

// printf writes to the C stdout FILE*, which CoutTo does not redirect - a
// per-client line printed with it would land on the terminal no matter whose
// sink is active. Format into std::cout instead.
static void out_line(const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    std::cout << buf;
}

// The stream this request's output should go to.
//
// Every line belonging to a request - the header, its start/end markers and
// the rendered answer - must come from here. Printing any of them straight to
// stdout put a second client's lines into the first one's window (and made
// --watch look like it was repeating itself).
//
// The assignment is sticky: once a request has been given its own log it keeps
// writing there even after the primary finishes, so an answer never jumps from
// a file into stdout halfway through.
std::ostream& sink_for(const std::string& id) {
    // An event without a request id cannot be attributed to anyone; keep it on
    // the terminal rather than inventing a client for it.
    if (id.empty()) return std::cout;

    auto it = g_sinks.find(id);
    if (it != g_sinks.end()) return *it->second.file;

    // The terminal belongs to a request only while that request is alive. If
    // its end never arrived, the next client would otherwise be sent to a
    // file for the rest of the watch's life.
    if (!g_primary_id.empty() && g_primary_id != id) {
        auto active = g_active_ids.find(g_primary_id);
        // The router's own list is the authority on whether a request is
        // still running: it cannot miss an end event the way this stream can.
        const bool listed = g_router_active.count(g_primary_id) > 0;
        const bool gone =
            // Its end arrived, or it was never seen at all.
            active == g_active_ids.end()
            // The router listed it as running and no longer does: the
            // request is over and its end event was lost on the way here.
            || (g_primary_seen_active && !listed)
            // Backstop for a request the router itself has forgotten about
            // (an entry that never got cleaned up): silence this long means
            // nothing is coming. It must not fire while the router still
            // lists the request - a long prefill produces no output for
            // minutes, and taking the terminal away mid-answer is exactly
            // what this mechanism exists to prevent.
            || (!listed &&
                std::time(nullptr) - active->second > active_id_ttl_seconds());
        if (gone) {
            g_primary_id.clear();
            g_primary_seen_active = false;
        }
    }

    if (g_primary_id.empty() || g_primary_id == id) {
        if (g_primary_id != id) g_primary_seen_active = false;
        g_primary_id = id;
        return std::cout;
    }

    const std::string dir =
        Config::instance().get_config_dir() + "/watch";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);

    // Reuse the lowest free slot: a long watch would otherwise leave one log
    // file behind per concurrent request.
    int slot = 1;
    for (;;) {
        ++slot;
        bool used = false;
        for (const auto& kv : g_sinks)
            if (kv.second.slot == slot) { used = true; break; }
        if (!used) break;
    }

    char name[64];
    snprintf(name, sizeof(name), "/client-%d.log", slot);

    // A slot is reused by whichever client comes next, so a log that has
    // been written to already gets a separator - otherwise two clients'
    // output runs together with nothing between them. One that grew past
    // the cap starts over: a watch left running for days would otherwise
    // fill the disk.
    constexpr std::uintmax_t kMaxLogBytes = 4u * 1024 * 1024;
    const std::string path = dir + name;
    std::error_code size_ec;
    const auto size = std::filesystem::file_size(path, size_ec);
    const bool fresh = size_ec || size == 0 || size > kMaxLogBytes;

    Sink s;
    s.slot = slot;
    s.file = std::make_unique<std::ofstream>(
        path, fresh ? std::ios::trunc : std::ios::app);

    if (s.file && *s.file && !fresh) {
        char stamp[32] = "";
        const std::time_t now = std::time(nullptr);
        struct tm tmv {};
        localtime_r(&now, &tmv);
        strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", &tmv);
        *s.file << "\n--- " << stamp << "  client " << id << " ---\n";
    }
    return *g_sinks.emplace(id, std::move(s)).first->second.file;
}

// The request is over: drop its sink (closing the file) and free stdout for
// whichever client comes next.
void release_sink(const std::string& id) {
    if (id.empty()) return;
    if (id == g_primary_id) {
        g_primary_id.clear();
        return;
    }
    g_sinks.erase(id);
}

// --session SUBSTR: follow only the requests that mention it. Set once from
// the options; empty means "everything".
std::string g_session_filter;

// Requests whose start matched the filter. Their later events are followed
// even when they carry no matching field: a request_end without one would
// otherwise be dropped, leaving its renderer unflushed and its sink open.
std::set<std::string> g_followed_ids;

// Does this event belong to a request we are following? The substring is
// matched against the router's session key first (what actually identifies a
// conversation), then the client address, its user agent and the model - all
// an operator has when a request carried nothing to identify it.
bool session_matches(json_t* e) {
    if (g_session_filter.empty()) return true;

    const char* id = json_str(e, "id");
    const char* kind = json_str(e, "kind");

    // The end of a request we are already following always belongs to us.
    if (id && kind && strcmp(kind, "request_end") == 0 &&
        g_followed_ids.count(id))
        return true;

    for (const char* key : {"session", "client", "ua", "model"}) {
        const char* v = json_str(e, key);
        if (v && std::string(v).find(g_session_filter) != std::string::npos) {
            if (id) g_followed_ids.insert(id);
            return true;
        }
    }
    return false;
}


// Render a chunk of model output for one request.
void print_stream_event(json_t* e) {
    const char* id = json_str(e, "id");
    // Prefer the raw bytes: high parses them with its own SSE parser so the
    // rendering matches mitm exactly.  `text` is only a fallback.
    const char* raw = json_str(e, "raw");
    const char* text = raw && *raw ? raw : json_str(e, "text");
    if (!id || !text || !*text) return;

    std::lock_guard<std::mutex> lock(g_out_mutex);
    WatchStream& st = g_streams[id];
    if (!st.started) {
        const char* endpoint = json_str(e, "endpoint");
        const char* model = json_str(e, "model");
        const char* client = json_str(e, "client");
        const char* prompt = json_str(e, "prompt");
        const char* tools = json_str(e, "tool_results");
        // The header belongs to this request's sink too - printing it on
        // stdout put a second client's banner in the first one's window.
        CoutTo redirect(sink_for(id));
        // Endpoint, model and user agent all come from the request: an
        // escape sequence in one would repaint the display.
        out_line("\n%s──%s %s  %s%s%s  %s(%s)%s\n", C(DIM), C(RESET),
                 sanitize_for_terminal(endpoint ? endpoint : "").c_str(),
                 C(BOLD),
                 sanitize_for_terminal(model ? model : "").c_str(), C(RESET),
                 C(CYAN),
                 sanitize_for_terminal(client ? client : "?").c_str(),
                 C(RESET));
        // Labelled like the messages they are: what the client sent
        // ([user]) and what a tool returned ([tool]).
        if (prompt && *prompt)
            out_line("%s   [user] %s%s\n", C(DIM),
                     sanitize_for_terminal(prompt).c_str(), C(RESET));
        // Tool output arrives as a few lines now; indent the continuation
        // ones so they read as one block rather than ragged text.
        if (tools && *tools) {
            std::string first(sanitize_for_terminal(tools));
            size_t nl = first.find('\n');
            out_line("%s   [tool] %.*s%s\n", C(YELLOW),
                     static_cast<int>(nl == std::string::npos ? first.size() : nl),
                     first.c_str(), C(RESET));
            for (size_t pos = nl; pos != std::string::npos;) {
                size_t next = first.find('\n', pos + 1);
                out_line("%s         %.*s%s\n", C(YELLOW),
                         static_cast<int>(next == std::string::npos
                                              ? first.size() - (pos + 1)
                                              : next - (pos + 1)),
                         first.c_str() + pos + 1, C(RESET));
                pos = next;
            }
        }
        st.begin();
        st.started = true;
    }
    {
        CoutTo redirect(sink_for(id));
        if (raw && *raw) {
            st.feed(raw);          // parsed and rendered like mitm
        } else {
            st.display.feed(text);  // plain text fallback
        }
        std::cout.flush();
    }
}

// One line per event - appended, never redrawn.
void print_event(const std::string& json_line) {
    json_error_t err;
    json_t* e = json_loads(json_line.c_str(), 0, &err);
    if (!e) return;

    // --session: everything about a request we are not following is
    // dropped, including its start/end markers - otherwise the filter would
    // only hide the answer and leave the headers behind.
    if (!session_matches(e)) {
        json_decref(e);
        return;
    }

    // Remember how far the stream has been read: a reconnect resumes from
    // here instead of starting at "now" and losing what happened in between.
    {
        json_t* seq_j = json_object_get(e, "seq");
        if (json_is_integer(seq_j)) {
            const long long seq = static_cast<long long>(json_integer_value(seq_j));
            std::lock_guard<std::mutex> lock(g_out_mutex);
            if (seq > g_last_seq) g_last_seq = seq;
        }
    }

    const char* kind = json_str(e, "kind");
    const char* id = json_str(e, "id");

    // Remember which requests are still running: sink_for() uses this to
    // notice that the request holding the terminal is gone (see g_active_ids).
    if (id && *id) {
        std::lock_guard<std::mutex> lock(g_out_mutex);
        if (kind && strcmp(kind, "request_end") == 0)
            g_active_ids.erase(id);
        else
            g_active_ids[id] = std::time(nullptr);
    }

    if (kind && strcmp(kind, "stream") == 0) {
        print_stream_event(e);
        // Stream events are the bulk of what a watch receives - one per
        // progress update. Returning without this leaked the parsed tree for
        // every chunk: a watch left running grew by ~300 KB per request
        // (measured), which is how it reached hundreds of MB in an afternoon.
        json_decref(e);
        return;
    }
    if (kind && strcmp(kind, "request_end") == 0) {
        // Close the renderer for that request so code blocks are terminated.
        std::lock_guard<std::mutex> lock(g_out_mutex);
        auto it = g_streams.find(id ? id : "");
        if (it != g_streams.end()) {
            {
                CoutTo redirect(sink_for(id ? id : ""));
                it->second.end();   // flush any open tool call, then finish
                std::cout << "\n" << C(DIM) << "── done" << C(RESET) << "\n";
                std::cout.flush();
            }
            g_streams.erase(it);
        }
    }

    const char* endpoint = json_str(e, "endpoint");
    const char* backend = json_str(e, "backend");
    const char* model = json_str(e, "model");
    const char* client = json_str(e, "client");
    json_t* status_j = json_object_get(e, "status");
    const long status = json_is_integer(status_j) ? json_integer_value(status_j) : 0;
    const bool is_start = kind && strcmp(kind, "request_start") == 0;

    {
        std::lock_guard<std::mutex> lock(g_out_mutex);
        // Same sink as the answer: a second client's start/end markers used to
        // print on stdout and land in the first client's window.
        CoutTo redirect(sink_for(id ? id : ""));
        if (is_start) {
            out_line("%s→%s %-26s %s%-9s%s %s%s%s\n",
                     C(BLUE), C(RESET),
                     sanitize_for_terminal(endpoint ? endpoint : "").c_str(),
                     C(CYAN),
                     sanitize_for_terminal(backend ? backend : "-").c_str(),
                     C(RESET), C(DIM),
                     sanitize_for_terminal(model ? model : "").c_str(),
                     C(RESET));
        } else {
            const char* color = status >= 400 ? RED : GREEN;
            out_line("\n%s←%s %-26s %s%-4ld%s %s%s%s\n",
                     C(color), C(RESET),
                     sanitize_for_terminal(endpoint ? endpoint : "").c_str(),
                     C(BOLD), status, C(RESET), C(DIM),
                     sanitize_for_terminal(client ? client : "").c_str(),
                     C(RESET));
        }
        std::cout.flush();
    }

    // The request is over: free its sink (and stdout for the next client).
    if (kind && strcmp(kind, "request_end") == 0) {
        std::lock_guard<std::mutex> lock(g_out_mutex);
        release_sink(id ? id : "");
        g_followed_ids.erase(id ? id : "");
    }

    json_decref(e);   // one event per line: without this every event leaked
}

// Stream /router/events and print every event as it arrives.
// Stream /router/events on one long-lived connection.
//
// A plain easy handle would block until the transfer ends, so Ctrl-C could
// only be noticed by timing the request out and reconnecting (which hammered
// the router with a new SSE stream every second).  curl_multi lets us poll
// with a short timeout instead: one connection stays open for as long as the
// watch runs, and we still react to Ctrl-C immediately.
void follow_events(const std::string& url, const std::atomic<bool>& stop) {
  // Reconnect in a loop rather than recursing. The router closes
  // /router/events at its deadline (and any network hiccup ends the stream),
  // and each reconnect used to add a stack frame - over a long watch that grew
  // without bound until it crashed ("stuck after a while"). A loop keeps
  // memory flat.
  //
  // An endpoint that never opens (404 on an older router, something in
  // between) was retried forever in silence: the backend line kept updating
  // from /router/status while no request output ever appeared. Say it once.
  bool reported_bad_status = false;
  while (!stop.load() && !interrupted()) {
    CURLM* multi = curl_multi_init();
    if (!multi) return;
    CURL* curl = curl_easy_init();
    if (!curl) { curl_multi_cleanup(multi); break; }

    struct LineBuffer { std::string pending; } buf;
    auto cb = +[](char* ptr, size_t size, size_t nmemb, void* userdata) -> size_t {
        const size_t total = size * nmemb;
        auto* b = static_cast<LineBuffer*>(userdata);
        b->pending.append(ptr, total);
        size_t pos;
        while ((pos = b->pending.find('\n')) != std::string::npos) {
            std::string line = b->pending.substr(0, pos);
            b->pending.erase(0, pos + 1);
            if (line.rfind("data: ", 0) == 0) print_event(line.substr(6));
        }
        return total;
    };

    // Resume where the last connection stopped. The router keeps a ring of
    // recent events and serves everything after ?since=; without it every
    // reconnect (the stream is closed at its deadline) dropped whatever
    // happened while we were away - a request's start, or its end.
    std::string resume_url = url;
    {
        long long since;
        {
            std::lock_guard<std::mutex> lock(g_out_mutex);
            since = g_last_seq;
        }
        if (since > 0) resume_url += "?since=" + std::to_string(since);
    }

    curl_easy_setopt(curl, CURLOPT_URL, resume_url.c_str());
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &buf);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "high-watch/1.0");
    // Abort as soon as Ctrl-C sets the global flag; a finite timeout keeps
    // this loop responsive even when the stream is idle (libcurl only calls
    // the progress callback while data flows).
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION,
                     +[](void*, curl_off_t, curl_off_t, curl_off_t, curl_off_t) -> int {
                         return interrupted() ? 1 : 0;
                     });
    curl_multi_add_handle(multi, curl);

    int running = 1;
    while (running && !stop.load() && !interrupted()) {
        CURLMcode mc = curl_multi_perform(multi, &running);
        if (mc != CURLM_OK) break;
        if (!running) break;   // server closed the stream: reconnect below
        int numfds = 0;
        curl_multi_poll(multi, nullptr, 0, 200, &numfds);   // 200 ms slices
    }

    long code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);

    curl_multi_remove_handle(multi, curl);
    curl_easy_cleanup(curl);
    curl_multi_cleanup(multi);

    // A request that ended while we were disconnected will never send its
    // end event - the router streams from "now", it does not replay. Drop
    // what is left of those, or they would hold a renderer (and possibly
    // stdout) for the rest of the run. Anything /router/status still lists
    // as running keeps its state: its answer continues after the reconnect.
    {
        std::lock_guard<std::mutex> lock(g_out_mutex);
        auto gone = [](const std::string& id) {
            return !g_router_active.count(id);
        };
        for (auto it = g_streams.begin(); it != g_streams.end(); ) {
            if (gone(it->first)) it = g_streams.erase(it); else ++it;
        }
        for (auto it = g_sinks.begin(); it != g_sinks.end(); ) {
            if (gone(it->first)) it = g_sinks.erase(it); else ++it;
        }
        for (auto it = g_active_ids.begin(); it != g_active_ids.end(); ) {
            if (gone(it->first)) it = g_active_ids.erase(it); else ++it;
        }
        for (auto it = g_followed_ids.begin(); it != g_followed_ids.end(); ) {
            if (gone(*it)) it = g_followed_ids.erase(it); else ++it;
        }
        // The terminal is only given up when its request is gone too.
        if (!g_primary_id.empty() && gone(g_primary_id)) {
            g_primary_id.clear();
            g_primary_seen_active = false;
        }
    }

    if (stop.load() || interrupted()) break;

    // 0 means the transfer never got a response at all - that is what the
    // status poll reports; here only an HTTP error on the stream itself
    // matters.
    if (code != 0 && code != 200) {
        if (!reported_bad_status) {
            fprintf(stderr, "cannot follow %s (HTTP %ld) - retrying\n",
                    url.c_str(), code);
            reported_bad_status = true;
        }
    } else if (code == 200) {
        reported_bad_status = false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(500));  // then reconnect
  }
}

// ---------------------------------------------------------------------------
// Session list
// ---------------------------------------------------------------------------

// One conversation in flight, as /router/status reports it. `key` is what
// --session matches: the router's sticky key (metadata.user_id and friends),
// or - for a request that carried nothing to identify its conversation - the
// client address plus user agent.
struct SessionRow {
    std::string key;
    std::string client;
    std::string ua;
    std::string model;
    std::string endpoint;
    std::string backend;   // host:port serving it
    // Seconds since this request last produced output. A request that has
    // been quiet for a while is prefilling (or thinking); one that keeps
    // writing is decoding. -1 when the router did not say.
    long idle_s = -1;
};

std::string field_or(json_t* obj, const char* key, const char* fallback) {
    const char* v = json_str(obj, key);
    return (v && *v) ? v : fallback;
}

// The sessions currently in flight, one row each, newest first.
//
// A request that named no session of its own is grouped by client and user
// agent: those are all an operator can tell it apart by, and they are what
// --session matched before the router reported a key at all.
std::vector<SessionRow> fetch_sessions(const std::string& status_url,
                                       bool& reachable) {
    std::vector<SessionRow> rows;
    reachable = false;
    std::string body;
    if (http_get(status_url, body, STATUS_TIMEOUT_MS) != 200) return rows;

    json_error_t err;
    JsonPtr root(json_loads(body.c_str(), 0, &err));
    if (!root) return rows;

    json_t* active = json_object_get(root.get(), "active");
    if (!json_is_array(active)) {
        // An idle router used to answer {"active":{}}: cjson encodes an
        // empty Lua table as an object unless told otherwise. That is still
        // a reachable router with nothing in flight.
        if (json_is_object(active) && json_object_size(active) == 0) {
            reachable = true;
        }
        return rows;
    }
    reachable = true;

    std::set<std::string> seen;
    size_t i;
    json_t* a;
    json_array_foreach(active, i, a) {
        // A malformed entry (null, a string) is not a session; skipping it
        // keeps the list honest instead of showing an empty row.
        if (!json_is_object(a)) continue;
        SessionRow row;
        const char* session = json_str(a, "session");
        row.client = field_or(a, "client", "");
        row.ua = field_or(a, "ua", "");
        if (session && *session) {
            row.key = session;
        } else {
            // No key from the router: fall back to what identifies it here.
            row.key = row.client + "|" + row.ua;
        }
        if (!seen.insert(row.key).second) continue;   // one row per session
        row.model = field_or(a, "model", "");
        row.endpoint = field_or(a, "endpoint", "");
        row.backend = field_or(a, "backend", "");
        // `updated` is when the request last produced output; `started` is
        // the fallback for a router that predates it.
        json_t* at = json_object_get(a, "updated");
        if (!json_is_number(at)) at = json_object_get(a, "started");
        if (json_is_number(at)) {
            // The router stamps this with ngx.now(), which carries
            // sub-second precision: comparing against time(nullptr) (whole
            // seconds) made a request that had just produced output look
            // like it was in the future, and the age was dropped.
            const double last = json_number_value(at);
            const double now = std::chrono::duration<double>(
                std::chrono::system_clock::now().time_since_epoch()).count();
            if (last > 0 && now >= last)
                row.idle_s = static_cast<long>(now - last);
        }
        rows.push_back(std::move(row));
    }
    return rows;
}

// A short label for a sticky key: the router's keys are hashes ("cc:<md5>"),
// and only their first characters are needed to tell two of them apart.
std::string shorten_key(const std::string& key) {
    const size_t keep = 12;
    if (key.size() <= keep + 3) return key;
    return key.substr(0, keep) + "...";
}

// One session as a single line of plain text: what an operator needs to tell
// two of them apart. Kept free of escapes so it can be cut to the terminal
// width - a row that wraps makes the redraw step back over the wrong number
// of lines and stacks copies of the list on screen.
std::string session_row_text(const SessionRow& r) {
    std::ostringstream out;
    // Client and user agent come from the request: an escape sequence in
    // one of them would move the cursor around the picker.
    out << shorten_key(sanitize_for_terminal(r.key));
    if (!r.client.empty() || !r.ua.empty()) {
        out << "  " << sanitize_for_terminal(r.client);
        if (!r.ua.empty()) out << " " << sanitize_for_terminal(r.ua);
    }
    if (!r.model.empty()) out << "  " << sanitize_for_terminal(r.model);
    if (!r.endpoint.empty()) out << "  " << sanitize_for_terminal(r.endpoint);
    // Which backend is serving it: the port is what tells two copies of the
    // same model apart.
    if (!r.backend.empty()) {
        const size_t colon = r.backend.rfind(':');
        out << "  :" << sanitize_for_terminal(
            colon == std::string::npos ? r.backend : r.backend.substr(colon + 1));
    }
    // How long since this request last produced output: a session that has
    // been quiet for a while is prefilling, one that keeps writing is
    // decoding.
    if (r.idle_s >= 0) out << "  " << r.idle_s << "s";
    return out.str();
}

// Cut a line to `width` columns so it cannot wrap.
std::string fit_line(const std::string& text, size_t width) {
    if (width == 0 || calculate_display_width_no_ansi(text) <= width)
        return text;
    return trim_to_width(text, width);
}

// Print the sessions in flight, one per line - what a redirected watch gets
// instead of a picker.
void print_sessions(const std::vector<SessionRow>& rows) {
    if (rows.empty()) {
        printf("no sessions in flight\n");
        return;
    }
    const size_t width = get_terminal_width();
    printf("%s%d session%s in flight%s\n", C(BOLD), (int)rows.size(),
           rows.size() == 1 ? "" : "s", C(RESET));
    for (size_t i = 0; i < rows.size(); ++i) {
        const std::string text = session_row_text(rows[i]);
        printf("  %2zu  %s\n", i + 1,
               fit_line(text, width > 8 ? width - 7 : 60).c_str());
    }
}

// Ask which session to follow when none was named on the command line.
//
// On a terminal this is an arrow-key picker; with stdout redirected (a log
// file, a pipe) there is nobody to answer, so the list is printed and every
// session stays in view. Returns the chosen key, or "" for all of them.
std::string choose_session(const std::vector<SessionRow>& rows) {
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
        print_sessions(rows);
        return "";
    }
    if (rows.empty()) {
        printf("%sno sessions in flight - following all of them%s\n",
               C(DIM), C(RESET));
        return "";
    }

    struct termios saved;
    bool raw = tcgetattr(STDIN_FILENO, &saved) == 0;
    if (raw) {
        struct termios t = saved;
        t.c_lflag &= ~(ICANON | ECHO);
        t.c_cc[VMIN] = 1;
        t.c_cc[VTIME] = 0;
        tcsetattr(STDIN_FILENO, TCSANOW, &t);
    }

    size_t selected = 0;
    std::string chosen;

    // Rows are cut to the terminal width: a wrapped row occupies two screen
    // lines, so stepping back over one line per row would leave copies of
    // the list behind on every keypress.
    const size_t term_width = get_terminal_width();
    const size_t text_width = term_width > 4 ? term_width - 3 : 60;

    // Only as many rows as fit are drawn: a list taller than the screen
    // scrolls, and stepping back over lines that have scrolled off lands
    // somewhere else entirely. The window follows the selection.
    const size_t term_height = get_terminal_height();
    const size_t max_rows = (term_height > 4) ? term_height - 3 : rows.size();

    auto draw = [&](bool first) {
        size_t shown = std::min(rows.size(), max_rows);
        if (shown == 0) shown = rows.size();
        size_t top = 0;
        if (selected >= shown) top = selected - shown + 1;

        // Each row ends with a newline, so the cursor sits one line below
        // the list: step up over exactly the rows to redraw them in place.
        if (!first) printf("\033[%zuA", shown);
        for (size_t i = top; i < top + shown && i < rows.size(); ++i) {
            const bool on = (i == selected);
            printf("%s%s %s\033[K%s\n",
                   on ? "\033[7m" : "", on ? ">" : " ",
                   fit_line(session_row_text(rows[i]), text_width).c_str(),
                   C(RESET));
        }
    };

    printf("%sFollow which session?%s %s(up/down, Enter to follow one, "
           "Esc for all)%s\n", C(BOLD), C(RESET), C(DIM), C(RESET));
    draw(true);
    fflush(stdout);

    while (true) {
        unsigned char c = 0;
        if (read(STDIN_FILENO, &c, 1) != 1) break;

        if (c == '\r' || c == '\n') { chosen = rows[selected].key; break; }
        if (c == 'q' || c == 'Q' || c == 3 /* Ctrl-C */) break;
        if (c == 'j') { selected = std::min(selected + 1, rows.size() - 1); draw(false); fflush(stdout); continue; }
        if (c == 'k') { selected = selected ? selected - 1 : 0; draw(false); fflush(stdout); continue; }

        if (c != '\033') {
            // A digit jumps straight to that row.
            if (c >= '1' && c <= '9') {
                size_t n = static_cast<size_t>(c - '1');
                if (n < rows.size()) { selected = n; draw(false); fflush(stdout); }
            }
            continue;
        }

        // Escape: either a lone Esc (follow everything) or an arrow key.
        struct pollfd pfd{};
        pfd.fd = STDIN_FILENO;
        pfd.events = POLLIN;
        if (poll(&pfd, 1, 40) <= 0 || !(pfd.revents & POLLIN)) break;

        unsigned char lead = 0;
        if (read(STDIN_FILENO, &lead, 1) != 1) break;
        if (lead != '[' && lead != 'O') continue;   // Alt-<key>: ignore

        std::string body;
        while (body.size() < 8) {
            struct pollfd p{};
            p.fd = STDIN_FILENO;
            p.events = POLLIN;
            if (poll(&p, 1, 40) <= 0 || !(p.revents & POLLIN)) break;
            unsigned char b = 0;
            if (read(STDIN_FILENO, &b, 1) != 1) break;
            body += static_cast<char>(b);
            if (b >= 0x40 && b <= 0x7E) break;      // final byte of a CSI
        }
        if (body == "A") selected = selected ? selected - 1 : 0;
        else if (body == "B") selected = std::min(selected + 1, rows.size() - 1);
        else continue;
        draw(false);
        fflush(stdout);
    }

    if (raw) tcsetattr(STDIN_FILENO, TCSANOW, &saved);

    // Leave the list on screen and start the event stream below it.
    printf("\n");
    return chosen;
}

// Backend table - printed only when something actually changes, so the
// output stays a log rather than a repainted screen.
std::string backend_summary(json_t* root) {
    std::ostringstream out;
    json_t* backends = json_object_get(root, "backends");
    if (!json_is_array(backends)) return "";
    size_t i;
    json_t* b;
    json_array_foreach(backends, i, b) {
        const char* server = json_str(b, "server");
        json_t* inflight_j = json_object_get(b, "inflight");
        json_t* idle_j = json_object_get(b, "slots_idle");
        const long inflight = json_is_integer(inflight_j) ? json_integer_value(inflight_j) : 0;
        const int idle = json_is_integer(idle_j) ? (int)json_integer_value(idle_j) : -1;
        const bool down = json_is_true(json_object_get(b, "down"));
        out << (server ? server : "?") << ":"
            << (down ? "DOWN" : (inflight > 0 || idle == 0 ? "busy" : "idle"))
            << "/" << inflight << " ";
    }
    return out.str();
}

} // namespace

int run(const Options& opts) {
    g_session_filter = opts.session;

    struct sigaction sa {};
    sa.sa_handler = watch_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);

    const std::string status_url = opts.url + "/router/status";
    const std::string events_url = opts.url + "/router/events";

    if (opts.once) {
        std::string body, why;
        const long code = http_get(status_url, body, STATUS_TIMEOUT_MS, &why);
        if (code != 200) {
            fprintf(stderr, "cannot reach %s (%s)\n", status_url.c_str(),
                    http_failure(code, why).c_str());
            return 1;
        }
        json_error_t err;
        json_t* root = json_loads(body.c_str(), 0, &err);
        if (!root) {
            fprintf(stderr, "cannot parse status: %s\n", err.text);
            return 1;
        }
        std::lock_guard<std::mutex> lock(g_out_mutex);
        printf("%sllm.lua router%s %s\n", C(BOLD), C(RESET), opts.url.c_str());
        json_t* counters = json_object_get(root, "counters");
        if (json_is_object(counters)) {
            printf("  requests=%lld errors=%lld   %s\n",
                   (long long)json_integer_value(json_object_get(counters, "requests")),
                   (long long)json_integer_value(json_object_get(counters, "errors")),
                   backend_summary(root).c_str());
        }
        json_t* active = json_object_get(root, "active");
        if (json_is_array(active)) {
            size_t i;
            json_t* a;
            json_array_foreach(active, i, a) {
                // Endpoint and model come from the request: an escape
                // sequence in one would repaint the terminal.
                const char* client_s = json_str(a, "client");
                const char* endpoint_s = json_str(a, "endpoint");
                const char* backend_s = json_str(a, "backend");
                const char* model_s = json_str(a, "model");
                printf("  %s%s%s %s -> %s [%s] %s\n",
                       C(CYAN),
                       sanitize_for_terminal(client_s ? client_s : "?").c_str(),
                       C(RESET),
                       sanitize_for_terminal(endpoint_s ? endpoint_s : "").c_str(),
                       sanitize_for_terminal(backend_s ? backend_s : "-").c_str(),
                       sanitize_for_terminal(model_s ? model_s : "").c_str(),
                       human_ms(json_object_get(a, "elapsed_ms")).c_str());
            }
        }
        json_decref(root);
        return 0;
    }

    // Append-only view: events and streamed output scroll by like any other
    // terminal program.  Nothing is cleared or redrawn.
    printf("%sllm.lua router%s %s   %s(Ctrl-C to stop)%s\n",
           C(BOLD), C(RESET), opts.url.c_str(), C(DIM), C(RESET));

    // No --session: show what is running and let the operator pick one. On a
    // terminal that is an arrow-key list; with stdout redirected there is
    // nobody to answer, so the list is printed and every session stays in
    // view - which keeps `high --watch > log` behaving as it always did.
    // A filter given on the command line is worth confirming: with one set,
    // every other session's output is dropped, and a typo looks exactly like
    // an idle router.
    if (!g_session_filter.empty()) {
        printf("%sfollowing sessions matching '%s'%s\n", C(DIM),
               g_session_filter.c_str(), C(RESET));
    }

    if (g_session_filter.empty()) {
        bool reachable = false;
        const std::vector<SessionRow> rows =
            fetch_sessions(status_url, reachable);
        // A router that cannot be reached is reported by the status poll
        // below; claiming "no sessions in flight" here would only mislead.
        if (reachable) {
            std::string chosen = choose_session(rows);
            if (!chosen.empty()) {
                g_session_filter = chosen;
                // The key comes from the client (a user id, or a header):
                // an escape sequence in it would repaint the terminal.
                printf("%sfollowing session %s%s\n", C(DIM),
                       shorten_key(sanitize_for_terminal(chosen)).c_str(),
                       C(RESET));
            }
        }
    }

    // Ctrl-C is normally delivered as SIGINT (handled in main), but a
    // terminal that has ISIG off - or a wrapper that swallows the signal -
    // delivers it as an 0x03 byte on stdin instead.  Watch both.
    // EchoGuard turns off ECHO and ICANON for as long as it lives: without
    // that a typed ^C sits in the line buffer (canonical mode) instead of
    // reaching us - which is why Ctrl-C appeared to do nothing on terminals
    // where ISIG is disabled.
    EchoGuard echo_guard;
    const int stdin_flags = fcntl(STDIN_FILENO, F_GETFL, 0);
    if (stdin_flags != -1) {
        fcntl(STDIN_FILENO, F_SETFL, stdin_flags | O_NONBLOCK);
    }

    std::atomic<bool> stop{false};
    std::thread events([&] { follow_events(events_url, stop); });

    std::string last_backends;

    // A router that is down or a URL with a typo used to leave the screen
    // blank: watch printed its banner and then nothing at all, forever.
    bool reported_unreachable = false;
    // Same for a status document that arrives but does not parse: the
    // display would just stop updating.
    bool reported_bad_status = false;

    while (!interrupted() && !stop.load()) {
        std::string body, why;
        const long code = http_get(status_url, body, STATUS_TIMEOUT_MS, &why);
        if (code != 200) {
            if (!reported_unreachable) {
                // Say what actually went wrong. "HTTP 0" is not a status
                // code: it means curl never got an answer at all, and the
                // reason - timeout, refused connection, reset - is the part
                // that tells an operator whether to look at the router or
                // at their own network.
                fprintf(stderr,
                        "cannot reach %s (%s) - retrying\n",
                        status_url.c_str(), http_failure(code, why).c_str());
                reported_unreachable = true;
            }
        } else if (reported_unreachable) {
            fprintf(stderr, "router %s is answering again\n",
                    opts.url.c_str());
            reported_unreachable = false;
        }
        if (code == 200) {
            json_error_t err;
            json_t* root = json_loads(body.c_str(), 0, &err);
            // A status document we cannot parse used to be dropped in
            // silence: the display simply stopped updating and nothing said
            // why. Report it once per run of failures.
            if (!root) {
                if (!reported_bad_status) {
                    fprintf(stderr,
                            "cannot parse %s (%s at line %d, column %d)"
                            " - retrying\n",
                            status_url.c_str(), err.text, err.line, err.column);
                    reported_bad_status = true;
                }
            } else if (reported_bad_status) {
                fprintf(stderr, "router %s is answering again\n",
                        opts.url.c_str());
                reported_bad_status = false;
            }
            if (root) {
                // Backend state changes are worth a line; steady state is not.
                // Do not interleave the backend line with streamed output:
                // it would land in the middle of a code block.
                // Which requests the router still considers running. A
                // request whose end event never arrived is not in here, and
                // sink_for() uses that to hand the terminal back instead of
                // writing every later answer into a client-N.log file.
                {
                    std::set<std::string> ids;
                    json_t* active = json_object_get(root, "active");
                    if (json_is_array(active)) {
                        size_t i;
                        json_t* a;
                        json_array_foreach(active, i, a) {
                            const char* rid = json_str(a, "id");
                            if (rid && *rid) ids.insert(rid);
                        }
                    }
                    std::lock_guard<std::mutex> lock(g_out_mutex);
                    if (!g_primary_id.empty() && ids.count(g_primary_id))
                        g_primary_seen_active = true;
                    g_router_active.swap(ids);
                }

                bool streaming;
                {
                    std::lock_guard<std::mutex> lock(g_out_mutex);
                    streaming = !g_streams.empty();
                }
                const std::string summary = backend_summary(root);
                if (!streaming && !summary.empty() && summary != last_backends) {
                    std::lock_guard<std::mutex> lock(g_out_mutex);
                    printf("%s[router]%s %s\n", C(DIM), C(RESET), summary.c_str());
                    fflush(stdout);
                    last_backends = summary;
                }

                json_decref(root);
            }
        }

        // Quit on Ctrl-C typed into the terminal as well (see above).
        char key;
        while (read(STDIN_FILENO, &key, 1) == 1) {
            if (key == 3 /* ^C */ || key == 'q') stop.store(true);
        }

        for (int i = 0; i < opts.refresh_ms / 100 && !interrupted()
                        && !stop.load(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }

    // Stop the event thread and wait for it: main() calls
    // curl_global_cleanup() right after us, which must not race with a
    // libcurl call still running in another thread.
    stop.store(true);
    if (events.joinable()) events.join();

    std::lock_guard<std::mutex> lock(g_out_mutex);
    printf("\n%s[watch stopped]%s\n", C(DIM), C(RESET));
    fflush(stdout);
    return 0;
}

} // namespace RouterWatch