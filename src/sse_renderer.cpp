#include "sse_renderer.hpp"

SseRenderer::SseRenderer(Feed feed)
    : tools_([this](const std::string& s) { feed_(s, false); }),
      feed_(std::move(feed)) {}

bool SseRenderer::feed_event(const SSEParser::Event& ev) {
    switch (ev.type) {
       case SSEParser::EventType::TOOL_CALL: {
            // A new call starts when its index changes, or - for a dialect
            // that carries no index (Anthropic's content_block_start) - when
            // a name arrives while one is already open. Close the previous
            // call first: parallel calls (Claude Code issues several at once)
            // were otherwise fed into one display and their arguments ran
            // together, so two Bash commands rendered as
            // "echo FIRSTecho SECOND" in a single block.
            const bool named = !ev.tool_name.empty();
            if (tools_.in_call() &&
                ((ev.tool_index >= 0 && ev.tool_index != last_tool_index_) ||
                 (ev.tool_index < 0 && named))) {
                tools_.finish();
            }
            if (named) {
                tools_.set_tool(ev.tool_name);
                last_tool_index_ = ev.tool_index;
            }
            if (ev.is_tool_args && !ev.data.empty()) {
                tools_.feed_args(ev.data);
                return true;
            }
            return false;
        }

        case SSEParser::EventType::ERROR: {
            // The router could not finish the answer - it says so in an
            // error frame. Rendering nothing left a truncated reply looking
            // like one the model had finished.
            feed_("\n[router] " + ev.data + "\n", false);
            return true;
        }

        case SSEParser::EventType::CONTENT:
        case SSEParser::EventType::REASONING: {
            // Tool arguments are JSON fragments, not prose.
            if (ev.is_tool_args) {
                tools_.feed_args(ev.data);
                return true;
            }

            bool reasoning = ev.type == SSEParser::EventType::REASONING;

            // Prose after a tool call closes the open block first, or the
            // text would land inside it.
            tools_.finish();

            if (reasoning && !in_reasoning_) {
                captured_ += "<th" "ink>";
                in_reasoning_ = true;
            } else if (!reasoning && in_reasoning_) {
                captured_ += "</th" "ink>";
                in_reasoning_ = false;
            }
            captured_ += ev.data;

            feed_(ev.data, reasoning);
            return true;
        }

        default:
            return false;
    }
}

void SseRenderer::finish() {
    tools_.finish();
    // A stream can end while the model is still reasoning (max_tokens, a
    // dropped connection). chat_controller closes the tag before saving; do
    // the same here or the stored answer keeps an unterminated  thinking that
    // is replayed to the model on the next turn.
    if (in_reasoning_) {
        captured_ += "</th" "ink>";
        in_reasoning_ = false;
    }
}