"""A highlighter that ends its output mid-escape must not hang the client.

`highlight` is a separate process; if it dies or is killed while writing,
the last thing on the pipe can be a lone ESC with no sequence after it.
Deciding whether to add a newline scanned backwards for the start of that
sequence and, finding none, looped forever - so high froze mid-answer with
no way out but SIGKILL (SIGINT only sets a flag).

The stub below stands in for `highlight`: it answers --list-scripts so
python counts as a supported language, then emits a line ending in ESC.
"""

import http.server
import json
import os
import shutil
import stat
import subprocess
import sys
import tempfile
import threading
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from support import HIGH_BIN   # noqa: E402


class CodeBlockAPI(http.server.BaseHTTPRequestHandler):
    """Streams an answer containing a fenced code block."""

    def do_GET(self):                        # noqa: N802
        body = json.dumps({"data": [{"id": "test-model",
                                     "object": "model"}]}).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_POST(self):                       # noqa: N802
        length = int(self.headers.get("Content-Length") or 0)
        if length:
            self.rfile.read(length)
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()
        text = "Here is code:\n```python\nprint(1)\n```\ndone"
        for i in range(0, len(text), 8):
            chunk = {"choices": [{"delta": {"content": text[i:i + 8]}}]}
            try:
                self.wfile.write(b"data: " + json.dumps(chunk).encode() + b"\n\n")
                self.wfile.flush()
            except OSError:
                return
        try:
            self.wfile.write(b"data: [DONE]\n\n")
            self.wfile.flush()
        except OSError:
            pass

    def log_message(self, *a):               # silence
        pass


# Answers --list-scripts (so the code block is highlighted at all), then
# writes a line whose last byte is an ESC that starts no sequence. It waits
# for input first so high sees the output while it is still streaming.
STUB_HIGHLIGHTER = """#!/bin/sh
for arg in "$@"; do
  case "$arg" in
    --list-scripts*) printf 'python: Python\\n'; exit 0 ;;
  esac
done
read -r _line
printf 'HIGHLIGHTED\\033[31m text\\033'
sleep 1
exit 0
"""


class HighlighterOutputTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.server = http.server.HTTPServer(("127.0.0.1", 0), CodeBlockAPI)
        cls.port = cls.server.server_address[1]
        threading.Thread(target=cls.server.serve_forever, daemon=True).start()

    @classmethod
    def tearDownClass(cls):
        cls.server.shutdown()

    def setUp(self):
        self.cfg = tempfile.mkdtemp(prefix="high-hl-")
        # A PATH holding our stub `highlight` ahead of the real one.
        self.bindir = tempfile.mkdtemp(prefix="high-hl-bin-")
        path = os.path.join(self.bindir, "highlight")
        with open(path, "w") as fh:
            fh.write(STUB_HIGHLIGHTER)
        os.chmod(path, os.stat(path).st_mode | stat.S_IEXEC | stat.S_IXGRP
                 | stat.S_IXOTH)

    def tearDown(self):
        shutil.rmtree(self.cfg, ignore_errors=True)
        shutil.rmtree(self.bindir, ignore_errors=True)

    def test_truncated_escape_from_highlighter_does_not_hang(self):
        env = dict(os.environ)
        env["LLM_CONFIG_DIR"] = self.cfg
        env["PATH"] = self.bindir + os.pathsep + env.get("PATH", "")
        # Markdown formatting is what forks the highlighter.
        env["LLM_FORMAT_MARKDOWN"] = "1"

        try:
            p = subprocess.run(
                [HIGH_BIN, "-e", f"http://127.0.0.1:{self.port}/v1",
                 "-m", "test-model", "hello"],
                capture_output=True, text=True, env=env, timeout=30,
                stdin=subprocess.DEVNULL)
        except subprocess.TimeoutExpired:
            self.fail("high hung on highlighter output ending in a lone ESC")

        # The answer still has to come out - the run must not be cut short.
        self.assertIn("done", p.stdout, f"answer was lost:\n{p.stdout}")


if __name__ == "__main__":
    unittest.main()