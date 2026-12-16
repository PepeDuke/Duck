// TLS 1.3 for QUIC (Tls.h). The first half gives picotls its algorithms; the
// second is what ngtcp2 calls a crypto backend, the functions its own
// crypto/picotls/picotls.c would define.
#include "Tls.h"

namespace duck_quic {
namespace {

// ---------------------------------------------------------- key exchange --

constexpr Curve curveOf(const ptls_key_exchange_algorithm_t *algorithm) { return Curve(algorithm->data); }

struct KeyShare {
  ptls_key_exchange_context_t base;
  Exchange *exchange;
  uint8_t publicKey[MaxPublicKey];
};

bool copyOut(ptls_iovec_t *out, const uint8_t *bytes, size_t size) {
  uint8_t *copy = static_cast<uint8_t *>(malloc(size));
  if (!copy) return false;
  memcpy(copy, bytes, size);
  *out = ptls_iovec_init(copy, size);
  return true;
}

int agree(Exchange *exchange, ptls_iovec_t *secret, ptls_iovec_t peer) {
  uint8_t agreed[SharedSecret];
  if (!exchangeSecret(exchange, {peer.base, peer.len}, agreed)) return PTLS_ALERT_ILLEGAL_PARAMETER;
  const bool ok = copyOut(secret, agreed, sizeof agreed);
  ptls_clear_memory(agreed, sizeof agreed);
  return ok ? 0 : PTLS_ERROR_NO_MEMORY;
}

int onExchange(ptls_key_exchange_context_t **context, int release, ptls_iovec_t *secret, ptls_iovec_t peer) {
  KeyShare *share = reinterpret_cast<KeyShare *>(*context);
  const int result = secret ? agree(share->exchange, secret, peer) : 0;
  if (release) {
    exchangeFree(share->exchange);
    free(share);
    *context = nullptr;
  }
  return result;
}

int createExchange(const ptls_key_exchange_algorithm_t *algorithm, ptls_key_exchange_context_t **context) {
  KeyShare *share = static_cast<KeyShare *>(calloc(1, sizeof(KeyShare)));
  if (!share) return PTLS_ERROR_NO_MEMORY;
  share->exchange = exchangeNew(curveOf(algorithm), share->publicKey);
  if (!share->exchange) {
    free(share);
    return PTLS_ERROR_LIBRARY;
  }
  share->base.algo = algorithm;
  share->base.pubkey = ptls_iovec_init(share->publicKey, publicKeySize(curveOf(algorithm)));
  share->base.on_exchange = onExchange;
  *context = &share->base;
  return 0;
}

int answerExchange(const ptls_key_exchange_algorithm_t *algorithm, ptls_iovec_t *publicKey, ptls_iovec_t *secret, ptls_iovec_t peer) {
  uint8_t mine[MaxPublicKey];
  Exchange *exchange = exchangeNew(curveOf(algorithm), mine);
  if (!exchange) return PTLS_ERROR_LIBRARY;
  int result = agree(exchange, secret, peer);
  if (!result && !copyOut(publicKey, mine, publicKeySize(curveOf(algorithm)))) {
    free(secret->base);
    *secret = ptls_iovec_init(nullptr, 0);
    result = PTLS_ERROR_NO_MEMORY;
  }
  exchangeFree(exchange);
  return result;
}

ptls_key_exchange_algorithm_t x25519 = {PTLS_GROUP_X25519, 0, createExchange, answerExchange, intptr_t(Curve::X25519), PTLS_GROUP_NAME_X25519};
ptls_key_exchange_algorithm_t p256 = {PTLS_GROUP_SECP256R1, 0, createExchange, answerExchange, intptr_t(Curve::P256), PTLS_GROUP_NAME_SECP256R1};
ptls_key_exchange_algorithm_t *exchanges[] = {&x25519, &p256, nullptr};

// ---------------------------------------------------------------- hashes --

struct Digest {
  ptls_hash_context_t base;
  Hash *hash;
};

void digestUpdate(ptls_hash_context_t *context, const void *data, size_t size) {
  hashAdd(reinterpret_cast<Digest *>(context)->hash, data, size);
}

void digestFinal(ptls_hash_context_t *context, void *out, ptls_hash_final_mode_t mode) {
  Digest *digest = reinterpret_cast<Digest *>(context);
  uint8_t unused[PTLS_MAX_DIGEST_SIZE];
  if (mode == PTLS_HASH_FINAL_MODE_SNAPSHOT) {
    Hash *copy = hashCopy(digest->hash);
    if (!copy) abort();  // there is no way to report it, and no digest to go on with
    hashFinish(copy, static_cast<uint8_t *>(out));
    hashFree(copy);
    return;
  }
  if (out || mode == PTLS_HASH_FINAL_MODE_RESET) hashFinish(digest->hash, out ? static_cast<uint8_t *>(out) : unused);
  if (mode == PTLS_HASH_FINAL_MODE_FREE) {
    hashFree(digest->hash);
    free(digest);
  }
}

ptls_hash_context_t *digestClone(ptls_hash_context_t *context);

ptls_hash_context_t *digestOf(Hash *hash) {
  Digest *digest = hash ? static_cast<Digest *>(calloc(1, sizeof(Digest))) : nullptr;
  if (!digest) {
    hashFree(hash);
    return nullptr;
  }
  digest->base.update = digestUpdate;
  digest->base.final = digestFinal;
  digest->base.clone_ = digestClone;
  digest->hash = hash;
  return &digest->base;
}

ptls_hash_context_t *digestClone(ptls_hash_context_t *context) { return digestOf(hashCopy(reinterpret_cast<Digest *>(context)->hash)); }
ptls_hash_context_t *digest256() { return digestOf(hashNew(Sha::Sha256)); }
ptls_hash_context_t *digest384() { return digestOf(hashNew(Sha::Sha384)); }

ptls_hash_algorithm_t sha256 = {"sha256", PTLS_SHA256_BLOCK_SIZE, PTLS_SHA256_DIGEST_SIZE, digest256, PTLS_ZERO_DIGEST_SHA256};
ptls_hash_algorithm_t sha384 = {"sha384", PTLS_SHA384_BLOCK_SIZE, PTLS_SHA384_DIGEST_SIZE, digest384, PTLS_ZERO_DIGEST_SHA384};

// --------------------------------------------------------------- ciphers --

// ngtcp2 protects the packets and calls the ciphers itself, below, so picotls
// only needs their sizes.
int noCipher(ptls_aead_context_t *, int, const void *, const void *) { return PTLS_ERROR_LIBRARY; }

constexpr ptls_aead_algorithm_t aesGcm(const char *name, size_t keySize) {
  return {name, PTLS_AESGCM_CONFIDENTIALITY_LIMIT, PTLS_AESGCM_INTEGRITY_LIMIT, nullptr, nullptr, keySize,
          GcmNonce, GcmTag, {0, 0}, 0, 0, sizeof(ptls_aead_context_t), noCipher};
}

ptls_aead_algorithm_t aes128 = aesGcm("AES128-GCM", 16);
ptls_aead_algorithm_t aes256 = aesGcm("AES256-GCM", 32);
ptls_cipher_suite_t suite128 = {PTLS_CIPHER_SUITE_AES_128_GCM_SHA256, &aes128, &sha256, "TLS_AES_128_GCM_SHA256"};
ptls_cipher_suite_t suite256 = {PTLS_CIPHER_SUITE_AES_256_GCM_SHA384, &aes256, &sha384, "TLS_AES_256_GCM_SHA384"};
ptls_cipher_suite_t *suites[] = {&suite128, &suite256, nullptr};

// ---------------------------------------------------------- certificates --

struct SchemeId {
  Scheme scheme;
  uint16_t id;
};

// In our order of preference.
const SchemeId schemeIds[] = {
    {Scheme::EcdsaP256Sha256, PTLS_SIGNATURE_ECDSA_SECP256R1_SHA256}, {Scheme::Ed25519, PTLS_SIGNATURE_ED25519},
    {Scheme::EcdsaP384Sha384, PTLS_SIGNATURE_ECDSA_SECP384R1_SHA384}, {Scheme::EcdsaP521Sha512, PTLS_SIGNATURE_ECDSA_SECP521R1_SHA512},
    {Scheme::PssSha256, PTLS_SIGNATURE_RSA_PSS_RSAE_SHA256},          {Scheme::PssSha384, PTLS_SIGNATURE_RSA_PSS_RSAE_SHA384},
    {Scheme::PssSha512, PTLS_SIGNATURE_RSA_PSS_RSAE_SHA512}};

TlsContext *contextOf(ptls_t *tls) {
  // `settings` comes first in a TlsContext.
  return reinterpret_cast<TlsContext *>(ptls_get_context(tls));
}

Tls *owner(ptls_t *tls) { return static_cast<Tls *>(*ptls_get_data_ptr(tls)); }

int sign(ptls_sign_certificate_t *, ptls_t *tls, ptls_async_job_t **, uint16_t *chosen, ptls_buffer_t *out, ptls_iovec_t input,
         const uint16_t *offered, size_t count) {
  Credentials *credentials = contextOf(tls)->credentials;
  for (const SchemeId &ours : schemeIds) {
    if (!(credentials->schemes & bit(ours.scheme))) continue;
    for (size_t i = 0; i < count; ++i) {
      if (offered[i] != ours.id) continue;
      Buffer signature;
      int result = credentialsSign(credentials, ours.scheme, {input.base, input.len}, signature) ? ptls_buffer_reserve(out, signature.size)
                                                                                                 : PTLS_ERROR_LIBRARY;
      if (!result) {
        memcpy(out->base + out->off, signature.data, signature.size);
        out->off += signature.size;
        *chosen = ours.id;
      }
      freeBuffer(signature);
      return result;
    }
  }
  return PTLS_ALERT_HANDSHAKE_FAILURE;
}

ptls_sign_certificate_t signer = {sign};

// Also called without data, when the handshake is freed.
int verifySignature(void *context, uint16_t id, ptls_iovec_t data, ptls_iovec_t signature) {
  if (!data.len) return 0;
  Tls *tls = static_cast<Tls *>(context);
  const Span certificate = {reinterpret_cast<uint8_t *>(tls->chain[0].data), tls->chain[0].size};
  for (const SchemeId &known : schemeIds)
    if (known.id == id)
      return certificateVerify(certificate, known.scheme, {data.base, data.len}, {signature.base, signature.len}) ? 0
                                                                                                                  : PTLS_ALERT_DECRYPT_ERROR;
  return PTLS_ALERT_ILLEGAL_PARAMETER;
}

int takeCertificates(ptls_verify_certificate_t *, ptls_t *handshake, const char *,
                     int (**verify)(void *, uint16_t, ptls_iovec_t, ptls_iovec_t), void **verifyContext, ptls_iovec_t *certificates,
                     size_t count) {
  Tls *tls = owner(handshake);
  if (!count) return PTLS_ALERT_CERTIFICATE_REQUIRED;
  for (size_t i = 0; i < count && tls->chainCount < MaxChain; ++i)
    if (!append(tls->chain[tls->chainCount++], certificates[i].base, certificates[i].len)) return PTLS_ERROR_NO_MEMORY;
  *verify = verifySignature;
  *verifyContext = tls;
  return 0;
}

const uint16_t verifiable[] = {PTLS_SIGNATURE_ECDSA_SECP256R1_SHA256,
                               PTLS_SIGNATURE_ECDSA_SECP384R1_SHA384,
                               PTLS_SIGNATURE_ECDSA_SECP521R1_SHA512,
                               PTLS_SIGNATURE_RSA_PSS_RSAE_SHA256,
                               PTLS_SIGNATURE_RSA_PSS_RSAE_SHA384,
                               PTLS_SIGNATURE_RSA_PSS_RSAE_SHA512,
#ifndef _WIN32
                               PTLS_SIGNATURE_ED25519,
#endif
                               UINT16_MAX};
ptls_verify_certificate_t verifier = {takeCertificates, verifiable};

// ------------------------------------------------------------- handshake --

ptls_iovec_t h3() {
  static uint8_t name[] = {'h', '3'};
  return ptls_iovec_init(name, sizeof name);
}

int chooseProtocol(ptls_on_client_hello_t *, ptls_t *tls, ptls_on_client_hello_parameters_t *hello) {
  for (size_t i = 0; i < hello->negotiated_protocols.count; ++i) {
    const ptls_iovec_t offered = hello->negotiated_protocols.list[i];
    if (offered.len == 2 && !memcmp(offered.base, "h3", 2)) return ptls_set_negotiated_protocol(tls, "h3", 2);
  }
  return PTLS_ALERT_NO_APPLICATION_PROTOCOL;
}

ptls_on_client_hello_t clientHello = {chooseProtocol};

// picotls counts epochs as ngtcp2 does its encryption levels, in another order.
ngtcp2_encryption_level levelOf(size_t epoch) {
  return epoch == 0   ? NGTCP2_ENCRYPTION_LEVEL_INITIAL
         : epoch == 1 ? NGTCP2_ENCRYPTION_LEVEL_0RTT
         : epoch == 2 ? NGTCP2_ENCRYPTION_LEVEL_HANDSHAKE
                      : NGTCP2_ENCRYPTION_LEVEL_1RTT;
}

size_t epochOf(ngtcp2_encryption_level level) {
  return level == NGTCP2_ENCRYPTION_LEVEL_INITIAL     ? 0
         : level == NGTCP2_ENCRYPTION_LEVEL_0RTT      ? 1
         : level == NGTCP2_ENCRYPTION_LEVEL_HANDSHAKE ? 2
                                                      : 3;
}

bool setParameters(Tls *tls) {
  const ngtcp2_ssize size = ngtcp2_conn_encode_local_transport_params2(tls->connection, tls->parameters, sizeof tls->parameters);
  if (size < 0) return false;
  tls->extensions[0].type = NGTCP2_TLSEXT_QUIC_TRANSPORT_PARAMETERS_V1;
  tls->extensions[0].data = ptls_iovec_init(tls->parameters, size_t(size));
  return true;
}

int trafficKey(ptls_update_traffic_key_t *, ptls_t *handshake, int sending, size_t epoch, const void *secret) {
  Tls *tls = owner(handshake);
  const ngtcp2_encryption_level level = levelOf(epoch);
  const size_t size = ptls_get_cipher(handshake)->hash->digest_size;
  const uint8_t *bytes = static_cast<const uint8_t *>(secret);
  if (!sending) return ngtcp2_crypto_derive_and_install_rx_key(tls->connection, nullptr, nullptr, nullptr, level, bytes, size) ? -1 : 0;
  if (ngtcp2_crypto_derive_and_install_tx_key(tls->connection, nullptr, nullptr, nullptr, level, bytes, size)) return -1;
  // A server's parameters are only final here, just before they are sent.
  const bool needed = ngtcp2_conn_is_server2(tls->connection) && level == NGTCP2_ENCRYPTION_LEVEL_HANDSHAKE;
  return needed && !setParameters(tls) ? -1 : 0;
}

ptls_update_traffic_key_t trafficKeys = {trafficKey};

int wantsExtension(ptls_t *, ptls_handshake_properties_t *, uint16_t type) { return type == NGTCP2_TLSEXT_QUIC_TRANSPORT_PARAMETERS_V1; }

int takeExtensions(ptls_t *handshake, ptls_handshake_properties_t *, ptls_raw_extension_t *extensions) {
  for (; extensions->type != UINT16_MAX; ++extensions) {
    if (extensions->type != NGTCP2_TLSEXT_QUIC_TRANSPORT_PARAMETERS_V1) continue;
    Tls *tls = owner(handshake);
    const int failed = ngtcp2_conn_decode_and_set_remote_transport_params(tls->connection, extensions->data.base, extensions->data.len);
    if (failed) ngtcp2_conn_set_tls_error(tls->connection, failed);
    return failed ? -1 : 0;
  }
  return 0;
}

void fillSettings(ptls_context_t &settings) {
  settings.random_bytes = randomBytes;
  settings.get_time = &ptls_get_time;
  settings.key_exchanges = exchanges;
  settings.cipher_suites = suites;
  settings.omit_end_of_early_data = 1;
  settings.update_traffic_key = &trafficKeys;
}

Tls *start(TlsContext *context, ngtcp2_conn *connection, bool server) {
  Tls *tls = make<Tls>();
  if (!tls) return nullptr;
  tls->context = context;
  tls->connection = connection;
  tls->handshake = server ? ptls_server_new(&context->settings) : ptls_client_new(&context->settings);
  if (!tls->handshake) {
    unmake(tls);
    return nullptr;
  }
  context->refs++;
  *ptls_get_data_ptr(tls->handshake) = tls;
  tls->extensions[0].type = tls->extensions[1].type = UINT16_MAX;
  tls->properties.additional_extensions = tls->extensions;
  tls->properties.collect_extension = wantsExtension;
  tls->properties.collected_extensions = takeExtensions;
  ngtcp2_conn_set_tls_native_handle(connection, tls);
  return tls;
}

} // namespace

TlsContext *tlsServerContext(Credentials *credentials) {
  TlsContext *context = make<TlsContext>();
  if (!context) {
    credentialsFree(credentials);
    return nullptr;
  }
  context->refs = 1;
  context->credentials = credentials;
  fillSettings(context->settings);
  for (int i = 0; i < credentials->count; ++i)
    context->chain[i] = ptls_iovec_init(reinterpret_cast<uint8_t *>(credentials->chain[i].data), credentials->chain[i].size);
  context->settings.certificates.list = context->chain;
  context->settings.certificates.count = size_t(credentials->count);
  context->settings.sign_certificate = &signer;
  context->settings.on_client_hello = &clientHello;
  context->settings.server_cipher_preference = 1;
  return context;
}

void tlsRelease(TlsContext *context) {
  if (!context || --context->refs) return;
  credentialsFree(context->credentials);
  unmake(context);
}

Tls *tlsServer(TlsContext *context, ngtcp2_conn *connection) { return start(context, connection, true); }

Tls *tlsClient(ngtcp2_conn *connection, const char *name) {
  static TlsContext context;
  static ptls_iovec_t protocols[1];
  if (!context.refs) {
    context.refs = 1;
    protocols[0] = h3();
    fillSettings(context.settings);
    context.settings.verify_certificate = &verifier;
  }
  Tls *tls = start(&context, connection, false);
  if (!tls) return nullptr;
  tls->properties.client.negotiated_protocols.list = protocols;
  tls->properties.client.negotiated_protocols.count = 1;
  if (!setParameters(tls) || (name && ptls_set_server_name(tls->handshake, name, strlen(name)))) {
    tlsFree(tls);
    return nullptr;
  }
  return tls;
}

bool tlsIsHttp3(Tls *tls) {
  const char *protocol = ptls_get_negotiated_protocol(tls->handshake);
  return protocol && !strcmp(protocol, "h3");
}

void tlsFree(Tls *tls) {
  if (!tls) return;
  ptls_free(tls->handshake);
  for (Buffer &certificate : tls->chain) freeBuffer(certificate);
  tlsRelease(tls->context);
  unmake(tls);
}

// ------------------------------------------------- ngtcp2's crypto backend --

namespace {

// A header protection cipher, as its native handle: the size of its key.
// RFC 9001, section 6.6.
constexpr uint64_t MaxSealed = 1ull << 23, MaxForged = 1ull << 52;

const size_t maskKey128 = 16, maskKey256 = 32;

const ptls_aead_algorithm_t *aeadOf(const ngtcp2_crypto_aead *aead) { return static_cast<const ptls_aead_algorithm_t *>(aead->native_handle); }
ptls_hash_algorithm_t *hashOf(const ngtcp2_crypto_md *md) { return static_cast<ptls_hash_algorithm_t *>(md->native_handle); }

template <class T> void *handle(const T *object) { return const_cast<T *>(object); }

int newPacketKey(ngtcp2_crypto_aead_ctx *context, const ngtcp2_crypto_aead *aead, const uint8_t *key) {
  context->native_handle = aesNew(key, aeadOf(aead)->key_size, true);
  return context->native_handle ? 0 : -1;
}

} // namespace
} // namespace duck_quic

