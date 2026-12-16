#include "ui_manager.hpp"
#include "clipboard.hpp"
#include "config.hpp"
#include "logger.hpp"
#include "api_client.hpp"
#include "chat_controller.hpp"
#include "common.hpp"
#include "search_index.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <errno.h>
#include <fcntl.h>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <poll.h>
#include <set>
#include <sys/ioctl.h>
#include <termios.h>
#include <thread>
#include <unordered_map>
#include <unistd.h>

/*
 * =============================================================================
 * Interactive conversation browser
 * =============================================================================
 *
 * Rendering
 * ---------
 * The screen is repainted with a line diff instead of clear_screen() on every
 * keypress. Each frame is built as a vector of rows; only the rows that differ
 * from the previous frame are rewritten, using absolute cursor positioning
 * (\033[<row>;1H) followed by erase-to-end-of-line (\033[K). Untouched rows
 * are never redrawn, which removes the full-screen flash produced by the old
 * clear-and-repaint loop.
 *
 * Search
 * ------
 * '/' enters vi-style incremental search. While typing, titles are filtered
 * instantly (no I/O - they come from a directory scan). Pressing Enter then
 * launches a full-text search across every stored conversation:
 *
 *   - with SQLite support the persistent index answers immediately;
 *   - otherwise (and while an index is still being built) a background worker
 *     streams over the conversation files and results appear as they are
 *     found, so the UI never blocks.
 *
 * Matches are highlighted in-place inside each row.
 * =============================================================================
 */

namespace {

// Below this width a snippet no longer fits beside its title, so it is
// stacked underneath instead (see render()).
static constexpr size_t kStackBelowWidth = 100;


// ---------------------------------------------------------------------------
// Terminal mode guard
// ---------------------------------------------------------------------------

struct TermiosGuard {
    struct termios old_tio;
    bool active = false;

    void save() {
        if (isatty(STDIN_FILENO)) {
            tcgetattr(STDIN_FILENO, &old_tio);
            active = true;
        }
    }

    void restore() {
        if (active) tcsetattr(STDIN_FILENO, TCSANOW, &old_tio);
    }

