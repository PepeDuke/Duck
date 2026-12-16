"""Makes the certificates the QUIC tests use, in the folder given."""

import datetime
import ipaddress
import sys
from pathlib import Path

from cryptography import x509
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import ec, rsa
from cryptography.x509.oid import ExtendedKeyUsageOID, NameOID


def save_key(path, key):
    path.write_bytes(key.private_bytes(serialization.Encoding.PEM, serialization.PrivateFormat.PKCS8,
                                       serialization.NoEncryption()))


def make(folder):
    """p256, p384, rsa and expired .pem/.key pairs for localhost, signed by authority.pem."""
    folder = Path(folder)
    folder.mkdir(parents=True, exist_ok=True)
    now = datetime.datetime.now(datetime.timezone.utc)
    day = datetime.timedelta(days=1)

    def name(text):
        return x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, text)])

    root = ec.generate_private_key(ec.SECP256R1())
    authority = (x509.CertificateBuilder().subject_name(name("Duck test authority")).issuer_name(name("Duck test authority"))
                 .public_key(root.public_key()).serial_number(x509.random_serial_number())
                 .not_valid_before(now - 30 * day).not_valid_after(now + 30 * day)
                 .add_extension(x509.BasicConstraints(ca=True, path_length=None), critical=True)
                 .add_extension(x509.KeyUsage(False, False, False, False, False, True, True, False, False), critical=True)
                 .add_extension(x509.SubjectKeyIdentifier.from_public_key(root.public_key()), critical=False)
                 .sign(root, hashes.SHA256()))
    (folder / "authority.pem").write_bytes(authority.public_bytes(serialization.Encoding.PEM))
    keys = {"p256": ec.generate_private_key(ec.SECP256R1()), "p384": ec.generate_private_key(ec.SECP384R1()),
            "rsa": rsa.generate_private_key(65537, 2048), "expired": ec.generate_private_key(ec.SECP256R1())}
    for kind, key in keys.items():
        # Browsers take a pinned certificate only when it lasts 14 days or less.
        start, end = (now - 9 * day, now - 2 * day) if kind == "expired" else (now - day, now + 9 * day)
        certificate = (x509.CertificateBuilder().subject_name(name("localhost")).issuer_name(authority.subject)
                       .public_key(key.public_key()).serial_number(x509.random_serial_number())
                       .not_valid_before(start).not_valid_after(end)
                       .add_extension(x509.SubjectAlternativeName([
                           x509.DNSName("localhost"), x509.IPAddress(ipaddress.ip_address("127.0.0.1")),
                           x509.IPAddress(ipaddress.ip_address("::1"))]), critical=False)
                       .add_extension(x509.ExtendedKeyUsage([ExtendedKeyUsageOID.SERVER_AUTH]), critical=False)
                       .add_extension(x509.AuthorityKeyIdentifier.from_issuer_public_key(root.public_key()), critical=False)
                       .sign(root, hashes.SHA256()))
        (folder / f"{kind}.pem").write_bytes(certificate.public_bytes(serialization.Encoding.PEM))
        save_key(folder / f"{kind}.key", key)


if __name__ == "__main__":
    make(sys.argv[1])
