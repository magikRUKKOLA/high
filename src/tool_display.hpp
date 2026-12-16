#ifndef TOOL_DISPLAY_HPP
#define TOOL_DISPLAY_HPP

#include <functional>
#include <string>
#include <utility>
#include <vector>

/*
 * =============================================================================
 * ToolCallDisplay - render a streamed tool call
 * =============================================================================
 *
 * One implementation shared by mitm_proxy (ResponseRenderer) and router_watch
 * (WatchStream). Both used to carry their own copy; only mitm's streamed the
 * arguments, so --watch showed a tool call only once it had finished.
 *
 * Behaviour:
 *   * an argument whose key is in ToolSpec::stream (a shell command) is
 *     emitted as its characters arrive, so the user watches it being typed;
 *   * everything else is buffered until finish(), then shown as a header line
 *     plus either a diff or "key = value" lines.
 *
 * The caller supplies `emit`, which receives text to display and owns any
 * locking/formatting (mitm locks its print mutex; watch already holds one).
 */
class ToolCallDisplay {
public:
    using Emit = std::function<void(const std::string&)>;

    explicit ToolCallDisplay(Emit emit) : emit_(std::move(emit)) {}

    // Start a new call. The name comes from the tool-call event.
    void set_tool(const std::string& name);

    // True while a call is being rendered (set by set_tool, cleared by
    // finish). A caller uses this to close one call before starting the next
    // - parallel calls arrive as separate events and would otherwise be fed
    // into a single block.
    bool in_call() const { return !cur_tool_.empty(); }

    // Feed one fragment of the call's JSON arguments (may be partial).
    void feed_args(const std::string& fragment);

    // The call ended: close any open streamed block and flush what was
    // buffered. Safe to call when nothing is in flight.
    void finish();

private:
    Emit emit_;
    std::string cur_tool_;
    bool command_block_open_ = false;
    // Whether the streamed block's last line is still open (no newline yet).
    // The highlighter renders a line only once it is complete, so a command
    // that ends without one stayed unhighlighted until the block closed.
    bool block_line_open_ = false;
    bool call_printed_ = false;

    // Buffered (non-streamed) arguments, in arrival order.
    std::vector<std::pair<std::string, std::string>> args_;

    // Incremental scanner state over the raw argument JSON.
    std::string tool_args_;
    size_t scan_pos_ = 0;   // how far into tool_args_ we have scanned
    bool in_value_ = false; // inside the value of cur_key_
    bool cur_key_streams_ = false;  // ...and whether it is streamed live
    std::string cur_key_;   // which key that is
    size_t val_pos_ = 0;    // how much of that value has been decoded

    void emit_arg(const std::string& key, const std::string& text);
    static size_t decode_escape(const std::string& s, size_t i,
                                std::string& out);
    static void append_utf8(std::string& out, unsigned cp);
    static std::vector<std::string> split_lines(const std::string& text);
};

#endif