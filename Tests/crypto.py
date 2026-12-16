"""Duck's Crypto namespace: official vectors, tampering and argument checks.

X25519 vectors are RFC 7748 section 6.1, Ed25519 vectors RFC 8032 section 7.1
tests 1 and 2, and the XChaCha20-Poly1305 and Argon2id vectors are among
Monocypher's reference vectors. BLAKE2b, SHA-512, HMAC-SHA-512, HKDF-SHA-512
and the crypto_kx session keys are computed here with Python's hashlib.
"""
import argparse
import hashlib
import hmac
import os
import queue
import subprocess
import tempfile
import threading
from functools import partial
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

parser = argparse.ArgumentParser()
parser.add_argument("--compiler", required=True)
parser.add_argument("--clang", required=True)
# With these the same checks also run as a wasm64 program, in Node.
parser.add_argument("--builder")
parser.add_argument("--emcc")
parser.add_argument("--node")
parser.add_argument("--browser")  # and in this headless Chrome or Edge
args = parser.parse_args()


def array(name, data):
    """A Duck fixed byte array holding data."""
    if not data:
        return f"    byte [1] {name}\n"
    return f"    byte [{len(data)}] {name} = {{{', '.join(str(b) for b in data)}}}\n"


x = bytes.fromhex
alice_secret = x("77076d0a7318a57d3c16c17251b26645df4c2f87ebc0992ab177fba51db92c2a")
alice_public = x("8520f0098930a754748b7ddcb43ef75a0dbf3a0d26381af4eba4a98eaa9b4e6a")
bob_secret = x("5dab087e624a8a4b79e17f8b83800ee66f3bb1292618b6fd1c2f8b27ff88e0eb")
bob_public = x("de9edb7d7b7dc1b4d35b61c2ece435373f8343c85b78674dadfc7e146f882b4f")
shared = x("4a5d9d5ba4ce2de1728e3bf480350f25e07e21c947d19e3376f09b3c1e161742")

seed1 = x("9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60")
public1 = x("d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a")
signature1 = x("e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e065224901555fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b")
seed2 = x("4ccd089b28ff96da9db6c346ec114e0f5b8a319f35aba624da8cf6ed4fb8a6fb")
public2 = x("3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c")
message2 = x("72")
signature2 = x("92a009a9f0d4cab8720e820b5f642540a2b27b5416503f8fb3762223ebdb69da085ac1e43e15996e458f3613d0f11d8c387b2eaeb4302aeeb00d291612bb0c00")

aead_key = x("37fdf64b46d4c690b59ed1b1d19039d446f5e1f8857173326518a16a085a138c")
aead_nonce = x("b042a73bda4217b1d67df87117200555804c24a2be865f1a")
aead_extra = x("f4366aac")
aead_plain = x("fdf591044cb7bf2a461b4ca76e01438bd50a2d68")
aead_out = x("1c2d125546af3ee8afae886db5ae7414af1221af7fde8e5eca9dbbfd787e5ce9304ac630")

# Hashes over a 1000-byte pattern the Duck program builds the same way.
data = bytes((i * 7) % 256 for i in range(1000))
mac_key = bytes((i * 13 + 5) % 256 for i in range(200))  # longer than SHA-512's block
blake_key = mac_key[:32]



def hkdf_sha512(secret, salt, info, size):
    """RFC 5869 with SHA-512, written out from the RFC."""
    prk = hmac.new(salt or bytes(64), secret, hashlib.sha512).digest()
    out, block, counter = b"", b"", 1
    while len(out) < size:
        block = hmac.new(prk, block + info + bytes([counter]), hashlib.sha512).digest()
        out += block
        counter += 1
    return out[:size]


# Session keys as libsodium's crypto_kx makes them: BLAKE2b-512 over the
# shared secret and both public keys, client first.
session = hashlib.blake2b(shared + alice_public + bob_public, digest_size=64).digest()
hkdf_secret = bytes(range(22))
hkdf_salt = bytes(range(13))
hkdf_info = bytes(range(0xf0, 0xfa))

