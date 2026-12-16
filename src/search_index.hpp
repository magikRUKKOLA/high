#ifndef SEARCH_INDEX_HPP
#define SEARCH_INDEX_HPP

#include <atomic>
#include <functional>
#include <string>
#include <vector>

/*
 * =============================================================================
 * Full-text search over conversation history
 * =============================================================================
 *
 * The interactive lister needs to answer "which conversations mention X?"
 * across *every* stored conversation, not just the visible page. Reading and
 * parsing thousands of JSON files on every keystroke is far too slow, so this
 * module provides two cooperating strategies:
 *
 *   1. Persistent index (SQLite)
 *      When built with HIGH_HAVE_SQLITE a small database lives next to the
 *      conversations (<config_dir>/search-index.db). It caches the extracted
 *      text of every conversation together with its mtime/size, so only files
 *      that actually changed are re-read. Queries then run in SQL instead of
 *      touching the filesystem.
 *
 *   2. Progressive scan (always available)
 *      Without SQLite - or while the index is still being built - matches are
 *      produced by streaming over the conversation directory and reported
 *      through a callback as they are found, so results appear immediately
 *      instead of after a long blocking pause.
 *
 * Both paths use the same matching rule (case-insensitive substring), which
 * keeps behaviour identical between builds and lets the UI highlight the
 * matched text verbatim.
 * =============================================================================
 */

namespace SearchIndex {

struct Hit {
    std::string title;                  // conversation file stem
    std::vector<std::string> snippets;  // one window per occurrence
};

// Build up to `max` context windows, each centred on an occurrence of the
// query so the keyword is always inside the visible part.
std::vector<std::string> make_snippets(const std::string& text,
                                      const std::string& needle,
                                      size_t max = 5);

// True when a persistent SQLite index is compiled in and usable at runtime.
bool available();

/*
 * Bring the on-disk index up to date. Only conversations whose mtime or size
 * changed since the last sync are re-read. Safe to call repeatedly; no-op
 * (and cheap) when nothing changed. No-op entirely without SQLite support.
 */
void sync();

/*
 * Query the persistent index for `needle` (case-insensitive substring).
 * Returns hits newest-first. Empty vector if the index is unavailable or
 * contains no match. limit == 0 means "no limit".
 */
std::vector<Hit> query(const std::string& needle, size_t limit = 0);

/*
 * Progressive scan over every conversation file.
 *
 * Calls `on_hit` for each matching conversation as it is discovered; the
 * callback returns false to abort early. `cancel`, when non-null, is polled
 * between files so a superseded search stops promptly.
 *
 * Returns the number of hits reported.
 */
size_t scan_all(const std::string& needle,
                const std::function<bool(const Hit&)>& on_hit,
                const std::atomic<bool>* cancel = nullptr);

// Case-insensitive substring search (ASCII case folding; UTF-8 safe).
size_t find_ci(const std::string& haystack, const std::string& needle,
               size_t from = 0);

/*
 * Wildcard-aware matching.
 *
 * A query without wildcards is a plain case-insensitive substring test. With
 * '*' (any run of characters) or '?' (exactly one character) it becomes a
 * glob pattern, e.g. "conv_*2026" or "fix?d".
 */
bool matches(const std::string& text, const std::string& query);

/*
 * Byte ranges [begin,end) inside `text` that the query matched.
 *
 * Used to highlight hits in place. For wildcard queries each literal run of
 * the pattern is reported separately, which is what a reader expects to see
 * emphasised ("foo*bar" highlights "foo" and "bar", not the whole line).
 */
std::vector<std::pair<size_t, size_t>> match_ranges(const std::string& text,
                                                    const std::string& query);

// Translate a glob pattern into an SQL LIKE pattern (with ESCAPE '\').
std::string to_like_pattern(const std::string& query);

/*
 * Drop a conversation from the persistent index.
 *
 * Called after the file is deleted so a stale row cannot keep answering
 * searches for something that no longer exists. No-op without SQLite.
 */
void remove(const std::string& title);

/*
 * ---------------------------------------------------------------------------
 * Token accounting
 * ---------------------------------------------------------------------------
 *
 * The lister shows how long each conversation is, in tokens. Counting them
 * needs the server (POST /tokenize), so a count is computed once - when the
 * conversation is saved - and cached here rather than recomputed per render.
 *
 * A missing row or a NULL column means "not counted yet"; callers should
 * treat that as unknown rather than zero.
 */
bool get_tokens(const std::string& title, long long& out);
void set_tokens(const std::string& title, long long tokens);

/*
 * ---------------------------------------------------------------------------
 * Display metadata cache
 * ---------------------------------------------------------------------------
 *
 * The lister shows the model and interrupted flag of every row it paints.
 * Both live inside the conversation JSON, so reading them means parsing a
 * file that can be megabytes long - once per row scrolled into view. Caching
 * them here (keyed by title + mtime) makes scrolling cost one stat() instead
 * of a full parse; a changed file simply misses the cache and is re-read.
 */
struct Meta {
    std::string model;
    bool interrupted = false;
};

// True when `out` was filled from the cache for this exact revision.
bool get_meta(const std::string& title, long long mtime, Meta& out);
void set_meta(const std::string& title, long long mtime, const Meta& meta);

} // namespace SearchIndex

#endif