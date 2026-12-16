// The QUIC engine under HTTP/3 and WebTransport: one thread for every
// connection of the process, servers' and clients', over ngtcp2.
//
// One lock, the engine's, guards everything here. Whoever holds it may call
// the functions below: the engine's thread, which also does all receiving,
// timing and sending, and the program's threads, whose calls only queue work
// and wake it. The engine holds the lock while it calls the h3... functions,
// so those must not wait for anything.
#pragma once
#include "System.h"
#include "Tls.h"

namespace duck_quic {

extern Mutex engineMutex;
// Signalled when something a thread may wait for changes: a connection opens
// or ends, a request finishes, or stream data arrives or is sent.
extern Condition engineChanged;

struct Locked {
  Locked() { engineMutex.enter(); }
  ~Locked() { engineMutex.leave(); }
  Locked(const Locked &) = delete;
};

// Starts the engine's thread if it is not running, with the lock not held.
// False with the reason in `message`.
bool engineStart(char *message, size_t messageSize);

// --------------------------------------------------------------- handles --

// Numbers for objects the program holds on to, which stay safe to use after
// the object is gone: they just find nothing.
struct Handles {
  struct Slot {
    void *object;
    uint32_t generation;
    int nextFree;
  };
  Slot *slots = nullptr;
  int count = 0, room = 0, firstFree = -1;
  int add(void *object);  // 0 when out of memory
  void remove(int handle);
  void *find(int handle) const;
};

// --------------------------------------------------------------- streams --

struct Connection;

struct Chunk {
  Chunk *next;
  char *data;
  size_t size, capacity;
};

struct Stream {
  Connection *connection = nullptr;
  int64_t id = -1;
  Stream *previous = nullptr, *next = nullptr;

  // Bytes to send, kept until the peer has them.
  Chunk *first = nullptr, *last = nullptr;
  Chunk *sending = nullptr;  // where the next byte to send is
  size_t sendingAt = 0;
  uint64_t firstOffset = 0;  // of `first`, in the stream
  uint64_t queued = 0, sent = 0, acknowledged = 0;
  bool finish = false, finishSent = false;  // the end of what we send
  bool shut = false;                        // reset, or no longer wanted: nothing more is sent
  bool ready = false;                       // in the connection's list of streams to send from
  Stream *nextReady = nullptr;
  uint64_t moved = 0;  // when sending last got further, or started

  void *state = nullptr;  // Http3.cpp's

  bool bidirectional() const { return !(id & 2); }
  bool fromClient() const { return !(id & 1); }
  uint64_t waiting() const { return queued - acknowledged; }
};

// Copies `size` bytes to send. False when out of memory.
bool streamSend(Stream *stream, const void *data, size_t size);
// The same without a copy: takes the buffer's memory.
bool streamSendBuffer(Stream *stream, Buffer &data);
void streamFinish(Stream *stream);
void streamReset(Stream *stream, uint64_t code);  // what we send
void streamStop(Stream *stream, uint64_t code);   // what the peer sends
// The peer may send `size` bytes more, for as many that were dealt with.
void streamConsumed(Stream *stream, size_t size);

// ----------------------------------------------------------- connections --

struct Datagram {
  Datagram *next;
  size_t size;
  uint8_t data[1];
};

struct DatagramQueue {
  Datagram *first = nullptr, *last = nullptr;
  int count = 0;
};
// The head and the body become one datagram. False when out of memory.
bool datagramAdd(DatagramQueue &queue, const void *head, size_t headSize, const void *body, size_t bodySize);
Datagram *datagramTake(DatagramQueue &queue);  // to free()
void datagramClear(DatagramQueue &queue);

// How a client reaches its server.
struct Target {
  char host[256] = "";
  int port = 0;
  Trust trust = Trust::System;
  char trusted[1024] = "";  // Trust::File
  uint8_t fingerprint[32] = {};
  uint64_t idle = 30 * Second;
};

enum class Phase : uint8_t { Resolving, Handshake, Trusting, Open, Closing };

struct Listener;
struct ConnectionId;

struct Connection {
  int handle = 0;
  Phase phase = Phase::Resolving;
  ngtcp2_conn *quic = nullptr;
  Tls *tls = nullptr;
  Socket *socket = nullptr;
  Listener *listener = nullptr;  // null for a client's
  Address remote;
  char peer[48] = "";  // the peer's address when it connected
  Connection *previous = nullptr, *next = nullptr;
  ConnectionId *ids = nullptr;
  Stream *streams = nullptr;
  Stream *firstReady = nullptr, *lastReady = nullptr;
  DatagramQueue datagrams;  // to send

