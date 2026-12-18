#pragma once
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <exception>
#include <system_error>
#include <thread>
#include <vector>

namespace duck {
// Leave room for concurrent modules and clang on large build machines.
inline const size_t Workers = std::clamp<size_t>(std::thread::hardware_concurrency(), 1, 8);

// Runs work(i) once for every i in [0, count) on up to `workers` threads, and
// returns when all have finished. The calling thread participates too.
// Keep expected per-item failures in order in the caller. An unexpected
// exception is rethrown only after joining all the workers.
template <class Work> void parallelFor(size_t count, Work work, size_t workers = Workers) {
  if (!count) return;
  workers = std::clamp<size_t>(workers, 1, count);
  if (workers == 1) {
    for (size_t i = 0; i < count; ++i) work(i);
    return;
  }

  std::atomic<size_t> next{0};
  std::vector<std::exception_ptr> failures(workers);
  auto run = [&](size_t worker) {
    try {
      for (;;) {
        const auto i = next.fetch_add(1, std::memory_order_relaxed);
        if (i >= count) break;
        work(i);
      }
    } catch (...) {
      failures[worker] = std::current_exception();
    }
  };
  std::vector<std::thread> threads;
  threads.reserve(workers - 1);
  try {
    for (size_t t = 1; t < workers; ++t) threads.emplace_back(run, t);
  } catch (const std::system_error &) {
    // At the system thread limit the existing workers can finish the queue.
  } catch (...) {
    for (auto &thread : threads) thread.join();
    throw;
  }

  run(0);
  for (auto &thread : threads) thread.join();
  for (const auto &failure : failures)
    if (failure) std::rethrow_exception(failure);
}
} // namespace duck
