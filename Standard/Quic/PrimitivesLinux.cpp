// Primitives.h with OpenSSL's libcrypto, loaded when it is first needed
// (libcrypto.so.3 or .1.1, or the library DUCK_LIBCRYPTO names), so programs
// that never use HTTP/3 do not need it.
#include "Primitives.h"

#include <arpa/inet.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>

// Every function used, with its type: opaque pointers throughout, since only
// the names and the arguments' shapes matter.
#define DUCK_LIBCRYPTO_FUNCTIONS(F)                                                          \
  F(void *, EVP_CIPHER_CTX_new, ())                                                          \
  F(void, EVP_CIPHER_CTX_free, (void *))                                                     \
  F(int, EVP_CIPHER_CTX_set_padding, (void *, int))                                          \
  F(int, EVP_CIPHER_CTX_ctrl, (void *, int, int, void *))                                    \
  F(const void *, EVP_aes_128_gcm, ())                                                       \
  F(const void *, EVP_aes_256_gcm, ())                                                       \
  F(const void *, EVP_aes_128_ecb, ())                                                       \
  F(const void *, EVP_aes_256_ecb, ())                                                       \
  F(int, EVP_CipherInit_ex, (void *, const void *, void *, const uint8_t *, const uint8_t *, int)) \
  F(int, EVP_CipherUpdate, (void *, uint8_t *, int *, const uint8_t *, int))                 \
  F(int, EVP_CipherFinal_ex, (void *, uint8_t *, int *))                                     \
  F(void *, EVP_MD_CTX_new, ())                                                              \
  F(void, EVP_MD_CTX_free, (void *))                                                         \
  F(int, EVP_MD_CTX_copy_ex, (void *, const void *))                                         \
  F(const void *, EVP_sha256, ())                                                            \
  F(const void *, EVP_sha384, ())                                                            \
  F(const void *, EVP_sha512, ())                                                            \
  F(int, EVP_DigestInit_ex, (void *, const void *, void *))                                  \
  F(int, EVP_DigestUpdate, (void *, const void *, size_t))                                   \
  F(int, EVP_DigestFinal_ex, (void *, uint8_t *, unsigned int *))                            \
  F(int, RAND_bytes, (uint8_t *, int))                                                       \
  F(void *, EVP_PKEY_CTX_new_id, (int, void *))                                              \
  F(void *, EVP_PKEY_CTX_new, (void *, void *))                                              \
  F(void, EVP_PKEY_CTX_free, (void *))                                                       \
  F(int, EVP_PKEY_CTX_ctrl_str, (void *, const char *, const char *))                        \
  F(int, EVP_PKEY_keygen_init, (void *))                                                     \
  F(int, EVP_PKEY_keygen, (void *, void **))                                                 \
  F(int, EVP_PKEY_derive_init, (void *))                                                     \
  F(int, EVP_PKEY_derive_set_peer, (void *, void *))                                         \
  F(int, EVP_PKEY_derive, (void *, uint8_t *, size_t *))                                     \
  F(void, EVP_PKEY_free, (void *))                                                           \
  F(int, i2d_PUBKEY, (void *, uint8_t **))                                                   \
  F(void *, d2i_PUBKEY, (void **, const uint8_t **, long))                                   \
  F(void *, BIO_new_file, (const char *, const char *))                                      \
  F(int, BIO_free, (void *))                                                                 \
  F(void *, PEM_read_bio_X509, (void *, void **, void *, void *))                            \
  F(void *, PEM_read_bio_PrivateKey, (void *, void **, void *, void *))                      \
  F(int, i2d_X509, (const void *, uint8_t **))                                               \
  F(void *, d2i_X509, (void **, const uint8_t **, long))                                     \
  F(void, X509_free, (void *))                                                               \
  F(int, X509_check_private_key, (const void *, const void *))                               \
  F(void *, X509_get_pubkey, (void *))                                                       \
  F(const void *, X509_get0_notBefore, (const void *))                                       \
  F(const void *, X509_get0_notAfter, (const void *))                                        \
  F(int, X509_cmp_current_time, (const void *))                                              \
  F(int, EVP_DigestSignInit, (void *, void **, const void *, void *, void *))                \
  F(int, EVP_DigestSign, (void *, uint8_t *, size_t *, const uint8_t *, size_t))             \
  F(int, EVP_DigestVerifyInit, (void *, void **, const void *, void *, void *))              \
  F(int, EVP_DigestVerify, (void *, const uint8_t *, size_t, const uint8_t *, size_t))       \
  F(void *, X509_STORE_new, ())                                                              \
  F(void, X509_STORE_free, (void *))                                                         \
  F(int, X509_STORE_set_default_paths, (void *))                                             \
  F(int, X509_STORE_load_locations, (void *, const char *, const char *))                    \
  F(void *, X509_STORE_CTX_new, ())                                                          \
  F(void, X509_STORE_CTX_free, (void *))                                                     \
  F(int, X509_STORE_CTX_init, (void *, void *, void *, void *))                              \
  F(int, X509_STORE_CTX_set_default, (void *, const char *))                                 \
  F(void *, X509_STORE_CTX_get0_param, (void *))                                             \
  F(int, X509_STORE_CTX_get_error, (void *))                                                 \
  F(int, X509_VERIFY_PARAM_set1_host, (void *, const char *, size_t))                        \
  F(int, X509_VERIFY_PARAM_set1_ip_asc, (void *, const char *))                              \
  F(int, X509_verify_cert, (void *))                                                         \
  F(const char *, X509_verify_cert_error_string, (long))                                     \
  F(void *, OPENSSL_sk_new_null, ())                                                         \
  F(int, OPENSSL_sk_push, (void *, const void *))                                            \
  F(void, OPENSSL_sk_free, (void *))                                                         \
  F(void, ERR_clear_error, ())

