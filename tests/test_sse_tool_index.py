"""A tool call with an absurd index must not crash high.

The SSE parser sizes its per-call state from the `index` field of a
tool_calls delta. A server (or a corrupted frame) sending a huge index made
it resize the vectors to that many slots - an out-of-memory abort, or a
negative size after the int cast.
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


class HugeToolIndexAPI(http.server.BaseHTTPRequestHandler):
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
            self.wfile.write(frame({"choices": [{"delta": {"tool_calls": [{
                "index": 2147483647,
                "id": "call_1",
                "function": {"name": "Bash", "arguments": "{}"}}]}}]}))
            self.wfile.write(frame({"choices": [{"delta": {},
                                                 "finish_reason": "stop"}]}))
            self.wfile.write(b"data: [DONE]\n\n")
            self.wfile.flush()
        except OSError:
            pass

    def log_message(self, *a):               # silence
        pass


class HugeToolIndexTest(unittest.TestCase):
    def setUp(self):
        self.cfg = tempfile.mkdtemp(prefix="high-toolidx-")
        self.server = http.server.HTTPServer(("127.0.0.1", 0),
                                             HugeToolIndexAPI)
        self.port = self.server.server_address[1]
        threading.Thread(target=self.server.serve_forever, daemon=True).start()

    def tearDown(self):
        self.server.shutdown()
        shutil.rmtree(self.cfg, ignore_errors=True)

    def test_a_huge_tool_index_does_not_crash(self):
        env = dict(os.environ)
        env["LLM_CONFIG_DIR"] = self.cfg
        p = subprocess.run(
            [HIGH_BIN, "-e", f"http://127.0.0.1:{self.port}/v1",
             "-m", "test-model", "hello"],
            capture_output=True, text=True, env=env, timeout=60,
            stdin=subprocess.DEVNULL)
        out = p.stdout + p.stderr
        self.assertEqual(p.returncode, 0,
                         f"high crashed on a huge tool index:\n{out}")
        self.assertIn("Bash", out,
                      f"the tool call was not shown:\n{out}")


if __name__ == "__main__":
    unittest.main()