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
};

struct Stats {
  uint64_t user_bytes_written = 0;  // key + value bytes passed to Put/Delete
  uint64_t wal_bytes_written = 0;
};

class DB {
 public:
  // Opens or creates the database in `dir`, recovering from the WAL.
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
  virtual Stats GetStats() = 0;
};

}  // namespace lsm
