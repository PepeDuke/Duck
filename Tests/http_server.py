"""Tests Duck's HttpServer: a Duck program serves, and Python clients send it
good requests, malformed ones, oversized ones, slow ones and many at once,
over raw sockets so every byte is the test's own. Every HTTP/1.1 check runs
over plain HTTP and over TLS; the HTTP/2 checks run over TLS (ALPN) and over
plain HTTP (prior knowledge), with an HTTP/2 client written here, and with
curl where curl speaks HTTP/2."""
import argparse
import os
import shutil
import socket
import ssl
import subprocess
import tempfile
import threading
import time
import urllib.request
from pathlib import Path

PROGRAM = r'''
// Holds a request to answer later.
Holder
{
    HttpServerRequest* Request :: null
}

// HTTPS with a certificate and key on the command line; plain HTTP without.
HttpServer* Start(string []& args)
{
    if args.Len > 1
    {
        secure :: Http.ServeHttps("127.0.0.1", 0, (name)args[0], (name)args[1])
        return ::secure
    }
    plain :: Http.Serve("127.0.0.1", 0)
    return ::plain
}

Main(string [] args)
{
    server :: Start(args)
    if !server.IsListening()
    {
        Print(server.Error())
        return
    }
    server.MaxBody(1000)
    server.Timeouts(1500, 3000)
    Print(server.Port())
    Print(null)

    name bulk = "0123456789"
    for i : 1...14
        bulk = bulk + bulk
    Holder held
    bool running = true
    while running
    {
        if !server.Wait(1000)
            continue
        request :: server.Next()
        path : request.Path()
        if path == "/echo"
        {
            request.ReplyHeader("X-Method", request.Method())
            request.ReplyHeader("X-Query-A", request.Query("a"))
            request.ReplyHeader("X-Has-B", request.HasQuery("b") ? "1" | "0")
            request.ReplyHeader("X-Path", path)
            request.ReplyHeader("X-Agent", request.Header("user-agent"))
            request.ReplyHeader("X-Cookie", request.Header("cookie"))
            request.ReplyHeader("X-Host", request.Header("host"))
            request.ReplyHeader("X-Protocol", request.Protocol())
            if !request.ReplyHeader("Bad", "a\r\nInjected: 1") && !request.ReplyHeader("Content-Length", "1")
                request.ReplyHeader("X-Injection-Refused", "1")
            request.Reply(200, request.Body(), "text/plain; charset=utf-8")
        }
        else if path == "/later"
            held.Request :: request
        else if path == "/release"
        {
            ?held.Request.Reply(200, "late", "text/plain")
            held.Request = null
            request.Reply(200, "released", "text/plain")
        }
        else if path == "/big"
            request.Reply(200, bulk, "text/plain")
        else if path == "/drop"
            request = null
        else if path == "/empty"
            request.Reply(204, "ignored", "")
        else if path == "/reload" && args.Len > 1
            request.Reply(200, server.Certificate((name)args[0], (name)args[1]) ? "1" | "0", "text/plain")
        else if path == "/reload-bad"
        {
            ok : server.Certificate("missing.pem", "missing.key")
            request.Reply(200, (ok ? "1" | "0") + " " + server.Error(), "text/plain")
        }
        else if path == "/quit"
        {
            request.Reply(200, "bye", "text/plain")
            running = false
        }
        else
            request.Reply(404, "no such page", "text/plain")
    }
}
'''

HOST = "127.0.0.1"
PORT = 0
TLS = None  # an ssl context while the TLS phase runs
PHASE = ""
failures = []
checked = []


def check(ok, label, detail=""):
    checked.append(label)
    if not ok:
        failures.append(f"{PHASE}: {label}: {detail}")


def connect(alpn=("http/1.1",)):
    s = socket.create_connection((HOST, PORT), timeout=10)
    s.settimeout(10)
    if TLS:
        context = ssl.create_default_context(cafile=TLS)
        context.set_alpn_protocols(list(alpn))
        s = context.wrap_socket(s, server_hostname="localhost")
    return s


def read_response(s, buffered=b""):
    """One response: (status, headers dict, body, leftover bytes)."""
    data = buffered
    while b"\r\n\r\n" not in data:
        chunk = s.recv(65536)
        if not chunk:
            raise ConnectionError(f"closed before a response: {data!r}")
        data += chunk
    head, rest = data.split(b"\r\n\r\n", 1)
    lines = head.decode("latin-1").split("\r\n")
    status = int(lines[0].split(" ")[1])
    headers = {}
    for line in lines[1:]:
        k, v = line.split(":", 1)
        headers[k.strip().lower()] = v.strip()
    length = int(headers.get("content-length", "0"))
    while len(rest) < length:
        chunk = s.recv(65536)
        if not chunk:
            break
        rest += chunk
    return status, headers, rest[:length], rest[length:]


