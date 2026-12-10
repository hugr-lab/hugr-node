#!/usr/bin/env python3
"""Spec 055: assemble a node's boot repository - a local folder in duckdb's repository layout that a node loads httpfs
and hugr_node from before anything remote can be read - every extension in it signed with one key.

    scripts/boot_repository.py <out dir> <signing key, PEM> <extension>... [--httpfs]

<extension> is a .duckdb_extension file (hugr_node, and any other). --httpfs adds duckdb's own httpfs for their duckdb
and platform, downloaded from extensions.duckdb.org. Each is re-signed with the key, so the folder trusts the key alone:

  .well-known/duckdb-extension-repo.json                           the key's public half
  <duckdb>/<platform>/<name>.duckdb_extension.gz                   the latest of each (INSTALL without VERSION)
  <name>/<version>/<duckdb>/<platform>/<name>.duckdb_extension.gz  each at its version (INSTALL ... VERSION)

A signature is what duckdb verifies: the file but its last 256 bytes in 1 MiB chunks, each hashed with SHA-256, the
concatenated hashes hashed again, that digest signed with RSA PKCS#1 v1.5 / SHA-256 into the last 256 bytes.
"""
import argparse
import base64
import gzip
import hashlib
import json
import os
import subprocess
import sys
import tempfile
import urllib.request

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from ext_footer import read_footer  # noqa: E402  the name, platform, duckdb and extension versions a file carries


def public_key_of(private_pem):
    der = subprocess.run(["openssl", "rsa", "-in", private_pem, "-pubout", "-outform", "DER"], check=True,
                         capture_output=True).stdout
    return base64.b64encode(der).decode()


def signed(private_pem, data):
    body = bytes(data[:-256])
    chunks = [hashlib.sha256(body[i:i + 1048576]).digest() for i in range(0, len(body), 1048576)]
    digest = hashlib.sha256(b"".join(chunks)).digest()
    with tempfile.NamedTemporaryFile() as f:
        f.write(digest)
        f.flush()
        signature = subprocess.run(["openssl", "pkeyutl", "-sign", "-inkey", private_pem, "-pkeyopt", "digest:sha256",
                                    "-in", f.name], check=True, capture_output=True).stdout
    if len(signature) != 256:
        sys.exit(f"boot_repository: a {len(signature) * 8}-bit key - duckdb verifies RSA-2048 signatures")
    return body + signature


def place(out, private_pem, path):
    meta = read_footer(path)
    data = signed(private_pem, open(path, "rb").read())
    compressed = gzip.compress(data)
    name = meta["name"]
    for directory in (os.path.join(out, meta["duckdb_version"], meta["platform"]),
                      os.path.join(out, name, meta["extension_version"], meta["duckdb_version"], meta["platform"])):
        os.makedirs(directory, exist_ok=True)
        with open(os.path.join(directory, f"{name}.duckdb_extension.gz"), "wb") as f:
            f.write(compressed)
    return meta


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("out")
    parser.add_argument("key")
    parser.add_argument("extensions", nargs="+")
    parser.add_argument("--httpfs", action="store_true", help="add duckdb's own httpfs for their duckdb and platform")
    args = parser.parse_args()

    placed = [place(args.out, args.key, path) for path in args.extensions]
    targets = {(m["duckdb_version"], m["platform"]) for m in placed}
    if len(targets) != 1:
        sys.exit(f"boot_repository: the extensions are for several duckdb versions or platforms: {sorted(targets)}")
    duckdb, platform = targets.pop()
    if args.httpfs:
        url = f"https://extensions.duckdb.org/{duckdb}/{platform}/httpfs.duckdb_extension.gz"
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "httpfs.duckdb_extension")
            with open(path, "wb") as f:
                request = urllib.request.Request(url, headers={"User-Agent": "boot-repository"})
                f.write(gzip.decompress(urllib.request.urlopen(request, timeout=120).read()))
            placed.append(place(args.out, args.key, path))

    os.makedirs(os.path.join(args.out, ".well-known"), exist_ok=True)
    with open(os.path.join(args.out, ".well-known", "duckdb-extension-repo.json"), "w") as f:
        json.dump({"version": 1, "signature_keys": [public_key_of(args.key)]}, f)
    for m in placed:
        print(f"  {m['name']} {m['extension_version']} ({duckdb}/{platform})")
    print(f"boot repository {args.out}: signed with the key alone")


if __name__ == "__main__":
    main()
