"""Tests HTTP/3 in Duck's Http client: changing to it after an Alt-Svc offer,
going back when it does not work, and everything a request can do, against a
Duck server, and against aioquic's when this Python has it."""
import argparse
import asyncio
import http.server
import os
from pathlib import Path
import shutil
import socket
import ssl
import subprocess
import sys
import tempfile
import threading

sys.path.insert(0, str(Path(__file__).resolve().parent))
from http_server import make_certificates, run  # noqa: E402

SERVER = r'''
State
#{
    int Posts
}

Main(string [] args)
{
    server :: Http.ServeHttps("ADDRESS", 0, "chain.pem", "server.key")
    if !server.ServesHttp3()
    {
        Print("no HTTP/3: " + server.Error())
        return
    }
    server.Timeouts(10000, 1000)
    Print(server.Port())
    Print(null)
    name bulk = "0123456789"
    for i : 1...18
        bulk = bulk + bulk
    bool running = true
    while running
    {
        if !server.Wait(1000)
            continue
        request :: server.Next()
        path : request.Path()
        request.ReplyHeader("X-Method", request.Method())
        request.ReplyHeader("X-Test", request.Header("x-test"))
        request.ReplyHeader("X-Agent", request.Header("user-agent"))
        request.ReplyHeader("X-Secret", request.Header("authorization"))
        request.ReplyHeader("X-Host", request.Header("host"))
        request.ReplyHeader("X-Path", path)
        if path == "/count"
        {
            State.Posts++
            request.ReplyHeader("X-Again", State.Posts == 1 ? "first" | "again")
            request.Reply(200, "", "")
        }
        else if path == "/big"
            request.Reply(200, bulk, "text/plain")
        else if path == "/slow"
        {
            Sleep(0.6)
            request.Reply(200, "slow", "text/plain")
        }
        else if path == "/missing"
            request.Reply(404, "no", "text/plain")
        else if path == "/empty"
            request.Reply(204, "", "")
        else if path == "/a/found"
        {
            request.ReplyHeader("Location", "../echo?after=1")
            request.Reply(302, "moved", "text/plain")
        }
        else if path == "/same"
        {
            request.ReplyHeader("Location", "/echo")
            request.Reply(307, "", "")
        }
        else if path == "/loop"
        {
            request.ReplyHeader("Location", "/loop")
            request.Reply(301, "", "")
        }
        else if path == "/quit"
        {
            request.Reply(200, "bye", "text/plain")
            running = false
        }
        else
            request.Reply(200, request.Body(), request.Header("content-type"))
    }
}
'''

