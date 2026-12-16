"""A request whose end event never arrives must not keep the terminal.

`high --watch` gives the first client stdout and diverts every other one to
<config>/watch/client-N.log. That assignment was released only by a
request_end event: when one went missing - an older router published two ids
for a single request (one per tool round), or the events stream reconnected
while a request was running - the terminal stayed assigned to that id for
good and every later answer was written to a log file instead. The watch
looked like it had stopped printing, while client-N.log kept growing.

The stub below reproduces exactly that: r1 starts and streams but never ends,
the router stops listing it as active, then r2 arrives.
"""

import http.server
import json
import os
import shutil
import subprocess
import sys
import tempfile
import threading
import time
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from support import HIGH_BIN, sse, strip_ansi   # noqa: E402


class StuckPrimaryStub(http.server.BaseHTTPRequestHandler):
    """r1 never ends; r2 must still reach the terminal."""

    served = False
    r1_active = True

    def do_GET(self):                        # noqa: N802
        if self.path.startswith("/router/status"):
            active = [{"id": "r1", "endpoint": "/v1/messages",
                       "client": "127.0.0.1"}] if StuckPrimaryStub.r1_active else []
            body = json.dumps({"backends": [], "counters": {},
                               "active": active}).encode()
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
        if StuckPrimaryStub.served:
            time.sleep(3)
            return
        StuckPrimaryStub.served = True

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
            self.wfile.write(ev("request_start", id="r1",
                                endpoint="/v1/messages", model="first-model"))
            self.wfile.write(ev("stream", id="r1", endpoint="/v1/messages",
                                model="first-model",
                                raw=text_frame("FIRST-ANSWER").decode()))
            # r1 ends without a request_end event - the case that used to
            # wedge the terminal. The router stops listing it as active.
            time.sleep(2.5)
            StuckPrimaryStub.r1_active = False
            time.sleep(2.0)

            self.wfile.write(ev("request_start", id="r2",
                                endpoint="/v1/messages", model="second-model"))
            for _ in range(3):
                self.wfile.write(ev("stream", id="r2", endpoint="/v1/messages",
                                    model="second-model",
                                    raw=text_frame("SECOND-ANSWER").decode()))
            self.wfile.write(ev("request_end", id="r2"))
        except OSError:
            pass

    def log_message(self, *a):               # silence
        pass


def run_watch(config_dir, seconds=8.0):
    StuckPrimaryStub.served = False
    StuckPrimaryStub.r1_active = True
    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0),
                                             StuckPrimaryStub)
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


class WatchSinkRecoveryTest(unittest.TestCase):
    def setUp(self):
        self.config_dir = tempfile.mkdtemp(prefix="high-watch-stuck-")
        shutil.rmtree(os.path.join(self.config_dir, "watch"),
                      ignore_errors=True)

    def tearDown(self):
        shutil.rmtree(self.config_dir, ignore_errors=True)

    def test_a_request_without_an_end_event_frees_the_terminal(self):
        # The first request's own answer is not asserted on: without its
        # request_end the renderer never flushes what it buffered. What
        # matters is that the *next* request still reaches the terminal.
        out = run_watch(self.config_dir)
        self.assertIn("SECOND-ANSWER", out,
                      "watch stopped printing after a request whose end "
                      f"event never arrived:\n{out}")

    def test_the_second_request_is_not_written_to_a_log(self):
        run_watch(self.config_dir)
        watch_dir = os.path.join(self.config_dir, "watch")
        blob = ""
        if os.path.isdir(watch_dir):
            for name in sorted(os.listdir(watch_dir)):
                with open(os.path.join(watch_dir, name),
                          errors="replace") as fh:
                    blob += strip_ansi(fh.read())
        self.assertNotIn("SECOND-ANSWER", blob,
                         "the second request was diverted to a client log "
                         f"after the first one's end event went missing: {blob!r}")


if __name__ == "__main__":
    unittest.main()