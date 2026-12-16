#ifndef MITM_PROXY_HPP
#define MITM_PROXY_HPP

#include <string>

/*
 * =============================================================================
 * Transparent HTTP proxy ("MITM mode")
 * =============================================================================
 *
 * `high --mitm` listens on a local port and forwards everything it receives
 * to an upstream server (typically llama.cpp's `llama-server`), printing the
 * traffic as it goes:
 *
 *      agentic framework  ->  high (:8081)  ->  llama-server (:8080)
 *
 * This makes it possible to point any client at `high` and watch exactly what
 * is being sent and received, without changing the client.
 *
 * The proxy is deliberately dumb about HTTP semantics: request headers are
 * forwarded verbatim (Connection/Content-Length handled so bodies survive),
 * responses are streamed back byte-for-byte as they arrive - which keeps
 * server-sent-event token streaming intact rather than buffering it.
 * =============================================================================
 */

namespace MitmProxy {

struct Options {
    std::string upstream_host = "127.0.0.1";
    int upstream_port = 8080;
    std::string listen_host = "127.0.0.1";
    int listen_port = 8081;
    bool show_bodies = true;   // pretty-print JSON request bodies
};

// Parse "host:port" (also accepts a bare port, and "[v6]:port").
bool parse_endpoint(const std::string& text, std::string& host, int& port);

/*
 * Wake every blocked worker so the process can exit promptly.
 *
 * Called from the signal handler; async-signal-safe (a single write() to a
 * self-pipe). This is what lets sockets be read with an infinite poll()
 * timeout instead of imposing an arbitrary SO_RCVTIMEO on connections.
 */
void notify_shutdown();

/*
 * Run the proxy until interrupted. Returns 0 on clean shutdown.
 */
int run(const Options& options);

} // namespace MitmProxy

#endif