CLIENT = r'''
Checks
#{
    int Failed = 0
    int Passed = 0

    Expect(bool ok, name label)
    {
        if ok
            Passed++
        else
        {
            Failed++
            Print("FAILED: " + label)
        }
    }
}

Slot
{
    HttpRequest* Request :: null
}

Ask
{
    HttpRequest* Request :: null

    Ask(name method, name url)
    {
        this.Request :: Http.Request(method, url)
        authority : (name)Environment("H3_CA")
        if authority != ""
            Request.Trust(authority)
        if (name)Environment("H3_ONLY") != ""
            Request.RequireHttp3()
    }

    Go() { Request.Wait() }
}

name Server() { return (name)Environment("H3_SERVER") }

Upgrade()
{
    Ask first("GET", Server() + "/echo")
    first.Go()
    Checks.Expect(first.Request.Status() == 200 && first.Request.Protocol() != "HTTP/3" && first.Request.Protocol() != "", "the first is not HTTP/3")
    int tries = 0
    bool upgraded = false
    while !upgraded && tries < 100
    {
        Ask next("GET", Server() + "/echo")
        next.Go()
        Checks.Expect(next.Request.Status() == 200, "while changing")
        upgraded = next.Request.Protocol() == "HTTP/3"
        tries++
        Sleep(0.02)
    }
    Checks.Expect(upgraded, "changes to HTTP/3")
}

Requests()
{
    Ask post("POST", Server() + "/echo")
    post.Request.Header("X-Test", "hello")
    post.Request.Header("Accept-Encoding", "gzip")
    post.Request.Text("{\"gold\":5}", "application/json")
    post.Go()
    Checks.Expect(post.Request.Protocol() == "HTTP/3", "protocol")
    Checks.Expect(post.Request.Status() == 200 && post.Request.Response() == "{\"gold\":5}", "post")
    Checks.Expect(post.Request.ResponseHeader("X-Test") == "hello" && post.Request.ResponseHeader("content-type") == "application/json", "headers")
    Checks.Expect(post.Request.ResponseHeader("x-agent") == "Duck", "user agent")
    Checks.Expect(!post.Request.RequireHttp3(), "not after it started")

    Ask missing("GET", Server() + "/missing")
    missing.Go()
    Checks.Expect(missing.Request.Status() == 404 && missing.Request.Succeeded(), "404 is a response")
    Ask empty("DELETE", Server() + "/empty")
    empty.Go()
    Checks.Expect(missing.Request.Protocol() == "HTTP/3" && empty.Request.Protocol() == "HTTP/3", "all over HTTP/3")
    Checks.Expect(empty.Request.Status() == 204 && empty.Request.Length() == 0, "204")
    Ask head("HEAD", Server() + "/big")
    head.Go()
    Checks.Expect(head.Request.Status() == 200 && head.Request.Length() == 0 && head.Request.ResponseHeader("content-length") == "2621440", "head")

    Ask large("GET", Server() + "/big")
    large.Go()
    Checks.Expect(large.Request.Length() == 2621440, "big response")
    Ask capped("GET", Server() + "/big")
    capped.Request.MaxSize(1000)
    capped.Go()
    Checks.Expect(capped.Request.LastError() == HttpError.TooLarge, "max size")

    name bulk = "abcdefgh"
    for i : 1...17
        bulk = bulk + bulk
    Ask upload("PUT", Server() + "/echo")
    upload.Request.Text(bulk, "text/plain")
    upload.Go()
    Checks.Expect(upload.Request.Length() == 1048576 && upload.Request.Response() == bulk, "big upload")

    Ask late("GET", Server() + "/slow")
    late.Request.Timeout(200)
    late.Go()
    Checks.Expect(late.Request.LastError() == HttpError.Timeout, "timeout")
    Ask stopped("GET", Server() + "/slow")
    stopped.Request.Start()
    Checks.Expect(!stopped.Request.WaitFor(50), "still running")
    stopped.Request.Cancel()
    Checks.Expect(stopped.Request.WaitFor(300) && stopped.Request.LastError() == HttpError.Canceled, "cancel")
    {
        Ask dropped("GET", Server() + "/slow")
        dropped.Request.Start()
        Sleep(0.05)
    }
}

Many()
{
    Slot [60] batch
    authority : (name)Environment("H3_CA")
    for slot : batch
    {
        request :: Http.Request("GET", Server() + "/echo")
        if authority != ""
            request.Trust(authority)
        request.Start()
        slot.Request :: request
    }
    int fine = 0
    for slot : batch
    {
        ?slot.Request.Wait()
        if ?slot.Request.Status() == 200 && ?slot.Request.Protocol() == "HTTP/3"
            fine++
    }
    Checks.Expect(fine == 60, "sixty at once")

    // The server closes the connection after a second without requests.
    Sleep(1.8)
    Ask after("POST", Server() + "/count")
    after.Go()
    Checks.Expect(after.Request.Status() == 200 && after.Request.ResponseHeader("x-again") == "first", "after an idle time")
    Checks.Expect(after.Request.Protocol() == "HTTP/3", "over a new connection")
}

Refusals()
{
    other :: Http.Request("GET", Server() + "/echo")
    other.Trust((name)Environment("H3_OTHER_CA"))
    other.RequireHttp3()
    other.Wait()
    Checks.Expect(other.LastError() == HttpError.Tls, "another authority")
    if (name)Environment("H3_CA") != ""
    {
        none :: Http.Request("GET", Server() + "/echo")
        none.RequireHttp3()
        none.Wait()
        Checks.Expect(none.LastError() == HttpError.Tls, "an authority nobody trusts")
        Ask named("GET", (name)Environment("H3_WRONG_NAME") + "/echo")
        named.Request.RequireHttp3()
        named.Go()
        Checks.Expect(named.Request.LastError() == HttpError.Tls, "a certificate for another name")
    }
    plain :: Http.Request("GET", "http://localhost/")
    plain.RequireHttp3()
    plain.Wait()
    Checks.Expect(plain.LastError() == HttpError.BadUrl, "only https")
    nobody :: Http.Request("GET", "https://localhost:1/")
    nobody.RequireHttp3()
    nobody.Timeout(1500)
    nobody.Wait()
    Checks.Expect(nobody.LastError() == HttpError.Connect || nobody.LastError() == HttpError.Timeout, "nobody there")
    Checks.Expect(nobody.Status() == 0 && nobody.Protocol() == "" && nobody.Error() != "", "no answer")
}

// Servers that offer HTTP/3 and do not have it: requests work as without it.
Broken(name url)
{
    for i : 1...5
    {
        Ask ask("GET", url + "/")
        long start = Net.Ticks()
        ask.Go()
        double seconds = (double)(Net.Ticks() - start) / (double)Net.ClockFrequency()
        Checks.Expect(ask.Request.Status() == 200 && ask.Request.Protocol() == "HTTP/1.1", "works without HTTP/3")
        // The first knows of no offer yet, and may have to find the server.
        Checks.Expect(i == 1 || seconds < 0.3, "without a wait")
        Sleep(0.1)
    }
}

// Needs the test's authority as the system's.
Redirects()
{
    Ask found("POST", Server() + "/a/found")
    found.Request.RequireHttp3()
    found.Request.Text("body", "text/plain")
    found.Request.Header("Authorization", "secret")
    found.Go()
    Checks.Expect(found.Request.Status() == 200 && found.Request.ResponseHeader("x-method") == "GET" && found.Request.Length() == 0, "302 becomes GET")
    Checks.Expect(found.Request.ResponseHeader("x-path") == "/echo" && found.Request.ResponseHeader("x-secret") == "secret", "to a relative address")
    Ask same("POST", Server() + "/same")
    same.Request.RequireHttp3()
    same.Request.Text("body", "text/plain")
    same.Go()
    Checks.Expect(same.Request.Status() == 200 && same.Request.Response() == "body", "307 stays POST")
    Ask loop("GET", Server() + "/loop")
    loop.Request.RequireHttp3()
    loop.Go()
    Checks.Expect(loop.Request.LastError() == HttpError.Other, "a circle ends")
}

Main()
{
    if (name)Environment("H3_CA") == ""
        Redirects()
    else
    {
        if (name)Environment("H3_ONLY") == ""
        {
            Upgrade()
            Requests()
            Many()
            Broken((name)Environment("H3_CLOSED"))
            Broken((name)Environment("H3_SILENT"))
        }
        else
            Requests()
        Refusals()
    }
    Print(Checks.Passed)
    Print(Checks.Failed)
}
'''


