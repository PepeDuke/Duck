// Native side of Duck's HttpServer: HTTP/1.1, HTTP/2 and HTTP/3.
//
// One thread per server accepts connections and reads requests with
// non-blocking sockets and poll. A complete request waits in a queue until
// Duck code takes it with Next, and is answered whenever that code calls
// Reply, from any thread; the server thread then writes the response. Duck
// code never runs on the server thread.
//
// With a certificate (ServeHttps) every connection is TLS (ServerTls.cpp),
// and ALPN picks HTTP/2 or HTTP/1.1. Without one, connections are plain
// HTTP/1.1, or HTTP/2 when the client starts with HTTP/2's preface (prior
// knowledge, as a proxy such as Caddy can be told to use).
//
// A server with a certificate also answers HTTP/3 and WebTransport, on the
// same port number over UDP: Standard/Quic, on a thread of its own, which
// puts requests in the same queue. Replies over TCP tell clients about it
// (Alt-Svc). Where UDP cannot be had, the server goes on without.
//
// It is strict, since it faces the internet:
//   - request line and headers at most MaxHeader bytes (431 otherwise);
//   - a body at most the server's MaxBody bytes (413); in HTTP/1.1
//     Content-Length or chunked, never both (400: the two disagreeing is how
//     requests are smuggled past a proxy);
//   - a request must arrive within the request timeout of its first byte
//     (408), an idle connection closes after the idle timeout, and a client
//     that stops reading its response is dropped after the request timeout;
//   - at most MaxConnections connections, and in HTTP/2 at most MaxStreams
//     requests at once per connection; floods of resets or control frames
//     end the connection.
//
// Like the other standard runtimes this needs only the C library: no C++
// runtime, exceptions or RTTI.
#include "../Quic/Http3.h"
#include "ServerParts.h"

#include <stdio.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#pragma comment(lib, "ws2_32.lib")
typedef SOCKET Socket;
typedef WSAPOLLFD PollEntry;
const Socket NoSocket = INVALID_SOCKET;
#else
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
typedef int Socket;
typedef pollfd PollEntry;
const Socket NoSocket = -1;
#endif

using namespace duck_http_server;

