"""Static layout gate for the device screen.

The 240×320 panel is shared by two owners: the phone writes only the 3:4 preview area
(left 180×240) and the device owns the status bar, the right info column, the film-edge
band and the two-line hint band. Overlap is a visible defect (two owners repainting the same rows), so the
rectangles are checked here instead of on hardware:

1. the five regions tile the whole panel exactly -- no gap, no overlap;
2. every region edge is stated once and stays consistent with its siblings
   (``RENDER_VIEW_BOTTOM`` etc. are derived values, not free-floating numbers);
3. the preview is exactly 3:4 and one band stays inside the 16 KiB frame budget;
4. the chrome helpers (info column / caption / confirm card) only ever push their own
   rectangle: a full-width ``render_panel_push_scratch`` inside them would erase the
   neighbouring region;
5. the page carries the same geometry as the firmware header, so the phone cannot send a
   band the device will reject as out of bounds.

Pure text parsing: no toolchain needed, runs in the default gate.
"""

from __future__ import annotations

import pathlib
import re

ROOT = pathlib.Path(__file__).resolve().parents[2]
RENDER_H = ROOT / "components" / "render" / "include" / "render.h"
PANEL_H = ROOT / "components" / "render" / "include" / "render_panel.h"
APP_SCREEN = ROOT / "main" / "app_screen.c"
INDEX_HTML = ROOT / "components" / "link" / "www" / "index.html"

DEFINE_RE = re.compile(r"^#define\s+(RENDER_[A-Z0-9_]+)\s+(.+?)\s*$", re.MULTILINE)
IDENT_RE = re.compile(r"\bRENDER_[A-Z0-9_]+\b")


def _defines(path: pathlib.Path) -> dict[str, int]:
    """Collect numeric RENDER_* macros, resolving derived ones (``RENDER_VIEW_Y + RENDER_VIEW_H``).

    The header states each edge once and derives the rest, so a plain ``int(value)`` parse
    would miss most of them. Expressions here are only ``+ - * /`` and parentheses, which is
    all the header uses; anything else is left out instead of being guessed.
    """
    text = path.read_text(encoding="utf-8").splitlines()
    raw: dict[str, str] = {}
    for line in text:
        match = DEFINE_RE.match(line)
        if match is None:
            continue
        name, value = match.group(1), match.group(2)
        if name == "RENDER_RGB565":  # 带参数的宏,不是常数
            continue
        if "//" in value:
            value = value.split("//", 1)[0]
        raw[name] = value.strip().rstrip("u")

    resolved: dict[str, int] = {}
    for _ in range(len(raw) + 1):
        changed = False
        for name, value in raw.items():
            if name in resolved:
                continue
            try:
                expr = IDENT_RE.sub(lambda m: str(resolved[m.group(0)]) if m.group(0) in resolved else m.group(0), value)
                if IDENT_RE.search(expr):
                    continue
                resolved[name] = int(eval(expr, {"__builtins__": {}}, {}))  # noqa: S307
                changed = True
            except (KeyError, SyntaxError, NameError, TypeError):
                continue
        if not changed:
            break
    return resolved


CONST = {**_defines(RENDER_H), **_defines(PANEL_H)}


def region(name: str, x: int, y: int, w: int, h: int) -> dict[str, int]:
    return {"name": name, "x": x, "y": y, "w": w, "h": h}


REGIONS = [
    region("status", 0, 0, CONST["RENDER_PANEL_W"], CONST["RENDER_STATUS_H"]),
    region(
        "view",
        CONST["RENDER_VIEW_X"],
        CONST["RENDER_VIEW_Y"],
        CONST["RENDER_VIEW_W"],
        CONST["RENDER_VIEW_H"],
    ),
    region(
        "info",
        CONST["RENDER_INFO_X"],
        CONST["RENDER_INFO_Y"],
        CONST["RENDER_INFO_W"],
        CONST["RENDER_INFO_H"],
    ),
    region(
        "caption",
        0,
        CONST["RENDER_CAPTION_Y"],
        CONST["RENDER_PANEL_W"],
        CONST["RENDER_CAPTION_H"],
    ),
    region(
        "hint",
        0,
        CONST["RENDER_HINT_Y"],
        CONST["RENDER_PANEL_W"],
        CONST["RENDER_HINT_H"],
    ),
]


def _overlap(a: dict[str, int], b: dict[str, int]) -> int:
    dx = min(a["x"] + a["w"], b["x"] + b["w"]) - max(a["x"], b["x"])
    dy = min(a["y"] + a["h"], b["y"] + b["h"]) - max(a["y"], b["y"])
    return max(0, dx) * max(0, dy)


def test_regions_tile_the_panel_without_overlap() -> None:
    area = sum(r["w"] * r["h"] for r in REGIONS)
    assert area == CONST["RENDER_PANEL_W"] * CONST["RENDER_PANEL_H"], "有区域漏画或重复占用"

    for i, first in enumerate(REGIONS):
        for second in REGIONS[i + 1 :]:
            assert _overlap(first, second) == 0, "%s 与 %s 重叠" % (first["name"], second["name"])

    for r in REGIONS:
        assert r["x"] >= 0 and r["y"] >= 0, "%s 越界" % r["name"]
        assert r["x"] + r["w"] <= CONST["RENDER_PANEL_W"], "%s 超出屏宽" % r["name"]
        assert r["y"] + r["h"] <= CONST["RENDER_PANEL_H"], "%s 超出屏高" % r["name"]


