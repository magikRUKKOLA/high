#ifndef CONVERSATION_MANAGER_HPP
#define CONVERSATION_MANAGER_HPP

#include "message.hpp"
#include <vector>
#include <string>
#include <chrono>
#include <functional>

class ConversationManager {
public:
    struct ConversationInfo {
        std::string title;
        bool interrupted = false;
        std::chrono::system_clock::time_point timestamp;
        std::string model;
    };
    
    // Pagination result structure
    struct ConversationPage {
        std::vector<ConversationInfo> conversations;
        size_t total_count = 0;
        size_t page = 0;
        size_t page_size = 0;
        bool has_more = false;
    };

    /*
     * Lightweight index entry: title + timestamp only.
     *
     * Obtained from a directory scan (no JSON parsing), so it is cheap even
     * with thousands of conversations. Used by the interactive lister to
     * support global search across every conversation without paying the
     * cost of loading metadata for entries that are never displayed.
     */
    struct TitleEntry {
        std::string title;
        std::chrono::system_clock::time_point timestamp;
    };

    static void ensure_config_dir();

    // NEW: Fast count without loading metadata
    static size_t count_conversations();

    /*
     * List every conversation as a lightweight TitleEntry, newest first.
     *
     * Cost is one directory scan; no file contents are read. This is the
     * entry point for search - filtering happens in memory over titles,
     * and per-entry metadata (model / interrupted) is loaded lazily via
     * load_conversation_info() only for rows that actually get rendered.
     */
    static std::vector<TitleEntry> list_all_titles();

    /*
     * Load the display metadata (timestamp, model, interrupted flag) of a
     * single conversation. Returns false if the file is missing/unreadable,
     * in which case `out` keeps its defaults and only .title is set.
     */
    static bool load_conversation_info(const std::string& title,
                                       ConversationInfo& out);

    /*
     * Cheap preview of a conversation: the opening message and the newest
     * one, for the two summary lines shown in the lister.
     *
     * Both roles are reported as they appear in the file - nothing guarantees
     * that a conversation ends with an assistant turn (an interrupted stream
     * can end on a tool call or a user message), so the caller must not
     * assume one. Only these strings are copied; the rest of the JSON is
     * parsed but never retained, which keeps this usable on conversations
     * with thousands of messages.
     */
    struct Preview {
        std::string first_role;
        std::string first_text;
        std::string last_role;
        std::string last_text;
    };

    static bool load_preview(const std::string& title, Preview& out);

    /*
     * Delete a saved conversation and its .bak sibling. Returns false when
     * the file could not be removed (missing files count as success).
     */
    static bool delete_conversation(const std::string& title);
    
    // NEW: Paginated listing - only loads metadata for visible items
    static ConversationPage list_conversations_page(size_t page, size_t page_size);
    
    // Legacy: Load all (for backward compatibility, but deprecated)
    static std::vector<ConversationInfo> list_conversations_info();
    
    static ConversationHistory load_conversation(const std::string& title,
                                                 std::string& out_model);

    /*
     * Walk a conversation message by message instead of materialising it.
     *
     * `high -s` only prints; building the whole history first costs a second
     * copy of every message. Here each element is released as soon as sink()
     * has seen it, so peak memory stays near one message rather than two
     * copies of the file. Returning false from sink() stops early (Ctrl+C).
     *
     * `out_model` receives the stored model name before the first call.
     */
    static bool stream_conversation(
        const std::string& title,
        const std::function<bool(const std::string& role,
                                 const std::string& content)>& sink,
        std::string* out_model = nullptr);
    
    static void save_conversation(const std::string& title,
                                 const ConversationHistory& messages,
                                 const std::string& model,
                                 bool interrupted = false);

    /*
     * Token count of a saved conversation.
     *
     * The count is cached in the search index; when it is missing (a
     * conversation written before counting existed, or by another tool) it
     * is computed here - POST /tokenize via APIClient::count_tokens() - and
     * stored. Returns -1 when the server cannot count tokens at all.
     *
     * This talks to the network, so callers on a UI path should run it off
     * the main thread (the lister does).
     */
    static long long ensure_token_count(const std::string& title);
    
    static std::string generate_title();
};

#endif
