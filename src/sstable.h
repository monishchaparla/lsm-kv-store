#pragma once

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "iterator.h"
#include "lsm/status.h"
#include "memtable.h"

namespace lsm {

// SSTable file layout (all integers little-endian):
//   [data block]* [bloom block] [index block] [footer]
// Every block is its content followed by a crc32 of that content.
//   data entry:  varint key_len | key | seq (8) | type (1) | varint value_len | value
//   index entry: varint key_len | first_key | varint offset | varint size   (size includes crc)
//   bloom:       see bloom.h (empty content when filters are off)
//   footer (48): bloom_off (8) | bloom_size (8) | index_off (8) | index_size (8) |
//                format_version (4) | magic (8) | crc32 of the previous 44 bytes (4)
constexpr uint64_t kTableMagic = 0x4c534d5441424c31ull;  // "LSMTABL1"
constexpr uint32_t kTableFormatVersion = 1;
constexpr size_t kFooterBytes = 48;

struct TableMeta {
  uint64_t id = 0;
  uint64_t file_size = 0;
  std::string smallest;
  std::string largest;
};

// Counters shared by all tables of one DB; read by tests and the benchmark.
struct ReadCounters {
  std::atomic<uint64_t> bloom_skips{0};  // lookups answered "absent" by a Bloom filter
  std::atomic<uint64_t> block_reads{0};  // data blocks read from disk by point lookups
};

class TableBuilder {
 public:
  TableBuilder(std::string path, size_t block_bytes, int bloom_bits_per_key);
  ~TableBuilder();  // abandons (closes and deletes) an unfinished file
  TableBuilder(const TableBuilder&) = delete;
  TableBuilder& operator=(const TableBuilder&) = delete;

  Status Open();
  // Keys must be strictly increasing.
  Status Add(std::string_view key, uint64_t seq, ValueType type, std::string_view value);
  // Writes bloom, index and footer, fsyncs and closes the file.
  Status Finish();
  uint64_t FileSize() const { return offset_ + pending_.size(); }
  uint64_t Entries() const { return entries_; }
  const std::string& smallest() const { return smallest_; }
  const std::string& largest() const { return largest_; }

 private:
  Status FlushBlock();
  Status WriteRaw(const std::string& data);

  std::string path_;
  size_t block_bytes_;
  int bloom_bits_;
  std::FILE* f_ = nullptr;
  bool finished_ = false;
  uint64_t offset_ = 0;
  uint64_t entries_ = 0;
  std::string pending_;          // current data block content
  std::string pending_first_;    // first key of the current block
  std::string index_;            // encoded index entries
  std::vector<uint64_t> hashes_;
  std::string smallest_, largest_;
};

// An open, immutable SSTable. Safe for concurrent reads.
class Table {
 public:
  // Verifies the footer, index and bloom blocks; any mismatch is reported as Corruption.
  static Status Open(const std::string& path, uint64_t id, ReadCounters* counters,
                     std::shared_ptr<Table>* out);
  ~Table();
  Table(const Table&) = delete;
  Table& operator=(const Table&) = delete;

  // found=false when the key is not in this table. A tombstone is found with type kDelete.
  Status Get(std::string_view key, bool* found, Entry* entry);
  std::unique_ptr<Iterator> NewIterator();

  const TableMeta& meta() const { return meta_; }
  // The file is deleted when the last reference goes away (it may still be open for reads).
  void MarkObsolete() { obsolete_ = true; }

 private:
  friend class TableIterator;
  struct IndexEntry {
    std::string first_key;
    uint64_t offset;
    uint64_t size;
  };
  Table(std::string path, std::FILE* f, ReadCounters* counters)
      : path_(std::move(path)), f_(f), counters_(counters) {}
  Status ReadAt(uint64_t offset, uint64_t n, std::string* out);
  // Reads a block and checks its crc; *content excludes the crc.
  Status ReadBlock(uint64_t offset, uint64_t size, std::string* content);

  std::string path_;
  std::FILE* f_;
  std::mutex file_mu_;  // guards the FILE position
  ReadCounters* counters_;
  TableMeta meta_;
  std::vector<IndexEntry> index_;
  std::string bloom_;
  std::atomic<bool> obsolete_{false};
  std::weak_ptr<Table> self_;  // lets NewIterator keep the table alive
};

// Parses one data block's entries. Returns false on malformed content.
struct BlockEntry {
  std::string_view key;
  uint64_t seq;
  ValueType type;
  std::string_view value;
};
bool ParseBlock(std::string_view content, std::vector<BlockEntry>* out);

}  // namespace lsm