namespace {

constexpr int64_t DefaultMaxBody = 1024 * 1024;
constexpr uint64_t RequestTimeout = 30000, IdleTimeout = 60000;  // milliseconds
constexpr int MaxConnections = 1024;
constexpr int MaxStreams = 100;
constexpr size_t Backlog = 256 * 1024;  // HTTP/2 data queued to send before waiting for the socket
constexpr char Preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
constexpr size_t PrefaceSize = sizeof Preface - 1;

// --------------------------------------------------------- platform bits --

#ifdef _WIN32
struct Lock {
  SRWLOCK lock = SRWLOCK_INIT;
  CONDITION_VARIABLE arrived = CONDITION_VARIABLE_INIT;
  void enter() { AcquireSRWLockExclusive(&lock); }
  void leave() { ReleaseSRWLockExclusive(&lock); }
  void wait(int ms) { SleepConditionVariableSRW(&arrived, &lock, ms < 0 ? INFINITE : DWORD(ms), 0); }
  void wakeAll() { WakeAllConditionVariable(&arrived); }
};
uint64_t nowMs() { return GetTickCount64(); }
void closeSocket(Socket s) { closesocket(s); }
bool wouldBlock() {
  const int e = WSAGetLastError();
  return e == WSAEWOULDBLOCK || e == WSAEINTR;
}
bool nonBlocking(Socket s) {
  u_long on = 1;
  return ioctlsocket(s, FIONBIO, &on) == 0;
}
int pollAll(PollEntry *entries, size_t count, int ms) { return WSAPoll(entries, ULONG(count), ms); }
bool startSockets() {
  WSADATA data;
  return WSAStartup(MAKEWORD(2, 2), &data) == 0;
}
const int SendFlags = 0;
#else
struct Lock {
  pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
  pthread_cond_t arrived = PTHREAD_COND_INITIALIZER;
  void enter() { pthread_mutex_lock(&lock); }
  void leave() { pthread_mutex_unlock(&lock); }
  void wait(int ms) {
    if (ms < 0) {
      pthread_cond_wait(&arrived, &lock);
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
    pthread_cond_timedwait(&arrived, &lock, &until);
  }
  void wakeAll() { pthread_cond_broadcast(&arrived); }
};
uint64_t nowMs() {
  timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return uint64_t(t.tv_sec) * 1000 + uint64_t(t.tv_nsec) / 1000000;
}
void closeSocket(Socket s) { close(s); }
bool wouldBlock() { return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR; }
bool nonBlocking(Socket s) {
  const int flags = fcntl(s, F_GETFL, 0);
  return flags >= 0 && fcntl(s, F_SETFL, flags | O_NONBLOCK) == 0;
}
int pollAll(PollEntry *entries, size_t count, int ms) { return poll(entries, nfds_t(count), ms); }
bool startSockets() { return true; }
const int SendFlags = MSG_NOSIGNAL;
#endif

bool sameText(const char *a, const char *b, size_t n) {
  for (size_t i = 0; i < n; ++i) {
    char x = a[i], y = b[i];
    if (x >= 'A' && x <= 'Z') x = char(x + 32);
    if (y >= 'A' && y <= 'Z') y = char(y + 32);
    if (x != y) return false;
  }
  return true;
}

// The value of the first `key:` line in a header block, trimmed; null when
// there is none. The block's first line (the request line) is skipped.
const char *findHeader(const char *block, size_t blockSize, const char *key, size_t keySize, size_t &size) {
  const char *p = block, *end = block + blockSize;
  const char *first = static_cast<const char *>(memchr(p, '\n', blockSize));
  if (!first) return nullptr;
  p = first + 1;
  while (p < end) {
    const char *lineEnd = static_cast<const char *>(memchr(p, '\n', size_t(end - p)));
    if (!lineEnd) lineEnd = end;
    const char *colon = static_cast<const char *>(memchr(p, ':', size_t(lineEnd - p)));
    if (colon && size_t(colon - p) == keySize && sameText(p, key, keySize)) {
      const char *v = colon + 1, *e = lineEnd;
      while (v < e && (*v == ' ' || *v == '\t')) ++v;
      while (e > v && (e[-1] == '\r' || e[-1] == ' ' || e[-1] == '\t')) --e;
      size = size_t(e - v);
      return v;
    }
    p = lineEnd + 1;
  }
  return nullptr;
}

const char *reason(int status) {
  switch (status) {
  case 100: return "Continue";
  case 200: return "OK";
  case 201: return "Created";
  case 202: return "Accepted";
  case 204: return "No Content";
  case 301: return "Moved Permanently";
  case 302: return "Found";
  case 303: return "See Other";
  case 304: return "Not Modified";
  case 307: return "Temporary Redirect";
  case 308: return "Permanent Redirect";
  case 400: return "Bad Request";
  case 401: return "Unauthorized";
  case 403: return "Forbidden";
  case 404: return "Not Found";
  case 405: return "Method Not Allowed";
  case 408: return "Request Timeout";
  case 409: return "Conflict";
  case 413: return "Content Too Large";
  case 415: return "Unsupported Media Type";
  case 422: return "Unprocessable Content";
  case 429: return "Too Many Requests";
  case 431: return "Request Header Fields Too Large";
  case 500: return "Internal Server Error";
  case 501: return "Not Implemented";
  case 502: return "Bad Gateway";
  case 503: return "Service Unavailable";
  case 505: return "HTTP Version Not Supported";
  default: return status < 300 ? "OK" : status < 400 ? "Redirect" : status < 500 ? "Client Error" : "Server Error";
  }
}

bool bodyless(int status) { return status < 200 || status == 204 || status == 304; }

// ---------------------------------------------------------------- shapes --

struct Server;

// One request, shared by the server thread and the Duck object.
struct Request {
  int refs = 1;
  Server *server = nullptr;
  uint32_t connection = 0, generation = 0, stream = 0;  // whom to answer; stream 0 is HTTP/1
  bool replied = false, close = false, isHead = false;
  Request *next = nullptr;  // in the ready queue
  Buffer head;              // request line and headers, HTTP/1 style even for HTTP/2
  Buffer body;              // decoded
  Buffer extra;             // response headers added before Reply, "Key: value\r\n" each
  Buffer decoded;           // the last Path or Query, %-decoded
  char method[24] = "";
  char address[64] = "";
  char protocol[12] = "";
  size_t targetStart = 0, targetSize = 0;  // in head
  int64_t declaredLength = -1;             // HTTP/2's content-length, checked against the body
  // HTTP/3: whom to answer, and the WebTransport session asked for.
  bool http3 = false;
  int http3Connection = 0, session = 0;
  int64_t http3Stream = 0;
};

// A response from Duck code, for the server thread to write.
struct Reply {
  uint32_t connection = 0, generation = 0, stream = 0;
  int status = 500;
  bool close = false, isHead = false;
  Buffer headers, type, body;
  Reply *next = nullptr;
};

// An HTTP/2 stream: a request arriving, with Duck code, or being answered.
struct Stream {
  uint32_t id = 0;
  bool receiving = false, waiting = false, sending = false;
  bool refused = false;        // answered by the server before the request was all here
  Request *request = nullptr;  // while receiving
  Buffer body;                 // the response's, while sending
  size_t bodySent = 0;
  int64_t window = 0;          // how much we may send
  uint64_t since = 0;
  Stream *next = nullptr;
};

struct Http2 {
  Hpack decoder;
  bool preface = false, goingAway = false;
  uint32_t lastStream = 0;
  int64_t window = 65535;           // connection: how much we may send
  uint32_t initialWindow = 65535;   // the client's, for new streams
  uint32_t maxFrame = 16384;        // the client's
  Stream *streams = nullptr;
  int count = 0;
  // A header block still arriving in CONTINUATION frames.
  uint32_t blockStream = 0;
  uint8_t blockFlags = 0;
  Buffer block;
  // Flood limits, over ten-second windows.
  uint64_t windowStart = 0;
  int resets = 0, controls = 0;
};

enum Phase { Reading, Waiting, Writing };  // HTTP/1

struct Connection {
  Socket socket = NoSocket;
  uint32_t generation = 0;
  TlsSession *tls = nullptr;
  bool shutdownSent = false;
  Buffer in;    // plaintext received, not yet used
  Buffer wire;  // bytes to send
  size_t sent = 0;
  uint64_t since = 0;     // when the current request's first byte, or the idle time, began
  uint64_t lastSend = 0;  // when sending last made progress
  bool started = false;   // some of the current request has arrived
  bool closeAfter = false;
  // Closing: sending is shut down, and what the client still sends is read
  // and dropped for a moment, so a last response (a 413, a GOAWAY) is not
  // lost to a reset from unread data.
  bool lingering = false;
  uint64_t lingerUntil = 0;
  char address[64] = "";
  // HTTP/1.
  Phase phase = Reading;
  size_t headSize = 0;
  bool chunked = false;
  int64_t length = 0;
  size_t chunkAt = 0;
  Request *request = nullptr;
  // HTTP/2.
  Http2 *h2 = nullptr;
};

struct Server {
  Lock lock;
  int refs = 1;  // the Duck object and each request
  bool stopping = false, listening = false, secure = false;
  char message[300] = "";
  int port = 0;
  int64_t maxBody = DefaultMaxBody;
  uint64_t requestTimeout = RequestTimeout, idleTimeout = IdleTimeout;
  TlsConfig *tls = nullptr;
  Http3Server *http3 = nullptr;
  char certificateHash[65] = "";
  char altSvc[64] = "";  // the header that offers HTTP/3
  Socket listener = NoSocket, wake = NoSocket;
  sockaddr_storage wakeAddress;
  int wakeAddressSize = 0;
  Connection *connections = nullptr;  // MaxConnections slots
  int open = 0;
  Request *readyHead = nullptr, *readyTail = nullptr;
  Reply *replies = nullptr;  // from Duck, for the server thread to send
#ifdef _WIN32
  HANDLE thread = nullptr;
#else
  pthread_t thread;
  bool threadStarted = false;
#endif
};

void releaseRequest(Request *r);

void freeRequest(Request *r) {
  freeBuffer(r->head);
  freeBuffer(r->body);
  freeBuffer(r->extra);
  freeBuffer(r->decoded);
  free(r);
}

void freeReply(Reply *r) {
  freeBuffer(r->headers);
  freeBuffer(r->type);
  freeBuffer(r->body);
  free(r);
}

void wakeServer(Server *s) {
  const char byte = 1;
  sendto(s->wake, &byte, 1, 0, reinterpret_cast<const sockaddr *>(&s->wakeAddress), s->wakeAddressSize);
}

Request *newRequest(Server *s, const char *address) {
  Request *r = make<Request>();
  if (!r) return nullptr;
  r->server = s;
  s->lock.enter();
  s->refs++;
  s->lock.leave();
  snprintf(r->address, sizeof r->address, "%s", address);
  return r;
}

// Hands a complete request to Duck code.
void queueRequest(Server *s, Request *r) {
  s->lock.enter();
  if (s->readyTail)
    s->readyTail->next = r;
  else
    s->readyHead = r;
  s->readyTail = r;
  s->lock.wakeAll();
  s->lock.leave();
}

int64_t maxBodyOf(Server *s) {
  s->lock.enter();
  const int64_t maxBody = s->maxBody;
  s->lock.leave();
  return maxBody;
}

// ------------------------------------------------------------ connection --

// Bytes for the client, through TLS when the connection has it.
void output(Connection &c, const void *data, size_t size) {
  if (!size) return;
  if (!c.wire.size) c.lastSend = nowMs();
  if (c.tls) {
    if (!tlsSend(c.tls, static_cast<const char *>(data), size, c.wire)) c.closeAfter = true;
  } else {
    append(c.wire, data, size);
  }
}

void outputText(Connection &c, const char *text) { output(c, text, strlen(text)); }

size_t unsent(const Connection &c) { return c.wire.size - c.sent; }

void freeStream(Stream *st) {
  if (st->request) releaseRequest(st->request);
  freeBuffer(st->body);
  unmake(st);
}

void freeHttp2(Http2 *h) {
  while (h->streams) {
    Stream *next = h->streams->next;
    freeStream(h->streams);
    h->streams = next;
  }
  hpackFree(h->decoder);
  freeBuffer(h->block);
  unmake(h);
}

void closeConnection(Server *s, Connection &c) {
  if (c.socket == NoSocket) return;
  closeSocket(c.socket);
  c.socket = NoSocket;
  c.generation++;
  c.lingering = false;
  freeBuffer(c.in);
  freeBuffer(c.wire);
  c.sent = 0;
  if (c.tls) tlsFree(c.tls);
  c.tls = nullptr;
  if (c.h2) freeHttp2(c.h2);
  c.h2 = nullptr;
  if (c.request) {
    releaseRequest(c.request);
    c.request = nullptr;
  }
  s->open--;
}

// Writes what it can without blocking. False when the connection failed.
bool flush(Connection &c) {
  while (unsent(c)) {
    const size_t part = unsent(c) < (1u << 30) ? unsent(c) : (1u << 30);
    const auto wrote = send(c.socket, c.wire.data + c.sent, int(part), SendFlags);
    if (wrote < 0) return wouldBlock();
    if (wrote == 0) return true;
    c.sent += size_t(wrote);
    c.lastSend = nowMs();
  }
  c.wire.size = 0;
  c.sent = 0;
  return true;
}

// ---------------------------------------------------------------- HTTP/1 --

// A response the server writes itself, for a request it refuses. The
// connection closes after it.
void refuse(Connection &c, int status) {
  char text[256];
  const char *why = reason(status);
  const int n = snprintf(text, sizeof text,
                         "HTTP/1.1 %d %s\r\nContent-Type: text/plain\r\nContent-Length: %d\r\nConnection: close\r\n\r\n%s\n",
                         status, why, int(strlen(why) + 1), why);
  output(c, text, size_t(n));
  c.phase = Writing;
  c.closeAfter = true;
  // A request refused while it arrived is never seen by Duck code.
  if (c.request) c.request->replied = true;
}

// Reads the request line and headers once they are all in `in`. Returns
// false after refusing the request.
bool readHead(Server *s, Connection &c, size_t headSize) {
  Request *r = newRequest(s, c.address);
  if (!r) return refuse(c, 503), false;
  c.request = r;
  append(r->head, c.in.data, headSize);
  c.headSize = headSize;

  // The request line: METHOD SP TARGET SP HTTP/1.x CRLF.
  const char *line = r->head.data, *lineEnd = strstr(line, "\r\n");
  const char *space = static_cast<const char *>(memchr(line, ' ', size_t(lineEnd - line)));
  if (!space || space == line || size_t(space - line) >= sizeof r->method) return refuse(c, 400), false;
  for (const char *p = line; p < space; ++p)
    if (!tokenByte(static_cast<unsigned char>(*p))) return refuse(c, 400), false;
  memcpy(r->method, line, size_t(space - line));
  r->isHead = !strcmp(r->method, "HEAD");
  const char *target = space + 1;
  const char *space2 = static_cast<const char *>(memchr(target, ' ', size_t(lineEnd - target)));
  if (!space2 || space2 == target || *target != '/') return refuse(c, 400), false;
  for (const char *p = target; p < space2; ++p)
    if (static_cast<unsigned char>(*p) <= ' ' || *p == 0x7F) return refuse(c, 400), false;
  r->targetStart = size_t(target - line);
  r->targetSize = size_t(space2 - target);
  const char *version = space2 + 1;
  const size_t versionSize = size_t(lineEnd - version);
  bool keepAlive;
  if (versionSize == 8 && !memcmp(version, "HTTP/1.1", 8))
    keepAlive = true;
  else if (versionSize == 8 && !memcmp(version, "HTTP/1.0", 8))
    keepAlive = false;
  else
    return refuse(c, versionSize >= 5 && !memcmp(version, "HTTP/", 5) ? 505 : 400), false;
  memcpy(r->protocol, version, 8);

  // Header lines: a token, a colon, a value; no folded lines.
  for (const char *p = lineEnd + 2; p < r->head.data + headSize - 2;) {
    const char *e = strstr(p, "\r\n");
    if (*p == ' ' || *p == '\t') return refuse(c, 400), false;
    const char *colon = static_cast<const char *>(memchr(p, ':', size_t(e - p)));
    if (!colon || colon == p) return refuse(c, 400), false;
    for (const char *q = p; q < colon; ++q)
      if (!tokenByte(static_cast<unsigned char>(*q))) return refuse(c, 400), false;
    for (const char *q = colon + 1; q < e; ++q)
      if ((static_cast<unsigned char>(*q) < 0x20 && *q != '\t') || *q == 0x7F) return refuse(c, 400), false;
    p = e + 2;
  }

  size_t n = 0;
  const char *value;
  if (keepAlive && !findHeader(r->head.data, headSize, "Host", 4, n)) return refuse(c, 400), false;
  if ((value = findHeader(r->head.data, headSize, "Connection", 10, n)) != nullptr) {
    if (n == 5 && sameText(value, "close", 5)) keepAlive = false;
    if (n == 10 && sameText(value, "keep-alive", 10)) keepAlive = true;
  }
  r->close = !keepAlive;

  c.chunked = false;
  c.length = 0;
  const char *encoding = findHeader(r->head.data, headSize, "Transfer-Encoding", 17, n);
  size_t lengthSize = 0;
  const char *length = findHeader(r->head.data, headSize, "Content-Length", 14, lengthSize);
  if (encoding) {
    if (length) return refuse(c, 400), false;
    if (!(n == 7 && sameText(encoding, "chunked", 7))) return refuse(c, 501), false;
    c.chunked = true;
  } else if (length) {
    if (!lengthSize || lengthSize > 15) return refuse(c, lengthSize > 15 ? 413 : 400), false;
    for (size_t i = 0; i < lengthSize; ++i) {
      if (length[i] < '0' || length[i] > '9') return refuse(c, 400), false;
      c.length = c.length * 10 + (length[i] - '0');
    }
  }
  if (c.length > maxBodyOf(s)) return refuse(c, 413), false;
  c.chunkAt = headSize;
  // A client that waits for leave to send its body.
  const char *expect = findHeader(r->head.data, headSize, "Expect", 6, n);
  if (expect && n == 12 && sameText(expect, "100-continue", 12) && (c.chunked || c.length > 0))
    outputText(c, "HTTP/1.1 100 Continue\r\n\r\n");
  return true;
}

// Moves a chunked body from `in` into the request as it arrives. Returns 1
// when the body is complete, 0 for more, and -1 after refusing it.
int readChunks(Server *s, Connection &c) {
  Request *r = c.request;
  const int64_t maxBody = maxBodyOf(s);
  for (;;) {
    const char *start = c.in.data + c.chunkAt, *end = c.in.data + c.in.size;
    const char *lineEnd = static_cast<const char *>(memchr(start, '\n', size_t(end - start)));
    if (!lineEnd) return end - start > 64 ? (refuse(c, 400), -1) : 0;
    if (lineEnd == start || lineEnd[-1] != '\r') return refuse(c, 400), -1;
    uint64_t size = 0;
    const char *p = start;
    for (; p < lineEnd - 1 && *p != ';'; ++p) {
      const char h = *p;
      const int digit = h >= '0' && h <= '9' ? h - '0' : h >= 'a' && h <= 'f' ? h - 'a' + 10 : h >= 'A' && h <= 'F' ? h - 'A' + 10 : -1;
      if (digit < 0 || size > (uint64_t(1) << 40)) return refuse(c, 400), -1;
      size = size * 16 + uint64_t(digit);
    }
    if (p == start) return refuse(c, 400), -1;
    if (size == 0) {
      // The last chunk, then trailers (ignored) and a blank line.
      const char *q = lineEnd + 1;
      for (;;) {
        const char *e = static_cast<const char *>(memchr(q, '\n', size_t(end - q)));
        if (!e) return size_t(end - q) > MaxHeader ? (refuse(c, 431), -1) : 0;
        if (e == q + 1 && *q == '\r') {
          c.chunkAt = size_t(e + 1 - c.in.data);
          return 1;
        }
        q = e + 1;
      }
    }
    if (int64_t(r->body.size + size) > maxBody) return refuse(c, 413), -1;
    const size_t need = size_t(lineEnd + 1 - c.in.data) + size_t(size) + 2;
    if (c.in.size < need) return 0;
    const char *data = lineEnd + 1;
    if (data[size] != '\r' || data[size + 1] != '\n') return refuse(c, 400), -1;
    append(r->body, data, size_t(size));
    c.chunkAt = need;
  }
}

void startHttp2(Server *s, Connection &c);
void advanceHttp2(Server *s, Connection &c, uint32_t slot);

// After bytes arrive: reads as much of the current HTTP/1 request as is
// there, and queues it once it is complete.
void advance(Server *s, Connection &c, uint32_t slot) {
  if (c.h2) return advanceHttp2(s, c, slot);
  if (c.phase != Reading || c.closeAfter || !c.in.size) return;
  if (!c.started) {
    c.started = true;
    c.since = nowMs();
  }
  if (!c.request && !c.tls) {
    // HTTP/2 by prior knowledge: its preface instead of a request line.
    const size_t n = c.in.size < PrefaceSize ? c.in.size : PrefaceSize;
    if (!memcmp(c.in.data, Preface, n)) {
      if (n < PrefaceSize) return;
      startHttp2(s, c);
      return advanceHttp2(s, c, slot);
    }
  }
  if (!c.request) {
    const char *blank = strstr(c.in.data, "\r\n\r\n");
    if (!blank) {
      if (c.in.size > MaxHeader) refuse(c, 431);
      else if (memchr(c.in.data, 0, c.in.size)) refuse(c, 400);
      return;
    }
    const size_t headSize = size_t(blank + 4 - c.in.data);
    if (headSize > MaxHeader) return refuse(c, 431);
    if (!readHead(s, c, headSize)) return;
  }
  size_t used;
  if (c.chunked) {
    const int done = readChunks(s, c);
    if (done <= 0) return;
    used = c.chunkAt;
  } else {
    if (int64_t(c.in.size - c.headSize) < c.length) return;
    append(c.request->body, c.in.data + c.headSize, size_t(c.length));
    used = c.headSize + size_t(c.length);
  }
  consume(c.in, used);

  // Complete: hand it to Duck code, and wait for the reply.
  Request *r = c.request;
  c.request = nullptr;
  r->connection = slot;
  r->generation = c.generation;
  c.closeAfter = r->close;
  c.phase = Waiting;
  c.started = false;
  queueRequest(s, r);  // the connection's hold becomes the queue's
}

void respondHttp1(Connection &c, Reply *r) {
  Buffer head;
  char line[160];
  snprintf(line, sizeof line, "HTTP/1.1 %d %s\r\n", r->status, reason(r->status));
  appendText(head, line);
  if (r->type.size && !bodyless(r->status)) {
    appendText(head, "Content-Type: ");
    append(head, r->type.data, r->type.size);
    appendText(head, "\r\n");
  }
  if (!bodyless(r->status)) {
    snprintf(line, sizeof line, "Content-Length: %llu\r\n", static_cast<unsigned long long>(r->body.size));
    appendText(head, line);
  }
  if (r->headers.size) append(head, r->headers.data, r->headers.size);
  if (r->close) appendText(head, "Connection: close\r\n");
  appendText(head, "\r\n");
  output(c, head.data, head.size);
  freeBuffer(head);
  if (!r->isHead && !bodyless(r->status)) output(c, r->body.data, r->body.size);
  c.phase = Writing;
  c.closeAfter = c.closeAfter || r->close;
}

// ---------------------------------------------------------------- HTTP/2 --

enum FrameType : uint8_t { Data = 0, Headers = 1, Priority = 2, ResetStream = 3, Settings = 4, PushPromise = 5,
                           Ping = 6, GoAway = 7, WindowUpdate = 8, Continuation = 9 };
enum FrameFlag : uint8_t { EndStream = 0x1, Ack = 0x1, EndHeaders = 0x4, Padded = 0x8, PriorityFlag = 0x20 };
enum ErrorCode : uint32_t { NoError = 0, ProtocolError = 1, InternalError = 2, FlowControlError = 3,
                            StreamClosed = 5, FrameSizeError = 6, RefusedStream = 7, CompressionError = 9,
                            EnhanceYourCalm = 11 };

uint32_t read32(const uint8_t *p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }

void put32(uint8_t *p, uint32_t v) {
  p[0] = uint8_t(v >> 24);
  p[1] = uint8_t(v >> 16);
  p[2] = uint8_t(v >> 8);
  p[3] = uint8_t(v);
}

void frame(Connection &c, uint8_t type, uint8_t flags, uint32_t stream, const void *payload, size_t size) {
  uint8_t header[9] = {uint8_t(size >> 16), uint8_t(size >> 8), uint8_t(size), type, flags};
  put32(header + 5, stream & 0x7FFFFFFF);
  output(c, header, 9);
  output(c, payload, size);
}

// A connection error: GOAWAY, then the connection closes once it is sent.
void goAway(Connection &c, uint32_t code) {
  Http2 *h = c.h2;
  if (!h->goingAway) {
    uint8_t payload[8];
    put32(payload, h->lastStream);
    put32(payload + 4, code);
    frame(c, GoAway, 0, 0, payload, 8);
    h->goingAway = true;
  }
  c.closeAfter = true;
  // Nothing more is answered; streams still being sent stop.
  while (h->streams) {
    Stream *next = h->streams->next;
    freeStream(h->streams);
    h->streams = next;
  }
  h->count = 0;
}

Stream *findStream(Http2 *h, uint32_t id) {
  for (Stream *st = h->streams; st; st = st->next)
    if (st->id == id) return st;
  return nullptr;
}

void removeStream(Http2 *h, Stream *st) {
  for (Stream **p = &h->streams; *p; p = &(*p)->next) {
    if (*p == st) {
      *p = st->next;
      h->count--;
      freeStream(st);
      return;
    }
  }
}

void resetStream(Connection &c, Stream *st, uint32_t code) {
  uint8_t payload[4];
  put32(payload, code);
  frame(c, ResetStream, 0, st->id, payload, 4);
  removeStream(c.h2, st);
}

void resetId(Connection &c, uint32_t id, uint32_t code) {
  uint8_t payload[4];
  put32(payload, code);
  frame(c, ResetStream, 0, id, payload, 4);
}

void startHttp2(Server *s, Connection &c) {
  (void)s;
  c.h2 = make<Http2>();
  if (!c.h2) {
    c.closeAfter = true;
    return;
  }
  c.h2->windowStart = nowMs();
  c.phase = Reading;
  // Our settings: at most MaxStreams requests at once, no server push, and
  // headers no larger than HTTP/1's limit.
  uint8_t settings[18];
  const uint16_t ids[3] = {3, 2, 6};
  const uint32_t values[3] = {MaxStreams, 0, MaxHeader};
  for (int i = 0; i < 3; ++i) {
    settings[i * 6] = uint8_t(ids[i] >> 8);
    settings[i * 6 + 1] = uint8_t(ids[i]);
    put32(settings + i * 6 + 2, values[i]);
  }
  frame(c, Settings, 0, 0, settings, sizeof settings);
}

// A response is all sent. A request the server refused before it all
// arrived is reset too, so the client stops sending it.
void finishSending(Connection &c, Stream *st) {
  const bool refused = st->refused;
  const uint32_t id = st->id;
  removeStream(c.h2, st);
  if (refused) resetId(c, id, NoError);
}

// Sends response data as the flow-control windows allow.
void pump(Connection &c) {
  Http2 *h = c.h2;
  bool moved = true;
  while (moved && h->window > 0 && unsent(c) < Backlog) {
    moved = false;
    for (Stream *st = h->streams, *next; st; st = next) {
      next = st->next;
      if (!st->sending) continue;
      const size_t left = st->body.size - st->bodySent;
      int64_t part = int64_t(left);
      if (part > int64_t(h->maxFrame)) part = h->maxFrame;
      if (part > st->window) part = st->window;
      if (part > h->window) part = h->window;
      if (part <= 0 && left) continue;
      const bool last = size_t(part) == left;
      frame(c, Data, last ? EndStream : 0, st->id, st->body.data + st->bodySent, size_t(part));
      st->bodySent += size_t(part);
      st->window -= part;
      h->window -= part;
      moved = true;
      if (last) finishSending(c, st);
      if (h->window <= 0 || unsent(c) >= Backlog) break;
    }
  }
}

// A response on stream `st`: HEADERS (and CONTINUATION), then DATA as the
// windows allow.
void respondHttp2(Connection &c, Stream *st, int status, const Buffer &headers, const char *type, size_t typeSize,
                  Buffer &body, bool isHead) {
  Http2 *h = c.h2;
  Buffer block;
  hpackStatus(block, status);
  if (typeSize && !bodyless(status)) hpackHeader(block, 31, nullptr, 0, type, typeSize);
  if (!bodyless(status)) {
    char length[24];
    const int n = snprintf(length, sizeof length, "%llu", static_cast<unsigned long long>(body.size));
    hpackHeader(block, 28, nullptr, 0, length, size_t(n));
  }
  // Duck's headers, "Key: value\r\n" each; HTTP/2 names are lower case and
  // connection headers do not exist.
  for (const char *p = headers.data, *end = headers.data + headers.size; p && p < end;) {
    const char *e = strstr(p, "\r\n");
    const char *colon = static_cast<const char *>(memchr(p, ':', size_t(e - p)));
    char name[128];
    const size_t nameSize = size_t(colon - p) < sizeof name ? size_t(colon - p) : sizeof name - 1;
    for (size_t i = 0; i < nameSize; ++i) name[i] = (p[i] >= 'A' && p[i] <= 'Z') ? char(p[i] + 32) : p[i];
    name[nameSize] = 0;
    const char *value = colon + 2;
    if (strcmp(name, "connection") && strcmp(name, "keep-alive") && strcmp(name, "proxy-connection") &&
        strcmp(name, "transfer-encoding") && strcmp(name, "upgrade"))
      hpackHeader(block, 0, name, nameSize, value, size_t(e - value));
    p = e + 2;
  }
  const bool noData = isHead || bodyless(status) || body.size == 0;
  // The block in frames no larger than the client takes.
  size_t at = 0;
  bool firstFrame = true;
  do {
    const size_t part = block.size - at < h->maxFrame ? block.size - at : h->maxFrame;
    const bool lastPart = at + part == block.size;
    uint8_t flags = lastPart ? EndHeaders : 0;
    if (firstFrame && noData) flags |= EndStream;
    frame(c, firstFrame ? Headers : Continuation, flags, st->id, block.data + at, part);
    at += part;
    firstFrame = false;
  } while (at < block.size);
  freeBuffer(block);
  st->waiting = false;
  if (noData) {
    finishSending(c, st);
    return;
  }
  freeBuffer(st->body);
  st->body = body;
  body = Buffer();
  st->bodySent = 0;
  st->sending = true;
  pump(c);
}

// A response the server makes itself, such as 413 or 408, and the end of
// the request: what the client still sends on it is ignored.
void refuseStream(Connection &c, Stream *st, int status) {
  if (st->request) {
    releaseRequest(st->request);
    st->request = nullptr;
  }
  st->refused = st->receiving;
  st->receiving = false;
  const char *why = reason(status);
  Buffer body, none;
  append(body, why, strlen(why));
  append(body, "\n", 1);
  respondHttp2(c, st, status, none, "text/plain", 10, body, false);
  freeBuffer(body);
}

// A request from an HTTP/2 or HTTP/3 message, whose method fits.
void fillRequest(Request *r, const Fields &f, const char *protocol) {
  memcpy(r->method, f.method.data, f.method.size);
  r->isHead = !strcmp(r->method, "HEAD");
  snprintf(r->protocol, sizeof r->protocol, "%s", protocol);
  // The request in HTTP/1's shape, so reading it is the same.
  append(r->head, f.method.data, f.method.size);
  append(r->head, " ", 1);
  r->targetStart = r->head.size;
  r->targetSize = f.path.size;
  append(r->head, f.path.data, f.path.size);
  append(r->head, " ", 1);
  appendText(r->head, protocol);
  appendText(r->head, "\r\n");
  const bool hasHost = f.lines.data && (!strncmp(f.lines.data, "host: ", 6) || strstr(f.lines.data, "\r\nhost: "));
  if (f.authority.size && !hasHost) {
    appendText(r->head, "host: ");
    append(r->head, f.authority.data, f.authority.size);
    appendText(r->head, "\r\n");
  }
  if (f.lines.size) append(r->head, f.lines.data, f.lines.size);
  if (f.cookies.size) {
    appendText(r->head, "cookie: ");
    append(r->head, f.cookies.data, f.cookies.size);
    appendText(r->head, "\r\n");
  }
  appendText(r->head, "\r\n");
  r->declaredLength = f.length;
}

void finishStream(Server *s, Connection &c, Stream *st, uint32_t slot) {
  Request *r = st->request;
  if (r->declaredLength >= 0 && r->declaredLength != int64_t(r->body.size)) {
    resetStream(c, st, ProtocolError);
    return;
  }
  st->request = nullptr;
  st->receiving = false;
  st->waiting = true;
  r->connection = slot;
  r->generation = c.generation;
  r->stream = st->id;
  queueRequest(s, r);
}

// A complete header block: a new request, or trailers on one arriving.
// False on a connection error.
bool headerBlock(Server *s, Connection &c, uint32_t id, uint8_t flags, uint32_t slot) {
  Http2 *h = c.h2;
  Fields f;
  const bool decoded = hpackDecode(h->decoder, reinterpret_cast<const uint8_t *>(h->block.data), h->block.size, collectField, &f);
  h->block.size = 0;
  if (!decoded) {
    freeFields(f);
    goAway(c, CompressionError);
    return false;
  }
  Stream *st = findStream(h, id);
  if (id <= h->lastStream) {
    // Trailers end a request still arriving; anything else on a stream we
    // know is an error, and on one we closed is ignored.
    if (st && st->receiving && (flags & EndStream) && !f.method.data) finishStream(s, c, st, slot);
    else if (st) resetStream(c, st, st->receiving ? ProtocolError : StreamClosed);
    freeFields(f);
    return true;
  }
  h->lastStream = id;
  if (h->goingAway) {
    freeFields(f);
    return true;
  }
  if (h->count >= MaxStreams) {
    resetId(c, id, RefusedStream);
    freeFields(f);
    return true;
  }
  st = make<Stream>();
  if (!st) {
    freeFields(f);
    goAway(c, InternalError);
    return false;
  }
  st->id = id;
  st->window = h->initialWindow;
  st->since = nowMs();
  st->next = h->streams;
  h->streams = st;
  h->count++;
  if (f.total > MaxHeader) {
    refuseStream(c, st, 431);
    freeFields(f);
    return true;
  }
  const bool connect = f.method.data && !strcmp(f.method.data, "CONNECT");
  if (f.malformed || !f.method.data || (!connect && (!f.scheme.data || !f.path.data || !f.path.size)) ||
      f.method.size >= sizeof(Request::method)) {
    resetStream(c, st, ProtocolError);
    freeFields(f);
    return true;
  }
  if (connect || f.path.data[0] != '/') {
    refuseStream(c, st, connect ? 501 : 400);
    freeFields(f);
    return true;
  }
  Request *r = newRequest(s, c.address);
  if (!r) {
    resetStream(c, st, InternalError);
    freeFields(f);
    return true;
  }
  fillRequest(r, f, "HTTP/2");
  freeFields(f);
  st->request = r;
  st->receiving = true;
  if (r->declaredLength > maxBodyOf(s)) {
    refuseStream(c, st, 413);
    return true;
  }
  if (flags & EndStream) finishStream(s, c, st, slot);
  return true;
}

// Counts a frame against the flood limits. False when the client sends far
// more of them than any real client does.
bool calm(Connection &c, bool reset) {
  Http2 *h = c.h2;
  const uint64_t now = nowMs();
  if (now - h->windowStart > 10000) {
    h->windowStart = now;
    h->resets = h->controls = 0;
  }
  if (reset ? ++h->resets > 200 : ++h->controls > 2000) {
    goAway(c, EnhanceYourCalm);
    return false;
  }
  return true;
}

void advanceHttp2(Server *s, Connection &c, uint32_t slot) {
  Http2 *h = c.h2;
  if (!h) return;
  if (!h->preface) {
    if (c.in.size < PrefaceSize) {
      if (memcmp(c.in.data ? c.in.data : "", Preface, c.in.size)) c.closeAfter = true;
      return;
    }
    if (memcmp(c.in.data, Preface, PrefaceSize)) {
      goAway(c, ProtocolError);
      return;
    }
    consume(c.in, PrefaceSize);
    h->preface = true;
  }
  size_t at = 0;
  while (!c.closeAfter && c.in.size - at >= 9) {
    const uint8_t *p = reinterpret_cast<const uint8_t *>(c.in.data + at);
    const uint32_t size = uint32_t(p[0]) << 16 | uint32_t(p[1]) << 8 | p[2];
    const uint8_t type = p[3], flags = p[4];
    const uint32_t id = read32(p + 5) & 0x7FFFFFFF;
    if (size > 16384) {
      goAway(c, FrameSizeError);
      break;
    }
    if (c.in.size - at < 9 + size) break;
    const uint8_t *payload = p + 9;
    at += 9 + size;
    if (h->blockStream && (type != Continuation || id != h->blockStream)) {
      goAway(c, ProtocolError);
      break;
    }
    // Padding, on DATA and HEADERS: a length byte, then that much at the end.
    const bool hasPad = (type == Data || type == Headers) && (flags & Padded);
    uint32_t padded = 0;
    if (hasPad) {
      if (size < 1 || payload[0] >= size) {
        goAway(c, ProtocolError);
        break;
      }
      padded = payload[0];
    }
    switch (type) {
    case Data: {
      if (!id) {
        goAway(c, ProtocolError);
        break;
      }
      if (id > h->lastStream) {
        goAway(c, ProtocolError);
        break;
      }
      // Flow control: the whole frame counts, padding too. What arrives is
      // used at once, so the windows open again straight away.
      uint8_t update[4];
      if (size) {
        put32(update, size);
        frame(c, WindowUpdate, 0, 0, update, 4);
      }
      Stream *st = findStream(h, id);
      if (!st || !st->receiving) {
        // After END_STREAM it is an error; on a stream closed, reset or
        // refused, the client may not know yet: ignored.
        if (st && !st->refused) resetStream(c, st, StreamClosed);
        break;
      }
      const size_t data = size - (hasPad ? padded + 1 : 0);
      Request *r = st->request;
      if (int64_t(r->body.size + data) > maxBodyOf(s) ||
          (r->declaredLength >= 0 && int64_t(r->body.size + data) > r->declaredLength)) {
        if (int64_t(r->body.size + data) > maxBodyOf(s)) refuseStream(c, st, 413);
        else resetStream(c, st, ProtocolError);
        break;
      }
      append(r->body, payload + (hasPad ? 1 : 0), data);
      if (flags & EndStream) {
        finishStream(s, c, st, slot);
      } else if (size) {
        frame(c, WindowUpdate, 0, id, update, 4);
      }
      break;
    }
    case Headers: {
      if (!id || !(id & 1)) {
        goAway(c, ProtocolError);
        break;
      }
      uint32_t skip = hasPad ? 1 : 0;
      if (flags & PriorityFlag) skip += 5;
      if (skip + padded > size) {
        goAway(c, ProtocolError);
        break;
      }
      h->block.size = 0;
      append(h->block, payload + skip, size - skip - padded);
      if (flags & EndHeaders) {
        headerBlock(s, c, id, flags, slot);
      } else {
        h->blockStream = id;
        h->blockFlags = flags;
      }
      break;
    }
    case Continuation: {
      if (!h->blockStream || id != h->blockStream) {
        goAway(c, ProtocolError);
        break;
      }
      if (h->block.size + size > 64 * 1024) {
        goAway(c, EnhanceYourCalm);
        break;
      }
      append(h->block, payload, size);
      if (flags & EndHeaders) {
        h->blockStream = 0;
        headerBlock(s, c, id, h->blockFlags, slot);
      }
      break;
    }
    case Priority:
      if (!id) goAway(c, ProtocolError);
      else if (size != 5) resetId(c, id, FrameSizeError);
      break;
    case ResetStream: {
      if (!id || id > h->lastStream) {
        goAway(c, ProtocolError);
        break;
      }
      if (size != 4) {
        goAway(c, FrameSizeError);
        break;
      }
      if (!calm(c, true)) break;
      // The client gave up on the stream; a reply to it goes nowhere.
      if (Stream *st = findStream(h, id)) removeStream(h, st);
      break;
    }
    case Settings: {
      if (id) {
        goAway(c, ProtocolError);
        break;
      }
      if (flags & Ack) {
        if (size) goAway(c, FrameSizeError);
        break;
      }
      if (size % 6) {
        goAway(c, FrameSizeError);
        break;
      }
      if (!calm(c, false)) break;
      bool bad = false;
      for (uint32_t i = 0; i < size; i += 6) {
        const uint16_t setting = uint16_t(payload[i] << 8 | payload[i + 1]);
        const uint32_t value = read32(payload + i + 2);
        if (setting == 2 && value > 1) bad = true;
        if (setting == 4) {
          if (value > 0x7FFFFFFF) {
            goAway(c, FlowControlError);
            bad = true;
            break;
          }
          // Open streams' windows move by the change.
          const int64_t change = int64_t(value) - int64_t(h->initialWindow);
          for (Stream *st = h->streams; st; st = st->next) st->window += change;
          h->initialWindow = value;
        }
        if (setting == 5) {
          if (value < 16384 || value > 16777215) bad = true;
          else h->maxFrame = value;
        }
      }
      if (bad) {
        if (!c.closeAfter) goAway(c, ProtocolError);
        break;
      }
      frame(c, Settings, Ack, 0, nullptr, 0);
      break;
    }
    case PushPromise:
      goAway(c, ProtocolError);
      break;
    case Ping:
      if (id) {
        goAway(c, ProtocolError);
        break;
      }
      if (size != 8) {
        goAway(c, FrameSizeError);
        break;
      }
      if (!(flags & Ack) && calm(c, false)) frame(c, Ping, Ack, 0, payload, 8);
      break;
    case GoAway:
      if (id) {
        goAway(c, ProtocolError);
        break;
      }
      // The client is leaving: answer what it already sent, then close.
      h->goingAway = true;
      break;
    case WindowUpdate: {
      if (size != 4) {
        goAway(c, FrameSizeError);
        break;
      }
      const uint32_t increment = read32(payload) & 0x7FFFFFFF;
      if (!id) {
        if (!increment || h->window + increment > 0x7FFFFFFF) goAway(c, increment ? FlowControlError : ProtocolError);
        else h->window += increment;
        break;
      }
      if (id > h->lastStream) {
        goAway(c, ProtocolError);
        break;
      }
      Stream *st = findStream(h, id);
      if (!st) break;
      if (!increment) resetStream(c, st, ProtocolError);
      else if (st->window + increment > 0x7FFFFFFF) resetStream(c, st, FlowControlError);
      else st->window += increment;
      break;
    }
    default:
      break;  // unknown frame types are ignored
    }
  }
  consume(c.in, at);
  if (!c.closeAfter) pump(c);
}

// ---------------------------------------------------------------- replies --

void takeReplies(Server *s) {
  s->lock.enter();
  Reply *list = s->replies;
  s->replies = nullptr;
  s->lock.leave();
  // Oldest first: the list was pushed newest first.
  Reply *ordered = nullptr;
  while (list) {
    Reply *next = list->next;
    list->next = ordered;
    ordered = list;
    list = next;
  }
  for (Reply *r = ordered; r;) {
    Reply *next = r->next;
    if (r->connection < uint32_t(MaxConnections)) {
      Connection &c = s->connections[r->connection];
      if (c.socket != NoSocket && c.generation == r->generation) {
        if (c.h2) {
          Stream *st = findStream(c.h2, r->stream);
          if (st && st->waiting)
            respondHttp2(c, st, r->status, r->headers, r->type.data, r->type.size, r->body, r->isHead);
        } else if (c.phase == Waiting) {
          respondHttp1(c, r);
        }
      }
    }
    freeReply(r);
    r = next;
  }
}

// After anything happened on a connection: sends what it can, and moves on
// to the next request or closes.
void settle(Server *s, Connection &c, uint32_t slot) {
  for (int round = 0; round < 8 && c.socket != NoSocket; ++round) {
    if (!flush(c)) {
      closeConnection(s, c);
      return;
    }
    if (unsent(c)) return;  // the socket is full: poll says when to go on
    if (c.h2) {
      bool sending = false;
      for (Stream *st = c.h2->streams; st; st = st->next) sending = sending || st->sending;
      if (sending && !c.closeAfter) {
        const size_t before = c.wire.size;
        pump(c);
        if (c.wire.size != before) continue;
      }
      // A client that sent GOAWAY is closed once nothing is left for it.
      if (c.h2->goingAway && !c.h2->count) c.closeAfter = true;
    } else if (c.phase == Writing && !c.closeAfter) {
      // Keep-alive: the next request, which may already be here.
      c.phase = Reading;
      c.started = false;
      c.since = nowMs();
      advance(s, c, slot);
      continue;
    }
    if (c.closeAfter && !c.lingering && (c.h2 || c.phase != Waiting)) {
      if (c.tls && tlsReady(c.tls) && !c.shutdownSent) {
        c.shutdownSent = true;
        tlsShutdown(c.tls, c.wire);
        continue;
      }
#ifdef _WIN32
      shutdown(c.socket, SD_SEND);
#else
      shutdown(c.socket, SHUT_WR);
#endif
      c.lingering = true;
      c.lingerUntil = nowMs() + 1000;
    }
    return;
  }
}

// Bytes from the network, through TLS when the connection has it.
void received(Server *s, Connection &c, uint32_t slot, const char *data, size_t size) {
  if (!c.tls) {
    append(c.in, data, size);
    advance(s, c, slot);
    return;
  }
  const bool wasReady = tlsReady(c.tls);
  if (!wasReady && !c.started) {
    c.started = true;
    c.since = nowMs();
  }
  const TlsResult result = tlsReceive(c.tls, data, size, c.in, c.wire);
  if (result == TlsFailed) {
    c.shutdownSent = true;  // no close_notify after a failure
    c.closeAfter = true;
    c.phase = Writing;
    return;
  }
  if (!tlsReady(c.tls)) return;
  if (!wasReady) {
    c.started = false;
    c.since = nowMs();
    if (!strcmp(tlsProtocol(c.tls), "h2")) startHttp2(s, c);
  }
  if (c.in.size) advance(s, c, slot);
  if (result == TlsClosed) {
    c.closeAfter = true;
    if (c.h2) c.h2->goingAway = true;
  }
}

void deadlines(Server *s, Connection &c, uint64_t now, uint64_t requestTimeout, uint64_t idleTimeout) {
  if (c.lingering) {
    if (now > c.lingerUntil) closeConnection(s, c);
    return;
  }
  if (unsent(c) && now - c.lastSend > requestTimeout) {
    closeConnection(s, c);  // the client stopped reading
    return;
  }
  if (c.tls && !tlsReady(c.tls)) {
    if (now - c.since > (c.started ? requestTimeout : idleTimeout)) closeConnection(s, c);
    return;
  }
  if (c.h2) {
    Http2 *h = c.h2;
    if (!h->count && !unsent(c) && now - c.since > idleTimeout && !c.closeAfter) {
      goAway(c, NoError);
      return;
    }
    for (Stream *st = h->streams, *next; st; st = next) {
      next = st->next;
      if (st->receiving && now - st->since > requestTimeout) refuseStream(c, st, 408);
    }
    if (h->count) c.since = now;  // idle counts from the last stream
    return;
  }
  if (c.phase == Reading && !c.closeAfter) {
    if (c.started && now - c.since > requestTimeout) refuse(c, 408);
    else if (!c.started && now - c.since > idleTimeout) closeConnection(s, c);
  }
}

void serve(Server *s) {
  PollEntry *entries = static_cast<PollEntry *>(calloc(MaxConnections + 2, sizeof(PollEntry)));
  uint32_t *slotOf = static_cast<uint32_t *>(calloc(MaxConnections + 2, sizeof(uint32_t)));
  char chunk[16 * 1024];
  uint64_t drainUntil = 0;
  for (;;) {
    s->lock.enter();
    const bool stopping = s->stopping;
    const uint64_t requestTimeout = s->requestTimeout, idleTimeout = s->idleTimeout;
    s->lock.leave();
    if (!entries || !slotOf) break;
    takeReplies(s);
    // Stopping: replies already given are still written, for up to two
    // seconds; nothing new is read or accepted.
    if (stopping) {
      if (!drainUntil) drainUntil = nowMs() + 2000;
      bool writing = false;
      for (uint32_t i = 0; i < uint32_t(MaxConnections); ++i) {
        Connection &c = s->connections[i];
        if (c.socket == NoSocket) continue;
        if (c.h2 && !c.h2->goingAway) goAway(c, NoError);
        bool busy = false;
        if (c.lingering) {
          closeConnection(s, c);
          continue;
        }
        busy = unsent(c) > 0 || (!c.h2 && c.phase == Writing);
        if (c.h2)
          for (Stream *st = c.h2->streams; st; st = st->next) busy = busy || st->sending;
        if (busy) {
          writing = true;
          c.closeAfter = true;
        } else {
          closeConnection(s, c);
        }
      }
      if (!writing || nowMs() > drainUntil) break;
    }

    size_t count = 0;
    entries[count].fd = s->wake;
    entries[count].events = POLLIN;
    entries[count].revents = 0;
    count++;
    if (s->open < MaxConnections && !stopping) {
      entries[count].fd = s->listener;
      entries[count].events = POLLIN;
      entries[count].revents = 0;
      count++;
    }
    const size_t fixed = count;
    const uint64_t now = nowMs();
    for (uint32_t i = 0; i < uint32_t(MaxConnections); ++i) {
      Connection &c = s->connections[i];
      if (c.socket == NoSocket) continue;
      settle(s, c, i);
      if (c.socket == NoSocket) continue;
      deadlines(s, c, now, requestTimeout, idleTimeout);
      if (c.socket == NoSocket) continue;
      settle(s, c, i);
      if (c.socket == NoSocket) continue;
      short events = 0;
      const bool reading = c.lingering || (!c.closeAfter && !stopping &&
                                           ((c.tls && !tlsReady(c.tls)) || c.h2 || c.phase == Reading));
      if (reading) events |= POLLIN;
      if (unsent(c)) events |= POLLOUT;
      if (!events) continue;  // waiting for Duck code to reply
      entries[count].fd = c.socket;
      entries[count].events = events;
      entries[count].revents = 0;
      slotOf[count] = i;
      count++;
    }

    if (pollAll(entries, count, 250) < 0) continue;

    if (entries[0].revents) {
      char drain[64];
      while (recv(s->wake, drain, sizeof drain, 0) > 0) {
      }
    }
    if (fixed > 1 && entries[1].revents) {
      for (;;) {
        sockaddr_storage from;
        socklen_t fromSize = sizeof from;
        const Socket accepted = accept(s->listener, reinterpret_cast<sockaddr *>(&from), &fromSize);
        if (accepted == NoSocket) break;
        uint32_t slot = 0;
        while (slot < uint32_t(MaxConnections) && s->connections[slot].socket != NoSocket) ++slot;
        if (slot == uint32_t(MaxConnections) || !nonBlocking(accepted)) {
          closeSocket(accepted);
          break;
        }
        int on = 1;
        setsockopt(accepted, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char *>(&on), sizeof on);
        Connection &c = s->connections[slot];
        c.socket = accepted;
        c.phase = Reading;
        c.started = c.closeAfter = c.shutdownSent = false;
        c.since = c.lastSend = nowMs();
        c.request = nullptr;
        c.sent = 0;
        if (s->secure) {
          s->lock.enter();
          c.tls = tlsAccept(s->tls);
          s->lock.leave();
          if (!c.tls) {
            closeSocket(accepted);
            c.socket = NoSocket;
            break;
          }
        }
        char host[64] = "";
        getnameinfo(reinterpret_cast<sockaddr *>(&from), fromSize, host, sizeof host, nullptr, 0, NI_NUMERICHOST);
        snprintf(c.address, sizeof c.address, "%s", host);
        s->open++;
        if (s->open >= MaxConnections) break;
      }
    }
    for (size_t k = fixed; k < count; ++k) {
      if (!entries[k].revents) continue;
      Connection &c = s->connections[slotOf[k]];
      if (c.socket == NoSocket) continue;
      if (entries[k].revents & (POLLIN | POLLHUP | POLLERR)) {
        const auto got = recv(c.socket, chunk, sizeof chunk, 0);
        if (got == 0 || (got < 0 && !wouldBlock())) {
          closeConnection(s, c);
          continue;
        }
        if (got > 0 && !c.lingering) received(s, c, slotOf[k], chunk, size_t(got));
      }
      settle(s, c, slotOf[k]);
    }
  }
  for (int i = 0; i < MaxConnections; ++i) closeConnection(s, s->connections[i]);
  free(entries);
  free(slotOf);
}

#ifdef _WIN32
DWORD WINAPI serverMain(void *server) {
  serve(static_cast<Server *>(server));
  return 0;
}
#else
void *serverMain(void *server) {
  serve(static_cast<Server *>(server));
  return nullptr;
}
#endif

// ---------------------------------------------------------------- HTTP/3 --
// What Http3.cpp asks, on its own thread.

void *http3Begin(void *context, int, int64_t, const char *address, const Fields &f, int session, int *status) {
  Server *s = static_cast<Server *>(context);
  if (f.method.size >= sizeof(Request::method)) return nullptr;
  if (f.length > maxBodyOf(s)) {
    *status = 413;
    return nullptr;
  }
  Request *r = newRequest(s, address);
  if (!r) {
    *status = 503;
    return nullptr;
  }
  fillRequest(r, f, "HTTP/3");
  r->http3 = true;
  r->session = session;
  return r;
}

int http3Body(void *request, const void *data, size_t size) {
  Request *r = static_cast<Request *>(request);
  if (int64_t(r->body.size + size) > maxBodyOf(r->server)) return 413;
  return append(r->body, data, size) ? 0 : 503;
}

bool http3Complete(void *request, int connection, int64_t stream) {
  Request *r = static_cast<Request *>(request);
  if (r->declaredLength >= 0 && r->declaredLength != int64_t(r->body.size)) return false;
  r->http3Connection = connection;
  r->http3Stream = stream;
  queueRequest(r->server, r);
  return true;
}

void http3Abandon(void *request) { releaseRequest(static_cast<Request *>(request)); }

// ------------------------------------------------------------ lifetimes --

void freeServer(Server *s) {
  for (Reply *r = s->replies; r;) {
    Reply *next = r->next;
    freeReply(r);
    r = next;
  }
  if (s->tls) tlsRelease(s->tls);
  if (s->connections) {
    for (int i = 0; i < MaxConnections; ++i) s->connections[i].~Connection();
    free(s->connections);
  }
  unmake(s);
}

// Drops one hold on a request, and on its server once the request goes.
void releaseRequest(Request *r) {
  Server *s = r->server;
  s->lock.enter();
  bool gone = false;
  if (--r->refs == 0) {
    freeRequest(r);
    gone = --s->refs == 0;
  }
  s->lock.leave();
  if (gone) freeServer(s);
}

void dropServer(Server *s) {
  s->lock.enter();
  const bool gone = --s->refs == 0;
  s->lock.leave();
  if (gone) freeServer(s);
}

// Queues the response for the server thread; under no lock.
bool sendReply(Request *r, int status, const void *body, int64_t size, const char *type, int64_t typeSize) {
  Server *s = r->server;
  if (status < 100 || status > 999) status = 500;
  if (r->http3) {
    Buffer kind, content;
    if (typeSize > 0) append(kind, type, size_t(typeSize));
    if (size > 0) append(content, body, size_t(size));
    http3Reply(r->http3Connection, r->http3Stream, status, r->extra, kind, content, r->isHead);
    freeBuffer(kind);
    freeBuffer(content);
    return true;
  }
  Reply *reply = make<Reply>();
  if (!reply) return false;
  reply->status = status;
  reply->close = r->close;
  reply->isHead = r->isHead;
  reply->connection = r->connection;
  reply->generation = r->generation;
  reply->stream = r->stream;
  reply->headers = r->extra;
  r->extra = Buffer();
  appendText(reply->headers, s->altSvc);
  if (typeSize > 0) append(reply->type, type, size_t(typeSize));
  if (size > 0) append(reply->body, body, size_t(size));
  s->lock.enter();
  reply->next = s->replies;
  s->replies = reply;
  if (s->wake != NoSocket) wakeServer(s);  // under the lock: Stop closes it
  s->lock.leave();
  return true;
}

// By Reply, or by taking the session it asks for.
bool answered(const Request *r) { return r->replied || (r->session && !sessionPending(r->session)); }

bool clean(const char *text, int64_t size, bool name) {
  for (int64_t i = 0; i < size; ++i) {
    const unsigned char c = static_cast<unsigned char>(text[i]);
    if (c == '\r' || c == '\n' || c == 0 || (name && !tokenByte(c))) return false;
  }
  return size > 0 || !name;
}

void copyText(char *to, size_t toSize, const char *text, int64_t size) {
  snprintf(to, toSize, "%.*s", int(size < int64_t(toSize) - 1 ? size : int64_t(toSize) - 1), text);
}

// The PEM files of a TLS server.
struct CertificateFiles {
  char certificate[1024], key[1024];
  CertificateFiles(const char *certificateText, int64_t certificateSize, const char *keyText, int64_t keySize) {
    copyText(certificate, sizeof certificate, certificateText, certificateSize);
    copyText(key, sizeof key, keyText, keySize);
  }
};

Server *startServer(const char *address, int64_t addressSize, int port, TlsConfig *tls, const CertificateFiles *files,
                    const char *problem) {
  Server *s = make<Server>();
  if (!s) {
    if (tls) tlsRelease(tls);
    return nullptr;
  }
  auto failed = [&](const char *what) {
    snprintf(s->message, sizeof s->message, "%s", what);
    return s;
  };
  if (problem) return failed(problem);
  s->tls = tls;
  s->secure = tls != nullptr;
  headerCodingPrepare();
  if (!startSockets()) return failed("the system's sockets did not start");
  s->connections = static_cast<Connection *>(calloc(MaxConnections, sizeof(Connection)));
  if (!s->connections) return failed("out of memory");
  for (int i = 0; i < MaxConnections; ++i) {
    new (&s->connections[i]) Connection();
    s->connections[i].socket = NoSocket;
  }

  char host[128];
  copyText(host, sizeof host, address, addressSize);
  char service[16];
  snprintf(service, sizeof service, "%d", port);
  addrinfo hints = {};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_flags = AI_PASSIVE | AI_NUMERICHOST | AI_NUMERICSERV;
  addrinfo *found = nullptr;
  if (getaddrinfo(host[0] ? host : nullptr, service, &hints, &found) != 0 || !found)
    return failed("not an IP address to listen on: use 127.0.0.1, 0.0.0.0 or ::");
  s->listener = socket(found->ai_family, SOCK_STREAM, IPPROTO_TCP);
  if (s->listener == NoSocket) {
    freeaddrinfo(found);
    return failed("could not make a socket");
  }
  int on = 1;
#ifdef _WIN32
  setsockopt(s->listener, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char *>(&on), sizeof on);
#else
  setsockopt(s->listener, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
#endif
  if (found->ai_family == AF_INET6) {
    int off = 0;  // "::" takes IPv4 too
    setsockopt(s->listener, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char *>(&off), sizeof off);
  }
  const bool bound = bind(s->listener, found->ai_addr, int(found->ai_addrlen)) == 0;
  freeaddrinfo(found);
  if (!bound) return failed("could not listen there: the port is in use, or needs more rights");
  if (listen(s->listener, 512) != 0 || !nonBlocking(s->listener)) return failed("could not listen on the socket");
  sockaddr_storage local;
  socklen_t localSize = sizeof local;
  getsockname(s->listener, reinterpret_cast<sockaddr *>(&local), &localSize);
  s->port = local.ss_family == AF_INET6 ? ntohs(reinterpret_cast<sockaddr_in6 *>(&local)->sin6_port)
                                        : ntohs(reinterpret_cast<sockaddr_in *>(&local)->sin_port);

  // A UDP socket to itself, so Reply and Stop can wake the polling thread.
  s->wake = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  sockaddr_in loop = {};
  loop.sin_family = AF_INET;
  loop.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  socklen_t loopSize = sizeof loop;
  if (s->wake == NoSocket || bind(s->wake, reinterpret_cast<sockaddr *>(&loop), sizeof loop) != 0 ||
      getsockname(s->wake, reinterpret_cast<sockaddr *>(&loop), &loopSize) != 0 || !nonBlocking(s->wake))
    return failed("could not make the server's wake-up socket");
  memcpy(&s->wakeAddress, &loop, sizeof loop);
  s->wakeAddressSize = int(sizeof loop);

#ifdef _WIN32
  s->thread = CreateThread(nullptr, 256 * 1024, serverMain, s, 0, nullptr);
  if (!s->thread) return failed("could not start the server thread");
#else
  if (pthread_create(&s->thread, nullptr, serverMain, s) != 0) return failed("could not start the server thread");
  s->threadStarted = true;
#endif
  s->listening = true;
  if (files) {
    const Http3Hooks hooks = {s, http3Begin, http3Body, http3Complete, http3Abandon};
    char why[300];
    s->http3 = http3Start(&local, int(localSize), files->certificate, files->key, hooks, why, sizeof why);
    if (s->http3) snprintf(s->altSvc, sizeof s->altSvc, "Alt-Svc: h3=\":%d\"; ma=86400\r\n", s->port);
  }
  return s;
}

} // namespace

extern "C" {

// Listens on `address` (such as "127.0.0.1", "0.0.0.0" or "::") and `port`
// (0 for any free one). Always gives a server: check duck_http_server_listening.
void *duck_http_server_start(const char *address, int64_t addressSize, int port) {
  return startServer(address, addressSize, port, nullptr, nullptr, nullptr);
}

// The same, with TLS from PEM files: the certificate chain and its key.
void *duck_http_server_start_tls(const char *address, int64_t addressSize, int port, const char *certificate,
                                 int64_t certificateSize, const char *key, int64_t keySize) {
  char message[300] = "";
  const CertificateFiles files(certificate, certificateSize, key, keySize);
  TlsConfig *tls = tlsLoad(files.certificate, files.key, message, sizeof message);
  return startServer(address, addressSize, port, tls, &files, tls ? nullptr : message);
}

// Replaces a TLS server's certificate, for connections from now on: after a
// renewal. 0 when the files cannot be used; the old certificate stays.
int duck_http_server_certificate(void *handle, const char *certificate, int64_t certificateSize, const char *key,
                                 int64_t keySize) {
  Server *s = static_cast<Server *>(handle);
  if (!s) return 0;
  char message[300] = "";
  if (!s->secure) {
    s->lock.enter();
    snprintf(s->message, sizeof s->message, "this server was started without TLS: use Http.ServeHttps");
    s->lock.leave();
    return 0;
  }
  const CertificateFiles files(certificate, certificateSize, key, keySize);
  TlsConfig *tls = tlsLoad(files.certificate, files.key, message, sizeof message);
  if (tls && s->http3 && !http3Certificate(s->http3, files.certificate, files.key, message, sizeof message)) {
    tlsRelease(tls);
    tls = nullptr;
  }
  s->lock.enter();
  TlsConfig *old = nullptr;
  if (tls) {
    old = s->tls;
    s->tls = tls;
    s->message[0] = 0;
  } else {
    snprintf(s->message, sizeof s->message, "%s", message);
  }
  s->lock.leave();
  if (old) tlsRelease(old);
  return tls ? 1 : 0;
}

// Stops listening, closes every connection and waits for the server thread.
// Requests still held by Duck code stay readable; their replies go nowhere.
void duck_http_server_stop(void *handle) {
  Server *s = static_cast<Server *>(handle);
  if (!s) return;
  s->lock.enter();
  s->stopping = true;
  const bool running = s->listening;
  s->listening = false;
  Http3Server *http3 = s->http3;
  s->http3 = nullptr;
  s->lock.wakeAll();
  s->lock.leave();
  if (http3) http3Stop(http3);
  if (running) {
    wakeServer(s);
#ifdef _WIN32
    WaitForSingleObject(s->thread, INFINITE);
    CloseHandle(s->thread);
#else
    if (s->threadStarted) pthread_join(s->thread, nullptr);
#endif
  }
  s->lock.enter();
  if (s->listener != NoSocket) closeSocket(s->listener);
  if (s->wake != NoSocket) closeSocket(s->wake);
  s->listener = s->wake = NoSocket;
  // Requests nobody took.
  Request *queued = s->readyHead;
  s->readyHead = s->readyTail = nullptr;
  Reply *replies = s->replies;
  s->replies = nullptr;
  s->lock.leave();
  for (Reply *r = replies; r;) {
    Reply *next = r->next;
    freeReply(r);
    r = next;
  }
  while (queued) {  // the Duck object still holds the server
    Request *next = queued->next;
    queued->replied = true;
    releaseRequest(queued);
    queued = next;
  }
}

void duck_http_server_release(void *handle) {
  Server *s = static_cast<Server *>(handle);
  if (!s) return;
  duck_http_server_stop(s);
  dropServer(s);
}

int duck_http_server_listening(void *handle) {
  Server *s = static_cast<Server *>(handle);
  if (!s) return 0;
  s->lock.enter();
  const int listening = s->listening ? 1 : 0;
  s->lock.leave();
  return listening;
}

const char *duck_http_server_message(void *handle, int64_t *size) {
  Server *s = static_cast<Server *>(handle);
  const char *message = s ? s->message : "out of memory";
  *size = int64_t(strlen(message));
  return message;
}

int duck_http_server_port(void *handle) {
  Server *s = static_cast<Server *>(handle);
  return s ? s->port : 0;
}

void duck_http_server_max_body(void *handle, int64_t bytes) {
  Server *s = static_cast<Server *>(handle);
  if (!s) return;
  s->lock.enter();
  s->maxBody = bytes > 0 ? bytes : 0;
  s->lock.leave();
}

// How long a request may take to arrive, or its response to be read, and how
// long an idle keep-alive connection stays open; milliseconds.
void duck_http_server_timeouts(void *handle, int request, int idle) {
  Server *s = static_cast<Server *>(handle);
  if (!s) return;
  s->lock.enter();
  if (request > 0) s->requestTimeout = uint64_t(request);
  if (idle > 0) s->idleTimeout = uint64_t(idle);
  const uint64_t requestTimeout = s->requestTimeout, idleTimeout = s->idleTimeout;
  s->lock.leave();
  if (s->http3) http3Timeouts(s->http3, requestTimeout, idleTimeout);
}

// Whether clients can use HTTP/3 and WebTransport.
int duck_http_server_http3(void *handle) {
  const Server *s = static_cast<Server *>(handle);
  return s && s->http3 ? 1 : 0;
}

// The certificate's SHA-256 in hexadecimal, as a client pins it.
const char *duck_http_server_certificate_hash(void *handle, int64_t *size) {
  Server *s = static_cast<Server *>(handle);
  *size = 0;
  if (!s || !s->http3) return "";
  http3CertificateHash(s->http3, s->certificateHash);
  *size = 64;
  return s->certificateHash;
}

// Waits up to `milliseconds` (forever when negative) for a request; 1 when
// one is waiting.
int duck_http_server_wait(void *handle, int milliseconds) {
  Server *s = static_cast<Server *>(handle);
  if (!s) return 0;
  const uint64_t until = nowMs() + uint64_t(milliseconds < 0 ? 0 : milliseconds);
  s->lock.enter();
  while (!s->readyHead && s->listening) {
    if (milliseconds < 0) {
      s->lock.wait(-1);
    } else {
      const uint64_t now = nowMs();
      if (now >= until) break;
      s->lock.wait(int(until - now));
    }
  }
  const int ready = s->readyHead ? 1 : 0;
  s->lock.leave();
  return ready;
}

// The oldest waiting request, now the caller's; null when none waits.
void *duck_http_server_next(void *handle) {
  Server *s = static_cast<Server *>(handle);
  if (!s) return nullptr;
  s->lock.enter();
  Request *r = s->readyHead;
  if (r) {
    s->readyHead = r->next;
    if (!s->readyHead) s->readyTail = nullptr;
    r->next = nullptr;
  }
  s->lock.leave();
  return r;
}

// The caller's request goes. One never answered gets a 500, so its client
// is not left waiting.
void duck_http_request_release(void *handle) {
  Request *r = static_cast<Request *>(handle);
  if (!r) return;
  if (!answered(r)) {
    r->replied = true;
    static const char text[] = "the server did not answer this request\n";
    sendReply(r, 500, text, sizeof text - 1, "text/plain", 10);
  }
  releaseRequest(r);
}

const char *duck_http_request_method(void *handle, int64_t *size) {
  Request *r = static_cast<Request *>(handle);
  *size = r ? int64_t(strlen(r->method)) : 0;
  return r ? r->method : "";
}

// "HTTP/1.1", "HTTP/1.0" or "HTTP/2".
const char *duck_http_request_protocol(void *handle, int64_t *size) {
  Request *r = static_cast<Request *>(handle);
  *size = r ? int64_t(strlen(r->protocol)) : 0;
  return r ? r->protocol : "";
}

// The target as sent: the path and any ?query, still %-encoded.
const char *duck_http_request_target(void *handle, int64_t *size) {
  Request *r = static_cast<Request *>(handle);
  *size = r ? int64_t(r->targetSize) : 0;
  return r ? r->head.data + r->targetStart : "";
}

const char *duck_http_request_header(void *handle, const char *key, int64_t keySize, int64_t *size) {
  Request *r = static_cast<Request *>(handle);
  size_t found = 0;
  const char *value = r ? findHeader(r->head.data, r->head.size, key, size_t(keySize), found) : nullptr;
  *size = value ? int64_t(found) : 0;
  return value ? value : "";
}

const char *duck_http_request_body(void *handle, int64_t *size) {
  Request *r = static_cast<Request *>(handle);
  *size = r ? int64_t(r->body.size) : 0;
  return r && r->body.data ? r->body.data : "";
}

int64_t duck_http_request_copy_body(void *handle, void *to, int64_t size) {
  Request *r = static_cast<Request *>(handle);
  if (!r) return 0;
  const int64_t total = int64_t(r->body.size);
  if (to && size > 0 && total) memcpy(to, r->body.data, size_t(size < total ? size : total));
  return total;
}

const char *duck_http_request_address(void *handle, int64_t *size) {
  Request *r = static_cast<Request *>(handle);
  *size = r ? int64_t(strlen(r->address)) : 0;
  return r ? r->address : "";
}

// %XX decoded into the request's `decoded` buffer; `plus` turns + into a
// space, as in a query. Bad escapes stay as they are.
static const char *decode(Request *r, const char *text, size_t size, bool plus, int64_t *out) {
  r->decoded.size = 0;
  append(r->decoded, "", 0);
  auto hex = [](char h) { return h >= '0' && h <= '9' ? h - '0' : h >= 'a' && h <= 'f' ? h - 'a' + 10 : h >= 'A' && h <= 'F' ? h - 'A' + 10 : -1; };
  for (size_t i = 0; i < size; ++i) {
    char c = text[i];
    if (c == '%' && i + 2 < size && hex(text[i + 1]) >= 0 && hex(text[i + 2]) >= 0) {
      c = char(hex(text[i + 1]) * 16 + hex(text[i + 2]));
      i += 2;
    } else if (c == '+' && plus) {
      c = ' ';
    }
    append(r->decoded, &c, 1);
  }
  *out = int64_t(r->decoded.size);
  return r->decoded.data;
}

// The target's path, before any ?, %-decoded.
const char *duck_http_request_path(void *handle, int64_t *size) {
  Request *r = static_cast<Request *>(handle);
  if (!r) return *size = 0, "";
  const char *target = r->head.data + r->targetStart;
  const char *mark = static_cast<const char *>(memchr(target, '?', r->targetSize));
  return decode(r, target, mark ? size_t(mark - target) : r->targetSize, false, size);
}

// A query value, %-decoded: Query("page") in /list?page=2. `found` is 0
// when the query has no such key.
const char *duck_http_request_query(void *handle, const char *key, int64_t keySize, int *found, int64_t *size) {
  Request *r = static_cast<Request *>(handle);
  *found = 0;
  *size = 0;
  if (!r) return "";
  const char *target = r->head.data + r->targetStart, *end = target + r->targetSize;
  const char *p = static_cast<const char *>(memchr(target, '?', r->targetSize));
  if (!p) return "";
  ++p;
  while (p < end) {
    const char *amp = static_cast<const char *>(memchr(p, '&', size_t(end - p)));
    if (!amp) amp = end;
    const char *eq = static_cast<const char *>(memchr(p, '=', size_t(amp - p)));
    const char *keyEnd = eq ? eq : amp;
    // Compare decoded, since keys may be escaped too.
    int64_t decodedSize = 0;
    const char *k = decode(r, p, size_t(keyEnd - p), true, &decodedSize);
    if (decodedSize == keySize && !memcmp(k, key, size_t(keySize))) {
      *found = 1;
      return eq ? decode(r, eq + 1, size_t(amp - eq - 1), true, size) : decode(r, "", 0, true, size);
    }
    p = amp + 1;
  }
  return "";
}

// The WebTransport session the request asks for; 0 when it is no such request.
int duck_http_request_session(void *handle) {
  const Request *r = static_cast<Request *>(handle);
  return r ? r->session : 0;
}

int duck_http_request_replied(void *handle) {
  Request *r = static_cast<Request *>(handle);
  return !r || answered(r) ? 1 : 0;
}

// A response header, before Reply. Content-Length and Connection are the
// server's own.
int duck_http_request_add_header(void *handle, const char *key, int64_t keySize, const char *value, int64_t valueSize) {
  Request *r = static_cast<Request *>(handle);
  if (!r || r->replied || !clean(key, keySize, true) || !clean(value, valueSize, false) || keySize > 120) return 0;
  if ((keySize == 14 && sameText(key, "Content-Length", 14)) || (keySize == 10 && sameText(key, "Connection", 10)) ||
      (keySize == 17 && sameText(key, "Transfer-Encoding", 17)))
    return 0;
  append(r->extra, key, size_t(keySize));
  appendText(r->extra, ": ");
  append(r->extra, value, size_t(valueSize));
  appendText(r->extra, "\r\n");
  return 1;
}

// Answers the request, once. `type` is the body's Content-Type.
int duck_http_request_reply(void *handle, int status, const void *body, int64_t size, const char *type, int64_t typeSize) {
  Request *r = static_cast<Request *>(handle);
  if (!r || answered(r) || size < 0) return 0;
  if (typeSize > 0 && !clean(type, typeSize, false)) return 0;
  r->replied = true;
  return sendReply(r, status, body, size, type, typeSize) ? 1 : 0;
}

int duck_http_request_reply_text(void *handle, int status, const char *body, int64_t size, const char *type, int64_t typeSize) {
  return duck_http_request_reply(handle, status, body, size, type, typeSize);
}

} // extern "C"
