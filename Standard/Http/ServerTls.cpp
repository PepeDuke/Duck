// TLS for HttpServer's connections: SChannel on Windows, OpenSSL on Linux,
// loaded when the first certificate is (libssl.so.3, or DUCK_LIBSSL). Both
// work on buffers, never on the socket: bytes from the network go in, and
// plaintext and bytes to send come out. ALPN offers h2, then http/1.1.
#define _CRT_SECURE_NO_WARNINGS
#include "ServerParts.h"

#include <stdio.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define SECURITY_WIN32
#define SCHANNEL_USE_BLACKLISTS
#include <windows.h>
#include <wincrypt.h>
#include <ncrypt.h>
#include <subauth.h>
#include <schannel.h>
#include <security.h>
#include <sspi.h>
#pragma comment(lib, "secur32.lib")
#pragma comment(lib, "crypt32.lib")
#pragma comment(lib, "ncrypt.lib")
#else
#include <dlfcn.h>
#include <pthread.h>
#endif

namespace duck_http_server {
namespace {

#ifdef _WIN32
bool readFile(const char *path, Buffer &out) {
#ifdef _WIN32
  wchar_t wide[1024];
  if (!MultiByteToWideChar(CP_UTF8, 0, path, -1, wide, 1024)) return false;
  FILE *f = _wfopen(wide, L"rb");
#else
  FILE *f = fopen(path, "rb");
#endif
  if (!f) return false;
  char chunk[4096];
  size_t n;
  while ((n = fread(chunk, 1, sizeof chunk, f)) > 0) append(out, chunk, n);
  fclose(f);
  return out.size > 0;
}
#endif

void say(char *message, size_t size, const char *text, const char *detail = "") {
  snprintf(message, size, "%s%s", text, detail);
}

} // namespace

#ifdef _WIN32
// ================================================================ SChannel ==

struct TlsConfig {
  volatile LONG refs = 1;
  CredHandle credentials;
  PCCERT_CONTEXT certificate = nullptr;
  HCERTSTORE store = nullptr;
  wchar_t keyName[64] = L"";
};

struct TlsSession {
  TlsConfig *config = nullptr;
  CtxtHandle context;
  bool haveContext = false, ready = false;
  Buffer pending;  // received bytes not yet used
  SecPkgContext_StreamSizes sizes = {};
  char protocol[16] = "";
};

namespace {

// The DER bytes of each PEM block labelled `label`, one after another.
bool pemBlocks(const Buffer &pem, const char *label, Buffer *blocks, int maxBlocks, int &count) {
  char begin[64], end[64];
  snprintf(begin, sizeof begin, "-----BEGIN %s-----", label);
  snprintf(end, sizeof end, "-----END %s-----", label);
  count = 0;
  const char *p = pem.data;
  while (count < maxBlocks && (p = strstr(p, begin)) != nullptr) {
    const char *e = strstr(p, end);
    if (!e) return false;
    e += strlen(end);
    DWORD size = 0;
    if (!CryptStringToBinaryA(p, DWORD(e - p), CRYPT_STRING_BASE64HEADER, nullptr, &size, nullptr, nullptr)) return false;
    Buffer &b = blocks[count];
    b.size = 0;
    append(b, "", 0);
    if (b.capacity < size + 1) {
      char *grown = static_cast<char *>(realloc(b.data, size + 1));
      if (!grown) return false;
      b.data = grown;
      b.capacity = size + 1;
    }
    if (!CryptStringToBinaryA(p, DWORD(e - p), CRYPT_STRING_BASE64HEADER, reinterpret_cast<BYTE *>(b.data), &size, nullptr, nullptr))
      return false;
    b.size = size;
    count++;
    p = e;
  }
  return true;
}

volatile LONG keyCounter = 0;

void freeConfig(TlsConfig *c) {
  if (c->credentials.dwLower || c->credentials.dwUpper) FreeCredentialsHandle(&c->credentials);
  if (c->certificate) CertFreeCertificateContext(c->certificate);
  if (c->store) CertCloseStore(c->store, 0);
  if (c->keyName[0]) {
    // The key was stored under a name of our own: remove it.
    NCRYPT_PROV_HANDLE provider = 0;
    NCRYPT_KEY_HANDLE key = 0;
    if (NCryptOpenStorageProvider(&provider, MS_KEY_STORAGE_PROVIDER, 0) == ERROR_SUCCESS) {
      if (NCryptOpenKey(provider, &key, c->keyName, 0, 0) == ERROR_SUCCESS) NCryptDeleteKey(key, 0);
      NCryptFreeObject(provider);
    }
  }
  unmake(c);
}

void putAlpn(unsigned char *buffer, unsigned long &size) {
  // SEC_APPLICATION_PROTOCOLS: the lists' size, then one list: the ALPN
  // extension's id, the protocol list's size, and the list itself.
  static const unsigned char list[] = {2, 'h', '2', 8, 'h', 't', 't', 'p', '/', '1', '.', '1'};
  const unsigned long listsSize = sizeof(SEC_APPLICATION_PROTOCOL_NEGOTIATION_EXT) + sizeof(unsigned short) + sizeof list;
  const SEC_APPLICATION_PROTOCOL_NEGOTIATION_EXT ext = SecApplicationProtocolNegotiationExt_ALPN;
  const unsigned short listSize = sizeof list;
  size_t at = 0;
  memcpy(buffer + at, &listsSize, sizeof listsSize);
  at += sizeof listsSize;
  memcpy(buffer + at, &ext, sizeof ext);
  at += sizeof ext;
  memcpy(buffer + at, &listSize, sizeof listSize);
  at += sizeof listSize;
  memcpy(buffer + at, list, sizeof list);
  at += sizeof list;
  size = (unsigned long)(at);
}

const DWORD AcceptFlags = ASC_REQ_SEQUENCE_DETECT | ASC_REQ_REPLAY_DETECT | ASC_REQ_CONFIDENTIALITY |
                          ASC_REQ_EXTENDED_ERROR | ASC_REQ_ALLOCATE_MEMORY | ASC_REQ_STREAM;

// Runs the handshake over `pending`. TlsMore while it goes on or once it is
// done (`ready`), TlsFailed when it fails.
TlsResult handshake(TlsSession *s, Buffer &wire) {
  for (;;) {
    if (!s->pending.size) return TlsMore;
    unsigned char alpn[64];
    unsigned long alpnSize = 0;
    putAlpn(alpn, alpnSize);
    SecBuffer in[3] = {{(unsigned long)(s->pending.size), SECBUFFER_TOKEN, s->pending.data},
                       {0, SECBUFFER_EMPTY, nullptr},
                       {alpnSize, SECBUFFER_APPLICATION_PROTOCOLS, alpn}};
    SecBufferDesc inDesc = {SECBUFFER_VERSION, s->haveContext ? 2ul : 3ul, in};
    SecBuffer out[1] = {{0, SECBUFFER_TOKEN, nullptr}};
    SecBufferDesc outDesc = {SECBUFFER_VERSION, 1, out};
    DWORD attributes = 0;
    const SECURITY_STATUS status =
        AcceptSecurityContext(&s->config->credentials, s->haveContext ? &s->context : nullptr, &inDesc, AcceptFlags, 0,
                              s->haveContext ? nullptr : &s->context, &outDesc, &attributes, nullptr);
    if (status == SEC_E_INCOMPLETE_MESSAGE) return TlsMore;
    if (out[0].pvBuffer) {
      append(wire, out[0].pvBuffer, out[0].cbBuffer);
      FreeContextBuffer(out[0].pvBuffer);
    }
    if (status != SEC_E_OK && status != SEC_I_CONTINUE_NEEDED) return TlsFailed;
    s->haveContext = true;
    // What the handshake did not use stays for the next step.
    if (in[1].BufferType == SECBUFFER_EXTRA && in[1].cbBuffer)
      consume(s->pending, s->pending.size - in[1].cbBuffer);
    else
      s->pending.size = 0;
    if (status == SEC_E_OK) {
      s->ready = true;
      QueryContextAttributes(&s->context, SECPKG_ATTR_STREAM_SIZES, &s->sizes);
      SecPkgContext_ApplicationProtocol chosen = {};
      if (QueryContextAttributes(&s->context, SECPKG_ATTR_APPLICATION_PROTOCOL, &chosen) == SEC_E_OK &&
          chosen.ProtoNegoStatus == SecApplicationProtocolNegotiationStatus_Success &&
          chosen.ProtocolIdSize < sizeof s->protocol) {
        memcpy(s->protocol, chosen.ProtocolId, chosen.ProtocolIdSize);
        s->protocol[chosen.ProtocolIdSize] = 0;
      }
      return TlsMore;
    }
  }
}

} // namespace

TlsConfig *tlsLoad(const char *certificatePath, const char *keyPath, char *message, size_t messageSize) {
  Buffer certificatePem, keyPem, blocks[8], keyDer[1];
  TlsConfig *c = make<TlsConfig>();
  if (!c) return say(message, messageSize, "out of memory"), nullptr;
  memset(&c->credentials, 0, sizeof c->credentials);
  auto fail = [&](const char *text, const char *detail = "") -> TlsConfig * {
    say(message, messageSize, text, detail);
    freeBuffer(certificatePem);
    freeBuffer(keyPem);
    for (Buffer &b : blocks) freeBuffer(b);
    freeBuffer(keyDer[0]);
    freeConfig(c);
    return nullptr;
  };
  if (!readFile(certificatePath, certificatePem)) return fail("could not read the certificate file ", certificatePath);
  if (!readFile(keyPath, keyPem)) return fail("could not read the key file ", keyPath);
  int count = 0;
  if (!pemBlocks(certificatePem, "CERTIFICATE", blocks, 8, count) || count == 0)
    return fail("the certificate file holds no PEM CERTIFICATE");
  int keys = 0;
  if (!pemBlocks(keyPem, "PRIVATE KEY", keyDer, 1, keys) || keys == 0)
    return fail("the key file holds no PEM PRIVATE KEY (PKCS#8); convert one with: openssl pkey -in key.pem -out key8.pem");

  // The certificate, and the rest of the chain beside it for SChannel to send.
  c->store = CertOpenStore(CERT_STORE_PROV_MEMORY, 0, 0, 0, nullptr);
  if (!c->store) return fail("could not make a certificate store");
  for (int i = 0; i < count; ++i) {
    PCCERT_CONTEXT added = nullptr;
    if (!CertAddEncodedCertificateToStore(c->store, X509_ASN_ENCODING, reinterpret_cast<const BYTE *>(blocks[i].data),
                                          DWORD(blocks[i].size), CERT_STORE_ADD_REPLACE_EXISTING, i == 0 ? &added : nullptr))
      return fail("a certificate in the file is not valid");
    if (i == 0) c->certificate = added;
  }

  // SChannel signs in the system's security process, which reads keys only
  // from a key store, so the key is stored under a name of its own for as
  // long as the certificate is loaded.
  NCRYPT_PROV_HANDLE provider = 0;
  if (NCryptOpenStorageProvider(&provider, MS_KEY_STORAGE_PROVIDER, 0) != ERROR_SUCCESS)
    return fail("could not open the system's key storage");
  _snwprintf(c->keyName, 63, L"Duck HttpServer %lu %ld", GetCurrentProcessId(), InterlockedIncrement(&keyCounter));
  NCryptBuffer nameBuffer = {ULONG((wcslen(c->keyName) + 1) * sizeof(wchar_t)), NCRYPTBUFFER_PKCS_KEY_NAME, c->keyName};
  NCryptBufferDesc parameters = {NCRYPTBUFFER_VERSION, 1, &nameBuffer};
  NCRYPT_KEY_HANDLE key = 0;
  SECURITY_STATUS imported = NCryptImportKey(provider, 0, NCRYPT_PKCS8_PRIVATE_KEY_BLOB, &parameters, &key,
                                             reinterpret_cast<BYTE *>(keyDer[0].data), DWORD(keyDer[0].size),
                                             NCRYPT_OVERWRITE_KEY_FLAG | NCRYPT_DO_NOT_FINALIZE_FLAG);
  if (imported == ERROR_SUCCESS) imported = NCryptFinalizeKey(key, 0);
  if (key) NCryptFreeObject(key);
  NCryptFreeObject(provider);
  if (imported != ERROR_SUCCESS) {
    c->keyName[0] = 0;
    return fail("the private key could not be read: is it PKCS#8, and does it match the certificate?");
  }
  CRYPT_KEY_PROV_INFO info = {};
  info.pwszContainerName = c->keyName;
  info.pwszProvName = const_cast<wchar_t *>(MS_KEY_STORAGE_PROVIDER);
  if (!CertSetCertificateContextProperty(c->certificate, CERT_KEY_PROV_INFO_PROP_ID, 0, &info))
    return fail("could not join the key to the certificate");

  // Newer Windows takes SCH_CREDENTIALS (and so TLS 1.3); older takes
  // SCHANNEL_CRED.
  SCH_CREDENTIALS modern = {};
  modern.dwVersion = SCH_CREDENTIALS_VERSION;
  modern.cCreds = 1;
  modern.paCred = &c->certificate;
  modern.dwFlags = SCH_USE_STRONG_CRYPTO;
  TLS_PARAMETERS parametersTls = {};
  parametersTls.grbitDisabledProtocols = SP_PROT_SSL2 | SP_PROT_SSL3 | SP_PROT_TLS1_0 | SP_PROT_TLS1_1;
  modern.cTlsParameters = 1;
  modern.pTlsParameters = &parametersTls;
  TimeStamp expiry;
  SECURITY_STATUS acquired = AcquireCredentialsHandleW(nullptr, const_cast<wchar_t *>(UNISP_NAME_W), SECPKG_CRED_INBOUND, nullptr,
                                                       &modern, nullptr, nullptr, &c->credentials, &expiry);
  if (acquired != SEC_E_OK) {
    SCHANNEL_CRED old = {};
    old.dwVersion = SCHANNEL_CRED_VERSION;
    old.cCreds = 1;
    old.paCred = &c->certificate;
    old.grbitEnabledProtocols = SP_PROT_TLS1_2_SERVER;
    old.dwFlags = SCH_USE_STRONG_CRYPTO;
    acquired = AcquireCredentialsHandleW(nullptr, const_cast<wchar_t *>(UNISP_NAME_W), SECPKG_CRED_INBOUND, nullptr, &old,
                                         nullptr, nullptr, &c->credentials, &expiry);
  }
  if (acquired != SEC_E_OK) {
    memset(&c->credentials, 0, sizeof c->credentials);
    char code[32];
    snprintf(code, sizeof code, " (0x%08lx)", static_cast<unsigned long>(acquired));
    return fail("SChannel refused the certificate and key", code);
  }
  freeBuffer(certificatePem);
  freeBuffer(keyPem);
  for (Buffer &b : blocks) freeBuffer(b);
  freeBuffer(keyDer[0]);
  return c;
}

void tlsRetain(TlsConfig *c) { InterlockedIncrement(&c->refs); }

void tlsRelease(TlsConfig *c) {
  if (c && InterlockedDecrement(&c->refs) == 0) freeConfig(c);
}

TlsSession *tlsAccept(TlsConfig *config) {
  TlsSession *s = make<TlsSession>();
  if (!s) return nullptr;
  s->config = config;
  tlsRetain(config);
  return s;
}

void tlsFree(TlsSession *s) {
  if (!s) return;
  if (s->haveContext) DeleteSecurityContext(&s->context);
  freeBuffer(s->pending);
  tlsRelease(s->config);
  unmake(s);
}

bool tlsReady(TlsSession *s) { return s->ready; }
const char *tlsProtocol(TlsSession *s) { return s->protocol; }

TlsResult tlsReceive(TlsSession *s, const char *data, size_t size, Buffer &plain, Buffer &wire) {
  append(s->pending, data, size);
  for (;;) {
    if (!s->ready) {
      const TlsResult r = handshake(s, wire);
      if (r != TlsMore || !s->ready) return r;
    }
    if (!s->pending.size) return TlsMore;
    SecBuffer buffers[4] = {{(unsigned long)(s->pending.size), SECBUFFER_DATA, s->pending.data},
                            {0, SECBUFFER_EMPTY, nullptr},
                            {0, SECBUFFER_EMPTY, nullptr},
                            {0, SECBUFFER_EMPTY, nullptr}};
    SecBufferDesc desc = {SECBUFFER_VERSION, 4, buffers};
    const SECURITY_STATUS status = DecryptMessage(&s->context, &desc, 0, nullptr);
    if (status == SEC_E_INCOMPLETE_MESSAGE) return TlsMore;
    if (status == SEC_I_CONTEXT_EXPIRED) return TlsClosed;
    if (status != SEC_E_OK && status != SEC_I_RENEGOTIATE) return TlsFailed;
    size_t extra = 0;
    for (const SecBuffer &b : buffers) {
      if (b.BufferType == SECBUFFER_DATA && b.cbBuffer) append(plain, b.pvBuffer, b.cbBuffer);
      if (b.BufferType == SECBUFFER_EXTRA) extra = b.cbBuffer;
    }
    consume(s->pending, s->pending.size - extra);
    if (status == SEC_I_RENEGOTIATE) {
      // TLS 1.3 messages after the handshake (a key update): the handshake
      // code takes them, with what follows.
      s->ready = false;
      if (!s->pending.size) {
        // AcceptSecurityContext still has to see an empty token.
        SecBuffer in[2] = {{0, SECBUFFER_TOKEN, nullptr}, {0, SECBUFFER_EMPTY, nullptr}};
        SecBufferDesc inDesc = {SECBUFFER_VERSION, 2, in};
        SecBuffer out[1] = {{0, SECBUFFER_TOKEN, nullptr}};
        SecBufferDesc outDesc = {SECBUFFER_VERSION, 1, out};
        DWORD attributes = 0;
        const SECURITY_STATUS again =
            AcceptSecurityContext(&s->config->credentials, &s->context, &inDesc, AcceptFlags, 0, nullptr, &outDesc, &attributes, nullptr);
        if (out[0].pvBuffer) {
          append(wire, out[0].pvBuffer, out[0].cbBuffer);
          FreeContextBuffer(out[0].pvBuffer);
        }
        if (again == SEC_E_OK) s->ready = true;
        else if (again != SEC_I_CONTINUE_NEEDED && again != SEC_E_INCOMPLETE_MESSAGE) return TlsFailed;
      }
    }
  }
}

bool tlsSend(TlsSession *s, const char *data, size_t size, Buffer &wire) {
  if (!s->ready) return false;
  const size_t most = s->sizes.cbMaximumMessage ? s->sizes.cbMaximumMessage : 16384;
  while (size) {
    const size_t part = size < most ? size : most;
    const size_t start = wire.size;
    const size_t total = s->sizes.cbHeader + part + s->sizes.cbTrailer;
    // Room at the end of `wire` to encrypt in place.
    if (!append(wire, nullptr, 0)) return false;
    while (wire.capacity < start + total + 1) {
      const size_t grown = wire.capacity ? wire.capacity * 2 : 4096;
      char *moved = static_cast<char *>(realloc(wire.data, grown));
      if (!moved) return false;
      wire.data = moved;
      wire.capacity = grown;
    }
    char *at = wire.data + start;
    memcpy(at + s->sizes.cbHeader, data, part);
    SecBuffer buffers[4] = {{s->sizes.cbHeader, SECBUFFER_STREAM_HEADER, at},
                            {(unsigned long)(part), SECBUFFER_DATA, at + s->sizes.cbHeader},
                            {s->sizes.cbTrailer, SECBUFFER_STREAM_TRAILER, at + s->sizes.cbHeader + part},
                            {0, SECBUFFER_EMPTY, nullptr}};
    SecBufferDesc desc = {SECBUFFER_VERSION, 4, buffers};
    if (EncryptMessage(&s->context, 0, &desc, 0) != SEC_E_OK) return false;
    wire.size = start + buffers[0].cbBuffer + buffers[1].cbBuffer + buffers[2].cbBuffer;
    wire.data[wire.size] = 0;
    data += part;
    size -= part;
  }
  return true;
}

void tlsShutdown(TlsSession *s, Buffer &wire) {
  if (!s->haveContext) return;
  DWORD type = SCHANNEL_SHUTDOWN;
  SecBuffer token = {sizeof type, SECBUFFER_TOKEN, &type};
  SecBufferDesc tokenDesc = {SECBUFFER_VERSION, 1, &token};
  if (ApplyControlToken(&s->context, &tokenDesc) != SEC_E_OK) return;
  SecBuffer out[1] = {{0, SECBUFFER_TOKEN, nullptr}};
  SecBufferDesc outDesc = {SECBUFFER_VERSION, 1, out};
  DWORD attributes = 0;
  AcceptSecurityContext(&s->config->credentials, &s->context, nullptr, AcceptFlags, 0, nullptr, &outDesc, &attributes, nullptr);
  if (out[0].pvBuffer) {
    append(wire, out[0].pvBuffer, out[0].cbBuffer);
    FreeContextBuffer(out[0].pvBuffer);
  }
}

#else
// ================================================================= OpenSSL ==

namespace {

// The few OpenSSL calls used, found with dlsym; opaque pointers throughout.
struct OpenSsl {
  bool tried = false, loaded = false;
  char why[160] = "";
  int (*OPENSSL_init_ssl)(uint64_t, const void *);
  const void *(*TLS_server_method)();
  void *(*SSL_CTX_new)(const void *);
  void (*SSL_CTX_free)(void *);
  long (*SSL_CTX_ctrl)(void *, int, long, void *);
  uint64_t (*SSL_CTX_set_options)(void *, uint64_t);
  int (*SSL_CTX_use_certificate_chain_file)(void *, const char *);
  int (*SSL_CTX_use_PrivateKey_file)(void *, const char *, int);
  int (*SSL_CTX_check_private_key)(const void *);
  void (*SSL_CTX_set_alpn_select_cb)(void *, int (*)(void *, const unsigned char **, unsigned char *, const unsigned char *,
                                                     unsigned int, void *),
                                     void *);
  int (*SSL_select_next_proto)(unsigned char **, unsigned char *, const unsigned char *, unsigned int, const unsigned char *,
                               unsigned int);
  void *(*SSL_new)(void *);
  void (*SSL_free)(void *);
  void (*SSL_set_bio)(void *, void *, void *);
  void (*SSL_set_accept_state)(void *);
  int (*SSL_do_handshake)(void *);
  int (*SSL_read)(void *, void *, int);
  int (*SSL_write)(void *, const void *, int);
  int (*SSL_get_error)(const void *, int);
  int (*SSL_shutdown)(void *);
  int (*SSL_is_init_finished)(const void *);
  void (*SSL_get0_alpn_selected)(const void *, const unsigned char **, unsigned int *);
  const void *(*BIO_s_mem)();
  void *(*BIO_new)(const void *);
  int (*BIO_write)(void *, const void *, int);
  int (*BIO_read)(void *, void *, int);
  unsigned long (*ERR_get_error)();
  void (*ERR_error_string_n)(unsigned long, char *, size_t);
  void (*ERR_clear_error)();
};

OpenSsl ssl;
pthread_mutex_t sslLock = PTHREAD_MUTEX_INITIALIZER;

bool loadOpenSsl() {
  pthread_mutex_lock(&sslLock);
  if (!ssl.tried) {
    ssl.tried = true;
    const char *named = getenv("DUCK_LIBSSL");
    const char *candidates[] = {named, "libssl.so.3", "libssl.so.1.1", "libssl.so"};
    void *library = nullptr;
    for (const char *candidate : candidates)
      if (candidate && (library = dlopen(candidate, RTLD_NOW | RTLD_LOCAL)) != nullptr) break;
    if (!library) {
      snprintf(ssl.why, sizeof ssl.why, "HTTPS needs OpenSSL: install libssl3 (or name the library in DUCK_LIBSSL)");
    } else {
      bool all = true;
#define DUCK_FIND(f) all = (*reinterpret_cast<void **>(&ssl.f) = dlsym(library, #f)) != nullptr && all
      DUCK_FIND(OPENSSL_init_ssl);
      DUCK_FIND(TLS_server_method);
      DUCK_FIND(SSL_CTX_new);
      DUCK_FIND(SSL_CTX_free);
      DUCK_FIND(SSL_CTX_ctrl);
      DUCK_FIND(SSL_CTX_set_options);
      DUCK_FIND(SSL_CTX_use_certificate_chain_file);
      DUCK_FIND(SSL_CTX_use_PrivateKey_file);
      DUCK_FIND(SSL_CTX_check_private_key);
      DUCK_FIND(SSL_CTX_set_alpn_select_cb);
      DUCK_FIND(SSL_select_next_proto);
      DUCK_FIND(SSL_new);
      DUCK_FIND(SSL_free);
      DUCK_FIND(SSL_set_bio);
      DUCK_FIND(SSL_set_accept_state);
      DUCK_FIND(SSL_do_handshake);
      DUCK_FIND(SSL_read);
      DUCK_FIND(SSL_write);
      DUCK_FIND(SSL_get_error);
      DUCK_FIND(SSL_shutdown);
      DUCK_FIND(SSL_is_init_finished);
      DUCK_FIND(SSL_get0_alpn_selected);
      DUCK_FIND(BIO_s_mem);
      DUCK_FIND(BIO_new);
      DUCK_FIND(BIO_write);
      DUCK_FIND(BIO_read);
      DUCK_FIND(ERR_get_error);
      DUCK_FIND(ERR_error_string_n);
      DUCK_FIND(ERR_clear_error);
#undef DUCK_FIND
      if (!all) {
        snprintf(ssl.why, sizeof ssl.why, "the OpenSSL library found is too old: HTTPS needs OpenSSL 1.1.1 or later");
      } else {
        ssl.OPENSSL_init_ssl(0, nullptr);
        ssl.loaded = true;
      }
    }
  }
  const bool loaded = ssl.loaded;
  pthread_mutex_unlock(&sslLock);
  return loaded;
}

const int SslFiletypePem = 1, SslErrorWantRead = 2, SslErrorWantWrite = 3, SslErrorZeroReturn = 6;
const int SslCtrlSetMinProtoVersion = 123, Tls12Version = 0x0303;
const uint64_t SslOpNoCompression = 0x00020000, SslOpCipherServerPreference = 0x00400000,
               SslOpNoRenegotiation = 0x40000000;

const unsigned char Offered[] = {2, 'h', '2', 8, 'h', 't', 't', 'p', '/', '1', '.', '1'};

int chooseProtocol(void *, const unsigned char **out, unsigned char *outSize, const unsigned char *in, unsigned int inSize, void *) {
  unsigned char *chosen = nullptr;
  // OPENSSL_NPN_NEGOTIATED (1): one of ours the client also offered.
  if (ssl.SSL_select_next_proto(&chosen, outSize, Offered, sizeof Offered, in, inSize) != 1) return 3;  // NOACK
  *out = chosen;
  return 0;  // SSL_TLSEXT_ERR_OK
}

void drain(void *bio, Buffer &wire) {
  char chunk[16384];
  int n;
  while ((n = ssl.BIO_read(bio, chunk, sizeof chunk)) > 0) append(wire, chunk, size_t(n));
}

} // namespace

struct TlsConfig {
  int refs = 1;
  void *context = nullptr;
};

struct TlsSession {
  TlsConfig *config = nullptr;
  void *ssl = nullptr, *in = nullptr, *out = nullptr;
  bool ready = false;
  char protocol[16] = "";
};

TlsConfig *tlsLoad(const char *certificate, const char *key, char *message, size_t messageSize) {
  if (!loadOpenSsl()) {
    say(message, messageSize, ssl.why);
    return nullptr;
  }
  ssl.ERR_clear_error();
  void *context = ssl.SSL_CTX_new(ssl.TLS_server_method());
  if (!context) {
    say(message, messageSize, "OpenSSL could not make a TLS context");
    return nullptr;
  }
  auto fail = [&](const char *text) -> TlsConfig * {
    char detail[200] = "";
    const unsigned long e = ssl.ERR_get_error();
    if (e) {
      detail[0] = ':';
      detail[1] = ' ';
      ssl.ERR_error_string_n(e, detail + 2, sizeof detail - 2);
    }
    say(message, messageSize, text, detail);
    ssl.SSL_CTX_free(context);
    return nullptr;
  };
  ssl.SSL_CTX_ctrl(context, SslCtrlSetMinProtoVersion, Tls12Version, nullptr);
  ssl.SSL_CTX_set_options(context, SslOpNoCompression | SslOpCipherServerPreference | SslOpNoRenegotiation);
  if (ssl.SSL_CTX_use_certificate_chain_file(context, certificate) != 1) return fail("could not read the certificate file");
  if (ssl.SSL_CTX_use_PrivateKey_file(context, key, SslFiletypePem) != 1) return fail("could not read the key file");
  if (ssl.SSL_CTX_check_private_key(context) != 1) return fail("the key does not match the certificate");
  ssl.SSL_CTX_set_alpn_select_cb(context, chooseProtocol, nullptr);
  TlsConfig *c = make<TlsConfig>();
  if (!c) return fail("out of memory");
  c->context = context;
  return c;
}

void tlsRetain(TlsConfig *c) { __atomic_add_fetch(&c->refs, 1, __ATOMIC_ACQ_REL); }

void tlsRelease(TlsConfig *c) {
  if (c && __atomic_sub_fetch(&c->refs, 1, __ATOMIC_ACQ_REL) == 0) {
    ssl.SSL_CTX_free(c->context);
    unmake(c);
  }
}

TlsSession *tlsAccept(TlsConfig *config) {
  TlsSession *s = make<TlsSession>();
  if (!s) return nullptr;
  s->config = config;
  tlsRetain(config);
  s->ssl = ssl.SSL_new(config->context);
  s->in = ssl.BIO_new(ssl.BIO_s_mem());
  s->out = ssl.BIO_new(ssl.BIO_s_mem());
  if (s->ssl && s->in && s->out) {
    ssl.SSL_set_bio(s->ssl, s->in, s->out);  // the session owns both now
    ssl.SSL_set_accept_state(s->ssl);
  }
  return s;
}

void tlsFree(TlsSession *s) {
  if (!s) return;
  if (s->ssl) ssl.SSL_free(s->ssl);
  tlsRelease(s->config);
  unmake(s);
}

bool tlsReady(TlsSession *s) { return s->ready; }
const char *tlsProtocol(TlsSession *s) { return s->protocol; }

TlsResult tlsReceive(TlsSession *s, const char *data, size_t size, Buffer &plain, Buffer &wire) {
  if (!s->ssl) return TlsFailed;
  ssl.ERR_clear_error();
  if (size && ssl.BIO_write(s->in, data, int(size)) != int(size)) return TlsFailed;
  if (!s->ready) {
    const int done = ssl.SSL_do_handshake(s->ssl);
    drain(s->out, wire);
    if (done != 1) {
      const int e = ssl.SSL_get_error(s->ssl, done);
      return e == SslErrorWantRead || e == SslErrorWantWrite ? TlsMore : TlsFailed;
    }
    s->ready = true;
    const unsigned char *chosen = nullptr;
    unsigned int chosenSize = 0;
    ssl.SSL_get0_alpn_selected(s->ssl, &chosen, &chosenSize);
    if (chosen && chosenSize < sizeof s->protocol) {
      memcpy(s->protocol, chosen, chosenSize);
      s->protocol[chosenSize] = 0;
    }
  }
  char chunk[16384];
  for (;;) {
    const int n = ssl.SSL_read(s->ssl, chunk, sizeof chunk);
    if (n > 0) {
      append(plain, chunk, size_t(n));
      continue;
    }
    const int e = ssl.SSL_get_error(s->ssl, n);
    drain(s->out, wire);
    if (e == SslErrorWantRead || e == SslErrorWantWrite) return TlsMore;
    if (e == SslErrorZeroReturn) return TlsClosed;
    return TlsFailed;
  }
}

bool tlsSend(TlsSession *s, const char *data, size_t size, Buffer &wire) {
  if (!s->ready) return false;
  while (size) {
    const int part = int(size < (1u << 30) ? size : (1u << 30));
    const int n = ssl.SSL_write(s->ssl, data, part);
    drain(s->out, wire);
    if (n <= 0) return false;
    data += n;
    size -= size_t(n);
  }
  return true;
}

void tlsShutdown(TlsSession *s, Buffer &wire) {
  if (!s->ssl || !s->ready) return;
  ssl.SSL_shutdown(s->ssl);
  drain(s->out, wire);
}
#endif

} // namespace duck_http_server
