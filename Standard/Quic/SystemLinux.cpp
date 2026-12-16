// System.h for Linux.
#include "System.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <stdio.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>

#ifndef SOL_UDP
#define SOL_UDP 17
#endif
#ifndef UDP_SEGMENT
#define UDP_SEGMENT 103
#endif

namespace duck_quic {

// --------------------------------------------------------------- threads --

uint64_t now() {
  timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return uint64_t(t.tv_sec) * Second + uint64_t(t.tv_nsec);
}

namespace {

struct Start {
  void (*run)(void *);
  void *argument;
};

void *threadMain(void *argument) {
  const Start start = *static_cast<Start *>(argument);
  free(argument);
  start.run(start.argument);
  return nullptr;
}

} // namespace

bool startThread(void (*run)(void *), void *argument) {
  Start *start = make<Start>();
  if (!start) return false;
  *start = {run, argument};
  pthread_attr_t attributes;
  pthread_attr_init(&attributes);
  pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
  pthread_t thread;
  const bool started = !pthread_create(&thread, &attributes, threadMain, start);
  pthread_attr_destroy(&attributes);
  if (!started) unmake(start);
  return started;
}

void Condition::waitFor(Mutex &mutex, uint32_t milliseconds) {
  timespec until;
  clock_gettime(CLOCK_REALTIME, &until);
  const uint64_t end = uint64_t(until.tv_nsec) + uint64_t(milliseconds) * Millisecond;
  until.tv_sec += time_t(end / Second);
  until.tv_nsec = long(end % Second);
  pthread_cond_timedwait(&condition, &mutex.lock, &until);
}

uint64_t thisThread() { return uint64_t(pthread_self()); }
bool onThisThread(uint64_t thread) { return thread == uint64_t(pthread_self()); }

// --------------------------------------------------------------- sockets --

struct Socket {
  int handle = -1;
  Address local;
  bool connected = false;
  bool segments = true;  // the system can cut one send into packets
  Socket *next = nullptr;
};

namespace {

Socket *sockets = nullptr;
int count = 0;
pollfd *polled = nullptr;
int polledRoom = 0, polledCount = 0;
int woken = -1;

void setOption(int s, int level, int name, int value) { setsockopt(s, level, name, &value, sizeof value); }

bool isMapped(const Address &a) { return a.any.sa_family == AF_INET6 && IN6_IS_ADDR_V4MAPPED(&a.v6.sin6_addr); }

Socket *open(int family) {
  Socket *s = make<Socket>();
  if (!s) return nullptr;
  s->next = sockets;
  sockets = s;
  count++;
  s->handle = socket(family, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, IPPROTO_UDP);
  if (s->handle < 0) {
    socketClose(s);
    return nullptr;
  }
  const bool v6 = family == AF_INET6;
  if (v6) setOption(s->handle, IPPROTO_IPV6, IPV6_V6ONLY, 0);
  // QUIC finds the path's packet size itself, which fragments would hide.
  setOption(s->handle, IPPROTO_IP, IP_MTU_DISCOVER, IP_PMTUDISC_PROBE);
  setOption(s->handle, IPPROTO_IP, IP_RECVTOS, 1);
  if (v6) {
    setOption(s->handle, IPPROTO_IPV6, IPV6_MTU_DISCOVER, IPV6_PMTUDISC_PROBE);
    setOption(s->handle, IPPROTO_IPV6, IPV6_RECVTCLASS, 1);
  }
  setOption(s->handle, SOL_SOCKET, SO_RCVBUF, 2 * 1024 * 1024);
  setOption(s->handle, SOL_SOCKET, SO_SNDBUF, 2 * 1024 * 1024);
  return s;
}

bool findLocal(Socket *s) {
  s->local.size = sizeof s->local.v6;
  return !getsockname(s->handle, &s->local.any, &s->local.size);
}

} // namespace

bool systemStart() {
  woken = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
  return woken >= 0;
}

void prepareWait() {
  if (polledRoom < count + 1) {
    pollfd *grown = static_cast<pollfd *>(realloc(polled, size_t(count + 16) * sizeof(pollfd)));
    if (grown) {
      polled = grown;
      polledRoom = count + 16;
    }
  }
  polledCount = 0;
  if (polledRoom) polled[polledCount++] = {woken, POLLIN, 0};
  for (Socket *s = sockets; s && polledCount < polledRoom; s = s->next) polled[polledCount++] = {s->handle, POLLIN, 0};
}

void waitForSockets(uint64_t deadline) {
  timespec wait;
  const uint64_t at = deadline == Never ? 0 : now();
  const uint64_t left = deadline > at ? deadline - at : 0;
  wait.tv_sec = time_t(left / Second);
  wait.tv_nsec = long(left % Second);
  if (ppoll(polled, nfds_t(polledCount), deadline == Never ? nullptr : &wait, nullptr) > 0 && polledCount && polled[0].revents) {
    uint64_t times;
    if (read(woken, &times, sizeof times) < 0) return;
  }
}

void wakeSystem() {
  const uint64_t one = 1;
  if (write(woken, &one, sizeof one) < 0) return;  // full: already woken
}

Socket *socketListen(const Address &local) {
  Socket *s = open(local.any.sa_family);
  if (!s) return nullptr;
  if (local.any.sa_family == AF_INET6) setOption(s->handle, IPPROTO_IPV6, IPV6_RECVPKTINFO, 1);
  else setOption(s->handle, IPPROTO_IP, IP_PKTINFO, 1);
  if (bind(s->handle, &local.any, local.size) || !findLocal(s)) {
    socketClose(s);
    return nullptr;
  }
  return s;
}

Socket *socketConnect(const Address &remote) {
  Socket *s = open(remote.any.sa_family);
  if (!s) return nullptr;
  s->connected = true;
  if (connect(s->handle, &remote.any, remote.size) || !findLocal(s)) {
    socketClose(s);
    return nullptr;
  }
  return s;
}

void socketClose(Socket *s) {
  if (!s) return;
  for (Socket **at = &sockets; *at; at = &(*at)->next)
    if (*at == s) {
      *at = s->next;
      count--;
      break;
    }
  if (s->handle >= 0) close(s->handle);
  unmake(s);
}

void socketLocal(Socket *s, Address &local) { local = s->local; }

Received socketReceive(Socket *s, Packet &packet) {
  alignas(cmsghdr) char control[256];
  for (;;) {
    iovec buffer = {packet.data, sizeof packet.data};
    msghdr message = {};
    message.msg_name = &packet.remote.any;
    message.msg_namelen = sizeof packet.remote.v6;
    message.msg_iov = &buffer;
    message.msg_iovlen = 1;
    message.msg_control = control;
    message.msg_controllen = sizeof control;
    const ssize_t size = recvmsg(s->handle, &message, 0);
    if (size < 0) {
      if (errno == EINTR) continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK || errno == ENOMEM || errno == EBADF) return Received::Nothing;
      if (s->connected) return Received::Refused;
      continue;  // an error some earlier send left behind
    }
    packet.size = size_t(size);
    packet.remote.size = s->connected ? 0 : message.msg_namelen;
    packet.local = s->local;
    packet.ecn = 0;
    for (cmsghdr *c = CMSG_FIRSTHDR(&message); c; c = CMSG_NXTHDR(&message, c)) {
      if (c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_PKTINFO) {
        packet.local.v4.sin_addr = reinterpret_cast<in_pktinfo *>(CMSG_DATA(c))->ipi_addr;
      } else if (c->cmsg_level == IPPROTO_IPV6 && c->cmsg_type == IPV6_PKTINFO) {
        packet.local.v6.sin6_addr = reinterpret_cast<in6_pktinfo *>(CMSG_DATA(c))->ipi6_addr;
      } else if (c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_TOS) {
        packet.ecn = *CMSG_DATA(c) & 3;
      } else if (c->cmsg_level == IPPROTO_IPV6 && c->cmsg_type == IPV6_TCLASS) {
        int value;
        memcpy(&value, CMSG_DATA(c), sizeof value);
        packet.ecn = uint8_t(value & 3);
      }
    }
    return Received::Packet;
  }
}

