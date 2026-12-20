# Benchmark results

All runs: Ubuntu 24.04, kernel 7.0.0-1021-gcp, Google Compute Engine, Intel
Xeon @ 2.80 GHz (N2). Each folder's `env.txt` records the commit, CPU and
machine type. Regenerate any of them with the command shown.

| Folder | Machine | Commit | What it holds |
|---|---|---|---|
| `2026-12-20-n2-standard-8/` | 8 vCPU | 252f085 | Final session (`bench/run_all.sh`): four-way benchmark, scale and accuracy for v1 and v2p, read-path benchmark, v1 and v2 test output |
| `2026-12-20-n2-standard-8-repeat/` | 8 vCPU | b9213d8 | Earlier full four-way run and v2p scale run, before the snapshot page existed; used to check repeatability |
| `2026-12-20-n2-standard-4/` | 4 vCPU | b9213d8 | Four-way benchmark and v1 scale run at 4 vCPUs, for the CPU-count comparison |

## Files

| File | Produced by | Contents |
|---|---|---|
| `baseline.csv` | `bench/run_baseline.sh` | One row per run: repetition, condition (`none`, `v1`, `v2g`, `v2p`), mode, workers, throughput, latency percentiles |
| `baseline-summary.txt` | `analysis/summarize.py` | Medians over 5 repetitions and the change vs `none` |
| `v2-stats.txt` | `run_baseline.sh` | `/proc/progeny/stats` after each v2 run: missed events, probe cost per event |
| `v2-latency.txt` | `run_baseline.sh` | `/proc/progeny/latency` after each v2 run (in-kernel latency percentiles) |
| `v1-proc.txt` | `run_baseline.sh` | v1's `/proc/forkwatch` header after each v1 run |
| `scale-*.csv`, `scale-*-summary.txt` | `bench/run_scale.sh` | 1K, 10K, 100K distinct processes, 3 seeds each: accuracy, evictions, missed events, memory |
| `read-path.csv` | `progeny-top --bench 20000` | Cost of one statistics read: mmap snapshot vs `/proc` text |
| `tests-v1.txt`, `tests-v2.txt` | `kmod/v1/test.sh`, `tests/test_v2.sh` | Functional test output |

## Notes

- Conditions alternate within each repetition so VM drift affects all of
  them equally. Compare numbers within one folder: a restarted VM can land
  on a different physical host, which shifts absolute numbers between runs.
- Differences under about 3% are within run-to-run noise. p99 and p99.9 are
  noisier than p50.
- `tests-v2.txt` in the final session shows 44/46: the two failures were a
  test bug (Ubuntu's `/bin/sh`, dash, starts commands with vfork, and the
  check expected fork; progeny labelled them correctly as vfork). After the
  fix in the next commit the suite passed 46/46 on the same VM.
