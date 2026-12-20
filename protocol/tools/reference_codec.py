"""Reference implementation of the AI Passport back-screen wire protocol, v1.

Design rules:

* ``protocol/schema/wire.json`` is the single source of truth: header layout,
  enums, error codes, sequence window size, heartbeat and backoff all come from
  that file. This module derives every constant from it at import time, so a
  layout change cannot silently desynchronise the reference codec.
* Standard library only. The module is importable from host tests, from the
  fixture generator, and (by design) mirrors what the C component in
  ``components/link`` and the Dart codec in ``app/lib/codec`` have to implement.
* Structural validation only. Sequence de-duplication lives in ``SeqWindow`` and
  runtime conditions (busy, no session, low battery) in the guard helpers, so
  each of the twelve error codes has exactly one place that produces it.
"""

from __future__ import annotations

import json
import pathlib
import struct
from dataclasses import dataclass
from typing import Any

SCHEMA_DIR = pathlib.Path(__file__).resolve().parents[1] / "schema"
WIRE: dict[str, Any] = json.loads((SCHEMA_DIR / "wire.json").read_text(encoding="utf-8"))

PROTO_NAME: str = WIRE["proto"]
HEADER_SIZE: int = WIRE["header_size"]
MAGIC: bytes = bytes(WIRE["magic"])
MAX_PAYLOAD: int = WIRE["max_payload"]
PANEL_W: int = WIRE["panel"]["w"]
PANEL_H: int = WIRE["panel"]["h"]
FIELDS: list[dict[str, Any]] = WIRE["fields"]
VALIDATION_ORDER: list[str] = WIRE["validation_order"]

ERRORS: dict[int, str] = {int(k): v for k, v in WIRE["errors"].items()}
CODES: dict[str, int] = {name: code for code, name in ERRORS.items()}

ENUMS: dict[str, dict[str, int]] = {
    field["name"]: dict(field["enum"]) for field in FIELDS if "enum" in field
}
ENUM_REV: dict[str, dict[int, str]] = {
    name: {value: label for label, value in table.items()} for name, table in ENUMS.items()
}

_STRUCT_CODE = {"u8": "<B", "u16": "<H", "u32": "<I"}

SEQ_WINDOW_SIZE: int = WIRE["seq_window"]["size"]
HEARTBEAT_INTERVAL_MS: int = WIRE["heartbeat"]["interval_ms"]
HEARTBEAT_MISS_LIMIT: int = WIRE["heartbeat"]["miss_limit"]
RECONNECT_BACKOFF_MS: list[int] = list(WIRE["reconnect_backoff_ms"])


class FrameError(Exception):
    """A protocol violation carrying only an error code, never a stack trace."""

    def __init__(self, code_name: str, detail: str = "") -> None:
        self.code_name = code_name
        self.code = CODES[code_name]
        self.detail = detail
        super().__init__(f"{code_name}({self.code}){': ' + detail if detail else ''}")


@dataclass(frozen=True)
class Frame:
    """Decoded logical frame; ``values`` holds every header field except magic."""

    values: dict[str, int]
    payload: bytes

    def __getattr__(self, item: str) -> Any:  # convenience: frame.seq, frame.rows, ...
        try:
            return self.values[item]
        except KeyError as exc:  # pragma: no cover - defensive
            raise AttributeError(item) from exc

    @property
    def fmt_name(self) -> str:
        return ENUM_REV["fmt"][self.values["fmt"]]

    @property
    def expected_raw_len(self) -> int:
        return self.values["w"] * self.values["rows"] * WIRE["panel"]["bpp"]


def _field(name: str) -> dict[str, Any]:
    for field in FIELDS:
        if field["name"] == name:
            return field
    raise KeyError(name)


def _pack(values: dict[str, Any]) -> bytearray:
    header = bytearray(HEADER_SIZE)
    for field in FIELDS:
        name = field["name"]
        value = values[name]
        if field["kind"] == "bytes":
            raw = bytes(value)
            if len(raw) != field["size"]:
                raise FrameError("ERR_MAGIC", f"{name} must be {field['size']} bytes")
            header[field["offset"] : field["offset"] + field["size"]] = raw
        else:
            struct.pack_into(_STRUCT_CODE[field["kind"]], header, field["offset"], int(value))
    return header


def _unpack(buf: bytes) -> dict[str, int]:
    values: dict[str, int] = {}
    for field in FIELDS:
        name = field["name"]
        offset, size = field["offset"], field["size"]
        chunk = buf[offset : offset + size]
        if field["kind"] == "bytes":
            values[name] = int.from_bytes(chunk, "big")
        else:
            (values[name],) = struct.unpack(_STRUCT_CODE[field["kind"]], chunk)
    return values


def encode_frame(
    payload: bytes = b"",
    *,
    seq: int,
    ts_ms: int,
    y0: int = 0,
    rows: int = 1,
    w: int = PANEL_W,
    h: int = PANEL_H,
    fmt: int | str = 1,
    flags: int | None = None,
    type: int | str = 1,
    ver: int = 1,
) -> bytes:
    """Encode one frame. Handy defaults produce a valid single-band frame."""
    if len(payload) > 0xFFFF:
        raise FrameError("ERR_OVERSIZE", f"payload {len(payload)} does not fit payload_len (u16)")
    if isinstance(fmt, str):
        fmt = ENUMS["fmt"][fmt]
    if isinstance(type, str):
        type = ENUMS["type"][type]
    if flags is None:
        flags = 1 if fmt == ENUMS["fmt"]["rle565"] else 0

    values: dict[str, Any] = {
        "magic": list(MAGIC),
        "ver": ver,
        "type": type,
        "flags": flags,
        "fmt": fmt,
        "w": w,
        "h": h,
        "y0": y0,
        "rows": rows,
        "payload_len": len(payload),
        "seq": seq,
        "ts_ms": ts_ms,
    }
    return bytes(_pack(values)) + payload


