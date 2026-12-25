#!/usr/bin/env python3
"""Spec 058: hugr_node as an extension repository in duckdb's protocol - what the release publishes on GitHub Pages.

  scripts/extension_repository.py sign --pub-out <pem> --out <dir> <loadable>...
      A fresh RSA-2048 key, made in a temporary directory, signs each .duckdb_extension as duckdb verifies it. <dir>
      gets <name>-<version>-<platform>.duckdb_extension.gz per file (the version and platform its footer carries),
      <pem> the key's public half. The private key goes with the temporary directory: nothing keeps it.

  scripts/extension_repository.py site --out <dir> --release <tag>=<dir> [--release <tag>=<dir>]...
      The site of the releases given, newest first. Each release's <dir> holds its signed .gz files (as `sign` names
      them) and its public key (one .pem); every file must verify against that key and carry <tag> as its footer's
      version. Writes, under <out>:
        .nojekyll
        repository/.well-known/duckdb-extension-repo.json      {"version": 1, "signature_keys": [<PEM>, ...]}
        repository/<duckdb>/<platform>/<name>.duckdb_extension.gz                  the newest release
        repository/<name>/<tag>/<duckdb>/<platform>/<name>.duckdb_extension.gz    every release
      (duckdb's unversioned and versioned templates, which the platform's orchestrator fetches by).

  scripts/extension_repository.py kept --charts <owner/repository> [--newest 4] [--most 9]
      Which releases stay on the site beside the one being published: the repository's releases on stdin, newest first,
      one a line; out, in the same order, the newest and every one a released chart of <owner/repository> pins (its
      charts/hugr/values.yaml at each tag v*): a chart that was released must go on installing. At most --most of them,
      for the site's size: past it the oldest pins go, with a warning.

  scripts/extension_repository.py verify <dir>
      Every file under <dir>/repository is the discovery document or under one of the two templates, carries the
      footer its path names, and verifies against a key the document lists. Exits 1 with the reasons otherwise.

A signature is what duckdb verifies: the file but its last 256 bytes in 1 MiB chunks, each hashed with SHA-256, the
concatenated hashes hashed again, that digest signed with RSA PKCS#1 v1.5 / SHA-256 into the last 256 bytes. The
keys are read from the document by duckdb and by the orchestrator alike (PEM, SubjectPublicKeyInfo).
"""
import argparse
import gzip
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import urllib.error
import urllib.request

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from ext_footer import parse_footer  # noqa: E402

SIGNATURE_SIZE = 256
CHUNK = 1048576
DOCUMENT = os.path.join(".well-known", "duckdb-extension-repo.json")
NAME = re.compile(r"^[a-z0-9_]+$")
PART = re.compile(r"^[A-Za-z0-9._+-]+$")
SUFFIX = ".duckdb_extension.gz"


def fail(message):
    sys.exit(f"extension_repository: {message}")


def digest(data):
    body = bytes(data[:-SIGNATURE_SIZE])
    chunks = [hashlib.sha256(body[i:i + CHUNK]).digest() for i in range(0, len(body), CHUNK)]
    return hashlib.sha256(b"".join(chunks)).digest()


def openssl(*args):
    return subprocess.run(["openssl", *args], check=True, capture_output=True)


def sign_bytes(private_pem, data, tmp):
    path = os.path.join(tmp, "digest")
    with open(path, "wb") as f:
        f.write(digest(data))
    signature = openssl("pkeyutl", "-sign", "-inkey", private_pem, "-pkeyopt", "digest:sha256", "-in", path).stdout
    if len(signature) != SIGNATURE_SIZE:
        fail(f"a {len(signature) * 8}-bit signature: duckdb verifies RSA-2048")
    return bytes(data[:-SIGNATURE_SIZE]) + signature


