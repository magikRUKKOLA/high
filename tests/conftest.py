"""Keep the tests out of the developer's real ~/.config/high.

A test that spawns `high` without setting LLM_CONFIG_DIR writes into the
real config dir: conversations, watch logs and a search index all land
there. That is how stray entries ("hello proxy", "CLIENT_TWO say beta")
ended up in one developer's conversation list - they were left by test
runs, not by real use.

Tests that pass their own environment still win; this only supplies the
default for the ones that forget.
"""

import os
import shutil
import tempfile

import pytest


@pytest.fixture(autouse=True, scope="session")
def _isolated_config_dir():
    previous = os.environ.get("LLM_CONFIG_DIR")
    tmp = tempfile.mkdtemp(prefix="high-tests-")
    os.environ["LLM_CONFIG_DIR"] = tmp
    try:
        yield tmp
    finally:
        if previous is None:
            os.environ.pop("LLM_CONFIG_DIR", None)
        else:
            os.environ["LLM_CONFIG_DIR"] = previous
        shutil.rmtree(tmp, ignore_errors=True)