// HTTP/3 (RFC 9114), both ends, and the part of WebTransport that lives in
// its streams: which session a stream or datagram belongs to, and how a
// session opens and closes (RFC 9220, RFC 9297 and
// draft-ietf-webtrans-http3, as browsers speak it). WebTransport.cpp has
// what the program sees of a session.
//
// It is as strict as HTTP/1.1 and HTTP/2 are in Http's Server.cpp, since it
// faces the internet too, and has the same limits.
#include <stdio.h>

#include "HeaderCoding.h"
#include "Http3Parts.h"
#include "Qpack.h"

namespace duck_quic {

struct Http3Server {
  Listener *listener = nullptr;
  Http3Hooks hooks = {};
  uint64_t requestTimeout = 30 * Second;
  bool stopping = false;
};

namespace {

enum Frame : uint64_t {
  Data = 0,
  Headers = 1,
  CancelPush = 3,
  Settings = 4,
  PushPromise = 5,
  GoAway = 7,
  MaxPushId = 0xD,
  SessionSignal = 0x41,
};
enum StreamType : uint64_t { ControlType = 0, PushType = 1, EncoderType = 2, DecoderType = 3, SessionType = 0x54 };
enum Setting : uint64_t {
  MaxFieldSection = 0x06,
  ConnectProtocol = 0x08,
  DatagramSetting = 0x33,
  DatagramDraft04 = 0xFFD277,
  WebTransportDraft02 = 0x2B603742,
  WebTransportDraft07 = 0xC671706A,  // how many sessions
  WebTransportDraft13 = 0x14E9CD29,  // the same, since draft 13
};
enum Capsule : uint64_t { CloseSession = 0x2843 };

constexpr int MaxOrphans = 16;  // streams of sessions not here yet
constexpr uint64_t OrphanTime = 5 * Second;
constexpr size_t MaxControlFrame = 4096;
constexpr size_t MaxResponseHeader = 256 * 1024;
constexpr int SessionsPerConnection = 16;
constexpr int MaxResets = 200;  // in ten seconds
constexpr uint64_t DatagramError = 0x33, VersionFallback = 0x110;

enum class Kind : uint8_t {
  New,            // the peer's, before its type
  Ignored,        // whatever arrives is dropped
  OurControl,
  Control,        // the peer's
  Coder,          // the peer's QPACK streams, which have nothing to say
  Request,        // a server's
  Response,       // a client's
  Session,        // the CONNECT of a WebTransport session, either end's
  SessionStream,  // in a WebTransport session
  Orphan,         // the same, of a session that is not here yet
};

// A varint still arriving.
struct Varint {
  uint8_t bytes[MaxVarint];
  uint8_t size = 0;

