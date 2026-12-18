#include "Syntax.h"
#include <mutex>

namespace duck::nodes {
namespace {
// A block is rounded up to a multiple of Grain bytes, and each size class has
// its own free list. Larger blocks go to the general heap.
constexpr std::size_t Grain = 16, Classes = 64, ChunkBytes = 256 * 1024;

struct FreeBlock {
  FreeBlock *next;
  FreeBlock *nextBatch; // Only in the first block of a shared batch.
};
static_assert(sizeof(FreeBlock) <= Grain, "every block can hold the links");

// A worker can retire after using only a few bytes of its last chunk.
// Keep its tail in the tail itself, ready for another worker of any class.
struct Tail {
  Tail *next;
  char *end;
};
static_assert(sizeof(Tail) <= Grain, "the smallest tail can hold its links");

// Blocks move between threads in batches of at most this many, so a process
// that compiles again and again spreads them over its threads instead of
// giving all to one, and handing them over never walks a list.
constexpr std::size_t BatchBlocks = 4096;

// Free blocks other threads can take: those of ended threads, and what a
// thread freed beyond one batch.
struct Shared {
  std::mutex lock;
  FreeBlock *batches[Classes] = {};
  Tail *tails = nullptr;
};

Shared &shared() {
  static Shared pool;
  return pool;
}

// One thread's free lists and the unused end of its current chunk. A block
// freed on a thread joins that thread's lists, whichever thread made it, so
// no list is ever touched by two threads and none needs a lock.
struct Cache {
  FreeBlock *free[Classes] = {};
  std::size_t freed[Classes] = {}; // Blocks added to `free` since it was last empty or shared.
  char *next = nullptr, *end = nullptr;

  void share(Shared &pool, std::size_t c) {
    free[c]->nextBatch = pool.batches[c];
    pool.batches[c] = free[c];
    free[c] = nullptr;
    freed[c] = 0;
  }
  ~Cache() {
    auto &pool = shared();
    std::lock_guard<std::mutex> guard(pool.lock);
    for (std::size_t c = 0; c < Classes; ++c)
      if (free[c]) share(pool, c);

    if (next && std::size_t(end - next) >= (Classes - 1) * Grain)
      pool.tails = new (next) Tail{pool.tails, end};
  }
};

thread_local Cache cache;
} // namespace

void *allocate(std::size_t bytes) {
  const std::size_t sizeClass = (bytes + Grain - 1) / Grain;

  if (sizeClass == 0 || sizeClass >= Classes) return ::operator new(bytes);

  auto &own = cache;

  if (auto *block = own.free[sizeClass]) {
    own.free[sizeClass] = block->next;
    return block;
  }

  const std::size_t size = sizeClass * Grain;

  if (!own.next || static_cast<std::size_t>(own.end - own.next) < size) {
    // The chunk is used up: first take what ended threads left of this size,
    // then any remaining tail before starting a new chunk.
    {
      auto &pool = shared();
      std::lock_guard<std::mutex> guard(pool.lock);

      if (auto *block = pool.batches[sizeClass]) {
        pool.batches[sizeClass] = block->nextBatch;
        own.free[sizeClass] = block->next;
        own.freed[sizeClass] = 0;
        return block;
      }

      if (auto *tail = pool.tails) {
        pool.tails = tail->next;
        own.end = tail->end;
        auto *block = reinterpret_cast<char *>(tail);
        own.next = block + size;
        return block;
      }
    }

    own.next = static_cast<char *>(::operator new(ChunkBytes));
    own.end = own.next + ChunkBytes;
  }

  void *block = own.next;
  own.next += size;
  return block;
}

void release(void *block, std::size_t bytes) noexcept {
  const std::size_t sizeClass = (bytes + Grain - 1) / Grain;

  if (sizeClass == 0 || sizeClass >= Classes) {
    ::operator delete(block);
    return;
  }

  auto *freed = static_cast<FreeBlock *>(block);
  freed->next = cache.free[sizeClass];
  cache.free[sizeClass] = freed;

  if (++cache.freed[sizeClass] >= BatchBlocks) {
    auto &pool = shared();
    std::lock_guard<std::mutex> guard(pool.lock);
    cache.share(pool, sizeClass);
  }
}
} // namespace duck::nodes
