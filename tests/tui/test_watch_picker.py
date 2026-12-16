"""`high --watch` with no --session asks which session to follow.

On a terminal the list of sessions in flight is an arrow-key picker: picking
one filters the event stream to it, Esc follows everything. This drives the
real binary inside a pseudo-terminal and checks that the choice takes effect.
"""

import http.server
import json
import os
import sys
import threading
import time
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from harness import HighTUI   # noqa: E402

sys.path.insert(0, os.path.dirname(os.path.dirname(
    os.path.abspath(__file__))))
from support import HIGH_BIN, sse   # noqa: E402

SESSION_A = "cc:aaaa1111bbbb2222"
SESSION_B = "cc:cccc3333dddd4444"


class SessionStub(http.server.BaseHTTPRequestHandler):
    """A router with two sessions in flight and one answer each."""

    def do_GET(self):                        # noqa: N802
        if self.path.startswith("/router/status"):
            body = json.dumps({
                "backends": [], "counters": {},
                "active": [
                    {"session": SESSION_A, "client": "127.0.0.1",
                     "ua": "claude-cli/2.1", "model": "alpha-model",
                     "endpoint": "/v1/messages"},
                    {"session": SESSION_B, "client": "10.0.0.9",
                     "ua": "other-client/1.0", "model": "beta-model",
                     "endpoint": "/v1/chat/completions"},
                ],
            }).encode()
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

        def text_frame(word):
            return sse({"type": "content_block_delta",
                        "delta": {"type": "text_delta", "text": word}})

        try:
            for rid, session, model, word in (
                    ("r1", SESSION_A, "alpha-model", "ALPHA-ANSWER"),
                    ("r2", SESSION_B, "beta-model", "BETA-ANSWER")):
                self.wfile.write(ev("request_start", id=rid, session=session,
                                    endpoint="/v1/messages", model=model))
                for _ in range(3):
                    self.wfile.write(ev("stream", id=rid, session=session,
                                        endpoint="/v1/messages", model=model,
                                        raw=text_frame(word).decode()))
                self.wfile.write(ev("request_end", id=rid, session=session))
            time.sleep(4)
        except OSError:
            pass

    def log_message(self, *a):               # silence
        pass


class WatchPickerTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.server = http.server.ThreadingHTTPServer(("127.0.0.1", 0),
                                                    SessionStub)
        cls.url = f"http://127.0.0.1:{cls.server.server_address[1]}"
        threading.Thread(target=cls.server.serve_forever, daemon=True).start()

    @classmethod
    def tearDownClass(cls):
        cls.server.shutdown()

    def test_moving_the_cursor_does_not_stack_rows(self):
        """A row wider than the terminal used to wrap, so stepping back one
        line per row left a copy of the list behind on every keypress."""
        # 80 columns: the first row wraps onto a second line while the
        # shorter one does not - so stepping back "one line per row" lands
        # in the wrong place and leaves copies behind.
        tui = HighTUI(binary=HIGH_BIN, args=("--watch", self.url), cols=80)
        try:
            tui.start()
            self.assertTrue(
                tui.wait_for_text("Follow which session?", timeout=10),
                f"the picker never appeared:\n{tui.screen.screen_text()}")
            for key in ("\x1b[B", "\x1b[A", "\x1b[B"):
                tui.send(key)
                # Pump the output: screen_text() only shows what has been
                # read into the emulator.
                time.sleep(0.3)
                tui._drain(0.2)

            text = tui.screen.screen_text()
            self.assertEqual(text.count(SESSION_A[:12]), 1,
                             f"the list was redrawn on top of itself:\n{text}")
            self.assertEqual(text.count(SESSION_B[:12]), 1,
                             f"the list was redrawn on top of itself:\n{text}")
        finally:
            tui.close()

    def test_picking_a_session_follows_only_it(self):
        tui = HighTUI(binary=HIGH_BIN, args=("--watch", self.url))
        try:
            tui.start()
            self.assertTrue(
                tui.wait_for_text("Follow which session?", timeout=10),
                f"the picker never appeared:\n{tui.screen.screen_text()}")
            # Second row: the beta session.
            tui.send("\x1b[B")
            time.sleep(0.3)
            tui.send("\r")

            self.assertTrue(
                tui.wait_for(lambda s: "BETA-ANSWER" in s.screen_text(),
                             timeout=10),
                f"the picked session was not followed:\n{tui.screen.screen_text()}")
            text = tui.screen.screen_text()
            self.assertNotIn("ALPHA-ANSWER", text,
                             f"another session leaked into the view:\n{text}")
        finally:
            tui.close()



class ManySessionsStub(SessionStub):
    """A router with more sessions in flight than fit on a screen."""

    def do_GET(self):                        # noqa: N802
        if self.path.startswith("/router/status"):
            active = [
                {"session": "cc:%02d" % i, "client": "127.0.0.1",
                 "ua": "claude-cli/2.1", "model": "m-%d" % i,
                 "endpoint": "/v1/messages"}
                for i in range(30)
            ]
            body = json.dumps({"backends": [], "counters": {},
                               "active": active}).encode()
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return
        super().do_GET()


class WatchPickerTallListTest(unittest.TestCase):
    """A list taller than the screen must not corrupt itself when scrolled.

    The picker redraws by stepping back over the rows it drew; with more
    rows than fit, that lands in the wrong place and stacks copies.
    """

    @classmethod
    def setUpClass(cls):
        cls.server = http.server.ThreadingHTTPServer(("127.0.0.1", 0),
                                                    ManySessionsStub)
        cls.url = f"http://127.0.0.1:{cls.server.server_address[1]}"
        threading.Thread(target=cls.server.serve_forever, daemon=True).start()

    @classmethod
    def tearDownClass(cls):
        cls.server.shutdown()

    def test_scrolling_a_long_list_does_not_stack_rows(self):
        tui = HighTUI(binary=HIGH_BIN, args=("--watch", self.url),
                      rows=12, cols=100)
        try:
            tui.start()
            self.assertTrue(
                tui.wait_for_text("Follow which session?", timeout=10),
                f"the picker never appeared:\n{tui.screen.screen_text()}")
            for _ in range(6):
                tui.send("\x1b[B")
                time.sleep(0.2)
                tui._drain(0.15)

            text = tui.screen.screen_text()
            # Every visible row appears once: a stacked redraw would repeat
            # the ones that scrolled.
            for i in range(30):
                key = "cc:%02d" % i
                self.assertLessEqual(
                    text.count(key), 1,
                    f"{key} was drawn more than once:\n{text}")
        finally:
            tui.close()


if __name__ == "__main__":
    unittest.main()