# Argon2id, 512 KiB, 3 passes, one lane: one of Monocypher's reference vectors.
argon_password = x("314f716af9c22022fa159dbb4b4d3153")
argon_salt = x("f999b20ab4769eb1d01c057c5295ed04")
argon_hash = x("53e428dced631b164d84cf1f965594e5df8e90eddc9a6f571415a9f2a5a2a464")

vectors = "".join([
    array("aliceSecret", alice_secret), array("alicePublic", alice_public),
    array("bobSecret", bob_secret), array("bobPublic", bob_public), array("expectedShared", shared),
    array("seed1", seed1), array("public1", public1), array("signature1", signature1),
    array("seed2", seed2), array("public2", public2), array("message2", message2), array("signature2", signature2),
    array("aeadKey", aead_key), array("aeadNonce", aead_nonce), array("aeadExtra", aead_extra),
    array("aeadText", aead_plain), array("aeadTag", aead_out[:16]), array("aeadCipher", aead_out[16:]),
    array("blake32", hashlib.blake2b(data, digest_size=32).digest()),
    array("blakeEmpty", hashlib.blake2b(b"").digest()),
    array("blakeKeyed", hashlib.blake2b(data, digest_size=48, key=blake_key).digest()),
    array("sha", hashlib.sha512(data).digest()),
    array("hmacSha", hmac.new(mac_key, data, hashlib.sha512).digest()),
    array("sessionFirst", session[:32]), array("sessionSecond", session[32:]),
    array("hkdfSecret", hkdf_secret), array("hkdfSalt", hkdf_salt), array("hkdfInfo", hkdf_info),
    array("hkdf42", hkdf_sha512(hkdf_secret, hkdf_salt, hkdf_info, 42)),
    array("hkdf200", hkdf_sha512(hkdf_secret, b"", hkdf_info, 200)),
    array("argonPassword", argon_password), array("argonSalt", argon_salt), array("argonHash", argon_hash),
])

