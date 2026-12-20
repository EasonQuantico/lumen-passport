"""Generated C/Dart constants must match ``wire.json`` and never go stale.

This is the "three-way consistency" gate from M0 §8: the schema, the C header that
``components/link`` includes, and (when an ``app/lib/codec`` consumer exists) the Dart class
are all checked against the same numbers.
"""

from __future__ import annotations

import pathlib
import re
import shutil
import subprocess
import tempfile

import helpers
import pytest

import gen_code
import reference_codec as rc

ROOT = helpers.PROTOCOL_DIR.parent
# This repository checks the generated C header in next to the firmware component that
# includes it, so the tracked artefact is the one consumers compile against. The Dart
# artefact only exists when an ``app/lib/codec`` consumer is present; gen_code.py still
# writes both files to ``protocol/generated/`` for the standalone codec workflow.
C_HEADER = ROOT / "components" / "link" / "include" / "passport_protocol.h"
DART_FILE = gen_code.GENERATED_DIR / "passport_protocol.dart"


def _normalized(path: pathlib.Path) -> str:
    """Text with line endings folded, so a Windows checkout does not look stale."""
    return path.read_text(encoding="utf-8").replace("\r\n", "\n")


def test_generated_files_exist():
    assert C_HEADER.exists(), f"missing checked-in header: {C_HEADER}"
    if (ROOT / "app" / "lib" / "codec").is_dir():
        assert DART_FILE.exists(), "run python protocol/tools/gen_code.py"


def test_generated_files_are_current():
    assert _normalized(C_HEADER) == gen_code.render_c_header().replace("\r\n", "\n"), (
        f"{C_HEADER} is out of date (run python protocol/tools/gen_code.py)"
    )


def test_generator_check_cli_agrees():
    if not gen_code.GENERATED_DIR.is_dir():
        pytest.skip(
            "protocol/generated/ is unused here; the C header is checked in at "
            "components/link/include/passport_protocol.h"
        )
    assert gen_code.main(["--check"]) == 0


@pytest.mark.parametrize(
    "macro,expected",
    [
        ("PASSPORT_PROTO_HEADER_SIZE", rc.HEADER_SIZE),
        ("PASSPORT_PROTO_MAX_PAYLOAD", rc.MAX_PAYLOAD),
        ("PASSPORT_PROTO_PANEL_W", rc.PANEL_W),
        ("PASSPORT_PROTO_PANEL_H", rc.PANEL_H),
        ("PASSPORT_PROTO_VERSION", rc.WIRE["version"]),
        ("PASSPORT_PROTO_SEQ_WINDOW", rc.SEQ_WINDOW_SIZE),
        ("PASSPORT_PROTO_HEARTBEAT_INTERVAL_MS", rc.HEARTBEAT_INTERVAL_MS),
        ("PASSPORT_PROTO_HEARTBEAT_MISS_LIMIT", rc.HEARTBEAT_MISS_LIMIT),
        ("PASSPORT_PROTO_MAGIC0", rc.MAGIC[0]),
        ("PASSPORT_PROTO_MAGIC1", rc.MAGIC[1]),
        ("PASSPORT_PROTO_BAND_ROWS_DEFAULT", rc.WIRE["band_rows_default"]),
        ("PASSPORT_PROTO_BPP", rc.WIRE["panel"]["bpp"]),
        ("PASSPORT_PROTO_RECONNECT_BACKOFF_STEPS", len(rc.RECONNECT_BACKOFF_MS)),
    ],
)
def test_c_macros_match_wire_json(macro, expected):
    text = C_HEADER.read_text(encoding="utf-8")
    match = re.search(rf"#define {macro} (\d+)u", text)
    assert match, f"{macro} missing from the generated C header"
    assert int(match.group(1)) == expected