using namespace duck_quic;

extern "C" {

ngtcp2_crypto_aead *ngtcp2_crypto_aead_init(ngtcp2_crypto_aead *aead, void *algorithm) {
  aead->native_handle = algorithm;
  aead->max_overhead = GcmTag;
  return aead;
}

ngtcp2_crypto_aead *ngtcp2_crypto_aead_aes_128_gcm(ngtcp2_crypto_aead *aead) { return ngtcp2_crypto_aead_init(aead, handle(&aes128)); }
ngtcp2_crypto_aead *ngtcp2_crypto_aead_retry(ngtcp2_crypto_aead *aead) { return ngtcp2_crypto_aead_init(aead, handle(&aes128)); }

ngtcp2_crypto_md *ngtcp2_crypto_md_sha256(ngtcp2_crypto_md *md) {
  md->native_handle = handle(&sha256);
  return md;
}

ngtcp2_crypto_ctx *ngtcp2_crypto_ctx_initial(ngtcp2_crypto_ctx *ctx) {
  ngtcp2_crypto_aead_init(&ctx->aead, handle(&aes128));
  ctx->md.native_handle = handle(&sha256);
  ctx->hp.native_handle = handle(&maskKey128);
  ctx->max_encryption = 0;
  ctx->max_decryption_failure = 0;
  return ctx;
}

ngtcp2_crypto_ctx *ngtcp2_crypto_ctx_tls(ngtcp2_crypto_ctx *ctx, void *native) {
  ptls_cipher_suite_t *suite = ptls_get_cipher(static_cast<Tls *>(native)->handshake);
  if (!suite) return nullptr;
  ngtcp2_crypto_aead_init(&ctx->aead, handle(suite->aead));
  ctx->md.native_handle = handle(suite->hash);
  ctx->hp.native_handle = handle(suite == &suite128 ? &maskKey128 : &maskKey256);
  ctx->max_encryption = MaxSealed;
  ctx->max_decryption_failure = MaxForged;
  return ctx;
}

ngtcp2_crypto_ctx *ngtcp2_crypto_ctx_tls_early(ngtcp2_crypto_ctx *ctx, void *native) { return ngtcp2_crypto_ctx_tls(ctx, native); }

size_t ngtcp2_crypto_md_hashlen(const ngtcp2_crypto_md *md) { return hashOf(md)->digest_size; }
size_t ngtcp2_crypto_aead_keylen(const ngtcp2_crypto_aead *aead) { return aeadOf(aead)->key_size; }
size_t ngtcp2_crypto_aead_noncelen(const ngtcp2_crypto_aead *) { return GcmNonce; }

int ngtcp2_crypto_aead_ctx_encrypt_init(ngtcp2_crypto_aead_ctx *context, const ngtcp2_crypto_aead *aead, const uint8_t *key, size_t) {
  return newPacketKey(context, aead, key);
}

int ngtcp2_crypto_aead_ctx_decrypt_init(ngtcp2_crypto_aead_ctx *context, const ngtcp2_crypto_aead *aead, const uint8_t *key, size_t) {
  return newPacketKey(context, aead, key);
}

void ngtcp2_crypto_aead_ctx_free(ngtcp2_crypto_aead_ctx *context) { aesFree(static_cast<Aes *>(context->native_handle)); }

int ngtcp2_crypto_cipher_ctx_encrypt_init(ngtcp2_crypto_cipher_ctx *context, const ngtcp2_crypto_cipher *cipher, const uint8_t *key) {
  context->native_handle = aesNew(key, *static_cast<const size_t *>(cipher->native_handle), false);
  return context->native_handle ? 0 : -1;
}

void ngtcp2_crypto_cipher_ctx_free(ngtcp2_crypto_cipher_ctx *context) { aesFree(static_cast<Aes *>(context->native_handle)); }

int ngtcp2_crypto_hkdf_extract(uint8_t *out, const ngtcp2_crypto_md *md, const uint8_t *secret, size_t secretSize, const uint8_t *salt,
                               size_t saltSize) {
  return ptls_hkdf_extract(hashOf(md), out, ptls_iovec_init(salt, saltSize), ptls_iovec_init(secret, secretSize)) ? -1 : 0;
}

int ngtcp2_crypto_hkdf_expand(uint8_t *out, size_t size, const ngtcp2_crypto_md *md, const uint8_t *secret, size_t secretSize,
                              const uint8_t *info, size_t infoSize) {
  return ptls_hkdf_expand(hashOf(md), out, size, ptls_iovec_init(secret, secretSize), ptls_iovec_init(info, infoSize)) ? -1 : 0;
}

int ngtcp2_crypto_hkdf(uint8_t *out, size_t size, const ngtcp2_crypto_md *md, const uint8_t *secret, size_t secretSize, const uint8_t *salt,
                       size_t saltSize, const uint8_t *info, size_t infoSize) {
  uint8_t key[PTLS_MAX_DIGEST_SIZE];
  if (ngtcp2_crypto_hkdf_extract(key, md, secret, secretSize, salt, saltSize)) return -1;
  return ngtcp2_crypto_hkdf_expand(out, size, md, key, hashOf(md)->digest_size, info, infoSize);
}

int ngtcp2_crypto_encrypt(uint8_t *out, const ngtcp2_crypto_aead *, const ngtcp2_crypto_aead_ctx *context, const uint8_t *in, size_t size,
                          const uint8_t *nonce, size_t, const uint8_t *extra, size_t extraSize) {
  return gcmSeal(static_cast<Aes *>(context->native_handle), out, in, size, nonce, {extra, extraSize}) ? 0 : -1;
}

int ngtcp2_crypto_decrypt(uint8_t *out, const ngtcp2_crypto_aead *, const ngtcp2_crypto_aead_ctx *context, const uint8_t *in, size_t size,
                          const uint8_t *nonce, size_t, const uint8_t *extra, size_t extraSize) {
  return gcmOpen(static_cast<Aes *>(context->native_handle), out, in, size, nonce, {extra, extraSize}) ? 0 : -1;
}

int ngtcp2_crypto_hp_mask(uint8_t *out, const ngtcp2_crypto_cipher *, const ngtcp2_crypto_cipher_ctx *context, const uint8_t *sample) {
  return aesBlocks(static_cast<Aes *>(context->native_handle), out, sample, NGTCP2_HP_SAMPLELEN) ? 0 : -1;
}

int ngtcp2_crypto_read_write_crypto_data(ngtcp2_conn *connection, ngtcp2_encryption_level level, const uint8_t *data, size_t size) {
  Tls *tls = static_cast<Tls *>(ngtcp2_conn_get_tls_native_handle2(connection));
  const size_t epoch = epochOf(level);
  if (epoch != ptls_get_read_epoch(tls->handshake)) return -1;
  ptls_buffer_t out;
  ptls_buffer_init(&out, const_cast<char *>(""), 0);
  size_t offsets[5] = {};
  const int result = ptls_handle_message(tls->handshake, &out, offsets, epoch, data, size, &tls->properties);
  bool ok = !result || result == PTLS_ERROR_IN_PROGRESS;
  if (!ok && PTLS_ERROR_GET_CLASS(result) == PTLS_ERROR_CLASS_SELF_ALERT) ngtcp2_conn_set_tls_alert(connection, uint8_t(PTLS_ERROR_TO_ALERT(result)));
  for (size_t i = 0; ok && i < 4; ++i)
    if (offsets[i + 1] > offsets[i])
      ok = !ngtcp2_conn_submit_crypto_data(connection, levelOf(i), out.base + offsets[i], offsets[i + 1] - offsets[i]);
  ptls_buffer_dispose(&out);
  if (ok && !result) ngtcp2_conn_tls_handshake_completed(connection);
  return ok ? 0 : -1;
}

// Both travel as TLS extensions: see setParameters and takeExtensions.
int ngtcp2_crypto_set_remote_transport_params(ngtcp2_conn *, void *) { return 0; }
int ngtcp2_crypto_set_local_transport_params(void *, const uint8_t *, size_t) { return 0; }

// For encrypted client hellos, which picotls only makes when it is given a key
// for one.
int ptls_hpke__setup_base_s(ptls_hpke_kem_t *, ptls_hpke_cipher_suite_t *, ptls_iovec_t *, ptls_aead_context_t **, ptls_iovec_t, ptls_iovec_t,
                            void *) {
  return PTLS_ERROR_LIBRARY;
}

int ngtcp2_crypto_random(uint8_t *out, size_t size) {
  randomBytes(out, size);
  return 0;
}

int ngtcp2_crypto_get_path_challenge_data_cb(ngtcp2_conn *, uint8_t *out, void *) {
  randomBytes(out, NGTCP2_PATH_CHALLENGE_DATALEN);
  return 0;
}

int ngtcp2_crypto_get_path_challenge_data2_cb(ngtcp2_conn *, ngtcp2_path_challenge_data *out, void *) {
  randomBytes(out->data, sizeof out->data);
  return 0;
}

}  // extern "C"