def test_region_edges_are_derived_not_duplicated() -> None:
    # 屏宽 = 取景面 + 信息列;屏高 = 取景面高 + 边码带 + 提示带。
    assert CONST["RENDER_VIEW_X"] + CONST["RENDER_VIEW_W"] == CONST["RENDER_INFO_X"]
    assert CONST["RENDER_INFO_X"] + CONST["RENDER_INFO_W"] == CONST["RENDER_PANEL_W"]
    assert CONST["RENDER_VIEW_Y"] + CONST["RENDER_VIEW_H"] == CONST["RENDER_VIEW_BOTTOM"]
    assert CONST["RENDER_VIEW_BOTTOM"] == CONST["RENDER_CAPTION_Y"]
    assert CONST["RENDER_CAPTION_Y"] + CONST["RENDER_CAPTION_H"] == CONST["RENDER_HINT_Y"]
    assert CONST["RENDER_HINT_Y"] + CONST["RENDER_HINT_H"] == CONST["RENDER_PANEL_H"]
    assert CONST["RENDER_INFO_Y"] + CONST["RENDER_INFO_H"] == CONST["RENDER_VIEW_BOTTOM"]
    assert CONST["RENDER_STATUS_H"] == CONST["RENDER_VIEW_Y"]


def test_toolbar_rows_fit_the_scratch_band() -> None:
    # 状态栏、信息列都是整条带绘制(scratch 只有 20 行),高度必须能被条带整除,
    # 否则最后一条会画不全,屏上留下一条 20 px 的旧内容。
    assert CONST["RENDER_STATUS_H"] == CONST["RENDER_PANEL_SCRATCH_ROWS"]
    assert CONST["RENDER_INFO_H"] % CONST["RENDER_PANEL_SCRATCH_ROWS"] == 0
    # 取景面条带直写(render_panel_push_view),不经过 scratch;一条必须装得进
    # 16 KiB 的单帧上限,页面也按同样的行数切块(见 index.html 的 BAND_ROWS)。
    assert CONST["RENDER_VIEW_BANDS"] * CONST["RENDER_VIEW_BAND_ROWS"] == CONST["RENDER_VIEW_H"]
    assert CONST["RENDER_VIEW_W"] * CONST["RENDER_VIEW_BAND_ROWS"] * 2 <= 16384


def test_preview_is_three_by_four() -> None:
    # 3:4 竖幅:宽 180 = 240×3/4。用户要的是"手机前摄怎么拿都不用转屏",
    # 同时把右侧 60 px 让给信息列、把 60 行让给边码带和提示带。
    assert CONST["RENDER_VIEW_W"] * 4 == CONST["RENDER_VIEW_H"] * 3


def _function_body(source: str, signature: str) -> str:
    start = source.index(signature)
    brace = source.index("{", start)
    depth = 0
    for pos in range(brace, len(source)):
        char = source[pos]
        if char == "{":
            depth += 1
        elif char == "}":
            depth -= 1
            if depth == 0:
                return source[start : pos + 1]
    raise AssertionError("找不到 %s 的函数体" % signature)


def test_chrome_helpers_only_push_their_own_rectangle() -> None:
    source = APP_SCREEN.read_text(encoding="utf-8")
    full_width = [
        "render_panel_push_scratch",
        "text_at",
        "text_left",
        "text_center",
        "band_paint",
        "paint_all",
        "rect_abs",
    ]
    for signature in (
        "void app_screen_draw_info(",
        "void app_screen_draw_caption(",
        "void app_screen_draw_confirm(",
    ):
        body = _function_body(source, signature)
        assert "render_panel_push_scratch_rect(" in body, "%s 必须按区推送" % signature
        for token in full_width:
            # 整宽绘制只能出现在整屏页面里。前面不能是标识符字符,否则
            # ``put_text_center`` 会被 ``text_center`` 误判。
            pattern = r"(?<![A-Za-z0-9_])" + re.escape(token) + r"(?![A-Za-z0-9_])"
            assert re.search(pattern, body) is None, "%s 里出现了整宽绘制 %s" % (
                signature,
                token,
            )


def test_page_geometry_matches_firmware() -> None:
    html = INDEX_HTML.read_text(encoding="utf-8")
    page_w = re.search(r"var W = (\d+), H = (\d+), BPP = (\d+);", html)
    assert page_w is not None, "页面里找不到 Protocol 的宽高定义"
    assert int(page_w.group(1)) == CONST["RENDER_VIEW_W"]
    assert int(page_w.group(2)) == CONST["RENDER_PANEL_H"]
    assert int(page_w.group(3)) == 2

    view_h = re.search(r"var VIEW_H = (\d+);", html)
    assert view_h is not None and int(view_h.group(1)) == CONST["RENDER_VIEW_H"]

    band_rows = re.search(r"var BAND_ROWS = (\d+);", html)
    assert band_rows is not None and int(band_rows.group(1)) == CONST["RENDER_VIEW_BAND_ROWS"]

    status_h = re.search(r"var STATUS_H = (\d+);", html)
    assert status_h is not None and int(status_h.group(1)) == CONST["RENDER_STATUS_H"]


def test_hint_band_has_room_for_two_chinese_lines() -> None:
    """提示带是两行中文键位提示的落脚处:每条 20 行条带放一行 16 px 中文。

    这是第 1 条"中文字显示不全"的静态护栏:中文点阵 16 行,必须整行落在一条 20 行
    条带内;提示带只要 40 行,正好两条整带,不允许再压缩。
    """
    assert CONST["RENDER_HINT_H"] == 2 * CONST["RENDER_PANEL_SCRATCH_ROWS"]
    assert CONST["RENDER_CAPTION_H"] == CONST["RENDER_PANEL_SCRATCH_ROWS"]
    assert CONST["RENDER_CJK_HEIGHT"] <= CONST["RENDER_PANEL_SCRATCH_ROWS"]