def test_c_field_table_matches_wire_json():
    text = C_HEADER.read_text(encoding="utf-8")
    offsets = [
        int(value)
        for value in re.search(r"passport_proto_field_offset\[\] = \{\s*([0-9,\s]+)\}", text).group(1).replace("\n", " ").split(",")
        if value.strip()
    ]
    sizes = [
        int(value)
        for value in re.search(r"passport_proto_field_size\[\] = \{\s*([0-9,\s]+)\}", text).group(1).replace("\n", " ").split(",")
        if value.strip()
    ]
    assert offsets == [field["offset"] for field in rc.FIELDS]
    assert sizes == [field["size"] for field in rc.FIELDS]

    for field in rc.FIELDS:
        ident = f"PASSPORT_PROTO_{field['name'].upper()}"
        assert f"#define {ident}_OFFSET {field['offset']}u" in text, field["name"]
        assert f"#define {ident}_SIZE {field['size']}u" in text, field["name"]


def test_c_error_enum_matches_wire_json():
    text = C_HEADER.read_text(encoding="utf-8")
    for code, name in rc.ERRORS.items():
        assert re.search(rf"^\s*{name} = {code},$", text, re.MULTILINE), f"{name}={code} missing"
    assert "typedef enum {" in text and "} passport_err_t;" in text


def test_c_enum_tables_match_wire_json():
    text = C_HEADER.read_text(encoding="utf-8")
    for table_name, values in rc.ENUMS.items():
        for label, value in values.items():
            ident = f"PASSPORT_{table_name.upper()}_{label.upper()} = {value},"
            assert ident in text, ident


def _dart_file() -> pathlib.Path:
    if not DART_FILE.is_file():
        pytest.skip("no Dart consumer in this repository (app/lib/codec absent)")
    return DART_FILE


def test_dart_constants_match_wire_json():
    text = _dart_file().read_text(encoding="utf-8")
    expectations = {
        "version": rc.WIRE["version"],
        "headerSize": rc.HEADER_SIZE,
        "maxPayload": rc.MAX_PAYLOAD,
        "panelWidth": rc.PANEL_W,
        "panelHeight": rc.PANEL_H,
        "bytesPerPixel": rc.WIRE["panel"]["bpp"],
        "bandRowsDefault": rc.WIRE["band_rows_default"],
        "magic0": rc.MAGIC[0],
        "magic1": rc.MAGIC[1],
        "seqWindow": rc.SEQ_WINDOW_SIZE,
        "heartbeatIntervalMs": rc.HEARTBEAT_INTERVAL_MS,
        "heartbeatMissLimit": rc.HEARTBEAT_MISS_LIMIT,
    }
    for name, value in expectations.items():
        assert re.search(rf"static const int {name} = {value};", text), name
    assert f"static const String protoName = '{rc.PROTO_NAME}';" in text


def test_dart_maps_match_wire_json():
    text = _dart_file().read_text(encoding="utf-8")
    for code, name in rc.ERRORS.items():
        assert f"'{name}': {code}," in text, name
    for field in rc.FIELDS:
        assert f"'{field['name']}': {field['offset']}," in text, field["name"]
        assert f"'{field['name']}': {field['size']}," in text, field["name"]
    backoff = ", ".join(str(value) for value in rc.RECONNECT_BACKOFF_MS) + ","
    assert backoff in text


def test_generated_c_header_compiles_if_a_compiler_exists():
    compiler = shutil.which("gcc") or shutil.which("cc") or shutil.which("clang")
    if compiler is None:
        pytest.skip("no C compiler on PATH")

    source = f'#include "{C_HEADER.as_posix()}"\nint main(void) {{ return (int)PASSPORT_PROTO_HEADER_SIZE - 24; }}\n'
    workdir = tempfile.mkdtemp(prefix="passport-proto-")
    try:
        source_path = pathlib.Path(workdir) / "compile_check_tmp.c"
        source_path.write_text(source, encoding="utf-8")
        try:
            result = subprocess.run(
                [compiler, "-std=c11", "-Wall", "-Wextra", "-Werror", "-fsyntax-only", str(source_path)],
                capture_output=True,
                text=True,
                timeout=60,
            )
        finally:
            source_path.unlink(missing_ok=True)
        assert result.returncode == 0, result.stderr
    finally:
        shutil.rmtree(workdir, ignore_errors=True)
