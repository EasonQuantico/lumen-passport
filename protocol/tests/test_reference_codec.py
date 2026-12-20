"""Reference codec behaviour: round-trips, boundary rules, and all twelve error codes."""

from __future__ import annotations

import helpers
import pytest

import cases
import reference_codec as rc

MANIFEST = helpers.load_manifest()


# --------------------------------------------------------------------------- #
# Encoding / decoding round-trips
# --------------------------------------------------------------------------- #


@pytest.mark.parametrize(
    "fmt,rows,payload",
    [
        ("rgb565", 1, cases.gradient_payload(rc.PANEL_W, 1)),
        ("rgb565", 20, cases.gradient_payload(rc.PANEL_W, 20)),
        ("rle565", 20, cases.rle_like_payload(2400)),
    ],
)
def test_round_trip_preserves_header_and_payload(fmt, rows, payload):
    raw = rc.encode_frame(payload, seq=77, ts_ms=5000, y0=100, rows=rows, fmt=fmt)
    frame = rc.decode_frame(raw)

    assert len(raw) == rc.HEADER_SIZE + len(payload)
    assert frame.payload == payload
    assert frame.values["seq"] == 77
    assert frame.values["ts_ms"] == 5000
    assert frame.values["y0"] == 100
    assert frame.values["rows"] == rows
    assert frame.values["w"] == rc.PANEL_W
    assert frame.values["h"] == rc.PANEL_H
    assert frame.fmt_name == fmt


def test_payload_limits_are_enforced_at_encode_time_only_by_packer():
    payload = cases.noise_payload(rc.MAX_PAYLOAD, seed=1)
    raw = rc.encode_frame(payload, seq=1, ts_ms=1, rows=rc.PANEL_H, w=rc.PANEL_W, fmt="rle565")
    frame = rc.decode_frame(raw)
    assert frame.values["payload_len"] == rc.MAX_PAYLOAD


# --------------------------------------------------------------------------- #
# Boundary rules (M0 §6.2)
# --------------------------------------------------------------------------- #


@pytest.mark.parametrize(
    "y0,rows,ok",
    [
        (0, 20, True),       # first band
        (300, 20, True),     # last full band, y0 + rows == h exactly
        (319, 1, True),      # very last row
        (301, 20, False),    # y0 + rows > h
        (0, 0, False),       # rows must be >= 1
    ],
)
def test_band_bounds(y0, rows, ok):
    payload = cases.gradient_payload(rc.PANEL_W, rows) if rows else b""
    raw = rc.encode_frame(payload, seq=1, ts_ms=1, y0=y0, rows=rows)
    if ok:
        assert rc.decode_frame(raw).values["y0"] == y0
    else:
        with pytest.raises(rc.FrameError) as exc:
            rc.decode_frame(raw)
        assert exc.value.code in (rc.CODES["ERR_BOUNDS"], rc.CODES["ERR_OVERSIZE"])


def test_band_larger_than_the_payload_cap_is_refused():
    # 35 rows of raw RGB565 is 16,800 B: encodable as u16 but above max_payload.
    payload = cases.gradient_payload(rc.PANEL_W, 35)
    raw = rc.encode_frame(payload, seq=1, ts_ms=1, rows=35)
    with pytest.raises(rc.FrameError) as exc:
        rc.decode_frame(raw)
    assert exc.value.code_name == "ERR_LEN"


def test_encoder_refuses_a_payload_that_cannot_fit_payload_len():
    with pytest.raises(rc.FrameError) as exc:
        rc.encode_frame(b"\x00" * 0x10000, seq=1, ts_ms=1)
    assert exc.value.code_name == "ERR_OVERSIZE"


def test_rgb565_requires_exact_raw_size():
    short = cases.gradient_payload(rc.PANEL_W, 20)[:-2]
    raw = rc.encode_frame(short, seq=1, ts_ms=1, rows=20, fmt="rgb565")
    with pytest.raises(rc.FrameError) as exc:
        rc.decode_frame(raw)
    assert exc.value.code_name == "ERR_OVERSIZE"


def test_rle565_size_is_not_constrained_to_w_rows_2():
    payload = cases.rle_like_payload(123)
    frame = rc.decode_frame(rc.encode_frame(payload, seq=1, ts_ms=1, rows=20, fmt="rle565"))
    assert frame.values["payload_len"] == 123


def test_flags_bit0_must_be_clear_for_raw_rgb565():
    payload = cases.gradient_payload(rc.PANEL_W, 2)
    raw = rc.encode_frame(payload, seq=1, ts_ms=1, rows=2, fmt="rgb565", flags=1)
    with pytest.raises(rc.FrameError) as exc:
        rc.decode_frame(raw)
    assert exc.value.code_name == "ERR_FMT"

    # fmt=rle565 keeps bit0 set, which is legal.
    rle = rc.encode_frame(cases.rle_like_payload(64), seq=1, ts_ms=1, rows=2, fmt="rle565")
    assert (rc.decode_frame(rle).values["flags"] & 0x01) == 1


