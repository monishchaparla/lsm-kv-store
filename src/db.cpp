#include "lsm/db.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <set>
#include <system_error>
#include <thread>

#include "fault.h"
#include "file_util.h"
#include "iterator.h"
#include "manifest.h"
#include "memtable.h"
#include "sstable.h"
#include "wal.h"

namespace fs = std::filesystem;

namespace lsm {
namespace {

std::string NumberedName(uint64_t id, const char* ext) {
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%06llu.%s", static_cast<unsigned long long>(id), ext);
  return buf;
}

// Parses "NNNNNN.<ext>" into its number.
bool ParseNumbered(const std::string& name, const std::string& ext, uint64_t* id) {
  std::string suffix = "." + ext;
  if (name.size() <= suffix.size() || name.compare(name.size() - suffix.size(), suffix.size(),
                                                   suffix) != 0) {
    return false;
  }
  std::string digits = name.substr(0, name.size() - suffix.size());
  if (digits.empty() || digits.size() > 18 ||
      !std::all_of(digits.begin(), digits.end(), [](char c) { return c >= '0' && c <= '9'; })) {
    return false;
  }
  *id = std::stoull(digits);
  return true;
}

// An immutable snapshot of the live table set. Level 0 is newest first (tables may overlap);
// deeper levels are sorted by smallest key and do not overlap.
struct Version {
  std::vector<std::vector<std::shared_ptr<Table>>> levels;
};

struct Compaction {
  int level = 0;      // source level; -1 for a full manual compaction
  int out_level = 0;
  std::vector<std::shared_ptr<Table>> inputs;
};

bool InRange(const Table& t, std::string_view key) {
  return t.meta().smallest <= key && key <= t.meta().largest;
}

class DBImpl final : public DB {
 public:
  DBImpl(const Options& options, std::string dir) : opts_(options), dir_(std::move(dir)) {
    opts_.num_levels = std::max(opts_.num_levels, 2);
    opts_.l0_compaction_trigger = std::max(opts_.l0_compaction_trigger, 1);
    opts_.l0_stop_writes = std::max(opts_.l0_stop_writes, opts_.l0_compaction_trigger + 1);
  }

  ~DBImpl() override {
    {
      std::lock_guard l(mu_);
      shutting_down_ = true;
    }
    cv_.notify_all();
    if (bg_thread_.joinable()) bg_thread_.join();
    // An unflushed immutable memtable stays recoverable from its WAL.
  }

  Status Recover();

  Status Put(std::string_view key, std::string_view value) override {
    return Write(ValueType::kPut, key, value);
  }
  Status Delete(std::string_view key) override { return Write(ValueType::kDelete, key, {}); }
  Status Get(std::string_view key, std::string* value) override;
  Status Scan(std::string_view start, std::string_view end,
              const std::function<bool(std::string_view, std::string_view)>& fn) override;
  Status Flush() override;
  Status WaitForCompactions() override;
  Status CompactAll() override;
  Stats GetStats() override;

 private:
  std::string PathOf(const std::string& name) const { return (fs::path(dir_) / name).string(); }
  Status Write(ValueType type, std::string_view key, std::string_view value);
  Status MakeRoomForWrite(std::unique_lock<std::mutex>& l, bool force);
  Status WriteTable(Iterator* it, uint64_t id, const char* crash_point,
                    std::shared_ptr<Table>* out);
  std::shared_ptr<const Version> NewVersion(const std::vector<std::shared_ptr<Table>>& add,
                                            int add_level, const std::set<uint64_t>& remove) const;
  void BackgroundLoop();
  void FlushImmutable(std::unique_lock<std::mutex>& l);
  bool PickCompaction(Compaction* c);
  void RunCompaction(std::unique_lock<std::mutex>& l, const Compaction& c);
  bool IsBaseLevelFor(const Version& v, int out_level, std::string_view key) const;
  uint64_t MaxBytesForLevel(int level) const;
  Status RemoveObsoleteFiles();

  Options opts_;
  const std::string dir_;

