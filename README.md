Status: M1–M5 implemented. 75 tests pass locally (Windows, GCC 16.2) and in CI on Linux under ASan+UBSan and TSan. Benchmarks are from one machine; see [docs/results.md](docs/results.md).

# lsm-kv-store

A small embedded key-value storage engine in C++20, built on a Log-Structured Merge-tree (LSM-tree): memtable, write-ahead log with CRC32 recovery, sorted on-disk tables with a sparse index and Bloom filters, compaction, a CLI, and a benchmark binary.

All five milestones in [PLAN.md](PLAN.md) are built and tested. Networking, transactions, MVCC and replication are not.

## Build and run

Needs CMake 3.20+ and a C++20 compiler (tested with GCC 16.2 on Windows and Clang on Ubuntu in CI). GoogleTest is downloaded by CMake.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure

build/lsm_cli ./data put hello world
build/lsm_cli ./data get hello
build/lsm_cli ./data del hello
build/lsm_cli ./data scan [start [end]]
build/lsm_cli ./data flush | compact | stats

build/lsm_bench --num=200000 [--value_size=100] [--bloom_bits=10] [--sync=0]
```

Sanitizer builds: `-DLSM_SANITIZE=address,undefined` or `-DLSM_SANITIZE=thread` (Linux/macOS). MinGW has no ASan/TSan runtime; `-DLSM_UBSAN_TRAP=ON` gives UBSan in trap mode there.

## Problem and why it matters

Databases need to accept writes fast and still survive a crash. Updating sorted data on disk in place needs random I/O, which is slow. An LSM-tree turns every write into sequential I/O:

1. Append the write to a log on disk (so a crash cannot lose it).
2. Apply it to a sorted in-memory table.
3. When the table is full, write it out as an immutable sorted file.
4. Merge files in the background so reads stay cheap.

This is the core design behind LevelDB, RocksDB, Cassandra and many other stores. Building one end to end is a direct way to learn durability, crash recovery, on-disk formats, read/write/space trade-offs, and how to measure a storage system honestly.

## Scope

In scope (M1–M5):

- Single process, embedded library, single-key `Put`, `Get`, `Delete`
- Write-ahead log with CRC32 and crash recovery
- Memtable, flush to SSTables, sparse index, Bloom filters
- Leveled compaction in a background thread
- CLI and a benchmark binary

Out of scope for now (future work, not promised):

- Networking (a server and wire protocol)
- Transactions
- MVCC and snapshot reads
- Replication

Sequence numbers are written into the formats from day one so that MVCC can be added later without a format break.

## Architecture

```mermaid
flowchart LR
    C["CLI / benchmark"] --> API["DB API<br/>Put · Get · Delete"]
    API -->|"1. append + fsync policy"| WAL[("Write-ahead log<br/>CRC32 per record")]
    API -->|"2. insert"| MT["Memtable<br/>sorted, in memory"]
    MT -->|"when full"| IMM["Immutable memtable"]
    IMM -->|"flush"| L0["Level 0<br/>SSTables (may overlap)"]
    L0 -->|"compaction"| L1["Level 1..N<br/>SSTables (non-overlapping)"]
    MAN[("MANIFEST<br/>live table set")] -.records.-> L0
    MAN -.records.-> L1
    API -. "Get: newest to oldest" .-> MT
    API -.-> IMM
    API -.-> BF{"Bloom filter<br/>per SSTable"}
    BF -.-> IDX["Sparse index<br/>then one block read"]
