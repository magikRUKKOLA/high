#include "conversation_manager.hpp"
#include "api_client.hpp"
#include "config.hpp"
#include "logger.hpp"
#include "json_utils.hpp"
#include "chat_controller.hpp"
#include "search_index.hpp"
#include <filesystem>
#include <fstream>
#include <algorithm>
#include <chrono>
#include <cstring>
#include <iomanip>
#include <sstream>

void ConversationManager::ensure_config_dir() {
    const Config& config = Config::instance();
    std::filesystem::create_directories(config.get_config_dir() + "/conversations");
}

// A conversation title becomes part of a file path under
// <config_dir>/conversations/. Generated titles are timestamps, but -s/-c take
// one straight from the command line, so reject anything that could escape
// that directory (path separators or "." / "..").
static bool is_safe_title(const std::string& title) {
    if (title.empty() || title == "." || title == "..") return false;
    for (char c : title)
        if (c == '/' || c == '\\' || c == '\0') return false;
    return true;
}

// NEW: Fast count - only counts files, doesn't parse JSON
size_t ConversationManager::count_conversations() {
    ensure_config_dir();
    const Config& config = Config::instance();
    std::string conv_dir = config.get_config_dir() + "/conversations";
    
    if (!std::filesystem::exists(conv_dir)) return 0;
    
    size_t count = 0;
    for (const auto& entry : std::filesystem::directory_iterator(conv_dir)) {
        // Only real conversations. A save leaves "<title>.json.bak" behind
        // as the previous revision, and counting those made the total larger
        // than the list: `high -l` then printed nothing at all for a
        // directory holding only backups (the "no conversations" branch was
        // skipped) and asked for one page too many.
        if (entry.path().extension() == ".json") {
            count++;
        }
    }
    
    return count;
}

// NEW: Paginated listing - only loads metadata for visible items
ConversationManager::ConversationPage ConversationManager::list_conversations_page(
    size_t page, size_t page_size) {
    
    ensure_config_dir();
    const Config& config = Config::instance();
    std::string conv_dir = config.get_config_dir() + "/conversations";
    
    ConversationPage result;
    result.page = page;
    result.page_size = page_size;
    
    if (!std::filesystem::exists(conv_dir)) {
        return result;
    }
    
    // First pass: collect all file info (fast - no JSON parsing)
    struct FileInfo {
        std::string title;
        std::filesystem::path path;
        std::filesystem::file_time_type mtime;
    };
    
    std::vector<FileInfo> files;
    files.reserve(1024);  // Pre-allocate for performance
    
    for (const auto& entry : std::filesystem::directory_iterator(conv_dir)) {
        if (entry.path().extension() != ".json") continue;
        
        try {
            FileInfo info;
            info.title = entry.path().stem().string();
            info.path = entry.path();
            info.mtime = std::filesystem::last_write_time(entry.path());
            files.push_back(info);
        } catch (...) {
            Logger::warn("Skipping invalid conversation file: %s", 
                        entry.path().filename().c_str());
        }
    }
    
    result.total_count = files.size();
    
    // Sort by modification time (newest first)
    std::sort(files.begin(), files.end(),
              [](const FileInfo& a, const FileInfo& b) {
                  return a.mtime > b.mtime;
              });
    
    // Calculate page boundaries
    size_t start_idx = page * page_size;
    size_t end_idx = std::min(start_idx + page_size, files.size());
    
    if (start_idx >= files.size()) {
        return result;  // Empty page
    }
    
    // Second pass: load metadata ONLY for visible items
    result.conversations.reserve(end_idx - start_idx);

    for (size_t i = start_idx; i < end_idx; ++i) {
        const auto& file = files[i];

        ConversationInfo info;
        if (!load_conversation_info(file.title, info)) {
            // File vanished between the scan and the read: keep the title so
            // the row still renders instead of silently disappearing.
            info.title = file.title;
        }
        result.conversations.push_back(info);
    }

    result.has_more = (end_idx < files.size());

    return result;
}

