"""A quiet request the router still lists must keep the terminal.

`high --watch` hands the terminal to the first client and diverts the rest to
<config>/watch/client-N.log. It takes the terminal back when the request
holding it looks dead - and one of the signals was "no event for this request
in ACTIVE_ID_TTL_SECONDS". A long prefill produces no output at all for
minutes, so a second client arriving in that window took the terminal away
from a request that was still running: the rest of its answer went to a log
file instead of the screen.

The router's own active list is the authority on whether a request is still
running, so silence alone must not count as death while the request is listed
there.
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


class QuietPrimaryStub(http.server.BaseHTTPRequestHandler):
    """r1 streams once, then goes quiet while staying listed as active."""

    served = False

    def do_GET(self):                        # noqa: N802
        if self.path.startswith("/router/status"):
            # r1 is still running: the router keeps listing it.
            body = json.dumps({"backends": [], "counters": {},
                               "active": [{"id": "r1",
                                           "endpoint": "/v1/messages",
                                           "client": "127.0.0.1"}]}).encode()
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

        if QuietPrimaryStub.served:
            time.sleep(3)
            return
        QuietPrimaryStub.served = True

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
            self.wfile.flush()

            # r1 is prefilling: no output for longer than the idle TTL, but
            # the router still reports it as running. A second client starts
            # in that window - it must not take the terminal away.
            def second_client():
                time.sleep(3)
                try:
                    self.wfile.write(ev("request_start", id="r2",
                                        endpoint="/v1/messages",
                                        model="second-model"))
                    for _ in range(3):
                        self.wfile.write(ev("stream", id="r2",
                                            endpoint="/v1/messages",
                                            model="second-model",
                                            raw=text_frame(
                                                "SECOND-ANSWER").decode()))
                    self.wfile.write(ev("request_end", id="r2"))
                    self.wfile.flush()
                except OSError:
                    pass

            t = threading.Thread(target=second_client, daemon=True)
            t.start()
            time.sleep(6)
            t.join(timeout=5)

            # r1 comes back: its answer must still reach the terminal.
            self.wfile.write(ev("stream", id="r1", endpoint="/v1/messages",
                                model="first-model",
                                raw=text_frame("FIRST-ANSWER-MORE").decode()))
            self.wfile.write(ev("request_end", id="r1"))
            self.wfile.flush()
        except OSError:
            pass

    def log_message(self, *a):               # silence
        pass


def run_watch(config_dir, seconds=10.0):
    QuietPrimaryStub.served = False
    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0),
                                            QuietPrimaryStub)
    port = server.server_address[1]
    threading.Thread(target=server.serve_forever, daemon=True).start()
    # A two-second idle window instead of the two-minute default: the point
    # is which signal decides, not how long it takes.
    env = dict(os.environ, LLM_CONFIG_DIR=config_dir,
               HIGH_WATCH_IDLE_TTL="2")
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


class WatchIdleTtlTest(unittest.TestCase):
    def setUp(self):
        self.config_dir = tempfile.mkdtemp(prefix="high-watch-idle-")
        shutil.rmtree(os.path.join(self.config_dir, "watch"),
                      ignore_errors=True)

    def tearDown(self):
        shutil.rmtree(self.config_dir, ignore_errors=True)

    def test_a_quiet_request_the_router_lists_keeps_the_terminal(self):
        out = run_watch(self.config_dir)
        self.assertIn("FIRST-ANSWER", out,
                      f"the first request's answer was not shown:\n{out}")
        self.assertIn("FIRST-ANSWER-MORE", out,
                      "the terminal was taken away from a request the router "
                      "still listed as running - its answer went to a log "
                      f"file instead of the screen:\n{out}")
        self.assertNotIn("SECOND-ANSWER", out,
                         "a second client took the terminal from a request "
                         f"that was still running:\n{out}")


if __name__ == "__main__":
    unittest.main()