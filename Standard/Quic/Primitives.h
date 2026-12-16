// The cryptography QUIC's TLS 1.3 needs, from the system: BCrypt and NCrypt on
// Windows (PrimitivesWindows.cpp), OpenSSL's libcrypto, loaded at run time, on
// Linux (PrimitivesLinux.cpp). Tls.cpp builds picotls' algorithms from these.
#pragma once
#include "Bytes.h"

namespace duck_quic {

struct Span {
  const uint8_t *data;
  size_t size;
};

// Loads the system's library and checks it has everything below; false with
// the reason in `message`. Cheap after the first call, from any thread.
bool cryptoReady(char *message, size_t messageSize);

void randomBytes(void *out, size_t size);

// ------------------------------------------------------------------- AES --

struct Aes;
constexpr size_t GcmTag = 16, GcmNonce = 12;

Aes *aesNew(const uint8_t *key, size_t keySize, bool gcm);
void aesFree(Aes *aes);
bool aesBlocks(Aes *aes, uint8_t *out, const uint8_t *in, size_t size);  // ECB, whole blocks
// `out` takes size + GcmTag bytes, and may be `in`.
bool gcmSeal(Aes *aes, uint8_t *out, const uint8_t *in, size_t size, const uint8_t *nonce, Span extra);
// `size` includes the tag. False when the bytes are not authentic.
bool gcmOpen(Aes *aes, uint8_t *out, const uint8_t *in, size_t size, const uint8_t *nonce, Span extra);

// ---------------------------------------------------------------- hashes --

enum class Sha : uint8_t { Sha256, Sha384, Sha512, Count };
constexpr size_t shaSize(Sha sha) { return sha == Sha::Sha256 ? 32 : sha == Sha::Sha384 ? 48 : 64; }

struct Hash;
Hash *hashNew(Sha sha);
Hash *hashCopy(const Hash *hash);
void hashFree(Hash *hash);
void hashAdd(Hash *hash, const void *data, size_t size);
void hashFinish(Hash *hash, uint8_t *digest);  // and starts over
bool hashOnce(Sha sha, const void *data, size_t size, uint8_t *digest);

// ---------------------------------------------------------- key exchange --

enum class Curve : uint8_t { X25519, P256, Count };
constexpr size_t MaxPublicKey = 65, SharedSecret = 32;
constexpr size_t publicKeySize(Curve curve) { return curve == Curve::X25519 ? 32 : 65; }

struct Exchange;
Exchange *exchangeNew(Curve curve, uint8_t *publicKey);
bool exchangeSecret(Exchange *exchange, Span peer, uint8_t *secret);
void exchangeFree(Exchange *exchange);

// ---------------------------------------------------------- certificates --

// TLS 1.3 signature schemes; a set of them is a bit for each.
enum class Scheme : uint8_t {
  EcdsaP256Sha256, EcdsaP384Sha384, EcdsaP521Sha512, PssSha256, PssSha384, PssSha512, Ed25519, Count
};
constexpr Sha schemeSha(Scheme scheme) {
  return scheme == Scheme::EcdsaP256Sha256 || scheme == Scheme::PssSha256   ? Sha::Sha256
         : scheme == Scheme::EcdsaP384Sha384 || scheme == Scheme::PssSha384 ? Sha::Sha384
                                                                            : Sha::Sha512;
}
constexpr uint32_t bit(Scheme scheme) { return 1u << int(scheme); }

constexpr int MaxChain = 8;

// A certificate chain and its private key, shared by the connections that
// use it.
struct Credentials {
  int refs = 1;            // under the engine's lock
  Buffer chain[MaxChain];  // DER, the server's own certificate first
  int count = 0;
  uint32_t schemes = 0;          // what the key can sign with
  uint8_t fingerprint[32] = {};  // SHA-256 of the first certificate
  void *key = nullptr;
};

// PEM files, as HttpServer takes them. Null on failure, with the reason in
// `message`.
Credentials *credentialsLoad(const char *certificate, const char *key, char *message, size_t messageSize);
void credentialsFree(Credentials *credentials);
bool credentialsSign(Credentials *credentials, Scheme scheme, Span data, Buffer &signature);

enum class Trust : uint8_t { System, File, Fingerprint };

// Whether a server's certificates prove it is `host`: against the system's
// authorities; only those in the PEM file `trusted`; or, for a development
// server, by the SHA-256 of its certificate alone (and its dates).
bool certificateTrusted(const Span *chain, int count, const char *host, Trust trust, const char *trusted,
                        const uint8_t *fingerprint, char *message, size_t messageSize);
bool certificateVerify(Span certificate, Scheme scheme, Span data, Span signature);

#ifdef _WIN32
// The DER bytes of each PEM block labelled `label`, such as "CERTIFICATE".
bool pemBlocks(const Buffer &pem, const char *label, Buffer *blocks, int maxBlocks, int &count);
bool readFile(const char *path, Buffer &out);
#endif

} // namespace duck_quic
