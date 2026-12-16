"""An error frame from the router must be shown, not swallowed.

The router reports a stream it could not finish - the backend died mid-answer
- as an SSE frame carrying {"error": {...}} before [DONE]. high parsed every
other kind of chunk and ignored this one, so a truncated answer looked like
one the model had finished.
"""

import http.server
import json
import os
import shutil
import subprocess
import sys
import tempfile
import threading
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from support import HIGH_BIN   # noqa: E402


class ErrorFrameAPI(http.server.BaseHTTPRequestHandler):
    """Streams half an answer, then the router's error frame."""

    def do_GET(self):                        # noqa: N802
        body = json.dumps({"data": [{"id": "test-model",
                                     "object": "model"}]}).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_POST(self):                       # noqa: N802
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()

        def frame(obj):
            return b"data: " + json.dumps(obj).encode() + b"\n\n"

        try:
            self.wfile.write(frame(
                {"choices": [{"delta": {"content": "half an ans"}}]}))
            # What llm.lua sends when the upstream stops without a
            # finish_reason: the answer is cut short and it says so.
            self.wfile.write(frame({"error": {
                "message": "backend closed the connection before finishing",
                "type": "router_error"}}))
            self.wfile.write(b"data: [DONE]\n\n")
            self.wfile.flush()
        except OSError:
            pass

    def log_message(self, *a):               # silence
        pass


class StreamErrorFrameTest(unittest.TestCase):
    def setUp(self):
        self.cfg = tempfile.mkdtemp(prefix="high-streamerr-")
        self.server = http.server.HTTPServer(("127.0.0.1", 0), ErrorFrameAPI)
        self.port = self.server.server_address[1]
        threading.Thread(target=self.server.serve_forever, daemon=True).start()

    def tearDown(self):
        self.server.shutdown()
        shutil.rmtree(self.cfg, ignore_errors=True)

    def test_the_error_frame_is_shown(self):
        env = dict(os.environ)
        env["LLM_CONFIG_DIR"] = self.cfg
        p = subprocess.run(
            [HIGH_BIN, "-e", f"http://127.0.0.1:{self.port}/v1",
             "-m", "test-model", "hello"],
            capture_output=True, text=True, env=env, timeout=60,
            stdin=subprocess.DEVNULL)
        out = p.stdout + p.stderr
        self.assertIn("half an ans", out,
                      f"the partial answer was not shown:\n{out}")
        self.assertIn("backend closed the connection before finishing", out,
                      "a stream that ended early looked complete - the "
                      f"router's error frame was dropped:\n{out}")


if __name__ == "__main__":
    unittest.main()