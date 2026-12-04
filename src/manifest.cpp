#include "manifest.h"

#include <filesystem>

#include "coding.h"
#include "crc32.h"
#include "fault.h"
#include "file_util.h"

namespace fs = std::filesystem;

namespace lsm {
namespace {

enum Tag : uint8_t { kAdd = 1, kRemove = 2, kLogNumber = 3, kNextFile = 4, kLastSeq = 5 };

std::string Frame(const std::string& payload) {
  std::string rec;
  PutFixed32(&rec, 0);
  PutFixed32(&rec, static_cast<uint32_t>(payload.size()));
  rec += payload;
  std::string crc;
  PutFixed32(&crc, Crc32(rec.data() + 4, rec.size() - 4));
  rec.replace(0, 4, crc);
  return rec;
}

}  // namespace

std::string ManifestName(uint64_t id) {
  char buf[32];
  std::snprintf(buf, sizeof(buf), "MANIFEST-%06llu", static_cast<unsigned long long>(id));
  return buf;
}

std::string VersionEdit::Encode() const {
  std::string s;
  for (const FileMeta& f : added) {
    s.push_back(static_cast<char>(kAdd));
    PutVarint64(&s, static_cast<uint64_t>(f.level));
    PutVarint64(&s, f.id);
    PutVarint64(&s, f.size);
    PutLengthPrefixed(&s, f.smallest);
    PutLengthPrefixed(&s, f.largest);
  }
  for (uint64_t id : removed) {
    s.push_back(static_cast<char>(kRemove));
    PutVarint64(&s, id);
  }
  auto put_opt = [&](Tag t, const std::optional<uint64_t>& v) {
    if (!v) return;
    s.push_back(static_cast<char>(t));
    PutVarint64(&s, *v);
  };
  put_opt(kLogNumber, log_number);
  put_opt(kNextFile, next_file_id);
  put_opt(kLastSeq, last_seq);
  return s;
}

bool VersionEdit::Decode(std::string_view in) {
  *this = VersionEdit{};
  while (!in.empty()) {
    auto tag = static_cast<uint8_t>(in[0]);
    in.remove_prefix(1);
    uint64_t v = 0;
    switch (tag) {
      case kAdd: {
        FileMeta f;
        uint64_t level = 0;
        std::string_view lo, hi;
        if (!GetVarint64(&in, &level) || level > 64 || !GetVarint64(&in, &f.id) ||
            !GetVarint64(&in, &f.size) || !GetLengthPrefixed(&in, &lo) ||
            !GetLengthPrefixed(&in, &hi)) {
          return false;
        }
        f.level = static_cast<int>(level);
        f.smallest = lo;
        f.largest = hi;
        added.push_back(std::move(f));
        break;
      }
      case kRemove:
        if (!GetVarint64(&in, &v)) return false;
        removed.push_back(v);
        break;
      case kLogNumber:
        if (!GetVarint64(&in, &v)) return false;
        log_number = v;
        break;
      case kNextFile:
        if (!GetVarint64(&in, &v)) return false;
        next_file_id = v;
        break;
      case kLastSeq:
        if (!GetVarint64(&in, &v)) return false;
        last_seq = v;
        break;
      default:
        return false;
    }
  }
  return true;
}

void ManifestState::Apply(const VersionEdit& edit) {
  for (uint64_t id : edit.removed) files.erase(id);
  for (const FileMeta& f : edit.added) files[f.id] = f;
  if (edit.log_number) log_number = *edit.log_number;
  if (edit.next_file_id) next_file_id = *edit.next_file_id;
  if (edit.last_seq) last_seq = *edit.last_seq;
}

VersionEdit ManifestState::Snapshot() const {
  VersionEdit e;
  for (const auto& [id, f] : files) e.added.push_back(f);
  e.log_number = log_number;
  e.next_file_id = next_file_id;
  e.last_seq = last_seq;
  return e;
}

ManifestWriter::~ManifestWriter() { std::fclose(f_); }

Status ManifestWriter::Append(const VersionEdit& edit) {
  std::string rec = Frame(edit.Encode());
  if (fault::ShouldCrash("manifest.mid_append")) {
    std::fwrite(rec.data(), 1, rec.size() / 2, f_);
    std::fflush(f_);
    fault::Crash();
  }
  if (std::fwrite(rec.data(), 1, rec.size(), f_) != rec.size()) {
    return Status::IOError("write " + path_);
  }
  return SyncFile(f_, path_);
}

Status RecoverManifest(const std::string& dir, ManifestState* state, bool* exists) {
  *state = ManifestState{};
  std::string current_path = (fs::path(dir) / "CURRENT").string();
  std::error_code ec;
  if (!fs::exists(current_path, ec)) {
    *exists = false;
    return Status::OK();
  }
  *exists = true;
  std::string name;
  Status s = ReadFileToString(current_path, &name);
  if (!s.ok()) return s;
  while (!name.empty() && (name.back() == '\n' || name.back() == '\r')) name.pop_back();
  if (name.rfind("MANIFEST-", 0) != 0 || name.find_first_of("/\\") != std::string::npos) {
    return Status::Corruption("CURRENT names an invalid manifest: " + name);
  }
  std::string data;
  s = ReadFileToString((fs::path(dir) / name).string(), &data);
  if (!s.ok()) return s;

  size_t pos = 0;
  size_t records = 0;
  while (pos < data.size()) {
    size_t left = data.size() - pos;
    if (left < 8) break;  // torn header at the tail
    uint32_t crc = DecodeFixed32(data.data() + pos);
    uint32_t len = DecodeFixed32(data.data() + pos + 4);
    if (len > left - 8) break;  // torn record at the tail
    bool last = (8 + size_t{len} == left);
    VersionEdit edit;
    bool good = Crc32(data.data() + pos + 4, 4 + size_t{len}) == crc &&
                edit.Decode(std::string_view(data.data() + pos + 8, len));
    if (!good) {
      if (last) break;  // damaged final record: the append never completed
      return Status::Corruption(name + ": bad record at offset " + std::to_string(pos));
    }
    state->Apply(edit);
    ++records;
    pos += 8 + len;
  }
  if (records == 0) return Status::Corruption(name + ": no valid records");
  return Status::OK();
}

Status InstallNewManifest(const std::string& dir, uint64_t id, const ManifestState& state,
                          std::unique_ptr<ManifestWriter>* out) {
  std::string name = ManifestName(id);
  std::string path = (fs::path(dir) / name).string();
  std::FILE* f = std::fopen(path.c_str(), "wb");
  if (!f) return Status::IOError("create " + path);
  std::unique_ptr<ManifestWriter> w(new ManifestWriter(f, path, name));
  std::string rec = Frame(state.Snapshot().Encode());
  if (std::fwrite(rec.data(), 1, rec.size(), f) != rec.size()) {
    return Status::IOError("write " + path);
  }
  Status s = SyncFile(f, path);
  if (!s.ok()) return s;
  fault::Point("manifest.before_current");
  s = WriteFileAtomic(dir, "CURRENT", name + "\n");
  if (!s.ok()) return s;
  *out = std::move(w);
  return Status::OK();
}

}  // namespace lsm
