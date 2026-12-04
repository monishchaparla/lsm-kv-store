#pragma once

#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

#include "lsm/status.h"
#include "memtable.h"

namespace lsm {

// WAL record layout (all little-endian):
//   crc32 (4) | payload_len (4) | type (1) | seq (8) | varint key_len | key | varint val_len | val
// The CRC covers payload_len and the payload. A DELETE record carries an empty value.
constexpr size_t kWalHeaderBytes = 8;

class WalWriter {
 public:
  // Opens (creating if needed) for append.
  static Status Open(const std::string& path, bool sync_every_write,
                     std::unique_ptr<WalWriter>* out);
  ~WalWriter();
  WalWriter(const WalWriter&) = delete;
  WalWriter& operator=(const WalWriter&) = delete;

  // When sync_every_write is set, the record is on the device before this returns.
  Status Append(ValueType type, uint64_t seq, std::string_view key, std::string_view value);
  Status Sync();
  uint64_t BytesWritten() const { return bytes_written_; }

 private:
  WalWriter(std::FILE* f, std::string path, bool sync)
      : f_(f), path_(std::move(path)), sync_(sync) {}
  std::FILE* f_;
  std::string path_;
  bool sync_;
  uint64_t bytes_written_ = 0;
};

struct WalRecord {
  ValueType type;
  uint64_t seq;
  std::string_view key;
  std::string_view value;
};

struct WalReadResult {
  uint64_t records = 0;
  uint64_t good_bytes = 0;  // offset just past the last good record
  uint64_t file_bytes = 0;
  std::string stop_reason;  // empty when the file ended cleanly on a record boundary
};

// Calls fn for each record in order. Stops at the first record that is short (torn tail) or fails
// its CRC or decoding; everything before it is delivered. With truncate set, the file is cut back
// to good_bytes so later appends follow the last good record. A bad record is not an error status:
// the caller learns of it through result->stop_reason.
Status ReadWal(const std::string& path, bool truncate,
               const std::function<void(const WalRecord&)>& fn, WalReadResult* result);

}  // namespace lsm
