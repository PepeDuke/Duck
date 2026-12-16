// Checks Standard/Quic/Primitives.h against published vectors, and its keys
// and certificates against each other. Run with a folder holding what
// Tests/Quic/certificates.py makes.
#include "../../Standard/Quic/Primitives.h"

#include <initializer_list>
#include <stdio.h>

using namespace duck_quic;

static int failures = 0;

static void check(bool ok, const char *what) {
  if (ok) return;
  failures++;
  printf("FAILED: %s\n", what);
}

struct Hex {
  uint8_t data[256];
  size_t size = 0;
  explicit Hex(const char *text) {
    auto digit = [](char c) { return c <= '9' ? c - '0' : c - 'a' + 10; };
    for (; text[0] && text[1]; text += 2) data[size++] = uint8_t(digit(text[0]) << 4 | digit(text[1]));
  }
  bool is(const void *other) const { return !memcmp(data, other, size); }
};

static void aes() {
  // FIPS 197, C.1.
  Hex key("000102030405060708090a0b0c0d0e0f"), plain("00112233445566778899aabbccddeeff"),
      cipher("69c4e0d86a7b0430d8cdb78070b4c55a");
  uint8_t out[256];
  Aes *ecb = aesNew(key.data, 16, false);
  check(ecb && aesBlocks(ecb, out, plain.data, 16) && cipher.is(out), "AES-128 block");
  check(ecb && aesBlocks(ecb, out, plain.data, 16) && cipher.is(out), "AES-128 block again");
  aesFree(ecb);

  // The GCM specification's test cases 4 (128 bits) and 16 (256 bits).
  const char *text = "d9313225f88406e5a55909c5aff5269a86a7a9531534f7da2e4c303d8a318a72"
                     "1c3c0c95956809532fcf0e2449a6b525b16aedf5aa0de657ba637b39";
  Hex message(text), nonce("cafebabefacedbaddecaf888"), extra("feedfacedeadbeeffeedfacedeadbeefabaddad2");
  struct Case {
    Hex key, sealed;
  } cases[] = {
      {Hex("feffe9928665731c6d6a8f9467308308"),
       Hex("42831ec2217774244b7221b784d0d49ce3aa212f2c02a4e035c17e2329aca12e21d514b25466931c7d8f6a5aac84aa05"
           "1ba30b396a0aac973d58e0915bc94fbc3221a5db94fae95ae7121a47")},
      {Hex("feffe9928665731c6d6a8f9467308308feffe9928665731c6d6a8f9467308308"),
       Hex("522dc1f099567d07f47f37a32a84427d643a8cdcbfe5c0c97598a2bd2555d1aa8cb08e48590dbb3da7b08b1056828838"
           "c5f61e6393ba7a0abcc9f66276fc6ece0f4e1768cddf8853bb2d551b")}};
  for (Case &c : cases) {
    Aes *gcm = aesNew(c.key.data, c.key.size, true);
    memcpy(out, message.data, message.size);
    const Span with = {extra.data, extra.size};
    for (int round = 0; round < 2; ++round) {
      check(gcmSeal(gcm, out, out, message.size, nonce.data, with) && c.sealed.is(out), "AES-GCM seal in place");
      check(gcmOpen(gcm, out, out, c.sealed.size, nonce.data, with) && message.is(out), "AES-GCM open in place");
    }
    memcpy(out, c.sealed.data, c.sealed.size);
    out[3] ^= 1;
    check(!gcmOpen(gcm, out, out, c.sealed.size, nonce.data, with), "AES-GCM refuses a changed byte");
    check(gcmSeal(gcm, out, nullptr, 0, nonce.data, with) && gcmOpen(gcm, out, out, GcmTag, nonce.data, with), "AES-GCM empty");
    aesFree(gcm);
  }
}

static void hashes() {
  uint8_t out[64];
  check(hashOnce(Sha::Sha256, "abc", 3, out) && Hex("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad").is(out), "SHA-256");
  check(hashOnce(Sha::Sha384, "abc", 3, out) &&
            Hex("cb00753f45a35e8bb5a03d699ac65007272c32ab0eded1631a8b605a43ff5bed8086072ba1e7cc2358baeca134c825a7").is(out),
        "SHA-384");
  Hash *h = hashNew(Sha::Sha256);
  hashAdd(h, "ab", 2);
  Hash *copy = hashCopy(h);
  hashAdd(h, "x", 1);
  hashAdd(copy, "c", 1);
  hashFinish(copy, out);
  check(Hex("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad").is(out), "a copied hash");
  hashAdd(copy, "abc", 3);
  hashFinish(copy, out);
  check(Hex("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad").is(out), "a hash used again");
  hashFree(h);
  hashFree(copy);
}

static void exchanges() {
  for (Curve curve : {Curve::X25519, Curve::P256})
    for (int round = 0; round < 50; ++round) {  // enough for a leading zero byte to be likely over runs
      uint8_t one[MaxPublicKey], two[MaxPublicKey], a[32], b[32];
      Exchange *x = exchangeNew(curve, one), *y = exchangeNew(curve, two);
      const size_t size = publicKeySize(curve);
      check(x && y && exchangeSecret(x, {two, size}, a) && exchangeSecret(y, {one, size}, b) && !memcmp(a, b, 32), "key exchange");
      exchangeFree(x);
      exchangeFree(y);
    }
  uint8_t mine[MaxPublicKey], zero[32] = {}, secret[32];
  Exchange *x = exchangeNew(Curve::X25519, mine);
  check(!exchangeSecret(x, {zero, 32}, secret), "X25519 refuses a point of small order");
  exchangeFree(x);
  x = exchangeNew(Curve::P256, mine);
  mine[40] ^= 1;
  check(!exchangeSecret(x, {mine, 65}, secret), "P-256 refuses a point off the curve");
  exchangeFree(x);
}

