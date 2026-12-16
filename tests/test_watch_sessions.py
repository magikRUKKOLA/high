"""`high --watch` with no --session shows what is running and lets you pick.

The router reports a sticky session key per request (metadata.user_id and
friends). Without one named on the command line, watch lists the sessions in
flight: an arrow-key list on a terminal, plain lines when stdout is
redirected - so `high --watch > log` keeps working. Picking one follows only
that conversation.
"""

import http.server
import json
import os
import subprocess
import sys
import threading
import time
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from support import HIGH_BIN, sse, strip_ansi   # noqa: E402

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
                     "endpoint": "/v1/messages",
                     "backend": "127.0.0.1:8080",
                     # Producing output right now: decoding.
                     "updated": time.time()},
                    {"session": SESSION_B, "client": "10.0.0.9",
                     "ua": "other-client/1.0", "model": "beta-model",
                     "endpoint": "/v1/chat/completions",
                     "backend": "127.0.0.1:8180",
                     # Quiet for a while: prefilling.
                     "updated": time.time() - 42},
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
            time.sleep(2)
        except OSError:
            pass

    def log_message(self, *a):               # silence
        pass


def start_stub():
    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), SessionStub)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    return server, f"http://127.0.0.1:{server.server_address[1]}"


def run_watch(url, extra_args=None, seconds=2.5):
    cmd = [HIGH_BIN, "--watch", url] + list(extra_args or [])
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT)
    time.sleep(seconds)
    proc.terminate()
    out, _ = proc.communicate(timeout=5)
    return strip_ansi(out.decode(errors="replace"))


class WatchSessionListTest(unittest.TestCase):
    def test_list_is_printed_when_no_session_is_named(self):
        """With stdout redirected there is nobody to pick from: the list
        still has to be printed, and every session stays in view."""
        server, url = start_stub()
        try:
            out = run_watch(url)
        finally:
            server.shutdown()

        self.assertIn("2 sessions in flight", out,
                      f"the session list was not shown:\n{out}")
        # Both keys are listed (shortened), so one can be copied into
        # --session.
        self.assertIn(SESSION_A[:12], out, f"session A missing from the list:\n{out}")
        self.assertIn(SESSION_B[:12], out, f"session B missing from the list:\n{out}")
        # Nothing was picked, so both answers are still followed.
        self.assertIn("ALPHA-ANSWER", out)
        self.assertIn("BETA-ANSWER", out)

    def test_list_shows_the_backend_and_how_long_it_has_been_quiet(self):
        """Which backend serves a session, and how long since its last
        output: a session that has been quiet for a while is prefilling, one
        that keeps writing is decoding."""
        server, url = start_stub()
        # The row is cut to the terminal width, and a redirected stdout has
        # no terminal: COLUMNS is what the width falls back to.
        previous = os.environ.get("COLUMNS")
        os.environ["COLUMNS"] = "200"
        try:
            out = run_watch(url)
        finally:
            server.shutdown()
            if previous is None:
                os.environ.pop("COLUMNS", None)
            else:
                os.environ["COLUMNS"] = previous

        self.assertIn(":8080", out,
                      f"the backend port is missing from the list:\n{out}")
        self.assertIn(":8180", out,
                      f"the backend port is missing from the list:\n{out}")
        # The quiet session's age is shown; the busy one reads as 0s.
        self.assertRegex(out, r"\b4[0-9]s\b",
                         f"the idle time is missing from the list:\n{out}")
        self.assertRegex(out, r"\b0s\b",
                         f"a session producing output should read 0s:\n{out}")

    def test_session_key_filters_the_stream(self):
        """--session matches the router's session key."""
        server, url = start_stub()
        try:
            out = run_watch(url, ["--session", SESSION_B])
        finally:
            server.shutdown()

        self.assertIn("BETA-ANSWER", out,
                      f"the followed session was not rendered:\n{out}")
        self.assertNotIn("ALPHA-ANSWER", out,
                         f"another session leaked into the view:\n{out}")

    def test_no_sessions_in_flight_is_reported(self):
        """An idle router says so instead of printing an empty list."""
        class IdleStub(SessionStub):
            def do_GET(self):                # noqa: N802
                if self.path.startswith("/router/status"):
                    body = json.dumps({"backends": [], "counters": {},
                                       "active": []}).encode()
                    self.send_response(200)
                    self.send_header("Content-Type", "application/json")
                    self.send_header("Content-Length", str(len(body)))
                    self.end_headers()
                    self.wfile.write(body)
                    return
                super().do_GET()

        server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), IdleStub)
        threading.Thread(target=server.serve_forever, daemon=True).start()
        url = f"http://127.0.0.1:{server.server_address[1]}"
        try:
            out = run_watch(url, seconds=2.0)
        finally:
            server.shutdown()

        self.assertIn("no sessions in flight", out,
                      f"an idle router was not reported:\n{out}")



