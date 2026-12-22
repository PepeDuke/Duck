// The Net runtime on Linux: the same C interface as Windows.cpp, on POSIX
// sockets, poll and pthreads. It uses only the C library, so a Duck program
// needs no C++ runtime to link it.
#include "Channel.h"
#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <new>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

// Duck strings are UTF-16 units ending in a zero unit. The system takes UTF-8.
// Unpaired surrogates become U+FFFD. The result is freed with free().
static char *utf8(const char16_t *text) {
    if (!text) return nullptr;
    size_t units = 0;
    while (text[units]) ++units;
    auto *out = static_cast<char *>(malloc(units * 3 + 1));
    if (!out) return nullptr;
    size_t n = 0;
    for (size_t i = 0; i < units; ++i) {
        uint32_t c = text[i];
        if (c >= 0xD800 && c <= 0xDBFF && i + 1 < units && text[i + 1] >= 0xDC00 && text[i + 1] <= 0xDFFF) {
            c = 0x10000 + ((c - 0xD800) << 10) + (text[++i] - 0xDC00);
        } else if (c >= 0xD800 && c <= 0xDFFF) {
            c = 0xFFFD;
        }
        if (c < 0x80) out[n++] = static_cast<char>(c);
        else if (c < 0x800) {
            out[n++] = static_cast<char>(0xC0 | (c >> 6));
            out[n++] = static_cast<char>(0x80 | (c & 63));
        } else if (c < 0x10000) {
            out[n++] = static_cast<char>(0xE0 | (c >> 12));
            out[n++] = static_cast<char>(0x80 | ((c >> 6) & 63));
            out[n++] = static_cast<char>(0x80 | (c & 63));
        } else {
            out[n++] = static_cast<char>(0xF0 | (c >> 18));
            out[n++] = static_cast<char>(0x80 | ((c >> 12) & 63));
            out[n++] = static_cast<char>(0x80 | ((c >> 6) & 63));
            out[n++] = static_cast<char>(0x80 | (c & 63));
        }
    }
    out[n] = 0;
    return out;
}

struct Guard {
    pthread_mutex_t *lock;
    explicit Guard(pthread_mutex_t &value) : lock(&value) { pthread_mutex_lock(lock); }
    ~Guard() { pthread_mutex_unlock(lock); }
    Guard(const Guard &) = delete;
};

// The resolver thread and the connection each hold a reference until they are
// finished. Closing during lookup releases the caller immediately.
struct Lookup {
    std::atomic<int> references;
    std::atomic<bool> done;
    char *host;
    char service[6];
    addrinfo *addresses;
};

static void releaseLookup(Lookup *job) {
    if (job->references.fetch_sub(1, std::memory_order_acq_rel) != 1) return;
    if (job->addresses) freeaddrinfo(job->addresses);
    free(job->host);
    free(job);
}

static void *resolve(void *context) {
    auto job = static_cast<Lookup *>(context);
    addrinfo hints{};
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    if (getaddrinfo(job->host, job->service, &hints, &job->addresses)) job->addresses = nullptr;
    job->done.store(true, std::memory_order_release);
    releaseLookup(job);
    return nullptr;
}

static Lookup *startLookup(const char16_t *host, int port) {
    auto job = static_cast<Lookup *>(calloc(1, sizeof(Lookup)));
    if (!job) return nullptr;
    new (&job->references) std::atomic<int>(2);
    new (&job->done) std::atomic<bool>(false);
    job->host = utf8(host);
    snprintf(job->service, sizeof(job->service), "%d", port);
    pthread_attr_t attributes;
    pthread_t thread;
    bool started = false;
    if (job->host && !pthread_attr_init(&attributes)) {
        pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
        started = !pthread_create(&thread, &attributes, resolve, job);
        pthread_attr_destroy(&attributes);
    }
    if (started) return job;
    job->references.store(1);
    releaseLookup(job);
    return nullptr;
}

// UdpPacket hands the callback the worker's own buffer instead of a copy.
// UdpChannel stores each datagram in a NetChannel without calling Duck.
enum WatchKind { TcpReceive = 1, Connected, Incoming, UdpReceive, UdpPacket, UdpChannel, WatchKinds };
struct UdpEndpoint;
struct Handler {
    // DuckNetHandler has four func fields. Only the Duck thunks access them.
    void *closures[4];
    void (*dispatch)(void *, int, void *, int, UdpEndpoint *, long long);
    void (*drop)(void *);
    bool finished;
};

