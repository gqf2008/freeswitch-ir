#!/usr/bin/env python3
"""Check public API contract snapshot against src/include/switch*.h headers.

Usage:
  python3 tools/contracts/check_contracts.py --update
  python3 tools/contracts/check_contracts.py --check
"""
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SKIP_HEADERS = {"switch_platform.h", "switch_am_config.h", "switch_private.h"}
HEADERS = [h for h in sorted((ROOT / "src/include").glob("switch*.h")) if h.name not in SKIP_HEADERS]
SNAPSHOT = ROOT / "docs/contracts/public-api.txt"
DECL_RE = re.compile(r"SWITCH_DECLARE\s*\([^)]*\)\s*([A-Za-z_][A-Za-z0-9_]*)\s*\(")

def scan():
    rows = []
    for h in HEADERS:
        if not h.is_file():
            continue
        text = h.read_text(errors="replace")
        for m in DECL_RE.finditer(text):
            name = m.group(1)
            if name.startswith("__"):
                continue
            rows.append(f"{name}\t{h.relative_to(ROOT)}")
    # unique symbols; keep first header path lexicographically
    best = {}
    for row in rows:
        sym, path = row.split("\t", 1)
        if sym not in best or path < best[sym]:
            best[sym] = path
    return "".join(f"{sym}\t{best[sym]}\n" for sym in sorted(best))

def main(argv):
    mode = argv[1] if len(argv) > 1 else "--check"
    current = scan()
    if mode == "--update":
        SNAPSHOT.parent.mkdir(parents=True, exist_ok=True)
        SNAPSHOT.write_text(current)
        print(f"updated {SNAPSHOT.relative_to(ROOT)} ({len(current.splitlines())} symbols)")
        return 0
    if mode == "--check":
        if not SNAPSHOT.exists():
            print("missing snapshot; run --update", file=sys.stderr)
            return 2
        old = SNAPSHOT.read_text()
        if old == current:
            print(f"contracts OK ({len(current.splitlines())} public symbols)")
            return 0
        old_lines = set(old.splitlines())
        new_lines = set(current.splitlines())
        print("public API contract drift detected:", file=sys.stderr)
        for line in sorted(old_lines - new_lines):
            print("  removed/changed:", line, file=sys.stderr)
        for line in sorted(new_lines - old_lines):
            print("  added/changed:", line, file=sys.stderr)
        return 1
    print("usage: check_contracts.py [--update|--check]", file=sys.stderr)
    return 2

if __name__ == "__main__":
    sys.exit(main(sys.argv))
