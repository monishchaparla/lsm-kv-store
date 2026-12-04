#include "fault.h"

#include <atomic>
#include <cstdlib>

namespace lsm::fault {
namespace {
std::string& Armed() {
  static std::string armed;
  return armed;
}

std::atomic<int> g_skip{0};
}  // namespace

void Arm(std::string point, int skip) {
  Armed() = std::move(point);
  g_skip = skip;
}

bool ShouldCrash(std::string_view point) {
  if (Armed().empty() || Armed() != point) return false;
  return g_skip.fetch_sub(1) <= 0;
}

void Crash() { std::_Exit(kCrashExitCode); }

}  // namespace lsm::fault
