#!/bin/bash
# Scale, memory and accuracy: K distinct processes with Zipf-skewed creation
# counts and exact ground truth. Run from the repo root on the VM:
#   sudo bash bench/run_scale.sh
set -euo pipefail

KS=${KS:-"1000 10000 100000"}
SEEDS=${SEEDS:-"1 2 3"}
EVENTS=${EVENTS:-200000}
ZIPF_S=${ZIPF_S:-1.1}

ROOT=$(cd "$(dirname "$0")/.." && pwd)
OUT="$ROOT/results/$(date -u +%Y%m%dT%H%MZ)-$(hostname -s)-$(nproc)cpu-scale"
mkdir -p "$OUT"

echo "== build =="
g++ -O2 -std=c++20 -Wall -Wextra "$ROOT/bench/progeny_zipf.cpp" -o "$ROOT/bench/progeny-zipf"
make -s -C "$ROOT/kmod" >/dev/null
rmmod forkwatch 2>/dev/null || true
insmod "$ROOT/kmod/forkwatch.ko" threshold=0

{
  echo "date_utc: $(date -u +%FT%TZ)"
  echo "git: $(git -c safe.directory="*" -C "$ROOT" rev-parse --short HEAD 2>/dev/null || echo unknown)"
  echo "kernel: $(uname -r)"
  echo "cpu: $(lscpu | sed -n 's/^Model name: *//p')"
  echo "nproc: $(nproc)"
  echo "pid_max: $(cat /proc/sys/kernel/pid_max)"
  echo "ks: $KS  seeds: $SEEDS  target_events: $EVENTS  zipf_s: $ZIPF_S"
} | tee "$OUT/env.txt"

CSV="$OUT/scale.csv"
first=1
for k in $KS; do
  for seed in $SEEDS; do
    if [ $first = 1 ]; then hdr=--header; first=0; else hdr=; fi
    "$ROOT/bench/progeny-zipf" --k "$k" --events "$EVENTS" --s "$ZIPF_S" --seed "$seed" $hdr | tee -a "$CSV" || echo "WARN: k=$k seed=$seed reported a violation (see CSV)"
  done
done
rmmod forkwatch

echo "== summary =="
python3 - "$CSV" <<'PY' | tee "$OUT/summary.txt"
import csv, statistics, sys
from collections import defaultdict
rows = list(csv.DictReader(open(sys.argv[1])))
g = defaultdict(list)
for r in rows: g[int(r["k"])].append(r)
print(f"{'K':>7} {'events':>8} {'ev/s':>7} {'evicted':>8} {'missed':>6} {'recall':>6} {'prec':>5} "
      f"{'viol':>4} {'heavy miss':>10} {'table KB':>8} {'exact KB':>9}")
for k in sorted(g):
    v = g[k]; med = lambda c: statistics.median(float(r[c]) for r in v)
    print(f"{k:>7} {med('events_module'):>8.0f} {med('events_per_sec'):>7.0f} {med('evicted'):>8.0f} "
          f"{max(int(r['missed']) for r in v):>6} {min(float(r['top10_recall']) for r in v):>6.2f} "
          f"{min(float(r['top10_precision']) for r in v):>5.2f} "
          f"{sum(int(r['guarantee_violations']) for r in v):>4} {sum(int(r['heavy_missing']) for r in v):>10} "
          f"{float(v[0]['table_b'])/1024:>8.1f} {float(v[0]['exact_table_b'])/1024:>9.1f}")
print("recall/prec = worst seed; viol and heavy miss = summed over seeds; missed = worst seed")
PY
[ -n "${SUDO_USER:-}" ] && chown -R "$SUDO_USER": "$ROOT/results" "$ROOT/bench/progeny-zipf"
echo "results in $OUT"
