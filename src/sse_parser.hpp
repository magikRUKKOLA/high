#ifndef SSE_PARSER_HPP
#define SSE_PARSER_HPP

#include <functional>
#include <mutex>
#include <string>
#include <vector>

class SSEParser {
public:
    // ERROR carries a message the router sent instead of an answer - it
    // reports a stream it could not finish (the backend died mid-answer).
    enum class EventType { CONTENT, REASONING, TOOL_CALL, DONE, ERROR, UNKNOWN };
    
    struct Event {
        EventType type = EventType::UNKNOWN;
        std::string data;
        std::string tool_id;
        std::string tool_name;
        int tool_index = -1;
        // Tool arguments arrive as escaped JSON fragments, not prose. They
        // are still CONTENT (so nothing downstream loses them), but a
        // display can tell them apart and show the command they carry.
        bool is_tool_args = false;
    };

    using EventCallback = std::function<void(const Event&)>;

    void set_callback(EventCallback cb);
    void feed(const char* ptr, size_t size);
    void flush();  // Flush remaining buffer
    void clear();  // ← NEW: Clear buffer and tool state for retries

    // True once an event has been delivered to the callback.
    bool emitted() const { return emitted_; }
    
    // Get/set reasoning state for tag insertion
    bool is_in_reasoning() const { return in_reasoning_; }
    void set_in_reasoning(bool val) { in_reasoning_ = val; }

private:
    std::string buffer;
    EventCallback event_cb;
    mutable std::mutex cb_mutex;
    
    struct {
        std::vector<std::string> arguments;
        std::vector<std::string> names;
        std::vector<std::string> ids;
    } tool_state;
    
    bool in_reasoning_ = false;
    // Set once any event has been delivered. A retry after this
    // would duplicate output that was already shown.
    bool emitted_ = false;

    Event parse_event(const std::string& line);
};

#endif