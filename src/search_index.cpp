#include "search_index.hpp"
#include "config.hpp"
#include "logger.hpp"
#include "json_utils.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>

#ifdef HIGH_HAVE_SQLITE
#include <sqlite3.h>
#endif

namespace SearchIndex {

/*
 * -----------------------------------------------------------------------------
 * Matching helpers
 * -----------------------------------------------------------------------------
 */

// ASCII-only case folding that never changes the byte length of a string.
// Bytes >= 0x80 (UTF-8 continuation/lead bytes) are left untouched so that
// offsets computed on the folded copy stay valid for the original - this is
// what lets highlight_matches() map match positions back onto real text.
static std::string fold_ascii(const std::string& s) {
    std::string out = s;
    for (char& c : out) {
        unsigned char uc = static_cast<unsigned char>(c);
        if (uc < 0x80) {
            c = static_cast<char>(std::tolower(uc));
        }
    }
    return out;
}

size_t find_ci(const std::string& haystack, const std::string& needle,
               size_t from) {
    if (needle.empty() || from >= haystack.size()) return std::string::npos;

    // Fast path: nothing to fold.
    bool needs_fold = false;
    for (char c : needle) {
        unsigned char uc = static_cast<unsigned char>(c);
        if (uc < 0x80 && std::isupper(uc)) { needs_fold = true; break; }
    }

    if (!needs_fold) {
        return haystack.find(needle, from);
    }

    std::string folded_hay = fold_ascii(haystack);
    std::string folded_needle = fold_ascii(needle);
    return folded_hay.find(folded_needle, from);
}

bool matches(const std::string& text, const std::string& query) {
    if (query.empty()) return true;
    if (query.find('*') == std::string::npos &&
        query.find('?') == std::string::npos) {
        return find_ci(text, query) != std::string::npos;
    }

    // Classic iterative glob match with backtracking: O(n*m), no recursion.
    const size_t n = text.size();
    const size_t m = query.size();

    auto eq = [](char a, char b) {
        unsigned char ua = static_cast<unsigned char>(a);
        unsigned char ub = static_cast<unsigned char>(b);
        if (ua < 0x80 && ub < 0x80)
            return std::tolower(ua) == std::tolower(ub);
        return a == b;
    };

    size_t ti = 0, qi = 0, star_q = std::string::npos, star_t = 0;
    while (ti < n) {
        if (qi < m && query[qi] == '*') {
            star_q = ++qi;
            star_t = ti;
        } else if (qi < m && (query[qi] == '?' || eq(query[qi], text[ti]))) {
            ++ti;
            ++qi;
        } else if (star_q != std::string::npos) {
            qi = star_q;
            ti = ++star_t;
        } else {
            return false;
        }
    }
    while (qi < m && query[qi] == '*') ++qi;
    return qi == m;
}

std::vector<std::pair<size_t, size_t>> match_ranges(const std::string& text,
                                                    const std::string& query) {
    std::vector<std::pair<size_t, size_t>> ranges;
    if (query.empty() || !matches(text, query)) return ranges;

    // Split the pattern on wildcards and locate each literal run in order.
    size_t search_from = 0;
    size_t start = 0;
    for (size_t i = 0; i <= query.size(); ++i) {
        bool at_end = (i == query.size());
        if (!at_end && query[i] != '*' && query[i] != '?') continue;

        std::string literal = query.substr(start, i - start);
        if (!literal.empty()) {
            size_t pos = find_ci(text, literal, search_from);
            if (pos == std::string::npos) return ranges;  // defensive
            ranges.emplace_back(pos, pos + literal.size());
            search_from = pos + literal.size();
        }
        start = i + 1;
    }

    if (ranges.empty()) {
        // Pattern was all wildcards - nothing specific to highlight.
        return ranges;
    }
    return ranges;
}

std::string to_like_pattern(const std::string& query) {
    std::string out;
    out.reserve(query.size() + 2);
    for (char c : query) {
        switch (c) {
            case '*': out += '%'; break;
            case '?': out += '_'; break;
            // Escape LIKE metacharacters so they stay literal.
            case '%':
            case '_':
            case '\\': out += '\\'; out += c; break;
            default: out += c;
        }
    }
    return out;
}

// Every occurrence gets its own window; the caller shows them all.
std::vector<std::string> make_snippets(const std::string& text,
                                      const std::string& needle,
                                      size_t max) {
    std::vector<std::string> out;
    if (text.empty() || needle.empty()) return out;

    // Find every occurrence, not just the first - a conversation may mention
    // the keyword several times and each is worth showing.
    std::vector<std::pair<size_t, size_t>> occurrences;
    size_t search_from = 0;
    while (occurrences.size() < max) {
        auto ranges = match_ranges(text.substr(search_from), needle);
        if (ranges.empty()) break;
        for (const auto& r : ranges) {
            occurrences.emplace_back(r.first + search_from,
                                     r.second + search_from);
            if (occurrences.size() >= max) break;
        }
        size_t last_end = occurrences.back().second;
        if (last_end <= search_from) break;   // no forward progress
        search_from = last_end;
    }

    for (const auto& r : occurrences) {
        // Centre the window on this occurrence so truncation cannot cut the
        // keyword away - that is what made snippets look unrelated.
        size_t radius = 60;
        size_t start = r.first > radius ? r.first - radius : 0;
        while (start > 0 &&
               (static_cast<unsigned char>(text[start]) & 0xC0) == 0x80)
            --start;

        size_t end = std::min(text.size(), r.second + radius);
        while (end < text.size() &&
               (static_cast<unsigned char>(text[end]) & 0xC0) == 0x80)
            ++end;

        std::string snip;
        if (start > 0) snip += "...";
        for (size_t i = start; i < end; ++i) {
            char c = text[i];
            snip += (c == '\n' || c == '\r' || c == '\t') ? ' ' : c;
        }
        if (end < text.size()) snip += "...";

        out.push_back(std::move(snip));
        if (out.size() >= max) break;
    }
    return out;
}


/*
 * -----------------------------------------------------------------------------
 * Conversation text extraction
 * -----------------------------------------------------------------------------
 */

// Concatenate every message body of a conversation file into one searchable
// blob. Returns false when the file cannot be read/parsed.
static bool extract_body(const std::filesystem::path& path, std::string& out) {
    std::ifstream ifs(path);
    if (!ifs.is_open()) return false;

    std::string content((std::istreambuf_iterator<char>(ifs)),
                        std::istreambuf_iterator<char>());
    if (content.empty()) { out.clear(); return true; }

    json_error_t error;
    JsonPtr root(json_loads(content.c_str(), 0, &error));
    if (!root) {
        // Not valid JSON - fall back to the raw bytes so search still works
        // on damaged files instead of silently skipping them.
        out = std::move(content);
        return true;
    }

    json_t* msgs = json_object_get(root.get(), "messages");
    if (!json_is_array(msgs)) { out.clear(); return true; }

    size_t idx;
    json_t* value;
    json_array_foreach(msgs, idx, value) {
        json_t* content_obj = json_object_get(value, "content");
        if (json_is_string(content_obj)) {
            const char* s = json_string_value(content_obj);
            out.append(s ? s : "");
            out += '\n';
        }
    }
    return true;
}

/*
 * -----------------------------------------------------------------------------
 * SQLite-backed persistent index
 * -----------------------------------------------------------------------------
 */

#ifdef HIGH_HAVE_SQLITE

namespace {

struct DbCloser {
    void operator()(sqlite3* db) const noexcept { if (db) sqlite3_close(db); }
};
using DbPtr = std::unique_ptr<sqlite3, DbCloser>;

std::string index_path() {
    return Config::instance().get_config_dir() + "/search-index.db";
}

DbPtr open_db(bool create) {
    const std::string path = index_path();
    // The database lives next to the conversations; make sure that directory
    // exists before asking sqlite to create a file in it (otherwise
    // SQLITE_CANTOPEN and every cache lookup silently fails).
    if (create) {
        std::error_code ec;
        std::filesystem::create_directories(
            std::filesystem::path(path).parent_path(), ec);
    }
    sqlite3* raw = nullptr;
    int flags = SQLITE_OPEN_READWRITE | (create ? SQLITE_OPEN_CREATE : 0);
    if (sqlite3_open_v2(path.c_str(), &raw, flags, nullptr) != SQLITE_OK) {
        if (raw) sqlite3_close(raw);
        return DbPtr(nullptr);
    }
    // Wait rather than fail when another instance holds the write lock.
    sqlite3_busy_timeout(raw, 2000);
    return DbPtr(raw);
}

// True when `conversations` already has a column of this name.
bool has_column(sqlite3* db, const char* want) {
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, "PRAGMA table_info(conversations)", -1,
                           &stmt, nullptr) != SQLITE_OK)
        return false;

