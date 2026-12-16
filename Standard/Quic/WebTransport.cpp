// Duck's WebTransport on Windows and Linux: the duck_wt_... functions that
// Standard/Net/WebTransport.js has for wasm64, with the same results, and
// the server's half of them. Http3.cpp puts sessions and streams on the wire.
//
// A handle is a number, so one whose session ended, or that was closed, just
// finds nothing. Callbacks run on one thread of their own, one at a time;
// closing a handle waits for its running callback, unless the callback
// itself does the closing.
#include <stdio.h>

#include "Http3Parts.h"

namespace duck_quic {
namespace {

constexpr int MaxDatagrams = 256;                  // waiting in either direction
constexpr uint64_t MaxWaiting = 256 * 1024;        // bytes a stream takes before it says "later"
constexpr int MaxRead = 4096;                      // a stream callback's share
constexpr int MaxMessage = 65535;

// Results of Transfer, which WebTransport.js has too.
constexpr int Failed = -1, Later = -2, TooLarge = -3;

struct Watch {
  void *context = nullptr;  // two of Duck's func fields, which only Duck reads
  void (*dispatch)(void *context, int kind, const void *data, int size) = nullptr;
  void (*drop)(void *context) = nullptr;
};

enum { Connected = 0, Arrived = 1 };  // kinds of Watch

struct End {
  bool reached = false;
  int status = 0;  // what reading gives from then on
};

// What sessions and streams have in common.
struct Record {
  int handle = 0;
  const bool isSession;
  int state = 0;  // 1 open, -1 over
  int openResult = 0;
  End end;
  Watch watch[2];
  bool watched[2] = {};
  bool closed = false;                // the program let go of it
  bool queued = false;                // in the list of records to call back for
  Record *nextQueued = nullptr;
  explicit Record(bool session) : isSession(session) {}
};

Handles records;
Record *firstQueued = nullptr, *lastQueued = nullptr;
Condition somethingQueued, callbackDone;
bool dispatching = false;
uint64_t dispatcherThread = 0;
Record *running = nullptr;  // whose callback runs now
uint64_t rounds = 0;

} // namespace

struct Session : Record {
  Connection *connection = nullptr;  // a client's, until it has a stream
  Stream *stream = nullptr;
  bool pending = false;       // a server's, not accepted yet
  DatagramQueue datagrams;    // that arrived
  SessionStream *streams = nullptr;
  Session() : Record(true) {}
};

struct SessionStream : Record {
  Session *session = nullptr;
  SessionStream *previous = nullptr, *next = nullptr;
  Stream *stream = nullptr;
  bool waiting = false;  // the program opened it, but the peer allows none yet
  bool untaken = false;  // the peer opened it, and NextStream did not give it yet
  bool canWrite = true, finishing = false;
  Buffer input;
  size_t inputAt = 0;
  SessionStream() : Record(false) {}

  size_t unread() const { return input.size - inputAt; }
};

namespace {

Session *asSession(Record *r) { return r && r->isSession ? static_cast<Session *>(r) : nullptr; }
SessionStream *asStream(Record *r) { return r && !r->isSession ? static_cast<SessionStream *>(r) : nullptr; }
Record *recordOf(int handle) { return static_cast<Record *>(records.find(handle)); }

bool hasInput(Record *r) { return r->isSession ? asSession(r)->datagrams.count > 0 : asStream(r)->unread() > 0; }

bool somethingToTell(Record *r) {
  return !r->closed && ((r->watch[Connected].dispatch && r->openResult) || (r->watch[Arrived].dispatch && (hasInput(r) || r->end.reached)));
}

void notify(Record *r) {
  if (r->queued || !somethingToTell(r)) return;
  r->queued = true;
  r->nextQueued = nullptr;
  (lastQueued ? lastQueued->nextQueued : firstQueued) = r;
  lastQueued = r;
  somethingQueued.wakeAll();
}

void unqueue(Record *r) {
  if (!r->queued) return;
  Record *before = nullptr;
  for (Record *at = firstQueued; at != r; at = at->nextQueued) before = at;
  (before ? before->nextQueued : firstQueued) = r->nextQueued;
  if (lastQueued == r) lastQueued = before;
  r->queued = false;
}

void over(Record *r, int status) {
  if (!r->end.reached) r->end = {true, status};
  notify(r);
}

// --------------------------------------------------------------- lifetime --

// Callbacks to let go of, which runs Duck code and so waits until the lock
// is free.
struct Dropped {
  Watch *watches = nullptr;
  int count = 0, room = 0;

