"""Shared helpers for the test suite.

Every test file used to carry its own copy of these: where the binary is,
how to strip ANSI escapes from captured output, how to build an SSE frame
and how to grab a free port. Keeping one copy means a change (a new escape
sequence in the renderer, say) only has to be made once.
"""

import os
import re
import socket

REPO_ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
HIGH_BIN = os.environ.get("HIGH_BIN", os.path.join(REPO_ROOT, "high"))

# Any CSI sequence: colours (ESC[..m), column moves (ESC[..G) and the
# erase/cursor codes a full-screen redraw emits.
ANSI_RE = re.compile(r"\x1b\[[0-9;?]*[A-Za-z]")


def strip_ansi(text):
    """Captured output with its escape sequences removed."""
    return ANSI_RE.sub("", text)


def free_port():
    """A port nothing is listening on (bound and released)."""
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


def sse(obj):
    """One Server-Sent Event frame carrying `obj` as JSON."""
    import json
    return ("data: " + json.dumps(obj) + "\n\n").encode()


def isolated_env(config_dir, **extra):
    """Environment for a spawned high that cannot touch the real config dir.

    Tests that forget this write into ~/.config/high - conversations,
    watch logs and the search index all land there.
    """
    env = dict(os.environ)
    env["LLM_CONFIG_DIR"] = str(config_dir)
    env.update(extra)
    return env