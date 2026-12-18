#pragma once
#include <chrono>
#include <cstdio>
#include <cstdlib>

namespace duck {
// With DUCKC_TIMINGS set, phase("name") prints to stderr how long the compiler
// spent since the previous phase mark, to find which stage of a slow compile
// takes the time. Without it, a mark costs one cached check.
// Set at startup, so the first phase includes everything before it.
inline const auto processStart = std::chrono::steady_clock::now();
inline thread_local auto phaseStart = processStart;

inline bool timingEnabled() {
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4996) // Only checks whether the variable is set.
#endif
  static const bool enabled = std::getenv("DUCKC_TIMINGS") != nullptr;
#ifdef _MSC_VER
#pragma warning(pop)
#endif
  return enabled;
}

inline void phase(const char *name) {
  if (!timingEnabled()) return;

  const auto now = std::chrono::steady_clock::now();
  std::fprintf(stderr, "duckc: %-24s %8.3fs\n", name, std::chrono::duration<double>(now - phaseStart).count());
  phaseStart = now;
}
} // namespace duck
