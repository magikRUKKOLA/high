"""Rendering regressions for `high --watch`.

A fake router serves /router/events with a canned SSE stream (the same bytes
llm.lua publishes in the "raw" field of a stream event). watch parses it with
its own SSE parser and renders through StreamDisplay, so this pins what a
tool call, its multi-line command and reasoning look like - without needing a
model or the real router.
"""

import http.server
import json
import os
import re
import socket
import subprocess
import sys
import threading
import time
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from support import HIGH_BIN, sse, strip_ansi   # noqa: E402


class RouterStub(http.server.BaseHTTPRequestHandler):
    """Serves one canned stream on /router/events, then closes."""

    frames = b""
    events_served = 0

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

        RouterStub.events_served += 1
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()

        def ev(kind, **kw):
            kw["kind"] = kind
            return ("data: " + json.dumps(kw) + "\n\n").encode()

        try:
            self.wfile.write(ev("request_start", id="r1",
                                endpoint="/v1/messages", model="m"))
            # The router publishes the raw upstream bytes; watch parses them.
            for chunk in RouterStub.frames.split(b"\x00"):
                if not chunk:
                    continue
                self.wfile.write(ev("stream", id="r1",
                                    endpoint="/v1/messages", model="m",
                                    raw=chunk.decode()))
            self.wfile.write(ev("request_end", id="r1"))
        except OSError:
            pass

    def log_message(self, *a):               # silence
        pass


def run_watch(frames, seconds=2.5, extra_args=None):
    RouterStub.frames = frames
    RouterStub.events_served = 0
    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), RouterStub)
    port = server.server_address[1]
    threading.Thread(target=server.serve_forever, daemon=True).start()
    try:
        cmd = [HIGH_BIN, "--watch", f"http://127.0.0.1:{port}"]
        if extra_args:
            cmd += extra_args
        proc = subprocess.Popen(cmd, stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT)
        time.sleep(seconds)
        proc.terminate()
        out, _ = proc.communicate(timeout=5)
    finally:
        server.shutdown()
    return strip_ansi(out.decode(errors="replace"))


def anthropic_tool_use(name, args_json):
    """An Anthropic-style tool call: content_block_start + input_json_delta."""
    frames = [
        sse({"type": "content_block_start", "index": 0,
             "content_block": {"type": "tool_use", "id": "t1", "name": name}}),
        sse({"type": "content_block_delta", "index": 0,
             "delta": {"type": "input_json_delta",
                       "partial_json": args_json}}),
    ]
    return b"".join(frames)


def run_watch_two_requests(seconds=2.5):
    """Two requests, one per model - for the --session filter."""
    RouterStub.frames = b""
    RouterStub.events_served = 0
    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), TwoRequestStub)
    port = server.server_address[1]
    threading.Thread(target=server.serve_forever, daemon=True).start()
    try:
        proc = subprocess.Popen(
            [HIGH_BIN, "--watch", f"http://127.0.0.1:{port}",
             "--session", "beta"],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        time.sleep(seconds)
        proc.terminate()
        out, _ = proc.communicate(timeout=5)
    finally:
        server.shutdown()
    return strip_ansi(out.decode(errors="replace"))


class TwoRequestStub(http.server.BaseHTTPRequestHandler):
    """Serves one stream per model so --session has something to filter."""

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

        try:
            for rid, model in (("r1", "alpha-model"), ("r2", "beta-model")):
                self.wfile.write(ev("request_start", id=rid,
                                    endpoint="/v1/messages", model=model))
                text = sse({"type": "content_block_delta",
                            "delta": {"type": "text_delta",
                                      "text": f"{model} ANSWER"}})
                self.wfile.write(ev("stream", id=rid, endpoint="/v1/messages",
                                    model=model, raw=text.decode()))
                self.wfile.write(ev("request_end", id=rid))
        except OSError:
            pass

    def log_message(self, *a):               # silence
        pass



class ToolResultStub(http.server.BaseHTTPRequestHandler):
    """One request whose tool output spans several lines."""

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

        try:
            self.wfile.write(ev("request_start", id="r1",
                                endpoint="/v1/messages", model="m"))
            self.wfile.write(ev(
                "stream", id="r1", endpoint="/v1/messages", model="m",
                client="127.0.0.1",
                tool_results=("total 12\n"
                              "drwxr-xr-x 2 www-data 4096 .\n"
                              "-rw-r--r-- 1 www-data   12 notes.txt"),
                raw='data: {"choices":[{"delta":{"content":"done"}}]}\n\n'))
            time.sleep(2)
        except OSError:
            pass

    def log_message(self, *a):               # silence
        pass


def run_watch_with(stub_cls, seconds=2.5):
    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), stub_cls)
    port = server.server_address[1]
    threading.Thread(target=server.serve_forever, daemon=True).start()
    try:
        proc = subprocess.Popen([HIGH_BIN, "--watch", f"http://127.0.0.1:{port}"],
                                stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT)
        time.sleep(seconds)
        proc.terminate()
        out, _ = proc.communicate(timeout=5)
    finally:
        server.shutdown()
    return strip_ansi(out.decode(errors="replace"))



