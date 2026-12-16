"""A small terminal emulator used to assert on what `high` actually draws.

It understands the subset of ANSI/VT sequences the TUI emits:

  * CSI H / f      - absolute cursor positioning
  * CSI A/B/C/D    - relative cursor moves
  * CSI E / F      - next / previous line (column 1)
  * CSI s / u      - save / restore cursor
  * CSI J          - erase display
  * CSI K          - erase in line
  * CSI m          - SGR attributes (tracked per cell)
  * CR / LF        - carriage return / line feed
  * autowrap       - text past the last column continues on the next row

The emulator keeps a character grid plus the SGR state of every cell, so tests
can check both "what text is on screen" and "is this match highlighted".
"""

import unicodedata


def _char_width(ch: str) -> int:
    if unicodedata.combining(ch):
        return 0
    return 2 if unicodedata.east_asian_width(ch) in ("W", "F") else 1


class Screen:
    def __init__(self, rows=24, cols=80):
        self.rows = rows
        self.cols = cols
        self.text = [[" "] * cols for _ in range(rows)]
        self.attr = [[""] * cols for _ in range(rows)]
        self.row = 0
        self.col = 0
        self.saved_cursor = None
        self.sgr = ""
        self._sgr = set()
        self._buf = ""

    # -- low level ---------------------------------------------------------
    def _put(self, ch: str) -> None:
        w = _char_width(ch)
        if w == 0:
            return
        # Delayed autowrap (DECAWM): a character written past the last column
        # moves to the next line first.
        if self.col + w > self.cols:
            self._newline()
        if self.row >= self.rows or self.col >= self.cols:
            return
        self.text[self.row][self.col] = ch
        self.attr[self.row][self.col] = self.sgr
        # Wide characters occupy two cells; mark the second as a filler so
        # column arithmetic stays correct.
        for i in range(1, w):
            if self.col + i < self.cols:
                self.text[self.row][self.col + i] = ""
                self.attr[self.row][self.col + i] = self.sgr
        self.col += w

    def _newline(self) -> None:
        self.col = 0
        if self.row + 1 < self.rows:
            self.row += 1
        else:
            # Scroll up.
            self.text.pop(0)
            self.text.append([" "] * self.cols)
            self.attr.pop(0)
            self.attr.append([""] * self.cols)

    def _erase_line(self, mode: int) -> None:
        if mode == 2:
            rng = range(self.cols)
        elif mode == 1:
            rng = range(0, min(self.col + 1, self.cols))
        else:
            rng = range(min(self.col, self.cols), self.cols)
        for c in rng:
            self.text[self.row][c] = " "
            self.attr[self.row][c] = ""

    def _erase_display(self, mode: int) -> None:
        if mode == 2 or mode == 3:
            for r in range(self.rows):
                for c in range(self.cols):
                    self.text[r][c] = " "
                    self.attr[r][c] = ""
        elif mode == 0:
            self._erase_line(0)
            for r in range(self.row + 1, self.rows):
                for c in range(self.cols):
                    self.text[r][c] = " "
                    self.attr[r][c] = ""

    # -- parsing -----------------------------------------------------------
    def feed(self, data) -> None:
        if isinstance(data, bytes):
            data = data.decode("utf-8", errors="replace")
        self._buf += data

        i = 0
        buf = self._buf
        while i < len(buf):
            ch = buf[i]

            if ch == "\x1b":
                # Need at least ESC [ ... final
                j = i + 1
                if j >= len(buf) or buf[j] != "[":
                    i += 1
                    continue
                k = j + 1
                while k < len(buf) and not ("\x40" <= buf[k] <= "\x7e"):
                    k += 1
                if k >= len(buf):
                    break  # incomplete sequence, wait for more bytes
                params = buf[j + 1:k]
                final = buf[k]

                nums = []
                cur = ""
                for p in params:
                    if p.isdigit():
                        cur += p
                    elif p == ";":
                        nums.append(int(cur) if cur else 0)
                        cur = ""
                if cur or not nums:
                    nums.append(int(cur) if cur else 0)

                if final in ("H", "f"):
                    r = (nums[0] - 1) if len(nums) > 0 and nums[0] else 0
                    c = (nums[1] - 1) if len(nums) > 1 and nums[1] else 0
                    self.row = max(0, min(r, self.rows - 1))
                    self.col = max(0, min(c, self.cols - 1))
                elif final in ("A", "B", "C", "D", "E", "F"):
                    # Relative cursor moves; the ghost-text code uses these to
                    # step back over a wrapped line before redrawing it.
                    n = nums[0] if nums and nums[0] else 1
                    if final == "A":
                        self.row = max(0, self.row - n)
                    elif final == "B":
                        self.row = min(self.rows - 1, self.row + n)
                    elif final == "C":
                        self.col = min(self.cols - 1, self.col + n)
                    elif final == "D":
                        self.col = max(0, self.col - n)
                    elif final == "E":       # next line
                        for _ in range(n):
                            self._newline()
                    else:                    # F: previous line, column 1
                        self.row = max(0, self.row - n)
                        self.col = 0
                elif final == "s":
                    self.saved_cursor = (self.row, self.col)
                elif final == "u":
                    if getattr(self, "saved_cursor", None):
                        self.row, self.col = self.saved_cursor
                elif final == "J":
                    self._erase_display(nums[0] if nums else 0)
                elif final == "K":
                    self._erase_line(nums[0] if nums else 0)
                elif final == "m":
                    # Track the *effective* set of active SGR codes rather than
                    # blindly appending, so that e.g. \x1b[7m ... \x1b[27m
                    # really does end up back at "no attributes".
                    if not params or params in ("0", ""):
                        self.sgr = ""
                    else:
                        for code in nums:
                            if code == 22:      # normal intensity
                                self._sgr.discard("1")
                                self._sgr.discard("2")
                            elif code == 27:    # reverse off
                                self._sgr.discard("7")
                            elif code in (23, 24, 25, 29):
                                pass            # not used by the TUI
                            else:
                                self._sgr.add(str(code))
                        ordered = sorted(self._sgr, key=lambda x: int(x.split(";")[0]))
                        self.sgr = ";".join(ordered)
                i = k + 1
                continue

            if ch == "\r":
                self.col = 0
            elif ch == "\n":
                self._newline()
            elif ch >= " ":
                self._put(ch)
            i += 1

        self._buf = buf[i:]

    # -- inspection --------------------------------------------------------
    def line(self, index: int) -> str:
        return "".join(self.text[index]).rstrip()

    def lines(self):
        return [self.line(i) for i in range(self.rows)]

    def screen_text(self) -> str:
        return "\n".join(self.lines())

    def row_attrs(self, index: int):
        """SGR state of each cell on a row (empty string == default)."""
        return list(self.attr[index])

    def highlighted_cells(self, index: int):
        """Cells carrying the search-highlight attribute (yellow foreground).

        The row may also be selected, so attributes are compared as a set of
        SGR codes rather than by substring.
        """
        out = []
        for c in range(self.cols):
            attr = self.attr[index][c]
            if not attr:
                continue
            codes = {p for p in attr.split(";") if p}
            if "33" in codes and ("1" in codes or True):
                out.append(self.text[index][c])
        return out

    def find_row(self, needle: str):
        for i in range(self.rows):
            if needle in self.line(i):
                return i
        return -1

    def __str__(self) -> str:
        return self.screen_text()