// Arrival times in nanoseconds of the monotonic clock, the clock games read
// for their fixed step on Linux, so the two can be compared directly.
extern "C" long long duck_net_ticks() {
    timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return static_cast<long long>(now.tv_sec) * 1000000000LL + now.tv_nsec;
}

extern "C" long long duck_net_frequency() { return 1000000000LL; }

struct ReceiveSettings { int sleepMs, tcpChunkBytes; };
static pthread_mutex_t settingsLock = PTHREAD_MUTEX_INITIALIZER;
static ReceiveSettings settings{5, 4096};

extern "C" void duck_net_get_settings(ReceiveSettings *out) {
    Guard guard(settingsLock);
    *out = settings;
}

extern "C" int duck_net_set_settings(const ReceiveSettings *value) {
    if (!value || value->sleepMs < 1 || value->sleepMs > 60000 ||
        value->tcpChunkBytes < 1 || value->tcpChunkBytes > 65536) return 0;
    Guard guard(settingsLock);
    settings = *value;
    return 1;
}

struct NetSocket {
    pthread_mutex_t lock;
    // Signaled when the worker has finished, so close can wait for it.
    pthread_cond_t finished;
    std::atomic<int> references;
    bool closed;
    bool working, workerDone;
    // An eventfd that wakes the worker from poll.
    int wake;
    Handler handlers[WatchKinds];
    Lookup *lookup;
    int socket;
    addrinfo *addresses;
    addrinfo *next;
    bool pending;
};

static NetSocket *allocate() {
    auto s = static_cast<NetSocket *>(calloc(1, sizeof(NetSocket)));
    if (!s) return nullptr;
    pthread_mutex_init(&s->lock, nullptr);
    pthread_cond_init(&s->finished, nullptr);
    new (&s->references) std::atomic<int>(1);
    s->socket = s->wake = -1;
    return s;
}

static thread_local bool onNetWorker = false;

static void releaseSocket(NetSocket *s) {
    if (s->references.fetch_sub(1, std::memory_order_acq_rel) != 1) return;
    if (s->wake >= 0) close(s->wake);
    pthread_cond_destroy(&s->finished);
    pthread_mutex_destroy(&s->lock);
    free(s);
}

static void wakeWorker(NetSocket *s) {
    if (s->wake < 0) return;
    uint64_t one = 1;
    ssize_t ignored = write(s->wake, &one, sizeof(one));
    (void)ignored;
}

extern "C" void duck_net_close(NetSocket *s) {
    if (!s) return;
    Guard guard(s->lock);
    if (!s->closed) {
        s->closed = true;
        if (s->lookup) releaseLookup(s->lookup);
        if (s->addresses) freeaddrinfo(s->addresses);
        if (s->socket >= 0) close(s->socket);
        s->lookup = nullptr;
        s->addresses = s->next = nullptr;
        s->socket = -1;
        wakeWorker(s);
    }
    // A callback may close itself or another callback's socket.
    if (onNetWorker) return;
    while (s->working && !s->workerDone) pthread_cond_wait(&s->finished, &s->lock);
}

extern "C" void duck_net_release(NetSocket *s) {
    if (!s) return;
    duck_net_close(s);
    releaseSocket(s);
}

static void finishResolution(NetSocket *tcp) {
    if (tcp->addresses) freeaddrinfo(tcp->addresses);
    tcp->addresses = tcp->next = nullptr;
}

// Every socket is non-blocking and closed on exec. An IPv6 socket takes only
// IPv6, as on Windows, so "::" and "0.0.0.0" can be bound side by side.
static int openSocket(int family, int type, int protocol) {
    int s = ::socket(family, type | SOCK_NONBLOCK | SOCK_CLOEXEC, protocol);
    if (s >= 0 && family == AF_INET6) {
        int only = 1;
        setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, &only, sizeof(only));
    }
    return s;
}

