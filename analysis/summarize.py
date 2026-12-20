#!/usr/bin/env python3
"""Median of each metric across repetitions, and overhead of each label vs 'none'.

usage: summarize.py results/<run>/baseline.csv
"""
import csv
import statistics
import sys
from collections import defaultdict

METRICS = ["ops_per_sec", "p50_ns", "p99_ns", "p999_ns"]

rows = list(csv.DictReader(open(sys.argv[1])))
groups = defaultdict(list)
for r in rows:
    groups[(r["mode"], int(r["workers"]), r["label"])].append(r)

med = {k: {m: statistics.median(float(r[m]) for r in v) for m in METRICS}
       for k, v in groups.items()}
labels = sorted({k[2] for k in med}, key=lambda s: (s != "none", s))

print(f"{'mode':7} {'W':>2} {'label':6} {'ops/s':>10} {'p50 us':>8} {'p99 us':>8} "
      f"{'p99.9 us':>9}  {'thru vs none':>12} {'p50 vs none':>11} {'p99 vs none':>11}")
for mode, w in sorted({(k[0], k[1]) for k in med}):
    base = med.get((mode, w, "none"))
    for lab in labels:
        m = med.get((mode, w, lab))
        if not m:
            continue
        line = (f"{mode:7} {w:>2} {lab:6} {m['ops_per_sec']:>10.0f} {m['p50_ns']/1e3:>8.2f} "
                f"{m['p99_ns']/1e3:>8.2f} {m['p999_ns']/1e3:>9.2f}")
        if base and lab != "none":
            d = lambda key: 100.0 * (m[key] - base[key]) / base[key]
            line += f"  {d('ops_per_sec'):>+11.1f}% {d('p50_ns'):>+10.1f}% {d('p99_ns'):>+10.1f}%"
        print(line)
