// TLS 1.3 for QUIC: picotls' handshake over the system's cryptography
// (Primitives.h), joined to ngtcp2. Everything here runs on the engine's
// thread.
#pragma once
#include <ngtcp2/ngtcp2.h>
#include <ngtcp2/ngtcp2_crypto.h>
#include <picotls.h>

#include "Primitives.h"

namespace duck_quic {

// What a listener's connections share: its certificate. Kept by each of
// them, so a reload only changes later connections.
struct TlsContext {
  ptls_context_t settings;
  ptls_iovec_t chain[MaxChain];
  Credentials *credentials;
  int refs;
};

// One connection's handshake.
struct Tls {
  TlsContext *context;
  ngtcp2_conn *connection;
  ptls_t *handshake;
  ptls_handshake_properties_t properties;
  ptls_raw_extension_t extensions[2];
  uint8_t parameters[256];  // our transport parameters, as the extension holds them
  // The server's certificates, as a client got them. The handshake proves the
  // server has their key; whether to trust them is asked afterwards
  // (Quic.cpp), since the answer may take a download.
  Buffer chain[MaxChain];
  int chainCount;
};

TlsContext *tlsServerContext(Credentials *credentials);  // takes the reference
void tlsRelease(TlsContext *context);

Tls *tlsServer(TlsContext *context, ngtcp2_conn *connection);
// `name` is the host asked for, or null for a numeric address.
Tls *tlsClient(ngtcp2_conn *connection, const char *name);
bool tlsIsHttp3(Tls *tls);  // whether both sides agreed on "h3"
void tlsFree(Tls *tls);

} // namespace duck_quic
