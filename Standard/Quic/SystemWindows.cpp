// System.h for Windows.
#include "System.h"

#include <mswsock.h>
#include <stdio.h>

#ifndef UDP_SEND_MSG_SIZE
#define UDP_SEND_MSG_SIZE 2
#endif
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 2
#endif

namespace duck_quic {

// --------------------------------------------------------------- threads --

uint64_t now() {
  static LARGE_INTEGER frequency;
  if (!frequency.QuadPart) QueryPerformanceFrequency(&frequency);
  LARGE_INTEGER count;
  QueryPerformanceCounter(&count);
  const uint64_t ticks = uint64_t(count.QuadPart), each = uint64_t(frequency.QuadPart);
  return ticks / each * Second + ticks % each * Second / each;
}

namespace {

struct Start {
  void (*run)(void *);
  void *argument;
};

DWORD WINAPI threadMain(void *argument) {
  const Start start = *static_cast<Start *>(argument);
  free(argument);
  start.run(start.argument);
  return 0;
}

} // namespace

bool startThread(void (*run)(void *), void *argument) {
  Start *start = make<Start>();
  if (!start) return false;
  *start = {run, argument};
  HANDLE thread = CreateThread(nullptr, 256 * 1024, threadMain, start, 0, nullptr);
  if (!thread) {
    unmake(start);
    return false;
  }
  CloseHandle(thread);
  return true;
}

void Condition::waitFor(Mutex &mutex, uint32_t milliseconds) { SleepConditionVariableSRW(&condition, &mutex.lock, milliseconds, 0); }

uint64_t thisThread() { return GetCurrentThreadId(); }
bool onThisThread(uint64_t thread) { return thread == GetCurrentThreadId(); }

// --------------------------------------------------------------- sockets --

struct Socket {
  SOCKET handle = INVALID_SOCKET;
  Address local;
  bool connected = false;
  bool segments = false;  // the system can cut one send into packets
};

namespace {

HANDLE readable, woken, timer;
LPFN_WSARECVMSG receiveMessage;
LPFN_WSASENDMSG sendMessage;

bool setOption(SOCKET s, int level, int name, DWORD value) {
  return setsockopt(s, level, name, reinterpret_cast<const char *>(&value), sizeof value) == 0;
}

bool isMapped(const Address &a) { return a.any.sa_family == AF_INET6 && IN6_IS_ADDR_V4MAPPED(&a.v6.sin6_addr); }

Socket *open(int family) {
  Socket *s = make<Socket>();
  if (!s) return nullptr;
  s->handle = WSASocketW(family, SOCK_DGRAM, IPPROTO_UDP, nullptr, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
  if (s->handle == INVALID_SOCKET) {
    unmake(s);
    return nullptr;
  }
  const bool v6 = family == AF_INET6;
  if (v6) setOption(s->handle, IPPROTO_IPV6, IPV6_V6ONLY, 0);
  // QUIC finds the path's packet size itself, which fragments would hide.
  setOption(s->handle, IPPROTO_IP, IP_DONTFRAGMENT, 1);
  if (v6) setOption(s->handle, IPPROTO_IPV6, IPV6_DONTFRAG, 1);
  setOption(s->handle, SOL_SOCKET, SO_RCVBUF, 2 * 1024 * 1024);
  setOption(s->handle, SOL_SOCKET, SO_SNDBUF, 2 * 1024 * 1024);
  DWORD unused = 0;
  int size = sizeof unused;
  s->segments = getsockopt(s->handle, IPPROTO_UDP, UDP_SEND_MSG_SIZE, reinterpret_cast<char *>(&unused), &size) == 0;
  return s;
}

bool listenForPackets(Socket *s) {
  int size = sizeof s->local.v6;
  if (getsockname(s->handle, &s->local.any, &size)) return false;
  s->local.size = size;
  return WSAEventSelect(s->handle, readable, FD_READ) == 0;  // non-blocking from here on
}

} // namespace

bool systemStart() {
  WSADATA data;
  if (WSAStartup(MAKEWORD(2, 2), &data)) return false;
  SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  GUID receiveId = WSAID_WSARECVMSG, sendId = WSAID_WSASENDMSG;
  DWORD size = 0;
  const bool found = s != INVALID_SOCKET &&
                     !WSAIoctl(s, SIO_GET_EXTENSION_FUNCTION_POINTER, &receiveId, sizeof receiveId, &receiveMessage,
                               sizeof receiveMessage, &size, nullptr, nullptr) &&
                     !WSAIoctl(s, SIO_GET_EXTENSION_FUNCTION_POINTER, &sendId, sizeof sendId, &sendMessage, sizeof sendMessage,
                               &size, nullptr, nullptr);
  if (s != INVALID_SOCKET) closesocket(s);
  readable = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  woken = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  // Ordinary timers tick every 15 ms, far too coarse to pace packets with.
  timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
  if (!timer) timer = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
  return found && readable && woken && timer;
}

void prepareWait() {}  // the sockets share an event

void waitForSockets(uint64_t deadline) {
  HANDLE handles[] = {woken, readable, timer};
  DWORD count = 2;
  if (deadline != Never) {
    const uint64_t at = now();
    LARGE_INTEGER due;
    due.QuadPart = -LONGLONG(deadline > at ? (deadline - at + 99) / 100 : 0);  // 100 ns units, relative
    if (!due.QuadPart) return;
    SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
    count = 3;
  }
  WaitForMultipleObjects(count, handles, FALSE, INFINITE);
}

void wakeSystem() { SetEvent(woken); }

Socket *socketListen(const Address &local) {
  Socket *s = open(local.any.sa_family);
  if (!s) return nullptr;
  const bool v6 = local.any.sa_family == AF_INET6;
  setOption(s->handle, IPPROTO_IP, IP_PKTINFO, 1);
  if (v6) setOption(s->handle, IPPROTO_IPV6, IPV6_PKTINFO, 1);
  // Without this, one client that went away makes receiving fail.
  BOOL report = FALSE;
  DWORD size = 0;
  WSAIoctl(s->handle, SIO_UDP_CONNRESET, &report, sizeof report, nullptr, 0, &size, nullptr, nullptr);
  if (!setOption(s->handle, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, 1) || bind(s->handle, &local.any, local.size) || !listenForPackets(s)) {
    socketClose(s);
    return nullptr;
  }
  return s;
}

Socket *socketConnect(const Address &remote) {
  Socket *s = open(remote.any.sa_family);
  if (!s) return nullptr;
  s->connected = true;
  if (connect(s->handle, &remote.any, remote.size) || !listenForPackets(s)) {
    socketClose(s);
    return nullptr;
  }
  return s;
}

void socketClose(Socket *s) {
  if (!s) return;
  closesocket(s->handle);
  unmake(s);
}

void socketLocal(Socket *s, Address &local) { local = s->local; }

Received socketReceive(Socket *s, Packet &packet) {
  alignas(WSACMSGHDR) char control[256];
  for (;;) {
    WSABUF buffer = {sizeof packet.data, reinterpret_cast<char *>(packet.data)};
    WSAMSG message = {};
    message.name = &packet.remote.any;
    message.namelen = sizeof packet.remote.v6;
    message.lpBuffers = &buffer;
    message.dwBufferCount = 1;
    message.Control = {sizeof control, control};
    DWORD size = 0;
    if (receiveMessage(s->handle, &message, &size, nullptr, nullptr)) {
      const int error = WSAGetLastError();
      if (error == WSAECONNRESET || error == WSAECONNREFUSED || error == WSAENETRESET || error == WSAEHOSTUNREACH) {
        if (s->connected) return Received::Refused;
        continue;
      }
      if (error == WSAEMSGSIZE) continue;
      return Received::Nothing;
    }
    packet.size = size;
    packet.remote.size = s->connected ? 0 : message.namelen;
    packet.local = s->local;
    packet.ecn = 0;
    const bool v6 = s->local.any.sa_family == AF_INET6;
    for (WSACMSGHDR *c = WSA_CMSG_FIRSTHDR(&message); c; c = WSA_CMSG_NXTHDR(&message, c)) {
      if (c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_PKTINFO) {
        const IN_ADDR address = reinterpret_cast<IN_PKTINFO *>(WSA_CMSG_DATA(c))->ipi_addr;
        if (v6) {
          const uint8_t prefix[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF};
          memcpy(&packet.local.v6.sin6_addr, prefix, 12);
          memcpy(reinterpret_cast<uint8_t *>(&packet.local.v6.sin6_addr) + 12, &address, 4);
        } else {
          packet.local.v4.sin_addr = address;
        }
      } else if (c->cmsg_level == IPPROTO_IPV6 && c->cmsg_type == IPV6_PKTINFO) {
        packet.local.v6.sin6_addr = reinterpret_cast<IN6_PKTINFO *>(WSA_CMSG_DATA(c))->ipi6_addr;
      }
    }
    return Received::Packet;
  }
}

void socketSend(Socket *s, const Address &local, const Address &remote, uint8_t, const uint8_t *data, size_t size, size_t segment) {
  alignas(WSACMSGHDR) char control[256] = {};
  WSAMSG message = {};
  if (!s->connected) {
    message.name = const_cast<sockaddr *>(&remote.any);
    message.namelen = remote.size;
  }
  message.Control = {sizeof control, control};
  size_t used = 0;
  auto add = [&](int level, int type, const void *value, size_t valueSize) {
    WSACMSGHDR *c = reinterpret_cast<WSACMSGHDR *>(control + used);
    c->cmsg_level = level;
    c->cmsg_type = type;
    c->cmsg_len = WSA_CMSG_LEN(valueSize);
    memcpy(WSA_CMSG_DATA(c), value, valueSize);
    used += WSA_CMSG_SPACE(valueSize);
  };
  // Answer from the address the peer wrote to, of the several there may be.
  if (!s->connected && local.any.sa_family == AF_INET) {
    IN_PKTINFO info = {local.v4.sin_addr, 0};
    add(IPPROTO_IP, IP_PKTINFO, &info, sizeof info);
  } else if (!s->connected && isMapped(local)) {
    IN_PKTINFO info = {};
    memcpy(&info.ipi_addr, reinterpret_cast<const uint8_t *>(&local.v6.sin6_addr) + 12, 4);
    add(IPPROTO_IP, IP_PKTINFO, &info, sizeof info);
  } else if (!s->connected) {
    IN6_PKTINFO info = {local.v6.sin6_addr, 0};
    add(IPPROTO_IPV6, IPV6_PKTINFO, &info, sizeof info);
  }
  const size_t plain = used;
  while (size) {
    size_t part = size < segment ? size : segment;
    used = plain;
    if (s->segments && size > segment) {
      part = size;
      const DWORD each = DWORD(segment);
      add(IPPROTO_UDP, UDP_SEND_MSG_SIZE, &each, sizeof each);
    }
    WSABUF buffer = {ULONG(part), reinterpret_cast<char *>(const_cast<uint8_t *>(data))};
    message.lpBuffers = &buffer;
    message.dwBufferCount = 1;
    message.Control.len = ULONG(used);
    if (!used) message.Control.buf = nullptr;
    else message.Control.buf = control;
    DWORD sent = 0;
    if (sendMessage(s->handle, &message, 0, &sent, nullptr, nullptr) && part > segment) {
      const int error = WSAGetLastError();
      if (error != WSAEWOULDBLOCK && error != WSAENOBUFS) {
        s->segments = false;  // this network card cannot: cut them ourselves
        continue;
      }
    }
    data += part;
    size -= part;
  }
}

// ------------------------------------------------------------- addresses --

void addressText(const Address &address, char *text, size_t size) {
  text[0] = 0;
  if (address.any.sa_family == AF_INET) inet_ntop(AF_INET, &address.v4.sin_addr, text, size);
  else if (isMapped(address)) inet_ntop(AF_INET, reinterpret_cast<const uint8_t *>(&address.v6.sin6_addr) + 12, text, size);
  else inet_ntop(AF_INET6, &address.v6.sin6_addr, text, size);
}

int addressesOf(const char *host, int port, Address *out, int max) {
  wchar_t name[256], service[8];
  if (!MultiByteToWideChar(CP_UTF8, 0, host, -1, name, 256)) return 0;
  swprintf(service, 8, L"%d", port);
  ADDRINFOW hints = {}, *found = nullptr;
  hints.ai_socktype = SOCK_DGRAM;
  if (GetAddrInfoW(name, service, &hints, &found)) return 0;
  int count = 0;
  for (ADDRINFOW *a = found; a && count < max; a = a->ai_next) {
    if ((a->ai_family != AF_INET && a->ai_family != AF_INET6) || a->ai_addrlen > sizeof out->v6) continue;
    memcpy(&out[count].any, a->ai_addr, a->ai_addrlen);
    out[count++].size = socklen_t(a->ai_addrlen);
  }
  FreeAddrInfoW(found);
  return count;
}

} // namespace duck_quic
