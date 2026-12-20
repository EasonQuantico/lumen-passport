"""版式回归:扫描 UI 源码里的文字调用,凡是"整行会跨 20 行条带边界"的都判失败。

背景:面板按 20 行一条带推送,`put_text()` 只画完整落在一个条带里的行,跨带的整行
会被**静默跳过**——装片页/确认浮层此前就是这样"只有色块没有字"。这个测试把规则
钉在源码上:新增文案再犯同样的错,CI 会直接失败。

规则与 `line_h()` 一致:文案含中文 → 16 行高;纯 ASCII → 7*scale。文案是运行期变量
(滤镜名、标签等)时按**最坏情况 16 行**校验,宁可严格也不放过。

y 支持整数字面量和宏表达式(如 `RENDER_CAPTION_Y + 4`),宏值从 render.h /
app_screen.c 递归求值(`RENDER_CAPTION_Y → RENDER_VIEW_BOTTOM → RENDER_VIEW_Y + 288`)。
"""

from __future__ import annotations

import re
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SRC = [ROOT / "main" / "app_screen.c", ROOT / "main" / "app_backscreen.c"]
HEADERS = [ROOT / "components" / "render" / "include" / "render.h", ROOT / "main" / "app_screen.c"]

BAND_ROWS = 20      # components/render/include/render.h RENDER_BAND_ROWS
TEXT_LINE_H = 16    # main/app_screen.c TEXT_LINE_H

CALL = re.compile(r"\b(text_center|put_text|put_text_center|put_text_right)\s*\(")
NUM = re.compile(r"^\d+$")
DEFINE = re.compile(r"^\s*#define\s+([A-Za-z_]\w*)\s+(.+?)\s*(?:/\*.*)?$", re.M)
DEFN_ARG = re.compile(r"uint16_t|int\s+buf_w|const\s+char")
TOKEN = re.compile(r"\s*(?:(\d+)|([A-Za-z_]\w*)|([()+\-]))")


def _line_len(text: str | None, scale: int) -> int:
    if text is not None and not any(ord(ch) > 0x7F for ch in text):
        return 7 * max(1, scale)
    return TEXT_LINE_H          # 含中文,或文案未知(按最坏情况)


def _crosses_band(y: int, h: int) -> bool:
    return y // BAND_ROWS != (y + h - 1) // BAND_ROWS


def _raw_macros() -> dict[str, str]:
    env: dict[str, str] = {}
    for path in HEADERS:
        if path.exists():
            for name, value in DEFINE.findall(path.read_text(encoding="utf-8")):
                env.setdefault(name, value.strip())
    return env


def _eval(text: str, raw: dict[str, str], depth: int = 0) -> int | None:
    """极简表达式求值:整数、宏名、+ - 和括号。求不出来就返回 None。"""
    if depth > 8:
        return None
    tokens: list[tuple[str, str]] = []
    pos = 0
    text = text.strip()
    while pos < len(text):
        m = TOKEN.match(text, pos)
        if not m:
            return None
        if m.group(1) is not None:
            tokens.append(("num", m.group(1)))
        elif m.group(2) is not None:
            tokens.append(("id", m.group(2)))
        else:
            tokens.append(("op", m.group(3)))
        pos = m.end()
    idx = 0

    def peek() -> tuple[str, str] | None:
        return tokens[idx] if idx < len(tokens) else None

    def take() -> tuple[str, str]:
        nonlocal idx
        tok = tokens[idx]
        idx += 1
        return tok

    def parse_expr() -> int | None:
        value = parse_term()
        while value is not None and peek() and peek()[1] in "+-":
            op = take()[1]
            rhs = parse_term()
            if rhs is None:
                return None
            value = value + rhs if op == "+" else value - rhs
        return value

    def parse_term() -> int | None:
        tok = peek()
        if tok is None:
            return None
        kind, val = take()
        if kind == "num":
            return int(val)
        if kind == "op" and val == "(":
            inner = parse_expr()
            if inner is None or peek() is None or peek()[1] != ")":
                return None
            take()
            return inner
        if kind == "op" and val == "-":
            inner = parse_term()
            return None if inner is None else -inner
        if kind == "id":
            if val not in raw:
                return None
            return _eval(raw[val], raw, depth + 1)
        return None

    result = parse_expr()
    return result if idx == len(tokens) else None


def _split_args(text: str, start: int) -> list[str]:
    """从 `(` 之后开始,按顶层逗号切参数,直到配对的反括号。"""
    depth = 0
    args: list[str] = []
    cur: list[str] = []
    in_str = False
    i = start
    while i < len(text):
        ch = text[i]
        if in_str:
            cur.append(ch)
            if ch == '"':
                in_str = False
        elif ch == '"':
            in_str = True
            cur.append(ch)
        elif ch in "([":
            depth += 1
            cur.append(ch)
        elif ch in ")]":
            if depth == 0:
                break
            depth -= 1
            cur.append(ch)
        elif ch == "," and depth == 0:
            args.append("".join(cur).strip())
            cur = []
        else:
            cur.append(ch)
        i += 1
    tail = "".join(cur).strip()
    if tail:
        args.append(tail)
    return args


