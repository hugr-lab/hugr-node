# Spec 054: third-party extensions from duckdb's own repositories, at bootstrap

- **Status**: draft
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

- **The release**: assets are the CLI and `hugr_node` (with `manifest.json`, `SHA256SUMS`). `HUGR_NODE_RELEASE`
  builds no third-party loadable; the bootstrap e2e's gate no longer looks for them in the repository.
- **duckdb's repositories serve no versioned paths** (`INSTALL x FROM core VERSION '…'` is 404 - checked on v0.4.4).
  A profile's extension item (`{repository, version}`) keeps its version, and for `core` / `community` the node runs
  `INSTALL x FROM <repository>` and `LOAD x`, then compares `extension_version` (duckdb_extensions()) with the item's
  version - a mismatch fails the item, naming both (the node never serves another build than the profile names). A
  repository of the platform's (kista) keeps `INSTALL … VERSION`.
- **The policy catalog's extension (bootstrap step 5)**: the type's extension comes from its duckdb repository -
  `postgres_scanner` / `mysql_scanner` from `core`, `mssql` from `community` - unless the bootstrap document names a
  repository for it; its version is what that repository serves for the node's duckdb (the catalog's scanner is not a
  profile item: the profile is in the catalog).
- **Signatures**: duckdb's builds are signed by duckdb's keys, which the node's duckdb trusts; unsigned stays off.
- **Egress**: a node reaches `extensions.duckdb.org` and `community-extensions.duckdb.org`. An air-gapped cluster
  mirrors them into its own repository (kista verifies duckdb's signature at intake and re-signs - the owner's model of
  2026-10-07) and names that repository in its profile and bootstrap document instead.
- **mssql**: the community build for v2.0.1 is `v0.3.0`, 475 commits behind the commit acl tests (1a47de8). The platform
  waits for a new mssql-extension release in community before it serves SQL Server through it - or names a repository
  that carries the tested build.

## Testing

- `test/sql/agent`: an extension item from `core` installs without VERSION and checks the version (a wrong version
  fails naming both); one from a repository of the platform's keeps VERSION.
- The bootstrap e2e installs the catalog's `postgres_scanner` from `core`.
- The release dry run: assets of the CLI and `hugr_node` only.

## Alternatives considered

- **Build them** (spec 008, as it was): an hour and a half of aws-sdk-cpp for Iceberg alone, for the same commits duckdb
  ships.
- **Mirror them into kista** (2026-10-07's model): kept for air-gapped clusters; a cluster with egress needs no mirror.
