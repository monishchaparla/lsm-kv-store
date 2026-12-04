#pragma once

#include <cstdint>
#include <cstdio>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "lsm/status.h"

namespace lsm {

// MANIFEST: an append-only log of VersionEdits. Each record is framed like a WAL record:
//   crc32 (4) | payload_len (4) | payload      (crc covers payload_len and payload)
// One edit is one record, so a flush or a compaction (adds + removes together) is atomic.
// CURRENT holds the name of the live MANIFEST and is replaced with write-temp + rename.

struct FileMeta {
  int level = 0;
  uint64_t id = 0;
  uint64_t size = 0;
  std::string smallest;
  std::string largest;
  bool operator==(const FileMeta&) const = default;
};

struct VersionEdit {
  std::vector<FileMeta> added;       // ADD_TABLE
  std::vector<uint64_t> removed;     // REMOVE_TABLE
  std::optional<uint64_t> log_number;    // WALs with a smaller number are no longer needed
  std::optional<uint64_t> next_file_id;  // SET_NEXT_FILE_ID
  std::optional<uint64_t> last_seq;

  std::string Encode() const;
  bool Decode(std::string_view in);
};

struct ManifestState {
  std::map<uint64_t, FileMeta> files;  // by file id
  uint64_t log_number = 0;
  uint64_t next_file_id = 1;
  uint64_t last_seq = 0;

  void Apply(const VersionEdit& edit);
  VersionEdit Snapshot() const;
};

class ManifestWriter {
 public:
  ~ManifestWriter();
  // Appends one edit and fsyncs it. When this returns OK the edit is durable.
  Status Append(const VersionEdit& edit);
  const std::string& name() const { return name_; }

 private:
  friend Status InstallNewManifest(const std::string&, uint64_t, const ManifestState&,
                                   std::unique_ptr<ManifestWriter>*);
  ManifestWriter(std::FILE* f, std::string path, std::string name)
      : f_(f), path_(std::move(path)), name_(std::move(name)) {}
  std::FILE* f_;
  std::string path_;
  std::string name_;
};

std::string ManifestName(uint64_t id);

// Reads CURRENT and replays its MANIFEST into *state. *exists=false for a new database.
// A torn final record (crash mid-append) is ignored: its edit never took effect. A damaged record
// that is followed by more data is reported as Corruption.
Status RecoverManifest(const std::string& dir, ManifestState* state, bool* exists);

// Writes MANIFEST-<id> holding a snapshot of state, fsyncs it, then points CURRENT at it.
Status InstallNewManifest(const std::string& dir, uint64_t id, const ManifestState& state,
                          std::unique_ptr<ManifestWriter>* out);

}  // namespace lsm