static bool tryAddress(NetSocket *tcp, bool listener) {
    for (auto a = tcp->next; a; a = tcp->next) {
        tcp->next = a->ai_next;
        int s = openSocket(a->ai_family, SOCK_STREAM, IPPROTO_TCP);
        if (s < 0) continue;
        if (listener) {
            // A restarted server can listen again while old connections to
            // the port linger in TIME_WAIT.
            int reuse = 1;
            setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
            if (!bind(s, a->ai_addr, a->ai_addrlen) && !listen(s, SOMAXCONN)) {
                tcp->socket = s;
                finishResolution(tcp);
                return true;
            }
        } else {
            if (!connect(s, a->ai_addr, a->ai_addrlen)) {
                tcp->socket = s;
                finishResolution(tcp);
                return true;
            }
            if (errno == EINPROGRESS) {
                tcp->socket = s;
                tcp->pending = true;
                return true;
            }
        }
        close(s);
    }
    finishResolution(tcp);
    return false;
}

extern "C" NetSocket *duck_tcp_open(const char16_t *host, int port, int listener) {
    if (!host || !*host || port < (listener ? 0 : 1) || port > 65535) return nullptr;
    NetSocket *tcp = allocate();
    if (!tcp) return nullptr;
    if (!listener) {
        tcp->lookup = startLookup(host, port);
        if (tcp->lookup) return tcp;
        duck_net_release(tcp);
        return nullptr;
    }
    addrinfo hints{};
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    char service[6];
    snprintf(service, sizeof(service), "%d", port);
    char *name = utf8(host);
    if (name && !getaddrinfo(name, service, &hints, &tcp->addresses)) {
        free(name);
        tcp->next = tcp->addresses;
        if (tryAddress(tcp, true)) return tcp;
    } else free(name);
    duck_net_release(tcp);
    return nullptr;
}

// 1 ready, 0 connecting, -1 closed or failed.
static int tcpStatus(NetSocket *tcp) {
    if (!tcp) return -1;
    if (tcp->lookup) {
        Lookup *job = tcp->lookup;
        if (!job->done.load(std::memory_order_acquire)) return 0;
        tcp->addresses = tcp->next = job->addresses;
        job->addresses = nullptr;
        tcp->lookup = nullptr;
        releaseLookup(job);
        if (!tcp->addresses || !tryAddress(tcp, false)) return -1;
    }
    if (tcp->socket < 0) return -1;
    if (!tcp->pending) return 1;
    pollfd watch{tcp->socket, POLLOUT, 0};
    int n = poll(&watch, 1, 0);
    if (!n) return 0;
    tcp->pending = false;
    int error = 0;
    socklen_t size = sizeof(error);
    if (n > 0 && !getsockopt(tcp->socket, SOL_SOCKET, SO_ERROR, &error, &size) && !error) {
        finishResolution(tcp);
        return 1;
    }
    close(tcp->socket);
    tcp->socket = -1;
    if (!tryAddress(tcp, false)) return -1;
    return tcp->pending ? 0 : 1;
}

extern "C" int duck_tcp_status(NetSocket *tcp) {
    if (!tcp) return -1;
    Guard guard(tcp->lock);
    return tcpStatus(tcp);
}

extern "C" int duck_net_port(NetSocket *tcp) {
    if (!tcp) return -1;
    Guard guard(tcp->lock);
    sockaddr_storage address{};
    socklen_t size = sizeof(address);
    if (tcp->socket < 0 || getsockname(tcp->socket, reinterpret_cast<sockaddr *>(&address), &size)) return -1;
    if (address.ss_family == AF_INET6)
        return ntohs(reinterpret_cast<sockaddr_in6 *>(&address)->sin6_port);
    return ntohs(reinterpret_cast<sockaddr_in *>(&address)->sin_port);
}

static bool wouldBlock() { return errno == EAGAIN || errno == EWOULDBLOCK; }

