# Spec 051: re-pin duckdb to v2.0.1, with the family

- **Status**: implemented
- **Date**: 2026-11-30
- **Author**: the owner (2026-11-29): tresor, duckdb-acl, acl-otel and hugr-node move to DuckDB v2.0.1 in one step,
  then follow the 2.0 line's latest release, as community-extensions does.

hugr_node builds duckdb-acl, tresor and acl-otel in, so the four share one duckdb:

| submodule | from | to | why |
| --- | --- | --- | --- |
| duckdb | d54cbbe | 8d78114 | the v2.0.1 tag (duckdb-acl spec 185, #328) |
| duckdb-acl | fa2c473 | 0821b51 | spec 185: the tag; quack 3bc63c0, ducklake 08089b1, postgres_scanner 8b9d0bb - the release's own pins; spec 186: mssql 1a47de8 |
| tresor | 4e33888 | 884c0c8 | its spec 052 (#103), `ACL_COMMIT` 7bf85ed |
| acl-otel | 5af7bf0 | d056a0d | its spec 029 (#61), `ACL_BASE` 7bf85ed |
| extension-ci-tools | fe955ed | c551a04 | the head of `v2.0-cyanoptera` (`branch` in `.gitmodules`), as duckdb-acl's |

- **The node is v2.0.1**: `DUCKDB_VERSION ?= v2.0.1` in the Makefile, so the build, its release's extensions and the
  image label name the tag (spec 016's rule).
- **The distribution builds the tag** with the line's ci-tools: `_extension_distribution.yml@v2.0-cyanoptera`,
  `duckdb_version: v2.0.1`, `ci_tools_version: v2.0-cyanoptera`.
- **The hugr type's copy of quack's client** (spec 011) follows duckdb-acl's quack, 3bc63c0, by `src/hugr_type/sync.py`.
  duckdb carries no patches for it; ours (0001, quack #297's affinity) still applies. One change reaches the copy:
  quack's request log takes the caller's address (#360), which the client leaves empty, as it does the client id hash.
- **The release's extensions** follow duckdb-acl's pins (`hugr_node_load_from_acl`): postgres_scanner 8b9d0bb,
  ducklake 08089b1 (with duckdb's test patches), mssql 1a47de8 (below).
- **mssql's openssl.** duckdb v2.0.1's `merge_vcpkg_deps.py` refuses overrides that differ (v2.0.0 took the last
  one silently): duckdb-azure (linked into the node) overrides openssl 3.6.0, mssql-extension 6df11bc 3.5.4, so the
  release build (`HUGR_NODE_RELEASE=1`) stopped at configure - found by this PR's dry run. mssql-extension moved its
  override to 3.6.0 (its #691, 1a47de8) and duckdb-acl re-pinned it (its spec 186, 0821b51), which this PR pins.
  tresor's `ACL_COMMIT` and acl-otel's `ACL_BASE` stay 7bf85ed: 0821b51 changes only the mssql pin, which neither
  builds.
- What v2.0.1 changes for the policy (two never-set functions, three categorized, the aborted profile's label) is
  duckdb-acl's spec 185. Schema stays v29, `min_reader` 28.

## Testing

On the new pins (macOS), `HUGR_NODE_E2E=1 HUGR_NODE_RELEASE=1`: the build and the version it names; `test/sql/*`,
`make test-cpp`; `make test-e2e`. On the PR: CI, the release's dry run and the distribution build.

Run on macOS:

- the build: `library_version` v2.0.1 at 8d78114e90;
- `test/sql/*`: 1421 assertions in 19 test cases; test-cpp: 4;
- test-e2e, all PASS: a node bootstraps itself, the hugr type across processes, its identity through tresor.
- On the PR: CI (linux_amd64, with the bootstrap e2e on the image), lint, and the release's dry run on linux_amd64 and
  linux_arm64 (the image's e2e) green after the mssql re-pin; it had failed at configure before it. The distribution
  build runs on main after the merge.
