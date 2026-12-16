"""Tests HTTP/3 of Duck's HttpServer with a client built on aioquic, a QUIC
written by others. The frames and header blocks are written here, so requests
can also be wrong in every way the server must refuse. The program it runs is
http_server.py's. Needs aioquic (pip install aioquic); without it the test
says so and is skipped."""
import argparse
import os
import random
import shutil
import socket
import ssl
import subprocess
import sys
import tempfile
import threading
import time
import traceback
from pathlib import Path

try:
    from aioquic.buffer import Buffer, encode_uint_var
    from aioquic.h3.connection import H3Connection
    from aioquic.h3.events import DataReceived, HeadersReceived
    from aioquic.quic import events
    from aioquic.quic.configuration import QuicConfiguration
    from aioquic.quic.connection import QuicConnection
    import pylsqpack
except ImportError:
    print("skipped: HTTP/3 is tested with aioquic, which this Python does not have")
    sys.exit(77)

sys.path.insert(0, str(Path(__file__).resolve().parent))
import http_server  # noqa: E402

failures, checked = [], []
CA = ""
HOST = "127.0.0.1"
PORT = 0


def check(ok, label, detail=""):
    checked.append(label)
    if not ok:
        failures.append(f"{label}: {detail}")


def frame(kind, payload=b""):
    return encode_uint_var(kind) + encode_uint_var(len(payload)) + payload


def qint(value, prefix, flags):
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


def qpack(fields):
    """Literal fields with literal names, or raw bytes."""
    out = b"\0\0"
    for field in fields:
        if isinstance(field, bytes):
            out += field
            continue
        name, value = (x.encode("latin-1") if isinstance(x, str) else x for x in field)
        out += qint(len(name), 3, 0x20) + name + qint(len(value), 7, 0) + value
    return out


def pseudo(method="GET", path="/echo", scheme="https", authority="localhost"):
    return [(":method", method), (":scheme", scheme), (":path", path), (":authority", authority)]


