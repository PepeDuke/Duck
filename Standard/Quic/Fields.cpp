#include "Fields.h"

namespace duck_quic {

bool tokenByte(unsigned char c) {
  return c > 0x20 && c < 0x7F && !strchr("\"(),/:;<=>?@[\\]{}", c);
}

void collectField(void *context, const char *name, size_t nameSize, const char *value, size_t valueSize) {
  Fields &f = *static_cast<Fields *>(context);
  f.total += nameSize + valueSize + 32;
  if (f.total > f.limit) return;
  for (size_t i = 0; i < valueSize; ++i)
    if (value[i] == 0 || value[i] == '\r' || value[i] == '\n') f.malformed = true;
  if (!nameSize) {
    f.malformed = true;
    return;
  }
  auto is = [&](const char *text) { return nameSize == strlen(text) && !memcmp(name, text, nameSize); };
  if (name[0] == ':') {
    Buffer *slot = f.response ? (is(":status") ? &f.status : nullptr)
                   : is(":method") ? &f.method
                   : is(":scheme") ? &f.scheme
                   : is(":path") ? &f.path
                   : is(":authority") ? &f.authority
                   : f.extended && is(":protocol") ? &f.protocol
                                                   : nullptr;
    if (!slot || f.regular || slot->data) {
      f.malformed = true;  // unknown, after a regular header, or twice
      return;
    }
    append(*slot, value, valueSize);
    return;
  }
  f.regular = true;
  for (size_t i = 0; i < nameSize; ++i)
    if (!tokenByte(static_cast<unsigned char>(name[i])) || (name[i] >= 'A' && name[i] <= 'Z')) f.malformed = true;
  if (is("connection") || is("keep-alive") || is("proxy-connection") || is("transfer-encoding") || is("upgrade")) {
    f.malformed = true;
    return;
  }
  if (is("te") && !(valueSize == 8 && !memcmp(value, "trailers", 8))) f.malformed = true;
  if (is("cookie") && !f.response) {
    // HTTP/2 may split cookies; HTTP/1 has one header.
    if (f.cookies.size) append(f.cookies, "; ", 2);
    append(f.cookies, value, valueSize);
    return;
  }
  if (is("content-length")) {
    int64_t n = 0;
    if (!valueSize) f.malformed = true;
    for (size_t i = 0; i < valueSize; ++i) {
      if (value[i] < '0' || value[i] > '9') f.malformed = true;
      else if (n < 1000000000000000) n = n * 10 + (value[i] - '0');  // larger is refused by MaxBody anyway
    }
    if (f.length >= 0 && f.length != n) f.malformed = true;
    f.length = n;
  }
  append(f.lines, name, nameSize);
  append(f.lines, ": ", 2);
  append(f.lines, value, valueSize);
  append(f.lines, "\r\n", 2);
}

void freeFields(Fields &f) {
  freeBuffer(f.method);
  freeBuffer(f.scheme);
  freeBuffer(f.path);
  freeBuffer(f.authority);
  freeBuffer(f.protocol);
  freeBuffer(f.status);
  freeBuffer(f.lines);
  freeBuffer(f.cookies);
}

} // namespace duck_quic
