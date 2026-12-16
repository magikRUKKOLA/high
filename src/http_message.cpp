#include "http_message.hpp"
#include "config.hpp"

#include <arpa/inet.h>
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cctype>
#include <cerrno>
#include <cstdint>
#include <sstream>

namespace MitmHttp {

// Self-pipe used to wake blocked workers on SIGINT/SIGTERM.
int g_shutdown_pipe[2] = {-1, -1};

// ---------------------------------------------------------------------------
// Small socket helpers
// ---------------------------------------------------------------------------

// recv() that keeps checking g_running while waiting.
//
// The socket carries a short SO_RCVTIMEO so an idle keep-alive connection
// cannot pin a worker thread (and therefore shutdown) for a minute; on
// timeout we simply loop again, unless the process is going away.
ssize_t recv_wait(int fd, char* buf, size_t len) {
    for (;;) {
        // Poll first: the socket is blocking, so calling recv() before
        // waiting would block forever and never notice a shutdown.
        struct pollfd fds[2];
        fds[0].fd = fd;
        fds[0].events = POLLIN;
        int nfds = 1;
        if (g_shutdown_pipe[0] >= 0) {
            fds[1].fd = g_shutdown_pipe[0];
            fds[1].events = POLLIN;
            nfds = 2;
        }

        // No artificial timeout: an idle keep-alive connection simply waits,
        // and SIGTERM wakes it through the self-pipe immediately.
        int pr = poll(fds, nfds, -1);
        if (pr < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (nfds == 2 && (fds[1].revents & POLLIN)) return -1;   // shutdown

        ssize_t n = recv(fd, buf, len, 0);
        if (n >= 0) return n;
        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
            continue;
        return -1;
    }
}

bool send_all(int fd, const char* data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = ::send(fd, data + sent, len - sent, MSG_NOSIGNAL);
        if (n <= 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

int connect_upstream(const std::string& host, int port) {
    struct addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    struct addrinfo* res = nullptr;
    std::string service = std::to_string(port);
    if (getaddrinfo(host.c_str(), service.c_str(), &hints, &res) != 0)
        return -1;

    int fd = -1;
    for (struct addrinfo* rp = res; rp; rp = rp->ai_next) {
        fd = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (fd < 0) continue;
        if (connect(fd, rp->ai_addr, rp->ai_addrlen) == 0) break;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    return fd;
}

// ---------------------------------------------------------------------------
// Request parsing
// ---------------------------------------------------------------------------

// Rewrite the forwarded request so the upstream does not compress its reply.
//
// A real client (Claude Code and friends) sends "Accept-Encoding: gzip", and
// a server that honours it returns a compressed body - which is opaque to our
// SSE parser, so nothing would be displayed. Asking for identity keeps the
// stream readable while leaving the request otherwise untouched.
std::string force_identity_encoding(const std::string& head) {
    std::string out;
    size_t pos = 0;

    // Request line first.
    size_t eol = head.find("\r\n");
    if (eol == std::string::npos) return head;
    out.append(head, 0, eol + 2);
    pos = eol + 2;

    bool inserted = false;
    while (pos < head.size()) {
        size_t next = head.find("\r\n", pos);
        if (next == std::string::npos) {   // trailing partial line
            out.append(head, pos, std::string::npos);
            break;
        }
        std::string line = head.substr(pos, next - pos);

        std::string lower = line;
        for (char& c : lower)
            c = static_cast<char>(tolower(static_cast<unsigned char>(c)));

        if (lower.rfind("accept-encoding:", 0) == 0) {
            // Drop it; we add our own below.
        } else {
            out += line;
            out += "\r\n";
            if (!inserted && lower.find(':') != std::string::npos &&
                lower.rfind("host:", 0) == 0) {
                out += "Accept-Encoding: identity\r\n";
                inserted = true;
            }
        }
        pos = next + 2;
    }

    if (!inserted)
        out.insert(out.find("\r\n") + 2, "Accept-Encoding: identity\r\n");

    return out;
}

// Inject (or replace) the upstream Authorization header from HIGH_AUTH_TOKEN.
//
// llama-server may be started with --api-key; every client then has to send
// "Authorization: Bearer <key>".  Doing it here means the caller does not have
// to know the key, and a stale/absent one sent by the client gets replaced
// rather than duplicated (llama-server rejects requests carrying two keys).
std::string inject_auth(const std::string& head) {
    const Config& config = Config::instance();
    std::string token = config.get_auth_token();
    if (token.empty()) return head;

    // Drop any Authorization header the client already sent.
    std::string out;
    size_t pos = 0;
    size_t eol = head.find("\r\n");
    if (eol == std::string::npos) return head;
    out.append(head, 0, eol + 2);   // request line
    pos = eol + 2;

    bool inserted = false;
    while (pos < head.size()) {
        size_t next = head.find("\r\n", pos);
        if (next == std::string::npos) {   // trailing partial line
            out.append(head, pos, std::string::npos);
            break;
        }
        std::string line = head.substr(pos, next - pos);

        std::string lower = line;
        for (char& c : lower)
            c = static_cast<char>(tolower(static_cast<unsigned char>(c)));

        if (lower.rfind("authorization:", 0) == 0) {
            // skip the client's header; we add our own below
        } else {
            out += line;
            out += "\r\n";
            if (!inserted && lower.find(':') != std::string::npos &&
                lower.rfind("host:", 0) == 0) {
                out += "Authorization: Bearer ";
                out += token;
                out += "\r\n";
                inserted = true;
            }
        }
        pos = next + 2;
    }

    if (!inserted)
        out.insert(out.find("\r\n") + 2, "Authorization: Bearer " + token + "\r\n");

    return out;
}

// Remove every occurrence of a header (case-insensitive) from a request
// head. Used for headers the proxy answers itself and must not pass on.
std::string drop_header(const std::string& head, const std::string& name) {
    size_t eol = head.find("\r\n");
    if (eol == std::string::npos) return head;
    std::string out(head, 0, eol + 2);          // request line
    std::string lower_name = name + ":";
    for (char& c : lower_name)
        c = static_cast<char>(tolower(static_cast<unsigned char>(c)));

    size_t pos = eol + 2;
    while (pos < head.size()) {
        size_t next = head.find("\r\n", pos);
        if (next == std::string::npos) {        // trailing partial line
            out.append(head, pos, std::string::npos);
            break;
        }
        std::string line = head.substr(pos, next - pos);
        std::string lower = line;
        for (char& c : lower)
            c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
        if (lower.rfind(lower_name, 0) != 0) {
            out += line;
            out += "\r\n";
        }
        pos = next + 2;
    }
    return out;
}

std::string header_value(const std::string& head, const std::string& name) {
    std::istringstream in(head);
    std::string line;
    std::string lower = name + ":";
    for (char& c : lower) c = static_cast<char>(tolower(c));
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::string l = line;
        for (char& c : l) c = static_cast<char>(tolower(c));
        if (l.rfind(lower, 0) == 0) {
            size_t pos = lower.size();
            while (pos < line.size() && line[pos] == ' ') ++pos;
            return line.substr(pos);
        }
    }
    return "";
}

// Rewrite an absolute-form request target to origin form.
//
// A client that treats high as its HTTP proxy (curl -x, or a tool honouring
// http_proxy) sends "POST http://host/path HTTP/1.1". The upstream expects
// "/path", so forwarding the URL verbatim made it answer 404 for every such
// request.
void normalize_request_target(HttpRequest& req) {
    const size_t sp = req.head.find(' ');
    if (sp == std::string::npos) return;
    const size_t target_start = sp + 1;
    const size_t target_end = req.head.find(' ', target_start);
    if (target_end == std::string::npos) return;

    const std::string target =
        req.head.substr(target_start, target_end - target_start);
    // Where the authority ends: just past "http://" / "https://".
    size_t after_scheme = std::string::npos;
    if (target.compare(0, 7, "http://") == 0) {
        after_scheme = 7;
    } else if (target.compare(0, 8, "https://") == 0) {
        after_scheme = 8;
    }
    if (after_scheme == std::string::npos) return;

    const size_t slash = target.find('/', after_scheme);
    const std::string origin =
        (slash == std::string::npos) ? "/" : target.substr(slash);

    req.head.replace(target_start, target_end - target_start, origin);
    req.path = origin;
}

// Read the request head plus body. Returns false on EOF/error.
//
// `carry` holds bytes that arrived after a previous request on the same
// keep-alive connection; anything read past this request's Content-Length is
// stashed back into it so pipelined requests are not lost.
bool read_request(int fd, HttpRequest& req, std::string& carry) {
    std::string buf = carry;
    carry.clear();
    char tmp[4096];
    size_t header_end = buf.find("\r\n\r\n");

    // A client that never sends the blank line would otherwise grow `buf`
    // without bound; 64 KB is far more than any real request head.
    static constexpr size_t MAX_HEAD_BYTES = 64 * 1024;
    while (header_end == std::string::npos) {
        if (buf.size() > MAX_HEAD_BYTES) return false;
        ssize_t n = recv_wait(fd, tmp, sizeof(tmp));
        if (n <= 0) return false;
        buf.append(tmp, static_cast<size_t>(n));
        header_end = buf.find("\r\n\r\n");
    }
    if (header_end > MAX_HEAD_BYTES) return false;

    req.head = buf.substr(0, header_end + 4);

    // Parse the request line: METHOD PATH VERSION
    std::istringstream first(req.head);
    std::string version;
    first >> req.method >> req.path >> version;

    // A client may announce "Expect: 100-continue" and then wait for our
    // interim response before sending the body - curl does that by itself
    // for any body over 1 KB. Nothing answered it, so every such request sat
    // here until the client gave up waiting (curl waits a second) and sent
    // the body anyway: measured as exactly 1 s per large POST through
    // --mitm. Answer it now, before reading the body.
    {
        std::string expect = header_value(req.head, "Expect");
        for (char& c : expect)
            c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
        if (expect.find("100-continue") != std::string::npos) {
            static const char kContinue[] = "HTTP/1.1 100 Continue\r\n\r\n";
            send_all(fd, kContinue, sizeof(kContinue) - 1);
            // Answered here: forwarding it would make the upstream send a
            // second interim response after the body has already arrived.
            req.head = drop_header(req.head, "Expect");
        }
    }

    size_t body_start = header_end + 4;
    req.body = buf.substr(body_start);
    req.decoded_body.clear();

    // Read more bytes into `body` until it holds at least `want`.
    auto fill_to = [&](std::string& body, size_t want) {
        while (body.size() < want) {
            ssize_t n = recv_wait(fd, tmp, sizeof(tmp));
            if (n <= 0) return false;
            body.append(tmp, static_cast<size_t>(n));
        }
        return true;
    };

    std::string clen = header_value(req.head, "Content-Length");
    const bool chunked =
        header_value(req.head, "Transfer-Encoding").find("chunked") !=
        std::string::npos;

    // Transfer-Encoding wins over Content-Length (RFC 9112): a request that
    // carries both is framed by its chunks. Reading it as Content-Length
    // would cut the body short and leave the rest to be parsed as the next
    // pipelined request - while the head forwarded upstream still says
    // "chunked", so the two sides disagree about where the body ends.
    if (!clen.empty() && !chunked) {
        // Reject a malformed length instead of reading until the peer closes.
        // The overflow check matters as much as the digit check: a length
        // that does not fit wrapped around, so the proxy waited for the
        // wrapped number of bytes - a request with an absurd Content-Length
        // left the connection (and its thread) stuck in fill_to forever.
        size_t want = 0;
        bool valid = !clen.empty();
        for (char c : clen) {
            if (c < '0' || c > '9') { valid = false; break; }
            const size_t digit = static_cast<size_t>(c - '0');
            if (want > (SIZE_MAX - digit) / 10) { valid = false; break; }
            want = want * 10 + digit;
        }
        if (!valid) return false;

        // A client that disconnects mid-body leaves a truncated request;
        // forwarding it upstream would send half a JSON document.
        if (!fill_to(req.body, want)) return false;
        // Bytes past Content-Length belong to the NEXT request on a keep-alive
        // connection.  Stash them in `carry` AND drop them from this body:
        // leaving them in req.body forwarded them upstream as trailing garbage
        // after this request (and again when the pipelined request was parsed
        // out of carry).
        if (req.body.size() > want) {
            carry = req.body.substr(want);
            req.body.resize(want);
        }
        req.decoded_body = req.body;
    } else if (chunked) {
        // Walk the chunk framing instead of scanning for a terminator: a
        // payload may legitimately contain "\r\n0\r\n", and - more
        // importantly - whatever follows the last chunk belongs to the next
        // request on this keep-alive connection.  The old code read until it
        // saw a zero-length chunk and dropped everything after it, so a
        // pipelined follow-up request was lost.
        size_t pos = 0;
        std::string decoded;
        for (;;) {
            size_t eol = req.body.find("\r\n", pos);
            while (eol == std::string::npos) {
                if (!fill_to(req.body, req.body.size() + 1)) return false;
                eol = req.body.find("\r\n", pos);
            }

            // chunk-size [; extensions]
            size_t len_end = req.body.find(';', pos);
            if (len_end == std::string::npos || len_end > eol) len_end = eol;
            const std::string hex = req.body.substr(pos, len_end - pos);
            // Parse strictly: hex digits only, and the value must fit.
            // strtoul accepted a sign, whitespace, a "0x" prefix and trailing
            // garbage, and wrapped on overflow. A size chosen so that
            // data_start + chunk_len + 2 wrapped back to the start of the
            // size line made this loop re-read the same line forever.
            size_t chunk_len = 0;
            bool valid_size = !hex.empty();
            for (char c : hex) {
                size_t digit;
                if (c >= '0' && c <= '9') digit = static_cast<size_t>(c - '0');
                else if (c >= 'a' && c <= 'f') digit = static_cast<size_t>(c - 'a' + 10);
                else if (c >= 'A' && c <= 'F') digit = static_cast<size_t>(c - 'A' + 10);
                else { valid_size = false; break; }
                if (chunk_len > (SIZE_MAX - digit) / 16) { valid_size = false; break; }
                chunk_len = chunk_len * 16 + digit;
            }
            if (!valid_size) return false;

            const size_t data_start = eol + 2;
            if (chunk_len == 0) {
                // Last chunk: "0\r\n" is followed by optional trailers and
                // an empty line - there is no payload or trailing CRLF.
                pos = data_start;
            } else {
                if (chunk_len > SIZE_MAX - data_start - 2) return false;
                if (!fill_to(req.body, data_start + chunk_len + 2)) return false;
                decoded.append(req.body, data_start, chunk_len);
                pos = data_start + chunk_len + 2;
            }

            if (chunk_len == 0) {
                // Trailers (if any) end with an empty line.
                for (;;) {
                    size_t teol = req.body.find("\r\n", pos);
                    while (teol == std::string::npos) {
                        if (!fill_to(req.body, req.body.size() + 1)) return false;
                        teol = req.body.find("\r\n", pos);
                    }
                    const bool empty_line = (teol == pos);
                    pos = teol + 2;
                    if (empty_line) break;
                }
                break;
            }
        }
        // Anything after the terminating chunk belongs to the next request;
        // drop it from this body so it is not forwarded twice (see above).
        if (req.body.size() > pos) {
            carry = req.body.substr(pos);
            req.body.resize(pos);
        }
        req.decoded_body = std::move(decoded);
    } else if (!req.body.empty()) {
        // Neither Content-Length nor chunked framing: the request has no
        // body, so whatever arrived after the head is the *next* request on
        // this keep-alive connection. Forwarding it would append a pipelined
        // request's bytes to this one (a GET followed by a POST sent in the
        // same packet reached upstream as "GET ... <POST ...>").
        carry = req.body;
        req.body.clear();
    }

    return true;
}


} // namespace MitmHttp
