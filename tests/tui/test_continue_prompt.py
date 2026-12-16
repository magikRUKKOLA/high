"""`high -c TITLE` when the stored conversation ends on a user message.

Appending blindly would bury an unanswered question, so high shows that
message in full and asks before continuing. Answering anything but y/Y/Enter
aborts without sending anything.
"""

import os
import sys
import tempfile
import time
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from harness import HighTUI, make_conversation  # noqa: E402

sys.path.insert(0, os.path.dirname(os.path.dirname(
    os.path.abspath(__file__))))
from support import HIGH_BIN   # noqa: E402


class ContinuePromptTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.config_dir = self.tmp.name
        os.makedirs(os.path.join(self.config_dir, "conversations"),
                    exist_ok=True)

    def tearDown(self):
        self.tmp.cleanup()

    def _run(self, title, keys=""):
        tui = HighTUI(binary=HIGH_BIN, config_dir=self.config_dir,
                      rows=24, cols=100, args=["-c", title, "-F"])
        try:
            tui.start()
            if keys:
                # Wait for the prompt before answering it.
                tui.wait_for(lambda s: "[Overwrite it?" in s.screen_text(),
                             timeout=10)
                tui.send(keys)
            deadline = time.time() + 5
            while time.time() < deadline and tui.proc.poll() is None:
                tui._drain(0.1)
            return tui
        except Exception:
            tui.close()
            raise

    def test_unanswered_conversation_is_shown_and_confirmed(self):
        make_conversation(
            self.config_dir, "conv_dangling",
            [("user", "first question"),
             ("assistant", "an answer"),
             ("user", "the unanswered one")])

        tui = self._run("conv_dangling")
        try:
            ok = tui.wait_for(lambda s: "unanswered" in s.screen_text(),
                              timeout=10)
            self.assertTrue(ok, "last message was not shown:\n"
                            + tui.screen.screen_text())
            ok = tui.wait_for(lambda s: "[Overwrite it?" in s.screen_text(),
                              timeout=5)
            self.assertTrue(ok, "no confirmation prompt:\n"
                            + tui.screen.screen_text())

            # Declining must abort before anything is sent.
            tui.send("n")
            deadline = time.time() + 5
            while time.time() < deadline and tui.proc.poll() is None:
                tui._drain(0.1)
            self.assertIsNotNone(tui.proc.poll(),
                                 "high kept running after 'n'")
        finally:
            tui.close()

    def test_answered_conversation_is_not_prompted(self):
        """A history ending on an assistant turn continues without asking."""
        make_conversation(
            self.config_dir, "conv_done",
            [("user", "a question"), ("assistant", "an answer")])

        tui = HighTUI(binary=HIGH_BIN, config_dir=self.config_dir,
                      rows=24, cols=100, args=["-c", "conv_done", "-F"])
        try:
            tui.start()
            time.sleep(1.0)
            tui._drain(0.3)
            self.assertNotIn("[Overwrite it?", tui.screen.screen_text(),
                             "asked although the last message was answered")
        finally:
            tui.close()


if __name__ == "__main__":
    unittest.main()