```

Write path: WAL append, then memtable insert. When the memtable reaches its size limit it becomes immutable, a new memtable and WAL take over, and the immutable one is flushed to a Level 0 SSTable. The MANIFEST is updated, then the old WAL is deleted.

Read path: memtable, immutable memtable, then SSTables from newest to oldest. Each SSTable is first checked against its Bloom filter, then the sparse index narrows the lookup to one block. The first hit wins. A tombstone is a hit that means "deleted".

Recovery: on open, read the MANIFEST to find live SSTables, then replay any WAL into a fresh memtable. Replay stops at the first record that is torn or fails its CRC, and the file is truncated there.

Compaction: a background thread merges Level 0 into Level 1 and pushes overflow down levels, dropping overwritten values and, at the bottom level, tombstones.

## File formats

All integers little-endian. Lengths use varint unless noted. Summary below; the exact layouts as implemented, and the crash ordering of each step, are in [docs/format.md](docs/format.md).

**WAL record**

```
| crc32 (4) | payload_len (4) | type (1) | seq (8) | key_len | key | value_len | value |
```

- `type`: `PUT` or `DELETE` (delete has no value).
- CRC32 covers everything after the CRC field (`payload_len` onward).
- A record that is short, or whose CRC does not match, ends recovery.

**SSTable file**

```
[ data block 0 ] [ data block 1 ] ... [ data block N ]
[ bloom filter block ]
[ sparse index block ]
[ footer ]
```

- Data block: sorted entries `key_len | key | seq | type | value_len | value`, plus a block CRC32.
- Sparse index: one entry per data block, `first_key -> (offset, size)`. Binary search picks the block.
- Bloom filter block: bit array plus hash count. False positives are possible, false negatives are not.
- Footer (fixed size): offsets and sizes of the bloom and index blocks, format version, magic number, footer CRC32.

**MANIFEST**

An append-only log of edits: `ADD_TABLE(level, file_id, file_size, smallest_key, largest_key)`, `REMOVE_TABLE(file_id)`, `SET_NEXT_FILE_ID`, plus `LOG_NUMBER` and `LAST_SEQ`. One record per edit, each with a CRC32, so a compaction's adds and removes switch atomically. A `CURRENT` file names the active MANIFEST; it is replaced by writing `CURRENT.tmp`, fsyncing it and renaming it into place.

## Tech stack

| Area | Choice |
|---|---|
| Language | C++20 |
| Build | CMake |
| Tests | GoogleTest |
| CI | GitHub Actions: build and test on Linux with AddressSanitizer and UndefinedBehaviorSanitizer; ThreadSanitizer job for the compaction thread |
| Checksums | CRC32 (own small implementation, tested against known vectors) |
| Dependencies | None at runtime beyond the standard library |

## Milestones

| # | Milestone | Done when |
|---|---|---|
| M1 | Memtable + WAL + recovery + CLI | `put`, `get`, `del` work from the CLI. Killing the process mid-write and reopening restores every acknowledged write. A WAL with a flipped byte or torn tail is detected by CRC and recovery stops cleanly at that record. Unit tests pass under ASan/UBSan in CI. |
| M2 | SSTables + sparse index + MANIFEST | A full memtable flushes to an SSTable. `get` reads through the sparse index. Reopening the DB finds all flushed tables via MANIFEST. A corrupted block or footer is reported, not read as data. |
| M3 | Bloom filters + merged read path + tombstones | Reads search memtable and tables newest to oldest. Deletes hide older values across tables. Bloom filters skip tables that cannot hold the key, verified by a counter in tests. A model-check test against `std::map` agrees on random operation sequences. |
| M4 | Compaction | Background leveled compaction keeps Level 0 bounded, removes overwritten data and tombstones at the bottom level, and is safe against a crash at any step (tests inject a crash between each step). TSan job is clean. |
| M5 | Benchmark binary + docs | Benchmark reports ops/sec and p50/p99 latency for fill, overwrite, read-hit, read-miss and mixed workloads, with run parameters and machine info printed. README results section filled with real, reproducible numbers and the command that produced them. |

## Results

Measured 2026-12-04 on one Windows desktop (AMD64 Family 25 Model 80, 12 threads), GCC 16.2 `Release`, 200,000 keys, 19-byte keys, 100-byte values, single thread, `sync_every_write=false`. Median of 3 runs of `lsm_bench --num=200000`. Full tables, ranges and caveats: [docs/results.md](docs/results.md).

| Workload | ops/sec | p50 µs | p99 µs |
|---|---|---|---|
| fillseq | 32,332 | 24.7 | 127.0 |
| fillrandom | 33,581 | 25.1 | 109.4 |
| overwrite | 29,366 | 25.8 | 138.2 |
| readhit | 18,663 | 45.4 | 213.8 |
| readmiss | 262,349 | 2.0 | 51.9 |
| mixed 50/50 | 25,102 | 32.8 | 139.5 |

- **Bloom filters:** a missing key falls inside 3.55 tables on average. With filters (10 bits/key) it reads 0.030 data blocks per lookup; without them, 3.552. Read-miss throughput: 262,349 vs 13,346 ops/s.
- **Write amplification** (WAL + SST bytes / user bytes) after 400,000 puts and compaction: 4.00. **Space amplification** (live SST bytes / live key+value bytes): 1.67.
- **Recovery:** reopening with a 1 / 4 / 16 MiB WAL took 58–92 / 134–199 / 483–665 ms.
- **Correctness:** model check against `std::map` agrees for 10 seeds (3,000 random ops each, with random flush, reopen and compaction). Crash injection passes at 19 named points. CI is clean under ASan+UBSan and TSan.

## Interview talking points

- Why LSM-trees trade read cost for write throughput, and how Bloom filters and compaction pull read cost back down.
- What `fsync` guarantees, what happens without it, and the durability versus throughput choice behind a sync policy.
- How a CRC32 per WAL record separates a torn tail write (safe to drop) from corruption in the middle of the log (must be reported).
- Why SSTables are immutable and how that simplifies concurrent reads and crash recovery.
- Sparse index versus dense index: memory used versus extra bytes read per lookup.
- Why tombstones exist, and why they can only be dropped at the bottom level.
- Leveled versus size-tiered compaction: write amplification, read amplification, space amplification.
- How the MANIFEST gives atomic switch-over between old and new table sets.
- How sequence numbers set up MVCC, and what would be needed for transactions, replication and a network layer.
- What the tests caught during the build: the sanitizer, model-check and crash-injection suites all passed on their first CI run, so no engine bug was found by them yet; the failures that did occur were in test code (a Bloom-counter test probing a key outside one table's range) and the build setup (missing `enable_testing()`, a test helper not linked).

## How it is tested

- **Unit tests (GoogleTest):** CRC32 known vectors, varint encode/decode, WAL write/read, SSTable writer/reader, Bloom filter (no false negatives, measured false-positive rate), sparse index lookup.
- **Corruption tests:** flip a byte, truncate at every offset in WAL and SSTable files, expect a clean error or clean recovery, never a crash or silent bad read.
- **Crash-injection tests:** a child process (`lsm_crash_helper`) runs a workload and exits immediately (`_Exit`, no flush) at a named point: mid-WAL-append, after WAL before memtable, mid-flush, before/after MANIFEST update, mid-compaction, mid-MANIFEST-append, before the `CURRENT` switch. The test reopens the database and checks every acknowledged write.
- **Model-based randomized test:** run the same random `Put/Get/Delete` sequence against the engine and `std::map`, with random reopen and compaction events, and compare.
- **Sanitizers in CI:** ASan + UBSan on every push; TSan on the compaction tests.
- **Benchmarks:** separate binary, not part of the test run; results are recorded, never asserted.

## Repository layout

```
include/lsm/      public headers
src/              wal, memtable, sstable, bloom, manifest, iterator, db (flush + compaction)
tools/            lsm_cli, lsm_bench
tests/            GoogleTest suites
docs/             format notes, benchmark results
site/             static project page
```

## License

Not chosen yet. All rights reserved until a license file is added.