  // Takes its bytes from `p`. True once it is whole.
  bool read(const uint8_t *&p, const uint8_t *end, uint64_t &value) {
    while (p < end) {
      bytes[size++] = *p++;
      if (size < size_t(1) << (bytes[0] >> 6)) continue;
      value = bytes[0] & 0x3F;
      for (int i = 1; i < size; ++i) value = value << 8 | bytes[i];
      size = 0;
      return true;
    }
    return false;
  }
};

// A type, a length and that many bytes: a frame or a capsule arriving.
struct Parcel {
  Varint number;
  bool typed = false, sized = false;
  uint64_t type = 0, left = 0;
};

struct H3Stream {
  Stream *stream = nullptr;
  Kind kind = Kind::New;
  Parcel frame, capsule;  // a session's capsules are in its DATA frames
  Buffer block;           // what must be whole before it is read
  uint64_t since = 0;
  bool headersDone = false, trailersDone = false, ended = false;
  bool active = false;        // counted in H3::active
  void *request = nullptr;    // a server's, while it arrives
  Http3Call *call = nullptr;  // a client's
  Session *session = nullptr;
  SessionStream *owner = nullptr;
  uint64_t sessionId = 0;  // an orphan's; what it holds is in `block`
};

struct H3 {
  Connection *connection = nullptr;
  Http3Server *server = nullptr;
  bool settings = false, encoder = false, decoder = false;  // the peer's that arrived
  bool sessions = false;                                    // the peer takes WebTransport sessions
  bool leaving = false;                                     // the server said GOAWAY
  int active = 0, orphans = 0;
  uint64_t windowStart = 0;  // for the flood limit
  int resets = 0;
  Session *session = nullptr;  // a client's, until the server can be asked for it
  Buffer authority, path;      // for it
  bool pooled = false;         // later calls may use this connection
  Http3Call *calls = nullptr;  // to be told when the connection ends
  H3Stream *latest = nullptr;  // the session the last datagram was for
};

H3 *stateOf(Connection *c) {
  if (c->state) return static_cast<H3 *>(c->state);
  H3 *h = make<H3>();
  if (!h) return nullptr;
  h->connection = c;
  h->server = c->listener ? static_cast<Http3Server *>(c->listener->owner) : nullptr;
  c->state = h;
  return h;
}

H3 *stateOf(H3Stream *s) { return static_cast<H3 *>(s->stream->connection->state); }
H3Stream *partOf(Stream *s) { return static_cast<H3Stream *>(s->state); }

H3Stream *adopt(Stream *stream, Kind kind) {
  H3Stream *s = make<H3Stream>();
  if (!s) return nullptr;
  s->stream = stream;
  s->kind = kind;
  s->since = now();
  stream->state = s;
  return s;
}

void fail(H3Stream *s, uint64_t code, const char *reason) { connectionClose(s->stream->connection, code, reason); }

// A connection with requests or sessions is kept from idling out.
void activate(H3Stream *s) {
  if (s->active) return;
  s->active = true;
  H3 *h = stateOf(s);
  if (!h->active++) connectionKeepAlive(h->connection, true);
}

void deactivate(H3Stream *s) {
  if (!s->active) return;
  s->active = false;
  H3 *h = stateOf(s);
  if (!--h->active && h->connection->phase != Phase::Closing) connectionKeepAlive(h->connection, false);
}

// One that must be whole.
bool readVarint(const uint8_t *&p, const uint8_t *end, uint64_t &value) {
  Varint number;
  return number.read(p, end, value);
}

void sendFrame(Stream *s, uint64_t type, const void *payload, size_t size) {
  uint8_t head[2 * MaxVarint];
  size_t n = writeVarint(head, type);
  n += writeVarint(head + n, size);
  streamSend(s, head, n);
  streamSend(s, payload, size);
}

// --------------------------------------------------------------- messages --

// "Name: value\r\n" lines, with names in lower case and without those HTTP/3
// does not have.
void encodeLines(Buffer &block, const Buffer &lines) {
  for (const char *p = lines.data, *end = p + lines.size; p && p < end;) {
    const char *e = strstr(p, "\r\n");
    const char *colon = e ? static_cast<const char *>(memchr(p, ':', size_t(e - p))) : nullptr;
    if (!colon) return;
    char name[128];
    const size_t nameSize = size_t(colon - p) < sizeof name ? size_t(colon - p) : sizeof name - 1;
    for (size_t i = 0; i < nameSize; ++i) name[i] = (p[i] >= 'A' && p[i] <= 'Z') ? char(p[i] + 32) : p[i];
    name[nameSize] = 0;
    const char *value = colon + 1;
    while (value < e && *value == ' ') ++value;
    if (strcmp(name, "connection") && strcmp(name, "keep-alive") && strcmp(name, "proxy-connection") && strcmp(name, "transfer-encoding") &&
        strcmp(name, "upgrade") && strcmp(name, "host") && strcmp(name, "content-length"))
      qpackField(block, name, nameSize, value, size_t(e - value));
    p = e + 2;
  }
}

void addLength(Buffer &block, size_t size) {
  char length[24];
  snprintf(length, sizeof length, "%llu", static_cast<unsigned long long>(size));
  qpackField(block, "content-length", length);
}

bool bodyless(int status) { return status < 200 || status == 204 || status == 304; }

void respond(Stream *s, int status, const Buffer &headers, const char *type, size_t typeSize, Buffer &body, bool isHead) {
  Buffer block;
  qpackBegin(block);
  qpackStatus(block, status);
  if (!bodyless(status)) {
    if (typeSize) qpackField(block, "content-type", 12, type, typeSize);
    addLength(block, body.size);
  }
  encodeLines(block, headers);
  sendFrame(s, Headers, block.data, block.size);
  freeBuffer(block);
  if (!isHead && !bodyless(status) && body.size) {
    uint8_t head[2 * MaxVarint];
    size_t n = writeVarint(head, Data);
    n += writeVarint(head + n, body.size);
    streamSend(s, head, n);
    streamSendBuffer(s, body);
  }
  streamFinish(s);
}

void abandon(H3Stream *s) {
  if (s->request) stateOf(s)->server->hooks.abandon(s->request);
  s->request = nullptr;
}

const char *reasonOf(int status) {
  switch (status) {
  case 400: return "Bad Request\n";
  case 408: return "Request Timeout\n";
  case 413: return "Content Too Large\n";
  case 431: return "Request Header Fields Too Large\n";
  case 501: return "Not Implemented\n";
  default: return "The server refused this request\n";
  }
}

// An answer the server makes itself, such as 413 or 408. What the client
// still sends of the request is not wanted.
void refuse(H3Stream *s, int status) {
  abandon(s);
  Buffer body, none;
  appendText(body, reasonOf(status));
  respond(s->stream, status, none, "text/plain", 10, body, false);
  freeBuffer(body);
  if (!s->ended) streamStop(s->stream, NoError);
  s->kind = Kind::Ignored;
}

// Gives up one request or response, not the connection.
void cancel(H3Stream *s, uint64_t code) {
  abandon(s);
  streamReset(s->stream, code);
  if (!s->ended) streamStop(s->stream, code);
  s->kind = Kind::Ignored;
}

// Asking and taking it back costs a client nothing, and a server some work.
// False once the connection ends for it.
bool calm(H3Stream *s) {
  H3 *h = stateOf(s);
  const uint64_t time = now();
  if (time - h->windowStart > 10 * Second) {
    h->windowStart = time;
    h->resets = 0;
  }
  if (++h->resets <= MaxResets) return true;
  fail(s, ExcessiveLoad, "too many requests taken back");
  return false;
}

// ------------------------------------------------------- a client's calls --

void callOver(Http3Call *call, Http3Error error, const char *message) {
  if (call->done) return;
  call->done = true;
  call->error = error;
  snprintf(call->message, sizeof call->message, "%s", message);
  engineChanged.wakeAll();
}

// The stream and its call part.
void callGone(H3Stream *s, Http3Error error, const char *message) {
  Http3Call *call = s->call;
  if (!call) return;
  s->call = nullptr;
  call->stream = nullptr;
  callOver(call, error, message);
}

// --------------------------------------------------------------- sessions --

H3Stream *sessionOf(Connection *c, uint64_t id) {
  for (Stream *s = c->streams; s; s = s->next)
    if (uint64_t(s->id) == id) {
      H3Stream *part = partOf(s);
      return part && part->kind == Kind::Session && part->session ? part : nullptr;
    }
  return nullptr;
}

Session *takeSession(H3Stream *s) {
  H3 *h = stateOf(s);
  if (h->latest == s) h->latest = nullptr;
  Session *session = s->session;
  s->session = nullptr;
  return session;
}

// The peer ended the session, or its stream broke.
void endSession(H3Stream *s) {
  if (Session *session = takeSession(s)) sessionEnded(session);
  streamFinish(s->stream);
  s->kind = Kind::Ignored;
  // A client's connection was for this session only.
  if (!stateOf(s)->server) fail(s, NoError, "the server ended the session");
}

void rejectStream(H3Stream *s, uint64_t code) {
  s->kind = Kind::Ignored;
  if (s->stream->bidirectional()) streamReset(s->stream, code);
  if (!s->ended) streamStop(s->stream, code);
}

void rejectOrphan(H3Stream *s) {
  stateOf(s)->orphans--;
  streamConsumed(s->stream, s->block.size);
  freeBuffer(s->block);
  rejectStream(s, StreamRejected);
}

void joinSession(H3Stream *s, H3Stream *session) {
  s->kind = Kind::SessionStream;
  s->owner = sessionStreamArrived(session->session, s->stream);
  if (!s->owner) rejectStream(s, StreamRejected);
}

// The peer opened a stream of the session `id`.
void sessionStreamOpened(H3Stream *s, uint64_t id) {
  if (id & 3) return fail(s, IdError, "a WebTransport stream of no session");
  if (H3Stream *session = sessionOf(s->stream->connection, id)) return joinSession(s, session);
  if (!stateOf(s)->server) return rejectStream(s, SessionGone);
  // Packets change places on the way: the session's request may be behind.
  s->kind = Kind::Orphan;
  s->sessionId = id;
  if (++stateOf(s)->orphans > MaxOrphans) rejectOrphan(s);
}

void findOrphans(H3Stream *session) {
  for (Stream *at = session->stream->connection->streams; at; at = at->next) {
    H3Stream *s = partOf(at);
    if (!s || s->kind != Kind::Orphan || s->sessionId != uint64_t(session->stream->id)) continue;
    stateOf(s)->orphans--;
    joinSession(s, session);
    if (s->owner) sessionStreamData(s->owner, reinterpret_cast<uint8_t *>(s->block.data), s->block.size, s->ended);
    else streamConsumed(at, s->block.size);
    freeBuffer(s->block);
  }
}

// Capsules (RFC 9297), in the DATA frames of a session's own stream. Of
// those only the one that ends the session matters.
void readCapsules(H3Stream *s, const uint8_t *p, size_t size) {
  Parcel &c = s->capsule;
  for (const uint8_t *end = p + size; p < end && s->kind == Kind::Session;) {
    if (!c.typed && !(c.typed = c.number.read(p, end, c.type))) return;
    if (!c.sized && !(c.sized = c.number.read(p, end, c.left))) return;
    const size_t part = c.left < size_t(end - p) ? size_t(c.left) : size_t(end - p);
    p += part;
    c.left -= part;
    if (c.left) return;
    c.typed = c.sized = false;
    if (c.type == CloseSession) endSession(s);
  }
}

void connectSession(H3 *h) {
  Connection *c = h->connection;
  Session *session = h->session;
  h->session = nullptr;
  Stream *stream = h->sessions ? connectionStream(c, true) : nullptr;
  H3Stream *s = stream ? adopt(stream, Kind::Session) : nullptr;
  if (!s) {
    sessionEnded(session);
    return connectionClose(c, NoError, "the server does not take WebTransport sessions");
  }
  s->session = session;
  sessionStarted(session, stream);
  activate(s);
  Buffer block;
  qpackBegin(block);
  qpackField(block, ":method", "CONNECT");
  qpackField(block, ":protocol", "webtransport");
  qpackField(block, ":scheme", "https");
  qpackField(block, ":authority", h->authority.data);
  qpackField(block, ":path", h->path.data);
  qpackField(block, "sec-webtransport-http3-draft02", "1");
  sendFrame(stream, Headers, block.data, block.size);
  freeBuffer(block);
}

// --------------------------------------------------------------- requests --

void requestHeaders(H3Stream *s, const Fields &f) {
  Http3Server *server = stateOf(s)->server;
  Connection *c = s->stream->connection;
  if (server->stopping) return cancel(s, RequestRejected);
  if (f.total > f.limit) return refuse(s, 431);
  const bool connect = f.method.data && !strcmp(f.method.data, "CONNECT");
  const bool extended = connect && f.protocol.data;
  if (f.malformed || !f.method.data || (f.protocol.data && !connect) || (!connect && (!f.scheme.data || !f.path.size)) ||
      (extended ? !f.scheme.data || !f.path.size || !f.authority.size : connect && (f.scheme.data || f.path.data)))
    return cancel(s, MessageError);
  const bool session = extended && (!strcmp(f.protocol.data, "webtransport") || !strcmp(f.protocol.data, "webtransport-h3"));
  if (connect && !session) return refuse(s, 501);
  if (f.path.data[0] != '/') return refuse(s, 400);

  int handle = 0;
  if (session) {
    int sessions = 0;
    for (Stream *at = c->streams; at; at = at->next) sessions += partOf(at) && partOf(at)->kind == Kind::Session;
    if (sessions >= SessionsPerConnection) return cancel(s, RequestRejected);
    s->session = sessionArrived(s->stream, handle);
    if (!s->session) return cancel(s, InternalError);
    s->kind = Kind::Session;
  }
  int status = 0;
  s->request = server->hooks.begin(server->hooks.context, c->handle, s->stream->id, c->peer, f, handle, &status);
  if (!s->request) {
    if (Session *refused = takeSession(s)) sessionEnded(refused);
    return status ? refuse(s, status) : cancel(s, MessageError);
  }
  activate(s);
  if (!session) return;
  // A session has no body: the program decides about it now.
  if (server->hooks.complete(s->request, c->handle, s->stream->id)) s->request = nullptr;
  findOrphans(s);
}

void requestEnded(H3Stream *s) {
  if (!s->headersDone) return cancel(s, RequestIncomplete);
  if (!s->request) return;
  if (stateOf(s)->server->hooks.complete(s->request, s->stream->connection->handle, s->stream->id)) s->request = nullptr;
  else cancel(s, MessageError);
}

void responseHeaders(H3Stream *s, const Fields &f, bool last) {
  int status = 0;
  for (size_t i = 0; i < f.status.size; ++i) {
    const char digit = f.status.data[i];
    status = digit < '0' || digit > '9' ? 10000 : status * 10 + (digit - '0');
  }
  if (f.malformed || f.status.size != 3 || status < 100 || status > 999 || status == 101) {
    if (s->session) return endSession(s);
    callGone(s, Http3Error::Other, "the server's answer is not valid HTTP/3");
    return cancel(s, MessageError);
  }
  if (status < 200) {  // another follows
    s->headersDone = false;
    return;
  }
  if (s->session) {
    if (status >= 300 || last) return endSession(s);
    return sessionOpened(s->session);
  }
  if (!s->call) return;
  if (f.total > f.limit) {
    callGone(s, Http3Error::TooLarge, "the response's headers are too large");
    return cancel(s, RequestCancelled);
  }
  s->call->status = status;
  s->call->length = f.length;
  append(s->call->responseHeaders, f.lines.data, f.lines.size);
}

void responseEnded(H3Stream *s) {
  const Http3Call *call = s->call;
  if (!call) return;
  if (!s->headersDone) callGone(s, Http3Error::Connect, "the server closed the request without an answer");
  else if (call->length >= 0 && call->length != int64_t(call->response.size) && strcmp(call->method, "HEAD") && call->status != 304)
    callGone(s, Http3Error::Other, "the server sent less or more than its Content-Length");
  else callGone(s, Http3Error::None, "");
}

void messageHeaders(H3Stream *s, bool last) {
  const bool server = stateOf(s)->server != nullptr;
  Fields f;
  f.response = !server;
  f.extended = server && !s->headersDone;
  if (!server) f.limit = MaxResponseHeader;
  const bool decoded = qpackDecode(reinterpret_cast<uint8_t *>(s->block.data), s->block.size, collectField, &f);
  freeBuffer(s->block);
  if (!decoded) {
    fail(s, DecompressionFailed, "header compression went wrong");
  } else if (!s->headersDone) {
    s->headersDone = true;
    if (server) requestHeaders(s, f);
    else responseHeaders(s, f, last);
  } else if (f.method.data || f.status.data || f.path.data || f.scheme.data || f.authority.data || f.malformed) {
    // Trailers have no pseudo-headers.
    if (s->session) endSession(s);
    callGone(s, Http3Error::Other, "the server's answer is not valid HTTP/3");
    cancel(s, MessageError);
  } else {
    s->trailersDone = true;
  }
  freeFields(f);
}

void messageData(H3Stream *s, const uint8_t *data, size_t size) {
  if (s->kind == Kind::Session) return readCapsules(s, data, size);
  if (s->request) {
    if (const int status = stateOf(s)->server->hooks.body(s->request, data, size)) refuse(s, status);
    return;
  }
  if (Http3Call *call = s->call) {
    const bool large = int64_t(call->response.size + size) > call->maxSize;
    if (!large && append(call->response, data, size)) return;
    callGone(s, large ? Http3Error::TooLarge : Http3Error::Other,
             large ? "the response is larger than the request's MaxSize" : "out of memory for the response");
    cancel(s, RequestCancelled);
  }
}

// ----------------------------------------------------------------- control --

void readSettings(H3Stream *s) {
  H3 *h = stateOf(s);
  const uint8_t *p = reinterpret_cast<uint8_t *>(s->block.data), *end = p + s->block.size;
  bool connect = false, sessions = false;
  uint64_t seen[64];
  int count = 0;
  while (p < end) {
    uint64_t id, value;
    if (!readVarint(p, end, id) || !readVarint(p, end, value)) return fail(s, FrameError, "a SETTINGS frame is cut short");
    bool bad = id == 0 || (id >= 2 && id <= 5);  // HTTP/2's
    for (int i = 0; i < count; ++i) bad = bad || seen[i] == id;
    if (count < 64) seen[count++] = id;
    if (bad || ((id == ConnectProtocol || id == DatagramSetting) && value > 1))
      return fail(s, SettingsError, "the other side's settings are not valid");
    if (id == ConnectProtocol) connect = value != 0;
    if ((id == WebTransportDraft02 || id == WebTransportDraft07 || id == WebTransportDraft13) && value) sessions = true;
  }
  h->settings = true;
  h->sessions = connect && sessions;
  if (h->session && h->connection->phase == Phase::Open) connectSession(h);
}

// ------------------------------------------------------------------ frames --

// Whether the frame may come now. The connection is over otherwise.
bool frameAllowed(H3Stream *s) {
  const uint64_t f = s->frame.type;
  const H3 *h = stateOf(s);
  bool allowed = f != 2 && f != 6 && f != 8 && f != 9;  // HTTP/2's
  if (s->kind == Kind::Control) {
    if (!h->settings && f != Settings) {
      fail(s, MissingSettings, "the other side's settings do not come first");
      return false;
    }
    allowed = allowed && f != Data && f != Headers && f != PushPromise && !(f == Settings && h->settings) && !(f == MaxPushId && !h->server);
  } else {
    allowed = allowed && f != CancelPush && f != Settings && f != GoAway && f != MaxPushId && f != PushPromise;
    if (f == Data) allowed = allowed && s->headersDone && !s->trailersDone;
    if (f == Headers) allowed = allowed && !s->trailersDone;
  }
  if (!allowed) fail(s, FrameUnexpected, "the other side sent a frame out of place");
  return allowed;
}

// Frames that are read once they are whole. DATA is read as it comes, and
// those of unknown types are skipped.
bool wantsWhole(const H3Stream *s) {
  const uint64_t f = s->frame.type;
  return s->kind == Kind::Control ? f == Settings || f == GoAway : f == Headers;
}

void frameTooLarge(H3Stream *s) {
  if (s->kind == Kind::Control) return fail(s, ExcessiveLoad, "a control frame is too large");
  if (s->kind == Kind::Request && !s->headersDone) return refuse(s, 431);
  if (s->session) return endSession(s);
  callGone(s, Http3Error::TooLarge, "the response's headers are too large");
  cancel(s, ExcessiveLoad);
}

void frameDone(H3Stream *s, bool last) {
  if (!wantsWhole(s)) return;
  if (s->kind != Kind::Control) return messageHeaders(s, last);
  if (s->frame.type == Settings) readSettings(s);
  else stateOf(s)->leaving = true;  // GOAWAY: no new requests over this connection
  freeBuffer(s->block);
}

void readFrames(H3Stream *s, const uint8_t *p, size_t size, bool end) {
  const uint8_t *const stop = p + size;
  const Connection *c = s->stream->connection;
  Parcel &f = s->frame;
  while (p < stop) {
    if (!f.typed) {
      if (!(f.typed = f.number.read(p, stop, f.type))) break;
      if (!frameAllowed(s)) return;
    }
    if (!f.sized) {
      if (!(f.sized = f.number.read(p, stop, f.left))) break;
      const size_t limit = s->kind == Kind::Control ? MaxControlFrame : stateOf(s)->server ? 2 * MaxHeader : MaxResponseHeader;
      if (wantsWhole(s) && f.left > limit) return frameTooLarge(s);
    }
    const size_t part = f.left < size_t(stop - p) ? size_t(f.left) : size_t(stop - p);
    f.left -= part;
    if (wantsWhole(s)) append(s->block, p, part);
    else if (part && s->kind != Kind::Control && f.type == Data) messageData(s, p, part);
    p += part;
    if (!f.left) {
      f.typed = f.sized = false;
      if (s->kind != Kind::Ignored) frameDone(s, end && p == stop);
    }
    if (c->ending || s->kind == Kind::Ignored) return;
  }
  if (!end) return;
  s->ended = true;
  if (s->kind == Kind::Control) return fail(s, ClosedCriticalStream, "the other side closed its control stream");
  if (f.typed || f.number.size) return fail(s, FrameError, "a frame is cut short");
  if (s->kind == Kind::Session) endSession(s);
  else if (s->kind == Kind::Request) requestEnded(s);
  else responseEnded(s);
}

// The first bytes of a stream the peer opened say what it is for. False
// until they are here, or when the connection ends over them.
bool readType(H3Stream *s, const uint8_t *&p, const uint8_t *stop) {
  const bool both = s->stream->bidirectional();
  H3 *h = stateOf(s);
  Parcel &f = s->frame;
  if (!f.typed && !(f.typed = f.number.read(p, stop, f.type))) return false;
  if (f.type == (both ? uint64_t(SessionSignal) : uint64_t(SessionType))) {
    uint64_t id;
    if (!f.number.read(p, stop, id)) return false;
    f.typed = false;
    sessionStreamOpened(s, id);
    return true;
  }
  if (both) {
    if (!h->server) {
      fail(s, StreamCreationError, "the server opened a stream for a request");
      return false;
    }
    s->kind = Kind::Request;  // and this is its first frame's type
    return frameAllowed(s);
  }
  f.typed = false;
  switch (f.type) {
  case ControlType:
    for (Stream *at = s->stream->connection->streams; at; at = at->next)
      if (partOf(at) && partOf(at)->kind == Kind::Control) {
        fail(s, StreamCreationError, "the other side opened two control streams");
        return false;
      }
    s->kind = Kind::Control;
    return true;
  case EncoderType:
  case DecoderType: {
    bool &seen = f.type == EncoderType ? h->encoder : h->decoder;
    if (seen) {
      fail(s, StreamCreationError, "the other side opened two QPACK streams");
      return false;
    }
    seen = true;
    s->kind = Kind::Coder;
    return true;
  }
  case PushType:
    fail(s, h->server ? StreamCreationError : IdError, "the other side pushed something nobody asked for");
    return false;
  default:
    rejectStream(s, StreamCreationError);
    return true;
  }
}

void openControl(H3 *h) {
  Stream *s = connectionStream(h->connection, false);
  if (!s || !adopt(s, Kind::OurControl)) return connectionClose(h->connection, StreamCreationError, "the other side allows no control stream");
  Buffer settings;
  auto set = [&](uint64_t id, uint64_t value) {
    appendVarint(settings, id);
    appendVarint(settings, value);
  };
  set(MaxFieldSection, h->server ? MaxHeader : MaxResponseHeader);
  if (h->server) set(ConnectProtocol, 1);
  set(DatagramSetting, 1);
  set(DatagramDraft04, 1);
  set(WebTransportDraft02, 1);
  set(WebTransportDraft07, SessionsPerConnection);
  const uint8_t type = ControlType;
  streamSend(s, &type, 1);
  sendFrame(s, Settings, settings.data, settings.size);
  freeBuffer(settings);
}

} // namespace

size_t writeVarint(uint8_t *out, uint64_t value) {
  const int power = value < 64 ? 0 : value < 16384 ? 1 : value < 1u << 30 ? 2 : 3;
  const size_t size = size_t(1) << power;
  for (size_t i = size; i--; value >>= 8) out[i] = uint8_t(value);
  out[0] |= uint8_t(power << 6);
  return size;
}

void appendVarint(Buffer &out, uint64_t value) {
  uint8_t bytes[MaxVarint];
  append(out, bytes, writeVarint(bytes, value));
}

// --------------------------------------------------- what the engine tells --

void h3Opened(Connection *c) {
  H3 *h = stateOf(c);
  if (!h) return connectionClose(c, InternalError, "out of memory");
  openControl(h);
  if (h->session && h->settings) connectSession(h);
}

void h3StreamOpened(Stream *stream) {
  if (!stateOf(stream->connection) || !adopt(stream, Kind::New)) connectionClose(stream->connection, InternalError, "out of memory");
}

void h3StreamData(Stream *stream, const uint8_t *data, size_t size, bool end) {
  H3Stream *s = partOf(stream);
  if (!s) return;
  const uint8_t *p = data, *const stop = data + size;
  if (s->kind == Kind::New && !readType(s, p, stop)) {
    if (end && !stream->connection->ending) {
      s->ended = true;
      if (stream->bidirectional() && (s->frame.number.size || s->frame.typed)) fail(s, FrameError, "a frame is cut short");
      else if (stream->bidirectional()) cancel(s, RequestIncomplete);
    }
    return streamConsumed(stream, size);
  }
  const size_t rest = size_t(stop - p);
  switch (s->kind) {
  case Kind::SessionStream:  // the program's reading makes room for more
    s->ended = s->ended || end;
    streamConsumed(stream, size - rest);
    return sessionStreamData(s->owner, p, rest, end);
  case Kind::Orphan:
    s->ended = s->ended || end;
    append(s->block, p, rest);
    return streamConsumed(stream, size - rest);
  case Kind::Coder:
    // Without a dynamic table all it may say is that our table has no room,
    // and that it skipped streams.
    if (end) fail(s, ClosedCriticalStream, "the other side closed a QPACK stream");
    break;
  case Kind::Control:
  case Kind::Request:
  case Kind::Response:
  case Kind::Session:
    readFrames(s, p, rest, end);
    break;
  default:
    break;
  }
  s->ended = s->ended || end;
  streamConsumed(stream, size);
}

void h3StreamReset(Stream *stream, uint64_t code) {
  H3Stream *s = partOf(stream);
  if (!s) return;
  s->ended = true;
  switch (s->kind) {
  case Kind::Control:
  case Kind::Coder:
    return fail(s, ClosedCriticalStream, "the other side closed its control stream");
  case Kind::New:
  case Kind::Request:
    if (calm(s) && stream->bidirectional()) cancel(s, RequestCancelled);
    return;
  case Kind::Response:
    if (s->call && (code == RequestRejected || code == VersionFallback)) s->call->unsent = true;
    callGone(s, Http3Error::Connect, "the server gave up the request");
    return cancel(s, RequestCancelled);
  case Kind::Session:
    return endSession(s);
  case Kind::SessionStream:
    return sessionStreamReset(s->owner);
  case Kind::Orphan:
    return rejectOrphan(s);
  case Kind::OurControl:
  case Kind::Ignored:
    return;
  }
}

void h3StreamStopped(Stream *stream, uint64_t) {
  H3Stream *s = partOf(stream);
  if (!s) return;
  if (s->kind == Kind::SessionStream) sessionStreamStopped(s->owner);
  else if (s->kind == Kind::Session) endSession(s);
  else if (s->kind == Kind::OurControl) fail(s, ClosedCriticalStream, "the other side refused our control stream");
  else if (s->kind == Kind::Request && calm(s)) cancel(s, RequestCancelled);
}

void h3StreamSent(Stream *stream) {
  if (stream->connection->listener && !stream->waiting()) engineChanged.wakeAll();  // http3Stop waits for this
}

void h3StreamClosed(Stream *stream) {
  H3Stream *s = partOf(stream);
  if (!s) return;
  abandon(s);
  if (Session *session = takeSession(s)) {
    sessionEnded(session);
    if (!stateOf(s)->server) fail(s, NoError, "the server ended the session");
  }
  if (s->owner) sessionStreamClosed(s->owner);
  if (s->kind == Kind::Orphan) stateOf(s)->orphans--;
  callGone(s, Http3Error::Connect, "the connection to the server was lost");
  deactivate(s);
  freeBuffer(s->block);
  stream->state = nullptr;
  unmake(s);
}

void h3StreamsAllowed(Connection *c) {
  if (c->phase != Phase::Open) return;
  engineChanged.wakeAll();  // a call may wait for it
  for (Stream *s = c->streams; s; s = s->next)
    if (partOf(s) && partOf(s)->session) sessionRoom(partOf(s)->session);
}

void h3Datagram(Connection *c, const uint8_t *data, size_t size) {
  const uint8_t *p = data, *const end = data + size;
  uint64_t quarter;
  if (!readVarint(p, end, quarter)) return connectionClose(c, DatagramError, "a datagram of no stream");
  H3 *h = stateOf(c);
  if (!h) return;
  if (!h->latest || uint64_t(h->latest->stream->id) != quarter * 4) {
    H3Stream *found = sessionOf(c, quarter * 4);
    if (!found) return;  // gone, or not here yet
    h->latest = found;
  }
  sessionDatagram(h->latest->session, p, size_t(end - p));
}

void h3Closed(Connection *c) {
  H3 *h = static_cast<H3 *>(c->state);
  if (!h) return;
  if (h->session) sessionEnded(h->session);
  for (Http3Call *call = h->calls; call; call = call->next)
    callOver(call, c->untrusted ? Http3Error::Certificate : Http3Error::Connect, c->reason);
  freeBuffer(h->authority);
  freeBuffer(h->path);
  c->state = nullptr;
  unmake(h);
}

void h3Tick(Connection *c, uint64_t time) {
  const H3 *h = static_cast<H3 *>(c->state);
  if (!h || !h->server) return;
  const uint64_t limit = h->server->requestTimeout;
  for (Stream *at = c->streams; at; at = at->next) {
    H3Stream *s = partOf(at);
    if (!s) continue;
    if (s->kind == Kind::Orphan && time > s->since + OrphanTime) rejectOrphan(s);
    if (!at->bidirectional()) continue;
    const bool request = s->kind == Kind::New || s->kind == Kind::Request;
    if (request && !s->ended && time > s->since + limit) refuse(s, 408);
    else if ((request || s->kind == Kind::Ignored) && at->waiting() && !at->shut && time > at->moved + limit)
      streamReset(at, RequestCancelled);  // the client does not read its answer
  }
}

// ---------------------------------------------------- what sessions ask for --

Connection *sessionConnect(const Target &target, const char *authority, const char *path, Session *session) {
  Connection *c = connectionOpen(target);
  if (!c) return nullptr;
  H3 *h = stateOf(c);
  if (!h || !appendText(h->authority, authority) || !appendText(h->path, path)) {
    connectionClose(c, NoError, "out of memory");
    return nullptr;
  }
  h->session = session;
  return c;
}

void sessionGiveUp(Connection *c) {
  if (H3 *h = static_cast<H3 *>(c->state)) h->session = nullptr;
  connectionClose(c, NoError, "the session was closed");
  connectionFlush(c);
}

void sessionAccept(Stream *stream) {
  Buffer block;
  qpackBegin(block);
  qpackStatus(block, 200);
  qpackField(block, "sec-webtransport-http3-draft", "draft02");
  sendFrame(stream, Headers, block.data, block.size);
  freeBuffer(block);
}

void sessionClose(Stream *stream) {
  H3Stream *s = partOf(stream);
  Connection *c = stream->connection;
  takeSession(s);
  s->kind = Kind::Ignored;
  deactivate(s);
  Buffer capsule;
  appendVarint(capsule, CloseSession);
  appendVarint(capsule, 4);
  append(capsule, "\0\0\0\0", 4);  // the program's error code: 0
  sendFrame(stream, Data, capsule.data, capsule.size);
  freeBuffer(capsule);
  streamFinish(stream);
  if (stateOf(s)->server) return;
  // Both go out now, so a program may end right after closing its session.
  connectionFlush(c);
  connectionClose(c, NoError, "the session was closed");
  connectionFlush(c);
}

Stream *sessionOpen(Stream *session, bool bidirectional, SessionStream *owner) {
  Stream *stream = connectionStream(session->connection, bidirectional);
  if (!stream) return nullptr;
  H3Stream *s = adopt(stream, Kind::SessionStream);
  if (!s) {
    streamReset(stream, InternalError);
    return nullptr;
  }
  s->owner = owner;
  uint8_t head[2 * MaxVarint];
  size_t n = writeVarint(head, bidirectional ? uint64_t(SessionSignal) : uint64_t(SessionType));
  n += writeVarint(head + n, uint64_t(session->id));
  streamSend(stream, head, n);
  return stream;
}

void sessionStreamForget(Stream *stream) {
  H3Stream *s = partOf(stream);
  s->owner = nullptr;
  s->kind = Kind::Ignored;
}

// ----------------------------------------------------- what a server asks for --

namespace {

TlsContext *loadContext(const char *certificate, const char *key, char *message, size_t messageSize) {
  Credentials *credentials = credentialsLoad(certificate, key, message, messageSize);
  if (!credentials) return nullptr;
  TlsContext *tls = tlsServerContext(credentials);
  if (!tls) snprintf(message, messageSize, "out of memory");
  return tls;
}

bool stillOpen(const Connection *c, const Http3Server *server) {
  return c->listener == server->listener && c->phase == Phase::Open && !c->ending;
}

} // namespace

Http3Server *http3Start(const void *address, int addressSize, const char *certificate, const char *key, const Http3Hooks &hooks, char *message,
                        size_t messageSize) {
  headerCodingPrepare();
  if (!engineStart(message, messageSize)) return nullptr;
  TlsContext *tls = loadContext(certificate, key, message, messageSize);
  if (!tls) return nullptr;
  Address at;
  memcpy(&at.any, address, size_t(addressSize));
  at.size = socklen_t(addressSize);
  Locked locked;
  Listener *listener = listenerOpen(at, tls);
  Http3Server *server = listener ? make<Http3Server>() : nullptr;
  if (!server) {
    snprintf(message, messageSize, "could not listen on the UDP port");
    if (listener) listenerClose(listener, NoError);
    return nullptr;
  }
  server->listener = listener;
  server->hooks = hooks;
  listener->owner = server;
  return server;
}

bool http3Certificate(Http3Server *server, const char *certificate, const char *key, char *message, size_t messageSize) {
  TlsContext *tls = loadContext(certificate, key, message, messageSize);
  if (!tls) return false;
  Locked locked;
  listenerCertificate(server->listener, tls);
  return true;
}

void http3CertificateHash(Http3Server *server, char (&hash)[65]) {
  Locked locked;
  for (int i = 0; i < 32; ++i) snprintf(hash + i * 2, 3, "%02x", server->listener->tls->credentials->fingerprint[i]);
}

void http3Timeouts(Http3Server *server, uint64_t requestMs, uint64_t idleMs) {
  Locked locked;
  server->requestTimeout = requestMs * Millisecond;
  server->listener->idle = idleMs * Millisecond;
}

void http3Reply(int connection, int64_t stream, int status, const Buffer &headers, const Buffer &type, Buffer &body, bool isHead) {
  Locked locked;
  Connection *c = connectionFind(connection);
  if (!c || c->ending || c->phase == Phase::Closing) return;
  for (Stream *at = c->streams; at; at = at->next) {
    if (at->id != stream) continue;
    H3Stream *s = partOf(at);
    if (!s) return;
    if (s->kind == Kind::Session && s->session && sessionRefuse(s->session)) {
      takeSession(s);
      if (!s->ended) streamStop(at, NoError);
      s->ended = true;
      s->kind = Kind::Request;
      if (status < 300) status = 403;  // a client would take it for a session
    }
    if (s->kind == Kind::Request) respond(at, status, headers, type.data, type.size, body, isHead);
    return;
  }
}

void http3Stop(Http3Server *server) {
  Locked locked;
  server->stopping = true;
  for (Connection *c = connectionFirst(); c; c = c->next) {
    if (!stillOpen(c, server)) continue;
    // GOAWAY: what is here is answered, later requests are not.
    uint64_t next = 0;
    for (Stream *s = c->streams; s; s = s->next)
      if (s->bidirectional() && s->fromClient() && uint64_t(s->id) >= next) next = uint64_t(s->id) + 4;
    uint8_t id[MaxVarint];
    const size_t size = writeVarint(id, next);
    for (Stream *s = c->streams; s; s = s->next)
      if (partOf(s) && partOf(s)->kind == Kind::OurControl) sendFrame(s, GoAway, id, size);
  }
  for (const uint64_t until = now() + 2 * Second;;) {
    bool sending = false;
    for (Connection *c = connectionFirst(); c; c = c->next)
      for (Stream *s = stillOpen(c, server) ? c->streams : nullptr; s; s = s->next)
        sending = sending || (s->finish && s->waiting() && !s->shut && partOf(s) && partOf(s)->kind == Kind::Request);
    const uint64_t time = now();
    if (!sending || time >= until) break;
    engineChanged.waitFor(engineMutex, uint32_t((until - time) / Millisecond) + 1);
  }
  listenerClose(server->listener, NoError);
  unmake(server);
}

// ----------------------------------------------------- what a client asks for --

namespace {

Connection *pooledConnection(const Http3Call &call) {
  const char *trusted = call.trust ? call.trust : "";
  for (Connection *c = connectionFirst(); c; c = c->next) {
    const H3 *h = static_cast<H3 *>(c->state);
    if (!c->listener && h && h->pooled && !h->leaving && !c->ending && c->phase != Phase::Closing && c->target->port == call.port &&
        !strcmp(c->target->host, call.host) && !strcmp(c->target->trusted, trusted))
      return c;
  }
  Target target;
  if (strlen(call.host) >= sizeof target.host || strlen(trusted) >= sizeof target.trusted) return nullptr;
  memcpy(target.host, call.host, strlen(call.host) + 1);
  memcpy(target.trusted, trusted, strlen(trusted) + 1);
  target.port = call.port;
  target.trust = call.trust ? Trust::File : Trust::System;
  Connection *c = connectionOpen(target);
  if (H3 *h = c ? stateOf(c) : nullptr) h->pooled = true;
  return c;
}

void startCall(Http3Call &call, H3Stream *s) {
  s->call = &call;
  call.stream = s;
  call.unsent = false;
  activate(s);
  Buffer block;
  qpackBegin(block);
  qpackField(block, ":method", call.method);
  qpackField(block, ":scheme", "https");
  qpackField(block, ":authority", call.authority);
  qpackField(block, ":path", call.path);
  if (call.body.size || !strcmp(call.method, "POST") || !strcmp(call.method, "PUT") || !strcmp(call.method, "PATCH"))
    addLength(block, call.body.size);
  encodeLines(block, call.headers);
  sendFrame(s->stream, Headers, block.data, block.size);
  freeBuffer(block);
  if (call.body.size) sendFrame(s->stream, Data, call.body.data, call.body.size);
  streamFinish(s->stream);
}

} // namespace

void http3Fetch(Http3Call &call) {
  headerCodingPrepare();
  call.unsent = true;
  if (!engineStart(call.message, sizeof call.message)) {
    call.error = Http3Error::Other;
    return;
  }
  Locked locked;
  const uint64_t start = now();
  const uint64_t connectUntil = start + uint64_t(call.connectMs) * Millisecond, until = start + uint64_t(call.timeoutMs) * Millisecond;
  Connection *c = pooledConnection(call);
  H3 *h = c ? stateOf(c) : nullptr;
  if (!h) return callOver(&call, Http3Error::Other, "the connection could not be made");
  const int handle = c->handle;
  call.next = h->calls;
  h->calls = &call;
  // While the call is not done its connection exists: h3Closed ends it.
  while (!call.done) {
    const uint64_t time = now();
    const bool open = c->phase == Phase::Open;
    if (call.canceled) {
      callOver(&call, Http3Error::Canceled, "the request was canceled");
    } else if (time >= until) {
      callOver(&call, Http3Error::Timeout, "the request took longer than its timeout");
    } else if (!open && time >= connectUntil) {
      callOver(&call, Http3Error::Timeout, "the server did not answer");
    } else if (open && call.unsent && h->leaving) {
      callOver(&call, Http3Error::Connect, "the server is closing its connections");
    } else {
      // Null while the server allows no more streams, or none any more.
      Stream *stream = open && call.unsent ? connectionStream(c, true) : nullptr;
      if (stream) {
        H3Stream *s = adopt(stream, Kind::Response);
        if (s) startCall(call, s);
        else callOver(&call, Http3Error::Other, "out of memory");
        continue;
      }
      const uint64_t next = !open && connectUntil < until ? connectUntil : until;
      engineChanged.waitFor(engineMutex, uint32_t((next - time) / Millisecond) + 1);
    }
  }
  if (H3Stream *s = static_cast<H3Stream *>(call.stream)) {  // it ends before its stream does
    s->call = nullptr;
    call.stream = nullptr;
    cancel(s, RequestCancelled);
  }
  c = connectionFind(handle);
  h = c ? static_cast<H3 *>(c->state) : nullptr;
  for (Http3Call **at = h ? &h->calls : nullptr; at && *at; at = &(*at)->next)
    if (*at == &call) {
      *at = call.next;
      break;
    }
}

bool http3Prepare(const char *host, int port, const char *trust) {
  headerCodingPrepare();
  Http3Call call;
  if (!engineStart(call.message, sizeof call.message)) return false;
  call.host = host;
  call.port = port;
  call.trust = trust;
  Locked locked;
  const Connection *c = pooledConnection(call);
  return c && c->phase == Phase::Open;
}

void http3Cancel(Http3Call &call) {
  Locked locked;
  call.canceled = true;
  engineChanged.wakeAll();
}

void http3FreeCall(Http3Call &call) {
  freeBuffer(call.responseHeaders);
  freeBuffer(call.response);
}

} // namespace duck_quic
