#include "Qpack.h"

#include "HeaderCoding.h"

namespace duck_quic {
namespace {

struct Entry {
  const char *name, *value;
};

// RFC 9204, Appendix A.
const Entry Table[] = {
    {":authority", ""}, {":path", "/"}, {"age", "0"}, {"content-disposition", ""}, {"content-length", "0"},
    {"cookie", ""}, {"date", ""}, {"etag", ""}, {"if-modified-since", ""}, {"if-none-match", ""},
    {"last-modified", ""}, {"link", ""}, {"location", ""}, {"referer", ""}, {"set-cookie", ""},
    {":method", "CONNECT"}, {":method", "DELETE"}, {":method", "GET"}, {":method", "HEAD"}, {":method", "OPTIONS"},
    {":method", "POST"}, {":method", "PUT"}, {":scheme", "http"}, {":scheme", "https"}, {":status", "103"},
    {":status", "200"}, {":status", "304"}, {":status", "404"}, {":status", "503"}, {"accept", "*/*"},
    {"accept", "application/dns-message"}, {"accept-encoding", "gzip, deflate, br"}, {"accept-ranges", "bytes"},
    {"access-control-allow-headers", "cache-control"}, {"access-control-allow-headers", "content-type"},
    {"access-control-allow-origin", "*"}, {"cache-control", "max-age=0"}, {"cache-control", "max-age=2592000"},
    {"cache-control", "max-age=604800"}, {"cache-control", "no-cache"}, {"cache-control", "no-store"},
    {"cache-control", "public, max-age=31536000"}, {"content-encoding", "br"}, {"content-encoding", "gzip"},
    {"content-type", "application/dns-message"}, {"content-type", "application/javascript"},
    {"content-type", "application/json"}, {"content-type", "application/x-www-form-urlencoded"},
    {"content-type", "image/gif"}, {"content-type", "image/jpeg"}, {"content-type", "image/png"},
    {"content-type", "text/css"}, {"content-type", "text/html; charset=utf-8"}, {"content-type", "text/plain"},
    {"content-type", "text/plain;charset=utf-8"}, {"range", "bytes=0-"},
    {"strict-transport-security", "max-age=31536000"},
    {"strict-transport-security", "max-age=31536000; includesubdomains"},
    {"strict-transport-security", "max-age=31536000; includesubdomains; preload"}, {"vary", "accept-encoding"},
    {"vary", "origin"}, {"x-content-type-options", "nosniff"}, {"x-xss-protection", "1; mode=block"},
    {":status", "100"}, {":status", "204"}, {":status", "206"}, {":status", "302"}, {":status", "400"},
    {":status", "403"}, {":status", "421"}, {":status", "425"}, {":status", "500"}, {"accept-language", ""},
    {"access-control-allow-credentials", "FALSE"}, {"access-control-allow-credentials", "TRUE"},
    {"access-control-allow-headers", "*"}, {"access-control-allow-methods", "get"},
    {"access-control-allow-methods", "get, post, options"}, {"access-control-allow-methods", "options"},
    {"access-control-expose-headers", "content-length"}, {"access-control-request-headers", "content-type"},
    {"access-control-request-method", "get"}, {"access-control-request-method", "post"}, {"alt-svc", "clear"},
    {"authorization", ""}, {"content-security-policy", "script-src 'none'; object-src 'none'; base-uri 'none'"},
    {"early-data", "1"}, {"expect-ct", ""}, {"forwarded", ""}, {"if-range", ""}, {"origin", ""},
    {"purpose", "prefetch"}, {"server", ""}, {"timing-allow-origin", "*"}, {"upgrade-insecure-requests", "1"},
    {"user-agent", ""}, {"x-forwarded-for", ""}, {"x-frame-options", "deny"}, {"x-frame-options", "sameorigin"},
};
constexpr uint64_t Entries = sizeof Table / sizeof *Table;
static_assert(Entries == 99, "the QPACK static table has 99 entries");

} // namespace

bool qpackDecode(const uint8_t *block, size_t size, QpackField field, void *context) {
  const uint8_t *p = block, *end = block + size;
  uint64_t count, base;
  // Any count but 0 asks for dynamic entries, and there are none.
  if (!readInteger(p, end, 8, count) || count || !readInteger(p, end, 7, base)) return false;
  Buffer name, value;
  bool ok = true;
  while (ok && p < end) {
    const uint8_t first = *p;
    if (first & 0x80) {  // an entry of a table: 1, static, index
      uint64_t index;
      ok = (first & 0x40) && readInteger(p, end, 6, index) && index < Entries;
      if (ok) field(context, Table[index].name, strlen(Table[index].name), Table[index].value, strlen(Table[index].value));
    } else if (first & 0x40) {  // a value for an entry's name: 01, never indexed, static, index
      uint64_t index;
      ok = (first & 0x10) && readInteger(p, end, 4, index) && index < Entries && readString(p, end, 7, value);
      if (ok) field(context, Table[index].name, strlen(Table[index].name), value.data, value.size);
    } else if (first & 0x20) {  // a name and a value: 001, never indexed, Huffman, length
      ok = readString(p, end, 3, name) && readString(p, end, 7, value);
      if (ok) field(context, name.data, name.size, value.data, value.size);
    } else {
      ok = false;  // dynamic entries after the base
    }
  }
  freeBuffer(name);
  freeBuffer(value);
  return ok;
}

void qpackBegin(Buffer &out) {
  static const char none[2] = {0, 0};  // no dynamic entries, base 0
  append(out, none, 2);
}

void qpackField(Buffer &out, const char *name, size_t nameSize, const char *value, size_t valueSize) {
  int named = -1;
  for (int i = 0; i < int(Entries); ++i) {
    if (strncmp(Table[i].name, name, nameSize) || Table[i].name[nameSize]) continue;
    if (strlen(Table[i].value) == valueSize && !memcmp(Table[i].value, value, valueSize)) {
      writeInteger(out, uint64_t(i), 6, 0xC0);
      return;
    }
    if (named < 0) named = i;
  }
  if (named >= 0) writeInteger(out, uint64_t(named), 4, 0x50);
  else writeString(out, name, nameSize, 3, 0x20);
  writeString(out, value, valueSize, 7, 0);
}

void qpackField(Buffer &out, const char *name, const char *value) { qpackField(out, name, strlen(name), value, strlen(value)); }

void qpackStatus(Buffer &out, int status) {
  const char digits[4] = {char('0' + status / 100 % 10), char('0' + status / 10 % 10), char('0' + status % 10), 0};
  qpackField(out, ":status", digits);
}

} // namespace duck_quic