def exchange(raw):
    with connect() as s:
        s.sendall(raw)
        status, headers, body, _ = read_response(s)
        return status, headers, body


def closes(s):
    try:
        return s.recv(1) == b""
    except (ConnectionResetError, ConnectionAbortedError, ssl.SSLError, OSError):
        return True


def http1_tests():
    # Basics.
    status, headers, body = exchange(b"GET /echo?a=x%20y&b HTTP/1.1\r\nHost: t\r\nUser-Agent: probe\r\n\r\n")
    check(status == 200 and headers.get("x-query-a") == "x y" and headers.get("x-has-b") == "1", "get", headers)
    check(headers.get("x-agent") == "probe" and headers.get("x-method") == "GET", "request headers", headers)
    check(headers.get("x-protocol") == "HTTP/1.1", "protocol", headers)
    check(headers.get("x-injection-refused") == "1" and "injected" not in headers, "header injection", headers)
    check(headers.get("content-type") == "text/plain; charset=utf-8", "content type", headers)
    status, _, body = exchange(b"POST /echo HTTP/1.1\r\nHost: t\r\nContent-Length: 11\r\n\r\nhello world")
    check(status == 200 and body == b"hello world", "content-length body", body)
    status, _, body = exchange(b"POST /echo HTTP/1.1\r\nHost: t\r\nTransfer-Encoding: chunked\r\n\r\n"
                               b"5\r\nhello\r\n1;ext=1\r\n \r\n5\r\nworld\r\n0\r\nTrailer: x\r\n\r\n")
    check(status == 200 and body == b"hello world", "chunked body", body)
    status, headers, body = exchange(b"GET /nowhere HTTP/1.1\r\nHost: t\r\n\r\n")
    check(status == 404 and body == b"no such page", "404", status)
    status, headers, body = exchange(b"GET /w%C3%A9b HTTP/1.1\r\nHost: t\r\n\r\n")
    check(status == 404, "utf-8 path", status)
    status, headers, body = exchange(b"GET /echo?a=%26%3D+%2B HTTP/1.1\r\nHost: t\r\n\r\n")
    check(headers.get("x-query-a") == "&= +", "query decoding", headers)
    status, headers, body = exchange(b"GET /empty HTTP/1.1\r\nHost: t\r\n\r\n")
    check(status == 204 and body == b"" and "content-length" not in headers, "204", headers)

    # HEAD: the length, no body; the connection stays usable.
    with connect() as s:
        s.sendall(b"HEAD /big HTTP/1.1\r\nHost: t\r\n\r\nGET /echo?a=next HTTP/1.1\r\nHost: t\r\n\r\n")
        data = b""
        while data.count(b"\r\n\r\n") < 2:
            data += s.recv(65536)
        first, rest = data.split(b"\r\n\r\n", 1)
        check(b"Content-Length: 163840" in first, "head length", first)
        status, headers, _, _ = read_response(s, rest)
        check(status == 200 and headers.get("x-query-a") == "next", "after head", headers)

    # Keep-alive, then pipelining: answers come back in order.
    with connect() as s:
        s.sendall(b"GET /echo?a=1 HTTP/1.1\r\nHost: t\r\n\r\n")
        _, h1, _, left = read_response(s)
        s.sendall(b"GET /echo?a=2 HTTP/1.1\r\nHost: t\r\n\r\n")
        _, h2, _, left = read_response(s, left)
        check(h1.get("x-query-a") == "1" and h2.get("x-query-a") == "2", "keep-alive", (h1, h2))
        s.sendall(b"".join(b"GET /echo?a=%d HTTP/1.1\r\nHost: t\r\n\r\n" % i for i in range(5)))
        seen = []
        for _ in range(5):
            _, h, _, left = read_response(s, left)
            seen.append(h.get("x-query-a"))
        check(seen == ["0", "1", "2", "3", "4"], "pipelining", seen)

    # HTTP/1.0 needs no Host and closes; Connection: close is honored.
    with connect() as s:
        s.sendall(b"GET /echo HTTP/1.0\r\n\r\n")
        status, headers, _, _ = read_response(s)
        check(status == 200 and headers.get("connection") == "close" and closes(s), "http/1.0", headers)
    with connect() as s:
        s.sendall(b"GET /echo HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n")
        status, headers, _, _ = read_response(s)
        check(status == 200 and closes(s), "connection close", headers)

    # Refusals, each closing the connection.
    for raw, want, label in [
        (b"GET /echo HTTP/1.1\r\n\r\n", 400, "no host"),
        (b"GARBAGE\r\n\r\n", 400, "bad request line"),
        (b"GET echo HTTP/1.1\r\nHost: t\r\n\r\n", 400, "target without /"),
        (b"GET /echo HTTP/2.0\r\nHost: t\r\n\r\n", 505, "http version"),
        (b"G(T /echo HTTP/1.1\r\nHost: t\r\n\r\n", 400, "bad method"),
        (b"GET /echo HTTP/1.1\r\nHost: t\r\nBad Header: x\r\n\r\n", 400, "space in a header name"),
        (b"GET /echo HTTP/1.1\r\nHost: t\r\nX-A: 1\r\n folded\r\n\r\n", 400, "folded header"),
        (b"GET /echo HTTP/1.1\r\nHost: t\r\nX-A: a\nb\r\n\r\n", 400, "bare line feed"),
        (b"POST /echo HTTP/1.1\r\nHost: t\r\nContent-Length: 5000\r\n\r\n", 413, "body too large"),
        (b"POST /echo HTTP/1.1\r\nHost: t\r\nContent-Length: 99999999999999999999\r\n\r\n", 413, "huge length"),
        (b"POST /echo HTTP/1.1\r\nHost: t\r\nContent-Length: -1\r\n\r\n", 400, "negative length"),
        (b"POST /echo HTTP/1.1\r\nHost: t\r\nContent-Length: 3\r\nTransfer-Encoding: chunked\r\n\r\n", 400,
         "length and chunked"),
        (b"POST /echo HTTP/1.1\r\nHost: t\r\nTransfer-Encoding: gzip\r\n\r\n", 501, "unknown encoding"),
        (b"POST /echo HTTP/1.1\r\nHost: t\r\nTransfer-Encoding: chunked\r\n\r\nzz\r\n", 400, "bad chunk size"),
        (b"POST /echo HTTP/1.1\r\nHost: t\r\nTransfer-Encoding: chunked\r\n\r\n" + b"3e8\r\n" + b"x" * 1000 +
         b"\r\n1\r\nx\r\n", 413, "chunked too large"),
        (b"GET /echo HTTP/1.1\r\nHost: t\r\nX-Big: " + b"x" * 20000 + b"\r\n\r\n", 431, "headers too large"),
    ]:
        with connect() as s:
            s.sendall(raw)
            try:
                status, headers, _, _ = read_response(s)
            except (ConnectionError, OSError) as e:
                check(False, label, e)
                continue
            check(status == want and headers.get("connection") == "close" and closes(s), label, (status, headers))

    # Expect: 100-continue.
    with connect() as s:
        s.sendall(b"POST /echo HTTP/1.1\r\nHost: t\r\nContent-Length: 4\r\nExpect: 100-continue\r\n\r\n")
        interim = b""
        while b"\r\n\r\n" not in interim:
            interim += s.recv(1024)
        s.sendall(b"ping")
        status, _, body, _ = read_response(s, interim.split(b"\r\n\r\n", 1)[1])
        check(interim.startswith(b"HTTP/1.1 100 Continue\r\n\r\n") and status == 200 and body == b"ping", "100-continue",
              interim)

    # A request dropped without a reply gets 500; a held one is answered later.
    status, _, _ = exchange(b"GET /drop HTTP/1.1\r\nHost: t\r\n\r\n")
    check(status == 500, "dropped request", status)
    with connect() as waiting:
        waiting.sendall(b"GET /later HTTP/1.1\r\nHost: t\r\n\r\n")
        time.sleep(0.3)
        status, _, body = exchange(b"GET /release HTTP/1.1\r\nHost: t\r\n\r\n")
        late_status, _, late_body, _ = read_response(waiting)
        check(status == 200 and late_status == 200 and late_body == b"late", "held reply", (late_status, late_body))

    # A large response, read slowly.
    with connect() as s:
        s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
        s.sendall(b"GET /big HTTP/1.1\r\nHost: t\r\n\r\n")
        time.sleep(0.5)
        status, _, body, _ = read_response(s)
        check(status == 200 and len(body) == 163840 and body[:12] == b"012345678901", "big body", len(body))

    # Slow clients: a request that stops halfway gets 408; an idle
    # connection closes.
    with connect() as s:
        s.sendall(b"GET /echo HTTP/1.1\r\nHost: t\r\n")
        start = time.time()
        status, headers, _, _ = read_response(s)
        check(status == 408 and 1.0 < time.time() - start < 4.0, "slow request", status)
    with connect() as s:
        start = time.time()
        check(closes(s) and 2.0 < time.time() - start < 6.0, "idle connection", time.time() - start)

    # Many clients at once, through Python's own HTTP client.
    results = []
    scheme = "https" if TLS else "http"
    context = ssl.create_default_context(cafile=TLS) if TLS else None

    def fetch(i):
        try:
            url = f"{scheme}://{'localhost' if TLS else '127.0.0.1'}:{PORT}/echo?a={i}"
            with urllib.request.urlopen(url, timeout=20, context=context) as r:
                results.append(r.headers["X-Query-A"] == str(i) and r.status == 200)
        except Exception as e:  # noqa: BLE001
            results.append(e)

    threads = [threading.Thread(target=fetch, args=(i,)) for i in range(100)]
    for t in threads:
        t.start()
    for t in threads:
        t.join()
    check(results.count(True) == 100, "100 clients at once", [r for r in results if r is not True][:3])

    # A burst of connections that send nothing does not stop service.
    idle = []
    for _ in range(50):
        s = socket.create_connection((HOST, PORT), timeout=10)
        idle.append(s)
    status, _, _ = exchange(b"GET /echo HTTP/1.1\r\nHost: t\r\n\r\n")
    check(status == 200, "service beside idle connections", status)
    for s in idle:
        s.close()


