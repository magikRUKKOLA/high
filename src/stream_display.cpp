#include "stream_display.hpp"
#include "common.hpp"
#include "config.hpp"

#include <iostream>

void StreamDisplay::begin() {
    // FormatContext is not assignable; a fresh one is only needed once.
    if (!started_) started_ = true;
    in_reasoning_ = false;
}

// Close an open code block before switching context. Without this the
// formatter keeps treating following text as part of the previous block, so
// a tool call's arguments run into the fence ("```done").
void StreamDisplay::close_open_block() {
    if (ctx_.cb_state.type == CodeBlockParser::State::IN_BLOCK) {
        std::cout << "\n```\n" << std::flush;
        // Reset the whole state, not just type/fence_indent: pending_indent
        // and the nesting stack must not leak into what follows.
        ctx_.cb_state = CodeBlockParser::State{};
    }
}

void StreamDisplay::feed(const std::string& raw_text, bool is_reasoning) {
    if (raw_text.empty()) return;

    // Everything rendered here comes from outside - the model's answer, a
    // tool result echoed back into it. An escape sequence in that text would
    // drive the terminal instead of being shown: ESC[2J clears everything
    // printed so far. Strip them before anything else looks at the bytes.
    const std::string safe = sanitize_for_terminal(raw_text);
    if (safe.empty()) return;
    const std::string& text = safe;

    // Same think-tag bookkeeping as chat_controller.cpp: the tags are fed
    // through process_format_buffer too, so a fence that follows one starts on
    // its own line rather than being glued to the tag.
    static const char THINK_OPEN_DISP[]  = "\n<th" "ink>\n";
    static const char THINK_CLOSE_DISP[] = "\n</th" "ink>\n";

    if (is_reasoning && !in_reasoning_) {
        process_format_buffer(THINK_OPEN_DISP, ctx_,
                              Config::instance().get_highlight_theme(), false);
        in_reasoning_ = true;
    } else if (!is_reasoning && in_reasoning_) {
        process_format_buffer(THINK_CLOSE_DISP, ctx_,
                              Config::instance().get_highlight_theme(), true);
        // Leaving reasoning ends the block: drop any half-parsed state so it
        // cannot leak into the answer that follows.
        ctx_.md_highlighter.reset();
        ctx_.cb_state = CodeBlockParser::State{};
        ctx_.cb_state.at_line_start = true;
        ctx_.parse_buffer.clear();
        in_reasoning_ = false;
    }

    // Always go through process_format_buffer. The earlier shortcut
    // (printing raw when format_markdown_enabled() is false) skipped it
    // entirely, which killed highlighting in simple mode - the highlighter
    // lives inside process_format_buffer and decides for itself.
    bool was_in_block =
        (ctx_.cb_state.type == CodeBlockParser::State::IN_BLOCK);

    process_format_buffer(text, ctx_, Config::instance().get_highlight_theme(),
                          false);

    // A code block just closed: the formatter emits "```" without a trailing
    // newline, so following text would be glued onto the fence line
    // ("```done"). Start it on its own line.
    if (was_in_block &&
        ctx_.cb_state.type != CodeBlockParser::State::IN_BLOCK) {
        std::cout << "\n" << std::flush;
    }
}

void StreamDisplay::tool_call(const std::string& name) {
    close_open_block();
    if (name.empty()) return;
    std::cerr << "[Tool: " << name << "]" << std::flush;
}

void StreamDisplay::finish() {
    if (in_reasoning_) {
        static const char THINK_CLOSE_DISP[] = "\n</th" "ink>\n";
        process_format_buffer(THINK_CLOSE_DISP, ctx_,
                              Config::instance().get_highlight_theme(), true);
        in_reasoning_ = false;
    }

    process_format_buffer("", ctx_, Config::instance().get_highlight_theme(),
                          true);

    // Safety net: a stream that never sent a newline leaves its text inside
    // the formatter. Emit it rather than losing the content.
    if (!ctx_.parse_buffer.empty()) {
        std::cout << expand_tabs(ctx_.parse_buffer) << std::flush;
        ctx_.parse_buffer.clear();
    }
    if (ctx_.md_highlighter.is_active()) {
        std::string rest = ctx_.md_highlighter.end();
        if (!rest.empty()) std::cout << rest << std::flush;
    }

}
