"""Token accounting: the count comes from the server and is cached in SQLite.

`high` asks POST /tokenize how long a conversation is, then stores the answer
in <config>/search-index.db so the lister can show it without re-counting.
A fake API stands in for llama-server here; servers that do not implement
/tokenize simply leave the count unknown (see APIClient::count_tokens).
"""

import json
import re
import os
import socket
import sqlite3
import subprocess
import sys
import tempfile
import threading
import time
import unittest

sys.path.insert(0, os.path.dirname(os.path.dirname(
    os.path.abspath(__file__))))
from support import HIGH_BIN, free_port   # noqa: E402


class FakeAPI:
    """Answers /v1/models, /v1/chat/completions and /v1/tokenize."""

    def __init__(self, token_count=42, support_tokenize=True,
                 max_body=None):
        self.token_count = token_count
        self.support_tokenize = support_tokenize
        # When set, bodies larger than this are rejected with 413 - the way
        # a proxy in front of llama-server answers an oversized request.
        self.max_body = max_body
        self.port = free_port()
        self._sock = socket.socket()
        self._sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self._sock.bind(("127.0.0.1", self.port))
        self._sock.listen(8)
        self._stop = False
        self.tokenize_calls = 0
        self._thread = threading.Thread(target=self._serve, daemon=True)

    def start(self):
        self._thread.start()
        return self

    def _reply(self, conn, payload, ctype="application/json"):
        body = json.dumps(payload).encode() if not isinstance(payload, bytes) \
            else payload
        head = (f"HTTP/1.1 200 OK\r\nContent-Type: {ctype}\r\n"
                f"Content-Length: {len(body)}\r\nConnection: close\r\n\r\n")
        conn.sendall(head.encode() + body)

    def _serve(self):
        while not self._stop:
            try:
                conn, _ = self._sock.accept()
            except OSError:
                break
            with conn:
                data = b""
                conn.settimeout(5)
                while b"\r\n\r\n" not in data:
                    chunk = conn.recv(4096)
                    if not chunk:
                        break
                    data += chunk
                head, _, rest = data.partition(b"\r\n\r\n")
                clen = 0
                for line in head.split(b"\r\n"):
                    if line.lower().startswith(b"content-length:"):
                        clen = int(line.split(b":")[1].strip())
                while len(rest) < clen:
                    rest += conn.recv(4096)

                request_line = head.split(b"\r\n", 1)[0]
                path = request_line.split(b" ")[1] if b" " in request_line else b"/"

                try:
                    if path.endswith(b"/tokenize"):
                        self.tokenize_calls += 1
                        if (self.max_body is not None
                                and len(rest) > self.max_body):
                            conn.sendall(b"HTTP/1.1 413 Payload Too Large\r\n"
                                         b"Content-Length: 0\r\n"
                                         b"Connection: close\r\n\r\n")
                            continue
                        if not self.support_tokenize:
                            # Servers without the endpoint answer 404.
                            conn.sendall(b"HTTP/1.1 404 Not Found\r\n"
                                         b"Content-Length: 0\r\n"
                                         b"Connection: close\r\n\r\n")
                            continue
                        # Report a fixed, easily asserted count.
                        self._reply(conn, {"tokens": [0] * self.token_count})
                    elif path.endswith(b"/chat/completions"):
                        sse = (b'data: {"choices":[{"delta":{"content":"hi"}}]}\n\n'
                               b'data: [DONE]\n\n')
                        conn.sendall(
                            b"HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                            + f"Content-Length: {len(sse)}\r\n".encode()
                            + b"Connection: close\r\n\r\n" + sse)
                    else:
                        self._reply(conn, {"data": [{"id": "fake-model"}]})
                except OSError:
                    pass

    def stop(self):
        self._stop = True
        try:
            self._sock.close()
        except OSError:
            pass


class TokenCountTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.config_dir = self.tmp.name
        os.makedirs(os.path.join(self.config_dir, "conversations"),
                    exist_ok=True)
        self.api = FakeAPI().start()

    def tearDown(self):
        self.api.stop()
        self.tmp.cleanup()

    def run_high(self, *args, timeout=30):
        env = dict(os.environ)
        env["LLM_CONFIG_DIR"] = self.config_dir
        env["LLM_API_BASE"] = f"http://127.0.0.1:{self.api.port}/v1"
        return subprocess.run([HIGH_BIN, *args], capture_output=True,
                              text=True, timeout=timeout, env=env)

    def test_token_count_is_stored_after_a_chat(self):
        proc = self.run_high("-m", "fake-model", "-F", "hello there")
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertGreaterEqual(self.api.tokenize_calls, 1,
                                "/tokenize was never called")

        db_path = os.path.join(self.config_dir, "search-index.db")
        self.assertTrue(os.path.exists(db_path), "no search index was written")

        con = sqlite3.connect(db_path)
        try:
            rows = con.execute(
                "SELECT title, tokens FROM conversations").fetchall()
        finally:
            con.close()

        counts = [t for _, t in rows if t is not None]
        self.assertTrue(counts, f"no token count stored (rows={rows})")
        self.assertIn(42, counts)

    def test_tokens_option_counts_piped_input(self):
        """`high -tk` with no conversation counts what arrives on stdin."""
        proc = subprocess.run([HIGH_BIN, "-tk"],
                              input="count these words please",
                              capture_output=True, text=True, timeout=30,
                              env={**os.environ,
                                   "LLM_CONFIG_DIR": self.config_dir,
                                   "LLM_API_BASE":
                                       f"http://127.0.0.1:{self.api.port}/v1"})
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(proc.stdout.strip(), "42",
                         f"unexpected output: {proc.stdout!r}")

    def test_missing_tokenize_endpoint_is_not_fatal(self):
        """A server without /tokenize still saves, just with no count."""
        self.api.stop()
        self.api = FakeAPI(support_tokenize=False).start()

        proc = subprocess.run(
            [HIGH_BIN, "-m", "fake-model", "-F", "hello"],
            capture_output=True, text=True, timeout=60,
            env={**os.environ,
                 "LLM_CONFIG_DIR": self.config_dir,
                 "LLM_API_BASE": f"http://127.0.0.1:{self.api.port}/v1"})
        # The chat must still complete; only the count is missing.
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertGreaterEqual(self.api.tokenize_calls, 1)

        db_path = os.path.join(self.config_dir, "search-index.db")
        if not os.path.exists(db_path):
            return   # nothing indexed at all - also acceptable
        con = sqlite3.connect(db_path)
        try:
            rows = con.execute("SELECT tokens FROM conversations").fetchall()
        finally:
            con.close()
        self.assertTrue(all(t is None for (t,) in rows),
                        f"a count was stored without /tokenize: {rows}")


    def test_tokens_option_prints_the_count(self):
        """`high --tokens TITLE` prints the count instead of the history."""
        conv_dir = os.path.join(self.config_dir, "conversations")
        with open(os.path.join(conv_dir, "conv_x.json"), "w") as fh:
            json.dump({"messages": [{"role": "user", "content": "hi"}],
                       "model": "fake-model"}, fh)

        # -tk combines with -s/-S; without either it counts piped input.
        proc = self.run_high("-tk", "-s", "conv_x")
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(proc.stdout.strip(), "42",
                         f"unexpected output: {proc.stdout!r}")
        # The count is cached for the lister as a side effect.
        con = sqlite3.connect(os.path.join(self.config_dir,
                                           "search-index.db"))
        try:
            row = con.execute("SELECT tokens FROM conversations"
                              " WHERE title='conv_x'").fetchone()
        finally:
            con.close()
        self.assertEqual(row, (42,))


