"""Preview-mode ghost text: how a partially streamed line is drawn.

`high -p` shows the tail of an unfinished code block as "ghost text": it
prints the partial line, then on every new chunk moves back over it and
redraws. That in-place redraw only works while the whole thing fits on
screen; once a single logical line is taller than the terminal there is
nothing left to move back over (the top of it has scrolled away), so we
skip the inline replace for such lines and let the real content be drawn
when its newline arrives.

These tests drive `high -s TITLE -p` in a pty and count how often the
streamed line is re-emitted.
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

ROWS, COLS = 24, 80


def long_line(tokens):
    """A single logical line of `tokens` space separated words."""
    return " ".join("x%03d" % i for i in range(tokens))


class PreviewGhostTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.config_dir = self.tmp.name
        os.makedirs(os.path.join(self.config_dir, "conversations"),
                    exist_ok=True)

    def tearDown(self):
        self.tmp.cleanup()

    # -- helpers -----------------------------------------------------------
    def _run_display(self, title):
        """Run `high -s TITLE -p` to completion and return the raw output."""
        tui = HighTUI(binary=HIGH_BIN, config_dir=self.config_dir,
                      rows=ROWS, cols=COLS,
                      args=["-s", title, "-p", "--chunk-size", "1"])
        try:
            tui.start()
            deadline = time.time() + 60
            while time.time() < deadline and tui.proc.poll() is None:
                tui._drain(0.05)
            tui._drain(0.2)
            return tui.raw.decode("utf-8", "replace")
        finally:
            tui.close()

    def _make(self, title, body):
        make_conversation(
            self.config_dir, title,
            [("user", "hi"), ("assistant", "```python\n" + body + "\n```\n")])

    # -- tests -------------------------------------------------------------
    def test_tall_line_is_not_redrawn_inline(self):
        """A line taller than the screen is emitted once, not per chunk.

        The ghost redraw would repaint the whole accumulated line for every
        character; with a line that does not fit on screen those moves cannot
        land back on its first row, so we skip it entirely.
        """
        body = long_line(700)          # ~4200 cols -> far more than 24 rows
        self._make("tall", body)
        raw = self._run_display("tall")

        # Once the line is taller than the screen it must be emitted once,
        # when its newline arrives - not repainted for every chunk. x500 sits
        # well past 24 rows (~1920 cols), so it may only appear in full.
        self.assertEqual(raw.count("x500 x501"), 1,
                         "over-tall ghost line was redrawn inline")
        self.assertIn("x699", raw)

    def test_short_line_still_uses_inline_replace(self):
        """Lines that fit on screen keep the normal ghost behaviour."""
        body = long_line(12)           # ~72 cols -> a single row
        self._make("short", body)
        raw = self._run_display("short")

        # The partial line is redrawn as it grows, so its prefix repeats.
        self.assertGreater(raw.count("x000 x001"), 1,
                           "ghost text was not drawn incrementally")
        self.assertIn("x011", raw)


if __name__ == "__main__":
    unittest.main()