// Load display metadata for a single conversation. Cheap enough to call
// lazily per visible row; the interactive lister uses this so that search
// never has to parse JSON for conversations it does not show.
bool ConversationManager::load_conversation_info(const std::string& title,
                                                ConversationInfo& out) {
    if (!is_safe_title(title)) return false;
    const Config& config = Config::instance();
    std::filesystem::path path =
        std::filesystem::path(config.get_config_dir()) / "conversations" /
        (title + ".json");

    out.title = title;

    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        return false;
    }

    int64_t mtime_s = 0;
    try {
        auto mtime = std::filesystem::last_write_time(path);
        out.timestamp =
            std::chrono::clock_cast<std::chrono::system_clock>(mtime);
        // Same convention as SearchIndex::sync(), so the cache below and the
        // search index agree on what "this revision" means.
        mtime_s = static_cast<int64_t>(
            std::chrono::duration_cast<std::chrono::seconds>(
                mtime.time_since_epoch()).count());
    } catch (...) {
        out.timestamp = std::chrono::system_clock::now();
    }

    // Fast path: a previous run already parsed this exact revision, so the
    // model and interrupted flag come straight from SQLite. Scrolling through
    // large conversations then costs one stat() per row instead of a full
    // JSON parse.
    SearchIndex::Meta cached;
    if (mtime_s != 0 && SearchIndex::get_meta(title, mtime_s, cached)) {
        out.model = std::move(cached.model);
        out.interrupted = cached.interrupted;
        return true;
    }

    try {
        std::ifstream ifs(path);
        if (!ifs.is_open()) return false;

        std::string content((std::istreambuf_iterator<char>(ifs)),
                            std::istreambuf_iterator<char>());

        json_error_t error;
        JsonPtr root(json_loads(content.c_str(), 0, &error));
        if (root) {
            json_t* interrupted_obj = json_object_get(root.get(), "interrupted");
            out.interrupted = json_is_true(interrupted_obj);

            json_t* model_obj = json_object_get(root.get(), "model");
            if (json_is_string(model_obj)) {
                out.model = json_string_value(model_obj);
            }

            // Remember what we just parsed so the next run can skip it.
            if (mtime_s != 0) {
                SearchIndex::Meta meta;
                meta.model = out.model;
                meta.interrupted = out.interrupted;
                SearchIndex::set_meta(title, mtime_s, meta);
            }
        }
    } catch (...) {
        Logger::warn("Failed to load metadata for: %s", title.c_str());
    }

    return true;
}

bool ConversationManager::load_preview(const std::string& title,
                                       Preview& out) {
    if (!is_safe_title(title)) return false;
    const Config& config = Config::instance();
    std::filesystem::path path =
        std::filesystem::path(config.get_config_dir()) / "conversations" /
        (title + ".json");

    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) return false;

    try {
        std::ifstream ifs(path);
        if (!ifs.is_open()) return false;

        std::string content((std::istreambuf_iterator<char>(ifs)),
                            std::istreambuf_iterator<char>());

        json_error_t error;
        JsonPtr root(json_loads(content.c_str(), 0, &error));
        if (!root) return false;

        json_t* messages = json_object_get(root.get(), "messages");
        if (!json_is_array(messages)) return false;

        size_t n = json_array_size(messages);

        // Opening line: the first user turn when there is one (a system
        // prompt or a tool result may come first), otherwise whatever the
        // conversation starts with.
        auto take = [&](size_t i) {
            json_t* msg = json_array_get(messages, i);
            if (!json_is_object(msg)) return false;
            json_t* role = json_object_get(msg, "role");
            json_t* body = json_object_get(msg, "content");
            if (!json_is_string(role) || !json_is_string(body)) return false;
            out.first_role = json_string_value(role);
            out.first_text = json_string_value(body);
            return true;
        };

        for (size_t i = 0; i < n; ++i) {
            json_t* msg = json_array_get(messages, i);
            if (!json_is_object(msg)) continue;
            json_t* role = json_object_get(msg, "role");
            if (!json_is_string(role)) continue;
            if (std::strcmp(json_string_value(role), "user") == 0) {
                take(i);
                break;
            }
        }
        if (out.first_text.empty() && n > 0) take(0);

        // Closing line: the newest message of any role - an interrupted
        // stream can end on a tool call rather than an assistant reply.
        for (size_t i = n; i-- > 0;) {
            json_t* msg = json_array_get(messages, i);
            if (!json_is_object(msg)) continue;
            json_t* role = json_object_get(msg, "role");
            json_t* body = json_object_get(msg, "content");
            if (!json_is_string(role) || !json_is_string(body)) continue;

            out.last_role = json_string_value(role);
            out.last_text = json_string_value(body);
            break;
        }
    } catch (...) {
        Logger::warn("Failed to load preview for: %s", title.c_str());
        return false;
    }

    return true;
}

