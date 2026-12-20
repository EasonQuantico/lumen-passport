#!/usr/bin/env python3
"""Render the generated CJK glyph table to a PNG so a human can eyeball it.

The device draws glyphs on a 240x320 panel; a wrong-looking glyph (half a character,
a rectangle where a letter should be) compiles fine and only shows up when someone
flashes the board.  This tool decodes ``font_cjk_data.c`` -- the exact bytes that go
into flash -- and lays them out as a contact sheet.

Usage:
    python tools/backscreen/preview_font.py [-o out.png] [--scale 4]
"""

from __future__ import annotations

import argparse
import re
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
DATA_C = REPO / "components" / "render" / "src" / "font_cjk_data.c"
GLYPH_W, GLYPH_H, COLS = 16, 16, 16


def load_glyphs(path: Path) -> tuple[list[int], list[list[int]]]:
    text = path.read_text(encoding="utf-8")
    cps_block = text.split("render_cjk_codepoints[] = {", 1)[1].split("};", 1)[0]
    cps = [int(m, 16) for m in re.findall(r"0x([0-9A-Fa-f]{4})", cps_block)]
    rows = []
    for body in re.findall(r"/\* U\+[0-9A-F]{4} \*/ \{(.*?)\},", text, re.S):
        rows.append([int(v, 16) for v in re.findall(r"0x([0-9A-Fa-f]{2})", body)])
    if len(rows) != len(cps):
        raise SystemExit(f"{path}: {len(cps)} code points but {len(rows)} glyph rows")
    return cps, rows


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("-o", "--out", type=Path, default=REPO / ".tmp" / "font-preview.png")
    parser.add_argument("--scale", type=int, default=4, help="pixel magnification")
    parser.add_argument("--cols", type=int, default=COLS)
    args = parser.parse_args()

    from PIL import Image, ImageDraw

    cps, rows = load_glyphs(DATA_C)
    cols = max(1, args.cols)
    grid_rows = (len(cps) + cols - 1) // cols
    scale = max(1, args.scale)
    cell_w = GLYPH_W * scale + 6
    cell_h = GLYPH_H * scale + 6
    img = Image.new("RGB", (cols * cell_w + 6, grid_rows * cell_h + 6), (18, 20, 26))
    draw = ImageDraw.Draw(img)
    for idx, (cp, glyph) in enumerate(zip(cps, rows)):
        ox = 6 + (idx % cols) * cell_w
        oy = 6 + (idx // cols) * cell_h
        for gy in range(GLYPH_H):
            for gx in range(GLYPH_W):
                if glyph[gy * 2 + gx // 8] >> (7 - (gx % 8)) & 1:
                    x = ox + gx * scale
                    y = oy + gy * scale
                    draw.rectangle([x, y, x + scale - 1, y + scale - 1], fill=(238, 240, 244))
        draw.rectangle([ox - 1, oy - 1, ox + GLYPH_W * scale, oy + GLYPH_H * scale],
                       outline=(60, 66, 78))
    args.out.parent.mkdir(parents=True, exist_ok=True)
    img.save(args.out)
    print(f"{args.out}: {len(cps)} glyphs, {cols} per row, scale {scale}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
