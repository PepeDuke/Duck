"""Tests WebTransport between Duck programs: WebTransport/Server.dk is an
HttpServer with HTTP/3, and WebTransport/Client.dk connects to it, built for this system
and, with the Emscripten SDK and a Chrome or Edge, for the browser.

python Tests/webtransport.py --compiler PATH --clang PATH --openssl PATH
    [--builder PATH --emcc PATH --browser CHROME] [--wsl DISTRO --runtimes FOLDER --sysroot FOLDER]
"""
import argparse
from functools import partial
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
import os
from pathlib import Path
import queue
import shutil
import ssl
import subprocess
import sys
import tempfile
import threading
import time
import urllib.request

sys.path.insert(0, str(Path(__file__).resolve().parent))
from http_server import make_certificates, run  # noqa: E402

SOURCES = Path(__file__).resolve().parent / "WebTransport"
PROJECT = '''version = 1
[project]
name = "Session"
entry = "app"
WEB[modules.app]
sources = ["SOURCE"]
'''
PAGE = '''<!doctype html><meta charset="utf-8"><script>
const lines = [];
const send = (text, path = '/result') => fetch(path, {method: 'POST', body: text});
const say = text => { lines.push(text); send(text, '/line'); };
window.onerror = message => send('error: ' + message);
window.onunhandledrejection = event => send('rejected: ' + event.reason);
var Module = {arguments: ARGUMENTS, printErr: text => say('stderr: ' + text), print: say, onExit: code => send(lines.join('\\n') + '\\n')};
</script><script src="Session.js"></script>'''


class Server:
    """The Duck server, here or in WSL."""

    def __init__(self, exe, address, root, wsl=None):
        command = ["wsl", "-d", wsl, "--cd", str(root), "./" + exe.name] if wsl else [str(exe)]
        self.process = subprocess.Popen([*command, "pin.pem", "pin.key", address], cwd=root, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                        stderr=subprocess.PIPE, text=True)
        line = self.process.stdout.readline().strip()
        if not line.isdigit():
            raise SystemExit(f"the server did not start: {line}{self.process.stderr.read()}")
        self.port = int(line)
        self.hash = self.process.stdout.readline().strip()
        self.host = "127.0.0.1"
        if wsl:
            self.host = subprocess.run(["wsl", "-d", wsl, "hostname", "-I"], capture_output=True, text=True).stdout.split()[0]
        self.url = f"https://{self.host}:{self.port}"

    def get(self, path):
        with urllib.request.urlopen(self.url + path, timeout=10, context=ssl._create_unverified_context()) as reply:
            return reply.read().decode()

    def ended(self):
        """Whether the server saw every session end."""
        for _ in range(100):
            if self.get("/accepted") == "all ended":
                return True
            time.sleep(0.1)
        return False

    def quit(self):
        self.get("/quit")
        if self.process.wait(timeout=20) != 0:
            raise SystemExit(f"the server failed: {self.process.returncode} {self.process.stderr.read()}")
        rest = self.process.stdout.read()
        if rest:
            raise SystemExit(f"the server said: {rest}")

    def stop(self):
        if self.process.poll() is None:
            self.process.kill()
            self.process.wait()


def verify(output, where):
    lines = output.replace("\r", "").strip().split("\n")
    if len(lines) < 4 or lines[-4] != "passed" or lines[-1] != "0":
        raise SystemExit(f"WebTransport in {where} failed:\n{output}")
    print(f"WebTransport: {lines[-3]} checks passed in {where}", flush=True)