    bool found = false;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        const unsigned char* name = sqlite3_column_text(stmt, 1);
        if (name && std::strcmp(reinterpret_cast<const char*>(name), want) == 0) {
            found = true;
            break;
        }
    }
    sqlite3_finalize(stmt);
    return found;
}

bool ensure_schema(sqlite3* db) {
    const char* ddl =
        "CREATE TABLE IF NOT EXISTS conversations("
        "  title TEXT PRIMARY KEY,"
        "  mtime INTEGER NOT NULL,"
        "  size  INTEGER NOT NULL,"
        "  body  TEXT NOT NULL,"
        "  tokens INTEGER,"         // NULL until the server counted it
        "  tokens_mtime INTEGER,"   // file mtime the count was taken at
        "  model TEXT,"             // display metadata cache
        "  interrupted INTEGER"
        ");";
    if (sqlite3_exec(db, ddl, nullptr, nullptr, nullptr) != SQLITE_OK)
        return false;

    // WAL lets the UI thread read while the token-backfill thread writes;
    // without it concurrent writers hit SQLITE_BUSY and rows silently failed
    // to index ("[search] failed to index ...").
    sqlite3_exec(db, "PRAGMA journal_mode=WAL", nullptr, nullptr, nullptr);
    sqlite3_exec(db, "PRAGMA synchronous=NORMAL", nullptr, nullptr, nullptr);

    // Databases written before these columns existed lack them; add each in
    // place so an existing index keeps working.
    if (!has_column(db, "tokens")) {
        sqlite3_exec(db,
                     "ALTER TABLE conversations ADD COLUMN tokens INTEGER",
                     nullptr, nullptr, nullptr);
    }
    if (!has_column(db, "model")) {
        sqlite3_exec(db,
                     "ALTER TABLE conversations ADD COLUMN model TEXT",
                     nullptr, nullptr, nullptr);
    }
    if (!has_column(db, "interrupted")) {
        sqlite3_exec(db,
                     "ALTER TABLE conversations ADD COLUMN interrupted INTEGER",
                     nullptr, nullptr, nullptr);
    }
    if (!has_column(db, "tokens_mtime")) {
        sqlite3_exec(db,
                     "ALTER TABLE conversations ADD COLUMN tokens_mtime INTEGER",
                     nullptr, nullptr, nullptr);
    }
    return true;
}

