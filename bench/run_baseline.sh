#!/bin/bash
# Creation cost under each instrumentation condition:
#   none  no module loaded
#   v1    forkwatch v1 (one global spinlock, Space-Saving by TGID)
#   v2g   progeny mode=0 (global table lock; per-CPU counters and histograms)
#   v2p   progeny mode=1 (per-CPU tables, each with its own lock)
# Run from the repo root on the benchmark VM:  sudo bash bench/run_baseline.sh
# Pick a subset with CONDS, e.g.  sudo CONDS="none v2p" bash bench/run_baseline.sh
# Conditions are interleaved inside each repetition so slow drift on the VM
# (noisy neighbours, thermal, background jobs) hits both conditions equally.
set -euo pipefail

REPS=${REPS:-5}
ITERS=${ITERS:-20000}
MODES=${MODES:-"fork vfork thread"}
NCPU=$(nproc)
CONDS=${CONDS:-"none v1 v2g v2p"}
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
make -s -C "$ROOT/kmod/v1" >/dev/null
make -s -C "$ROOT/kmod" >/dev/null
rmmod forkwatch 2>/dev/null || true
rmmod progeny 2>/dev/null || true

load() {
  case $1 in
    none) ;;
    v1)  insmod "$ROOT/kmod/v1/forkwatch.ko" threshold=0 ;;
    v2g) insmod "$ROOT/kmod/progeny.ko" mode=0 ;;
    v2p) insmod "$ROOT/kmod/progeny.ko" mode=1 ;;
    *) echo "unknown condition $1"; exit 1 ;;
  esac
}
unload() {
  case $1 in
    v1) head -1 /proc/forkwatch >> "$OUT/v1-proc.txt"; rmmod forkwatch ;;
    v2g|v2p)
      { echo "## rep $rep $1"; grep -E 'missed|handler_ns_avg|handler_calls|table_bytes' /proc/progeny/stats; } >> "$OUT/v2-stats.txt"
      { echo "## rep $rep $1"; cat /proc/progeny/latency; } >> "$OUT/v2-latency.txt"
      rmmod progeny ;;
  esac
}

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
    load "$cond"
    for mode in $MODES; do
      for w in $WORKERS; do
        row=$("$ROOT/bench/progeny-bench" --mode "$mode" --workers "$w" --iters "$ITERS" --label "$cond")
        echo "$rep,$row" | tee -a "$CSV"
      done
    done
    unload "$cond"
  done
done

echo "== summary =="
python3 "$ROOT/analysis/summarize.py" "$CSV" | tee "$OUT/summary.txt"
if [ -f "$OUT/v2-stats.txt" ]; then
  echo "== probe cost per event (return handler, ns), median over reps =="
  for c in v2g v2p; do
    awk -v c="$c" '/^## /{cur=$4} /handler_ns_avg/ && cur==c {print $2}' "$OUT/v2-stats.txt" \
      | sort -n | awk -v c="$c" '{a[NR]=$1} END{if(NR) print c": "a[int((NR+1)/2)]" ns ("NR" reps)"}'
  done | tee -a "$OUT/summary.txt"
fi
[ -n "${SUDO_USER:-}" ] && chown -R "$SUDO_USER": "$ROOT/results" "$ROOT/bench/progeny-bench"
echo "results in $OUT"
