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

### Results

Final session on n2-standard-8 (8 vCPUs). Raw data and the environment of
every run are in [`results/`](results/).

**Probe cost per event** (time in progeny's return handler, median of 5 runs):

| Machine | v2, global table and lock | v2, per-CPU tables |
|---|---|---|
| 4 vCPU | 374 ns | 150 ns |
| 8 vCPU | 539 ns | **140 ns** |
| 8 vCPU, repeat run | 441 ns | 111 ns |

With one global lock the cost rises with CPU count; with per-CPU tables it
stays flat, about 4x lower at 8 vCPUs.

**End-to-end overhead on thread creation** (p50 latency change vs no module):

| Workers | v1 | v2 global | v2 per-CPU |
|---|---|---|---|
| 1 | +6.1% | +7.1% | +6.0% |
| 2 | +6.9% | +7.3% | +4.3% |
| 4 | +5.7% | +9.8% | **+4.3%** |
| 8 | +6.1% | +9.3% | **+5.0%** |

Thread creation takes about 8 to 15 µs, so a few hundred nanoseconds of
probe cost is visible. Process creation (fork, about 47 to 98 µs) shows no
overhead beyond run-to-run noise (about 2.5%) for any version. v2 per-CPU
tracks far more than v1 (creation type, per-thread attribution, latency
histograms) and matches or beats v1 once CPUs compete. With 1 or 2 workers
there is no contention to remove, and v2's extra work costs about 2% more
throughput than v1.

**Correctness at volume:** 0 missed events across 14.2 million creations in
the final four-way run.

**Statistics read path** (20,000 reads while the system was creating
threads):

| Path | p50 | p99 |
|---|---|---|
| mmap snapshot, seqlock copy | 843 ns | 1.09 µs |
| `/proc` text, read and parse | 54.2 µs | 76.0 µs |

64x faster at p50, with 0 seqlock retries.

**Scale and accuracy** (distinct processes with Zipf-skewed creation
counts and exact ground truth, 3 seeds each):

| Distinct processes | Events | Top-10 recall | Guarantee violations | Missed | v1 table | v2 per-CPU tables | Exact table |
|---|---|---|---|---|---|---|---|
| 1,000 | 201K | 1.00 | 0 | 0 | 3.5 KB | 72 KB | 55 KB |
| 10,000 | 210K | 1.00 | 0 | 0 | 3.5 KB | 72 KB | 547 KB |
| 100,000 | 368K | 1.00 | 0 | 0 | 3.5 KB | 72 KB | 5.5 MB |

Memory stays fixed as the number of processes grows. Top-10 precision was
0.8 to 0.9: one or two of the largest table rows belonged to processes
ranked just below the true top 10, whose counts sit near the N/64 error
bound, as the algorithm allows.

**Tests:** v1 T0 to T9 and the v2 suite (46 checks across both modes,
including unloading the module while a reader still holds the snapshot
mapping) pass on GCP.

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
