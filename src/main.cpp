#include "config.hpp"
#include "logger.hpp"
#include "loader.hpp"
#include "banner.hpp"
#include "api_client.hpp"
#include "conversation_manager.hpp"
#include "arg_parser.hpp"
#include "clipboard.hpp"
#include "ui_manager.hpp"
#include "mitm_proxy.hpp"
#include "router_watch.hpp"
#include "chat_controller.hpp"
#include "output_formatter.hpp"
#include "codeblock_parser.hpp"
#include "version.hpp"
#include "common.hpp"
#include "terminal_guard.hpp"
#include <curl/curl.h>
#include <csignal>
#include <iostream>
#include <iomanip>
#include <thread>
#include <unistd.h>
#include <termios.h>
#include <chrono>
#include <sstream>
#include <fstream>
#include <sys/ioctl.h>
#include <limits>
#include <fcntl.h>
#include <poll.h>
#include <filesystem>

static std::string read_stdin() {
    std::stringstream ss;
    std::string line;
    while (std::getline(std::cin, line)) ss << line << "\n";
    return ss.str();
}

static void handle_signal(int sig) {
    if (sig == SIGINT) { g_interrupted.store(true); g_running.store(false); }
    else if (sig == SIGTERM) { g_terminate.store(true); g_running.store(false); }

    // Wake the proxy's blocked workers: they sit in poll() with no timeout,
    // so without this a Ctrl+C would not be noticed until the next packet.
    // notify_shutdown() is async-signal-safe (one write to a self-pipe).
    MitmProxy::notify_shutdown();
}

static void ensure_languages_loaded() {
    static std::atomic<bool> loaded{false};
    static std::mutex load_mutex;

    if (loaded.load(std::memory_order_acquire)) return;

    std::lock_guard<std::mutex> lock(load_mutex);
    if (loaded.load(std::memory_order_relaxed)) return;

    CodeBlockParser::load_supported_languages();
    loaded.store(true, std::memory_order_release);
}

static std::string find_last_conversation_title() {
    const Config& config = Config::instance();
    std::string conv_dir = config.get_config_dir() + "/conversations";
    
    if (!std::filesystem::exists(conv_dir)) return "";
    
    std::string last_title;
    auto last_time = std::filesystem::file_time_type::min();
    
    for (const auto& entry : std::filesystem::directory_iterator(conv_dir)) {
        if (entry.path().extension() != ".json") continue;
        
        try {
            auto ftime = std::filesystem::last_write_time(entry.path());
            if (ftime > last_time) {
                last_time = ftime;
                last_title = entry.path().stem().string();
            }
        } catch (...) {
            Logger::warn("Skipping invalid conversation file: %s", entry.path().filename().c_str());
        }
    }
    
    return last_title;
}

// Print one message of a conversation (defined below display_conversation,
// which uses it for every history entry).
static void print_conversation_message(const std::string& role_in,
                                       const std::string& content_in,
                                       const Args& args, bool format_output,
                                       bool simulate_streaming);

static int display_conversation(const std::string& title, const ConversationHistory& messages, 
                                const std::string& model, const Args& args, bool interactive_mode) {
    if (messages.empty()) {
        Logger::error("Conversation '%s' not found or empty", title.c_str());
        return 1;
    }

    bool raw_json = args.force_raw_json;
    bool format_output = !args.no_format && !raw_json && Config::instance().format_markdown_enabled();
    bool simulate_streaming = Config::instance().preview_enabled();

    if (format_output || simulate_streaming) {
        ensure_languages_loaded();
    }

    TerminalColorGuard color_guard;
    CursorGuard cursor_guard;
    
    // Titles come from the conversation (a prompt, or model output): an
    // escape sequence in one would repaint the terminal.
    std::cout << "=== " << sanitize_for_terminal(title);
    if (!model.empty())
        std::cout << " (Model: " << sanitize_for_terminal(model) << ")";
    std::cout << " ===\n";

    Loader::get_instance();

    for (const auto& msg : messages) {
        if (g_interrupted.load()) break;
        print_conversation_message(msg.role, msg.content, args,
                                   format_output, simulate_streaming);
    }
    std::cout << "\n";

    if (interactive_mode) {
        Clipboard::set_content(title);
    }

    return 0;
}