    ~TermiosGuard() { restore(); }
};

// ---------------------------------------------------------------------------
// Key decoding
// ---------------------------------------------------------------------------

enum class Key {
    None, Up, Down, PageUp, PageDown, Home, End,
    Enter, Escape, Backspace, Tab, Char, CtrlC
};

struct KeyEvent {
    Key key = Key::None;
    char ch = 0;
};

KeyEvent read_key(int fd) {
    KeyEvent ev;

    unsigned char c;
    ssize_t r = read(fd, &c, 1);
    if (r != 1) return ev;

    // Ctrl+C. The lister runs with ICANON/ECHO off but ISIG still on, so the
    // terminal also raises SIGINT - which sets g_interrupted and is handled
    // below; recognising the byte here keeps the two paths consistent.
    if (c == 3) { ev.key = Key::CtrlC; return ev; }

    if (c == '\033') {
        struct pollfd pfd{};
        pfd.fd = fd;
        pfd.events = POLLIN;

        // A lone ESC arrives with nothing behind it; anything else is a
        // terminal escape sequence we must consume completely.
        if (poll(&pfd, 1, 40) <= 0 || !(pfd.revents & POLLIN)) {
            ev.key = Key::Escape;
            return ev;
        }

        unsigned char lead = 0;
        if (read(fd, &lead, 1) != 1) { ev.key = Key::Escape; return ev; }
        if (lead != '[' && lead != 'O') { ev.key = Key::Escape; return ev; }

        std::string body;
        while (body.size() < 8) {
            struct pollfd p{};
            p.fd = fd;
            p.events = POLLIN;
            if (poll(&p, 1, 40) <= 0 || !(p.revents & POLLIN)) break;

            unsigned char b;
            if (read(fd, &b, 1) != 1) break;
            body += static_cast<char>(b);
            // Final byte of a CSI sequence lives in 0x40..0x7E.
            if (b >= 0x40 && b <= 0x7E) break;
        }

        if (body == "A") ev.key = Key::Up;
        else if (body == "B") ev.key = Key::Down;
        else if (body == "H" || body == "1~" || body == "7~") ev.key = Key::Home;
        else if (body == "F" || body == "4~" || body == "8~") ev.key = Key::End;
        else if (body == "5~") ev.key = Key::PageUp;
        else if (body == "6~") ev.key = Key::PageDown;
        return ev;
    }

    switch (c) {
        case '\r':
        case '\n': ev.key = Key::Enter; break;
        case '\t': ev.key = Key::Tab; break;
        case 0x7F:
        case 0x08: ev.key = Key::Backspace; break;
        default:
            if (c >= 32 && c < 127) { ev.key = Key::Char; ev.ch = static_cast<char>(c); }
            else ev.key = Key::None;
    }
    return ev;
}

// ---------------------------------------------------------------------------
// Text helpers
// ---------------------------------------------------------------------------

// Truncate plain text to max_width display columns, appending "..." when cut.
std::string truncate_plain(const std::string& text, size_t max_width) {
    if (max_width == 0) return "";
    if (calculate_display_width_no_ansi(text) <= max_width) return text;

    const size_t ellipsis = 3;
    if (max_width <= ellipsis) return std::string(max_width, '.');

    std::string out;
    size_t width = 0;
    size_t i = 0;
    while (i < text.size()) {
        unsigned char c = static_cast<unsigned char>(text[i]);
        size_t bytes = 1;
        int w = 1;
        if (c >= 0x80) {
            w = get_utf8_char_width(&text[i], text.size() - i, bytes);
            if (w <= 0) w = 1;
            if (bytes == 0) bytes = 1;
        }
        if (width + static_cast<size_t>(w) + ellipsis > max_width) break;
        out.append(text, i, bytes);
        width += static_cast<size_t>(w);
        i += bytes;
    }
    out += "...";
    return out;
}

// Truncate around the match instead of from the end, so the keyword is
// never cut away (that made snippets look unrelated to the query).
std::string truncate_centered(const std::string& text, size_t max_width,
                              const std::string& query) {
    if (max_width == 0 || text.empty()) return "";
    if (calculate_display_width_no_ansi(text) <= max_width)
        return text;

    auto ranges = SearchIndex::match_ranges(text, query);
    if (ranges.empty()) return truncate_plain(text, max_width);

    // Keep a window centred on the first match.
    size_t center = ranges.front().first;
    size_t half = max_width / 2;
    size_t start = center > half ? center - half : 0;

    std::string out;
    size_t width = 0;
    size_t i = start;
    while (i < text.size() && width + 3 < max_width) {
        unsigned char c = static_cast<unsigned char>(text[i]);
        size_t bytes = 1;
        int w = 1;
        if (c >= 0x80) {
            w = get_utf8_char_width(&text[i], text.size() - i, bytes);
            if (w <= 0) w = 1;
            if (bytes == 0) bytes = 1;
        }
        out.append(text, i, bytes);
        width += static_cast<size_t>(w);
        i += bytes;
    }
    return out;
}

/*
 * Lay a snippet out over up to `max_lines` display lines of at most `width`
 * columns, centred on the first match.
 *
 * A narrow terminal cannot fit a useful inline snippet beside the title, so
 * instead of truncating one line we let the snippet spill onto two or three
 * rows. Words are never split across lines when a space is available to break
 * at, and both ends get an ellipsis marker when text was cut.
 */
std::vector<std::string> layout_snippet(const std::string& text,
                                        const std::string& query,
                                        size_t width, size_t max_lines) {
    std::vector<std::string> lines;
    if (text.empty() || width == 0 || max_lines == 0) return lines;

    // Collapse newlines/tabs so the snippet is one logical line.
    std::string flat;
    flat.reserve(text.size());
    bool prev_space = false;
    for (char c : text) {
        if (c == '\n' || c == '\r' || c == '\t') c = ' ';
        if (c == ' ') {
            if (!prev_space) flat += ' ';
        } else {
            flat += c;
        }
        prev_space = (c == ' ');
    }

    // Centre the window on the first match so it is never cut away.
    size_t start = 0;
    bool lead_dots = false;
    auto ranges = SearchIndex::match_ranges(flat, query);
    if (!ranges.empty()) {
        size_t half = width / 2;
        start = ranges.front().first > half ? ranges.front().first - half : 0;
        while (start > 0 &&
               (static_cast<unsigned char>(flat[start]) & 0xC0) == 0x80)
            --start;
        lead_dots = start > 0;
    }

    size_t pos = start;
    bool first_line = true;
    while (pos < flat.size() && lines.size() < max_lines) {
        std::string line;
        size_t w = 0;
        if (first_line && lead_dots) { line += "..."; w = 3; }

        // Fill this line up to `width` columns.
        size_t end = pos;
        size_t last_space = std::string::npos;
        while (end < flat.size() && w < width) {
            unsigned char c = static_cast<unsigned char>(flat[end]);
            if (c == ' ') last_space = end;

            size_t bytes = 1;
            int cw = 1;
            if (c >= 0x80) {
                cw = get_utf8_char_width(&flat[end], flat.size() - end, bytes);
                if (cw <= 0) cw = 1;
                if (bytes == 0) bytes = 1;
            }
            if (w + static_cast<size_t>(cw) > width) break;

            line.append(flat, end, bytes);
            w += static_cast<size_t>(cw);
            end += bytes;
        }

        // Word-wrap: rather than splitting a word across lines, push the
        // partial trailing word onto the next one.
        if (end < flat.size() && last_space != std::string::npos &&
            last_space >= pos) {
            size_t partial = end - (last_space + 1);
            if (partial > 0 && line.size() >= partial) {
                line.resize(line.size() - partial);
                end = last_space + 1;
            }
        }

        lines.push_back(std::move(line));
        first_line = false;

        // Skip the space we broke at so continuation lines do not start blank.
        pos = end;
        while (pos < flat.size() && flat[pos] == ' ') ++pos;
    }

    // Text left over means we ran out of room - mark it on the last line.
    if (!lines.empty() && pos < flat.size()) {
        std::string& last = lines.back();
        while (!last.empty() &&
               calculate_display_width_no_ansi(last) + 3 > width) {
            size_t cut = last.size() - 1;
            while (cut > 0 &&
                   (static_cast<unsigned char>(last[cut]) & 0xC0) == 0x80)
                --cut;
            last.resize(cut);
        }
        last += "...";
    }

    return lines;
}

/*
 * Flatten a message body onto one line and cut it to `max_width` columns.
 *
 * Conversation previews are single lines, so newlines/tabs collapse into
 * spaces (runs of whitespace become one space) before truncation - otherwise
 * a multi-line answer would render as its first blank-ish fragment.
 */
std::string flatten_for_preview(const std::string& text, size_t max_width) {
    // The preview shows stored messages: an escape sequence in one would
    // repaint the picker around it.
    const std::string safe = sanitize_for_terminal(text);
    std::string flat;
    flat.reserve(std::min<size_t>(safe.size(), 512));
    bool prev_space = false;
    for (char c : safe) {
        unsigned char uc = static_cast<unsigned char>(c);
        if (uc == '\n' || uc == '\r' || uc == '\t' || uc == ' ') {
            if (!prev_space && !flat.empty()) flat += ' ';
            prev_space = true;
            continue;
        }
        // Stop early: the preview is one line, no point flattening more.
        if (flat.size() > max_width * 4 + 64) break;
        flat += c;
        prev_space = false;
    }
    while (!flat.empty() && flat.back() == ' ') flat.pop_back();
    return truncate_plain(flat, max_width);
}

// Reverse video: the matched text is inverted against whatever surrounds it.
// On a normal row that makes the keyword stand out; on the selected row (which
// is itself drawn in reverse) toggling reverse again leaves the match as the
// only non-inverted part of the line, so it still reads as highlighted.
// Reverse video plus a yellow foreground: the keyword is inverted against
// its surroundings, and stays visible even on the selected row (which is
// itself drawn in reverse).
constexpr const char* kMatchStyle = "\033[7;33m";

// Wrap every matched span in text with a highlight SGR sequence.
// Wildcard queries report each literal run separately (see match_ranges), so
// "foo*bar" emphasises both words rather than the whole line. base_style is
// re-emitted after each reset so row styling (e.g. selection) survives inside
// highlighted spans.
std::string highlight_matches(const std::string& text, const std::string& query,
                              const char* base_style = "") {
    if (query.empty() || text.empty()) return text;

    auto ranges = SearchIndex::match_ranges(text, query);
    if (ranges.empty()) return text;

    std::string out;
    size_t pos = 0;
    for (const auto& r : ranges) {
        if (r.first < pos || r.second > text.size() || r.first >= r.second)
            continue;
        out.append(text, pos, r.first - pos);
        out += kMatchStyle;
        out.append(text, r.first, r.second - r.first);
        out += "\033[0m";
        if (*base_style) out += base_style;
        pos = r.second;
    }
    out.append(text, pos, std::string::npos);
    return out;
}

// ---------------------------------------------------------------------------
// Background full-text search
// ---------------------------------------------------------------------------

struct SearchWorker {
    std::thread thread;
    std::atomic<bool> cancel{false};
    std::atomic<bool> done{false};
    std::mutex mtx;
    std::vector<SearchIndex::Hit> hits;   // guarded by mtx
    size_t delivered = 0;

    bool running() const { return thread.joinable(); }

