# tests/backscreen/test_render_power_host.py
"""Host-side verification of ``render.c`` (pure drawing math) and ``power_guard.c``
(pure policy).

Both files deliberately avoid ESP-IDF, so everything that is not the panel itself can run
on the PC: whether the rounded-corner mask covers what it should, whether clipping is
right, and whether the low-battery frame-rate ladder matches the design values.
"""

import sys
from pathlib import Path

import pytest

_HERE = Path(__file__).resolve().parent
if str(_HERE) not in sys.path:
    sys.path.insert(0, str(_HERE))

from hostkit import (  # noqa: E402  (shared kit, see hostkit.py)
    CC,
    POWER_GUARD_C,
    POWER_INC,
    RENDER_INC,
    STUB_INC,
    TESTS,
    build,
    missing_render_inputs,
    render_sources,
    run,
)

needs_sources = pytest.mark.skipif(
    bool(missing_render_inputs()),
    reason="render host build is not ready (missing sources or generated CJK table)",
)
needs_cc = pytest.mark.skipif(CC is None, reason="no usable C compiler on this host")


@pytest.fixture(scope="session")
def render_runner():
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


@needs_cc
@needs_sources
@pytest.mark.parametrize(
    "scale,text,expected",
    [(1, "AB", 12), (2, "AB", 24), (1, "", 0), (3, "A", 18), (1, "240x320", 42)],
)
def test_text_width_is_six_columns_per_char(render_runner, scale, text, expected):
    assert int(run(render_runner, "width", str(scale), text)) == expected


@needs_cc
@needs_sources
def test_top_band_gets_corners_masked(render_runner):
    out = run(render_runner, "mask", "0", "20")
    fields = dict(kv.split("=") for kv in out.split())
    assert fields["changed"] == "1"
    # The top-left corner must be painted black while the middle of the first row keeps
    # its colour (proof that only the corners are masked, not the whole band).
    assert fields["p00"] == "0"
    assert fields["pmid_top"] != "0"
    assert fields["pmid"] != "0"
    black = int(fields["black"])
    assert 0 < black < 240 * 20 // 2


@needs_cc
@needs_sources
def test_middle_band_is_untouched(render_runner):
    out = run(render_runner, "mask", "150", "20")
    fields = dict(kv.split("=") for kv in out.split())
    assert fields["changed"] == "0"
    assert fields["black"] == "0"


@needs_cc
@needs_sources
def test_bottom_band_gets_bottom_corners_masked(render_runner):
    out = run(render_runner, "mask", "300", "20")
    fields = dict(kv.split("=") for kv in out.split())
    assert fields["changed"] == "1"
    assert fields["plast"] == "0"       # bottom-right pixel
    assert fields["pmid"] != "0"


@needs_cc
@needs_sources
@pytest.mark.parametrize(
    "x,y,w,h,expected",
    [
        (0, 0, 240, 20, 4800),   # the whole band
        (0, 0, 10, 10, 100),
        (-5, -5, 10, 10, 25),    # out of bounds on the top/left: only the bottom-right 5x5 lands
        (230, 10, 40, 40, 100),  # out of bounds on the right/bottom: only 10 columns x 10 rows show
    ],
)
def test_fill_rect_clipping(render_runner, x, y, w, h, expected):
    out = run(render_runner, "fill", str(x), str(y), str(w), str(h))
    assert int(out.split("=")[1]) == expected


@needs_cc
@needs_sources
@pytest.mark.parametrize("ch,scale", [(" ", 1), ("A", 1), ("7", 2), (".", 1), ("Z", 3)])
def test_text_renders_some_pixels(render_runner, ch, scale):
    out = run(render_runner, "text", "0", "0", str(scale), ch)
    ink = int(out.split("=")[1])
    if ch == " ":
        assert ink == 0
    else:
        assert 0 < ink <= 5 * 7 * scale * scale


@needs_cc
@needs_sources
@pytest.mark.parametrize(
    "soc,fps_max,cap,needs_charge,blank,report_diff",
    [
        (100, 10, 10, 0, 0, 1),
        (20, 10, 10, 1, 0, 1),
        (19, 10, 5, 1, 0, 1),
        (5, 10, 5, 1, 0, 1),
        (4, 10, 0, 1, 1, 1),
        (0, 10, 0, 1, 1, 1),
        # Unknown state of charge (-1) compares equal to anything: soc-1 is unknown too,
        # and both clamp to the same value, so nothing is reported.
        (-1, 10, 10, 0, 0, 0),
        # Dirty value 150 clamps to 100, same as 149 after clamping, so nothing is reported.
        (150, 10, 10, 0, 0, 0),
    ],
)
def test_power_guard_ladder(render_runner, soc, fps_max, cap, needs_charge, blank, report_diff):
    out = run(render_runner, "cap", str(soc), str(fps_max))
    fields = dict(kv.split("=") for kv in out.split())
    assert int(fields["cap"]) == cap
    assert int(fields["needs_charge"]) == needs_charge
    assert int(fields["should_blank"]) == blank
    assert int(fields["should_blank_linked"]) == blank
    assert int(fields["report_same"]) == 0
    assert int(fields["report_diff"]) == report_diff


# --- UTF-8 text path (render_text_utf8 + the checked-in CJK table) --------------------------


def _utf8(runner, scale, codepoints):
    """Draw the code points as one UTF-8 line. The fixture takes hex code points, not text:
    a Chinese argument would be re-encoded by the Windows CRT into the ANSI code page before
    ``main`` sees it, so the fixture rebuilds the UTF-8 bytes itself (as the firmware stores
    them)."""
    args = ["utf8", str(scale), *[f"{cp:X}" for cp in codepoints]]
    return dict(kv.split("=") for kv in run(runner, *args).split())


@needs_cc
@needs_sources
def test_utf8_ascii_keeps_the_5x7_cell_width(render_runner):
    # "240x320" must measure the same through the UTF-8 entry point as through render_text.
    fields = _utf8(render_runner, 1, [ord(c) for c in "240x320"])
    assert int(fields["width"]) == 42
    assert int(fields["right"]) == 42
    assert int(fields["ink"]) > 0


@needs_cc
@needs_sources
def test_utf8_chinese_glyph_occupies_one_16px_cell(render_runner):
    one = _utf8(render_runner, 1, [0x4E0A])  # U+4E0A
    assert int(one["width"]) == 16
    assert int(one["right"]) == 16
    assert 0 < int(one["ink"]) <= 16 * 16
    two = _utf8(render_runner, 1, [0x4E0A, 0x4E0B])  # two glyphs, two cells
    assert int(two["width"]) == 32
    assert int(two["ink"]) > int(one["ink"])


@needs_cc
@needs_sources
def test_utf8_missing_glyph_draws_the_hollow_box(render_runner):
    # U+20000 is a 4-byte code point that no UI string uses, so it is absent from the table:
    # the renderer must fall back to the 16x16 hollow box (60 lit pixels), not drop the glyph.
    fields = _utf8(render_runner, 1, [0x20000])
    assert int(fields["width"]) == 16
    assert int(fields["ink"]) == 60


@needs_cc
@needs_sources
def test_utf8_mixed_line_adds_cells(render_runner):
    fields = _utf8(render_runner, 1, [ord("A"), 0x4E0A])
    assert int(fields["width"]) == 6 + 16
    assert int(fields["ink"]) > 0