class Client:
    def __init__(self, loss=0.0, control=True, retries=0, **options):
        configuration = QuicConfiguration(is_client=True, alpn_protocols=["h3"], server_name="localhost",
                                          max_datagram_frame_size=65536, **options)
        configuration.load_verify_locations(CA)
        self.quic = QuicConnection(configuration=configuration)
        self.address = (HOST, PORT)
        self.random = random.Random(7)
        self.loss = loss
        self.open_socket()
        self.streams = {}      # id -> bytes
        self.ended = set()
        self.reset = {}
        self.stopped = {}
        self.datagrams = []
        self.closed = None     # the code
        self.ready = False
        self.decoder = pylsqpack.Decoder(0, 0)
        self.quic.connect(self.address, now=time.time())
        self.pump(lambda: self.ready or self.closed is not None)
        if not self.ready:
            raise ConnectionError(f"no handshake: {self.closed}")
        if control:
            self.control = self.uni(0, frame(4, b""))
            self.flush()

    def open_socket(self):
        self.socket = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.socket.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1 << 20)
        self.socket.bind(("127.0.0.1" if HOST == "127.0.0.1" else "", 0))

    def migrate(self):
        self.socket.close()
        self.open_socket()

    def flush(self):
        for data, _ in self.quic.datagrams_to_send(now=time.time()):
            if self.random.random() >= self.loss:
                self.socket.sendto(data, self.address)

    def pump(self, until, timeout=10.0):
        end = time.time() + timeout
        while not until():
            self.flush()
            now = time.time()
            if now >= end:
                return False
            timer = self.quic.get_timer()
            self.socket.settimeout(max(0.0005, min(end - now, (timer - now) if timer else 1.0)))
            try:
                data, address = self.socket.recvfrom(65536)
                if self.random.random() >= self.loss:
                    self.quic.receive_datagram(data, address, now=time.time())
            except (socket.timeout, BlockingIOError, ConnectionResetError):
                pass
            if (timer := self.quic.get_timer()) and timer <= time.time():
                self.quic.handle_timer(now=time.time())
            while (event := self.quic.next_event()) is not None:
                self.event(event)
        self.flush()
        return True

    def event(self, e):
        if isinstance(e, events.HandshakeCompleted):
            self.ready = True
        elif isinstance(e, events.StreamDataReceived):
            self.streams[e.stream_id] = self.streams.get(e.stream_id, b"") + e.data
            if e.end_stream:
                self.ended.add(e.stream_id)
        elif isinstance(e, events.StreamReset):
            self.reset[e.stream_id] = e.error_code
        elif isinstance(e, events.StopSendingReceived):
            self.stopped[e.stream_id] = e.error_code
        elif isinstance(e, events.DatagramFrameReceived):
            self.datagrams.append(e.data)
        elif isinstance(e, events.ConnectionTerminated):
            self.closed = e.error_code

    # Streams -------------------------------------------------------------

    def uni(self, kind, data=b"", end=False):
        stream = self.quic.get_next_available_stream_id(is_unidirectional=True)
        self.quic.send_stream_data(stream, encode_uint_var(kind) + data, end)
        return stream

    def send(self, data, end=True, stream=None):
        if stream is None:
            stream = self.quic.get_next_available_stream_id()
        self.quic.send_stream_data(stream, data, end)
        self.flush()
        return stream

    def request(self, method, path, fields=(), body=None, end=True):
        data = frame(1, qpack(pseudo(method, path) + list(fields)))
        if body is not None:
            data += frame(0, body)
        return self.send(data, end)

    def done(self, stream):
        return stream in self.ended or stream in self.reset or self.closed is not None

    def response(self, stream, timeout=15.0):
        """(status, headers, body); the status is None without an answer."""
        self.pump(lambda: self.done(stream), timeout)
        data, p, headers, body = self.streams.get(stream, b""), 0, {}, b""
        while p < len(data):
            buffer = Buffer(data=data[p:])
            kind, size = buffer.pull_uint_var(), buffer.pull_uint_var()
            start = p + buffer.tell()
            payload = data[start:start + size]
            if kind == 1:
                _, fields = self.decoder.feed_header(stream, payload)
                headers = {k.decode(): v.decode("latin-1") for k, v in fields}
            elif kind == 0:
                body += payload
            p = start + size
        status = headers.get(":status")
        return int(status) if status else None, headers, body

    def get(self, path, **options):
        return self.response(self.request("GET", path, **options))

    def settings(self):
        self.pump(lambda: any(i % 4 == 3 and len(d) > 2 for i, d in self.streams.items()), 5)
        for i, data in self.streams.items():
            if i % 4 == 3 and data[:1] == b"\0":
                buffer = Buffer(data=data[1:])
                buffer.pull_uint_var()
                end = buffer.pull_uint_var() + buffer.tell()
                found = {}
                while buffer.tell() < end:
                    key = buffer.pull_uint_var()
                    found[key] = buffer.pull_uint_var()
                return found
        return {}

    def close_code(self, timeout=6.0):
        self.pump(lambda: self.closed is not None, timeout)
        return self.closed

    def close(self):
        self.quic.close()
        self.flush()
        self.socket.close()


# ------------------------------------------------------------------- checks --


