"""一行字只归一条条带：面板按 20 行切带，每条带的绘制函数只画属于自己的行。

实拍 bug：待机页取景区里“或导入一张照片”整行重复 12 次、信息列“机”重复 6 次。
根因是 put_text() 对条带外的行做了 lift/夹取，把行拉回带内照画。修法是在 render.h
里定义唯一的归属规则 render_band_start_of()，绘制前先比 band。

这里把规则在 Python 里镜像一遍做性质测试，并检查固件源码确实用了它。
"""

import pathlib
import re

ROOT = pathlib.Path(__file__).resolve().parents[2]
ROWS = 20          # RENDER_PANEL_SCRATCH_ROWS
PANEL_H = 320
BANDS = list(range(0, PANEL_H, ROWS))


def band_start_of(y, rows=ROWS):
    """镜像 render.h:render_band_start_of()。"""
    if rows <= 0:
        return -1
    if y >= 0:
        return (y // rows) * rows
    return -((-y + rows - 1) // rows) * rows


def owning_bands(y):
    return [b for b in BANDS if band_start_of(y) == b]


def test_each_panel_row_owned_by_exactly_one_band():
    for y in range(PANEL_H):
        assert len(owning_bands(y)) == 1, y


def test_negative_and_below_panel_rows_are_owned_by_nobody():
    for y in range(-80, 0):
        assert owning_bands(y) == [], y
    for y in range(PANEL_H, PANEL_H + 80):
        assert owning_bands(y) == [], y


def test_ownership_is_unique_for_every_y():
    for y in range(-80, PANEL_H + 80):
        assert len(owning_bands(y)) <= 1, y


def test_band_start_of_matches_python_floor_for_negatives():
    # C 的整数除法向零截断，负数必须显式向下取整，否则 -5 会被判成第 0 条带。
    for y in range(-3 * ROWS, 3 * ROWS):
        assert band_start_of(y) == (y // ROWS) * ROWS, y


def test_firmware_guards_every_draw_entry_point():
    src = (ROOT / "main" / "app_screen.c").read_text(encoding="utf-8")
    guard = "render_band_start_of(y, BAND_ROWS) != band"
    assert src.count(guard) >= 2, "put_text 与 text_spaced 都要先判归属"
    # put_text 的归属判断必须排在 lift/夹取之前，否则被拉回带内的行照样重画。
    body = src[src.index("static bool put_text(") : src.index("static bool put_text_center(")]
    assert body.index(guard) < body.index("const int lift"), "归属判断必须在 lift 之前"
    header = (ROOT / "components" / "render" / "include" / "render.h").read_text(encoding="utf-8")
    assert "static inline int render_band_start_of(int y, int rows)" in header


def test_clamp_only_happens_after_ownership_check():
    """带内跨界仍可夹回本带（例如 y=118 的行落在 100..119 带），但必须排在归属判断之后。"""
    src = (ROOT / "main" / "app_screen.c").read_text(encoding="utf-8")
    body = src[src.index("static bool put_text(") : src.index("static bool put_text_center(")]
    guard = "render_band_start_of(y, BAND_ROWS) != band"
    clamp = body.index("dy = rows - h")
    assert body.index(guard) < clamp, "先判归属才允许夹取"


def test_decorative_rect_only_pushes_its_own_rows():
    """分隔线和填色条不能把 scratch 里上一条带的文字整块推回面板。"""
    src = (ROOT / "main" / "app_screen.c").read_text(encoding="utf-8")
    body = src[src.index("static void rect_abs(") : src.index("// 在窄区(x0 起")]
    assert "render_fill_rect(px, SCREEN_W, BAND_ROWS, 0, 0, SCREEN_W, rows_here, color);" in body
    assert (
        "render_panel_push_scratch_rect(0, band + top, SCREEN_W, rows_here);" in body
    )
    assert "render_panel_push_scratch(" not in body
