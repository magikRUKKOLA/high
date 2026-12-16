#ifndef CODEBLOCK_PARSER_HPP
#define CODEBLOCK_PARSER_HPP

#include <string>
#include <unordered_set>
#include <unordered_map>
#include <vector>

class CodeBlockParser {
public:
    struct State { 
        enum Type { NONE, IN_BLOCK } type = NONE;
        size_t fence_indent = 0;
        bool at_line_start = true;
        size_t pending_indent = 0;
        size_t depth = 0;                     // NEW: nesting depth
        std::vector<size_t> indent_stack;     // NEW: indent per level
    };
    
    struct ParseResult {
        enum Type { TEXT_CHUNK, OPEN_FENCE_COMPLETE, CLOSE_FENCE, NEED_MORE_DATA };
        Type type = NEED_MORE_DATA;
        std::string content;
        std::string language;
        size_t advance_by = 0;
        size_t fence_indent = 0;
    };

    static std::unordered_set<std::string> supported_languages;
    static std::unordered_map<std::string, std::string> extension_to_lang;
    
    static void load_supported_languages();
    static void load_filetype_mappings();
    static bool is_language_supported(const std::string& lang);

    // Language for a file path, from its extension ("src/main.cpp" -> "cpp").
    // Empty when the extension maps to nothing highlight knows.
    static std::string language_for_path(const std::string& path);
    static ParseResult parse_next(const std::string& data, size_t pos, State& current_state, bool is_final = false);
    
private:
    static std::string resolve_language_from_extension(const std::string& ext);
    static bool is_valid_fence_language_char(char c);
    static std::string extract_language_from_fence(const std::string& line_after_fence);
    static bool is_partial_fence(const std::string& str);
};

#endif
