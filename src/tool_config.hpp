#ifndef TOOL_CONFIG_HPP
#define TOOL_CONFIG_HPP

#include <string>
#include <vector>

/*
 * =============================================================================
 * Tool call rendering rules
 * =============================================================================
 *
 * MITM mode prints the arguments of a tool call as they stream past. Which
 * argument identifies the call, which two form a diff and which one should be
 * echoed immediately used to be hardcoded per key name ("file_path",
 * "old_string"/"new_string", "command"). They are data now: every rule lives
 * in <config_dir>/tools.json, so a new tool - or another agent's spelling of
 * an old one - needs no code change.
 *
 * The file is optional; without it the built-in defaults below apply. Shape:
 *
 *   {
 *     "default": {                       // used for tools with no entry
 *       "header": ["file_path", "pattern", "path"],
 *       "diff":   {"removed": "old_string", "added": "new_string"},
 *       "stream": ["command"]
 *     },
 *     "tools": {
 *       "Bash": { "stream": ["command"] },
 *       "Edit": { "header": ["file_path"],
 *                 "diff": {"removed": "old_string",
 *                          "added":   "new_string"} }
 *     }
 *   }
 *
 * Every key is optional and an entry only overrides what it names, so
 * `{"tools": {"Bash": {"stream": []}}}` keeps the default header/diff rules
 * for Bash while no longer streaming its command.
 */
struct ToolSpec {
    // First of these keys present in a call goes on the "[Tool] ..." line.
    std::vector<std::string> header;
    // Two-sided arguments rendered as -/+ lines (empty = no diff).
    std::string diff_removed;
    std::string diff_added;
    // Arguments printed the moment they arrive instead of being buffered
    // until the call ends (a shell command, typically).
    std::vector<std::string> stream;

    bool streams(const std::string& key) const {
        for (const auto& k : stream)
            if (k == key) return true;
        return false;
    }
};

class ToolConfig {
public:
    // Loaded once from <config_dir>/tools.json; defaults when absent.
    static const ToolConfig& instance();

    // Rules for one tool: its own entry, else the "default" spec.
    const ToolSpec& spec_for(const std::string& tool) const;

private:
    ToolConfig();

    ToolSpec default_spec_;
    std::vector<std::pair<std::string, ToolSpec>> tools_;   // small; linear scan
};

#endif