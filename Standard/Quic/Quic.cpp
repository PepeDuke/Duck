// The QUIC engine (Quic.h) over ngtcp2, which turns packets into streams and
// back but has no sockets, timers or connections table of its own: those are
// here, with the checks that keep a server standing when many strangers
// connect at once.
#include "Quic.h"

#include <stdio.h>
#ifndef _WIN32
#include <arpa/inet.h>
#endif

namespace duck_quic {

Mutex engineMutex;
Condition engineChanged;

namespace {

constexpr size_t OurIdSize = 16;          // connection IDs a server gives out
constexpr int MaxConnections = 1024;      // of one server, as for HTTP/1.1 and HTTP/2
constexpr int HandshakesBeforeRetry = 64; // more pending, and clients must prove their address
constexpr int MaxHandshakes = 512;
constexpr uint64_t HandshakeTime = 10 * Second;
constexpr uint64_t NextAddressTime = 1 * Second;
constexpr uint64_t TickTime = 500 * Millisecond;
constexpr uint64_t StreamWindow = 256 * 1024, ConnectionWindow = 1024 * 1024;
constexpr uint64_t MaxStreams = 100;
constexpr int RepliesPerTick = 512;  // to packets of no connection

bool running = false;
bool asleep = false;
uint8_t secret[32];  // makes Retry tokens and stateless resets recognisable as ours
uint64_t hashSeed;
uint64_t clock = 0;  // when the engine's current round began
uint64_t nextTick = 0;
int replies = 0;  // left until the next tick

Connection *connections = nullptr;
Listener *listeners = nullptr;
Connection *firstDirty = nullptr;
Handles handles;
Packet packet;
uint8_t outgoing[62 * 1024];  // one send, cut into packets by the system

void wakeEngine() {
  if (!asleep) return;
  asleep = false;
  wakeSystem();
}

} // namespace

// --------------------------------------------------------------- handles --

// 20 bits of index, 11 of generation; never 0.
int Handles::add(void *object) {
  if (firstFree < 0) {
    if (count == 1 << 20) return 0;
    if (count == room) {
      const int grown = room ? room * 2 : 64;
      Slot *moved = static_cast<Slot *>(realloc(slots, size_t(grown) * sizeof(Slot)));
      if (!moved) return 0;
      slots = moved;
      room = grown;
    }
    slots[count] = {nullptr, 0, -1};
    firstFree = count++;
  }
  const int index = firstFree;
  Slot &slot = slots[index];
  firstFree = slot.nextFree;
  slot.object = object;
  slot.generation = slot.generation % 2047 + 1;
  return int(slot.generation << 20 | uint32_t(index));
}

void *Handles::find(int handle) const {
  const int index = handle & 0xFFFFF;
  if (handle <= 0 || index >= count || slots[index].generation != uint32_t(handle) >> 20) return nullptr;
  return slots[index].object;
}

void Handles::remove(int handle) {
  if (!find(handle)) return;
  Slot &slot = slots[handle & 0xFFFFF];
  slot.object = nullptr;
  slot.nextFree = firstFree;
  firstFree = handle & 0xFFFFF;
}

Connection *connectionFind(int handle) { return static_cast<Connection *>(handles.find(handle)); }
Connection *connectionFirst() { return connections; }

// --------------------------------------------------------- connection IDs --

// A server finds a packet's connection by the ID in it, since a client's
// address may change.
struct ConnectionId {
  ngtcp2_cid id;
  Connection *connection;
  ConnectionId *nextInBucket, *nextOfConnection;
};

namespace {

ConnectionId *buckets[4096];

ConnectionId **bucketOf(const uint8_t *id, size_t size) {
  uint64_t h = hashSeed;
  for (size_t i = 0; i < size; ++i) h = (h ^ id[i]) * 0x100000001B3ull;
  return &buckets[(h ^ h >> 29) % 4096];
}

Connection *findById(const uint8_t *id, size_t size) {
  for (ConnectionId *c = *bucketOf(id, size); c; c = c->nextInBucket)
    if (c->id.datalen == size && !memcmp(c->id.data, id, size)) return c->connection;
  return nullptr;
}

bool addId(Connection *c, const ngtcp2_cid &id) {
  ConnectionId *entry = make<ConnectionId>();
  if (!entry) return false;
  ConnectionId **bucket = bucketOf(id.data, id.datalen);
  *entry = {id, c, *bucket, c->ids};
  *bucket = c->ids = entry;
  return true;
}

void removeId(Connection *c, const ngtcp2_cid &id) {
  for (ConnectionId **at = &c->ids; *at; at = &(*at)->nextOfConnection) {
    ConnectionId *entry = *at;
    if (!ngtcp2_cid_eq(&entry->id, &id)) continue;
    *at = entry->nextOfConnection;
    for (ConnectionId **b = bucketOf(id.data, id.datalen); *b; b = &(*b)->nextInBucket)
      if (*b == entry) {
        *b = entry->nextInBucket;
        break;
      }
    unmake(entry);
    return;
  }
}

// ---------------------------------------------------------------- timers --

// A heap of the connections with a deadline, the earliest first.
Connection **timers = nullptr;
int timerCount = 0, timerRoom = 0;

void placeTimer(Connection *c, int at) {
  timers[at] = c;
  c->timer = at;
}

void settleTimer(Connection *c, int at) {
  while (at && timers[(at - 1) / 2]->deadline > c->deadline) {
    placeTimer(timers[(at - 1) / 2], at);
    at = (at - 1) / 2;
  }
  for (;;) {
    int child = at * 2 + 1;
    if (child + 1 < timerCount && timers[child + 1]->deadline < timers[child]->deadline) child++;
    if (child >= timerCount || timers[child]->deadline >= c->deadline) break;
    placeTimer(timers[child], at);
    at = child;
  }
  placeTimer(c, at);
}

void setDeadline(Connection *c, uint64_t deadline) {
  c->deadline = deadline;
  if (c->timer >= 0) settleTimer(c, c->timer);  // its place was reserved when it was made
}

bool reserveTimer(Connection *c) {
  if (timerCount == timerRoom) {
    const int grown = timerRoom ? timerRoom * 2 : 64;
    Connection **moved = static_cast<Connection **>(realloc(timers, size_t(grown) * sizeof *timers));
    if (!moved) return false;
    timers = moved;
    timerRoom = grown;
  }
  settleTimer(c, timerCount++);
  return true;
}

void releaseTimer(Connection *c) {
  if (c->timer < 0) return;
  const int at = c->timer;
  Connection *moved = timers[--timerCount];
  c->timer = -1;
  if (moved != c) settleTimer(moved, at);
}

// --------------------------------------------------------------- sending --

void dropChunk(Stream *s) {
  Chunk *c = s->first;
  s->first = c->next;
  if (!s->first) s->last = nullptr;
  s->firstOffset += c->size;
  free(c->data);
  free(c);
}

void makeReady(Stream *s) {
  Connection *c = s->connection;
  if (s->ready || s->shut || (s->sent == s->queued && (!s->finish || s->finishSent))) return;
  s->ready = true;
  s->nextReady = nullptr;
  (c->lastReady ? c->lastReady->nextReady : c->firstReady) = s;
  c->lastReady = s;
}

Stream *takeReady(Connection *c) {
  Stream *s = c->firstReady;
  if (!s) return nullptr;
  c->firstReady = s->nextReady;
  if (!c->firstReady) c->lastReady = nullptr;
  s->ready = false;
  return s;
}

void forgetReady(Stream *s) {
  Connection *c = s->connection;
  if (!s->ready) return;
  Stream *before = nullptr;
  for (Stream *at = c->firstReady; at != s; at = at->nextReady) before = at;
  (before ? before->nextReady : c->firstReady) = s->nextReady;
  if (c->lastReady == s) c->lastReady = before;
  s->ready = false;
}

} // namespace

bool streamSendBuffer(Stream *s, Buffer &data) {
  if (s->shut || s->finish || !data.size) {
    freeBuffer(data);
    return !s->shut && !s->finish;
  }
  Chunk *c = static_cast<Chunk *>(malloc(sizeof(Chunk)));
  if (!c) return false;
  *c = {nullptr, data.data, data.size, data.size};
  data = Buffer();
  (s->last ? s->last->next : s->first) = c;
  s->last = c;
  if (!s->sending) {
    s->sending = c;
    s->sendingAt = 0;
  }
  if (s->sent == s->queued) s->moved = now();
  s->queued += c->size;
  makeReady(s);
  connectionWake(s->connection);
  return true;
}

bool streamSend(Stream *s, const void *data, size_t size) {
  if (s->shut || s->finish) return false;
  // Small writes share a chunk. What ngtcp2 may still send again does not
  // move: bytes are only added after it.
  Chunk *last = s->last;
  if (last && last->capacity - last->size >= size) {
    if (!size) return true;
    memcpy(last->data + last->size, data, size);
    if (!s->sending) {
      s->sending = last;
      s->sendingAt = last->size;
    }
    last->size += size;
    if (s->sent == s->queued) s->moved = now();
    s->queued += size;
    makeReady(s);
    connectionWake(s->connection);
    return true;
  }
  Buffer copy;
  const size_t capacity = size < 4096 ? 4096 : size;
  copy.data = static_cast<char *>(malloc(capacity));
  if (!copy.data) return false;
  memcpy(copy.data, data, size);
  copy.size = size;
  if (!streamSendBuffer(s, copy)) {
    freeBuffer(copy);
    return false;
  }
  if (size) s->last->capacity = capacity;
  return true;
}

void streamFinish(Stream *s) {
  if (s->shut || s->finish) return;
  s->finish = true;
  if (s->sent == s->queued) s->moved = now();
  makeReady(s);
  connectionWake(s->connection);
}

void streamReset(Stream *s, uint64_t code) {
  if (s->shut) return;
  s->shut = true;
  forgetReady(s);
  ngtcp2_conn_shutdown_stream_write(s->connection->quic, 0, s->id, code);
  connectionWake(s->connection);
}

void streamStop(Stream *s, uint64_t code) {
  ngtcp2_conn_shutdown_stream_read(s->connection->quic, 0, s->id, code);
  connectionWake(s->connection);
}

void streamConsumed(Stream *s, size_t size) {
  if (!size) return;
  ngtcp2_conn_extend_max_stream_offset(s->connection->quic, s->id, size);
  ngtcp2_conn_extend_max_offset(s->connection->quic, size);
  connectionWake(s->connection);
}

// ------------------------------------------------------------- datagrams --

bool datagramAdd(DatagramQueue &q, const void *head, size_t headSize, const void *body, size_t bodySize) {
  Datagram *d = static_cast<Datagram *>(malloc(sizeof(Datagram) + headSize + bodySize));
  if (!d) return false;
  d->next = nullptr;
  d->size = headSize + bodySize;
  if (headSize) memcpy(d->data, head, headSize);
  if (bodySize) memcpy(d->data + headSize, body, bodySize);
  (q.last ? q.last->next : q.first) = d;
  q.last = d;
  q.count++;
  return true;
}

Datagram *datagramTake(DatagramQueue &q) {
  Datagram *d = q.first;
  if (!d) return nullptr;
  q.first = d->next;
  if (!q.first) q.last = nullptr;
  q.count--;
  return d;
}

void datagramClear(DatagramQueue &q) {
  while (Datagram *d = datagramTake(q)) free(d);
}

size_t connectionDatagram(Connection *c) {
  if (!c->quic || c->phase != Phase::Open) return 0;
  const ngtcp2_transport_params *theirs = ngtcp2_conn_get_remote_transport_params2(c->quic);
  if (!theirs || !theirs->max_datagram_frame_size) return 0;
  // A packet's first byte, its connection ID, up to 4 bytes of number and the
  // tag; then the frame's type and length.
  const size_t around = 1 + ngtcp2_conn_get_dcid2(c->quic)->datalen + 4 + GcmTag + 3;
  size_t most = ngtcp2_conn_get_path_max_tx_udp_payload_size2(c->quic) - around;
  if (theirs->max_datagram_frame_size < most + 3) most = theirs->max_datagram_frame_size > 3 ? size_t(theirs->max_datagram_frame_size - 3) : 0;
  return most;
}

// ----------------------------------------------------------- connections --

void connectionWake(Connection *c) {
  if (!c->dirty) {
    c->dirty = true;
    c->nextDirty = firstDirty;
    firstDirty = c;
  }
  wakeEngine();
}

void connectionClose(Connection *c, uint64_t code, const char *reason) {
  if (c->ending || c->phase == Phase::Closing) return;
  c->ending = true;
  if (!c->reason[0]) snprintf(c->reason, sizeof c->reason, "%s", reason);
  ngtcp2_ccerr_set_application_error(&c->error, code, nullptr, 0);
  connectionWake(c);
}

void connectionKeepAlive(Connection *c, bool on) {
  if (!c->quic) return;
  // Often enough that one lost ping does not let the connection idle out.
  uint64_t idle = c->listener ? c->listener->idle : c->target->idle;
  const ngtcp2_transport_params *theirs = ngtcp2_conn_get_remote_transport_params2(c->quic);
  if (theirs && theirs->max_idle_timeout && theirs->max_idle_timeout < idle) idle = theirs->max_idle_timeout;
  ngtcp2_conn_set_keep_alive_timeout(c->quic, on ? idle / 3 : UINT64_MAX);
  connectionWake(c);
}

namespace {

Stream *addStream(Connection *c, int64_t id) {
  Stream *s = make<Stream>();
  if (!s) return nullptr;
  s->connection = c;
  s->id = id;
  s->moved = now();
  s->next = c->streams;
  if (s->next) s->next->previous = s;
  c->streams = s;
  return s;
}

void freeStream(Stream *s) {
  h3StreamClosed(s);
  forgetReady(s);
  (s->previous ? s->previous->next : s->connection->streams) = s->next;
  if (s->next) s->next->previous = s->previous;
  while (s->first) dropChunk(s);
  unmake(s);
}

} // namespace

Stream *connectionStream(Connection *c, bool bidirectional) {
  if (c->phase == Phase::Closing || c->ending || !c->quic) return nullptr;
  Stream *s = addStream(c, -1);
  if (!s) return nullptr;
  if (bidirectional ? ngtcp2_conn_open_bidi_stream(c->quic, &s->id, s) : ngtcp2_conn_open_uni_stream(c->quic, &s->id, s)) {
    c->streams = s->next;
    if (s->next) s->next->previous = nullptr;
    unmake(s);
    return nullptr;
  }
  return s;
}

namespace {

// Ends the connection as its users see it. The peer is told next, unless
// `silent`.
void endConnection(Connection *c) {
  if (c->phase == Phase::Closing) return;
  c->phase = Phase::Closing;
  if (c->handshaking) {
    c->handshaking = false;
    if (c->listener) c->listener->handshakes--;
  }
  while (c->streams) freeStream(c->streams);
  datagramClear(c->datagrams);
  h3Closed(c);
  engineChanged.wakeAll();
}

// The QUIC part, which a client may have several of, one for each address.
void dropQuic(Connection *c) {
  if (c->quic) ngtcp2_conn_del(c->quic);
  c->quic = nullptr;
  tlsFree(c->tls);
  c->tls = nullptr;
  while (c->ids) removeId(c, ngtcp2_cid(c->ids->id));
  if (!c->listener) {
    socketClose(c->socket);
    c->socket = nullptr;
  }
}

void destroyConnection(Connection *c) {
  endConnection(c);
  dropQuic(c);
  for (Connection **at = &firstDirty; *at; at = &(*at)->nextDirty)
    if (*at == c) {
      *at = c->nextDirty;
      break;
    }
  releaseTimer(c);
  if (c->listener) c->listener->connections--;
  (c->previous ? c->previous->next : connections) = c->next;
  if (c->next) c->next->previous = c->previous;
  handles.remove(c->handle);
  freeBuffer(c->farewell);
  unmake(c->target);
  unmake(c);
}

Connection *newConnection(Listener *listener) {
  Connection *c = make<Connection>();
  if (!c) return nullptr;
  c->handle = handles.add(c);
  if (!c->handle || !reserveTimer(c)) {
    handles.remove(c->handle);
    unmake(c);
    return nullptr;
  }
  ngtcp2_ccerr_default(&c->error);
  c->listener = listener;
  if (listener) listener->connections++;
  c->next = connections;
  if (connections) connections->previous = c;
  connections = c;
  return c;
}

// Why ngtcp2 gave up, as the peer is told and as `reason` says.
void failConnection(Connection *c, int problem) {
  if (c->ending || c->phase == Phase::Closing) return;
  c->ending = true;
  switch (problem) {
  case NGTCP2_ERR_DRAINING: {
    // The peer closed it. Only HTTP/3's own codes mean something to people.
    c->silent = true;
    const ngtcp2_ccerr *said = ngtcp2_conn_get_ccerr2(c->quic);
    const bool crypto = said->type == NGTCP2_CCERR_TYPE_TRANSPORT && said->error_code >= NGTCP2_CRYPTO_ERROR && said->error_code < NGTCP2_CRYPTO_ERROR + 256;
    if (said->type == NGTCP2_CCERR_TYPE_APPLICATION && said->error_code == 0x100) snprintf(c->reason, sizeof c->reason, "the other side closed the connection");
    else if (crypto) snprintf(c->reason, sizeof c->reason, "the other side refused the handshake (TLS alert %d)", int(said->error_code - NGTCP2_CRYPTO_ERROR));
    else snprintf(c->reason, sizeof c->reason, "the other side closed the connection (error 0x%llx)", static_cast<unsigned long long>(said->error_code));
    break;
  }
  case NGTCP2_ERR_IDLE_CLOSE:
    c->silent = true;
    snprintf(c->reason, sizeof c->reason, "the connection was lost");
    break;
  case NGTCP2_ERR_HANDSHAKE_TIMEOUT:
    c->silent = true;
    snprintf(c->reason, sizeof c->reason, "the server did not answer");
    break;
  case NGTCP2_ERR_RETRY:
  case NGTCP2_ERR_DROP_CONN:
  case NGTCP2_ERR_RECV_VERSION_NEGOTIATION:
    c->silent = true;
    snprintf(c->reason, sizeof c->reason, "the server does not support QUIC version 1");
    break;
  case NGTCP2_ERR_CRYPTO: {
    const uint8_t alert = ngtcp2_conn_get_tls_alert2(c->quic);
    ngtcp2_ccerr_set_tls_alert(&c->error, alert, nullptr, 0);
    snprintf(c->reason, sizeof c->reason, "the TLS handshake failed (alert %d)", alert);
    break;
  }
  default:
    ngtcp2_ccerr_set_liberr(&c->error, problem, nullptr, 0);
    snprintf(c->reason, sizeof c->reason, "the connection failed: %s", ngtcp2_strerror(problem));
  }
  connectionWake(c);
}

// ------------------------------------------------------ ngtcp2 callbacks --

Connection *connectionOf(void *user) { return static_cast<Connection *>(user); }

int onStreamOpen(ngtcp2_conn *quic, int64_t id, void *user) {
  Stream *s = addStream(connectionOf(user), id);
  if (!s) return NGTCP2_ERR_CALLBACK_FAILURE;
  ngtcp2_conn_set_stream_user_data(quic, id, s);
  h3StreamOpened(s);
  return 0;
}

int onStreamData(ngtcp2_conn *, uint32_t flags, int64_t, uint64_t, const uint8_t *data, size_t size, void *user, void *stream) {
  if (stream && !connectionOf(user)->ending) h3StreamData(static_cast<Stream *>(stream), data, size, flags & NGTCP2_STREAM_DATA_FLAG_FIN);
  return 0;
}

int onStreamAcknowledged(ngtcp2_conn *, int64_t, uint64_t offset, uint64_t size, void *, void *stream) {
  Stream *s = static_cast<Stream *>(stream);
  if (!s) return 0;
  s->acknowledged = offset + size;
  s->moved = clock;
  // The last chunk stays while it has room, for the next small write.
  while (s->first && s->firstOffset + s->first->size <= s->acknowledged && (s->first != s->last || s->first->size == s->first->capacity)) {
    if (s->sending == s->first) {
      s->sending = s->first->next;
      s->sendingAt = 0;
    }
    dropChunk(s);
  }
  h3StreamSent(s);
  return 0;
}

int onStreamClose(ngtcp2_conn *quic, uint32_t, int64_t id, uint64_t, uint64_t, void *, void *stream) {
  if (!ngtcp2_conn_is_local_stream2(quic, id)) {
    if (ngtcp2_is_bidi_stream(id)) ngtcp2_conn_extend_max_streams_bidi(quic, 1);
    else ngtcp2_conn_extend_max_streams_uni(quic, 1);
  }
  if (stream) freeStream(static_cast<Stream *>(stream));
  engineChanged.wakeAll();
  return 0;
}

int onStreamReset(ngtcp2_conn *, int64_t, uint64_t, uint64_t code, void *user, void *stream) {
  if (stream && !connectionOf(user)->ending) h3StreamReset(static_cast<Stream *>(stream), code);
  return 0;
}

int onStopSending(ngtcp2_conn *, int64_t, uint64_t code, void *user, void *stream) {
  Stream *s = static_cast<Stream *>(stream);
  if (!s || connectionOf(user)->ending) return 0;
  forgetReady(s);
  s->shut = true;  // ngtcp2 resets it by itself
  h3StreamStopped(s, code);
  return 0;
}

int onStreamRoom(ngtcp2_conn *, int64_t, uint64_t, void *, void *stream) {
  if (stream) makeReady(static_cast<Stream *>(stream));
  return 0;
}

int onStreamsAllowed(ngtcp2_conn *, uint64_t, void *user) {
  if (!connectionOf(user)->ending) h3StreamsAllowed(connectionOf(user));
  return 0;
}

int onDatagram(ngtcp2_conn *, uint32_t, const uint8_t *data, size_t size, void *user) {
  if (!connectionOf(user)->ending) h3Datagram(connectionOf(user), data, size);
  return 0;
}

int onSendKey(ngtcp2_conn *, ngtcp2_encryption_level level, void *user) {
  Connection *c = connectionOf(user);
  // A server can speak before the client's last handshake message arrives,
  // which saves a WebTransport client one round trip for the settings.
  if (level == NGTCP2_ENCRYPTION_LEVEL_1RTT && c->listener) {
    c->phase = Phase::Open;
    h3Opened(c);
  }
  return 0;
}

int onHandshake(ngtcp2_conn *, void *user) {
  Connection *c = connectionOf(user);
  if (c->handshaking) {
    c->handshaking = false;
    if (c->listener) c->listener->handshakes--;
  }
  c->confirmed = true;
  return 0;
}

int onNewId(ngtcp2_conn *, ngtcp2_cid *id, ngtcp2_stateless_reset_token *token, size_t size, void *user) {
  Connection *c = connectionOf(user);
  id->datalen = size;
  randomBytes(id->data, size);
  if (ngtcp2_crypto_generate_stateless_reset_token(token->data, secret, sizeof secret, id)) return NGTCP2_ERR_CALLBACK_FAILURE;
  return !c->listener || addId(c, *id) ? 0 : NGTCP2_ERR_CALLBACK_FAILURE;
}

int onOldId(ngtcp2_conn *, const ngtcp2_cid *id, void *user) {
  removeId(connectionOf(user), *id);
  return 0;
}

void onRandom(uint8_t *out, size_t size, const ngtcp2_rand_ctx *) { randomBytes(out, size); }

#ifdef DUCK_QUIC_LOG
void onLog(void *, const char *format, ...) {
  va_list arguments;
  va_start(arguments, format);
  vfprintf(stderr, format, arguments);
  va_end(arguments);
  fputc('\n', stderr);
}
#endif

ngtcp2_path pathOf(const Address &local, const Address &remote) {
  ngtcp2_path path = {};
  path.local = {const_cast<sockaddr *>(&local.any), local.size};
  path.remote = {const_cast<sockaddr *>(&remote.any), remote.size};
  return path;
}

// What both ends' connections have in common.
struct Setup {
  ngtcp2_callbacks callbacks = {};
  ngtcp2_settings settings;
  ngtcp2_transport_params parameters;

