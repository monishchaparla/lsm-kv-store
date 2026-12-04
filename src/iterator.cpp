#include "iterator.h"

namespace lsm {
namespace {

class MemTableIterator final : public Iterator {
 public:
  explicit MemTableIterator(const MemTable::Map* map) : map_(map), it_(map->end()) {}
  bool Valid() const override { return it_ != map_->end(); }
  void SeekToFirst() override { it_ = map_->begin(); }
  void Seek(std::string_view target) override { it_ = map_->lower_bound(target); }
  void Next() override { ++it_; }
  std::string_view key() const override { return it_->first; }
  uint64_t seq() const override { return it_->second.seq; }
  ValueType type() const override { return it_->second.type; }
  std::string_view value() const override { return it_->second.value; }
  Status status() const override { return Status::OK(); }

 private:
  const MemTable::Map* map_;
  MemTable::Map::const_iterator it_;
};

// Linear scan over children to pick the smallest: the engine merges a handful of sources.
// shortcut: O(children) per step, switch to a heap if merges ever span many tables.
class MergingIterator final : public Iterator {
 public:
  explicit MergingIterator(std::vector<std::unique_ptr<Iterator>> children)
      : children_(std::move(children)) {}

  bool Valid() const override { return current_ != nullptr; }
  void SeekToFirst() override {
    for (auto& c : children_) c->SeekToFirst();
    FindSmallest();
  }
  void Seek(std::string_view target) override {
    for (auto& c : children_) c->Seek(target);
    FindSmallest();
  }
  void Next() override {
    current_->Next();
    FindSmallest();
  }
  std::string_view key() const override { return current_->key(); }
  uint64_t seq() const override { return current_->seq(); }
  ValueType type() const override { return current_->type(); }
  std::string_view value() const override { return current_->value(); }
  Status status() const override {
    for (const auto& c : children_) {
      if (!c->status().ok()) return c->status();
    }
    return Status::OK();
  }

 private:
  void FindSmallest() {
    current_ = nullptr;
    for (auto& c : children_) {
      if (!c->status().ok()) {
        current_ = nullptr;  // stop on the first error; status() reports it
        return;
      }
      if (!c->Valid()) continue;
      if (current_ == nullptr || c->key() < current_->key() ||
          (c->key() == current_->key() && c->seq() > current_->seq())) {
        current_ = c.get();
      }
    }
  }

  std::vector<std::unique_ptr<Iterator>> children_;
  Iterator* current_ = nullptr;
};

}  // namespace

std::unique_ptr<Iterator> NewMemTableIterator(const MemTable::Map* map) {
  return std::make_unique<MemTableIterator>(map);
}

std::unique_ptr<Iterator> NewMergingIterator(std::vector<std::unique_ptr<Iterator>> children) {
  return std::make_unique<MergingIterator>(std::move(children));
}

}  // namespace lsm
