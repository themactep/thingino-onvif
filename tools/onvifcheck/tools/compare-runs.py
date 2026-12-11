#!/usr/bin/env python3
"""compare-runs.py -- compare two onvifcheck runs test by test, for CI.

    compare-runs.py BASE/results.json HEAD/results.json [--md FILE] [--fail-on regression|none]

Prints each test that changed between BASE (say, the target branch) and HEAD (the
change): its status, ranked PASS > WARN > N/A > SKIP > FAIL > ERROR, or, at the same
status, its schema errors and zeep skips (a new one is worse, one gone is better,
so a regression inside a test that already warns is still seen), with the detail,
and a count line. With --md the same goes
to FILE as Markdown (a CI job summary). Exits 1 when a test got worse and
--fail-on is regression (the default), so a pull request can be held to "no
test worse than before" while the base itself still fails tests.
"""
import argparse
import json
import sys

RANK = {"PASS": 5, "WARN": 4, "N/A": 3, "SKIP": 2, "FAIL": 1, "ERROR": 0}


def load(path):
    with open(path) as f:
        data = json.load(f)
    out = {}
    for t in data["results"]:
        lines = [m for m in (t.get("details") or t.get("messages") or []) if isinstance(m, str)]
        issues = {f"schema: {e}" for e in t.get("schema_errors") or []}
        issues |= {f"zeep skips: {e}" for e in t.get("zeep_dropped") or []}
        out[t["id"]] = (t["status"], t.get("title", ""), lines[0] if lines else "", issues)
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("base")
    ap.add_argument("head")
    ap.add_argument("--md", help="also write the comparison as Markdown here")
    ap.add_argument("--fail-on", choices=("regression", "none"), default="regression")
    a = ap.parse_args()
    base, head = load(a.base), load(a.head)
    worse, better = [], []
    for tid in sorted(set(base) | set(head)):
        b = base.get(tid, ("(absent)", "", "", set()))
        h = head.get(tid, ("(absent)", "", "", set()))
        new, gone = sorted(h[3] - b[3]), sorted(b[3] - h[3])
        if b[0] == h[0] and not new and not gone:
            continue
        if b[0] != h[0]:
            down = RANK.get(h[0], -1) < RANK.get(b[0], -1)
        else:
            down = bool(new)
        why = [f"new {x}" for x in new] + [f"gone {x}" for x in gone]
        row = (tid, h[1] or b[1], b, h, why)
        (worse if down else better).append(row)
    counts = {}
    for s, *_ in head.values():
        counts[s] = counts.get(s, 0) + 1
    total = " ".join(f"{k} {counts[k]}" for k in RANK if k in counts)
    summary = f"{len(worse)} worse, {len(better)} better, {len(head)} tests ({total})"
    for title, rows in (("Worse", worse), ("Better", better)):
        for tid, name, b, h, why in rows:
            print(f"{title.upper():6} {tid:24} {b[0]} -> {h[0]}  {name}")
            for line in why or ([h[2]] if h[2] and title == "Worse" else []):
                print(f"{'':31}{line}")
    print(summary)
    if a.md:
        md = ["## onvifcheck: this change against its base", "", summary, ""]
        for title, rows in (("Worse", worse), ("Better", better)):
            if not rows:
                continue
            md += [f"### {title}", "", "| Test | Title | Base | This change | Detail |", "|---|---|---|---|---|"]
            for tid, name, b, h, why in rows:
                detail = ("; ".join(why) or h[2] or b[2]).replace("|", "\\|")
                md.append(f"| {tid} | {name} | {b[0]} | {h[0]} | {detail} |")
            md.append("")
        with open(a.md, "w") as f:
            f.write("\n".join(md) + "\n")
    return 1 if worse and a.fail_on == "regression" else 0


if __name__ == "__main__":
    sys.exit(main())
