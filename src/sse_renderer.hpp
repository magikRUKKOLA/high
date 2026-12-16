#ifndef SSE_RENDERER_HPP
#define SSE_RENDERER_HPP

#include "sse_parser.hpp"
#include "stream_display.hpp"
#include "tool_display.hpp"

#include <functional>
#include <string>

/*
 * =============================================================================
 * SseRenderer - route parsed SSE events to a StreamDisplay
 * =============================================================================
 *
 * The one place that turns SSEParser events into on-screen output:
 *   * CONTENT / REASONING  -> the text, with reasoning wrapped in  thinking
 *                             tags (StreamDisplay does the wrapping) and
 *                             captured verbatim for saving;
 *   * TOOL_CALL            -> delegated to ToolCallDisplay.
 *
 * mitm_proxy and router_watch both used to wire this up by hand; keeping it
 * here means they render identically and there is one place to change.
 *
 * The caller supplies `feed`, which receives text plus an "is reasoning" flag
 * so it can apply its own locking (mitm holds a print mutex).
 */
class SseRenderer {
public:
    using Feed = std::function<void(const std::string&, bool)>;

    explicit SseRenderer(Feed feed);

    // Route one event. Returns true when it produced visible output - mitm
    // uses that to decide whether a non-SSE body still needs replaying.
    bool feed_event(const SSEParser::Event& ev);

    // The call ended: flush any open tool block.
    void finish();

    // Raw assistant text seen so far, with  thinking tags around reasoning -
    // the shape conversations are saved in.
    const std::string& captured() const { return captured_; }

private:
    ToolCallDisplay tools_;
    Feed feed_;
    bool in_reasoning_ = false;
    // Index of the tool call currently being rendered, so a delta for a
    // different one starts a new block (see feed_event).
    int last_tool_index_ = -1;
    std::string captured_;
};

#endif