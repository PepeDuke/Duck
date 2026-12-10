// Native side of Duck's Http namespace: an HTTP and HTTPS client.
//
// A request is built on the caller's thread, then runs on a pool of worker
// threads (at most MaxWorkers; more requests wait their turn), so starting
// one never blocks. The caller asks whether it is done, or waits for it.
//
//   Windows  WinHTTP, part of the system: its TLS and certificate store.
//   Linux    libcurl, loaded when the first request runs (libcurl.so.4; the
//            DUCK_LIBCURL environment variable names another file), so a
//            program that never makes a request does not need it.
//
// Certificates are always checked. Trust(file) makes a request accept only
// the certificate authorities in that PEM file instead of the system's: for
// a development server or a private service. Such a request does not follow
// redirects, so it never reaches a server the file was not meant for.
//
// Like the other standard runtimes this needs only the C library: no C++
// runtime, exceptions or RTTI.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <new>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <winhttp.h>
#include <wincrypt.h>
#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "crypt32.lib")
#else
#include <dlfcn.h>
#include <pthread.h>
#include <time.h>
#endif

namespace {

// The same numbers as Duck's HttpError.
enum Error { None = 0, BadUrl, Connect, Tls, Timeout, TooLarge, Canceled, Unavailable, Other };

constexpr int MaxWorkers = 16;

// ---------------------------------------------------------------- buffer --

struct Buffer {
  char *data = nullptr;
  size_t size = 0, capacity = 0;
};

bool append(Buffer &b, const void *bytes, size_t n) {
  if (b.size + n + 1 > b.capacity) {
    size_t grown = b.capacity ? b.capacity * 2 : 4096;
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

void freeBuffer(Buffer &b) {
  free(b.data);
  b = Buffer();
}

char *copyText(const char *text, int64_t size) {
  char *copy = static_cast<char *>(malloc(size_t(size) + 1));
  if (!copy) return nullptr;
  if (size) memcpy(copy, text, size_t(size));
  copy[size] = 0;
  return copy;
}

// --------------------------------------------------------------- request --

enum State { New, Queued, Running, Finished };

struct Request {
  // Set before Start, on the caller's thread.
  char *method = nullptr, *url = nullptr, *trust = nullptr;
  Buffer headers;  // "Name: value\r\n" lines
  Buffer body;
  int timeout = 30000;                    // milliseconds, for the whole request
  int64_t maxSize = 64ll * 1024 * 1024;   // response body bytes
  // Shared, under the pool's lock.
  int refs = 1;
  State state = New;
  bool canceled = false;
  Request *next = nullptr;
#ifdef _WIN32
  HINTERNET handle = nullptr;  // while WinHTTP runs it, so Cancel can close it
#endif
  // Written by the worker, read once the request is Finished.
  int status = 0, error = None;
  char message[300] = "";
  Buffer response, responseHeaders;
};

void fail(Request *r, int error, const char *format, const char *detail = "") {
  if (r->error != None) return;  // the first cause is the one to report
  r->error = error;
  snprintf(r->message, sizeof r->message, format, detail);
}

void destroy(Request *r) {
  free(r->method);
  free(r->url);
  free(r->trust);
  freeBuffer(r->headers);
  freeBuffer(r->body);
  freeBuffer(r->response);
  freeBuffer(r->responseHeaders);
  free(r);
}

// -------------------------------------------------------------- the pool --

#ifdef _WIN32
SRWLOCK lock = SRWLOCK_INIT;
CONDITION_VARIABLE work = CONDITION_VARIABLE_INIT, finished = CONDITION_VARIABLE_INIT;
void enter() { AcquireSRWLockExclusive(&lock); }
void leave() { ReleaseSRWLockExclusive(&lock); }
void sleepOn(CONDITION_VARIABLE &c, int ms) { SleepConditionVariableSRW(&c, &lock, ms < 0 ? INFINITE : DWORD(ms), 0); }
void wakeAll(CONDITION_VARIABLE &c) { WakeAllConditionVariable(&c); }
void wakeOne(CONDITION_VARIABLE &c) { WakeConditionVariable(&c); }
uint64_t nowMs() { return GetTickCount64(); }
#else
pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t work = PTHREAD_COND_INITIALIZER, finished = PTHREAD_COND_INITIALIZER;
void enter() { pthread_mutex_lock(&lock); }
void leave() { pthread_mutex_unlock(&lock); }
void sleepOn(pthread_cond_t &c, int ms) {
  if (ms < 0) {
    pthread_cond_wait(&c, &lock);
    return;
  }
  timespec until;
  clock_gettime(CLOCK_REALTIME, &until);
  until.tv_sec += ms / 1000;
  until.tv_nsec += long(ms % 1000) * 1000000;
  if (until.tv_nsec >= 1000000000) {
    until.tv_sec++;
    until.tv_nsec -= 1000000000;
  }
  pthread_cond_timedwait(&c, &lock, &until);
}
void wakeAll(pthread_cond_t &c) { pthread_cond_broadcast(&c); }
void wakeOne(pthread_cond_t &c) { pthread_cond_signal(&c); }
uint64_t nowMs() {
  timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return uint64_t(t.tv_sec) * 1000 + uint64_t(t.tv_nsec) / 1000000;
}
#endif

Request *queueHead = nullptr, *queueTail = nullptr;
int workers = 0, idle = 0;

// Under the lock.
void drop(Request *r) {
  if (--r->refs == 0) destroy(r);
}

void perform(Request *r);

void runWorker() {
  enter();
  for (;;) {
    while (!queueHead) {
      idle++;
      sleepOn(work, -1);
      idle--;
    }
    Request *r = queueHead;
    queueHead = r->next;
    if (!queueHead) queueTail = nullptr;
    r->next = nullptr;
    const bool canceled = r->canceled;
    r->state = Running;
    leave();
    if (canceled)
      fail(r, Canceled, "the request was canceled");
    else
      perform(r);
    enter();
    r->state = Finished;
    wakeAll(finished);
    drop(r);
  }
}

#ifdef _WIN32
DWORD WINAPI workerMain(void *) {
  runWorker();
  return 0;
}
bool startWorker() {
  HANDLE thread = CreateThread(nullptr, 256 * 1024, workerMain, nullptr, 0, nullptr);
  if (!thread) return false;
  CloseHandle(thread);
  return true;
}
#else
void *workerMain(void *) {
  runWorker();
  return nullptr;
}
bool startWorker() {
  pthread_attr_t attributes;
  pthread_attr_init(&attributes);
  pthread_attr_setstacksize(&attributes, 256 * 1024);
  pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
  pthread_t thread;
  const bool started = pthread_create(&thread, &attributes, workerMain, nullptr) == 0;
  pthread_attr_destroy(&attributes);
  return started;
}
#endif

// ------------------------------------------------------- response headers --

// The value of the first `key:` line in a raw header block, without the
// spaces around it; the status line is skipped. Names compare without case.
const char *findHeader(const Buffer &block, const char *key, size_t keySize, size_t &size) {
  const char *p = block.data, *end = block.data + block.size;
  if (!p) return nullptr;
  while (p < end) {
    const char *lineEnd = static_cast<const char *>(memchr(p, '\n', size_t(end - p)));
    if (!lineEnd) lineEnd = end;
    const char *colon = static_cast<const char *>(memchr(p, ':', size_t(lineEnd - p)));
    if (colon && size_t(colon - p) == keySize) {
      bool same = true;
      for (size_t i = 0; i < keySize && same; ++i) {
        char a = p[i], b = key[i];
        if (a >= 'A' && a <= 'Z') a = char(a + 32);
        if (b >= 'A' && b <= 'Z') b = char(b + 32);
        same = a == b;
      }
      if (same) {
        const char *v = colon + 1, *e = lineEnd;
        while (v < e && (*v == ' ' || *v == '\t')) ++v;
        while (e > v && (e[-1] == '\r' || e[-1] == ' ' || e[-1] == '\t')) --e;
        size = size_t(e - v);
        return v;
      }
    }
    p = lineEnd + 1;
  }
  return nullptr;
}

#ifdef _WIN32
// ---------------------------------------------------------------- WinHTTP --

HINTERNET session = nullptr;

wchar_t *wide(const char *text, int size = -1) {
  const int n = MultiByteToWideChar(CP_UTF8, 0, text, size, nullptr, 0);
  wchar_t *out = static_cast<wchar_t *>(malloc((size_t(n) + 1) * sizeof(wchar_t)));
  if (!out) return nullptr;
  MultiByteToWideChar(CP_UTF8, 0, text, size, out, n);
  out[n] = 0;
  return out;
}

void appendNarrow(Buffer &b, const wchar_t *text, int count) {
  const int n = WideCharToMultiByte(CP_UTF8, 0, text, count, nullptr, 0, nullptr, nullptr);
  char *bytes = static_cast<char *>(malloc(size_t(n) + 1));
  if (!bytes) return;
  WideCharToMultiByte(CP_UTF8, 0, text, count, bytes, n, nullptr, nullptr);
  append(b, bytes, size_t(n));
  free(bytes);
}

void systemFailure(Request *r, DWORD code) {
  if (r->canceled) return fail(r, Canceled, "the request was canceled");
  int error = Other;
  switch (code) {
  case ERROR_WINHTTP_TIMEOUT: error = Timeout; break;
  case ERROR_WINHTTP_NAME_NOT_RESOLVED:
  case ERROR_WINHTTP_CANNOT_CONNECT:
  case ERROR_WINHTTP_CONNECTION_ERROR:
  case ERROR_WINHTTP_INVALID_SERVER_RESPONSE: error = Connect; break;
  case ERROR_WINHTTP_SECURE_FAILURE:
  case ERROR_WINHTTP_SECURE_CERT_DATE_INVALID:
  case ERROR_WINHTTP_SECURE_CERT_CN_INVALID:
  case ERROR_WINHTTP_SECURE_INVALID_CA:
  case ERROR_WINHTTP_SECURE_CERT_REV_FAILED:
  case ERROR_WINHTTP_SECURE_CHANNEL_ERROR:
  case ERROR_WINHTTP_SECURE_INVALID_CERT:
  case ERROR_WINHTTP_SECURE_CERT_REVOKED:
  case ERROR_WINHTTP_SECURE_CERT_WRONG_USAGE: error = Tls; break;
  case ERROR_WINHTTP_INVALID_URL:
  case ERROR_WINHTTP_UNRECOGNIZED_SCHEME: error = BadUrl; break;
  case ERROR_WINHTTP_OPERATION_CANCELLED:
  case ERROR_INVALID_HANDLE: error = Canceled; break;
  default: break;
  }
  char text[240] = "";
  FormatMessageA(FORMAT_MESSAGE_FROM_HMODULE | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                 GetModuleHandleA("winhttp.dll"), code, 0, text, sizeof text, nullptr);
  size_t n = strlen(text);
  while (n && (text[n - 1] == '\n' || text[n - 1] == '\r' || text[n - 1] == ' ' || text[n - 1] == '.')) text[--n] = 0;
  if (!n) snprintf(text, sizeof text, "WinHTTP error %lu", code);
  fail(r, error, "%s", text);
}

// The server's certificate must chain to one in the request's Trust file,
// and to nothing else.
bool trusted(Request *r, HINTERNET request) {
  FILE *file = nullptr;
  wchar_t *path = wide(r->trust);
  if (path) file = _wfopen(path, L"rb");
  free(path);
  if (!file) {
    fail(r, Tls, "cannot read the trusted certificates in %s", r->trust);
    return false;
  }
  Buffer pem;
  char chunk[4096];
  for (size_t n; (n = fread(chunk, 1, sizeof chunk, file)) > 0;) append(pem, chunk, n);
  fclose(file);

  HCERTSTORE roots = CertOpenStore(CERT_STORE_PROV_MEMORY, 0, 0, 0, nullptr);
  int added = 0;
  static const char begin[] = "-----BEGIN CERTIFICATE-----", end[] = "-----END CERTIFICATE-----";
  for (const char *p = pem.data; p && (p = strstr(p, begin)) != nullptr;) {
    const char *e = strstr(p, end);
    if (!e) break;
    e += sizeof end - 1;
    DWORD size = 0;
    if (CryptStringToBinaryA(p, DWORD(e - p), CRYPT_STRING_BASE64HEADER, nullptr, &size, nullptr, nullptr)) {
      BYTE *der = static_cast<BYTE *>(malloc(size));
      if (der && CryptStringToBinaryA(p, DWORD(e - p), CRYPT_STRING_BASE64HEADER, der, &size, nullptr, nullptr) &&
          CertAddEncodedCertificateToStore(roots, X509_ASN_ENCODING, der, size, CERT_STORE_ADD_ALWAYS, nullptr))
        added++;
      free(der);
    }
    p = e;
  }
  freeBuffer(pem);
  if (!added) {
    CertCloseStore(roots, 0);
    fail(r, Tls, "%s holds no PEM certificates", r->trust);
    return false;
  }

  PCCERT_CONTEXT server = nullptr;
  DWORD size = sizeof server;
  bool ok = false;
  if (WinHttpQueryOption(request, WINHTTP_OPTION_SERVER_CERT_CONTEXT, &server, &size) && server) {
    CERT_CHAIN_ENGINE_CONFIG config = {};
    config.cbSize = sizeof config;
    config.hExclusiveRoot = roots;
    HCERTCHAINENGINE engine = nullptr;
    if (CertCreateCertificateChainEngine(&config, &engine)) {
      CERT_CHAIN_PARA para = {};
      para.cbSize = sizeof para;
      PCCERT_CHAIN_CONTEXT chain = nullptr;
      if (CertGetCertificateChain(engine, server, nullptr, server->hCertStore, &para, 0, nullptr, &chain)) {
        ok = chain->TrustStatus.dwErrorStatus == CERT_TRUST_NO_ERROR;
        CertFreeCertificateChain(chain);
      }
      CertFreeCertificateChainEngine(engine);
    }
    CertFreeCertificateContext(server);
  }
  CertCloseStore(roots, 0);
  if (!ok) fail(r, Tls, "the server's certificate is not signed by one in %s", r->trust);
  return ok;
}

void perform(Request *r) {
  enter();
  if (!session) {
    session = WinHttpOpen(L"Duck", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (session) {
      DWORD decompress = WINHTTP_DECOMPRESSION_FLAG_ALL;  // Windows 8.1 and later; ignored before
      WinHttpSetOption(session, WINHTTP_OPTION_DECOMPRESSION, &decompress, sizeof decompress);
    }
  }
  HINTERNET shared = session;
  leave();
  if (!shared) return systemFailure(r, GetLastError());

  const uint64_t deadline = nowMs() + uint64_t(r->timeout);
  wchar_t *url = wide(r->url);
  URL_COMPONENTS parts = {};
  parts.dwStructSize = sizeof parts;
  parts.dwSchemeLength = parts.dwHostNameLength = parts.dwUrlPathLength = parts.dwExtraInfoLength = DWORD(-1);
  if (!url || !WinHttpCrackUrl(url, 0, 0, &parts) ||
      (parts.nScheme != INTERNET_SCHEME_HTTP && parts.nScheme != INTERNET_SCHEME_HTTPS) || !parts.dwHostNameLength) {
    free(url);
    return fail(r, BadUrl, "not an http:// or https:// URL: %s", r->url);
  }
  wchar_t host[256];
  if (parts.dwHostNameLength >= 256) {
    free(url);
    return fail(r, BadUrl, "the host name is too long: %s", r->url);
  }
  memcpy(host, parts.lpszHostName, parts.dwHostNameLength * sizeof(wchar_t));
  host[parts.dwHostNameLength] = 0;
  // The path and query run together in the URL; a #fragment is not sent.
  wchar_t *object = parts.dwUrlPathLength ? parts.lpszUrlPath : parts.lpszExtraInfo;
  if (wchar_t *hash = wcschr(url, L'#')) *hash = 0;
  const bool secure = parts.nScheme == INTERNET_SCHEME_HTTPS;

  HINTERNET connection = WinHttpConnect(shared, host, parts.nPort, 0);
  if (!connection) {
    systemFailure(r, GetLastError());
    free(url);
    return;
  }
  wchar_t *method = wide(r->method);
  wchar_t root[] = L"/";
  HINTERNET request = WinHttpOpenRequest(connection, method, object && *object ? object : root, nullptr,
                                         WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, secure ? WINHTTP_FLAG_SECURE : 0);
  free(method);
  free(url);
  if (!request) {
    systemFailure(r, GetLastError());
    WinHttpCloseHandle(connection);
    return;
  }
  enter();
  const bool canceled = r->canceled;
  if (!canceled) r->handle = request;
  leave();

  wchar_t *headers = r->headers.size ? wide(r->headers.data, int(r->headers.size)) : nullptr;
  bool ok = !canceled;
  if (!ok) fail(r, Canceled, "the request was canceled");
  if (ok) {
    const int t = r->timeout;
    WinHttpSetTimeouts(request, t, t, t, t);
    if (r->trust) {
      DWORD flags = SECURITY_FLAG_IGNORE_UNKNOWN_CA;  // checked against the Trust file below
      WinHttpSetOption(request, WINHTTP_OPTION_SECURITY_FLAGS, &flags, sizeof flags);
      DWORD never = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
      WinHttpSetOption(request, WINHTTP_OPTION_REDIRECT_POLICY, &never, sizeof never);
    }
    // The body goes after the handshake, so a Trust check comes before it.
    ok = WinHttpSendRequest(request, headers ? headers : WINHTTP_NO_ADDITIONAL_HEADERS, headers ? DWORD(-1) : 0,
                            WINHTTP_NO_REQUEST_DATA, 0, DWORD(r->body.size), 0) != FALSE;
    if (!ok) systemFailure(r, GetLastError());
  }
  if (ok && r->trust && secure) ok = trusted(r, request);
  for (size_t sent = 0; ok && sent < r->body.size;) {
    DWORD wrote = 0;
    const DWORD part = DWORD(r->body.size - sent > (1u << 20) ? (1u << 20) : r->body.size - sent);
    ok = WinHttpWriteData(request, r->body.data + sent, part, &wrote) != FALSE;
    if (!ok) systemFailure(r, GetLastError());
    sent += wrote;
  }
  if (ok) {
    ok = WinHttpReceiveResponse(request, nullptr) != FALSE;
    if (!ok) systemFailure(r, GetLastError());
  }
  if (ok) {
    DWORD status = 0, size = sizeof status;
    WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                        &status, &size, WINHTTP_NO_HEADER_INDEX);
    r->status = int(status);
    size = 0;
    WinHttpQueryHeaders(request, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX, nullptr, &size,
                        WINHTTP_NO_HEADER_INDEX);
    if (size) {
      wchar_t *raw = static_cast<wchar_t *>(malloc(size + sizeof(wchar_t)));
      if (raw && WinHttpQueryHeaders(request, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX, raw, &size,
                                     WINHTTP_NO_HEADER_INDEX))
        appendNarrow(r->responseHeaders, raw, int(size / sizeof(wchar_t)));
      free(raw);
    }
  }
  char chunk[64 * 1024];
  while (ok) {
    DWORD got = 0;
    if (!WinHttpReadData(request, chunk, sizeof chunk, &got)) {
      systemFailure(r, GetLastError());
      ok = false;
    } else if (!got) {
      break;
    } else if (int64_t(r->response.size + got) > r->maxSize) {
      fail(r, TooLarge, "the response is larger than the request's MaxSize");
      ok = false;
    } else if (!append(r->response, chunk, got)) {
      fail(r, Other, "out of memory for the response");
      ok = false;
    } else if (nowMs() > deadline) {
      fail(r, Timeout, "the request took longer than its timeout");
      ok = false;
    }
  }
  free(headers);
  enter();
  // Cancel may have closed it already, to interrupt a call above.
  if (r->handle) WinHttpCloseHandle(r->handle);
  r->handle = nullptr;
  leave();
  WinHttpCloseHandle(connection);
}

void interrupt(Request *r) {
  if (r->handle) {
    WinHttpCloseHandle(r->handle);
    r->handle = nullptr;
  }
}

#else
// ---------------------------------------------------------------- libcurl --

typedef void CURL;
struct curl_slist;
typedef int CURLcode;

// From curl.h, whose values are part of libcurl's stable ABI.
enum : int {
  OPT_URL = 10002, OPT_ERRORBUFFER = 10010, OPT_WRITEFUNCTION = 20011, OPT_WRITEDATA = 10001,
  OPT_POSTFIELDS = 10015, OPT_HTTPHEADER = 10023, OPT_HEADERDATA = 10029, OPT_CUSTOMREQUEST = 10036,
  OPT_NOPROGRESS = 43, OPT_NOBODY = 44, OPT_FOLLOWLOCATION = 52, OPT_XFERINFODATA = 10057, OPT_CAINFO = 10065,
  OPT_MAXREDIRS = 68, OPT_HEADERFUNCTION = 20079, OPT_CAPATH = 10097, OPT_NOSIGNAL = 99,
  OPT_ACCEPT_ENCODING = 10102, OPT_POSTFIELDSIZE_LARGE = 30120, OPT_TIMEOUT_MS = 155, OPT_CONNECTTIMEOUT_MS = 156,
  OPT_XFERINFOFUNCTION = 20219, OPT_PROTOCOLS_STR = 10318, OPT_REDIR_PROTOCOLS_STR = 10319,
  INFO_RESPONSE_CODE = 0x200002, GLOBAL_DEFAULT = 3,
  E_OK = 0, E_UNSUPPORTED_PROTOCOL = 1, E_URL_MALFORMAT = 3, E_COULDNT_RESOLVE_PROXY = 5,
  E_COULDNT_RESOLVE_HOST = 6, E_COULDNT_CONNECT = 7, E_WRITE_ERROR = 23, E_OPERATION_TIMEDOUT = 28,
  E_SSL_CONNECT_ERROR = 35, E_ABORTED_BY_CALLBACK = 42, E_TOO_MANY_REDIRECTS = 47, E_GOT_NOTHING = 52,
  E_SEND_ERROR = 55, E_RECV_ERROR = 56, E_PEER_FAILED_VERIFICATION = 60, E_SSL_CACERT_BADFILE = 77,
};

struct Curl {
  bool tried = false, loaded = false;
  char why[200] = "";
  CURLcode (*globalInit)(long);
  CURL *(*easyInit)();
  CURLcode (*setopt)(CURL *, int, ...);
  CURLcode (*perform)(CURL *);
  CURLcode (*getinfo)(CURL *, int, ...);
  void (*cleanup)(CURL *);
  curl_slist *(*slistAppend)(curl_slist *, const char *);
  void (*slistFree)(curl_slist *);
  const char *(*strerror)(CURLcode);
} curl;

// Under the lock, once.
bool loadCurl() {
  if (curl.tried) return curl.loaded;
  curl.tried = true;
  const char *custom = getenv("DUCK_LIBCURL");
  void *library = custom && *custom ? dlopen(custom, RTLD_NOW | RTLD_LOCAL) : nullptr;
  if (!library && !(custom && *custom)) {
    library = dlopen("libcurl.so.4", RTLD_NOW | RTLD_LOCAL);
    if (!library) library = dlopen("libcurl-gnutls.so.4", RTLD_NOW | RTLD_LOCAL);
  }
  if (!library) {
    snprintf(curl.why, sizeof curl.why, "%s",
             custom && *custom ? "DUCK_LIBCURL names a file that is not a libcurl library"
                               : "Http needs libcurl: install it (apt install libcurl4)");
    return false;
  }
  bool all = true;
  auto find = [&](const char *name) {
    void *f = dlsym(library, name);
    all = all && f;
    return f;
  };
  curl.globalInit = reinterpret_cast<CURLcode (*)(long)>(find("curl_global_init"));
  curl.easyInit = reinterpret_cast<CURL *(*)()>(find("curl_easy_init"));
  curl.setopt = reinterpret_cast<CURLcode (*)(CURL *, int, ...)>(find("curl_easy_setopt"));
  curl.perform = reinterpret_cast<CURLcode (*)(CURL *)>(find("curl_easy_perform"));
  curl.getinfo = reinterpret_cast<CURLcode (*)(CURL *, int, ...)>(find("curl_easy_getinfo"));
  curl.cleanup = reinterpret_cast<void (*)(CURL *)>(find("curl_easy_cleanup"));
  curl.slistAppend = reinterpret_cast<curl_slist *(*)(curl_slist *, const char *)>(find("curl_slist_append"));
  curl.slistFree = reinterpret_cast<void (*)(curl_slist *)>(find("curl_slist_free_all"));
  curl.strerror = reinterpret_cast<const char *(*)(CURLcode)>(find("curl_easy_strerror"));
  if (!all || curl.globalInit(GLOBAL_DEFAULT) != E_OK) {
    snprintf(curl.why, sizeof curl.why, "the libcurl library found is missing functions Http needs");
    return false;
  }
  curl.loaded = true;
  return true;
}

size_t onBody(char *data, size_t one, size_t count, void *user) {
  Request *r = static_cast<Request *>(user);
  const size_t n = one * count;
  if (int64_t(r->response.size + n) > r->maxSize) {
    fail(r, TooLarge, "the response is larger than the request's MaxSize");
    return 0;
  }
  if (!append(r->response, data, n)) {
    fail(r, Other, "out of memory for the response");
    return 0;
  }
  return n;
}

size_t onHeader(char *data, size_t one, size_t count, void *user) {
  Request *r = static_cast<Request *>(user);
  const size_t n = one * count;
  // Each response in a redirect chain starts over with its status line.
  if (n >= 5 && memcmp(data, "HTTP/", 5) == 0) r->responseHeaders.size = 0;
  append(r->responseHeaders, data, n);
  return n;
}

int onProgress(void *user, int64_t, int64_t, int64_t, int64_t) {
  Request *r = static_cast<Request *>(user);
  enter();
  const bool canceled = r->canceled;
  leave();
  return canceled ? 1 : 0;
}

void perform(Request *r) {
  enter();
  const bool loaded = loadCurl();
  leave();
  if (!loaded) return fail(r, Unavailable, "%s", curl.why);
  if (strncmp(r->url, "http://", 7) != 0 && strncmp(r->url, "https://", 8) != 0)
    return fail(r, BadUrl, "not an http:// or https:// URL: %s", r->url);

  CURL *c = curl.easyInit();
  if (!c) return fail(r, Other, "libcurl could not start a request");
  char errors[256] = "";
  curl_slist *list = nullptr;
  for (const char *p = r->headers.data, *end = p + r->headers.size; p && p < end;) {
    const char *e = strstr(p, "\r\n");
    char line[8192];
    const size_t n = size_t(e - p) < sizeof line ? size_t(e - p) : sizeof line - 1;
    memcpy(line, p, n);
    line[n] = 0;
    list = curl.slistAppend(list, line);
    p = e + 2;
  }
  list = curl.slistAppend(list, "Expect:");  // no 100-continue round trip before a body

  curl.setopt(c, OPT_URL, r->url);
  curl.setopt(c, OPT_ERRORBUFFER, errors);
  curl.setopt(c, OPT_NOSIGNAL, 1L);
  curl.setopt(c, OPT_PROTOCOLS_STR, "http,https");
  curl.setopt(c, OPT_REDIR_PROTOCOLS_STR, "http,https");
  curl.setopt(c, OPT_FOLLOWLOCATION, r->trust ? 0L : 1L);
  curl.setopt(c, OPT_MAXREDIRS, 10L);
  curl.setopt(c, OPT_TIMEOUT_MS, long(r->timeout));
  curl.setopt(c, OPT_CONNECTTIMEOUT_MS, long(r->timeout));
  curl.setopt(c, OPT_ACCEPT_ENCODING, "");  // every encoding this libcurl can decode
  curl.setopt(c, OPT_HTTPHEADER, list);
  curl.setopt(c, OPT_WRITEFUNCTION, onBody);
  curl.setopt(c, OPT_WRITEDATA, r);
  curl.setopt(c, OPT_HEADERFUNCTION, onHeader);
  curl.setopt(c, OPT_HEADERDATA, r);
  curl.setopt(c, OPT_NOPROGRESS, 0L);
  curl.setopt(c, OPT_XFERINFOFUNCTION, onProgress);
  curl.setopt(c, OPT_XFERINFODATA, r);
  if (r->trust) {
    curl.setopt(c, OPT_CAINFO, r->trust);
    curl.setopt(c, OPT_CAPATH, static_cast<char *>(nullptr));
  }
  if (!strcmp(r->method, "HEAD")) {
    curl.setopt(c, OPT_NOBODY, 1L);
  } else {
    if (r->body.size || !strcmp(r->method, "POST") || !strcmp(r->method, "PUT") || !strcmp(r->method, "PATCH")) {
      curl.setopt(c, OPT_POSTFIELDS, r->body.data ? r->body.data : "");
      curl.setopt(c, OPT_POSTFIELDSIZE_LARGE, int64_t(r->body.size));
    }
    curl.setopt(c, OPT_CUSTOMREQUEST, r->method);
  }

  const CURLcode result = curl.perform(c);
  long status = 0;
  curl.getinfo(c, INFO_RESPONSE_CODE, &status);
  if (result != E_OK) {
    int error = Other;
    switch (result) {
    case E_UNSUPPORTED_PROTOCOL:
    case E_URL_MALFORMAT: error = BadUrl; break;
    case E_COULDNT_RESOLVE_PROXY:
    case E_COULDNT_RESOLVE_HOST:
    case E_COULDNT_CONNECT:
    case E_GOT_NOTHING:
    case E_SEND_ERROR:
    case E_RECV_ERROR: error = Connect; break;
    case E_OPERATION_TIMEDOUT: error = Timeout; break;
    case E_SSL_CONNECT_ERROR:
    case E_PEER_FAILED_VERIFICATION:
    case E_SSL_CACERT_BADFILE: error = Tls; break;
    case E_ABORTED_BY_CALLBACK: error = Canceled; break;
    default: break;
    }
    fail(r, error, "%s", errors[0] ? errors : curl.strerror(result));
  } else {
    r->status = int(status);
  }
  curl.cleanup(c);
  curl.slistFree(list);
}

void interrupt(Request *) {}  // the progress callback sees the flag
#endif

bool unstarted(Request *r) {
  enter();
  const bool fresh = r->state == New;
  leave();
  return fresh;
}

// A header line must not smuggle another one in.
bool clean(const char *text, int64_t size, bool name) {
  for (int64_t i = 0; i < size; ++i) {
    const unsigned char c = static_cast<unsigned char>(text[i]);
    if (c == '\r' || c == '\n' || c == 0 || (name && (c == ':' || c <= ' ' || c >= 0x7F))) return false;
  }
  return size > 0 || !name;
}

} // namespace

extern "C" {

void *duck_http_create(const char *method, int64_t methodSize, const char *url, int64_t urlSize) {
  Request *r = static_cast<Request *>(calloc(1, sizeof(Request)));
  if (!r) return nullptr;
  new (r) Request();
  r->method = copyText(method, methodSize);
  r->url = copyText(url, urlSize);
  if (!r->method || !r->url) {
    destroy(r);
    return nullptr;
  }
  for (char *p = r->method; *p; ++p)
    if (*p >= 'a' && *p <= 'z') *p = char(*p - 32);
  if (!clean(method, methodSize, true)) fail(r, BadUrl, "not an HTTP method: %s", r->method);
  return r;
}

int duck_http_add_header(void *handle, const char *key, int64_t keySize, const char *value, int64_t valueSize) {
  Request *r = static_cast<Request *>(handle);
  if (!r || !unstarted(r) || !clean(key, keySize, true) || !clean(value, valueSize, false)) return 0;
  append(r->headers, key, size_t(keySize));
  append(r->headers, ": ", 2);
  append(r->headers, value, size_t(valueSize));
  append(r->headers, "\r\n", 2);
  return 1;
}

int duck_http_set_body(void *handle, const void *data, int64_t size) {
  Request *r = static_cast<Request *>(handle);
  if (!r || !unstarted(r) || size < 0) return 0;
  r->body.size = 0;
  return append(r->body, data, size_t(size)) ? 1 : 0;
}

int duck_http_set_text(void *handle, const char *text, int64_t size) { return duck_http_set_body(handle, text, size); }

void duck_http_set_timeout(void *handle, int milliseconds) {
  Request *r = static_cast<Request *>(handle);
  if (r && unstarted(r)) r->timeout = milliseconds > 0 ? milliseconds : 1;
}

void duck_http_set_max_size(void *handle, int64_t bytes) {
  Request *r = static_cast<Request *>(handle);
  if (r && unstarted(r)) r->maxSize = bytes > 0 ? bytes : 0;
}

int duck_http_set_trust(void *handle, const char *path, int64_t size) {
  Request *r = static_cast<Request *>(handle);
  if (!r || !unstarted(r) || size <= 0) return 0;
  free(r->trust);
  r->trust = copyText(path, size);
  return r->trust ? 1 : 0;
}

int duck_http_start(void *handle) {
  Request *r = static_cast<Request *>(handle);
  if (!r) return 0;
  enter();
  if (r->state != New) {
    leave();
    return 0;
  }
  if (r->error != None) {  // refused while it was built: done at once
    r->state = Finished;
    leave();
    return 1;
  }
  r->refs++;
  r->state = Queued;
  if (queueTail)
    queueTail->next = r;
  else
    queueHead = r;
  queueTail = r;
  if (idle == 0 && workers < MaxWorkers && startWorker()) workers++;
  if (workers == 0) {  // no thread could start: take it back
    queueHead = queueTail = nullptr;
    r->refs--;
    r->state = Finished;
    fail(r, Other, "Http could not start a worker thread");
  }
  wakeOne(work);
  leave();
  return 1;
}

int duck_http_done(void *handle) {
  Request *r = static_cast<Request *>(handle);
  if (!r) return 1;
  enter();
  const bool done = r->state == Finished;
  leave();
  return done ? 1 : 0;
}

// Waits up to `milliseconds` (forever when negative); 1 once it is done.
int duck_http_wait(void *handle, int milliseconds) {
  Request *r = static_cast<Request *>(handle);
  if (!r) return 1;
  const uint64_t until = nowMs() + uint64_t(milliseconds < 0 ? 0 : milliseconds);
  enter();
  while (r->state != Finished && r->state != New) {
    if (milliseconds < 0) {
      sleepOn(finished, -1);
    } else {
      const uint64_t now = nowMs();
      if (now >= until) break;
      sleepOn(finished, int(until - now));
    }
  }
  const bool done = r->state == Finished;
  leave();
  return done ? 1 : 0;
}

void duck_http_cancel(void *handle) {
  Request *r = static_cast<Request *>(handle);
  if (!r) return;
  enter();
  if (r->state != Finished) {
    r->canceled = true;
    if (r->state == New) {
      r->state = Finished;
      fail(r, Canceled, "the request was canceled");
    } else {
      interrupt(r);
    }
  }
  leave();
}

// The caller's handle goes; a running request finishes on its worker first.
void duck_http_release(void *handle) {
  Request *r = static_cast<Request *>(handle);
  if (!r) return;
  enter();
  if (r->state == Queued || r->state == Running) {
    r->canceled = true;
    interrupt(r);
  }
  drop(r);
  leave();
}

static Request *finishedRequest(void *handle) {
  Request *r = static_cast<Request *>(handle);
  return r && duck_http_done(r) ? r : nullptr;
}

int duck_http_status(void *handle) {
  Request *r = finishedRequest(handle);
  return r ? r->status : 0;
}

int duck_http_error(void *handle) {
  Request *r = finishedRequest(handle);
  return r ? r->error : None;
}

const char *duck_http_message(void *handle, int64_t *size) {
  Request *r = finishedRequest(handle);
  *size = r ? int64_t(strlen(r->message)) : 0;
  return r ? r->message : "";
}

const char *duck_http_body(void *handle, int64_t *size) {
  Request *r = finishedRequest(handle);
  *size = r ? int64_t(r->response.size) : 0;
  return r && r->response.data ? r->response.data : "";
}

int64_t duck_http_copy_body(void *handle, void *to, int64_t size) {
  Request *r = finishedRequest(handle);
  if (!r) return 0;
  const int64_t total = int64_t(r->response.size);
  if (to && size > 0) memcpy(to, r->response.data, size_t(size < total ? size : total));
  return total;
}

const char *duck_http_header(void *handle, const char *key, int64_t keySize, int64_t *size) {
  Request *r = finishedRequest(handle);
  size_t found = 0;
  const char *value = r ? findHeader(r->responseHeaders, key, size_t(keySize), found) : nullptr;
  *size = value ? int64_t(found) : 0;
  return value ? value : "";
}

} // extern "C"
