# Benchmark results

Measured on 2026-12-04 with `lsm_bench`. These numbers come from one desktop machine and are not
comparable with numbers from any other machine.

## Setup

| | |
|---|---|
| CPU | AMD64 Family 25 Model 80 (as reported by Windows), 12 hardware threads |
| OS | Windows 11 (MinGW-w64 UCRT runtime) |
| Compiler | GCC 16.2.0 (WinLibs), CMake `Release` (`-O3 -DNDEBUG`), C++20 |
| Workload | 200,000 keys, 19-byte keys, 100-byte values, single thread, `sync_every_write=false` |
| Engine options | defaults: 4 MiB memtable, 4 KiB blocks, L0 trigger 4, L1 10 MiB, ×10 per level |

Build and commands:

```powershell
cmake -S . -B build-rel -G "MinGW Makefiles" -DCMAKE_BUILD_TYPE=Release -DLSM_BUILD_TESTS=OFF
cmake --build build-rel -j8
build-rel\lsm_bench.exe --num=200000                                # Bloom filters on (10 bits/key)
build-rel\lsm_bench.exe --num=200000 --bloom_bits=0 --recovery=0    # Bloom filters off
```

Each command was run 3 times. Tables show the median, with the min–max range for throughput.
Latency is measured per operation with `std::chrono::steady_clock`.

`sync_every_write=false` means each WAL record is flushed to the OS but not fsynced, so these
numbers measure the engine, not the disk's fsync latency.

## Throughput and latency (Bloom filters on, 10 bits/key)

| Workload | ops/sec, median (min–max) | p50 µs | p99 µs |
|---|---|---|---|
| fillseq | 32,332 (20,120–33,884) | 24.7 | 127.0 |
| fillrandom | 33,581 (26,005–35,386) | 25.1 | 109.4 |
| overwrite | 29,366 (27,355–30,072) | 25.8 | 138.2 |
| readhit | 18,663 (12,827–23,151) | 45.4 | 213.8 |
| readmiss | 262,349 (171,092–328,482) | 2.0 | 51.9 |
| mixed 50/50 | 25,102 (22,092–29,041) | 32.8 | 139.5 |

## Bloom filters on versus off

`readmiss` looks up keys that do not exist but share the prefix of real keys, so most fall inside
several tables' key ranges. The probe counters come from the engine's `Stats`.

| | Bloom on | Bloom off |
|---|---|---|
| readmiss ops/sec, median (min–max) | 262,349 (171,092–328,482) | 13,346 (12,440–15,190) |
| readmiss p50 / p99 µs | 2.0 / 51.9 | 69.3 / 154.4 |
| tables probed per miss | 3.55 | 3.55 |
| data blocks read per miss | 0.030 | 3.552 |

With filters, 99.2% of table probes for a missing key end without a block read (0.030 of 3.55),
and read-miss throughput is about 20× higher.

The write workloads ran faster in the Bloom-off set (for example fillrandom median 91,770 ops/s
against 33,581). Treat that gap as run-to-run variation on a shared machine, not a filter cost:
the two sets ran at different times, the filter is built once per table, and both sets wrote
almost the same bytes (see below). Only the read-miss rows are a fair comparison.

## Write and space amplification

After fillrandom + overwrite (400,000 puts over 200,000 keys) and compaction, identical in all
three runs of each set:

| | Bloom on | Bloom off |
|---|---|---|
| Write amplification: (WAL bytes + SST bytes) / user key+value bytes | 4.00 | 3.98 |
| Space amplification: live SST bytes / (200,000 × 119 bytes) | 1.67 | 1.65 |
| Flushes / compactions | 14 / 16 | 14 / 16 |
| Tables per level (L0, L1, L2, L3) | 2, 4, 13, 0 | 2, 4, 13, 0 |

Space amplification includes per-entry overhead (sequence number, type, length varints), block
CRCs, the index, the filter, and overwritten values not yet compacted away.

## Recovery time

Reopen time versus WAL size. The database is closed with all data only in the WAL (64 MiB
memtable); reopening replays the WAL, writes it to a Level 0 table, and installs a new MANIFEST.

| WAL size | run 1 | run 2 | run 3 |
|---|---|---|---|
| 1.01 MiB | 92.4 ms | 58.1 ms | 83.2 ms |
| 4.01 MiB | 185.8 ms | 198.8 ms | 133.6 ms |
| 16.00 MiB | 606.6 ms | 665.0 ms | 482.6 ms |

Recovery time grows roughly linearly with WAL size, about 30–40 ms per MiB.

## Not measured

- `sync_every_write=true` (fsync per write). Run `lsm_bench --sync=1` to measure it.
- Multi-threaded clients, and any Linux numbers.
