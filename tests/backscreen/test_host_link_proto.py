# tests/backscreen/test_host_link_proto.py
"""Parity between the C protocol implementation (``link_proto.c``) and the Python
reference implementation (``protocol/tools/reference_codec.py``).

The same golden fixtures are fed to both implementations, so any wrong validation order
or off-by-one boundary shows up immediately. This is the part of the phone-backscreen
firmware that can actually run on a plain host, without ESP-IDF or the board.
"""

import json
import sys
from pathlib import Path

import pytest

_HERE = Path(__file__).resolve().parent
if str(_HERE) not in sys.path:
    sys.path.insert(0, str(_HERE))

from hostkit import ROOT, needs_cc, run  # noqa: E402  (shared kit, see hostkit.py)

WIRE = ROOT / "protocol" / "fixtures" / "wire"
CTRL = ROOT / "protocol" / "fixtures" / "ctrl"
WIRE_FILES = sorted(WIRE.glob("*.bin"))

HELLO_OK_TOKEN = "0123456789abcdef0123456789abcdef"


def _c_decode(link_runner, path):
    """Return ("OK", fields dict) or ("ERR", code_name)."""
    out = run(link_runner, "decode", str(path))
    if out.startswith("ERR|"):
        return "ERR", out.split("|", 1)[1]
    assert out.startswith("OK|"), out
    fields = {}
    for part in out[3:].split():
        k, _, v = part.partition("=")
        fields[k] = int(v)
    return "OK", fields


def _py_decode(ref, path):
    try:
        frame = ref.decode_frame(path.read_bytes())
    except ref.FrameError as exc:
        return "ERR", exc.code_name
    return "OK", dict(frame.values)


@needs_cc
def test_fixture_set_is_not_empty():
    assert len(WIRE_FILES) >= 15, f"only {len(WIRE_FILES)} wire fixtures found"


@needs_cc
@pytest.mark.parametrize("path", WIRE_FILES, ids=[p.name for p in WIRE_FILES])
def test_decode_matches_python_reference(link_runner, ref, path):
    py_kind, py_val = _py_decode(ref, path)
    c_kind, c_val = _c_decode(link_runner, path)
    if py_kind == "OK":
        # The C side prints one extra field (total = whole-frame byte count); compare
        # against the Python field set.
        c_cmp = {k: c_val[k] for k in py_val}
        assert c_cmp == py_val, f"{path.name}: C={c_cmp} Python={py_val}"
        assert c_val["total"] == path.stat().st_size
    else:
        assert c_kind == "ERR", f"{path.name}: C={c_kind},{c_val} expected ERR {py_val}"
        assert c_val == py_val, f"{path.name}: C={c_val} Python={py_val}"


@needs_cc
@pytest.mark.parametrize(
    "y0,rows",
    [(0, 20), (20, 20), (280, 20), (300, 20), (319, 1)],
    ids=lambda v: str(v),
)
def test_roundtrip_fields(link_runner, y0, rows):
    out = run(link_runner, "roundtrip", str(y0), str(rows))
    assert out.startswith("ROUNDTRIP|SAME"), out
    assert f"y0={y0}" in out and f"rows={rows}" in out


@needs_cc
@pytest.mark.parametrize("y0,rows,fmt", [(20, 20, 1), (300, 20, 1), (20, 20, 2)])
def test_c_encoded_frame_is_accepted_by_python(link_runner, ref, scratch, y0, rows, fmt):
    out_file = scratch / "frame.bin"
    run(link_runner, "encode", str(y0), str(rows), str(fmt), str(out_file))
    data = out_file.read_bytes()
    frame = ref.decode_frame(data)
    assert frame.values["y0"] == y0
    assert frame.values["rows"] == rows
    assert frame.values["fmt"] == fmt
    assert frame.values["seq"] == 7
    assert frame.values["ts_ms"] == 1234
    assert len(frame.payload) == frame.values["payload_len"]


@needs_cc
def test_python_encoded_frame_is_accepted_by_c(link_runner, ref, scratch):
    """Reverse direction: a frame built by the reference implementation must decode to
    exactly the same fields in C."""
    payload = bytes((i * 13) & 0xFF for i in range(240 * 20 * 2))
    raw = ref.encode_frame(payload, seq=99, ts_ms=5555, y0=40, rows=20)
    path = scratch / "py.bin"
    path.write_bytes(raw)
    kind, fields = _c_decode(link_runner, path)
    assert kind == "OK", fields
    assert fields["y0"] == 40
    assert fields["rows"] == 20
    assert fields["seq"] == 99
    assert fields["ts_ms"] == 5555
    assert fields["payload_len"] == 9600
    assert fields["total"] == len(raw)


@needs_cc
@pytest.mark.parametrize(
    "seqs",
    [
        [1, 2, 3],
        [100, 100, 60],
        [5, 4, 3, 2, 1],
        [1, 32, 33],
        [50, 82, 81],
    ],
    ids=lambda s: "-".join(map(str, s)),
)
def test_seq_window_parity_with_reference(link_runner, ref, seqs):
    out = run(link_runner, "seq", *[str(s) for s in seqs])
    c_results = []
    for line in out.splitlines():
        c_results.append(("OK" if "-> OK" in line else "ERR_SEQ"))

    window = ref.SeqWindow()
    py_results = []
    for seq in seqs:
        code = window.accept(seq)
        py_results.append("OK" if code == 0 else "ERR_SEQ")

    assert c_results == py_results, f"C={c_results} Python={py_results}"


@needs_cc
def test_hello_ok_fixture_is_accepted(link_runner):
    assert run(link_runner, "hello", str(CTRL / "hello_ok.json"), HELLO_OK_TOKEN) == "OK"


@needs_cc
def test_hello_extra_field_is_tolerated(link_runner):
    assert run(link_runner, "hello", str(CTRL / "hello_extra_field.json"), HELLO_OK_TOKEN) == "OK"


@needs_cc
def test_hello_bad_ver_is_rejected(link_runner):
    token = json.loads((CTRL / "hello_bad_ver.json").read_text(encoding="utf-8"))["token"]
    assert run(link_runner, "hello", str(CTRL / "hello_bad_ver.json"), token) == "ERR_VER"


@needs_cc
def test_hello_bad_token_is_rejected(link_runner):
    assert (
        run(link_runner, "hello", str(CTRL / "hello_bad_token.json"), HELLO_OK_TOKEN)
        == "ERR_NO_SESSION"
    )


@needs_cc
def test_hello_bad_caps_is_documented_gap(link_runner):
    """Known gap: the device only validates proto/v/token and field presence; the content
    of ``caps`` is left to frame-level validation.

    This test pins the current behaviour so nobody assumes ``caps`` is validated; what
    actually stops a broken client is the w/h/bounds check inside frame decoding (see the
    err_bounds_w / err_bounds_rows fixtures).
    """
    assert run(link_runner, "hello", str(CTRL / "hello_bad_caps.json"), HELLO_OK_TOKEN) == "OK"


@needs_cc
def test_error_name_table_covers_all_codes(link_runner):
    out = run(link_runner, "errors")
    names = [line.split(" ", 1)[1] for line in out.splitlines()]
    expected = [
        "OK",
        "ERR_MAGIC",
        "ERR_VER",
        "ERR_TYPE",
        "ERR_FMT",
        "ERR_LEN",
        "ERR_BOUNDS",
        "ERR_SEQ",
        "ERR_BUSY",
        "ERR_NO_SESSION",
        "ERR_LOW_BATTERY",
        "ERR_OVERSIZE",
        "ERR_INTERNAL",
    ]
    assert names == expected