void socketSend(Socket *s, const Address &local, const Address &remote, uint8_t ecn, const uint8_t *data, size_t size, size_t segment) {
  alignas(cmsghdr) char control[256] = {};
  msghdr message = {};
  if (!s->connected) {
    message.msg_name = const_cast<sockaddr *>(&remote.any);
    message.msg_namelen = remote.size;
  }
  size_t used = 0;
  auto add = [&](int level, int type, const void *value, size_t valueSize) {
    cmsghdr *c = reinterpret_cast<cmsghdr *>(control + used);
    c->cmsg_level = level;
    c->cmsg_type = type;
    c->cmsg_len = CMSG_LEN(valueSize);
    memcpy(CMSG_DATA(c), value, valueSize);
    used += CMSG_SPACE(valueSize);
  };
  const bool v4 = s->local.any.sa_family == AF_INET;
  // Answer from the address the peer wrote to, of the several there may be.
  if (!s->connected && v4) {
    in_pktinfo info = {};
    info.ipi_spec_dst = local.v4.sin_addr;
    add(IPPROTO_IP, IP_PKTINFO, &info, sizeof info);
  } else if (!s->connected) {
    in6_pktinfo info = {};
    info.ipi6_addr = local.v6.sin6_addr;
    add(IPPROTO_IPV6, IPV6_PKTINFO, &info, sizeof info);
  }
  if (ecn) {
    const int value = ecn;
    if (v4 || isMapped(s->connected ? s->local : remote)) add(IPPROTO_IP, IP_TOS, &value, sizeof value);
    else add(IPPROTO_IPV6, IPV6_TCLASS, &value, sizeof value);
  }
  const size_t plain = used;
  while (size) {
    size_t part = size < segment ? size : segment;
    used = plain;
    if (s->segments && size > segment) {
      part = size;
      const uint16_t each = uint16_t(segment);
      add(SOL_UDP, UDP_SEGMENT, &each, sizeof each);
    }
    iovec buffer = {const_cast<uint8_t *>(data), part};
    message.msg_iov = &buffer;
    message.msg_iovlen = 1;
    message.msg_control = used ? control : nullptr;
    message.msg_controllen = used;
    const ssize_t sent = sendmsg(s->handle, &message, 0);
    if (sent < 0 && errno == EINTR) continue;
    if (sent < 0 && part > segment && errno != EAGAIN && errno != ENOBUFS && errno != ECONNREFUSED) {
      s->segments = false;  // an older kernel or network card cannot: cut them ourselves
      continue;
    }
    data += part;
    size -= part;
  }
}