// Print one message of a conversation.
static void print_conversation_message(const std::string& role_in,
                                       const std::string& content_in,
                                       const Args& args, bool format_output,
                                       bool simulate_streaming) {
        // Same shape MITM mode prints messages in, so a conversation read
        // back from history looks like one watched live.
        std::cout << "\n[" << role_in << "] ";

        // Stored messages are whatever the client and the model produced: an
        // escape sequence in one would repaint the terminal when replayed.
        std::string content = sanitize_for_terminal(content_in);
        if (args.remove_think_tags && role_in == "assistant") {
            content = remove_think_tags(content);
        }

        if (format_output) {
            FormatContext ctx;
            if (simulate_streaming && !content.empty()) {
                for (size_t i = 0; i < content.size(); i += args.stream_chunk_size) {
                    if (g_interrupted.load()) break;
                    std::string chunk = content.substr(i, std::min(args.stream_chunk_size, content.size() - i));
                    process_format_buffer(chunk, ctx, Config::instance().get_highlight_theme(), false);
                    if (args.stream_delay_ms > 0) 
                        std::this_thread::sleep_for(std::chrono::milliseconds(args.stream_delay_ms));
                }
                process_format_buffer("", ctx, Config::instance().get_highlight_theme(), true);
            } else {
                process_format_buffer(content, ctx, Config::instance().get_highlight_theme(), true);
            }
        } else {
            std::cout << expand_tabs(content);
            if (!content.empty() && content.back() != '\n') std::cout << "\n";
        }
}

// Replay a conversation without holding all of it in memory: messages are
// printed as they come off disk and dropped immediately afterwards.
static int display_conversation_streamed(const std::string& title,
                                         const Args& args) {
    bool raw_json = args.force_raw_json;
    bool format_output =
        !args.no_format && !raw_json &&
        Config::instance().format_markdown_enabled();
    bool simulate_streaming = Config::instance().preview_enabled();

    if (format_output || simulate_streaming) ensure_languages_loaded();

    TerminalColorGuard color_guard;
    CursorGuard cursor_guard;

    std::string model;
    bool header_done = false;
    auto print_header = [&]() {
        std::cout << "=== " << sanitize_for_terminal(title);
        if (!model.empty())
            std::cout << " (Model: " << sanitize_for_terminal(model) << ")";
        std::cout << " ===\n";
    };

    Loader::get_instance();

    bool any = false;
    ConversationManager::stream_conversation(
        title,
        [&](const std::string& role, const std::string& content) {
            if (!header_done) {
                print_header();
                header_done = true;
            }
            print_conversation_message(role, content, args, format_output,
                                       simulate_streaming);
            any = true;
            return !g_interrupted.load();
        },
        &model);

    if (!any) {
        Logger::error("Conversation '%s' not found or empty", title.c_str());
        return 1;
    }

    std::cout << "\n";

    // Fill in the token count for later - the lister shows it. Done last, and
    // only on a terminal: piping `high -s` into something must not wait on a
    // server that may be unreachable.
    if (isatty(STDOUT_FILENO))
        ConversationManager::ensure_token_count(title);

    return 0;
}

