"""CLI-level safety regressions that need no server.

Covers the conversation-title path guard: -s/-c take a title straight from
the command line and it becomes part of a file path, so a value like
"../secret" must not read or write outside <config>/conversations/.
"""

import json
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from support import HIGH_BIN   # noqa: E402


class CliSafetyTest(unittest.TestCase):
    def setUp(self):
        self.cfg = tempfile.mkdtemp(prefix="high-cli-")
        os.makedirs(os.path.join(self.cfg, "conversations"))
        # A file one level above conversations/ - the traversal target.
        with open(os.path.join(self.cfg, "secret.json"), "w") as f:
            json.dump({"messages": [{"role": "user", "content": "SENTINEL_LEAK"}]}, f)

    def tearDown(self):
        shutil.rmtree(self.cfg, ignore_errors=True)

    def run_high(self, *args):
        env = dict(os.environ)
        env["LLM_CONFIG_DIR"] = self.cfg
        return subprocess.run([HIGH_BIN, *args], capture_output=True,
                              text=True, env=env, timeout=20)

    def test_show_rejects_path_traversal(self):
        for flag in ("-s", "--show"):
            p = self.run_high("-F", flag, "../secret")
            out = p.stdout + p.stderr
            self.assertNotIn("SENTINEL_LEAK", out,
                             f"{flag} ../secret escaped the conversations dir")

    def test_raw_json_rejects_path_traversal(self):
        p = self.run_high("-r", "-s", "../secret")
        self.assertNotIn("SENTINEL_LEAK", p.stdout + p.stderr)

    def test_backup_files_are_not_counted_as_conversations(self):
        """A save leaves "<title>.json.bak" behind; it is not a conversation.

        Counting those made the total larger than the list, so `high -l` on a
        directory holding only backups printed nothing at all instead of
        saying there are no conversations.
        """
        conv_dir = os.path.join(self.cfg, "conversations")
        with open(os.path.join(conv_dir, "conv_1.json.bak"), "w") as f:
            json.dump({"messages": [{"role": "user", "content": "old"}]}, f)

        p = self.run_high("-l")
        self.assertIn("No conversations found", p.stdout,
                      f"a backup was counted as a conversation:\n{p.stdout}")

    def test_conversation_titles_cannot_drive_the_terminal(self):
        """A title is printed as-is, and it can carry escapes.

        Titles are file names under conversations/ (a generated timestamp,
        or whatever -s/-c was given), so nothing stops one from holding an
        escape sequence: printing it raw let a listing repaint the terminal.
        """
        conv_dir = os.path.join(self.cfg, "conversations")
        name = "\u001b[2J\u001b[HTITLE_MARKER.json"
        with open(os.path.join(conv_dir, name), "w") as f:
            json.dump({"messages": [{"role": "user", "content": "hi"}],
                       "timestamp": "2026-01-01 00:00:00",
                       "model": "m"}, f)

        p = self.run_high("-l")
        out = p.stdout + p.stderr
        self.assertIn("TITLE_MARKER", out,
                      f"the conversation was not listed:\n{out}")
        self.assertNotIn("\x1b[2J", out,
                         "an escape sequence from a title reached the terminal")

    def test_banner_exits_on_sigint(self):
        """--banner must leave the terminal and exit on Ctrl-C.

        The handler only sets a flag now (no I/O/exit from signal context);
        this guards against it hanging or crashing instead of unwinding."""
        env = dict(os.environ)
        env["LLM_CONFIG_DIR"] = self.cfg
        p = subprocess.Popen([HIGH_BIN, "--banner"], stdout=subprocess.DEVNULL,
                             stderr=subprocess.DEVNULL, env=env)
        try:
            time.sleep(1.0)          # let the animation start
            p.send_signal(signal.SIGINT)
            rc = p.wait(timeout=5)
        except subprocess.TimeoutExpired:
            p.kill()
            self.fail("--banner did not exit on SIGINT")
        finally:
            if p.poll() is None:
                p.kill()
        self.assertEqual(rc, 0)


if __name__ == "__main__":
    unittest.main()