def browser_client(browser, folder, root, arguments):
    outcome, said = queue.Queue(), []

    class Page(SimpleHTTPRequestHandler):
        def log_message(self, *args):
            pass

        def do_GET(self):
            if self.path != "/":
                return super().do_GET()
            page = PAGE.replace("ARGUMENTS", repr(arguments)).encode()
            self.send_response(200)
            self.send_header("Content-Type", "text/html")
            self.send_header("Content-Length", str(len(page)))
            self.end_headers()
            self.wfile.write(page)

        def do_POST(self):
            text = self.rfile.read(int(self.headers["Content-Length"])).decode()
            if self.path == "/line":
                said.append(text)
            else:
                outcome.put(text)
            self.send_response(204)
            self.end_headers()

    with ThreadingHTTPServer(("127.0.0.1", 0), partial(Page, directory=str(folder))) as pages:
        threading.Thread(target=pages.serve_forever, daemon=True).start()
        process = subprocess.Popen([str(browser), "--headless=new", "--disable-gpu", "--no-first-run",
                                    f"--user-data-dir={root / 'profile'}", f"http://127.0.0.1:{pages.server_port}/"],
                                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        try:
            return outcome.get(timeout=120)
        except queue.Empty:
            raise SystemExit("the browser gave no result; it said:\n" + "\n".join(said))
        finally:
            process.terminate()
            process.wait()
            pages.shutdown()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for option in ("compiler", "clang", "openssl"):
        parser.add_argument("--" + option, required=True)
    for option in ("builder", "emcc", "browser", "wsl", "runtimes", "sysroot"):
        parser.add_argument("--" + option)
    parser.add_argument("--keep", action="store_true", help="serve until a line is typed")
    args = parser.parse_args()
    root = Path(tempfile.mkdtemp())
    servers = []
    try:
        make_certificates(args.openssl, root)
        # What browsers take a hash of: ECDSA, and valid for two weeks at most.
        run(args.openssl, "req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:P-256", "-nodes", "-keyout", "pin.key",
            "-out", "pin.pem", "-days", "10", "-subj", "/CN=duck", "-addext", "subjectAltName=DNS:localhost", cwd=root)
        for name in ("Client", "Server"):
            shutil.copyfile(SOURCES / f"{name}.dk", root / f"{name}.dk")
        page = (SOURCES / "Client.dk").read_text(encoding="utf-8").replace("#define WEB false", "#define WEB true")
        (root / "Page.dk").write_text(page, encoding="utf-8")

        def build(suffix, options, link):
            for name in ("Client", "Server"):
                run(args.compiler, *options, f"{name}.dk", "-o", f"{name}.ll", cwd=root)
                run(args.clang, "-O2", "-Wno-override-module", f"{name}.ll", *link, "-o", name + suffix, cwd=root)

        build(".exe", [], [] if os.name == "nt" else ["-fuse-ld=lld"])
        server = Server(root / "Server.exe", "127.0.0.1", root)
        servers.append(server)
        linux = None
        if args.wsl:
            libraries = [x for name in ("net", "http") for x in ("--runtime", f"{name}={args.runtimes}/libduck_{name}.a")]
            build(".linux", ["--target", "linux", *libraries],
                  ["--target=x86_64-unknown-linux-gnu", f"--sysroot={args.sysroot}", "-fuse-ld=lld"])
            linux = Server(root / "Server.linux", "0.0.0.0", root, args.wsl)
            servers.append(linux)

        def client(command, where, at):
            result = subprocess.run([*command, at.url, at.hash], cwd=root, capture_output=True, text=True, timeout=180)
            if result.returncode:
                raise SystemExit(f"the client in {where} failed: {result.returncode}\n{result.stdout}{result.stderr}")
            verify(result.stdout, where)

        client([str(root / "Client.exe")], "this system", server)
        if linux:
            client([str(root / "Client.exe")], "this system, with a Linux server", linux)
            inside = ["wsl", "-d", args.wsl, "--cd", str(root), "./Client.linux"]
            linux.url, outside = f"https://127.0.0.1:{linux.port}", linux.url
            client(inside, "Linux", linux)
            linux.url = outside
        if args.keep:
            print(root, server.url, server.hash, flush=True)
            input()
        if args.browser and args.emcc and args.builder:
            def page(source, jspi):
                web = "[web]\njspi = true\n" if jspi else "[defines]\nWEB = true\n"
                (root / "Session.dkp").write_text(PROJECT.replace("WEB", web).replace("SOURCE", source))
                # The first build for the web also fills the SDK's cache.
                run(args.builder, "build", str(root / "Session.dkp"), "--target", "wasm64", "--profile", "release", "--compiler",
                    args.compiler, "--emcc", args.emcc, cwd=root, timeout=1200)
                return root / ".duck/build/wasm64/release"

            folder = page("Page.dk", True)
            for at, where in ((server, "a browser"), (linux, "a browser, with a Linux server")):
                if at:
                    verify(browser_client(args.browser, folder, root, [at.url, at.hash]), where)
            example = Path(__file__).resolve().parents[1] / "Examples/Projects/WebTransport"
            for source, path, expected in ((SOURCES / "Events.dk", "", "events complete"), (example / "Client.dk", "/echo", "echo complete")):
                shutil.copyfile(source, root / "Plain.dk")
                said = browser_client(args.browser, page("Plain.dk", False), root, [server.url + path, server.hash]).strip()
                if said != expected:
                    raise SystemExit(f"{source.name} in a browser said: {said}")
                print(f"WebTransport: {source.name} works in a browser", flush=True)
        for at in servers:
            if not at.ended():
                raise SystemExit("the server still has sessions whose client is gone")
            at.quit()
    finally:
        for at in servers:
            at.stop()
        shutil.rmtree(root, ignore_errors=True)


if __name__ == "__main__":
    main()
