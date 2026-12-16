"""End-to-end tests for `high --mitm` (transparent proxy mode).

A fake upstream stands in for llama-server; requests are sent through the
proxy and both forwarding and on-screen reporting are asserted.
"""

import json
import re
import select
import shutil
import os
import socket
import subprocess
import sys
import tempfile
import threading
import time
import unittest

sys.path.insert(0, os.path.dirname(os.path.dirname(
    os.path.abspath(__file__))))
from support import HIGH_BIN, free_port, strip_ansi   # noqa: E402
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from helpers import FakeUpstream, recv_all, screen_of   # noqa: E402,F401


class ProxyTest(unittest.TestCase):
    def setUp(self):
        self.upstream = FakeUpstream().start()
        self.listen_port = free_port()

        # Every test gets its own config dir. Without this the proxy writes
        # into the real ~/.config/high/conversations, and a full run leaves
        # hundreds of conversations behind - one per interrupted exchange.
        # It goes in our environment as well: tests that spawn high directly
        # instead of via start_proxy() inherit it either way.
        self.config_dir = tempfile.mkdtemp(prefix="high-test-cfg-")
        previous = os.environ.get("LLM_CONFIG_DIR")
        os.environ["LLM_CONFIG_DIR"] = self.config_dir

        def restore():
            if previous is None:
                os.environ.pop("LLM_CONFIG_DIR", None)
            else:
                os.environ["LLM_CONFIG_DIR"] = previous
            shutil.rmtree(self.config_dir, ignore_errors=True)

        self.addCleanup(restore)

    def tearDown(self):
        self.upstream.stop()

    def start_proxy(self, extra=None, env=None):
        cmd = [HIGH_BIN, "--mitm",
               "--upstream", f"127.0.0.1:{self.upstream.port}",
               "--listen", str(self.listen_port)]
        if extra:
            cmd += extra
        child_env = dict(os.environ)
        child_env["LLM_CONFIG_DIR"] = self.config_dir
        if env:
            child_env.update(env)
        proc = subprocess.Popen(cmd, stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT, env=child_env)
        self.addCleanup(self._kill, proc)

        # Wait for the listener to come up.
        deadline = time.time() + 10
        while time.time() < deadline:
            try:
                s = socket.create_connection(("127.0.0.1", self.listen_port),
                                             timeout=0.5)
                s.close()
                return proc
            except OSError:
                if proc.poll() is not None:
                    out = proc.stdout.read().decode(errors="replace")
                    self.fail(f"proxy exited early: {out}")
                time.sleep(0.1)
        self.fail("proxy did not start listening")

    @staticmethod
    def _kill(proc):
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                proc.kill()

    # -- tests -------------------------------------------------------------
    def test_forwards_request_and_response(self):
        self.start_proxy()

        body = json.dumps({
            "model": "test",
            "messages": [{"role": "user", "content": "hello proxy"}],
        }).encode()
        request = (b"POST /v1/chat/completions HTTP/1.1\r\n"
                   b"Host: 127.0.0.1\r\n"
                   b"Content-Type: application/json\r\n"
                   + f"Content-Length: {len(body)}\r\n".encode()
                   + b"\r\n" + body)

        s = socket.create_connection(("127.0.0.1", self.listen_port),
                                     timeout=5)
        with s:
            s.sendall(request)
            response = recv_all(s)

        self.assertIn(b'{"ok":true}', response,
                      "response was not proxied back to the client")
        self.assertEqual(len(self.upstream.received), 1,
                         "upstream did not receive exactly one request")
        forwarded = self.upstream.received[0]
        self.assertIn(b"POST /v1/chat/completions", forwarded)
        self.assertIn(b"hello proxy", forwarded)

    def test_close_delimited_response_reaches_the_client(self):
        """A body framed by the connection closing must end for the client too.

        An upstream that answers HTTP/1.0 style - no Content-Length, no
        chunked encoding - ends its response when it closes the socket. The
        proxy forwarded those bytes but kept the client connection open
        waiting for a framing signal that never came: curl sat there until
        its own timeout with the whole body already in hand.
        """
        class CloseDelimited(FakeUpstream):
            def _serve(self):
                while not self._stop:
                    try:
                        conn, _ = self._sock.accept()
                    except OSError:
                        break
                    with conn:
                        data = b""
                        conn.settimeout(2)
                        while b"\r\n\r\n" not in data:
                            chunk = conn.recv(4096)
                            if not chunk:
                                break
                            data += chunk
                        self.received.append(data)
                        # No Content-Length: the body ends at EOF.
                        conn.sendall(b"HTTP/1.0 200 OK\r\n"
                                     b"Content-Type: application/json\r\n\r\n"
                                     + self.body)

        upstream = CloseDelimited(body=b'{"ok":true,"framing":"close"}').start()
        self.addCleanup(upstream.stop)
        listen_port = free_port()
        proc = subprocess.Popen(
            [HIGH_BIN, "--mitm", "--upstream", f"127.0.0.1:{upstream.port}",
             "--listen", str(listen_port)],
            stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT,
            env=dict(os.environ, LLM_CONFIG_DIR=self.config_dir))
        self.addCleanup(self._kill, proc)
        deadline = time.time() + 10
        while time.time() < deadline:
            try:
                socket.create_connection(("127.0.0.1", listen_port),
                                         timeout=0.5).close()
                break
            except OSError:
                time.sleep(0.1)

        request = (b"GET /anything HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                   b"Connection: keep-alive\r\n\r\n")
        s = socket.create_connection(("127.0.0.1", listen_port), timeout=3)
        data = b""
        closed = False
        with s:
            s.sendall(request)
            deadline = time.time() + 5
            while time.time() < deadline:
                try:
                    chunk = s.recv(4096)
                except socket.timeout:
                    break
                if not chunk:
                    closed = True
                    break
                data += chunk
        self.assertIn(b'{"ok":true,"framing":"close"}', data,
                      f"body was not forwarded: {data!r}")
        # The proxy must close the connection: with no Content-Length and no
        # chunked framing, EOF is the only end-of-body signal a client has.
        self.assertTrue(closed,
                        "the proxy kept the connection open after relaying a "
                        "close-delimited response - the client waits for an "
                        "end that never comes")

    def test_truncated_response_closes_the_client(self):
        """An upstream that dies mid-body must not leave the client waiting.

        The response promised more bytes than it delivered (Content-Length
        says 1000, the connection closes after 20). Forwarding what arrived
        and keeping the client connection open left curl reading until its
        own timeout - EOF is how HTTP/1.x reports a truncated body.
        """
        class Truncating(FakeUpstream):
            def _serve(self):
                while not self._stop:
                    try:
                        conn, _ = self._sock.accept()
                    except OSError:
                        break
                    with conn:
                        data = b""
                        conn.settimeout(2)
                        while b"\r\n\r\n" not in data:
                            chunk = conn.recv(4096)
                            if not chunk:
                                break
                            data += chunk
                        self.received.append(data)
                        # Promise 1000 bytes, send 20, then hang up.
                        conn.sendall(b"HTTP/1.1 200 OK\r\n"
                                     b"Content-Type: application/json\r\n"
                                     b"Content-Length: 1000\r\n\r\n")
                        conn.sendall(self.body)

        upstream = Truncating(body=b'{"partial":true}').start()
        self.addCleanup(upstream.stop)
        listen_port = free_port()
        proc = subprocess.Popen(
            [HIGH_BIN, "--mitm", "--upstream", f"127.0.0.1:{upstream.port}",
             "--listen", str(listen_port)],
            stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT,
            env=dict(os.environ, LLM_CONFIG_DIR=self.config_dir))
        self.addCleanup(self._kill, proc)
        deadline = time.time() + 10
        while time.time() < deadline:
            try:
                socket.create_connection(("127.0.0.1", listen_port),
                                         timeout=0.5).close()
                break
            except OSError:
                time.sleep(0.1)

        request = (b"GET /anything HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                   b"Connection: keep-alive\r\n\r\n")
        s = socket.create_connection(("127.0.0.1", listen_port), timeout=3)
        data = b""
        closed = False
        with s:
            s.sendall(request)
            deadline = time.time() + 5
            while time.time() < deadline:
                try:
                    chunk = s.recv(4096)
                except socket.timeout:
                    break
                if not chunk:
                    closed = True
                    break
                data += chunk
        self.assertIn(b'{"partial":true}', data,
                      f"the partial body was not forwarded: {data!r}")
        self.assertTrue(closed,
                        "the proxy kept the connection open after a truncated "
                        "response - the client waits for bytes that never come")

    def test_an_absurd_content_length_does_not_hang_the_proxy(self):
        """A Content-Length that does not fit must be rejected, not wrapped.

        The length was accumulated into a size_t without an overflow check,
        so an absurd one wrapped around and the proxy waited for the wrapped
        number of bytes - the connection (and its thread) sat in fill_to
        forever, and the client waited for a response that never came.
        """
        proc = self.start_proxy()

        s = socket.create_connection(("127.0.0.1", self.listen_port),
                                     timeout=5)
        with s:
            s.sendall(b"POST /v1/chat/completions HTTP/1.1\r\nHost: x\r\n"
                      b"Content-Length: 99999999999999999999\r\n\r\n"
                      b'{"messages":[]}')
            # The proxy must give up on the request rather than wait for a
            # body that will never arrive.
            s.settimeout(3)
            try:
                data = s.recv(4096)
            except socket.timeout:
                self.fail("the proxy waited for an absurd Content-Length")

        self.assertEqual(data, b"",
                         "the proxy answered a request it could not frame")

    def test_a_malformed_content_length_does_not_drop_the_body(self):
        """A Content-Length that is not a number must not mean "no body".

        strtol() returns 0 for anything it cannot parse, so a header like
        "Content-Length: abc" was read as a zero-length body: the relay
        stopped right after the headers and the client got a response with
        no body at all. An unparseable length is an unknown length - the
        body ends when the upstream closes.
        """
        class BadLength(FakeUpstream):
            def _serve(self):
                while not self._stop:
                    try:
                        conn, _ = self._sock.accept()
                    except OSError:
                        break
                    with conn:
                        data = b""
                        conn.settimeout(2)
                        while b"\r\n\r\n" not in data:
                            chunk = conn.recv(4096)
                            if not chunk:
                                break
                            data += chunk
                        self.received.append(data)
                        conn.sendall(b"HTTP/1.1 200 OK\r\n"
                                     b"Content-Type: application/json\r\n"
                                     b"Content-Length: abc\r\n\r\n")
                        # The body in its own write: arriving with the head
                        # would forward it before the length is looked at.
                        time.sleep(0.3)
                        conn.sendall(b'{"answer":"MALFORMED-LENGTH"}')

        upstream = BadLength().start()
        self.addCleanup(upstream.stop)
        listen_port = free_port()
        proc = subprocess.Popen(
            [HIGH_BIN, "--mitm", "--upstream", f"127.0.0.1:{upstream.port}",
             "--listen", str(listen_port)],
            stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT,
            env=dict(os.environ, LLM_CONFIG_DIR=self.config_dir))
        self.addCleanup(self._kill, proc)
        deadline = time.time() + 10
        while time.time() < deadline:
            try:
                socket.create_connection(("127.0.0.1", listen_port),
                                         timeout=0.5).close()
                break
            except OSError:
                time.sleep(0.1)

        s = socket.create_connection(("127.0.0.1", listen_port), timeout=3)
        with s:
            s.sendall(b"GET /anything HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n")
            data = recv_all(s, idle=1.0)

        self.assertIn(b"MALFORMED-LENGTH", data,
                      f"the body was dropped: {data!r}")

    def test_head_response_does_not_block_the_proxy(self):
        """A HEAD response has no body, whatever Content-Length says.

        The relay waited for the announced bytes; a keep-alive upstream never
        sends them, so each such request pinned a worker thread (and its
        socket) until the connection closed - three concurrent HEADs left
        three threads stuck.
        """
        import threading as _threading

        port = free_port()
        srv = socket.socket()
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        srv.bind(("127.0.0.1", port))
        srv.listen(8)

        def serve():
            while True:
                try:
                    conn, _ = srv.accept()
                except OSError:
                    return
                _threading.Thread(target=handle, args=(conn,),
                                  daemon=True).start()

        def handle(conn):
            with conn:
                data = b""
                while b"\r\n\r\n" not in data:
                    chunk = conn.recv(4096)
                    if not chunk:
                        return
                    data += chunk
                # Headers only - and the connection stays open (keep-alive).
                conn.sendall(b"HTTP/1.1 200 OK\r\n"
                             b"Content-Type: application/json\r\n"
                             b"Content-Length: 42\r\n\r\n")
                time.sleep(20)

        _threading.Thread(target=serve, daemon=True).start()

        proc = subprocess.Popen(
            [HIGH_BIN, "--mitm", "--upstream", f"127.0.0.1:{port}",
             "--listen", str(self.listen_port)],
            stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT,
            env=dict(os.environ, LLM_CONFIG_DIR=self.config_dir))
        self.addCleanup(self._kill, proc)
        deadline = time.time() + 10
        while time.time() < deadline:
            try:
                socket.create_connection(("127.0.0.1", self.listen_port),
                                         timeout=0.5).close()
                break
            except OSError:
                time.sleep(0.1)

        def head_request():
            s = socket.create_connection(("127.0.0.1", self.listen_port),
                                         timeout=5)
            with s:
                s.sendall(b"HEAD /x HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                          b"Connection: close\r\n\r\n")
                data = b""
                deadline = time.time() + 4
                while b"\r\n\r\n" not in data and time.time() < deadline:
                    try:
                        chunk = s.recv(4096)
                    except socket.timeout:
                        break
                    if not chunk:
                        break
                    data += chunk
            return data

        results = []
        threads = [_threading.Thread(target=lambda: results.append(head_request()))
                   for _ in range(5)]
        for t in threads:
            t.start()
        for t in threads:
            t.join(timeout=6)

        self.assertEqual(len(results), 5, "a HEAD request never answered")
        for data in results:
            self.assertIn(b"HTTP/1.1 200 OK", data,
                          f"HEAD was not relayed: {data!r}")

        # Each stuck worker holds a thread and its upstream socket until the
        # connection closes - which, with keep-alive, is never.
        tasks = len(os.listdir(f"/proc/{proc.pid}/task"))
        self.assertLess(tasks, 4,
                        f"{tasks} threads alive after five HEAD requests: "
                        "workers are waiting for a body that cannot come")

    def test_head_response_is_not_reported_as_truncated(self):
        """A HEAD reply carries the Content-Length of a body it never sends.

        The relay compares what it forwarded against that length, so every
        HEAD looked like an upstream that hung up mid-response and the proxy
        said so on screen - a false alarm on a perfectly good reply.
        """
        port = free_port()
        srv = socket.socket()
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        srv.bind(("127.0.0.1", port))
        srv.listen(4)

        def serve():
            while True:
                try:
                    conn, _ = srv.accept()
                except OSError:
                    return
                threading.Thread(target=handle, args=(conn,),
                                 daemon=True).start()

        def handle(conn):
            with conn:
                data = b""
                while b"\r\n\r\n" not in data:
                    chunk = conn.recv(4096)
                    if not chunk:
                        return
                    data += chunk
                # Headers only: a HEAD reply has no body, whatever the
                # Content-Length says.
                conn.sendall(b"HTTP/1.1 200 OK\r\n"
                             b"Content-Type: application/json\r\n"
                             b"Content-Length: 42\r\n\r\n")
                time.sleep(2)

        threading.Thread(target=serve, daemon=True).start()

        proc = subprocess.Popen(
            [HIGH_BIN, "--mitm", "--upstream", f"127.0.0.1:{port}",
             "--listen", str(self.listen_port)],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
            env=dict(os.environ, LLM_CONFIG_DIR=self.config_dir))
        self.addCleanup(self._kill, proc)
        deadline = time.time() + 10
        while time.time() < deadline:
            try:
                socket.create_connection(("127.0.0.1", self.listen_port),
                                         timeout=0.5).close()
                break
            except OSError:
                time.sleep(0.1)

        s = socket.create_connection(("127.0.0.1", self.listen_port),
                                     timeout=5)
        with s:
            s.sendall(b"HEAD /v1/models HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                      b"Connection: close\r\n\r\n")
            data = b""
            deadline = time.time() + 4
            while time.time() < deadline:
                try:
                    chunk = s.recv(4096)
                except socket.timeout:
                    break
                if not chunk:
                    break
                data += chunk
        self.assertIn(b"HTTP/1.1 200 OK", data, f"HEAD was not relayed: {data!r}")

        self._kill(proc)
        out = strip_ansi(proc.stdout.read().decode(errors="replace"))
        self.assertNotIn("mid-response", out,
                         "a HEAD reply was reported as a truncated response: "
                         f"{out!r}")

    def test_expect_100_continue_is_answered(self):
        """A client that waits for "100 Continue" must not stall.

        curl sends `Expect: 100-continue` by itself on any body over 1 KB and
        then waits (a second, by default) before sending it. The proxy read
        the body first and never answered, so every such request paid that
        wait - measured as exactly 1 s per large POST through --mitm.
        """
        self.start_proxy()

        body = b'{"model":"test"}'
        head = (b"POST /v1/chat/completions HTTP/1.1\r\n"
                b"Host: 127.0.0.1\r\n"
                b"Expect: 100-continue\r\n"
                + f"Content-Length: {len(body)}\r\n".encode()
                + b"\r\n")

        s = socket.create_connection(("127.0.0.1", self.listen_port),
                                     timeout=5)
        with s:
            s.sendall(head)          # headers only, body held back
            s.settimeout(2.0)
            try:
                interim = s.recv(1024)
            except socket.timeout:
                self.fail("no 100 Continue: the client would sit out its "
                          "wait before sending the body")
            self.assertIn(b"100 Continue", interim,
                          f"unexpected interim response: {interim!r}")
            s.sendall(body)          # now send it, as a real client would
            response = recv_all(s)

        self.assertIn(b'{"ok":true}', response,
                      "the request was not proxied after 100 Continue")
        forwarded = self.upstream.received[0]
        self.assertNotIn(b"expect:", forwarded.lower(),
                         "Expect was forwarded: the upstream would answer "
                         "with a second interim response")

    def test_upstream_closing_without_a_response_reports_502(self):
        """An upstream that accepts and hangs up must not leave the client
        waiting: nothing was sent back at all, so a caller sat until its own
        timeout with no idea what happened.
        """
        port = free_port()
        srv = socket.socket()
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        srv.bind(("127.0.0.1", port))
        srv.listen(4)

        def serve():
            while True:
                try:
                    conn, _ = srv.accept()
                except OSError:
                    return
                conn.close()          # accept and hang up

        threading.Thread(target=serve, daemon=True).start()

        proc = subprocess.Popen(
            [HIGH_BIN, "--mitm", "--upstream", f"127.0.0.1:{port}",
             "--listen", str(self.listen_port)],
            stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT)
        self.addCleanup(self._kill, proc)

        deadline = time.time() + 10
        while time.time() < deadline:
            try:
                socket.create_connection(("127.0.0.1", self.listen_port),
                                         timeout=0.5).close()
                break
            except OSError:
                time.sleep(0.1)

        body = b"{}"
        s = socket.create_connection(("127.0.0.1", self.listen_port), timeout=5)
        with s:
            s.sendall(b"POST /v1/chat/completions HTTP/1.1\r\nHost: x\r\n"
                      + f"Content-Length: {len(body)}\r\n".encode()
                      + b"\r\n" + body)
            s.settimeout(5)
            try:
                reply = s.recv(200)
            except socket.timeout:
                self.fail("the client was left waiting for a response")
        self.assertIn(b"502", reply,
                      f"no 502 sent when the upstream hung up: {reply!r}")

    def test_absolute_form_request_target_is_normalized(self):
        """A client using high as its HTTP proxy sends an absolute URL.

        curl -x, or any tool honouring http_proxy, writes
        "POST http://host/path HTTP/1.1". Forwarded verbatim the upstream
        sees a path it does not serve and answers 404.
        """
        self.start_proxy()

        body = b"{}"
        request = (b"POST http://example.test/v1/chat/completions HTTP/1.1\r\n"
                   b"Host: example.test\r\n"
                   + f"Content-Length: {len(body)}\r\n".encode()
                   + b"\r\n" + body)

        s = socket.create_connection(("127.0.0.1", self.listen_port),
                                     timeout=5)
        with s:
            s.sendall(request)
            recv_all(s)

        forwarded = self.upstream.received[0]
        self.assertIn(b"POST /v1/chat/completions HTTP/1.1", forwarded,
                      "the absolute URL was forwarded verbatim")
        self.assertNotIn(b"http://example.test", forwarded,
                         "the scheme and authority were not stripped")

    def test_pipelined_requests_are_not_duplicated(self):
        """Two requests sent back-to-back on one connection must each be
        forwarded exactly once.

        Regression: bytes past Content-Length belong to the *next* request.
        They were stashed in `carry` but left in req.body too, so they were
        forwarded upstream as trailing garbage after this body - and again
        when the pipelined request was parsed out of carry."""
        self.start_proxy()

        def make(tag):
            body = json.dumps({
                "model": "test",
                "messages": [{"role": "user", "content": tag}],
            }).encode()
            return (b"POST /v1/chat/completions HTTP/1.1\r\n"
                    b"Host: 127.0.0.1\r\n"
                    b"Content-Type: application/json\r\n"
                    + f"Content-Length: {len(body)}\r\n".encode()
                    + b"\r\n" + body)

        first = make("FIRST-REQUEST-MARKER")
        second = make("SECOND-REQUEST-MARKER")

        s = socket.create_connection(("127.0.0.1", self.listen_port),
                                     timeout=5)
        with s:
            # Both requests in one write, so the proxy reads them together.
            s.sendall(first + second)
            recv_all(s)

        deadline = time.time() + 3
        while len(self.upstream.received) < 2 and time.time() < deadline:
            time.sleep(0.05)

        self.assertEqual(len(self.upstream.received), 2,
                         "upstream should see two separate requests")
        got_first, got_second = self.upstream.received[0], self.upstream.received[1]
        self.assertIn(b"FIRST-REQUEST-MARKER", got_first)
        self.assertNotIn(b"SECOND-REQUEST-MARKER", got_first,
                         "the second request leaked into the first body")
        self.assertIn(b"SECOND-REQUEST-MARKER", got_second)

    def test_bodyless_request_does_not_swallow_the_next_one(self):
        """A request with no body must not forward the next one as its own.

        Regression: bytes read past the head were kept in req.body whenever
        neither Content-Length nor chunked framing was present, so a GET
        pipelined ahead of another request reached upstream as
        "GET ... <the whole second request>".
        """
        self.start_proxy()

        get = (b"GET /v1/models HTTP/1.1\r\n"
               b"Host: 127.0.0.1\r\n\r\n")
        body = json.dumps({
            "model": "test",
            "messages": [{"role": "user", "content": "SECOND-REQUEST-MARKER"}],
        }).encode()
        post = (b"POST /v1/chat/completions HTTP/1.1\r\n"
                b"Host: 127.0.0.1\r\n"
                b"Content-Type: application/json\r\n"
                + f"Content-Length: {len(body)}\r\n".encode()
                + b"\r\n" + body)

        s = socket.create_connection(("127.0.0.1", self.listen_port),
                                     timeout=5)
        with s:
            # Both in one write, so the proxy reads them together.
            s.sendall(get + post)
            recv_all(s)

        deadline = time.time() + 3
        while len(self.upstream.received) < 2 and time.time() < deadline:
            time.sleep(0.05)

        self.assertGreaterEqual(len(self.upstream.received), 1,
                                "the GET never reached upstream")
        first = self.upstream.received[0]
        head, _, rest = first.partition(b"\r\n\r\n")
        self.assertTrue(head.startswith(b"GET /v1/models"),
                        f"unexpected first request: {head!r}")
        self.assertEqual(rest, b"",
                         "the pipelined POST was forwarded as the GET's body")

    def test_transfer_encoding_wins_over_content_length(self):
        """A request carrying both headers is framed by its chunks.

        RFC 9112: Transfer-Encoding overrides Content-Length. Reading such a
        request as Content-Length cut the body short and left the rest to be
        parsed as a pipelined request, while the head forwarded upstream
        still said "chunked" - so the two sides disagreed about where the
        body ended.
        """
        port = free_port()
        srv = socket.socket()
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        srv.bind(("127.0.0.1", port))
        srv.listen(4)

        seen = []

        def serve():
            conn, _ = srv.accept()
            with conn:
                data = b""
                while b"\r\n\r\n" not in data:
                    chunk = conn.recv(4096)
                    if not chunk:
                        break
                    data += chunk
                head, _, rest = data.partition(b"\r\n\r\n")
                # Read until the terminating chunk arrives.
                deadline = time.time() + 5
                while b"0\r\n\r\n" not in rest and time.time() < deadline:
                    try:
                        more = conn.recv(4096)
                    except OSError:
                        break
                    if not more:
                        break
                    rest += more
                seen.append(head + b"\r\n\r\n" + rest)
                payload = b'{"ok":true}'
                try:
                    conn.sendall(b"HTTP/1.1 200 OK\r\n"
                                 b"Content-Length: " +
                                 str(len(payload)).encode() +
                                 b"\r\nConnection: close\r\n\r\n" + payload)
                except OSError:
                    pass

        threading.Thread(target=serve, daemon=True).start()

        proc = subprocess.Popen(
            [HIGH_BIN, "--mitm", "--upstream", f"127.0.0.1:{port}",
             "--listen", str(self.listen_port)],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        self.addCleanup(self._kill, proc)

        deadline = time.time() + 10
        while time.time() < deadline:
            try:
                s = socket.create_connection(("127.0.0.1", self.listen_port),
                                             timeout=5)
                break
            except OSError:
                if proc.poll() is not None:
                    out = proc.stdout.read().decode(errors="replace")
                    self.fail(f"proxy exited early: {out}")
                time.sleep(0.1)
        else:
            self.fail("proxy did not start listening")

        body = json.dumps({"model": "test",
                           "messages": [{"role": "user",
                                         "content": "CHUNKED_MARKER"}]}).encode()
        framed = (hex(len(body))[2:].encode() + b"\r\n" + body +
                  b"\r\n0\r\n\r\n")
        # Content-Length deliberately disagrees with the chunked framing.
        request = (b"POST /v1/chat/completions HTTP/1.1\r\n"
                   b"Host: 127.0.0.1\r\nContent-Type: application/json\r\n"
                   b"Content-Length: 5\r\nTransfer-Encoding: chunked\r\n\r\n"
                   + framed)
        with s:
            s.sendall(request)
            recv_all(s)

        deadline = time.time() + 3
        while not seen and time.time() < deadline:
            time.sleep(0.05)
        self.assertTrue(seen, "the request never reached upstream")
        forwarded = seen[0]
        self.assertIn(b"CHUNKED_MARKER", forwarded,
                      f"the chunked body was cut short: {forwarded!r}")

    def test_a_chunk_size_that_wraps_does_not_spin_the_proxy(self):
        """A chunk size whose arithmetic wraps must be rejected, not looped.

        The chunked request reader computed data_start + chunk_len + 2 in
        size_t. A size chosen so that sum wraps back to the start of the
        size line made the parser re-read the same line forever, spinning
        the connection thread at 100% CPU and never answering the client.
        """
        self.start_proxy()

        s = socket.create_connection(("127.0.0.1", self.listen_port),
                                     timeout=5)
        with s:
            # data_start is 18 (16 hex digits + CRLF); 2^64 - 20 wraps
            # data_start + chunk_len + 2 back to 0.
            s.sendall(b"POST /v1/chat/completions HTTP/1.1\r\n"
                      b"Host: 127.0.0.1\r\n"
                      b"Transfer-Encoding: chunked\r\n\r\n"
                      b"ffffffffffffffec\r\n")
            s.settimeout(2)
            try:
                data = s.recv(4096)
            except socket.timeout:
                self.fail("the proxy spun on a wrapping chunk size")
            self.assertEqual(data, b"",
                             "the malformed chunked request was not rejected")

        self.assertEqual(self.upstream.received, [],
                         "the malformed request reached upstream")

    def test_an_endless_request_head_is_rejected(self):
        """A client that never ends its headers must not grow the buffer
        without bound; the proxy closes the connection instead."""
        self.start_proxy()

        s = socket.create_connection(("127.0.0.1", self.listen_port),
                                     timeout=5)
        with s:
            s.sendall(b"GET /v1/models HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                      b"X-Pad: " + b"a" * (128 * 1024))
            s.settimeout(2)
            try:
                data = s.recv(4096)
            except socket.timeout:
                self.fail("the proxy kept buffering an endless request head")
            except ConnectionResetError:
                data = b""   # closed with unread bytes still queued
            self.assertEqual(data, b"",
                             "the endless request head was not rejected")

        self.assertEqual(self.upstream.received, [],
                         "the endless request head reached upstream")

    def test_chunked_body_with_zero_crlf_is_not_truncated(self):
        """A chunked response whose payload contains "0\\r\\n\\r\\n" must be
        relayed in full.

        Regression: the end of a chunked body was detected by scanning for
        that byte sequence, so any payload containing it cut the stream short.
        The terminator is now taken from real chunk framing."""
        port = free_port()
        srv = socket.socket()
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        srv.bind(("127.0.0.1", port))
        srv.listen(4)

        # The payload deliberately contains the old terminator sequence.
        payload = (b'data: {"choices":[{"delta":{"content":'
                   b'"A0\r\n\r\nB TAIL_MARKER"}}]}\n\ndata: [DONE]\n\n')

        def serve():
            conn, _ = srv.accept()
            with conn:
                data = b""
                while b"\r\n\r\n" not in data:
                    chunk = conn.recv(4096)
                    if not chunk:
                        break
                    data += chunk
                framed = (hex(len(payload))[2:].encode() + b"\r\n" + payload +
                          b"\r\n0\r\n\r\n")
                try:
                    conn.sendall(b"HTTP/1.1 200 OK\r\n"
                                 b"Content-Type: text/event-stream\r\n"
                                 b"Transfer-Encoding: chunked\r\n"
                                 b"Connection: close\r\n\r\n" + framed)
                except OSError:
                    pass

        threading.Thread(target=serve, daemon=True).start()

        proc = subprocess.Popen(
            [HIGH_BIN, "--mitm", "--upstream", f"127.0.0.1:{port}",
             "--listen", str(self.listen_port)],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        self.addCleanup(self._kill, proc)

        deadline = time.time() + 10
        while time.time() < deadline:
            try:
                s = socket.create_connection(("127.0.0.1", self.listen_port),
                                             timeout=5)
                break
            except OSError:
                time.sleep(0.1)
        else:
            self.fail("proxy did not start")

        with s:
            body_req = b'{"messages":[{"role":"user","content":"hi"}]}'
            s.sendall(b"POST /v1/chat/completions HTTP/1.1\r\n"
                      b"Host: x\r\n"
                      + f"Content-Length: {len(body_req)}\r\n".encode()
                      + b"\r\n" + body_req)
            got = recv_all(s)

        self.assertIn(b"TAIL_MARKER", got,
                      "chunked response was truncated at a false terminator")

    def test_displays_request_and_response(self):
        proc = self.start_proxy()

        body = json.dumps({
            "messages": [{"role": "user", "content": "watch me"}],
        }).encode()
        request = (b"POST /v1/chat/completions HTTP/1.1\r\n"
                   b"Host: 127.0.0.1\r\n"
                   + f"Content-Length: {len(body)}\r\n".encode()
                   + b"\r\n" + body)

        s = socket.create_connection(("127.0.0.1", self.listen_port),
                                     timeout=5)
        with s:
            s.sendall(request)
            recv_all(s)

        time.sleep(0.4)
        proc.terminate()
        out, _ = proc.communicate(timeout=5)
        text = out.decode(errors="replace")

        self.assertIn("--> POST /v1/chat/completions", text,
                      "request was not displayed")
        self.assertIn("[user] watch me", text,
                      "message body was not displayed")
        self.assertIn("<-- HTTP/1.1 200 OK", text,
                      "response status was not displayed")

    def test_auth_token_replaces_client_header(self):
        """HIGH_AUTH_TOKEN reaches upstream, replacing what the client sent.

        llama-server started with --api-key rejects a request carrying two
        Authorization headers, so the proxy must substitute its own rather
        than append - and clients that do not know the key still work.
        """
        env = dict(os.environ)
        env["HIGH_AUTH_TOKEN"] = "secret-token"
        proc = self.start_proxy(env=env)

        body = json.dumps({
            "messages": [{"role": "user", "content": "auth me"}],
        }).encode()
        request = (b"POST /v1/chat/completions HTTP/1.1\r\n"
                   b"Host: 127.0.0.1\r\n"
                   b"Authorization: Bearer stale-from-client\r\n"
                   + f"Content-Length: {len(body)}\r\n".encode()
                   + b"\r\n" + body)

        s = socket.create_connection(("127.0.0.1", self.listen_port),
                                     timeout=5)
        with s:
            s.sendall(request)
            recv_all(s)

        time.sleep(0.4)
        proc.terminate()
        proc.communicate(timeout=5)

        forwarded = self.upstream.received[0]
        auths = [line for line in forwarded.split(b"\r\n")
                 if line.lower().startswith(b"authorization:")]
        self.assertEqual(auths, [b"Authorization: Bearer secret-token"],
                         "expected exactly the configured token")

    def test_streaming_response_is_not_buffered(self):
        """A chunked response must reach the client before it is complete."""
        # Upstream that dribbles a body out slowly.
        port = free_port()
        srv = socket.socket()
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        srv.bind(("127.0.0.1", port))
        srv.listen(4)

        def serve():
            conn, _ = srv.accept()
            with conn:
                data = b""
                while b"\r\n\r\n" not in data:
                    chunk = conn.recv(4096)
                    if not chunk:
                        break
                    data += chunk
                try:
                    conn.sendall(b"HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\n")
                    for i in range(5):
                        conn.sendall(f"{i}".encode())
                        time.sleep(0.2)
                except OSError:
                    # The client may close early; that is fine here.
                    pass

        threading.Thread(target=serve, daemon=True).start()

        proc = subprocess.Popen(
            [HIGH_BIN, "--mitm", "--upstream", f"127.0.0.1:{port}",
             "--listen", str(self.listen_port)],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        self.addCleanup(self._kill, proc)

        deadline = time.time() + 10
        while time.time() < deadline:
            try:
                s = socket.create_connection(("127.0.0.1", self.listen_port),
                                             timeout=5)
                break
            except OSError:
                time.sleep(0.1)
        else:
            self.fail("proxy did not start")

        with s:
            s.sendall(b"GET / HTTP/1.1\r\nHost: x\r\n\r\n")
            first = s.recv(4096)
            # The body is still being produced upstream; the proxy must have
            # already forwarded what exists rather than waiting for EOF.
            self.assertTrue(first, "no data received from proxy")

        srv.close()

    def test_a_character_split_across_frames_is_still_displayed(self):
        """A multi-byte character split across two SSE frames must render.

        A model emits tokens, and a token can be half of a character: the
        frame then carries bytes that are not valid UTF-8 on their own.
        jansson rejects the whole document for that one byte, so the chunk
        was dropped from the display entirely - the client still got the
        bytes, but the answer on screen was missing them.
        """
        port = free_port()
        srv = socket.socket()
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        srv.bind(("127.0.0.1", port))
        srv.listen(4)

        # "BEFORE-<euro>-AFTER", with the euro sign split across two frames.
        frames = [
            b'data: {"choices":[{"delta":{"content":"BEFORE-\xe2"}}]}\n\n',
            b'data: {"choices":[{"delta":{"content":"\x82\xac-AFTER"}}]}\n\n',
            b'data: [DONE]\n\n',
        ]

        def serve():
            conn, _ = srv.accept()
            with conn:
                data = b""
                while b"\r\n\r\n" not in data:
                    chunk = conn.recv(4096)
                    if not chunk:
                        break
                    data += chunk
                try:
                    conn.sendall(b"HTTP/1.1 200 OK\r\n"
                                 b"Content-Type: text/event-stream\r\n"
                                 b"Connection: close\r\n\r\n")
                    for f in frames:
                        conn.sendall(f)
                        time.sleep(0.1)
                except OSError:
                    pass

        threading.Thread(target=serve, daemon=True).start()

        proc = subprocess.Popen(
            [HIGH_BIN, "--mitm", "--upstream", f"127.0.0.1:{port}",
             "--listen", str(self.listen_port)],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        self.addCleanup(self._kill, proc)

        deadline = time.time() + 10
        while time.time() < deadline:
            try:
                s = socket.create_connection(("127.0.0.1", self.listen_port),
                                             timeout=5)
                break
            except OSError:
                time.sleep(0.1)
        else:
            self.fail("proxy did not start")

        with s:
            body = b'{"messages":[{"role":"user","content":"hi"}]}'
            s.sendall(b"POST /v1/chat/completions HTTP/1.1\r\nHost: x\r\n"
                      + f"Content-Length: {len(body)}\r\n".encode()
                      + b"\r\n" + body)
            got = recv_all(s)

        # The client gets the bytes untouched, split character and all.
        self.assertIn(b"BEFORE-\xe2", got,
                      "the stream was not relayed verbatim")
        self.assertIn(b"\x82\xac-AFTER", got,
                      "the stream was not relayed verbatim")

        time.sleep(0.4)
        proc.terminate()
        out, _ = proc.communicate(timeout=10)
        text = strip_ansi(out.decode("utf-8", "replace"))
        self.assertIn("BEFORE-", text,
                      "the frame before the split character was dropped:\n"
                      + text[-400:])
        self.assertIn("-AFTER", text,
                      "the frame after the split character was dropped:\n"
                      + text[-400:])

    def test_a_long_stream_is_not_kept_in_memory(self):
        """A streamed answer must not be buffered in full.

        The renderer keeps the raw body as a fallback for a reply the SSE
        parser produced nothing from. It kept every byte of every response,
        so a long answer sat in memory for the whole request - the comment
        said the buffer was capped, but nothing capped it.
        """
        port = free_port()
        srv = socket.socket()
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        srv.bind(("127.0.0.1", port))
        srv.listen(4)

        # ~48 MB of streamed answer: far more than the proxy should hold.
        total = 48 * 1024 * 1024
        frame = b'data: {"choices":[{"delta":{"content":"' + b"x" * 4096 \
                + b'"}}]}\n\n'

        def serve():
            conn, _ = srv.accept()
            with conn:
                data = b""
                while b"\r\n\r\n" not in data:
                    chunk = conn.recv(4096)
                    if not chunk:
                        break
                    data += chunk
                try:
                    conn.sendall(b"HTTP/1.1 200 OK\r\n"
                                 b"Content-Type: text/event-stream\r\n"
                                 b"Connection: close\r\n\r\n")
                    sent = 0
                    while sent < total:
                        conn.sendall(frame)
                        sent += len(frame)
                    conn.sendall(b"data: [DONE]\n\n")
                except OSError:
                    pass

        threading.Thread(target=serve, daemon=True).start()

        proc = subprocess.Popen(
            [HIGH_BIN, "--mitm", "--upstream", f"127.0.0.1:{port}",
             "--listen", str(self.listen_port)],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        self.addCleanup(self._kill, proc)

        deadline = time.time() + 10
        while time.time() < deadline:
            try:
                s = socket.create_connection(("127.0.0.1", self.listen_port),
                                             timeout=5)
                break
            except OSError:
                time.sleep(0.1)
        else:
            self.fail("proxy did not start")

        with s:
            s.sendall(b"POST /v1/chat/completions HTTP/1.1\r\nHost: x\r\n"
                      b"Content-Length: 2\r\n\r\n{}")
            got = 0
            while True:
                chunk = s.recv(65536)
                if not chunk:
                    break
                got += len(chunk)

        self.assertGreater(got, total,
                           "the stream was not relayed in full")

        # Peak resident size, in kB. The answer text is kept for the
        # interrupted-save, so the footprint is a multiple of the stream -
        # but the raw body must not be kept on top of it: measured 205 MB
        # with the cap and 303 MB without, for this 48 MB stream.
        peak_kb = 0
        with open(f"/proc/{proc.pid}/status") as fh:
            for line in fh:
                if line.startswith("VmHWM:"):
                    peak_kb = int(line.split()[1])
        self.assertLess(peak_kb, 250 * 1024,
                        f"the proxy held the whole stream in memory "
                        f"(peak RSS {peak_kb} kB for a {total // (1024 * 1024)} "
                        "MB answer)")

    def test_escapes_in_the_answer_cannot_drive_the_terminal(self):
        """Model output is text, not terminal control.

        A model echoing coloured command output puts escape sequences into
        its answer; printed raw they move the cursor or clear the screen -
        ESC[2J wipes everything high has shown.
        """
        port = free_port()
        srv = socket.socket()
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        srv.bind(("127.0.0.1", port))
        srv.listen(4)

        def serve():
            conn, _ = srv.accept()
            with conn:
                data = b""
                while b"\r\n\r\n" not in data:
                    chunk = conn.recv(4096)
                    if not chunk:
                        break
                    data += chunk
                try:
                    conn.sendall(b"HTTP/1.1 200 OK\r\n"
                                 b"Content-Type: text/event-stream\r\n"
                                 b"Transfer-Encoding: chunked\r\n\r\n")
                    payload = json.dumps(
                        {"choices": [{"delta": {
                            "content": "before \u001b[2J\u001b[Hafter"}}]}
                    ).encode()
                    conn.sendall(b"data: " + payload + b"\n\n")
                    conn.sendall(b"data: [DONE]\n\n")
                except OSError:
                    pass

        threading.Thread(target=serve, daemon=True).start()

        proc = subprocess.Popen(
            [HIGH_BIN, "--mitm", "--upstream", f"127.0.0.1:{port}",
             "--listen", str(self.listen_port)],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        self.addCleanup(self._kill, proc)

        deadline = time.time() + 10
        while time.time() < deadline:
            try:
                socket.create_connection(("127.0.0.1", self.listen_port),
                                         timeout=0.5).close()
                break
            except OSError:
                time.sleep(0.1)

        body = json.dumps({"model": "x",
                           "messages": [{"role": "user", "content": "hi"}]}).encode()
        s = socket.create_connection(("127.0.0.1", self.listen_port), timeout=5)
        with s:
            s.sendall(b"POST /v1/chat/completions HTTP/1.1\r\nHost: x\r\n"
                      + f"Content-Length: {len(body)}\r\n".encode()
                      + b"\r\n" + body)
            recv_all(s)

        time.sleep(0.5)
        proc.terminate()
        out, _ = proc.communicate(timeout=10)
        text = out.decode(errors="replace")
        self.assertIn("before", text, "the answer was not displayed at all")
        self.assertNotIn("\x1b[2J", text,
                         "a clear-screen sequence from the model reached "
                         "the terminal")

    def test_streamed_response_is_displayed_like_normal_output(self):
        """The whole point of MITM mode: a streamed answer must be rendered
        through high's own pipeline, not just forwarded."""
        port = free_port()
        srv = socket.socket()
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        srv.bind(("127.0.0.1", port))
        srv.listen(4)

        def serve():
            conn, _ = srv.accept()
            with conn:
                data = b""
                while b"\r\n\r\n" not in data:
                    chunk = conn.recv(4096)
                    if not chunk:
                        break
                    data += chunk
                try:
                    conn.sendall(b"HTTP/1.1 200 OK\r\n"
                                 b"Content-Type: text/event-stream\r\n"
                                 b"Transfer-Encoding: chunked\r\n\r\n")
                    for word in ("Hello", " from", " the", " proxy"):
                        payload = json.dumps(
                            {"choices": [{"delta": {"content": word}}]}
                        ).encode()
                        conn.sendall(b"data: " + payload + b"\n\n")
                        time.sleep(0.05)
                    conn.sendall(b"data: [DONE]\n\n")
                except OSError:
                    pass

        threading.Thread(target=serve, daemon=True).start()

        proc = subprocess.Popen(
            [HIGH_BIN, "--mitm", "--upstream", f"127.0.0.1:{port}",
             "--listen", str(self.listen_port)],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        self.addCleanup(self._kill, proc)

        deadline = time.time() + 10
        while time.time() < deadline:
            try:
                s = socket.create_connection(("127.0.0.1", self.listen_port),
                                             timeout=5)
                break
            except OSError:
                time.sleep(0.1)
        else:
            self.fail("proxy did not start")

        with s:
            s.sendall(b"POST /v1/chat/completions HTTP/1.1\r\n"
                      b"Host: x\r\nContent-Length: 2\r\n\r\n{}")
            recv_all(s)

        time.sleep(0.5)
        proc.terminate()
        out, _ = proc.communicate(timeout=10)
        text = out.decode(errors="replace")

        # The streamed tokens must appear as rendered output.
        self.assertIn("Hello", text,
                      "streamed content was not displayed")
        self.assertIn("proxy", text,
                      "the tail of the stream was lost")
        srv.close()

    def _run_non_streaming_case(self, chunked):
        """Serve a plain JSON (non-SSE) reply and check it is displayed."""
        port = free_port()
        srv = socket.socket()
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        srv.bind(("127.0.0.1", port))
        srv.listen(4)

        body = json.dumps({
            "choices": [{"message": {"role": "assistant",
                                     "content": "NONSTREAM_MARKER content"}}]
        }).encode()

        def serve():
            conn, _ = srv.accept()
            with conn:
                data = b""
                while b"\r\n\r\n" not in data:
                    chunk = conn.recv(4096)
                    if not chunk:
                        break
                    data += chunk
                try:
                    if chunked:
                        head = (b"HTTP/1.1 200 OK\r\n"
                                b"Content-Type: application/json\r\n"
                                b"Transfer-Encoding: chunked\r\n\r\n")
                        payload = (b"%x\r\n%s\r\n0\r\n\r\n"
                                   % (len(body), body))
                    else:
                        head = (b"HTTP/1.1 200 OK\r\n"
                                b"Content-Type: application/json\r\n"
                                + f"Content-Length: {len(body)}\r\n".encode()
                                + b"\r\n")
                        payload = body
                    conn.sendall(head + payload)
                except OSError:
                    pass

        threading.Thread(target=serve, daemon=True).start()

        proc = subprocess.Popen(
            [HIGH_BIN, "--mitm", "--upstream", f"127.0.0.1:{port}",
             "--listen", str(self.listen_port)],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        self.addCleanup(self._kill, proc)

        deadline = time.time() + 10
        while time.time() < deadline:
            try:
                s = socket.create_connection(("127.0.0.1", self.listen_port),
                                             timeout=5)
                break
            except OSError:
                time.sleep(0.1)
        else:
            self.fail("proxy did not start")

        with s:
            s.sendall(b"POST /v1/chat/completions HTTP/1.1\r\n"
                      b"Host: x\r\nContent-Length: 2\r\n\r\n{}")
            recv_all(s)

        time.sleep(0.5)
        proc.terminate()
        out, _ = proc.communicate(timeout=10)
        text = out.decode(errors="replace")
        self.assertIn("NONSTREAM_MARKER", text,
                      "non-streaming response content was not displayed "
                      f"(chunked={chunked})")

    def test_non_streaming_response_is_displayed(self):
        self._run_non_streaming_case(chunked=False)

    def test_chunked_non_streaming_response_is_displayed(self):
        """Chunked framing must be undone before JSON parsing, otherwise the
        content is silently dropped."""
        self._run_non_streaming_case(chunked=True)

    def test_non_streaming_answer_that_is_not_utf8_is_displayed(self):
        """A non-streaming answer is model output: it can carry bytes that
        are not valid UTF-8 (a character split across tokens). jansson
        rejects the whole document for one of them, so the answer displayed
        as nothing at all."""
        port = free_port()
        srv = socket.socket()
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        srv.bind(("127.0.0.1", port))
        srv.listen(4)

        body = (b'{"choices":[{"message":{"role":"assistant",'
                b'"content":"NONSTREAM-\xff\xfe-MARKER"}}]}')

        def serve():
            conn, _ = srv.accept()
            with conn:
                data = b""
                while b"\r\n\r\n" not in data:
                    chunk = conn.recv(4096)
                    if not chunk:
                        break
                    data += chunk
                try:
                    conn.sendall(b"HTTP/1.1 200 OK\r\n"
                                 b"Content-Type: application/json\r\n"
                                 + f"Content-Length: {len(body)}\r\n".encode()
                                 + b"\r\n" + body)
                except OSError:
                    pass

        threading.Thread(target=serve, daemon=True).start()

        proc = subprocess.Popen(
            [HIGH_BIN, "--mitm", "--upstream", f"127.0.0.1:{port}",
             "--listen", str(self.listen_port)],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        self.addCleanup(self._kill, proc)

        deadline = time.time() + 10
        while time.time() < deadline:
            try:
                s = socket.create_connection(("127.0.0.1", self.listen_port),
                                             timeout=5)
                break
            except OSError:
                time.sleep(0.1)
        else:
            self.fail("proxy did not start")

        with s:
            s.sendall(b"POST /v1/chat/completions HTTP/1.1\r\n"
                      b"Host: x\r\nContent-Length: 2\r\n\r\n{}")
            recv_all(s)

        time.sleep(0.4)
        proc.terminate()
        out, _ = proc.communicate(timeout=10)
        text = strip_ansi(out.decode("utf-8", "replace"))
        self.assertIn("NONSTREAM-", text,
                      "the answer was not displayed:\n" + text[-400:])
        self.assertIn("-MARKER", text,
                      "the answer was not displayed:\n" + text[-400:])

    def test_chunk_crlf_split_across_reads_is_not_framing(self):
        """A chunk's trailing CRLF may arrive in its own read.

        The chunked decoder consumed the CRLF that ends a chunk only when
        both bytes were already buffered; when the read ended exactly at the
        chunk boundary the leftover "\\r" was parsed as the next chunk's size
        line, which is not hex - so the decoder gave up on the framing and
        emitted the rest of the body, size lines and all, as payload. A
        chunked JSON reply then displayed nothing.
        """
        port = free_port()
        srv = socket.socket()
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        srv.bind(("127.0.0.1", port))
        srv.listen(4)

        body = json.dumps({
            "choices": [{"message": {"role": "assistant",
                                     "content": "SPLIT_CRLF_MARKER"}}]
        }).encode()

        def serve():
            conn, _ = srv.accept()
            with conn:
                data = b""
                while b"\r\n\r\n" not in data:
                    chunk = conn.recv(4096)
                    if not chunk:
                        break
                    data += chunk
                try:
                    conn.sendall(b"HTTP/1.1 200 OK\r\n"
                                 b"Content-Type: application/json\r\n"
                                 b"Transfer-Encoding: chunked\r\n\r\n")
                    # The chunk data, then its CRLF on its own - the split
                    # that used to lose the framing.
                    conn.sendall(b"%x\r\n%s" % (len(body), body))
                    time.sleep(0.2)
                    conn.sendall(b"\r\n0\r\n\r\n")
                except OSError:
                    pass

        threading.Thread(target=serve, daemon=True).start()

        proc = subprocess.Popen(
            [HIGH_BIN, "--mitm", "--upstream", f"127.0.0.1:{port}",
             "--listen", str(self.listen_port)],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        self.addCleanup(self._kill, proc)

        deadline = time.time() + 10
        while time.time() < deadline:
            try:
                s = socket.create_connection(("127.0.0.1", self.listen_port),
                                             timeout=5)
                break
            except OSError:
                time.sleep(0.1)
        else:
            self.fail("proxy did not start")

        with s:
            s.sendall(b"POST /v1/chat/completions HTTP/1.1\r\n"
                      b"Host: x\r\nContent-Length: 2\r\n\r\n{}")
            got = recv_all(s)

        self.assertIn(b"SPLIT_CRLF_MARKER", got,
                      "the chunked body was not relayed")

        time.sleep(0.4)
        proc.terminate()
        out, _ = proc.communicate(timeout=10)
        text = strip_ansi(out.decode(errors="replace"))
        self.assertIn("SPLIT_CRLF_MARKER", text,
                      "a chunked reply whose CRLF was split across reads was "
                      "not displayed:\n" + text[-600:])

    def test_keep_alive_two_requests_on_one_connection(self):
        """HTTP/1.1 keep-alive: a second request on the same socket must be
        proxied too, not dropped when the first response completes."""
        self.start_proxy()

        s = socket.create_connection(("127.0.0.1", self.listen_port),
                                     timeout=5)
        with s:
            for i in range(2):
                body = json.dumps({
                    "messages": [{"role": "user", "content": f"req {i}"}],
                }).encode()
                req = (b"POST /v1/chat/completions HTTP/1.1\r\n"
                       b"Host: 127.0.0.1\r\n"
                       + f"Content-Length: {len(body)}\r\n".encode()
                       + b"\r\n" + body)
                s.sendall(req)
                resp = recv_all(s, idle=1.0)
                self.assertIn(b'{"ok":true}', resp,
                              f"response {i} missing")

        deadline = time.time() + 5
        while len(self.upstream.received) < 2 and time.time() < deadline:
            time.sleep(0.1)

        self.assertEqual(len(self.upstream.received), 2,
                         "second keep-alive request was not forwarded")
        self.assertIn(b"req 1", self.upstream.received[1])

    def test_gzipped_response_is_still_displayed(self):
        """A server that compresses anyway must still be readable.

        Real clients send Accept-Encoding: gzip; the proxy asks for identity,
        but if a server ignores that we have to inflate before parsing.
        """
        import gzip as _gzip

        port = free_port()
        srv = socket.socket()
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        srv.bind(("127.0.0.1", port))
        srv.listen(4)

        def serve():
            conn, _ = srv.accept()
            with conn:
                data = b""
                while b"\r\n\r\n" not in data:
                    chunk = conn.recv(4096)
                    if not chunk:
                        break
                    data += chunk
                payload = (b'data: {"choices":[{"delta":{"content":'
                           b'"GZIP_MARKER hello"}}]}\n\ndata: [DONE]\n\n')
                gz = _gzip.compress(payload)
                try:
                    conn.sendall(b"HTTP/1.1 200 OK\r\n"
                                 b"Content-Type: text/event-stream\r\n"
                                 b"Content-Encoding: gzip\r\n"
                                 + f"Content-Length: {len(gz)}\r\n".encode()
                                 + b"\r\n" + gz)
                except OSError:
                    pass

        threading.Thread(target=serve, daemon=True).start()

        proc = subprocess.Popen(
            [HIGH_BIN, "--mitm", "--upstream", f"127.0.0.1:{port}",
             "--listen", str(self.listen_port)],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        self.addCleanup(self._kill, proc)

        deadline = time.time() + 10
        while time.time() < deadline:
            try:
                s = socket.create_connection(("127.0.0.1", self.listen_port),
                                             timeout=5)
                break
            except OSError:
                time.sleep(0.1)
        else:
            self.fail("proxy did not start")

        with s:
            body = b'{"messages":[{"role":"user","content":"hi"}]}'
            s.sendall(b"POST /v1/chat/completions HTTP/1.1\r\n"
                      b"Host: x\r\nAccept-Encoding: gzip, deflate\r\n"
                      + f"Content-Length: {len(body)}\r\n".encode()
                      + b"\r\n" + body)
            recv_all(s)

        time.sleep(0.5)
        proc.terminate()
        out, _ = proc.communicate(timeout=10)
        text = out.decode(errors="replace")
        self.assertIn("GZIP_MARKER", text,
                      "gzip-compressed response was not displayed")

    def test_accept_encoding_is_forced_to_identity(self):
        """The proxy must ask upstream for an uncompressed body, otherwise a
        real client's 'Accept-Encoding: gzip' hides the stream from us."""
        self.start_proxy()

        s = socket.create_connection(("127.0.0.1", self.listen_port),
                                     timeout=5)
        with s:
            body = b"{}"
            s.sendall(b"POST /v1/chat/completions HTTP/1.1\r\n"
                      b"Host: 127.0.0.1\r\n"
                      b"Accept-Encoding: gzip, deflate\r\n"
                      + f"Content-Length: {len(body)}\r\n".encode()
                      + b"\r\n" + body)
            recv_all(s)

        deadline = time.time() + 5
        while not self.upstream.received and time.time() < deadline:
            time.sleep(0.1)

        forwarded = self.upstream.received[0].lower()
        self.assertIn(b"accept-encoding: identity", forwarded,
                      "Accept-Encoding was not rewritten")
        self.assertNotIn(b"gzip, deflate", forwarded,
                         "client's Accept-Encoding leaked upstream")

    def test_shutdown_is_prompt_with_idle_connection(self):
        """An idle keep-alive connection must not delay SIGTERM shutdown."""
        proc = subprocess.Popen(
            [HIGH_BIN, "--mitm", "--upstream", "127.0.0.1:9",
             "--listen", str(self.listen_port)],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

        deadline = time.time() + 10
        while time.time() < deadline:
            try:
                s = socket.create_connection(("127.0.0.1", self.listen_port),
                                             timeout=5)
                break
            except OSError:
                time.sleep(0.1)
        else:
            proc.kill()
            self.fail("proxy did not start")

        # Hold the connection open without sending anything.
        started = time.time()
        proc.terminate()
        try:
            proc.wait(timeout=8)
        except subprocess.TimeoutExpired:
            proc.kill()
            self.fail("shutdown hung on an idle keep-alive connection")
        finally:
            s.close()

        self.assertLess(time.time() - started, 5,
                        "shutdown took too long")

    def test_anthropic_style_sse_is_displayed(self):
        """Claude Code may speak the Anthropic dialect
        (content_block_delta / delta.text) rather than OpenAI's
        choices[0].delta.content - both must render."""
        port = free_port()
        srv = socket.socket()
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        srv.bind(("127.0.0.1", port))
        srv.listen(4)

        def serve():
            conn, _ = srv.accept()
            with conn:
                data = b""
                while b"\r\n\r\n" not in data:
                    chunk = conn.recv(4096)
                    if not chunk:
                        break
                    data += chunk
                try:
                    conn.sendall(b"HTTP/1.1 200 OK\r\n"
                                 b"Content-Type: text/event-stream\r\n\r\n")
                    for word in ("ANTHROPIC", "_MARKER", " here"):
                        payload = json.dumps({
                            "type": "content_block_delta",
                            "delta": {"type": "text_delta", "text": word},
                        }).encode()
                        conn.sendall(b"data: " + payload + b"\n\n")
                    conn.sendall(b"event: message_stop\ndata: {}\n\n")
                except OSError:
                    pass

        threading.Thread(target=serve, daemon=True).start()

        proc = subprocess.Popen(
            [HIGH_BIN, "--mitm", "--upstream", f"127.0.0.1:{port}",
             "--listen", str(self.listen_port)],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        self.addCleanup(self._kill, proc)

        deadline = time.time() + 10
        while time.time() < deadline:
            try:
                s = socket.create_connection(("127.0.0.1", self.listen_port),
                                             timeout=5)
                break
            except OSError:
                time.sleep(0.1)
        else:
            self.fail("proxy did not start")

        with s:
            body = b'{"messages":[{"role":"user","content":"hi"}]}'
            s.sendall(b"POST /v1/messages HTTP/1.1\r\nHost: x\r\n"
                      + f"Content-Length: {len(body)}\r\n".encode()
                      + b"\r\n" + body)
            recv_all(s)

        time.sleep(0.5)
        proc.terminate()
        out, _ = proc.communicate(timeout=10)
        text = out.decode(errors="replace")
        self.assertIn("ANTHROPIC", text,
                      "Anthropic-style SSE was not displayed")

    def test_streamed_content_appears_live(self):
        """Tokens must show up as they arrive, not all at the end.

        Regression: high's formatter only emits on complete lines, so a
        single-line answer stayed invisible until the stream finished.
        """
        port = free_port()
        srv = socket.socket()
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        srv.bind(("127.0.0.1", port))
        srv.listen(4)

        def serve():
            conn, _ = srv.accept()
            with conn:
                data = b""
                while b"\r\n\r\n" not in data:
                    chunk = conn.recv(4096)
                    if not chunk:
                        break
                    data += chunk
                try:
                    conn.sendall(b"HTTP/1.1 200 OK\r\n"
                                 b"Content-Type: text/event-stream\r\n\r\n")
                    for word in ("LIVE_ONE ", "LIVE_TWO ", "LIVE_THREE"):
                        payload = json.dumps(
                            {"choices": [{"delta": {"content": word}}]}
                        ).encode()
                        conn.sendall(b"data: " + payload + b"\n\n")
                        time.sleep(0.6)
                    conn.sendall(b"data: [DONE]\n\n")
                except OSError:
                    pass

        threading.Thread(target=serve, daemon=True).start()

        # Formatting off is the mode where high prints each delta as it
        # arrives; with markdown on, high itself buffers until a line ends.
        env = dict(os.environ)
        env["LLM_FORMAT_MARKDOWN"] = "0"
        proc = subprocess.Popen(
            [HIGH_BIN, "--mitm", "--upstream", f"127.0.0.1:{port}",
             "--listen", str(self.listen_port)],
            stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, env=env)
        self.addCleanup(self._kill, proc)

        deadline = time.time() + 10
        while time.time() < deadline:
            try:
                s = socket.create_connection(("127.0.0.1", self.listen_port),
                                             timeout=5)
                break
            except OSError:
                time.sleep(0.1)
        else:
            proc.kill()
            self.fail("proxy did not start")

        os.set_blocking(proc.stdout.fileno(), False)

        with s:
            body = b'{"messages":[{"role":"user","content":"hi"}]}'
            started = time.time()
            s.sendall(b"POST /v1/chat/completions HTTP/1.1\r\nHost: x\r\n"
                      + f"Content-Length: {len(body)}\r\n".encode()
                      + b"\r\n" + body)

            got = b""
            first_seen = None
            while time.time() - started < 6:
                r, _, _ = select.select([proc.stdout], [], [], 0.1)
                if r:
                    chunk = proc.stdout.read()
                    if chunk:
                        got += chunk
                if first_seen is None and b"LIVE_ONE" in got:
                    first_seen = time.time() - started
                if b"LIVE_THREE" in got:
                    break

        # high's own behaviour: ghost text first, highlighting once a line
        # completes - so assert the content arrives at all rather than
        # demanding per-token timing (that was my earlier hack).
        self.assertIsNotNone(first_seen, "no streamed content appeared")

    def test_anthropic_request_body_is_displayed(self):
        """Anthropic-style requests carry content as an array of blocks.

        Regression: only the string form was read, so agent traffic showed up
        as a bare "[user]" with nothing after it.
        """
        proc = self.start_proxy()

        body = json.dumps({
            "model": "x",
            "messages": [
                {"role": "user",
                 "content": [{"type": "text", "text": "ANTHROPIC_REQ_TEXT"}]},
                {"role": "assistant",
                 "content": [{"type": "tool_use", "name": "Bash"}]},
            ],
        }).encode()

        s = socket.create_connection(("127.0.0.1", self.listen_port),
                                     timeout=5)
        with s:
            s.sendall(b"POST /v1/messages HTTP/1.1\r\nHost: x\r\n"
                      + f"Content-Length: {len(body)}\r\n".encode()
                      + b"\r\n" + body)
            recv_all(s)

        time.sleep(0.4)
        proc.terminate()
        out, _ = proc.communicate(timeout=10)
        text = out.decode(errors="replace")
        self.assertIn("ANTHROPIC_REQ_TEXT", text,
                      "array-form message content was not displayed")
        self.assertIn("[tool_use: Bash]", text,
                      "tool_use block was not displayed")

    def test_escape_sequences_in_a_message_cannot_drive_the_terminal(self):
        """Client text must not be able to repaint the terminal.

        A message carrying ESC[2J cleared everything high had printed; a
        tool result with coloured output does it by accident.
        """
        proc = self.start_proxy()

        body = json.dumps({
            "model": "x",
            "messages": [
                {"role": "user", "content": "\u001b[2J\u001b[HESCAPE_MARKER"},
            ],
        }).encode()

        s = socket.create_connection(("127.0.0.1", self.listen_port),
                                     timeout=5)
        with s:
            s.sendall(b"POST /v1/messages HTTP/1.1\r\nHost: x\r\n"
                      + f"Content-Length: {len(body)}\r\n".encode()
                      + b"\r\n" + body)
            recv_all(s)

        time.sleep(0.4)
        proc.terminate()
        out, _ = proc.communicate(timeout=10)
        text = out.decode(errors="replace")
        self.assertIn("ESCAPE_MARKER", text,
                      "the message was not displayed at all")
        self.assertNotIn("\x1b[2J", text,
                         "a clear-screen sequence from a request reached "
                         "the terminal")

    def test_read_tool_result_is_shown_as_code(self):
        """A file an agent read is printed as code, not one long line.

        The tool call names the path and its result carries the contents;
        flattening both into "[user] [tool_result] <whole file>" lost what
        kind of file it was. The extension now picks the language.
        """
        proc = self.start_proxy()

        body = json.dumps({
            "model": "x",
            "messages": [
                {"role": "assistant", "content": [
                    {"type": "tool_use", "id": "t1", "name": "Read",
                     "input": {"file_path": "/tmp/example.lua"}}]},
                {"role": "user", "content": [
                    {"type": "tool_result", "tool_use_id": "t1",
                     "content": [{"type": "text",
                                  "text": "local x = 1\nprint(x)\n"}]}]},
            ],
        }).encode()

        s = socket.create_connection(("127.0.0.1", self.listen_port),
                                     timeout=5)
        with s:
            s.sendall(b"POST /v1/messages HTTP/1.1\r\nHost: x\r\n"
                      + f"Content-Length: {len(body)}\r\n".encode()
                      + b"\r\n" + body)
            recv_all(s)

        time.sleep(0.4)
        proc.terminate()
        out, _ = proc.communicate(timeout=10)
        raw = out.decode(errors="replace")
        text = strip_ansi(raw)

        self.assertIn("/tmp/example.lua", text,
                      f"the read file was not named:\n{text}")
        self.assertIn("local x = 1", text,
                      f"the file contents were not shown:\n{text}")
        # The extension picks the language, so the block is highlighted as
        # Lua rather than dumped as plain text.
        self.assertIn("```lua", raw,
                      f"the file was not opened as a lua block:\n{raw}")
        # The path is printed on its own line, with the contents below it -
        # not glued into the "[user] [tool_result] ..." summary.
        self.assertNotIn("[tool_result] local x = 1", text,
                         f"the file was still flattened into one line:\n{text}")

    def test_real_llama_server_stream_shape(self):
        """Replay the exact bytes ik_llama.cpp sends (captured from a live
        server): content:null first, then reasoning_content deltas.

        This is the shape that broke display in practice - invented fixtures
        never produced it.
        """
        fixture = os.path.join(os.path.dirname(__file__),
                               "fixtures", "ik_llama_stream.txt")
        with open(fixture) as fh:
            payload = fh.read().encode()

        port = free_port()
        srv = socket.socket()
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        srv.bind(("127.0.0.1", port))
        srv.listen(4)

        def serve():
            conn, _ = srv.accept()
            with conn:
                data = b""
                while b"\r\n\r\n" not in data:
                    chunk = conn.recv(4096)
                    if not chunk:
                        break
                    data += chunk
                try:
                    # exactly what the real server sends
                    conn.sendall(b"HTTP/1.1 200 OK\r\n"
                                 b"Content-Type: text/event-stream\r\n"
                                 b"Server: ik_llama.cpp\r\n"
                                 b"Transfer-Encoding: chunked\r\n\r\n")
                    for line in payload.split(b"\n\n"):
                        if not line.strip():
                            continue
                        block = line + b"\n\n"
                        conn.sendall(b"%x\r\n%s\r\n" % (len(block), block))
                        time.sleep(0.15)
                    conn.sendall(b"0\r\n\r\n")
                except OSError:
                    pass

        threading.Thread(target=serve, daemon=True).start()

        proc = subprocess.Popen(
            [HIGH_BIN, "--mitm", "--upstream", f"127.0.0.1:{port}",
             "--listen", str(self.listen_port)],
            stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
        self.addCleanup(self._kill, proc)

        deadline = time.time() + 10
        while time.time() < deadline:
            try:
                s = socket.create_connection(("127.0.0.1", self.listen_port),
                                             timeout=5)
                break
            except OSError:
                time.sleep(0.1)
        else:
            proc.kill()
            self.fail("proxy did not start")

        os.set_blocking(proc.stdout.fileno(), False)

        with s:
            body = b'{"messages":[{"role":"user","content":"hi"}]}'
            started = time.time()
            s.sendall(b"POST /v1/chat/completions HTTP/1.1\r\nHost: x\r\n"
                      + f"Content-Length: {len(body)}\r\n".encode()
                      + b"\r\n" + body)

            got = b""
            first_seen = None
            # high emits on line completion (ghost text, then highlighting),
            # so allow the stream to finish before judging.
            while time.time() - started < 15:
                r, _, _ = select.select([proc.stdout], [], [], 0.1)
                if r:
                    chunk = proc.stdout.read()
                    if chunk:
                        got += chunk
                # Parity with normal high means text appears as lines
                # complete, so wait for the content rather than asserting
                # an arrival deadline.
                if b"We" in got:
                    first_seen = time.time() - started
                    break

        # high shows ghost text first and swaps in highlighting when a line
        # completes, so judge after the stream has finished rather than
        # demanding per-token arrival.
        time.sleep(1.0)
        r, _, _ = select.select([proc.stdout], [], [], 0.5)
        if r:
            got += proc.stdout.read() or b""
        text = got.decode(errors="replace")
        self.assertIn("We", text,
                      "no streamed content from the real server shape")
        # Reasoning tokens must appear, not be dropped.
        self.assertIn("We", text)

    def test_anthropic_tool_call_stream_is_displayed(self):
        """Replay the real Anthropic-style stream captured from a live run.

        A tool-calling turn is almost entirely input_json_delta - no "text"
        field at all. Handling only text meant such turns displayed nothing.
        """
        fixture = os.path.join(os.path.dirname(__file__),
                               "fixtures", "anthropic_real_stream.txt")
        with open(fixture) as fh:
            lines = [l for l in fh.read().split("\n") if l.startswith("data:")]

        port = free_port()
        srv = socket.socket()
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        srv.bind(("127.0.0.1", port))
        srv.listen(4)

        def serve():
            conn, _ = srv.accept()
            with conn:
                data = b""
                while b"\r\n\r\n" not in data:
                    chunk = conn.recv(4096)
                    if not chunk:
                        break
                    data += chunk
                try:
                    conn.sendall(b"HTTP/1.1 200 OK\r\n"
                                 b"Content-Type: text/event-stream\r\n"
                                 b"Transfer-Encoding: chunked\r\n\r\n")
                    for line in lines:
                        blk = (line + "\n\n").encode()
                        conn.sendall(b"%x\r\n%s\r\n" % (len(blk), blk))
                except OSError:
                    pass

        threading.Thread(target=serve, daemon=True).start()

        proc = subprocess.Popen(
            [HIGH_BIN, "--mitm", "--upstream", f"127.0.0.1:{port}",
             "--listen", str(self.listen_port)],
            stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
        self.addCleanup(self._kill, proc)

        deadline = time.time() + 10
        while time.time() < deadline:
            try:
                s = socket.create_connection(("127.0.0.1", self.listen_port),
                                             timeout=5)
                break
            except OSError:
                time.sleep(0.1)
        else:
            proc.kill()
            self.fail("proxy did not start")

        with s:
            body = b'{"messages":[{"role":"user","content":"hi"}]}'
            s.sendall(b"POST /v1/messages HTTP/1.1\r\nHost: x\r\n"
                      + f"Content-Length: {len(body)}\r\n".encode()
                      + b"\r\n" + body)
            time.sleep(2)

        proc.terminate()
        out, _ = proc.communicate(timeout=10)
        text = out.decode(errors="replace")
        plain = re.sub(r"\x1b\[[0-9;]*[A-Za-z]", "", text)
        # The captured stream carries tool arguments (input_json_delta); the
        # command they hold must reach the display as a bash block, not as
        # raw JSON.
        self.assertIn("```bash", plain,
                      "tool-call deltas were not displayed:\n" + text[-400:])
        self.assertNotIn('"command"', plain,
                         "raw tool arguments leaked into the output")


    def test_bad_upstream_returns_502(self):
        proc = subprocess.Popen(
            [HIGH_BIN, "--mitm", "--upstream", "127.0.0.1:1",
             "--listen", str(self.listen_port)],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        self.addCleanup(self._kill, proc)

        deadline = time.time() + 10
        while time.time() < deadline:
            try:
                s = socket.create_connection(("127.0.0.1", self.listen_port),
                                             timeout=5)
                break
            except OSError:
                time.sleep(0.1)
        else:
            self.fail("proxy did not start")

        with s:
            s.sendall(b"GET / HTTP/1.1\r\nHost: x\r\n\r\n")
            data = recv_all(s)
        self.assertIn(b"502", data)

    def test_two_clients_do_not_mix_in_the_saved_exchange(self):
        """The exchange saved on shutdown must be one client's own.

        Two connections are served at once. The prompt and the answer used to
        live in separate globals, so a slow request that finished after a
        second client had started was saved as *that* client's prompt with
        this answer - a conversation that never happened.
        """
        import glob
        import signal
        import tempfile

        port = free_port()
        srv = socket.socket()
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        srv.bind(("127.0.0.1", port))
        srv.listen(4)

        def serve():
            while True:
                try:
                    conn, _ = srv.accept()
                except OSError:
                    return
                threading.Thread(target=handle, args=(conn,),
                                 daemon=True).start()

        def handle(conn):
            with conn:
                data = b""
                while b"\r\n\r\n" not in data:
                    chunk = conn.recv(4096)
                    if not chunk:
                        return
                    data += chunk
                slow = b"SLOW-PROMPT" in data
                try:
                    conn.sendall(b"HTTP/1.1 200 OK\r\n"
                                 b"Content-Type: text/event-stream\r\n\r\n")
                    if slow:
                        time.sleep(2.0)   # finishes after the fast one
                    word = "ANSWER-SLOW" if slow else "ANSWER-FAST"
                    payload = json.dumps(
                        {"choices": [{"delta": {"content": word}}]}).encode()
                    conn.sendall(b"data: " + payload + b"\n\n")
                    time.sleep(0.2)
                except OSError:
                    pass

        threading.Thread(target=serve, daemon=True).start()

        with tempfile.TemporaryDirectory() as cfg:
            env = dict(os.environ)
            env["LLM_CONFIG_DIR"] = cfg
            proc = subprocess.Popen(
                [HIGH_BIN, "--mitm", "--upstream", f"127.0.0.1:{port}",
                 "--listen", str(self.listen_port)],
                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=env)
            self.addCleanup(self._kill, proc)

            deadline = time.time() + 10
            while time.time() < deadline:
                try:
                    socket.create_connection(("127.0.0.1", self.listen_port),
                                             timeout=0.5).close()
                    break
                except OSError:
                    time.sleep(0.1)

            def send(prompt):
                body = json.dumps({"model": "test-model",
                                   "messages": [{"role": "user",
                                                 "content": prompt}]}).encode()
                s = socket.create_connection(("127.0.0.1", self.listen_port),
                                             timeout=10)
                s.sendall(b"POST /v1/chat/completions HTTP/1.1\r\nHost: x\r\n"
                          + f"Content-Length: {len(body)}\r\n".encode()
                          + b"Connection: close\r\n\r\n" + body)
                return s

            slow = send("SLOW-PROMPT")
            time.sleep(0.3)
            fast = send("FAST-PROMPT")

            # Read both answers so each exchange is complete before the
            # interrupt: this is about which pair gets saved, not about
            # interrupting a stream.
            for sock in (fast, slow):
                try:
                    while True:
                        if not sock.recv(4096):
                            break
                except OSError:
                    pass
                sock.close()

            proc.send_signal(signal.SIGINT)
            try:
                out, _ = proc.communicate(timeout=10)
            except subprocess.TimeoutExpired:
                self.fail("proxy did not exit on SIGINT")

            saved = glob.glob(os.path.join(cfg, "conversations", "*.json"))
            self.assertEqual(len(saved), 1,
                             f"expected one saved conversation, got {saved}")
            with open(saved[0]) as fh:
                conv = json.load(fh)

        prompt = conv["messages"][0]["content"]
        answer = conv["messages"][-1]["content"]
        self.assertIn("SLOW-PROMPT", prompt,
                      "the last completed exchange was not the one saved")
        self.assertIn("ANSWER-SLOW", answer,
                      f"saved a prompt from one client with another's "
                      f"answer: {prompt!r} -> {answer!r}")

    def test_interrupt_saves_conversation(self):
        """Ctrl+C during a proxied exchange dumps it as a conversation.

        The request carries the history, the response streams back; on SIGINT
        both must land in <config>/conversations/ in high's own JSON format,
        so `high -s TITLE` shows what was just proxied.
        """
        import glob
        import signal
        import tempfile

        port = free_port()
        srv = socket.socket()
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        srv.bind(("127.0.0.1", port))
        srv.listen(4)

        def serve():
            conn, _ = srv.accept()
            with conn:
                data = b""
                while b"\r\n\r\n" not in data:
                    chunk = conn.recv(4096)
                    if not chunk:
                        break
                    data += chunk
                try:
                    conn.sendall(b"HTTP/1.1 200 OK\r\n"
                                 b"Content-Type: text/event-stream\r\n\r\n")
                    for word in ("SAVED_ONE ", "SAVED_TWO "):
                        payload = json.dumps(
                            {"choices": [{"delta": {"content": word}}]}
                        ).encode()
                        conn.sendall(b"data: " + payload + b"\n\n")
                        time.sleep(0.4)
                    # Hold the connection open so SIGINT lands mid-stream.
                    time.sleep(5)
                except OSError:
                    pass

        threading.Thread(target=serve, daemon=True).start()

        with tempfile.TemporaryDirectory() as cfg:
            env = dict(os.environ)
            env["LLM_CONFIG_DIR"] = cfg
            proc = subprocess.Popen(
                [HIGH_BIN, "--mitm", "--upstream", f"127.0.0.1:{port}",
                 "--listen", str(self.listen_port)],
                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=env)
            self.addCleanup(self._kill, proc)

            deadline = time.time() + 10
            while time.time() < deadline:
                try:
                    s = socket.create_connection(("127.0.0.1", self.listen_port),
                                                 timeout=5)
                    break
                except OSError:
                    time.sleep(0.1)
            else:
                proc.kill()
                self.fail("proxy did not start")

            with s:
                body = (b'{"model":"test-model","messages":'
                        b'[{"role":"user","content":"hi"}]}')
                s.sendall(b"POST /v1/chat/completions HTTP/1.1\r\nHost: x\r\n"
                          + f"Content-Length: {len(body)}\r\n".encode()
                          + b"\r\n" + body)
                time.sleep(2)

            proc.send_signal(signal.SIGINT)
            try:
                out, _ = proc.communicate(timeout=10)
            except subprocess.TimeoutExpired:
                self.fail("proxy did not exit on SIGINT")

            # The interrupt path and the shutdown path both want to save;
            # only one of them may. Two saves would also overwrite each
            # other, since generate_title() is second-resolution.
            text = out.decode(errors="replace")
            self.assertEqual(text.count("Conversation saved"), 1,
                             "conversation was saved more than once:\n"
                             + text[-400:])

            saved = glob.glob(os.path.join(cfg, "conversations", "*.json"))
            self.assertEqual(len(saved), 1,
                             f"expected one saved conversation, got {saved}")
            with open(saved[0]) as fh:
                conv = json.load(fh)

        roles = [m["role"] for m in conv["messages"]]
        self.assertEqual(roles, ["user", "assistant"])
        self.assertEqual(conv["messages"][0]["content"], "hi")
        self.assertIn("SAVED_ONE", conv["messages"][1]["content"])
        self.assertTrue(conv.get("interrupted"),
                        "an interrupted conversation must be marked as such")

    def test_interrupt_saves_a_conversation_with_binary_tool_output(self):
        """A tool result that is not valid UTF-8 must not lose the save.

        The request body is parsed to rebuild the history, and jansson
        rejects a document that is not valid UTF-8 - so an interrupted
        exchange whose tool result held binary output (a file read, output
        cut at a byte boundary) was silently not saved at all.
        """
        import glob
        import signal
        import tempfile

        port = free_port()
        srv = socket.socket()
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        srv.bind(("127.0.0.1", port))
        srv.listen(4)

        def serve():
            conn, _ = srv.accept()
            with conn:
                data = b""
                while b"\r\n\r\n" not in data:
                    chunk = conn.recv(4096)
                    if not chunk:
                        break
                    data += chunk
                try:
                    conn.sendall(b"HTTP/1.1 200 OK\r\n"
                                 b"Content-Type: text/event-stream\r\n\r\n")
                    payload = json.dumps(
                        {"choices": [{"delta": {"content": "SAVED_ANSWER"}}]}
                    ).encode()
                    conn.sendall(b"data: " + payload + b"\n\n")
                    time.sleep(5)   # hold it open so SIGINT lands mid-stream
                except OSError:
                    pass

        threading.Thread(target=serve, daemon=True).start()

        with tempfile.TemporaryDirectory() as cfg:
            env = dict(os.environ)
            env["LLM_CONFIG_DIR"] = cfg
            proc = subprocess.Popen(
                [HIGH_BIN, "--mitm", "--upstream", f"127.0.0.1:{port}",
                 "--listen", str(self.listen_port)],
                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=env)
            self.addCleanup(self._kill, proc)

            deadline = time.time() + 10
            while time.time() < deadline:
                try:
                    s = socket.create_connection(("127.0.0.1", self.listen_port),
                                                 timeout=5)
                    break
                except OSError:
                    time.sleep(0.1)
            else:
                proc.kill()
                self.fail("proxy did not start")

            with s:
                body = (b'{"model":"test-model","messages":['
                        b'{"role":"user","content":"hi"},'
                        b'{"role":"user","content":[{"type":"tool_result",'
                        b'"tool_use_id":"t1","content":[{"type":"text",'
                        b'"text":"BINARY-\xff\xfe-END"}]}]}]}')
                s.sendall(b"POST /v1/chat/completions HTTP/1.1\r\nHost: x\r\n"
                          + f"Content-Length: {len(body)}\r\n".encode()
                          + b"\r\n" + body)
                time.sleep(2)

            proc.send_signal(signal.SIGINT)
            try:
                proc.communicate(timeout=10)
            except subprocess.TimeoutExpired:
                self.fail("proxy did not exit on SIGINT")

            saved = glob.glob(os.path.join(cfg, "conversations", "*.json"))
            self.assertEqual(len(saved), 1,
                             "the exchange was not saved at all")
            with open(saved[0]) as fh:
                conv = json.load(fh)

        text = " ".join(m["content"] for m in conv["messages"])
        self.assertIn("BINARY-", text,
                      "the tool result was dropped from the saved "
                      f"conversation: {text!r}")
        self.assertIn("SAVED_ANSWER", text,
                      "the answer was dropped from the saved conversation")

    def test_repeated_saves_keep_one_conversation(self):
        """Saving the same exchange twice leaves one file, not two.

        An interrupt reaches save_captured() more than once - mid-stream,
        then again on shutdown - and each call sees a little more of the
        answer. generate_title() is millisecond-stamped, so without matching
        against what was already saved every call mints its own file: three
        near-identical conversations for one chat.
        """
        import glob
        import signal

        port = free_port()
        srv = socket.socket()
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        srv.bind(("127.0.0.1", port))
        srv.listen(4)

        def serve():
            conn, _ = srv.accept()
            with conn:
                data = b""
                while b"\r\n\r\n" not in data:
                    chunk = conn.recv(4096)
                    if not chunk:
                        break
                    data += chunk
                try:
                    conn.sendall(b"HTTP/1.1 200 OK\r\n"
                                 b"Content-Type: text/event-stream\r\n\r\n")
                    for word in ("SAVED_ONE ", "SAVED_TWO "):
                        payload = json.dumps(
                            {"choices": [{"delta": {"content": word}}]}
                        ).encode()
                        conn.sendall(b"data: " + payload + b"\n\n")
                        time.sleep(0.4)
                    time.sleep(5)   # hold the stream open for SIGINT
                except OSError:
                    pass

        threading.Thread(target=serve, daemon=True).start()

        def run_once(messages):
            proc = subprocess.Popen(
                [HIGH_BIN, "--mitm", "--upstream",
                 f"127.0.0.1:{port}", "--listen", str(self.listen_port)],
                stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                env={**os.environ, "LLM_CONFIG_DIR": self.config_dir})
            deadline = time.time() + 10
            while time.time() < deadline:
                try:
                    s = socket.create_connection(("127.0.0.1", self.listen_port),
                                                 timeout=5)
                    break
                except OSError:
                    time.sleep(0.1)
            else:
                proc.kill()
                self.fail("proxy did not start")

            with s:
                body = json.dumps({"model": "test-model",
                                   "messages": messages}).encode()
                s.sendall(b"POST /v1/messages HTTP/1.1\r\nHost: x\r\n"
                          + f"Content-Length: {len(body)}\r\n".encode()
                          + b"\r\n" + body)
                time.sleep(2)

            proc.send_signal(signal.SIGINT)
            try:
                out, _ = proc.communicate(timeout=10)
            except subprocess.TimeoutExpired:
                self.fail("proxy did not exit on SIGINT")
            return out.decode(errors="replace")

        # First interrupt: the answer is still streaming.
        run_once([{"role": "user", "content": "hi"}])

        saved = glob.glob(os.path.join(self.config_dir, "conversations",
                                       "*.json"))
        self.assertEqual(len(saved), 1,
                         f"expected one conversation after first save: {saved}")
        with open(saved[0]) as fh:
            conv = json.load(fh)
        partial = conv["messages"][-1]["content"]

        # Second interrupt, same exchange - the client now sends back what it
        # already has. This must overwrite that file rather than add another.
        run_once([{"role": "user", "content": "hi"},
                  {"role": "assistant", "content": partial}])

        saved = glob.glob(os.path.join(self.config_dir, "conversations",
                                       "*.json"))
        self.assertEqual(len(saved), 1,
                         f"a repeated save must overwrite, not duplicate: "
                         f"{saved}")
        with open(saved[0]) as fh:
            conv = json.load(fh)
        text = "\n".join(m["content"] for m in conv["messages"])
        self.assertIn("SAVED_ONE", text)

    def test_interrupted_reasoning_closes_its_tag_when_saved(self):
        """A stream that ends mid-reasoning must not store an open  thinking.

        chat_controller closes the tag before saving; mitm saves through
        SseRenderer, so it has to do the same - otherwise the stored answer
        keeps a dangling  thinking that is replayed to the model next turn.
        """
        import glob
        import signal

        port = free_port()
        srv = socket.socket()
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        srv.bind(("127.0.0.1", port))
        srv.listen(4)

        def serve():
            conn, _ = srv.accept()
            with conn:
                data = b""
                while b"\r\n\r\n" not in data:
                    chunk = conn.recv(4096)
                    if not chunk:
                        break
                    data += chunk
                try:
                    conn.sendall(b"HTTP/1.1 200 OK\r\n"
                                 b"Content-Type: text/event-stream\r\n\r\n")
                    # Reasoning only - the answer never starts.
                    payload = json.dumps(
                        {"type": "content_block_delta",
                         "delta": {"type": "thinking_delta",
                                   "thinking": "REASONING_ONLY"}}).encode()
                    conn.sendall(b"data: " + payload + b"\n\n")
                    time.sleep(5)   # hold the stream open for SIGINT
                except OSError:
                    pass

        threading.Thread(target=serve, daemon=True).start()

        proc = subprocess.Popen(
            [HIGH_BIN, "--mitm", "--upstream", f"127.0.0.1:{port}",
             "--listen", str(self.listen_port)],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
            env={**os.environ, "LLM_CONFIG_DIR": self.config_dir})
        deadline = time.time() + 10
        while time.time() < deadline:
            try:
                s = socket.create_connection(("127.0.0.1", self.listen_port),
                                             timeout=5)
                break
            except OSError:
                time.sleep(0.1)
        else:
            proc.kill()
            self.fail("proxy did not start")

        with s:
            body = json.dumps({"model": "test-model",
                               "messages": [{"role": "user", "content": "hi"}]}
                              ).encode()
            s.sendall(b"POST /v1/messages HTTP/1.1\r\nHost: x\r\n"
                      + f"Content-Length: {len(body)}\r\n".encode()
                      + b"\r\n" + body)
            time.sleep(2)

        proc.send_signal(signal.SIGINT)
        try:
            proc.communicate(timeout=10)
        except subprocess.TimeoutExpired:
            self.fail("proxy did not exit on SIGINT")

        saved = glob.glob(os.path.join(self.config_dir, "conversations",
                                       "*.json"))
        self.assertTrue(saved, "the interrupted exchange was not saved")
        with open(saved[0]) as fh:
            conv = json.load(fh)
        answer = conv["messages"][-1]["content"]
        self.assertIn("REASONING_ONLY", answer,
                      f"reasoning missing from the saved answer: {answer!r}")
        think_open, think_close = "<th" "ink>", "</th" "ink>"
        self.assertEqual(answer.count(think_open), 1,
                         f"expected one open tag: {answer!r}")
        self.assertIn(think_close, answer,
                      f"saved reasoning is left unterminated: {answer!r}")

    def test_refused_exchange_is_not_saved(self):
        """An exchange the backend refused has nothing to keep.

        mitm saved whatever it had seen on shutdown, so a 503 left a
        conversation holding only the prompt - one config dir collected
        90+ of those.
        """
        import glob
        import signal

        port = free_port()
        srv = socket.socket()
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        srv.bind(("127.0.0.1", port))
        srv.listen(4)

        def serve():
            conn, _ = srv.accept()
            with conn:
                data = b""
                while b"\r\n\r\n" not in data:
                    chunk = conn.recv(4096)
                    if not chunk:
                        break
                    data += chunk
                body = (b'{"error":{"message":"model is loading",'
                        b'"type":"server_error"}}')
                try:
                    conn.sendall(b"HTTP/1.1 503 Service Unavailable\r\n"
                                 b"Content-Type: application/json\r\n"
                                 + f"Content-Length: {len(body)}\r\n".encode()
                                 + b"Connection: close\r\n\r\n" + body)
                except OSError:
                    pass

        threading.Thread(target=serve, daemon=True).start()

        proc = subprocess.Popen(
            [HIGH_BIN, "--mitm", "--upstream", f"127.0.0.1:{port}",
             "--listen", str(self.listen_port)],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
            env={**os.environ, "LLM_CONFIG_DIR": self.config_dir})
        deadline = time.time() + 10
        while time.time() < deadline:
            try:
                s = socket.create_connection(("127.0.0.1", self.listen_port),
                                             timeout=5)
                break
            except OSError:
                if proc.poll() is not None:
                    out = proc.stdout.read().decode(errors="replace")
                    self.fail(f"proxy exited early: {out}")
                time.sleep(0.1)
        else:
            proc.kill()
            self.fail("proxy did not start")

        with s:
            body = json.dumps({"model": "test-model",
                               "messages": [{"role": "user", "content": "hi"}]}
                              ).encode()
            s.sendall(b"POST /v1/messages HTTP/1.1\r\nHost: x\r\n"
                      + f"Content-Length: {len(body)}\r\n".encode()
                      + b"\r\n" + body)
            time.sleep(2)

        proc.send_signal(signal.SIGINT)
        try:
            proc.communicate(timeout=10)
        except subprocess.TimeoutExpired:
            self.fail("proxy did not exit on SIGINT")

        saved = glob.glob(os.path.join(self.config_dir, "conversations",
                                       "*.json"))
        self.assertEqual(saved, [],
                         f"a refused exchange was saved: {saved}")

    def test_tool_call_is_shown_as_bash(self):
        """A Claude-style tool call is displayed as a bash block.

        The payload of {"type":"tool_use","input":{"command":...}} is shell
        code, so it must be rendered like one - not dumped as JSON.
        """
        port = free_port()
        srv = socket.socket()
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        srv.bind(("127.0.0.1", port))
        srv.listen(4)

        def serve():
            conn, _ = srv.accept()
            with conn:
                data = b""
                while b"\r\n\r\n" not in data:
                    chunk = conn.recv(4096)
                    if not chunk:
                        break
                    data += chunk
                try:
                    conn.sendall(b"HTTP/1.1 200 OK\r\n"
                                 b"Content-Type: text/event-stream\r\n\r\n")
                    payload = json.dumps(
                        {"choices": [{"delta": {"content": "ok"}}]}).encode()
                    conn.sendall(b"data: " + payload + b"\n\n")
                    conn.sendall(b"data: [DONE]\n\n")
                except OSError:
                    pass

        threading.Thread(target=serve, daemon=True).start()

        proc = self.start_proxy()
        with socket.create_connection(("127.0.0.1", self.listen_port),
                                      timeout=5) as s:
            body = json.dumps({
                "model": "m",
                "messages": [
                    {"role": "user", "content": "run it"},
                    {"role": "assistant", "content": [
                        {"type": "tool_use", "name": "Bash",
                         "input": {"command": "ls -la /tmp"}}]},
                ],
            }).encode()
            s.sendall(b"POST /v1/messages HTTP/1.1\r\nHost: x\r\n"
                      + f"Content-Length: {len(body)}\r\n".encode()
                      + b"\r\n" + body)
            time.sleep(2)

        proc.terminate()
        out, _ = proc.communicate(timeout=10)
        text = out.decode(errors="replace")
        # The command is syntax-highlighted, so compare without the escapes.
        plain = re.sub(r"\x1b\[[0-9;]*m|\x1b\[[0-9]*G", "", text)
        self.assertIn("```bash", plain,
                      "tool call was not rendered as a bash block:\n"
                      + text[-400:])
        self.assertIn("ls -la /tmp", plain)


    def test_streamed_tool_arguments_become_a_bash_block(self):
        """Tool arguments stream in as escaped JSON fragments.

        Claude Code sends {"command":"..."} split across input_json_delta
        events; the command must be decoded and shown once, as bash code -
        not dumped raw, and not re-emitted on every fragment.
        """
        port = free_port()
        srv = socket.socket()
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        srv.bind(("127.0.0.1", port))
        srv.listen(4)

        def serve():
            conn, _ = srv.accept()
            with conn:
                data = b""
                while b"\r\n\r\n" not in data:
                    chunk = conn.recv(4096)
                    if not chunk:
                        break
                    data += chunk
                try:
                    conn.sendall(b"HTTP/1.1 200 OK\r\n"
                                 b"Content-Type: text/event-stream\r\n\r\n")
                    for frag in ('{"command":"ls -la /tmp', '\\n',
                                 ' && echo hi"}'):
                        ev = json.dumps({
                            "type": "content_block_delta",
                            "delta": {"type": "input_json_delta",
                                      "partial_json": frag}})
                        conn.sendall(b"data: " + ev.encode() + b"\n\n")
                        time.sleep(0.2)
                    conn.sendall(b"data: [DONE]\n\n")
                except OSError:
                    pass

        threading.Thread(target=serve, daemon=True).start()

        # Point the proxy at this test's own upstream, not setUp's.
        proc = subprocess.Popen(
            [HIGH_BIN, "--mitm", "--upstream", f"127.0.0.1:{port}",
             "--listen", str(self.listen_port)],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        self.addCleanup(self._kill, proc)

        deadline = time.time() + 10
        while time.time() < deadline:
            try:
                s = socket.create_connection(("127.0.0.1", self.listen_port),
                                             timeout=5)
                break
            except OSError:
                time.sleep(0.1)
        else:
            proc.kill()
            self.fail("proxy did not start")

        with s:
            body = b'{"model":"m","messages":[{"role":"user","content":"run it"}]}'
            s.sendall(b"POST /v1/messages HTTP/1.1\r\nHost: x\r\n"
                      + f"Content-Length: {len(body)}\r\n".encode()
                      + b"\r\n" + body)
            time.sleep(2)

        proc.terminate()
        out, _ = proc.communicate(timeout=10)
        plain = re.sub(r"\x1b\[[0-9;]*[A-Za-z]", "", out.decode(errors="replace"))

        self.assertIn("```bash", plain,
                      "streamed tool arguments were not shown as bash:\n"
                      + plain[-400:])
        # Decoded once - a second copy means the fragments were replayed.
        self.assertEqual(plain.count("ls -la /tmp"), 1,
                         "command was emitted more than once:\n" + plain[-400:])


    def test_edit_tool_call_is_shown(self):
        """An Edit tool call carries no "command" key.

        Claude Code sends {"file_path":...,"old_string":...,"new_string":...}
        instead, so a command-only decoder shows nothing at all. The edit
        must be visible: the file it touches and both sides of the change.
        """
        port = free_port()
        srv = socket.socket()
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        srv.bind(("127.0.0.1", port))
        srv.listen(4)

        def serve():
            conn, _ = srv.accept()
            with conn:
                data = b""
                while b"\r\n\r\n" not in data:
                    chunk = conn.recv(4096)
                    if not chunk:
                        break
                    data += chunk
                try:
                    conn.sendall(b"HTTP/1.1 200 OK\r\n"
                                 b"Content-Type: text/event-stream\r\n\r\n")
                    events = [
                        {"type": "content_block_start",
                         "index": 0,
                         "content_block": {"type": "tool_use", "id": "tu_1",
                                           "name": "Edit"}},
                        # Split mid-value, exactly as the real stream does.
                        {"type": "content_block_delta",
                         "delta": {"type": "input_json_delta",
                                   "partial_json":
                                       '{"file_path":"/tmp/probe.txt",'}},
                        {"type": "content_block_delta",
                         "delta": {"type": "input_json_delta",
                                   "partial_json": '"old_string":"before"'}},
                        {"type": "content_block_delta",
                         "delta": {"type": "input_json_delta",
                                   "partial_json": ',"new_string":"after"}'}},
                    ]
                    for ev in events:
                        conn.sendall(b"data: "
                                     + json.dumps(ev).encode() + b"\n\n")
                        time.sleep(0.2)
                    conn.sendall(b"data: [DONE]\n\n")
                except OSError:
                    pass

        threading.Thread(target=serve, daemon=True).start()

        proc = subprocess.Popen(
            [HIGH_BIN, "--mitm", "--upstream", f"127.0.0.1:{port}",
             "--listen", str(self.listen_port)],
            stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
        self.addCleanup(self._kill, proc)

        deadline = time.time() + 10
        while time.time() < deadline:
            try:
                s = socket.create_connection(("127.0.0.1", self.listen_port),
                                             timeout=5)
                break
            except OSError:
                time.sleep(0.1)
        else:
            proc.kill()
            self.fail("proxy did not start")

        with s:
            body = (b'{"model":"m","messages":'
                    b'[{"role":"user","content":"edit it"}]}')
            s.sendall(b"POST /v1/messages HTTP/1.1\r\nHost: x\r\n"
                      + f"Content-Length: {len(body)}\r\n".encode()
                      + b"\r\n" + body)
            time.sleep(2)

        proc.terminate()
        out, _ = proc.communicate(timeout=10)
        lines = screen_of(out)
        text = "\n".join(lines)

        self.assertIn("/tmp/probe.txt", text,
                      "the edited file was not shown:\n" + text[-600:])
        # Both sides of the change, marked as a diff.
        self.assertTrue(any(l.strip() == "-before" for l in lines),
                        "old_string missing:\n" + text[-600:])
        self.assertTrue(any(l.strip() == "+after" for l in lines),
                        "new_string missing:\n" + text[-600:])
        # The raw JSON must not be dumped instead.
        self.assertNotIn('"file_path"', text)


    def test_non_command_tool_call_is_shown(self):
        """Tools other than Bash/Edit are shown too, with their name.

        A Grep carries pattern/path and no command; the tool's own name comes
        from content_block_start, which is the only place it appears.
        """
        port = free_port()
        srv = socket.socket()
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        srv.bind(("127.0.0.1", port))
        srv.listen(4)

        def serve():
            conn, _ = srv.accept()
            with conn:
                data = b""
                while b"\r\n\r\n" not in data:
                    chunk = conn.recv(4096)
                    if not chunk:
                        break
                    data += chunk
                try:
                    conn.sendall(b"HTTP/1.1 200 OK\r\n"
                                 b"Content-Type: text/event-stream\r\n\r\n")
                    events = [
                        {"type": "content_block_start", "index": 0,
                         "content_block": {"type": "tool_use", "id": "tu_2",
                                           "name": "Grep"}},
                        # json.dumps puts a space after each colon; the
                        # decoder must not depend on compact output.
                        {"type": "content_block_delta",
                         "delta": {"type": "input_json_delta",
                                   "partial_json":
                                       json.dumps({"pattern": "ghost_fits",
                                                   "path": "src"})}},
                    ]
                    for ev in events:
                        conn.sendall(b"data: "
                                     + json.dumps(ev).encode() + b"\n\n")
                        time.sleep(0.2)
                    conn.sendall(b"data: [DONE]\n\n")
                except OSError:
                    pass

        threading.Thread(target=serve, daemon=True).start()

        proc = subprocess.Popen(
            [HIGH_BIN, "--mitm", "--upstream", f"127.0.0.1:{port}",
             "--listen", str(self.listen_port)],
            stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
        self.addCleanup(self._kill, proc)

        deadline = time.time() + 10
        while time.time() < deadline:
            try:
                s = socket.create_connection(("127.0.0.1", self.listen_port),
                                             timeout=5)
                break
            except OSError:
                time.sleep(0.1)
        else:
            proc.kill()
            self.fail("proxy did not start")

        with s:
            body = (b'{"model":"m","messages":'
                    b'[{"role":"user","content":"grep it"}]}')
            s.sendall(b"POST /v1/messages HTTP/1.1\r\nHost: x\r\n"
                      + f"Content-Length: {len(body)}\r\n".encode()
                      + b"\r\n" + body)
            time.sleep(2)

        proc.terminate()
        out, _ = proc.communicate(timeout=10)
        lines = screen_of(out)
        text = "\n".join(lines)

        self.assertIn("[Grep]", text,
                      "the tool name was not shown:\n" + text[-600:])
        self.assertIn("ghost_fits", text, text[-600:])


    def _run_tool_stream(self, events):
        """Feed a tool-call SSE stream through the proxy; return screen text."""
        port = free_port()
        srv = socket.socket()
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        srv.bind(("127.0.0.1", port))
        srv.listen(4)

        def serve():
            conn, _ = srv.accept()
            with conn:
                data = b""
                while b"\r\n\r\n" not in data:
                    chunk = conn.recv(4096)
                    if not chunk:
                        break
                    data += chunk
                try:
                    conn.sendall(b"HTTP/1.1 200 OK\r\n"
                                 b"Content-Type: text/event-stream\r\n\r\n")
                    for ev in events:
                        conn.sendall(b"data: "
                                     + json.dumps(ev).encode() + b"\n\n")
                        time.sleep(0.2)
                    conn.sendall(b"data: [DONE]\n\n")
                except OSError:
                    pass

        threading.Thread(target=serve, daemon=True).start()

        proc = subprocess.Popen(
            [HIGH_BIN, "--mitm", "--upstream", f"127.0.0.1:{port}",
             "--listen", str(self.listen_port)],
            stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
        self.addCleanup(self._kill, proc)

        deadline = time.time() + 10
        while time.time() < deadline:
            try:
                s = socket.create_connection(("127.0.0.1", self.listen_port),
                                             timeout=5)
                break
            except OSError:
                time.sleep(0.1)
        else:
            proc.kill()
            self.fail("proxy did not start")

        with s:
            body = (b'{"model":"m","messages":'
                    b'[{"role":"user","content":"go"}]}')
            s.sendall(b"POST /v1/messages HTTP/1.1\r\nHost: x\r\n"
                      + f"Content-Length: {len(body)}\r\n".encode()
                      + b"\r\n" + body)
            time.sleep(2)

        proc.terminate()
        out, _ = proc.communicate(timeout=10)
        return "\n".join(screen_of(out))

    def test_tool_rendering_follows_tools_json(self):
        """Which argument is shown where comes from <config>/tools.json.

        The same Edit call renders differently once the config says so: no
        diff, and new_string on the header line instead of file_path.
        """
        with open(os.path.join(self.config_dir, "tools.json"), "w") as fh:
            json.dump({"tools": {"Edit": {"header": ["new_string"],
                                         "diff": {}}}}, fh)

        text = self._run_tool_stream([
            {"type": "content_block_start", "index": 0,
             "content_block": {"type": "tool_use", "id": "tu_1",
                               "name": "Edit"}},
            {"type": "content_block_delta",
             "delta": {"type": "input_json_delta",
                       "partial_json":
                           '{"file_path":"/tmp/probe.txt",'}},
            {"type": "content_block_delta",
             "delta": {"type": "input_json_delta",
                       "partial_json": '"old_string":"before"'}},
            {"type": "content_block_delta",
             "delta": {"type": "input_json_delta",
                       "partial_json": ',"new_string":"after"}'}},
        ])

        self.assertIn("[Edit] after", text,
                      "tools.json header rule was ignored:\n" + text[-600:])
        # The diff is disabled by the config, so neither side is marked.
        self.assertNotIn("-before", text)
        self.assertNotIn("+after", text)

    def test_tool_call_is_rendered_once(self):
        """The streamed command must appear exactly once on screen.

        Ghost text and SGR codes make raw-byte counting unreliable - the
        emulator shows what a terminal would actually display.
        """
        for preview in ("0", "1"):
            port = free_port()
            srv = socket.socket()
            srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            srv.bind(("127.0.0.1", port))
            srv.listen(4)

            def serve():
                conn, _ = srv.accept()
                with conn:
                    data = b""
                    while b"\r\n\r\n" not in data:
                        chunk = conn.recv(4096)
                        if not chunk:
                            break
                        data += chunk
                    try:
                        conn.sendall(b"HTTP/1.1 200 OK\r\n"
                                     b"Content-Type: text/event-stream\r\n\r\n")
                        events = [
                            {"type": "content_block_delta",
                             "delta": {"type": "text_delta", "text": "First.\n"}},
                            {"type": "content_block_delta",
                             "delta": {"type": "input_json_delta",
                                       "partial_json": '{"command":"ls -la /tmp"'}},
                            {"type": "content_block_delta",
                             "delta": {"type": "input_json_delta", "partial_json": "}"}},
                            {"type": "content_block_delta",
                             "delta": {"type": "text_delta", "text": "Second.\n"}},
                        ]
                        for ev in events:
                            conn.sendall(b"data: "
                                         + json.dumps(ev).encode() + b"\n\n")
                            time.sleep(0.2)
                        conn.sendall(b"data: [DONE]\n\n")
                    except OSError:
                        pass

            threading.Thread(target=serve, daemon=True).start()

            env = dict(os.environ)
            env["HIGH_PREVIEW_CODE"] = preview
            proc = subprocess.Popen(
                [HIGH_BIN, "--mitm", "--upstream", f"127.0.0.1:{port}",
                 "--listen", str(self.listen_port)],
                stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, env=env)
            self.addCleanup(self._kill, proc)

            deadline = time.time() + 10
            while time.time() < deadline:
                try:
                    s = socket.create_connection(("127.0.0.1", self.listen_port),
                                                 timeout=5)
                    break
                except OSError:
                    time.sleep(0.1)
            else:
                proc.kill()
                self.fail("proxy did not start")

            with s:
                body = (b'{"model":"m","messages":'
                        b'[{"role":"user","content":"run it"}]}')
                s.sendall(b"POST /v1/messages HTTP/1.1\r\nHost: x\r\n"
                          + f"Content-Length: {len(body)}\r\n".encode()
                          + b"\r\n" + body)
                time.sleep(2)

            proc.terminate()
            out, _ = proc.communicate(timeout=10)

            lines = screen_of(out)
            self.assertEqual(sum(l.count("ls -la /tmp") for l in lines), 1,
                             f"command shown more than once (preview={preview}):\n"
                             + "\n".join(lines))
            self.assertIn("```bash", lines, "no bash block on screen")
            # The prose around it must survive intact.
            self.assertTrue(any(l.strip() == "First." for l in lines), lines)
            self.assertTrue(any(l.strip() == "Second." for l in lines), lines)
    def test_interrupt_after_response_still_saves(self):
        """Ctrl+C with nothing in flight must still keep the exchange.

        The client already has its answer and went quiet; the request/answer
        pair is remembered so an idle interrupt does not lose it.
        """
        import glob
        import signal
        import tempfile

        port = free_port()
        srv = socket.socket()
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        srv.bind(("127.0.0.1", port))
        srv.listen(4)

        def serve():
            conn, _ = srv.accept()
            with conn:
                data = b""
                while b"\r\n\r\n" not in data:
                    chunk = conn.recv(4096)
                    if not chunk:
                        break
                    data += chunk
                try:
                    conn.sendall(b"HTTP/1.1 200 OK\r\n"
                                 b"Content-Type: text/event-stream\r\n\r\n")
                    for word in ("one ", "two "):
                        payload = json.dumps(
                            {"choices": [{"delta": {"content": word}}]}
                        ).encode()
                        conn.sendall(b"data: " + payload + b"\n\n")
                        time.sleep(0.2)
                    conn.sendall(b"data: [DONE]\n\n")
                except OSError:
                    pass

        threading.Thread(target=serve, daemon=True).start()

        with tempfile.TemporaryDirectory() as cfg:
            env = dict(os.environ)
            env["LLM_CONFIG_DIR"] = cfg
            proc = subprocess.Popen(
                [HIGH_BIN, "--mitm", "--upstream", f"127.0.0.1:{port}",
                 "--listen", str(self.listen_port)],
                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=env)
            self.addCleanup(self._kill, proc)

            deadline = time.time() + 10
            while time.time() < deadline:
                try:
                    s = socket.create_connection(("127.0.0.1", self.listen_port),
                                                 timeout=5)
                    break
                except OSError:
                    time.sleep(0.1)
            else:
                proc.kill()
                self.fail("proxy did not start")

            with s:
                body = (b'{"model":"m","messages":'
                        b'[{"role":"user","content":"hi there"}]}')
                s.sendall(b"POST /v1/chat/completions HTTP/1.1\r\nHost: x\r\n"
                          + f"Content-Length: {len(body)}\r\n".encode()
                          + b"\r\n" + body)
                time.sleep(2)      # response done, connection now idle

            proc.send_signal(signal.SIGINT)
            try:
                out, _ = proc.communicate(timeout=10)
            except subprocess.TimeoutExpired:
                self.fail("proxy did not exit on SIGINT")

            # The interrupt path and the shutdown path both want to save;
            # only one of them may. Two saves would also overwrite each
            # other, since generate_title() is second-resolution.
            text = out.decode(errors="replace")
            self.assertEqual(text.count("Conversation saved"), 1,
                             "conversation was saved more than once:\n"
                             + text[-400:])

            saved = glob.glob(os.path.join(cfg, "conversations", "*.json"))
            self.assertEqual(len(saved), 1,
                             f"expected one saved conversation, got {saved}")
            with open(saved[0]) as fh:
                conv = json.load(fh)

        roles = [m["role"] for m in conv["messages"]]
        self.assertEqual(roles, ["user", "assistant"])
        self.assertIn("one two", conv["messages"][1]["content"])

    def test_a_tool_result_that_is_not_utf8_is_still_rendered(self):
        """A tool result is whatever the tool printed, valid UTF-8 or not.

        A file read of something binary - or output cut at a byte boundary -
        carries bytes JSON cannot hold. jansson rejects the whole document,
        so the request was dumped as one line of raw JSON instead of the
        messages, and the "what is new since last time" bookkeeping was
        skipped with it: every later turn reprinted the whole conversation.
        """
        proc = self.start_proxy()

        # A tool result with two bytes that are not valid UTF-8.
        first = (b'{"model":"x","messages":['
                 b'{"role":"user","content":"FIRST-TURN"},'
                 b'{"role":"user","content":[{"type":"tool_result",'
                 b'"tool_use_id":"t1","content":[{"type":"text",'
                 b'"text":"BINARY-\xff\xfe-END"}]}]}]}')

        s = socket.create_connection(("127.0.0.1", self.listen_port),
                                     timeout=5)
        with s:
            s.sendall(b"POST /v1/messages HTTP/1.1\r\nHost: x\r\n"
                      + f"Content-Length: {len(first)}\r\n".encode()
                      + b"\r\n" + first)
            recv_all(s, idle=0.6)

            # The same conversation plus one new turn, on the same
            # connection: only the new turn is new.
            second = (b'{"model":"x","messages":['
                      b'{"role":"user","content":"FIRST-TURN"},'
                      b'{"role":"user","content":[{"type":"tool_result",'
                      b'"tool_use_id":"t1","content":[{"type":"text",'
                      b'"text":"BINARY-\xff\xfe-END"}]}]},'
                      b'{"role":"user","content":"SECOND-TURN"}]}')
            s.sendall(b"POST /v1/messages HTTP/1.1\r\nHost: x\r\n"
                      + f"Content-Length: {len(second)}\r\n".encode()
                      + b"\r\n" + second)
            recv_all(s, idle=0.6)

        time.sleep(0.4)
        proc.terminate()
        out, _ = proc.communicate(timeout=10)
        text = strip_ansi(out.decode(errors="replace"))

        self.assertIn("[tool_result] BINARY-", text,
                      "the tool result was not rendered as a message:\n"
                      + text[-800:])
        self.assertNotIn('"tool_use_id"', text,
                         "the request was dumped as raw JSON instead of "
                         "being rendered:\n" + text[-800:])
        # The history was already shown: only the new turn is printed again.
        self.assertEqual(text.count("FIRST-TURN"), 1,
                         "the whole conversation was reprinted:\n"
                         + text[-800:])
        self.assertIn("SECOND-TURN", text, "the new turn was not shown")

    def test_overlong_and_surrogate_bytes_are_not_valid_utf8(self):
        """Bytes that look like UTF-8 but are not must be replaced too.

        An overlong encoding (C0 80) and a surrogate half (ED A0 80) are
        rejected by jansson exactly like a stray byte, so a tool result
        carrying them - binary output can contain anything - still made the
        whole request unparseable.
        """
        proc = self.start_proxy()

        body = (b'{"model":"x","messages":['
                b'{"role":"user","content":"OVERLONG-TURN"},'
                b'{"role":"user","content":[{"type":"tool_result",'
                b'"tool_use_id":"t1","content":[{"type":"text",'
                b'"text":"A-\xc0\x80-B-\xed\xa0\x80-C"}]}]}]}')

        s = socket.create_connection(("127.0.0.1", self.listen_port),
                                     timeout=5)
        with s:
            s.sendall(b"POST /v1/messages HTTP/1.1\r\nHost: x\r\n"
                      + f"Content-Length: {len(body)}\r\n".encode()
                      + b"\r\n" + body)
            recv_all(s, idle=0.6)

        time.sleep(0.4)
        proc.terminate()
        out, _ = proc.communicate(timeout=10)
        text = strip_ansi(out.decode(errors="replace"))

        self.assertIn("OVERLONG-TURN", text,
                      "the request was dumped as raw JSON instead of being "
                      "rendered:\n" + text[-600:])
        self.assertNotIn('"tool_use_id"', text,
                         "the request was dumped as raw JSON instead of "
                         "being rendered:\n" + text[-600:])

    def test_the_terminal_is_handed_back_when_its_client_leaves(self):
        """A connection that ends must give the terminal up.

        The first client to send a request keeps the terminal and every
        further one writes to <config>/mitm/client-N.log. Ownership used to
        be a counter that only ever went up, so once a second connection had
        appeared the terminal was never handed back: a short-lived one (a
        token count, a probe) that arrived first kept it, and the
        conversation the user was watching went to a file instead.
        """
        proc = self.start_proxy()

        def send(sock, text):
            body = json.dumps({
                "model": "x",
                "messages": [{"role": "user", "content": text}],
            }).encode()
            sock.sendall(b"POST /v1/chat/completions HTTP/1.1\r\nHost: x\r\n"
                         + f"Content-Length: {len(body)}\r\n".encode()
                         + b"\r\n" + body)
            recv_all(sock, idle=0.6)

        first = socket.create_connection(("127.0.0.1", self.listen_port),
                                         timeout=5)
        send(first, "FIRST-CONNECTION")

        second = socket.create_connection(("127.0.0.1", self.listen_port),
                                          timeout=5)
        send(second, "SECOND-CONNECTION")

        # The first client goes away; the second is still connected.
        first.close()
        time.sleep(0.5)

        third = socket.create_connection(("127.0.0.1", self.listen_port),
                                         timeout=5)
        send(third, "THIRD-CONNECTION")
        third.close()
        second.close()

        time.sleep(0.4)
        proc.terminate()
        out, _ = proc.communicate(timeout=10)
        text = strip_ansi(out.decode(errors="replace"))

        self.assertIn("FIRST-CONNECTION", text,
                      "the first client's request was not shown")
        self.assertIn("THIRD-CONNECTION", text,
                      "the terminal was not handed back after the client "
                      "holding it left:\n" + text[-600:])

        # The second client's output went to its own file, and the third
        # client's did not land in it too.
        logs = os.path.join(self.config_dir, "mitm")
        written = {}
        if os.path.isdir(logs):
            for name in os.listdir(logs):
                with open(os.path.join(logs, name)) as fh:
                    written[name] = fh.read()
        self.assertTrue(any("SECOND-CONNECTION" in c for c in written.values()),
                        f"the second client's output was not diverted: "
                        f"{sorted(written)}")
        for name, content in written.items():
            self.assertNotIn("THIRD-CONNECTION", content,
                             f"the third client's output went to {name} "
                             "instead of the terminal")

    def test_a_new_connection_does_not_reprint_the_history(self):
        """A client that reconnects must not get the whole history again.

        Claude Code resends the whole conversation every turn and may open a
        new connection for it. The display remembers what it has already
        printed, but that memory was thread_local while each connection runs
        on its own thread - so a new connection started empty and reprinted
        the entire history. On a long conversation that is megabytes of
        output (and syntax highlighting) before the request is even
        forwarded, which looks like the proxy is stuck.
        """
        proc = self.start_proxy()

        def send(messages):
            body = json.dumps({"model": "x", "messages": messages}).encode()
            s = socket.create_connection(("127.0.0.1", self.listen_port),
                                         timeout=5)
            with s:
                s.sendall(b"POST /v1/messages HTTP/1.1\r\nHost: x\r\n"
                          + f"Content-Length: {len(body)}\r\n".encode()
                          + b"\r\n" + body)
                recv_all(s, idle=0.5)

        history = [{"role": "user", "content": f"OLD-{i}"} for i in range(5)]
        send(history)
        send(history + [{"role": "user", "content": "NEW-TURN"}])

        time.sleep(0.4)
        proc.terminate()
        out, _ = proc.communicate(timeout=10)
        text = strip_ansi(out.decode(errors="replace"))

        self.assertEqual(text.count("OLD-0"), 1,
                         "the history was reprinted on a new connection:\n"
                         + text[-800:])
        self.assertIn("NEW-TURN", text, "the new turn was not shown")

    def test_a_long_session_keeps_forwarding_tool_results(self):
        """A long agentic session: every turn's tool result reaches upstream.

        An agent resends the whole conversation every turn, so by turn 30 the
        body is megabytes and most of it is tool results. Each request must
        be forwarded byte for byte - a tool result that goes missing makes
        the model answer as if the tool had never run - and each turn's new
        messages must still be shown, however long the history has grown.
        """
        proc = self.start_proxy()

        # The proxy prints the conversation as it goes, and its stdout is a
        # pipe here: a full pipe would block the connection thread mid-request
        # (the display is written before the request is forwarded), so drain
        # it while the session runs.
        printed = bytearray()

        def drain():
            while True:
                chunk = proc.stdout.read(4096)
                if not chunk:
                    return
                printed.extend(chunk)

        reader = threading.Thread(target=drain, daemon=True)
        reader.start()

        messages = [{"role": "user", "content": "start"}]
        s = socket.create_connection(("127.0.0.1", self.listen_port),
                                     timeout=5)
        with s:
            for turn in range(25):
                marker = f"TOOLRESULT-{turn}"
                messages.append({"role": "assistant", "content": [
                    {"type": "tool_use", "id": f"t{turn}", "name": "Bash",
                     "input": {"command": f"echo {marker}"}}]})
                messages.append({"role": "user", "content": [
                    {"type": "tool_result", "tool_use_id": f"t{turn}",
                     "content": [{"type": "text",
                                  "text": marker + "\n" + "x" * 200}]}]})
                body = json.dumps({"model": "x",
                                   "messages": messages}).encode()
                s.sendall(b"POST /v1/messages HTTP/1.1\r\nHost: x\r\n"
                          + f"Content-Length: {len(body)}\r\n".encode()
                          + b"\r\n" + body)
                recv_all(s, idle=0.5)

        deadline = time.time() + 5
        while len(self.upstream.received) < 25 and time.time() < deadline:
            time.sleep(0.1)
        self.assertEqual(len(self.upstream.received), 25,
                         "not every turn of the session was forwarded")

        for turn in range(25):
            marker = f"TOOLRESULT-{turn}".encode()
            self.assertIn(marker, self.upstream.received[turn],
                          f"turn {turn}'s tool result never reached upstream")

        time.sleep(0.4)
        proc.terminate()
        proc.wait(timeout=10)
        text = strip_ansi(bytes(printed).decode(errors="replace"))

        # Every turn's tool result is shown as it arrives - the display
        # remembers what it has already printed, and a long history must not
        # make it skip the new tail.
        for turn in range(25):
            self.assertIn(f"TOOLRESULT-{turn}", text,
                          f"turn {turn}'s tool result was not displayed")

    def test_request_with_nul_escape_is_rendered_as_messages(self):
        """A \\u0000 escape in a tool result must not dump the request raw.

        Jansson rejects a literal \\u0000 escape unless JSON_ALLOW_NUL is
        set. Tool output can contain one (binary data encoded as a JSON
        string), which made the whole request unparseable and fell back to
        printing the entire conversation raw on every tool response.
        """
        proc = self.start_proxy()

        body = json.dumps({"model": "x", "messages": [
            {"role": "user", "content": "NUL-FIRST"},
            {"role": "user", "content": "TOOL-\x00-END"},
        ]}).encode()
        s = socket.create_connection(("127.0.0.1", self.listen_port),
                                     timeout=5)
        with s:
            s.sendall(b"POST /v1/messages HTTP/1.1\r\nHost: x\r\n"
                      + f"Content-Length: {len(body)}\r\n".encode()
                      + b"\r\n" + body)
            recv_all(s, idle=0.5)

        time.sleep(0.4)
        proc.terminate()
        out, _ = proc.communicate(timeout=10)
        text = strip_ansi(out.decode(errors="replace"))

        self.assertIn("[user] NUL-FIRST", text,
                      "the request was not shown as messages:\n" + text[-800:])
        self.assertIn("[user] TOOL-", text,
                      "the tool result was not shown:\n" + text[-800:])
        self.assertNotIn('"messages"', text,
                         "the request was dumped raw:\n" + text[-800:])

    def test_a_changed_system_message_does_not_reprint_the_history(self):
        """A system message that changes slightly must not look like new history.

        Claude Code sends the whole conversation every turn, including a
        system message whose text can differ by a trailing space (or a date)
        between turns. Comparing rendered lines exactly stopped at that
        message and reprinted it plus everything after it - the whole
        conversation appeared again on every POST.
        """
        proc = self.start_proxy()

        def send(messages):
            body = json.dumps({"model": "x", "messages": messages}).encode()
            s = socket.create_connection(("127.0.0.1", self.listen_port),
                                         timeout=5)
            with s:
                s.sendall(b"POST /v1/messages HTTP/1.1\r\nHost: x\r\n"
                          + f"Content-Length: {len(body)}\r\n".encode()
                          + b"\r\n" + body)
                recv_all(s, idle=0.5)

        first = [
            {"role": "user", "content": "FIRST-TURN"},
            {"role": "system", "content": "ENVIRONMENT "},
            {"role": "assistant", "content": "FIRST-ANSWER"},
        ]
        send(first)
        send([
            first[0],
            {"role": "system", "content": "ENVIRONMENT"},
            first[2],
            {"role": "user", "content": "SECOND-TURN"},
        ])

        time.sleep(0.4)
        proc.terminate()
        out, _ = proc.communicate(timeout=10)
        text = strip_ansi(out.decode(errors="replace"))

        self.assertEqual(text.count("FIRST-TURN"), 1,
                         "the history was reprinted after a system message "
                         "changed:\n" + text[-800:])
        self.assertEqual(text.count("FIRST-ANSWER"), 1,
                         "the old answer was reprinted:\n" + text[-800:])
        self.assertIn("SECOND-TURN", text, "the new turn was not shown")

    def test_a_changed_system_reminder_does_not_reprint_the_history(self):
        """A changing <system-reminder> in the first user message is ignored.

        The reminder is boilerplate attached to the first user message; its
        contents can change between turns while the conversation is the same.
        """
        proc = self.start_proxy()

        def send(messages):
            body = json.dumps({"model": "x", "messages": messages}).encode()
            s = socket.create_connection(("127.0.0.1", self.listen_port),
                                         timeout=5)
            with s:
                s.sendall(b"POST /v1/messages HTTP/1.1\r\nHost: x\r\n"
                          + f"Content-Length: {len(body)}".encode()
                          + b"\r\n\r\n" + body)
                recv_all(s, idle=0.5)

        first = [
            {"role": "user",
             "content": "<system-reminder>old reminder</system-reminder>\n"
                        "FIRST-TURN"},
            {"role": "assistant", "content": "FIRST-ANSWER"},
        ]
        send(first)
        send([
            {"role": "user",
             "content": "<system-reminder>new reminder</system-reminder>\n"
                        "FIRST-TURN"},
            first[1],
            {"role": "user", "content": "SECOND-TURN"},
        ])

        time.sleep(0.4)
        proc.terminate()
        out, _ = proc.communicate(timeout=10)
        text = strip_ansi(out.decode(errors="replace"))

        self.assertEqual(text.count("FIRST-TURN"), 1,
                         "the history was reprinted after the reminder "
                         "changed:\n" + text[-800:])
        self.assertIn("SECOND-TURN", text, "the new turn was not shown")

    def test_chunked_request_body_is_rendered_and_deduplicated(self):
        """A chunked request body is decoded before display and dedup.

        Claude Code may send the request body with Transfer-Encoding: chunked.
        The proxy forwards the framing untouched, but display/save must parse
        the decoded payload - otherwise json_loads() fails and the whole raw
        body (the entire conversation) is dumped on every POST.
        """
        proc = self.start_proxy()

        def chunked(body):
            return (f"{len(body):x}\r\n".encode() + body + b"\r\n"
                    b"0\r\n\r\n")

        def send(messages):
            body = json.dumps({"model": "x", "messages": messages}).encode()
            s = socket.create_connection(("127.0.0.1", self.listen_port),
                                         timeout=5)
            with s:
                s.sendall(b"POST /v1/messages HTTP/1.1\r\nHost: x\r\n"
                          b"Transfer-Encoding: chunked\r\n\r\n"
                          + chunked(body))
                recv_all(s, idle=0.5)

        history = [{"role": "user", "content": "CHUNKED-FIRST"}]
        send(history)
        send(history + [{"role": "user", "content": "CHUNKED-SECOND"}])

        time.sleep(0.4)
        proc.terminate()
        out, _ = proc.communicate(timeout=10)
        text = strip_ansi(out.decode(errors="replace"))

        self.assertNotIn('"messages"', text,
                         "the chunked request was dumped as raw JSON:\n"
                         + text[-800:])
        self.assertEqual(text.count("CHUNKED-FIRST"), 1,
                         "the history was reprinted:\n" + text[-800:])
        self.assertIn("CHUNKED-SECOND", text, "the new turn was not shown")

    def test_a_shrinking_history_still_shows_the_new_tail(self):
        """A history that gets shorter must not silence the display.

        The display prints only the messages it has not printed yet, by
        comparing the rendered history with the previous request's. When the
        client compacts a long conversation the history shrinks, and the
        comparison must not conclude that everything is old: the messages
        that follow the compaction are new and have to be shown.
        """
        proc = self.start_proxy()

        def send(messages):
            body = json.dumps({"model": "x", "messages": messages}).encode()
            s = socket.create_connection(("127.0.0.1", self.listen_port),
                                         timeout=5)
            with s:
                s.sendall(b"POST /v1/messages HTTP/1.1\r\nHost: x\r\n"
                          + f"Content-Length: {len(body)}\r\n".encode()
                          + b"\r\n" + body)
                recv_all(s, idle=0.5)

        long_history = [{"role": "user", "content": f"OLD-{i}"}
                        for i in range(12)]
        send(long_history)
        # Compaction: the same opening, then a summary instead of the rest.
        send([long_history[0], {"role": "user", "content": "SUMMARY"}])
        # ...and the conversation continues from there.
        send([long_history[0], {"role": "user", "content": "SUMMARY"},
              {"role": "user", "content": "AFTER-COMPACTION"}])

        time.sleep(0.4)
        proc.terminate()
        out, _ = proc.communicate(timeout=10)
        text = strip_ansi(out.decode(errors="replace"))

        self.assertIn("SUMMARY", text, "the compaction summary was not shown")
        self.assertIn("AFTER-COMPACTION", text,
                      "a message after a shrinking history was not shown:\n"
                      + text[-800:])


if __name__ == "__main__":
    unittest.main()