def verifies(public_pem_text, data, tmp):
    """Whether data's signature verifies against the public key (PEM text)."""
    key, sig, dig = (os.path.join(tmp, n) for n in ("key.pem", "signature", "digest"))
    with open(key, "w") as f:
        f.write(public_pem_text)
    with open(sig, "wb") as f:
        f.write(data[-SIGNATURE_SIZE:])
    with open(dig, "wb") as f:
        f.write(digest(data))
    result = subprocess.run(["openssl", "pkeyutl", "-verify", "-pubin", "-inkey", key, "-pkeyopt", "digest:sha256",
                             "-in", dig, "-sigfile", sig], capture_output=True)
    return result.returncode == 0


def public_pem(text):
    """The text as one PEM public key (SubjectPublicKeyInfo), or a failure."""
    text = text.strip() + "\n"
    if not text.startswith("-----BEGIN PUBLIC KEY-----") or text.count("-----BEGIN") != 1:
        fail("a key that is not one PEM public key (SubjectPublicKeyInfo)")
    return text


def cmd_sign(args):
    files = []
    for path in args.loadables:
        name = os.path.basename(path)
        if not name.endswith(".duckdb_extension") or not NAME.match(name[: -len(".duckdb_extension")]):
            fail(f"{path}: not a <name>.duckdb_extension")
        data = open(path, "rb").read()
        meta = parse_footer(data, name[: -len(".duckdb_extension")], path)
        if not meta["extension_version"] or not PART.match(meta["extension_version"]):
            fail(f"{path}: its footer carries no usable version ({meta['extension_version']!r})")
        files.append((meta, data))
    os.makedirs(args.out, exist_ok=True)
    with tempfile.TemporaryDirectory() as tmp:  # 0700, removed with everything in it - the private key included
        key = os.path.join(tmp, "key.pem")
        openssl("genpkey", "-algorithm", "RSA", "-pkeyopt", "rsa_keygen_bits:2048", "-out", key)
        public = openssl("pkey", "-in", key, "-pubout").stdout
        for meta, data in files:
            out = os.path.join(args.out, f"{meta['name']}-{meta['extension_version']}-{meta['platform']}{SUFFIX}")
            with open(out, "wb") as f:
                f.write(gzip.compress(sign_bytes(key, data, tmp), mtime=0))
            print(f"  signed {os.path.basename(out)}")
    with open(args.pub_out, "wb") as f:
        f.write(public)
    print(f"  the public key: {args.pub_out} (the private key is gone)")


def release_files(tag, folder, tmp):
    """A release's (meta, gz bytes) per file and its public key, each file checked against both."""
    pems = [n for n in os.listdir(folder) if n.endswith(".pem")]
    if len(pems) != 1:
        fail(f"release {tag}: {folder} holds {len(pems)} .pem files, not one")
    key = public_pem(open(os.path.join(folder, pems[0])).read())
    out = []
    for n in sorted(os.listdir(folder)):
        if not n.endswith(SUFFIX):
            continue
        name = n.split("-", 1)[0]
        if not NAME.match(name):
            fail(f"release {tag}: {n} names no extension")
        gz = open(os.path.join(folder, n), "rb").read()
        data = gzip.decompress(gz)
        meta = parse_footer(data, name, n)
        if meta["extension_version"] != tag:
            fail(f"release {tag}: {n} carries version {meta['extension_version']!r} - a release's files carry its tag")
        if not verifies(key, data, tmp):
            fail(f"release {tag}: {n} does not verify against the release's key")
        out.append((meta, gz))
    if not out:
        fail(f"release {tag}: {folder} holds no {SUFFIX} files")
    return out, key


def write(path, data):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as f:
        f.write(data)


