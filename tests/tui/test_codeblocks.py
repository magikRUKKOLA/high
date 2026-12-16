"""Code blocks in saved conversations, across awkward shapes.

`high -s TITLE` replays a stored conversation through the same renderer used
for live output. These tests pin down where fences land: at the start, in the
middle, indented, nested, unterminated, and after think tags - plus that no
extra fence or stray newline is invented along the way.
"""

import os
import re
import sys
import tempfile
import time
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from harness import HighTUI, make_conversation  # noqa: E402

sys.path.insert(0, os.path.dirname(os.path.dirname(
    os.path.abspath(__file__))))
from support import HIGH_BIN, strip_ansi   # noqa: E402


def plain(raw):
    """Output with escape sequences stripped and CRLF normalised."""
    return strip_ansi(raw).replace("\r\n", "\n")


class CodeBlockTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.config_dir = self.tmp.name
        os.makedirs(os.path.join(self.config_dir, "conversations"),
                    exist_ok=True)

    def tearDown(self):
        self.tmp.cleanup()

    # -- helpers -----------------------------------------------------------
    def _show(self, title, extra=()):
        tui = HighTUI(binary=HIGH_BIN, config_dir=self.config_dir,
                      rows=24, cols=100,
                      args=["-s", title] + list(extra))
        try:
            tui.start()
            deadline = time.time() + 30
            while time.time() < deadline and tui.proc.poll() is None:
                tui._drain(0.05)
            tui._drain(0.2)
            return plain(tui.raw.decode("utf-8", "replace"))
        finally:
            tui.close()

    def _conversation(self, title, content):
        make_conversation(self.config_dir, title,
                          [("user", "hi"), ("assistant", content)])

    # -- tests -------------------------------------------------------------
    def test_closed_block_keeps_one_fence_pair(self):
        self._conversation("closed",
                           "before\n\n```python\nprint(1)\n```\n\nafter\n")
        out = self._show("closed")

        self.assertEqual(out.count("```"), 2, out)
        self.assertIn("print(1)", out)
        self.assertIn("after", out)

    def test_unterminated_block_is_closed_exactly_once(self):
        """A block the model never closed gets one closing fence - not two."""
        self._conversation("open",
                           "before\n\n```python\nprint(1)\n")
        out = self._show("open")

        # Opening fence plus exactly one synthesised closure.
        self.assertEqual(out.count("```"), 2, out)
        self.assertIn("print(1)", out)

    def test_indented_block_keeps_its_indent(self):
        content = ("text\n\n"
                   "  ```python\n"
                   "  print(1)\n"
                   "  ```\n")
        self._conversation("indented", content)
        out = self._show("indented")

        self.assertEqual(out.count("```"), 2, out)
        # The closing fence is re-emitted at its own indent.
        self.assertIn("\033[3G", self._raw_with_escapes("indented"))

    def _raw_with_escapes(self, title):
        tui = HighTUI(binary=HIGH_BIN, config_dir=self.config_dir,
                      rows=24, cols=100, args=["-s", title])
        try:
            tui.start()
            deadline = time.time() + 30
            while time.time() < deadline and tui.proc.poll() is None:
                tui._drain(0.05)
            tui._drain(0.2)
            return tui.raw.decode("utf-8", "replace")
        finally:
            tui.close()

    def test_block_after_think_tags(self):
        content = ("<th" "ink>thinking</th" "ink>\n\n"
                   "```python\nprint(1)\n```\n")
        self._conversation("thinky", content)
        out = self._show("thinky")

        self.assertEqual(out.count("```"), 2, out)
        # The fence must start on its own line, not glued to the tag.
        self.assertNotIn("</th" "ink>```", out)

    def test_no_block_means_no_fence(self):
        self._conversation("plain", "just prose, nothing else\n")
        out = self._show("plain")

        self.assertEqual(out.count("```"), 0, out)
        self.assertIn("just prose", out)

    def test_nested_blocks_close_in_order(self):
        content = ("outer\n\n"
                   "```python\n"
                   "def f():\n"
                   "    ```\n"
                   "    inner\n"
                   "    ```\n"
                   "    return 1\n"
                   "```\n")
        self._conversation("nested", content)
        out = self._show("nested")

        # Outer open/close plus the two inner fences.
        self.assertEqual(out.count("```"), 4, out)

    def test_plain_output_matches_formatted(self):
        """-F (no formatting) must not invent or drop fences either."""
        content = ("before\n\n```python\nprint(1)\n```\n\nafter\n")
        self._conversation("both", content)
        formatted = self._show("both")
        plain_out = self._show("both", extra=["-F"])

        for out in (formatted, plain_out):
            self.assertEqual(out.count("```"), 2, out)
            self.assertIn("print(1)", out)

    def test_unterminated_block_without_trailing_newline(self):
        """The synthesised closure must start on its own line.

        The content ends mid-block with no newline; the fence is printed with
        an absolute column move, so without a forced newline it would land on
        top of the last code line.
        """
        self._conversation("nonl", "before\n\n```python\nprint(1)")
        out = self._show("nonl")

        self.assertEqual(out.count("```"), 2, out)
        self.assertIn("print(1)\n```", out)

    def test_fence_glued_to_last_code_line(self):
        """A closing fence that follows code without a newline still lands
        on its own line."""
        self._conversation("glued",
                           "before\n\n```python\nprint(1)\n```\nafter")
        out = self._show("glued")

        self.assertEqual(out.count("```"), 2, out)
        self.assertIn("print(1)\n```", out)


    def test_fence_count_matches_plain_output(self):
        """Formatted and plain output must agree on how many fences there are.

        `-F` prints the stored text verbatim; formatting may only add a
        closure for a block the model never closed - never an extra one.
        """
        cases = {
            "balanced":  "before\n\n```python\nprint(1)\n```\nafter\n",
            "two_blocks": "a\n\n```sh\nls\n```\n\nb\n\n```py\nx=1\n```\n",
            "indented":  "x\n\n  ```python\n  print(1)\n  ```\n",
            "thinky":    "<th" "ink>r</th" "ink>\n\n```python\nprint(1)\n```\n",
            # Closures that are not a bare fence on their own line.
            "trailing_ws": "b\n\n```python\nprint(1)\n```   \nafter\n",
            "text_after":  "b\n\n```python\nprint(1)\n```after\nafter\n",
            "lang_close":  "b\n\n```python\nprint(1)\n```python\nafter\n",
        }
        for name, content in cases.items():
            self._conversation(name, content)
            formatted = self._show(name).count("```")
            plain_out = self._show(name, extra=["-F"]).count("```")
            self.assertEqual(formatted, plain_out,
                             f"{name}: {formatted} fences formatted vs "
                             f"{plain_out} plain")

    def test_unterminated_block_adds_exactly_one_fence(self):
        """The only allowed difference: one synthesised closure."""
        content = "text\n\n```python\nprint(1)\n"
        self._conversation("unterm", content)
        formatted = self._show("unterm").count("```")
        plain_out = self._show("unterm", extra=["-F"]).count("```")

        self.assertEqual(formatted, plain_out + 1,
                         f"formatted={formatted} plain={plain_out}")



if __name__ == "__main__":
    unittest.main()