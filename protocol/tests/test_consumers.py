"""Consumer parity: once the C and Dart codecs exist, they must agree with wire.json.

M1 only defines the protocol, so this module is skipped until the consumers land in
M2 (``components/link``) and M3 (``app/lib/codec``). When they do land, the check is
deliberately shallow and textual: it catches a copy-paste drift in the magic, the
header size, or the payload cap without needing a compiler or the Flutter SDK on
the host.
"""

from __future__ import annotations

import pathlib
import re

import helpers
import pytest

import reference_codec as rc

ROOT = helpers.PROTOCOL_DIR.parent
C_DIRS = [ROOT / "components" / "link"]
DART_DIRS = [ROOT / "app" / "lib" / "codec"]

_TOKEN_PATTERNS = {
    # C integer literals carry a ``u`` suffix (``#define ... 16384u``), so the boundary
    # after the digits is a word boundary only once the suffix is allowed for.
    "header_size": re.compile(r"\b24u?\b"),
    "max_payload": re.compile(r"\b16384u?\b"),
    # The generated header spells the magic as two decimal macros (0x46 = 'F',
    # 0x50 = 'P'); hand-written C shims and Dart usually spell it as a literal.
    "magic": re.compile(
        r"0x5046"
        r"|'F',\s*'P'"
        r'|b"FP"'
        r'|"FP"'
        rf"|PASSPORT_PROTO_MAGIC0\s+{rc.MAGIC[0]}u\b.*?PASSPORT_PROTO_MAGIC1\s+{rc.MAGIC[1]}u\b",
        re.S,
    ),
}


def _sources(directories: list[pathlib.Path], suffixes: tuple[str, ...]) -> dict[pathlib.Path, str]:
    found: dict[pathlib.Path, str] = {}
    for directory in directories:
        if not directory.is_dir():
            continue
        for path in directory.rglob("*"):
            if path.is_file() and path.suffix in suffixes:
                found[path] = path.read_text(encoding="utf-8", errors="replace")
    return found


def _require(sources: dict[pathlib.Path, str], label: str) -> str:
    if not sources:
        pytest.skip(f"{label} consumer not present yet (M2/M3)")
    return "\n".join(sources.values())


def test_c_consumer_matches_wire_json():
    text = _require(_sources(C_DIRS, (".c", ".h")), "C")
    assert _TOKEN_PATTERNS["header_size"].search(text), "header size 24 missing from C sources"
    assert _TOKEN_PATTERNS["max_payload"].search(text), "max payload 16384 missing from C sources"
    assert _TOKEN_PATTERNS["magic"].search(text), "magic 'FP' missing from C sources"
    for name in rc.CODES:
        if name == "OK":
            continue
        assert name in text, f"{name} missing from C error table"


def test_dart_consumer_matches_wire_json():
    text = _require(_sources(DART_DIRS, (".dart",)), "Dart")
    assert _TOKEN_PATTERNS["header_size"].search(text), "header size 24 missing from Dart sources"
    assert _TOKEN_PATTERNS["max_payload"].search(text), "max payload 16384 missing from Dart sources"
    assert _TOKEN_PATTERNS["magic"].search(text), "magic 'FP' missing from Dart sources"
    for name in rc.CODES:
        if name == "OK":
            continue
        assert name in text, f"{name} missing from Dart error table"
