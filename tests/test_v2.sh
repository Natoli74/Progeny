#!/bin/sh
# progeny v2 functional tests. Run from the repo root:
#   sudo sh tests/test_v2.sh 2>&1 | tee results-v2-tests.txt
# Prints PASS or FAIL per check and a final count. Needs the C++ tools
# built (cmake --build build) and the module built (make -C kmod).
R=$(cd "$(dirname "$0")/.." && pwd)
B=${BIN:-$R/build}
KO=${KO:-$R/kmod/progeny.ko}
P=/proc/progeny
pass=0; fail=0
ok()  { pass=$((pass+1)); echo "PASS $*"; }
bad() { fail=$((fail+1)); echo "FAIL $*"; }
check() { if [ "$1" = "$2" ]; then ok "$3 ($1)"; else bad "$3 (got $1, want $2)"; fi; }
row() { awk -v id="$2" '$1==id' "$P/$1"; }                 # row of top/threads by first column
col() { awk -v id="$2" -v c="$3" '$1==id {print $c}' "$P/$1"; }
stat_() { awk -v k="$1" '$1==k {print $2}' "$P/stats"; }
loop() { sh -c 'echo $$ > /tmp/pg.'"$1"'; i=0; while [ $i -lt '"$2"' ]; do /bin/true; i=$((i+1)); done'; }

echo "== T0 environment"
uname -r
cfg=/lib/modules/$(uname -r)/build/.config
if [ -f "$cfg" ]; then
  check "$(grep -c -E '^CONFIG_KRETPROBES=y' "$cfg")" 1 "T0 CONFIG_KRETPROBES=y"
fi
check "$(grep -c -w kernel_clone /proc/kallsyms | awk '{print ($1>0)}')" 1 "T0 kernel_clone is probe-able"

for M in 1 0; do
echo "================ mode $M"
rmmod progeny 2>/dev/null
insmod "$KO" mode="$M" snap_ms=100 || { bad "T1 load mode $M"; continue; }
n=0; for f in top threads stats latency snapshot ctl; do [ -e "$P/$f" ] && n=$((n+1)); done
check "$n" 6 "T1 mode $M: all six /proc/progeny files exist"

echo "-- T2 exact count and type: one shell makes 100 children"
echo reset > $P/ctl; loop a 100; t=$(cat /tmp/pg.a)
check "$(col top "$t" 6)" 100 "T2 COUNT"
check "$(col top "$t" 7)" 0   "T2 ERR"
f=$(col top "$t" 3); v=$(col top "$t" 4)
# dash (Ubuntu's /bin/sh) launches commands with vfork, busybox ash with fork,
# so the split depends on the shell; together they must be exactly 100
check "$((f + v))" 100 "T2 FORK + VFORK (this shell: $f fork, $v vfork)"

echo "-- T3 clone-type split"
echo reset > $P/ctl
"$B/progeny-bench" --mode vfork --workers 1 --iters 500 --warmup 0 >/dev/null
"$B/progeny-bench" --mode thread --workers 1 --iters 500 --warmup 0 >/dev/null
check "$(stat_ vfork_ok | awk '{print ($1>=500)}')" 1 "T3 vfork_ok >= 500 ($(stat_ vfork_ok))"
check "$(stat_ thread_ok | awk '{print ($1>=500)}')" 1 "T3 thread_ok >= 500 ($(stat_ thread_ok))"

echo "-- T4 per-thread attribution (worker i creates i threads)"
echo reset > $P/ctl
"$B/thread-attrib" 4 > /tmp/pg.ta
good=0
while read -r _ kind id want; do
  [ "$kind" = pid ] || continue
  w=${want#THREAD=}
  [ "$(col threads "$id" 6)" = "$w" ] && good=$((good+1))
done < /tmp/pg.ta
check "$good" 4 "T4 worker threads with exact THREAD counts"

echo "-- T5 failed forks are counted as failures"
echo reset > $P/ctl
if command -v python3 >/dev/null; then
  sudo -u nobody python3 -c '
import os, time, resource
resource.setrlimit(resource.RLIMIT_NPROC, (5, 5))
ok = fail = 0
for i in range(20):
    try:
        if os.fork() == 0:
            time.sleep(2); os._exit(0)
        ok += 1
    except OSError:
        fail += 1
open("/tmp/pg.d", "w").write(f"{os.getpid()} {fail}")
'
  read -r pid want < /tmp/pg.d
  check "$(col top "$pid" 8)" "$want" "T5 FAIL matches what Python saw"
  sleep 3
else
  echo "skip T5 (no python3)"
fi

echo "-- T6 concurrency: 8 shells x 500 children at once"
echo reset > $P/ctl
for k in 1 2 3 4 5 6 7 8; do loop c$k 500 & done; wait
good=0; for k in 1 2 3 4 5 6 7 8; do [ "$(col top "$(cat /tmp/pg.c$k)" 6)" = 500 ] && good=$((good+1)); done
check "$good" 8 "T6 shells with exactly 500"
check "$(stat_ missed)" 0 "T6 missed"

echo "-- T7 Space-Saving under eviction, merged guarantee (K=2000)"
if "$B/progeny-zipf" --k 2000 --events 20000 --proc $P/top --ctl $P/ctl --module progeny --header > /tmp/pg.z; then
  ok "T7 0 guarantee violations, 0 heavy hitters missing ($(tail -1 /tmp/pg.z | cut -d, -f8) evictions)"
else bad "T7 zipf reported a violation: $(tail -1 /tmp/pg.z)"; fi

echo "-- T8 mmap snapshot"
sleep 0.3
"$B/snapshot_test" ro  && ok "T8 read-only map"  || bad "T8 read-only map"
"$B/snapshot_test" rw  && ok "T8 rw refused"     || bad "T8 rw refused"
"$B/snapshot_test" big && ok "T8 oversize refused" || bad "T8 oversize refused"
"$B/progeny-top" --json > /tmp/pg.j && grep -q '"missed":0' /tmp/pg.j && ok "T8 progeny-top --json" || bad "T8 progeny-top --json"

echo "-- T9 bad input and permissions"
echo bogus > $P/ctl 2>/dev/null && bad "T9 bogus accepted" || ok "T9 bogus rejected"
printf '%0100d' 0 > $P/ctl 2>/dev/null && bad "T9 long input accepted" || ok "T9 long input rejected"
if command -v sudo >/dev/null; then
  sudo -u nobody sh -c "echo reset > $P/ctl" 2>/dev/null && bad "T9 non-root reset allowed" || ok "T9 non-root reset denied"
fi

echo "-- T10 reset clears the tables"
echo reset > $P/ctl
check "$(awk 'NR>2' $P/top | wc -l | awk '{print ($1<=3)}')" 1 "T10 table nearly empty after reset ($(awk 'NR>2' $P/top | wc -l) rows)"

echo "-- T11 unload while a reader still has the snapshot mapped"
rm -f /tmp/pg.go
"$B/snapshot_test" hold /tmp/pg.go > /tmp/pg.h &
hp=$!
sleep 0.5
rmmod progeny && ok "T11 rmmod with a live mapping" || bad "T11 rmmod with a live mapping"
touch /tmp/pg.go; wait $hp && ok "T11 $(cat /tmp/pg.h)" || bad "T11 $(cat /tmp/pg.h)"
[ -e $P ] && bad "T11 /proc/progeny left behind" || ok "T11 /proc/progeny removed"
done

echo "================ $pass passed, $fail failed"
[ "$fail" = 0 ]