static int run_list_mode(const Args& args) {
    ensure_languages_loaded();

    size_t total_count = ConversationManager::count_conversations();

    if (total_count == 0) {
        std::cout << "No conversations found.\n";
        return 0;
    }

    bool raw_json = args.force_raw_json;

    size_t term_height = 24;
    if (isatty(STDOUT_FILENO)) {
        struct winsize w;
        if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &w) == 0 && w.ws_row > 0) {
            term_height = w.ws_row;
        }
    }

    const size_t HEADER_LINES = 4;
    const size_t FOOTER_LINES = 2;
    const size_t RESERVED_LINES = HEADER_LINES + FOOTER_LINES;

    size_t display_lines = (term_height > RESERVED_LINES) ?
                           (term_height - RESERVED_LINES) : 10;
    if (display_lines < 7) display_lines = 7;
    if (display_lines > 50) display_lines = 50;

    size_t page_size = display_lines;

    if (isatty(STDIN_FILENO) && isatty(STDOUT_FILENO) &&
        args.prompt.empty() && !args.no_format && !raw_json) {

        // The interactive lister owns pagination and search itself, so it
        // gets the cheap full title index rather than a single page.
        auto titles = ConversationManager::list_all_titles();

        std::string selected =
            UIManager::select_conversation_interactive(titles);

        if (!selected.empty()) {
            std::string conv_model;
            const auto messages = ConversationManager::load_conversation(
                selected, conv_model);
            return display_conversation(selected, messages, conv_model,
                                       args, true);
        }
        return 0;
    }
    else {
        size_t pause_interval = (term_height > 2) ? (term_height - 2) : 20;

        for (size_t page = 0; ; ++page) {
            auto page_result = ConversationManager::list_conversations_page(
                page, page_size);

            if (page_result.conversations.empty()) break;

            for (size_t i = 0; i < page_result.conversations.size(); ++i) {
                const auto& info = page_result.conversations[i];
                size_t global_idx = page * page_size + i;

                auto time_t = std::chrono::system_clock::to_time_t(
                    info.timestamp);
                std::cout << sanitize_for_terminal(info.title) << " ("
                          << std::put_time(std::localtime(&time_t),
                                          "%Y-%m-%d %H:%M") << ")";
                if (!info.model.empty())
                    std::cout << " [" << sanitize_for_terminal(info.model) << "]";
                if (info.interrupted)
                    std::cout << " [Interrupted]";
                std::cout << "\n";

                if (isatty(STDOUT_FILENO) && !args.no_format && !raw_json &&
                    (global_idx + 1) % pause_interval == 0 &&
                    (global_idx + 1) < total_count) {
                    std::cout << "-- Press Enter to continue --" << std::flush;
                    std::cin.ignore(std::numeric_limits<std::streamsize>::max(),
                                   '\n');
                }
            }

            if (!page_result.has_more) break;
        }
        return 0;
    }
}

static int run_show_mode(const Args& args, const std::string& target_title) {
    if (target_title.empty()) { 
        Logger::error("No conversation specified"); 
        return 1; 
    }

    // A title becomes part of a path; reject anything that could escape the
    // conversations directory (see ConversationManager's is_safe_title).
    if (target_title.find('/') != std::string::npos ||
        target_title.find('\\') != std::string::npos ||
        target_title == "." || target_title == "..") {
        Logger::error("Invalid conversation name: %s", target_title.c_str());
        return 1;
    }

    if (args.force_raw_json) {
        std::string filename = Config::instance().get_config_dir() + "/conversations/" + target_title + ".json";
        std::ifstream file(filename);
        if (!file.is_open()) {
            Logger::error("Conversation '%s' not found", target_title.c_str());
            return 1;
        }
        std::cout << file.rdbuf();
        return 0;
    }

    // Streamed rather than materialised: each message is printed and
    // released before the next one is read, so a huge conversation costs
    // O(one message) instead of two full copies.
    EchoGuard no_echo;   // typed keys must not land inside the replay
    return display_conversation_streamed(target_title, args);
}

static std::string read_model_selection_interactive(const std::vector<std::string>& models) {
    int tty_fd = open("/dev/tty", O_RDWR);
    if (tty_fd == -1) {
        Logger::warn("Could not open /dev/tty for model selection");
        return "";
    }

    struct termios orig_tio;
    if (tcgetattr(tty_fd, &orig_tio) == -1) {
        close(tty_fd);
        return "";
    }

    struct termios new_tio = orig_tio;
    new_tio.c_lflag &= ~(ICANON | ECHO);
    new_tio.c_cc[VMIN] = 0;
    new_tio.c_cc[VTIME] = 0;
    tcsetattr(tty_fd, TCSANOW, &new_tio);

    char response_buf[8] = {0};
    int buf_idx = 0;
    std::string result;

    struct pollfd fds[1];
    fds[0].fd = tty_fd;
    fds[0].events = POLLIN;

    while (buf_idx < static_cast<int>(sizeof(response_buf) - 1)) {
        if (g_interrupted.load()) {
            Logger::debug("Model selection interrupted");
            tcsetattr(tty_fd, TCSANOW, &orig_tio);
            close(tty_fd);
            return "";
        }

        int ret = poll(fds, 1, 100);
        if (ret < 0) {
            if (errno == EINTR) continue;
            break;
        }

        if (ret > 0 && (fds[0].revents & POLLIN)) {
            char ch;
            ssize_t r = read(tty_fd, &ch, 1);
            if (r == 1) {
                if (ch == '\n' || ch == '\r') {
                    break;
                } else if (ch == '\033') {
                    char seq[2];
                    ssize_t nseq = read(tty_fd, seq, 2);   // consume the rest
                    (void)nseq;
                    tcsetattr(tty_fd, TCSANOW, &orig_tio);
                    close(tty_fd);
                    return "";
                } else if (ch >= '0' && ch <= '9') {
                    response_buf[buf_idx++] = ch;
                    write(tty_fd, &ch, 1);
                }
            } else if (r == 0) {
                break;
            }
        }
    }

    tcsetattr(tty_fd, TCSANOW, &orig_tio);
    // Echo the newline *before* closing: writing to a closed fd is undefined
    // (it can hit whatever descriptor was handed out next).
    ssize_t nl = write(tty_fd, "\n", 1);
    (void)nl;
    close(tty_fd);

    if (buf_idx == 0) return "";

    try {
        int choice = std::stoi(response_buf);
        if (choice >= 1 && choice <= static_cast<int>(models.size())) {
            result = models[choice - 1];
        }
    } catch (...) {}

    return result;
}