// ------------------------------------------------------------- addresses --

void addressText(const Address &address, char *text, size_t size) {
  text[0] = 0;
  if (address.any.sa_family == AF_INET) inet_ntop(AF_INET, &address.v4.sin_addr, text, socklen_t(size));
  else if (isMapped(address)) inet_ntop(AF_INET, reinterpret_cast<const uint8_t *>(&address.v6.sin6_addr) + 12, text, socklen_t(size));
  else inet_ntop(AF_INET6, &address.v6.sin6_addr, text, socklen_t(size));
}

int addressesOf(const char *host, int port, Address *out, int max) {
  char service[8];
  snprintf(service, sizeof service, "%d", port);
  addrinfo hints = {}, *found = nullptr;
  hints.ai_socktype = SOCK_DGRAM;
  if (getaddrinfo(host, service, &hints, &found)) return 0;
  int used = 0;
  for (addrinfo *a = found; a && used < max; a = a->ai_next) {
    if ((a->ai_family != AF_INET && a->ai_family != AF_INET6) || a->ai_addrlen > sizeof out->v6) continue;
    memcpy(&out[used].any, a->ai_addr, a->ai_addrlen);
    out[used++].size = a->ai_addrlen;
  }
  freeaddrinfo(found);
  return used;
}

} // namespace duck_quic
