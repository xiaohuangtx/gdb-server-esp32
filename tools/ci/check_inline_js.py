#!/usr/bin/env python3
"""Syntax-check the inline <script> blocks of the embedded web pages with `node --check`.

Each script is padded with blank lines so that the line numbers node reports
match the line numbers in the HTML file.

usage: check_inline_js.py page.html [page.html ...]
"""

import re
import subprocess
import sys
import tempfile
from pathlib import Path

SCRIPT_RE = re.compile(r"<script(?![^>]*\bsrc=)[^>]*>(.*?)</script>", re.S | re.I)


def check(page: Path, tmp: Path) -> bool:
    html = page.read_text(encoding="utf-8")
    ok = True
    for i, m in enumerate(SCRIPT_RE.finditer(html)):
        line_offset = html.count("\n", 0, m.start(1))
        js = tmp / f"{page.stem}-{i}.js"
        js.write_text("\n" * line_offset + m.group(1), encoding="utf-8")
        r = subprocess.run(["node", "--check", str(js)], capture_output=True, text=True)
        if r.returncode != 0:
            ok = False
            print(f"::error file={page}::inline <script> #{i} has a syntax error")
            print(r.stderr.replace(str(js), str(page)))
        else:
            print(f"{page}: <script> #{i} OK ({len(m.group(1))} bytes)")
    return ok


def main() -> int:
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    with tempfile.TemporaryDirectory() as d:
        results = [check(Path(p), Path(d)) for p in sys.argv[1:]]
    return 0 if all(results) else 1


if __name__ == "__main__":
    sys.exit(main())
