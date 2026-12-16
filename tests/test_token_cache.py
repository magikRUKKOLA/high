"""Token-count caching: a count is stored once and reused, but recomputed
when the conversation file changes.

Regression for two bugs:
  * with SQLite compiled out (HIGH_HAVE_SQLITE undefined) nothing was ever
    cached, so `high -l` re-counted every conversation on every run;
  * even with it enabled, a changed conversation kept its old count because
    the cache did not record which revision the count belonged to.

A stub /tokenize server returns one token per input byte, so a longer
conversation yields a different number - and we can see whether high asked
the server again.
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


class TokenizeStub(http.server.BaseHTTPRequestHandler):
    requests = 0

    def do_POST(self):                       # noqa: N802
        length = int(self.headers.get("Content-Length", 0))
        body = self.rfile.read(length)
        try:
            content = json.loads(body).get("content", "")
        except Exception:
            content = ""
        TokenizeStub.requests += 1
        # One token per byte: the count tracks the conversation's length.
        payload = json.dumps({"tokens": [0] * len(content)}).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(payload)))
        self.end_headers()
        self.wfile.write(payload)

    def log_message(self, *a):               # silence
        pass


class TokenCacheTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.server = http.server.HTTPServer(("127.0.0.1", 0), TokenizeStub)
        cls.port = cls.server.server_address[1]
        threading.Thread(target=cls.server.serve_forever, daemon=True).start()

    @classmethod
    def tearDownClass(cls):
        cls.server.shutdown()

    def setUp(self):
        self.cfg = tempfile.mkdtemp(prefix="high-tok-")
        os.makedirs(os.path.join(self.cfg, "conversations"))
        TokenizeStub.requests = 0

    def tearDown(self):
        shutil.rmtree(self.cfg, ignore_errors=True)

    def write_conversation(self, content):
        path = os.path.join(self.cfg, "conversations", "conv.json")
        with open(path, "w") as f:
            json.dump({"messages": [{"role": "user", "content": content}]}, f)
        return path

    def count_tokens(self):
        env = dict(os.environ)
        env["LLM_CONFIG_DIR"] = self.cfg
        env["LLM_API_BASE"] = f"http://127.0.0.1:{self.port}/v1"
        p = subprocess.run([HIGH_BIN, "-tk", "-s", "conv"],
                           capture_output=True, text=True, env=env, timeout=20)
        return p.stdout.strip(), p.stderr

    def test_count_is_cached_then_recomputed_on_change(self):
        self.write_conversation("aaaa")
        first, err = self.count_tokens()
        self.assertTrue(first.isdigit(), f"no token count: {first!r} / {err}")
        after_first = TokenizeStub.requests
        self.assertGreaterEqual(after_first, 1,
                                "the server was never asked to count")

        # Unchanged file: the cached count is reused (no new request).
        second, _ = self.count_tokens()
        self.assertEqual(second, first)
        self.assertEqual(TokenizeStub.requests, after_first,
                         "an unchanged conversation was recounted")

        # Changed file: the count must be recomputed.
        import time
        time.sleep(1.1)                      # ensure a different mtime
        self.write_conversation("aaaa" * 50)
        third, _ = self.count_tokens()
        self.assertNotEqual(third, first,
                            "a changed conversation kept its stale count")
        self.assertGreater(TokenizeStub.requests, after_first,
                           "the server was not asked again after the change")


if __name__ == "__main__":
    unittest.main()