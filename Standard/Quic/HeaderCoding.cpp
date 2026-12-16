#include "HeaderCoding.h"

#include "System.h"

namespace duck_quic {
namespace {

// The Huffman code's length for each symbol (256 is EOS). The code is
// canonical (RFC 7541 Appendix B), so the lengths define it.
const uint8_t HuffmanLengths[257] = {
    13, 23, 28, 28, 28, 28, 28, 28, 28, 24, 30, 28, 28, 30, 28, 28, 28, 28, 28, 28, 28, 28, 30, 28, 28, 28, 28, 28,
    28, 28, 28, 28, 6,  10, 10, 12, 13, 6,  8,  11, 10, 10, 8,  11, 8,  6,  6,  6,  5,  5,  5,  6,  6,  6,  6,  6,
    6,  6,  7,  8,  15, 6,  12, 10, 13, 6,  7,  7,  7,  7,  7,  7,  7,  7,  7,  7,  7,  7,  7,  7,  7,  7,  7,  7,
    7,  7,  7,  7,  8,  7,  8,  13, 19, 13, 14, 6,  15, 5,  6,  5,  6,  5,  6,  6,  6,  5,  7,  7,  6,  6,  6,  5,
    6,  7,  6,  5,  5,  6,  7,  7,  7,  7,  7,  15, 11, 14, 13, 28, 20, 22, 20, 20, 22, 22, 22, 23, 22, 23, 23, 23,
    23, 23, 24, 23, 24, 24, 22, 23, 24, 23, 23, 23, 23, 21, 22, 23, 22, 23, 23, 24, 22, 21, 20, 22, 22, 23, 23, 21,
    23, 22, 22, 24, 21, 22, 23, 23, 21, 21, 22, 21, 23, 22, 23, 23, 20, 22, 22, 22, 23, 22, 22, 23, 26, 26, 20, 19,
    22, 23, 22, 25, 26, 26, 26, 27, 27, 26, 24, 25, 19, 21, 26, 27, 27, 26, 27, 24, 21, 21, 26, 26, 28, 27, 27, 27,
    20, 24, 20, 21, 22, 21, 21, 23, 22, 22, 25, 25, 24, 24, 26, 23, 26, 27, 26, 26, 27, 27, 27, 27, 27, 28, 27, 27,
    27, 27, 27, 26, 30,
};

// The decoding tree: node 0 is the root; a child below 0 is the leaf for
// symbol -child-1, and 0 means no code goes there.
int16_t Tree[512][2];

void buildTree() {
  // Canonical codes: by length, then by symbol.
  uint16_t order[257];
  int n = 0;
  for (int length = 1; length <= 30; ++length)
    for (int symbol = 0; symbol < 257; ++symbol)
      if (HuffmanLengths[symbol] == length) order[n++] = uint16_t(symbol);
  memset(Tree, 0, sizeof Tree);
  int nodes = 1;
  uint32_t code = 0;
  int previous = HuffmanLengths[order[0]];
  for (int i = 0; i < 257; ++i) {
    const int symbol = order[i], length = HuffmanLengths[symbol];
    if (i) code = (code + 1) << (length - previous);
    previous = length;
    int node = 0;
    for (int bit = length - 1; bit > 0; --bit) {
      const int b = (code >> bit) & 1;
      if (!Tree[node][b]) Tree[node][b] = int16_t(nodes++);
      node = Tree[node][b];
    }
    Tree[node][code & 1] = int16_t(-symbol - 1);
  }
}

bool huffmanDecode(const uint8_t *p, size_t size, Buffer &out) {
  int node = 0, depth = 0;
  bool allOnes = true;
  for (size_t i = 0; i < size; ++i) {
    for (int bit = 7; bit >= 0; --bit) {
      const int b = (p[i] >> bit) & 1;
      const int next = Tree[node][b];
      if (next == 0) return false;
      depth++;
      allOnes = allOnes && b;
      if (next < 0) {
        const int symbol = -next - 1;
        if (symbol == 256) return false;  // EOS in a string
        const char c = char(symbol);
        if (!append(out, &c, 1)) return false;
        node = depth = 0;
        allOnes = true;
      } else {
        node = next;
      }
    }
  }
  // Padding: fewer than 8 bits, all ones (a prefix of EOS).
  return depth < 8 && allOnes;
}

} // namespace

void headerCodingPrepare() {
  static Mutex mutex;
  static bool built = false;
  mutex.enter();
  if (!built) buildTree();
  built = true;
  mutex.leave();
}

bool readInteger(const uint8_t *&p, const uint8_t *end, int prefix, uint64_t &value) {
  if (p >= end) return false;
  const uint8_t mask = uint8_t((1 << prefix) - 1);
  value = *p++ & mask;
  if (value < mask) return true;
  int shift = 0;
  for (;;) {
    if (p >= end || shift > 28) return false;
    const uint8_t b = *p++;
    value += uint64_t(b & 0x7F) << shift;
    shift += 7;
    if (!(b & 0x80)) return value < (uint64_t(1) << 32);
  }
}

bool readString(const uint8_t *&p, const uint8_t *end, int prefix, Buffer &out) {
  out.size = 0;
  append(out, "", 0);
  if (p >= end) return false;
  const bool huffman = (*p >> prefix & 1) != 0;
  uint64_t length = 0;
  if (!readInteger(p, end, prefix, length) || length > uint64_t(end - p)) return false;
  const bool ok = huffman ? huffmanDecode(p, size_t(length), out) : append(out, p, size_t(length));
  p += length;
  return ok;
}

void writeInteger(Buffer &out, uint64_t value, int prefix, uint8_t flags) {
  const uint64_t mask = (uint64_t(1) << prefix) - 1;
  if (value < mask) {
    const uint8_t b = uint8_t(flags | value);
    append(out, &b, 1);
    return;
  }
  uint8_t b = uint8_t(flags | mask);
  append(out, &b, 1);
  value -= mask;
  while (value >= 128) {
    b = uint8_t((value & 0x7F) | 0x80);
    append(out, &b, 1);
    value >>= 7;
  }
  b = uint8_t(value);
  append(out, &b, 1);
}

void writeString(Buffer &out, const char *text, size_t size, int prefix, uint8_t flags) {
  writeInteger(out, size, prefix, flags);
  append(out, text, size);
}

} // namespace duck_quic
