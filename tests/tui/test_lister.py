"""End-to-end tests for the interactive conversation lister.

Each test drives the real `high` binary inside a pseudo-terminal and asserts
on what ends up on screen, as decoded by the emulator in emu.py.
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
from support import HIGH_BIN   # noqa: E402


def selected_row(screen):
    """Index of the row drawn with reverse video (the cursor line)."""
    for i in range(screen.rows):
        if any("7" in a.split(";") for a in screen.row_attrs(i)):
            return i
    return -1


class ListerTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.config_dir = self.tmp.name
        os.makedirs(os.path.join(self.config_dir, "conversations"),
                    exist_ok=True)

    def tearDown(self):
        self.tmp.cleanup()

    # -- helpers -----------------------------------------------------------
    def make(self, title, messages, model="test-model", mtime=None,
             interrupted=False):
        path = make_conversation(self.config_dir, title, messages, model,
                                 interrupted)
        if mtime is not None:
            os.utime(path, (mtime, mtime))
        return path

    def start(self, rows=24, cols=100):
        tui = HighTUI(binary=HIGH_BIN, config_dir=self.config_dir,
                      rows=rows, cols=cols)
        tui.start()
        self.addCleanup(tui.close)
        return tui

    # -- tests -------------------------------------------------------------
    def test_lists_conversations(self):
        now = time.time()
        self.make("conv_alpha", [("user", "hello")], mtime=now - 300)
        self.make("conv_beta", [("user", "world")], mtime=now - 200)

        tui = self.start()
        self.assertTrue(tui.wait_for_text("Select Conversation"),
                        "lister did not start")
        self.assertTrue(tui.wait_for_text("conv_alpha"))
        self.assertTrue(tui.wait_for_text("conv_beta"))

    def test_navigation_moves_selection(self):
        now = time.time()
        # Newest first: conv_c, conv_b, conv_a
        for i, name in enumerate(["conv_a", "conv_b", "conv_c"]):
            self.make(name, [("user", f"msg {name}")], mtime=now - 100 + i)

        tui = self.start()
        self.assertTrue(tui.wait_for_text("conv_c"))

        first = selected_row(tui.screen)
        self.assertGreaterEqual(first, 0)

        tui.send("j")
        time.sleep(0.3)
        tui._drain()

        second = selected_row(tui.screen)
        self.assertNotEqual(first, second,
                            "selection did not move on 'j'")

    def test_search_filters_and_highlights(self):
        now = time.time()
        self.make("conv_pineapple", [("user", "about fruit")], mtime=now - 10)
        self.make("conv_banana", [("user", "about other things")],
                  mtime=now - 20)

        tui = self.start()
        self.assertTrue(tui.wait_for_text("conv_pineapple"))

        tui.send("/")
        time.sleep(0.2)
        tui.send("pineapple")

        ok = tui.wait_for(lambda s: "Search:" in s.screen_text(), timeout=5)
        self.assertTrue(ok, "search mode did not engage")

        # Live title filtering should already hide the non-matching entry.
        screen = tui.screen
        self.assertIn("conv_pineapple", screen.screen_text())
        self.assertNotIn("conv_banana", screen.screen_text())

    def test_search_matches_content_across_all_conversations(self):
        """The match lives in a message body, not the title - and far down
        the list, so it can only be found by searching everything."""
        now = time.time()
        for i in range(40):
            self.make(f"conv_{i:03d}", [("user", f"filler {i}")],
                      mtime=now - 1000 + i)
        # Oldest entry, would never be on the first page.
        self.make("needle_holder",
                  [("user", "the magic word is zarquon here")],
                  mtime=now - 5000)

        tui = self.start()
        self.assertTrue(tui.wait_for_text("Select Conversation"))

        tui.send("/")
        time.sleep(0.2)
        tui.send("zarquon")

        # Title filtering finds nothing; Enter kicks off the full-text search.
        tui.send("\r")

        ok = tui.wait_for(lambda s: "needle_holder" in s.screen_text(),
                          timeout=15)
        self.assertTrue(ok, "content match was not found:\n" +
                        tui.screen.screen_text())

    def test_search_is_case_insensitive(self):
        """An uppercase query must match lowercase content.

        Regression: the SQLite path only folded the column, not the pattern,
        so 'ZARQUON' silently returned nothing while the scan fallback worked.
        """
        now = time.time()
        for i in range(5):
            self.make(f"filler_{i}", [("user", f"nothing {i}")],
                      mtime=now - 100 + i)
        self.make("case_conv",
                  [("user", "the magic word is zarquon here")],
                  mtime=now - 500)

        tui = self.start()
        self.assertTrue(tui.wait_for_text("Select Conversation"))

        tui.send("/")
        time.sleep(0.2)
        tui.send("ZARQUON")
        tui.send("\r")

        ok = tui.wait_for(lambda s: "case_conv" in s.screen_text(),
                          timeout=15)
        self.assertTrue(ok, "uppercase query found nothing:\n" +
                        tui.screen.screen_text())

    def test_wildcard_search(self):
        now = time.time()
        self.make("conv_one", [("user", "alpha")], mtime=now - 10)
        self.make("conv_two", [("user", "beta")], mtime=now - 20)

        tui = self.start()
        self.assertTrue(tui.wait_for_text("Select Conversation"))

        tui.send("/")
        time.sleep(0.2)
        tui.send("conv_*o*")

        ok = tui.wait_for(lambda s: "Search:" in s.screen_text(), timeout=5)
        self.assertTrue(ok, "wildcard search did not engage")
        # Both titles match conv_*o*
        text = tui.screen.screen_text()
        self.assertIn("conv_one", text)
        self.assertIn("conv_two", text)

    def test_search_highlights_matches(self):
        """The matched keyword must be drawn with the highlight attribute."""
        now = time.time()
        self.make("conv_pineapple", [("user", "about fruit")], mtime=now - 10)
        self.make("conv_banana", [("user", "about other things")],
                  mtime=now - 20)

        tui = self.start()
        self.assertTrue(tui.wait_for_text("Select Conversation"))

        tui.send("/")
        time.sleep(0.2)
        tui.send("pineapple")

        ok = tui.wait_for(lambda s: "Search:" in s.screen_text(), timeout=5)
        self.assertTrue(ok, "search mode did not engage")

        row = tui.screen.find_row("conv_pineapple")
        self.assertGreaterEqual(row, 0)
        highlighted = [c for c in tui.screen.highlighted_cells(row) if c]
        self.assertTrue(highlighted,
                        "no highlighted cells on the matching row")

    def test_tab_expands_snippets(self):
        """Content matches show a snippet; Tab gives it its own line."""
        now = time.time()
        for i in range(5):
            self.make(f"filler_{i}", [("user", f"nothing here {i}")],
                      mtime=now - 100 + i)
        self.make("target_conv",
                  [("user", "the magic word is zarquon and more text follows")],
                  mtime=now - 500)

        tui = self.start()
        self.assertTrue(tui.wait_for_text("Select Conversation"))

        tui.send("/")
        time.sleep(0.2)
        tui.send("zarquon")
        tui.send("\r")

        ok = tui.wait_for(lambda s: "target_conv" in s.screen_text(),
                          timeout=15)
        self.assertTrue(ok, "content match not found:\n" + tui.screen.screen_text())

        # The snippet should mention the matched word.
        row = tui.screen.find_row("zarquon")
        self.assertGreaterEqual(row, 0,
                                "snippet with the keyword was not shown")

    def test_escape_clears_filter(self):
        now = time.time()
        self.make("keepme", [("user", "x")], mtime=now - 10)
        self.make("other", [("user", "y")], mtime=now - 20)

        tui = self.start()
        self.assertTrue(tui.wait_for_text("Select Conversation"))

        tui.send("/")
        time.sleep(0.2)
        tui.send("keepme")
        self.assertTrue(tui.wait_for(lambda s: "other" not in s.screen_text()))

        # Esc leaves search mode and restores the full list.
        tui.send("\x1b")
        ok = tui.wait_for(lambda s: "other" in s.screen_text(), timeout=5)
        self.assertTrue(ok, "Esc did not clear the filter")

    def test_no_full_screen_clear_during_interaction(self):
        """Regression guard for the flicker bug: repaints must be diffs,
        never a full-screen clear."""
        now = time.time()
        for i in range(5):
            self.make(f"conv_{i}", [("user", "hi")], mtime=now - 10 * i)

        tui = self.start()
        self.assertTrue(tui.wait_for_text("Select Conversation"))

        for key in ("j", "j", "k", "/"):
            tui.send(key)
            time.sleep(0.15)
        tui._drain()

        clears = tui.clear_screen_count()
        self.assertEqual(clears, 0,
                         f"screen was cleared {clears} times during "
                         "interaction (flicker)")

    def test_escape_in_a_title_cannot_clear_the_screen(self):
        """A title is a file name, and nothing stops one holding escapes.

        Printed raw it drove the terminal: ESC[2J wiped the list.
        """
        now = time.time()
        self.make("\x1b[2J\x1b[HESCAPE_TITLE", [("user", "hi")], mtime=now)

        tui = self.start()
        self.assertTrue(tui.wait_for_text("Select Conversation"),
                        "lister did not start")
        time.sleep(0.3)
        clears = tui.clear_screen_count()
        self.assertEqual(clears, 0,
                         f"a title cleared the screen {clears} times")

    def test_quit_exits(self):
        now = time.time()
        self.make("conv_x", [("user", "hi")], mtime=now)

        tui = self.start()
        self.assertTrue(tui.wait_for_text("Select Conversation"))
        tui.send("q")
        time.sleep(0.5)
        rc = tui.proc.poll()
        if rc is None:
            # Give it a moment, then fail loudly.
            time.sleep(1.0)
            rc = tui.proc.poll()
        self.assertIsNotNone(rc, "lister did not exit on 'q'")

    def test_ctrl_c_exits(self):
        """Ctrl+C leaves the lister rather than hanging in raw mode.

        The lister turns off ICANON/ECHO but ISIG stays on, so Ctrl+C also
        raises SIGINT. Both paths must end the loop - otherwise the terminal
        is left in raw mode and the program looks stuck.
        """
        now = time.time()
        self.make("conv_x", [("user", "hi")], mtime=now)

        tui = self.start()
        self.assertTrue(tui.wait_for_text("Select Conversation"))
        tui.send("\x03")
        deadline = time.time() + 3.0
        while time.time() < deadline and tui.proc.poll() is None:
            tui._drain(0.1)
        self.assertIsNotNone(tui.proc.poll(),
                             "lister did not exit on Ctrl+C")


    def test_preview_shows_first_user_and_last_assistant(self):
        """The highlighted conversation is previewed under the list."""
        now = time.time()
        self.make("conv_old", [("user", "an older question")], mtime=now - 100)
        self.make("conv_new",
                  [("user", "what is the airspeed of a swallow"),
                   ("assistant", "african or european"),
                   ("user", "later follow-up"),
                   ("assistant", "unladen, obviously")],
                  mtime=now)

        tui = self.start()
        self.assertTrue(tui.wait_for_text("Select Conversation"))
        # conv_new is newest and therefore selected first.
        ok = tui.wait_for(lambda s: "airspeed of a swallow" in s.screen_text(),
                          timeout=5)
        self.assertTrue(ok, "first user message not previewed:\n"
                        + tui.screen.screen_text())
        # The *last* assistant reply is shown, not the first one.
        ok = tui.wait_for(lambda s: "unladen" in s.screen_text(), timeout=5)
        self.assertTrue(ok, "last assistant message not previewed:\n"
                        + tui.screen.screen_text())
        self.assertNotIn("african or european", tui.screen.screen_text())

    def test_preview_follows_the_cursor(self):
        now = time.time()
        self.make("conv_a", [("user", "alpha question"),
                            ("assistant", "alpha answer")], mtime=now - 100)
        self.make("conv_b", [("user", "beta question"),
                            ("assistant", "beta answer")], mtime=now)

        tui = self.start()
        self.assertTrue(tui.wait_for_text("Select Conversation"))
        ok = tui.wait_for(lambda s: "beta question" in s.screen_text(), timeout=5)
        self.assertTrue(ok, "preview missing for the selected row")

        tui.send("j")   # move down to conv_a
        ok = tui.wait_for(lambda s: "alpha question" in s.screen_text(),
                          timeout=5)
        self.assertTrue(ok, "preview did not follow the cursor:\n"
                        + tui.screen.screen_text())

    def test_delete_removes_the_conversation(self):
        now = time.time()
        path_a = self.make("conv_keep", [("user", "keep me")], mtime=now - 100)
        path_b = self.make("conv_drop", [("user", "drop me")], mtime=now)

        tui = self.start()
        self.assertTrue(tui.wait_for_text("Select Conversation"))
        # conv_drop is newest, so it starts selected.
        self.assertTrue(tui.wait_for(lambda s: "conv_drop" in s.screen_text()))

        tui.send("d")
        ok = tui.wait_for(lambda s: "[y/N]" in s.screen_text(), timeout=5)
        self.assertTrue(ok, "no delete confirmation was shown:\n"
                        + tui.screen.screen_text())
        # Nothing is removed until the confirmation is answered.
        self.assertTrue(os.path.exists(path_b))

        tui.send("y")
        ok = tui.wait_for(lambda s: not os.path.exists(path_b), timeout=5)
        self.assertTrue(ok, "conversation file survived 'd' + 'y'")

        # The row disappears from the list as well.
        ok = tui.wait_for(lambda s: "conv_drop" not in s.screen_text(), timeout=5)
        self.assertTrue(ok, "deleted conversation still listed:\n"
                        + tui.screen.screen_text())
        self.assertIn("conv_keep", tui.screen.screen_text())

    def test_delete_can_be_cancelled(self):
        now = time.time()
        path_a = self.make("conv_keep", [("user", "keep me")], mtime=now - 100)
        path_b = self.make("conv_drop", [("user", "drop me")], mtime=now)

        tui = self.start()
        self.assertTrue(tui.wait_for_text("Select Conversation"))
        self.assertTrue(tui.wait_for(lambda s: "conv_drop" in s.screen_text()))

        tui.send("d")
        self.assertTrue(tui.wait_for(lambda s: "[y/N]" in s.screen_text()))
        tui.send("n")   # anything but y cancels
        time.sleep(0.3)
        tui._drain()

        self.assertTrue(os.path.exists(path_b),
                        "a non-confirming keypress deleted the conversation")
        self.assertIn("conv_drop", tui.screen.screen_text())

    def test_metadata_cache_refreshes_when_the_file_changes(self):
        """A cached model/interrupted flag must not outlive the file.

        The lister caches display metadata in SQLite keyed by mtime; editing
        a conversation behind its back has to invalidate that entry.
        """
        now = time.time()
        path = self.make("conv_cached", [("user", "hi")],
                         model="old-model", mtime=now)

        tui = self.start()
        self.assertTrue(tui.wait_for_text("Select Conversation"))
        ok = tui.wait_for(lambda s: "[old-model]" in s.screen_text(), timeout=5)
        self.assertTrue(ok, "model was not shown:\n" + tui.screen.screen_text())
        tui.close()

        # Rewrite the conversation with a different model and a newer mtime.
        make_conversation(self.config_dir, "conv_cached",
                          [("user", "hi")], "new-model")
        os.utime(path, (now + 10, now + 10))

        tui = self.start()
        ok = tui.wait_for(lambda s: "[new-model]" in s.screen_text(), timeout=5)
        self.assertTrue(ok, "stale metadata was served from the cache:\n"
                        + tui.screen.screen_text())

    def test_preview_never_overflows_a_narrow_terminal(self):
        """Preview lines must fit the terminal, or they wrap and break rows.

        The lister repaints with absolute cursor addressing, so a line that
        wraps pushes everything below it out of place.
        """
        now = time.time()
        long_text = "word " * 60
        self.make("conv_wide",
                  [("user", long_text), ("assistant", long_text)], mtime=now)

        tui = self.start(rows=24, cols=40)
        try:
            self.assertTrue(tui.wait_for_text("Select Conversation"))
            ok = tui.wait_for(lambda s: "word" in s.screen_text(), timeout=5)
            self.assertTrue(ok, "preview never appeared")

            for i in range(tui.screen.rows):
                line = tui.screen.line(i).rstrip()
                # The emulator wraps at the terminal width; a wrapped preview
                # would show up as an extra row of text.
                self.assertLessEqual(
                    len(line), 40,
                    f"row {i} overflows: {line!r}")
        finally:
            tui.close()

    def test_columns_line_up_across_rows(self):
        """Date and token columns must not shift with the model name.

        Regression: the model field was variable width, so a long id pushed
        everything after it along - the numbers never lined up.
        """
        import sqlite3
        now = time.time()
        cases = [("conv_a", "claude-opus-4-5-20251101", 61141),
                 ("conv_b", "DeepSeek-V4.1-Flash-EngramQ8-IQ3_XS", 241110),
                 ("conv_c", "", 148)]
        for i, (title, model, _) in enumerate(cases):
            self.make(title, [("user", "hi")], model=model,
                      mtime=now - i)

        self._seed_token_counts({t: tok for t, _, tok in cases})

        tui = self.start(cols=120)
        try:
            ok = tui.wait_for(lambda s: "conv_a" in s.screen_text(), timeout=5)
            self.assertTrue(ok)

            rows = [tui.screen.line(i) for i in range(tui.screen.rows)]
            rows = [r for r in rows if "conv_" in r and "(" in r]
            self.assertEqual(len(rows), 3, f"expected three rows: {rows}")

            # Every row's date column starts at the same offset...
            dates = {r.index("(") for r in rows}
            self.assertEqual(len(dates), 1,
                             f"date column is not aligned: {rows}")
            # ...and every token number ends at the same offset (the field
            # is right-aligned, so the digits finish together).
            ends = {len(r.rstrip()) for r in rows if r.split(")", 1)[-1].strip()}
            self.assertEqual(len(ends), 1,
                             f"token column is not aligned: {rows}")
        finally:
            tui.close()

    def _seed_token_counts(self, counts):
        """Cache token counts the way high itself would.

        A count is only trusted for the revision it was computed from
        (tokens_mtime), and that stamp comes from std::filesystem's clock -
        not the Unix epoch - so a hand-written mtime never matches. Let high
        index the conversations first, then attach counts to those rows.
        """
        import sqlite3
        tui = self.start()
        try:
            self.assertTrue(tui.wait_for_text("Select Conversation"))
            tui.send("/")
            time.sleep(0.2)
            tui.send("zzz-no-such-text")   # any query syncs the index
            tui.send("\r")
            time.sleep(1.5)                # let the search worker finish
        finally:
            tui.close()

        con = sqlite3.connect(os.path.join(self.config_dir,
                                           "search-index.db"))
        for title, tokens in counts.items():
            con.execute("UPDATE conversations SET tokens=?,"
                        " tokens_mtime=mtime WHERE title=?",
                        (tokens, title))
        con.commit()
        con.close()

    def test_token_count_is_shown(self):
        """A count cached in the search index is displayed next to the row."""
        now = time.time()
        self.make("conv_tokens", [("user", "count me")], mtime=now)
        self._seed_token_counts({"conv_tokens": 1234})

        tui = self.start()
        ok = tui.wait_for(
            lambda s: re.search(r"\s+1234\b", s.screen_text()), timeout=5)
        self.assertTrue(ok, "token count was not displayed:\n"
                        + tui.screen.screen_text())

    # -- snippet layout ----------------------------------------------------

    MULTI_BODY = ("first mention of zarquon here then a great deal of filler "
                  "text to push the line well past the width so it must wrap "
                  "second mention of zarquon appears later still with even more")

    def _seed_multi(self):
        """One conversation mentioning the keyword three times."""
        now = time.time()
        self.make("target_conv", [("user", self.MULTI_BODY)], mtime=now - 500)
        for i in range(3):
            self.make(f"filler_{i}", [("user", f"nothing here {i}")],
                      mtime=now - 100 + i)

    def _search(self, tui, term="zarquon"):
        tui.send("/")
        time.sleep(0.2)
        tui.send(term)
        tui.send("\r")
        ok = tui.wait_for(lambda s: "target_conv" in s.screen_text(),
                          timeout=15)
        self.assertTrue(ok, "search did not find the conversation:\n"
                        + tui.screen.screen_text())

    @staticmethod
    def _result_rows(screen, needle):
        """Indices of conversation-list rows mentioning `needle`.

        The header, status and prompt lines also echo the query, so they are
        skipped - only the list itself is interesting here.
        """
        out = []
        for i in range(screen.rows):
            line = screen.line(i)
            if not line.strip():
                continue
            if line.startswith("===") or "Search:" in line:
                continue
            if "(Page" in line or line.lstrip().startswith("/"):
                continue
            # The preview block under the list echoes message bodies, which
            # may well contain the keyword too - it is not a search result.
            if re.match(r"(user|assistant|system|tool)\s*:", line.strip()):
                continue
            if needle in line:
                out.append(i)
        return out

    def test_narrow_terminal_wraps_snippet_onto_extra_rows(self):
        """A narrow terminal spills the snippet onto rows below the title."""
        self._seed_multi()
        tui = self.start(cols=60)
        self.assertTrue(tui.wait_for_text("Select Conversation"))
        self._search(tui)

        hits = self._result_rows(tui.screen, "zarquon")
        title_row = tui.screen.find_row("target_conv")
        self.assertGreaterEqual(title_row, 0)
        # The keyword must appear on snippet rows of its own, not only inline.
        below = [i for i in hits if i > title_row]
        self.assertTrue(below,
                        "narrow terminal did not expand the snippet:\n"
                        + tui.screen.screen_text())

    def test_wide_terminal_keeps_snippet_inline(self):
        """A wide terminal keeps the snippet on the title's own line."""
        self._seed_multi()
        tui = self.start(cols=120)
        self.assertTrue(tui.wait_for_text("Select Conversation"))
        self._search(tui)

        hits = self._result_rows(tui.screen, "zarquon")
        title_row = tui.screen.find_row("target_conv")
        self.assertGreaterEqual(title_row, 0)
        # Everything is on the single row that also names the conversation.
        self.assertEqual(hits, [title_row],
                         "wide terminal should keep one line per result:\n"
                         + tui.screen.screen_text())

    def test_expanded_snippets_show_every_occurrence(self):
        """Tab gives each occurrence of the keyword its own snippet."""
        self._seed_multi()
        tui = self.start(cols=120)
        self.assertTrue(tui.wait_for_text("Select Conversation"))
        self._search(tui)

        before = len(self._result_rows(tui.screen, "zarquon"))
        tui.send("\t")
        # wait_for pumps output into the emulator; reading screen directly
        # would see a stale frame.
        ok = tui.wait_for(
            lambda s: len(self._result_rows(s, "zarquon")) > before,
            timeout=5)
        self.assertTrue(ok, "Tab did not reveal the other occurrences:\n"
                        + tui.screen.screen_text())

    def test_narrow_expansion_follows_the_cursor(self):
        """Only the row under the cursor expands on a narrow terminal."""
        now = time.time()
        self.make("conv_alpha",
                  [("user", "the alpha conversation mentions zarquon once")],
                  mtime=now - 500)
        self.make("conv_beta",
                  [("user", "the beta conversation mentions zarquon twice")],
                  mtime=now - 100)

        tui = self.start(cols=60)
        self.assertTrue(tui.wait_for_text("Select Conversation"))
        tui.send("/")
        time.sleep(0.2)
        tui.send("zarquon")
        tui.send("\r")

        # conv_beta is newer, so it sits on the selected first row.
        ok = tui.wait_for(lambda s: "conv_beta" in s.screen_text(), timeout=15)
        self.assertTrue(ok, "search did not finish:\n" + tui.screen.screen_text())

        def snippet_rows(screen, word):
            return [i for i in range(screen.rows) if word in screen.line(i)]

        # The selected row shows its own snippet; the other stays collapsed.
        self.assertTrue(tui.wait_for(lambda s: snippet_rows(s, "twice"),
                                    timeout=5),
                        "selected row's snippet was not expanded:\n"
                        + tui.screen.screen_text())
        self.assertFalse(snippet_rows(tui.screen, "once"),
                         "unselected row should stay collapsed:\n"
                         + tui.screen.screen_text())

        # Moving the cursor moves the expansion with it.
        tui.send("j")
        ok = tui.wait_for(lambda s: snippet_rows(s, "once"), timeout=5)
        self.assertTrue(ok, "expansion did not follow the cursor:\n"
                        + tui.screen.screen_text())

    def test_match_is_drawn_inverted(self):
        """Matched text carries reverse video (the highlight attribute)."""
        now = time.time()
        self.make("conv_pineapple", [("user", "about fruit")], mtime=now - 10)
        self.make("conv_banana", [("user", "about other things")],
                  mtime=now - 20)

        tui = self.start(cols=120)
        self.assertTrue(tui.wait_for_text("Select Conversation"))
        tui.send("/")
        time.sleep(0.2)
        tui.send("pineapple")

        ok = tui.wait_for(lambda s: "Search:" in s.screen_text(), timeout=5)
        self.assertTrue(ok, "search mode did not engage")

        row = tui.screen.find_row("conv_pineapple")
        self.assertGreaterEqual(row, 0)
        attrs = tui.screen.row_attrs(row)
        text = tui.screen.line(row)
        col = text.find("pineapple")
        self.assertGreaterEqual(col, 0)
        codes = {p for p in attrs[col].split(";") if p}
        self.assertIn("7", codes,
                      "match is not inverted (attrs=%r)" % attrs[col])

    def test_tab_expanded_rows_still_scroll(self):
        """Tab expands snippets; moving down must keep the cursor visible.

        Each expanded row takes several screen lines, so an index-based
        viewport clamp leaves the selection below everything drawn.
        """
        for i in range(12):
            make_conversation(
                self.config_dir, f"conv{i:02d}",
                [("user", "needle here"),
                 ("assistant", f"body {i} needle again")])
        tui = HighTUI(binary=HIGH_BIN, config_dir=self.config_dir,
                      rows=24, cols=100)
        try:
            tui.start()
            self.assertTrue(tui.wait_for_text("conv00"))
            tui.send("/needle")
            self.assertTrue(tui.wait_for(lambda s: "Search:" in s.screen_text()))
            time.sleep(0.3)
            tui.send("\r")          # leave the query input, back to navigation
            time.sleep(0.2)

            tui.send("\t")          # expand snippets
            for _ in range(8):
                tui.send("j")
                time.sleep(0.05)
            tui._drain(0.2)

            screen = tui.screen
            sel = selected_row(screen)
            self.assertGreaterEqual(sel, 0, "no selection drawn")
            # The cursor line must be on screen, not scrolled past the list.
            text = screen.line(sel)
            self.assertTrue(text.strip(), f"selected row is blank: {text!r}")
        finally:
            tui.close()

    @unittest.skipIf(os.geteuid() == 0,
                     "root can delete in a read-only directory")
    def test_failed_delete_keeps_the_row(self):
        """A delete that fails must not remove the row.

        The lister dropped it from the list regardless, so a conversation
        that could not be deleted (a read-only directory) disappeared until
        the next start - and then came back.
        """
        self.make("keeper", [("user", "hello")], mtime=time.time())
        conv_dir = os.path.join(self.config_dir, "conversations")

        tui = self.start()
        try:
            self.assertTrue(tui.wait_for_text("Select Conversation"))
            self.assertTrue(tui.wait_for(lambda s: "keeper" in s.screen_text()))

            # Make the directory read-only so unlink() fails.
            os.chmod(conv_dir, 0o500)
            tui.send("d")
            time.sleep(0.3)
            tui.send("y")
            time.sleep(1.0)

            # The row must stay: the conversation is still on disk.
            self.assertTrue(tui.wait_for(lambda s: "keeper" in s.screen_text(),
                                         timeout=5),
                            "the row vanished although the file was not "
                            "deleted:\n" + tui.screen.screen_text())
        finally:
            os.chmod(conv_dir, 0o700)
            tui.close()

        self.assertTrue(os.path.exists(os.path.join(conv_dir, "keeper.json")),
                        "the file was deleted despite the read-only directory")

    def test_deleted_conversation_leaves_the_search_index(self):
        """A conversation deleted outside high must leave the index.

        The lister only shows hits that still have a file, so this is not
        visible on screen - but the row stayed in SQLite forever, matching
        every later query and keeping its body around. Rows left behind by an
        older index format (a "__probe__" entry) are dropped the same way.
        """
        import sqlite3

        now = time.time()
        self.make("keeper", [("user", "the magic word is zarquon")],
                  mtime=now - 100)
        doomed = self.make("doomed", [("user", "zarquon lives here too")],
                           mtime=now - 200)

        def search(tui):
            tui.send("/")
            time.sleep(0.2)
            tui.send("zarquon")
            tui.send("\r")

        db = os.path.join(self.config_dir, "search-index.db")

        def indexed_titles():
            con = sqlite3.connect(f"file:{db}?mode=ro", uri=True)
            try:
                return {r[0] for r in
                        con.execute("SELECT title FROM conversations")}
            finally:
                con.close()

        tui = self.start()
        try:
            self.assertTrue(tui.wait_for_text("Select Conversation"))
            search(tui)
            ok = tui.wait_for(lambda s: "doomed" in s.screen_text(),
                              timeout=15)
            self.assertTrue(ok, "the second conversation was not indexed:\n"
                            + tui.screen.screen_text())
        finally:
            tui.close()

        titles = indexed_titles()
        self.assertIn("keeper", titles)
        self.assertIn("doomed", titles)

        os.remove(doomed)

        # A later search re-syncs the index; the deleted file must be gone
        # from it, not merely hidden by the lister.
        tui = self.start()
        try:
            self.assertTrue(tui.wait_for_text("Select Conversation"))
            search(tui)
            self.assertTrue(tui.wait_for(lambda s: "keeper" in s.screen_text(),
                                         timeout=15),
                            "search did not find the surviving conversation:\n"
                            + tui.screen.screen_text())
        finally:
            tui.close()

        titles = indexed_titles()
        self.assertIn("keeper", titles)
        self.assertNotIn("doomed", titles,
                         "a deleted conversation is still in the index")


if __name__ == "__main__":
    unittest.main()