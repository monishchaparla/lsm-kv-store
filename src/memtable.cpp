#include "memtable.h"

namespace lsm {

void MemTable::Add(uint64_t seq, ValueType type, std::string_view key, std::string_view value) {
  if (seq > max_seq_) max_seq_ = seq;
  auto it = map_.find(key);
  if (it == map_.end()) {
    bytes_ += key.size() + value.size() + kPerEntryOverhead;
    map_.emplace(std::string(key), Entry{seq, type, std::string(value)});
    return;
  }
  bytes_ -= it->second.value.size();
  bytes_ += value.size();
  it->second = Entry{seq, type, std::string(value)};
}

const Entry* MemTable::Find(std::string_view key) const {
  auto it = map_.find(key);
  return it == map_.end() ? nullptr : &it->second;
}

}  // namespace lsm