# ------------------------------------------------------------------ HTTP/2 --

PREFACE = b"PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n"
# HPACK's Huffman code lengths (RFC 7541 Appendix B; the code is canonical).
HUFFMAN = [13, 23, 28, 28, 28, 28, 28, 28, 28, 24, 30, 28, 28, 30, 28, 28, 28, 28, 28, 28, 28, 28, 30, 28, 28, 28, 28,
           28, 28, 28, 28, 28, 6, 10, 10, 12, 13, 6, 8, 11, 10, 10, 8, 11, 8, 6, 6, 6, 5, 5, 5, 6, 6, 6, 6, 6, 6, 6, 7, 8,
           15, 6, 12, 10, 13, 6, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 8, 7, 8, 13, 19, 13,
           14, 6, 15, 5, 6, 5, 6, 5, 6, 6, 6, 5, 7, 7, 6, 6, 6, 5, 6, 7, 6, 5, 5, 6, 7, 7, 7, 7, 7, 15, 11, 14, 13, 28,
           20, 22, 20, 20, 22, 22, 22, 23, 22, 23, 23, 23, 23, 23, 24, 23, 24, 24, 22, 23, 24, 23, 23, 23, 23, 21, 22,
           23, 22, 23, 23, 24, 22, 21, 20, 22, 22, 23, 23, 21, 23, 22, 22, 24, 21, 22, 23, 23, 21, 21, 22, 21, 23, 22,
           23, 23, 20, 22, 22, 22, 23, 22, 22, 23, 26, 26, 20, 19, 22, 23, 22, 25, 26, 26, 26, 27, 27, 26, 24, 25, 19,
           21, 26, 27, 27, 26, 27, 24, 21, 21, 26, 26, 28, 27, 27, 27, 20, 24, 20, 21, 22, 21, 21, 23, 22, 22, 25, 25,
           24, 24, 26, 23, 26, 27, 26, 26, 27, 27, 27, 27, 27, 28, 27, 27, 27, 27, 27, 26, 30]