  bool dirty = false;  // in the list of connections to send from
  Connection *nextDirty = nullptr;
  uint64_t deadline = Never;
  int timer = -1;  // its place among the engine's timers
  bool handshaking = false;

  bool ending = false;  // to close, for `error`, once the engine gets to it
  bool silent = false;  // without telling the peer: it is gone, or said so itself
  ngtcp2_ccerr error = {};
  char reason[160] = "";
  Buffer farewell;  // CONNECTION_CLOSE, sent again to a peer that missed it
  int farewells = 0;

  // A client's.
  Target *target = nullptr;
  Address addresses[8];
  int addressCount = 0, addressAt = 0;
  bool heard = false;  // the server sent something
  uint64_t attemptUntil = Never;
  bool confirmed = false;  // the handshake is complete
  bool untrusted = false;  // it ended because of the server's certificate

  void *state = nullptr;  // Http3.cpp's
};

Connection *connectionFind(int handle);
// Connects in the background; null when out of memory. Phase::Open once the
// server's certificate is trusted.
Connection *connectionOpen(const Target &target);
// Says goodbye with an HTTP/3 error code; `reason` is for people. The
// connection stays valid until the engine gets to it.
void connectionClose(Connection *connection, uint64_t code, const char *reason);
Stream *connectionStream(Connection *connection, bool bidirectional);  // null at the peer's limit
// The largest datagram that fits a packet now, 0 when the peer takes none.
size_t connectionDatagram(Connection *connection);
void connectionKeepAlive(Connection *connection, bool on);
void connectionWake(Connection *connection);  // there is something to send
// Sends now, on the caller's thread: not from the h3... functions.
void connectionFlush(Connection *connection);

// --------------------------------------------------------------- servers --

struct Listener {
  Socket *socket = nullptr;
  TlsContext *tls = nullptr;
  uint64_t idle = 60 * Second;
  int connections = 0, handshakes = 0;
  bool retry = false;  // always check a client's address first (for tests)
  Listener *next = nullptr;
  void *owner = nullptr;  // Http3.cpp's
};

// Null when the address is taken. Takes the context's reference.
Listener *listenerOpen(const Address &address, TlsContext *tls);
// Later connections use another certificate. Takes the reference.
void listenerCertificate(Listener *listener, TlsContext *tls);
// Ends its connections with the code given.
void listenerClose(Listener *listener, uint64_t code);

Connection *connectionFirst();  // of all; `next` leads to the rest

// -------------------------------------------- what Http3.cpp is told --

void h3Opened(Connection *connection);  // streams can be opened
void h3StreamOpened(Stream *stream);    // by the peer
void h3StreamData(Stream *stream, const uint8_t *data, size_t size, bool end);
void h3StreamReset(Stream *stream, uint64_t code);    // the peer gave up sending
void h3StreamStopped(Stream *stream, uint64_t code);  // the peer does not want what we send
void h3StreamSent(Stream *stream);                    // the peer has more of it
void h3StreamClosed(Stream *stream);                  // both ways; the stream is freed next
void h3StreamsAllowed(Connection *connection);        // the peer allows us more streams
void h3Datagram(Connection *connection, const uint8_t *data, size_t size);
void h3Closed(Connection *connection);  // after its streams; `reason` says why. Freed later
void h3Tick(Connection *connection, uint64_t time);  // twice a second

} // namespace duck_quic
