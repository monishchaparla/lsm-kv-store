#pragma once

#include <cstdint>
#include <memory>
#include <string_view>
#include <vector>

#include "lsm/status.h"
#include "memtable.h"

namespace lsm {

// Forward iterator over internal entries (key, seq, type, value) in key order. Within one source
// each key appears once. Views returned by key()/value() stay valid until the next move.
class Iterator {
 public:
  virtual ~Iterator() = default;
  virtual bool Valid() const = 0;
  virtual void SeekToFirst() = 0;
  // Positions at the first entry with key >= target.
  virtual void Seek(std::string_view target) = 0;
  virtual void Next() = 0;
  virtual std::string_view key() const = 0;
  virtual uint64_t seq() const = 0;
  virtual ValueType type() const = 0;
  virtual std::string_view value() const = 0;
  // Non-OK if the source hit corruption or an I/O error; Valid() is then false.
  virtual Status status() const = 0;
};

// Iterates a MemTable map. The map must outlive the iterator and must not change meanwhile.
std::unique_ptr<Iterator> NewMemTableIterator(const MemTable::Map* map);

// Merges children in key order; for equal keys the highest seq comes first. Duplicates are kept,
// so callers that want one version per key skip repeats.
std::unique_ptr<Iterator> NewMergingIterator(std::vector<std::unique_ptr<Iterator>> children);

}  // namespace lsm