STATIC = [None, (":authority", ""), (":method", "GET"), (":method", "POST"), (":path", "/"), (":path", "/index.html"),
          (":scheme", "http"), (":scheme", "https"), (":status", "200"), (":status", "204"), (":status", "206"),
          (":status", "304"), (":status", "400"), (":status", "404"), (":status", "500")] + [
    (n, "") for n in "accept-charset accept-encoding accept-language accept-ranges accept access-control-allow-origin "
    "age allow authorization cache-control content-disposition content-encoding content-language content-length "
    "content-location content-range content-type cookie date etag expect expires from host if-match "
    "if-modified-since if-none-match if-range if-unmodified-since last-modified link location max-forwards "
    "proxy-authenticate proxy-authorization range referer refresh retry-after server set-cookie "
    "strict-transport-security transfer-encoding user-agent vary via www-authenticate".split()]
STATIC[16] = ("accept-encoding", "gzip, deflate")


def huffman_codes():
    order = sorted(range(257), key=lambda s: (HUFFMAN[s], s))
    codes, code, previous = {}, 0, HUFFMAN[order[0]]
    for i, symbol in enumerate(order):
        n = HUFFMAN[symbol]
        if i:
            code = (code + 1) << (n - previous)
        previous = n
        codes[symbol] = (code, n)
    return codes


CODES = huffman_codes()


def huffman(data):
    bits, n, out = 0, 0, bytearray()
    for b in data:
        code, length = CODES[b]
        bits, n = (bits << length) | code, n + length
        while n >= 8:
            n -= 8
            out.append((bits >> n) & 0xFF)
        bits &= (1 << n) - 1
    if n:
        out.append(((bits << (8 - n)) | ((1 << (8 - n)) - 1)) & 0xFF)
    return bytes(out)