static int run_chat_mode(Args& args) {
    std::string input = args.prompt;
    if (!isatty(STDIN_FILENO)) {
        std::string piped = read_stdin();
        if (!piped.empty()) input = input.empty() ? piped : input + "\n" + piped;
    }

    ConversationHistory initial_history;
    std::string restored_model;
    std::string target_title;
    if (!args.continue_title.empty()) {
        target_title = args.continue_title;
        if (target_title == "__last__") {
            target_title = find_last_conversation_title();
        }
        if (!target_title.empty()) {
            initial_history = ConversationManager::load_conversation(target_title, restored_model);
            if (!restored_model.empty() && args.model.empty()) {
                args.model = restored_model;
            }
            
            if (args.remove_think_tags) {
                for (auto& msg : initial_history) {
                    if (msg.role == "assistant") {
                        msg.content = remove_think_tags(msg.content);
                    }
                }
            }
            
            // A history ending on a user turn means the previous question
            // was never answered. Appending would leave two user turns back
            // to back, so ask - and drop that message when asked to.
            if (!initial_history.empty() &&
                initial_history.back().role == "user") {
                auto choice = UIManager::confirm_continue(
                    initial_history.back().content);
                if (choice == UIManager::ContinueChoice::Abort) {
                    Logger::error("Aborted: last message in '%s' is unanswered",
                                  target_title.c_str());
                    return 1;
                }
                if (choice == UIManager::ContinueChoice::Overwrite)
                    initial_history.pop_back();
            }

            // FIX: Always output conversation ID to stderr
            std::cerr << "[Conversation: " << sanitize_for_terminal(target_title)
                  << "]\n";
        }
    }

    // FIX: Allow continue without input - use else if to prevent double-check
    if (!target_title.empty() && input.empty()) {
        std::cerr << "[Continuing conversation: "
                  << sanitize_for_terminal(target_title) << "]\n";
        Clipboard::set_content(target_title);
        // Fall through to allow empty prompt - model will respond to history
    } else if (input.empty()) { 
        // Only error if NOT continuing a conversation
        Logger::error("No input provided"); 
        return 1; 
    }

    Loader& loader = Loader::get_instance();
    loader.start();
    const auto models = APIClient::fetch_models();

    if (models.empty()) {
        Logger::error("No models available at %s", Config::instance().get_api_base().c_str());
        loader.stop();
        return 1;
    }

    std::string selected_model;
    if (args.ask_model) {
        if (!isatty(STDIN_FILENO)) {
            Logger::error("Cannot use -M in non-TTY mode");
            loader.stop();
            return 1;
        }
        
        loader.stop();
        
        g_interrupted.store(false);
        g_running.store(true);
        
        for (size_t i = 0; i < models.size(); ++i) 
            std::cout << "  " << i + 1 << ". " << models[i] << "\n";
        std::cout << "Select model [1-" << models.size() << "]: ";
        std::cout << std::flush;
        
        selected_model = read_model_selection_interactive(models);
        
        if (selected_model.empty()) {
            Logger::warn("Model selection cancelled, using first model");
            selected_model = models[0];
        }
    } else {
        selected_model = args.model.empty() ? models[0] : ChatController::match_model(models, args.model);
    }

    loader.update_model(selected_model);
    loader.start();

    const std::string save_title = (args.isolate || target_title.empty()) ? "" : target_title;
    
    g_interrupted.store(false);
    g_running.store(true);
    
    ChatController::process_single_message(selected_model, input, initial_history, save_title);
    return 0;
}

