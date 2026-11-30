"""Check VK's supplemental CA chain against the unchanged shared trust bundle."""
import hashlib
from pathlib import Path
import re
import ssl
import subprocess
import tempfile


def main():
    root = Path(__file__).resolve().parents[1]
    original = root / "romfs/cacert.pem"
    base = original.read_bytes()
    stream = (root / "romfs/vkplay-stream-ca.pem").read_bytes()
    assert stream.startswith(base), "VK must retain the complete shared trust bundle"
    additions = re.findall(
        rb"-----BEGIN CERTIFICATE-----.*?-----END CERTIFICATE-----",
        stream[len(base):], re.S,
    )
    expected = [
        "238b85a0099c65b970477d5724f1a1d475ce5058cffe4efa8733899bdb863c47",
        "072639d0b140d5bffae16ad9c3f6cc6086040621f51ee61a6d46a8915c07cf76",
    ]
    assert len(additions) == len(expected), "Only the two verified CA certificates may be added"
    for certificate, digest in zip(additions, expected):
        der = ssl.PEM_cert_to_DER_cert(certificate.decode("ascii"))
        assert hashlib.sha256(der).hexdigest() == digest
    with tempfile.TemporaryDirectory(prefix="vk-stream-ca-") as folder:
        yr2 = Path(folder) / "yr2.pem"
        cross = Path(folder) / "root-yr-by-x1.pem"
        yr2.write_bytes(additions[0] + b"\n")
        cross.write_bytes(additions[1] + b"\n")
        for certificate in (cross, yr2):
            subprocess.run(
                ["openssl", "verify", "-CAfile", str(original), "-untrusted", str(cross), str(certificate)],
                check=True, capture_output=True, text=True,
            )
    print("VK supplemental CA fingerprints and chain to original trusted roots: passed")


if __name__ == "__main__":
    main()