def hint(value, prefix, flags):
    mask = (1 << prefix) - 1
    if value < mask:
        return bytes([flags | value])
    out = bytearray([flags | mask])
    value -= mask
    while value >= 128:
        out.append((value & 0x7F) | 0x80)
        value >>= 7
    out.append(value)
    return bytes(out)


def hstring(b, use_huffman):
    if use_huffman:
        h = huffman(b)
        return hint(len(h), 7, 0x80) + h
    return hint(len(b), 7, 0) + b


def encode(fields, use_huffman=False, index=False):
    out = b""
    for field in fields:
        if field[0] == "raw":
            out += field[1]
            continue
        name, value = field
        value = value.encode() if isinstance(value, str) else value
        out += (b"\x40" if index else b"\x00") + hstring(name.encode(), use_huffman) + hstring(value, use_huffman)
    return out


def read_int(block, p, prefix):
    mask = (1 << prefix) - 1
    value = block[p] & mask
    p += 1
    if value < mask:
        return value, p
    shift = 0
    while True:
        b = block[p]
        p += 1
        value += (b & 0x7F) << shift
        shift += 7
        if not b & 0x80:
            return value, p


def read_str(block, p):
    assert not block[p] & 0x80, "the server does not Huffman-encode"
    n, p = read_int(block, p, 7)
    return block[p:p + n].decode("latin-1"), p + n


def decode(block):
    """The server's header blocks: indexed static fields and literals."""
    fields, p = [], 0
    while p < len(block):
        b = block[p]
        if b & 0x80:
            index, p = read_int(block, p, 7)
            fields.append(STATIC[index])
        elif b & 0xE0 == 0x20:
            _, p = read_int(block, p, 5)
        else:
            index, p = read_int(block, p, 6 if b & 0xC0 == 0x40 else 4)
            if index:
                name = STATIC[index][0]
            else:
                name, p = read_str(block, p)
            value, p = read_str(block, p)
            fields.append((name, value))
    return fields


def frame(kind, flags, stream, payload=b""):
    return len(payload).to_bytes(3, "big") + bytes([kind, flags]) + stream.to_bytes(4, "big") + payload


class H2:
    def __init__(self, sock, settings=b""):
        self.s = sock
        self.buffer = b""
        self.settings = {}
        self.goaway = None
        self.pings = []
        self.largest_data = 0
        self.s.sendall(PREFACE + frame(4, 0, 0, settings))

    def send(self, kind, flags, stream, payload=b""):
        self.s.sendall(frame(kind, flags, stream, payload))

    def read(self):
        while True:
            if len(self.buffer) >= 9:
                n = int.from_bytes(self.buffer[:3], "big")
                if len(self.buffer) >= 9 + n:
                    f = (self.buffer[3], self.buffer[4], int.from_bytes(self.buffer[5:9], "big") & 0x7FFFFFFF,
                         self.buffer[9:9 + n])
                    self.buffer = self.buffer[9 + n:]
                    return f
            try:
                data = self.s.recv(65536)
            except (ConnectionError, ssl.SSLError, OSError):
                return None
            if not data:
                return None
            self.buffer += data

    def request(self, stream, method, path, fields=(), body=None, use_huffman=False, index=False, end=True):
        block = encode([(":method", method), (":scheme", "https" if TLS else "http"), (":path", path),
                        (":authority", "localhost")] + list(fields), use_huffman, index)
        self.send(1, 0x4 | (0x1 if body is None and end else 0), stream, block)
        if body is not None:
            self.send(0, 0x1 if end else 0, stream, body)

    def collect(self, streams):
        results = {s: {"block": b"", "headers": {}, "body": b"", "done": False, "reset": None} for s in streams}
        while not all(r["done"] for r in results.values()):
            f = self.read()
            if f is None:
                break
            kind, flags, stream, payload = f
            if kind == 4 and not flags & 1:
                for i in range(0, len(payload), 6):
                    self.settings[int.from_bytes(payload[i:i + 2], "big")] = int.from_bytes(payload[i + 2:i + 6], "big")
                self.send(4, 1, 0)
            elif kind == 6:
                if flags & 1:
                    self.pings.append(payload)
            elif kind == 7:
                self.goaway = (int.from_bytes(payload[:4], "big"), int.from_bytes(payload[4:8], "big"))
                break
            elif stream in results:
                r = results[stream]
                if kind in (1, 9):
                    r["block"] += payload
                    if flags & 0x4:
                        r["headers"] = dict(decode(r["block"]))
                    if flags & 0x1:
                        r["done"] = True
                elif kind == 0:
                    r["body"] += payload
                    self.largest_data = max(self.largest_data, len(payload))
                    if payload:
                        self.send(8, 0, 0, len(payload).to_bytes(4, "big"))
                        if not flags & 1:
                            self.send(8, 0, stream, len(payload).to_bytes(4, "big"))
                    if flags & 0x1:
                        r["done"] = True
                elif kind == 3:
                    r["reset"] = int.from_bytes(payload, "big")
                    r["done"] = True
        return results

    def until_goaway(self):
        while self.goaway is None:
            f = self.read()
            if f is None:
                return None
            if f[0] == 7:
                self.goaway = (int.from_bytes(f[3][:4], "big"), int.from_bytes(f[3][4:8], "big"))
        return self.goaway[1]

    def close(self):
        self.s.close()