// mtime of a conversation file in the same units sync() stores (-1 when it
// cannot be read). Used to tell whether a cached token count is still current.
long long conversation_file_mtime(const std::string& title) {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path p = fs::path(Config::instance().get_config_dir()) /
                 "conversations" / (title + ".json");
    if (!fs::exists(p, ec)) return -1;
    try {
        auto ftime = fs::last_write_time(p);
        return static_cast<long long>(
            std::chrono::duration_cast<std::chrono::seconds>(
                ftime.time_since_epoch()).count());
    } catch (...) {
        return -1;
    }
}

} // namespace

bool available() {
    static const bool ok = [] {
        DbPtr db = open_db(true);
        if (!db) return false;
        return ensure_schema(db.get());
    }();
    return ok;
}

void sync() {
    if (!available()) return;

    DbPtr db = open_db(true);
    if (!db || !ensure_schema(db.get())) {
        Logger::warn("[search] could not open index database");
        return;
    }

    const std::string conv_dir =
        Config::instance().get_config_dir() + "/conversations";
    if (!std::filesystem::exists(conv_dir)) return;

    sqlite3_stmt* lookup = nullptr;
    sqlite3_prepare_v2(db.get(),
                       "SELECT mtime, size FROM conversations WHERE title=?1",
                       -1, &lookup, nullptr);

    sqlite3_stmt* upsert = nullptr;
    // A changed file invalidates its cached token count: the row is only
    // re-written when mtime/size differ, so clearing `tokens` here means a
    // conversation that grew gets recounted instead of keeping a stale number.
    sqlite3_prepare_v2(db.get(),
                       "INSERT INTO conversations(title,mtime,size,body,tokens)"
                       " VALUES(?1,?2,?3,?4,NULL)"
                       " ON CONFLICT(title) DO UPDATE SET"
                       " mtime=excluded.mtime, size=excluded.size, body=excluded.body,"
                       " tokens=NULL",
                       -1, &upsert, nullptr);

    if (!lookup || !upsert) {
        Logger::warn("[search] could not prepare index statements");
        if (lookup) sqlite3_finalize(lookup);
        if (upsert) sqlite3_finalize(upsert);
        return;
    }

    size_t indexed = 0, skipped = 0;

    for (const auto& entry : std::filesystem::directory_iterator(conv_dir)) {
        if (entry.path().extension() != ".json") continue;

        const std::string title = entry.path().stem().string();

        int64_t mtime = 0;
        uintmax_t size = 0;
        try {
            auto ftime = std::filesystem::last_write_time(entry.path());
            mtime = static_cast<int64_t>(
                std::chrono::duration_cast<std::chrono::seconds>(
                    ftime.time_since_epoch()).count());
            size = std::filesystem::file_size(entry.path());
        } catch (...) {
            continue;
        }

        // Skip unchanged files - this is what makes repeated searches cheap.
        bool up_to_date = false;
        sqlite3_reset(lookup);
        sqlite3_bind_text(lookup, 1, title.c_str(), -1, SQLITE_TRANSIENT);
        if (sqlite3_step(lookup) == SQLITE_ROW) {
            int64_t old_mtime = sqlite3_column_int64(lookup, 0);
            int64_t old_size = static_cast<int64_t>(sqlite3_column_int64(lookup, 1));
            up_to_date = (old_mtime == mtime && old_size == static_cast<int64_t>(size));
        }

        if (up_to_date) { ++skipped; continue; }

        std::string body;
        if (!extract_body(entry.path(), body)) continue;

        sqlite3_reset(upsert);
        sqlite3_bind_text(upsert, 1, title.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(upsert, 2, mtime);
        sqlite3_bind_int64(upsert, 3, static_cast<int64_t>(size));
        sqlite3_bind_text(upsert, 4, body.c_str(), -1, SQLITE_TRANSIENT);

        if (sqlite3_step(upsert) != SQLITE_DONE) {
            Logger::warn("[search] failed to index %s: %s", title.c_str(), sqlite3_errmsg(db.get()));
        } else {
            ++indexed;
        }
    }

    sqlite3_finalize(lookup);
    sqlite3_finalize(upsert);

    // Drop rows whose file is gone. A conversation deleted outside high (or a
    // row left behind by an older index format) would otherwise keep matching
    // searches forever, and picking it fails to open anything.
    size_t pruned = 0;
    sqlite3_stmt* titles = nullptr;
    if (sqlite3_prepare_v2(db.get(), "SELECT title FROM conversations", -1,
                           &titles, nullptr) == SQLITE_OK) {
        std::vector<std::string> gone;
        while (sqlite3_step(titles) == SQLITE_ROW) {
            const unsigned char* t = sqlite3_column_text(titles, 0);
            if (!t) continue;
            std::string title(reinterpret_cast<const char*>(t));
            std::error_code ec;
            if (!std::filesystem::exists(
                    std::filesystem::path(conv_dir) / (title + ".json"), ec)) {
                gone.push_back(std::move(title));
            }
        }
        sqlite3_finalize(titles);

        if (!gone.empty()) {
            sqlite3_stmt* del = nullptr;
            if (sqlite3_prepare_v2(db.get(),
                                   "DELETE FROM conversations WHERE title=?1",
                                   -1, &del, nullptr) == SQLITE_OK) {
                for (const auto& title : gone) {
                    sqlite3_reset(del);
                    sqlite3_bind_text(del, 1, title.c_str(), -1,
                                      SQLITE_TRANSIENT);
                    if (sqlite3_step(del) == SQLITE_DONE) ++pruned;
                }
                sqlite3_finalize(del);
            }
        }
    }

    if (indexed > 0 || pruned > 0) {
        Logger::debug("[search] indexed %zu conversation(s), %zu unchanged, "
                      "%zu dropped", indexed, skipped, pruned);
    }
}

std::vector<Hit> query(const std::string& needle, size_t limit) {
    std::vector<Hit> hits;
    if (needle.empty() || !available()) return hits;

    DbPtr db = open_db(false);
    if (!db) return hits;

    sqlite3_stmt* stmt = nullptr;
    // LIKE with an ESCAPE clause gives the same semantics as SearchIndex::
    // matches() (case-insensitive substring, '*'/'?' wildcards) while still
    // running inside SQLite rather than in a C++ loop.
    const char* sql =
        "SELECT title, body FROM conversations"
        " WHERE lower(body) LIKE ?1 ESCAPE '\\'"
        "    OR lower(title) LIKE ?1 ESCAPE '\\'"
        " ORDER BY mtime DESC";

    if (sqlite3_prepare_v2(db.get(), sql, -1, &stmt, nullptr) != SQLITE_OK) {
        Logger::warn("[search] query prepare failed: %s", sqlite3_errmsg(db.get()));
        return hits;
    }

    // Both sides must be folded: SQLite's lower() only folds the column,
    // so an uppercase query would otherwise never match. fold_ascii() is the
    // same folding find_ci() uses, keeping this path identical to scan_all().
    std::string pattern = "%" + to_like_pattern(fold_ascii(needle)) + "%";
    sqlite3_bind_text(stmt, 1, pattern.c_str(), -1, SQLITE_TRANSIENT);

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        Hit hit;
        const unsigned char* t = sqlite3_column_text(stmt, 0);
        const unsigned char* b = sqlite3_column_text(stmt, 1);
        if (t) hit.title = reinterpret_cast<const char*>(t);
        if (b) {
            std::string body_text = reinterpret_cast<const char*>(b);
            hit.snippets = make_snippets(body_text, needle);
        }

        // Title-only matches get no snippet; show the title itself instead.
        hits.push_back(std::move(hit));

        if (limit && hits.size() >= limit) break;
    }

    sqlite3_finalize(stmt);
    return hits;
}

