// HPACK (RFC 7541), HTTP/2's header compression, for HttpServer: a full
// decoder (static and dynamic tables, Huffman) and a plain encoder that uses
// neither the dynamic table nor Huffman, which every decoder must accept.
#include "ServerParts.h"

namespace duck_http_server {
namespace {

struct StaticEntry {
  const char *name, *value;
};

const StaticEntry StaticTable[61] = {
    {":authority", ""}, {":method", "GET"}, {":method", "POST"}, {":path", "/"}, {":path", "/index.html"},
    {":scheme", "http"}, {":scheme", "https"}, {":status", "200"}, {":status", "204"}, {":status", "206"},
    {":status", "304"}, {":status", "400"}, {":status", "404"}, {":status", "500"}, {"accept-charset", ""},
    {"accept-encoding", "gzip, deflate"}, {"accept-language", ""}, {"accept-ranges", ""}, {"accept", ""},
    {"access-control-allow-origin", ""}, {"age", ""}, {"allow", ""}, {"authorization", ""}, {"cache-control", ""},
    {"content-disposition", ""}, {"content-encoding", ""}, {"content-language", ""}, {"content-length", ""},
    {"content-location", ""}, {"content-range", ""}, {"content-type", ""}, {"cookie", ""}, {"date", ""},
    {"etag", ""}, {"expect", ""}, {"expires", ""}, {"from", ""}, {"host", ""}, {"if-match", ""},
    {"if-modified-since", ""}, {"if-none-match", ""}, {"if-range", ""}, {"if-unmodified-since", ""},
    {"last-modified", ""}, {"link", ""}, {"location", ""}, {"max-forwards", ""}, {"proxy-authenticate", ""},
    {"proxy-authorization", ""}, {"range", ""}, {"referer", ""}, {"refresh", ""}, {"retry-after", ""},
    {"server", ""}, {"set-cookie", ""}, {"strict-transport-security", ""}, {"transfer-encoding", ""},
    {"user-agent", ""}, {"vary", ""}, {"via", ""}, {"www-authenticate", ""},
};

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
bool treeBuilt = false;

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
  treeBuilt = true;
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

bool readString(const uint8_t *&p, const uint8_t *end, Buffer &out) {
  out.size = 0;
  append(out, "", 0);
  if (p >= end) return false;
  const bool huffman = (*p & 0x80) != 0;
  uint64_t length = 0;
  if (!readInteger(p, end, 7, length) || length > uint64_t(end - p)) return false;
  const bool ok = huffman ? huffmanDecode(p, size_t(length), out) : append(out, p, size_t(length));
  p += length;
  return ok;
}

void evict(Hpack &t) {
  const size_t last = (t.first + t.count - 1) % t.capacity;
  t.size -= t.entries[last].nameSize + t.entries[last].valueSize + 32;
  free(t.entries[last].data);
  t.count--;
}

void resize(Hpack &t, size_t maxSize) {
  t.maxSize = maxSize;
  while (t.count && t.size > t.maxSize) evict(t);
}

void insert(Hpack &t, const char *name, size_t nameSize, const char *value, size_t valueSize) {
  const size_t entrySize = nameSize + valueSize + 32;
  while (t.count && t.size + entrySize > t.maxSize) evict(t);
  if (entrySize > t.maxSize) return;  // too large: the table is now empty
  if (t.count == t.capacity) {
    // Grow the ring, keeping its order.
    const size_t grown = t.capacity ? t.capacity * 2 : 16;
    HpackEntry *moved = static_cast<HpackEntry *>(malloc(grown * sizeof(HpackEntry)));
    if (!moved) return;
    for (size_t i = 0; i < t.count; ++i) moved[i] = t.entries[(t.first + i) % t.capacity];
    free(t.entries);
    t.entries = moved;
    t.capacity = grown;
    t.first = 0;
  }
  char *data = static_cast<char *>(malloc(nameSize + valueSize + 1));
  if (!data) return;
  memcpy(data, name, nameSize);
  memcpy(data + nameSize, value, valueSize);
  t.first = (t.first + t.capacity - 1) % t.capacity;
  t.entries[t.first] = {data, nameSize, valueSize};
  t.count++;
  t.size += entrySize;
}

// The entry at a 1-based index across both tables.
bool lookup(const Hpack &t, uint64_t index, const char *&name, size_t &nameSize, const char *&value, size_t &valueSize) {
  if (index == 0) return false;
  if (index <= 61) {
    name = StaticTable[index - 1].name;
    value = StaticTable[index - 1].value;
    nameSize = strlen(name);
    valueSize = strlen(value);
    return true;
  }
  index -= 62;
  if (index >= t.count) return false;
  const HpackEntry &e = t.entries[(t.first + index) % t.capacity];
  name = e.data;
  nameSize = e.nameSize;
  value = e.data + e.nameSize;
  valueSize = e.valueSize;
  return true;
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

void writeString(Buffer &out, const char *text, size_t size) {
  writeInteger(out, size, 7, 0);
  append(out, text, size);
}

} // namespace

bool hpackDecode(Hpack &t, const uint8_t *block, size_t size, HpackField field, void *context) {
  const uint8_t *p = block, *end = block + size;
  Buffer name, value;
  bool ok = true, fieldsSeen = false;
  while (ok && p < end) {
    const uint8_t first = *p;
    const char *n, *v;
    size_t ns, vs;
    if (first & 0x80) {  // indexed
      uint64_t index;
      ok = readInteger(p, end, 7, index) && lookup(t, index, n, ns, v, vs);
      if (ok) field(context, n, ns, v, vs);
      fieldsSeen = true;
    } else if ((first & 0xE0) == 0x20) {  // dynamic table size update, before any field
      uint64_t maxSize;
      ok = !fieldsSeen && readInteger(p, end, 5, maxSize) && maxSize <= t.limit;
      if (ok) resize(t, size_t(maxSize));
    } else {
      const bool indexing = (first & 0xC0) == 0x40;
      uint64_t index;
      ok = readInteger(p, end, indexing ? 6 : 4, index);
      if (!ok) break;
      if (index) {
        ok = lookup(t, index, n, ns, v, vs);
        if (!ok) break;
        name.size = 0;
        ok = append(name, n, ns);
      } else {
        ok = readString(p, end, name);
      }
      ok = ok && readString(p, end, value);
      if (!ok) break;
      field(context, name.data ? name.data : "", name.size, value.data ? value.data : "", value.size);
      if (indexing) insert(t, name.data ? name.data : "", name.size, value.data ? value.data : "", value.size);
      fieldsSeen = true;
    }
  }
  freeBuffer(name);
  freeBuffer(value);
  return ok;
}

void hpackPrepare() {
  if (!treeBuilt) buildTree();
}

void hpackFree(Hpack &t) {
  while (t.count) evict(t);
  free(t.entries);
  t = Hpack();
}

void hpackStatus(Buffer &out, int status) {
  int index = 0;
  switch (status) {
  case 200: index = 8; break;
  case 204: index = 9; break;
  case 206: index = 10; break;
  case 304: index = 11; break;
  case 400: index = 12; break;
  case 404: index = 13; break;
  case 500: index = 14; break;
  default: break;
  }
  if (index) {
    writeInteger(out, uint64_t(index), 7, 0x80);
    return;
  }
  char digits[4];
  digits[0] = char('0' + status / 100 % 10);
  digits[1] = char('0' + status / 10 % 10);
  digits[2] = char('0' + status % 10);
  hpackHeader(out, 8, nullptr, 0, digits, 3);
}

void hpackHeader(Buffer &out, int nameIndex, const char *name, size_t nameSize, const char *value, size_t valueSize) {
  // Literal without indexing: 0000 and a 4-bit name index (0: a new name).
  writeInteger(out, uint64_t(nameIndex), 4, 0);
  if (!nameIndex) writeString(out, name, nameSize);
  writeString(out, value, valueSize);
}

} // namespace duck_http_server