program = """
Main()
{
""" + vectors + """
    byte [1000] data
    for i : 0; i < 1000; i++ { data[i] = (byte)((i * 7) % 256) }
    byte [200] macKey
    for i : 0; i < 200; i++ { macKey[i] = (byte)((i * 13 + 5) % 256) }

    // Sizes.
    Print(Crypto.KeyBytes == 32 && Crypto.NonceBytes == 24 && Crypto.TagBytes == 16)
    Print(Crypto.SigningKeyBytes == 64 && Crypto.SignatureBytes == 64 && Crypto.Sha512Bytes == 64 && Crypto.HashBytes == 32)

    // Random: two draws differ, and nothing at all is fine.
    byte [32] r1
    byte [32] r2
    Print(Crypto.Random(&r1[0], 32) && Crypto.Random(&r2[0], 32))
    Print(!Crypto.Equal(&r1[0], &r2[0], 32))
    Print(Crypto.Random(null, 0))
    // More than a browser gives per call (256 bytes): every part is filled.
    byte [700] many
    Print(Crypto.Random(&many[0], 700))
    bool filled = true
    for i : 0; i < 700; i += 50
    {
        bool any = false
        for j : 0; j < 50; j++ { if many[i + j] != 0 { any = true } }
        if !any { filled = false }
    }
    Print(filled)
    Print(!Crypto.Random(&r1[0], -1) && !Crypto.Random(null, 4))

    // X25519, RFC 7748.
    byte [32] key
    Print(Crypto.PublicKey(&key[0], &aliceSecret[0]) && Crypto.Equal(&key[0], &alicePublic[0], 32))
    Print(Crypto.PublicKey(&key[0], &bobSecret[0]) && Crypto.Equal(&key[0], &bobPublic[0], 32))
    Print(Crypto.SharedKey(&key[0], &aliceSecret[0], &bobPublic[0]) && Crypto.Equal(&key[0], &expectedShared[0], 32))
    Print(Crypto.SharedKey(&key[0], &bobSecret[0], &alicePublic[0]) && Crypto.Equal(&key[0], &expectedShared[0], 32))
    byte [32] lowOrder                   // all zero: a point a peer sends only to attack
    Print(!Crypto.SharedKey(&key[0], &aliceSecret[0], &lowOrder[0]))

    // Ed25519, RFC 8032: keys, signatures, and the seed wiped.
    byte [64] signingKey
    byte [64] signature
    Print(Crypto.SigningKeys(&signingKey[0], &key[0], &seed1[0]) && Crypto.Equal(&key[0], &public1[0], 32))
    byte [32] zero
    Print(Crypto.Equal(&seed1[0], &zero[0], 32))
    Print(Crypto.Sign(&signature[0], &signingKey[0], null, 0) && Crypto.Equal(&signature[0], &signature1[0], 64))
    Print(Crypto.Verify(&signature[0], &public1[0], null, 0))
    Print(Crypto.SigningKeys(&signingKey[0], &key[0], &seed2[0]) && Crypto.Equal(&key[0], &public2[0], 32))
    Print(Crypto.Sign(&signature[0], &signingKey[0], &message2[0], 1) && Crypto.Equal(&signature[0], &signature2[0], 64))
    Print(Crypto.Verify(&signature[0], &public2[0], &message2[0], 1))
    message2[0] = 115
    Print(!Crypto.Verify(&signature[0], &public2[0], &message2[0], 1))   // other message
    message2[0] = 114
    signature[5] = signature[5] ^ (byte)1
    Print(!Crypto.Verify(&signature[0], &public2[0], &message2[0], 1))   // other signature
    Print(!Crypto.Verify(&signature2[0], &public1[0], &message2[0], 1))  // other key

    // XChaCha20-Poly1305 in place, then every way Open must refuse.
    byte [20] box
    for i : 0; i < 20; i++ { box[i] = aeadText[i] }
    byte [16] tag
    Print(Crypto.Seal(&box[0], 20, &tag[0], &aeadKey[0], &aeadNonce[0], &aeadExtra[0], 4))
    Print(Crypto.Equal(&tag[0], &aeadTag[0], 16) && Crypto.Equal(&box[0], &aeadCipher[0], 20))
    box[3] = box[3] ^ (byte)128
    Print(!Crypto.Open(&box[0], 20, &tag[0], &aeadKey[0], &aeadNonce[0], &aeadExtra[0], 4))
    box[3] = box[3] ^ (byte)128
    Print(Crypto.Equal(&box[0], &aeadCipher[0], 20))                     // a refused Open leaves data alone
    aeadExtra[0] = aeadExtra[0] ^ (byte)1
    Print(!Crypto.Open(&box[0], 20, &tag[0], &aeadKey[0], &aeadNonce[0], &aeadExtra[0], 4))
    aeadExtra[0] = aeadExtra[0] ^ (byte)1
    aeadNonce[23] = aeadNonce[23] ^ (byte)1
    Print(!Crypto.Open(&box[0], 20, &tag[0], &aeadKey[0], &aeadNonce[0], &aeadExtra[0], 4))
    aeadNonce[23] = aeadNonce[23] ^ (byte)1
    tag[0] = tag[0] ^ (byte)1
    Print(!Crypto.Open(&box[0], 20, &tag[0], &aeadKey[0], &aeadNonce[0], &aeadExtra[0], 4))
    tag[0] = tag[0] ^ (byte)1
    Print(Crypto.Open(&box[0], 20, &tag[0], &aeadKey[0], &aeadNonce[0], &aeadExtra[0], 4) && Crypto.Equal(&box[0], &aeadText[0], 20))
    Print(Crypto.Seal(null, 0, &tag[0], &aeadKey[0], &aeadNonce[0], null, 0))   // an empty message still gets a tag
    Print(Crypto.Open(null, 0, &tag[0], &aeadKey[0], &aeadNonce[0], null, 0))
    Print(!Crypto.Seal(&box[0], -1, &tag[0], &aeadKey[0], &aeadNonce[0], null, 0))

    // Hashes against Python's hashlib.
    byte [64] digest
    Print(Crypto.Hash(&digest[0], 32, &data[0], 1000) && Crypto.Equal(&digest[0], &blake32[0], 32))
    Print(Crypto.Hash(&digest[0], 64, null, 0) && Crypto.Equal(&digest[0], &blakeEmpty[0], 64))
    Print(Crypto.KeyedHash(&digest[0], 48, &macKey[0], 32, &data[0], 1000) && Crypto.Equal(&digest[0], &blakeKeyed[0], 48))
    Print(!Crypto.Hash(&digest[0], 0, &data[0], 1) && !Crypto.Hash(&digest[0], 65, &data[0], 1))
    Print(!Crypto.KeyedHash(&digest[0], 32, &macKey[0], 65, &data[0], 1))
    Print(Crypto.Sha512(&digest[0], &data[0], 1000) && Crypto.Equal(&digest[0], &sha[0], 64))
    Print(Crypto.HmacSha512(&digest[0], &macKey[0], 200, &data[0], 1000) && Crypto.Equal(&digest[0], &hmacSha[0], 64))

    // Equal and Wipe.
    Print(Crypto.Equal(&sha[0], &sha[0], 64) && Crypto.Equal(null, null, 0))
    Print(!Crypto.Equal(&sha[0], &hmacSha[0], 64) && !Crypto.Equal(&sha[0], &sha[0], -1))
    Crypto.Wipe(&signingKey[0], 64)
    bool wiped = true
    for i : 0; i < 64; i++ { if signingKey[i] != 0 { wiped = false } }
    Print(wiped)

    // Session keys: each side's send key is the other's receive key, as
    // libsodium's crypto_kx makes them.
    byte [32] clientReceive
    byte [32] clientSend
    byte [32] serverReceive
    byte [32] serverSend
    Print(Crypto.ClientSessionKeys(&clientReceive[0], &clientSend[0], &aliceSecret[0], &alicePublic[0], &bobPublic[0]))
    Print(Crypto.ServerSessionKeys(&serverReceive[0], &serverSend[0], &bobSecret[0], &bobPublic[0], &alicePublic[0]))
    Print(Crypto.Equal(&clientReceive[0], &sessionFirst[0], 32) && Crypto.Equal(&serverSend[0], &sessionFirst[0], 32))
    Print(Crypto.Equal(&clientSend[0], &sessionSecond[0], 32) && Crypto.Equal(&serverReceive[0], &sessionSecond[0], 32))
    Print(!Crypto.ClientSessionKeys(&clientReceive[0], &clientSend[0], &aliceSecret[0], &alicePublic[0], &lowOrder[0]))

    // HKDF-SHA-512 against RFC 5869 written out in Python.
    byte [200] derived
    Print(Crypto.DeriveKey(&derived[0], 42, &hkdfSecret[0], 22, &hkdfSalt[0], 13, &hkdfInfo[0], 10) && Crypto.Equal(&derived[0], &hkdf42[0], 42))
    Print(Crypto.DeriveKey(&derived[0], 200, &hkdfSecret[0], 22, null, 0, &hkdfInfo[0], 10) && Crypto.Equal(&derived[0], &hkdf200[0], 200))
    Print(!Crypto.DeriveKey(&derived[0], 0, &hkdfSecret[0], 22, null, 0, null, 0) && !Crypto.DeriveKey(&derived[0], 16321, &hkdfSecret[0], 22, null, 0, null, 0))

    // BLAKE2b in pieces equals the one-call hash, keyed or not, and is reusable.
    CryptoHash pieces
    Print(!pieces.Add(&data[0], 1) && !pieces.Finish(&digest[0]))
    Print(pieces.Start(32) && pieces.Add(&data[0], 1) && pieces.Add(&data[1], 499) && pieces.Add(null, 0) && pieces.Add(&data[500], 500))
    Print(pieces.Finish(&digest[0]) && Crypto.Equal(&digest[0], &blake32[0], 32))
    Print(!pieces.Finish(&digest[0]) && !pieces.Add(&data[0], 1))
    Print(pieces.StartKeyed(48, &macKey[0], 32) && pieces.Add(&data[0], 700) && pieces.Add(&data[700], 300))
    Print(pieces.Finish(&digest[0]) && Crypto.Equal(&digest[0], &blakeKeyed[0], 48))
    Print(!pieces.Start(65) && !pieces.StartKeyed(32, &macKey[0], 65))

    // Random numbers: in range, every value reached, bad limits refused.
    long a = 0
    long b = 0
    Print(Crypto.RandomLong(a) && Crypto.RandomLong(b) && a != b)
    int [10] seen
    bool inRange = true
    for i : 0; i < 2000; i++
    {
        long v = -1
        if !Crypto.RandomBelow(10, v) || v < 0 || v > 9 { inRange = false }
        else { seen[(int)v] = seen[(int)v] + 1 }
    }
    bool everyValue = true
    for i : 0; i < 10; i++ { if seen[i] == 0 { everyValue = false } }
    Print(inRange && everyValue)
    long one = 5
    Print(Crypto.RandomBelow(1, one) && one == 0)
    Print(!Crypto.RandomBelow(0, one) && !Crypto.RandomBelow(-3, one))
    long huge = 0
    Print(Crypto.RandomBelow(9223372036854775807, huge) && huge >= 0)

    // Argon2id: a reference vector, then checking passwords.
    byte [32] stored
    Print(Crypto.PasswordHash(&stored[0], 32, &argonPassword[0], 16, &argonSalt[0], 16, 512, 3) && Crypto.Equal(&stored[0], &argonHash[0], 32))
    Print(Crypto.PasswordCheck(&argonHash[0], 32, &argonPassword[0], 16, &argonSalt[0], 16, 512, 3))
    argonPassword[0] = argonPassword[0] ^ (byte)1
    Print(!Crypto.PasswordCheck(&argonHash[0], 32, &argonPassword[0], 16, &argonSalt[0], 16, 512, 3))
    Print(!Crypto.PasswordCheck(&argonHash[0], 32, &argonPassword[0], 16, &argonSalt[0], 16, 512, 2))
    Print(!Crypto.PasswordHash(&stored[0], 32, &argonPassword[0], 16, &argonSalt[0], 7, 512, 3))   // salt too short
    Print(!Crypto.PasswordHash(&stored[0], 32, &argonPassword[0], 16, &argonSalt[0], 16, 7, 3))    // too little memory
    Print(!Crypto.PasswordHash(&stored[0], 32, &argonPassword[0], 16, &argonSalt[0], 16, 512, 0))  // no passes
    byte [16] salt
    Crypto.Random(&salt[0], Crypto.PasswordSaltBytes)
    Print(Crypto.PasswordHash(&stored[0], Crypto.PasswordHashBytes, &data[0], 12, &salt[0], Crypto.PasswordSaltBytes, Crypto.PasswordMemoryKiB, Crypto.PasswordPasses))
    Print(Crypto.PasswordCheck(&stored[0], Crypto.PasswordHashBytes, &data[0], 12, &salt[0], Crypto.PasswordSaltBytes, Crypto.PasswordMemoryKiB, Crypto.PasswordPasses))
}
"""

