# Plan

Status: M1–M5 done. A box is ticked only when its done-criterion has been demonstrated (build + tests, CI for sanitizer items). Future work below is not started.

Rough pace: 8 weeks, part-time. Milestones M1–M5 are defined in [README.md](README.md#milestones).

## Week 1 — Skeleton and CI

- [x] CMake project: library target, `lsm_cli`, `lsm_bench`, `tests`
- [x] GoogleTest wired in via CMake `FetchContent`
- [x] GitHub Actions: Linux build + test, ASan + UBSan
- [x] `clang-format` config and `-Wall -Wextra -Werror`
- [x] CRC32 implementation with known-vector tests
- [x] Varint encode/decode with round-trip tests
- [x] Define `Status` / error type and the public `DB` interface header

## Week 2 — Memtable and WAL writer

- [x] Memtable: sorted structure with `Put`, `Get`, `Delete` (tombstone), ordered iterator
- [x] Sequence numbers assigned on every write
- [x] WAL record format implemented (CRC32, length, type, seq, key, value)
- [x] WAL writer with a configurable sync policy (every write / on demand)
- [x] Unit tests for memtable ordering and overwrite/delete behaviour

## Week 3 — Recovery and CLI (M1)

- [x] WAL reader: stop at torn tail or CRC mismatch, truncate file at last good record
- [x] `DB::Open` replays WAL into memtable
- [x] CLI: `put`, `get`, `del`, `scan` against a data directory
- [x] Corruption tests: flip a byte and truncate at every offset
- [x] Kill-and-reopen test restores every acknowledged write
- [x] **M1 done-criteria in README all met**

## Week 4 — SSTable writer and reader

- [x] SSTable builder: data blocks, block CRC, sparse index block, footer
- [x] SSTable reader: footer check, index binary search, single block read
- [x] SSTable iterator for scans and later compaction
- [x] Tests: round trip, missing key, first/last key, corrupted block and footer detected

## Week 5 — Flush and MANIFEST (M2)

- [x] Memtable becomes immutable when full; new memtable + new WAL start
- [x] Flush immutable memtable to a Level 0 SSTable
- [x] MANIFEST log with `ADD_TABLE` / `REMOVE_TABLE`, `CURRENT` file, atomic rename
- [x] `DB::Open` loads table set from MANIFEST, then replays WAL
- [x] Delete old WAL only after MANIFEST update is durable
- [x] **M2 done-criteria in README all met**

## Week 6 — Bloom filters and full read path (M3)

- [x] Bloom filter: build, serialize into SSTable, load in reader
- [x] Test: no false negatives; measure false-positive rate on random keys
- [x] Read path: memtable, immutable memtable, Level 0 newest to oldest, deeper levels
- [x] Tombstones hide older values across tables
- [x] Counter for "tables skipped by Bloom filter" exposed for tests
- [x] Model-check randomized test against `std::map`
- [x] **M3 done-criteria in README all met**

## Week 7 — Compaction (M4)

- [x] Merging iterator over several SSTables (newest sequence wins)
- [x] Leveled compaction: L0 to L1, then level overflow to next level
- [x] Drop overwritten entries; drop tombstones only at the bottom level
- [x] Background compaction thread with safe handover of table sets to readers
- [x] Crash-injection hooks at each step; tests reopen and verify
- [x] ThreadSanitizer CI job for compaction tests
- [x] **M4 done-criteria in README all met**

## Week 8 — Benchmark and write-up (M5)

- [x] `lsm_bench`: fill sequential, fill random, overwrite, read-hit, read-miss, mixed
- [x] Per-operation latency capture; report ops/sec, p50, p99
- [x] Print run parameters, compiler, build type, machine info with every run
- [x] Bloom on/off comparison run
- [x] Record write amplification, space amplification, recovery time
- [x] Fill `docs/` with format notes and measured results (real numbers only, with the command used)
- [x] Update README status line and results section
- [x] **M5 done-criteria in README all met**

## After M5 (future work, not scheduled)

- [ ] Networking: server, wire protocol, client
- [ ] Transactions
- [ ] MVCC / snapshot reads (sequence numbers already in the formats)
- [ ] Replication

## Risks to watch

- Crash-safety bugs are easy to write and hard to see; the crash-injection tests are the main defence, so write them as the features land, not at the end.
- Compaction and concurrent readers: keep table sets immutable and swap them atomically.
- Benchmark noise: run several times, report spread, and never compare numbers from different machines.
