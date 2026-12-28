# Spec 058: the release publishes hugr_node as an extension repository on GitHub Pages

- **Status**: implemented (accepted 2026-12-13)
- **Date**: 2026-12-13

## Summary

A platform node loads `hugr_node` from its platform's extension store, which the orchestrator fills from sources that
speak duckdb's repository protocol (hugr-platform spec 021). duckdb's own repositories do not carry `hugr_node`, so
today its only source is a kista channel that the release's assets are published into. The platform therefore cannot
start without kista.

This spec makes the release publish `hugr_node` itself, as a static repository on hugr-node's GitHub Pages:
signed, with the keys in the repository's discovery document. Any platform can take it from there. hugr-platform spec
024 makes it the chart's default source, and kista becomes one more optional source.

The owner, 2026-12-13: "Ну да давай в Githubpages".

## Problem

- **One source.** `hugr_node` comes only from kista (the chart's `node.extension: {source: kista}`). A platform
  without kista, or with kista down at install, gets no store set and no node.
- **Unsigned assets.** The release's archives hold the loadable unsigned; kista signs it at intake. A repository the
  orchestrator verifies "as duckdb does" must serve signed files.

## Design

### The repository

The release workflow's publish job builds the site and deploys it to GitHub Pages
(`https://hugr-lab.github.io/hugr-node/repository`):

```text
repository/.well-known/duckdb-extension-repo.json        {"signature_keys": ["<PEM>", ...]}
repository/<duckdb>/<platform>/hugr_node.duckdb_extension.gz                     the newest release
repository/hugr_node/<tag>/<duckdb>/<platform>/hugr_node.duckdb_extension.gz     each kept release
```

- **Layout.** duckdb's own templates, the unversioned and the versioned one, which the orchestrator's fetcher reads
  (`ExtensionURL`). `<tag>` is the release's tag, which is also the extension's footer version.
- **What is kept.** The last five releases, and every older one a released chart of hugr-platform pins, for linux_amd64
  and linux_arm64: a chart that was released must go on installing. A Pages deployment
  replaces the whole site, so each publish builds it again from those releases' assets. Nothing accumulates in git.

### Signing: a key per release, never stored

- **A key for each release.** The publish job makes an RSA-2048 key in the runner, signs that release's two loadables
  the way duckdb signs (spec 056's `extension_store.py` already does this for the e2e), and keeps only the public key.
  The private key is never written outside the job's temporary directory, and the job ends with it.
- **The release assets** gain the signed loadables (`hugr_node-<tag>-<platform>.duckdb_extension.gz`) and the public
  key (`hugr_node-<tag>.pem`). They carry the same build provenance as the archives.
- **The discovery document** lists the public keys of the kept releases. A key goes when its release does.

A stored signing key would add no trust here. The orchestrator takes a source's keys by discovery from the same
origin as its files (the owner: keys by discovery, never written into a profile). Whoever could change the files on
Pages could change the document too. Trust rests on GitHub Pages' TLS and on write access to hugr-node's release. A key
made per release has nothing to rotate, nothing to leak and no person tied to it.

### What stays

- The archives (the node CLI and the unsigned loadable) and the image, as today.
- Publishing into a kista channel stays possible for those who run one; the release does not do it.

## Security

- **Trust.** The platform verifies a fetched `hugr_node` against the discovery document's keys, then re-signs it with
  its own key (spec 021): what a node loads is what the platform accepted.
- **No secret.** The workflow keeps no signing key: each release's key exists only during its job.
- **Provenance.** The signed loadables carry the release's build attestation, as the archives do.
- **Pages.** The site holds only the signed loadables and public keys.

## Testing

- **The release's dry run** builds the site in a directory (it deploys nothing) and checks it:
  - every file is under duckdb's template;
  - each loadable verifies against the document's keys with `extstore`'s rules;
  - a loadable signed with another key does not verify.
- **The bootstrap e2e** takes `hugr_node` from that directory, served over https as a source with discovery keys,
  instead of the run's own signed set.
- **After the first tag,** hugr-platform's demo (spec 024) installs from the real Pages URL.

## As built (2026-12-13)

- **One script**, `scripts/extension_repository.py` (`ext_footer.parse_footer` reads a footer from bytes):
  - `sign --pub-out <pem> --out <dir> <loadable>...`: the key in a temporary directory (0700, removed with it),
    duckdb's signature (the same openssl call `extension_store.py` makes),
    `<name>-<version>-<platform>.duckdb_extension.gz` per file;
  - `site --out <dir> --release <tag>=<dir>...`: newest first; refuses a release whose files carry another version, or
    do not verify against the release's own key, and an output folder that is not empty;
  - `verify <dir>`: every file is the document or under one of the two templates, its footer is what its path names,
    it verifies against a key the document lists, and the unversioned file is the versioned file of its release.
- **The document** is `{"version": 1, "signature_keys": [<PEM>, ...]}`, newest key first: duckdb compacts a PEM key
  itself, and the orchestrator reads PEM or base64 DER.
- **The release workflow** has a job `repository` on every run, after the builds:
  - it signs both loadables with a fresh key;
  - on a tag, it takes the signed files and the key of the last four releases that have them (`gh release download`;
    releases from before this spec are skipped), and of the ones hugr-platform's released charts pin (`kept`, reading
    `charts/hugr/values.yaml` at each of its tags; added 2026-12-25, when charts v0.2.0 no longer installed: its v0.6.2
    had left the site);
  - it builds the site and runs `verify`;
  - it uploads the signed files (`repository-signed`) and, on a tag only, the site as the Pages artifact.

  `publish` adds the signed files and the key to the release, to `SHA256SUMS` and to the build provenance. A job
  `pages` (tag only, after `publish`) deploys the site. A dry run signs, builds and checks; it deploys nothing.
- **The tag is the footer's version.** duckdb versions an extension by `git describe` and keeps a tag of the form
  `v*.*.*` (v0.5.0's footer says `v0.5.0`). The job refuses a tag build whose footer says otherwise. A dry run's
  footer carries the commit, and its site is built under that.
- **Hidden files.** `actions/upload-pages-artifact@v3` packs `.well-known/` and `.nojekyll`; v4 would leave them out
  unless told.
- **Size.** A release is about 73 MB, both platforms gzipped. The newest release is stored twice (unversioned and
  versioned), so five releases make about 440 MB, under Pages' 1 GB; each file is about 37 MB, under its 100 MB. With the
  charts' pins at most ten releases stay (about 860 MB at v0.6.17's 78 MB); past that the oldest pin goes, with a
  warning. More needs another place to serve them from.
- **Checked against duckdb v2.0.1 itself.** A locally built `hugr_node` signed by `sign`, in a site from `site`:
  - duckdb's own `CREATE EXTENSION REPOSITORY ... WITH PREFIX '<site>/repository'` read the key from the document;
  - `INSTALL hugr_node FROM` it succeeded;
  - a copy with one byte changed was refused ("doesn't have a valid signature").
- **Not the bootstrap e2e.** A node never fetches from a source; the orchestrator does. hugr-platform spec 024's demo,
  which serves a site built by `sign` and `site` as the source `hugr`, proves that path instead.
- **Before the first tag:**
  - the repository needs GitHub Pages with the source "GitHub Actions";
  - the `github-pages` environment must allow deployments from tags `v*`. Its default rule allows only the default
    branch.
- **Tests:**
  - `test/scripts/test_extension_repository.py`, run by CI's lint job: sign; a site from two releases; verify passes;
    verify refuses a changed byte, a key not listed, a dropped key, a stray file, a file at another platform's path and
    an unversioned file that is no release's; site refuses a tag that is not the footer's, a file of another key and a
    folder that is not empty; sign refuses a loadable without a version;
  - the release's dry run on the real dists.

## Alternatives considered

- **A signing key in an Actions secret.** It is something to rotate and to leak, and it adds no trust over keys
  discovered from the same origin.
- **A gh-pages branch accumulating releases.** It grows by about 80 MB per release in git history. Rebuilding from
  the release assets keeps git clean.
- **duckdb's community-extensions.** Their schedule and build are not ours, and the extension builds against the
  v2.0.1 pin.
- **Release assets as the repository.** Their URLs are flat (`/releases/download/<tag>/<file>`), not duckdb's
  template.

## Addendum, 2026-12-28: hugr-lab's extension repository

The owner: a platform takes `hugr_node` from hugr-lab's extension repository, `https://extensions.hugr-lab.com/stable`
(hugr-lab/extensions; hugr-platform spec 024's addendum). It fetches the build of `distribution.yml` for each release tag by
itself, so nothing changes in this repository's workflows. The Pages site stays: released charts take their pinned version
from it, and hugr-lab's repository starts at v0.6.21.
