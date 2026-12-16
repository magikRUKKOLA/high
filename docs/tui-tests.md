# TUI test suite

`high`'s interactive lister is driven by a pseudo-terminal, so it cannot be
tested with ordinary pipes. `tests/tui/` contains a small harness that runs
the real binary inside a PTY and asserts on what actually appears on screen.

```bash
make test            # everything: pytest suites + version/help smoke checks
make test-tui        # just the TUI suite
python3 -m pytest tests/tui -q          # same thing directly
```

## Layout

| File | Purpose |
|------|---------|
| `tests/support.py` | Shared helpers: binary path, ANSI stripping, free port, SSE frames |
| `tests/conftest.py` | Points LLM_CONFIG_DIR at a temp dir so no test touches the real config |
| `tests/tui/emu.py` | Terminal emulator: parses CSI H/J/K/m, tracks per-cell SGR state |
| `tests/tui/harness.py` | PTY plumbing - spawns `high`, feeds keys, decodes output |
| `tests/tui/test_emu.py` | Unit tests for the emulator itself |
| `tests/tui/test_lister.py` | End-to-end lister tests (listing, search, delete, tokens) |
| `tests/proxy/helpers.py` | Fake upstream + terminal-emulator wrapper for the proxy tests |
| `tests/proxy/test_proxy.py` | MITM proxy tests (fake upstream, real sockets) |
| `tests/test_watch_*.py` | `--watch`: rendering, per-client output, reconnects |
| `tests/test_cli_safety.py`, `test_failed_request.py`, `test_token_cache.py` | CLI-level checks that need no server |

## Why an emulator

Asserting on raw bytes is brittle: escape sequences interleave with text and
the same screen can be produced by many byte streams. The emulator turns the
stream back into a character grid, so tests read like:

```python
tui.send("/")
tui.send("zarquon")
assert tui.wait_for(lambda s: "needle_holder" in s.screen_text())
```

It also records the SGR attributes of every cell, which is how highlighting
and selection are verified (`screen.highlighted_cells(row)`).

## What is covered

* Rendering - conversations listed, correct ordering (newest first)
* Navigation - `j`/`k`, page jumps, viewport scrolling
* Search - live title filtering, full-text matches from message bodies,
  wildcards, highlighting of the matched keyword
* Snippets - content hits show every occurrence of the keyword, drawn
  inverted. On a narrow terminal the snippet wraps onto its own rows for the
  row under the cursor (and only that row); `Tab` forces it on everywhere.
* Robustness - a regression guard asserting that no full-screen clear is
  emitted during interaction (the flicker bug)

The proxy suite (`tests/proxy/`) stands up a fake upstream HTTP server and
drives `high --mitm` over real sockets, checking that requests are forwarded
intact, responses come back, streaming is not buffered, the traffic is
displayed, and an unreachable upstream yields 502.

## Adding a test

```python
def test_something(self):
    self.make("conv_a", [("user", "hello")])
    tui = self.start()
    self.assertTrue(tui.wait_for_text("Select Conversation"))
    ...
```

`self.make()` writes a conversation file into the temporary config directory
that `high` is pointed at via `LLM_CONFIG_DIR`, so tests never touch real data.