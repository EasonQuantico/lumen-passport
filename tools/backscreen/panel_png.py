#!/usr/bin/env python3
"""Draw the 240x320 backscreen layout as a PNG, from the firmware's own constants.

Why this exists: the device panel is a 240x320 SPI LCD with no framebuffer we can dump
over the network, so "does the layout still tile correctly after my change" is otherwise
only checkable by staring at hardware. This tool renders the *geometry* (every region the
UI is allowed to paint) into an image, using ``components/render/include/render.h`` as the
single source of truth -- the same header ``tests/backscreen/test_layout_regions.py``
parses. Regions are drawn as labelled boxes, not as UI pixels: the point is to see at a
glance that nothing overlaps and that the preview keeps 3:4.

Usage:
    python tools/backscreen/panel_png.py [out.png] [--scale 2]

The script needs Pillow; it is a developer aid, not part of the firmware build or the
host-test gate, so a missing Pillow is reported instead of failing the suite.
"""

from __future__ import annotations

import argparse
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
HEADER = ROOT / "components" / "render" / "include" / "render.h"


def load_constants(header: pathlib.Path = HEADER) -> dict[str, int]:
    """Parse ``#define NAME value`` lines, resolving the few simple expressions we use."""
    text = header.read_text(encoding="utf-8")
    raw: dict[str, str] = {}
    for name, value in re.findall(r"^\s*#define\s+(RENDER_[A-Z0-9_]+)\s+(.+?)\s*(?://.*)?$",
                                 text, re.M):
        raw[name] = value
    const: dict[str, int] = {}

    def resolve(name: str, depth: int = 0) -> int:
        if name in const:
            return const[name]
        if depth > 8 or name not in raw:
            raise KeyError(f"cannot resolve {name}")
        # C 整数字面量带 u/U/l/L 后缀(0x0000u、320u),Python 的 eval 不认,先剥掉。
        expr = re.sub(r"(0[xX][0-9a-fA-F]+|\d+)[uUlL]+\b", r"\1", raw[name].strip())
        for token in sorted(re.findall(r"[A-Z][A-Z0-9_]+", expr), key=len, reverse=True):
            if token in raw:
                expr = re.sub(r"\b%s\b" % token, str(resolve(token, depth + 1)), expr)
        # 有些宏不是几何(例如颜色宏展开成 RGB565(...)),解析不了就跳过,
        # 让几何常量这一层的图不受它们影响。
        if re.search(r"[A-Za-z_][A-Za-z0-9_]*\(", expr) or re.search(r"\bRENDER_", expr):
            raise KeyError(name)
        value = eval(expr, {"__builtins__": {}}, {})  # noqa: S307 - digits and +-*/() only
        const[name] = int(value)
        return const[name]

    for name in raw:
        try:
            resolve(name)
        except KeyError:
            continue
    return const


def draw(const: dict[str, int], scale: int = 2):
    from PIL import Image, ImageDraw, ImageFont

    # 中文字要用系统的微软雅黑;PIL 自带的位图字体没有汉字,标注会变成豆腐块。
    def font(size):
        for path in (r"C:\Windows\Fonts\msyh.ttc", r"C:\Windows\Fonts\simhei.ttf"):
            try:
                return ImageFont.truetype(path, size)
            except OSError:
                continue
        return ImageFont.load_default()

    pw, ph = const["RENDER_PANEL_W"], const["RENDER_PANEL_H"]
    img = Image.new("RGB", (pw * scale, ph * scale), (18, 16, 20))
    d = ImageDraw.Draw(img)

    def box(x, y, w, h, fill, outline, label, sub=""):
        d.rectangle([x * scale, y * scale, (x + w - 1) * scale, (y + h - 1) * scale],
                    fill=fill, outline=outline)
        d.text((x * scale + 5, y * scale + 3), label, fill=(240, 234, 220),
               font=font(10 * scale // 2))
        if sub:
            d.text((x * scale + 5, y * scale + 3 + 12 * scale // 2), sub,
                   fill=(150, 160, 140), font=font(9 * scale // 2))

    # 1) 顶部状态栏:设备独占,页面的条带从它下面才开始。
    box(0, 0, pw, const["RENDER_STATUS_H"], (44, 22, 18), (214, 150, 74),
        "STATUS %d px" % const["RENDER_STATUS_H"], "REC/STBY · 电量 · fps · 信号")

    # 2) 左侧 3:4 取景面:页面唯一能送来的区域。
    vw, vh = const["RENDER_VIEW_W"], const["RENDER_VIEW_H"]
    box(const["RENDER_VIEW_X"], const["RENDER_VIEW_Y"], vw, vh, (22, 30, 40), (90, 120, 150),
        "PREVIEW %dx%d" % (vw, vh), "3:4 · %d 带 x %d 行" %
        (const["RENDER_VIEW_BANDS"], const["RENDER_VIEW_BAND_ROWS"]))
    if vw * 4 != vh * 3:
        d.rectangle([0, 0, pw * scale - 1, ph * scale - 1], outline=(220, 60, 60))

    # 3) 右侧信息列:滤镜名/强度条/帧号,全部设备自己画。
    box(const["RENDER_INFO_X"], const["RENDER_VIEW_Y"], const["RENDER_INFO_W"],
        const["RENDER_INFO_H"], (26, 26, 30), (120, 110, 90), "INFO %d px" %
        const["RENDER_INFO_W"], "滤镜名 · 强度 · 帧号")

    # 4) 底部边码条:胶卷名 + 帧号,像片基上的刻字。
    box(0, const["RENDER_CAPTION_Y"], pw, const["RENDER_CAPTION_H"], (14, 14, 18),
        (200, 180, 130), "CAPTION %d px" % const["RENDER_CAPTION_H"], "P800 · 07A · 3:4")

    # 5) 底部两行提示带:键位/状态提示,中文 16 px 一行正好一条 20 行带。
    box(0, const["RENDER_HINT_Y"], pw, const["RENDER_HINT_H"], (18, 20, 24),
        (120, 110, 90), "HINT %d px" % const["RENDER_HINT_H"],
        "UP/DOWN 换滤镜 · OK 拍照/存删 · 长按设置")

    return img


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description="Render the backscreen layout to a PNG.")
    ap.add_argument("out", nargs="?", default=str(ROOT / ".tmp" / "panel_layout.png"))
    ap.add_argument("--scale", type=int, default=2, help="pixel scale for easier reading")
    args = ap.parse_args(argv)

    try:
        const = load_constants()
        img = draw(const, max(1, args.scale))
    except ImportError:
        print("Pillow is not installed; panel_png.py is a visual aid only")
        return 2
    out = pathlib.Path(args.out)
    out.parent.mkdir(parents=True, exist_ok=True)
    img.save(out)
    print(f"wrote {out} ({img.width}x{img.height}) from {HEADER.relative_to(ROOT)}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
