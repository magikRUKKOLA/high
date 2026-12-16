#include "chat_controller.hpp"
#include "api_client.hpp"
#include "config.hpp"
#include "conversation_manager.hpp"
#include "loader.hpp"
#include "logger.hpp"
#include "sse_parser.hpp"
#include "ui_manager.hpp"
#include "output_formatter.hpp"
#include "syntax_highlighter.hpp"
#include "common.hpp"
#include <iostream>
#include <chrono>
#include <thread>
#include <strings.h>
#include <cstring>
#include <unistd.h>
#include <regex>

std::atomic<bool> g_running{true};
std::atomic<bool> g_interrupted{false};
std::atomic<bool> g_terminate{false};

TerminalColorGuard::~TerminalColorGuard() {
    reset_terminal();
}

CursorGuard::CursorGuard() {
    hide_cursor();
}

CursorGuard::~CursorGuard() {
    show_cursor();
}

std::string ChatController::match_model(const std::vector<std::string>& models, const std::string& query) {
    if (models.empty()) return query;
    
    // 1. Exact match (case-sensitive)
    for (const auto& m : models) {
        if (m == query) {
            Logger::debug("[Model] Exact match found: '%s'", m.c_str());
            return m;
        }
    }
    
    // 2. Lowercase match (case-insensitive exact)
    std::string lower_q = query;
    for (char& c : lower_q) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    
    for (const auto& m : models) {
        std::string lower_m = m;
        for (char& c : lower_m) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (lower_m == lower_q) {
            Logger::debug("[Model] Case-insensitive match found: '%s'", m.c_str());
            return m;
        }
    }
    
    // 3. Lowercase prefix match (case-insensitive prefix)
    for (const auto& m : models) {
        std::string lower_m = m;
        for (char& c : lower_m) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (lower_m.find(lower_q) == 0) {
            Logger::debug("[Model] Prefix match found: '%s'", m.c_str());
            return m;
        }
    }
    
    // 4. Regexp match (case-insensitive)
    try {
        std::regex pattern(query, std::regex::icase | std::regex::extended);
        for (const auto& m : models) {
            if (std::regex_search(m, pattern)) {
                Logger::debug("[Model] Regexp match found: '%s' (pattern: '%s')", m.c_str(), query.c_str());
                return m;
            }
        }
    } catch (const std::regex_error& e) {
        Logger::debug("[Model] Regexp compilation failed for '%s': %s", query.c_str(), e.what());
    }
    
    // 5. Fallback to first model
    Logger::warn("Model '%s' not found, using default: %s", query.c_str(), models[0].c_str());
    return models[0];
}

