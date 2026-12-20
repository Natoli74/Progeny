#!/bin/bash
# Full validation and benchmark session. Run from the repo root on the VM:
#   sudo bash bench/run_all.sh 2>&1 | tee run_all.log
# Steps: build, v1 tests, v2 tests, snapshot read-path benchmark,
# four-way creation benchmark, scale/accuracy for v1 and v2p.
set -uo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT"
OUT="$ROOT/results/$(date -u +%Y%m%dT%H%MZ)-$(hostname -s)-$(nproc)cpu-all"
mkdir -p "$OUT"
step() { echo; echo "################ $*"; }

step "build"
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release >/dev/null && cmake --build build -j"$(nproc)" 2>&1 | grep -E 'error|warning' || true
make -s -C kmod >/dev/null && make -s -C kmod/v1 >/dev/null && echo "modules built"

step "v1 tests (T0-T9)"
(cd kmod/v1 && bash test.sh) > "$OUT/tests-v1.txt" 2>&1; tail -3 "$OUT/tests-v1.txt"

step "v2 tests"
sh tests/test_v2.sh > "$OUT/tests-v2.txt" 2>&1; grep -E 'FAIL|passed' "$OUT/tests-v2.txt"

step "snapshot read path: mmap vs procfs text (v2p loaded, under thread load)"
insmod kmod/progeny.ko mode=1
build/progeny-bench --mode thread --workers 2 --iters 200000 --warmup 0 >/dev/null &
lp=$!
sleep 1
build/progeny-top --bench 20000 | tee "$OUT/read-path.csv"
kill $lp 2>/dev/null; wait $lp 2>/dev/null
grep -E 'missed|handler_ns_avg' /proc/progeny/stats | tee -a "$OUT/read-path.csv"
rmmod progeny

step "four-way creation benchmark"
bash bench/run_baseline.sh > "$OUT/baseline.log" 2>&1; sed -n '/== summary ==/,$p' "$OUT/baseline.log"

step "scale and accuracy: v1"
MODULE=v1 bash bench/run_scale.sh > "$OUT/scale-v1.log" 2>&1; sed -n '/== summary ==/,$p' "$OUT/scale-v1.log"
step "scale and accuracy: v2p"
MODULE=v2p bash bench/run_scale.sh > "$OUT/scale-v2p.log" 2>&1; sed -n '/== summary ==/,$p' "$OUT/scale-v2p.log"

[ -n "${SUDO_USER:-}" ] && chown -R "$SUDO_USER": "$ROOT/results" "$ROOT/build"
step "done: $OUT"