def good_requests():
    c = Client()
    status, h, body = c.response(c.request("GET", "/echo?a=x%20y&b", [("user-agent", "probe"), ("cookie", "a=1"), ("cookie", "b=2")]))
    check(status == 200 and h.get("x-query-a") == "x y" and h.get("x-has-b") == "1", "get", h)
    check(h.get("x-protocol") == "HTTP/3" and h.get("x-method") == "GET" and h.get("x-host") == "localhost", "request", h)
    check(h.get("x-agent") == "probe" and h.get("x-cookie") == "a=1; b=2", "request headers", h)
    check(h.get("x-injection-refused") == "1" and "injected" not in h, "header injection", h)
    check(h.get("content-type") == "text/plain; charset=utf-8" and all(k == k.lower() for k in h), "response headers", h)
    found = c.settings()
    check(found.get(8) == 1 and found.get(0x33) == 1 and found.get(6) == 16384 and found.get(0xC671706A), "settings", found)

    # Huffman and the static table, as pylsqpack writes them.
    encoder = pylsqpack.Encoder()
    _, block = encoder.encode(400, [(k.encode(), v.encode()) for k, v in pseudo(path="/echo?a=huff") + [("user-agent", "Huffman! 1.0~")]])
    status, h, _ = c.response(c.send(frame(1, block)))
    check(status == 200 and h.get("x-query-a") == "huff" and h.get("x-agent") == "Huffman! 1.0~", "huffman", h)

    # Bodies: whole, in many frames and packets, with trailers, with a length.
    status, _, body = c.response(c.request("POST", "/echo", body=b"hello world"))
    check(status == 200 and body == b"hello world", "body", body)
    stream = c.send(frame(1, qpack(pseudo("POST"))), end=False)
    for byte in frame(0, b"one ") + frame(0x21, b"grease") + frame(0, b"") + frame(0, b"two"):
        c.send(bytes([byte]), end=False, stream=stream)
    c.send(frame(1, qpack([("x-trailer", "1")])), stream=stream)
    status, _, body = c.response(stream)
    check(status == 200 and body == b"one two", "body byte by byte, with trailers", body)
    status, _, body = c.response(c.request("POST", "/echo", [("content-length", "4")], body=b"four"))
    check(status == 200 and body == b"four", "content-length", body)

    status, _, body = c.get("/nowhere")
    check(status == 404 and body == b"no such page", "404", status)
    status, h, body = c.get("/big")
    check(status == 200 and len(body) == 163840 and h.get("content-length") == "163840", "big body", len(body))
    status, h, body = c.response(c.request("HEAD", "/big"))
    check(status == 200 and h.get("content-length") == "163840" and body == b"", "head", h)
    status, h, body = c.get("/empty")
    check(status == 204 and body == b"" and "content-length" not in h, "204", h)
    check(c.get("/drop")[0] == 500, "dropped request")
    held = c.request("GET", "/later")
    c.pump(lambda: False, 0.3)
    status, _, body = c.get("/release")
    check(body == b"released" and c.response(held)[2] == b"late", "held reply", body)

    ids = [c.request("GET", f"/echo?a={i}") for i in range(80)]
    answers = [c.response(i)[1].get("x-query-a") for i in ids]
    check(answers == [str(i) for i in range(80)], "80 requests at once", answers[:5])
    total = sum(c.get(f"/echo?a={i}")[0] == 200 for i in range(300))
    check(total == 300, "more requests than streams at a time", total)

    # aioquic's own HTTP/3, over the same QUIC.
    c.close()
    c = Client(control=False)
    h3, seen = H3Connection(c.quic), {}
    plain = c.event

    def event(e):
        plain(e)
        for x in h3.handle_event(e):
            if isinstance(x, HeadersReceived):
                seen.update(x.headers)
            elif isinstance(x, DataReceived):
                seen[b"body"] = seen.get(b"body", b"") + x.data
    c.event = event
    stream = c.quic.get_next_available_stream_id()
    h3.send_headers(stream, [(k.encode(), v.encode()) for k, v in pseudo("POST")])
    h3.send_data(stream, b"from aioquic", True)
    c.pump(lambda: c.done(stream))
    check(seen.get(b":status") == b"200" and seen.get(b"body") == b"from aioquic", "aioquic's HTTP/3", seen)
    c.close()


def limits():
    c = Client()
    check(c.response(c.request("POST", "/echo", [("content-length", "5000")], end=False))[0] == 413, "declared body too large")
    check(c.response(c.request("POST", "/echo", body=b"x" * 1200, end=False))[0] == 413, "body too large")
    check(c.response(c.request("GET", "/echo", [("x-big", "x" * 20000)]))[0] == 431, "headers too large")
    check(c.response(c.send(encode_uint_var(1) + encode_uint_var(1 << 40), end=False))[0] == 431, "headers declared huge")
    check(c.response(c.request("CONNECT", "/"))[0] is None, "connect with a path")
    check(c.response(c.send(frame(1, qpack([(":method", "CONNECT"), (":authority", "x:1")]))))[0] == 501, "connect")
    check(c.response(c.send(frame(1, qpack(pseudo(path="echo")))))[0] == 400, "target without /")
    start = time.time()
    check(c.response(c.request("POST", "/echo", end=False))[0] == 408 and 1 < time.time() - start < 4, "slow request", time.time() - start)
    check(c.get("/echo?a=on")[1].get("x-query-a") == "on", "the connection goes on")
    c.close()
    c = Client()
    c.get("/echo")
    start = time.time()
    c.close_code(10)
    check(c.closed is not None and 2 < time.time() - start < 8, "idle connection", (c.closed, time.time() - start))


