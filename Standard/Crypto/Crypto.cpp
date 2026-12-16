// Native side of Duck's Crypto namespace. Monocypher (vendor/monocypher, CC0 or
// 2-clause BSD) does the cryptography; this file checks the arguments Duck
// passes, sizes them as size_t, and supplies the system's random source, which
// Monocypher leaves out. Like the Net runtime it needs only the C library: no
// C++ runtime, exceptions or RTTI.
#include "monocypher-ed25519.h"
#include "monocypher.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <bcrypt.h>
#elif defined(__EMSCRIPTEN__)
#include <unistd.h>
#else
#include <cerrno>
#include <sys/random.h>
#endif

namespace {
// size bytes at data are readable or writable: a null pointer is fine only
// for nothing at all.
bool span(const void *data, int size) { return size >= 0 && (data || size == 0); }

uint8_t *bytes(void *data) { return static_cast<uint8_t *>(data); }
const uint8_t *bytes(const void *data) { return static_cast<const uint8_t *>(data); }
size_t length(int size) { return static_cast<size_t>(size); }
} // namespace

extern "C" {

// Fills size bytes from the system's cryptographic random source:
// BCryptGenRandom on Windows, getrandom on Linux, crypto.getRandomValues (as
// Emscripten's getentropy) in a browser. 0 if it failed, and then the buffer
// holds nothing usable.
int duck_crypto_random(void *data, int size) {
    if (!span(data, size)) return 0;
    if (size == 0) return 1; // BCryptGenRandom refuses a null buffer even for nothing
#ifdef _WIN32
    return BCryptGenRandom(nullptr, bytes(data), static_cast<ULONG>(size), BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0 ? 1 : 0;
#elif defined(__EMSCRIPTEN__)
    // getentropy gives at most 256 bytes per call.
    for (size_t done = 0; done < length(size);) {
        const size_t left = length(size) - done, part = left < 256 ? left : 256;
        if (getentropy(bytes(data) + done, part) != 0) return 0;
        done += part;
    }
    return 1;
#else
    // getrandom gives at most 32 MiB per call, and a signal can cut a large
    // request short.
    size_t done = 0;
    while (done < length(size)) {
        const ssize_t n = getrandom(bytes(data) + done, length(size) - done, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return 0;
        }
        done += static_cast<size_t>(n);
    }
    return 1;
#endif
}

// Compares size bytes in time that depends only on size, so the time taken
// tells nothing about where two secrets differ. 1 when equal.
int duck_crypto_equal(const void *a, const void *b, int size) {
    if (!span(a, size) || !span(b, size)) return 0;
    const volatile uint8_t *x = bytes(a), *y = bytes(b);
    uint8_t difference = 0;
    for (size_t i = 0; i < length(size); i++) difference |= static_cast<uint8_t>(x[i] ^ y[i]);
    return difference == 0 ? 1 : 0;
}

void duck_crypto_wipe(void *data, int size) {
    if (span(data, size)) crypto_wipe(data, length(size));
}

// ---- X25519 key exchange ----

int duck_crypto_public_key(void *publicKey, const void *secretKey) {
    if (!publicKey || !secretKey) return 0;
    crypto_x25519_public_key(bytes(publicKey), bytes(secretKey));
    return 1;
}

// The raw X25519 result. 0, with shared cleared, when it is all zero: their
// public key was a low-order point, which a peer sends only to attack.
int duck_crypto_shared_key(void *shared, const void *secretKey, const void *theirPublicKey) {
    if (!shared || !secretKey || !theirPublicKey) return 0;
    crypto_x25519(bytes(shared), bytes(secretKey), bytes(theirPublicKey));
    static const uint8_t zero[32] = {};
    if (crypto_verify32(bytes(shared), zero) == 0) {
        crypto_wipe(shared, 32);
        return 0;
    }
    return 1;
}

// ---- XChaCha20-Poly1305 authenticated encryption ----

// Encrypts size bytes at data in place and writes the 16-byte tag. extra is
// authenticated but not encrypted (a packet header, for example).
int duck_crypto_seal(void *data, int size, void *tag, const void *key, const void *nonce, const void *extra, int extraSize) {
    if (!span(data, size) || !span(extra, extraSize) || !tag || !key || !nonce) return 0;
    crypto_aead_lock(bytes(data), bytes(tag), bytes(key), bytes(nonce), bytes(extra), length(extraSize), bytes(data), length(size));
    return 1;
}

// Checks the tag, then decrypts in place. 0, leaving data as it was, when
// anything was changed or the key, nonce or extra data differ.
int duck_crypto_open(void *data, int size, const void *tag, const void *key, const void *nonce, const void *extra, int extraSize) {
    if (!span(data, size) || !span(extra, extraSize) || !tag || !key || !nonce) return 0;
    return crypto_aead_unlock(bytes(data), bytes(tag), bytes(key), bytes(nonce), bytes(extra), length(extraSize), bytes(data), length(size)) == 0 ? 1 : 0;
}

// ---- Hashes ----

// BLAKE2b with a digest of 1 to 64 bytes, keyed with 0 to 64 bytes (a key
// turns it into a MAC).
int duck_crypto_hash(void *digest, int digestSize, const void *key, int keySize, const void *data, int size) {
    if (!digest || digestSize < 1 || digestSize > 64 || keySize > 64 || !span(key, keySize) || !span(data, size)) return 0;
    crypto_blake2b_keyed(bytes(digest), length(digestSize), bytes(key), length(keySize), bytes(data), length(size));
    return 1;
}

int duck_crypto_sha512(void *digest, const void *data, int size) {
    if (!digest || !span(data, size)) return 0;
    crypto_sha512(bytes(digest), bytes(data), length(size));
    return 1;
}

int duck_crypto_hmac_sha512(void *mac, const void *key, int keySize, const void *data, int size) {
    if (!mac || !span(key, keySize) || !span(data, size)) return 0;
    crypto_sha512_hmac(bytes(mac), bytes(key), length(keySize), bytes(data), length(size));
    return 1;
}

// ---- Ed25519 signatures (RFC 8032) ----

// Makes a signing key (64 bytes: the seed, then the public key) and its
// 32-byte public key from a 32-byte random seed, which is wiped.
int duck_crypto_signing_keys(void *signingKey, void *publicKey, void *seed) {
    if (!signingKey || !publicKey || !seed) return 0;
    crypto_ed25519_key_pair(bytes(signingKey), bytes(publicKey), bytes(seed));
    return 1;
}

int duck_crypto_sign(void *signature, const void *signingKey, const void *data, int size) {
    if (!signature || !signingKey || !span(data, size)) return 0;
    crypto_ed25519_sign(bytes(signature), bytes(signingKey), bytes(data), length(size));
    return 1;
}

int duck_crypto_verify(const void *signature, const void *publicKey, const void *data, int size) {
    if (!signature || !publicKey || !span(data, size)) return 0;
    return crypto_ed25519_check(bytes(signature), bytes(publicKey), bytes(data), length(size)) == 0 ? 1 : 0;
}

// ---- More random: whole numbers ----

// A uniformly random 64-bit value.
int duck_crypto_random_long(long long *value) {
    if (!value) return 0;
    uint64_t x = 0;
    if (!duck_crypto_random(&x, sizeof(x))) return 0;
    *value = static_cast<long long>(x);
    return 1;
}

// A uniformly random value from 0 to limit - 1. Draws that would favour the
// low values (x % limit is biased when 2^64 is not a multiple of limit) are
// thrown away and drawn again.
int duck_crypto_random_below(long long limit, long long *value) {
    if (!value || limit <= 0) return 0;
    const uint64_t bound = static_cast<uint64_t>(limit);
    const uint64_t threshold = (0 - bound) % bound; // 2^64 mod bound
    uint64_t x = 0;
    do {
        if (!duck_crypto_random(&x, sizeof(x))) return 0;
    } while (x < threshold);
    *value = static_cast<long long>(x % bound);
    return 1;
}

// ---- Session keys from X25519 (libsodium's crypto_kx construction) ----

// keys = BLAKE2b-512(shared || client public || server public). The client
// receives with the first half and sends with the second; the server the
// other way round. So each direction has its own key, and both sides agree
// with each other and with libsodium's crypto_kx_*_session_keys.
static int sessionKeys(void *receive, void *send, const void *secret, const void *theirPublic, const void *clientPublic,
                       const void *serverPublic, bool client) {
    if (!receive || !send || !secret || !theirPublic || !clientPublic || !serverPublic) return 0;
    uint8_t shared[32], keys[64];
    if (!duck_crypto_shared_key(shared, secret, theirPublic)) return 0;
    crypto_blake2b_ctx context;
    crypto_blake2b_init(&context, 64);
    crypto_blake2b_update(&context, shared, 32);
    crypto_blake2b_update(&context, bytes(clientPublic), 32);
    crypto_blake2b_update(&context, bytes(serverPublic), 32);
    crypto_blake2b_final(&context, keys);
    const uint8_t *first = keys, *second = keys + 32;
    for (int i = 0; i < 32; i++) {
        bytes(receive)[i] = client ? first[i] : second[i];
        bytes(send)[i] = client ? second[i] : first[i];
    }
    crypto_wipe(shared, sizeof(shared));
    crypto_wipe(keys, sizeof(keys));
    return 1;
}

int duck_crypto_client_session_keys(void *receive, void *send, const void *clientSecret, const void *clientPublic,
                                    const void *serverPublic) {
    return sessionKeys(receive, send, clientSecret, serverPublic, clientPublic, serverPublic, true);
}

int duck_crypto_server_session_keys(void *receive, void *send, const void *serverSecret, const void *serverPublic,
                                    const void *clientPublic) {
    return sessionKeys(receive, send, serverSecret, clientPublic, clientPublic, serverPublic, false);
}

// ---- HKDF-SHA-512 (RFC 5869) ----

// size bytes (1 to 255 * 64) of key material from a secret, an optional salt
// and a label (info) that makes keys for different uses differ.
int duck_crypto_derive_key(void *key, int size, const void *secret, int secretSize, const void *salt, int saltSize,
                           const void *info, int infoSize) {
    if (!key || size < 1 || size > 255 * 64 || !span(secret, secretSize) || !span(salt, saltSize) || !span(info, infoSize))
        return 0;
    crypto_sha512_hkdf(bytes(key), length(size), bytes(secret), length(secretSize), bytes(salt), length(saltSize), bytes(info),
                       length(infoSize));
    return 1;
}

// ---- BLAKE2b in pieces ----

struct DuckCryptoHash {
    crypto_blake2b_ctx context;
    bool started;
};

DuckCryptoHash *duck_crypto_hash_create() {
    auto *h = static_cast<DuckCryptoHash *>(malloc(sizeof(DuckCryptoHash)));
    if (h) h->started = false;
    return h;
}

void duck_crypto_hash_release(DuckCryptoHash *h) {
    if (!h) return;
    crypto_wipe(h, sizeof(*h));
    free(h);
}

int duck_crypto_hash_start(DuckCryptoHash *h, int digestSize, const void *key, int keySize) {
    if (!h || digestSize < 1 || digestSize > 64 || keySize > 64 || !span(key, keySize)) return 0;
    crypto_blake2b_keyed_init(&h->context, length(digestSize), bytes(key), length(keySize));
    h->started = true;
    return 1;
}

int duck_crypto_hash_add(DuckCryptoHash *h, const void *data, int size) {
    if (!h || !h->started || !span(data, size)) return 0;
    crypto_blake2b_update(&h->context, bytes(data), length(size));
    return 1;
}

// Writes the digest (the size given to start) and ends the hash: add another
// with start.
int duck_crypto_hash_finish(DuckCryptoHash *h, void *digest) {
    if (!h || !h->started || !digest) return 0;
    crypto_blake2b_final(&h->context, bytes(digest));
    h->started = false;
    return 1;
}

// ---- Argon2id password hashing (RFC 9106) ----

// hashSize bytes (4 to 1024) from a password and a salt of at least 8 bytes,
// using memoryKiB KiB (8 to 4 GiB) and passes passes (1 to 1000) over it, one
// lane. 0 if the arguments are out of range or the memory is not available.
int duck_crypto_password_hash(void *hash, int hashSize, const void *password, int passwordSize, const void *salt, int saltSize,
                              int memoryKiB, int passes) {
    if (!hash || hashSize < 4 || hashSize > 1024 || !span(password, passwordSize) || saltSize < 8 || !span(salt, saltSize) ||
        memoryKiB < 8 || memoryKiB > 4 * 1024 * 1024 || passes < 1 || passes > 1000)
        return 0;
    const size_t workBytes = static_cast<size_t>(memoryKiB) * 1024;
    void *work = malloc(workBytes);
    if (!work) return 0;
    crypto_argon2_config config;
    config.algorithm = CRYPTO_ARGON2_ID;
    config.nb_blocks = static_cast<uint32_t>(memoryKiB);
    config.nb_passes = static_cast<uint32_t>(passes);
    config.nb_lanes = 1;
    crypto_argon2_inputs inputs;
    inputs.pass = bytes(password);
    inputs.salt = bytes(salt);
    inputs.pass_size = static_cast<uint32_t>(passwordSize);
    inputs.salt_size = static_cast<uint32_t>(saltSize);
    crypto_argon2(bytes(hash), static_cast<uint32_t>(hashSize), work, config, inputs, crypto_argon2_no_extras);
    crypto_wipe(work, workBytes);
    free(work);
    return 1;
}

// Hashes the password again with the stored salt and settings and compares
// in constant time. 1 only on a match.
int duck_crypto_password_check(const void *hash, int hashSize, const void *password, int passwordSize, const void *salt,
                               int saltSize, int memoryKiB, int passes) {
    if (!hash || hashSize < 4 || hashSize > 1024) return 0;
    uint8_t computed[1024];
    int same = duck_crypto_password_hash(computed, hashSize, password, passwordSize, salt, saltSize, memoryKiB, passes) &&
               duck_crypto_equal(computed, hash, hashSize);
    crypto_wipe(computed, sizeof(computed));
    return same;
}

} // extern "C"