def offering(root, port):
    """An HTTPS server whose Alt-Svc names a UDP port without HTTP/3."""
    class Handler(http.server.BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, *args):
            pass

        def do_GET(self):
            self.send_response(200)
            self.send_header("Alt-Svc", f'h2=":1"; ma=5, h3=":{port}"; ma=60')
            self.send_header("Content-Length", "2")
            self.end_headers()
            self.wfile.write(b"ok")
    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    context.load_cert_chain(root / "chain.pem", root / "server.key")
    server.socket = context.wrap_socket(server.socket, server_side=True)
    server.handle_error = lambda *args: None
    threading.Thread(target=server.serve_forever, daemon=True).start()
    return f"https://localhost:{server.server_port}"


def independent_server(root):
    """aioquic's HTTP/3, doing what SERVER does. Gives its port, or None."""
    try:
        from aioquic.asyncio import QuicConnectionProtocol, serve
        from aioquic.h3.connection import H3_ALPN, H3Connection
        from aioquic.h3.events import DataReceived, HeadersReceived
        from aioquic.quic.configuration import QuicConfiguration
        from aioquic.quic.events import ProtocolNegotiated, StreamReset
    except ImportError:
        return None

    class Protocol(QuicConnectionProtocol):
        h3 = None
        requests = None

        def quic_event_received(self, event):
            if isinstance(event, ProtocolNegotiated):
                self.h3, self.requests = H3Connection(self._quic), {}
            if not self.h3 or isinstance(event, StreamReset):
                return
            for e in self.h3.handle_event(event):
                if isinstance(e, HeadersReceived):
                    self.requests[e.stream_id] = [dict(e.headers), b""]
                elif isinstance(e, DataReceived):
                    self.requests[e.stream_id][1] += e.data
                if getattr(e, "stream_ended", False):
                    headers, body = self.requests.pop(e.stream_id)
                    path = headers[b":path"].decode()
                    asyncio.get_running_loop().call_later(0.6 if path == "/slow" else 0, self.answer, e.stream_id, headers, path, body)

        def answer(self, stream, headers, path, body):
            status = {"/missing": 404, "/empty": 204}.get(path, 200)
            body = b"0123456789" * 262144 if path == "/big" else b"" if status == 204 else body
            fields = [(b":status", str(status).encode()), (b"x-test", headers.get(b"x-test", b"")),
                      (b"x-agent", headers.get(b"user-agent", b"")), (b"content-type", headers.get(b"content-type", b"text/plain"))]
            if status != 204:
                fields.append((b"content-length", str(len(body)).encode()))
            try:
                empty = not body or headers[b":method"] == b"HEAD"
                self.h3.send_headers(stream, fields, end_stream=empty)
                if not empty:
                    self.h3.send_data(stream, body, end_stream=True)
                self.transmit()
            except Exception:  # noqa: BLE001 - the client gave it up
                pass

    ready, found = threading.Event(), []

    async def main():
        configuration = QuicConfiguration(is_client=False, alpn_protocols=H3_ALPN, max_data=1 << 24, max_stream_data=1 << 22)
        configuration.load_cert_chain(str(root / "chain.pem"), str(root / "server.key"))
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
            s.bind(("127.0.0.1", 0))
            found.append(s.getsockname()[1])
        await serve("127.0.0.1", found[0], configuration=configuration, create_protocol=Protocol)
        ready.set()
        await asyncio.Event().wait()
    threading.Thread(target=lambda: asyncio.run(main()), daemon=True).start()
    return found[0] if ready.wait(10) else None


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for option in ("compiler", "clang", "openssl"):
        parser.add_argument("--" + option, required=True)
    for option in ("wsl", "runtimes", "sysroot"):
        parser.add_argument("--" + option)
    args = parser.parse_args()
    root = Path(tempfile.mkdtemp())
    server = None
    try:
        make_certificates(args.openssl, root)
        # Once more for the name only, so the address is a wrong one.
        (root / "ext.cnf").write_text("subjectAltName=DNS:localhost\nbasicConstraints=CA:FALSE\nextendedKeyUsage=serverAuth\n")
        run(args.openssl, "x509", "-req", "-in", "server.csr", "-CA", "ca.pem", "-CAkey", "ca.key", "-CAcreateserial", "-out",
            "chain.pem", "-days", "2", "-extfile", "ext.cnf", cwd=root)
        run(args.openssl, "req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:P-256", "-nodes", "-keyout", "other.key",
            "-out", "other.pem", "-days", "2", "-subj", "/CN=Other CA", cwd=root)
        target, link, prefix = [], [] if os.name == "nt" else ["-fuse-ld=lld"], []
        if args.wsl:
            target = ["--target", "linux"] + [x for n in ("net", "http") for x in ("--runtime", f"{n}={args.runtimes}/libduck_{n}.a")]
            link = ["--target=x86_64-unknown-linux-gnu", f"--sysroot={args.sysroot}", "-fuse-ld=lld"]
            prefix = ["wsl", "-d", args.wsl, "--cd", str(root)]
        for name, source in (("server", SERVER.replace("ADDRESS", "127.0.0.1")), ("client", CLIENT)):
            (root / f"{name}.dk").write_text(source, encoding="utf-8")
            run(args.compiler, *target, f"{name}.dk", "-o", f"{name}.ll", cwd=root)
            run(args.clang, "-Wno-override-module", f"{name}.ll", *link, "-o", f"{name}.exe", cwd=root)
        command = [*prefix, "./server.exe"] if prefix else [str(root / "server.exe")]
        server = subprocess.Popen(command, cwd=root, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        line = server.stdout.readline().strip()
        if not line.isdigit():
            raise SystemExit(f"the server did not start: {line}{server.stderr.read()}")

        def client(label, port, **more):
            values = {"H3_SERVER": f"https://localhost:{port}", "H3_WRONG_NAME": f"https://127.0.0.1:{port}", "H3_CA": "ca.pem",
                      "H3_OTHER_CA": "other.pem", **more}
            if prefix:
                command = [*prefix, "env", *(f"{k}={v}" for k, v in values.items()), "./client.exe"]
            else:
                command = [str(root / "client.exe")]
            result = subprocess.run(command, cwd=root, env=dict(os.environ, **values), capture_output=True, text=True, timeout=200)
            lines = result.stdout.splitlines()
            if result.returncode != 0 or not lines or lines[-1] != "0":
                raise SystemExit(f"HTTP/3 client checks failed, {label} (exit {result.returncode}):\n{result.stdout}{result.stderr}")
            print(f"HTTP/3 client: {lines[-2]} checks passed, {label}", flush=True)

        # What offers HTTP/3 in vain runs in this process, which WSL does not reach.
        silent = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        silent.bind(("127.0.0.1", 0))
        if prefix:
            client("Duck's server, HTTP/3 only", line, H3_ONLY="1")
            # Here a file can stand in for the system's authorities.
            client("redirects", line, H3_CA="", SSL_CERT_FILE="ca.pem")
        else:
            client("Duck's server", line, H3_CLOSED=offering(root, 1), H3_SILENT=offering(root, silent.getsockname()[1]))
            port = independent_server(root)
            if port:
                client("aioquic's server", port, H3_ONLY="1")
            else:
                print("HTTP/3 client: this Python has no aioquic to test against")
    finally:
        if server and server.poll() is None:
            server.kill()
            server.wait()
        shutil.rmtree(root, ignore_errors=True)


if __name__ == "__main__":
    main()
