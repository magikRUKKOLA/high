#include "sse_parser.hpp"
#include "logger.hpp"
#include "json_utils.hpp"
#include <cstring>
#include <memory>

void SSEParser::set_callback(EventCallback cb) {
    std::lock_guard lock(cb_mutex);
    event_cb = std::move(cb);
}

void SSEParser::clear() {
    std::lock_guard lock(cb_mutex);
    emitted_ = false;
    buffer.clear();
    tool_state.arguments.clear();
    tool_state.names.clear();
    tool_state.ids.clear();
    in_reasoning_ = false;
}

void SSEParser::feed(const char* ptr, size_t size) {
    if (!ptr || size == 0) return;

    Logger::debug("[SSE] feed: received %zu bytes, buffer was %zu bytes", 
                  size, buffer.size());
    if (size > 0) {
        // Log the tail of this chunk. The old code took a pointer offset but
        // then printed strlen() of it, which read past the end.
        size_t debug_size = std::min(size, static_cast<size_t>(100));
        std::string debug_preview =
            std::string(ptr + (size - debug_size), debug_size);
        Logger::debug("[SSE] Last %zu bytes: '%s'",
                     debug_size, debug_preview.c_str());
    }
    
    buffer.append(ptr, size);
    
    size_t pos;
    while ((pos = buffer.find('\n')) != std::string::npos) {
        std::string line = buffer.substr(0, pos);
        buffer.erase(0, pos + 1);

        // Strip a trailing '\r' so CRLF streams still detect "[DONE]".
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }

        if (line.empty()) continue;
        
        if (line.compare(0, 5, "data:") == 0) {
            line = line.substr(5);
            size_t start = line.find_first_not_of(" \t");
            if (start != std::string::npos) line = line.substr(start);
            
            Logger::debug("[SSE] Processing line: '%s'", line.c_str());
            
            if (line == "[DONE]") {
                Event done_ev;
                done_ev.type = EventType::DONE;
                std::lock_guard lock(cb_mutex);
                if (event_cb) event_cb(done_ev);
                tool_state.arguments.clear();
                tool_state.names.clear();
                tool_state.ids.clear();
                continue;
            }
            
            auto ev = parse_event(line);
            if (ev.type != EventType::UNKNOWN) {
                emitted_ = true;
                std::lock_guard lock(cb_mutex);
                if (event_cb) event_cb(ev);
            }
        }
    }
    
    Logger::debug("[SSE] After feed: buffer has %zu bytes remaining", buffer.size());
}

void SSEParser::flush() {
    Logger::debug("[SSE] flush: buffer has %zu bytes", buffer.size());

    if (buffer.empty()) {
        Logger::debug("[SSE] flush: buffer empty, nothing to do");
        return;
    }

    // Append an artificial newline so the loop below processes every remaining
    // line - including a final one that arrived without its trailing '\n'.
    buffer += '\n';

    size_t pos;
    while ((pos = buffer.find('\n')) != std::string::npos) {
        std::string line = buffer.substr(0, pos);
        buffer.erase(0, pos + 1);

        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }

        if (line.empty()) continue;

        if (line.compare(0, 5, "data:") != 0) continue;

        line = line.substr(5);
        size_t start = line.find_first_not_of(" \t");
        if (start != std::string::npos) line = line.substr(start);

        Logger::debug("[SSE] flush: processing line: '%s'", line.c_str());

        if (line == "[DONE]") {
            Event done_ev;
            done_ev.type = EventType::DONE;
            std::lock_guard lock(cb_mutex);
            if (event_cb) event_cb(done_ev);
            tool_state.arguments.clear();
            tool_state.names.clear();
            tool_state.ids.clear();
            continue;
        }

        auto ev = parse_event(line);
        if (ev.type != EventType::UNKNOWN) {
            Logger::debug("[SSE] flush: emitting final event, type=%d, data='%s'",
                         static_cast<int>(ev.type), ev.data.c_str());
            emitted_ = true;
            std::lock_guard lock(cb_mutex);
            if (event_cb) event_cb(ev);
        }
    }
}