namespace duck_quic {
namespace {

struct Functions {
#define DUCK_DECLARE(result, name, arguments) result(*name) arguments;
  DUCK_LIBCRYPTO_FUNCTIONS(DUCK_DECLARE)
#undef DUCK_DECLARE
  // Renamed in OpenSSL 3.
  int (*keyId)(const void *);
  int (*keyBits)(const void *);
} f;

bool loaded = false;
char why[160] = "";
pthread_once_t once = PTHREAD_ONCE_INIT;

void load() {
  const char *candidates[] = {getenv("DUCK_LIBCRYPTO"), "libcrypto.so.3", "libcrypto.so.1.1", "libcrypto.so"};
  void *library = nullptr;
  for (const char *candidate : candidates)
    if (candidate && (library = dlopen(candidate, RTLD_NOW | RTLD_LOCAL)) != nullptr) break;
  if (!library) {
    snprintf(why, sizeof why, "HTTP/3 needs OpenSSL: install libssl3 (or name libcrypto in DUCK_LIBCRYPTO)");
    return;
  }
  bool all = true;
#define DUCK_FIND(result, name, arguments) all = (*reinterpret_cast<void **>(&f.name) = dlsym(library, #name)) != nullptr && all;
  DUCK_LIBCRYPTO_FUNCTIONS(DUCK_FIND)
#undef DUCK_FIND
  auto either = [&](const char *now, const char *before) {
    void *found = dlsym(library, now);
    if (!found) found = dlsym(library, before);
    all = all && found;
    return reinterpret_cast<int (*)(const void *)>(found);
  };
  f.keyId = either("EVP_PKEY_get_base_id", "EVP_PKEY_base_id");
  f.keyBits = either("EVP_PKEY_get_bits", "EVP_PKEY_bits");
  if (!all) snprintf(why, sizeof why, "the OpenSSL library found is too old: HTTP/3 needs OpenSSL 1.1.1 or later");
  loaded = all;
}

const void *digestOf(Sha sha) { return sha == Sha::Sha256 ? f.EVP_sha256() : sha == Sha::Sha384 ? f.EVP_sha384() : f.EVP_sha512(); }

const int KeyRsa = 6, KeyEc = 408, KeyX25519 = 1034, KeyEd25519 = 1087;

} // namespace

bool cryptoReady(char *message, size_t messageSize) {
  pthread_once(&once, load);
  if (!loaded) snprintf(message, messageSize, "%s", why);
  return loaded;
}

void randomBytes(void *out, size_t size) {
  // Without random numbers nothing here is safe, so there is no going on.
  if (f.RAND_bytes(static_cast<uint8_t *>(out), int(size)) != 1) abort();
}

// ------------------------------------------------------------------- AES --

// The key schedule is made once for each direction; after that only the nonce
// changes.
struct Aes {
  void *context = nullptr;
  const void *cipher = nullptr;
  int sealing = -1;  // GCM: which way the context is set up; -1 before either
  uint8_t key[32] = {};
};

Aes *aesNew(const uint8_t *key, size_t keySize, bool gcm) {
  Aes *aes = make<Aes>();
  if (!aes) return nullptr;
  aes->context = f.EVP_CIPHER_CTX_new();
  aes->cipher = gcm ? (keySize == 16 ? f.EVP_aes_128_gcm() : f.EVP_aes_256_gcm())
                    : (keySize == 16 ? f.EVP_aes_128_ecb() : f.EVP_aes_256_ecb());
  memcpy(aes->key, key, keySize);
  bool ok = aes->context != nullptr;
  if (ok && !gcm)
    ok = f.EVP_CipherInit_ex(aes->context, aes->cipher, nullptr, key, nullptr, 1) == 1 &&
         f.EVP_CIPHER_CTX_set_padding(aes->context, 0) == 1;
  if (ok) return aes;
  aesFree(aes);
  return nullptr;
}

void aesFree(Aes *aes) {
  if (!aes) return;
  if (aes->context) f.EVP_CIPHER_CTX_free(aes->context);
  explicit_bzero(aes->key, sizeof aes->key);
  unmake(aes);
}

bool aesBlocks(Aes *aes, uint8_t *out, const uint8_t *in, size_t size) {
  int wrote = 0;
  return f.EVP_CipherUpdate(aes->context, out, &wrote, in, int(size)) == 1 && wrote == int(size);
}

namespace {

const int CtrlGetTag = 0x10, CtrlSetTag = 0x11;

bool gcmStart(Aes *aes, const uint8_t *nonce, Span extra, int sealing) {
  const bool fresh = aes->sealing != sealing;
  aes->sealing = sealing;
  int wrote = 0;
  return f.EVP_CipherInit_ex(aes->context, fresh ? aes->cipher : nullptr, nullptr, fresh ? aes->key : nullptr, nonce, sealing) == 1 &&
         (!extra.size || f.EVP_CipherUpdate(aes->context, nullptr, &wrote, extra.data, int(extra.size)) == 1);
}

} // namespace

bool gcmSeal(Aes *aes, uint8_t *out, const uint8_t *in, size_t size, const uint8_t *nonce, Span extra) {
  int wrote = 0, last = 0;
  return gcmStart(aes, nonce, extra, 1) && (!size || f.EVP_CipherUpdate(aes->context, out, &wrote, in, int(size)) == 1) &&
         f.EVP_CipherFinal_ex(aes->context, out + size, &last) == 1 &&
         f.EVP_CIPHER_CTX_ctrl(aes->context, CtrlGetTag, GcmTag, out + size) == 1;
}

bool gcmOpen(Aes *aes, uint8_t *out, const uint8_t *in, size_t size, const uint8_t *nonce, Span extra) {
  if (size < GcmTag) return false;
  size -= GcmTag;
  uint8_t tag[GcmTag], rest[16];
  memcpy(tag, in + size, sizeof tag);
  int wrote = 0, last = 0;
  return gcmStart(aes, nonce, extra, 0) && (!size || f.EVP_CipherUpdate(aes->context, out, &wrote, in, int(size)) == 1) &&
         f.EVP_CIPHER_CTX_ctrl(aes->context, CtrlSetTag, GcmTag, tag) == 1 &&
         f.EVP_CipherFinal_ex(aes->context, rest, &last) == 1;
}

// ---------------------------------------------------------------- hashes --

struct Hash {
  void *context = nullptr;
  Sha sha = Sha::Sha256;
};

Hash *hashNew(Sha sha) {
  Hash *h = make<Hash>();
  if (!h) return nullptr;
  h->sha = sha;
  h->context = f.EVP_MD_CTX_new();
  if (h->context && f.EVP_DigestInit_ex(h->context, digestOf(sha), nullptr) == 1) return h;
  hashFree(h);
  return nullptr;
}

Hash *hashCopy(const Hash *from) {
  Hash *h = make<Hash>();
  if (!h) return nullptr;
  h->sha = from->sha;
  h->context = f.EVP_MD_CTX_new();
  if (h->context && f.EVP_MD_CTX_copy_ex(h->context, from->context) == 1) return h;
  hashFree(h);
  return nullptr;
}

void hashFree(Hash *h) {
  if (h && h->context) f.EVP_MD_CTX_free(h->context);
  unmake(h);
}

void hashAdd(Hash *h, const void *data, size_t size) { f.EVP_DigestUpdate(h->context, data, size); }

void hashFinish(Hash *h, uint8_t *digest) {
  f.EVP_DigestFinal_ex(h->context, digest, nullptr);
  f.EVP_DigestInit_ex(h->context, digestOf(h->sha), nullptr);
}

bool hashOnce(Sha sha, const void *data, size_t size, uint8_t *digest) {
  Hash *h = hashNew(sha);
  if (!h) return false;
  hashAdd(h, data, size);
  hashFinish(h, digest);
  hashFree(h);
  return true;
}

// ---------------------------------------------------------- key exchange --

// SubjectPublicKeyInfo up to the key's own bytes, which end it: how every
// OpenSSL since 1.1.1 takes and gives public keys.
const uint8_t InfoX25519[] = {0x30, 0x2a, 0x30, 0x05, 0x06, 0x03, 0x2b, 0x65, 0x6e, 0x03, 0x21, 0x00};
const uint8_t InfoP256[] = {0x30, 0x59, 0x30, 0x13, 0x06, 0x07, 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x02, 0x01,
                            0x06, 0x08, 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x03, 0x01, 0x07, 0x03, 0x42, 0x00};

struct Exchange {
  void *key = nullptr;
  Curve curve = Curve::X25519;
};

Exchange *exchangeNew(Curve curve, uint8_t *publicKey) {
  Exchange *e = make<Exchange>();
  if (!e) return nullptr;
  e->curve = curve;
  void *context = f.EVP_PKEY_CTX_new_id(curve == Curve::X25519 ? KeyX25519 : KeyEc, nullptr);
  bool ok = context && f.EVP_PKEY_keygen_init(context) == 1 &&
            (curve == Curve::X25519 || (f.EVP_PKEY_CTX_ctrl_str(context, "ec_paramgen_curve", "P-256") == 1 &&
                                        f.EVP_PKEY_CTX_ctrl_str(context, "ec_param_enc", "named_curve") == 1)) &&
            f.EVP_PKEY_keygen(context, &e->key) == 1;
  if (context) f.EVP_PKEY_CTX_free(context);
  uint8_t info[128], *end = info;
  const size_t keySize = publicKeySize(curve);
  const int size = ok ? f.i2d_PUBKEY(e->key, nullptr) : 0;
  ok = size >= int(keySize) && size <= int(sizeof info) && f.i2d_PUBKEY(e->key, &end) == size;
  if (ok) {
    memcpy(publicKey, info + size - keySize, keySize);
    return e;
  }
  f.ERR_clear_error();
  exchangeFree(e);
  return nullptr;
}

bool exchangeSecret(Exchange *e, Span peer, uint8_t *secret) {
  if (peer.size != publicKeySize(e->curve)) return false;
  uint8_t info[sizeof InfoP256 + MaxPublicKey];
  const size_t head = e->curve == Curve::X25519 ? sizeof InfoX25519 : sizeof InfoP256;
  memcpy(info, e->curve == Curve::X25519 ? InfoX25519 : InfoP256, head);
  memcpy(info + head, peer.data, peer.size);
  const uint8_t *at = info;
  void *other = f.d2i_PUBKEY(nullptr, &at, long(head + peer.size));
  void *context = f.EVP_PKEY_CTX_new(e->key, nullptr);
  size_t size = SharedSecret;
  const bool ok = other && context && f.EVP_PKEY_derive_init(context) == 1 && f.EVP_PKEY_derive_set_peer(context, other) == 1 &&
                  f.EVP_PKEY_derive(context, secret, &size) == 1 && size == SharedSecret;
  if (context) f.EVP_PKEY_CTX_free(context);
  if (other) f.EVP_PKEY_free(other);
  if (!ok) f.ERR_clear_error();
  return ok;  // OpenSSL refuses X25519 points of small order itself
}

void exchangeFree(Exchange *e) {
  if (e && e->key) f.EVP_PKEY_free(e->key);
  unmake(e);
}

// ---------------------------------------------------------- certificates --

Credentials *credentialsLoad(const char *certificate, const char *key, char *message, size_t messageSize) {
  if (!cryptoReady(message, messageSize)) return nullptr;
  Credentials *c = make<Credentials>();
  if (!c) return nullptr;
  void *first = nullptr;
  auto fail = [&](const char *text) -> Credentials * {
    snprintf(message, messageSize, "%s", text);
    if (first) f.X509_free(first);
    f.ERR_clear_error();
    credentialsFree(c);
    return nullptr;
  };
  void *file = f.BIO_new_file(certificate, "rb");
  while (file && c->count < MaxChain) {
    void *x = f.PEM_read_bio_X509(file, nullptr, nullptr, nullptr);
    if (!x) break;
    const int size = f.i2d_X509(x, nullptr);
    Buffer &b = c->chain[c->count];
    b.data = size > 0 ? static_cast<char *>(malloc(size_t(size) + 1)) : nullptr;
    if (b.data) {
      uint8_t *der = reinterpret_cast<uint8_t *>(b.data);
      f.i2d_X509(x, &der);
      b.size = size_t(size);
      b.capacity = b.size + 1;
      c->count++;
    }
    if (!first) first = x;
    else f.X509_free(x);
  }
  if (file) f.BIO_free(file);
  f.ERR_clear_error();  // the end of the file counts as an error
  if (!c->count) return fail("the certificate file holds no PEM CERTIFICATE");
  if (!hashOnce(Sha::Sha256, c->chain[0].data, c->chain[0].size, c->fingerprint)) return fail("out of memory");
  file = f.BIO_new_file(key, "rb");
  if (file) {
    c->key = f.PEM_read_bio_PrivateKey(file, nullptr, nullptr, nullptr);
    f.BIO_free(file);
  }
  if (!c->key) return fail("the key file holds no PEM PRIVATE KEY");
  if (f.X509_check_private_key(first, c->key) != 1) return fail("the key does not match the certificate");
  const int id = f.keyId(c->key), bits = f.keyBits(c->key);
  if (id == KeyRsa)
    c->schemes = bit(Scheme::PssSha256) | bit(Scheme::PssSha384) | bit(Scheme::PssSha512);
  else if (id == KeyEd25519)
    c->schemes = bit(Scheme::Ed25519);
  else if (id == KeyEc && (bits == 256 || bits == 384 || bits == 521))
    c->schemes = bit(bits == 256 ? Scheme::EcdsaP256Sha256 : bits == 384 ? Scheme::EcdsaP384Sha384 : Scheme::EcdsaP521Sha512);
  else
    return fail("HTTP/3 needs an RSA, ECDSA or Ed25519 key");
  f.X509_free(first);
  return c;
}

void credentialsFree(Credentials *c) {
  if (!c) return;
  for (Buffer &b : c->chain) freeBuffer(b);
  if (c->key) f.EVP_PKEY_free(c->key);
  unmake(c);
}

namespace {

constexpr uint32_t PssSchemes = bit(Scheme::PssSha256) | bit(Scheme::PssSha384) | bit(Scheme::PssSha512);

// RSA in TLS 1.3 is always PSS, with a salt as long as the hash.
bool paddingFor(Scheme scheme, void *context) {
  return !(PssSchemes & bit(scheme)) || (f.EVP_PKEY_CTX_ctrl_str(context, "rsa_padding_mode", "pss") > 0 &&
                                         f.EVP_PKEY_CTX_ctrl_str(context, "rsa_pss_saltlen", "digest") > 0);
}

// Ed25519 hashes by itself.
const void *signingDigest(Scheme scheme) { return scheme == Scheme::Ed25519 ? nullptr : digestOf(schemeSha(scheme)); }

} // namespace

bool credentialsSign(Credentials *c, Scheme scheme, Span data, Buffer &signature) {
  void *digest = f.EVP_MD_CTX_new(), *context = nullptr;
  uint8_t raw[1024];
  size_t size = sizeof raw;
  const bool ok = digest && f.EVP_DigestSignInit(digest, &context, signingDigest(scheme), nullptr, c->key) == 1 &&
                  paddingFor(scheme, context) && f.EVP_DigestSign(digest, raw, &size, data.data, data.size) == 1;
  if (digest) f.EVP_MD_CTX_free(digest);
  if (!ok) f.ERR_clear_error();
  return ok && append(signature, raw, size);
}

bool certificateTrusted(const Span *chain, int count, const char *host, Trust trust, const char *trusted,
                        const uint8_t *fingerprint, char *message, size_t messageSize) {
  auto fail = [&](const char *text, const char *detail = "") {
    snprintf(message, messageSize, "%s%s", text, detail);
    f.ERR_clear_error();
    return false;
  };
  if (count < 1) return fail("the server sent no certificate");
  if (count > MaxChain) count = MaxChain;
  void *certificates[MaxChain] = {};
  for (int i = 0; i < count; ++i) {
    const uint8_t *at = chain[i].data;
    certificates[i] = f.d2i_X509(nullptr, &at, long(chain[i].size));
  }
  auto done = [&](bool ok) {
    for (void *x : certificates)
      if (x) f.X509_free(x);
    return ok;
  };
  void *server = certificates[0];
  if (!server) return done(fail("the server's certificate could not be read"));
  if (trust == Trust::Fingerprint) {
    uint8_t digest[32];
    if (!hashOnce(Sha::Sha256, chain[0].data, chain[0].size, digest) || memcmp(digest, fingerprint, 32))
      return done(fail("the server's certificate does not have the expected hash"));
    if (f.X509_cmp_current_time(f.X509_get0_notBefore(server)) >= 0 || f.X509_cmp_current_time(f.X509_get0_notAfter(server)) <= 0)
      return done(fail("the server's certificate is out of date"));
    return done(true);
  }
  void *store = f.X509_STORE_new(), *context = f.X509_STORE_CTX_new(), *others = f.OPENSSL_sk_new_null();
  bool ok = store && context && others;
  if (!ok) fail("out of memory");
  if (ok && trust == Trust::File && f.X509_STORE_load_locations(store, trusted, nullptr) != 1)
    ok = fail("cannot read the trusted certificates in ", trusted);
  if (ok && trust == Trust::System) f.X509_STORE_set_default_paths(store);
  if (ok) {
    for (int i = 1; i < count; ++i)
      if (certificates[i]) f.OPENSSL_sk_push(others, certificates[i]);
    ok = f.X509_STORE_CTX_init(context, store, server, others) == 1;
    f.X509_STORE_CTX_set_default(context, "ssl_server");
    void *parameters = f.X509_STORE_CTX_get0_param(context);
    uint8_t address[16];
    const bool numeric = inet_pton(AF_INET, host, address) == 1 || inet_pton(AF_INET6, host, address) == 1;
    ok = ok && (numeric ? f.X509_VERIFY_PARAM_set1_ip_asc(parameters, host) : f.X509_VERIFY_PARAM_set1_host(parameters, host, 0)) == 1;
    ok = ok && f.X509_verify_cert(context) == 1;
    if (!ok) fail("the server's certificate is not trusted: ", f.X509_verify_cert_error_string(f.X509_STORE_CTX_get_error(context)));
  }
  if (context) f.X509_STORE_CTX_free(context);
  if (store) f.X509_STORE_free(store);
  if (others) f.OPENSSL_sk_free(others);
  return done(ok);
}

bool certificateVerify(Span certificate, Scheme scheme, Span data, Span signature) {
  const uint8_t *at = certificate.data;
  void *x = f.d2i_X509(nullptr, &at, long(certificate.size));
  void *key = x ? f.X509_get_pubkey(x) : nullptr;
  void *digest = f.EVP_MD_CTX_new(), *context = nullptr;
  // The scheme names the curve, so a key on another one is refused.
  const int id = key ? f.keyId(key) : 0, bits = key ? f.keyBits(key) : 0;
  bool ok = scheme == Scheme::Ed25519           ? id == KeyEd25519
            : scheme == Scheme::EcdsaP256Sha256 ? id == KeyEc && bits == 256
            : scheme == Scheme::EcdsaP384Sha384 ? id == KeyEc && bits == 384
            : scheme == Scheme::EcdsaP521Sha512 ? id == KeyEc && bits == 521
                                                : id == KeyRsa;
  ok = ok && digest && f.EVP_DigestVerifyInit(digest, &context, signingDigest(scheme), nullptr, key) == 1 &&
       paddingFor(scheme, context) && f.EVP_DigestVerify(digest, signature.data, signature.size, data.data, data.size) == 1;
  if (digest) f.EVP_MD_CTX_free(digest);
  if (key) f.EVP_PKEY_free(key);
  if (x) f.X509_free(x);
  if (!ok) f.ERR_clear_error();
  return ok;
}

} // namespace duck_quic
