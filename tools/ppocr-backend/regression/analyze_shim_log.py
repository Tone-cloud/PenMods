#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Summarize /userdisk/ppocr_shim.log: latency, wasted frames, suspicious text.

Pure stdlib; works on a log pulled from the device:

    adb pull /userdisk/ppocr_shim.log
    python3 analyze_shim_log.py ppocr_shim.log
    python3 analyze_shim_log.py ppocr_shim.log --json report.json
"""
import argparse
import json
import re
import statistics
import sys
from collections import Counter, defaultdict

REC_RE = re.compile(
    r"^\[(?P<ts>\d\d:\d\d:\d\d\.\d\d\d)\] recognize"
    r"(?:\[(?P<tag>[a-z]+)\])?: "
    r"(?P<w>\d+)x(?P<h>\d+) cn=(?P<cn>\d+) -> (?P<tw>\d+)x(?P<th>\d+), "
    r"(?P<ms>[\d.]+) ms, (?:conf=(?P<conf>[\d.]+), )?text=\"(?P<text>.*)\"$"
)
HYBRID_RE = re.compile(
    r"^\[(?P<ts>\d\d:\d\d:\d\d\.\d\d\d)\] recognize\[hybrid\]: "
    r"(?P<w>\d+)x(?P<h>\d+) cn=(?P<cn>\d+) -> vendor (?P<ms>[\d.]+) ms, text=\"(?P<text>.*)\"$"
)
LOAD_RE = re.compile(r"^\[(?P<ts>[\d:.]+)\] === libyocr shim .* loaded, pid=(?P<pid>\d+) ===$")
# letter-digit or digit-letter adjacency without whitespace (common h=32 error at 32px)
BOUNDARY_RE = re.compile(r"[A-Za-z][0-9]|[0-9][A-Za-z]")

BUCKETS = [(100, "<100"), (300, "100-299"), (600, "300-599"), (1000, "600-999"), (10**9, ">=1000")]


def bucket(width):
    for limit, name in BUCKETS:
        if width < limit:
            return name
    return BUCKETS[-1][1]


def pct(values, q):
    if not values:
        return 0.0
    s = sorted(values)
    k = min(len(s) - 1, max(0, int(round((len(s) - 1) * q))))
    return s[k]


def parse(path):
    rows = []
    loads = 0
    with open(path, encoding="utf-8", errors="replace") as fh:
        for line in fh:
            line = line.rstrip("\n")
            if LOAD_RE.match(line):
                loads += 1
                continue
            m = REC_RE.match(line)
            if m:
                d = m.groupdict()
                rows.append({
                    "tag": d["tag"] or "normal",
                    "w": int(d["w"]), "h": int(d["h"]), "cn": int(d["cn"]),
                    "tw": int(d["tw"]), "th": int(d["th"]),
                    "ms": float(d["ms"]), "text": d["text"],
                    "conf": float(d["conf"]) if d.get("conf") else None,
                    "ts": d["ts"],
                })
                continue
            m = HYBRID_RE.match(line)
            if m:
                d = m.groupdict()
                rows.append({
                    "tag": "hybrid",
                    "w": int(d["w"]), "h": int(d["h"]), "cn": int(d["cn"]),
                    "tw": 0, "th": 0,
                    "ms": float(d["ms"]), "text": d["text"],
                    "ts": d["ts"],
                })
    return rows, loads


def annotate_growth(rows):
    """Mark a call as 'superseded' when the next call is the same line, wider, <=4s later.

    Same heuristic as yocr_shim.cpp: same height within a quarter (+6px), strictly
    wider, <=4000 ms between calls. We do not know the exact wall-clock gap across
    midnight from only HH:MM:SS.mmm, so negative gaps are treated as >4s.
    """
    def secs(ts):
        h, m, s = ts.split(":")
        return int(h) * 3600 + int(m) * 60 + float(s)

    for i, r in enumerate(rows):
        r["superseded"] = False
        if i + 1 >= len(rows):
            continue
        n = rows[i + 1]
        tol = r["h"] // 4 + 6
        dt = secs(n["ts"]) - secs(r["ts"])
        if (0 <= dt <= 4.0 and abs(n["h"] - r["h"]) <= tol
                and n["w"] > r["w"]):
            r["superseded"] = True


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("log")
    ap.add_argument("--json")
    args = ap.parse_args()

    rows, loads = parse(args.log)
    annotate_growth(rows)
    n = len(rows)
    nonempty = [r for r in rows if r["text"].strip()]
    total_ms = sum(r["ms"] for r in rows)
    superseded = [r for r in rows if r["superseded"]]

    by_bucket = defaultdict(list)
    for r in rows:
        by_bucket[bucket(r["w"])].append(r)

    boundary = [r for r in nonempty if BOUNDARY_RE.search(r["text"])]
    report = {
        "process_loads": loads,
        "recognitions": n,
        "nonempty": len(nonempty),
        "empty": n - len(nonempty),
        "total_seconds": round(total_ms / 1000.0, 1),
        "latency_ms": {
            "all": {"p50": pct([r["ms"] for r in rows], .5), "p90": pct([r["ms"] for r in rows], .9),
                    "p95": pct([r["ms"] for r in rows], .95), "max": max((r["ms"] for r in rows), default=0)},
        },
        "by_width": {},
        "superseded": {
            "count": len(superseded),
            "seconds": round(sum(r["ms"] for r in superseded) / 1000.0, 1),
            "share_of_time": round(100.0 * sum(r["ms"] for r in superseded) / total_ms, 1) if total_ms else 0,
        },
        "text": {
            "letter_digit_adjacent": len(boundary),
            "letter_digit_adjacent_share": round(100.0 * len(boundary) / len(nonempty), 1) if nonempty else 0,
        },
        "tags": dict(Counter(r["tag"] for r in rows)),
        "target_heights": dict(Counter(str(r["th"]) for r in rows if r["tag"] != "hybrid")),
    }
    for limit, name in BUCKETS:
        rs = by_bucket.get(name, [])
        if not rs:
            continue
        ms = [r["ms"] for r in rs]
        report["by_width"][name] = {
            "count": len(rs), "sum_seconds": round(sum(ms) / 1000.0, 1),
            "avg_ms": round(statistics.mean(ms), 1),
            "p50_ms": pct(ms, .5), "p95_ms": pct(ms, .95), "max_ms": max(ms),
        }

    print(f"process loads          : {loads}")
    print(f"recognitions           : {n} ({len(nonempty)} with text, {n - len(nonempty)} empty), "
          f"{total_ms / 1000.0:.1f} s total")
    print(f"latency all            : p50={report['latency_ms']['all']['p50']} ms "
          f"p90={report['latency_ms']['all']['p90']} ms p95={report['latency_ms']['all']['p95']} ms "
          f"max={report['latency_ms']['all']['max']} ms")
    print("by source width:")
    for limit, name in BUCKETS:
        b = report["by_width"].get(name)
        if b:
            print(f"  {name:>8} : n={b['count']:<4} avg={b['avg_ms']:>6} ms p95={b['p95_ms']:>7} ms "
                  f"sum={b['sum_seconds']:>6} s")
    s = report["superseded"]
    print(f"growing same-line frames superseded by a wider call: {s['count']} calls, "
          f"{s['seconds']} s ({s['share_of_time']}% of recognition time)")
    print(f"non-empty text with letter/digit adjacency       : {report['text']['letter_digit_adjacent']} "
          f"({report['text']['letter_digit_adjacent_share']}%)")
    print(f"target heights logged  : {report['target_heights']}  tags: {report['tags']}")
    if args.json:
        with open(args.json, "w", encoding="utf-8") as fh:
            json.dump(report, fh, ensure_ascii=False, indent=2)
    return 0


if __name__ == "__main__":
    sys.exit(main())
