#include "sstable.h"

#include <algorithm>
#include <filesystem>
#include <system_error>

#include "bloom.h"
#include "coding.h"
#include "crc32.h"
#include "file_util.h"

namespace lsm {
namespace {

int Seek64(std::FILE* f, uint64_t off, int whence) {
#ifdef _WIN32
  return _fseeki64(f, static_cast<long long>(off), whence);
#else
  return fseeko(f, static_cast<off_t>(off), whence);
#endif
}

int64_t Tell64(std::FILE* f) {
#ifdef _WIN32
  return _ftelli64(f);
#else
  return ftello(f);
#endif
}

void AppendBlockCrc(std::string* block) { PutFixed32(block, Crc32(*block)); }

}  // namespace

bool ParseBlock(std::string_view in, std::vector<BlockEntry>* out) {
  out->clear();
  while (!in.empty()) {
    BlockEntry e{};
    uint64_t seq = 0;
    if (!GetLengthPrefixed(&in, &e.key) || !GetFixed64(&in, &seq) || in.empty()) return false;
    auto t = static_cast<uint8_t>(in[0]);
    in.remove_prefix(1);
    if (t != 1 && t != 2) return false;
    if (!GetLengthPrefixed(&in, &e.value)) return false;
    e.seq = seq;
    e.type = static_cast<ValueType>(t);
    if (!out->empty() && !(out->back().key < e.key)) return false;  // must be sorted, unique
    out->push_back(e);
  }
  return true;
}

// ---------------------------------------------------------------- TableBuilder

TableBuilder::TableBuilder(std::string path, size_t block_bytes, int bloom_bits_per_key)
    : path_(std::move(path)), block_bytes_(block_bytes), bloom_bits_(bloom_bits_per_key) {}

TableBuilder::~TableBuilder() {
  if (f_ != nullptr) std::fclose(f_);
  if (!finished_) {
    std::error_code ec;
    std::filesystem::remove(path_, ec);
  }
}

Status TableBuilder::Open() {
  f_ = std::fopen(path_.c_str(), "wb");
  return f_ ? Status::OK() : Status::IOError("create " + path_);
}

Status TableBuilder::WriteRaw(const std::string& data) {
  if (std::fwrite(data.data(), 1, data.size(), f_) != data.size()) {
    return Status::IOError("write " + path_);
  }
  offset_ += data.size();
  return Status::OK();
}

Status TableBuilder::Add(std::string_view key, uint64_t seq, ValueType type,
                         std::string_view value) {
  if (entries_ > 0 && !(largest_ < key)) {
    return Status::InvalidArgument("table keys out of order");
  }
  if (entries_ == 0) smallest_ = key;
  largest_ = key;
  if (pending_.empty()) pending_first_ = key;
  PutLengthPrefixed(&pending_, key);
  PutFixed64(&pending_, seq);
  pending_.push_back(static_cast<char>(type));
  PutLengthPrefixed(&pending_, value);
  hashes_.push_back(BloomHash(key));
  ++entries_;
  if (pending_.size() >= block_bytes_) return FlushBlock();
  return Status::OK();
}

Status TableBuilder::FlushBlock() {
  if (pending_.empty()) return Status::OK();
  AppendBlockCrc(&pending_);
  PutLengthPrefixed(&index_, pending_first_);
  PutVarint64(&index_, offset_);
  PutVarint64(&index_, pending_.size());
  Status s = WriteRaw(pending_);
  pending_.clear();
  return s;
}

Status TableBuilder::Finish() {
  if (entries_ == 0) return Status::InvalidArgument("empty table");
  Status s = FlushBlock();
  if (!s.ok()) return s;

  std::string bloom = BuildBloomFilter(hashes_, bloom_bits_);
  AppendBlockCrc(&bloom);
  uint64_t bloom_off = offset_;
  s = WriteRaw(bloom);
  if (!s.ok()) return s;

  AppendBlockCrc(&index_);
  uint64_t index_off = offset_;
  s = WriteRaw(index_);
  if (!s.ok()) return s;

  std::string footer;
  PutFixed64(&footer, bloom_off);
  PutFixed64(&footer, bloom.size());
  PutFixed64(&footer, index_off);
  PutFixed64(&footer, index_.size());
  PutFixed32(&footer, kTableFormatVersion);
  PutFixed64(&footer, kTableMagic);
  PutFixed32(&footer, Crc32(footer));
  s = WriteRaw(footer);
  if (!s.ok()) return s;

  s = SyncFile(f_, path_);
  if (!s.ok()) return s;
  int rc = std::fclose(f_);
  f_ = nullptr;
  if (rc != 0) return Status::IOError("close " + path_);
  finished_ = true;
  return Status::OK();
}

// ---------------------------------------------------------------- Table

Table::~Table() {
  std::fclose(f_);
  if (obsolete_) {
    std::error_code ec;
    std::filesystem::remove(path_, ec);
  }
}

Status Table::ReadAt(uint64_t offset, uint64_t n, std::string* out) {
  std::lock_guard l(file_mu_);
  out->resize(static_cast<size_t>(n));
  if (Seek64(f_, offset, SEEK_SET) != 0 || std::fread(out->data(), 1, out->size(), f_) != n) {
    return Status::IOError("read " + path_);
  }
  return Status::OK();
}

Status Table::ReadBlock(uint64_t offset, uint64_t size, std::string* content) {
  if (size < 4 || offset + size > meta_.file_size) {
    return Status::Corruption("block out of range in " + path_);
  }
  Status s = ReadAt(offset, size, content);
  if (!s.ok()) return s;
  uint32_t stored = DecodeFixed32(content->data() + size - 4);
  content->resize(static_cast<size_t>(size - 4));
  if (Crc32(*content) != stored) return Status::Corruption("block crc mismatch in " + path_);
  return Status::OK();
}

Status Table::Open(const std::string& path, uint64_t id, ReadCounters* counters,
                   std::shared_ptr<Table>* out) {
  std::FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) return Status::IOError("open " + path);
  std::shared_ptr<Table> t(new Table(path, f, counters));
  t->self_ = t;
  if (Seek64(f, 0, SEEK_END) != 0) return Status::IOError("seek " + path);
  int64_t size = Tell64(f);
  if (size < 0) return Status::IOError("tell " + path);
  t->meta_.id = id;
  t->meta_.file_size = static_cast<uint64_t>(size);
  if (t->meta_.file_size < kFooterBytes) return Status::Corruption("file too short: " + path);

