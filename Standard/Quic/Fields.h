// The header fields of one HTTP/2 or HTTP/3 message, checked as they are
// decoded: both protocols have the same rules.
#pragma once
#include "Bytes.h"

namespace duck_quic {

// A request's line and headers together; more is refused with 431.
constexpr size_t MaxHeader = 16 * 1024;

struct Fields {
  // What the message is, set before decoding. An extended CONNECT (RFC 9220)
  // has a :protocol, which only a server that offers it takes.
  bool response = false, extended = false;
  size_t limit = MaxHeader;

  Buffer method, scheme, path, authority, protocol, status;
  Buffer lines;  // "name: value\r\n" each
  Buffer cookies;
  bool regular = false, malformed = false;
  size_t total = 0;  // over the limit, the rest is dropped
  int64_t length = -1;  // content-length
};

// A decoder calls this for each field; `fields` is a Fields.
void collectField(void *fields, const char *name, size_t nameSize, const char *value, size_t valueSize);
void freeFields(Fields &fields);

// Whether a byte may be in a header's name or a method.
bool tokenByte(unsigned char c);

} // namespace duck_quic