def malformed_requests():
    """Each ends its own stream, with H3_MESSAGE_ERROR unless it says otherwise."""
    c = Client()
    good = pseudo()
    cases = [
        ("upper case", good + [("X-Upper", "1")]),
        ("no path", [f for f in good if f[0] != ":path"]),
        ("no scheme", [f for f in good if f[0] != ":scheme"]),
        ("no method", good[1:]),
        ("empty path", [(k, "" if k == ":path" else v) for k, v in good]),
        ("two paths", good + [(":path", "/b")]),
        ("unknown pseudo-header", good + [(":what", "1")]),
        ("pseudo-header after a field", good[:3] + [("a", "b")] + good[3:]),
        ("response pseudo-header", good + [(":status", "200")]),
        ("connection", good + [("connection", "close")]),
        ("transfer-encoding", good + [("transfer-encoding", "chunked")]),
        ("te", good + [("te", "gzip")]),
        ("line feed in a value", good + [("a", "b\nc")]),
        ("nul in a value", good + [("a", "b\0c")]),
        ("space in a name", good + [("a b", "c")]),
        ("empty name", good + [("", "c")]),
        ("negative length", good + [("content-length", "-1")]),
        ("two lengths", good + [("content-length", "1"), ("content-length", "2")]),
        ("protocol without connect", good + [(":protocol", "webtransport")]),
    ]
    for label, fields in cases:
        stream = c.send(frame(1, qpack(fields)))
        status, _, _ = c.response(stream, 5)
        check(c.reset.get(stream) == 0x10E or status == 400, label, (c.reset.get(stream), status, c.closed))
    for label, data, code in [
        ("shorter than its length", frame(1, qpack(good + [("content-length", "5")])) + frame(0, b"abc"), 0x10E),
        ("longer than its length", frame(1, qpack(good + [("content-length", "2")])) + frame(0, b"abc"), 0x10E),
        ("pseudo-header in trailers", frame(1, qpack(pseudo("POST"))) + frame(1, qpack([(":path", "/")])), 0x10E),
        ("no request", b"", 0x10D),
        ("only an unknown frame", frame(0x21, b"x"), 0x10D),
    ]:
        stream = c.send(data)
        status, _, _ = c.response(stream, 5)
        check(c.reset.get(stream) == code or status == 400, label, (c.reset.get(stream), status, c.closed))
    check(c.get("/echo?a=after")[1].get("x-query-a") == "after", "the connection goes on after malformed requests", c.closed)
    c.close()


