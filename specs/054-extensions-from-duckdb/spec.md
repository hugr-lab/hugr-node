# Spec 054: third-party extensions from duckdb's own repositories, at bootstrap

- **Status**: implemented (the owner, 2026-12-10)
- **Date**: 2026-12-10

## Summary

A node installs the extensions it serves sources with - `postgres_scanner`, `mssql`, `ducklake`, `iceberg` and `avro`,
and those to come - from duckdb's own repositories, `core` and `community`, when it bootstraps and when its profile
names them. The release stops building them: before duckdb v2.0 was released they had to be built from source at the
pins acl tests; duckdb's v2.0.1 builds now carry exactly those commits. The release builds what is ours alone: the
node's CLI and `hugr_node`.

## Problem

- The release builds `postgres_scanner`, `mssql` and `ducklake` from source (spec 008), and Iceberg would add `iceberg`,
  `avro` and aws-sdk-cpp (1.5 h of CI for its first build in duckdb-acl). That was needed while duckdb v2.0 had no
  release; now it is not.
- duckdb's v2.0.1 builds are the commits acl tests (checked 2026-12-10, linux_arm64): iceberg f979b5b, avro 4176191,
  ducklake 08089b1, postgres_scanner 8b9d0bb.
- The owner decided (2026-12-10): no building them - the bootstrap installs them.

## Design

- **The release**: assets are the CLI and `hugr_node` (with `manifest.json`, `SHA256SUMS`). The release
  builds no third-party loadable; the bootstrap e2e's gate no longer looks for them in the repository.
- **The profile installs as written** (the owner, 2026-12-10): an extension item names its repository and, when the
  profile wants one, its version - `INSTALL x FROM <repository> [VERSION '…']`, then `LOAD`. Nothing is compared after:
  what a resource group gets is its profile's to say. `core` and `community` are trusted repositories now, beside the
  node's own (`CREATE EXTENSION REPOSITORY`); duckdb's serve no versioned paths, so an item from them names no version.
- **The policy catalog's extension (bootstrap step 5)**: it is installed before the catalog is attached and
  `acl_use_db` reads it, and the profile is in that catalog - so the bootstrap document alone says where from and which
  version: `catalog.repository` (else duckdb's own: `community` for mssql, `core` for the other scanners) and
  `catalog.version` (`INSTALL … VERSION` when named; duckdb's own repositories serve no versioned paths, so pinning the
  catalog's scanner needs a repository of the platform's). The control plane writes both from the platform's
  configuration.
- **Signatures**: duckdb's builds are signed by duckdb's keys, which the node's duckdb trusts; unsigned stays off.
- **Egress**: a node reaches `extensions.duckdb.org` and `community-extensions.duckdb.org`. A cluster without egress
  names a repository of its own (a kista channel mirroring duckdb's builds - once kista mirrors) in its profile and in
  the document's `catalog.repository`.
- **mssql**: community's build for v2.0.1 (`v0.3.0`) is used as it is - the extension did not change in what the
  platform relies on (the owner, 2026-12-10).

## Testing

- `test/sql/agent/hugr_node_bootstrap.test`: the catalog's extension from `core`, from `community` for mssql, from the
  document's repository when it names one; a repository that is not a plain name refused.
- `test/sql/cluster/acl_cluster_profile.test`: a repository the node does not trust is refused, naming core,
  community and its own.
- The bootstrap e2e: the node installs the catalog's `postgres_scanner` from `core`; kista is seeded with the
  release's own extensions only.
- The release dry run: assets of the CLI and `hugr_node`.

## Alternatives considered

- **Build them** (spec 008, as it was): an hour and a half of aws-sdk-cpp for Iceberg alone, for the same commits duckdb
  ships.
- **Mirror them into kista** (2026-10-07's model): a cluster without egress, once kista mirrors; a cluster with egress
  needs no mirror.
- **Compare the installed version with the profile's**: no - the profile installs as written (the owner).

## Not in this spec

- tresor stays built into hugr_node (the owner, 2026-12-10): it is a mandatory part of a node - the bootstrap logs in
  to tresor at step 2, before any repository is read - so it is never a profile's or a repository's.
