# Progeny

Process-creation profiler for Linux. A loadable kernel module (C) hooks
`kernel_clone()` with a kretprobe, attributes every fork, vfork and clone to
the process that made it, and keeps the heaviest creators in a fixed 64-slot
table using the Space-Saving algorithm (Metwally, Agrawal, El Abbadi, 2005).

## Status

**v1.0** (this tag) is the CSIS 430 final project, published as `forkwatch`:
one global spinlock, a 64-entry Space-Saving table keyed by TGID, and a
`/proc/forkwatch` interface. Tests T0 to T9 passed on a 4-CPU Kali machine
running a custom 6.10.9 kernel.

**v2** (in progress) adds clone-type and per-thread attribution, per-CPU
creation-latency histograms, a lower-contention hot path, a zero-copy mmap
stats page, and C++20 userspace tooling, with every change benchmarked on
GCP against the v1 baseline.

## v1 quick start

    cd kmod
    make
    sudo insmod forkwatch.ko threshold=150
    cat /proc/forkwatch
    sudo rmmod forkwatch
    sudo bash test.sh 2>&1 | tee results.txt   # full suite, T0 to T9

Requires a kernel with `CONFIG_KPROBES=y` and `CONFIG_KRETPROBES=y`, and
headers at `/lib/modules/$(uname -r)/build`.

## Guarantees (v1)

With N observed events since the last reset, any process with more than N/64
of them is always in the table, and each row's true count lies in
[COUNT - ERR, COUNT].
