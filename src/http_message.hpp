#ifndef HTTP_MESSAGE_HPP
#define HTTP_MESSAGE_HPP

#include <string>
#include <sys/types.h>

/*
 * Minimal HTTP/1.1 request reading for the mitm proxy: parse a request head
 * and body off a socket, with keep-alive carry-over between requests.
 */
namespace MitmHttp {

struct HttpRequest {
    std::string head;      // request line + headers, including CRLFCRLF
    std::string body;      // body as forwarded (chunked framing kept)
    std::string decoded_body;  // body with chunked framing removed (display/save)
    std::string method;
    std::string path;
};

// Self-pipe used to wake blocked readers on SIGINT/SIGTERM (-1 when unset).
extern int g_shutdown_pipe[2];

ssize_t recv_wait(int fd, char* buf, size_t len);
bool send_all(int fd, const char* data, size_t len);
int connect_upstream(const std::string& host, int port);

std::string header_value(const std::string& head, const std::string& name);
// Rewrite the forwarded request so upstream does not compress its reply.
std::string force_identity_encoding(const std::string& head);
// Inject/replace Authorization from HIGH_AUTH_TOKEN.
std::string inject_auth(const std::string& head);

bool read_request(int fd, HttpRequest& req, std::string& carry);

// Absolute-form request target -> origin form (see the .cpp).
void normalize_request_target(HttpRequest& req);

} // namespace MitmHttp

#endif
