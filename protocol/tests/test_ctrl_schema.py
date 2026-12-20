"""Control-plane JSON schema: the fixtures and the schema must agree exactly."""

from __future__ import annotations

import json

import helpers
import pytest

import reference_codec as rc

jsonschema = pytest.importorskip("jsonschema", reason="jsonschema is required for control-plane tests")

CTRL_SCHEMA = helpers.load_schema("ctrl.schema.json")
MANIFEST = helpers.load_manifest()
VALIDATOR = jsonschema.Draft202012Validator(CTRL_SCHEMA)


def _ctrl_entries():
    return [(entry["id"], entry["file"], entry["valid"]) for entry in MANIFEST["ctrl"]]


def _errors(doc: dict) -> list[str]:
    return [f"{'/'.join(str(p) for p in err.absolute_path) or '<root>'}: {err.message}" for err in VALIDATOR.iter_errors(doc)]


@pytest.mark.parametrize("case_id,rel,valid", _ctrl_entries(), ids=[e[0] for e in _ctrl_entries()])
def test_ctrl_fixture_matches_manifest_validity(case_id, rel, valid):
    doc = helpers.load_fixture_json(rel)
    errors = _errors(doc)
    if valid:
        assert errors == [], f"{case_id} should be valid but got {errors}"
    else:
        assert errors, f"{case_id} should be rejected but validated cleanly"


def test_manifest_covers_all_four_message_types():
    docs = [helpers.load_fixture_json(entry["file"]) for entry in MANIFEST["ctrl"]]
    kinds = {doc["t"] for doc in docs}
    assert kinds == {"hello", "state", "ack", "bye"}


def test_unknown_top_level_fields_are_tolerated():
    base = helpers.load_fixture_json("ctrl/hello_ok.json")
    extended = {**base, "x_experimental": {"any": [1, 2, 3]}, "note": "future"}
    assert _errors(extended) == []


def test_free_text_is_rejected_in_bye_reason():
    doc = helpers.load_fixture_json("ctrl/bye_ok.json")
    bad = {**doc, "reason": "panic at frame.c:88"}
    assert _errors(bad), "free text must not be accepted in a fixed enum field"


def test_error_codes_are_bounded_by_the_wire_table():
    ack = helpers.load_fixture_json("ctrl/ack_ok.json")
    error_def = CTRL_SCHEMA["$defs"]["errorCode"]
    assert error_def["maximum"] == max(rc.ERRORS) == 12
    assert error_def["minimum"] == min(rc.ERRORS) == 0
    assert _errors({**ack, "code": 12}) == []
    assert _errors({**ack, "code": 13})
    assert _errors({**ack, "code": -1})


def test_state_requires_every_documented_field():
    state = helpers.load_fixture_json("ctrl/state_ok.json")
    for field in CTRL_SCHEMA["$defs"]["state"]["required"]:
        assert field in state, field
        assert _errors({k: v for k, v in state.items() if k != field}), field


def test_caps_pin_the_panel_geometry_and_payload_cap():
    hello = helpers.load_fixture_json("ctrl/hello_ok.json")
    caps = hello["caps"]
    assert caps["w"] == rc.PANEL_W and caps["h"] == rc.PANEL_H
    assert caps["max_payload"] == rc.MAX_PAYLOAD
    assert _errors({**hello, "caps": {**caps, "w": 320}})
    assert _errors({**hello, "caps": {**caps, "formats": []}})
    assert _errors({**hello, "caps": {**caps, "formats": ["rgb565", "rgb565"]}})


def test_token_and_device_id_patterns_match_documented_rules():
    hello = helpers.load_fixture_json("ctrl/hello_ok.json")
    assert len(hello["token"]) >= 16
    assert _errors({**hello, "token": "too-short"})
    assert _errors({**hello, "device_id": "bad id!"})


def test_manifest_entries_all_exist_on_disk():
    for entry in MANIFEST["ctrl"]:
        raw = helpers.read_fixture(entry["file"])
        assert raw.endswith(b"\n")
        json.loads(raw.decode("utf-8"))
