#!/usr/bin/env python3
"""Generate the CJK bitmap font used by the backscreen UI, including full GB2312.

The device has no LVGL and no vector font: every glyph is a 16x16 1-bit bitmap in
flash.  This script covers every GB2312 character plus all non-ASCII characters in
UI string literals, rasterises them from a system TrueType font, and writes
``components/render/src/font_cjk_data.c``.

It also includes ``EXTRA_CHARS``: built-in runtime names outside GB2312.  Common
Simplified Chinese names, including Web-extracted names with digits and punctuation,
are drawn directly.  An unsupported code point is never sent to the renderer as a
missing glyph: the settings UI spells it as ``{XXXX}`` and keeps the full name
scrollable and distinct.  The wire/store still hold the original UTF-8 name.

GB2312 covers ordinary Simplified Chinese in about 238 KB of 16x16 bitmaps plus a
small lookup table, with no PSRAM and no runtime allocation.  A full Unicode CJK
font does not fit internal flash.  Scanning UI strings too keeps "did we cover every
glyph the UI shows?" a checkable fact (see ``--check``).

Usage:
    python tools/backscreen/gen_cjk_font.py            # regenerate the C source
    python tools/backscreen/gen_cjk_font.py --check    # verify it is up to date

The generated file is committed; the font file itself is not needed to build.
"""

from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
SOURCES = [
    REPO / "main" / "app_screen.c",
    REPO / "main" / "app_backscreen.c",
    REPO / "main" / "main.c",
]
OUT_C = REPO / "components" / "render" / "src" / "font_cjk_data.c"
OUT_H = REPO / "components" / "render" / "include" / "render_cjk.h"

GLYPH_W = 16
GLYPH_H = 16
BYTES_PER_GLYPH = GLYPH_W * GLYPH_H // 8

# A readable Windows font with full Simplified Chinese coverage.  Override with
# --font when generating on another machine; the generated C file is committed so
# the font is not needed afterwards.
DEFAULT_FONT = Path(r"C:\Windows\Fonts\msyh.ttc")

# 运行期才出现的文字:手机同步过来的滤镜名。源码扫描扫不到,但设备必须能画。
# 覆盖范围按"够用且可解释"取:
#   - 产品内置的 5 个 LUT(原片 / 烟燧 / 暖砂 / 青岚 / 银盐)一定会显示;
#   - 其余是用户导入 .cube 时最常见的命名用字。不在表里的名字不会报错,设备自动
#     退回"滤镜 03/07"的序号写法(见 render_text_utf8_supported)。
EXTRA_CHARS = (
    "原片烟燧暖砂青岚银盐"        # 内置 LUT 名
    "冷调暖调黑白复古清晰胶片"    # 常见 .cube 命名用字
    "森林日落城市夜色人像风景"
    "暮光晨雾奶油青橙褪色柔光"
    "电影日系港风赛博极简胶片"
)

# GB2312 rows A1..A9 are punctuation/symbols (including full-width forms and
# kana); B0..F7 are the 6763 hanzi.  CPython's codec supplies a deterministic
# repertoire on every host; the TrueType font only supplies the pixels.
GB2312_CODE_RANGES = ((0xA1, 0xA9, 0xA1, 0xFE), (0xB0, 0xF7, 0xA1, 0xFE))


def gb2312_chars() -> set[str]:
    chars: set[str] = set()
    for first_lo, first_hi, second_lo, second_hi in GB2312_CODE_RANGES:
        for first in range(first_lo, first_hi + 1):
            for second in range(second_lo, second_hi + 1):
                try:
                    ch = bytes((first, second)).decode("gb2312")
                    if not ch.isspace():  # U+3000 is layout, not a visible glyph
                        chars.add(ch)
                except UnicodeDecodeError:
                    pass  # unassigned slots are not characters
    return chars


def coverage_chars() -> set[str]:
    """Full GB2312 plus product extras: names that render without fallback tokens."""
    return gb2312_chars() | set(EXTRA_CHARS)

STRING_RE = re.compile(r'"((?:[^"\\]|\\.)*)"')


