"""Layout invariants: ``wire.json`` must be internally consistent and must agree
with the JSON Schemas that document the same limits."""

from __future__ import annotations

import struct

import helpers
import pytest

import reference_codec as rc

WIRE = helpers.load_wire()
FRAME_SCHEMA = helpers.load_schema("frame.schema.json")
CTRL_SCHEMA = helpers.load_schema("ctrl.schema.json")

_STRUCT_SIZE = {"u8": 1, "u16": 2, "u32": 4}


def test_header_size_matches_field_sum():
    assert WIRE["header_size"] == rc.HEADER_SIZE == 24
    total = sum(field["size"] for field in WIRE["fields"])
    assert total == WIRE["header_size"]


def test_fields_are_contiguous_from_zero():
    expected_offset = 0
    for field in WIRE["fields"]:
        assert field["offset"] == expected_offset, field["name"]
        expected_offset += field["size"]
    assert expected_offset == WIRE["header_size"]


def test_kind_sizes_are_consistent():
    for field in WIRE["fields"]:
        if field["kind"] == "bytes":
            continue
        assert field["size"] == _STRUCT_SIZE[field["kind"]], field["name"]


def test_endianness_and_magic():
    assert WIRE["endianness"] == "little"
    assert bytes(WIRE["magic"]) == b"FP"
    magic_field = next(f for f in WIRE["fields"] if f["name"] == "magic")
    assert magic_field["const"] == WIRE["magic"]


def test_validation_order_names_are_known():
    assert WIRE["validation_order"] == [
        "magic",
        "ver",
        "type",
        "payload_len",
        "fmt",
        "bounds",
        "oversize",
        "seq",
    ]
    field_names = {f["name"] for f in WIRE["fields"]}
    assert set(WIRE["validation_order"]) <= field_names | {"bounds", "oversize", "seq"}


def test_error_table_is_contiguous_and_unique():
    errors = WIRE["errors"]
    assert sorted(int(k) for k in errors) == list(range(13))
    assert len(set(errors.values())) == len(errors)
    assert errors["0"] == "OK"
    assert rc.CODES["ERR_SEQ"] == 7
    assert rc.CODES["ERR_INTERNAL"] == 12


def test_seq_heartbeat_and_backoff_values():
    assert WIRE["seq_window"]["size"] == 32 == rc.SEQ_WINDOW_SIZE
    assert WIRE["heartbeat"]["interval_ms"] == 1000 == rc.HEARTBEAT_INTERVAL_MS
    assert WIRE["heartbeat"]["miss_limit"] == 3 == rc.HEARTBEAT_MISS_LIMIT
    backoff = WIRE["reconnect_backoff_ms"]
    assert backoff == sorted(backoff) and backoff[-1] == 5000
    assert rc.backoff_ms(0) == 250 and rc.backoff_ms(99) == 5000


def test_frame_schema_limits_match_wire_json():
    props = FRAME_SCHEMA["properties"]
    assert props["ver"]["const"] == WIRE["version"]
    assert sorted(props["type"]["enum"]) == sorted(rc.ENUMS["type"].values())
    assert sorted(props["fmt"]["enum"]) == sorted(rc.ENUMS["fmt"].values())
    assert props["w"]["maximum"] == WIRE["panel"]["w"]
    assert props["h"]["maximum"] == WIRE["panel"]["h"]
    assert props["payload_len"]["maximum"] == WIRE["max_payload"]
    assert props["seq"]["minimum"] == 0
    assert props["seq"]["maximum"] == 2**32 - 1
    assert props["ts_ms"]["maximum"] == 2**32 - 1


def test_ctrl_schema_config_matches_wire_json():
    defs = CTRL_SCHEMA["$defs"]
    assert defs["bandFormat"]["enum"] == sorted(rc.ENUMS["fmt"].keys())
    error_code = defs["errorCode"]
    assert error_code["maximum"] == max(rc.ERRORS)
    assert error_code["minimum"] == min(rc.ERRORS)
    caps = defs["hello"]["properties"]["caps"]["properties"]
    assert caps["w"]["const"] == WIRE["panel"]["w"]
    assert caps["h"]["const"] == WIRE["panel"]["h"]
    assert caps["max_payload"]["const"] == WIRE["max_payload"]


@pytest.mark.parametrize("name", ["magic", "ver", "type", "flags", "fmt", "w", "h", "y0", "rows", "payload_len", "seq", "ts_ms"])
def test_every_header_field_is_documented_in_frame_schema(name):
    assert name in FRAME_SCHEMA["properties"] or name == "magic"


def test_packing_round_trip_is_byte_exact():
    header = rc._pack(
        {
            "magic": list(rc.MAGIC),
            "ver": 1,
            "type": 1,
            "flags": 0,
            "fmt": 1,
            "w": 240,
            "h": 320,
            "y0": 20,
            "rows": 20,
            "payload_len": 9600,
            "seq": 0x01020304,
            "ts_ms": 0x05060708,
        }
    )
    assert len(header) == 24
    assert header[16:20] == struct.pack("<I", 0x01020304), "seq must be little-endian"
    assert struct.unpack_from("<H", header, 14)[0] == 9600
