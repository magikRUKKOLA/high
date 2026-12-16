#ifndef STREAM_DISPLAY_HPP
#define STREAM_DISPLAY_HPP

#include "output_formatter.hpp"
#include <string>

/*
 * =============================================================================
 * StreamDisplay - the single place that turns streamed text into output
 * =============================================================================
 *
 * Everything that displays model output goes through here, so a conversation
 * shown from history looks exactly like one watched live in MITM mode:
 *
 *   chat_controller.cpp  (normal streaming)
 *   main.cpp             (high -s / --show-last)
 *   mitm_proxy.cpp       (transparent proxy)
 *
 * It owns the FormatContext, wraps reasoning in think tags and calls
 * process_format_buffer with is_final=false while streaming and true at the
 * end - identical to what chat_controller has always done.
 * =============================================================================
 */

class StreamDisplay {
public:
    // Reset for a new response/conversation.
    void begin();

    // Feed one chunk of assistant text. `is_reasoning` marks thinking tokens,
    // which are wrapped in  thinking tags exactly like a normal run.
    void feed(const std::string& text, bool is_reasoning = false);

    // A tool call was requested; shown the same way chat_controller does.
    void tool_call(const std::string& name);

    // Flush any pending state (call once when the stream ends).
    void finish();

private:
    // Close an unclosed code block (used when the stream switches context).
    void close_open_block();

    // FormatContext holds a mutex-bearing highlighter, so it is neither
    // copyable nor assignable - construct it once and reset via begin().
    FormatContext ctx_{};
    bool started_ = false;
    bool in_reasoning_ = false;
};

#endif