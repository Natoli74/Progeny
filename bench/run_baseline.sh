#!/bin/bash
# Baseline: creation cost with no module loaded vs. the v1 module loaded.
# Run from the repo root on the benchmark VM:  sudo bash bench/run_baseline.sh
# Conditions are interleaved inside each repetition so slow drift on the VM
# (noisy neighbours, thermal, background jobs) hits both conditions equally.
set -euo pipefail

REPS=${REPS:-5}
ITERS=${ITERS:-20000}
MODES=${MODES:-"fork vfork thread"}
NCPU=$(nproc)
CONDS=${CONDS:-"none v1"}
if [ -z "${WORKERS:-}" ]; then
  WORKERS=""
  for w in 1 2 4 8 16; do
    if [ "$w" -le "$NCPU" ]; then WORKERS="$WORKERS $w"; fi
  done
fi

ROOT=$(cd "$(dirname "$0")/.." && pwd)
OUT="$ROOT/results/$(date -u +%Y%m%dT%H%MZ)-$(hostname -s)-${NCPU}cpu-baseline"
mkdir -p "$OUT"

echo "== build =="
g++ -O2 -std=c++20 -pthread -Wall -Wextra "$ROOT/bench/progeny_bench.cpp" -o "$ROOT/bench/progeny-bench"
if [[ " $CONDS " == *" v1 "* ]]; then
  make -s -C "$ROOT/kmod" >/dev/null
  rmmod forkwatch 2>/dev/null || true
fi

{
  echo "date_utc: $(date -u +%FT%TZ)"
  echo "git: $(git -c safe.directory="*" -C "$ROOT" rev-parse --short HEAD 2>/dev/null || echo unknown)"
  echo "kernel: $(uname -r)"
  echo "cpu: $(lscpu | sed -n 's/^Model name: *//p')"
  echo "nproc: $NCPU"
  echo "machine_type: $(curl -s -H Metadata-Flavor:Google http://metadata.google.internal/computeMetadata/v1/instance/machine-type 2>/dev/null | awk -F/ '{print $NF}')"
  echo "reps: $REPS  iters_per_worker: $ITERS  modes: $MODES  workers:$WORKERS  conds: $CONDS"
} | tee "$OUT/env.txt"

CSV="$OUT/baseline.csv"
echo "rep,label,mode,workers,iters,ops_per_sec,mean_ns,p50_ns,p90_ns,p99_ns,p999_ns,max_ns" > "$CSV"

for rep in $(seq "$REPS"); do
  for cond in $CONDS; do
    if [ "$cond" = v1 ]; then insmod "$ROOT/kmod/forkwatch.ko" threshold=0; fi
    for mode in $MODES; do
      for w in $WORKERS; do
        row=$("$ROOT/bench/progeny-bench" --mode "$mode" --workers "$w" --iters "$ITERS" --label "$cond")
        echo "$rep,$row" | tee -a "$CSV"
      done
    done
    if [ "$cond" = v1 ]; then
      head -1 /proc/forkwatch | tee -a "$OUT/v1-proc-header.txt"
      rmmod forkwatch
    fi
  done
done

echo "== summary =="
python3 "$ROOT/analysis/summarize.py" "$CSV" | tee "$OUT/summary.txt"
[ -n "${SUDO_USER:-}" ] && chown -R "$SUDO_USER": "$ROOT/results" "$ROOT/bench/progeny-bench"
echo "results in $OUT"