def _decode_escapes(literal: str) -> str:
    out = []
    i = 0
    while i < len(literal):
        ch = literal[i]
        if ch != "\\":
            out.append(ch)
            i += 1
            continue
        nxt = literal[i + 1] if i + 1 < len(literal) else ""
        simple = {"n": "\n", "t": "\t", "r": "\r", '"': '"', "\\": "\\", "0": "\0"}
        if nxt in simple:
            out.append(simple[nxt])
            i += 2
        elif nxt == "x" and re.match(r"[0-9a-fA-F]{2}", literal[i + 2 : i + 4]):
            out.append(chr(int(literal[i + 2 : i + 4], 16)))
            i += 4
        else:  # unknown escape: keep it verbatim, it is not a UI glyph anyway
            out.append(ch)
            out.append(nxt)
            i += 2
    return "".join(out)


def strip_comments(text: str) -> str:
    """Remove C comments without touching comment-like text inside literals.

    A regex such as ``//[^\\n]*`` also eats the tail of ``"https://..."``,
    which then swallows the closing quote and makes the literal scanner miss
    every following UI string.  Keep string and character literals opaque while
    scanning so URLs and escaped quotes are preserved exactly.
    """
    out: list[str] = []
    i = 0
    n = len(text)
    while i < n:
        ch = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        if ch in ('"', "'"):
            quote = ch
            out.append(ch)
            i += 1
            while i < n:
                c = text[i]
                out.append(c)
                if c == "\\" and i + 1 < n:
                    out.append(text[i + 1])
                    i += 2
                    continue
                i += 1
                if c == quote:
                    break
        elif ch == "/" and nxt == "/":
            i += 2
            while i < n and text[i] != "\n":
                i += 1
            if i < n:
                out.append("\n")
                i += 1
        elif ch == "/" and nxt == "*":
            i += 2
            while i + 1 < n and not (text[i] == "*" and text[i + 1] == "/"):
                i += 1
            i = min(i + 2, n)
        else:
            out.append(ch)
            i += 1
    return "".join(out)


def collect_chars(sources: list[Path]) -> dict[str, set[str]]:
    """Return {source file: set of non-ASCII characters used in string literals}."""
    used: dict[str, set[str]] = {}
    for path in sources:
        if not path.is_file():
            continue
        text = path.read_text(encoding="utf-8")
        # Strip comments so commented-out text does not bloat the font.
        text = strip_comments(text)
        chars = set()
        for literal in STRING_RE.findall(text):
            for ch in _decode_escapes(literal):
                if ord(ch) >= 0x80:
                    chars.add(ch)
        if chars:
            used[path.name] = chars
    return used


