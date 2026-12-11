# Spec 056: a platform node loads its extensions from the platform's store

- **Status**: draft
- **Date**: 2026-12-11

## Summary

This is the node's side of hugr-platform spec 021 (accepted 2026-12-11).
- **On the platform, a node installs nothing by itself.** Its only extension directory is one set of the platform's
  store, mounted read-only.
- **It trusts one repository, `platform`.** It creates that repository from a discovery folder that names the
  platform's public key.
- **Everything comes from `platform`.** httpfs, `hugr_node`, the catalog's extensions and the profile's are all
  installed and loaded `FROM platform`. Each `INSTALL` is a no-op on the store's file.
- **The orchestrator fetches.** Before a catalog extension or a profile item is installed, the node asks the
  orchestrator to ensure it in the store. The orchestrator fetches it from the source the item names, verifies it and
  re-signs it.
- **A standalone node** (no platform) stays as in spec 055.

## Problem

Under 055 a node:
- creates every repository its pod names and the document's own;
- installs from them, and from `core` and `community`, over its own egress, into its own extension directory;
- trusts each of those repositories' keys.

hugr-platform 021 moves fetching and trust to the orchestrator (the owner, 2026-12-11: "a question of trust in the code
that runs on the nodes"). The node must:
- start without a boot folder or repositories;
- load only what the store holds;
- ask the orchestrator for what it lacks.

## Design

### Platform mode

- **The pod sets two variables** (hugr-platform 021 mounts both read-only):
  - `HUGR_EXTENSIONS_DIR`: the group's set, `/var/lib/hugr-node/extensions`;
  - `HUGR_PLATFORM_REPOSITORY_DIR`: the discovery folder, `/var/lib/hugr-node/repository`.
- **Either both or neither.** With both, the node is in platform mode. With neither, it runs 055's start. One without
  the other is refused at start.
- **In platform mode these are refused:**
  - `HUGR_BOOT_DIR`, `HUGR_REPOSITORIES`, `HUGR_NODE_REPOSITORY` and `HUGR_HTTPFS_VERSION`, since the store decides
    what is there;
  - a document without `extensions`, or naming a repository other than `platform`.

### The start (`docker/hugr-node-start`, platform mode)

```sql
SET GLOBAL secret_directory = '/dev/null/hugr-node-keeps-no-secrets';
SET GLOBAL extension_directories = ['<HUGR_EXTENSIONS_DIR>'];   -- the only one: read-only
SET GLOBAL allow_extension_repositories = 'allowed';
SET GLOBAL autoinstall_known_extensions = false;
SET GLOBAL autoload_known_extensions = false;
CREATE OR REPLACE EXTENSION REPOSITORY platform WITH PREFIX '<HUGR_PLATFORM_REPOSITORY_DIR>';
INSTALL httpfs FROM platform;   -- a no-op on the store's file
LOAD httpfs FROM platform;
-- the CA and the server certificate check, as 055
INSTALL hugr_node FROM platform;
LOAD hugr_node FROM platform;
PRAGMA hugr_node_run;
```

- **`extension_directories` first.** It is set before anything installs, so duckdb's default `~/.duckdb/extensions` is
  never used.
- **Already locked against the profile.**
  - `extension_directories`, `extension_repository_directory` and `allow_extension_repositories` are in
    `HARDENING_SETTINGS`, so no profile item can name them.
  - Step 7's `lock_configuration` keeps them for the process's life.
- **No VERSION.** The set holds one build of each extension. Its version is the orchestrator's, fixed by the group's
  set.
- **The store's ensure** of httpfs and `hugr_node` happens before the pod starts: the orchestrator fills them from its
  configuration (021). A set without them fails the start, naming the missing file, and the pod restarts.

### The document

hugr-platform 021 adds the following, names only.
- **`extensions`:**
  - `repository`: `platform`;
  - `sources`: the platform's source names.
- **`catalog.extensions`:** each entry's `repository` is its source. In platform mode that is a name in
  `extensions.sources`.
- **The document's `repository`** (055: kista's prefix, created at step 4) is absent in platform mode. Step 4 creates
  nothing.

### Ensure, before each install

The agent calls `POST /v1/extensions` on the orchestrator, through its existing `OrchestratorRequest` with the pod's
token, as the heartbeat does.
- **The request:** `{name, source, version?, update, duckdb, platform}`. `duckdb` and `platform` are the node's own,
  `PRAGMA version` and `PRAGMA platform`.
- **The answers:**
  - **200**, present or fetched: the agent installs and loads `FROM platform`.
  - **403**, a source the platform does not trust: refused in the orchestrator's words.
  - **409**, the set holds another source or version: refused with what is there. An update makes a new set and
    answers that the item applies at the node's next start.
  - **502**, the fetch or the verification failed: refused with its reason.
  - **503**: retried with backoff, up to a bound. Past it the statement or the start fails.
