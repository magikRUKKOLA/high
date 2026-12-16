"""Two clients in `high --watch` must not share one output stream.

The first request keeps the terminal; every other concurrent one writes to
<config>/watch/client-N.log. This pins that rule for *all* of a client's
output - the header, the start/end markers and the rendered answer alike.
Printing any of those straight to stdout put a second conversation into the
first one's window (it looked like --watch was repeating itself).
"""

import http.server
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import threading
import time
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from support import HIGH_BIN, sse, strip_ansi   # noqa: E402


class TwoClientStub(http.server.BaseHTTPRequestHandler):
    """Serves one event stream carrying two interleaved requests."""

    served = False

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

        # The real router resumes a reconnected stream at the current
        # position; replaying here would duplicate every event.
        if TwoClientStub.served:
            time.sleep(3)
            return
        TwoClientStub.served = True

        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()

        def ev(kind, **kw):
            kw["kind"] = kind
            return ("data: " + json.dumps(kw) + "\n\n").encode()

        def text_frame(word):
            return sse({"type": "content_block_delta",
                        "delta": {"type": "text_delta", "text": word}})

        try:
            # Both requests are live at the same time: r1 arrives first and
            # owns the terminal, r2 must be diverted to its own log.
            self.wfile.write(ev("request_start", id="r1",
                                endpoint="/v1/messages", model="primary-model"))
            self.wfile.write(ev("stream", id="r1", endpoint="/v1/messages",
                                model="primary-model",
                                raw=text_frame("PRIMARY-ANSWER").decode()))
            self.wfile.write(ev("request_start", id="r2",
                                endpoint="/v1/messages", model="secondary-model"))
            for _ in range(3):
                self.wfile.write(ev("stream", id="r2", endpoint="/v1/messages",
                                    model="secondary-model",
                                    raw=text_frame("SECONDARY-ANSWER").decode()))
                self.wfile.write(ev("stream", id="r1", endpoint="/v1/messages",
                                    model="primary-model",
                                    raw=text_frame("PRIMARY-MORE").decode()))
            self.wfile.write(ev("request_end", id="r2"))
            self.wfile.write(ev("request_end", id="r1"))
        except OSError:
            pass

    def log_message(self, *a):               # silence
        pass


def run_watch(config_dir, seconds=3.0):
    TwoClientStub.served = False
    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), TwoClientStub)
    port = server.server_address[1]
    threading.Thread(target=server.serve_forever, daemon=True).start()
    env = dict(os.environ, LLM_CONFIG_DIR=config_dir)
    try:
        proc = subprocess.Popen(
            [HIGH_BIN, "--watch", f"http://127.0.0.1:{port}"],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=env)
        time.sleep(seconds)
        proc.terminate()
        out, _ = proc.communicate(timeout=5)
    finally:
        server.shutdown()
    return strip_ansi(out.decode(errors="replace"))


class WatchClientIsolationTest(unittest.TestCase):
    def setUp(self):
        self.config_dir = tempfile.mkdtemp(prefix="high-watch-")
        shutil.rmtree(os.path.join(self.config_dir, "watch"), ignore_errors=True)

    def tearDown(self):
        shutil.rmtree(self.config_dir, ignore_errors=True)

    def test_second_client_is_not_written_to_stdout(self):
        out = run_watch(self.config_dir)
        self.assertIn("PRIMARY-ANSWER", out,
                      f"primary client missing from stdout:\n{out}")
        # Nothing belonging to the second request may reach the terminal.
        for leak in ("SECONDARY-ANSWER", "secondary-model"):
            self.assertNotIn(leak, out,
                             f"{leak!r} leaked into the primary's output:\n{out}")

    def test_second_client_is_written_to_its_own_log(self):
        run_watch(self.config_dir)
        watch_dir = os.path.join(self.config_dir, "watch")
        logs = sorted(os.listdir(watch_dir)) if os.path.isdir(watch_dir) else []
        self.assertTrue(logs, f"no per-client log written in {watch_dir}")
        blob = ""
        for name in logs:
            with open(os.path.join(watch_dir, name), errors="replace") as fh:
                blob += strip_ansi(fh.read())
        self.assertIn("SECONDARY-ANSWER", blob,
                      f"second client's answer not in {logs}: {blob!r}")
        # Its header and start marker belong there too.
        self.assertIn("secondary-model", blob)


if __name__ == "__main__":
    unittest.main()