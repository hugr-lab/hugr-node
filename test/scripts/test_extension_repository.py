#!/usr/bin/env python3
"""Spec 058: scripts/extension_repository.py - sign, site, verify - on loadables made here (a body and duckdb's
footer). Needs python3 and openssl; run from anywhere:

    python3 test/scripts/test_extension_repository.py
"""
import gzip
import json
import os
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
SCRIPT = os.path.join(ROOT, "scripts", "extension_repository.py")
sys.path.insert(0, os.path.dirname(SCRIPT))
from extension_repository import kept_releases, pinned_version  # noqa: E402

failures = []


def check(ok, what):
    print(("  ok:   " if ok else "  FAIL: ") + what)
    if not ok:
        failures.append(what)


def loadable(folder, name, version, platform, duckdb="v2.0.1", body=b""):
    """A .duckdb_extension: a body, then duckdb's footer (8 fields of 32 bytes in reverse order) and a blank signature"""
    fields = ["4", platform, duckdb, version, "CPP", "", "", ""]
    metadata = b"".join(f.encode().ljust(32, b"\0") for f in reversed(fields))
    path = os.path.join(folder, f"{name}.duckdb_extension")
    with open(path, "wb") as f:
        f.write((body or os.urandom(3 * 1048576 + 123)) + metadata + b"\0" * 256)
    return path


def run(*args):
    return subprocess.run([sys.executable, SCRIPT, *args], capture_output=True, text=True)


def release(tmp, tag, platforms=("linux_amd64", "linux_arm64")):
    """A release's folder as the release job makes it: `sign` over one loadable per platform"""
    folder = os.path.join(tmp, f"release-{tag}")
    built = os.path.join(tmp, f"build-{tag}")
    os.makedirs(built)
    paths = []
    for p in platforms:
        d = os.path.join(built, p)
        os.makedirs(d)
        paths.append(loadable(d, "hugr_node", tag, p))
    r = run("sign", "--pub-out", os.path.join(folder, f"hugr_node-{tag}.pem"), "--out", folder, *paths)
    check(r.returncode == 0, f"sign {tag}: {r.stderr.strip()}")
    return folder