void remove(const std::string& title) {
    if (title.empty() || !available()) return;

    DbPtr db = open_db(false);
    if (!db) return;

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db.get(),
                           "DELETE FROM conversations WHERE title=?1",
                           -1, &stmt, nullptr) != SQLITE_OK)
        return;

    sqlite3_bind_text(stmt, 1, title.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(stmt) != SQLITE_DONE)
        Logger::warn("[search] failed to drop %s from the index", title.c_str());
    sqlite3_finalize(stmt);
}

bool get_tokens(const std::string& title, long long& out) {
    if (title.empty() || !available()) return false;

    DbPtr db = open_db(false);
    if (!db) return false;

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db.get(),
                           "SELECT tokens, tokens_mtime FROM conversations"
                           " WHERE title=?1",
                           -1, &stmt, nullptr) != SQLITE_OK)
        return false;

    bool found = false;
    sqlite3_bind_text(stmt, 1, title.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(stmt) == SQLITE_ROW &&
        sqlite3_column_type(stmt, 0) != SQLITE_NULL) {
        // Only trust the count for the revision it was computed from: a
        // conversation that changed since must be recounted.
        long long stored_mtime = sqlite3_column_int64(stmt, 1);
        if (stored_mtime == conversation_file_mtime(title)) {
            out = static_cast<long long>(sqlite3_column_int64(stmt, 0));
            found = true;
        }
    }
    sqlite3_finalize(stmt);
    return found;
}