class EmptyObjectStub(SessionStub):
    """An idle router that answers {"active":{}}.

    cjson encodes an empty Lua table as an object unless told otherwise, so
    this is what the router sent before it was fixed - and high treated the
    whole status document as unreadable, printing nothing at all.
    """

    def do_GET(self):                        # noqa: N802
        if self.path.startswith("/router/status"):
            body = json.dumps({"backends": {}, "counters": {},
                               "active": {}}).encode()
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return
        super().do_GET()


class WatchSessionEmptyObjectTest(unittest.TestCase):
    def test_object_shaped_empty_active_list_is_still_a_router(self):
        server = http.server.ThreadingHTTPServer(("127.0.0.1", 0),
                                                EmptyObjectStub)
        threading.Thread(target=server.serve_forever, daemon=True).start()
        url = f"http://127.0.0.1:{server.server_address[1]}"
        try:
            out = run_watch(url, seconds=2.0)
        finally:
            server.shutdown()

        self.assertIn("no sessions in flight", out,
                      f"an idle router was not reported:\n{out}")



class OddStatusStub(SessionStub):
    """A router whose active list holds entries that are not objects."""

    def do_GET(self):                        # noqa: N802
        if self.path.startswith("/router/status"):
            body = json.dumps({"backends": [], "counters": {},
                               "active": [None, "nonsense",
                                          {"session": SESSION_A,
                                           "client": "127.0.0.1"}]}).encode()
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return
        super().do_GET()


class WatchSessionOddStatusTest(unittest.TestCase):
    def test_non_object_entries_are_not_listed(self):
        server = http.server.ThreadingHTTPServer(("127.0.0.1", 0),
                                                OddStatusStub)
        threading.Thread(target=server.serve_forever, daemon=True).start()
        url = f"http://127.0.0.1:{server.server_address[1]}"
        try:
            out = run_watch(url, seconds=2.5)
        finally:
            server.shutdown()

        self.assertIn("1 session in flight", out,
                      f"the real entry was not listed:\n{out}")
        # A null or a string is not a session: no blank row for it.
        rows = [l for l in out.splitlines() if "|" in l and "session" not in l]
        self.assertEqual(rows, [], f"a malformed entry was listed:\n{out}")



class RealStatusStub(SessionStub):
    """Serves a status document captured from the running router.

    Hand-written fixtures only contain what we thought to write; this one
    is what llm.lua actually answers, so it catches shape changes (an
    empty "active" encoded as {} rather than [], say) that invented JSON
    never would.
    """

    def do_GET(self):                        # noqa: N802
        if self.path.startswith("/router/status"):
            with open(os.path.join(os.path.dirname(__file__), "fixtures",
                                   "router_status_idle.json"), "rb") as fh:
                body = fh.read()
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return
        super().do_GET()


class WatchSessionRealStatusTest(unittest.TestCase):
    def test_a_captured_status_document_is_read(self):
        server = http.server.ThreadingHTTPServer(("127.0.0.1", 0),
                                                RealStatusStub)
        threading.Thread(target=server.serve_forever, daemon=True).start()
        url = f"http://127.0.0.1:{server.server_address[1]}"
        try:
            out = run_watch(url, seconds=2.5)
        finally:
            server.shutdown()

        # The captured document has no sessions in flight; watch must say so
        # rather than printing nothing (which is what an unreadable status
        # looked like).
        self.assertIn("no sessions in flight", out,
                      f"a real idle status was not understood:\n{out}")


if __name__ == "__main__":
    unittest.main()