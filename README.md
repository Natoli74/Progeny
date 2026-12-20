# Progeny

Progeny is a process-creation profiler for Linux. A loadable kernel module
written in C hooks `kernel_clone()`, the function every `fork`, `vfork`,
`clone` and `clone3` passes through, and answers questions `ps` and `top`
cannot:

- Which processes, and which threads inside them, are creating the most
  processes and threads?
- How long does process and thread creation take, at p50, p99 and p99.9?
- Is a process churning threads (creating one per task instead of using a
  pool), or forking out of control?

It does this in fixed memory, no matter how many processes run, using the
Space-Saving heavy-hitters algorithm with a proven error bound. C++20 tools
read the statistics through a zero-copy shared memory page and benchmark
the whole system.

## How it works

```
 fork / vfork / clone / clone3
            │
     kernel_clone()  ◄── kretprobe
            │            entry:  read clone flags → fork | vfork | thread | kthread
            │                    timestamp
            │            return: latency → per-CPU histogram   (lock-free)
            │                    ok/fail → per-CPU counters     (lock-free)
            │                    caller  → Space-Saving tables  (per-CPU lock)
            ▼
   /proc/progeny/{top,threads,latency,stats}   text, merged on read
   /proc/progeny/snapshot   read-only mmap page, republished every 100 ms
            │                under a sequence counter
            ▼
   progeny-top (C++20)   live view · JSON · Prometheus · rate alerts
```

**Space-Saving.** Each table has 64 slots. When a new process arrives and
the table is full, it takes over the slot with the smallest count and
inherits that count as its error. With N events since the last reset:
every process with more than N/64 of them is guaranteed to be in the table,
and each row's true count lies in [COUNT - ERR, COUNT].

**Per-CPU tables.** With `mode=1` (the default) each CPU updates its own
table under its own lock, so CPUs never contend on the hot path. Tables are
merged when read. For a key missing from a full CPU table, that table's
minimum is an upper bound on the key's true count there, so adding it to
COUNT and ERR preserves the guarantee: the total error stays at most
sum(N_cpu / 64) = N / 64. `mode=0` uses one global table and lock, kept for
comparison.

**Snapshot page.** A kernel work item rebuilds a complete snapshot (counters,
histograms, merged top-64 processes and threads) every `snap_ms`
milliseconds, into a page that userspace maps read-only. Writers bump a
sequence counter before and after each update; readers copy the page and
retry if the counter was odd or changed. Reading costs a memory copy instead
of system calls and text parsing. Mappings stay valid even if the module is
unloaded, because the mapped pages hold their own references.

## Layout

| Path | What |
|---|---|
| `kmod/progeny.c` | kernel module (C) |
| `include/progeny_abi.h` | snapshot layout shared by the kernel and C++ |
| `agent/` | `progeny-top`: live view, `--json`, `--prom`, `--alert-rate`, `--bench` |
| `bench/progeny_bench.cpp` | creation benchmark: fork, vfork, thread; pinned workers |
| `bench/progeny_zipf.cpp` | scale and accuracy test with exact ground truth |
| `bench/*.sh` | benchmark runners; `run_all.sh` runs everything |
| `tests/` | functional tests (`test_v2.sh`), mmap safety, thread attribution |
| `kmod/v1/` | the original single-lock version, kept as the baseline |
| `results/` | benchmark output: CSVs plus the environment of each run |

## Build and run

Requires a kernel with `CONFIG_KPROBES=y` and `CONFIG_KRETPROBES=y`, its
headers, `gcc`, `cmake` and a C++20 compiler.

```bash
make -C kmod
cmake -S . -B build && cmake --build build
sudo insmod kmod/progeny.ko            # mode=1 snap_ms=100 by default
build/progeny-top                      # live view
build/progeny-top --alert-rate 2000    # flag processes creating > 2000/s
cat /proc/progeny/top /proc/progeny/latency
sudo rmmod progeny
```

Tests and benchmarks:

```bash
sudo sh tests/test_v2.sh               # functional tests, both modes
sudo bash bench/run_all.sh             # tests + every benchmark below
```

## Benchmarks

All runs use Ubuntu 24.04 on Google Compute Engine (n2-standard-8 unless
noted). Each condition is repeated 5 times and the medians are reported.
Conditions are interleaved inside each repetition so drift on the VM
affects them equally.

| Benchmark | Measures |
|---|---|
| `run_baseline.sh` | creation throughput and latency with no module, v1, v2 global, v2 per-CPU |
| `run_scale.sh` | memory, accuracy and missed events with 1K to 100K distinct processes |
| `progeny-top --bench` | cost of one statistics read: mmap snapshot vs procfs text |

Results: _to be added._

## Limitations

- `kernel_clone()` must stay probe-able; if a future kernel renames or
  inlines it, loading fails cleanly.
- vfork latency includes the time the parent waits for the child to exec or
  exit, because that is when `kernel_clone()` returns.
- Per-CPU mode trades memory for contention: tables use
  2 × 64 slots × CPUs (72 KB on 8 CPUs). This is still fixed regardless of
  the number of processes.
- Most of the remaining per-event cost is the kretprobe trampoline itself,
  not progeny's handler. An fprobe or BPF fexit attachment would avoid it.
