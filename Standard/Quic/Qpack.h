// QPACK (RFC 9204), HTTP/3's header compression, with the static table only:
// our settings give the peer no dynamic table to refer to, and we use none of
// the peer's. It costs some bytes and saves a header block ever having to
// wait for another stream.
#pragma once
#include "Bytes.h"

namespace duck_quic {

typedef void (*QpackField)(void *context, const char *name, size_t nameSize, const char *value, size_t valueSize);

// Decodes one header block, calling `field` for each field in order. False
// when it is not valid, which ends the connection.
bool qpackDecode(const uint8_t *block, size_t size, QpackField field, void *context);

// Encoding: the start of a block, then each field. Names are in lower case.
void qpackBegin(Buffer &out);
void qpackField(Buffer &out, const char *name, size_t nameSize, const char *value, size_t valueSize);
void qpackField(Buffer &out, const char *name, const char *value);
void qpackStatus(Buffer &out, int status);

} // namespace duck_quic