SSEParser::Event SSEParser::parse_event(const std::string& line) {
    Event ev;
    // A model emits a multi-byte character across two frames, so a frame can
    // end in the middle of one - and jansson rejects the whole document for
    // that one byte, which dropped the chunk from the display entirely (the
    // client still got the bytes). Replace what cannot be decoded so the
    // rest of the frame is rendered.
    std::string parseable = line;
    sanitize_utf8_inplace(parseable);
    sanitize_json_nul_escapes(parseable);
    json_error_t error;
    json_t* root = json_loads(parseable.c_str(), 0, &error);
    if (!root) {
        Logger::debug("[SSE] parse_event: JSON parse failed: %s", error.text);
        return ev;
    }
    
    JsonPtr root_guard(root);

    // An error frame from the router: it could not finish the answer (the
    // backend died mid-stream, say). Without this the stream simply stopped
    // and a truncated answer looked like a complete one.
    json_t* err_obj = json_object_get(root, "error");
    if (json_is_object(err_obj)) {
        const char* msg = json_string_value(json_object_get(err_obj, "message"));
        const char* kind = json_string_value(json_object_get(err_obj, "type"));
        ev.type = EventType::ERROR;
        ev.data = msg && *msg ? msg : (kind && *kind ? kind : "stream failed");
        return ev;
    }

    // ---------------------------------------------------------------------
    // Anthropic / Claude Code style streams
    //
    // These carry no "choices" array. Every delta type must be handled or
    // whole turns show nothing - a tool-calling turn is almost entirely
    // input_json_delta, which was invisible before.
    //   content_block_start                      -> the tool's name
    //   content_block_delta + text_delta        -> assistant text
    //   content_block_delta + thinking_delta    -> reasoning
    //   content_block_delta + input_json_delta  -> tool arguments
    //
    // The name only ever arrives in content_block_start; without it a
    // tool-calling turn is anonymous and the caller cannot say which tool
    // ran.
    // ---------------------------------------------------------------------
    json_t* block = json_object_get(root, "content_block");
    if (json_is_object(block)) {
        const char* name = json_string_value(json_object_get(block, "name"));
        if (name && *name) {
            ev.type = EventType::TOOL_CALL;
            ev.tool_name = name;
            return ev;
        }
    }

    json_t* top_delta = json_object_get(root, "delta");
    if (json_is_object(top_delta)) {
        const char* kind =
            json_string_value(json_object_get(top_delta, "type"));

        json_t* t = json_object_get(top_delta, "text");
        if (json_is_string(t) && *json_string_value(t)) {
            ev.type = EventType::CONTENT;
            ev.data = json_string_value(t);
            return ev;
        }

        json_t* pj = json_object_get(top_delta, "partial_json");
        if (json_is_string(pj) && *json_string_value(pj)) {
            ev.type = EventType::CONTENT;   // tool arguments
            ev.is_tool_args = true;
            ev.data = json_string_value(pj);
            return ev;
        }

        json_t* th = json_object_get(top_delta, "thinking");
        if (json_is_string(th) && *json_string_value(th)) {
            ev.type = EventType::REASONING;
            ev.data = json_string_value(th);
            return ev;
        }
        (void)kind;
    }


    json_t* choices = json_object_get(root, "choices");
    if (!json_is_array(choices) || json_array_size(choices) == 0) {
        Logger::debug("[SSE] parse_event: no choices in JSON");
        return ev;
    }
    json_t* choice = json_array_get(choices, 0);
    if (!choice) return ev;
    json_t* delta = json_object_get(choice, "delta");
    if (!delta) return ev;

    json_t* content_obj = json_object_get(delta, "content");
    if (json_is_string(content_obj)) {
        ev.type = EventType::CONTENT;
        ev.data = json_string_value(content_obj);
        Logger::debug("[SSE] parse_event: CONTENT, data='%s'", ev.data.c_str());
        return ev;
    }
    
    content_obj = json_object_get(delta, "reasoning_content");
    if (json_is_string(content_obj)) {
        ev.type = EventType::REASONING;
        ev.data = json_string_value(content_obj);
        Logger::debug("[SSE] parse_event: REASONING, data='%s'", ev.data.c_str());
        return ev;
    }

    // Anthropic-style streams (content_block_delta with delta.text) - a
    // client like Claude Code may speak either dialect.
    content_obj = json_object_get(delta, "text");
    if (json_is_string(content_obj)) {
        ev.type = EventType::CONTENT;
        ev.data = json_string_value(content_obj);
        return ev;
    }

    json_t* tool_calls = json_object_get(delta, "tool_calls");
    if (json_is_array(tool_calls) && json_array_size(tool_calls) > 0) {
        ev.type = EventType::TOOL_CALL;
        json_t* tool_call = json_array_get(tool_calls, 0);
        if (!tool_call) return ev;
        
        json_t* index_obj = json_object_get(tool_call, "index");
        long idx = json_is_integer(index_obj)
                       ? static_cast<long>(json_integer_value(index_obj))
                       : -1;
        // Some servers omit `index` on the continuation chunks of a
        // single-call stream (the router's own tool handling documents this).
        // Without an index the call was dropped outright: name and arguments
        // are only recorded for a known slot, so nothing rendered at all.
        // Continue the call already in flight, or start one when this is the
        // first chunk of the stream.
        //
        // The index sizes the per-call vectors below, so an absurd value
        // (a corrupted frame, or a server that numbers calls oddly) would
        // resize them to billions of slots and abort the process. Treat
        // anything out of range like a missing index.
        static constexpr long MAX_TOOL_INDEX = 1024;
        if (idx < 0 || idx > MAX_TOOL_INDEX) {
            idx = tool_state.names.empty()
                      ? 0
                      : static_cast<long>(tool_state.names.size()) - 1;
        }
        ev.tool_index = static_cast<int>(idx);
        if (static_cast<size_t>(ev.tool_index) >= tool_state.arguments.size()) {
            size_t old_size = tool_state.arguments.size();
            tool_state.arguments.resize(ev.tool_index + 1);
            tool_state.names.resize(ev.tool_index + 1);
            tool_state.ids.resize(ev.tool_index + 1);
            for (size_t i = old_size; i < tool_state.arguments.size(); ++i) {
                tool_state.arguments[i].clear();
                tool_state.names[i].clear();
                tool_state.ids[i].clear();
            }
        }

        if (ev.tool_index >= 0 && ev.tool_index < static_cast<int>(tool_state.arguments.size())) {
            json_t* id_obj = json_object_get(tool_call, "id");
            if (json_is_string(id_obj)) {
                ev.tool_id = json_string_value(id_obj);
                tool_state.ids[ev.tool_index] = ev.tool_id;
            } else {
                ev.tool_id = tool_state.ids[ev.tool_index];
            }

            json_t* function = json_object_get(tool_call, "function");
            if (function) {
                json_t* name_obj = json_object_get(function, "name");
                if (json_is_string(name_obj)) {
                    ev.tool_name = json_string_value(name_obj);
                    tool_state.names[ev.tool_index] = ev.tool_name;
                } else {
                    ev.tool_name = tool_state.names[ev.tool_index];
                }

                json_t* args_obj = json_object_get(function, "arguments");
                if (json_is_string(args_obj)) {
                    const char* args_str = json_string_value(args_obj);
                    tool_state.arguments[ev.tool_index] += args_str;
                    ev.is_tool_args = true;
                    ev.data = args_str;
                    Logger::debug("[SSE] parse_event: TOOL_CALL, data='%s'", ev.data.c_str());
                    return ev;
                }
            }
        }
        return ev;
    }
    return ev;
}
