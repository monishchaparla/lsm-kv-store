#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "lsm/status.h"

namespace lsm {

struct Options {
  // true: every Put/Delete is fsynced to the WAL before it returns (survives power loss).
  // false: the record is flushed to the OS but not fsynced (survives a process crash only).
  bool sync_every_write = true;
  // Memtable size that triggers a switch to a new memtable and a flush to Level 0.
  size_t memtable_bytes = 4 << 20;
  // Target size of an SSTable data block.
  size_t block_bytes = 4096;
  // Bloom filter bits per key in new SSTables; 0 writes no filter.
  int bloom_bits_per_key = 10;
  // Level 0 table count that triggers a compaction into Level 1.
  int l0_compaction_trigger = 4;
  // Level 0 table count at which writes wait for compaction (background compaction only).
  int l0_stop_writes = 12;
  // Size limit of Level 1; each deeper level may hold level_multiplier times more.
  uint64_t level1_bytes = 10ull << 20;
  int level_multiplier = 10;
  int num_levels = 4;
  // Compaction output files are cut at about this size.
  uint64_t target_file_bytes = 2ull << 20;
  // false: compactions run only through CompactAll() / WaitForCompactions().
  bool background_compaction = true;
};

struct Stats {
  uint64_t user_bytes_written = 0;  // key + value bytes passed to Put/Delete
  uint64_t wal_bytes_written = 0;   // since open
  uint64_t sst_bytes_written = 0;   // by flushes and compactions, since open
  uint64_t flushes = 0;
  uint64_t compactions = 0;
  uint64_t table_probes = 0;        // SSTables consulted by Get (key inside the table's range)
  uint64_t bloom_skips = 0;         // of those, answered "absent" by the Bloom filter
  uint64_t block_reads = 0;         // data blocks read by Get
  uint64_t live_sst_bytes = 0;      // current on-disk size of all live tables
  std::vector<int> tables_per_level;
};

class DB {
 public:
  // Opens or creates the database in `dir`: loads the table set from the MANIFEST, then replays
  // any WAL. Only one DB object may have a directory open at a time.
  static Status Open(const Options& options, const std::string& dir, std::unique_ptr<DB>* db);

  virtual ~DB() = default;
  virtual Status Put(std::string_view key, std::string_view value) = 0;
  virtual Status Delete(std::string_view key) = 0;
  // NotFound if the key is absent or deleted.
  virtual Status Get(std::string_view key, std::string* value) = 0;
  // Visits live keys in [start, end) in order; an empty end means no upper bound.
  // fn returns false to stop early.
  virtual Status Scan(
      std::string_view start, std::string_view end,
      const std::function<bool(std::string_view key, std::string_view value)>& fn) = 0;
  // Writes the memtable to a Level 0 table and waits until that is durable.
  virtual Status Flush() = 0;
  // Flushes, then runs compactions until no level is over its limit.
  virtual Status WaitForCompactions() = 0;
  // Flushes, then merges every table into the bottom level (drops all overwritten data and
  // tombstones).
  virtual Status CompactAll() = 0;
  virtual Stats GetStats() = 0;
};

}  // namespace lsm
