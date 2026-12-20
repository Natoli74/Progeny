#!/bin/bash
# forkwatch test suite. Run from the source dir: sudo bash test.sh | tee results.txt
P=/proc/forkwatch
cnt() { awk -v p="$1" '$1==p {print "count="$3, "err="$4, "fail="$5}' $P; }
loop() { bash -c 'echo $$ > /tmp/fw.'$1'; for ((i=0;i<'$2';i++)); do /bin/true; done'; }

echo "== T0 environment =="
uname -r; grep -E 'CONFIG_KPROBES=|CONFIG_KRETPROBES=' /lib/modules/$(uname -r)/build/.config
grep -w kernel_clone /proc/kallsyms

echo "== T1 build =="
make clean >/dev/null; make 2>&1 | grep -iE 'CC|LD|error|warning'
modinfo forkwatch.ko | grep -E 'description|parm|vermagic'

echo "== T2 load =="
insmod forkwatch.ko threshold=150; lsmod | grep forkwatch
ls -l $P; dmesg | tail -1

echo "== T3 controlled test, 3 runs, expect count=100 err=0 each =="
for r in 1 2 3; do
  echo reset > $P; loop a 100; echo "run $r: tgid $(cat /tmp/fw.a) $(cnt $(cat /tmp/fw.a))"
done

echo "== T4 threshold alert, expect one warning at 150 =="
echo reset > $P; loop b 200; dmesg | tail -1

echo "== T5 concurrency, 4 parallel x 500, expect count=500 each =="
echo reset > $P
for k in 1 2 3 4; do loop c$k 500 & done; wait
for k in 1 2 3 4; do echo "tgid $(cat /tmp/fw.c$k) $(cnt $(cat /tmp/fw.c$k))"; done
head -1 $P

echo "== T6 failed forks under RLIMIT_NPROC=5, expect fail>0 =="
echo reset > $P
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
print("pid", os.getpid(), "python saw ok", ok, "fail", fail)
open("/tmp/fw.d", "w").write(str(os.getpid()))
'
echo "module: $(cnt $(cat /tmp/fw.d))"; sleep 3

echo "== T7 Space-Saving: heavy parent (500) vs 100 light parents, table has 64 slots =="
echo reset > $P
loop e 500 &
for i in $(seq 100); do bash -c '/bin/true; /bin/true'; done; wait
echo "heavy tgid $(cat /tmp/fw.e) $(cnt $(cat /tmp/fw.e)), expect count-err <= 500 <= count"
head -1 $P; grep -c . $P

echo "== T8 bad input, expect errors =="
echo bogus > $P; echo "exit $?"
echo "threshold abc" > $P; echo "exit $?"
printf '%0100d' 0 > $P; echo "exit $?"
sudo -u nobody sh -c "echo reset > $P"; echo "exit $?"
echo "threshold 0" > $P && head -1 $P

echo "== T9 unload and reload =="
rmmod forkwatch; dmesg | tail -1; ls $P
insmod forkwatch.ko && head -1 $P && rmmod forkwatch && lsmod | grep -c forkwatch