void set_tokens(const std::string& title, long long tokens) {
    if (title.empty() || tokens < 0 || !available()) return;

    DbPtr db = open_db(true);
    if (!db) return;

    // The row may not exist yet (a conversation saved before the index was
    // ever synced). Insert a placeholder and let sync() fill in mtime/size/
    // body later - ON CONFLICT keeps whatever is already there.
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db.get(),
                           "INSERT INTO conversations"
                           "(title,mtime,size,body,tokens,tokens_mtime)"
                           " VALUES(?1,0,0,'',?2,?3)"
                           " ON CONFLICT(title) DO UPDATE SET tokens=excluded.tokens,"
                           " tokens_mtime=excluded.tokens_mtime",
                           -1, &stmt, nullptr) != SQLITE_OK)
        return;

    sqlite3_bind_text(stmt, 1, title.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 2, tokens);
    // Record which revision this count belongs to (see get_tokens).
    sqlite3_bind_int64(stmt, 3, conversation_file_mtime(title));
    if (sqlite3_step(stmt) != SQLITE_DONE)
        Logger::warn("[search] failed to store token count for %s", title.c_str());
    sqlite3_finalize(stmt);
}

bool get_meta(const std::string& title, long long mtime, Meta& out) {
    if (title.empty() || !available()) return false;

    DbPtr db = open_db(false);
    if (!db) return false;

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db.get(),
                           "SELECT mtime, model, interrupted FROM conversations"
                           " WHERE title=?1",
                           -1, &stmt, nullptr) != SQLITE_OK)
        return false;

    bool found = false;
    sqlite3_bind_text(stmt, 1, title.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(stmt) == SQLITE_ROW &&
        sqlite3_column_int64(stmt, 0) == mtime &&
        sqlite3_column_type(stmt, 1) != SQLITE_NULL) {
        const unsigned char* model = sqlite3_column_text(stmt, 1);
        out.model = model ? reinterpret_cast<const char*>(model) : "";
        out.interrupted = sqlite3_column_int(stmt, 2) != 0;
        found = true;
    }
    sqlite3_finalize(stmt);
    return found;
}

