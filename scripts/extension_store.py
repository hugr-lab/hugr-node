#!/usr/bin/env python3
"""Spec 056: assemble a node's extension store without the platform - the two folders a node starts on, every
extension in them signed with one key.

    scripts/extension_store.py <out dir> <signing key, PEM> <extension>... [--httpfs] [--duckdb <cli>]

<extension> is a .duckdb_extension file (hugr_node, a catalog's scanner, any other). --httpfs adds duckdb's own httpfs
for their duckdb and platform, downloaded from extensions.duckdb.org. Each is re-signed with the key, then installed
into the set by duckdb's own CLI (--duckdb, default the `duckdb` on PATH: the same duckdb version and platform as the
extensions) from a temporary repository at the discovery folder's path, so duckdb writes the files and their .info:

  <out>/extensions/<duckdb>/<platform>/repositories/platform/<name>.duckdb_extension (+ .info)   HUGR_EXTENSIONS_DIR
  <out>/repository/.well-known/duckdb-extension-repo.json   the key's public half alone          HUGR_REPOSITORY_DIR

A node reads them at these very paths: each .info names the folder's path as its repository, and a node's
`INSTALL ... FROM platform` is a no-op only when its prefix is that path. Assemble where the node will read them, or
mount them at the same paths (a container: -v <out>:<out>:ro).

A signature is what duckdb verifies: the file but its last 256 bytes in 1 MiB chunks, each hashed with SHA-256, the
concatenated hashes hashed again, that digest signed with RSA PKCS#1 v1.5 / SHA-256 into the last 256 bytes.
"""
import argparse
import base64
import gzip
import hashlib
import json
import os
import shutil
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
        sys.exit(f"extension_store: a {len(signature) * 8}-bit key - duckdb verifies RSA-2048 signatures")
    return body + signature


def quoted(value):
    return "'" + value.replace("'", "''") + "'"


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("out")
    parser.add_argument("key")
    parser.add_argument("extensions", nargs="+")
    parser.add_argument("--httpfs", action="store_true", help="add duckdb's own httpfs for their duckdb and platform")
    parser.add_argument("--duckdb", default="duckdb", help="duckdb's own CLI that installs into the set")
    args = parser.parse_args()

    out = os.path.abspath(args.out)
    extensions_dir = os.path.join(out, "extensions")
    repository_dir = os.path.join(out, "repository")
    files = [(read_footer(path), path) for path in args.extensions]
    targets = {(m["duckdb_version"], m["platform"]) for m, _ in files}
    if len(targets) != 1:
        sys.exit(f"extension_store: the extensions are for several duckdb versions or platforms: {sorted(targets)}")
    duckdb, platform = targets.pop()
    cli = subprocess.run([args.duckdb, "-no-agent", "-noheader", "-list", "-c",
                          "SELECT (SELECT library_version FROM pragma_version()) || '/' || "
                          "(SELECT platform FROM pragma_platform())"], check=True, capture_output=True,
                         text=True).stdout.strip()
    if cli != f"{duckdb}/{platform}":
        sys.exit(f"extension_store: {args.duckdb} is duckdb {cli}, the extensions are for {duckdb}/{platform}")

    with tempfile.TemporaryDirectory() as tmp:
        if args.httpfs:
            url = f"https://extensions.duckdb.org/{duckdb}/{platform}/httpfs.duckdb_extension.gz"
            path = os.path.join(tmp, "httpfs.duckdb_extension")
            with open(path, "wb") as f:
                request = urllib.request.Request(url, headers={"User-Agent": "extension-store"})
                f.write(gzip.decompress(urllib.request.urlopen(request, timeout=120).read()))
            files.append((read_footer(path), path))

        # the discovery folder: the key's public half - and, for the install alone, the signed files in duckdb's
        # repository layout at the folder's own path, so each .info names it
        layout = os.path.join(repository_dir, duckdb, platform)
        os.makedirs(layout, exist_ok=True)
        os.makedirs(os.path.join(repository_dir, ".well-known"), exist_ok=True)
        os.makedirs(extensions_dir, exist_ok=True)
        with open(os.path.join(repository_dir, ".well-known", "duckdb-extension-repo.json"), "w") as f:
            json.dump({"version": 1, "signature_keys": [public_key_of(args.key)]}, f)
        try:
            for meta, path in files:
                with open(os.path.join(layout, f"{meta['name']}.duckdb_extension.gz"), "wb") as f:
                    f.write(gzip.compress(signed(args.key, open(path, "rb").read())))
            sql = [f"SET extension_directories = [{quoted(extensions_dir)}];",
                   "SET allow_extension_repositories = 'allowed';",
                   "SET autoinstall_known_extensions = false;",
                   "SET autoload_known_extensions = false;",
                   f"CREATE EXTENSION REPOSITORY platform WITH PREFIX {quoted(repository_dir)};"]
            # FORCE: a build already in the set is replaced. HOME: the repository's record stays in the temporary dir
            sql += [f"FORCE INSTALL \"{meta['name']}\" FROM platform;" for meta, _ in files]
            subprocess.run([args.duckdb, "-no-agent", "-bail", "-c", "\n".join(sql)], check=True,
                           stdout=subprocess.DEVNULL, env=dict(os.environ, HOME=tmp))
        finally:
            # the folder keeps its discovery document alone: the set is where a node finds the files
            shutil.rmtree(os.path.join(repository_dir, duckdb), ignore_errors=True)

    for meta, _ in files:
        print(f"  {meta['name']} {meta['extension_version']} ({duckdb}/{platform})")
    print(f"extension store {out}: the set {extensions_dir} (HUGR_EXTENSIONS_DIR), the discovery folder "
          f"{repository_dir} (HUGR_REPOSITORY_DIR) - signed with the key alone")


if __name__ == "__main__":
    main()