  void add(Watch &w) {
    if (!w.dispatch) return;
    if (count == room) {
      const int grown = room ? room * 2 : 8;
      Watch *moved = static_cast<Watch *>(realloc(watches, size_t(grown) * sizeof(Watch)));
      if (!moved) return;  // leaks one registration rather than calling it later
      watches = moved;
      room = grown;
    }
    watches[count++] = w;
    w = Watch();
  }

  ~Dropped() {  // after the Locked that came later
    for (int i = 0; i < count; ++i) {
      watches[i].drop(watches[i].context);
      free(watches[i].context);
    }
    free(watches);
  }
};

void destroy(Record *r) {
  if (Session *s = asSession(r)) {
    datagramClear(s->datagrams);
    unmake(s);
  } else {
    freeBuffer(asStream(r)->input);
    unmake(asStream(r));
  }
}

// The program's handle goes, and with it everything the program gets from
// it. While its callback runs, the callback's thread frees it.
void discard(Record *r, Dropped &dropped) {
  r->closed = true;
  records.remove(r->handle);
  unqueue(r);
  if (r == running) return;
  dropped.add(r->watch[Connected]);
  dropped.add(r->watch[Arrived]);
  destroy(r);
}

void leaveStream(SessionStream *s, uint64_t code) {
  Stream *stream = s->stream;
  if (!stream) return;
  s->stream = nullptr;
  sessionStreamForget(stream);
  streamConsumed(stream, s->unread());
  if (!s->end.reached) streamStop(stream, code);
  if (!s->finishing) streamReset(stream, code);
}

void closeStream(SessionStream *s, Dropped &dropped) {
  leaveStream(s, ApplicationError0);
  if (s->session) {
    (s->previous ? s->previous->next : s->session->streams) = s->next;
    if (s->next) s->next->previous = s->previous;
  }
  discard(s, dropped);
}

void closeSession(Session *s, Dropped &dropped) {
  while (s->streams) closeStream(s->streams, dropped);
  if (s->stream) sessionClose(s->stream);
  else if (s->connection) sessionGiveUp(s->connection);
  discard(s, dropped);
}

// Waits while the callback of `r` runs, unless this is the callback.
void waitForCallback(const Record *r) {
  const uint64_t round = rounds;
  if (r != running || onThisThread(dispatcherThread)) return;
  while (running == r && rounds == round) callbackDone.wait(engineMutex);
}

// -------------------------------------------------------------- callbacks --

// One callback of `r`, without the lock.
void tell(Record *r, int kind, const void *data, int size, bool last) {
  Watch w = r->watch[kind];
  if (last) r->watch[kind] = Watch();
  engineMutex.leave();
  w.dispatch(w.context, kind, data, size);
  if (last) {
    w.drop(w.context);
    free(w.context);
  }
  engineMutex.enter();
}

void runCallbacks(Record *r, uint8_t *copy) {
  if (r->watch[Connected].dispatch && r->openResult) tell(r, Connected, nullptr, r->openResult, true);
  if (r->closed || !r->watch[Arrived].dispatch) return;
  if (Session *s = asSession(r)) {
    if (Datagram *d = datagramTake(s->datagrams)) {
      tell(r, Arrived, d->data, int(d->size), false);
      free(d);
      return;
    }
  } else if (asStream(r)->unread()) {
    SessionStream *t = asStream(r);
    const size_t part = t->unread() < size_t(MaxRead) ? t->unread() : size_t(MaxRead);
    memcpy(copy, t->input.data + t->inputAt, part);
    t->inputAt += part;
    if (!t->unread()) t->input.size = t->inputAt = 0;
    if (t->stream) streamConsumed(t->stream, part);
    tell(r, Arrived, copy, int(part), false);
    return;
  }
  if (r->end.reached) tell(r, Arrived, nullptr, r->end.status, true);
}

void dispatchMain(void *) {
  static uint8_t copy[MaxRead];
  engineMutex.enter();
  dispatcherThread = thisThread();
  for (;;) {
    Record *r = firstQueued;
    if (!r) {
      somethingQueued.wait(engineMutex);
      continue;
    }
    unqueue(r);
    running = r;
    runCallbacks(r, copy);
    if (r->closed) {
      Watch left[2] = {r->watch[Connected], r->watch[Arrived]};
      destroy(r);
      engineMutex.leave();
      for (Watch &w : left)
        if (w.dispatch) {
          w.drop(w.context);
          free(w.context);
        }
      engineMutex.enter();
      r = nullptr;
    }
    running = nullptr;
    rounds++;
    callbackDone.wakeAll();
    if (r) notify(r);
  }
}

// ---------------------------------------------------------------- streams --

SessionStream *newStream(Session *session) {
  SessionStream *s = make<SessionStream>();
  if (!s) return nullptr;
  s->handle = records.add(s);
  if (!s->handle) {
    unmake(s);
    return nullptr;
  }
  s->session = session;
  s->next = session->streams;
  if (s->next) s->next->previous = s;
  session->streams = s;
  return s;
}

// Opens a stream that waits for it. False at the peer's limit.
bool startStream(SessionStream *s) {
  s->stream = sessionOpen(s->session->stream, true, s);
  if (!s->stream) return false;
  s->waiting = false;
  s->state = s->openResult = 1;
  notify(s);
  return true;
}

void startWaiting(Session *session) {
  if (session->state != 1 || !session->stream) return;
  // The oldest is the last in the list.
  SessionStream *s = session->streams;
  while (s && s->next) s = s->next;
  for (; s; s = s->previous)
    if (s->waiting && !startStream(s)) return;
}

Session *newSession() {
  Session *s = make<Session>();
  if (!s) return nullptr;
  s->handle = records.add(s);
  if (s->handle) return s;
  unmake(s);
  return nullptr;
}

} // namespace

// ----------------------------------------------------- what Http3.cpp tells --

Session *sessionArrived(Stream *stream, int &handle) {
  Session *s = newSession();
  if (!s) return nullptr;
  s->stream = stream;
  s->pending = true;
  handle = s->handle;
  return s;
}

bool sessionRefuse(Session *s) {
  if (!s->pending) return false;
  Dropped none;
  while (s->streams) closeStream(s->streams, none);
  s->stream = nullptr;
  discard(s, none);
  return true;
}

void sessionStarted(Session *s, Stream *stream) {
  s->connection = nullptr;
  s->stream = stream;
}

void sessionOpened(Session *s) {
  s->state = s->openResult = 1;
  notify(s);
  startWaiting(s);
}

void sessionEnded(Session *s) {
  s->stream = nullptr;
  s->connection = nullptr;
  Dropped none;
  for (SessionStream *t = s->streams, *next; t; t = next) {
    next = t->next;
    if (s->pending) {
      closeStream(t, none);
      continue;
    }
    leaveStream(t, SessionGone);
    t->waiting = false;
    t->state = -1;
    if (!t->openResult) t->openResult = -1;
    over(t, Failed);
  }
  if (s->pending) return discard(s, none);  // only the request knows its handle
  s->state = -1;
  if (!s->openResult) s->openResult = -1;
  over(s, Failed);
}

void sessionDatagram(Session *s, const uint8_t *data, size_t size) {
  // A program that does not keep up wants the newest.
  if (s->datagrams.count >= MaxDatagrams) free(datagramTake(s->datagrams));
  datagramAdd(s->datagrams, nullptr, 0, data, size);
  notify(s);
}

void sessionRoom(Session *s) { startWaiting(s); }

SessionStream *sessionStreamArrived(Session *session, Stream *stream) {
  SessionStream *s = newStream(session);
  if (!s) return nullptr;
  s->stream = stream;
  s->untaken = true;
  s->canWrite = stream->bidirectional();
  s->finishing = !s->canWrite;  // so nobody resets what is not there
  s->state = s->openResult = 1;
  return s;
}

void sessionStreamData(SessionStream *s, const uint8_t *data, size_t size, bool end) {
  if (size) {
    if (s->inputAt && s->inputAt >= s->unread()) {
      consume(s->input, s->inputAt);
      s->inputAt = 0;
    }
    append(s->input, data, size);
  }
  if (end) over(s, 0);
  else notify(s);
}

void sessionStreamReset(SessionStream *s) { over(s, Failed); }
void sessionStreamStopped(SessionStream *s) { s->canWrite = false; }

void sessionStreamClosed(SessionStream *s) {
  s->stream = nullptr;
  over(s, Failed);  // unless its end arrived before
}

bool sessionPending(int handle) {
  Locked locked;
  const Session *s = asSession(recordOf(handle));
  return s && s->pending;
}

// ---------------------------------------------------------------- the URL --

namespace {

#ifdef _WIN32
typedef wchar_t Character;
#else
typedef char16_t Character;
#endif

// UTF-16 to UTF-8. False when it does not fit.
bool narrow(const Character *text, char *out, size_t room) {
  size_t n = 0;
  for (; *text; ++text) {
    uint32_t c = uint16_t(*text);
    if (c >= 0xD800 && c < 0xDC00 && uint16_t(text[1]) >= 0xDC00 && uint16_t(text[1]) < 0xE000) c = 0x10000 + ((c - 0xD800) << 10) + (uint16_t(*++text) - 0xDC00);
    if (n + 5 > room) return false;
    if (c < 0x80) {
      out[n++] = char(c);
    } else if (c < 0x800) {
      out[n++] = char(0xC0 | c >> 6);
      out[n++] = char(0x80 | (c & 0x3F));
    } else if (c < 0x10000) {
      out[n++] = char(0xE0 | c >> 12);
      out[n++] = char(0x80 | (c >> 6 & 0x3F));
      out[n++] = char(0x80 | (c & 0x3F));
    } else {
      out[n++] = char(0xF0 | c >> 18);
      out[n++] = char(0x80 | (c >> 12 & 0x3F));
      out[n++] = char(0x80 | (c >> 6 & 0x3F));
      out[n++] = char(0x80 | (c & 0x3F));
    }
  }
  out[n] = 0;
  return true;
}

} // namespace

bool http3Url(const char *url, Http3Url &target) {
  char (&authority)[300] = target.authority;
  Buffer &path = target.path;
  if (strncmp(url, "https://", 8)) return false;
  const char *host = url + 8;
  const size_t size = strcspn(host, "/?#");
  if (!size || size >= sizeof authority || memchr(host, '@', size)) return false;
  memcpy(authority, host, size);
  authority[size] = 0;
  const bool numeric = host[0] == '[';
  const char *close = numeric ? static_cast<const char *>(memchr(host, ']', size)) : nullptr;
  if (numeric && !close) return false;
  const char *hostEnd = numeric ? close + 1 : host + strcspn(authority, ":");
  const size_t hostSize = numeric ? size_t(close - host) - 1 : size_t(hostEnd - host);
  if (!hostSize || hostSize >= sizeof target.host) return false;
  memcpy(target.host, host + (numeric ? 1 : 0), hostSize);
  target.host[hostSize] = 0;
  target.port = 443;
  if (hostEnd < host + size) {
    if (*hostEnd != ':' || hostEnd + 1 == host + size) return false;
    target.port = 0;
    for (const char *p = hostEnd + 1; p < host + size; ++p) {
      if (*p < '0' || *p > '9') return false;
      target.port = target.port * 10 + (*p - '0');
      if (target.port > 65535) return false;
    }
    if (!target.port) return false;
  }
  for (const char *p = authority; *p; ++p)
    if (static_cast<unsigned char>(*p) <= ' ' || static_cast<unsigned char>(*p) >= 0x7F) return false;
  const char *p = host + size;
  if (*p != '/') append(path, "/", 1);
  for (; *p && *p != '#'; ++p) {
    const unsigned char c = static_cast<unsigned char>(*p);
    char code[4];
    if (c > ' ' && c < 0x7F) append(path, p, 1);
    else append(path, code, size_t(snprintf(code, sizeof code, "%%%02X", c)));
  }
  return true;
}

namespace {

// "ab:cd:..." or "abcd...": a SHA-256 in hexadecimal.
bool readHash(const char *text, uint8_t (&hash)[32]) {
  int digits = 0;
  for (; *text; ++text) {
    const char c = *text;
    if (c == ':') continue;
    const int value = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
    if (value < 0 || digits == 64) return false;
    hash[digits / 2] = uint8_t(hash[digits / 2] << 4 | value);
    digits++;
  }
  return digits == 64;
}

int sendDatagram(Session *s, const uint8_t *data, size_t size) {
  Connection *c = s->stream->connection;
  uint8_t head[MaxVarint];
  const size_t headSize = writeVarint(head, uint64_t(s->stream->id) / 4);
  if (size + headSize > connectionDatagram(c)) return TooLarge;
  if (c->datagrams.count >= MaxDatagrams) return Later;
  if (!datagramAdd(c->datagrams, head, headSize, data, size)) return Failed;
  connectionWake(c);
  return int(size);
}

int writeStream(SessionStream *s, const uint8_t *data, size_t size) {
  if (s->stream->waiting() >= MaxWaiting) return Later;
  return streamSend(s->stream, data, size) ? int(size) : Failed;
}

int readDatagram(Session *s, uint8_t *out, size_t room) {
  Datagram *d = datagramTake(s->datagrams);
  const bool fits = d->size <= room;
  const int size = int(d->size);
  if (fits) memcpy(out, d->data, d->size);
  free(d);
  return fits ? size : TooLarge;
}

int readStream(SessionStream *s, uint8_t *out, size_t room) {
  const size_t part = s->unread() < room ? s->unread() : room;
  memcpy(out, s->input.data + s->inputAt, part);
  s->inputAt += part;
  if (!s->unread()) s->input.size = s->inputAt = 0;
  if (s->stream) streamConsumed(s->stream, part);
  return int(part);
}

// With a hash the server must have the certificate it is of; without one the
// system has to trust the server.
int connectSession(const Character *url, const Character *hash) {
  char text[2048], hashText[128] = "", message[200];
  Http3Url parts;
  Target target;
  if (!narrow(url, text, sizeof text) || (hash && !narrow(hash, hashText, sizeof hashText)) || !http3Url(text, parts) ||
      (hash && !readHash(hashText, target.fingerprint)) || !engineStart(message, sizeof message)) {
    freeBuffer(parts.path);
    return 0;
  }
  static_assert(sizeof target.host >= sizeof parts.host, "every host fits");
  memcpy(target.host, parts.host, sizeof parts.host);
  target.port = parts.port;
  if (hash) target.trust = Trust::Fingerprint;
  Locked locked;
  Session *s = newSession();
  if (s) s->connection = sessionConnect(target, parts.authority, parts.path.data, s);
  freeBuffer(parts.path);
  if (s && !s->connection) {
    Dropped none;
    discard(s, none);
    s = nullptr;
  }
  return s ? s->handle : 0;
}

} // namespace
} // namespace duck_quic

