// What Server.cpp, ServerTls.cpp and Hpack.cpp share: the TLS layer under a
// connection, and HTTP/2's header compression (HPACK).
#pragma once
#include "../Quic/Fields.h"
#include "../Quic/HeaderCoding.h"

namespace duck_http_server {

using namespace duck_quic;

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

// Encoding, without the dynamic table or Huffman: a literal header with an
// indexed name (`nameIndex` from the static table) or a new name.
void hpackStatus(Buffer &out, int status);
void hpackHeader(Buffer &out, int nameIndex, const char *name, size_t nameSize, const char *value, size_t valueSize);

} // namespace duck_http_server
