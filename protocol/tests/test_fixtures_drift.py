"""Fixtures on disk must be exactly what the case table generates (drift guard)."""

from __future__ import annotations

import helpers
import pytest

import cases
import gen_fixtures
import reference_codec as rc


def _expected_files() -> dict[str, bytes]:
    files, _ = gen_fixtures.build_manifest()
    return files


def test_every_generated_file_exists_and_matches():
    files = _expected_files()
    assert files, "case table produced no fixtures"
    missing = [rel for rel in files if not (helpers.FIXTURES_DIR / rel).exists()]
    assert missing == [], f"missing fixtures: {missing}"
    stale = [
        rel
        for rel, blob in files.items()
        if (helpers.FIXTURES_DIR / rel).read_bytes() != blob
    ]
    assert stale == [], f"fixtures out of date (run python protocol/tools/gen_fixtures.py): {stale}"


def test_no_orphan_fixtures_on_disk():
    files = _expected_files()
    on_disk = {
        path.relative_to(helpers.FIXTURES_DIR).as_posix()
        for path in helpers.FIXTURES_DIR.rglob("*")
        if path.is_file()
    }
    orphans = sorted(on_disk - set(files))
    assert orphans == [], f"fixtures not produced by the case table: {orphans}"


def test_manifest_wire_sizes_match_header_payload_len():
    manifest = helpers.load_manifest()
    for entry in manifest["wire"]:
        blob = helpers.read_fixture(entry["file"])
        if entry["expect"] == "OK":
            assert len(blob) == rc.HEADER_SIZE + entry["header"]["payload_len"], entry["id"]
        else:
            assert len(blob) <= rc.HEADER_SIZE + rc.MAX_PAYLOAD, entry["id"]


def test_generator_check_cli_agrees():
    files = _expected_files()
    assert gen_fixtures.FIXTURES_DIR == helpers.FIXTURES_DIR
    # --check must succeed against the real fixtures directory.
    assert gen_fixtures.main(["--check"]) == 0


@pytest.mark.parametrize(
    "y0,rows,payload_len",
    [(0, 20, 9600), (100, 20, 9600), (300, 20, 9600), (318, 2, 960)],
)
def test_band_cover_is_expressible_in_closed_form(y0, rows, payload_len):
    payload = cases.gradient_payload(rc.PANEL_W, rows)
    assert len(payload) == payload_len
    frame = rc.decode_frame(rc.encode_frame(payload, seq=1, ts_ms=1, y0=y0, rows=rows))
    assert (frame.values["y0"], frame.values["rows"]) == (y0, rows)