CHECKS = program.count("    Print(")


def browse(browser, folder, script, profile):
    """What the program prints when a page in a headless browser runs it."""
    reports = queue.Queue()
    page = """<meta charset="utf-8"><script>
const lines = [];
const report = message => fetch('/result', {method: 'POST', body: String(message)});
window.onerror = message => report('error: ' + message);
window.onunhandledrejection = event => report('error: ' + event.reason);
var Module = {print: line => lines.push(line), printErr: console.error, onExit: () => report(lines.join('\\n'))};
</script><script src="SCRIPT"></script>""".replace("SCRIPT", script).encode()

    class Handler(SimpleHTTPRequestHandler):
        def log_message(self, *arguments):
            pass

        def do_GET(self):
            if self.path != "/":
                return super().do_GET()
            self.send_response(200)
            self.send_header("Content-Type", "text/html")
            self.send_header("Content-Length", str(len(page)))
            self.end_headers()
            self.wfile.write(page)

        def do_POST(self):
            reports.put(self.rfile.read(int(self.headers["Content-Length"])).decode())
            self.send_response(204)
            self.end_headers()

    with ThreadingHTTPServer(("127.0.0.1", 0), partial(Handler, directory=str(folder))) as server:
        threading.Thread(target=server.serve_forever, daemon=True).start()
        try:
            with subprocess.Popen([browser, "--headless", "--disable-gpu", "--no-first-run", f"--user-data-dir={profile}",
                                   f"http://127.0.0.1:{server.server_port}/"], stderr=subprocess.DEVNULL) as process:
                try:
                    return reports.get(timeout=60)
                finally:
                    process.terminate()
        finally:
            server.shutdown()


