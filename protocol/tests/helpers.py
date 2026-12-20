"""Small helpers shared by the protocol tests (no pytest dependency)."""

from __future__ import annotations

import json
import pathlib

PROTOCOL_DIR = pathlib.Path(__file__).resolve().parents[1]
SCHEMA_DIR = PROTOCOL_DIR / "schema"
FIXTURES_DIR = PROTOCOL_DIR / "fixtures"


def load_schema(name: str) -> dict:
    return json.loads((SCHEMA_DIR / name).read_text(encoding="utf-8"))


def load_wire() -> dict:
    return load_schema("wire.json")


def load_manifest() -> dict:
    return json.loads((FIXTURES_DIR / "manifest.json").read_text(encoding="utf-8"))


def read_fixture(rel: str) -> bytes:
    return (FIXTURES_DIR / rel).read_bytes()


def load_fixture_json(rel: str) -> dict:
    return json.loads(read_fixture(rel).decode("utf-8"))
