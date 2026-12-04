#pragma once

#include <string>
#include <string_view>

// Crash injection for tests. A test helper process arms one named point; when the engine reaches
// it, the process exits at once with exit code 3: no stdio flush, no destructors, no cleanup.
// That is as close to "power cut at this line" as a process-level test can get.
namespace lsm::fault {

constexpr int kCrashExitCode = 3;

// Arm before opening the DB (not thread-safe against concurrent Point calls). The process
// crashes on hit number skip+1 of the point. Empty point disarms.
void Arm(std::string point, int skip = 0);
bool ShouldCrash(std::string_view point);
[[noreturn]] void Crash();
inline void Point(std::string_view point) {
  if (ShouldCrash(point)) Crash();
}

}  // namespace lsm::fault
