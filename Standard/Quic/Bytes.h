// Objects and byte buffers without the C++ runtime, for the HTTP and QUIC
// libraries.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <new>

namespace duck_quic {

// Objects without the C++ runtime's new and delete, which the standard
// runtimes do not link.
template <class T> T *make() {
  void *p = calloc(1, sizeof(T));
  return p ? new (p) T() : nullptr;
}

template <class T> void unmake(T *p) {
  if (!p) return;
  p->~T();
  free(p);
}

// ---------------------------------------------------------------- buffer --

struct Buffer {
  char *data = nullptr;
  size_t size = 0, capacity = 0;
};

inline bool append(Buffer &b, const void *bytes, size_t n) {
  if (b.size + n + 1 > b.capacity) {
    size_t grown = b.capacity ? b.capacity * 2 : 1024;
    while (grown < b.size + n + 1) grown *= 2;
    char *moved = static_cast<char *>(realloc(b.data, grown));
    if (!moved) return false;
    b.data = moved;
    b.capacity = grown;
  }
  if (n) memcpy(b.data + b.size, bytes, n);
  b.size += n;
  b.data[b.size] = 0;
  return true;
}

inline bool appendText(Buffer &b, const char *text) { return append(b, text, strlen(text)); }

// Drops the first n bytes.
inline void consume(Buffer &b, size_t n) {
  if (n >= b.size) {
    b.size = 0;
  } else {
    memmove(b.data, b.data + n, b.size - n);
    b.size -= n;
  }
  if (b.data) b.data[b.size] = 0;
}

inline void freeBuffer(Buffer &b) {
  free(b.data);
  b = Buffer();
}

} // namespace duck_quic