bool ConversationManager::delete_conversation(const std::string& title) {
    if (!is_safe_title(title)) return false;
    const Config& config = Config::instance();
    std::filesystem::path dir =
        std::filesystem::path(config.get_config_dir()) / "conversations";
    std::error_code ec;

    // The .bak is the previous revision of the same conversation; leaving it
    // behind would resurrect a deleted entry on the next save.
    bool ok = true;
    for (const char* suffix : {".json", ".json.bak"}) {
        std::filesystem::path p = dir / (title + suffix);
        if (!std::filesystem::exists(p, ec)) continue;
        std::error_code rm_ec;
        std::filesystem::remove(p, rm_ec);
        if (rm_ec) {
            Logger::warn("Failed to delete %s: %s", p.c_str(),
                         rm_ec.message().c_str());
            ok = false;
        }
    }
    return ok;
}

// Cheap full index: one directory scan, no JSON parsing. Newest first.
std::vector<ConversationManager::TitleEntry>
ConversationManager::list_all_titles() {
    ensure_config_dir();
    const Config& config = Config::instance();
    std::string conv_dir = config.get_config_dir() + "/conversations";

    std::vector<TitleEntry> entries;
    if (!std::filesystem::exists(conv_dir)) return entries;

    for (const auto& entry : std::filesystem::directory_iterator(conv_dir)) {
        if (entry.path().extension() != ".json") continue;

        TitleEntry te;
        try {
            te.title = entry.path().stem().string();
            te.timestamp = std::chrono::clock_cast<std::chrono::system_clock>(
                std::filesystem::last_write_time(entry.path()));
        } catch (...) {
            Logger::warn("Skipping invalid conversation file: %s",
                         entry.path().filename().c_str());
            continue;
        }
        entries.push_back(std::move(te));
    }

    std::sort(entries.begin(), entries.end(),
              [](const TitleEntry& a, const TitleEntry& b) {
                  return a.timestamp > b.timestamp;
              });

    return entries;
}

// Legacy function - loads ALL conversations (deprecated, kept for compatibility)
std::vector<ConversationManager::ConversationInfo> 
ConversationManager::list_conversations_info() {
    
    std::vector<ConversationInfo> all_results;
    size_t page = 0;
    const size_t page_size = 100;  // Internal page size for bulk loading
    
    while (true) {
        auto page_result = list_conversations_page(page, page_size);
        
        if (page_result.conversations.empty()) break;
        
        all_results.insert(all_results.end(),
                          page_result.conversations.begin(),
                          page_result.conversations.end());
        
        if (!page_result.has_more) break;
        page++;
    }
    
    return all_results;
}

