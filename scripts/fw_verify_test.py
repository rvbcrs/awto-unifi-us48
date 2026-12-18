#!/usr/bin/env python3
"""Host test of tools/fw-verify.c: the key file holds the release key and optionally successor keys, one per line; a
signature by any of them is valid. Needs a host C compiler (cc) and the Python package cryptography."""
import subprocess
import sys
import tempfile
from pathlib import Path

from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey

ROOT = Path(__file__).resolve().parent.parent


def pub(k: Ed25519PrivateKey) -> str:
    return k.public_key().public_bytes(serialization.Encoding.Raw, serialization.PublicFormat.Raw).hex()


def main() -> int:
    with tempfile.TemporaryDirectory() as d:
        t = Path(d)
        exe = t / "fw-verify"
        subprocess.run(["cc", "-O2", "-o", str(exe), str(ROOT / "tools/fw-verify.c")], check=True)
        a, b, c = (Ed25519PrivateKey.generate() for _ in range(3))
        msg = b"board=US-48\nbuild=2612181913\n"
        (t / "m").write_bytes(msg)

        def run(keytext: str, signer: Ed25519PrivateKey) -> int:
            (t / "pub").write_text(keytext)
            (t / "sig").write_text(signer.sign(msg).hex() + "\n")
            return subprocess.run([str(exe), str(t / "pub"), str(t / "m"), str(t / "sig")], capture_output=True).returncode

        cases = [
            ("one key, signed with it", f"{pub(a)}\n", a, 0),
            ("one key, signed with another", f"{pub(a)}\n", b, 1),
            ("release and successor key, signed with the release key", f"{pub(a)}\n{pub(b)}\n", a, 0),
            ("release and successor key, signed with the successor", f"{pub(a)}\n{pub(b)}\n", b, 0),
            ("release and successor key, signed with a third key", f"{pub(a)}\n{pub(b)}\n", c, 1),
            ("no key", "", a, 2),
            ("a key one digit short", f"{pub(a)[:63]}\n", a, 2),
            ("not hex", "x" * 64 + "\n", a, 2),
            ("nine keys (max 8)", f"{pub(c)}\n" * 8 + f"{pub(a)}\n", a, 2),
        ]
        bad = 0
        for what, keys, signer, want in cases:
            got = run(keys, signer)
            print(f"{'ok  ' if got == want else 'FAIL'} {what}: exit {got}, want {want}")
            bad += got != want
        st = subprocess.run([str(exe), "-T"], capture_output=True, text=True)
        print(f"{'ok  ' if st.returncode == 0 else 'FAIL'} selftest: {st.stdout.strip()}")
        bad += st.returncode != 0
        return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
