#ifndef API_CLIENT_HPP
#define API_CLIENT_HPP

#include "message.hpp"
#include "sse_parser.hpp"
#include <vector>
#include <string>
#include <atomic>

class APIClient {
public:
    static std::vector<std::string> fetch_models();
    static bool send_chat_request(const std::string& model,
                                 const ConversationHistory& history,
                                 SSEParser& parser,
                                 std::atomic<bool>& running);

    /*
     * Ask the server how many tokens `text` contains (POST /tokenize).
     *
     * Returns -1 when the endpoint is missing or unreachable - llama-server
     * implements it, most OpenAI-compatible servers do not. Callers must
     * treat a negative result as "unknown", never as zero.
     *
     * The first failure disables further attempts for the rest of the run:
     * there is no point paying a timeout on every save when the server
     * simply does not have the endpoint.
     */
    static long long count_tokens(const std::string& text);

    /*
     * False once the server has answered without a token list (or not at
     * all): every later call returns -1 immediately, without touching the
     * network. Callers that loop over many conversations use this to stop
     * instead of asking again and again.
     */
    static bool tokenize_supported();
};

#endif
