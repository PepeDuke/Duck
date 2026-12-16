"""Runs primitives.cpp's program, and compares its key exchanges with another
implementation's: `primitives.py PROGRAM... [-- FOLDER]`, where PROGRAM may be a
command such as `wsl ./primitives` and FOLDER, with what certificates.py
makes, is as that command sees it."""

import subprocess
import sys
import tempfile

try:
    from cryptography.hazmat.primitives import serialization
    from cryptography.hazmat.primitives.asymmetric import ec, x25519
except ImportError:
    print("skipped: this Python does not have the cryptography package")
    sys.exit(77)

from certificates import make


def main():
    if "--" in sys.argv:
        split = sys.argv.index("--")
        program, folder = sys.argv[1:split], sys.argv[split + 1]
        subprocess.run([*program, folder], check=True)
    else:
        program = sys.argv[1:]
        with tempfile.TemporaryDirectory() as folder:
            make(folder)
            subprocess.run([*program, folder], check=True)

    def ask(curve, public):
        mine, secret = subprocess.run([*program, "agree", curve, public.hex()], check=True, capture_output=True,
                                      text=True).stdout.split()
        return bytes.fromhex(mine), bytes.fromhex(secret)

    for _ in range(8):
        key = x25519.X25519PrivateKey.generate()
        public = key.public_key().public_bytes(serialization.Encoding.Raw, serialization.PublicFormat.Raw)
        theirs, secret = ask("x25519", public)
        assert key.exchange(x25519.X25519PublicKey.from_public_bytes(theirs)) == secret, "X25519 disagrees"
        # RFC 7748: the top bit of a public key is ignored.
        theirs, secret = ask("x25519", public[:31] + bytes([public[31] | 0x80]))
        assert key.exchange(x25519.X25519PublicKey.from_public_bytes(theirs)) == secret, "X25519 uses the top bit"
        key = ec.generate_private_key(ec.SECP256R1())
        public = key.public_key().public_bytes(serialization.Encoding.X962, serialization.PublicFormat.UncompressedPoint)
        theirs, secret = ask("p256", public)
        theirs = ec.EllipticCurvePublicKey.from_encoded_point(ec.SECP256R1(), theirs)
        assert key.exchange(ec.ECDH(), theirs) == secret, "P-256 disagrees"
    print("key exchanges agree")


if __name__ == "__main__":
    main()
