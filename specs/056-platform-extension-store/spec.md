# Spec 056: a node loads its extensions from a mounted store, the boot folder goes

- **Status**: implemented (2026-12-12)
- **Date**: 2026-12-11

## Summary

This is the node's side of hugr-platform spec 021 (accepted 2026-12-11). It replaces spec 055's boot folder and
repositories (the owner, 2026-12-11: 055's start was temporary, and a boot folder makes no sense once the extensions
and the key are mounted).
- **A node installs nothing by itself.** Its only extension directory is a mounted set, read-only: one set of the
  platform's store, or a set assembled by hand for a node without the platform.
- **It trusts one repository, `platform`.** It creates that repository from a discovery folder that names the
  platform's public key.
- **Everything comes from `platform`.** httpfs, `hugr_node`, the catalog's extensions and the profile's are all
  installed and loaded `FROM platform`. Each `INSTALL` is a no-op on the store's file.
- **The orchestrator fetches.** Before a catalog extension or a profile item is installed, the node asks the
  orchestrator to ensure it in the store. The orchestrator fetches it from the source the item names, verifies it and
  re-signs it.
- **A node without an orchestrator** asks nobody. Its set must already hold what it needs, and a missing extension
  fails as missing.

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

### The mounts

- **Two folders**, both read-only. hugr-platform 021 mounts them on the platform.
  - `HUGR_EXTENSIONS_DIR` (default `/var/lib/hugr-node/extensions`): the set, in duckdb's extension-directory layout;
  - `HUGR_REPOSITORY_DIR` (default `/var/lib/hugr-node/repository`): the discovery folder, whose
    `.well-known/duckdb-extension-repo.json` names the key the set is signed with.

  A missing one fails the start, naming it.
- **They stay apart on purpose.** The key that checks the set does not come from where the set is written. On the
  platform the set is a shared volume and the key a ConfigMap (hugr-platform 021, Security); a node without the
  platform should keep the same split. If one storage held both, whoever could write it could swap the key along with
  files signed by their own.
- **A local file, read once, at the start.** Every extension carries the set's signature, httpfs included (the owner,
  2026-12-11: a signature is what the administrator approved, and even a core extension may carry an exploit).
  - So the keys must be known before httpfs loads, and a local file is the only way. duckdb reads an http or https
    prefix only through httpfs.
  - The node reads the file only when it creates `platform` at its start. A new key reaches it by a roll, which
    hugr-platform 021 starts when the keys change.
- **055's start goes:**
  - the boot folder (`HUGR_BOOT_DIR`);
  - `HUGR_REPOSITORIES`, `HUGR_NODE_REPOSITORY` / `_VERSION` and `HUGR_HTTPFS_VERSION`;
  - the document's `repository` (step 4).

  A node given any of them refuses to start, naming it, so a stale pod template is not half-read.
- **Without the platform**, `scripts/extension_store.py <out> <key.pem> <extension>... [--httpfs]` replaces
  `boot_repository.py`. It assembles both folders:
  - each extension re-signed with the key, as `boot_repository.py` does today;
  - installed into the set by duckdb's own CLI, from a temporary repository, so that duckdb writes the files and their
    `.info`. This is checked on 2026-12-11, hugr-platform 021;
  - the discovery folder holds the key's public half only.

### The start (`docker/hugr-node-start`)

