#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <string_view>

namespace lsm {

enum class ValueType : uint8_t { kPut = 1, kDelete = 2 };

struct Entry {
  uint64_t seq = 0;
  ValueType type = ValueType::kPut;
  std::string value;  // empty for kDelete
};

// Sorted in-memory table. Holds only the newest entry per key: the engine has no snapshots, so
// older versions are never readable once overwritten. Not thread-safe; DBImpl guards it.
class MemTable {
 public:
  using Map = std::map<std::string, Entry, std::less<>>;

  void Add(uint64_t seq, ValueType type, std::string_view key, std::string_view value);
  // Newest entry for key (a tombstone counts as found), or nullptr.
  const Entry* Find(std::string_view key) const;

  size_t ApproximateBytes() const { return bytes_; }
  size_t Count() const { return map_.size(); }
  bool Empty() const { return map_.empty(); }
  uint64_t MaxSeq() const { return max_seq_; }
  // Ordered iteration, smallest key first.
  const Map& entries() const { return map_; }

 private:
  static constexpr size_t kPerEntryOverhead = 32;
  Map map_;
  size_t bytes_ = 0;
  uint64_t max_seq_ = 0;
};

}  // namespace lsm
