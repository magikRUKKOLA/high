"""Shared plumbing for the mitm proxy tests.

A fake upstream that records what it received, a reader that stops when the
peer goes quiet (the proxy keeps connections alive), and a terminal
emulator so assertions are made on what ends up on screen rather than on
raw bytes.
"""

import os
import socket
import sys
import threading

sys.path.insert(0, os.path.dirname(os.path.dirname(
    os.path.abspath(__file__))))
from support import free_port   # noqa: E402,F401  (re-exported for tests)


class FakeUpstream:
    """Minimal HTTP server that records what it received."""

    def __init__(self, body=b'{"ok":true}', status="200 OK"):
        self.body = body
        self.status = status
        self.received = []
        self.port = free_port()
        self._sock = socket.socket()
        self._sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self._sock.bind(("127.0.0.1", self.port))
        self._sock.listen(8)
        self._stop = False
        self._thread = threading.Thread(target=self._serve, daemon=True)

    def start(self):
        self._thread.start()
        return self

    def _serve(self):
        while not self._stop:
            try:
                conn, _ = self._sock.accept()
            except OSError:
                break
            with conn:
                data = b""
                conn.settimeout(2)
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
                self.received.append(head + b"\r\n\r\n" + rest)

                payload = self.body
                resp = (f"HTTP/1.1 {self.status}\r\n"
                        f"Content-Length: {len(payload)}\r\n"
                        "Connection: close\r\n\r\n").encode() + payload
                conn.sendall(resp)

    def stop(self):
        self._stop = True
        try:
            self._sock.close()
        except OSError:
            pass



def recv_all(sock, idle=1.5):
    """Read until the peer goes quiet.

    The proxy keeps connections alive (HTTP/1.1), so waiting for EOF would
    block forever - a short read timeout means "no more data".
    """
    sock.settimeout(idle)
    out = b""
    while True:
        try:
            chunk = sock.recv(4096)
        except socket.timeout:
            break
        except OSError:
            break
        if not chunk:
            break
        out += chunk
    return out


def screen_of(raw):
    """Render captured output through the terminal emulator.

    Counting substrings in raw bytes is misleading: ghost text and SGR codes
    make one line appear many times. The emulator shows what actually ends up
    on screen.
    """
    sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "tui"))
    from emu import Screen
    scr = Screen(40, 100)
    scr.feed(raw.decode("utf-8", "replace") if isinstance(raw, bytes) else raw)
    return [scr.line(i).rstrip() for i in range(scr.rows)]