// Answers a partner's public key, given in hex, with ours and the secret, so
// primitives.py can compare both with another implementation.
static int agree(const char *curve, const char *peer) {
  const Curve which = strcmp(curve, "x25519") ? Curve::P256 : Curve::X25519;
  uint8_t mine[MaxPublicKey], secret[32];
  Exchange *x = exchangeNew(which, mine);
  Hex other(peer);
  if (!x || !exchangeSecret(x, {other.data, other.size}, secret)) return 1;
  for (size_t i = 0; i < publicKeySize(which); ++i) printf("%02x", mine[i]);
  printf(" ");
  for (uint8_t byte : secret) printf("%02x", byte);
  printf("\n");
  exchangeFree(x);
  return 0;
}

static void certificates(const char *folder) {
  char chain[512], key[512], authority[512], message[256] = "";
  snprintf(authority, sizeof authority, "%s/authority.pem", folder);
  for (const char *kind : {"p256", "p384", "rsa"}) {
    snprintf(chain, sizeof chain, "%s/%s.pem", folder, kind);
    snprintf(key, sizeof key, "%s/%s.key", folder, kind);
    Credentials *c = credentialsLoad(chain, key, message, sizeof message);
    if (!c) {
      printf("%s: %s\n", kind, message);
      check(false, "loading credentials");
      continue;
    }
    const Span der = {reinterpret_cast<uint8_t *>(c->chain[0].data), c->chain[0].size};
    const uint8_t data[] = "signed bytes";
    for (int s = 0; s < int(Scheme::Count); ++s) {
      const Scheme scheme = Scheme(s);
      if (!(c->schemes & bit(scheme))) {
        uint8_t nothing[64] = {};
        check(!certificateVerify(der, scheme, {data, sizeof data}, {nothing, sizeof nothing}), "another scheme is refused");
        continue;
      }
      for (int round = 0; round < 40; ++round) {  // ECDSA's numbers vary in length
        Buffer signature;
        check(credentialsSign(c, scheme, {data, sizeof data}, signature), "signing");
        const Span signedBytes = {reinterpret_cast<uint8_t *>(signature.data), signature.size};
        check(certificateVerify(der, scheme, {data, sizeof data}, signedBytes), "verifying");
        check(!certificateVerify(der, scheme, {data, sizeof data - 1}, signedBytes), "a signature of other bytes");
        freeBuffer(signature);
      }
    }
    auto trusted = [&](const char *host, Trust trust, const char *file, const uint8_t *hash) {
      message[0] = 0;
      return certificateTrusted(&der, 1, host, trust, file, hash, message, sizeof message);
    };
    if (!trusted("localhost", Trust::File, authority, nullptr)) printf("%s\n", message), check(false, "the authority's certificate");
    check(trusted("127.0.0.1", Trust::File, authority, nullptr), "by address");
    check(!trusted("example.com", Trust::File, authority, nullptr) && message[0], "another host");
    check(!trusted("127.0.0.2", Trust::File, authority, nullptr), "another address");
    check(!trusted("localhost", Trust::System, nullptr, nullptr) && message[0], "an unknown authority");
    check(!trusted("localhost", Trust::File, chain, nullptr), "only the trusted file's authorities");
    check(trusted("anything", Trust::Fingerprint, nullptr, c->fingerprint), "by hash");
    uint8_t wrong[32];
    memcpy(wrong, c->fingerprint, 32);
    wrong[31] ^= 1;
    check(!trusted("localhost", Trust::Fingerprint, nullptr, wrong), "by a wrong hash");
    credentialsFree(c);
  }
  snprintf(chain, sizeof chain, "%s/expired.pem", folder);
  snprintf(key, sizeof key, "%s/expired.key", folder);
  Credentials *c = credentialsLoad(chain, key, message, sizeof message);
  check(c != nullptr, "loading an expired certificate");
  if (c) {
    const Span der = {reinterpret_cast<uint8_t *>(c->chain[0].data), c->chain[0].size};
    check(!certificateTrusted(&der, 1, "localhost", Trust::File, authority, nullptr, message, sizeof message), "expired");
    check(!certificateTrusted(&der, 1, "localhost", Trust::Fingerprint, nullptr, c->fingerprint, message, sizeof message), "expired, by hash");
    credentialsFree(c);
  }
  check(!credentialsLoad(authority, "missing", message, sizeof message), "a missing key file");
}

int main(int count, char **arguments) {
  char message[256];
  if (!cryptoReady(message, sizeof message)) return printf("%s\n", message), 1;
  if (count == 4 && !strcmp(arguments[1], "agree")) return agree(arguments[2], arguments[3]);
  aes();
  hashes();
  exchanges();
  if (count > 1) certificates(arguments[1]);
  printf(failures ? "%d checks failed\n" : "all checks passed\n", failures);
  return failures != 0;
}
