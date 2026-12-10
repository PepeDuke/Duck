"""Tests Duck's Http client against a local HTTP and HTTPS server.

The server runs in this process. Its certificate is made at test time with
openssl, signed by a test authority (ca.pem) that the Duck program trusts
with HttpRequest.Trust; a second authority (other.pem) signs nothing the
server uses, so trusting it must fail. The program learns the addresses from
environment variables.
"""
import argparse
import gzip
import http.server
import os
import shutil
import socketserver
import ssl
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

PROGRAM = r'''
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

// One request of a batch.
Slot
{
    HttpRequest* Request :: null
}

Main()
{
    plain : (name)Environment("HTTP_TEST_PLAIN")
    secure : (name)Environment("HTTP_TEST_SECURE")
    authority : (name)Environment("HTTP_TEST_CA")
    other : (name)Environment("HTTP_TEST_OTHER_CA")

    // A GET, polled the way a game would each frame.
    get :: Http.Get(plain + "/echo?x=1")
    int polls = 0
    while !get.Done()
    {
        polls++
        get.WaitFor(5)
    }
    Checks.Expect(get.Succeeded(), "get succeeded")
    Checks.Expect(get.Status() == 200, "get status")
    Checks.Expect(get.Response() == "GET /echo?x=1\n", "get body")
    Checks.Expect(get.ResponseHeader("x-echo-method") == "GET", "response header ignores case")
    Checks.Expect(get.ResponseHeader("X-Missing") == "", "missing header")
    Checks.Expect(get.Length() == 14, "length")

    // A POST with a text body and a header of its own.
    post :: Http.Request("post", plain + "/echo")
    Checks.Expect(post.Header("X-Test", "hello"), "header added")
    Checks.Expect(!post.Header("X-Bad", "a\r\nX-Injected: 1"), "header injection refused")
    Checks.Expect(!post.Header("Bad Name", "v"), "bad header name refused")
    post.Text("{\"gold\":5}", "application/json")
    post.Wait()
    Checks.Expect(post.Status() == 200, "post status")
    Checks.Expect(post.Response() == "POST /echo\nX-Test: hello\nContent-Type: application/json\n{\"gold\":5}", "post body")
    Checks.Expect(!post.Header("X-Late", "1"), "no header after start")

    // Statuses that report problems are still responses.
    missing :: Http.Get(plain + "/status/404")
    missing.Wait()
    Checks.Expect(missing.Succeeded() && missing.Status() == 404, "404 is a response")
    Checks.Expect(missing.LastError() == HttpError.None, "404 has no error")

    // Redirects are followed.
    moved :: Http.Get(plain + "/redirect")
    moved.Wait()
    Checks.Expect(moved.Status() == 200 && moved.Response() == "GET /echo\n", "redirect followed")

    // Compressed responses arrive decoded.
    packed :: Http.Get(plain + "/gzip")
    packed.Wait()
    Checks.Expect(packed.Response() == "squeezed squeezed squeezed", "gzip decoded")

    // A large body, read as bytes.
    large :: Http.Get(plain + "/big/3000000")
    large.Wait()
    Checks.Expect(large.Length() == 3000000, "big length")
    byte [16] head
    Checks.Expect(large.CopyResponse(&head[0], 16) == 3000000, "copy gives the full size")
    Checks.Expect(head[0] == 0 && head[1] == 1 && head[15] == 15, "copied bytes")

    // MaxSize refuses a larger body.
    capped :: Http.Request("GET", plain + "/big/100000")
    capped.MaxSize(1000)
    capped.Wait()
    Checks.Expect(capped.LastError() == HttpError.TooLarge, "max size")
    Checks.Expect(!capped.Succeeded(), "too large is not a success")

    // Timeouts.
    slow :: Http.Request("GET", plain + "/slow/3000")
    slow.Timeout(300)
    slow.Wait()
    Checks.Expect(slow.LastError() == HttpError.Timeout, "timeout")

    // Cancel stops a running request.
    stalled :: Http.Get(plain + "/slow/3000")
    Checks.Expect(!stalled.WaitFor(100), "still running")
    stalled.Cancel()
    Checks.Expect(stalled.WaitFor(2000), "cancel finishes it")
    Checks.Expect(stalled.LastError() == HttpError.Canceled, "canceled")

    // Many at once: the pool runs them side by side.
    Slot [20] batch
    for slot : batch
        slot.Request :: Http.Get(plain + "/slow/200")
    int fine = 0
    for slot : batch
    {
        ?slot.Request.Wait()
        if ?slot.Request.Status() == 200
            fine++
    }
    Checks.Expect(fine == 20, "twenty at once")

    // Bad addresses.
    badUrl :: Http.Get("ftp://example.com/file")
    badUrl.Wait()
    Checks.Expect(badUrl.LastError() == HttpError.BadUrl, "only http and https")
    Checks.Expect(badUrl.Error() != "", "error text")
    refused :: Http.Get("http://127.0.0.1:1/")
    refused.Wait()
    Checks.Expect(refused.LastError() == HttpError.Connect, "connection refused")

    // HTTPS: the test authority is not in the system store, so only a
    // request that trusts it gets through.
    untrusted :: Http.Get(secure + "/echo")
    untrusted.Wait()
    Checks.Expect(untrusted.LastError() == HttpError.Tls, "unknown authority refused")
    trusted :: Http.Request("POST", secure + "/echo")
    Checks.Expect(trusted.Trust(authority), "trust set")
    trusted.Text("over tls", "text/plain")
    trusted.Wait()
    Checks.Expect(trusted.Status() == 200, "trusted https")
    Checks.Expect(trusted.Response() == "POST /echo\nContent-Type: text/plain\nover tls", "https body")
    wrong :: Http.Request("GET", secure + "/echo")
    wrong.Trust(other)
    wrong.Wait()
    Checks.Expect(wrong.LastError() == HttpError.Tls, "other authority refused")
    named :: Http.Request("GET", (name)Environment("HTTP_TEST_SECURE_IP") + "/echo")
    named.Trust(authority)
    named.Wait()
    Checks.Expect(named.LastError() == HttpError.Tls, "wrong host name refused")

    // A request dropped while it runs is canceled, and nothing breaks.
    {
        dropped :: Http.Get(plain + "/slow/2000")
    }
    after :: Http.Get(plain + "/echo")
    after.Wait()
    Checks.Expect(after.Status() == 200, "works after a drop")

    Print(Checks.Passed)
    Print(Checks.Failed)
}
'''