with tempfile.TemporaryDirectory(prefix="duck crypto ", ignore_cleanup_errors=True) as directory:
    root = Path(directory)

    def run(*command, success=True, timeout=60):
        result = subprocess.run(command, cwd=directory, capture_output=True, text=True, timeout=timeout)
        if (result.returncode == 0) != success:
            raise RuntimeError(f"{command}: {result.stdout}{result.stderr}")
        return result

    (root / "crypto.dk").write_text(program, encoding="utf-8")
    run(args.compiler, "crypto.dk", "-o", "crypto.ll")
    run(args.clang, "-Wno-override-module", "crypto.ll", *([] if os.name == "nt" else ["-fuse-ld=lld"]), "-o", "crypto.exe")
    result = run(str(root / "crypto.exe"))
    lines = result.stdout.splitlines()
    failed = [i + 1 for i, line in enumerate(lines) if line != "1"]
    assert len(lines) == CHECKS and not failed, f"checks {failed} of {CHECKS} failed:\n{result.stdout}"

    # Only programs that use Crypto link it.
    (root / "plain.dk").write_text("Main()\n{\n    Print(1)\n}\n", encoding="utf-8")
    run(args.compiler, "plain.dk", "-o", "plain.ll")
    assert "Crypto runtime" not in (root / "plain.ll").read_text(encoding="utf-8")
    assert "Crypto runtime" in (root / "crypto.ll").read_text(encoding="utf-8")

    # A program's own container called Crypto is not the standard one.
    (root / "own.dk").write_text("Crypto\n#{\n    int Seven() { return 7 }\n}\nMain()\n{\n    Print(Crypto.Seven())\n}\n", encoding="utf-8")
    run(args.compiler, "own.dk", "-o", "own.ll")
    assert "Crypto runtime" not in (root / "own.ll").read_text(encoding="utf-8")

    # In a browser duck build links the C side, from the IR's first line.
    run(args.compiler, "--target", "wasm64", "crypto.dk", "-o", "web.ll")
    assert (root / "web.ll").read_text(encoding="utf-8").splitlines()[0] == "; duck-libraries 2"
    web_checks = ""
    if args.builder and args.emcc and args.node:
        # Json beside it: C and C++ sources in one link.
        (root / "json.dk").write_text("WithJson\n#{\n    void Reads() { document :: Json.Parse(\"[1]\") }\n}\n",
                                      encoding="utf-8")
        (root / "CryptoWeb.dkp").write_text('version = 1\n[project]\nname = "CryptoWeb"\nentry = "app"\n'
                                            '[modules.app]\nsources = ["crypto.dk", "json.dk"]\n', encoding="utf-8")
        for profile in ("debug", "release"):
            run(args.builder, "build", "CryptoWeb.dkp", "--compiler", args.compiler, "--target", "wasm64",
                "--profile", profile, "--emcc", args.emcc, timeout=600)
            folder = root / f".duck/build/wasm64/{profile}"
            outputs = {"Node": run(args.node, str(folder / "CryptoWeb.js")).stdout}
            if args.browser:
                outputs["browser"] = browse(args.browser, folder, "CryptoWeb.js", root / f"profile {profile}")
            for where, output in outputs.items():
                lines = output.splitlines()
                failed = [i + 1 for i, line in enumerate(lines) if line != "1"]
                assert len(lines) == CHECKS and not failed, f"{where} {profile}: checks {failed} of {CHECKS} failed:\n{output}"
        web_checks = ", also on wasm64 in " + " and ".join(outputs)

    # Another system's build needs that system's library.
    other = "linux" if os.name == "nt" else "windows"
    error = run(args.compiler, "--target", other, "crypto.dk", "-o", "other.ll", success=False).stderr
    assert "--runtime crypto=" in error, error

print(f"Crypto: {CHECKS} checks passed{web_checks} (RFC 7748, RFC 8032, XChaCha20-Poly1305, BLAKE2b, SHA-512, HMAC, "
      "crypto_kx session keys, RFC 5869 HKDF, Argon2id)")
