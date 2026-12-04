#include "file_util.h"

#include <filesystem>
#include <memory>
#include <system_error>

#ifdef _WIN32
#include <io.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace lsm {

Status SyncFile(std::FILE* f, const std::string& name) {
  if (std::fflush(f) != 0) return Status::IOError("fflush " + name);
#ifdef _WIN32
  if (_commit(_fileno(f)) != 0) return Status::IOError("_commit " + name);
#else
  if (::fsync(fileno(f)) != 0) return Status::IOError("fsync " + name);
#endif
  return Status::OK();
}

Status SyncDir([[maybe_unused]] const std::string& dir) {
#ifndef _WIN32
  int fd = ::open(dir.c_str(), O_RDONLY);
  if (fd < 0) return Status::IOError("open dir " + dir);
  int rc = ::fsync(fd);
  ::close(fd);
  if (rc != 0) return Status::IOError("fsync dir " + dir);
#endif
  return Status::OK();
}

Status ReadFileToString(const std::string& path, std::string* out) {
  std::unique_ptr<std::FILE, int (*)(std::FILE*)> f(std::fopen(path.c_str(), "rb"), &std::fclose);
  if (!f) return Status::IOError("open " + path);
  out->clear();
  char buf[1 << 16];
  size_t n;
  while ((n = std::fread(buf, 1, sizeof(buf), f.get())) > 0) out->append(buf, n);
  if (std::ferror(f.get())) return Status::IOError("read " + path);
  return Status::OK();
}

Status WriteFileAtomic(const std::string& dir, const std::string& name, const std::string& data) {
  std::string path = (fs::path(dir) / name).string();
  std::string tmp = path + ".tmp";
  {
    std::unique_ptr<std::FILE, int (*)(std::FILE*)> f(std::fopen(tmp.c_str(), "wb"), &std::fclose);
    if (!f) return Status::IOError("create " + tmp);
    if (std::fwrite(data.data(), 1, data.size(), f.get()) != data.size()) {
      return Status::IOError("write " + tmp);
    }
    Status s = SyncFile(f.get(), tmp);
    if (!s.ok()) return s;
  }
  std::error_code ec;
  fs::rename(tmp, path, ec);
  if (ec) return Status::IOError("rename " + tmp + ": " + ec.message());
  return SyncDir(dir);
}

}  // namespace lsm
