# Spec 055: the node is duckdb's own CLI and a loadable hugr_node, repositories first

- **Status**: implemented (the owner, 2026-12-10)
- **Date**: 2026-12-10

## Summary

The node's image becomes duckdb's own CLI (the official v2.0.1 build), tini and a start script. Nothing of ours is
built into the binary. At start the node:

1. hardens itself;
2. loads httpfs from its boot repository: a local folder in duckdb's repository layout, with its discovery document;
3. creates the external repositories its pod names - as many as the platform has, not only kista;
4. installs and loads `hugr_node` from one of them;
5. runs the bootstrap as today: tresor, the bootstrap document, the catalog's scanner, the catalog, the profile, the
   lock, the doors.

The versions of httpfs and `hugr_node` are the boot repository's (or the pod's environment names them), which the
operator gives the pod from the platform's configuration. A new version is a roll, with no image to rebuild. tresor, acl and acl_otel stay inside `hugr_node`
(the owner, 2026-12-10: tresor is mandatory).

## Problem

- The image's binary is our build of duckdb with `hugr_node`, httpfs, azure and icu linked in (spec 008). Every change
  of ours, or a fix in httpfs, is a new image and a new binary. httpfs linked into the image (or installed while it is
  built) is frozen there: no repository can bring another build.
- One repository, named by the bootstrap document (step 4), is read only after tresor and the document. A platform may
  have several repositories (duckdb's own, its mirror, a vendor's), and `hugr_node` itself would come from one.
- A node without egress must still start.

## Design

### What duckdb v2.0.1 allows (read in its source)

- A repository's keys are read from `<prefix>/.well-known/duckdb-extension-repo.json` through the file system
  (`ExtensionRepositoryManager::FetchPublicKeys`). For an `https://` prefix, and for a repository named by its host,
  that needs httpfs (`LoadExtensionForRemotePath` refuses without it). For a local directory it does not.
- An extension's file is downloaded by duckdb's built-in HTTP transport, not httpfs
  (`extension_install_dynamic.cpp`, `RequestExtension`).
- So httpfs cannot come first from an https repository whose keys are read by discovery. It can from a local
  repository, and its signature is still checked against the keys the local discovery document names.

### The start

0. **Hardening**: the settings of today's step 1 (`secret_directory`, autoinstall and autoload off, the CA, the
   server certificate check). These are duckdb settings only, applied before anything uses the secret manager.
1. **httpfs from the boot repository**: a folder the pod is given (`HUGR_BOOT_DIR`, default
   `/var/lib/hugr-node/boot`) holding the discovery document and httpfs - and `hugr_node` - in duckdb's layout.
   `CREATE OR REPLACE EXTENSION REPOSITORY boot WITH PREFIX '<boot>'` reads the keys from the folder's discovery
   document (OR REPLACE: duckdb keeps a repository in HOME, which a restarted container keeps), then
   `INSTALL httpfs FROM boot [VERSION '<HUGR_HTTPFS_VERSION>']`, `LOAD httpfs FROM boot`. Unsigned extensions stay off.
   - Rotation is the folder's: a new folder (a new key, a new build) is a new start.
   - Later (the orchestrator, kista): the start fills the folder with `curl` from an https repository - its discovery
     document and the builds - so the keys rotate by that repository's discovery.
2. **External repositories**: `HUGR_REPOSITORIES` lists them as `name=https://prefix`. Each is
   `CREATE EXTENSION REPOSITORY <name> WITH PREFIX '<prefix>'`, with keys by discovery, now over httpfs.
3. **hugr_node**: `INSTALL hugr_node FROM <HUGR_NODE_REPOSITORY> [VERSION '<HUGR_NODE_VERSION>']`,
   `LOAD hugr_node FROM <…>`.
4. **`PRAGMA hugr_node_run`**: today's steps from tresor on. The bootstrap document's repository stays one more
   repository (`CREATE OR REPLACE`: it replaces one of its name the environment created). The catalog's extensions and
   the profile's install from any of the created repositories, or from `core` / `community` (spec 054).
   - The start script sets `secret_directory` first - an `INSTALL` from an https repository uses the secret manager,
     after which duckdb refuses the setting even at the same value - and the agent's hardening skips it when it is
     already the node's (`SecretManager::PersistentSecretPath()`).

An extension already loaded cannot be reloaded in a running process, so a new version of httpfs or `hugr_node` - like
a profile's `UPDATE EXTENSION` (restart class) - takes effect at the node's next start; the operator rolls the groups.

### The catalog's extensions, named

The bootstrap document says where the policy catalog is and what reads it, explicitly - the platform's configuration
writes it:

