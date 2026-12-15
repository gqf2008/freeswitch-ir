#!/usr/bin/env python3
"""Token n-gram duplicate-function ratchet for FreeSWITCH core sources.

Scope: src/*.c (core library).  Thresholds (documented per skill):
  NGRAM=10 tokens, MIN_BODY=200 tokens, JACCARD=0.90.
Rationale: core C functions shorter than 200 tokens are mostly small accessors;
0.90 on 10-token shingles catches copy-pasted blocks without flagging similar
but distinct protocol handlers.  Ledger: docs/contracts/duplicate-ledger.json.
Usage: check_duplicates.py [--check|--update-ledger|--selftest]
"""
import hashlib
import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
LEDGER = ROOT / "docs/contracts/duplicate-ledger.json"
NGRAM = 10
MIN_BODY = 200
JACCARD = 0.90
COMMON_SHINGLE_MAX = 12
COMMON_WORDS = {"if", "for", "while", "switch", "return", "sizeof", "else", "do"}
TOKEN_RE = re.compile(r"[A-Za-z_][A-Za-z0-9_]*|[0-9]+(?:\.[0-9]+)?|==|!=|<=|>=|&&|\|\||->|\+\+|--|[^\s]")

def strip_comments_strings(text):
    out = []
    i = 0
    n = len(text)
    while i < n:
        c = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        if c == "/" and nxt == "/":
            j = text.find("\n", i + 2)
            i = n if j < 0 else j
            out.append("\n")
        elif c == "/" and nxt == "*":
            j = text.find("*/", i + 2)
            seg = text[i:n if j < 0 else j + 2]
            out.append("\n" * seg.count("\n"))
            i = n if j < 0 else j + 2
        elif c in "\"'":
            q = c
            j = i + 1
            while j < n:
                if text[j] == "\\":
                    j += 2
                    continue
                if text[j] == q:
                    j += 1
                    break
                j += 1
            out.append(q + q)
            i = j
        else:
            out.append(c)
            i += 1
    return "".join(out)

def tokenize(text):
    clean = strip_comments_strings(text)
    toks = []
    lines = []
    line = 1
    pos = 0
    for m in TOKEN_RE.finditer(clean):
        tok = m.group(0)
        if tok.startswith("#"):
            # skip preprocessor directive line
            nl = clean.find("\n", m.end())
            continue
        line += clean.count("\n", pos, m.start())
        pos = m.start()
        if tok in ("#",):
            continue
        toks.append(tok)
        lines.append(line)
    return toks, lines

def extract_functions(path):
    text = path.read_text(errors="replace")
    toks, lines = tokenize(text)
    funcs = []
    depth = 0
    i = 0
    n = len(toks)
    while i < n:
        if toks[i] == "{" and depth == 0:
            # find previous ')' and matching '(' and identifier name
            j = i - 1
            if j >= 0 and toks[j] == ")":
                pd = 0
                k = j
                while k >= 0:
                    if toks[k] == ")":
                        pd += 1
                    elif toks[k] == "(":
                        pd -= 1
                        if pd == 0:
                            break
                    k -= 1
                if k > 0 and re.match(r"[A-Za-z_][A-Za-z0-9_]*$", toks[k - 1]) and toks[k - 1] not in COMMON_WORDS:
                    name = toks[k - 1]
                    start_line = lines[k - 1]
                    body = []
                    d = 1
                    m = i + 1
                    while m < n and d > 0:
                        if toks[m] == "{":
                            d += 1
                        elif toks[m] == "}":
                            d -= 1
                            if d == 0:
                                break
                        body.append(toks[m])
                        m += 1
                    if len(body) >= MIN_BODY:
                        funcs.append({
                            "file": str(path.relative_to(ROOT)),
                            "name": name,
                            "line": start_line,
                            "tokens": body,
                        })
                    i = m + 1
                    continue
        if toks[i] == "{":
            depth += 1
        elif toks[i] == "}":
            depth = max(0, depth - 1)
        i += 1
    return funcs

def shingles(tokens):
    return {
        hashlib.blake2b(" ".join(tokens[i:i + NGRAM]).encode(), digest_size=8).digest()
        for i in range(0, max(0, len(tokens) - NGRAM + 1))
    }

