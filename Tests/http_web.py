"""Duck's Http client in wasm64, over fetch: the same program runs in Node and
in a headless Chrome or Edge, against a local Python server.

python Tests/http_web.py --builder PATH --compiler PATH --emcc PATH --node PATH [--browser CHROME]

Wait blocks through JSPI, so the program is linked with -sJSPI.
"""
import argparse
from functools import partial
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
import os
from pathlib import Path
import queue
import subprocess
import tempfile
import threading
import time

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

Main(string [] args)
{
    root : (name)args[0]
    other : (name)args[1]
    browser : args[2] == "browser"

    // A GET, polled the way a game would each frame.
    get :: Http.Get(root + "/echo?x=1")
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
    Checks.Expect(get.LastError() == HttpError.None, "no error")

    // A POST with a text body and a header of its own.
    post :: Http.Request("post", root + "/echo")
    Checks.Expect(post.Header("X-Test", "hello"), "header added")
    Checks.Expect(!post.Header("X-Bad", "a\r\nX-Injected: 1"), "header injection refused")
    Checks.Expect(!post.Header("Bad Name", "v"), "bad header name refused")
    post.Text("{\"gold\":5}", "application/json")
    post.Wait()
    Checks.Expect(post.Status() == 200, "post status")
    Checks.Expect(post.Response() == "POST /echo\nX-Test: hello\nContent-Type: application/json\n{\"gold\":5}", "post body")
    Checks.Expect(!post.Header("X-Late", "1"), "no header after start")

    // Statuses that report problems are still responses.
    missing :: Http.Get(root + "/status/404")
    missing.Wait()
    Checks.Expect(missing.Succeeded() && missing.Status() == 404, "404 is a response")

    // Text in UTF-8 both ways, and bytes copied out.
    duck :: Http.Request("PUT", root + "/echo")
    duck.Text("kacsa 🦆", "text/plain; charset=utf-8")
    duck.Wait()
    Checks.Expect(duck.Response() == "PUT /echo\nContent-Type: text/plain; charset=utf-8\nkacsa 🦆", "utf-8 body")
    binary :: Http.Get(root + "/bytes")
    binary.Wait()
    byte [8] raw
    Checks.Expect(binary.CopyResponse(&raw[0], 8) == 4, "binary length")
    Checks.Expect(raw[0] == 0 && raw[1] == 255 && raw[2] == 13 && raw[3] == 10, "binary bytes")

    // Redirects are followed.
    moved :: Http.Get(root + "/redirect")
    moved.Wait()
    Checks.Expect(moved.Status() == 200 && moved.Response() == "GET /echo?x=2\n", "redirect followed")

    // Failures.
    slow :: Http.Request("GET", root + "/slow")
    slow.Timeout(300)
    slow.Wait()
    Checks.Expect(slow.LastError() == HttpError.Timeout, "timeout")
    Checks.Expect(slow.Status() == 0, "no status on timeout")
    Checks.Expect(slow.Error() != "", "timeout message")

    large :: Http.Request("GET", root + "/big")
    large.MaxSize(1000)
    large.Wait()
    Checks.Expect(large.LastError() == HttpError.TooLarge, "too large")

    stopped :: Http.Request("GET", root + "/slow")
    stopped.Start()
    stopped.Cancel()
    stopped.Wait()
    Checks.Expect(stopped.LastError() == HttpError.Canceled, "canceled while running")
    early :: Http.Request("GET", root + "/echo")
    early.Cancel()
    Checks.Expect(early.Done() && early.LastError() == HttpError.Canceled, "canceled before start")

    // A short wait gives up and the request carries on.
    later :: Http.Get(root + "/slow")
    Checks.Expect(!later.WaitFor(50), "short wait gives up")
    Checks.Expect(!later.Done(), "still running")
    later.Wait()
    Checks.Expect(later.Status() == 200, "finished after all")

    bad :: Http.Get("ftp://example.com/file")
    bad.Wait()
    Checks.Expect(bad.LastError() == HttpError.BadUrl, "only http and https")
    method :: Http.Request("GE T", root + "/echo")
    method.Wait()
    Checks.Expect(method.LastError() == HttpError.BadUrl, "bad method")
    unreachable :: Http.Get("http://127.0.0.1:1/")
    unreachable.Wait()
    Checks.Expect(unreachable.LastError() == HttpError.Connect, "connect error")

    // The browser decides trust.
    trusted :: Http.Request("GET", root + "/echo")
    Checks.Expect(!trusted.Trust("ca.pem"), "trust refused")

    // Another origin: readable only when it allows this page (CORS).
    open :: Http.Get(other + "/cors/open")
    open.Wait()
    Checks.Expect(open.Status() == 200 && open.Response() == "open", "cors allowed")
    Checks.Expect(open.ResponseHeader("X-Shown") == "yes", "exposed header")
    closed :: Http.Get(other + "/cors/closed")
    closed.Wait()
    if browser
        Checks.Expect(closed.LastError() == HttpError.Connect && closed.Status() == 0, "cors refused")
    else
        Checks.Expect(closed.Status() == 200, "no cors outside a browser")

    // A login reply, fetched and read with Json, then a request built with JsonWriter.
    login :: Http.Post(root + "/login", "{\"user\":\"ann\"}", "application/json")
    login.Wait()
    reply :: Json.Parse(login.Response())
    Checks.Expect(!reply.Failed(), "json reply parses")
    Checks.Expect(reply["token"].Name() == "t-1", "json token")
    Checks.Expect(reply["player"]["gold"].Long() == 1500, "json gold")
    Checks.Expect(reply["player"]["name"].String() == (string)"Anna 🦆", "json utf-8")
    JsonWriter spend()
    spend.Object()
    spend.Key("gold")
    spend.Long(25)
    spend.End()
    send :: Http.Post(root + "/echo", spend.Result(), "application/json")
    send.Wait()
    Checks.Expect(send.Response() == "POST /echo\nContent-Type: application/json\n{\"gold\":25}", "json written and sent")

    // A page cannot listen.
    server :: Http.Serve("127.0.0.1", 0)
    Checks.Expect(!server.IsListening(), "no server")
    Checks.Expect(server.Error() == "HttpServer is not available in a browser", "server message")
    incoming :: server.Next()
    Checks.Expect(incoming == null, "no requests")

    Print("passed")
    Print(Checks.Passed)
    Print("failed")
    Print(Checks.Failed)
}
'''

PROJECT = '''version = 1
[project]
name = "Fetch"
entry = "app"
[modules.app]
sources = ["app.dk"]
'''


class Handler(SimpleHTTPRequestHandler):
    report = None

    def log_message(self, *args):
        pass

    def reply(self, status, body, headers=()):
        self.send_response(status)
        for key, value in headers:
            self.send_header(key, value)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(body)

    def echo(self):
        text = self.command + " " + self.path + "\n"
        for key in ("X-Test", "Content-Type"):
            if key in self.headers:
                text += key + ": " + self.headers[key] + "\n"
        body = self.rfile.read(int(self.headers.get("Content-Length", "0")))
        self.reply(200, text.encode() + body, [("X-Echo-Method", self.command), ("Content-Type", "text/plain")])

    def route(self):
        path = self.path
        if path.startswith("/echo"):
            return self.echo()
        if path == "/login":
            self.rfile.read(int(self.headers.get("Content-Length", "0")))
            body = '{"token": "t-1", "player": {"name": "Anna \\ud83e\\udd86", "gold": 1500}}'
            return self.reply(200, body.encode(), [("Content-Type", "application/json")])
        if path == "/status/404":
            return self.reply(404, b"nope")
        if path == "/bytes":
            return self.reply(200, bytes([0, 255, 13, 10]), [("Content-Type", "application/octet-stream")])
        if path == "/redirect":
            return self.reply(302, b"", [("Location", "/echo?x=2")])
        if path == "/slow":
            time.sleep(1.5)
            return self.reply(200, b"slow")
        if path == "/big":
            return self.reply(200, b"x" * 5000)
        if path == "/cors/open":
            return self.reply(200, b"open", [("Access-Control-Allow-Origin", "*"),
                                            ("Access-Control-Expose-Headers", "X-Shown"), ("X-Shown", "yes")])
        if path == "/cors/closed":
            return self.reply(200, b"closed")
        if path == "/result" and self.command == "POST":
            message = self.rfile.read(int(self.headers["Content-Length"])).decode()
            Handler.report.put(message)
            return self.reply(204, b"")
        if path == "/":
            return self.reply(200, PAGE.replace("ROOT", self.root).replace("OTHER", self.other).encode(),
                              [("Content-Type", "text/html")])
        return super().do_GET()

    do_GET = do_POST = do_PUT = do_HEAD = route


# Prints go back to the test; the page posts them one by one.
PAGE = """<meta charset="utf-8"><script>
const lines = [];
const report = message => fetch('/result', {method: 'POST', body: String(message)});
window.onerror = message => report('error: ' + message);
window.onunhandledrejection = event => report('error: ' + event.reason);
var Module = {arguments: ['ROOT', 'OTHER', 'browser'],
  print: line => lines.push(line), printErr: console.error,
  onExit: () => report(lines.join('\\n'))};
</script><script src="Fetch.js"></script>"""


class Server(ThreadingHTTPServer):
    # Timeouts and cancels abort fetches mid-reply; that is expected.
    def handle_error(self, request, client_address):
        pass


def serve(directory):
    server = Server(("127.0.0.1", 0), partial(Handler, directory=str(directory)))
    threading.Thread(target=server.serve_forever, daemon=True).start()
    return server


def check(output):
    lines = output.strip().splitlines()
    assert lines[-4:-2] == ["passed", lines[-3]] and lines[-2:] == ["failed", "0"], output
    print(f"{lines[-3]} checks passed")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    for option in ("builder", "compiler", "emcc", "node"):
        parser.add_argument("--" + option, required=True)
    parser.add_argument("--browser")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as temporary:
        root = Path(temporary)
        (root / "Fetch.dkp").write_text(PROJECT)
        (root / "app.dk").write_text(PROGRAM, encoding="utf-8")
        env = dict(os.environ, EMCC_CFLAGS=os.environ.get("EMCC_CFLAGS", "") + " -sJSPI")
        build = subprocess.run([args.builder, "build", root / "Fetch.dkp", "--compiler", args.compiler,
                                "--target", "wasm64", "--emcc", args.emcc],
                               capture_output=True, encoding="utf-8", errors="replace", env=env)
        assert build.returncode == 0, build.stdout + build.stderr
        directory = root / ".duck/build/wasm64/debug"
        main, other = serve(directory), serve(directory)
        Handler.root = f"http://127.0.0.1:{main.server_port}"
        Handler.other = f"http://127.0.0.1:{other.server_port}"
        try:
            node = subprocess.run([args.node, directory / "Fetch.js", Handler.root, Handler.other, "node"],
                                  capture_output=True, encoding="utf-8", errors="replace", timeout=60)
            assert node.returncode == 0, node.stdout + node.stderr
            print("node: ", end="")
            check(node.stdout)
            if args.browser:
                Handler.report = queue.Queue()
                profile = root / "profile"
                with subprocess.Popen([args.browser, "--headless", "--disable-gpu", "--no-first-run",
                                       "--user-data-dir=" + str(profile), Handler.root + "/"],
                                      stderr=subprocess.DEVNULL) as browser:
                    try:
                        result = Handler.report.get(timeout=60)
                    finally:
                        browser.terminate()
                print("browser: ", end="")
                check(result)
        finally:
            main.shutdown()
            other.shutdown()
