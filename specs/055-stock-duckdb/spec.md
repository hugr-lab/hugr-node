# Spec 055: the node is duckdb's own CLI and a loadable hugr_node, repositories first

- **Status**: accepted (the owner, 2026-12-10)
- **Date**: 2026-12-10

## Summary

The node's image becomes duckdb's own CLI (the official v2.0.1 build), tini, curl and a start script. Nothing of ours is
built into the binary. At start the node:

1. hardens itself;
2. loads httpfs from a local repository its start script fills with `curl`: the repository's discovery document and
   the httpfs build;
3. creates the external repositories its pod names - as many as the platform has, not only kista;
4. installs and loads `hugr_node` from one of them;
5. runs the bootstrap as today: tresor, the bootstrap document, the catalog's scanner, the catalog, the profile, the
   lock, the doors.

The versions of httpfs and `hugr_node` come from the pod's environment, which the operator writes from the platform's
configuration. A new version is a roll, with no image to rebuild. tresor, acl and acl_otel stay inside `hugr_node`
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
1. **httpfs from a local repository** (`boot`):
   - The start script asks the CLI for its duckdb version and platform (`library_version`, `platform`).
   - It downloads from `HUGR_HTTPFS_REPOSITORY` (an https URL), with `curl` trusting `HUGR_CA_FILE`:
     - the repository's discovery document, into `<boot>/.well-known/duckdb-extension-repo.json`;
     - httpfs, at `<repo>/httpfs/<HUGR_HTTPFS_VERSION>/<duckdb>/<platform>/httpfs.duckdb_extension.gz` when the
       version is named, else at `<repo>/<duckdb>/<platform>/httpfs.duckdb_extension.gz`, laid out the same under
       `<boot>`.
   - Then: `CREATE EXTENSION REPOSITORY boot WITH PREFIX '<boot>'` (keys read from the local discovery document), and
     `INSTALL httpfs FROM boot [VERSION …]`, `LOAD httpfs FROM boot`.
   - Rotation stays the discovery document's: every start fetches it again. Unsigned extensions stay off.
2. **External repositories**: `HUGR_REPOSITORIES` lists them as `name=https://prefix`. Each is
   `CREATE EXTENSION REPOSITORY <name> WITH PREFIX '<prefix>'`, with keys by discovery, now over httpfs.
3. **hugr_node**: `INSTALL hugr_node FROM <HUGR_NODE_REPOSITORY> [VERSION '<HUGR_NODE_VERSION>']`,
   `LOAD hugr_node FROM <…>`.
4. **`PRAGMA hugr_node_run`**: today's steps from tresor on. The bootstrap document's repository becomes one more
   repository, created only if the environment did not create it. The catalog's scanner and the profile's
   extensions install from any of the created repositories, or from `core` / `community` (spec 054).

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

- `hugr_node` as a loadable for duckdb's own CLI, built the way community extensions are (extension-ci-tools: the
  toolchain and ABI of duckdb's own builds), for linux_amd64 and linux_arm64.
- The image: duckdb's own CLI at the pinned version (its release asset, checked against its checksum), tini, curl, the
  start script - and nothing else (the owner, 2026-12-10: no extension is put into the image). azure, which mssql's
  `azure` secret type needs, comes like any other extension: in the catalog's list or a profile item.

### The static repository (until kista)

- hugr-node's GitHub Pages, `https://hugr-lab.github.io/hugr-node/`, laid out as duckdb's repositories are:
  `<name>/<version>/<duckdb>/<platform>/<name>.duckdb_extension.gz`, and the unversioned
  `<duckdb>/<platform>/<name>.duckdb_extension.gz` for the latest.
- It serves `hugr_node` (each release) and httpfs (duckdb's build for the pinned duckdb, as duckdb publishes it).
- Its discovery document lists the keys that sign them: hugr-lab's key (the release signs `hugr_node` with it - the
  private key in the repository's secrets) and duckdb's own keys, so duckdb's httpfs is served unchanged and verified
  by duckdb's signature (`signature_keys` is a list).
- The release publishes to it after the image has answered; a node's `HUGR_HTTPFS_REPOSITORY` and
  `HUGR_NODE_REPOSITORY` default to it.

### Open

- The operator: the pod's environment (`HUGR_REPOSITORIES`, `HUGR_HTTPFS_REPOSITORY`/`_VERSION`,
  `HUGR_NODE_REPOSITORY`/`_VERSION`) from the HugrPlatform resource - hugr-platform's side.

## Security

- The image carries no key and no extension. Every extension is signed by a key its repository publishes in its
  discovery document, read over TLS from the platform's CA at every start. httpfs's is read with `curl` before httpfs
  exists, the rest by duckdb. Unsigned extensions stay off.
- The hardening precedes every download.

## Testing

- The bootstrap e2e on the new image: a kista (or a static repository) with a discovery document, httpfs and
  `hugr_node`; the node starts with no egress but that repository.
- A wrong key in the discovery document refuses httpfs, and the node does not start.
- Rolling to another `HUGR_HTTPFS_VERSION` brings that build.

## Alternatives considered

- **httpfs linked into the image, or installed while the image is built**: frozen with the image (the owner's
  experience).
- **`USING PUBLIC KEY` for the first repository**: a key that does not rotate. The local discovery document carries the
  same keys and rotates with the repository.
- **httpfs from `core`**: needs egress to extensions.duckdb.org.
