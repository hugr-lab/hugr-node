# Spec 054: a node installs Iceberg - avro and iceberg among the release's extensions

- **Status**: implemented
- **Date**: 2026-12-10

## Summary

A platform's sources include Iceberg catalogs (hugr-platform spec 020's load test, the owner 2026-12-10). duckdb-acl
spec 209 tests an Iceberg REST catalog's tables under the ACL with duckdb v2.0.1's own pins of `iceberg` (f979b5b) and
`avro` (4176191). This spec ships both: the release builds them as loadables from acl's blocks, its assets and the
repository the platform publishes into carry them, and a profile installs them like postgres_scanner, mssql and
ducklake.

## Design

- duckdb-acl is re-pinned to 4725ed6 (its spec 209), whose `extension_config.cmake` has the two blocks.
- `hugr_node_load_from_acl` forwards a block's `APPLY_PATCHES` as well as its `SUBMODULES`. avro is built with
  duckdb's own patches (`.github/patches/extensions/avro`), as acl builds it.
- Under `HUGR_NODE_RELEASE=1` the release builds `avro` and `iceberg`. `scripts/release_assets.sh` puts them in the
  assets, with their manifest entries and checksums. The release's gate requires the bootstrap e2e to have published
  both. Their dependencies (aws-sdk-cpp, roaring, jansson, avro-c's) come through the merged vcpkg manifest and
  duckdb's binary cache.
- A node never autoloads (the hardening): a profile installs and loads `avro` before `iceberg`, which reads its
  manifests through it, as it installs postgres_scanner before an ATTACH of postgres.

## Testing

- The release dry run: both extensions are built, put into the assets, and published by the bootstrap e2e.
- The platform's load test attaches an Iceberg catalog (Polaris) on a node installed from these assets.