class CapturedEventsStub(http.server.BaseHTTPRequestHandler):
    """Replays events captured from the running router.

    Hand-written fixtures only contain what we thought to write; these are
    real ones (see tests/fixtures/router_events.json), so a field that
    changes name or shape on the router side shows up here.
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
        if not self.path.startswith("/router/events"):
            self.send_response(404)
            self.end_headers()
            return

        with open(os.path.join(os.path.dirname(__file__), "fixtures",
                               "router_events.json")) as fh:
            events = json.load(fh)

        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()
        try:
            for e in events:
                self.wfile.write(
                    ("data: " + json.dumps(e) + "\n\n").encode())
            time.sleep(2)
        except OSError:
            pass

    def log_message(self, *a):               # silence
        pass


class CapturedEventsTest(unittest.TestCase):
    def test_real_events_render_without_crashing(self):
        server = http.server.ThreadingHTTPServer(("127.0.0.1", 0),
                                                CapturedEventsStub)
        port = server.server_address[1]
        threading.Thread(target=server.serve_forever, daemon=True).start()
        try:
            proc = subprocess.Popen([HIGH_BIN, "--watch",
                                     f"http://127.0.0.1:{port}"],
                                    stdout=subprocess.PIPE,
                                    stderr=subprocess.STDOUT)
            time.sleep(3)
            proc.terminate()
            out, _ = proc.communicate(timeout=5)
        finally:
            server.shutdown()

        text = strip_ansi(out.decode(errors="replace"))
        # The captured stream is a real answer: watch must render it rather
        # than choke on the shape.
        self.assertIn("/v1/messages", text,
                      f"the request line was not rendered:\n{text}")
        self.assertNotIn("cannot parse", text.lower(),
                         f"watch could not read the events:\n{text}")



class EscapeToolStub(http.server.BaseHTTPRequestHandler):
    """A tool result carrying terminal escapes, as coloured output does."""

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

        try:
            # The request fields are client-supplied too: a model name or
            # endpoint carrying escapes must not reach the terminal either.
            self.wfile.write(ev("request_start", id="r1",
                                endpoint="/v1/messages\u001b[2J",
                                model="m\u001b[2J"))
            self.wfile.write(ev(
                "stream", id="r1", endpoint="/v1/messages\u001b[2J",
                model="m\u001b[2J",
                client="127.0.0.1",
                tool_results=("\u001b[2J\u001b[Hcleared-screen\n"
                              "plain line"),
                raw='data: {"choices":[{"delta":{"content":"done"}}]}\n\n'))
            time.sleep(2)
        except OSError:
            pass

    def log_message(self, *a):               # silence
        pass


def run_watch_raw(stub_cls, seconds=2.5):
    """Like run_watch_with, but without stripping escapes from the output."""
    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), stub_cls)
    port = server.server_address[1]
    threading.Thread(target=server.serve_forever, daemon=True).start()
    try:
        proc = subprocess.Popen([HIGH_BIN, "--watch", f"http://127.0.0.1:{port}"],
                                stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT)
        time.sleep(seconds)
        proc.terminate()
        out, _ = proc.communicate(timeout=5)
    finally:
        server.shutdown()
    return out.decode(errors="replace")

class WatchRenderTest(unittest.TestCase):

    def test_tool_output_keeps_its_lines(self):
        """A tool result is several lines; they must not be flattened into
        one, and the continuation lines belong under "tool:"."""
        out = run_watch_with(ToolResultStub)
        self.assertIn("total 12", out, f"the first line is missing:\n{out}")
        for want in ("drwxr-xr-x", "-rw-r--r--"):
            idx = out.find(want)
            self.assertGreaterEqual(idx, 0, f"{want!r} was dropped:\n{out}")
            # Indented under "tool:", not starting at column zero.
            line_start = out.rfind("\n", 0, idx) + 1
            self.assertTrue(out[line_start:idx].strip() == "",
                            f"{want!r} is not on its own indented line:\n{out}")

    def test_tool_output_cannot_drive_the_terminal(self):
        """Escapes in tool output must not reach the terminal.

        A command whose output carries colours - or anything else - would
        otherwise move the cursor around: ESC[2J clears everything watch has
        printed so far.
        """
        out = run_watch_raw(EscapeToolStub)
        self.assertIn("cleared-screen", out,
                      f"the tool line is missing:\n{out}")
        self.assertNotIn("\x1b[2J", out,
                         "a clear-screen sequence from a tool result reached "
                         "the terminal")

    def test_tool_command_keeps_newlines(self):
        """A multi-line command must render on separate lines, not collapsed."""
        frames = anthropic_tool_use(
            "Bash", json.dumps({"command": "echo one\necho two\necho three"}))
        out = run_watch(frames)
        self.assertIn("echo one", out)
        # Each line of the command must be on its own output line.
        for want in ("echo one", "echo two", "echo three"):
            idx = out.find(want)
            self.assertGreaterEqual(idx, 0, f"missing {want!r}:\n{out}")
        lines = [l.strip() for l in out.splitlines()]
        self.assertIn("echo one", lines)
        self.assertIn("echo two", lines)
        self.assertIn("echo three", lines)

    def test_reasoning_uses_a_think_tag_not_the_word(self):
        frames = b"".join([
            sse({"type": "content_block_delta",
                 "delta": {"type": "thinking_delta", "thinking": "hmm"}}),
            sse({"type": "content_block_delta",
                 "delta": {"type": "text_delta", "text": "answer"}}),
        ])
        out = run_watch(frames)
        tag_open = "<th" + "ink>"
        self.assertIn(tag_open, out, f"no think-open tag:\n{out}")
        # The bare word must not leak as prose (only inside the tags).
        for line in out.splitlines():
            self.assertNotEqual(line.strip(), "thinking",
                                f"bare 'thinking' leaked:\n{out}")

    def test_edit_diff_fence_is_intact(self):
        """An Edit renders a ```diff block whose fence is on its own line."""
        frames = anthropic_tool_use(
            "Edit",
            json.dumps({"file_path": "/tmp/x", "old_string": "a\nb",
                        "new_string": "a\nc"}))
        out = run_watch(frames)
        self.assertIn("```diff", out, f"no diff fence:\n{out}")
        # The opening fence must be followed by a newline (not glued to the
        # first -/+ line), or highlighting breaks.
        self.assertNotRegex(out, r"```diff[^\n]")
        # Both sides of the edit must render inside the block.
        self.assertIn("-a", out)
        self.assertIn("+c", out)

    def test_repeated_name_in_one_call_is_not_split(self):
        """A server that repeats function.name on every delta of one call
        must still render a single block, not one per chunk."""
        frames = b"".join([
            sse({"choices": [{"delta": {"tool_calls": [
                {"index": 0, "id": "t1", "function": {
                    "name": "Bash", "arguments": '{"command":"echo '}}]}}]}),
            sse({"choices": [{"delta": {"tool_calls": [
                {"index": 0, "function": {
                    "name": "Bash", "arguments": 'ONE"}'}}]}}]}),
        ])
        out = run_watch(frames)
        # Splitting the call would close the block after "echo " and start a
        # new one for the rest, so the command never appears whole.
        self.assertIn("echo ONE", out,
                      f"the call was split across blocks:\n{out}")

    def test_parallel_tool_calls_render_separately(self):
        """Two tool calls in one turn must not merge into a single block.

        Each call arrives as its own event; without closing the previous one
        their arguments ran together, so two Bash commands rendered as
        "echo FIRSTecho SECOND" inside one code block.
        """
        frames = b"".join([
            sse({"choices": [{"delta": {"tool_calls": [
                {"index": 0, "id": "t1", "function": {
                    "name": "Bash",
                    "arguments": json.dumps({"command": "echo FIRST"})}}]}}]}),
            sse({"choices": [{"delta": {"tool_calls": [
                {"index": 1, "id": "t2", "function": {
                    "name": "Bash",
                    "arguments": json.dumps({"command": "echo SECOND"})}}]}}]}),
        ])
        out = run_watch(frames)
        self.assertIn("echo FIRST", out, f"first call missing:\n{out}")
        self.assertIn("echo SECOND", out, f"second call missing:\n{out}")
        self.assertNotIn("echo FIRSTecho SECOND", out,
                         f"the two calls were merged into one block:\n{out}")

    def test_parallel_anthropic_tool_calls_render_separately(self):
        """The same for Anthropic-style streams: each tool_use block is its
        own call, even though both carry the same tool name."""
        frames = b"".join([
            sse({"type": "content_block_start", "index": 0,
                 "content_block": {"type": "tool_use", "id": "t1",
                                   "name": "Bash"}}),
            sse({"type": "content_block_delta", "index": 0,
                 "delta": {"type": "input_json_delta",
                           "partial_json": json.dumps(
                               {"command": "echo FIRST"})}}),
            sse({"type": "content_block_start", "index": 1,
                 "content_block": {"type": "tool_use", "id": "t2",
                                   "name": "Bash"}}),
            sse({"type": "content_block_delta", "index": 1,
                 "delta": {"type": "input_json_delta",
                           "partial_json": json.dumps(
                               {"command": "echo SECOND"})}}),
        ])
        out = run_watch(frames)
        self.assertIn("echo FIRST", out, f"first call missing:\n{out}")
        self.assertIn("echo SECOND", out, f"second call missing:\n{out}")
        self.assertNotIn("echo FIRSTecho SECOND", out,
                         f"the two calls were merged into one block:\n{out}")

    def test_session_filter_follows_one_request_only(self):
        """--session SUBSTR must hide the requests it does not match.

        The flag was parsed and documented but never used: every request was
        rendered no matter what was passed.
        """
        out = run_watch_two_requests()
        self.assertIn("beta-model ANSWER", out,
                      f"the matching request is missing:\n{out}")
        self.assertNotIn("alpha-model ANSWER", out,
                         f"--session did not filter the other request:\n{out}")

    def test_tool_call_without_index_still_renders(self):
        """A tool call whose deltas carry no `index` must still be shown.

        Some OpenAI-compatible servers omit it on the continuation chunks of
        a single-call stream. The parser only recorded a name/arguments for a
        known slot, so such a call rendered as nothing at all.
        """
        args = json.dumps({"command": "echo no-index-here"})
        frames = b"".join([
            sse({"choices": [{"delta": {"tool_calls": [
                {"id": "t1", "function": {"name": "Bash",
                                          "arguments": ""}}]}}]}),
            sse({"choices": [{"delta": {"tool_calls": [
                {"function": {"arguments": args}}]}}]}),
        ])
        out = run_watch(frames)
        self.assertIn("echo no-index-here", out,
                      f"an index-less tool call was dropped:\n{out}")

    def test_openai_tool_call_keeps_newlines(self):
        """OpenAI-dialect tool_calls deltas (high's own traffic) must keep the
        command's newlines, not collapse them."""
        args = json.dumps({"command": "echo one\necho two\necho three"})
        frames = sse({"choices": [{"delta": {"tool_calls": [
            {"index": 0, "id": "t1",
             "function": {"name": "Bash", "arguments": args}}]}}]})
        out = run_watch(frames)
        for want in ("echo one", "echo two", "echo three"):
            self.assertIn(want, out, f"missing {want!r}:\n{out}")
        lines = [l.strip() for l in out.splitlines()]
        for want in ("echo one", "echo two", "echo three"):
            self.assertIn(want, lines,
                          f"{want!r} not on its own line:\n{out}")


if __name__ == "__main__":
    unittest.main()