def main():
    with tempfile.TemporaryDirectory() as tmp:
        old, new = release(tmp, "v0.5.9"), release(tmp, "v0.6.0")
        names = sorted(os.listdir(new))
        check(names == ["hugr_node-v0.6.0-linux_amd64.duckdb_extension.gz",
                        "hugr_node-v0.6.0-linux_arm64.duckdb_extension.gz", "hugr_node-v0.6.0.pem"],
              f"sign writes the signed files and the public key, nothing else: {names}")
        pem = open(os.path.join(new, "hugr_node-v0.6.0.pem")).read()
        check(pem.startswith("-----BEGIN PUBLIC KEY-----") and "PRIVATE" not in pem, "the .pem is a public key")
        check(not any("PRIVATE" in open(os.path.join(dp, f), "rb").read().decode("latin-1")
                      for dp, _, fs in os.walk(tmp) for f in fs), "no private key anywhere after sign")

        site = os.path.join(tmp, "site")
        r = run("site", "--out", site, "--release", f"v0.6.0={new}", "--release", f"v0.5.9={old}")
        check(r.returncode == 0, f"site from two releases: {r.stderr.strip()}")
        repo = os.path.join(site, "repository")
        for rel in ["v2.0.1/linux_amd64/hugr_node.duckdb_extension.gz",
                    "v2.0.1/linux_arm64/hugr_node.duckdb_extension.gz",
                    "hugr_node/v0.6.0/v2.0.1/linux_amd64/hugr_node.duckdb_extension.gz",
                    "hugr_node/v0.5.9/v2.0.1/linux_arm64/hugr_node.duckdb_extension.gz"]:
            check(os.path.isfile(os.path.join(repo, rel)), f"the site holds {rel}")
        doc = json.load(open(os.path.join(repo, ".well-known", "duckdb-extension-repo.json")))
        check(len(doc["signature_keys"]) == 2 and doc["signature_keys"][0] == pem,
              "the discovery document lists both releases' keys, the newest first")
        check(open(os.path.join(repo, "v2.0.1/linux_amd64/hugr_node.duckdb_extension.gz"), "rb").read() ==
              open(os.path.join(repo, "hugr_node/v0.6.0/v2.0.1/linux_amd64/hugr_node.duckdb_extension.gz"),
                   "rb").read(), "the unversioned path is the newest release")
        check(os.path.isfile(os.path.join(site, ".nojekyll")), "the site has .nojekyll")
        r = run("verify", site)
        check(r.returncode == 0, f"verify passes on the site: {r.stderr.strip()}")

        def tampered(edit, what):
            copy = os.path.join(tmp, "copy")
            shutil.rmtree(copy, ignore_errors=True)
            shutil.copytree(site, copy)
            edit(os.path.join(copy, "repository"))
            r = run("verify", copy)
            check(r.returncode != 0, f"verify refuses {what}: {r.stderr.strip().splitlines()[-1] if r.stderr else ''}")

        def flip(repo_dir):
            path = os.path.join(repo_dir, "hugr_node/v0.5.9/v2.0.1/linux_amd64/hugr_node.duckdb_extension.gz")
            data = bytearray(gzip.decompress(open(path, "rb").read()))
            data[1000] ^= 0xFF
            open(path, "wb").write(gzip.compress(bytes(data)))
        tampered(flip, "a byte changed in a file")

        foreign_dir = os.path.join(tmp, "foreign")
        os.makedirs(foreign_dir)
        p = loadable(foreign_dir, "hugr_node", "v0.5.9", "linux_amd64")
        r = run("sign", "--pub-out", os.path.join(foreign_dir, "k.pem"), "--out", foreign_dir, p)
        foreign = os.path.join(foreign_dir, "hugr_node-v0.5.9-linux_amd64.duckdb_extension.gz")

        def swap(repo_dir):
            shutil.copy(foreign, os.path.join(repo_dir, "hugr_node/v0.5.9/v2.0.1/linux_amd64/hugr_node.duckdb_extension.gz"))
        tampered(swap, "a file signed by a key the document does not list")

        def drop_key(repo_dir):
            path = os.path.join(repo_dir, ".well-known", "duckdb-extension-repo.json")
            d = json.load(open(path))
            d["signature_keys"] = d["signature_keys"][:1]
            json.dump(d, open(path, "w"))
        tampered(drop_key, "a release whose key the document no longer lists")

        def stray(repo_dir):
            open(os.path.join(repo_dir, "v2.0.1", "index.html"), "w").write("x")
        tampered(stray, "a file under neither template")

        def moved(repo_dir):
            src = os.path.join(repo_dir, "hugr_node/v0.5.9/v2.0.1/linux_arm64/hugr_node.duckdb_extension.gz")
            shutil.copy(src, os.path.join(repo_dir, "hugr_node/v0.5.9/v2.0.1/linux_amd64/hugr_node.duckdb_extension.gz"))
        tampered(moved, "a file at another platform's path")

        def stale(repo_dir):
            shutil.copy(os.path.join(repo_dir, "hugr_node/v0.5.9/v2.0.1/linux_amd64/hugr_node.duckdb_extension.gz"),
                        os.path.join(repo_dir, "v2.0.1/linux_amd64/hugr_node.duckdb_extension.gz"))
            os.remove(os.path.join(repo_dir, "hugr_node/v0.5.9/v2.0.1/linux_amd64/hugr_node.duckdb_extension.gz"))
        tampered(stale, "an unversioned file that is no release's versioned one")

        # site refuses: a release whose files carry another version, a file not of the release's key
        r = run("site", "--out", os.path.join(tmp, "s2"), "--release", f"v9.9.9={new}")
        check(r.returncode != 0 and "carries version" in r.stderr, "site refuses a tag that is not the footer's version")
        mixed = os.path.join(tmp, "mixed")
        shutil.copytree(old, mixed)
        shutil.copy(foreign, os.path.join(mixed, "hugr_node-v0.5.9-linux_amd64.duckdb_extension.gz"))
        r = run("site", "--out", os.path.join(tmp, "s3"), "--release", f"v0.5.9={mixed}")
        check(r.returncode != 0 and "does not verify" in r.stderr, "site refuses a file not signed by its release's key")
        r = run("site", "--out", site, "--release", f"v0.6.0={new}")
        check(r.returncode != 0 and "not empty" in r.stderr, "site refuses to write into a folder that is not empty")

        # sign refuses a loadable whose footer carries no version
        bad_dir = os.path.join(tmp, "bad")
        os.makedirs(bad_dir)
        r = run("sign", "--pub-out", os.path.join(bad_dir, "k.pem"), "--out", bad_dir,
                loadable(bad_dir, "hugr_node", "", "linux_amd64"))
        check(r.returncode != 0 and "no usable version" in r.stderr, "sign refuses a loadable without a version")

    # kept: the newest, and what a released chart pins, within the site's room
    values = """hugr-platform:
  platform:
    spec:
      node:
        # hugr_node: e.g. {source: hugr, version: v0.0.1}
        image: ghcr.io/hugr-lab/hugr-node:v0.6.2
        extension: {source: hugr, version: v0.6.2}
"""
    check(pinned_version(values) == "v0.6.2", "a chart's pin is read from its values, not from a comment")
    check(pinned_version("extension: {source: kista}\n") is None, "a chart of another source pins nothing")
    listed = [f"v0.6.{n}" for n in range(17, 0, -1)]
    keep, dropped = kept_releases(listed, {"v0.6.2", "v0.6.16"}, 4, 9)
    check(keep == ["v0.6.17", "v0.6.16", "v0.6.15", "v0.6.14", "v0.6.2"] and not dropped,
          "a release out of the newest stays while a released chart pins it")
    keep, dropped = kept_releases(listed, {"v0.6.9", "v0.6.5", "v0.6.2"}, 4, 6)
    check(keep[4:] == ["v0.6.9", "v0.6.5"] and dropped == ["v0.6.2"], "past the site's room the oldest pin goes, named")

    print("PASS" if not failures else f"FAIL: {len(failures)}")
    sys.exit(1 if failures else 0)


if __name__ == "__main__":
    main()
