// What Server.cpp, ServerTls.cpp and Hpack.cpp share: a byte buffer, the TLS
// layer under a connection, and HTTP/2's header compression (HPACK).
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <new>

namespace duck_http_server {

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

// ------------------------------------------------------------------- TLS --
// SChannel on Windows; OpenSSL, loaded when the first certificate is, on
// Linux. A TlsConfig is a certificate and its key, shared by the sessions
// made from it; a TlsSession is one connection's TLS.

struct TlsConfig;
struct TlsSession;

// Reads a PEM certificate chain (the server's certificate first) and a PEM
// private key. Null on failure, with the reason in `message`.
TlsConfig *tlsLoad(const char *certificate, const char *key, char *message, size_t messageSize);
void tlsRetain(TlsConfig *config);
void tlsRelease(TlsConfig *config);

TlsSession *tlsAccept(TlsConfig *config);
void tlsFree(TlsSession *session);

enum TlsResult { TlsMore, TlsClosed, TlsFailed };
// Bytes from the network: what they decrypt to is added to `plain`, and
// what must go back (handshake messages, alerts) to `wire`.
TlsResult tlsReceive(TlsSession *session, const char *data, size_t size, Buffer &plain, Buffer &wire);
// Encrypts `size` bytes onto `wire`. Only once tlsReady.
bool tlsSend(TlsSession *session, const char *data, size_t size, Buffer &wire);
bool tlsReady(TlsSession *session);
// The protocol ALPN agreed on: "h2", "http/1.1", or "" when the client
// offered none.
const char *tlsProtocol(TlsSession *session);
// close_notify, before closing the socket.
void tlsShutdown(TlsSession *session, Buffer &wire);

// ------------------------------------------------------------------ HPACK --

struct HpackEntry {
  char *data;  // name, then value
  size_t nameSize, valueSize;
};

struct Hpack {
  HpackEntry *entries = nullptr;  // a ring; entries[first] is the newest
  size_t capacity = 0, count = 0, first = 0;
  size_t size = 0, maxSize = 4096, limit = 4096;  // limit: SETTINGS_HEADER_TABLE_SIZE
};

typedef void (*HpackField)(void *context, const char *name, size_t nameSize, const char *value, size_t valueSize);

// Decodes one header block, calling `field` for each header in order.
// False on a compression error, which ends the connection.
bool hpackDecode(Hpack &table, const uint8_t *block, size_t size, HpackField field, void *context);
void hpackFree(Hpack &table);
// Builds the Huffman decoding tree; once, before any server thread decodes.
void hpackPrepare();

// Encoding, without the dynamic table or Huffman: a literal header with an
// indexed name (`nameIndex` from the static table) or a new name.
void hpackStatus(Buffer &out, int status);
void hpackHeader(Buffer &out, int nameIndex, const char *name, size_t nameSize, const char *value, size_t valueSize);

} // namespace duck_http_server