class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *args):
        pass

    def reply(self, status, body, headers=()):
        self.send_response(status)
        for key, value in headers:
            self.send_header(key, value)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        if self.command != "HEAD":
            try:
                self.wfile.write(body)
            except (BrokenPipeError, ConnectionResetError, ConnectionAbortedError):
                pass

    def handle_any(self):
        path = self.path
        size = int(self.headers.get("Content-Length") or 0)
        body = self.rfile.read(size) if size else b""
        if path.startswith("/echo"):
            text = f"{self.command} {path}\n"
            for key in ("X-Test", "Content-Type"):
                if key in self.headers:
                    text += f"{key}: {self.headers[key]}\n"
            self.reply(200, text.encode() + body, [("X-Echo-Method", self.command), ("Content-Type", "text/plain")])
        elif path.startswith("/status/"):
            code = int(path.split("/")[2])
            self.reply(code, f"status {code}".encode())
        elif path == "/redirect":
            self.reply(302, b"", [("Location", "/echo")])
        elif path == "/gzip":
            if "gzip" in (self.headers.get("Accept-Encoding") or ""):
                self.reply(200, gzip.compress(b"squeezed squeezed squeezed"), [("Content-Encoding", "gzip")])
            else:
                self.reply(200, b"squeezed squeezed squeezed")
        elif path.startswith("/big/"):
            n = int(path.split("/")[2])
            self.reply(200, bytes(i % 256 for i in range(n)), [("Content-Type", "application/octet-stream")])
        elif path.startswith("/slow/"):
            time.sleep(int(path.split("/")[2]) / 1000)
            self.reply(200, b"slow")
        else:
            self.reply(404, b"no such page")

    do_GET = do_POST = do_PUT = do_DELETE = do_HEAD = do_PATCH = handle_any