using namespace duck_quic;

extern "C" {

// Connects in the background. 0 when the URL cannot be one.
int duck_wt_connect(const Character *url) { return connectSession(url, nullptr); }
// Only to a server with exactly the certificate that has this SHA-256.
int duck_wt_connect_pinned(const Character *url, const Character *hash) { return connectSession(url, hash); }

// The session a server's request asks for; 0 when it is gone or decided.
int duck_wt_accept(int handle) {
  Locked locked;
  Session *s = asSession(recordOf(handle));
  if (!s || !s->pending) return 0;
  s->pending = false;
  sessionAccept(s->stream);
  sessionOpened(s);
  return handle;
}

int duck_wt_open(int handle) {
  Locked locked;
  Session *session = asSession(recordOf(handle));
  if (!session || session->pending || session->state < 0) return 0;
  SessionStream *s = newStream(session);
  if (!s) return 0;
  s->waiting = true;
  startWaiting(session);
  return s->handle;
}

// The oldest stream the peer opened that was not given yet; 0 without one.
int duck_wt_next(int handle) {
  Locked locked;
  const Session *session = asSession(recordOf(handle));
  SessionStream *oldest = nullptr;
  for (SessionStream *s = session ? session->streams : nullptr; s; s = s->next)
    if (s->untaken) oldest = s;
  if (!oldest) return 0;
  oldest->untaken = false;
  return oldest->handle;
}

int duck_wt_status(int handle) {
  Locked locked;
  const Record *r = recordOf(handle);
  return r ? r->state : -1;
}

void duck_wt_close(int handle) {
  Dropped dropped;  // let go of after the lock
  Locked locked;
  Record *r = recordOf(handle);
  if (!r) return;
  waitForCallback(r);
  r = recordOf(handle);
  if (Session *s = asSession(r)) {
    // Its streams go too, and one of them may be in its callback.
    for (bool waited = true; waited;) {
      waited = false;
      for (SessionStream *t = s->streams; t && !waited; t = t->next)
        if (t == running && !onThisThread(dispatcherThread)) {
          waitForCallback(t);
          waited = true;
        }
      if (waited && !(s = asSession(recordOf(handle)))) return;
    }
    closeSession(s, dropped);
  } else if (SessionStream *t = asStream(r)) {
    closeStream(t, dropped);
  }
}

int duck_wt_limit(int handle) {
  Locked locked;
  const Session *s = asSession(recordOf(handle));
  if (!s || s->state != 1 || !s->stream) return 0;
  uint8_t head[MaxVarint];
  const size_t around = writeVarint(head, uint64_t(s->stream->id) / 4), most = connectionDatagram(s->stream->connection);
  const size_t limit = most > around ? most - around : 0;
  return int(limit < size_t(MaxMessage) ? limit : size_t(MaxMessage));
}

int duck_wt_transfer(int handle, uint8_t *data, int size, int writing) {
  Locked locked;
  Record *r = recordOf(handle);
  if (!r || size < 0) return Failed;
  Session *session = asSession(r);
  SessionStream *stream = asStream(r);
  if (!writing) {
    if (r->watched[Arrived]) return Failed;
    if (!hasInput(r)) return r->end.reached ? r->end.status : Later;
    return session ? readDatagram(session, data, size_t(size)) : readStream(stream, data, size_t(size));
  }
  if (r->state < 0 || (stream && (!stream->canWrite || stream->finishing))) return Failed;
  if (!r->state) return Later;
  if (session) return session->stream ? sendDatagram(session, data, size_t(size)) : Failed;
  return stream->stream ? writeStream(stream, data, size_t(size)) : Failed;
}

int duck_wt_finish(int handle) {
  Locked locked;
  SessionStream *s = asStream(recordOf(handle));
  if (!s || s->state != 1 || !s->stream || !s->canWrite || s->finishing) return 0;
  s->finishing = true;
  streamFinish(s->stream);
  return 1;
}

int duck_wt_watch(int handle, int kind, void *source, void (*store)(void *, void *), void (*dispatch)(void *, int, const void *, int),
                  void (*drop)(void *)) {
  if (kind != Connected && kind != Arrived) return 0;
  void *context = calloc(2, sizeof(void *));
  if (!context) return 0;
  store(context, source);
  engineMutex.enter();
  Record *r = recordOf(handle);
  if (!dispatching) dispatching = startThread(dispatchMain, nullptr);
  const bool taken = dispatching && r && !r->watched[kind];
  if (taken) {
    r->watch[kind] = {context, dispatch, drop};
    r->watched[kind] = true;
    notify(r);
  }
  engineMutex.leave();
  if (!taken) {
    drop(context);
    free(context);
  }
  return taken ? 1 : 0;
}

void *duck_wt_scratch(int size) { return malloc(size > 0 ? size_t(size) : 1); }
void duck_wt_release(void *memory) { free(memory); }

} // extern "C"