int main(int argc, char* argv[]) {
    std::setlocale(LC_ALL, "");
    signal(SIGINT, handle_signal);
    signal(SIGTERM, handle_signal);
    Config::instance().load_from_env();

    Args args = ArgParser::parse(argc, argv);

    if (args.debug_logging) {
        Logger::init(LogLevel::DEBUG);
    } else if (!Config::instance().is_verbose()) {
        Logger::init(LogLevel::WARN);
    }

    if (args.config_dump) {
        Config::instance().dump_as_env(std::cout);
        return 0;
    }

    if (args.show_banner) {
        Banner::run(0.0f);
        return 0;
    }

    if (!args.log_file.empty()) {
        Logger::init(args.log_file,
                     args.debug_logging || Config::instance().is_verbose()
                         ? LogLevel::DEBUG
                         : LogLevel::INFO);
    }

    if (Config::instance().format_markdown_enabled()) {
        CodeBlockParser::load_supported_languages();
    }

    if (curl_global_init(CURL_GLOBAL_DEFAULT) != 0) {
        Logger::error("Failed to initialize CURL");
        return 1;
    }

    Loader::get_instance();

    // Router monitor: talk to an llm.lua router instead of a model.
    if (args.watch_router || args.status_once) {
        RouterWatch::Options opts;
        opts.url = args.router_url.empty() ? "http://127.0.0.1:8042" : args.router_url;
        opts.once = args.status_once;
        opts.session = args.watch_session;
        // Same formatting rules as the rest of high: -F/--no-format and
        // --preview are honoured by StreamDisplay.
        opts.format = !args.no_format && Config::instance().format_markdown_enabled();
        const int rc = RouterWatch::run(opts);
        Logger::shutdown();
        curl_global_cleanup();
        return rc;
    }

    // Transparent proxy mode: everything is forwarded and displayed, so
    // there is no chat of our own to run.
    if (args.mitm) {
        MitmProxy::Options opts;

        std::string host;
        int port = 0;
        if (!args.mitm_upstream.empty()) {
            if (!MitmProxy::parse_endpoint(args.mitm_upstream, host, port)) {
                Logger::error("Invalid --upstream value: %s",
                              args.mitm_upstream.c_str());
                return 1;
            }
            opts.upstream_host = host;
            opts.upstream_port = port;
        }

        if (!args.mitm_listen.empty()) {
            std::string listen_host;
            int listen_port = 0;
            if (!MitmProxy::parse_endpoint(args.mitm_listen, listen_host,
                                          listen_port)) {
                Logger::error("Invalid --listen value: %s",
                              args.mitm_listen.c_str());
                return 1;
            }
            opts.listen_host = listen_host;
            opts.listen_port = listen_port;
        }

        int rc = MitmProxy::run(opts);
        Logger::shutdown();
        curl_global_cleanup();
        return rc;
    }

    int ret = 0;
    if (args.list_models) {
        const auto models = APIClient::fetch_models();
        if (models.empty()) { 
            Logger::error("No models available"); 
            ret = 1; 
        } else {
            for (const auto& m : models) std::cout << m << "\n";
        }
    } else if (args.list_conversations) {
        ret = run_list_mode(args);
    } else if (args.count_tokens) {
        // Count instead of showing: the number goes to stdout on its own so
        // it can be piped. The subject is whatever -s/-S named, or stdin.
        std::string title = args.show_title;
        if (title.empty() && args.show_last)
            title = find_last_conversation_title();

        long long tokens = -1;
        if (!title.empty()) {
            // Cached in the search index, so the lister shows it too.
            tokens = ConversationManager::ensure_token_count(title);
        } else {
            std::string text = read_stdin();
            if (text.empty()) {
                Logger::error("Nothing to count: no conversation and no input");
                return 1;
            }
            tokens = APIClient::count_tokens(text);
        }

        if (tokens < 0) {
            Logger::error("Could not count tokens "
                          "(does the server implement /tokenize?)");
            return 1;
        }
        std::cout << tokens << "\n";
    } else if (!args.show_title.empty() || args.show_last) {
        std::string title = args.show_title;
        
        if (args.show_last) {
            title = find_last_conversation_title();
            if (title.empty()) {
                Logger::error("No conversations found");
                return 1;
            }
        }
        
        ret = run_show_mode(args, title);
    } else {
        ret = run_chat_mode(args);
    }
    
    Logger::shutdown();
    curl_global_cleanup();
    return ret;
}
