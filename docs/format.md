# On-disk formats (as implemented)

All integers are little-endian. `varint` is LEB128 (7 bits per byte, high bit = more). Every
checksum is CRC-32 (IEEE, reflected polynomial `0xEDB88320`, same as zlib), implemented in
`src/crc32.cpp` and tested against known vectors.

## Directory layout

| File | Purpose |
|---|---|
| `NNNNNN.log` | Write-ahead log for one memtable |
| `NNNNNN.sst` | Immutable sorted table |
| `MANIFEST-NNNNNN` | Log of table-set edits |
| `CURRENT` | One line: the name of the live MANIFEST |

File numbers come from one counter (`next_file_id`) recorded in the MANIFEST. On open, any number
seen in the directory raises the counter, so a file created just before a crash is never reused.

## WAL record (`src/wal.cpp`)

```
| crc32 (4) | payload_len (4) | type (1) | seq (8) | varint key_len | key | varint value_len | value |
```

- `type`: 1 = PUT, 2 = DELETE (empty value).
- The CRC covers `payload_len` and the payload.
- Replay stops at the first record that is short (torn tail), fails its CRC, or does not decode.
  The file is cut back to the end of the last good record. Tests cut the log at every offset and
  flip every byte (`tests/wal_test.cpp`).
- Sync policy: `Options::sync_every_write` fsyncs each record before `Put`/`Delete` returns.
  When off, each record is still flushed to the OS, so a process crash loses nothing; a power
  loss can lose the tail.

## SSTable (`src/sstable.cpp`)

```
[data block]* [bloom block] [index block] [footer]
```

Each block is its content followed by a 4-byte CRC of that content.

- Data entry: `varint key_len | key | seq (8) | type (1) | varint value_len | value`. Keys are
  strictly increasing. A block is closed once it reaches `Options::block_bytes` (default 4 KiB).
- Index entry (one per data block): `varint key_len | first_key | varint offset | varint size`.
  A lookup binary-searches the index and reads exactly one data block.
- Bloom block: bit array, then one byte holding the probe count `k`. `k = bits_per_key * 0.69`;
  probes use double hashing of a 64-bit FNV-1a + murmur3-finalizer hash. Empty content means no
  filter (`bloom_bits_per_key = 0`).
- Footer, 48 bytes:

```
| bloom_off (8) | bloom_size (8) | index_off (8) | index_size (8) | format_version (4) | magic (8) | crc32 (4) |
```

  `magic` is `"LSMTABL1"` read as a little-endian `uint64`; the CRC covers the first 44 bytes.
  Opening a table checks the footer CRC, magic, version, that all offsets are in range, and the
  CRCs of the bloom block, the index block and the last data block. Any failure is `Corruption`.

## MANIFEST (`src/manifest.cpp`)

Records use the same framing as the WAL: `crc32 (4) | payload_len (4) | payload`. One record is
one version edit, so a flush (one add) or a compaction (adds and removes) switches atomically.

Edit payload is a sequence of tagged fields:

| Tag | Field | Encoding |
|---|---|---|
| 1 | ADD_TABLE | `varint level, varint file_id, varint file_size, varint len + smallest_key, varint len + largest_key` |
| 2 | REMOVE_TABLE | `varint file_id` |
| 3 | LOG_NUMBER | `varint`: WALs with a smaller number are obsolete |
| 4 | SET_NEXT_FILE_ID | `varint` |
| 5 | LAST_SEQ | `varint` |

On open a fresh MANIFEST is written holding one snapshot edit, fsynced, and then `CURRENT` is
replaced by writing `CURRENT.tmp`, fsyncing it, and renaming it over `CURRENT`. A torn final
record is ignored (its edit never took effect); a damaged record followed by more data is reported
as `Corruption`.

## Crash ordering

| Step | Order | If the process dies here |
|---|---|---|
| Write | WAL append (+fsync) then memtable insert | An unacknowledged write may or may not survive |
| Flush | write table, fsync it, fsync dir, MANIFEST edit (+fsync), then delete old WAL | Before the edit: the table is an orphan, deleted on open, and the WAL replays |
| Compaction | write outputs, fsync, fsync dir, MANIFEST edit (+fsync), then inputs become obsolete | Before the edit: outputs are orphans; after it: inputs are orphans |
| Open | replay WALs into a table, write new MANIFEST, switch CURRENT, delete obsolete files | The old MANIFEST stays live until CURRENT is switched |

Each step has named crash points; `tests/crash_test.cpp` kills a child process at each one and
checks that every acknowledged write is readable after reopening.