  Setup(bool server, uint64_t idle) {
    callbacks.recv_crypto_data = ngtcp2_crypto_recv_crypto_data_cb;
    callbacks.encrypt = ngtcp2_crypto_encrypt_cb;
    callbacks.decrypt = ngtcp2_crypto_decrypt_cb;
    callbacks.hp_mask = ngtcp2_crypto_hp_mask_cb;
    callbacks.update_key = ngtcp2_crypto_update_key_cb;
    callbacks.delete_crypto_aead_ctx = ngtcp2_crypto_delete_crypto_aead_ctx_cb;
    callbacks.delete_crypto_cipher_ctx = ngtcp2_crypto_delete_crypto_cipher_ctx_cb;
    callbacks.get_path_challenge_data2 = ngtcp2_crypto_get_path_challenge_data2_cb;
    callbacks.version_negotiation = ngtcp2_crypto_version_negotiation_cb;
    if (server) {
      callbacks.recv_client_initial = ngtcp2_crypto_recv_client_initial_cb;
      callbacks.recv_tx_key = onSendKey;
      callbacks.remove_connection_id = onOldId;
    } else {
      callbacks.client_initial = ngtcp2_crypto_client_initial_cb;
      callbacks.recv_retry = ngtcp2_crypto_recv_retry_cb;
    }
    callbacks.handshake_completed = onHandshake;
    callbacks.stream_open = onStreamOpen;
    callbacks.recv_stream_data = onStreamData;
    callbacks.acked_stream_data_offset = onStreamAcknowledged;
    callbacks.stream_close2 = onStreamClose;
    callbacks.stream_reset = onStreamReset;
    callbacks.recv_stop_sending = onStopSending;
    callbacks.extend_max_stream_data = onStreamRoom;
    callbacks.extend_max_local_streams_bidi = onStreamsAllowed;
    callbacks.extend_max_local_streams_uni = onStreamsAllowed;
    callbacks.recv_datagram = onDatagram;
    callbacks.get_new_connection_id2 = onNewId;
    callbacks.rand = onRandom;

    ngtcp2_settings_default(&settings);
    settings.initial_ts = clock;
    settings.handshake_timeout = HandshakeTime;
    settings.max_tx_udp_payload_size = NGTCP2_MAX_PMTUD_UDP_PAYLOAD_SIZE;
    // Windows grow up to these as far as the program keeps up with the data.
    settings.max_window = 16 * 1024 * 1024;
    settings.max_stream_window = 8 * 1024 * 1024;
#ifdef DUCK_QUIC_LOG
    settings.log_printf = onLog;
#endif

    ngtcp2_transport_params_default(&parameters);
    parameters.initial_max_data = ConnectionWindow;
    parameters.initial_max_stream_data_bidi_local = StreamWindow;
    parameters.initial_max_stream_data_bidi_remote = StreamWindow;
    parameters.initial_max_stream_data_uni = StreamWindow;
    parameters.initial_max_streams_bidi = MaxStreams;
    parameters.initial_max_streams_uni = MaxStreams + 3;  // HTTP/3's own three
    parameters.max_idle_timeout = idle;
    parameters.max_datagram_frame_size = 65535;
    parameters.active_connection_id_limit = 4;
  }
};

// ------------------------------------------------------- sending packets --

// One packet: datagrams first, then the streams in turn.
ngtcp2_ssize writePacket(ngtcp2_conn *quic, ngtcp2_path *path, ngtcp2_pkt_info *info, uint8_t *out, size_t room, ngtcp2_tstamp time,
                         void *user) {
  Connection *c = connectionOf(user);
  const size_t datagramLimit = c->datagrams.first ? connectionDatagram(c) : 0;
  while (Datagram *d = c->datagrams.first) {
    if (d->size > datagramLimit) {  // the path got narrower since
      free(datagramTake(c->datagrams));
      continue;
    }
    const ngtcp2_vec data = {d->data, d->size};
    int accepted = 0;
    const ngtcp2_ssize n = ngtcp2_conn_writev_datagram(quic, path, info, out, room, &accepted, NGTCP2_WRITE_DATAGRAM_FLAG_MORE, 0, &data, 1, time);
    if (accepted) free(datagramTake(c->datagrams));
    if (n != NGTCP2_ERR_WRITE_MORE) return n;
  }
  for (Stream *last = nullptr;;) {
    Stream *s = takeReady(c);
    if (!s || s == last) {
      if (s) makeReady(s);
      return ngtcp2_conn_writev_stream(quic, path, info, out, room, nullptr, NGTCP2_WRITE_STREAM_FLAG_NONE, -1, nullptr, 0, time);
    }
    ngtcp2_vec data[16];
    size_t pieces = 0;
    size_t total = 0;
    for (Chunk *k = s->sending; k && pieces < 16; k = k->next) {
      const size_t from = k == s->sending ? s->sendingAt : 0;
      if (k->size == from) continue;
      data[pieces++] = {reinterpret_cast<uint8_t *>(k->data) + from, k->size - from};
      total += k->size - from;
    }
    const bool end = s->finish && s->sent + total == s->queued;
    ngtcp2_ssize wrote = -1;
    const ngtcp2_ssize n = ngtcp2_conn_writev_stream(quic, path, info, out, room, &wrote,
                                                     NGTCP2_WRITE_STREAM_FLAG_MORE | (end ? NGTCP2_WRITE_STREAM_FLAG_FIN : 0), s->id,
                                                     data, pieces, time);
    if (wrote >= 0) {
      s->sent += uint64_t(wrote);
      for (size_t left = size_t(wrote); left || (s->sending && s->sendingAt == s->sending->size);) {
        const size_t part = s->sending->size - s->sendingAt;
        if (left < part) {
          s->sendingAt += left;
          break;
        }
        left -= part;
        s->sending = s->sending->next;
        s->sendingAt = 0;
        if (!s->sending) break;
      }
      if (end && size_t(wrote) == total) s->finishSent = true;
      s->moved = time;
    }
    if (n == NGTCP2_ERR_STREAM_DATA_BLOCKED) {
      // Blocked on its own window, it waits for onStreamRoom. Blocked on the
      // connection's, every stream is, until a packet from the peer.
      if (!ngtcp2_conn_get_max_data_left2(quic)) {
        makeReady(s);
        return ngtcp2_conn_writev_stream(quic, path, info, out, room, nullptr, NGTCP2_WRITE_STREAM_FLAG_NONE, -1, nullptr, 0, time);
      }
      continue;
    }
    if (n == NGTCP2_ERR_STREAM_NOT_FOUND || n == NGTCP2_ERR_STREAM_SHUT_WR) {
      s->shut = true;
      continue;
    }
    makeReady(s);  // behind the others
    if (n != NGTCP2_ERR_WRITE_MORE) return n;
    if (wrote <= 0 && !end) last = s;
  }
}

void sendFarewell(Connection *c) {
  const ngtcp2_path *path = ngtcp2_conn_get_path2(c->quic);
  Address local, remote;
  memcpy(&local.any, path->local.addr, path->local.addrlen);
  local.size = path->local.addrlen;
  memcpy(&remote.any, path->remote.addr, path->remote.addrlen);
  remote.size = path->remote.addrlen;
  socketSend(c->socket, local, remote, 0, reinterpret_cast<uint8_t *>(c->farewell.data), c->farewell.size, c->farewell.size);
}

// Sends what there is to send, and sets the timer.
void flushConnection(Connection *c) {
  if (c->phase == Phase::Closing) return;
  if (c->ending) {
    const bool tell = c->quic && !c->silent && c->socket;
    endConnection(c);
    if (tell) {
      ngtcp2_pkt_info info;
      const ngtcp2_ssize n = ngtcp2_conn_write_connection_close(c->quic, nullptr, &info, outgoing, NGTCP2_MAX_UDP_PAYLOAD_SIZE, &c->error, now());
      if (n > 0 && append(c->farewell, outgoing, size_t(n))) {
        sendFarewell(c);
        setDeadline(c, clock + 3 * ngtcp2_conn_get_pto2(c->quic));
        return;
      }
    }
    setDeadline(c, 0);  // freed as soon as the timers are looked at
    return;
  }
  if (!c->quic) return;
  for (;;) {
    Address local, remote;
    ngtcp2_path path = pathOf(local, remote);
    ngtcp2_pkt_info info = {};
    size_t segment = 0;
    const ngtcp2_ssize n = ngtcp2_conn_write_aggregate_pkt(c->quic, &path, &info, outgoing, sizeof outgoing, &segment, writePacket, now());
    if (n < 0) {
      failConnection(c, int(n));
      c->dirty = false;  // failConnection may have listed it: handle it here
      for (Connection **at = &firstDirty; *at; at = &(*at)->nextDirty)
        if (*at == c) {
          *at = c->nextDirty;
          break;
        }
      return flushConnection(c);
    }
    if (n == 0) break;
    local.size = path.local.addrlen;
    remote.size = path.remote.addrlen;
    socketSend(c->socket, local, remote, uint8_t(info.ecn), outgoing, size_t(n), segment ? segment : size_t(n));
  }
  const uint64_t expiry = ngtcp2_conn_get_expiry2(c->quic);
  setDeadline(c, expiry < c->attemptUntil ? expiry : c->attemptUntil);
}

// ------------------------------------------------------------- receiving --

void readPacket(Connection *c) {
  if (c->phase == Phase::Closing) {
    // It may have missed our goodbye: again, but ever more rarely.
    if (c->farewell.size && !(++c->farewells & (c->farewells - 1))) sendFarewell(c);
    return;
  }
  if (c->ending || !c->quic) return;
  if (!c->listener) packet.remote = c->remote;
  ngtcp2_path path = pathOf(packet.local, packet.remote);
  ngtcp2_pkt_info info = {};
  info.ecn = packet.ecn;
  const int problem = ngtcp2_conn_read_pkt(c->quic, &path, &info, packet.data, packet.size, clock);
  if (problem) {
    failConnection(c, problem);
    return;
  }
  c->heard = true;
  c->attemptUntil = Never;
  connectionWake(c);
}

void answer(Listener *l, ngtcp2_ssize size) {
  if (size > 0) socketSend(l->socket, packet.local, packet.remote, 0, outgoing, size_t(size), size_t(size));
}

void acceptPacket(Listener *l, const ngtcp2_version_cid &ids) {
  if (replies <= 0) return;
  ngtcp2_pkt_hd head;
  if (ngtcp2_accept(&head, packet.data, packet.size)) {
    // Most likely a client whose connection we no longer know, such as from
    // before a restart: tell it. Only for packets longer than the answer, so
    // two servers cannot keep answering each other.
    if (!(packet.data[0] & 0x80) && packet.size > 43) {
      replies--;
      ngtcp2_cid id;
      ngtcp2_cid_init(&id, ids.dcid, ids.dcidlen);
      ngtcp2_stateless_reset_token token;
      uint8_t noise[22];
      randomBytes(noise, sizeof noise);
      if (!ngtcp2_crypto_generate_stateless_reset_token(token.data, secret, sizeof secret, &id))
        answer(l, ngtcp2_pkt_write_stateless_reset2(outgoing, NGTCP2_MAX_UDP_PAYLOAD_SIZE, &token, noise, sizeof noise));
    }
    return;
  }
  auto refuse = [&](uint64_t code) {
    replies--;
    answer(l, ngtcp2_crypto_write_connection_close(outgoing, NGTCP2_MAX_UDP_PAYLOAD_SIZE, head.version, &head.scid, &head.dcid, code, nullptr, 0));
  };
  if (l->connections >= MaxConnections || l->handshakes >= MaxHandshakes) return refuse(NGTCP2_CONNECTION_REFUSED);
  ngtcp2_cid original = head.dcid;
  bool proven = false;
  if (head.tokenlen && head.token[0] == NGTCP2_CRYPTO_TOKEN_MAGIC_RETRY2) {
    if (ngtcp2_crypto_verify_retry_token2(&original, head.token, head.tokenlen, secret, sizeof secret, head.version, &packet.remote.any,
                                          packet.remote.size, &head.dcid, HandshakeTime, clock))
      return refuse(NGTCP2_INVALID_TOKEN);
    proven = true;
  } else if (l->retry || l->handshakes >= HandshakesBeforeRetry) {
    // Anyone can write another's address on a packet, but not receive the
    // answer: ask for it back before spending memory and signatures.
    replies--;
    ngtcp2_cid id;
    id.datalen = OurIdSize;
    randomBytes(id.data, OurIdSize);
    uint8_t token[NGTCP2_CRYPTO_MAX_RETRY_TOKENLEN2];
    const ngtcp2_ssize size = ngtcp2_crypto_generate_retry_token2(token, secret, sizeof secret, head.version, &packet.remote.any,
                                                                  packet.remote.size, &id, &head.dcid, clock);
    if (size > 0)
      answer(l, ngtcp2_crypto_write_retry(outgoing, NGTCP2_MAX_UDP_PAYLOAD_SIZE, head.version, &head.scid, &id, &head.dcid, token, size_t(size)));
    return;
  }

  Connection *c = newConnection(l);
  if (!c) return;
  c->phase = Phase::Handshake;
  c->socket = l->socket;
  c->remote = packet.remote;
  addressText(packet.remote, c->peer, sizeof c->peer);
  c->handshaking = true;
  l->handshakes++;
  Setup setup(true, l->idle);
  setup.settings.token = head.token;
  setup.settings.tokenlen = head.tokenlen;
  setup.settings.token_type = proven ? NGTCP2_TOKEN_TYPE_RETRY : NGTCP2_TOKEN_TYPE_UNKNOWN;
  if (!proven) setup.settings.tokenlen = 0;
  setup.parameters.original_dcid = original;
  setup.parameters.original_dcid_present = 1;
  if (proven) {
    setup.parameters.retry_scid = head.dcid;
    setup.parameters.retry_scid_present = 1;
  }
  ngtcp2_cid id;
  id.datalen = OurIdSize;
  randomBytes(id.data, OurIdSize);
  setup.parameters.stateless_reset_token_present = 1;
  ngtcp2_path path = pathOf(packet.local, packet.remote);
  if (ngtcp2_crypto_generate_stateless_reset_token(setup.parameters.stateless_reset_token, secret, sizeof secret, &id) ||
      ngtcp2_conn_server_new(&c->quic, &head.scid, &id, &path, head.version, &setup.callbacks, &setup.settings, &setup.parameters, nullptr, c) ||
      !(c->tls = tlsServer(l->tls, c->quic)) || !addId(c, id) || !addId(c, head.dcid)) {
    c->silent = true;
    destroyConnection(c);
    return;
  }
  readPacket(c);
}

void receiveForListener(Listener *l) {
  ngtcp2_version_cid ids;
  const int problem = ngtcp2_pkt_decode_version_cid(&ids, packet.data, packet.size, OurIdSize);
  if (problem == NGTCP2_ERR_VERSION_NEGOTIATION) {
    if (packet.size < NGTCP2_MAX_UDP_PAYLOAD_SIZE || replies-- <= 0) return;
    const uint32_t versions[] = {NGTCP2_PROTO_VER_V1};
    uint8_t noise;
    randomBytes(&noise, 1);
    answer(l, ngtcp2_pkt_write_version_negotiation(outgoing, NGTCP2_MAX_UDP_PAYLOAD_SIZE, noise, ids.scid, ids.scidlen, ids.dcid, ids.dcidlen, versions, 1));
    return;
  }
  if (problem) return;
  if (Connection *c = findById(ids.dcid, ids.dcidlen)) readPacket(c);
  else acceptPacket(l, ids);
}

// --------------------------------------------------------------- clients --

// A name lookup or a certificate check, on a thread of its own since both
// may wait for the network.
struct Errand {
  int connection;
  Target target;
  Address addresses[8];
  int addressCount;
  Buffer chain[MaxChain];
  int chainCount;
  char message[160];
};

// Tries the next address. False when none is left.
bool tryAddress(Connection *c) {
  dropQuic(c);
  while (c->addressAt < c->addressCount) {
    c->remote = c->addresses[c->addressAt++];
    c->socket = socketConnect(c->remote);
    if (!c->socket) continue;
    Address local;
    socketLocal(c->socket, local);
    ngtcp2_cid theirs, ours;
    theirs.datalen = 18;
    ours.datalen = 8;
    randomBytes(theirs.data, theirs.datalen);
    randomBytes(ours.data, ours.datalen);
    Setup setup(false, c->target->idle);
    ngtcp2_path path = pathOf(local, c->remote);
    Address numeric;
    const bool isName = inet_pton(AF_INET, c->target->host, &numeric.v4.sin_addr) != 1 && inet_pton(AF_INET6, c->target->host, &numeric.v6.sin6_addr) != 1;
    if (ngtcp2_conn_client_new(&c->quic, &theirs, &ours, &path, NGTCP2_PROTO_VER_V1, &setup.callbacks, &setup.settings, &setup.parameters, nullptr, c) ||
        !(c->tls = tlsClient(c->quic, isName ? c->target->host : nullptr))) {
      dropQuic(c);
      continue;
    }
    c->heard = c->confirmed = false;
    c->phase = Phase::Handshake;
    c->attemptUntil = c->addressAt < c->addressCount ? clock + NextAddressTime : Never;
    addressText(c->remote, c->peer, sizeof c->peer);
    connectionWake(c);
    return true;
  }
  return false;
}

void giveUp(Connection *c, const char *reason) {
  c->ending = c->silent = true;
  snprintf(c->reason, sizeof c->reason, "%s", reason);
  connectionWake(c);
}

void resolve(void *argument) {
  Errand *errand = static_cast<Errand *>(argument);
  errand->addressCount = addressesOf(errand->target.host, errand->target.port, errand->addresses, 8);
  {
    Locked locked;
    Connection *c = connectionFind(errand->connection);
    if (c && !c->ending && c->phase == Phase::Resolving) {
      c->addressCount = errand->addressCount;
      for (int i = 0; i < c->addressCount; ++i) c->addresses[i] = errand->addresses[i];
      clock = now();
      if (!c->addressCount) giveUp(c, "the host was not found");
      else if (!tryAddress(c)) giveUp(c, "the server could not be reached");
    }
  }
  unmake(errand);
}

void judge(void *argument) {
  Errand *errand = static_cast<Errand *>(argument);
  Span chain[MaxChain];
  for (int i = 0; i < errand->chainCount; ++i) chain[i] = {reinterpret_cast<uint8_t *>(errand->chain[i].data), errand->chain[i].size};
  const Target &t = errand->target;
  const bool trusted = certificateTrusted(chain, errand->chainCount, t.host, t.trust, t.trusted, t.fingerprint, errand->message, sizeof errand->message);
  {
    Locked locked;
    Connection *c = connectionFind(errand->connection);
    if (c && !c->ending && c->phase == Phase::Trusting) {
      if (trusted) {
        c->phase = Phase::Open;
        h3Opened(c);
        engineChanged.wakeAll();
        connectionWake(c);
      } else {
        c->ending = c->untrusted = true;
        snprintf(c->reason, sizeof c->reason, "%s", errand->message);
        ngtcp2_ccerr_set_tls_alert(&c->error, 42, nullptr, 0);  // bad_certificate
        connectionWake(c);
      }
    }
  }
  for (Buffer &b : errand->chain) freeBuffer(b);
  unmake(errand);
}

// The handshake is complete, so the server has the certificate's key. Nothing
// is sent or believed until the certificate itself is trusted.
void startJudging(Connection *c) {
  c->phase = Phase::Trusting;
  Errand *errand = tlsIsHttp3(c->tls) ? make<Errand>() : nullptr;
  if (errand) {
    errand->connection = c->handle;
    errand->target = *c->target;
    errand->chainCount = c->tls->chainCount;
    for (int i = 0; i < errand->chainCount; ++i) {
      errand->chain[i] = c->tls->chain[i];
      c->tls->chain[i] = Buffer();
    }
    if (startThread(judge, errand)) return;
    for (Buffer &b : errand->chain) freeBuffer(b);
    unmake(errand);
  }
  connectionClose(c, 0x101, tlsIsHttp3(c->tls) ? "could not start a thread" : "the server does not speak HTTP/3");
}

// --------------------------------------------------------------- the loop --

void expire(Connection *c) {
  if (c->phase == Phase::Closing) return destroyConnection(c);
  if (c->attemptUntil <= clock && !c->heard) {
    if (!tryAddress(c)) giveUp(c, "the server did not answer");
    return;
  }
  if (!c->quic) return setDeadline(c, Never);
  const int problem = ngtcp2_conn_handle_expiry(c->quic, clock);
  if (problem) failConnection(c, problem);
  else connectionWake(c);
}

// One round: receive, timers, send. False when there is nothing left to do.
bool engineRound() {
  clock = now();
  bool more = false;
  for (Listener *l = listeners; l; l = l->next)
    for (int i = 0;; ++i) {
      if (i == 128) {
        more = true;
        break;
      }
      if (socketReceive(l->socket, packet) != Received::Packet) break;
      receiveForListener(l);
    }
  for (Connection *c = connections; c; c = c->next) {
    if (c->listener || !c->socket) continue;
    for (int i = 0;; ++i) {
      if (i == 128) {
        more = true;
        break;
      }
      const Received got = socketReceive(c->socket, packet);
      if (got == Received::Packet) {
        readPacket(c);
        continue;
      }
      if (got == Received::Refused && !c->heard && !c->ending && c->phase == Phase::Handshake && !tryAddress(c))
        giveUp(c, "nothing answers at the server's address");
      break;
    }
    if (c->phase == Phase::Handshake && c->confirmed && !c->ending) startJudging(c);
  }
  if (clock >= nextTick) {
    nextTick = clock + TickTime;
    replies = RepliesPerTick;
    for (Connection *c = connections; c; c = c->next)
      if (c->phase == Phase::Open && !c->ending) h3Tick(c, clock);
  }
  while (timerCount && timers[0]->deadline <= clock) {
    Connection *c = timers[0];
    setDeadline(c, Never);
    expire(c);
  }
  while (Connection *c = firstDirty) {
    firstDirty = c->nextDirty;
    c->dirty = false;
    flushConnection(c);
  }
  return more;
}

void engineMain(void *) {
  engineMutex.enter();
  for (;;) {
    if (!engineRound()) {
      uint64_t deadline = timerCount ? timers[0]->deadline : Never;
      if (connections && nextTick < deadline) deadline = nextTick;
      asleep = true;
      prepareWait();
      engineMutex.leave();
      waitForSockets(deadline);
      engineMutex.enter();
      asleep = false;
    } else {
      engineMutex.leave();  // let others in between
      engineMutex.enter();
    }
  }
}

} // namespace

bool engineStart(char *message, size_t messageSize) {
  if (!cryptoReady(message, messageSize)) return false;
  Locked locked;
  if (running) return true;
  randomBytes(secret, sizeof secret);
  randomBytes(&hashSeed, sizeof hashSeed);
  replies = RepliesPerTick;
  clock = now();
  running = systemStart() && startThread(engineMain, nullptr);
  if (!running) snprintf(message, messageSize, "could not start the network thread");
  return running;
}

void connectionFlush(Connection *c) {
  flushConnection(c);
  wakeEngine();  // its timer may have moved
}

Connection *connectionOpen(const Target &target) {
  Connection *c = newConnection(nullptr);
  if (!c) return nullptr;
  c->target = make<Target>();
  Errand *errand = c->target ? make<Errand>() : nullptr;
  if (errand) {
    *c->target = errand->target = target;
    errand->connection = c->handle;
    if (startThread(resolve, errand)) {
      wakeEngine();
      return c;
    }
    unmake(errand);
  }
  giveUp(c, "could not start a thread");
  return c;
}

Listener *listenerOpen(const Address &address, TlsContext *tls) {
  Listener *l = make<Listener>();
  if (l) l->socket = socketListen(address);
  if (!l || !l->socket) {
    unmake(l);
    tlsRelease(tls);
    return nullptr;
  }
  l->tls = tls;
  l->next = listeners;
  listeners = l;
  wakeSystem();  // to wait for this socket as well
  return l;
}

void listenerCertificate(Listener *l, TlsContext *tls) {
  tlsRelease(l->tls);
  l->tls = tls;
}

void listenerClose(Listener *l, uint64_t code) {
  clock = now();
  for (Connection *c = connections, *next; c; c = next) {
    next = c->next;
    if (c->listener != l) continue;
    connectionClose(c, code, "the server stopped");
    flushConnection(c);
    destroyConnection(c);
  }
  for (Listener **at = &listeners; *at; at = &(*at)->next)
    if (*at == l) {
      *at = l->next;
      break;
    }
  socketClose(l->socket);
  tlsRelease(l->tls);
  unmake(l);
}

} // namespace duck_quic