def connection_errors():
    get = qpack(pseudo())

    def control(data):
        return lambda c: c.uni(0, data)
    settings = frame(4, b"")
    for label, send, code in [
        ("data before headers", lambda c: c.send(frame(0, b"x")), 0x105),
        ("data after trailers", lambda c: c.send(frame(1, qpack(pseudo("POST"))) + frame(1, qpack([("a", "b")])) + frame(0, b"x")), 0x105),
        ("settings on a request", lambda c: c.send(frame(4)), 0x105),
        ("push promise from a client", lambda c: c.send(frame(5, b"\0" + get)), 0x105),
        ("an HTTP/2 frame", lambda c: c.send(frame(6, b"12345678")), 0x105),
        ("a frame cut short", lambda c: c.send(encode_uint_var(1) + b"\x20abc"), 0x106),
        ("a frame type cut short", lambda c: c.send(b"\x80"), 0x106),
        ("no settings first", control(frame(0xD, b"\0")), 0x10A),
        ("settings twice", control(settings + settings), 0x105),
        ("data on the control stream", control(settings + frame(0, b"x")), 0x105),
        ("an HTTP/2 setting", control(frame(4, b"\x02\x01")), 0x109),
        ("a setting twice", control(frame(4, b"\x21\x01\x21\x01")), 0x109),
        ("settings cut short", control(frame(4, b"\x21")), 0x106),
        ("a huge settings frame", control(encode_uint_var(4) + encode_uint_var(1 << 30)), 0x107),
        ("two control streams", lambda c: (c.uni(0, settings), c.uni(0, settings)), 0x103),
        ("control stream closed", lambda c: c.uni(0, settings, end=True), 0x104),
        ("two encoder streams", lambda c: (c.uni(2), c.uni(2)), 0x103),
        ("decoder stream closed", lambda c: c.uni(3, end=True), 0x104),
        ("a push stream", lambda c: c.uni(1), 0x103),
        ("dynamic table reference", lambda c: c.send(frame(1, b"\x02\x00\x80")), 0x200),
        ("static index too large", lambda c: c.send(frame(1, b"\0\0" + qint(99, 6, 0xC0))), 0x200),
        ("header block cut short", lambda c: c.send(frame(1, get[:-3])), 0x200),
        ("bad huffman padding", lambda c: c.send(frame(1, b"\0\0" + b"\x21a" + b"\x81\x00")), 0x200),
        ("a datagram of nothing", lambda c: c.quic.send_datagram_frame(b""), 0x33),
    ]:
        c = Client(control=False)
        send(c)
        check(c.close_code(5) == code, label, c.closed)
        c.close()
    c = Client()
    c.uni(0x21 * 31 + 2, b"grease")
    check(c.get("/echo")[0] == 200, "an unknown stream type is ignored", c.closed)
    c.close()


def floods():
    # Rapid reset.
    c = Client()
    try:
        for _ in range(30):
            for _ in range(20):
                stream = c.request("POST", "/echo", end=False)
                c.quic.reset_stream(stream, 0x10C)
            c.pump(lambda: c.closed is not None, 0.1)
    except Exception:  # noqa: BLE001 - closed underneath us
        pass
    check(c.close_code() == 0x107, "rapid reset", c.closed)
    c.close()

    # Garbage, and packets cut short, do not disturb anyone.
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    generator = random.Random(3)
    for i in range(3000):
        data = bytes(generator.getrandbits(8) for _ in range(generator.choice([1, 5, 21, 50, 300, 1200])))
        if i % 3 == 0:
            data = b"\xc0\0\0\0\1\x08" + data
        s.sendto(data, (HOST, PORT))
    c = Client()
    check(c.get("/echo")[0] == 200, "service after garbage")
    c.close()

    # Version negotiation: an unknown version is answered with the known ones.
    s.settimeout(3)
    s.sendto(b"\xc0\x1a\x2a\x3a\x4a\x08" + b"12345678" + b"\x08" + b"abcdefgh" + bytes(1200), (HOST, PORT))
    try:
        while True:
            answer = s.recv(2000)
            if answer[1:5] == bytes(4) and answer[6:14] == b"abcdefgh":
                break
        check(b"\0\0\0\1" in answer[14:], "version negotiation", answer)
    except (socket.timeout, OSError) as e:
        check(False, "version negotiation", e)
    s.close()

    # Many half-open handshakes: later clients prove their address, and get in.
    sockets = []
    for _ in range(100):
        configuration = QuicConfiguration(is_client=True, alpn_protocols=["h3"], server_name="localhost")
        quic = QuicConnection(configuration=configuration)
        quic.connect((HOST, PORT), now=time.time())
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        for data, _ in quic.datagrams_to_send(now=time.time()):
            s.sendto(data, (HOST, PORT))
        sockets.append(s)
    time.sleep(0.3)
    c = Client()
    check(c.get("/echo")[0] == 200 and c.quic._retry_source_connection_id is not None, "retry under load",
          c.quic._retry_source_connection_id)
    c.close()
    for s in sockets:
        s.close()


