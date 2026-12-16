"""Unit tests for the terminal emulator itself.

If the emulator is wrong, every lister test built on top of it is worthless,
so these come first.
"""

import os
import sys
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from emu import Screen  # noqa: E402


class EmulatorTest(unittest.TestCase):
    def test_plain_text(self):
        s = Screen(rows=4, cols=20)
        s.feed("hello")
        self.assertEqual(s.line(0), "hello")

    def test_newline_and_carriage_return(self):
        s = Screen(rows=4, cols=20)
        s.feed("one\r\ntwo")
        self.assertEqual(s.line(0), "one")
        self.assertEqual(s.line(1), "two")

    def test_absolute_positioning(self):
        s = Screen(rows=6, cols=20)
        s.feed("\x1b[3;5HX")
        self.assertEqual(s.text[2][4], "X")

    def test_erase_line_from_cursor(self):
        # CSI K erases from the cursor to end of line, not the whole line.
        s = Screen(rows=4, cols=20)
        s.feed("abcdef\x1b[K")
        self.assertEqual(s.line(0), "abcdef")

    def test_erase_line_then_rewrite(self):
        # The repaint pattern used by the lister: home, write, erase tail.
        s = Screen(rows=4, cols=20)
        s.feed("a very long line indeed")
        s.feed("\x1b[1;1Hshort\x1b[K")
        self.assertEqual(s.line(0), "short")

    def test_clear_screen(self):
        s = Screen(rows=4, cols=10)
        s.feed("junk\r\nmore")
        s.feed("\x1b[H\x1b[J")
        self.assertEqual(s.screen_text().strip(), "")

    def test_overwrite_shorter_line_leaves_no_residue(self):
        # This is exactly the flicker-free repaint pattern: position, write,
        # erase to end of line.
        s = Screen(rows=4, cols=20)
        s.feed("a long first line")
        s.feed("\x1b[1;1Hshort\x1b[K")
        self.assertEqual(s.line(0), "short")

    def test_sgr_tracking(self):
        s = Screen(rows=2, cols=40)
        s.feed("\x1b[7mselected\x1b[27m plain")
        attrs = s.row_attrs(0)
        # 's' of selected carries reverse video
        self.assertIn("7", attrs[0])
        # the trailing word does not
        idx = "".join(s.text[0]).index("plain")
        self.assertEqual(attrs[idx], "")

    def test_highlight_attribute_detected(self):
        s = Screen(rows=2, cols=40)
        s.feed("\x1b[1;33mHIT\x1b[0m rest")
        attrs = s.row_attrs(0)
        self.assertIn("1;33", attrs[0])
        idx = "".join(s.text[0]).index("rest")
        self.assertEqual(attrs[idx], "")

    def test_scrolling(self):
        s = Screen(rows=2, cols=10)
        s.feed("a\r\nb\r\nc")
        # 'a' scrolled off the top
        self.assertEqual(s.line(0), "b")
        self.assertEqual(s.line(1), "c")

    def test_wide_characters(self):
        s = Screen(rows=2, cols=10)
        s.feed("日本")
        self.assertEqual(s.line(0), "日本")


if __name__ == "__main__":
    unittest.main()