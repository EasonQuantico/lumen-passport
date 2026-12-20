"""Pytest bootstrap: make ``protocol/tools`` importable for every test module."""

from __future__ import annotations

import pathlib
import sys

PROTOCOL_DIR = pathlib.Path(__file__).resolve().parents[1]
TOOLS_DIR = PROTOCOL_DIR / "tools"

if str(TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(TOOLS_DIR))