def h2_connect(settings=b""):
    return H2(connect(("h2",)) if TLS else socket.create_connection((HOST, PORT), timeout=10), settings)


def h2_tests():
    c = h2_connect()
    if TLS:
        check(c.s.selected_alpn_protocol() == "h2", "alpn picks h2", c.s.selected_alpn_protocol())
    # A request with Huffman-coded headers and split cookies.
    c.request(1, "GET", "/echo?a=x%20y", [("user-agent", "probe/1.0 with Huffman!"), ("cookie", "a=1"), ("cookie", "b=2")],
              use_huffman=True)
    r = c.collect([1])[1]
    h = r["headers"]
    check(h.get(":status") == "200" and h.get("x-query-a") == "x y" and h.get("x-protocol") == "HTTP/2", "h2 get", h)
    check(h.get("x-agent") == "probe/1.0 with Huffman!" and h.get("x-host") == "localhost", "huffman headers", h)
    check(h.get("x-cookie") == "a=1; b=2", "split cookies joined", h)
    check("x-method" in h and "X-Method" not in h and h.get("content-type") == "text/plain; charset=utf-8",
          "lower-case names", h)
    check(c.settings.get(3) == 100 and c.settings.get(2) == 0, "server settings", c.settings)

    # A body in several DATA frames, one padded.
    c.request(3, "POST", "/echo", body=None, end=False)
    c.send(0, 0, 3, b"hel")
    c.send(0, 0x8, 3, bytes([3]) + b"lo " + b"\0\0\0")
    c.send(0, 0x1, 3, b"world")
    r = c.collect([3])[3]
    check(r["headers"].get(":status") == "200" and r["body"] == b"hello world", "h2 body", r["body"])

    # Twenty streams at once, answered each on its own.
    ids = list(range(5, 45, 2))
    for i in ids:
        c.request(i, "GET", f"/echo?a={i}")
    rs = c.collect(ids)
    check(all(rs[i]["headers"].get("x-query-a") == str(i) for i in ids), "concurrent streams",
          [rs[i]["headers"].get("x-query-a") for i in ids][:5])

    # A response larger than the default window; HEAD; 204; dropped; held.
    c.request(45, "GET", "/big")
    r = c.collect([45])[45]
    check(len(r["body"]) == 163840 and r["body"][:4] == b"0123", "h2 big body over flow control", len(r["body"]))
    c.request(47, "HEAD", "/big")
    r = c.collect([47])[47]
    check(r["headers"].get("content-length") == "163840" and r["body"] == b"", "h2 head", r)
    c.request(49, "GET", "/empty")
    r = c.collect([49])[49]
    check(r["headers"].get(":status") == "204" and "content-length" not in r["headers"], "h2 204", r["headers"])
    c.request(51, "GET", "/drop")
    check(c.collect([51])[51]["headers"].get(":status") == "500", "h2 dropped request")
    c.request(53, "GET", "/later")
    time.sleep(0.3)
    c.request(55, "GET", "/release")
    rs = c.collect([53, 55])
    check(rs[53]["body"] == b"late" and rs[55]["body"] == b"released", "h2 held reply", rs[53]["body"])

    # Bodies too large: declared, and not declared.
    c.request(57, "POST", "/echo", [("content-length", "5000")], end=False)
    check(c.collect([57])[57]["headers"].get(":status") == "413", "h2 declared body too large")
    c.request(59, "POST", "/echo", end=False)
    for _ in range(3):
        c.send(0, 0, 59, b"x" * 400)
    check(c.collect([59])[59]["headers"].get(":status") == "413", "h2 body too large")

    # HPACK's dynamic table: indexed once, then referred to.
    c.request(61, "GET", "/echo", [("user-agent", "remembered")], index=True)
    c.collect([61])
    c.send(1, 0x5, 63, encode([(":method", "GET"), (":scheme", "https" if TLS else "http"), (":path", "/echo"),
                               (":authority", "localhost"), ("raw", bytes([0x80 | 62]))]))
    check(c.collect([63])[63]["headers"].get("x-agent") == "remembered", "dynamic table")

    # A header block in HEADERS and CONTINUATION.
    block = encode([(":method", "GET"), (":scheme", "https" if TLS else "http"), (":path", "/echo?a=cont"),
                    (":authority", "localhost")])
    c.send(1, 0x1, 65, block[:5])
    c.send(9, 0x4, 65, block[5:])
    check(c.collect([65])[65]["headers"].get("x-query-a") == "cont", "continuation")

    # Malformed requests reset their stream; the connection goes on.
    c.request(67, "GET", "/echo", [("X-Upper", "1")])
    c.send(1, 0x5, 69, encode([(":method", "GET"), (":scheme", "http"), (":authority", "x")]))
    c.request(71, "GET", "/echo", [("connection", "keep-alive")])
    rs = c.collect([67, 69, 71])
    check([rs[i]["reset"] for i in (67, 69, 71)] == [1, 1, 1], "malformed requests reset",
          [rs[i]["reset"] for i in (67, 69, 71)])
    c.send(6, 0, 0, b"12345678")
    c.request(73, "GET", "/echo?a=after")
    check(c.collect([73])[73]["headers"].get("x-query-a") == "after" and c.pings == [b"12345678"], "ping, then on")

    # A request that stops arriving gets 408.
    c.request(75, "POST", "/echo", end=False)
    start = time.time()
    r = c.collect([75])[75]
    check(r["headers"].get(":status") == "408" and 1.0 < time.time() - start < 4.0, "h2 slow request", r)
    c.close()

    # A small window from the client: data in pieces that fit it.
    c = h2_connect((4).to_bytes(2, "big") + (1000).to_bytes(4, "big"))
    c.request(1, "GET", "/big")
    r = c.collect([1])[1]
    check(len(r["body"]) == 163840 and c.largest_data <= 1000, "client's small window", (len(r["body"]), c.largest_data))
    c.close()

    # Connection errors: GOAWAY with the reason.
    for label, send, code in [
        ("bad hpack index", lambda c: c.send(1, 0x5, 1, bytes([0x80 | 100])), 9),
        ("frame too large", lambda c: c.send(0, 0, 1, b"x" * 20000), 6),
        ("data on stream 0", lambda c: c.send(0, 0, 0, b"x"), 1),
        ("even stream id", lambda c: c.request(2, "GET", "/echo"), 1),
        ("push from a client", lambda c: c.send(5, 0x4, 1, b"\0\0\0\2"), 1),
        ("window overflow", lambda c: c.send(8, 0, 0, (0x7FFFFFFF).to_bytes(4, "big")), 3),
    ]:
        c = h2_connect()
        send(c)
        check(c.until_goaway() == code, label, c.goaway)
        c.close()

    # Rapid reset: streams opened and reset over and over.
    c = h2_connect()
    try:
        for i in range(1, 801, 2):
            c.request(i, "POST", "/echo", end=False)
            c.send(3, 0, i, (8).to_bytes(4, "big"))
    except OSError:
        pass  # the server stopped reading: it said GOAWAY
    check(c.until_goaway() == 11, "rapid reset", c.goaway)
    c.close()


