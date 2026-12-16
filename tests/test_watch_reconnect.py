"""`high --watch` must survive the router closing /router/events.

The event stream ends whenever the router's deadline passes or a connection
drops; watch reconnects. That used to be done by recursing into follow_events,
so every reconnect added a stack frame and a long-running watch eventually
died ("stuck after a while"). This drives many quick disconnects and checks
watch keeps reconnecting instead of crashing.
"""

import http.server
import json
import os
import socket
import subprocess
import sys
import threading
import time
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from support import HIGH_BIN   # noqa: E402


class RouterStub(http.server.BaseHTTPRequestHandler):
    events_conns = 0

    def do_GET(self):                        # noqa: N802
        if self.path.startswith("/router/events"):
            RouterStub.events_conns += 1
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.end_headers()
            try:
                self.wfile.write(
                    b'data: {"kind":"request_start","endpoint":"/x"}\n\n')
                self.wfile.flush()
            except OSError:
                pass
            # Return -> the stream ends, so watch must reconnect.
        elif self.path.startswith("/router/status"):
            body = json.dumps({"backends": [], "counters": {},
                               "active": []}).encode()
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
        else:
            self.send_response(404)
            self.end_headers()

    def log_message(self, *a):               # silence
        pass


class WatchReconnectTest(unittest.TestCase):
    def test_watch_reconnects_without_dying(self):
        server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), RouterStub)
        port = server.server_address[1]
        threading.Thread(target=server.serve_forever, daemon=True).start()
        self.addCleanup(server.shutdown)

        env = dict(os.environ)
        proc = subprocess.Popen(
            [HIGH_BIN, "--watch", f"http://127.0.0.1:{port}"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=env)
        try:
            time.sleep(3.0)                  # several reconnect cycles
            self.assertIsNone(proc.poll(),
                              "watch exited instead of reconnecting")
            self.assertGreaterEqual(
                RouterStub.events_conns, 2,
                "watch did not reconnect after the stream ended")
        finally:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()


    def test_unreachable_router_is_reported(self):
        """A router that is not there must say so, not sit silent.

        watch printed its banner and then nothing at all - no hint that the
        URL was wrong or the router down.
        """
        # A port nothing listens on: bind it, note the number, release it.
        s = socket.socket()
        s.bind(("127.0.0.1", 0))
        dead_port = s.getsockname()[1]
        s.close()

        proc = subprocess.Popen(
            [HIGH_BIN, "--watch", f"http://127.0.0.1:{dead_port}"],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        try:
            time.sleep(3.0)
            self.assertIsNone(proc.poll(), "watch exited on an unreachable router")
        finally:
            proc.terminate()
            out, _ = proc.communicate(timeout=5)

        text = out.decode(errors="replace")
        self.assertIn("cannot reach", text,
                      f"no warning about the unreachable router:\n{text}")
        # "HTTP 0" is not a status code and says nothing: it means curl never
        # got an answer. The reason has to be in the message, or an operator
        # cannot tell a refused connection from a slow one.
        self.assertNotIn("(HTTP 0)", text,
                         f"failure reported as HTTP 0 with no reason:\n{text}")
        self.assertIn("connect", text.lower(),
                      f"no transport-level reason in the message:\n{text}")

    def test_missing_event_stream_is_reported(self):
        """A router without /router/events must say so.

        The status poll keeps working, so watch looked healthy - the backend
        line updated while no request output ever appeared. An endpoint that
        answers 404 (an older router) was retried in silence.
        """
        class NoEvents(RouterStub):
            def do_GET(self):                # noqa: N802
                if self.path.startswith("/router/events"):
                    body = b"not found"
                    self.send_response(404)
                    self.send_header("Content-Length", str(len(body)))
                    self.end_headers()
                    self.wfile.write(body)
                    return
                super().do_GET()

        server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), NoEvents)
        port = server.server_address[1]
        threading.Thread(target=server.serve_forever, daemon=True).start()
        self.addCleanup(server.shutdown)

        proc = subprocess.Popen(
            [HIGH_BIN, "--watch", f"http://127.0.0.1:{port}"],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        try:
            time.sleep(3.0)
            self.assertIsNone(proc.poll(), "watch exited on a 404 event stream")
        finally:
            proc.terminate()
            out, _ = proc.communicate(timeout=5)

        text = out.decode(errors="replace")
        self.assertIn("cannot follow", text,
                      f"a missing event stream went unreported:\n{text}")
        self.assertIn("404", text, f"the status was not named:\n{text}")

    def test_unparseable_status_is_reported(self):
        """A status document that does not parse must say so.

        watch dropped it in silence: the display simply stopped updating,
        with nothing to tell an operator whether the router was broken or
        their own terminal was.
        """
        class Garbage(RouterStub):
            def do_GET(self):                # noqa: N802
                if self.path.startswith("/router/status"):
                    body = b"{not json at all"
                    self.send_response(200)
                    self.send_header("Content-Type", "application/json")
                    self.send_header("Content-Length", str(len(body)))
                    self.end_headers()
                    self.wfile.write(body)
                    return
                super().do_GET()

        server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Garbage)
        port = server.server_address[1]
        threading.Thread(target=server.serve_forever, daemon=True).start()
        self.addCleanup(server.shutdown)

        proc = subprocess.Popen(
            [HIGH_BIN, "--watch", f"http://127.0.0.1:{port}"],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        try:
            time.sleep(3.0)
            self.assertIsNone(proc.poll(), "watch exited on a bad status body")
        finally:
            proc.terminate()
            out, _ = proc.communicate(timeout=5)

        text = out.decode(errors="replace")
        self.assertIn("cannot parse", text,
                      f"an unparseable status document went unreported:\n{text}")

    def test_slow_router_reports_a_timeout(self):
        """A router that accepts but never answers must say so.

        This is what a stalled worker looks like from outside: the connection
        succeeds and then nothing comes back. Reporting it as "HTTP 0" left
        no way to tell it apart from a refused connection.
        """
        class Stalling(RouterStub):
            def do_GET(self):                # noqa: N802
                time.sleep(5)                # longer than the status timeout
                super().do_GET()

        server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Stalling)
        port = server.server_address[1]
        threading.Thread(target=server.serve_forever, daemon=True).start()
        self.addCleanup(server.shutdown)

        proc = subprocess.run(
            [HIGH_BIN, "--status", f"http://127.0.0.1:{port}"],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=30)
        text = proc.stdout.decode(errors="replace")
        self.assertIn("cannot reach", text,
                      f"no warning about the stalled router:\n{text}")
        self.assertNotIn("(HTTP 0)", text,
                         f"failure reported as HTTP 0 with no reason:\n{text}")
        self.assertTrue("timed out" in text.lower() or "timeout" in text.lower(),
                        f"a timeout was not named as one:\n{text}")


if __name__ == "__main__":
    unittest.main()