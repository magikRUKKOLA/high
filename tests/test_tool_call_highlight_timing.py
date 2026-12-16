"""A streamed tool command is highlighted when it is complete, not at the end.

The highlighter renders a line only once its newline arrives. A tool call's
command is streamed as JSON fragments and the newline was only emitted when
the whole call finished, so the command sat there unhighlighted (ghost text)
until the block closed - a visible pause before the colours appeared, at the
end of every [tool: Bash] block.

The timing is what matters here, so the test reads it from the debug log:
the line must be highlighted while the call is still open, not when it ends.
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
from support import HIGH_BIN, sse   # noqa: E402

# How long the stub waits between the command being complete and the call
# ending. The highlight must land in that window.
PAUSE_SECONDS = 2.5


class ToolCallStub(http.server.BaseHTTPRequestHandler):
    """Streams a Bash tool call, then waits before ending it."""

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

        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()

        def ev(kind, **kw):
            kw["kind"] = kind
            return ("data: " + json.dumps(kw) + "\n\n").encode()

        def stream(raw):
            return ev("stream", id="r1", endpoint="/v1/messages", model="m",
                      raw=raw.decode())

        try:
            self.wfile.write(ev("request_start", id="r1",
                                endpoint="/v1/messages", model="m"))
            self.wfile.write(stream(sse({
                "type": "content_block_start", "index": 0,
                "content_block": {"type": "tool_use", "id": "t1",
                                  "name": "Bash"}})))
            # The command arrives in fragments, as the model emits them.
            for part in ['{"comm', 'and": "echo ', 'hello-tool', ' world"}']:
                self.wfile.write(stream(sse({
                    "type": "content_block_delta", "index": 0,
                    "delta": {"type": "input_json_delta",
                              "partial_json": part}})))
                self.wfile.flush()
                time.sleep(0.2)
            # The command is complete here; the call is not.
            time.sleep(PAUSE_SECONDS)
            self.wfile.write(stream(sse({"type": "content_block_stop",
                                         "index": 0})))
            self.wfile.write(ev("request_end", id="r1"))
        except OSError:
            pass

    def log_message(self, *a):               # silence
        pass


def log_time(line):
    """The [HH:MM:SS.ffffff] prefix of a debug log line, in seconds."""
    m = re.match(r"\[(\d+):(\d+):(\d+)\.(\d+)\]", line)
    if not m:
        return None
    h, mi, s, frac = (int(m.group(1)), int(m.group(2)), int(m.group(3)),
                      m.group(4))
    return h * 3600 + mi * 60 + s + float("0." + frac)


class ToolCallHighlightTimingTest(unittest.TestCase):
    def test_the_command_is_highlighted_before_the_call_ends(self):
        server = http.server.ThreadingHTTPServer(("127.0.0.1", 0),
                                                ToolCallStub)
        port = server.server_address[1]
        threading.Thread(target=server.serve_forever, daemon=True).start()
        cfg = tempfile.mkdtemp(prefix="high-toolhl-")
        log_path = os.path.join(cfg, "watch.log")
        try:
            proc = subprocess.Popen(
                [HIGH_BIN, "--watch", f"http://127.0.0.1:{port}",
                 "-d", "--log-file", log_path],
                stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT,
                env=dict(os.environ, LLM_CONFIG_DIR=cfg))
            time.sleep(6)
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
        finally:
            server.shutdown()

        with open(log_path, errors="replace") as fh:
            lines = fh.read().splitlines()

        # The fence opens the block; the highlighter reports the line it
        # renders; the close fence ends the call.
        fence_at = None
        highlight_at = None
        close_at = None
        for line in lines:
            t = log_time(line)
            if t is None:
                continue
            if fence_at is None and "OUTPUTTING fence: '```bash" in line:
                fence_at = t
            elif fence_at is not None and highlight_at is None and \
                    "[HL] Complete line" in line:
                highlight_at = t
            elif highlight_at is not None and close_at is None and \
                    "CLOSE_FENCE" in line:
                close_at = t

        self.assertIsNotNone(fence_at, "the tool call's code block never opened")
        self.assertIsNotNone(highlight_at,
                             "the command line was never highlighted")
        self.assertIsNotNone(close_at, "the tool call's block never closed")
        gap = close_at - highlight_at
        self.assertGreater(
            gap, PAUSE_SECONDS / 2,
            "the command was highlighted only when the call ended "
            f"({gap:.2f}s before the closing fence, the stub waits "
            f"{PAUSE_SECONDS}s): the line is not closed when its value is "
            "complete, so the highlighter holds it back")


if __name__ == "__main__":
    unittest.main()