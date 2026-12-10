// Runs duckc's compile-time deterministic Math (DeterministicMath.h) over the
// same inputs as the harness in deterministic_math.py and prints a hash of
// the results, so the two can be compared bit for bit.
//   duck_math_eval NAME STEP PAIRS
#include "DeterministicMath.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace {
float fromBits(uint32_t u) {
  float f;
  std::memcpy(&f, &u, sizeof f);
  return f;
}
uint32_t toBits(float f) {
  uint32_t u;
  std::memcpy(&u, &f, sizeof u);
  return (u & 0x7FFFFFFFu) > 0x7F800000u ? 0x7FC00000u : u; // one NaN
}
// Keep these inputs identical to the harness in deterministic_math.py.
const uint32_t Specials[] = {0x00000000u, 0x80000000u, 0x7F800000u, 0xFF800000u, 0x7FC00000u, 0x3F800000u,
                             0xBF800000u, 0x3F000000u, 0x40490FDBu, 0x3FC90FDBu, 0x00000001u, 0x007FFFFFu,
                             0x7F7FFFFFu, 0x40000000u, 0xC0400000u, 0x4B800000u, 0xBE800000u, 0x42B17218u};
} // namespace

int main(int argc, char **argv) {
  if (argc != 4) return 2;
  const std::string name = argv[1];
  const uint64_t step = std::strtoull(argv[2], nullptr, 10), pairs = std::strtoull(argv[3], nullptr, 10);
  uint64_t hash = 1469598103934665603ull, count = 0;
  auto add = [&](float r) {
    uint32_t u = toBits(r);
    for (int i = 0; i < 4; ++i) hash = (hash ^ ((u >> (8 * i)) & 0xFFu)) * 1099511628211ull;
    ++count;
  };
  const size_t specials = sizeof Specials / sizeof Specials[0];
  if (duck::deterministicMathArity(name) == 1) {
    for (uint64_t u = 0; u < 0x100000000ull; u += step) add(duck::deterministicMath(name, fromBits(static_cast<uint32_t>(u)), 0.0f));
    for (size_t i = 0; i < specials; ++i) add(duck::deterministicMath(name, fromBits(Specials[i]), 0.0f));
  } else {
    uint64_t state = 0x9E3779B97F4A7C15ull;
    for (uint64_t i = 0; i < pairs; ++i) {
      state = state * 6364136223846793005ull + 1442695040888963407ull;
      add(duck::deterministicMath(name, fromBits(static_cast<uint32_t>(state >> 32)), fromBits(static_cast<uint32_t>(state))));
    }
    for (size_t i = 0; i < specials; ++i)
      for (size_t j = 0; j < specials; ++j) add(duck::deterministicMath(name, fromBits(Specials[i]), fromBits(Specials[j])));
  }
  std::printf("%llu %016llx\n", static_cast<unsigned long long>(count), static_cast<unsigned long long>(hash));
  return 0;
}
