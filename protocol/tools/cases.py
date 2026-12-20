"""Fixture case table: the single definition of every golden fixture.

Both ``tools/gen_fixtures.py`` (writer) and ``tests/`` (reader) import this
module, so the bytes on disk and the expectations in the tests can never drift
apart without a failing test.
"""

from __future__ import annotations

import random
import struct
from typing import Any

import reference_codec as rc

W, H = rc.PANEL_W, rc.PANEL_H


def gradient_payload(w: int, rows: int) -> bytes:
    """Deterministic RGB565LE band with a two-axis gradient (catches byte order)."""
    out = bytearray()
    for y in range(rows):
        for x in range(w):
            packed = ((x * 7) & 0x1F) << 11 | ((x * 3) & 0x3F) << 5 | ((y * 5) & 0x1F)
            out += struct.pack("<H", packed)
    return bytes(out)


def noise_payload(size: int, seed: int) -> bytes:
    """Seeded pseudo-random payload: incompressible, so length assumptions show up."""
    return random.Random(seed).randbytes(size)


def rle_like_payload(size: int, seed: int = 0xC0FFEE) -> bytes:
    """Deterministic run-length shaped bytes; the protocol layer treats payload as opaque."""
    out = bytearray()
    value = 0
    rng = random.Random(seed)
    while len(out) < size:
        run = rng.randint(2, 8)
        out += bytes([run, value & 0xFF, (value >> 8) & 0xFF])
        value = (value + 37) & 0xFFFF
    return bytes(out[:size])


def _frame_case(
    case_id: str,
    *,
    expect: str,
    payload: bytes = b"",
    seq: int = 1,
    ts_ms: int = 1000,
    y0: int = 0,
    rows: int = 1,
    fmt: int | str = 1,
    w: int = W,
    h: int = H,
    flags: int | None = None,
) -> dict[str, Any]:
    raw = rc.encode_frame(payload, seq=seq, ts_ms=ts_ms, y0=y0, rows=rows, fmt=fmt, w=w, h=h, flags=flags)
    return {
        "id": case_id,
        "file": f"wire/{case_id}.bin",
        "expect": expect,
        "bytes": raw,
        "header": {
            "ver": 1,
            "type": rc.ENUMS["type"]["frame"],
            "fmt": rc.ENUMS["fmt"]["rgb565"] if isinstance(fmt, int) and fmt == 1 else fmt,
            "w": w,
            "h": h,
            "y0": y0,
            "rows": rows,
            "payload_len": len(payload),
            "seq": seq,
            "ts_ms": ts_ms,
        },
    }


def _mutate(raw: bytes, offset: int, value: bytes) -> bytes:
    buf = bytearray(raw)
    buf[offset : offset + len(value)] = value
    return bytes(buf)


def build_wire_cases() -> list[dict[str, Any]]:
    """Structural cases: codes 1–7 and 11, plus the OK baselines."""
    band = 20
    full_raw = gradient_payload(W, band)          # 240*20*2 = 9600 B
    small_raw = gradient_payload(W, 2)            # 960 B
    rle = rle_like_payload(2400)

    ok_band00 = _frame_case(
        "frame_band00_rgb565", expect="OK", payload=full_raw, seq=1, ts_ms=1000, y0=0, rows=band
    )
    ok_band01 = _frame_case(
        "frame_band01_rgb565", expect="OK", payload=full_raw, seq=2, ts_ms=1066, y0=band, rows=band
    )
    ok_tail = _frame_case(
        "frame_tail_rgb565", expect="OK", payload=small_raw, seq=3, ts_ms=1132, y0=H - 2, rows=2
    )
    ok_rle = _frame_case(
        "frame_band_rle565", expect="OK", payload=rle, seq=4, ts_ms=1200, y0=0, rows=band, fmt="rle565"
    )

    base = ok_band00["bytes"]

    cases: list[dict[str, Any]] = [ok_band00, ok_band01, ok_tail, ok_rle]

    cases.append(
        {
            "id": "err_magic",
            "file": "wire/err_magic.bin",
            "expect": "ERR_MAGIC",
            "bytes": _mutate(base, 0, b"XY"),
        }
    )
    cases.append(
        {
            "id": "err_ver",
            "file": "wire/err_ver.bin",
            "expect": "ERR_VER",
            "bytes": _mutate(base, 2, bytes([2])),
        }
    )
    cases.append(
        {
            "id": "err_type",
            "file": "wire/err_type.bin",
            "expect": "ERR_TYPE",
            "bytes": _mutate(base, 3, bytes([9])),
        }
    )
    cases.append(
        {
            "id": "err_fmt",
            "file": "wire/err_fmt.bin",
            "expect": "ERR_FMT",
            "bytes": _mutate(base, 5, bytes([9])),
        }
    )
    cases.append(
        {
            "id": "err_len_truncated",
            "file": "wire/err_len_truncated.bin",
            "expect": "ERR_LEN",
            "bytes": base[:-2],
        }
    )
    cases.append(
        {
            "id": "err_len_declared",
            "file": "wire/err_len_declared.bin",
            "expect": "ERR_LEN",
            "bytes": _mutate(base, 14, struct.pack("<H", len(full_raw) + 1)),
        }
    )
    cases.append(
        {
            "id": "err_len_header_only",
            "file": "wire/err_len_header_only.bin",
            "expect": "ERR_LEN",
            "bytes": base[: rc.HEADER_SIZE - 1],
        }
    )
    cases.append(
        {
            "id": "err_bounds_rows",
            "file": "wire/err_bounds_rows.bin",
            "expect": "ERR_BOUNDS",
            "bytes": _mutate(base, 10, struct.pack("<H", 310)),  # y0=310 + 20 rows > 320
        }
    )
    cases.append(
        {
            "id": "err_bounds_w",
            "file": "wire/err_bounds_w.bin",
            "expect": "ERR_BOUNDS",
            "bytes": _mutate(base, 6, struct.pack("<H", 241)),
        }
    )
    # fmt=rgb565 declares 9598 payload bytes and carries 9598 bytes: the length
    # check passes, so the raw band size check (w*rows*2 = 9600) is what fires.
    oversize = bytearray(base[: rc.HEADER_SIZE + len(full_raw) - 2])
    struct.pack_into("<H", oversize, 14, len(full_raw) - 2)
    cases.append(
        {
            "id": "err_oversize",
            "file": "wire/err_oversize.bin",
            "expect": "ERR_OVERSIZE",
            "bytes": bytes(oversize),
        }
    )
    return cases


