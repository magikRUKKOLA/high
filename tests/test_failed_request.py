"""A request that fails before producing anything must not be saved.

Every failed run used to leave a conversation holding nothing but the
prompt - one config dir had 93 of them ("run it", "grep it"), all marked
interrupted, none with an answer. An interrupt is different: there the
prompt is what the user typed and may want back.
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
from support import HIGH_BIN   # noqa: E402


class RejectingAPI(http.server.BaseHTTPRequestHandler):
    """Lists a model, then rejects every chat request."""

    def do_GET(self):                        # noqa: N802
        body = json.dumps({"data": [{"id": "test-model",
                                     "object": "model"}]}).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_POST(self):                       # noqa: N802
        body = json.dumps({"error": {"message": "Invalid API Key",
                                     "type": "authentication_error"}}).encode()
        self.send_response(401)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *a):               # silence
        pass


class HtmlAPI(http.server.BaseHTTPRequestHandler):
    """Answers 200 with an HTML page instead of a stream.

    A proxy in front of the model does this when it fails; high used to
    print nothing at all and save an exchange with no reply.
    """

    def do_GET(self):                        # noqa: N802
        body = json.dumps({"data": [{"id": "test-model",
                                     "object": "model"}]}).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_POST(self):                       # noqa: N802
        body = b"<html><body>502 Bad Gateway</body></html>"
        self.send_response(200)
        self.send_header("Content-Type", "text/html")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *a):               # silence
        pass


class NoDoneAPI(http.server.BaseHTTPRequestHandler):
    """Streams an answer and closes without the [DONE] marker.

    llama.cpp always sends it; other servers (and proxies) may not. high
    used to wait for one that could never arrive - until its configured
    timeout, ten hours by default.
    """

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
        chunk = {"choices": [{"delta": {"content": "hello there"}}]}
        try:
            self.wfile.write(b"data: " + json.dumps(chunk).encode() + b"\n\n")
            self.wfile.flush()
        except OSError:
            pass
        # No data: [DONE] - just close.

    def log_message(self, *a):               # silence
        pass


class FailedRequestTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.server = http.server.HTTPServer(("127.0.0.1", 0), RejectingAPI)
        cls.port = cls.server.server_address[1]
        threading.Thread(target=cls.server.serve_forever, daemon=True).start()

    @classmethod
    def tearDownClass(cls):
        cls.server.shutdown()

    def setUp(self):
        self.cfg = tempfile.mkdtemp(prefix="high-fail-")

    def tearDown(self):
        shutil.rmtree(self.cfg, ignore_errors=True)

    def test_rejected_request_saves_nothing(self):
        env = dict(os.environ)
        env["LLM_CONFIG_DIR"] = self.cfg
        p = subprocess.run(
            [HIGH_BIN, "-e", f"http://127.0.0.1:{self.port}/v1",
             "-m", "test-model", "hello"],
            capture_output=True, text=True, env=env, timeout=60,
            stdin=subprocess.DEVNULL)
        conv_dir = os.path.join(self.cfg, "conversations")
        saved = sorted(os.listdir(conv_dir)) if os.path.isdir(conv_dir) else []
        self.assertEqual(saved, [],
                         f"a failed request was saved as a conversation: {saved}")
        # The failure itself must still be reported.
        self.assertIn("Request failed", p.stdout + p.stderr)

    def test_empty_200_is_reported_and_not_saved(self):
        """A 200 with no stream is not an answer.

        An HTML error page from a proxy (or an empty body) used to produce
        silence and a saved conversation holding only the prompt.
        """
        server = http.server.HTTPServer(("127.0.0.1", 0), HtmlAPI)
        port = server.server_address[1]
        threading.Thread(target=server.serve_forever, daemon=True).start()
        try:
            env = dict(os.environ)
            env["LLM_CONFIG_DIR"] = self.cfg
            p = subprocess.run(
                [HIGH_BIN, "-e", f"http://127.0.0.1:{port}/v1",
                 "-m", "test-model", "hello"],
                capture_output=True, text=True, env=env, timeout=60,
                stdin=subprocess.DEVNULL)
        finally:
            server.shutdown()

        self.assertIn("no content", p.stdout + p.stderr,
                      f"an empty 200 was not reported:\n{p.stdout}{p.stderr}")
        conv_dir = os.path.join(self.cfg, "conversations")
        saved = sorted(os.listdir(conv_dir)) if os.path.isdir(conv_dir) else []
        self.assertEqual(saved, [],
                         f"a reply-less exchange was saved: {saved}")

    def test_stream_without_done_marker_does_not_hang(self):
        """A stream that ends without [DONE] must finish the run.

        high waited for a marker that could only arrive during the request,
        so anything but llama.cpp's own SSE left it spinning until its
        timeout (ten hours by default).
        """
        server = http.server.HTTPServer(("127.0.0.1", 0), NoDoneAPI)
        port = server.server_address[1]
        threading.Thread(target=server.serve_forever, daemon=True).start()
        try:
            env = dict(os.environ)
            env["LLM_CONFIG_DIR"] = self.cfg
            started = time.time()
            p = subprocess.run(
                [HIGH_BIN, "-e", f"http://127.0.0.1:{port}/v1",
                 "-m", "test-model", "hello"],
                capture_output=True, text=True, env=env, timeout=30,
                stdin=subprocess.DEVNULL)
            elapsed = time.time() - started
        finally:
            server.shutdown()

        self.assertIn("hello there", p.stdout,
                      f"the answer was not shown:\n{p.stdout}{p.stderr}")
        self.assertLess(elapsed, 20,
                        "high kept waiting for a [DONE] that never came")


if __name__ == "__main__":
    unittest.main()