def curl_tests(ca):
    """HTTP/2 from curl and nghttp2, where curl speaks it."""
    curl = shutil.which("curl")
    if not curl or "HTTP2" not in subprocess.run([curl, "-V"], capture_output=True, text=True).stdout:
        return False
    scheme = ["--http2", "--cacert", ca, f"https://localhost:{PORT}"] if TLS else \
        ["--http2-prior-knowledge", f"http://127.0.0.1:{PORT}"]
    base = scheme[-1]
    agent = "curl test agent with a long value to Huffman-code " * 3
    out = subprocess.run([curl, "-s", "-D", "-", "-A", agent, "-H", "Cookie: z=9", "-d", "posted body",
                          *scheme[:-1], base + "/echo?a=curl%21"], capture_output=True, text=True, timeout=30)
    head = out.stdout.lower()
    check(out.returncode == 0 and head.startswith("http/2 200") and "x-query-a: curl!" in head and
          f"x-agent: {agent.strip().lower()}\n" in head.replace("\r", "") and out.stdout.endswith("posted body"), "curl http/2", out.stdout[:300])
    out = subprocess.run([curl, "-s", "-o", "-", *scheme[:-1], base + "/big", base + "/big", base + "/echo?a=3"],
                         capture_output=True, timeout=30)
    check(out.returncode == 0 and len(out.stdout) == 2 * 163840, "curl reuses the connection", len(out.stdout))
    return True


def run(*command, cwd=None, timeout=300):
    result = subprocess.run(command, cwd=cwd, capture_output=True, text=True, encoding="utf-8", errors="replace",
                            timeout=timeout)
    if result.returncode != 0:
        raise RuntimeError(f"{command}: {result.stdout}{result.stderr}")
    return result


