"""Reconcile the web console's ``encodeBand`` against ``protocol/tools/reference_codec.py``.

Usage:
    node tools/backscreen/_console_encode_probe.js tests/backscreen/.build/console-check.js \\
        tests/backscreen/.build/console.hex
    python tools/backscreen/_check_console_codec.py tests/backscreen/.build/console.hex

几何从 console 自己写出的 24 B 头里读(y0/rows/w/seq/ts),然后用同样的参数让参考
实现编码一遍 —— 这样页面改条带高度(24 行 -> 48 行)时,这项检查不会变成"测试自己
的旧形状",仍然逐字节比对载荷编码与头布局。
"""

from __future__ import annotations

import pathlib
import struct
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "protocol" / "tools"))

import reference_codec as ref  # noqa: E402


def main() -> int:
    if len(sys.argv) < 2:
        print("usage: python tools/backscreen/_check_console_codec.py <hexfile>")
        return 2
    hexfile = pathlib.Path(sys.argv[1])
    lines = [line.strip() for line in hexfile.read_text(encoding="ascii").splitlines() if line.strip()]
    if not lines:
        print("console frame file is empty")
        return 1

    for index, line in enumerate(lines, 1):
        got = bytes.fromhex(line)
        prefix = f"packet {index}: " if len(lines) > 1 else ""
        if len(got) < ref.HEADER_SIZE:
            print(f"{prefix}console frame is {len(got)} B, shorter than the {ref.HEADER_SIZE} B header")
            return 1

        # magic/ver/type 由参考实现自己校验;这里只取几何与序号,用于重建期望字节。
        w, _h, y0, rows, _plen, seq, ts_ms = struct.unpack_from("<HHHHHII", got, 6)
        payload = got[ref.HEADER_SIZE:]
        if len(payload) != w * rows * 2:
            print(f"{prefix}console payload {len(payload)} B != w*rows*2 = {w * rows * 2} B")
            return 1

        want = ref.encode_frame(payload, seq=seq, ts_ms=ts_ms, y0=y0, rows=rows, w=w)
        if got != want:
            print(f"{prefix}MISMATCH: console {len(got)} B vs reference {len(want)} B")
            limit = min(len(got), len(want))
            for i in range(limit):
                if got[i] != want[i]:
                    print(f"{prefix}first diff at byte {i}: console={got[i]:#04x} reference={want[i]:#04x}")
                    break
            return 1

    print(f"console bytes == reference codec ({len(lines)} frame(s); last {len(want)} B, {w}x{rows} band at y={y0})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
