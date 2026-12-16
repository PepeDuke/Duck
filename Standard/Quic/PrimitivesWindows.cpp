// Primitives.h with BCrypt, NCrypt and CryptoAPI. Windows 10 or later, for
// X25519; on older systems cryptoReady says no and HTTP/3 stays off.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <bcrypt.h>
#include <ncrypt.h>
#include <wincrypt.h>

#include <stdio.h>

#include "Primitives.h"

namespace duck_quic {
namespace {

struct Algorithms {
  BCRYPT_ALG_HANDLE gcm, ecb, sha[size_t(Sha::Count)], curve[size_t(Curve::Count)];
  bool ready;
} algorithms;
INIT_ONCE opened = INIT_ONCE_STATIC_INIT;

BOOL CALLBACK open(PINIT_ONCE, PVOID, PVOID *) {
  Algorithms &a = algorithms;
  auto provider = [](BCRYPT_ALG_HANDLE &out, const wchar_t *id, ULONG flags = 0) {
    return BCryptOpenAlgorithmProvider(&out, id, nullptr, flags) >= 0;
  };
  auto text = [](BCRYPT_ALG_HANDLE algorithm, const wchar_t *property, const wchar_t *value) {
    return BCryptSetProperty(algorithm, property, reinterpret_cast<PUCHAR>(const_cast<wchar_t *>(value)),
                             ULONG((wcslen(value) + 1) * sizeof(wchar_t)), 0) >= 0;
  };
  a.ready = provider(a.gcm, BCRYPT_AES_ALGORITHM) && text(a.gcm, BCRYPT_CHAINING_MODE, BCRYPT_CHAIN_MODE_GCM) &&
            provider(a.ecb, BCRYPT_AES_ALGORITHM) && text(a.ecb, BCRYPT_CHAINING_MODE, BCRYPT_CHAIN_MODE_ECB) &&
            provider(a.sha[0], BCRYPT_SHA256_ALGORITHM, BCRYPT_HASH_REUSABLE_FLAG) &&
            provider(a.sha[1], BCRYPT_SHA384_ALGORITHM, BCRYPT_HASH_REUSABLE_FLAG) &&
            provider(a.sha[2], BCRYPT_SHA512_ALGORITHM, BCRYPT_HASH_REUSABLE_FLAG) &&
            provider(a.curve[size_t(Curve::X25519)], BCRYPT_ECDH_ALGORITHM) &&
            text(a.curve[size_t(Curve::X25519)], BCRYPT_ECC_CURVE_NAME, BCRYPT_ECC_CURVE_25519) &&
            provider(a.curve[size_t(Curve::P256)], BCRYPT_ECDH_P256_ALGORITHM);
  return TRUE;
}

} // namespace

bool cryptoReady(char *message, size_t messageSize) {
  InitOnceExecuteOnce(&opened, open, nullptr, nullptr);
  if (!algorithms.ready) snprintf(message, messageSize, "HTTP/3 needs the cryptography of Windows 10 or later");
  return algorithms.ready;
}

void randomBytes(void *out, size_t size) {
  // Without random numbers nothing here is safe, so there is no going on.
  if (BCryptGenRandom(nullptr, static_cast<PUCHAR>(out), ULONG(size), BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0) abort();
}

// ------------------------------------------------------------------- AES --

struct Aes {
  BCRYPT_KEY_HANDLE key = nullptr;
};

Aes *aesNew(const uint8_t *key, size_t keySize, bool gcm) {
  Aes *aes = make<Aes>();
  if (aes && BCryptGenerateSymmetricKey(gcm ? algorithms.gcm : algorithms.ecb, &aes->key, nullptr, 0,
                                        const_cast<PUCHAR>(key), ULONG(keySize), 0) < 0) {
    unmake(aes);
    return nullptr;
  }
  return aes;
}

void aesFree(Aes *aes) {
  if (aes && aes->key) BCryptDestroyKey(aes->key);
  unmake(aes);
}

bool aesBlocks(Aes *aes, uint8_t *out, const uint8_t *in, size_t size) {
  ULONG wrote = 0;
  return BCryptEncrypt(aes->key, const_cast<PUCHAR>(in), ULONG(size), nullptr, nullptr, 0, out, ULONG(size), &wrote, 0) >= 0;
}

namespace {

void gcmMode(BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO &mode, const uint8_t *nonce, Span extra, const uint8_t *tag) {
  BCRYPT_INIT_AUTH_MODE_INFO(mode);
  mode.pbNonce = const_cast<PUCHAR>(nonce);
  mode.cbNonce = GcmNonce;
  mode.pbAuthData = const_cast<PUCHAR>(extra.data);
  mode.cbAuthData = ULONG(extra.size);
  mode.pbTag = const_cast<PUCHAR>(tag);
  mode.cbTag = GcmTag;
}

} // namespace

bool gcmSeal(Aes *aes, uint8_t *out, const uint8_t *in, size_t size, const uint8_t *nonce, Span extra) {
  BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO mode;
  gcmMode(mode, nonce, extra, out + size);
  ULONG wrote = 0;
  return BCryptEncrypt(aes->key, const_cast<PUCHAR>(in), ULONG(size), &mode, nullptr, 0, out, ULONG(size), &wrote, 0) >= 0;
}

bool gcmOpen(Aes *aes, uint8_t *out, const uint8_t *in, size_t size, const uint8_t *nonce, Span extra) {
  if (size < GcmTag) return false;
  size -= GcmTag;
  BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO mode;
  gcmMode(mode, nonce, extra, in + size);
  ULONG wrote = 0;
  return BCryptDecrypt(aes->key, const_cast<PUCHAR>(in), ULONG(size), &mode, nullptr, 0, out, ULONG(size), &wrote, 0) >= 0;
}

// ---------------------------------------------------------------- hashes --

struct Hash {
  BCRYPT_HASH_HANDLE hash = nullptr;
  Sha sha = Sha::Sha256;
};

Hash *hashNew(Sha sha) {
  Hash *h = make<Hash>();
  if (!h) return nullptr;
  h->sha = sha;
  if (BCryptCreateHash(algorithms.sha[size_t(sha)], &h->hash, nullptr, 0, nullptr, 0, BCRYPT_HASH_REUSABLE_FLAG) < 0) {
    unmake(h);
    return nullptr;
  }
  return h;
}

Hash *hashCopy(const Hash *from) {
  Hash *h = make<Hash>();
  if (!h) return nullptr;
  h->sha = from->sha;
  if (BCryptDuplicateHash(from->hash, &h->hash, nullptr, 0, 0) < 0) {
    unmake(h);
    return nullptr;
  }
  return h;
}

void hashFree(Hash *h) {
  if (h && h->hash) BCryptDestroyHash(h->hash);
  unmake(h);
}

void hashAdd(Hash *h, const void *data, size_t size) {
  BCryptHashData(h->hash, static_cast<PUCHAR>(const_cast<void *>(data)), ULONG(size), 0);
}

void hashFinish(Hash *h, uint8_t *digest) { BCryptFinishHash(h->hash, digest, ULONG(shaSize(h->sha)), 0); }

bool hashOnce(Sha sha, const void *data, size_t size, uint8_t *digest) {
  Hash *h = hashNew(sha);
  if (!h) return false;
  hashAdd(h, data, size);
  hashFinish(h, digest);
  hashFree(h);
  return true;
}

// ---------------------------------------------------------- key exchange --

struct Exchange {
  BCRYPT_KEY_HANDLE key = nullptr;
  Curve curve = Curve::X25519;
};

namespace {
// BCRYPT_ECCPUBLIC_BLOB: a header, then X and Y. X25519 has no Y: it is zero.
struct PublicBlob {
  BCRYPT_ECCKEY_BLOB header;
  uint8_t point[64];
};
} // namespace

Exchange *exchangeNew(Curve curve, uint8_t *publicKey) {
  Exchange *e = make<Exchange>();
  if (!e) return nullptr;
  e->curve = curve;
  PublicBlob blob = {};
  ULONG size = 0;
  if (BCryptGenerateKeyPair(algorithms.curve[size_t(curve)], &e->key, curve == Curve::X25519 ? 255 : 256, 0) < 0 ||
      BCryptFinalizeKeyPair(e->key, 0) < 0 ||
      BCryptExportKey(e->key, nullptr, BCRYPT_ECCPUBLIC_BLOB, reinterpret_cast<PUCHAR>(&blob), sizeof blob, &size, 0) < 0 ||
      blob.header.cbKey != 32) {
    exchangeFree(e);
    return nullptr;
  }
  if (curve == Curve::X25519) {
    memcpy(publicKey, blob.point, 32);
  } else {
    publicKey[0] = 4;  // uncompressed
    memcpy(publicKey + 1, blob.point, 64);
  }
  return e;
}

bool exchangeSecret(Exchange *e, Span peer, uint8_t *secret) {
  if (peer.size != publicKeySize(e->curve)) return false;
  PublicBlob blob = {};
  blob.header.cbKey = 32;
  if (e->curve == Curve::X25519) {
    blob.header.dwMagic = BCRYPT_ECDH_PUBLIC_GENERIC_MAGIC;
    memcpy(blob.point, peer.data, 32);
    blob.point[31] &= 0x7F;  // RFC 7748: the top bit is ignored
  } else {
    if (peer.data[0] != 4) return false;
    blob.header.dwMagic = BCRYPT_ECDH_PUBLIC_P256_MAGIC;
    memcpy(blob.point, peer.data + 1, 64);
  }
  BCRYPT_KEY_HANDLE other = nullptr;
  BCRYPT_SECRET_HANDLE agreed = nullptr;
  uint8_t raw[SharedSecret] = {};
  ULONG size = 0;
  const bool ok = BCryptImportKeyPair(algorithms.curve[size_t(e->curve)], nullptr, BCRYPT_ECCPUBLIC_BLOB, &other,
                                      reinterpret_cast<PUCHAR>(&blob), sizeof blob, 0) >= 0 &&
                  BCryptSecretAgreement(e->key, other, &agreed, 0) >= 0 &&
                  BCryptDeriveKey(agreed, BCRYPT_KDF_RAW_SECRET, nullptr, raw, sizeof raw, &size, 0) >= 0 &&
                  size == sizeof raw;
  if (agreed) BCryptDestroySecret(agreed);
  if (other) BCryptDestroyKey(other);
  // BCrypt gives the bytes last to first.
  uint8_t any = 0;
  for (size_t i = 0; i < sizeof raw; ++i) {
    secret[i] = raw[sizeof raw - 1 - i];
    any |= raw[i];
  }
  SecureZeroMemory(raw, sizeof raw);
  return ok && any;  // all zero: the peer sent a point of small order
}

void exchangeFree(Exchange *e) {
  if (e && e->key) BCryptDestroyKey(e->key);
  unmake(e);
}

// ---------------------------------------------------------- certificates --

bool readFile(const char *path, Buffer &out) {
  wchar_t wide[1024];
  if (!MultiByteToWideChar(CP_UTF8, 0, path, -1, wide, 1024)) return false;
  FILE *f = _wfopen(wide, L"rb");
  if (!f) return false;
  char chunk[4096];
  for (size_t n; (n = fread(chunk, 1, sizeof chunk, f)) > 0;) append(out, chunk, n);
  fclose(f);
  return out.size > 0;
}

bool pemBlocks(const Buffer &pem, const char *label, Buffer *blocks, int maxBlocks, int &count) {
  char begin[64], end[64];
  snprintf(begin, sizeof begin, "-----BEGIN %s-----", label);
  snprintf(end, sizeof end, "-----END %s-----", label);
  count = 0;
  const char *p = pem.data;
  while (count < maxBlocks && p && (p = strstr(p, begin)) != nullptr) {
    const char *e = strstr(p, end);
    if (!e) return false;
    e += strlen(end);
    DWORD size = 0;
    if (!CryptStringToBinaryA(p, DWORD(e - p), CRYPT_STRING_BASE64HEADER, nullptr, &size, nullptr, nullptr)) return false;
    char *bytes = static_cast<char *>(malloc(size_t(size) + 1));
    if (!bytes) return false;
    if (!CryptStringToBinaryA(p, DWORD(e - p), CRYPT_STRING_BASE64HEADER, reinterpret_cast<BYTE *>(bytes), &size, nullptr, nullptr)) {
      free(bytes);
      return false;
    }
    freeBuffer(blocks[count]);
    blocks[count].data = bytes;
    blocks[count].size = size;
    blocks[count].capacity = size_t(size) + 1;
    count++;
    p = e;
  }
  return true;
}

Credentials *credentialsLoad(const char *certificate, const char *key, char *message, size_t messageSize) {
  if (!cryptoReady(message, messageSize)) return nullptr;
  Credentials *c = make<Credentials>();
  if (!c) return nullptr;
  Buffer pem, der[1];
  auto wipe = [&] {
    if (pem.data) SecureZeroMemory(pem.data, pem.size);
    if (der[0].data) SecureZeroMemory(der[0].data, der[0].size);
    freeBuffer(pem);
    freeBuffer(der[0]);
  };
  auto fail = [&](const char *text) -> Credentials * {
    snprintf(message, messageSize, "%s", text);
    wipe();
    credentialsFree(c);
    return nullptr;
  };
  if (!readFile(certificate, pem) || !pemBlocks(pem, "CERTIFICATE", c->chain, MaxChain, c->count) || !c->count)
    return fail("the certificate file holds no PEM CERTIFICATE");
  if (!hashOnce(Sha::Sha256, c->chain[0].data, c->chain[0].size, c->fingerprint)) return fail("out of memory");
  pem.size = 0;
  int keys = 0;
  if (!readFile(key, pem) || !pemBlocks(pem, "PRIVATE KEY", der, 1, keys) || !keys)
    return fail("the key file holds no PEM PRIVATE KEY (PKCS#8)");
  // Signing happens in this process, so the key needs no name in the store.
  NCRYPT_PROV_HANDLE provider = 0;
  NCRYPT_KEY_HANDLE handle = 0;
  if (NCryptOpenStorageProvider(&provider, MS_KEY_STORAGE_PROVIDER, 0) != ERROR_SUCCESS)
    return fail("could not open the system's key storage");
  const SECURITY_STATUS imported = NCryptImportKey(provider, 0, NCRYPT_PKCS8_PRIVATE_KEY_BLOB, nullptr, &handle,
                                                   reinterpret_cast<BYTE *>(der[0].data), DWORD(der[0].size), 0);
  NCryptFreeObject(provider);
  if (imported != ERROR_SUCCESS) return fail("the private key could not be read");
  c->key = reinterpret_cast<void *>(handle);
  wchar_t group[32] = L"";
  DWORD bits = 0, size = 0;
  NCryptGetProperty(handle, NCRYPT_ALGORITHM_GROUP_PROPERTY, reinterpret_cast<PBYTE>(group), sizeof group - 2, &size, 0);
  NCryptGetProperty(handle, NCRYPT_LENGTH_PROPERTY, reinterpret_cast<PBYTE>(&bits), sizeof bits, &size, 0);
  if (!wcscmp(group, NCRYPT_RSA_ALGORITHM_GROUP))
    c->schemes = bit(Scheme::PssSha256) | bit(Scheme::PssSha384) | bit(Scheme::PssSha512);
  else if (bits == 256 || bits == 384 || bits == 521)
    c->schemes = bit(bits == 256 ? Scheme::EcdsaP256Sha256 : bits == 384 ? Scheme::EcdsaP384Sha384 : Scheme::EcdsaP521Sha512);
  else
    return fail("HTTP/3 needs an RSA or ECDSA key");
  wipe();
  return c;
}

void credentialsFree(Credentials *c) {
  if (!c) return;
  for (Buffer &b : c->chain) freeBuffer(b);
  if (c->key) NCryptFreeObject(reinterpret_cast<NCRYPT_KEY_HANDLE>(c->key));
  unmake(c);
}

namespace {

constexpr uint32_t PssSchemes = bit(Scheme::PssSha256) | bit(Scheme::PssSha384) | bit(Scheme::PssSha512);

const wchar_t *shaName(Sha sha) {
  return sha == Sha::Sha256 ? BCRYPT_SHA256_ALGORITHM : sha == Sha::Sha384 ? BCRYPT_SHA384_ALGORITHM : BCRYPT_SHA512_ALGORITHM;
}

// One of an ECDSA signature's two numbers as a DER INTEGER.
size_t putInteger(uint8_t *out, const uint8_t *number, size_t size) {
  while (size > 1 && !*number) number++, size--;
  const size_t zero = number[0] & 0x80 ? 1 : 0;
  out[0] = 2;
  out[1] = uint8_t(size + zero);
  if (zero) out[2] = 0;
  memcpy(out + 2 + zero, number, size);
  return 2 + zero + size;
}

// A DER INTEGER into `size` bytes, most significant first.
bool takeInteger(const uint8_t *&p, const uint8_t *end, uint8_t *out, size_t size) {
  if (end - p < 2 || p[0] != 2 || (p[1] & 0x80) || p[1] > end - p - 2) return false;
  size_t n = p[1];
  const uint8_t *number = p + 2;
  p = number + n;
  while (n && !*number) number++, n--;
  if (n > size) return false;
  memset(out, 0, size - n);
  memcpy(out + size - n, number, n);
  return true;
}

} // namespace

bool credentialsSign(Credentials *c, Scheme scheme, Span data, Buffer &signature) {
  const NCRYPT_KEY_HANDLE key = reinterpret_cast<NCRYPT_KEY_HANDLE>(c->key);
  const Sha sha = schemeSha(scheme);
  uint8_t digest[64], raw[1024];
  if (!hashOnce(sha, data.data, data.size, digest)) return false;
  BCRYPT_PSS_PADDING_INFO padding = {shaName(sha), ULONG(shaSize(sha))};
  const bool pss = (PssSchemes & bit(scheme)) != 0;
  DWORD size = 0;
  if (NCryptSignHash(key, pss ? &padding : nullptr, digest, DWORD(shaSize(sha)), raw, sizeof raw, &size,
                     (pss ? NCRYPT_PAD_PSS_FLAG : 0) | NCRYPT_SILENT_FLAG) != ERROR_SUCCESS)
    return false;
  if (pss) return append(signature, raw, size);
  // TLS wants SEQUENCE { r, s }; NCrypt gives r and s side by side.
  uint8_t body[160], head[3] = {0x30, 0x81, 0};
  size_t n = putInteger(body, raw, size / 2);
  n += putInteger(body + n, raw + size / 2, size / 2);
  const size_t headSize = n < 128 ? 2 : 3;
  head[headSize - 1] = uint8_t(n);
  return append(signature, head, headSize) && append(signature, body, n);
}

bool certificateTrusted(const Span *chain, int count, const char *host, Trust trust, const char *trusted,
                        const uint8_t *fingerprint, char *message, size_t messageSize) {
  auto fail = [&](const char *text, const char *detail = "") {
    snprintf(message, messageSize, "%s%s", text, detail);
    return false;
  };
  if (count < 1) return fail("the server sent no certificate");
  HCERTSTORE store = CertOpenStore(CERT_STORE_PROV_MEMORY, 0, 0, 0, nullptr);
  PCCERT_CONTEXT server = nullptr;
  for (int i = 0; store && i < count; ++i)
    CertAddEncodedCertificateToStore(store, X509_ASN_ENCODING, chain[i].data, DWORD(chain[i].size), CERT_STORE_ADD_ALWAYS,
                                     i == 0 ? &server : nullptr);
  auto done = [&](bool ok) {
    if (server) CertFreeCertificateContext(server);
    if (store) CertCloseStore(store, 0);
    return ok;
  };
  if (!server) return done(fail("the server's certificate could not be read"));
  if (trust == Trust::Fingerprint) {
    uint8_t digest[32];
    if (!hashOnce(Sha::Sha256, chain[0].data, chain[0].size, digest) || memcmp(digest, fingerprint, 32))
      return done(fail("the server's certificate does not have the expected hash"));
    if (CertVerifyTimeValidity(nullptr, server->pCertInfo)) return done(fail("the server's certificate is out of date"));
    return done(true);
  }

  HCERTCHAINENGINE engine = nullptr;
  HCERTSTORE roots = nullptr;
  if (trust == Trust::File) {
    Buffer pem, blocks[64];
    int found = 0;
    roots = CertOpenStore(CERT_STORE_PROV_MEMORY, 0, 0, 0, nullptr);
    if (roots && readFile(trusted, pem)) pemBlocks(pem, "CERTIFICATE", blocks, 64, found);
    for (int i = 0; i < found; ++i)
      CertAddEncodedCertificateToStore(roots, X509_ASN_ENCODING, reinterpret_cast<BYTE *>(blocks[i].data),
                                       DWORD(blocks[i].size), CERT_STORE_ADD_ALWAYS, nullptr);
    freeBuffer(pem);
    for (Buffer &b : blocks) freeBuffer(b);
    CERT_CHAIN_ENGINE_CONFIG config = {};
    config.cbSize = sizeof config;
    config.hExclusiveRoot = roots;
    if (!found || !CertCreateCertificateChainEngine(&config, &engine)) {
      if (roots) CertCloseStore(roots, 0);
      return done(fail("cannot read the trusted certificates in ", trusted));
    }
  }
  char usage[] = szOID_PKIX_KP_SERVER_AUTH;
  char *usages[] = {usage};
  CERT_CHAIN_PARA para = {};
  para.cbSize = sizeof para;
  para.RequestedUsage.dwType = USAGE_MATCH_TYPE_AND;
  para.RequestedUsage.Usage.cUsageIdentifier = 1;
  para.RequestedUsage.Usage.rgpszUsageIdentifier = usages;
  PCCERT_CHAIN_CONTEXT built = nullptr;
  bool ok = CertGetCertificateChain(engine, server, nullptr, store, &para, 0, nullptr, &built) != FALSE;
  if (ok) {
    wchar_t name[256] = L"";
    MultiByteToWideChar(CP_UTF8, 0, host, -1, name, 255);
    SSL_EXTRA_CERT_CHAIN_POLICY_PARA ssl = {};
    ssl.cbSize = sizeof ssl;
    ssl.dwAuthType = AUTHTYPE_SERVER;
    ssl.pwszServerName = name;
    CERT_CHAIN_POLICY_PARA policy = {};
    policy.cbSize = sizeof policy;
    policy.pvExtraPolicyPara = &ssl;
    CERT_CHAIN_POLICY_STATUS status = {};
    status.cbSize = sizeof status;
    ok = CertVerifyCertificateChainPolicy(CERT_CHAIN_POLICY_SSL, built, &policy, &status) && !status.dwError;
    if (!ok) {
      char text[200] = "";
      FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, status.dwError, 0, text, sizeof text, nullptr);
      for (size_t n = strlen(text); n && strchr("\r\n. ", text[n - 1]);) text[--n] = 0;
      fail("the server's certificate is not trusted: ", text);
    }
    CertFreeCertificateChain(built);
  } else {
    fail("the server's certificate could not be checked");
  }
  if (engine) CertFreeCertificateChainEngine(engine);
  if (roots) CertCloseStore(roots, 0);
  return done(ok);
}

bool certificateVerify(Span certificate, Scheme scheme, Span data, Span signature) {
  if (scheme == Scheme::Ed25519) return false;
  PCCERT_CONTEXT context = CertCreateCertificateContext(X509_ASN_ENCODING, certificate.data, DWORD(certificate.size));
  if (!context) return false;
  BCRYPT_KEY_HANDLE key = nullptr;
  bool ok = CryptImportPublicKeyInfoEx2(X509_ASN_ENCODING, &context->pCertInfo->SubjectPublicKeyInfo, 0, nullptr, &key) != FALSE;
  const Sha sha = schemeSha(scheme);
  uint8_t digest[64], raw[132];
  ok = ok && hashOnce(sha, data.data, data.size, digest);
  if (ok && (PssSchemes & bit(scheme))) {
    BCRYPT_PSS_PADDING_INFO padding = {shaName(sha), ULONG(shaSize(sha))};
    ok = BCryptVerifySignature(key, &padding, digest, ULONG(shaSize(sha)), const_cast<PUCHAR>(signature.data),
                               ULONG(signature.size), BCRYPT_PAD_PSS) >= 0;
  } else if (ok) {
    const size_t size = scheme == Scheme::EcdsaP256Sha256 ? 32 : scheme == Scheme::EcdsaP384Sha384 ? 48 : 66;
    const uint8_t *p = signature.data, *end = p + signature.size;
    ok = signature.size > 8 && p[0] == 0x30;
    if (ok) {
      const size_t head = p[1] == 0x81 ? 3 : 2;
      ok = p[head - 1] == signature.size - head;
      p += head;
    }
    ok = ok && takeInteger(p, end, raw, size) && takeInteger(p, end, raw + size, size) && p == end &&
         BCryptVerifySignature(key, nullptr, digest, ULONG(shaSize(sha)), raw, ULONG(size * 2), 0) >= 0;
  }
  if (key) BCryptDestroyKey(key);
  CertFreeCertificateContext(context);
  return ok;
}

} // namespace duck_quic