class Server(socketserver.ThreadingMixIn, http.server.HTTPServer):
    daemon_threads = True
    request_queue_size = 64

    def handle_error(self, request, client_address):
        pass  # the client hangs up on purpose: cancels, timeouts, refused certificates


def run(*command, cwd=None, env=None, success=True):
    result = subprocess.run(command, cwd=cwd, env=env, capture_output=True, text=True, timeout=300)
    if success and result.returncode != 0:
        raise RuntimeError(f"{command}: {result.stdout}{result.stderr}")
    return result


def make_certificates(folder, openssl):
    def ssl_run(*args):
        run(openssl, *args, cwd=folder)
    for authority in ("ca", "other"):
        ssl_run("req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "2", "-subj", f"/CN=Duck test {authority}",
                "-keyout", f"{authority}.key", "-out", f"{authority}.pem",
                "-addext", "basicConstraints=critical,CA:TRUE", "-addext", "keyUsage=critical,keyCertSign,cRLSign")
    (folder / "server.ext").write_text("subjectAltName=DNS:localhost\nextendedKeyUsage=serverAuth\n"
                                       "basicConstraints=CA:FALSE\n")
    ssl_run("req", "-newkey", "rsa:2048", "-nodes", "-subj", "/CN=localhost", "-keyout", "server.key", "-out", "server.csr")
    ssl_run("x509", "-req", "-in", "server.csr", "-CA", "ca.pem", "-CAkey", "ca.key", "-CAcreateserial", "-days", "2",
            "-extfile", "server.ext", "-out", "server.pem")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--compiler", required=True)
    parser.add_argument("--clang", required=True)
    parser.add_argument("--openssl", default=shutil.which("openssl") or "openssl")
    args = parser.parse_args()

    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        make_certificates(root, args.openssl)

        plain = Server(("127.0.0.1", 0), Handler)
        secure = Server(("127.0.0.1", 0), Handler)
        context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        context.load_cert_chain(root / "server.pem", root / "server.key")
        secure.socket = context.wrap_socket(secure.socket, server_side=True)
        for server in (plain, secure):
            threading.Thread(target=server.serve_forever, daemon=True).start()

        (root / "client.dk").write_text(PROGRAM, encoding="utf-8")
        run(args.compiler, "client.dk", "-o", "client.ll", cwd=directory)
        run(args.clang, "-Wno-override-module", "client.ll", *([] if os.name == "nt" else ["-fuse-ld=lld"]), "-o",
            "client.exe", cwd=directory)
        env = dict(os.environ,
                   HTTP_TEST_PLAIN=f"http://127.0.0.1:{plain.server_address[1]}",
                   HTTP_TEST_SECURE=f"https://localhost:{secure.server_address[1]}",
                   HTTP_TEST_SECURE_IP=f"https://127.0.0.1:{secure.server_address[1]}",
                   HTTP_TEST_CA=str(root / "ca.pem"), HTTP_TEST_OTHER_CA=str(root / "other.pem"))
        result = run(str(root / "client.exe"), cwd=directory, env=env, success=False)
        lines = result.stdout.splitlines()
        if result.returncode != 0 or not lines or lines[-1] != "0":
            raise SystemExit(f"Http client checks failed (exit {result.returncode}):\n{result.stdout}{result.stderr}")
        print(f"Http: {lines[-2]} client checks passed")

        # Only programs that use Http link it.
        (root / "plain.dk").write_text("Main()\n{\n    Print(1)\n}\n", encoding="utf-8")
        run(args.compiler, "plain.dk", "-o", "plain.ll", cwd=directory)
        assert "Http runtime" not in (root / "plain.ll").read_text(encoding="utf-8")
        (root / "own.dk").write_text("Http\n#{\n    int Get()\n    {\n        return 7\n    }\n}\n\n"
                                     "Main()\n{\n    Print(Http.Get())\n}\n", encoding="utf-8")
        run(args.compiler, "own.dk", "-o", "own.ll", cwd=directory)
        assert "Http runtime" not in (root / "own.ll").read_text(encoding="utf-8")

        plain.shutdown()
        secure.shutdown()


if __name__ == "__main__":
    main()
