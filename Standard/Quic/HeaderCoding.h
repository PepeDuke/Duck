// The integers and strings HPACK (RFC 7541) and QPACK (RFC 9204) share.
#pragma once
#include "Bytes.h"

namespace duck_quic {

// Builds the Huffman decoding tree, once: before any readString.
void headerCodingPrepare();

// An integer whose first `prefix` bits are in the byte at `p`, which moves
// behind it. False at the end of the input, and for 2^32 and more.
bool readInteger(const uint8_t *&p, const uint8_t *end, int prefix, uint64_t &value);
void writeInteger(Buffer &out, uint64_t value, int prefix, uint8_t flags);

// A string whose length has `prefix` bits, after a bit that says whether it
// is in Huffman code.
bool readString(const uint8_t *&p, const uint8_t *end, int prefix, Buffer &out);
// Never in Huffman code, which every decoder must accept.
void writeString(Buffer &out, const char *text, size_t size, int prefix, uint8_t flags);

} // namespace duck_quic