void set_meta(const std::string& title, long long mtime, const Meta& meta) {
    if (title.empty() || !available()) return;

    DbPtr db = open_db(true);
    if (!db) return;

    sqlite3_stmt* stmt = nullptr;
    // The row may not exist yet; the placeholder body/size are filled in by
    // the next sync(), which only rewrites mtime/size/body.
    if (sqlite3_prepare_v2(db.get(),
                           "INSERT INTO conversations"
                           "(title,mtime,size,body,model,interrupted)"
                           " VALUES(?1,?2,0,'',?3,?4)"
                           " ON CONFLICT(title) DO UPDATE SET"
                           " mtime=excluded.mtime, model=excluded.model,"
                           " interrupted=excluded.interrupted",
                           -1, &stmt, nullptr) != SQLITE_OK)
        return;

    sqlite3_bind_text(stmt, 1, title.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 2, mtime);
    sqlite3_bind_text(stmt, 3, meta.model.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 4, meta.interrupted ? 1 : 0);
    if (sqlite3_step(stmt) != SQLITE_DONE)
        Logger::warn("[search] failed to cache metadata for %s", title.c_str());
    sqlite3_finalize(stmt);
}

#else  // !HIGH_HAVE_SQLITE

bool available() { return false; }
void sync() {}
std::vector<Hit> query(const std::string&, size_t) { return {}; }
void remove(const std::string&) {}

// Without SQLite there is nowhere to cache a count. Report "unknown" rather
// than recomputing it on every render.
bool get_tokens(const std::string&, long long&) { return false; }
void set_tokens(const std::string&, long long) {}
bool get_meta(const std::string&, long long, Meta&) { return false; }
void set_meta(const std::string&, long long, const Meta&) {}

#endif // HIGH_HAVE_SQLITE

/*
 * -----------------------------------------------------------------------------
 * Progressive scan (backend-independent)
 * -----------------------------------------------------------------------------
 */

size_t scan_all(const std::string& needle,
                const std::function<bool(const Hit&)>& on_hit,
                const std::atomic<bool>* cancel) {
    if (needle.empty() || !on_hit) return 0;

    const std::string conv_dir =
        Config::instance().get_config_dir() + "/conversations";
    if (!std::filesystem::exists(conv_dir)) return 0;

    // Newest first, matching the lister's ordering.
    struct Entry {
        std::filesystem::path path;
        std::string title;
        std::filesystem::file_time_type mtime;
    };
    std::vector<Entry> files;
    for (const auto& e : std::filesystem::directory_iterator(conv_dir)) {
        if (e.path().extension() != ".json") continue;
        try {
            files.push_back({e.path(), e.path().stem().string(),
                             std::filesystem::last_write_time(e.path())});
        } catch (...) {}
    }
    std::sort(files.begin(), files.end(),
              [](const Entry& a, const Entry& b) { return a.mtime > b.mtime; });

    size_t found = 0;
    for (const auto& f : files) {
        if (cancel && cancel->load(std::memory_order_relaxed)) break;

        std::string body;
        if (!extract_body(f.path, body)) continue;

        bool title_hit = matches(f.title, needle);
        bool body_hit = !body.empty() && matches(body, needle);
        if (!title_hit && !body_hit) continue;

        Hit hit;
        hit.title = f.title;
        if (body_hit) {
            hit.snippets = make_snippets(body, needle);
        }

        ++found;
        if (!on_hit(hit)) break;
    }
    return found;
}

} // namespace SearchIndex