def build_seq_cases() -> dict[str, Any]:
    """ERR_SEQ needs a stateful stream, so it is modelled explicitly."""
    payload = gradient_payload(W, 2)
    first = rc.encode_frame(payload, seq=100, ts_ms=1000, y0=0, rows=2)
    replay = rc.encode_frame(payload, seq=100, ts_ms=1010, y0=0, rows=2)  # duplicate seq
    too_old = rc.encode_frame(payload, seq=60, ts_ms=1020, y0=0, rows=2)  # 40 behind: outside the 32-window
    return {
        "files": {
            "wire/seq_first.bin": first,
            "wire/seq_replay.bin": replay,
            "wire/seq_too_old.bin": too_old,
        },
        "scenario": {
            "id": "err_seq",
            "expect": "ERR_SEQ",
            "steps": [
                {"file": "wire/seq_first.bin", "expect": "OK"},
                {"file": "wire/seq_replay.bin", "expect": "ERR_SEQ"},
                {"file": "wire/seq_too_old.bin", "expect": "ERR_SEQ"},
            ],
        },
    }


def build_ctrl_cases() -> list[dict[str, Any]]:
    """Control-plane JSON cases: valid messages plus one violation per rule."""
    hello = {
        "t": "hello",
        "v": 1,
        "proto": "passport-backscreen/1",
        "device_id": "FoloPassport-A1",
        "fw_ver": "0.1.0",
        "token": "0123456789abcdef0123456789abcdef",
        "caps": {
            "w": 240,
            "h": 320,
            "formats": ["rgb565", "rle565"],
            "max_payload": 16384,
            "fps_max": 10,
        },
    }
    state = {
        "t": "state",
        "id": "FoloPassport-A1",
        "fw_ver": "0.1.0",
        "online": True,
        "battery_pct": 87,
        "fps": 9.5,
        "dropped": 3,
        "seq_last": 418,
        "uptime_ms": 1234567,
        "rssi_dbm": -58,
        "last_error": 0,
    }
    ack = {"t": "ack", "seq": 418, "code": 0}
    bye = {"t": "bye", "code": 9, "reason": "user"}

    cases: list[dict[str, Any]] = [
        {"id": "hello_ok", "file": "ctrl/hello_ok.json", "valid": True, "doc": hello},
        {"id": "state_ok", "file": "ctrl/state_ok.json", "valid": True, "doc": state},
        {"id": "ack_ok", "file": "ctrl/ack_ok.json", "valid": True, "doc": ack},
        {"id": "bye_ok", "file": "ctrl/bye_ok.json", "valid": True, "doc": bye},
        {
            "id": "hello_extra_field",
            "file": "ctrl/hello_extra_field.json",
            "valid": True,
            "doc": {**hello, "future_field": {"nested": True}},
            "note": "unknown fields are tolerated for forward compatibility",
        },
        {"id": "hello_bad_ver", "file": "ctrl/hello_bad_ver.json", "valid": False, "doc": {**hello, "v": 2}},
        {
            "id": "hello_bad_token",
            "file": "ctrl/hello_bad_token.json",
            "valid": False,
            "doc": {**hello, "token": "short"},
        },
        {
            "id": "hello_bad_caps",
            "file": "ctrl/hello_bad_caps.json",
            "valid": False,
            "doc": {**hello, "caps": {**hello["caps"], "formats": ["h264"]}},
        },
        {
            "id": "ack_bad_code",
            "file": "ctrl/ack_bad_code.json",
            "valid": False,
            "doc": {**ack, "code": 13},
        },
        {
            "id": "state_missing_field",
            "file": "ctrl/state_missing_field.json",
            "valid": False,
            "doc": {k: v for k, v in state.items() if k != "battery_pct"},
        },
        {
            "id": "bye_free_text_reason",
            "file": "ctrl/bye_free_text_reason.json",
            "valid": False,
            "doc": {**bye, "reason": "panic at frame.c:88"},
            "note": "free text would leak stack details; only the fixed enum is allowed",
        },
    ]
    return cases