def rough_networks():
    c = Client(loss=0.1)
    good = 0
    for i in range(10):
        status, _, body = c.response(c.request("GET", "/big"), 30)
        good += status == 200 and len(body) == 163840
    check(good == 10, "a tenth of the packets lost", good)
    c.close()

    c = Client()
    c.get("/echo")
    ok = 0
    for i in range(3):
        c.migrate()
        ok += c.response(c.request("GET", f"/echo?a={i}"))[1].get("x-query-a") == str(i)
    stream = c.request("GET", "/big")
    c.pump(lambda: len(c.streams.get(stream, b"")) > 20000)
    c.migrate()
    c.request("GET", "/echo")  # something to send from there
    check(ok == 3 and len(c.response(stream)[2]) == 163840, "the client's address changes", ok)
    c.quic.request_key_update()
    check(c.get("/echo")[0] == 200, "key update")
    c.close()

    results = []

    def client(i):
        try:
            c = Client()
            results.append(all(c.get(f"/echo?a={i}-{n}")[1].get("x-query-a") == f"{i}-{n}" for n in range(5)))
            c.close()
        except Exception as e:  # noqa: BLE001
            results.append(e)
    threads = [threading.Thread(target=client, args=(i,)) for i in range(40)]
    for t in threads:
        t.start()
    for t in threads:
        t.join()
    check(results.count(True) == 40, "40 clients at once", [r for r in results if r is not True][:3])


def beside_tcp():
    """What HTTP/1.1 and HTTP/2 clients learn, and certificates."""
    http_server.HOST, http_server.PORT, http_server.TLS = HOST, PORT, CA
    _, h, _ = http_server.exchange(b"GET /echo HTTP/1.1\r\nHost: t\r\n\r\n")
    check(f'h3=":{PORT}"' in h.get("alt-svc", ""), "alt-svc over HTTP/1.1", h)
    two = http_server.h2_connect()
    two.request(1, "GET", "/echo")
    h = two.collect([1])[1]["headers"]
    check(f'h3=":{PORT}"' in h.get("alt-svc", ""), "alt-svc over HTTP/2", h)
    two.close()
    c = Client()
    check("alt-svc" not in c.get("/echo")[1], "no alt-svc over HTTP/3")
    check(c.get("/reload")[2] == b"1" and c.get("/echo")[0] == 200, "certificate reload")
    check(c.get("/reload-bad")[2].startswith(b"0 "), "bad certificate refused")
    c.close()
    c = Client()
    check(c.get("/echo")[0] == 200, "new connections after reloads")
    c.close()


# What sessions need that WebTransport between Duck programs never shows.


def connect_fields(path="/echo", protocol="webtransport"):
    return [(":method", "CONNECT"), (":protocol", protocol), (":scheme", "https"), (":authority", "localhost"), (":path", path)]


def capsule(kind, payload=b""):
    return frame(0, encode_uint_var(kind) + encode_uint_var(len(payload)) + payload)


def status_of(c, stream):
    c.pump(lambda: len(c.streams.get(stream, b"")) > 3 or c.done(stream), 5)
    data = c.streams.get(stream, b"")
    if data[:1] != b"\1":
        return None
    buffer = Buffer(data=data[1:])
    size = buffer.pull_uint_var()
    _, fields = c.decoder.feed_header(stream, buffer.pull_bytes(size))
    return int(dict(fields)[b":status"])


def open_session(c, path="/echo"):
    stream = c.send(frame(1, qpack(connect_fields(path))), end=False)
    return stream, status_of(c, stream)


def line(c, session, data, end=True, kind=0x41):
    return c.send(encode_uint_var(kind) + encode_uint_var(session) + data, end)