  std::string footer;
  Status s = t->ReadAt(t->meta_.file_size - kFooterBytes, kFooterBytes, &footer);
  if (!s.ok()) return s;
  if (Crc32(footer.data(), kFooterBytes - 4) != DecodeFixed32(footer.data() + kFooterBytes - 4)) {
    return Status::Corruption("footer crc mismatch in " + path);
  }
  if (DecodeFixed64(footer.data() + 36) != kTableMagic) {
    return Status::Corruption("bad magic in " + path);
  }
  if (DecodeFixed32(footer.data() + 32) != kTableFormatVersion) {
    return Status::Corruption("unsupported table version in " + path);
  }
  uint64_t bloom_off = DecodeFixed64(footer.data());
  uint64_t bloom_size = DecodeFixed64(footer.data() + 8);
  uint64_t index_off = DecodeFixed64(footer.data() + 16);
  uint64_t index_size = DecodeFixed64(footer.data() + 24);
  uint64_t body = t->meta_.file_size - kFooterBytes;
  if (bloom_off > body || bloom_size > body - bloom_off || index_off > body ||
      index_size > body - index_off) {
    return Status::Corruption("footer offsets out of range in " + path);
  }

  s = t->ReadBlock(bloom_off, bloom_size, &t->bloom_);
  if (!s.ok()) return s;

  std::string index;
  s = t->ReadBlock(index_off, index_size, &index);
  if (!s.ok()) return s;
  std::string_view in = index;
  while (!in.empty()) {
    IndexEntry e;
    std::string_view k;
    if (!GetLengthPrefixed(&in, &k) || !GetVarint64(&in, &e.offset) ||
        !GetVarint64(&in, &e.size)) {
      return Status::Corruption("malformed index in " + path);
    }
    e.first_key = k;
    t->index_.push_back(std::move(e));
  }
  if (t->index_.empty()) return Status::Corruption("empty index in " + path);