```sql
SET GLOBAL secret_directory = '/dev/null/hugr-node-keeps-no-secrets';
SET GLOBAL extension_directories = ['<HUGR_EXTENSIONS_DIR>'];   -- the only one: read-only
SET GLOBAL allow_extension_repositories = 'allowed';
SET GLOBAL autoinstall_known_extensions = false;
SET GLOBAL autoload_known_extensions = false;
CREATE OR REPLACE EXTENSION REPOSITORY platform WITH PREFIX '<HUGR_REPOSITORY_DIR>';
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
- **httpfs and `hugr_node` are in the set before the pod starts.** On the platform the orchestrator fills them from
  its configuration (021); without it, `extension_store.py` does. A set without them fails the start, naming the
  missing file.

### The document

hugr-platform 021 adds the following, names only.
- **`extensions`:** `{"repository": "platform", "sources": [<the platform's source names>]}`.
- **`catalog.extensions`:** `[{"name", "repository", "version"}]`, each entry's `repository` its source, a name in
  `extensions.sources`. Without the list the node resolves the catalog's scanner from the secret's type, as 054 does,
  and its source is `core` (`community` for mssql), which must be in `extensions.sources`.
- **The document's `repository`** (055: kista's prefix, created at step 4) goes. Step 4 goes with it.
- **A document without `extensions`** is refused, and so is one naming a repository other than `platform`. Nothing
  released depends on version 2 without it, and there is no backward compatibility before the release.

### Ensure, before each install

The agent calls `POST /v1/extensions` on the orchestrator, through its existing `OrchestratorRequest` with the pod's
token, as the heartbeat does.
- **The request:** `{name, source, version?, update, duckdb, platform}`. `duckdb` and `platform` are the node's own,
  `PRAGMA version` and `PRAGMA platform`. The wire shapes are hugr-platform 021's "The node API's routes":
  `{"name", "source", "version", "update", "duckdb", "platform"}` (`version` empty when none is asked); a 200 is
  `{"name", "source", "version", "set", "next_start"}`; a refusal is one sentence of `text/plain`.
- **The answers:**
  - **200**, present or fetched: the agent installs and loads `FROM platform`. With `next_start` true (an update
    that made a new set), it installs nothing now and reports the item pending.
  - **403**, a source the platform does not trust: refused in the orchestrator's words.
  - **409**, the set holds another source or version: refused with what is there. An update makes a new set and
    answers that the item applies at the node's next start.
  - **502**, the fetch or the verification failed: refused with its reason.
  - **503**: retried with backoff, up to a bound. Past it the statement or the start fails.
- **The wait.** A fetch may take a while: the call waits up to `HUGR_ENSURE_TIMEOUT` (default 300 s).
- **Without an orchestrator** (`HUGR_ORCHESTRATOR` unset), nothing is asked:
  - `INSTALL … FROM platform` finds the set's file or fails as missing;
  - a `CLUSTER INSTALL` of an extension the set lacks is refused, naming it, before any item is written.
- **Where ensure is called:**
  - **Bootstrap step 5:** each catalog extension, then `INSTALL <name> FROM platform` and `LOAD <name> FROM platform`.
  - **The profile's items** at the start (`ClusterItemApplyStatements`): each extension item, then the same two
    statements.
  - **`ACL CLUSTER INSTALL | UPDATE EXTENSION <name> [VERSION '<v>'] [FROM <source>]`:**
    - an `INSTALL` needs `FROM` (the owner, 2026-12-11: an install names its source explicitly);
    - an `UPDATE` without `FROM` keeps the item's source (spec 019);
    - the source must be in `extensions.sources`, and an unknown one is refused before the orchestrator is asked;
    - the item is stored as `{source, version}`, written as `{"repository": <source>, …}` as today, only after
      ensure answers 200. On this node an install is then installed and loaded `FROM platform`;
    - an update stays restart class, as today: the node reports it pending until it restarts.

### Reading the store from SQL

In the `platform` catalog, under the `cluster` scope, read from the orchestrator with `GET` through the node API
(`/v1/extensions/sources` and `/v1/extensions/store`, shapes in hugr-platform 021):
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
  name) reads `extensions.sources`, instead of the node's created repositories.

## Security

- **The node trusts one key**, the set's (on the platform, the platform's), read from the discovery folder at each
  start. `CREATE OR REPLACE` re-pins it. Unsigned extensions stay off.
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
  - the plan: no step 4, and step 5 is ensure, then `INSTALL` and `LOAD … FROM platform` for each catalog extension
    (no ensure without an orchestrator);
  - a document without `extensions` refused, and one with `repository` refused;
  - a catalog entry naming an unknown source refused.