    void start(const std::string& query) {
        stop();
        cancel.store(false);
        done.store(false);
        {
            std::lock_guard<std::mutex> lk(mtx);
            hits.clear();
            delivered = 0;
        }
        thread = std::thread([this, query] { run(query); });
    }

    void stop() {
        if (thread.joinable()) {
            cancel.store(true);
            thread.join();
        }
    }

    // Move newly discovered hits into `out`; returns how many were added.
    size_t drain(std::vector<SearchIndex::Hit>& out) {
        std::lock_guard<std::mutex> lk(mtx);
        size_t n = 0;
        while (delivered < hits.size()) {
            out.push_back(hits[delivered++]);
            ++n;
        }
        return n;
    }

    ~SearchWorker() { stop(); }

private:
    void run(const std::string& query) {
        if (SearchIndex::available()) {
            // Persistent index: refresh it, then answer from SQL. The sync
            // only re-reads files whose mtime/size changed.
            SearchIndex::sync();
            auto results = SearchIndex::query(query);
            std::lock_guard<std::mutex> lk(mtx);
            for (auto& h : results) {
                if (cancel.load(std::memory_order_relaxed)) break;
                hits.push_back(std::move(h));
            }
        } else {
            // No index: stream over the files, reporting hits as they appear.
            SearchIndex::scan_all(
                query,
                [this](const SearchIndex::Hit& h) {
                    std::lock_guard<std::mutex> lk(mtx);
                    hits.push_back(h);
                    return !cancel.load(std::memory_order_relaxed);
                },
                &cancel);
        }
        done.store(true);
    }
};

/*
 * Background filler for conversations whose token count is unknown.
 *
 * Counts are recorded when a conversation is saved, so anything written
 * before that (or by another tool) has none. This walks the list newest-first
 * and asks the server about each one in turn - off the render path, so the
 * UI never waits for it. Results land in SQLite as they arrive and show up
 * on the next repaint.
 *
 * The first failure aborts: a server without /tokenize answers every request
 * with an error, and there is no point asking 1400 times.
 */
struct TokenBackfill {
    std::thread thread;
    std::atomic<bool> cancel{false};
    std::atomic<size_t> produced{0};                    // counts discovered
    std::mutex mtx;
    std::unordered_map<std::string, long long> fresh;   // guarded by mtx
    // Conversations that could not be counted (unreadable file, bad
    // request). Retrying them every sweep would just fail again.
    std::set<std::string> failed;

    bool running() const { return thread.joinable(); }

