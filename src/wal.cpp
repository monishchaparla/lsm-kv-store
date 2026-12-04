#include "wal.h"

#include <filesystem>
#include <system_error>

#include "coding.h"
#include "crc32.h"
#include "fault.h"
#include "file_util.h"

namespace lsm {

Status WalWriter::Open(const std::string& path, bool sync_every_write,
                       std::unique_ptr<WalWriter>* out) {
  std::FILE* f = std::fopen(path.c_str(), "ab");
  if (!f) return Status::IOError("open wal " + path);
  out->reset(new WalWriter(f, path, sync_every_write));
  return Status::OK();
}

WalWriter::~WalWriter() { std::fclose(f_); }

Status WalWriter::Append(ValueType type, uint64_t seq, std::string_view key,
                         std::string_view value) {
  std::string payload;
  payload.push_back(static_cast<char>(type));
  PutFixed64(&payload, seq);
  PutLengthPrefixed(&payload, key);
  PutLengthPrefixed(&payload, value);
  if (payload.size() > UINT32_MAX) return Status::InvalidArgument("record too large");

  std::string rec;
  PutFixed32(&rec, 0);  // crc placeholder
  PutFixed32(&rec, static_cast<uint32_t>(payload.size()));
  rec += payload;
  std::string crc_bytes;
  PutFixed32(&crc_bytes, Crc32(rec.data() + 4, rec.size() - 4));
  rec.replace(0, 4, crc_bytes);

  if (fault::ShouldCrash("wal.mid_append")) {
    // Torn write: half the record reaches the file, then the process dies.
    std::fwrite(rec.data(), 1, rec.size() / 2, f_);
    std::fflush(f_);
    fault::Crash();
  }
  if (std::fwrite(rec.data(), 1, rec.size(), f_) != rec.size()) {
    return Status::IOError("write wal " + path_);
  }
  bytes_written_ += rec.size();
  if (sync_) return Sync();
  // Without sync the record still leaves the process buffer, so a process crash cannot lose it.
  if (std::fflush(f_) != 0) return Status::IOError("flush wal " + path_);
  return Status::OK();
}

Status WalWriter::Sync() { return SyncFile(f_, path_); }

Status ReadWal(const std::string& path, bool truncate,
               const std::function<void(const WalRecord&)>& fn, WalReadResult* result) {
  *result = WalReadResult{};
  std::string data;
  Status s = ReadFileToString(path, &data);
  if (!s.ok()) return s;
  result->file_bytes = data.size();

  size_t pos = 0;
  while (pos < data.size()) {
    if (data.size() - pos < kWalHeaderBytes) {
      result->stop_reason = "torn header at offset " + std::to_string(pos);
      break;
    }
    uint32_t crc = DecodeFixed32(data.data() + pos);
    uint32_t len = DecodeFixed32(data.data() + pos + 4);
    if (len > data.size() - pos - kWalHeaderBytes) {
      result->stop_reason = "torn record at offset " + std::to_string(pos);
      break;
    }
    if (Crc32(data.data() + pos + 4, 4 + size_t{len}) != crc) {
      result->stop_reason = "crc mismatch at offset " + std::to_string(pos);
      break;
    }
    std::string_view p(data.data() + pos + kWalHeaderBytes, len);
    WalRecord rec{};
    bool ok = !p.empty();
    if (ok) {
      auto t = static_cast<uint8_t>(p[0]);
      p.remove_prefix(1);
      ok = (t == 1 || t == 2) && GetFixed64(&p, &rec.seq) && GetLengthPrefixed(&p, &rec.key) &&
           GetLengthPrefixed(&p, &rec.value) && p.empty();
      rec.type = static_cast<ValueType>(t);
    }
    if (!ok) {
      result->stop_reason = "malformed record at offset " + std::to_string(pos);
      break;
    }
    fn(rec);
    ++result->records;
    pos += kWalHeaderBytes + len;
    result->good_bytes = pos;
  }

  if (truncate && result->good_bytes < result->file_bytes) {
    std::error_code ec;
    std::filesystem::resize_file(path, result->good_bytes, ec);
    if (ec) return Status::IOError("truncate wal " + path + ": " + ec.message());
  }
  return Status::OK();
}

}  // namespace lsm