ConversationHistory ConversationManager::load_conversation(const std::string& title,
                                                           std::string& out_model) {
    const Config& config = Config::instance();
    ConversationHistory messages;
    if (!is_safe_title(title)) {
        Logger::warn("Refusing unsafe conversation name: %s", title.c_str());
        return messages;
    }
    std::string filename = config.get_config_dir() + "/conversations/" + title + ".json";
    
    out_model.clear();
    
    Logger::debug("Attempting to load conversation from: %s", filename.c_str());
    
    if (!std::filesystem::exists(filename)) {
        Logger::warn("Conversation file does not exist: %s", filename.c_str());
        return messages;
    }
    
    std::ifstream file(filename);
    if (!file.is_open()) {
        Logger::error("Failed to open conversation file: %s (permission issue?)", 
                     filename.c_str());
        return messages;
    }
    
    std::string content((std::istreambuf_iterator<char>(file)),
                       std::istreambuf_iterator<char>());
    
    json_error_t error;
    JsonPtr root(json_loads(content.c_str(), 0, &error));
    
    if (!root) {
        Logger::error("Failed to parse JSON in %s: %s", filename.c_str(), error.text);
        return messages;
    }
    
    json_t* model_obj = json_object_get(root.get(), "model");
    if (json_is_string(model_obj)) {
        out_model = json_string_value(model_obj);
        Logger::info("Restored conversation model: %s", out_model.c_str());
    }
    
    json_t* msg_array = json_object_get(root.get(), "messages");
    if (!json_is_array(msg_array)) {
        Logger::error("Invalid conversation format: no messages array in %s", 
                     filename.c_str());
        return messages;
    }
    
    size_t idx;
    json_t* value;
    json_array_foreach(msg_array, idx, value) {
        json_t* role_obj = json_object_get(value, "role");
        json_t* content_obj = json_object_get(value, "content");
        
        if (json_is_string(role_obj) && json_is_string(content_obj)) {
            Message msg;
            msg.role = json_string_value(role_obj);
            msg.content = json_string_value(content_obj);
            messages.push_back(msg);
        }
    }

    return messages;
}

bool ConversationManager::stream_conversation(
    const std::string& title,
    const std::function<bool(const std::string&, const std::string&)>& sink,
    std::string* out_model) {
    if (!is_safe_title(title)) return false;
    const Config& config = Config::instance();
    std::filesystem::path path =
        std::filesystem::path(config.get_config_dir()) / "conversations" /
        (title + ".json");

    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        Logger::warn("Conversation file does not exist: %s", path.c_str());
        return false;
    }

    std::ifstream file(path);
    if (!file.is_open()) {
        Logger::error("Failed to open conversation file: %s", path.c_str());
        return false;
    }

    std::string content((std::istreambuf_iterator<char>(file)),
                        std::istreambuf_iterator<char>());

    json_error_t error;
    JsonPtr root(json_loads(content.c_str(), 0, &error));
    if (!root) {
        Logger::error("Failed to parse JSON in %s: %s", path.c_str(),
                      error.text);
        return false;
    }

    // The file text is no longer needed once the tree exists.
    content.clear();
    content.shrink_to_fit();

    json_t* model_obj = json_object_get(root.get(), "model");
    if (out_model && json_is_string(model_obj))
        *out_model = json_string_value(model_obj);

    json_t* msg_array = json_object_get(root.get(), "messages");
    if (!json_is_array(msg_array)) {
        Logger::error("Invalid conversation format: no messages array in %s",
                      path.c_str());
        return false;
    }

    // Always take element 0 and drop it afterwards, so each message is freed
    // as soon as the caller has seen it instead of being held until the end.
    while (json_array_size(msg_array) > 0) {
        json_t* value = json_array_get(msg_array, 0);
        std::string role;
        std::string body;

        if (json_is_object(value)) {
            json_t* role_obj = json_object_get(value, "role");
            json_t* content_obj = json_object_get(value, "content");
            if (json_is_string(role_obj) && json_is_string(content_obj)) {
                role = json_string_value(role_obj);
                body = json_string_value(content_obj);
            }
        }

        bool keep_going = true;
        if (!body.empty() || !role.empty())
            keep_going = sink(role, body);

        json_array_remove(msg_array, 0);
        if (!keep_going) break;
    }

    return true;
}

