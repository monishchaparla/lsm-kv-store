#include "lsm/db.h"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <system_error>

#include "fault.h"
#include "memtable.h"
#include "wal.h"

namespace fs = std::filesystem;

namespace lsm {
namespace {

std::string LogName(uint64_t id) {
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%06llu.log", static_cast<unsigned long long>(id));
  return buf;
}

// Parses "NNNNNN.log" into its number.
bool ParseLogName(const std::string& name, uint64_t* id) {
  if (name.size() <= 4 || name.substr(name.size() - 4) != ".log") return false;
  std::string digits = name.substr(0, name.size() - 4);
  if (digits.empty() || !std::all_of(digits.begin(), digits.end(), ::isdigit)) return false;
  *id = std::stoull(digits);
  return true;
}

class DBImpl final : public DB {
 public:
  DBImpl(Options options, std::string dir) : options_(options), dir_(std::move(dir)) {}

  Status Recover() {
    std::error_code ec;
    fs::create_directories(dir_, ec);
    if (ec) return Status::IOError("create " + dir_ + ": " + ec.message());

    std::vector<uint64_t> logs;
    for (const auto& e : fs::directory_iterator(dir_, ec)) {
      uint64_t id;
      if (e.is_regular_file() && ParseLogName(e.path().filename().string(), &id)) logs.push_back(id);
    }
    if (ec) return Status::IOError("list " + dir_ + ": " + ec.message());
    std::sort(logs.begin(), logs.end());

    for (uint64_t id : logs) {
      WalReadResult r;
      Status s = ReadWal(
          (fs::path(dir_) / LogName(id)).string(), /*truncate=*/true,
          [this](const WalRecord& rec) {
            mem_.Add(rec.seq, rec.type, rec.key, rec.value);
            last_seq_ = std::max(last_seq_, rec.seq);
          },
          &r);
      if (!s.ok()) return s;
      if (!r.stop_reason.empty()) {
        std::fprintf(stderr, "lsm: wal %s: %s; dropped %llu trailing bytes\n", LogName(id).c_str(),
                     r.stop_reason.c_str(),
                     static_cast<unsigned long long>(r.file_bytes - r.good_bytes));
      }
    }
    uint64_t log_id = logs.empty() ? 1 : logs.back();
    return WalWriter::Open((fs::path(dir_) / LogName(log_id)).string(), options_.sync_every_write,
                           &wal_);
  }

  Status Put(std::string_view key, std::string_view value) override {
    return Write(ValueType::kPut, key, value);
  }
  Status Delete(std::string_view key) override { return Write(ValueType::kDelete, key, {}); }

  Status Get(std::string_view key, std::string* value) override {
    std::lock_guard l(mu_);
    const Entry* e = mem_.Find(key);
    if (e == nullptr || e->type == ValueType::kDelete) return Status::NotFound();
    *value = e->value;
    return Status::OK();
  }

  Status Scan(std::string_view start, std::string_view end,
              const std::function<bool(std::string_view, std::string_view)>& fn) override {
    std::lock_guard l(mu_);
    for (auto it = mem_.entries().lower_bound(start); it != mem_.entries().end(); ++it) {
      if (!end.empty() && it->first >= end) break;
      if (it->second.type == ValueType::kDelete) continue;
      if (!fn(it->first, it->second.value)) break;
    }
    return Status::OK();
  }

  Stats GetStats() override {
    std::lock_guard l(mu_);
    Stats s = stats_;
    s.wal_bytes_written = wal_->BytesWritten();
    return s;
  }

 private:
  Status Write(ValueType type, std::string_view key, std::string_view value) {
    std::lock_guard l(mu_);
    uint64_t seq = last_seq_ + 1;
    Status s = wal_->Append(type, seq, key, value);
    if (!s.ok()) return s;
    fault::Point("write.after_wal");
    last_seq_ = seq;
    mem_.Add(seq, type, key, value);
    stats_.user_bytes_written += key.size() + value.size();
    return Status::OK();
  }

  const Options options_;
  const std::string dir_;
  std::mutex mu_;
  MemTable mem_;
  std::unique_ptr<WalWriter> wal_;
  uint64_t last_seq_ = 0;
  Stats stats_;
};

}  // namespace

Status DB::Open(const Options& options, const std::string& dir, std::unique_ptr<DB>* db) {
  auto impl = std::make_unique<DBImpl>(options, dir);
  Status s = impl->Recover();
  if (!s.ok()) return s;
  *db = std::move(impl);
  return Status::OK();
}

}  // namespace lsm
