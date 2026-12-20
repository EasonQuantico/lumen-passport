"""Extract the ``<script>`` blocks of the backscreen web console for ``node --check``.

Only extracts, never rewrites the HTML. The extracted JS is a temporary artefact; the
pytest suite writes it under ``tests/backscreen/.build/`` so the repo stays clean, while a
manual run defaults to ``.console-check.js`` next to this script.
"""

from __future__ import annotations

import argparse
import pathlib
import re

ROOT = pathlib.Path(__file__).resolve().parents[2]
DEFAULT_HTML = ROOT / "components" / "link" / "www" / "index.html"
DEFAULT_OUT = pathlib.Path(__file__).resolve().parent / ".console-check.js"


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--html", default=str(DEFAULT_HTML), help="web console HTML to read")
    parser.add_argument("--out", default=str(DEFAULT_OUT), help="file to write the extracted JS to")
    args = parser.parse_args(argv)

    html = pathlib.Path(args.html).read_text(encoding="utf-8")
    blocks = re.findall(r"<script[^>]*>(.*?)</script>", html, re.S)
    if not blocks:
        print(f"no <script> block found in {args.html}")
        return 1
    out = pathlib.Path(args.out)
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text("\n;\n".join(blocks), encoding="utf-8")
    print(f"script blocks: {len(blocks)} sizes: {[len(b) for b in blocks]}")
    print(f"wrote {out} ({out.stat().st_size} bytes)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
