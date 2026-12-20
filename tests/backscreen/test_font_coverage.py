"""Font coverage: every Chinese character the UI prints must have a glyph.

The device has no vector font.  ``components/render/src/font_cjk_data.c`` is generated
from the *string literals* found in ``main/*.c`` by
``tools/backscreen/gen_cjk_font.py``, and the renderer draws a hollow box for any
code point missing from that table.  A box on screen is a bug that compiles cleanly,
so this suite turns "did we cover the fonts?" into an assertion:

* every non-ASCII character in a ``main/*.c`` string literal has a glyph;
* the code point table is strictly ascending (``cjk_glyph()`` binary-searches it);
* the table and the bitmap array agree in length;
* the generator believes the checked-in file is current (``--check``).
"""

from __future__ import annotations

import re
import subprocess
import sys
from pathlib import Path

import pytest

# ``tools/backscreen`` is a script directory, not a package: import by path so the
# test reuses the generator's own string scanner instead of growing a second copy.
REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / "tools" / "backscreen"))
import gen_cjk_font  # noqa: E402

DATA_C = REPO / "components" / "render" / "src" / "font_cjk_data.c"
HEADER_H = REPO / "components" / "render" / "include" / "render_cjk.h"


def _table() -> tuple[list[int], int]:
    """Return (code points in file order, number of bitmap rows)."""
    text = DATA_C.read_text(encoding="utf-8")
    cps_block = text.split("render_cjk_codepoints[] = {", 1)[1].split("};", 1)[0]
    cps = [int(m, 16) for m in re.findall(r"0x([0-9A-Fa-f]{4})", cps_block)]
    rows = len(re.findall(r"/\* U\+[0-9A-F]{4} \*/ \{", text))
    return cps, rows


def test_generated_files_exist() -> None:
    assert DATA_C.is_file(), f"{DATA_C} missing; run tools/backscreen/gen_cjk_font.py"
    assert HEADER_H.is_file(), f"{HEADER_H} missing; run tools/backscreen/gen_cjk_font.py"


def test_every_ui_character_has_a_glyph() -> None:
    used = gen_cjk_font.collect_chars(gen_cjk_font.SOURCES)
    assert used, "no non-ASCII UI text found; did the scanner break?"
    cps, _ = _table()
    have = set(cps)
    missing = sorted((cp, ch) for chars in used.values() for ch in chars for cp in [ord(ch)] if cp not in have)
    pretty = ", ".join(f"U+{cp:04X} {ch!r}" for cp, ch in missing[:20])
    assert not missing, (
        f"{len(missing)} character(s) used in main/*.c have no glyph: {pretty}. "
        "Run python tools/backscreen/gen_cjk_font.py after editing UI strings."
    )


def test_codepoints_are_sorted_and_unique() -> None:
    cps, _ = _table()
    assert cps == sorted(set(cps)), "code point table must be strictly ascending for binary search"


def test_bitmap_rows_match_codepoints() -> None:
    cps, rows = _table()
    assert rows == len(cps), f"{len(cps)} code points but {rows} bitmap rows"


def test_glyphs_are_not_blank() -> None:
    text = DATA_C.read_text(encoding="utf-8")
    for body in re.findall(r"/\* U\+[0-9A-F]{4} \*/ \{(.*?)\},", text, re.S):
        values = [int(v, 16) for v in re.findall(r"0x([0-9A-Fa-f]{2})", body)]
        assert len(values) == 32, "each glyph is 16x16 bits = 32 bytes"
        assert any(values), "a blank glyph would make the UI show nothing"


def test_generator_says_file_is_current() -> None:
    pytest.importorskip("PIL", reason="Pillow is only needed to regenerate glyphs")
    if not gen_cjk_font.DEFAULT_FONT.is_file():
        pytest.skip(f"{gen_cjk_font.DEFAULT_FONT} not installed on this machine")
    proc = subprocess.run(
        [sys.executable, str(REPO / "tools" / "backscreen" / "gen_cjk_font.py"), "--check"],
        cwd=REPO,
        capture_output=True,
        text=True,
    )
    assert proc.returncode == 0, proc.stderr or proc.stdout
