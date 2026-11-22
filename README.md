Status: Planned — implementation not started yet.

# lsm-kv-store

A small embedded key-value storage engine in C++20, built on a Log-Structured Merge-tree (LSM-tree): memtable, write-ahead log with CRC32 recovery, sorted on-disk tables with a sparse index and Bloom filters, compaction, a CLI, and a benchmark binary.

This repository currently holds the **plan only**. No engine code exists yet. Everything below describes what will be built and how it will be judged. See [PLAN.md](PLAN.md) for the week-by-week task list.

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

## File formats (planned)

All integers little-endian. Lengths use varint unless noted. These are design intentions and may change during M1–M2; changes will be written into this section.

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

An append-only log of edits: `ADD_TABLE(level, file_id, smallest_key, largest_key)`, `REMOVE_TABLE(file_id)`, `SET_NEXT_FILE_ID`. Each record has a CRC32. A `CURRENT` file names the active MANIFEST. A new MANIFEST is written to a temp file and renamed into place.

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

## Success metrics (to be measured later)

No results exist yet and none are claimed. The following will be measured on the finished engine and published with the exact command, hardware and compiler used:

- **Correctness:** model-check test against `std::map` passes for many random seeds. Crash-injection tests pass at every injected step. Zero ASan/UBSan/TSan findings in CI.
- **Throughput:** ops/sec for sequential write, random write, random read (hit), random read (miss), and a mixed read/write workload.
- **Latency:** p50 and p99 per operation type, measured per operation, not averaged.
- **Bloom filter effect:** read-miss throughput and table reads per miss, with filters on versus off.
- **Write amplification and space amplification:** bytes written to disk divided by bytes written by the user; on-disk size divided by live data size.
- **Recovery time:** time to reopen as a function of WAL size.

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
- What the sanitizers caught, and what the model-check and crash-injection tests caught (to be filled in during the build).

## How it will be tested

- **Unit tests (GoogleTest):** CRC32 known vectors, varint encode/decode, WAL write/read, SSTable writer/reader, Bloom filter (no false negatives, measured false-positive rate), sparse index lookup.
- **Corruption tests:** flip a byte, truncate at every offset in WAL and SSTable files, expect a clean error or clean recovery, never a crash or silent bad read.
- **Crash-injection tests:** a test hook aborts the process (or fails a write) at named points: mid-WAL-append, after WAL before memtable, mid-flush, before/after MANIFEST update, mid-compaction. Reopen and verify against the expected state.
- **Model-based randomized test:** run the same random `Put/Get/Delete` sequence against the engine and `std::map`, with random reopen and compaction events, and compare.
- **Sanitizers in CI:** ASan + UBSan on every push; TSan on the compaction tests.
- **Benchmarks:** separate binary, not part of the test run; results are recorded, never asserted.

## Repository layout (planned)

```
include/lsm/      public headers
src/              wal, memtable, sstable, bloom, manifest, compaction, db
tools/            lsm_cli, lsm_bench
tests/            GoogleTest suites
docs/             format notes, benchmark results
site/             static plan page
```

## License

To be added when implementation starts.