```json
"catalog": {"secret": "policy_catalog", "type": "mssql", "path": "", "schema": "acl",
            "extensions": [{"name": "azure", "repository": "core"},
                           {"name": "mssql", "repository": "community", "version": "v0.3.0"}]}
```

- `extensions` is an ordered list, each installed and loaded before the catalog is attached:
  `INSTALL <name> FROM <repository> [VERSION '<version>']`, `LOAD <name> FROM <repository>`. A catalog may need several
  (mssql with Entra's `azure` secrets).
- `repository` is one the node created (step 2, or the document's own) or `core` / `community`.
- Without a list, spec 054's defaults remain the fallback: the type's scanner from `core`, `community` for mssql.
- spec 054's `catalog.extension` / `catalog.repository` / `catalog.version` become this list (nothing released depends
  on them).

### What the release builds

- `hugr_node` as a loadable for duckdb's own CLI, for linux_amd64 and linux_arm64 - the release's build as it is: its
  linux_arm64 loadable (f530acb) loads into duckdb's own v2.0.1 CLI and serves acl's policy (checked 2026-12-10), so
  extension-ci-tools' toolchain is not needed for now.
- The image: duckdb's own CLI at the pinned version (its release asset, checked against the digest duckdb's release
  lists, `docker/Dockerfile`), tini, the start script (`docker/hugr-node-start`) - and nothing else (the owner, 2026-12-10: no extension is put into the image). azure, which mssql's
  `azure` secret type needs, comes like any other extension: in the catalog's list or a profile item.

### The boot repository (until kista)

- A folder in duckdb's repository layout, assembled by `scripts/boot_repository.py <out> <key> <extension>...
  [--httpfs]`: `hugr_node` (and any other extension given), and duckdb's own httpfs for their duckdb and platform -
  every one re-signed with the one key (the owner, 2026-12-10), so the folder's discovery document lists that key alone.
  It lays each out twice: at its version and as the latest.
- For now it is a local folder handed to the node (a volume of the pod, or the image of a test); nothing is published.
  The same layout served over https - the orchestrator, kista - is the next step, with the start's `curl` filling the
  folder from it.
- Checked on duckdb's own v2.0.1 CLI for linux_arm64 with `allow_unsigned_extensions` off: `CREATE EXTENSION REPOSITORY
  boot WITH PREFIX '<folder>'` reads the key from the folder's discovery document, and httpfs and `hugr_node` (the
  release's build, f530acb) install and load from it; acl's policy, a role's read and a refusal work.

### Open

- The operator: the pod's boot repository (a volume) and environment (`HUGR_BOOT_DIR`, `HUGR_REPOSITORIES`,
  `HUGR_HTTPFS_VERSION`, `HUGR_NODE_REPOSITORY`/`_VERSION`) from the HugrPlatform resource, and the document's
  `catalog.extensions` - hugr-platform's side.
- The boot repository served over https (the orchestrator, then kista) and the start's `curl` filling the folder.
- The release's signing key for `hugr_node` once a repository of ours serves it.

## Security

- The image carries no key and no extension; its duckdb is checked against the digest duckdb's release lists. Every
  extension is signed by a key its repository's discovery document names: the boot repository's is the folder's own
  (its key re-signs what it holds), the others' are read over TLS from the platform's CA at every start. Unsigned
  extensions stay off.
- The hardening precedes every install.

## Testing

- `test/sql/agent/hugr_node_bootstrap.test`: the list's statements in order before the attach, a default repository
  for an entry without one, a version 2 document's list, the refusals (a version, a repository, a nameless entry, not
  a list).
- The bootstrap e2e: `NODE_CLI=<duckdb's own CLI>` starts the node through the start script on a boot repository the run
  assembles (`scripts/boot_repository.py`, a key made for the run); `NODE_IMAGE` the image on one. The release runs it
  on the image (amd64), and checks the arm64 image loads the release's `hugr_node` and httpfs from one.
- A boot repository whose discovery document names another key refuses httpfs, and the node does not start (the e2e,
  with `NODE_CLI`).
- The e2e's nodes trust a bundle - the run's CA and the system's roots - as `HUGR_CA_FILE` must for a node that reaches
  duckdb's `core`: macOS refuses extensions.duckdb.org under the run's CA alone.

## Alternatives considered

- **httpfs linked into the image, or installed while the image is built**: frozen with the image (the owner's
  experience).
- **`USING PUBLIC KEY` for the first repository**: a key that does not rotate. The local discovery document carries the
  same keys and rotates with the repository.
- **httpfs from `core`**: needs egress to extensions.duckdb.org.
