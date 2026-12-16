// What Http3.cpp and WebTransport.cpp share. All of it is called under the
// engine's lock.
#pragma once
#include "Http3.h"
#include "Quic.h"

namespace duck_quic {

struct Session;        // a WebTransport session, as the program has it
struct SessionStream;  // one of its streams

// Error codes of HTTP/3 (RFC 9114, 8.1) and WebTransport.
enum Code : uint64_t {
  NoError = 0x100,
  ProtocolError = 0x101,
  InternalError = 0x102,
  StreamCreationError = 0x103,
  ClosedCriticalStream = 0x104,
  FrameUnexpected = 0x105,
  FrameError = 0x106,
  ExcessiveLoad = 0x107,
  IdError = 0x108,
  SettingsError = 0x109,
  MissingSettings = 0x10A,
  RequestRejected = 0x10B,
  RequestCancelled = 0x10C,
  RequestIncomplete = 0x10D,
  MessageError = 0x10E,
  DecompressionFailed = 0x200,
  SessionGone = 0x170D7B68,
  StreamRejected = 0x3994BD84,
  ApplicationError0 = 0x52E4A40FA8DB,  // a stream's reset with the program's code 0
};

constexpr size_t MaxVarint = 8;
size_t writeVarint(uint8_t *out, uint64_t value);
void appendVarint(Buffer &out, uint64_t value);

// --------------------------------------- what Http3.cpp does for sessions --

// Connects to a server for one session. Null when that cannot start.
Connection *sessionConnect(const Target &target, const char *authority, const char *path, Session *session);
// Ends the connection before the session has its stream.
void sessionGiveUp(Connection *connection);
// The server takes the session on `stream`.
void sessionAccept(Stream *stream);
// Ends the session on `stream`: with a goodbye, and for a client its
// connection too.
void sessionClose(Stream *stream);
// A new stream of the session on `session`; null at the peer's limit.
Stream *sessionOpen(Stream *session, bool bidirectional, SessionStream *owner);
// The session's stream has no owner any more: what arrives on it is dropped.
void sessionStreamForget(Stream *stream);

// ------------------------------------- what WebTransport.cpp is told --

// A client asks for a session. Gives it a handle for the request. Null when
// out of memory.
Session *sessionArrived(Stream *stream, int &handle);
// The program refused it, and it is gone. False when it was accepted.
bool sessionRefuse(Session *session);
void sessionStarted(Session *session, Stream *stream);  // a client's was asked for
void sessionOpened(Session *session);
void sessionEnded(Session *session);  // it has no stream or connection from now on
void sessionDatagram(Session *session, const uint8_t *data, size_t size);
void sessionRoom(Session *session);  // the peer allows more streams
// The peer opened a stream. Null when there is no memory for it.
SessionStream *sessionStreamArrived(Session *session, Stream *stream);
// Once the program read `size` bytes, streamConsumed makes room for more.
void sessionStreamData(SessionStream *owner, const uint8_t *data, size_t size, bool end);
void sessionStreamReset(SessionStream *owner);    // no more will arrive
void sessionStreamStopped(SessionStream *owner);  // nothing we send is wanted
void sessionStreamClosed(SessionStream *owner);   // the stream is gone

} // namespace duck_quic
