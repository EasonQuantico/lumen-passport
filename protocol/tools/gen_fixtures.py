"""Regenerate every golden fixture under ``protocol/fixtures``.

Usage (from the workspace root):

    python protocol/tools/gen_fixtures.py            # write / refresh fixtures
    python protocol/tools/gen_fixtures.py --check    # fail if disk differs

``--check`` is what keeps fixtures honest in CI: any hand edit to a fixture, or
any layout change in ``wire.json`` that invalidates the recorded expectations,
shows up as a byte diff instead of a silently stale fixture.
"""

from __future__ import annotations

import argparse
import json
import pathlib
import sys

import cases
import reference_codec as rc

PROTOCOL_DIR = pathlib.Path(__file__).resolve().parents[1]
FIXTURES_DIR = PROTOCOL_DIR / "fixtures"


def build_manifest() -> tuple[dict[str, bytes], dict]:
    """Return ({relative path: bytes}, manifest dict)."""
    files: dict[str, bytes] = {}
    manifest: dict = {
        "version": 1,
        "protocol": rc.WIRE["name"],
        "generated_by": "protocol/tools/gen_fixtures.py",
        "wire": [],
        "ctrl": [],
        "scenarios": [],
    }

    for case in cases.build_wire_cases():
        files[case["file"]] = case["bytes"]
        entry = {"id": case["id"], "file": case["file"], "expect": case["expect"]}
        if case["expect"] == "OK":
            entry["header"] = case["header"]
        manifest["wire"].append(entry)

    seq = cases.build_seq_cases()
    for path, blob in seq["files"].items():
        files[path] = blob
    manifest["scenarios"].append(seq["scenario"])

    for case in cases.build_ctrl_cases():
        files[case["file"]] = (json.dumps(case["doc"], indent=2, ensure_ascii=False) + "\n").encode("utf-8")
        manifest["ctrl"].append(
            {
                "id": case["id"],
                "file": case["file"],
                "valid": case["valid"],
                "note": case.get("note", ""),
            }
        )

    files["manifest.json"] = (json.dumps(manifest, indent=2, ensure_ascii=False) + "\n").encode("utf-8")
    return files, manifest


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--check", action="store_true", help="verify fixtures match the case table")
    args = parser.parse_args(argv)

    files, _ = build_manifest()
    mismatches: list[str] = []

    for rel, blob in sorted(files.items()):
        target = FIXTURES_DIR / rel
        if args.check:
            current = target.read_bytes() if target.exists() else None
            if current != blob:
                mismatches.append(rel)
            continue
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(blob)

    if args.check:
        if mismatches:
            print("fixtures out of date (run gen_fixtures.py):", file=sys.stderr)
            for rel in mismatches:
                print(f"  - {rel}", file=sys.stderr)
            return 1
        print(f"fixtures up to date ({len(files)} files)")
        return 0

    print(f"wrote {len(files)} files under {FIXTURES_DIR}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