def rasterise(chars: set[str], font_path: Path) -> dict[int, bytes]:
    from PIL import Image, ImageDraw, ImageFont

    font = ImageFont.truetype(str(font_path), GLYPH_H)
    bitmaps: dict[int, bytes] = {}
    for ch in sorted(chars):
        cp = ord(ch)
        img = Image.new("L", (GLYPH_W, GLYPH_H), 0)
        draw = ImageDraw.Draw(img)
        bbox = draw.textbbox((0, 0), ch, font=font)
        w = bbox[2] - bbox[0]
        h = bbox[3] - bbox[1]
        ox = (GLYPH_W - w) // 2 - bbox[0]
        oy = (GLYPH_H - h) // 2 - bbox[1]
        draw.text((ox, oy), ch, fill=255, font=font)
        pixels = img.load()
        data = bytearray(BYTES_PER_GLYPH)
        for y in range(GLYPH_H):
            for x in range(GLYPH_W):
                if pixels[x, y] >= 96:  # no anti-aliasing on a 1-bit panel
                    data[y * 2 + x // 8] |= 0x80 >> (x % 8)
        if not any(data):
            raise SystemExit(f"glyph for U+{cp:04X} {ch!r} rendered empty; pick another font")
        bitmaps[cp] = bytes(data)
    return bitmaps


def render_c(bitmaps: dict[int, bytes]) -> str:
    cps = sorted(bitmaps)
    lines = [
        "/*",
        " * Generated by tools/backscreen/gen_cjk_font.py -- do not edit by hand.",
        " *",
        " * 16x16 1-bit glyphs, row-major, MSB first, %d bytes per glyph." % BYTES_PER_GLYPH,
        " * Regenerate after changing any UI string (the generator scans the main/ sources).",
        " */",
        "",
        '#include "render_cjk.h"',
        "",
        "const uint16_t render_cjk_codepoints[] = {",
    ]
    for i in range(0, len(cps), 12):
        row = ", ".join(f"0x{cp:04X}" for cp in cps[i : i + 12])
        lines.append(f"    {row},")
    lines += ["};", "", "const uint8_t render_cjk_bitmaps[][32] = {"]
    for cp in cps:
        data = bitmaps[cp]
        rows = []
        for i in range(0, len(data), 16):
            rows.append("        " + ", ".join(f"0x{b:02X}" for b in data[i : i + 16]) + ",")
        lines.append(f"    /* U+{cp:04X} */ {{")
        lines += rows
        lines.append("    },")
    lines += [
        "};",
        "",
        f"const size_t render_cjk_count = {len(cps)};",
        "",
    ]
    return "\n".join(lines)


HEADER = """/*
 * render_cjk.h -- 16x16 1-bit CJK glyph table generated from the UI strings.
 *
 * The table is sorted by code point so the renderer can binary-search it.
 * render_cjk_lookup() in render.c is the only consumer.
 */
#ifndef RENDER_CJK_H
#define RENDER_CJK_H

#include <stddef.h>
#include <stdint.h>

#define RENDER_CJK_WIDTH 16
#define RENDER_CJK_HEIGHT 16
#define RENDER_CJK_BYTES 32

extern const uint16_t render_cjk_codepoints[];
extern const uint8_t render_cjk_bitmaps[][RENDER_CJK_BYTES];
extern const size_t render_cjk_count;

#endif /* RENDER_CJK_H */
"""


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--check", action="store_true", help="verify the generated file is current")
    parser.add_argument("--font", type=Path, default=DEFAULT_FONT, help="TrueType/OpenType font with CJK glyphs")
    parser.add_argument(
        "--no-extra",
        action="store_true",
        help="leave out EXTRA_CHARS (runtime filter names); only for measuring source coverage",
    )
    args = parser.parse_args(argv)

    used = collect_chars(SOURCES)
    chars = set().union(*used.values()) if used else set()
    if not args.no_extra:
        chars |= coverage_chars()
    if not chars:
        print("no non-ASCII UI text found; nothing to generate", file=sys.stderr)
        return 1
    if not args.font.is_file():
        print(f"font not found: {args.font} (pass --font)", file=sys.stderr)
        return 1

    bitmaps = rasterise(chars, args.font)
    wanted_c = render_c(bitmaps)

    if args.check:
        current = OUT_C.read_text(encoding="utf-8") if OUT_C.is_file() else ""
        if current != wanted_c:
            current_cps = {int(x, 16) for x in re.findall(r"U\+([0-9A-F]{4})", current)}
            missing = sorted(set(bitmaps) - current_cps)
            detail = ", ".join(f"U+{cp:04X}" for cp in missing[:20])
            print(f"{OUT_C.relative_to(REPO)} is out of date; regenerate it.", file=sys.stderr)
            if detail:
                print(f"missing glyphs: {detail}", file=sys.stderr)
            return 1
        print(f"font coverage OK: {len(bitmaps)} glyphs, {len(bitmaps) * BYTES_PER_GLYPH} bytes")
        return 0

    OUT_C.write_text(wanted_c, encoding="utf-8", newline="\n")
    if not OUT_H.is_file():
        OUT_H.write_text(HEADER, encoding="utf-8", newline="\n")
    per_file = ", ".join(f"{name}: {len(c)}" for name, c in sorted(used.items()))
    print(f"wrote {OUT_C.relative_to(REPO)}: {len(bitmaps)} glyphs ({per_file})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