  std::mutex mu_;
  std::condition_variable cv_;
  // Everything below is guarded by mu_, except where noted.
  std::shared_ptr<MemTable> mem_ = std::make_shared<MemTable>();
  std::shared_ptr<const MemTable> imm_;  // being flushed; immutable, readable without mu_
  uint64_t imm_wal_id_ = 0;
  std::unique_ptr<WalWriter> wal_;
  uint64_t wal_id_ = 0;
  uint64_t wal_bytes_closed_ = 0;  // bytes of WALs already switched away from
  std::shared_ptr<const Version> version_;
  ManifestState state_;
  std::unique_ptr<ManifestWriter> manifest_;
  uint64_t last_seq_ = 0;
  std::vector<std::string> compact_pointer_;  // round-robin cursor per level
  Status bg_error_;
  bool shutting_down_ = false;
  bool full_compaction_requested_ = false;
  bool manual_wait_ = false;  // WaitForCompactions() is running: compact even if not background
  bool bg_working_ = false;
  std::thread bg_thread_;
  Stats stats_;
  ReadCounters counters_;  // atomic, no lock needed
  std::atomic<uint64_t> table_probes_{0};
};

Status DBImpl::Recover() {
  std::error_code ec;
  fs::create_directories(dir_, ec);
  if (ec) return Status::IOError("create " + dir_ + ": " + ec.message());

  bool exists = false;
  Status s = RecoverManifest(dir_, &state_, &exists);
  if (!s.ok()) return s;
  for (const auto& [id, f] : state_.files) {
    if (f.level < 0 || f.level >= opts_.num_levels) {
      return Status::Corruption("table " + std::to_string(id) + " at level " +
                                std::to_string(f.level) + " exceeds num_levels");
    }
  }

  // Find WALs to replay and the largest file number in use (a crash can leave files whose
  // numbers the MANIFEST never recorded).
  std::vector<uint64_t> logs;
  uint64_t max_id = 0;
  for (const auto& e : fs::directory_iterator(dir_, ec)) {
    std::string name = e.path().filename().string();
    uint64_t id = 0;
    if (ParseNumbered(name, "log", &id)) {
      if (id >= state_.log_number) logs.push_back(id);
      max_id = std::max(max_id, id);
    } else if (ParseNumbered(name, "sst", &id)) {
      max_id = std::max(max_id, id);
    } else if (name.rfind("MANIFEST-", 0) == 0) {
      uint64_t mid = std::strtoull(name.c_str() + 9, nullptr, 10);
      max_id = std::max(max_id, mid);
    }
  }
  if (ec) return Status::IOError("list " + dir_ + ": " + ec.message());
  std::sort(logs.begin(), logs.end());
  state_.next_file_id = std::max(state_.next_file_id, max_id + 1);
  last_seq_ = state_.last_seq;

  // Open every live table.
  auto v = std::make_shared<Version>();
  v->levels.resize(static_cast<size_t>(opts_.num_levels));
  for (const auto& [id, f] : state_.files) {
    std::shared_ptr<Table> t;
    s = Table::Open(PathOf(NumberedName(id, "sst")), id, &counters_, &t);
    if (!s.ok()) return s;
    v->levels[static_cast<size_t>(f.level)].push_back(std::move(t));
  }
  version_ = std::move(v);
  version_ = NewVersion({}, 0, {});  // sorts levels

  // Replay WALs, oldest first, into a memtable.
  MemTable recovered;
  for (uint64_t id : logs) {
    WalReadResult r;
    s = ReadWal(
        PathOf(NumberedName(id, "log")), /*truncate=*/true,
        [&](const WalRecord& rec) {
          recovered.Add(rec.seq, rec.type, rec.key, rec.value);
          last_seq_ = std::max(last_seq_, rec.seq);
        },
        &r);
    if (!s.ok()) return s;
    if (!r.stop_reason.empty()) {
      std::fprintf(stderr, "lsm: %s: %s; dropped %llu trailing bytes\n",
                   NumberedName(id, "log").c_str(), r.stop_reason.c_str(),
                   static_cast<unsigned long long>(r.file_bytes - r.good_bytes));
    }
  }

  // Write recovered data to Level 0 so the old WALs can go.
  VersionEdit edit;
  if (!recovered.Empty()) {
    uint64_t id = state_.next_file_id++;
    auto it = NewMemTableIterator(&recovered.entries());
    std::shared_ptr<Table> t;
    s = WriteTable(it.get(), id, nullptr, &t);
    if (!s.ok()) return s;
    state_.files[id] = FileMeta{0, id, t->meta().file_size, t->meta().smallest, t->meta().largest};
    version_ = NewVersion({t}, 0, {});
  }

  wal_id_ = state_.next_file_id++;
  state_.log_number = wal_id_;
  state_.last_seq = last_seq_;
  uint64_t manifest_id = state_.next_file_id++;
  s = SyncDir(dir_);
  if (!s.ok()) return s;
  s = InstallNewManifest(dir_, manifest_id, state_, &manifest_);
  if (!s.ok()) return s;
  s = WalWriter::Open(PathOf(NumberedName(wal_id_, "log")), opts_.sync_every_write, &wal_);
  if (!s.ok()) return s;
  s = RemoveObsoleteFiles();
  if (!s.ok()) return s;

  compact_pointer_.resize(static_cast<size_t>(opts_.num_levels));
  bg_thread_ = std::thread([this] { BackgroundLoop(); });
  return Status::OK();
}

Status DBImpl::RemoveObsoleteFiles() {
  std::error_code ec;
  std::vector<fs::path> doomed;
  for (const auto& e : fs::directory_iterator(dir_, ec)) {
    std::string name = e.path().filename().string();
    uint64_t id = 0;
    bool remove = false;
    if (ParseNumbered(name, "log", &id)) {
      remove = id < state_.log_number;
    } else if (ParseNumbered(name, "sst", &id)) {
      remove = state_.files.count(id) == 0;
    } else if (name.rfind("MANIFEST-", 0) == 0) {
      remove = name != manifest_->name();
    } else if (name.size() > 4 && name.compare(name.size() - 4, 4, ".tmp") == 0) {
      remove = true;
    }
    if (remove) doomed.push_back(e.path());
  }
  if (ec) return Status::IOError("list " + dir_ + ": " + ec.message());
  for (const auto& p : doomed) fs::remove(p, ec);  // best effort; retried on next open
  return Status::OK();
}

std::shared_ptr<const Version> DBImpl::NewVersion(const std::vector<std::shared_ptr<Table>>& add,
                                                  int add_level,
                                                  const std::set<uint64_t>& remove) const {
  auto v = std::make_shared<Version>(*version_);
  for (auto& level : v->levels) {
    std::erase_if(level, [&](const auto& t) { return remove.count(t->meta().id) > 0; });
  }
  auto& target = v->levels[static_cast<size_t>(add_level)];
  target.insert(target.end(), add.begin(), add.end());
  std::sort(v->levels[0].begin(), v->levels[0].end(),
            [](const auto& a, const auto& b) { return a->meta().id > b->meta().id; });
  for (size_t i = 1; i < v->levels.size(); ++i) {
    std::sort(v->levels[i].begin(), v->levels[i].end(),
              [](const auto& a, const auto& b) { return a->meta().smallest < b->meta().smallest; });
  }
  return v;
}

Status DBImpl::WriteTable(Iterator* it, uint64_t id, const char* crash_point,
                          std::shared_ptr<Table>* out) {
  std::string path = PathOf(NumberedName(id, "sst"));
  TableBuilder b(path, opts_.block_bytes, opts_.bloom_bits_per_key);
  Status s = b.Open();
  if (!s.ok()) return s;
  for (it->SeekToFirst(); it->Valid(); it->Next()) {
    s = b.Add(it->key(), it->seq(), it->type(), it->value());
    if (!s.ok()) return s;
    if (crash_point != nullptr && b.Entries() == 50) fault::Point(crash_point);
  }
  if (!it->status().ok()) return it->status();
  s = b.Finish();
  if (!s.ok()) return s;
  return Table::Open(path, id, &counters_, out);
}

// ------------------------------------------------------------------ writes

Status DBImpl::Write(ValueType type, std::string_view key, std::string_view value) {
  std::unique_lock l(mu_);
  Status s = MakeRoomForWrite(l, /*force=*/false);
  if (!s.ok()) return s;
  uint64_t seq = last_seq_ + 1;
  s = wal_->Append(type, seq, key, value);
  if (!s.ok()) return s;
  fault::Point("write.after_wal");
  last_seq_ = seq;
  mem_->Add(seq, type, key, value);
  stats_.user_bytes_written += key.size() + value.size();
  return Status::OK();
}

Status DBImpl::MakeRoomForWrite(std::unique_lock<std::mutex>& l, bool force) {
  while (true) {
    if (!bg_error_.ok()) return bg_error_;
    if (force ? mem_->Empty() : mem_->ApproximateBytes() < opts_.memtable_bytes) {
      return Status::OK();
    }
    if (imm_) {
      cv_.wait(l);  // previous memtable still flushing
      continue;
    }
    if (opts_.background_compaction &&
        version_->levels[0].size() >= static_cast<size_t>(opts_.l0_stop_writes)) {
      cv_.wait(l);  // too many Level 0 tables: let compaction catch up
      continue;
    }
    uint64_t new_id = state_.next_file_id++;
    std::unique_ptr<WalWriter> w;
    Status s = WalWriter::Open(PathOf(NumberedName(new_id, "log")), opts_.sync_every_write, &w);
    if (!s.ok()) return s;
    wal_bytes_closed_ += wal_->BytesWritten();
    wal_ = std::move(w);  // closes the old WAL; it is deleted once its memtable is flushed
    imm_wal_id_ = wal_id_;
    wal_id_ = new_id;
    imm_ = std::move(mem_);
    mem_ = std::make_shared<MemTable>();
    force = false;
    cv_.notify_all();
  }
}

// ------------------------------------------------------------------ reads

Status DBImpl::Get(std::string_view key, std::string* value) {
  std::shared_ptr<const MemTable> imm;
  std::shared_ptr<const Version> v;
  {
    std::lock_guard l(mu_);
    if (const Entry* e = mem_->Find(key)) {
      if (e->type == ValueType::kDelete) return Status::NotFound();
      *value = e->value;
      return Status::OK();
    }
    imm = imm_;
    v = version_;
  }
  if (imm) {
    if (const Entry* e = imm->Find(key)) {
      if (e->type == ValueType::kDelete) return Status::NotFound();
      *value = e->value;
      return Status::OK();
    }
  }
  // Newest to oldest: Level 0 tables by descending id, then one candidate per deeper level.
  auto probe = [&](Table& t, bool* done) -> Status {
    table_probes_.fetch_add(1, std::memory_order_relaxed);
    bool found = false;
    Entry e;
    Status s = t.Get(key, &found, &e);
    if (!s.ok() || !found) return s;
    *done = true;
    if (e.type == ValueType::kDelete) return Status::NotFound();
    *value = std::move(e.value);
    return Status::OK();
  };
  for (size_t level = 0; level < v->levels.size(); ++level) {
    const auto& tables = v->levels[level];
    if (level == 0) {
      for (const auto& t : tables) {
        if (!InRange(*t, key)) continue;
        bool done = false;
        Status s = probe(*t, &done);
        if (done || !s.ok()) return s;
      }
      continue;
    }
    auto it = std::lower_bound(tables.begin(), tables.end(), key,
                               [](const auto& t, std::string_view k) { return t->meta().largest < k; });
    if (it == tables.end() || !InRange(**it, key)) continue;
    bool done = false;
    Status s = probe(**it, &done);
    if (done || !s.ok()) return s;
  }
  return Status::NotFound();
}

Status DBImpl::Scan(std::string_view start, std::string_view end,
                    const std::function<bool(std::string_view, std::string_view)>& fn) {
  // shortcut: copies the live memtable's range under the lock; fine for a CLI scan, a skiplist
  // memtable would allow iterating it in place.
  MemTable::Map mem_copy;
  std::shared_ptr<const MemTable> imm;
  std::shared_ptr<const Version> v;
  {
    std::lock_guard l(mu_);
    const auto& m = mem_->entries();
    for (auto it = m.lower_bound(start); it != m.end() && (end.empty() || it->first < end); ++it) {
      mem_copy.emplace(it->first, it->second);
    }
    imm = imm_;
    v = version_;
  }
  std::vector<std::unique_ptr<Iterator>> children;
  children.push_back(NewMemTableIterator(&mem_copy));
  if (imm) children.push_back(NewMemTableIterator(&imm->entries()));
  for (const auto& level : v->levels) {
    for (const auto& t : level) {
      if (!end.empty() && t->meta().smallest >= end) continue;
      if (t->meta().largest < start) continue;
      children.push_back(t->NewIterator());
    }
  }
  auto it = NewMergingIterator(std::move(children));
  std::string last;
  bool have_last = false;
  for (it->Seek(start); it->Valid(); it->Next()) {
    std::string_view k = it->key();
    if (!end.empty() && k >= end) break;
    if (have_last && k == last) continue;  // older version of a key already decided
    last.assign(k);
    have_last = true;
    if (it->type() == ValueType::kDelete) continue;
    if (!fn(k, it->value())) break;
  }
  return it->status();
}

// ------------------------------------------------------------------ background work

void DBImpl::BackgroundLoop() {
  std::unique_lock l(mu_);
  while (!shutting_down_) {
    if (bg_error_.ok()) {
      if (imm_) {
        bg_working_ = true;
        FlushImmutable(l);
        bg_working_ = false;
        cv_.notify_all();
        continue;
      }
      Compaction c;
      if (PickCompaction(&c)) {
        bg_working_ = true;
        RunCompaction(l, c);
        bg_working_ = false;
        cv_.notify_all();
        continue;
      }
    }
    cv_.notify_all();
    cv_.wait(l);
  }
}

void DBImpl::FlushImmutable(std::unique_lock<std::mutex>& l) {
  std::shared_ptr<const MemTable> imm = imm_;
  uint64_t id = state_.next_file_id++;
  l.unlock();
  auto it = NewMemTableIterator(&imm->entries());
  std::shared_ptr<Table> t;
  Status s = WriteTable(it.get(), id, "flush.mid", &t);
  if (s.ok()) s = SyncDir(dir_);
  fault::Point("flush.before_manifest");
  l.lock();
  if (s.ok()) {
    VersionEdit edit;
    edit.added.push_back(FileMeta{0, id, t->meta().file_size, t->meta().smallest, t->meta().largest});
    edit.log_number = wal_id_;  // the WAL that holds imm_ is no longer needed after this edit
    edit.next_file_id = state_.next_file_id;
    edit.last_seq = std::max(state_.last_seq, imm->MaxSeq());
    s = manifest_->Append(edit);
    if (s.ok()) {
      state_.Apply(edit);
      fault::Point("flush.after_manifest");
      version_ = NewVersion({t}, 0, {});
      imm_.reset();
      std::error_code ec;
      fs::remove(PathOf(NumberedName(imm_wal_id_, "log")), ec);  // else removed on next open
      stats_.flushes++;
      stats_.sst_bytes_written += t->meta().file_size;
      return;
    }
  }
  if (t) t->MarkObsolete();
  bg_error_ = s;
}

uint64_t DBImpl::MaxBytesForLevel(int level) const {
  double bytes = static_cast<double>(opts_.level1_bytes);
  for (int i = 1; i < level; ++i) bytes *= opts_.level_multiplier;
  return static_cast<uint64_t>(bytes);
}

bool DBImpl::PickCompaction(Compaction* c) {
  const Version& v = *version_;
  const int last = opts_.num_levels - 1;
  *c = Compaction{};

  if (full_compaction_requested_) {
    full_compaction_requested_ = false;
    c->level = -1;
    c->out_level = last;
    for (const auto& level : v.levels) c->inputs.insert(c->inputs.end(), level.begin(), level.end());
    // Nothing to gain from rewriting a lone bottom-level table set that is already merged.
    if (c->inputs.empty() || v.levels[static_cast<size_t>(last)].size() == c->inputs.size()) {
      return false;
    }
    return true;
  }
  if (!opts_.background_compaction && !manual_wait_) return false;

  // Pick the level most over its limit.
  double best = 0;
  int best_level = -1;
  double l0 = static_cast<double>(v.levels[0].size()) / opts_.l0_compaction_trigger;
  if (l0 >= 1.0) {
    best = l0;
    best_level = 0;
  }
  for (int i = 1; i < last; ++i) {
    uint64_t bytes = 0;
    for (const auto& t : v.levels[static_cast<size_t>(i)]) bytes += t->meta().file_size;
    double score = static_cast<double>(bytes) / static_cast<double>(MaxBytesForLevel(i));
    if (score >= 1.0 && score > best) {
      best = score;
      best_level = i;
    }
  }
  if (best_level < 0) return false;

  c->level = best_level;
  c->out_level = best_level + 1;
  std::string lo, hi;
  if (best_level == 0) {
    c->inputs = v.levels[0];  // Level 0 tables overlap, so take them all
  } else {
    const auto& tables = v.levels[static_cast<size_t>(best_level)];
    std::string& cursor = compact_pointer_[static_cast<size_t>(best_level)];
    auto it = std::find_if(tables.begin(), tables.end(),
                           [&](const auto& t) { return t->meta().smallest > cursor; });
    if (it == tables.end()) it = tables.begin();
    c->inputs.push_back(*it);
    cursor = (*it)->meta().largest;
  }
  lo = c->inputs.front()->meta().smallest;
  hi = c->inputs.front()->meta().largest;
  for (const auto& t : c->inputs) {
    lo = std::min(lo, t->meta().smallest);
    hi = std::max(hi, t->meta().largest);
  }
  for (const auto& t : v.levels[static_cast<size_t>(c->out_level)]) {
    if (!(t->meta().largest < lo || t->meta().smallest > hi)) c->inputs.push_back(t);
  }
  return true;
}

bool DBImpl::IsBaseLevelFor(const Version& v, int out_level, std::string_view key) const {
  for (size_t level = static_cast<size_t>(out_level) + 1; level < v.levels.size(); ++level) {
    for (const auto& t : v.levels[level]) {
      if (InRange(*t, key)) return false;
    }
  }
  return true;
}

void DBImpl::RunCompaction(std::unique_lock<std::mutex>& l, const Compaction& c) {
  std::shared_ptr<const Version> v = version_;
  l.unlock();

  std::vector<std::unique_ptr<Iterator>> children;
  for (const auto& t : c.inputs) children.push_back(t->NewIterator());
  auto it = NewMergingIterator(std::move(children));

  std::vector<std::shared_ptr<Table>> outputs;
  std::unique_ptr<TableBuilder> builder;
  uint64_t builder_id = 0;
  Status s;
  auto finish_output = [&]() -> Status {
    Status fs_ = builder->Finish();
    builder.reset();
    if (!fs_.ok()) return fs_;
    std::shared_ptr<Table> t;
    fs_ = Table::Open(PathOf(NumberedName(builder_id, "sst")), builder_id, &counters_, &t);
    if (fs_.ok()) outputs.push_back(std::move(t));
    if (outputs.size() == 1) fault::Point("compact.mid");
    return fs_;
  };

  std::string last;
  bool have_last = false;
  for (it->SeekToFirst(); s.ok() && it->Valid(); it->Next()) {
    std::string_view k = it->key();
    if (have_last && k == last) continue;  // overwritten by a newer entry already emitted
    last.assign(k);
    have_last = true;
    if (it->type() == ValueType::kDelete && IsBaseLevelFor(*v, c.out_level, k)) {
      continue;  // nothing older can exist below, so the tombstone has done its job
    }
    if (!builder) {
      {
        std::lock_guard g(mu_);
        builder_id = state_.next_file_id++;
      }
      builder = std::make_unique<TableBuilder>(PathOf(NumberedName(builder_id, "sst")),
                                               opts_.block_bytes, opts_.bloom_bits_per_key);
      s = builder->Open();
      if (!s.ok()) break;
    }
    s = builder->Add(k, it->seq(), it->type(), it->value());
    if (s.ok() && builder->FileSize() >= opts_.target_file_bytes) s = finish_output();
  }
  if (s.ok()) s = it->status();
  if (s.ok() && builder) s = finish_output();
  builder.reset();  // abandons a half-written output on error
  if (s.ok()) s = SyncDir(dir_);
  fault::Point("compact.before_manifest");

  l.lock();
  if (s.ok()) {
    VersionEdit edit;
    std::set<uint64_t> removed;
    for (const auto& t : c.inputs) {
      edit.removed.push_back(t->meta().id);
      removed.insert(t->meta().id);
    }
    uint64_t written = 0;
    for (const auto& t : outputs) {
      edit.added.push_back(FileMeta{c.out_level, t->meta().id, t->meta().file_size,
                                    t->meta().smallest, t->meta().largest});
      written += t->meta().file_size;
    }
    edit.next_file_id = state_.next_file_id;
    s = manifest_->Append(edit);
    if (s.ok()) {
      state_.Apply(edit);
      fault::Point("compact.after_manifest");
      version_ = NewVersion(outputs, c.out_level, removed);
      // Input files are deleted once no reader holds them (Windows cannot delete open files).
      for (const auto& t : c.inputs) t->MarkObsolete();
      stats_.compactions++;
      stats_.sst_bytes_written += written;
      return;
    }
  }
  for (const auto& t : outputs) t->MarkObsolete();
  bg_error_ = s;
}

// ------------------------------------------------------------------ manual control

Status DBImpl::Flush() {
  std::unique_lock l(mu_);
  Status s = MakeRoomForWrite(l, /*force=*/true);
  if (!s.ok()) return s;
  cv_.wait(l, [&] { return !imm_ || !bg_error_.ok(); });
  return bg_error_;
}

Status DBImpl::WaitForCompactions() {
  Status s = Flush();
  if (!s.ok()) return s;
  std::unique_lock l(mu_);
  manual_wait_ = true;
  cv_.notify_all();
  // Done when the background thread is idle and has nothing left to pick.
  cv_.wait(l, [&] {
    if (!bg_error_.ok()) return true;
    if (bg_working_ || imm_) return false;
    Compaction c;
    std::vector<std::string> saved = compact_pointer_;
    bool more = PickCompaction(&c);
    compact_pointer_ = saved;
    return !more;
  });
  manual_wait_ = false;
  return bg_error_;
}

Status DBImpl::CompactAll() {
  Status s = Flush();
  if (!s.ok()) return s;
  std::unique_lock l(mu_);
  full_compaction_requested_ = true;
  cv_.notify_all();
  cv_.wait(l, [&] { return (!full_compaction_requested_ && !bg_working_) || !bg_error_.ok(); });
  return bg_error_;
}

Stats DBImpl::GetStats() {
  std::lock_guard l(mu_);
  Stats s = stats_;
  s.wal_bytes_written = wal_bytes_closed_ + wal_->BytesWritten();
  s.table_probes = table_probes_.load();
  s.bloom_skips = counters_.bloom_skips.load();
  s.block_reads = counters_.block_reads.load();
  for (const auto& level : version_->levels) {
    s.tables_per_level.push_back(static_cast<int>(level.size()));
    for (const auto& t : level) s.live_sst_bytes += t->meta().file_size;
  }
  return s;
}

}  // namespace

Status DB::Open(const Options& options, const std::string& dir, std::unique_ptr<DB>* db) {
  auto impl = std::make_unique<DBImpl>(options, dir);
  Status s = impl->Recover();
  if (!s.ok()) return s;
  *db = std::move(impl);
  return Status::OK();
}

}  // namespace lsm