def sessions():
    c = Client()
    session, status = open_session(c)
    check(status == 200 and session not in c.ended, "session accepted", status)
    s = line(c, session, b"abc")
    c.pump(lambda: c.done(s))
    check(c.streams.get(s) == b"abc" and s in c.ended, "stream echoed", c.streams.get(s))
    s = c.send(b"\x40", end=False)  # its head byte by byte
    for byte in b"\x41" + encode_uint_var(session) + b"xyz":
        c.send(bytes([byte]), end=False, stream=s)
        c.pump(lambda: False, 0.005)
    c.send(b"", stream=s)
    c.pump(lambda: c.done(s))
    check(c.streams.get(s) == b"xyz", "a stream byte by byte", c.streams.get(s))
    c.quic.send_datagram_frame(encode_uint_var(session // 4) + b"hi")
    c.quic.send_datagram_frame(encode_uint_var(session // 4))
    c.pump(lambda: len(c.datagrams) >= 2, 3)
    check(sorted(c.datagrams) == [encode_uint_var(session // 4), encode_uint_var(session // 4) + b"hi"], "datagrams", c.datagrams)
    c.quic.send_datagram_frame(encode_uint_var(500) + b"nobody")
    one_way = c.uni(0x54, encode_uint_var(session) + b"one way", end=True)
    s = line(c, session, b"to be reset", end=False)
    c.pump(lambda: False, 0.1)
    c.quic.reset_stream(s, 0x52E4A40FA8DB)
    c.send(capsule(0x1234, b"unknown"), end=False, stream=session)
    s = line(c, session, b"on")
    c.pump(lambda: c.done(s))
    check(c.streams.get(s) == b"on" and c.closed is None, "what is strange is skipped", (c.closed, one_way))

    # Ends: a capsule, the end of the stream, a reset.
    held = line(c, session, b"held", end=False)
    c.pump(lambda: len(c.streams.get(held, b"")) == 4, 3)
    c.send(capsule(0x2843, b"\0\0\0\7bye"), end=False, stream=session)
    c.pump(lambda: session in c.ended and c.done(held), 5)
    check(session in c.ended and c.reset.get(held) == 0x170D7B68, "ended by a capsule", (c.ended, c.reset))
    session, status = open_session(c)
    c.send(b"", stream=session)
    c.pump(lambda: c.done(session), 5)
    check(status == 200 and session in c.ended, "ended by the stream's end", c.reset)
    session, status = open_session(c)
    held = line(c, session, b"held", end=False)
    c.pump(lambda: len(c.streams.get(held, b"")) == 4, 3)
    c.quic.reset_stream(session, 0x10C)
    c.pump(lambda: c.done(held), 5)
    check(status == 200 and c.reset.get(held) == 0x170D7B68, "ended by a reset", c.reset)
    check(c.get("/hash")[0] == 200, "requests beside sessions", c.closed)

    # Refusals.
    check(open_session(c, "/refuse")[1] == 403, "refused")
    check(open_session(c, "/drop")[1] == 500, "dropped")
    check(open_session(c, "/missing")[1] == 404, "missing")
    check(c.response(c.send(frame(1, qpack(connect_fields(protocol="websocket"))), end=False))[0] == 501, "another protocol")
    s = c.send(frame(1, qpack(connect_fields()[:3] + connect_fields()[4:])), end=False)
    c.pump(lambda: c.done(s), 5)
    check(c.reset.get(s) == 0x10E, "no authority", c.reset.get(s))
    c.close()

    # Sixteen sessions on a connection, and no more.
    c = Client()
    opened = [open_session(c)[1] for _ in range(16)]
    s, status = open_session(c)
    check(opened == [200] * 16 and status is None and c.reset.get(s) == 0x10B, "sixteen sessions", (opened, status))
    c.close()

    # A stream and its data that arrive before their session.
    c = Client()
    early = c.quic.get_next_available_stream_id()
    session = early + 4
    c.send(encode_uint_var(0x41) + encode_uint_var(session) + b"early", stream=early)
    c.pump(lambda: False, 0.2)
    c.send(frame(1, qpack(connect_fields())), end=False, stream=session)
    c.pump(lambda: c.done(early), 5)
    check(c.streams.get(early) == b"early", "a stream before its session", c.streams)
    lost = line(c, session + 400, b"nobody's")
    start = time.time()
    c.pump(lambda: c.done(lost), 10)
    check(c.reset.get(lost) == 0x3994BD84 and 3 < time.time() - start < 8, "a stream of no session", (c.reset, time.time() - start))
    many = [line(c, session + 400, b"x" * 100) for _ in range(30)]
    c.pump(lambda: sum(m in c.reset for m in many) >= 14, 3)
    check(c.closed is None and 14 <= sum(m in c.reset for m in many) <= 30, "many streams of no session", len(c.reset))
    c.close()

    c = Client()
    c.send(encode_uint_var(0x41) + encode_uint_var(3) + b"x")
    check(c.close_code() == 0x108, "a session that cannot be", c.closed)
    c.close()

    # Clients that come, use everything at once and go without a word.
    for i in range(30):
        c = Client()
        session, _ = open_session(c)
        for _ in range(10):
            line(c, session, b"y" * 3000, end=False)
            c.quic.send_datagram_frame(encode_uint_var(session // 4) + b"z")
        c.pump(lambda: False, 0.02)
        if i % 2:
            c.close()
        else:
            c.socket.close()
    c = Client()
    check(open_session(c)[1] == 200, "service after clients that vanish")
    c.close()


def start_server(program, arguments, options):
    """Builds a Duck program and starts it. Gives the process and its port."""
    global HOST, PORT
    root, args = options
    target, link = [], [] if os.name == "nt" else ["-fuse-ld=lld"]
    command = [str(root / "server.exe")]
    if args.wsl:
        target = ["--target", "linux"]
        for name in ("net", "http"):
            target += ["--runtime", f"{name}={args.runtimes}/libduck_{name}.a"]
        link = ["--target=x86_64-unknown-linux-gnu", f"--sysroot={args.sysroot}", "-fuse-ld=lld"]
        command = ["wsl", "-d", args.wsl, "--cd", str(root), "./server.exe"]
        HOST = subprocess.run(["wsl", "-d", args.wsl, "hostname", "-I"], capture_output=True, text=True).stdout.split()[0]
    (root / "server.dk").write_text(program, encoding="utf-8")
    http_server.run(args.compiler, *target, "server.dk", "-o", "server.ll", cwd=root)
    http_server.run(args.clang, "-Wno-override-module", "server.ll", *link, "-o", "server.exe", cwd=root)
    server = subprocess.Popen([*command, "chain.pem", "server.key", *arguments], cwd=root, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                              stderr=subprocess.PIPE, text=True)
    first = server.stdout.readline().strip()
    if not first.isdigit():
        raise SystemExit(f"the server did not start: {first}{server.stderr.read()}")
    PORT = int(first)
    return server


def main():
    global CA
    parser = argparse.ArgumentParser()
    parser.add_argument("--compiler", required=True)
    parser.add_argument("--clang", required=True)
    parser.add_argument("--openssl", required=True)
    parser.add_argument("--only", help="one group of checks")
    parser.add_argument("--wsl", help="run the server in this WSL distribution, built for Linux with the two below")
    parser.add_argument("--runtimes", help="the folder with Duck's Linux libraries")
    parser.add_argument("--sysroot", help="a Linux sysroot")
    args = parser.parse_args()
    directory = tempfile.mkdtemp()
    server = None
    try:
        root = Path(directory)
        http_server.make_certificates(args.openssl, directory)
        CA = str(root / "ca.pem")
        address = "0.0.0.0" if args.wsl else "127.0.0.1"
        sessions_program = (Path(__file__).resolve().parent / "WebTransport/Server.dk").read_text(encoding="utf-8")
        for program, arguments, groups in [
            (http_server.PROGRAM.replace('"127.0.0.1"', f'"{address}"'), [],
             (good_requests, limits, malformed_requests, connection_errors, floods, rough_networks, beside_tcp)),
            (sessions_program, [address], (sessions,)),
        ]:
            groups = [g for g in groups if not args.only or g.__name__ == args.only]
            if not groups:
                continue
            server = start_server(program, arguments, (root, args))
            for group in groups:
                start = time.time()
                try:
                    group()
                except Exception as e:  # noqa: BLE001
                    failures.append(f"{group.__name__} stopped: {traceback.format_exc()}")
                print(f"{group.__name__}: {time.time() - start:.1f} s", flush=True)
                if server.poll() is not None:
                    raise SystemExit(f"the server stopped: exit {server.returncode} {server.stderr.read()}\n" + "\n".join(failures))
            c = Client()
            check(c.get("/quit")[2] == b"bye", "quit")
            c.close()
            check(server.wait(timeout=20) == 0, "the server exits cleanly", server.returncode)
        if failures:
            raise SystemExit("HTTP/3 checks failed:\n" + "\n".join(failures))
        print(f"HTTP/3 server: {len(checked)} checks passed")
    finally:
        if server and server.poll() is None:
            server.kill()
            server.wait()
        shutil.rmtree(directory, ignore_errors=True)


if __name__ == "__main__":
    main()