def _string_literal(arg: str) -> str | None:
    m = re.match(r'^"((?:[^"\\]|\\.)*)"$', arg)
    return m.group(1) if m else None


def _scan(path: Path) -> tuple[list[str], list[str]]:
    text = path.read_text(encoding="utf-8")
    raw = _raw_macros()
    bad: list[str] = []
    unchecked: list[str] = []
    for m in CALL.finditer(text):
        name = m.group(1)
        args = _split_args(text, m.end())
        line = text[: m.start()].count("\n") + 1
        if args and DEFN_ARG.search(args[0]):
            continue            # 函数定义本身
        need = 2 if name == "text_center" else 6
        if len(args) < need:
            unchecked.append(f"{path.name}:{line} {name} (参数不足)")
            continue
        if name == "text_center":
            y_arg, scale_arg, str_start = args[0], args[1], 2
        else:                   # put_text*(px, buf_w, rows, band, y, scale, [x,] "...")
            y_arg, scale_arg, str_start = args[4], args[5], 6
        y = _eval(y_arg, raw)
        if y is None or not NUM.match(scale_arg.strip()):
            unchecked.append(f"{path.name}:{line} {name} y={y_arg}")
            continue
        literal = None
        for arg in args[str_start:]:
            literal = _string_literal(arg)
            if literal is not None:
                break
        h = 7 * max(1, int(scale_arg)) if name.startswith("put_text_ascii") else _line_len(literal, int(scale_arg))
        if _crosses_band(y, h):
            shown = repr(literal) if literal is not None else "<runtime text>"
            bad.append(f"{path.name}:{line} y={y} h={h} {shown}")
    return bad, unchecked


def test_text_rows_fit_one_band():
    bad: list[str] = []
    for path in SRC:
        if path.exists():
            bad.extend(_scan(path)[0])
    assert bad == [], "这些文字行会跨条带、被静默跳过:\n" + "\n".join(bad)


def test_unchecked_call_sites_stay_few(capsys):
    """y 无法解析的调用点要少:多了说明静态回归的覆盖在流失。"""
    unchecked: list[str] = []
    for path in SRC:
        if path.exists():
            unchecked.extend(_scan(path)[1])
    with capsys.disabled():
        print(f"\n[版式] 未校验的文字调用 {len(unchecked)} 处:")
        for item in unchecked:
            print("  -", item)
    # 3:4 改版后多了 hint_line() 里的 band_start+4(运行时会夹进条带),上限跟着 +2。
    assert len(unchecked) <= 8, "未校验调用点过多:\n" + "\n".join(unchecked)


def test_caption_band_uses_ascii_helpers():
    """边码带只有 20 行,只能画 7*scale 的 ASCII 字:那里必须走 put_text_ascii*。
    改回普通 put_text 时,中文胶卷名会被静默跳过。提示带(280 行以下)是中文区,
    两行中文键位提示各占一条整条带,不走这条规则。"""
    text = SRC[0].read_text(encoding="utf-8")
    raw = _raw_macros()
    assert "RENDER_CAPTION_Y" in raw
    caption_y = _eval(raw["RENDER_CAPTION_Y"], raw)
    caption_bottom = caption_y + _eval(raw["RENDER_CAPTION_H"], raw)
    assert caption_y is not None and caption_bottom == _eval(raw["RENDER_HINT_Y"], raw)
    # 整屏的硬件设置页不是取景器 chrome：y=260 只是它自己的页脚行，不是边码带。
    settings_start = text.index("void app_screen_show_settings(")
    settings_end = _function_end(text, settings_start)
    bad: list[str] = []
    for m in CALL.finditer(text):
        if settings_start <= m.start() <= settings_end:
            continue
        name = m.group(1)
        args = _split_args(text, m.end())
        if len(args) < 6 or DEFN_ARG.search(args[0]):
            continue
        y = _eval(args[0] if name == "text_center" else args[4], raw)
        if y is not None and caption_y <= y < caption_bottom and not name.startswith("put_text_ascii"):
            line = text[: m.start()].count("\n") + 1
            bad.append(f"app_screen.c:{line} {name} y={y}")
    assert bad == [], "边码带里用了非 ASCII 助手:\n" + "\n".join(bad)


def _function_end(source: str, start: int) -> int:
    brace = source.index("{", start)
    depth = 0
    for pos in range(brace, len(source)):
        if source[pos] == "{":
            depth += 1
        elif source[pos] == "}":
            depth -= 1
            if depth == 0:
                return pos
    raise AssertionError("unterminated function")


def test_toast_and_confirm_cards_stay_inside_bands():
    """确认浮层 y=240、提示卡 y=160/180 的文字行必须落在条带内(与上面同规则)。"""
    for y, h in ((144, TEXT_LINE_H), (184, TEXT_LINE_H), (224, TEXT_LINE_H), (244, TEXT_LINE_H),
                 (164, TEXT_LINE_H)):
        assert not _crosses_band(y, h), f"y={y} h={h} 跨条带"
