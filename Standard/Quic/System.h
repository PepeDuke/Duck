// UDP sockets, threads, a lock and the clock for the QUIC engine:
// SystemWindows.cpp and SystemLinux.cpp.
#pragma once
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#endif

#include "Bytes.h"

namespace duck_quic {

// Nanoseconds since some start.
uint64_t now();
constexpr uint64_t Millisecond = 1000000, Second = 1000 * Millisecond, Never = UINT64_MAX;

// Starts a thread nothing waits for.
bool startThread(void (*run)(void *), void *argument);

struct Mutex {
#ifdef _WIN32
  SRWLOCK lock = SRWLOCK_INIT;
  void enter() { AcquireSRWLockExclusive(&lock); }
  void leave() { ReleaseSRWLockExclusive(&lock); }
#else
  pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
  void enter() { pthread_mutex_lock(&lock); }
  void leave() { pthread_mutex_unlock(&lock); }
#endif
};

struct Condition {
#ifdef _WIN32
  CONDITION_VARIABLE condition = CONDITION_VARIABLE_INIT;
  void wait(Mutex &mutex) { SleepConditionVariableSRW(&condition, &mutex.lock, INFINITE, 0); }
  void wakeAll() { WakeAllConditionVariable(&condition); }
#else
  pthread_cond_t condition = PTHREAD_COND_INITIALIZER;
  void wait(Mutex &mutex) { pthread_cond_wait(&condition, &mutex.lock); }
  void wakeAll() { pthread_cond_broadcast(&condition); }
#endif
  // Up to `milliseconds` more; also returns early without a reason.
  void waitFor(Mutex &mutex, uint32_t milliseconds);
};

bool onThisThread(uint64_t thread);
uint64_t thisThread();

// --------------------------------------------------------------- sockets --

struct Address {
  union {
    sockaddr any;
    sockaddr_in v4;
    sockaddr_in6 v6;
  };
  socklen_t size = 0;
  Address() { memset(&v6, 0, sizeof v6); }
};

// The numeric host; an IPv4 address that came through an IPv6 socket is
// written as IPv4.
void addressText(const Address &address, char *text, size_t size);
// Every address of a host, best first; blocks.
int addressesOf(const char *host, int port, Address *out, int max);

struct Socket;

// One UDP socket on `local` (with a port of its own to find when that is 0),
// taking IPv4 as well when it is the IPv6 wildcard.
Socket *socketListen(const Address &local);
// One that only speaks with `remote`.
Socket *socketConnect(const Address &remote);
void socketClose(Socket *socket);
void socketLocal(Socket *socket, Address &local);

struct Packet {
  Address local, remote;
  uint8_t ecn = 0;
  uint8_t data[65536];
  size_t size = 0;
};

enum class Received : uint8_t { Packet, Nothing, Refused };
// Refused: nothing listens at the address a connected socket speaks with.
Received socketReceive(Socket *socket, Packet &packet);
// `size` bytes as packets of `segment` each, the last one possibly shorter.
// What the system will not take is lost, as it may be anywhere on the way.
void socketSend(Socket *socket, const Address &local, const Address &remote, uint8_t ecn, const uint8_t *data, size_t size,
                size_t segment);

// Once, before anything above.
bool systemStart();
// Waits until a socket has something to read, wakeSystem was called (even
// before), or `deadline`; from one thread only. prepareWait comes first,
// while no other thread opens or closes sockets; they may during the wait,
// and call wakeSystem to have a new socket waited for.
void prepareWait();
void waitForSockets(uint64_t deadline);
void wakeSystem();

} // namespace duck_quic
