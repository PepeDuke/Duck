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
        ok = readString(p, end, 7, name);
      }
      ok = ok && readString(p, end, 7, value);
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
  if (!nameIndex) writeString(out, name, nameSize, 7, 0);
  writeString(out, value, valueSize, 7, 0);
}

} // namespace duck_http_server