void ChatController::process_single_message(const std::string& model,
                                           const std::string& input,
                                           const ConversationHistory& history,
                                           const std::string& save_title,
                                           size_t stream_delay_ms,
                                           size_t stream_chunk_size) {
    if (input.empty() && history.empty()) { Logger::error("No input provided"); return; }

    ConversationHistory full_history = history;
    full_history.push_back({"user", input});
    std::string assistant_response;
    bool got_response = false;
    bool format_output = Config::instance().format_markdown_enabled();
    FormatContext format_ctx;
    TerminalColorGuard color_guard;
    CursorGuard cursor_guard;
    SSEParser parser;
    std::atomic<bool> done{false};

    // ── Display tags: newlines are fine for the TUI ──
    const char THINK_OPEN_DISP_ARR[]  = {'\n', '<', 't', 'h', 'i', 'n', 'k', '>', '\n', '\0'};
    const char THINK_CLOSE_DISP_ARR[] = {'\n', '<', '/', 't', 'h', 'i', 'n', 'k', '>', '\n', '\0'};
    const std::string THINK_OPEN_DISP(THINK_OPEN_DISP_ARR);
    const std::string THINK_CLOSE_DISP(THINK_CLOSE_DISP_ARR);

    // ── Storage tags: exact bytes, no injected whitespace ──
    const char THINK_OPEN_ARR[]  = {'<', 't', 'h', 'i', 'n', 'k', '>', '\0'};
    const char THINK_CLOSE_ARR[] = {'<', '/', 't', 'h', 'i', 'n', 'k', '>', '\0'};
    const std::string THINK_OPEN(THINK_OPEN_ARR);
    const std::string THINK_CLOSE(THINK_CLOSE_ARR);
    
    bool in_reasoning = false;
    
    Loader& loader = Loader::get_instance();

    parser.set_callback([&](const SSEParser::Event& ev) {
        loader.stop();
        if (ev.type == SSEParser::EventType::DONE) {
            done.store(true);
            return;
        }
        if (ev.type == SSEParser::EventType::CONTENT || ev.type == SSEParser::EventType::REASONING) {
            if (!ev.data.empty()) got_response = true;

            if (ev.type == SSEParser::EventType::REASONING) {
                if (!in_reasoning) {
                    if (format_output)
                        process_format_buffer(THINK_OPEN_DISP, format_ctx,
                                              Config::instance().get_highlight_theme(), false);
                    else
                        std::cout << THINK_OPEN_DISP << std::flush;

                    assistant_response += THINK_OPEN;
                    in_reasoning = true;
                }
            } else if (ev.type == SSEParser::EventType::CONTENT) {
                if (in_reasoning) {
                    if (format_output)
                        process_format_buffer(THINK_CLOSE_DISP, format_ctx,
                                              Config::instance().get_highlight_theme(), true);
                    else
                        std::cout << THINK_CLOSE_DISP << std::flush;

                    format_ctx.md_highlighter.reset();
                    assistant_response += THINK_CLOSE;
                    in_reasoning = false;
                    format_ctx.cb_state = CodeBlockParser::State{};
                    format_ctx.cb_state.at_line_start = true;
                    format_ctx.parse_buffer.clear();
                }
            }
            // raw payload always appended unchanged
            assistant_response += ev.data;

            if (stream_chunk_size > 0 && ev.data.size() > stream_chunk_size) {
                for (size_t i = 0; i < ev.data.size(); i += stream_chunk_size) {
                    size_t chunk_len = std::min(stream_chunk_size, ev.data.size() - i);
                    std::string chunk = ev.data.substr(i, chunk_len);
                    if (!format_output) {
                        // Unformatted output goes straight to the terminal:
                        // an escape sequence in the answer would drive it.
                        std::cout << expand_tabs(sanitize_for_terminal(chunk))
                                  << std::flush;
                    }
                    else { process_format_buffer(chunk, format_ctx, Config::instance().get_highlight_theme(), false); }

                    loader.update_color();
                    
                    if (stream_delay_ms > 0) std::this_thread::sleep_for(std::chrono::milliseconds(stream_delay_ms));
                }
            } else {
                if (!format_output) {
                    std::cout << expand_tabs(sanitize_for_terminal(ev.data))
                              << std::flush;
                    return;
                }
                process_format_buffer(ev.data, format_ctx, Config::instance().get_highlight_theme(), false);
                if (stream_delay_ms > 0) std::this_thread::sleep_for(std::chrono::milliseconds(stream_delay_ms));
            }
        } else if (ev.type == SSEParser::EventType::TOOL_CALL) {
            if (!ev.tool_name.empty())
                std::cerr << "[Tool: " << sanitize_for_terminal(ev.tool_name)
                          << "]" << std::flush;
        } else if (ev.type == SSEParser::EventType::ERROR) {
            // The router could not finish the answer - it says so in an error
            // frame. Showing nothing left a truncated reply looking complete.
            std::cout << "\n[router] "
                      << sanitize_for_terminal(ev.data) << "\n" << std::flush;
        }
    });

    const Config& config = Config::instance();
    if (!config.is_verbose() && isatty(STDERR_FILENO)) {
        loader.start();
    }

    bool was_interrupted_before = g_interrupted.load();
    Logger::debug("[Chat] Starting request. Initial interrupted state: %d", was_interrupted_before);

    bool success = APIClient::send_chat_request(model, full_history, parser, g_running);
    loader.stop();

    // A 200 that carried nothing - an HTML error page from a proxy in front
    // of the model, or an empty body - is not an answer. Without this the
    // run printed nothing at all and saved an exchange with no reply.
    if (success && !got_response) {
        Logger::error("The server returned no content "
                      "(is that endpoint a chat API?)");
        success = false;
    }

    Logger::debug("[Chat] Request finished. Success: %d, g_interrupted: %d", success, g_interrupted.load());

    if (format_ctx.highlighter.is_active()) {
        format_ctx.highlighter.end();
    }

    std::cout << "\033[0m" << std::flush;

    if (!success && !was_interrupted_before && !g_interrupted.load()) {
        Logger::error("Request failed (network error or API issue)");
    }

    // The request has returned, so the stream is over: a [DONE] marker can
    // only have arrived while it was running. Waiting for one that never came
    // spun here until the configured timeout - ten hours by default - which
    // is what any server other than llama.cpp's own SSE (one that just closes
    // the connection) made high do.

    if (in_reasoning) {
        if (format_output)
            process_format_buffer(THINK_CLOSE_DISP, format_ctx,
                                  Config::instance().get_highlight_theme(), true);
        else
            std::cout << THINK_CLOSE_DISP << std::flush;

        assistant_response += THINK_CLOSE;
        format_ctx.md_highlighter.reset();
        in_reasoning = false;
        format_ctx.cb_state = CodeBlockParser::State{};
        format_ctx.cb_state.at_line_start = true;
        format_ctx.parse_buffer.clear();
    }

    if (format_output) process_format_buffer("", format_ctx, Config::instance().get_highlight_theme(), true);

    bool was_interrupted = g_interrupted.load();
    bool was_terminated = g_terminate.load();
    bool should_save = true;
    bool mark_interrupted = was_interrupted || was_terminated || !success;

    Logger::debug("[Chat] Post-stream state. Interrupted: %d, Terminated: %d, Success: %d",
                  was_interrupted, was_terminated, success);

    if (was_interrupted && !was_terminated) {
        Logger::debug("[Chat] Prompting user for save...");
        should_save = UIManager::prompt_save_interrupted();
    }

    // A request that failed before producing anything - a rejected key, an
    // unreachable backend - leaves a conversation holding nothing but the
    // prompt. Saving those filled the list with entries like "run it" and no
    // answer at all (93 of 200 in one config dir). An interrupt is different:
    // there the prompt is what the user typed and may want back.
    if (!success && !was_interrupted && !was_terminated &&
        assistant_response.empty()) {
        Logger::debug("[Chat] Request failed with no output; not saving");
        should_save = false;
    }

    if (should_save && full_history.size() > history.size()) {
        if (!assistant_response.empty()) full_history.push_back({"assistant", assistant_response});
        std::string title = save_title.empty() ? ConversationManager::generate_title() : save_title;
        ConversationManager::save_conversation(title, full_history, model, mark_interrupted);

        // Add newline to ensure we're on a fresh line
        std::cout << "\n" << std::flush;

        if (mark_interrupted) {
            std::cerr << "[Conversation saved (incomplete): "
                      << sanitize_for_terminal(title) << "]\n";
        } else {
            std::cerr << "[Conversation: " << sanitize_for_terminal(title) << "]\n";
        }
    } else if (!should_save) {
        std::cout << "\n" << std::flush;  // ← Also add here for consistency
        std::cerr << "[Conversation discarded]\n";
    }
}