    void start(std::vector<ConversationManager::TitleEntry> titles) {
        stop();
        cancel.store(false);
        thread = std::thread([this, titles = std::move(titles)] {
            for (const auto& entry : titles) {
                if (cancel.load(std::memory_order_relaxed)) break;

                {
                    std::lock_guard<std::mutex> lk(mtx);
                    if (failed.count(entry.title)) continue;   // already tried
                }

                // Counts only what the database is missing. A single
                // failure - an unreadable file, one bad request - must not
                // stop the rest of the list from being counted.
                long long tokens =
                    ConversationManager::ensure_token_count(entry.title);
                if (tokens < 0) {
                    std::lock_guard<std::mutex> lk(mtx);
                    failed.insert(entry.title);

                    // Nothing to gain by continuing when the server has no
                    // /tokenize at all: every further call would fail too.
                    if (!APIClient::tokenize_supported()) break;
                    continue;   // this one failed, try the next
                }
                {
                    std::lock_guard<std::mutex> lk(mtx);
                    fresh[entry.title] = tokens;
                }
                produced.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }

    void stop() {
        if (thread.joinable()) {
            cancel.store(true);
            thread.join();
        }
    }

    // Token count discovered by the worker, or -1 when it has none yet.
    long long peek(const std::string& title) {
        std::lock_guard<std::mutex> lk(mtx);
        auto it = fresh.find(title);
        return it == fresh.end() ? -1 : it->second;
    }

    ~TokenBackfill() { stop(); }
};

// ---------------------------------------------------------------------------
// Frame painting
// ---------------------------------------------------------------------------

// Repaint only the rows that changed. `prev` is updated to match what was
// drawn so the next call can diff against it.
void paint_frame(const std::vector<std::string>& prev,
                 const std::vector<std::string>& cur) {
    std::string out;
    size_t n = std::max(prev.size(), cur.size());
    for (size_t i = 0; i < n; ++i) {
        bool unchanged = i < prev.size() && i < cur.size() && prev[i] == cur[i];
        if (unchanged) continue;

        out += "\033[";
        out += std::to_string(i + 1);
        out += ";1H";
        if (i < cur.size()) out += cur[i];
        out += "\033[K";   // erase anything left over from the old row
    }
    std::cout << out << std::flush;
}

} // namespace

std::string UIManager::select_conversation_interactive(
    std::vector<ConversationManager::TitleEntry> entries) {

    if (entries.empty() || !is_terminal_output()) return "";

    TermiosGuard term_guard;
    term_guard.save();

    struct termios new_tio = term_guard.old_tio;
    // ISIG goes too: with it on the line discipline swallows ^C and raises
    // SIGINT instead - and when the process has no controlling terminal (a
    // pty handed to us by a test harness, say) that signal is never delivered
    // at all, so Ctrl+C did nothing. Reading the byte ourselves makes the
    // lister behave identically either way.
    new_tio.c_lflag &= ~(ICANON | ECHO | ISIG);
    new_tio.c_cc[VMIN] = 1;
    new_tio.c_cc[VTIME] = 0;
    tcsetattr(STDIN_FILENO, TCSANOW, &new_tio);

    hide_cursor();

    // Lazily populated metadata cache - only rows that are actually rendered
    // pay the cost of parsing their JSON.
    std::unordered_map<std::string, ConversationManager::ConversationInfo> meta;

    auto info_for = [&](const std::string& title)
        -> const ConversationManager::ConversationInfo& {
        auto it = meta.find(title);
        if (it == meta.end()) {
            ConversationManager::ConversationInfo ci;
            ConversationManager::load_conversation_info(title, ci);
            it = meta.emplace(title, std::move(ci)).first;
        }
        return it->second;
    };

    // Conversations saved before token counting existed have no count yet;
    // this fills them in from a background thread as the list is browsed.
    TokenBackfill backfill;

    // Token counts live in the search index; -1 means "never counted".
    // Cached per title so a repaint costs no database work. Misses are not
    // cached: the backfill thread may still fill them in.
    std::unordered_map<std::string, long long> token_cache;
    auto tokens_for = [&](const std::string& title) -> long long {
        long long n = backfill.peek(title);
        if (n >= 0) return n;

        auto it = token_cache.find(title);
        if (it != token_cache.end()) return it->second;

        n = -1;
        SearchIndex::get_tokens(title, n);
        if (n >= 0) token_cache.emplace(title, n);
        return n;
    };

    // Preview of the highlighted conversation: its first user message and
    // last assistant reply. Loaded once per selection change rather than
    // every frame - parsing a large history on each repaint would undo the
    // point of keeping metadata lazy.
    std::string preview_for;      // title the struct below describes
    ConversationManager::Preview preview;

    // Moving up and down re-selects conversations constantly. Parsing a
    // multi-megabyte history on every keypress would make scrolling crawl,
    // so each preview is parsed once per session and kept here.
    std::unordered_map<std::string, ConversationManager::Preview> preview_cache;

    auto refresh_preview = [&](const std::string& title) {
        if (title == preview_for) return;
        preview_for = title;
        preview = ConversationManager::Preview{};
        if (title.empty()) return;

        auto it = preview_cache.find(title);
        if (it != preview_cache.end()) {
            preview = it->second;
            return;
        }
        ConversationManager::load_preview(title, preview);
        // Only cache what was actually read; a missing file stays uncached
        // so it can appear later.
        if (!preview.first_text.empty() || !preview.last_text.empty())
            preview_cache.emplace(title, preview);
    };

    // Rows currently displayed: index into `entries` plus an optional snippet
    // describing where a content match was found.
    struct Row {
        size_t idx;
        std::vector<std::string> snippets;   // one per occurrence
    };
    std::vector<Row> rows;
    rows.reserve(entries.size());
    for (size_t i = 0; i < entries.size(); ++i) rows.push_back({i, {}});

    // Search state
    bool search_input = false;      // typing a query
    bool searching = false;         // committed query, results streaming
    bool expanded = false;          // Tab: snippets on their own line
    std::string query;
    std::set<std::string> seen_titles;
    SearchWorker worker;

    // How many token counts the backfill thread has produced so far; a
    // change means there is something new to paint.
    size_t tokens_seen = 0;

    size_t selected = 0;
    size_t top = 0;                 // first visible row (scrolling viewport)
    std::vector<std::string> prev_frame;
    bool cursor_shown = false;

    auto rebuild_rows_from_query = [&]() {
        rows.clear();
        if (query.empty()) {
            for (size_t i = 0; i < entries.size(); ++i) rows.push_back({i, {}});
            return;
        }
        // Instant pass: titles are already in memory, so this costs nothing.
        for (size_t i = 0; i < entries.size(); ++i) {
            if (SearchIndex::matches(entries[i].title, query))
                rows.push_back({i, {}});
        }
    };

    // Title -> index into `entries`, so streamed hits are O(1) to place.
    std::unordered_map<std::string, size_t> index_of;
    index_of.reserve(entries.size() * 2);
    for (size_t i = 0; i < entries.size(); ++i)
        index_of.emplace(entries[i].title, i);

    auto add_hit = [&](const SearchIndex::Hit& hit) {
        // Map a search result back onto the entry list.
        auto it = index_of.find(hit.title);
        if (it == index_of.end()) return;
        if (seen_titles.insert(hit.title).second)
            rows.push_back({it->second, hit.snippets});
    };

    auto start_search = [&]() {
        seen_titles.clear();
        rebuild_rows_from_query();
        for (const Row& r : rows) seen_titles.insert(entries[r.idx].title);
        selected = 0;
        top = 0;

        if (!query.empty()) {
            searching = true;
            worker.start(query);
        } else {
            searching = false;
        }
    };

    auto stop_search = [&]() {
        worker.stop();
        searching = false;
    };

    // 'd' arms this; the next keypress decides. Anything but y/Y cancels, so
    // a stray keystroke can never destroy a conversation.
    bool confirm_delete = false;

    /*
     * Delete the highlighted conversation and drop it from every structure
     * that mirrors the entry list: `entries` itself (indices shift), the
     * title -> index map used by streamed search hits, the metadata cache,
     * the token cache and the preview. The cursor stays on the same
     * conversation - the one below it, or above when deleting the last row.
     */
    auto delete_selected = [&]() {
        if (rows.empty()) return;
        size_t pick = std::min(selected, rows.size() - 1);
        const std::string title = entries[rows[pick].idx].title;

        // Only drop the row when the file is really gone: a failed delete
        // (a read-only directory, say) used to remove it from the list
        // anyway, and it came back on the next start.
        if (!ConversationManager::delete_conversation(title)) {
            Logger::error("Could not delete conversation '%s'", title.c_str());
            return;
        }
        SearchIndex::remove(title);

        // Remember the neighbour so the cursor does not jump.
        std::string keep;
        if (pick + 1 < rows.size())
            keep = entries[rows[pick + 1].idx].title;
        else if (pick > 0)
            keep = entries[rows[pick - 1].idx].title;

        // Titles of the visible rows, in order; `entries` is about to shift.
        std::vector<std::string> row_titles;
        row_titles.reserve(rows.size());
        for (const Row& r : rows) row_titles.push_back(entries[r.idx].title);

        entries.erase(std::remove_if(entries.begin(), entries.end(),
                                     [&](const ConversationManager::TitleEntry& e) {
                                         return e.title == title;
                                     }),
                      entries.end());

        index_of.clear();
        for (size_t i = 0; i < entries.size(); ++i)
            index_of.emplace(entries[i].title, i);

        meta.erase(title);
        token_cache.erase(title);
        if (preview_for == title) preview_for.clear();

        std::vector<Row> kept;
        kept.reserve(row_titles.size());
        for (size_t i = 0; i < row_titles.size(); ++i) {
            auto it = index_of.find(row_titles[i]);
            if (it == index_of.end()) continue;   // the deleted one
            Row r{it->second, std::move(rows[i].snippets)};
            kept.push_back(std::move(r));
        }
        rows.swap(kept);

        size_t new_sel = std::min(pick, rows.empty() ? 0 : rows.size() - 1);
        for (size_t i = 0; i < rows.size(); ++i) {
            if (!keep.empty() && entries[rows[i].idx].title == keep) {
                new_sel = i;
                break;
            }
        }
        selected = new_sel;

        // A deleted conversation must not come back as a streamed hit.
        seen_titles.erase(title);
    };

    // -----------------------------------------------------------------------
    // Rendering
    // -----------------------------------------------------------------------

    // Number of rows available for the conversation list. Recomputed on every
    // render so a terminal resize is picked up automatically.
    // Two lines under the list show what the highlighted conversation says.
    // They are only reserved when the terminal is tall enough to spare them,
    // and both render() and key handling ask this same helper so paging can
    // never disagree with what is drawn.
    constexpr size_t kPreviewLines = 2;

    auto preview_height = []() -> size_t {
        return get_terminal_height() >= 3 + 2 + kPreviewLines + 4
                   ? kPreviewLines
                   : 0;
    };

    auto visible_list_rows = [&]() -> size_t {
        const size_t HEADER_LINES = 3;   // title, help, status
        const size_t FOOTER_LINES = 2;   // page info, prompt
        size_t h = get_terminal_height();
        if (h < HEADER_LINES + FOOTER_LINES + 1) return 4;
        size_t rows_avail = h - HEADER_LINES - FOOTER_LINES;
        size_t preview = preview_height();
        return rows_avail > preview ? rows_avail - preview : rows_avail;
    };

    auto render = [&](bool typing) {
        size_t term_width = get_terminal_width();
        if (term_width < 20) term_width = 80;

        // Single source of truth for the list height - key handling uses the
        // same helper, so paging and rendering can never disagree.
        const size_t HEADER_LINES = 3;   // title, help, status
        const size_t FOOTER_LINES = 2;   // page info, prompt
        size_t list_rows = visible_list_rows();

        std::vector<std::string> frame;
        frame.reserve(HEADER_LINES + list_rows + FOOTER_LINES);

        // --- header -------------------------------------------------------
        frame.push_back("\033[1m=== Select Conversation ===\033[22m");

        if (typing) {
            frame.push_back(
                "\033[2m(type to filter, Enter searches all conversations, "
                "Esc cancels)\033[22m");
        } else {
            frame.push_back(
                "\033[2m(/ search  Tab expand  d delete  j/k move  n/p page  "
                "Enter select  q quit)\033[22m");
        }

        std::string status;
        if (searching || !query.empty()) {
            size_t shown = rows.size();
            status = "\033[2mSearch: \"" + query + "\" - " +
                     std::to_string(shown) + " match";
            if (shown != 1) status += "es";
            if (searching && worker.running() && !worker.done.load())
                status += " (scanning...)";
            else
                status += " of " + std::to_string(entries.size());
            status += "\033[22m";
        } else {
            status = "\033[2mTotal: " + std::to_string(entries.size()) +
                     " conversations\033[22m";
        }
        frame.push_back(status);

        // --- list ---------------------------------------------------------
        size_t visible_rows = rows.size();

        if (visible_rows > 0 && selected >= visible_rows)
            selected = visible_rows - 1;
        if (top + list_rows > visible_rows)
            top = (visible_rows > list_rows) ? visible_rows - list_rows : 0;

        std::vector<std::string> list_lines;
        list_lines.reserve(list_rows);

        for (size_t r = top; r < rows.size() && list_lines.size() < list_rows;
             ++r) {
            const Row& row = rows[r];
            const auto& entry = entries[row.idx];

            // Titles are file names and snippets come from stored
            // conversations: both can carry escape sequences, which would
            // repaint the picker (and break its width maths).
            std::string title_plain =
                sanitize_for_terminal(expand_tabs(entry.title));

            char index_buf[24];
            snprintf(index_buf, sizeof(index_buf), "%3zu. ", r + 1);

            const auto& ci = info_for(entry.title);
            std::string date_str;
            if (ci.timestamp.time_since_epoch().count() != 0) {
                auto time_t =
                    std::chrono::system_clock::to_time_t(ci.timestamp);
                char buf[32];
                strftime(buf, sizeof(buf), "(%Y-%m-%d %H:%M)",
                         std::localtime(&time_t));
                date_str = buf;
            }

            std::string suffix;
            if (!date_str.empty()) suffix += " " + date_str;
            long long tok = tokens_for(entry.title);
            if (tok >= 0) {
                // Fixed-width, right-aligned column: seven digits covers a
                // million-token context and the numbers line up down the
                // list. No unit suffix - it would only eat space.
                char buf[32];
                snprintf(buf, sizeof(buf), " %7lld", tok);
                suffix += buf;
            }
            if (ci.interrupted) suffix += " [INT]";

            // The title identifies the conversation, the model name is
            // decoration: whatever space is short goes to the title. A long
            // id like DeepSeek-V4.1-Flash-EngramQ8-IQ3_XS-... is cut down -
            // or dropped entirely on a narrow terminal - before the title
            // loses a single character.
            size_t used = strlen(index_buf) +
                          calculate_display_width_no_ansi(suffix);
            size_t room = (term_width > used + 2) ? term_width - used - 1 : 10;

            // Fixed-width model field: the name is cut to fit and padded
            // out, so the date and token columns line up down the list no
            // matter how long a model id is (or whether there is one).
            constexpr size_t kModelField = 18;   // "[name]" plus padding
            std::string model_part;
            if (!ci.model.empty()) {
                std::string m = ci.model;
                const size_t name_cap = kModelField - 3;   // " [" + "]"
                if (calculate_display_width_no_ansi(m) > name_cap) {
                    m = truncate_plain(m, name_cap + 1);    // ends with "..."
                    // Two dots, not three: one more column for the name.
                    if (m.size() >= 3 && m.compare(m.size() - 3, 3, "...") == 0)
                        m.erase(m.size() - 1);
                }
                model_part = " [" + m + "]";
            }
            while (calculate_display_width_no_ansi(model_part) < kModelField)
                model_part += ' ';
            // The title identifies the conversation; a long model id must
            // never squeeze it. Below this much room the model is dropped
            // entirely rather than eating into the name.
            constexpr size_t kMinTitleRoom = 24;
            if (room < kModelField + kMinTitleRoom) model_part.clear();

            size_t avail = room > calculate_display_width_no_ansi(model_part)
                               ? room - calculate_display_width_no_ansi(model_part)
                               : 10;

            bool is_selected = (r == selected);
            const char* row_style = is_selected ? "\033[7m\033[1m" : "";
            const char* row_reset = is_selected ? "\033[22m\033[27m" : "";

            // Snippets appear in one of two shapes:
            //
            //   inline  - a short excerpt sharing the title's line, used when
            //             there is room beside the title
            //   stacked - full-width lines underneath the row
            //
            // Stacked mode covers Tab (expand everything) and also kicks in
            // automatically on narrow terminals for the row under the cursor,
            // so moving through results reveals each snippet without needing
            // a separate keypress.
            bool has_snip = !row.snippets.empty();
            bool stacked =
                expanded || (term_width < kStackBelowWidth && is_selected);
            bool inline_snippet = has_snip && !stacked;
            size_t snippet_w =
                inline_snippet ? std::min<size_t>(avail / 2, 60) : 0;
            size_t title_w = avail - (snippet_w > 0 ? snippet_w + 1 : 0);

            std::string line;
            line.reserve(term_width + 32);
            if (is_selected) line += row_style;
            line += index_buf;
            line += highlight_matches(truncate_plain(title_plain, title_w),
                                      query, row_style);
            line += model_part;
            line += suffix;
            if (inline_snippet) {
                // Keep the keyword visible: trim around it rather than
                // chopping the tail off.
                std::string snip = truncate_centered(
                    sanitize_for_terminal(row.snippets.front()), snippet_w,
                    query);
                line += " \033[2m";
                std::string base = is_selected ? "\033[7m\033[1m" : "";
                line += highlight_matches(snip, query,
                                          (base + "\033[2m").c_str());
                line += "\033[22m";
            }
            if (is_selected) line += row_reset;

            list_lines.push_back(std::move(line));

            // Stacked view: every occurrence gets its own indented block of
            // lines, wrapped when the terminal is narrow.
            if (stacked && has_snip) {
                size_t snip_w = term_width > 8 ? term_width - 6 : 20;

                // Tab shows every occurrence with room to wrap. Automatic
                // expansion on a narrow terminal has only a few rows to
                // spare, so it either wraps the single snippet across them or
                // gives each of several occurrences one line.
                size_t budget = expanded ? row.snippets.size() * 3u : 3u;
                size_t per_snip =
                    (expanded || row.snippets.size() == 1) ? 3u : 1u;

                for (const auto& raw_snip : row.snippets) {
                    if (budget == 0 || list_lines.size() >= list_rows) break;
                    std::vector<std::string> block = layout_snippet(
                        sanitize_for_terminal(raw_snip), query, snip_w,
                        per_snip < budget ? per_snip : budget);
                    for (auto& snip : block) {
                        if (list_lines.size() >= list_rows) break;
                        std::string sline;
                        if (is_selected) sline += row_style;
                        sline += "     \033[2m";
                        sline += highlight_matches(
                            snip, query,
                            is_selected ? "\033[7m\033[1m\033[2m"
                                        : "\033[2m");
                        sline += "\033[22m";
                        if (is_selected) sline += row_reset;
                        list_lines.push_back(std::move(sline));
                    }
                    budget -= block.size();
                }
            }
        }

        // Empty state / padding: the list area is always exactly list_rows
        // tall so absolute cursor addressing stays valid.
        if (list_lines.empty()) {
            std::string msg;
            if (!query.empty() && !searching)
                msg = "\033[2m  (no matches)\033[22m";
            else if (!query.empty())
                msg = "\033[2m  (scanning...)\033[22m";
            list_lines.push_back(msg);
        }
        while (list_lines.size() < list_rows) list_lines.push_back("");

        for (auto& l : list_lines) frame.push_back(std::move(l));

        // --- preview of the highlighted conversation -----------------------
        if (preview_height() > 0) {
            std::string sel_title;
            if (!rows.empty() && selected < rows.size())
                sel_title = entries[rows[selected].idx].title;
            refresh_preview(sel_title);

            // The role is whatever the file says - a conversation can end on
            // a tool call or an interrupted stream, not just an assistant
            // reply. Labels are padded so both lines stay aligned.
            //
            // Width budget: 3 columns of indent + label (kLabelWidth) + one
            // space. Anything wider wraps and breaks the absolute cursor
            // addressing used to repaint rows, so the text is truncated to
            // what is left - never past it.
            constexpr size_t kIndent = 3;
            constexpr size_t kLabelWidth = 10;   // "assistant:" + padding
            const size_t prefix_w = kIndent + kLabelWidth + 1;

            auto preview_line = [&](const std::string& role,
                                    const std::string& body) {
                std::string label = role.empty() ? "?" : role;
                if (label.size() > kLabelWidth - 1)
                    label.resize(kLabelWidth - 1);
                while (label.size() < kLabelWidth - 1) label += ' ';
                label += ':';

                size_t text_w =
                    term_width > prefix_w + 4 ? term_width - prefix_w : 0;
                // Inverse video, exactly like the selected row: the preview
                // is about this conversation, so it reads as one block.
                std::string line = "\033[7m   ";
                line += label;
                line += ' ';
                if (body.empty())
                    line += "(nothing yet)";
                else
                    line += flatten_for_preview(body, text_w);
                line += "\033[27m";   // leave reverse video behind us
                return line;
            };
            frame.push_back(preview_line(preview.first_role,
                                        preview.first_text));
            frame.push_back(preview_line(preview.last_role,
                                        preview.last_text));
        }

        // --- footer -------------------------------------------------------
        size_t total_pages =
            visible_rows ? (visible_rows + list_rows - 1) / list_rows : 1;
        size_t cur_page = visible_rows ? (top / list_rows) + 1 : 1;

        std::string page_line = "\033[2m(Page " + std::to_string(cur_page) +
                                " of " + std::to_string(total_pages) + ")";
        if (!query.empty()) page_line += " [filtered]";
        page_line += "\033[22m";
        frame.push_back(page_line);

        // Prompt / search input line.
        std::string prompt;
        if (confirm_delete && !rows.empty()) {
            size_t pick = std::min(selected, rows.size() - 1);
            const std::string& t = entries[rows[pick].idx].title;
            prompt = "\033[31mDelete " + truncate_plain(t, 40) +
                     "? [y/N]\033[0m";
        } else if (typing) {
            prompt = "/" + query;
        } else if (!query.empty()) {
            prompt = "\033[2m/" + query + "  (Esc clears)\033[22m";
        } else {
            prompt = "> ";
        }
        // Leave no attribute set behind us: a stray SGR would bleed into
        // whatever the terminal prints next.
        prompt += "\033[0m";
        frame.push_back(prompt);

        paint_frame(prev_frame, frame);
        prev_frame = std::move(frame);

        // Cursor: visible only while typing a search.
        if (typing && !cursor_shown) {
            show_cursor();
            cursor_shown = true;
        } else if (!typing && cursor_shown) {
            hide_cursor();
            cursor_shown = false;
        }
    };

    backfill.start(entries);
    render(false);

    std::string selected_title_out;
    bool running = true;

    while (running) {
        // While a search is streaming, poll with a timeout so freshly found
        // hits are painted without waiting for the next keypress.
        struct pollfd pfd{};
        pfd.fd = STDIN_FILENO;
        pfd.events = POLLIN;

        // A signal interrupts poll() with EINTR; Ctrl+C must leave the lister
        // rather than spin here, otherwise the terminal stays in raw mode and
        // the program looks hung.
        if (g_interrupted.load() || !g_running.load()) break;

        // Wake up periodically while anything is streaming in the background
       // (search hits, token counts); otherwise block until a key arrives.
        int pr = poll(&pfd, 1,
                      (searching || backfill.running()) ? 50 : -1);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }

        bool dirty = false;

        // A token count arrived: repaint so it shows up.
        size_t produced_now = backfill.produced.load(std::memory_order_relaxed);
        if (produced_now != tokens_seen) {
            tokens_seen = produced_now;
            dirty = true;
        }

        // Only fold in streamed results while a committed search is running;
        // once the user starts editing again those hits belong to an older
        // query and must not leak into the list.
        if (searching && !search_input && worker.running()) {
            std::vector<SearchIndex::Hit> fresh;
            size_t added = worker.drain(fresh);
            for (const auto& h : fresh) add_hit(h);

            // Keep results newest-first, matching the unfiltered ordering.
            if (added > 0) {
                // Sorting moves rows around; remember which conversation was
                // selected so streaming results do not shift the cursor onto
                // a different entry under the user's fingers.
                std::string keep;
                bool had_selection = !rows.empty() && selected < rows.size();
                if (had_selection) keep = entries[rows[selected].idx].title;

                std::sort(rows.begin(), rows.end(),
                          [&](const Row& a, const Row& b) {
                              return entries[a.idx].timestamp >
                                     entries[b.idx].timestamp;
                          });

                if (had_selection) {
                    for (size_t i = 0; i < rows.size(); ++i) {
                        if (entries[rows[i].idx].title == keep) {
                            selected = i;
                            break;
                        }
                    }
                }
                dirty = true;
            }
            if (!worker.running() || worker.done.load()) {
                searching = false;   // results are complete
                dirty = true;
            }
        }

        if (pr > 0 && (pfd.revents & POLLIN)) {
            KeyEvent ev = read_key(STDIN_FILENO);

            // Ctrl+C quits from either mode - while typing a query and while
            // browsing. Leaving the loop restores the terminal via
            // TermiosGuard, so an interrupt never strands raw mode.
            if (ev.key == Key::CtrlC) {
                running = false;
                continue;
            }

            // A pending delete swallows the next keypress: only y/Y goes
            // through, anything else cancels.
            if (confirm_delete) {
                confirm_delete = false;
                dirty = true;
                if (ev.key == Key::Char && (ev.ch == 'y' || ev.ch == 'Y'))
                    delete_selected();
            } else if (search_input) {
                switch (ev.key) {
                    case Key::Enter:
                        search_input = false;
                        start_search();
                        dirty = true;
                        break;

                    case Key::Escape:
                        // Abort the pending query, restore the full list.
                        stop_search();
                        query.clear();
                        rebuild_rows_from_query();
                        selected = 0;
                        top = 0;
                        search_input = false;
                        dirty = true;
                        break;

                    case Key::Backspace: {
                        if (!query.empty()) {
                            // Remove one UTF-8 character, not one byte.
                            size_t cut = query.size() - 1;
                            while (cut > 0 &&
                                   (static_cast<unsigned char>(query[cut]) & 0xC0) == 0x80)
                                --cut;
                            query.erase(cut);
                            rebuild_rows_from_query();
                            selected = 0;
                            top = 0;
                            dirty = true;
                        }
                        break;
                    }

                    case Key::Char:
                        if (ev.ch >= 32 && ev.ch < 127) {
                            query += ev.ch;
                            // Live title filtering while typing.
                            rebuild_rows_from_query();
                            selected = 0;
                            top = 0;
                            dirty = true;
                        }
                        break;

                    default: break;
                }
            } else {
                switch (ev.key) {
                    case Key::Up:
                        if (selected > 0) { --selected; dirty = true; }
                        break;
                    case Key::Down:
                        if (!rows.empty() && selected + 1 < rows.size()) {
                            ++selected;
                            dirty = true;
                        }
                        break;
                    case Key::PageUp: {
                        size_t page = visible_list_rows();
                        top = (top >= page) ? top - page : 0;
                        selected = std::min(top, rows.empty() ? 0 : rows.size() - 1);
                        dirty = true;
                        break;
                    }
                    case Key::PageDown: {
                        size_t page = visible_list_rows();
                        size_t max_top =
                            rows.size() > page ? rows.size() - page : 0;
                        top = std::min(top + page, max_top);
                        selected = std::min(top, rows.empty() ? 0 : rows.size() - 1);
                        dirty = true;
                        break;
                    }
                    case Key::Home:
                        selected = 0; top = 0; dirty = true;
                        break;
                    case Key::End: {
                        if (!rows.empty()) {
                            size_t page = visible_list_rows();
                            selected = rows.size() - 1;
                            size_t max_top =
                                rows.size() > page ? rows.size() - page : 0;
                            top = std::min(selected, max_top);
                            dirty = true;
                        }
                        break;
                    }

                    case Key::Tab:
                        expanded = !expanded;
                        dirty = true;
                        break;

                    case Key::Enter:
                        // Defensive: the row set can shrink while results
                        // stream in, so never index past the end.
                        if (!rows.empty()) {
                            size_t pick = std::min(selected, rows.size() - 1);
                            selected_title_out = entries[rows[pick].idx].title;
                            running = false;
                        }
                        break;

                    case Key::Escape:
                        // Clear an active filter.
                        if (!query.empty() || searching) {
                            stop_search();
                            query.clear();
                            rebuild_rows_from_query();
                            selected = 0;
                            top = 0;
                            dirty = true;
                        } else {
                            running = false;   // nothing to clear -> quit
                        }
                        break;

                    case Key::Char:
                        if (ev.ch == 'd' || ev.ch == 'D') {
                            // Ask before destroying anything.
                            confirm_delete = true;
                            dirty = true;
                        } else if (ev.ch == 'q' || ev.ch == 'Q') {
                            running = false;
                        } else if (ev.ch == '/') {
                            // Editing a query supersedes any running search.
                            stop_search();
                            search_input = true;
                            dirty = true;
                        } else if (ev.ch == 'j') {
                            if (!rows.empty() && selected + 1 < rows.size()) {
                                ++selected; dirty = true;
                            }
                        } else if (ev.ch == 'k') {
                            if (selected > 0) { --selected; dirty = true; }
                        } else if (ev.ch == 'g') {
                            selected = 0; top = 0; dirty = true;
                        } else if (ev.ch == 'G' || ev.ch == 'N') {
                            if (!rows.empty()) {
                                size_t page = visible_list_rows();
                                selected = rows.size() - 1;
                                size_t max_top =
                                    rows.size() > page ? rows.size() - page : 0;
                                top = std::min(selected, max_top);
                                dirty = true;
                            }
                        } else if (ev.ch == 'n' || ev.ch == 'p') {
                            // Page navigation: move the viewport by one screen.
                            size_t page = visible_list_rows();
                            if (ev.ch == 'n') {
                                size_t max_top =
                                    rows.size() > page ? rows.size() - page : 0;
                                top = std::min(top + page, max_top);
                            } else {
                                top = (top >= page) ? top - page : 0;
                            }
                            selected = std::min(
                                top, rows.empty() ? 0 : rows.size() - 1);
                            dirty = true;
                        }
                        break;

                    default: break;
                }
            }

            // Keep the selection inside the viewport. With snippets expanded
            // each entry takes several screen lines, so an index-based clamp
            // would leave the cursor below everything that is drawn.
            size_t list_rows_now = visible_list_rows();
            if (!rows.empty()) {
                auto height_of = [&](size_t idx) -> size_t {
                    const Row& row = rows[idx];
                    if (row.snippets.empty() || !expanded) return 1;
                    // render() gives every occurrence up to three lines.
                    return 1 + std::min<size_t>(row.snippets.size() * 3u,
                                               list_rows_now);
                };
                while (top < selected) {
                    size_t used = 0;
                    for (size_t r = top; r <= selected && r < rows.size(); ++r)
                        used += height_of(r);
                    if (used <= list_rows_now) break;
                    ++top;
                }
                if (selected < top) top = selected;
            }
        }

        if (dirty || searching) render(search_input);
    }

    stop_search();
    show_cursor();

    // Leave the terminal clean on exit.
    std::cout << "\033[H\033[J" << std::flush;

    return selected_title_out;
}

/*
 * Ask whether to continue a conversation whose last message is unanswered.
 *
 * `high -c` appends blindly, so a history ending on a user turn means the
 * previous question was never answered - continuing would bury it. The
 * message is printed in full first (it may be long), then [Y/n] decides;
 * anything but y/Y/Enter aborts.
 *
 * Returns true when there is no terminal to ask on: without one we cannot
 * prompt, and refusing to run would break scripts that pipe into high.
 */
UIManager::ContinueChoice
UIManager::confirm_continue(const std::string& last_message) {
    // No terminal to ask on (piped input, redirected output): behave exactly
    // as before rather than blocking a script.
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO))
        return ContinueChoice::Append;