class ListerTokenTest(unittest.TestCase):
    """The lister fills in missing counts from the background."""

    def setUp(self):
        sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
        self.tmp = tempfile.TemporaryDirectory()
        self.config_dir = self.tmp.name
        conv = os.path.join(self.config_dir, "conversations")
        os.makedirs(conv, exist_ok=True)
        for i in range(3):
            with open(os.path.join(conv, f"conv_{i}.json"), "w") as fh:
                json.dump({"messages": [{"role": "user", "content": f"hi {i}"},
                                       {"role": "assistant",
                                        "content": "hello"}],
                           "model": "fake-model"}, fh)
        self.api = FakeAPI().start()
        os.environ["LLM_API_BASE"] = f"http://127.0.0.1:{self.api.port}/v1"

    def tearDown(self):
        os.environ.pop("LLM_API_BASE", None)
        self.api.stop()
        self.tmp.cleanup()

    def test_oversized_conversation_is_skipped(self):
        """A 413 must skip that conversation only - not disable counting.

        A proxy in front of the server rejects bodies over its
        client_max_body_size; one oversized history must not stop every
        other count (and must not latch token counting off for good).
        """
        from harness import HighTUI

        self.api.stop()
        self.api = FakeAPI(max_body=4096).start()
        # The lister reads the API base from the environment, so point it at
        # the replacement server.
        os.environ["LLM_API_BASE"] = f"http://127.0.0.1:{self.api.port}/v1"

        conv_dir = os.path.join(self.config_dir, "conversations")
        with open(os.path.join(conv_dir, "huge.json"), "w") as fh:
            json.dump({"messages": [{"role": "user", "content": "x" * 20000}]},
                      fh)

        tui = HighTUI(binary=HIGH_BIN, config_dir=self.config_dir,
                      rows=24, cols=100)
        try:
            tui.start()
            ok = tui.wait_for(
                lambda s: re.search(r"\s+42\b", s.screen_text()),
                timeout=20)
            self.assertTrue(ok, "the small conversations were not counted:\n"
                            + tui.screen.screen_text())
        finally:
            tui.close()

        con = sqlite3.connect(os.path.join(self.config_dir,
                                           "search-index.db"))
        try:
            rows = dict(con.execute(
                "SELECT title, tokens FROM conversations").fetchall())
        finally:
            con.close()
        self.assertIsNone(rows.get("huge"),
                          f"the oversized conversation was counted: {rows}")
        good = [t for t in ("conv_0", "conv_1", "conv_2")
                if rows.get(t) == 42]
        self.assertTrue(good, f"counting stopped after the 413: {rows}")

    def test_one_bad_conversation_does_not_stop_the_rest(self):
        """A conversation that cannot be counted must not abort the sweep.

        The backfill walks the list; a single unreadable file (or one failed
        request) has to be skipped, not treated as "the server cannot count".
        """
        from harness import HighTUI

        conv_dir = os.path.join(self.config_dir, "conversations")
        with open(os.path.join(conv_dir, "broken.json"), "w") as fh:
            fh.write("{ this is not json")

        tui = HighTUI(binary=HIGH_BIN, config_dir=self.config_dir,
                      rows=24, cols=100)
        try:
            tui.start()
            ok = tui.wait_for(
                lambda s: re.search(r"\s+42\b", s.screen_text()),
                timeout=20)
            self.assertTrue(ok, "counts never appeared:\n"
                            + tui.screen.screen_text())
        finally:
            tui.close()

        con = sqlite3.connect(os.path.join(self.config_dir,
                                           "search-index.db"))
        try:
            rows = dict(con.execute(
                "SELECT title, tokens FROM conversations").fetchall())
        finally:
            con.close()
        self.assertEqual(rows.get("broken"), None,
                         f"a broken file was counted: {rows}")
        good = [t for t in ("conv_0", "conv_1", "conv_2") if rows.get(t) == 42]
        self.assertTrue(good, f"the sweep stopped early: {rows}")

    def test_lister_backfills_token_counts(self):
        from harness import HighTUI

        tui = HighTUI(binary=HIGH_BIN, config_dir=self.config_dir,
                      rows=24, cols=100)
        try:
            tui.start()
            ok = tui.wait_for(
                lambda s: re.search(r"\s+42\b", s.screen_text()),
                timeout=20)
            self.assertTrue(ok, "token count never appeared:\n"
                            + tui.screen.screen_text())
        finally:
            tui.close()


if __name__ == "__main__":
    unittest.main()