def make_certificates(openssl, directory):
    """A test CA, and a certificate for localhost signed by it."""
    def ssl_run(*arguments):
        run(openssl, *arguments, cwd=directory)
    curve = ["-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:P-256", "-nodes"]
    ssl_run("req", "-x509", *curve, "-keyout", "ca.key", "-out", "ca.pem", "-days", "2", "-subj", "/CN=Duck Test CA",
            "-addext", "keyUsage=critical,keyCertSign,cRLSign", "-addext", "basicConstraints=critical,CA:TRUE")
    ssl_run("req", *curve, "-keyout", "server.key", "-out", "server.csr", "-subj", "/CN=localhost")
    (Path(directory) / "ext.cnf").write_text("subjectAltName=DNS:localhost,IP:127.0.0.1\nbasicConstraints=CA:FALSE\n"
                                             "extendedKeyUsage=serverAuth\nkeyUsage=critical,digitalSignature\n")
    ssl_run("x509", "-req", "-in", "server.csr", "-CA", "ca.pem", "-CAkey", "ca.key", "-CAcreateserial", "-out",
            "server.pem", "-days", "2", "-extfile", "ext.cnf")
    root = Path(directory)
    (root / "chain.pem").write_bytes((root / "server.pem").read_bytes() + (root / "ca.pem").read_bytes())


def phase(directory, name, arguments):
    global PORT, PHASE
    PHASE = name
    server = subprocess.Popen([str(Path(directory) / "server.exe"), *arguments], cwd=directory, stdout=subprocess.PIPE,
                              stderr=subprocess.PIPE, text=True)
    try:
        line = server.stdout.readline().strip()
        if not line.isdigit():
            raise SystemExit(f"the {name} server did not start: {line}{server.stderr.read()}")
        PORT = int(line)
        http1_tests()
        h2_tests()
        curl = curl_tests(str(Path(directory) / "ca.pem"))
        if TLS:
            status, _, body = exchange(b"GET /reload HTTP/1.1\r\nHost: t\r\n\r\n")
            check(body == b"1", "certificate reload", body)
            status, _, body = exchange(b"GET /reload-bad HTTP/1.1\r\nHost: t\r\n\r\n")
            check(body.startswith(b"0 ") and len(body) > 10, "bad certificate refused", body)
            status, _, _ = exchange(b"GET /echo HTTP/1.1\r\nHost: t\r\n\r\n")
            check(status == 200, "serving after reloads", status)
            # A plain-HTTP client on the HTTPS port is turned away.
            with socket.create_connection((HOST, PORT), timeout=10) as s:
                s.sendall(b"GET /echo HTTP/1.1\r\nHost: t\r\n\r\n")
                check(closes(s), "plain http to https port")
        if server.poll() is not None:
            raise SystemExit(f"the {name} server stopped during the tests: exit {server.returncode} "
                             f"{server.stderr.read()}\n" + "\n".join(failures))
        status, _, body = exchange(b"GET /quit HTTP/1.1\r\nHost: t\r\n\r\n")
        check(status == 200 and body == b"bye", "quit", body)
        check(server.wait(timeout=20) == 0, "the server exits cleanly", server.returncode)
        return curl
    finally:
        if server.poll() is None:
            server.kill()
            server.wait()


def main():
    global TLS
    parser = argparse.ArgumentParser()
    parser.add_argument("--compiler", required=True)
    parser.add_argument("--clang", required=True)
    parser.add_argument("--openssl", help="makes the test certificates; without it only plain HTTP is tested")
    args = parser.parse_args()
    link = [] if os.name == "nt" else ["-fuse-ld=lld"]

    directory = tempfile.mkdtemp()
    try:
        root = Path(directory)
        (root / "server.dk").write_text(PROGRAM, encoding="utf-8")
        run(args.compiler, "server.dk", "-o", "server.ll", cwd=directory)
        run(args.clang, "-Wno-override-module", "server.ll", *link, "-o", "server.exe", cwd=directory)
        curl = phase(directory, "http", [])
        if args.openssl:
            make_certificates(args.openssl, directory)
            TLS = str(root / "ca.pem")
            curl = phase(directory, "https", ["chain.pem", "server.key"]) and curl
        if failures:
            raise SystemExit("HttpServer checks failed:\n" + "\n".join(failures))
        print(f"HttpServer: {len(checked)} checks passed" + ("" if args.openssl else " (no TLS: give --openssl)") +
              ("" if curl else " (no HTTP/2 curl here)"))
    finally:
        shutil.rmtree(directory, ignore_errors=True)


if __name__ == "__main__":
    main()
