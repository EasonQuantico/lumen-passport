"""Documentation hygiene: every doc in this package ships as an English/Chinese pair.

The AI Passport repo requires bilingual docs (English ``.md`` plus ``.zh_CN.md``, each linking
to the other). This package copies that rule so the spec cannot drift into one language.
"""

from __future__ import annotations

import pathlib

import pytest

import helpers

PACKAGE = helpers.PROTOCOL_DIR
DOCS = sorted(
    path
    for path in PACKAGE.rglob("*.md")
    if "__pycache__" not in path.parts
)


def _pair_of(path: pathlib.Path) -> pathlib.Path:
    if path.name.endswith(".zh_CN.md"):
        return path.with_name(path.name[: -len(".zh_CN.md")] + ".md")
    return path.with_name(path.name[: -len(".md")] + ".zh_CN.md")


@pytest.mark.parametrize("path", DOCS, ids=[p.relative_to(PACKAGE).as_posix() for p in DOCS])
def test_doc_has_a_counterpart_language(path):
    counterpart = _pair_of(path)
    assert counterpart.exists(), f"{path.name} has no counterpart {counterpart.name}"


@pytest.mark.parametrize("path", DOCS, ids=[p.relative_to(PACKAGE).as_posix() for p in DOCS])
def test_doc_links_to_its_counterpart(path):
    text = path.read_text(encoding="utf-8")
    counterpart = _pair_of(path)
    assert counterpart.name in text, f"{path.name} does not link to {counterpart.name}"


def test_docs_cover_the_expected_set():
    relatives = {path.relative_to(PACKAGE).as_posix() for path in DOCS}
    assert "README.md" in relatives
    assert "docs/protocol-v1.md" in relatives
