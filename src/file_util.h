#pragma once

#include <cstdio>
#include <string>

#include "lsm/status.h"

namespace lsm {

// fflush + fsync (POSIX) / _commit (Windows): data reaches the device, not just the OS cache.
Status SyncFile(std::FILE* f, const std::string& name);
// fsync on the directory so a create/rename/delete inside it is durable. No-op on Windows,
// where NTFS metadata updates are journaled and directories cannot be opened this way.
Status SyncDir(const std::string& dir);
Status ReadFileToString(const std::string& path, std::string* out);
// Writes `data` to `path`.tmp, syncs it, renames over `path`, syncs the directory.
Status WriteFileAtomic(const std::string& dir, const std::string& name, const std::string& data);

}  // namespace lsm