# --------------------------------------------------------------------------- #
# Every structural error code, straight from the fixture manifest
# --------------------------------------------------------------------------- #


def _wire_entries():
    return [(entry["id"], entry["file"], entry["expect"]) for entry in MANIFEST["wire"]]


@pytest.mark.parametrize("case_id,rel,expect", _wire_entries(), ids=[e[0] for e in _wire_entries()])
def test_fixture_decode_matches_expectation(case_id, rel, expect):
    blob = helpers.read_fixture(rel)
    if expect == "OK":
        frame = rc.decode_frame(blob)
        assert frame.values["payload_len"] == len(blob) - rc.HEADER_SIZE
    else:
        with pytest.raises(rc.FrameError) as exc:
            rc.decode_frame(blob)
        assert exc.value.code_name == expect, f"{case_id}: {exc.value}"


def test_ok_fixtures_carry_the_declared_payload():
    for entry in MANIFEST["wire"]:
        if entry["expect"] != "OK":
            continue
        blob = helpers.read_fixture(entry["file"])
        frame = rc.decode_frame(blob)
        header = entry["header"]
        assert frame.values["payload_len"] == len(blob) - rc.HEADER_SIZE
        assert frame.values["payload_len"] == header["payload_len"]
        assert frame.values["rows"] == header["rows"]
        assert frame.values["y0"] == header["y0"]


def test_seq_scenario_produces_err_seq():
    scenario = MANIFEST["scenarios"][0]
    window = rc.SeqWindow()
    for step in scenario["steps"]:
        frame = rc.decode_frame(helpers.read_fixture(step["file"]))
        code = window.accept(frame.values["seq"])
        assert rc.ERRORS[code] == step["expect"], step["file"]


# --------------------------------------------------------------------------- #
# Runtime codes 8, 9, 10, 12 + completeness of the 12-code table
# --------------------------------------------------------------------------- #


def test_runtime_guards_produce_their_codes():
    assert rc.check_session(False) == rc.CODES["ERR_NO_SESSION"]
    assert rc.check_session(True) == 0
    assert rc.check_ready(True) == rc.CODES["ERR_BUSY"]
    assert rc.check_ready(False) == 0
    assert rc.check_rate(10, battery_pct=87) == 0
    assert rc.check_rate(8, battery_pct=19) == rc.CODES["ERR_LOW_BATTERY"]
    assert rc.check_rate(5, battery_pct=19) == 0
    assert rc.internal_error() == rc.CODES["ERR_INTERNAL"]


def test_all_twelve_error_codes_are_reachable():
    structural = {entry["expect"] for entry in MANIFEST["wire"] if entry["expect"] != "OK"}
    structural |= {step["expect"] for step in MANIFEST["scenarios"][0]["steps"] if step["expect"] != "OK"}
    runtime = {"ERR_NO_SESSION", "ERR_BUSY", "ERR_LOW_BATTERY", "ERR_INTERNAL"}
    covered = structural | runtime
    assert covered == set(rc.CODES) - {"OK"}, sorted(set(rc.CODES) - covered)
    assert len(covered) == 12


def test_error_carries_code_but_never_a_traceback():
    error = rc.FrameError("ERR_FMT", "9")
    assert error.code == rc.CODES["ERR_FMT"]
    assert "ERR_FMT" in str(error)
    assert "Traceback" not in str(error)


# --------------------------------------------------------------------------- #
# Sequence window
# --------------------------------------------------------------------------- #


def test_seq_window_accepts_in_window_reordering_and_rejects_replays():
    window = rc.SeqWindow()
    assert window.accept(100) == 0            # first frame
    assert window.accept(102) == 0            # gap tolerated
    assert window.accept(101) == 0            # in-window reorder accepted
    assert window.accept(101) == rc.CODES["ERR_SEQ"]   # replay rejected
    assert window.accept(100) == rc.CODES["ERR_SEQ"]   # duplicate rejected
    assert window.accept(102 - 32) == rc.CODES["ERR_SEQ"]   # age == size → out of window
    assert window.accept(102 - 31) == 0                      # age 31 → still in window
    assert window.dropped == 3
    assert window.accepted == 4


def test_seq_window_survives_large_jumps():
    window = rc.SeqWindow()
    assert window.accept(0) == 0
    assert window.accept(1_000_000) == 0
    assert window.accept(999_999) == 0                  # still inside the window after the jump
    assert window.accept(999_999) == rc.CODES["ERR_SEQ"]  # replay
    assert window.accept(1_000_001) == 0
    assert window.accept(1_000_001 - 40) == rc.CODES["ERR_SEQ"]
