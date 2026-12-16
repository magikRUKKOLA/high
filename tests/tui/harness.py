"""PTY harness: run the real `high` binary and inspect what it draws.

The lister only activates when stdin *and* stdout are terminals, so tests
cannot simply pipe into a subprocess - they need a pseudo-terminal. This
module owns that plumbing:

    tui = HighTUI(binary="./high", config_dir=tmp)
    tui.start()
    tui.send("/")            # enter search
    tui.wait_for(lambda s: "Search:" in s.screen_text())
"""

import errno
import fcntl
import json
import os
import pty
import select
import struct
import subprocess
import termios
import time

from emu import Screen


def make_conversation(config_dir, title, messages, model="test-model",
                      interrupted=False):
    """Write a conversation file in the format ConversationManager expects."""
    conv_dir = os.path.join(config_dir, "conversations")
    os.makedirs(conv_dir, exist_ok=True)
    path = os.path.join(conv_dir, title + ".json")
    payload = {
        "messages": [{"role": r, "content": c} for r, c in messages],
        "model": model,
        "interrupted": interrupted,
    }
    with open(path, "w", encoding="utf-8") as fh:
        json.dump(payload, fh)
    return path


class HighTUI:
    def __init__(self, binary="./high", config_dir=None, rows=24, cols=100,
                 args=("-l",)):
        self.binary = os.path.abspath(binary)
        self.config_dir = config_dir
        self.rows = rows
        self.cols = cols
        # Default is the interactive lister; tests that exercise other modes
        # (e.g. `-s TITLE -p`) pass their own argv tail.
        self.args = list(args)
        self.master = None
        self.proc = None
        self.screen = Screen(rows, cols)
        # Raw byte stream, kept so tests can assert on escape sequences that
        # the emulator deliberately swallows (e.g. full-screen clears).
        self.raw = b""

    # -- lifecycle ---------------------------------------------------------
    def start(self):
        master, slave = pty.openpty()
        fcntl.ioctl(slave, termios.TIOCSWINSZ,
                    struct.pack("HHHH", self.rows, self.cols, 0, 0))

        env = dict(os.environ)
        if self.config_dir:
            env["LLM_CONFIG_DIR"] = self.config_dir
        # Keep the run hermetic and quiet.
        env.pop("HIGH_LOG_FILE", None)

        self.master = master
        self.proc = subprocess.Popen(
            [self.binary] + self.args,
            stdin=slave,
            stdout=slave,
            stderr=subprocess.DEVNULL,
            env=env,
            close_fds=True,
        )
        os.close(slave)
        return self

    def _drain(self, timeout=0.05):
        """Read whatever is available and feed it to the emulator."""
        got = False
        deadline = time.time() + timeout
        while True:
            remaining = max(0.0, deadline - time.time())
            r, _, _ = select.select([self.master], [], [], remaining)
            if not r:
                break
            try:
                data = os.read(self.master, 65536)
            except OSError as exc:
                if exc.errno in (errno.EIO, errno.EBADF):
                    break
                raise
            if not data:
                break
            self.raw += data
            self.screen.feed(data)
            got = True
        return got

    def clear_screen_count(self) -> int:
        """How many full-screen clears were emitted (flicker indicator)."""
        return self.raw.count(b"\x1b[2J") + self.raw.count(b"\x1b[H\x1b[J")

    def send(self, text: str):
        os.write(self.master, text.encode())

    # -- waiting -----------------------------------------------------------
    def wait_for(self, predicate, timeout=5.0, settle=0.15):
        """Pump output until `predicate(screen)` holds (or time out)."""
        deadline = time.time() + timeout
        while time.time() < deadline:
            self._drain(settle)
            if predicate(self.screen):
                return True
        return False

    def wait_for_text(self, needle, timeout=5.0):
        return self.wait_for(lambda s: needle in s.screen_text(), timeout)

    # -- teardown ----------------------------------------------------------
    def close(self):
        try:
            if self.proc and self.proc.poll() is None:
                self.send("q")
                time.sleep(0.2)
                self._drain()
                if self.proc.poll() is None:
                    self.proc.terminate()
                    try:
                        self.proc.wait(timeout=3)
                    except subprocess.TimeoutExpired:
                        self.proc.kill()
        finally:
            if self.master is not None:
                os.close(self.master)
                self.master = None

    def __enter__(self):
        return self.start()

    def __exit__(self, *exc):
        self.close()