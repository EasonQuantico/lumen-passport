"""Executable host tests for the LUT store's atomic rename operation."""

from __future__ import annotations

import subprocess
from pathlib import Path

import pytest
from hostkit import build

ROOT = Path(__file__).resolve().parents[2]
FIXTURE = ROOT / "tests" / "backscreen" / "host"
STUB = ROOT / "tests" / "backscreen" / "stub"


@pytest.fixture(scope="module")
def runner() -> Path:
    return build(
        "lut_store_runner",
        [ROOT / "main" / "app_lut_store.c", FIXTURE / "host_flash.c", FIXTURE / "lut_store_runner.c"],
        [STUB, ROOT / "main"],
    )


def run(runner: Path, *args: str) -> None:
    result = subprocess.run([str(runner), *args], capture_output=True, text=True)
    assert result.returncode == 0, result.stdout + result.stderr


@pytest.mark.parametrize("scenario", [
    "rename", "collision", "invalid", "legacy", "corrupt", "cleanup", "cleanup-partial",
])
def test_rename_data_crc_and_validation(runner: Path, scenario: str) -> None:
    run(runner, scenario)


# Exercise every underlying read, write, and erase in rename. The image never resets in-process:
# each injected interruption runs in a fresh process from an identical valid initial store.
@pytest.mark.parametrize(
    "kind",
    ["read", "write", "erase", "shortwrite", "shorterase"],
)
@pytest.mark.parametrize("which", list(range(96)))
def test_interrupted_rename_preserves_old_or_commits_new(runner: Path, kind: str, which: int) -> None:
    run(runner, "fault", kind, str(which))