def decode_frame(buf: bytes) -> Frame:
    """Decode and structurally validate one frame; raise FrameError on violation."""
    if len(buf) < HEADER_SIZE:
        raise FrameError("ERR_LEN", f"short header: {len(buf)} < {HEADER_SIZE}")

    values = _unpack(buf)

    # 1) magic — compare byte-by-byte so a wire.json change is honoured.
    if buf[0:2] != MAGIC:
        raise FrameError("ERR_MAGIC", buf[0:2].hex())

    # 2) ver
    ver_field = _field("ver")
    if values["ver"] != ver_field["const"]:
        raise FrameError("ERR_VER", str(values["ver"]))

    # 3) type
    if values["type"] not in ENUMS["type"].values():
        raise FrameError("ERR_TYPE", str(values["type"]))

    # 4) payload_len — declared length must fit the buffer and the hard cap
    payload_len_field = _field("payload_len")
    if values["payload_len"] > payload_len_field["max"]:
        raise FrameError("ERR_LEN", f"payload_len {values['payload_len']} > {payload_len_field['max']}")
    if len(buf) - HEADER_SIZE != values["payload_len"]:
        raise FrameError(
            "ERR_LEN", f"declared {values['payload_len']} != actual {len(buf) - HEADER_SIZE}"
        )

    # 5) fmt
    if values["fmt"] not in ENUMS["fmt"].values():
        raise FrameError("ERR_FMT", str(values["fmt"]))

    # 6) bounds
    if not 1 <= values["w"] <= _field("w")["max"]:
        raise FrameError("ERR_BOUNDS", f"w={values['w']}")
    if not 1 <= values["h"] <= _field("h")["max"]:
        raise FrameError("ERR_BOUNDS", f"h={values['h']}")
    if not 1 <= values["rows"] <= _field("rows")["max"]:
        raise FrameError("ERR_BOUNDS", f"rows={values['rows']}")
    if not _field("y0")["min"] <= values["y0"] <= _field("y0")["max"]:
        raise FrameError("ERR_BOUNDS", f"y0={values['y0']}")
    if values["y0"] + values["rows"] > values["h"]:
        raise FrameError("ERR_BOUNDS", f"y0+rows={values['y0'] + values['rows']} > h={values['h']}")

    # 7) oversize / flag consistency — raw RGB565 bands must carry exactly w*rows*2 bytes
    if values["fmt"] == ENUMS["fmt"]["rgb565"]:
        if values["flags"] & 0x01:
            raise FrameError("ERR_FMT", f"flags bit0 set with fmt=rgb565 (flags={values['flags']})")
        expected = values["w"] * values["rows"] * WIRE["panel"]["bpp"]
        if values["payload_len"] != expected:
            raise FrameError(
                "ERR_OVERSIZE", f"rgb565 payload {values['payload_len']} != w*rows*2 {expected}"
            )

    payload = bytes(buf[HEADER_SIZE:])
    values.pop("magic", None)
    return Frame(values=values, payload=payload)


@dataclass
class SeqWindow:
    """Sliding-window de-duplication (ERR_SEQ) plus a dropped-frame counter."""

    size: int = SEQ_WINDOW_SIZE
    _highest: int | None = None
    _bits: int = 0
    dropped: int = 0
    accepted: int = 0

    def accept(self, seq: int) -> int:
        """Return 0 when the frame is new, ERR_SEQ when duplicate or too old."""
        if self._highest is None:
            self._highest = seq
            self._bits = 1
            self.accepted += 1
            return 0

        if seq > self._highest:
            shift = seq - self._highest
            self._bits = self._bits << shift if shift < self.size else 0
            self._bits = (self._bits | 1) & ((1 << self.size) - 1)
            self._highest = seq
            self.accepted += 1
            return 0

        age = self._highest - seq
        if age >= self.size:
            self.dropped += 1
            return CODES["ERR_SEQ"]
        mask = 1 << age
        if self._bits & mask:
            self.dropped += 1
            return CODES["ERR_SEQ"]
        self._bits |= mask
        self.accepted += 1
        return 0


def check_session(opened: bool) -> int:
    """ERR_NO_SESSION until a successful hello; frames are refused before that."""
    return 0 if opened else CODES["ERR_NO_SESSION"]


def check_ready(busy: bool) -> int:
    """ERR_BUSY while the previous band is still being flushed."""
    return CODES["ERR_BUSY"] if busy else 0


def check_rate(fps: float, battery_pct: int, fps_max: int = 10) -> int:
    """ERR_LOW_BATTERY below 20%; the cap drops to 5 fps (M0 §3.2)."""
    cap = 5 if battery_pct < 20 else fps_max
    return CODES["ERR_LOW_BATTERY"] if fps > cap else 0


def internal_error() -> int:
    """Last-resort mapping so ERR_INTERNAL is never an ad-hoc literal."""
    return CODES["ERR_INTERNAL"]


def backoff_ms(attempt: int) -> int:
    """Exponential backoff capped at 5 s, index saturating at the last step."""
    return RECONNECT_BACKOFF_MS[min(attempt, len(RECONNECT_BACKOFF_MS) - 1)]