    std::cout << "\n[Last message in this conversation]\n"
              << last_message;
    if (last_message.empty() || last_message.back() != '\n')
        std::cout << "\n";
    // Appending would put two user turns back to back; replacing drops the
    // unanswered one instead.
    std::cout << "[Overwrite it? [Y]es / [a]ppend anyway / [n]o]: "
              << std::flush;

    struct termios orig_tio;
    if (tcgetattr(STDIN_FILENO, &orig_tio) == -1)
        return ContinueChoice::Append;

    struct termios new_tio = orig_tio;
    // ISIG off as well: ^C must reach us as a byte rather than killing the
    // process halfway through the prompt.
    new_tio.c_lflag &= ~(ICANON | ECHO | ISIG);
    new_tio.c_cc[VMIN] = 0;
    new_tio.c_cc[VTIME] = 1;   // tenths of a second, so g_interrupted is seen
    tcsetattr(STDIN_FILENO, TCSANOW, &new_tio);

    ContinueChoice choice = ContinueChoice::Abort;
    struct pollfd fds[1];
    fds[0].fd = STDIN_FILENO;
    fds[0].events = POLLIN;

    while (!g_interrupted.load()) {
        if (poll(fds, 1, 100) <= 0) continue;
        char ch = 0;
        ssize_t r = read(STDIN_FILENO, &ch, 1);
        if (r != 1) continue;

        // Enter takes the default: overwrite.
        if (ch == 'y' || ch == 'Y' || ch == '\n' || ch == '\r')
            choice = ContinueChoice::Overwrite;
        else if (ch == 'a' || ch == 'A')
            choice = ContinueChoice::Append;
        break;   // anything else cancels
    }

