#!/usr/bin/env python3
"""Signing key and signatures for Josho's "Update" menu item.

  sign_update.py keygen <private_key.pem>
      Create the key (once). Also writes its public half to
      components/ota_update/ota_pubkey.h, which is built into the firmware.
  sign_update.py pubkey <private_key.pem>
      Write ota_pubkey.h again from an existing key.
  sign_update.py sign <private_key.pem> <firmware.bin>
      Write <firmware.bin>.sig; it goes into the release next to the firmware.
  sign_update.py verify <firmware.bin>
      Check <firmware.bin>.sig against ota_pubkey.h.

The key is ECDSA P-256; the signature is the raw 64 bytes r||s over the
SHA-256 of the file. Keep the private key out of the repository and keep a
copy: sticks only accept updates signed with it.

Needs the Python package "cryptography" (part of the ESP-IDF environment).
"""
import os, sys
from cryptography.exceptions import InvalidSignature
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import ec
from cryptography.hazmat.primitives.asymmetric.utils import (
    decode_dss_signature, encode_dss_signature)

HEADER = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                      "..", "components", "ota_update", "ota_pubkey.h")


def load_key(path):
    with open(path, "rb") as f:
        key = serialization.load_pem_private_key(f.read(), password=None)
    if not isinstance(key, ec.EllipticCurvePrivateKey) or key.curve.name != "secp256r1":
        sys.exit("%s is not an ECDSA P-256 key" % path)
    return key


def write_header(key):
    point = key.public_key().public_bytes(
        serialization.Encoding.X962, serialization.PublicFormat.UncompressedPoint)
    rows = [", ".join("0x%02x" % b for b in point[i:i + 12]) for i in range(0, len(point), 12)]
    with open(HEADER, "w") as f:
        f.write("/* Public key that signs Josho's updates (ECDSA P-256, uncompressed point).\n"
                " * Written by tools/sign_update.py; the private key is not in the repository. */\n"
                "static const unsigned char OTA_PUBKEY[65] = {\n    "
                + ",\n    ".join(rows) + "\n};\n")
    print("wrote", os.path.normpath(HEADER))


def read_header():
    import re
    with open(HEADER) as f:
        body = f.read().split("{", 1)[1]
    point = bytes(int(x, 16) for x in re.findall(r"0x([0-9a-fA-F]{2})", body))
    return ec.EllipticCurvePublicKey.from_encoded_point(ec.SECP256R1(), point)


def main():
    a = sys.argv[1:]
    if len(a) == 2 and a[0] == "keygen":
        if os.path.exists(a[1]):
            sys.exit("%s exists already; not overwriting a key" % a[1])
        key = ec.generate_private_key(ec.SECP256R1())
        os.makedirs(os.path.dirname(os.path.abspath(a[1])), exist_ok=True)
        fd = os.open(a[1], os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
        with os.fdopen(fd, "wb") as f:
            f.write(key.private_bytes(serialization.Encoding.PEM,
                                      serialization.PrivateFormat.PKCS8,
                                      serialization.NoEncryption()))
        print("wrote", a[1], "(keep it safe, and keep a copy)")
        write_header(key)
    elif len(a) == 2 and a[0] == "pubkey":
        write_header(load_key(a[1]))
    elif len(a) == 3 and a[0] == "sign":
        with open(a[2], "rb") as f:
            data = f.read()
        r, s = decode_dss_signature(load_key(a[1]).sign(data, ec.ECDSA(hashes.SHA256())))
        with open(a[2] + ".sig", "wb") as f:
            f.write(r.to_bytes(32, "big") + s.to_bytes(32, "big"))
        print("wrote", a[2] + ".sig")
    elif len(a) == 2 and a[0] == "verify":
        with open(a[1], "rb") as f:
            data = f.read()
        with open(a[1] + ".sig", "rb") as f:
            sig = f.read()
        if len(sig) != 64:
            sys.exit("signature must be 64 bytes")
        der = encode_dss_signature(int.from_bytes(sig[:32], "big"), int.from_bytes(sig[32:], "big"))
        try:
            read_header().verify(der, data, ec.ECDSA(hashes.SHA256()))
        except InvalidSignature:
            sys.exit("BAD signature: %s does not match ota_pubkey.h" % a[1])
        print("signature ok")
    else:
        sys.exit(__doc__)


if __name__ == "__main__":
    main()