void ConversationManager::save_conversation(const std::string& title,
                                           const ConversationHistory& messages,
                                           const std::string& model,
                                           bool interrupted) {
    ensure_config_dir();
    if (!is_safe_title(title)) {
        Logger::error("Refusing to save conversation with unsafe name: %s",
                      title.c_str());
        return;
    }
    const Config& config = Config::instance();
    std::string filename = config.get_config_dir() + "/conversations/" + title + ".json";

    JsonPtr root(json_object());
    if (!root) {
        Logger::error("Failed to create JSON object for conversation save");
        return;
    }

    JsonPtr msg_array(json_array());
    if (!msg_array) {
        Logger::error("Failed to create messages array for conversation save");
        return;
    }

    for (const auto& msg : messages) {
        json_t* j_msg = json_object();
        if (!j_msg) continue;

        json_object_set_new(j_msg, "role", json_string(msg.role.c_str()));
        json_object_set_new(j_msg, "content", json_string(msg.content.c_str()));

        if (json_array_append_new(msg_array.get(), j_msg) != 0) {
            Logger::error("Failed to append message to conversation array");
            json_decref(j_msg);
        }
    }

    if (json_object_set_new(root.get(), "messages", msg_array.get()) != 0) {
        Logger::error("Failed to attach messages to conversation JSON");
        return;
    }
    msg_array.release();

    auto now = std::chrono::system_clock::now();
    auto time_t = std::chrono::system_clock::to_time_t(now);
    std::tm tm;
    localtime_r(&time_t, &tm);
    std::ostringstream oss;
    oss << std::put_time(&tm, "%Y-%m-%d %H:%M:%S");
    json_object_set_new(root.get(), "timestamp", json_string(oss.str().c_str()));

    if (!model.empty()) {
        json_object_set_new(root.get(), "model", json_string(model.c_str()));
    }

    json_object_set_new(root.get(), "interrupted", interrupted ? json_true() : json_false());

    char* json_str = json_dumps(root.get(), JSON_INDENT(2));
    if (!json_str) {
        Logger::error("Failed to serialize conversation JSON for %s", title.c_str());
        return;
    }

    JsonStrPtr json_guard(json_str);

    std::string temp_filename = filename + ".tmp";
    {
        std::ofstream file(temp_filename);
        if (!file.is_open()) {
            Logger::error("Failed to open conversation file for writing: %s", 
                         temp_filename.c_str());
            return;
        }

        file << json_guard.get();
        file.close();
        if (file.fail()) {
            Logger::error("Failed to write conversation data: %s", temp_filename.c_str());
            std::filesystem::remove(temp_filename);
            return;
        }
    }

    try {
        if (std::filesystem::exists(filename)) {
            std::filesystem::rename(filename, filename + ".bak");
        }
        std::filesystem::rename(temp_filename, filename);
        Logger::debug("Successfully saved conversation: %s (model: %s, interrupted: %s)",
                     title.c_str(), model.c_str(), interrupted ? "yes" : "no");

        // Token accounting for the lister. Best-effort and cached in the
        // search index: a server without /tokenize just leaves it unknown,
        // and the count is never recomputed on the render path.
        //
        // Skipped while shutting down - an unresponsive server must not be
        // able to hold up exit (mitm mode saves from its signal handler).
        if (g_running.load()) {
            std::string joined;
            for (const auto& msg : messages) {
                if (!joined.empty()) joined += '\n';
                joined += msg.content;
            }
            long long tokens = APIClient::count_tokens(joined);
            if (tokens >= 0) SearchIndex::set_tokens(title, tokens);
        }
    } catch (const std::exception& e) {
        Logger::error("Failed to replace conversation file %s: %s", 
                     filename.c_str(), e.what());
        try {
            if (std::filesystem::exists(filename + ".bak")) {
                std::filesystem::rename(filename + ".bak", filename);
            }
        } catch (...) {
            Logger::error("Failed to restore conversation backup: %s", title.c_str());
        }
    }
}

long long ConversationManager::ensure_token_count(const std::string& title) {
    // Already counted? Nothing to do - this is the common case.
    long long known = -1;
    if (SearchIndex::get_tokens(title, known)) return known;

    // Stream the messages into one buffer rather than building a history:
    // only the text matters here, and a huge conversation should not be
    // copied twice just to be counted.
    std::string joined;
    ConversationManager::stream_conversation(
        title,
        [&joined](const std::string& role, const std::string& content) {
            (void)role;
            if (!joined.empty()) joined += '\n';
            joined += content;
            return true;   // keep going
        });

    if (joined.empty()) return -1;

    long long tokens = APIClient::count_tokens(joined);
    if (tokens >= 0) SearchIndex::set_tokens(title, tokens);
    return tokens;
}

std::string ConversationManager::generate_title() {
    auto now = std::chrono::system_clock::now();
    auto timestamp = std::chrono::duration_cast<std::chrono::milliseconds>(
        now.time_since_epoch()).count();
    return "conv_" + std::to_string(timestamp);
}