def cmd_site(args):
    releases = []
    for item in args.release:
        tag, sep, folder = item.partition("=")
        if not sep or not PART.match(tag) or not os.path.isdir(folder):
            fail(f"--release {item!r}: <tag>=<dir>")
        releases.append((tag, folder))
    if len({t for t, _ in releases}) != len(releases):
        fail("a release given twice")
    if os.path.exists(args.out) and os.listdir(args.out):
        fail(f"{args.out} is not empty")
    repository = os.path.join(args.out, "repository")
    keys = []
    with tempfile.TemporaryDirectory() as tmp:
        for i, (tag, folder) in enumerate(releases):
            files, key = release_files(tag, folder, tmp)
            if key not in keys:
                keys.append(key)
            for meta, gz in files:
                file = f"{meta['name']}{SUFFIX}"
                write(os.path.join(repository, meta["name"], tag, meta["duckdb_version"], meta["platform"], file), gz)
                if i == 0:  # the newest release is also at the unversioned path
                    write(os.path.join(repository, meta["duckdb_version"], meta["platform"], file), gz)
            print(f"  {tag}: " + ", ".join(f"{m['name']} {m['duckdb_version']}/{m['platform']}" for m, _ in files))
    write(os.path.join(repository, DOCUMENT), json.dumps({"version": 1, "signature_keys": keys}, indent=2).encode())
    write(os.path.join(args.out, ".nojekyll"), b"")
    print(f"site {args.out}: {len(releases)} release(s), {len(keys)} key(s)")


def pinned_version(values):
    """The release of hugr_node an umbrella chart's values.yaml pins, or None (a chart from before spec 058)."""
    pins = set(re.findall(r"^\s*extension:\s*\{source:\s*hugr,\s*version:\s*\"?(v[0-9A-Za-z.+-]+)\"?\s*\}", values, re.M))
    if len(pins) > 1:
        fail(f"the chart pins several hugr_node versions: {sorted(pins)}")
    return pins.pop() if pins else None


def chart_pins(repository):
    """{chart tag: the hugr_node release it pins}; a passing error fails, never an empty answer."""
    listed = subprocess.run(["git", "ls-remote", "--tags", "--refs", f"https://github.com/{repository}", "refs/tags/v*"],
                            check=True, capture_output=True, text=True).stdout
    tags = [line.rsplit("/", 1)[1] for line in listed.splitlines()]
    if not tags:
        fail(f"{repository} answers no release tag")
    pins = {}
    for tag in tags:
        url = f"https://raw.githubusercontent.com/{repository}/{tag}/charts/hugr/values.yaml"
        try:
            with urllib.request.urlopen(url, timeout=60) as answer:
                version = pinned_version(answer.read().decode())
        except urllib.error.HTTPError as e:
            if e.code != 404:
                raise
            continue  # a tag from before the umbrella chart
        if version:
            pins[tag] = version
        else:
            print(f"::warning::{repository} {tag} pins no hugr_node of the source hugr", file=sys.stderr)
    return pins


def kept_releases(releases, pinned, newest, most):
    """(the releases that stay, the pinned ones there is no room for), both newest first."""
    keep, dropped = set(releases[:newest]), []
    for tag in releases[newest:]:
        if tag in pinned:
            if len(keep) < most:
                keep.add(tag)
            else:
                dropped.append(tag)
    return [t for t in releases if t in keep], dropped


def cmd_kept(args):
    releases = [line.strip() for line in sys.stdin if line.strip()]
    pins = chart_pins(args.charts)
    keep, dropped = kept_releases(releases, set(pins.values()), args.newest, args.most)
    for tag in dropped:
        charts = ", ".join(c for c, v in pins.items() if v == tag)
        print(f"::warning::no room on the site for hugr_node {tag}: the chart {charts} no longer installs from it",
              file=sys.stderr)
    print("\n".join(keep))


