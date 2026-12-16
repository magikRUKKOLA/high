"""How `high -s TITLE` renders a saved conversation.

History is shown the same way MITM mode prints traffic: role markers in
brackets, content through the normal output pipeline - not "You:" /
"Assistant:" headers.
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


class HistoryDisplayTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.config_dir = self.tmp.name
        os.makedirs(os.path.join(self.config_dir, "conversations"),
                    exist_ok=True)

    def tearDown(self):
        self.tmp.cleanup()

    def _show(self, title):
        tui = HighTUI(binary=HIGH_BIN, config_dir=self.config_dir,
                      rows=24, cols=100, args=["-s", title])
        try:
            tui.start()
            deadline = time.time() + 30
            while time.time() < deadline and tui.proc.poll() is None:
                tui._drain(0.05)
            tui._drain(0.2)
            return tui.screen.screen_text()
        finally:
            tui.close()

    def test_roles_use_brackets_not_labels(self):
        make_conversation(
            self.config_dir, "conv",
            [("user", "what is 2+2?"),
             ("assistant", "Four.\n\n```python\nprint(4)\n```\n")])
        screen = self._show("conv")

        self.assertIn("[user]", screen)
        self.assertIn("[assistant]", screen)
        self.assertNotIn("You:", screen)
        self.assertNotIn("Assistant:", screen)

    def test_content_is_shown(self):
        make_conversation(
            self.config_dir, "conv2",
            [("user", "hello there"),
             ("assistant", "general kenobi")])
        screen = self._show("conv2")

        self.assertIn("hello there", screen)
        self.assertIn("general kenobi", screen)


if __name__ == "__main__":
    unittest.main()