- **The cluster rules:**
  - `CLUSTER INSTALL EXTENSION x FROM core`: one ensure (a fake orchestrator), then the item;
  - an install without `FROM` refused; an update without it keeps the item's source;
  - an unknown source refused without calling the orchestrator;
  - 403, 409 and 502 each refuse with the orchestrator's words, and store no item;
  - an update answered by a new set reports pending.
- **The start script** (the e2e with `NODE_CLI`):
  - a set and discovery folder assembled by the run (a key made for it, removed after signing), with the store
    read-only: the node starts, and every loaded extension's `install_path` is in the set;
  - the refusals:
    - a missing folder;
    - any of 055's variables;
    - a discovery document with another key;
    - a set without `hugr_node`;
  - `scripts/extension_store.py`'s set loads with unsigned extensions off;
  - without an orchestrator, a profile item the set lacks fails as missing, and its `CLUSTER INSTALL` is refused.
- **`platform.extension_sources` and `platform.extension_store`:**
  - read from a fake orchestrator;
  - refused without the `cluster` scope;
  - without an orchestrator, `extension_sources` is empty and `extension_store` lists the set's own files.
- **The platform's demo** (hugr-platform 021) is the end-to-end proof on Kubernetes.

## As built (2026-12-12)

Where the text above left a choice open, the code took these:
- **The node sets both again at step 1.** The hardening runs `SET GLOBAL extension_directories` and `CREATE OR REPLACE
  EXTENSION REPOSITORY platform` from the same two variables, so a node started without the script (a build that
  links httpfs and `hugr_node`: the tests, the e2e) runs the same; the agent refuses 055's variables and a missing
  folder as the script does. The two folders are absolute paths, neither inside the other.
- **A version 1 document** (a control plane's) follows the same rules: `extensions` required, `repository` refused.
- **The folders are read at the paths they were assembled at.** Each file's `.info` names the discovery folder's path
  as its repository, and duckdb's `INSTALL … FROM platform` is a no-op only when its prefix is that path.
  `extension_store.py` therefore assembles `<out>/extensions` and `<out>/repository` with duckdb's own CLI
  (`--duckdb`, the same duckdb version and platform as the files) installing from the folder itself, then leaves the
  folder with its discovery document alone; a container mounts them at the same paths. On the platform the
  orchestrator writes each `.info` with the pod's path.
- **A profile's extension item** installs and loads `FROM platform` with no VERSION wherever it runs: the bootstrap
  (ensured first with an orchestrator) and the tick's hot apply on the other nodes (not ensured: the writing node's
  ensure filled every set of that duckdb version; a node whose set lacks it reports the item pending).
- **A node that read no document has no sources**: every `CLUSTER INSTALL | UPDATE EXTENSION` is refused there.
- **Refusals.** The orchestrator's sentence comes back as one line of printable ASCII, at most 300 bytes. A non-2xx
  answer is read with its status (duckdb's `try_request`), so a refusal never carries the URL.
- **`platform.drift`** lists httpfs and `hugr_node` as `bootstrap`: the start loads them, from the set.
- **The views' columns**: `extension_sources` flattens `last_fetch` into `last_fetch_at`, `last_fetch_outcome` and
  `last_fetch_reason`; every column is VARCHAR, as the orchestrator answers them.

## Alternatives considered

- **The node fetching through the orchestrator over https into its own directory:** a copy per pod, which the owner
  ruled out.
- **Keeping 055's start beside the mounts**, for a node without the platform: two starts to keep, and a node
  trusting its repositories' keys again, against 021. The owner ruled 055's start temporary (2026-12-11).
  `extension_store.py` gives a node without the platform the same two folders.
- **Translating `FROM core` to `FROM platform` silently with no ensure:** an item would load whatever the set happens
  to hold, and a missing one would fail only at the next start.

## Follow-ups

- The release publishing `hugr_node` through a repository that signs it at intake (055's open item). Until then the
  demo publishes it to kista.