def cmd_verify(args):
    repository = os.path.join(args.dir, "repository")
    document = os.path.join(repository, DOCUMENT)
    if not os.path.isfile(document):
        fail(f"no {DOCUMENT} under {repository}")
    try:
        keys = [public_pem(k) for k in json.load(open(document))["signature_keys"]]
    except (ValueError, KeyError, TypeError):
        fail(f"{document}: not {{\"signature_keys\": [<PEM>, ...]}}")
    if not keys:
        fail(f"{document}: no signature_keys")
    problems, checked = [], 0
    by_version = {}
    with tempfile.TemporaryDirectory() as tmp:
        for root, _, names in os.walk(repository):
            for n in names:
                path = os.path.join(root, n)
                rel = os.path.relpath(path, repository).split(os.sep)
                if rel == DOCUMENT.split(os.sep):
                    continue
                if not n.endswith(SUFFIX) or not NAME.match(n[: -len(SUFFIX)]):
                    problems.append(f"{'/'.join(rel)}: not an extension of the repository")
                    continue
                name = n[: -len(SUFFIX)]
                if len(rel) == 3:
                    want = {"duckdb_version": rel[0], "platform": rel[1]}
                elif len(rel) == 5 and rel[0] == name:
                    want = {"extension_version": rel[1], "duckdb_version": rel[2], "platform": rel[3]}
                else:
                    problems.append(f"{'/'.join(rel)}: under neither of duckdb's templates")
                    continue
                gz = open(path, "rb").read()
                try:
                    data = gzip.decompress(gz)
                    meta = parse_footer(data, name, "/".join(rel))
                except (OSError, ValueError, EOFError) as e:
                    problems.append(f"{'/'.join(rel)}: {e}")
                    continue
                wrong = [k for k, v in want.items() if meta[k] != v]
                if wrong:
                    problems.append(f"{'/'.join(rel)}: its footer's {', '.join(wrong)} is not its path's")
                    continue
                if not any(verifies(k, data, tmp) for k in keys):
                    problems.append(f"{'/'.join(rel)}: signed by no key the discovery document lists")
                    continue
                if len(rel) == 5:
                    by_version[(name, rel[1], rel[2], rel[3])] = gz
                checked += 1
        # the unversioned file is one of the versioned ones: the newest release's, as the site wrote it
        for root, _, names in os.walk(repository):
            rel = os.path.relpath(root, repository).split(os.sep)
            for n in names:
                if len(rel) == 2 and n.endswith(SUFFIX) and NAME.match(n[: -len(SUFFIX)]):
                    name, gz = n[: -len(SUFFIX)], open(os.path.join(root, n), "rb").read()
                    try:
                        version = parse_footer(gzip.decompress(gz), name)["extension_version"]
                    except (OSError, ValueError, EOFError):
                        continue  # reported above
                    if by_version.get((name, version, rel[0], rel[1])) != gz:
                        problems.append(f"{'/'.join(rel + [n])}: not the versioned file of its release {version}")
    if problems:
        for p in problems:
            print(f"  {p}", file=sys.stderr)
        fail(f"{len(problems)} problem(s) in {repository}")
    if checked == 0:
        fail(f"no extension under {repository}")
    print(f"verified {repository}: {checked} file(s), {len(keys)} key(s)")


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    sub = parser.add_subparsers(dest="command", required=True)
    p = sub.add_parser("sign", help="sign loadables with a key made for them; keep its public half alone")
    p.add_argument("--pub-out", required=True)
    p.add_argument("--out", required=True)
    p.add_argument("loadables", nargs="+")
    p = sub.add_parser("site", help="the repository's site from releases' signed files, newest first")
    p.add_argument("--out", required=True)
    p.add_argument("--release", action="append", required=True, metavar="TAG=DIR")
    p = sub.add_parser("kept", help="which releases stay on the site: the newest, and those released charts pin")
    p.add_argument("--charts", required=True, metavar="OWNER/REPOSITORY")
    p.add_argument("--newest", type=int, default=4)
    p.add_argument("--most", type=int, default=9)
    p = sub.add_parser("verify", help="check a site: its layout, footers and signatures")
    p.add_argument("dir")
    args = parser.parse_args()
    if not shutil.which("openssl"):
        fail("openssl is not on PATH")
    {"sign": cmd_sign, "site": cmd_site, "kept": cmd_kept, "verify": cmd_verify}[args.command](args)


if __name__ == "__main__":
    main()