static NetSocket *tcpAccept(NetSocket *listener, int *status) {
    *status = -1;
    if (!listener || listener->socket < 0) return nullptr;
    int s = accept4(listener->socket, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (s < 0) {
        // A connection that went away before it was accepted is not a
        // failure of the listener.
        if (wouldBlock() || errno == ECONNABORTED || errno == EINTR || errno == EPROTO) *status = 0;
        return nullptr;
    }
    NetSocket *client = allocate();
    if (!client) { close(s); return nullptr; }
    client->socket = s;
    *status = 1;
    return client;
}

extern "C" NetSocket *duck_tcp_accept(NetSocket *listener, int *status) {
    *status = -1;
    if (!listener) return nullptr;
    Guard guard(listener->lock);
    if (listener->handlers[Incoming].dispatch) return nullptr;
    return tcpAccept(listener, status);
}

static int tcpTransfer(NetSocket *tcp, char *bytes, int size, int writing) {
    int state = tcpStatus(tcp);
    if (state <= 0) return state == 0 ? -2 : -1;
    // MSG_NOSIGNAL: writing to a closed peer is an error here, not SIGPIPE.
    ssize_t n = writing ? send(tcp->socket, bytes, size, MSG_NOSIGNAL) : recv(tcp->socket, bytes, size, 0);
    if (n < 0) return wouldBlock() || errno == EINTR ? -2 : -1;
    return static_cast<int>(n);
}

extern "C" int duck_tcp_transfer(NetSocket *tcp, char *bytes, int size, int writing) {
    if (!tcp) return -1;
    Guard guard(tcp->lock);
    if (!writing && tcp->handlers[TcpReceive].dispatch) return -1;
    return tcpTransfer(tcp, bytes, size, writing);
}

// Keep this value layout in sync with UdpEndpoint in Net.dk.
struct UdpEndpoint {
    int family;
    unsigned char address[16];
    int port;
    unsigned int scopeId;
};
static_assert(sizeof(UdpEndpoint) == DuckChannelEndpointBytes, "NetChannel copies endpoints as Duck lays them out");

static bool decodeAddress(const sockaddr_storage &storage, UdpEndpoint &endpoint) {
    UdpEndpoint value{};
    if (storage.ss_family == AF_INET) {
        const auto &addr = reinterpret_cast<const sockaddr_in &>(storage);
        value.family = 4;
        value.port = ntohs(addr.sin_port);
        memcpy(value.address, &addr.sin_addr, sizeof(addr.sin_addr));
    } else if (storage.ss_family == AF_INET6) {
        const auto &addr = reinterpret_cast<const sockaddr_in6 &>(storage);
        value.family = 6;
        value.port = ntohs(addr.sin6_port);
        value.scopeId = addr.sin6_scope_id;
        memcpy(value.address, &addr.sin6_addr, sizeof(addr.sin6_addr));
    } else return false;
    endpoint = value;
    return true;
}

static socklen_t encodeAddress(const UdpEndpoint &endpoint, sockaddr_storage &storage) {
    if (endpoint.port < 0 || endpoint.port > 65535) return 0;
    if (endpoint.family == 4) {
        auto &addr = reinterpret_cast<sockaddr_in &>(storage);
        addr.sin_family = AF_INET;
        addr.sin_port = htons(static_cast<uint16_t>(endpoint.port));
        memcpy(&addr.sin_addr, endpoint.address, sizeof(addr.sin_addr));
        return sizeof(addr);
    }
    if (endpoint.family == 6) {
        auto &addr = reinterpret_cast<sockaddr_in6 &>(storage);
        addr.sin6_family = AF_INET6;
        addr.sin6_port = htons(static_cast<uint16_t>(endpoint.port));
        addr.sin6_scope_id = endpoint.scopeId;
        memcpy(&addr.sin6_addr, endpoint.address, sizeof(addr.sin6_addr));
        return sizeof(addr);
    }
    return 0;
}

// Looks a host name up without waiting. The caller holds one reference to the
// lookup and gives it back with duck_udp_lookup_release, finished or not.
extern "C" Lookup *duck_udp_lookup(const char16_t *host) {
    if (!host || !*host) return nullptr;
    return startLookup(host, 0);
}

// 1 found, 0 still looking, -1 no address or no lookup.
extern "C" int duck_udp_lookup_status(Lookup *job) {
    if (!job) return -1;
    if (!job->done.load(std::memory_order_acquire)) return 0;
    return job->addresses ? 1 : -1;
}

// The address at `index`, in the system's order of preference, with `port`.
extern "C" int duck_udp_lookup_address(Lookup *job, int index, int port, UdpEndpoint *out) {
    if (!out || index < 0 || port < 0 || port > 65535 || duck_udp_lookup_status(job) != 1) return 0;
    for (auto *at = job->addresses; at; at = at->ai_next) {
        sockaddr_storage storage{};
        if (at->ai_addrlen > sizeof(storage)) continue;
        memcpy(&storage, at->ai_addr, at->ai_addrlen);
        UdpEndpoint value{};
        if (!decodeAddress(storage, value) || index-- > 0) continue;
        value.port = port;
        *out = value;
        return 1;
    }
    return 0;
}

extern "C" void duck_udp_lookup_release(Lookup *job) {
    if (job) releaseLookup(job);
}

// Numeric addresses only, as on Windows: IPv4, or IPv6 with an optional
// numeric scope ID after '%'.
extern "C" int duck_udp_endpoint(const char16_t *text, int port, UdpEndpoint *out) {
    if (!text || !out || port < 0 || port > 65535) return 0;
    char *ip = utf8(text);
    if (!ip) return 0;
    UdpEndpoint value{};
    value.port = port;
    int ok = 1;
    if (inet_pton(AF_INET, ip, value.address) == 1) value.family = 4;
    else {
        char *scope = strchr(ip, '%');
        if (scope) {
            *scope++ = 0;
            if (!*scope || strlen(ip) >= INET6_ADDRSTRLEN) ok = 0;
            for (; ok && *scope; ++scope) {
                if (*scope < '0' || *scope > '9') { ok = 0; break; }
                unsigned digit = *scope - '0';
                if (value.scopeId > (UINT_MAX - digit) / 10) { ok = 0; break; }
                value.scopeId = value.scopeId * 10 + digit;
            }
        }
        if (ok && inet_pton(AF_INET6, ip, value.address) == 1) value.family = 6;
        else ok = 0;
    }
    free(ip);
    if (ok) *out = value;
    return ok;
}

extern "C" NetSocket *duck_udp_bind(const char16_t *address, int port) {
    UdpEndpoint local{};
    if (!duck_udp_endpoint(address, port, &local)) return nullptr;
    NetSocket *handle = allocate();
    if (!handle) return nullptr;
    sockaddr_storage storage{};
    socklen_t size = encodeAddress(local, storage);
    handle->socket = openSocket(storage.ss_family, SOCK_DGRAM, IPPROTO_UDP);
    if (handle->socket >= 0 && !bind(handle->socket, reinterpret_cast<sockaddr *>(&storage), size)) return handle;
    duck_net_release(handle);
    return nullptr;
}

// Sets the kernel buffer sizes in bytes. Zero leaves one unchanged. Linux
// doubles the value it is given and caps it at net.core.rmem_max/wmem_max.
extern "C" int duck_udp_buffers(NetSocket *handle, int receiveBytes, int sendBytes) {
    if (!handle || receiveBytes < 0 || sendBytes < 0) return 0;
    Guard guard(handle->lock);
    if (handle->socket < 0) return 0;
    bool ok = true;
    if (receiveBytes) ok = !setsockopt(handle->socket, SOL_SOCKET, SO_RCVBUF, &receiveBytes, sizeof(int));
    if (ok && sendBytes) ok = !setsockopt(handle->socket, SOL_SOCKET, SO_SNDBUF, &sendBytes, sizeof(int));
    return ok ? 1 : 0;
}

// -2 nothing now, -3 the datagram did not fit, -1 the socket failed.
static int udpError() {
    switch (errno) {
        case EAGAIN:
#if EWOULDBLOCK != EAGAIN
        case EWOULDBLOCK:
#endif
        case EINTR:
        // A report about one earlier datagram, not about this socket.
        case ECONNREFUSED:
        case EHOSTUNREACH:
        case ENETUNREACH:
            return -2;
        case EMSGSIZE: return -3;
        default: return -1;
    }
}

extern "C" int duck_udp_send(NetSocket *handle, char *data, int size, const UdpEndpoint *peer) {
    if (!handle || !peer || peer->port == 0) return -1;
    Guard guard(handle->lock);
    if (handle->socket < 0) return -1;
    sockaddr_storage storage{};
    socklen_t length = encodeAddress(*peer, storage);
    if (!length) return -1;
    ssize_t n = sendto(handle->socket, data, size, MSG_NOSIGNAL, reinterpret_cast<sockaddr *>(&storage), length);
    return n < 0 ? udpError() : static_cast<int>(n);
}

// Sends the batch in order with sendmmsg, up to 64 datagrams per call. Stops
// at a full send buffer, leaving the rest queued. A datagram whose destination
// fails (bad endpoint, unreachable, too large) is dropped and counted. A
// "connection refused" from an earlier datagram is reported once on the next
// send and is about that earlier one, so the datagram it stopped is tried once
// more before it counts as failed. Gives the number sent, or -1 when the
// socket is closed or failed before any went out.
extern "C" int duck_udp_send_batch(NetSocket *handle, DuckUdpBatch *batch) {
    if (!handle || !batch) return -1;
    Guard guard(handle->lock);
    if (handle->socket < 0) return -1;
    constexpr int Most = 64;
    mmsghdr messages[Most];
    iovec parts[Most];
    sockaddr_storage addresses[Most];
    int done = 0, sent = 0;
    bool retried = false, broken = false;
    while (done < batch->count) {
        int n = 0;
        while (n < Most && done + n < batch->count) {
            const int i = done + n;
            UdpEndpoint peer;
            memcpy(&peer, batch->peers[i], sizeof(peer));
            addresses[n] = sockaddr_storage{};
            socklen_t length = peer.port ? encodeAddress(peer, addresses[n]) : 0;
            if (!length) break;
            parts[n].iov_base = batch->storage + static_cast<size_t>(i) * static_cast<size_t>(batch->slotBytes);
            parts[n].iov_len = static_cast<size_t>(batch->sizes[i]);
            messages[n] = mmsghdr{};
            messages[n].msg_hdr.msg_name = &addresses[n];
            messages[n].msg_hdr.msg_namelen = length;
            messages[n].msg_hdr.msg_iov = &parts[n];
            messages[n].msg_hdr.msg_iovlen = 1;
            n++;
        }
        if (n == 0) { // the next destination cannot be encoded
            batch->failed++;
            done++;
            continue;
        }
        const int r = sendmmsg(handle->socket, messages, static_cast<unsigned>(n), MSG_NOSIGNAL);
        if (r > 0) {
            done += r;
            sent += r;
            retried = false;
            continue;
        }
        const int error = errno;
        if (error == EINTR) continue;
        if (error == EAGAIN || error == EWOULDBLOCK || error == ENOBUFS) break;
        if ((error == ECONNREFUSED || error == EHOSTUNREACH || error == ENETUNREACH) && !retried) {
            retried = true;
            continue;
        }
        if (error == ECONNREFUSED || error == EHOSTUNREACH || error == ENETUNREACH || error == EMSGSIZE ||
            error == EINVAL || error == EAFNOSUPPORT || error == EDESTADDRREQ || error == EADDRNOTAVAIL ||
            error == EACCES || error == EPERM) {
            batch->failed++;
            done++;
            retried = false;
            continue;
        }
        broken = true;
        break;
    }
    duck_udp_batch_consume(batch, done);
    return broken && sent == 0 ? -1 : sent;
}

static int udpReceive(NetSocket *handle, char *data, int size, UdpEndpoint *peer) {
    if (!handle || !peer || handle->socket < 0) return -1;
    sockaddr_storage storage{};
    socklen_t length = sizeof(storage);
    // MSG_TRUNC gives the datagram's real size, so one that did not fit is
    // reported (and dropped) as on Windows instead of arriving cut short.
    ssize_t n = recvfrom(handle->socket, data, size, MSG_TRUNC, reinterpret_cast<sockaddr *>(&storage), &length);
    if (n < 0) return udpError();
    if (n > size) return -3;
    if (!decodeAddress(storage, *peer)) return -1;
    return static_cast<int>(n);
}

extern "C" int duck_udp_receive(NetSocket *handle, char *data, int size, UdpEndpoint *peer) {
    if (!handle) return -1;
    Guard guard(handle->lock);
    if (handle->handlers[UdpReceive].dispatch || handle->handlers[UdpPacket].dispatch ||
        handle->handlers[UdpChannel].dispatch) return -1;
    return udpReceive(handle, data, size, peer);
}

// As duck_udp_receive, also giving the monotonic time it was read.
extern "C" int duck_udp_receive_at(NetSocket *handle, char *data, int size, UdpEndpoint *peer, long long *ticks) {
    int n = duck_udp_receive(handle, data, size, peer);
    if (ticks && n >= 0) *ticks = duck_net_ticks();
    return n;
}

extern "C" void duck_net_copy(const char *data, int offset, char *dest, int count) {
    memcpy(dest, data + offset, count);
}

static bool active(const Handler &h) { return h.dispatch && !h.finished; }

// Datagrams a receive worker read in one recvmmsg call and has not delivered
// yet. Every slot holds the largest UDP payload, so none arrives cut short;
// the slots are allocated on first use and the system backs only the pages a
// datagram touches.
struct Batch {
    static constexpr int Slots = 16;
    static constexpr int SlotBytes = 65536;
    char *buffer = nullptr;
    mmsghdr messages[Slots];
    iovec vectors[Slots];
    sockaddr_storage senders[Slots];
    int filled = 0, next = 0;
    long long ticks = 0;

    ~Batch() { free(buffer); }

    // The next datagram, reading a new batch when the last is used up. Gives
    // its size, or a duck_udp_receive status (-2: nothing waiting).
    int take(int socket, char *&data, UdpEndpoint &sender, long long &when) {
        if (next == filled) {
            if (socket < 0) return -1;
            if (!buffer && !(buffer = static_cast<char *>(malloc(size_t(Slots) * SlotBytes)))) return -1;
            for (int i = 0; i < Slots; ++i) {
                vectors[i] = {buffer + size_t(i) * SlotBytes, SlotBytes};
                messages[i] = {};
                messages[i].msg_hdr.msg_name = &senders[i];
                messages[i].msg_hdr.msg_namelen = sizeof(senders[i]);
                messages[i].msg_hdr.msg_iov = &vectors[i];
                messages[i].msg_hdr.msg_iovlen = 1;
            }
            int n = recvmmsg(socket, messages, Slots, MSG_DONTWAIT, nullptr);
            if (n <= 0) return n < 0 ? udpError() : -2;
            filled = n;
            next = 0;
            ticks = duck_net_ticks();
        }
        const auto &message = messages[next];
        data = static_cast<char *>(vectors[next].iov_base);
        when = ticks;
        if (!decodeAddress(senders[next++], sender)) return -1;
        return static_cast<int>(message.msg_len);
    }
};

// One worker per subscribed socket. Its reference owns all callback storage
// until dispatch and cleanup finish, including when a callback closes it.
// An idle worker sleeps in poll until the socket has data or the wake
// eventfd is signaled; only what can just be polled (a connection in
// progress) retries every SleepMs.
static void *receiveLoop(void *context) {
    onNetWorker = true;
    auto s = static_cast<NetSocket *>(context);
    char packet[65536];
    Batch batch;
    for (;;) {
        ReceiveSettings config;
        duck_net_get_settings(&config);
        int kind = 0, count = 0;
        void *data = packet;
        UdpEndpoint sender{};
        long long ticks = 0;
        int delay = -1;
        pollfd watch[2] = {{-1, 0, 0}, {-1, POLLIN, 0}};
        {
            Guard guard(s->lock);
            if (s->closed) break;
            watch[1].fd = s->wake;
            bool usable = !s->lookup && !s->pending && s->socket >= 0;
            if (usable) {
                watch[0].fd = s->socket;
                watch[0].events = POLLIN;
            }
            int retry = usable ? -1 : config.sleepMs;
            auto sooner = [&](int ms) {
                if (ms >= 0 && (delay < 0 || ms < delay)) delay = ms;
            };
            if (active(s->handlers[Connected])) {
                sooner(config.sleepMs);
                count = tcpStatus(s);
                if (count != 0) {
                    kind = Connected;
                    s->handlers[kind].finished = true;
                }
            }
            if (!kind && active(s->handlers[Incoming])) {
                sooner(retry);
                data = tcpAccept(s, &count);
                if (data) kind = Incoming;
                else if (count < 0) s->handlers[Incoming].finished = true;
            }
            if (!kind && active(s->handlers[TcpReceive])) {
                sooner(retry);
                count = tcpTransfer(s, packet, config.tcpChunkBytes, 0);
                if (count != -2) {
                    kind = TcpReceive;
                    if (count <= 0) s->handlers[kind].finished = true;
                }
            }
            int udp = active(s->handlers[UdpReceive]) ? UdpReceive
                    : active(s->handlers[UdpPacket])  ? UdpPacket
                    : active(s->handlers[UdpChannel]) ? UdpChannel
                                                      : 0;
            if (!kind && udp) {
                sooner(retry);
                char *datagram = packet;
                count = batch.take(s->socket, datagram, sender, ticks);
                if (count != -2) {
                    kind = udp;
                    data = datagram;
                    if (count < 0) s->handlers[kind].finished = true;
                }
            }
            // A finished handler no longer wants the socket's readiness.
            bool waiting = active(s->handlers[Incoming]) || active(s->handlers[TcpReceive]) || udp;
            if (!waiting) watch[0].fd = -1;
        }
        if (kind) {
            Handler &h = s->handlers[kind];
            bool datagram = kind == UdpReceive || kind == UdpPacket || kind == UdpChannel;
            h.dispatch(h.closures, kind, data, count, datagram ? &sender : nullptr, ticks);
        } else {
            int n = poll(watch, 2, delay);
            if (n > 0 && (watch[1].revents & POLLIN)) {
                uint64_t drained;
                ssize_t ignored = read(s->wake, &drained, sizeof(drained));
                (void)ignored;
            }
        }
    }
    for (auto &h : s->handlers)
        if (h.drop) h.drop(h.closures);
    {
        Guard guard(s->lock);
        s->workerDone = true;
        pthread_cond_broadcast(&s->finished);
    }
    releaseSocket(s);
    return nullptr;
}

extern "C" int duck_net_watch(NetSocket *s, int kind, void *source,
                              void (*copy)(void *, void *),
                              void (*dispatch)(void *, int, void *, int, UdpEndpoint *, long long),
                              void (*drop)(void *)) {
    if (!s || kind < TcpReceive || kind >= WatchKinds) return 0;
    Guard guard(s->lock);
    Handler &h = s->handlers[kind];
    if (s->closed || h.dispatch) return 0;
    // A socket delivers each datagram once: to OnReceive, OnPacket or a channel.
    if (kind == UdpReceive || kind == UdpPacket || kind == UdpChannel)
        for (int other = UdpReceive; other <= UdpChannel; ++other)
            if (other != kind && s->handlers[other].dispatch) return 0;
    if (!s->working) {
        if (s->wake < 0) s->wake = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        if (s->wake < 0) return 0;
        s->references.fetch_add(1, std::memory_order_relaxed);
        pthread_attr_t attributes;
        pthread_t thread;
        bool started = false;
        if (!pthread_attr_init(&attributes)) {
            pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
            started = !pthread_create(&thread, &attributes, receiveLoop, s);
            pthread_attr_destroy(&attributes);
        }
        if (!started) {
            s->references.fetch_sub(1, std::memory_order_relaxed);
            return 0;
        }
        s->working = true;
    }
    copy(h.closures, source);
    h.drop = drop;
    h.dispatch = dispatch;
    wakeWorker(s);
    return 1;
}

// DeliverTo: the receive worker stores each datagram in the channel itself.
// The handler holds a channel reference, so either side may go first.
static void channelCopy(void *closures, void *source) {
    auto *channel = static_cast<DuckChannel *>(source);
    duck_channel_retain(channel);
    static_cast<void **>(closures)[0] = channel;
}

static void channelDispatch(void *closures, int, void *data, int count, UdpEndpoint *sender, long long ticks) {
    if (count >= 0)
        duck_channel_push(static_cast<DuckChannel **>(closures)[0], static_cast<const char *>(data), count, sender, ticks);
}

static void channelDrop(void *closures) {
    auto *channel = static_cast<DuckChannel **>(closures)[0];
    duck_channel_unclaim(channel);
    duck_channel_release(channel);
}

extern "C" int duck_udp_deliver(NetSocket *s, DuckChannel *channel) {
    if (!s || !channel || !duck_channel_claim(channel)) return 0;
    if (duck_net_watch(s, UdpChannel, channel, channelCopy, channelDispatch, channelDrop)) return 1;
    duck_channel_unclaim(channel);
    return 0;
}
