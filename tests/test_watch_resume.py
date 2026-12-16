"""A reconnecting watch must ask for the events it missed.

The router closes /router/events at its deadline (and any network hiccup ends
the stream), so a long-running watch reconnects regularly. It used to start
from "now" every time, silently dropping whatever happened in between - a
request's start marker, or its end (which left the terminal assigned to a
request that was over). Every event carries a sequence number now; the
reconnect must pass it back as ?since=.
"""

import http.server
import json
import os
import subprocess
import sys
import threading
import time
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from support import HIGH_BIN   # noqa: E402


class ResumeStub(http.server.BaseHTTPRequestHandler):
    """Serves three events, closes the stream, and records what is asked for."""

    paths = []
    lock = threading.Lock()

    def do_GET(self):                        # noqa: N802
        if self.path.startswith("/router/status"):
            body = json.dumps({"backends": [], "counters": {},
                               "active": []}).encode()
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return
        if not self.path.startswith("/router/events"):
            self.send_response(404)
            self.end_headers()
            return

        with ResumeStub.lock:
            ResumeStub.paths.append(self.path)

        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()

        def ev(kind, seq, **kw):
            kw["kind"] = kind
            kw["seq"] = seq
            return ("data: " + json.dumps(kw) + "\n\n").encode()

        try:
            # A short stream that ends on its own: watch reconnects.
            self.wfile.write(ev("request_start", 1, id="r1",
                                endpoint="/v1/messages", model="m"))
            self.wfile.write(ev("stream", 2, id="r1", endpoint="/v1/messages",
                                model="m",
                                raw='data: {"choices":[{"delta":'
                                    '{"content":"hello"}}]}\n\n'))
            self.wfile.write(ev("request_end", 3, id="r1"))
        except OSError:
            pass

    def log_message(self, *a):               # silence
        pass


class WatchResumeTest(unittest.TestCase):
    def test_reconnect_asks_for_the_events_it_missed(self):
        ResumeStub.paths = []
        server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), ResumeStub)
        port = server.server_address[1]
        threading.Thread(target=server.serve_forever, daemon=True).start()
        proc = subprocess.Popen(
            [HIGH_BIN, "--watch", f"http://127.0.0.1:{port}"],
            stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT)
        try:
            deadline = time.time() + 20
            while time.time() < deadline:
                with ResumeStub.lock:
                    if len(ResumeStub.paths) >= 2:
                        break
                time.sleep(0.25)
        finally:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
            server.shutdown()

        with ResumeStub.lock:
            paths = list(ResumeStub.paths)
        self.assertGreaterEqual(len(paths), 2,
                                f"watch never reconnected: {paths}")
        # The first connection has nothing to resume from; the second must
        # ask for everything after the last event it saw (seq 3).
        self.assertNotIn("since=", paths[0],
                         f"the first connect asked to resume: {paths[0]}")
        self.assertIn("since=3", paths[1],
                      "a reconnect did not ask for the events it missed "
                      f"(it would lose them): {paths}")


if __name__ == "__main__":
    unittest.main()