  // Read the last block to learn the largest key; this also proves the data region is readable.
  std::string last;
  s = t->ReadBlock(t->index_.back().offset, t->index_.back().size, &last);
  if (!s.ok()) return s;
  std::vector<BlockEntry> entries;
  if (!ParseBlock(last, &entries) || entries.empty()) {
    return Status::Corruption("malformed data block in " + path);
  }
  t->meta_.smallest = t->index_.front().first_key;
  t->meta_.largest = entries.back().key;
  *out = std::move(t);
  return Status::OK();
}

Status Table::Get(std::string_view key, bool* found, Entry* entry) {
  *found = false;
  if (!BloomMayContain(bloom_, BloomHash(key))) {
    counters_->bloom_skips.fetch_add(1, std::memory_order_relaxed);
    return Status::OK();
  }
  auto it = std::upper_bound(index_.begin(), index_.end(), key,
                             [](std::string_view k, const IndexEntry& e) { return k < e.first_key; });
  if (it == index_.begin()) return Status::OK();
  --it;
  std::string block;
  counters_->block_reads.fetch_add(1, std::memory_order_relaxed);
  Status s = ReadBlock(it->offset, it->size, &block);
  if (!s.ok()) return s;
  std::vector<BlockEntry> entries;
  if (!ParseBlock(block, &entries)) return Status::Corruption("malformed data block in " + path_);
  auto e = std::lower_bound(entries.begin(), entries.end(), key,
                            [](const BlockEntry& b, std::string_view k) { return b.key < k; });
  if (e == entries.end() || e->key != key) return Status::OK();
  *found = true;
  entry->seq = e->seq;
  entry->type = e->type;
  entry->value = e->value;
  return Status::OK();
}

// ---------------------------------------------------------------- TableIterator

class TableIterator final : public Iterator {
 public:
  explicit TableIterator(std::shared_ptr<Table> t) : t_(std::move(t)) {}

  bool Valid() const override { return status_.ok() && pos_ < entries_.size(); }
  void SeekToFirst() override {
    LoadBlock(0);
    SkipEmpty();
  }
  void Seek(std::string_view target) override {
    auto& idx = t_->index_;
    auto it = std::upper_bound(idx.begin(), idx.end(), target,
                               [](std::string_view k, const Table::IndexEntry& e) {
                                 return k < e.first_key;
                               });
    size_t b = it == idx.begin() ? 0 : static_cast<size_t>(it - idx.begin()) - 1;
    LoadBlock(b);
    if (!status_.ok()) return;
    auto e = std::lower_bound(entries_.begin(), entries_.end(), target,
                              [](const BlockEntry& x, std::string_view k) { return x.key < k; });
    pos_ = static_cast<size_t>(e - entries_.begin());
    SkipEmpty();
  }
  void Next() override {
    ++pos_;
    SkipEmpty();
  }
  std::string_view key() const override { return entries_[pos_].key; }
  uint64_t seq() const override { return entries_[pos_].seq; }
  ValueType type() const override { return entries_[pos_].type; }
  std::string_view value() const override { return entries_[pos_].value; }
  Status status() const override { return status_; }

 private:
  void LoadBlock(size_t b) {
    block_idx_ = b;
    pos_ = 0;
    entries_.clear();
    if (b >= t_->index_.size()) return;
    status_ = t_->ReadBlock(t_->index_[b].offset, t_->index_[b].size, &block_);
    if (status_.ok() && !ParseBlock(block_, &entries_)) {
      status_ = Status::Corruption("malformed data block in " + t_->path_);
    }
    if (!status_.ok()) entries_.clear();
  }
  void SkipEmpty() {
    while (status_.ok() && pos_ >= entries_.size() && block_idx_ + 1 < t_->index_.size()) {
      LoadBlock(block_idx_ + 1);
    }
  }

  std::shared_ptr<Table> t_;
  size_t block_idx_ = 0;
  size_t pos_ = 0;
  std::string block_;
  std::vector<BlockEntry> entries_;
  Status status_;
};

std::unique_ptr<Iterator> Table::NewIterator() {
  // Tables are only ever created through Open as shared_ptr, so self_ is always set.
  return std::make_unique<TableIterator>(self_.lock());
}

}  // namespace lsm