- **The wait.** A fetch may take a while: the call waits up to `HUGR_ENSURE_TIMEOUT` (default 300 s).
- **Where ensure is called:**
  - **Bootstrap step 5:** each catalog extension, then `INSTALL <name> FROM platform` and `LOAD <name> FROM platform`.
  - **The profile's items** at the start (`ClusterItemApplyStatements`): each extension item, then the same two
    statements.
  - **`ACL CLUSTER INSTALL | UPDATE EXTENSION <name> [VERSION '<v>'] [FROM <source>]`:**
    - an `INSTALL` needs `FROM` in platform mode (the owner, 2026-12-11: an install names its source explicitly);
    - an `UPDATE` without `FROM` keeps the item's source (spec 019);
    - the source must be in `extensions.sources`, and an unknown one is refused before the orchestrator is asked;
    - the item is stored as `{source, version}`, written as `{"repository": <source>, …}` as today, only after
      ensure answers 200. On this node an install is then installed and loaded `FROM platform`;
    - an update stays restart class, as today: the node reports it pending until it restarts.

### Reading the store from SQL

In the `platform` catalog, under the `cluster` scope, read from the orchestrator with `GET` through the node API:
- `platform.extension_sources`: name, URL, key mode, auth (public, or the secret's name and state) and last fetch;
- `platform.extension_store`: the node's set, and its entries with their provenance from the manifest.

There is no SQL that changes sources. The owner decided on 2026-12-11 that a source decides what the orchestrator signs
for the whole fleet. Sources change in the console, the resource or the chart, where the orchestrator authenticates
the person itself.

### What else changes

- **`platform.drift`'s extensions** compare an item with the loaded extension by name and version, as today.
  `install_mode` is `REPOSITORY` and the repository is `platform` whatever the item's source. The item's source is
  shown, not compared.
- **The trusted-repository check** of `CLUSTER UPDATE` without `FROM` (spec 019, an update keeps what it does not
  name) reads `extensions.sources` in platform mode, instead of the node's created repositories.

## Security

- **The node trusts one key**, the platform's, read from the discovery folder at each start. `CREATE OR REPLACE`
  re-pins it. Unsigned extensions stay off.
- **The node can install nothing else.**
  - The only extension directory is read-only, set first and locked.
  - Checked on duckdb's own v2.0.1 CLI on 2026-12-11 (hugr-platform 021). These are all refused:
    - `INSTALL … FROM core` with egress (read-only file system);
    - `FORCE INSTALL`;
    - an extension absent from the store;
    - a discovery document naming another key.
  - A bare `LOAD` does not find the store's extensions.
- **No egress or credential for extensions.** The node reaches no source, and holds no source's credential. The
  orchestrator does both.
- **Ensure only asks.** What may be fetched is the orchestrator's decision against its trusted sources. The node's
  `cluster` scope gates `CLUSTER INSTALL` before it asks.

## Testing

- **`test/sql/agent/hugr_node_bootstrap.test`:**
  - the platform-mode plan: step 4 creates nothing, and step 5 is ensure, then `INSTALL` and `LOAD … FROM platform`
    for each catalog extension;
  - a document without `extensions` refused in platform mode;
  - a catalog entry naming an unknown source refused.
- **The cluster rules:**
  - `CLUSTER INSTALL EXTENSION x FROM core`: one ensure (a fake orchestrator), then the item;
  - an install without `FROM` refused in platform mode; an update without it keeps the item's source;
  - an unknown source refused without calling the orchestrator;
  - 403, 409 and 502 each refuse with the orchestrator's words, and store no item;
  - an update answered by a new set reports pending.
- **The start script** (the e2e with `NODE_CLI`):
  - a set and discovery folder assembled by the run (a key made for it, removed after signing), with the store
    read-only: the node starts, and every loaded extension's `install_path` is in the set;
  - the refusals: one of the two variables alone; `HUGR_REPOSITORIES` beside them; a discovery document with another
    key; a set without `hugr_node`.
- **`platform.extension_sources` and `platform.extension_store`:** read from a fake orchestrator; refused without the
  `cluster` scope.
- **The platform's demo** (hugr-platform 021) is the end-to-end proof on Kubernetes.

## Alternatives considered

- **The node fetching through the orchestrator over https into its own directory:** a copy per pod, which the owner
  ruled out.
- **Keeping 055's repositories beside the store:** a node would trust their keys again, against 021.
- **Translating `FROM core` to `FROM platform` silently with no ensure:** an item would load whatever the set happens
  to hold, and a missing one would fail only at the next start.

## Follow-ups

- The release publishing `hugr_node` through a repository that signs it at intake (055's open item). Until then the
  demo publishes it to kista.
