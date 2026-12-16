// HTTP/3 (RFC 9114) for Duck's Http library, over Quic.h. Http's own code
// includes only this, so none of the engine's names meet its own.
#pragma once
#include "Fields.h"

namespace duck_quic {

// --------------------------------------------------------------- servers --

// What a server asks of the code that owns it. They run on the engine's
// thread, under its lock: they must not wait, nor call the functions below.
struct Http3Hooks {
  void *context;
  // A request's header fields arrived. Gives an object for the request, or
  // null and the status to refuse it with (0: the request is malformed).
  // `session` is not 0 for a WebTransport session to accept.
  void *(*begin)(void *context, int connection, int64_t stream, const char *address, const Fields &fields, int session, int *status);
  // More of its body: 0, or the status to refuse it with.
  int (*body)(void *request, const void *data, size_t size);
  // All of it is here, and it is the callee's now. False when malformed; it
  // is then abandoned.
  bool (*complete)(void *request, int connection, int64_t stream);
  void (*abandon)(void *request);  // it never completes
};

struct Http3Server;

// HTTP/3 and WebTransport on a UDP address (a sockaddr), with PEM files.
// Null with the reason in `message`.
Http3Server *http3Start(const void *address, int addressSize, const char *certificate, const char *key, const Http3Hooks &hooks,
                        char *message, size_t messageSize);
bool http3Certificate(Http3Server *server, const char *certificate, const char *key, char *message, size_t messageSize);
// The SHA-256 of the server's own certificate, in hexadecimal.
void http3CertificateHash(Http3Server *server, char (&hash)[65]);
void http3Timeouts(Http3Server *server, uint64_t requestMs, uint64_t idleMs);
// Answers a request. `headers` are "Name: value\r\n" lines. Takes the
// body's memory. Nothing happens when the client is gone.
void http3Reply(int connection, int64_t stream, int status, const Buffer &headers, const Buffer &type, Buffer &body, bool isHead);
// Sends what was answered, for a moment at most, and closes everything.
// After it no hook is called.
void http3Stop(Http3Server *server);

// Whether a WebTransport session still waits to be accepted or refused.
bool sessionPending(int session);

// --------------------------------------------------------------- clients --

enum class Http3Error : uint8_t { None, Connect, Certificate, Timeout, TooLarge, Canceled, Other };

struct Http3Call {
  // The request. `headers` are "Name: value\r\n" lines.
  const char *host = "", *method = "", *path = "", *authority = "";
  int port = 443;
  const char *trust = nullptr;  // a PEM file instead of the system's authorities
  Buffer headers, body;         // only read
  int connectMs = 0, timeoutMs = 0;
  int64_t maxSize = 0;

  // The response.
  int status = 0;
  Buffer responseHeaders;  // "name: value\r\n" lines
  Buffer response;
  Http3Error error = Http3Error::None;
  char message[300] = "";
  // With an error: the server cannot have acted on it, so another way to
  // send it is safe.
  bool unsent = true;

  // The engine's.
  Http3Call *next = nullptr;
  void *stream = nullptr;
  bool done = false, canceled = false, started = false;
  int64_t length = -1;
};

// What an https:// URL asks for, as a browser would: the path is %-encoded
// where it must be. False when it is not one, or needs what HTTP/3 code here
// does not do (a user name, a host that is not ASCII).
struct Http3Url {
  char host[256] = "", authority[300] = "";
  int port = 443;
  Buffer path;
};
bool http3Url(const char *url, Http3Url &parts);

// Whether a connection for such calls is open. Starts one in the background
// when there is none.
bool http3Prepare(const char *host, int port, const char *trust);

// Sends the request, over a connection that may serve later ones too, and
// waits for the response.
void http3Fetch(Http3Call &call);
void http3Cancel(Http3Call &call);  // from another thread, while it runs
void http3FreeCall(Http3Call &call);

} // namespace duck_quic