    tcsetattr(STDIN_FILENO, TCSANOW, &orig_tio);
    std::cout << (choice == ContinueChoice::Overwrite ? "overwrite"
                  : choice == ContinueChoice::Append  ? "append"
                                                      : "cancel")
              << "\n";
    return choice;
}

bool UIManager::prompt_save_interrupted() {
    g_interrupted.store(false);

    int tty_fd = open("/dev/tty", O_RDWR);
    if (tty_fd == -1) {
        Logger::warn("[UI] Save prompt skipped: could not open /dev/tty");
        return false;
    }

    struct termios orig_tio;
    if (tcgetattr(tty_fd, &orig_tio) == -1) {
        close(tty_fd);
        return false;
    }

    struct termios new_tio = orig_tio;
    new_tio.c_lflag &= ~(ICANON | ECHO);
    new_tio.c_cc[VMIN] = 0;
    new_tio.c_cc[VTIME] = 0;
    tcsetattr(tty_fd, TCSANOW, &new_tio);

    const char* save_prompt = "\n[Interrupted] Save conversation? [Y/n]: ";
    write(tty_fd, save_prompt, std::strlen(save_prompt));

    char response_buf[4] = {0};
    int buf_idx = 0;
    bool decision_made = false;
    bool save = false;

    struct pollfd fds[1];
    fds[0].fd = tty_fd;
    fds[0].events = POLLIN;

    while (!decision_made) {
        if (g_interrupted.load()) {
            Logger::debug("[UI] Save prompt aborted");
            write(tty_fd, "Aborted.\n", 9);
            decision_made = true;
            break;
        }

        int ret = poll(fds, 1, 100);
        if (ret < 0) {
            if (errno == EINTR) continue;
            Logger::error("[UI] Poll error: %s", strerror(errno));
            break;
        }

        if (ret > 0) {
            if (!(fds[0].revents & POLLIN) &&
                (fds[0].revents & (POLLHUP | POLLERR))) {
                Logger::error("[UI] Poll hangup/error");
                break;
            }

            if (fds[0].revents & POLLIN) {
                char ch;
                ssize_t r = read(tty_fd, &ch, 1);
                if (r == 1) {
                    if (ch == '\n' || ch == '\r') {
                        if (buf_idx == 0) {
                            save = true;   // [Y/n] - bare Enter means yes
                        } else {
                            save = (response_buf[0] == 'y' ||
                                   response_buf[0] == 'Y');
                        }
                        decision_made = true;
                    } else if (ch == '\033') {
                        char seq[2];
                        read(tty_fd, seq, 2);
                    } else if (ch == ' ') {
                    } else {
                        if (buf_idx < 3) {
                            response_buf[buf_idx++] = ch;
                            if (buf_idx == 1 && (ch == 'n' || ch == 'N')) {
                                save = false;
                                decision_made = true;
                            }
                            if (buf_idx == 1 && (ch == 'y' || ch == 'Y')) {
                                save = true;
                                decision_made = true;
                            }
                        }
                    }
                } else if (r == 0) {
                    break;
                } else if (r == -1) {
                    if (errno == EINTR) continue;
                    Logger::error("[UI] Read error: %s", strerror(errno));
                    break;
                }
            }
        }
    }

    if (decision_made) {
        const char* res_str = save ? "y\n" : "n\n";
        write(tty_fd, res_str, 2);
    }

    tcsetattr(tty_fd, TCSANOW, &orig_tio);
    close(tty_fd);

    Logger::debug("[UI] Save decision: %s", save ? "YES" : "NO");
    return save;
}