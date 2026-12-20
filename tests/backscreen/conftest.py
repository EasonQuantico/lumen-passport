# tests/backscreen/conftest.py
"""Compile the "pure logic" firmware sources into command-line fixtures with the host
compiler, so protocol validation, render math, and the battery policy can be verified on
a machine that has neither ESP-IDF nor the board attached.

What the sources under test have in common: they include no ESP-IDF header (or only the
shadow ``esp_err.h`` in this directory), so a plain PC compiler accepts them.

The shared kit lives in ``hostkit.py`` (a unique module name, so it cannot collide with
``protocol/tests/conftest.py``); this file only wraps it into pytest fixtures.
"""

from __future__ import annotations

import sys
from pathlib import Path

import pytest

_HERE = Path(__file__).resolve().parent
if str(_HERE) not in sys.path:
    sys.path.insert(0, str(_HERE))

import hostkit  # noqa: E402
from hostkit import (  # noqa: E402,F401  (re-export; test modules also import hostkit directly)
    BUILD,
    CC,
    GEN_INC,
    LINK_INC,
    LINK_PROTO_C,
    POWER_GUARD_C,
    POWER_INC,
    RENDER_C,
    RENDER_INC,
    ROOT,
    STUB_INC,
    TESTS,
    build,
    missing_render_inputs,
    needs_cc,
    render_sources,
    run,
)


@pytest.fixture(scope="session")
def link_runner() -> Path:
    if CC is None:
        pytest.skip("no usable C compiler on this host")
    return build("link_runner", [TESTS / "host" / "link_runner.c", LINK_PROTO_C], [LINK_INC, GEN_INC])


@pytest.fixture(scope="session")
def render_runner() -> Path:
    if CC is None:
        pytest.skip("no usable C compiler on this host")
    missing = missing_render_inputs()
    if missing:
        pytest.skip("render host build is not ready: " + ", ".join(missing))
    return build(
        "render_runner",
        [TESTS / "host" / "render_runner.c", *render_sources(), POWER_GUARD_C],
        [RENDER_INC, POWER_INC, STUB_INC],
    )


@pytest.fixture(scope="session")
def ref():
    """Python reference implementation (``protocol/tools/reference_codec.py``)."""
    sys.path.insert(0, str(ROOT / "protocol" / "tools"))
    import reference_codec  # noqa: F401

    return reference_codec


@pytest.fixture()
def scratch():
    """Scratch directory for a test. Not pytest's ``tmp_path``: the latter is rejected in
    some sandboxes."""
    path = BUILD / "scratch"
    if path.exists():
        for item in path.glob("*"):
            item.unlink()
    path.mkdir(parents=True, exist_ok=True)
    return path