def find_clusters(funcs, threshold=JACCARD):
    sh = [shingles(f["tokens"]) for f in funcs]
    inv = {}
    for idx, s in enumerate(sh):
        for h in s:
            inv.setdefault(h, []).append(idx)
    common = {h for h, ids in inv.items() if len(ids) > COMMON_SHINGLE_MAX}
    inter = {}
    for h, ids in inv.items():
        if h in common or len(ids) < 2:
            continue
        for a in range(len(ids)):
            for b in range(a + 1, len(ids)):
                x, y = ids[a], ids[b]
                if x == y:
                    continue
                if x > y:
                    x, y = y, x
                inter[(x, y)] = inter.get((x, y), 0) + 1
    clusters = []
    seen = set()
    for (x, y), c in inter.items():
        if c < 8:
            continue
        union = len(sh[x]) + len(sh[y]) - c
        if union <= 0:
            continue
        jac = c / union
        if jac >= threshold:
            key = (x, y)
            if key not in seen:
                seen.add(key)
                clusters.append((x, y, round(jac, 4)))
    return clusters

def key_of(f):
    return f["file"] + "::" + f["name"]

def load_ledger():
    if not LEDGER.exists():
        return {"version": 1, "entries": []}
    return json.loads(LEDGER.read_text())

def check():
    funcs = []
    for p in sorted((ROOT / "src").glob("*.c")):
        funcs.extend(extract_functions(p))
    clusters = find_clusters(funcs)
    ledger = load_ledger()
    known = {}
    for e in ledger.get("entries", []):
        pair = tuple(sorted([e.get("a", ""), e.get("b", "")]))
        known[pair] = e
    failures = []
    active = set()
    for x, y, jac in clusters:
        a, b = key_of(funcs[x]), key_of(funcs[y])
        pair = tuple(sorted([a, b]))
        if pair in known:
            active.add(pair)
            e = known[pair]
            if not e.get("disposition") or not e.get("role_separation"):
                failures.append(f"ledger entry missing disposition/role_separation: {pair}")
        else:
            failures.append(f"unregistered duplicate cluster {jac}: {a} ({funcs[x]['line']}) ~ {b} ({funcs[y]['line']})")
    for pair, e in known.items():
        if pair not in active:
            failures.append(f"stale ledger entry (no longer reproduces at threshold): {pair}")
    if failures:
        print("duplicate ratchet FAILED:", file=sys.stderr)
        for f in failures:
            print("  " + f, file=sys.stderr)
        return 1
    print(f"duplicates OK (functions={len(funcs)}, clusters={len(clusters)}, ledger={len(known)})")
    return 0

def selftest():
    a = [f"tok{i}" for i in range(300)]
    b = list(a)
    c = [f"alt{i}" for i in range(300)]
    funcs = [
        {"file": "a.c", "name": "f", "line": 1, "tokens": a},
        {"file": "b.c", "name": "g", "line": 1, "tokens": b},
        {"file": "c.c", "name": "h", "line": 1, "tokens": c},
    ]
    cl = find_clusters(funcs)
    if not cl or cl[0][0] != 0 or cl[0][1] != 1:
        print("selftest failed: duplicate not detected", file=sys.stderr)
        return 1
    if any((x == 2 or y == 2) for x, y, _ in cl):
        print("selftest failed: false positive", file=sys.stderr)
        return 1
    print("selftest OK")
    return 0

def main(argv):
    mode = argv[1] if len(argv) > 1 else "--check"
    if mode == "--selftest":
        return selftest()
    if mode == "--check":
        return check()
    if mode == "--update-ledger":
        if not LEDGER.exists():
            LEDGER.parent.mkdir(parents=True, exist_ok=True)
            LEDGER.write_text(json.dumps({"version": 1, "entries": []}, indent=2) + "\n")
        print(f"ledger initialised at {LEDGER.relative_to(ROOT)}")
        return 0
    print("usage: check_duplicates.py [--check|--update-ledger|--selftest]", file=sys.stderr)
    return 2

if __name__ == "__main__":
    sys.exit(main(sys.argv))
