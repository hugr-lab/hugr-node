# Spec 064: a service's pool acts for its users on the platform's node

- **Status**: implemented
- **Date**: 2026-12-19
- **Author**: the owner (2026-12-19): the mechanism of duckdb-acl spec 223 and the node go into the release; the
  clients and the MCP service are the next step («сам механизм в duckdb acl и соответственно ноду в релиз, а клиенты и
  mcp следующим шагом»).

## Summary

The node re-pins duckdb-acl to 83ba6e2 (spec 223: a service's pool runs a statement as its user), tresor to 5368042
(spec 061: delegation for a pool's user, nothing served across statements) and acl-otel to its spec 033 (the pool on
the exported records) - all three on duckdb-ext-common v0.20.0 (ACLA 5, ACLC 5, TRSA 2). The cluster bundle may set
`acl_max_acting_records` in the cluster profile.

## Design

- **The re-pin.** duckdb-acl 53209d7 → 83ba6e2 (#398), tresor 3f5b948 → 5368042 (#122), acl-otel 03ed75d → 77ea53c
  (#67). The headers of duckdb-ext-common are byte for byte the same in the three (v0.20.0), which the build checks.
- **The policy catalog is schema 34** (min_reader 34): a node of an older build does not serve a catalog where a role
  may act for others. The platform's catalog initializer (hugr-platform spec 026) migrates it, as every step.
- **The setting is tuning.** `acl_max_acting_records` (256 - how many users one pool session acts for at once; at
  the cap the pool's own oldest idle record ends) joins `ClusterBundleMaySet`'s allowlist beside the trace registry's
  limits (spec 062). A record holds no seat of `acl_max_sessions`.

## Security

- The right to act (`ALTER ROLE <pool> SET ACT FOR ROLES (…)`) is the policy bundle's alone - acl's rule; the cluster
  bundle tunes only the cap.
- A service reaches the nodes through the front as any client; its users' tokens are verified by the node (acl spec
  223), delegation for them is tresor's (spec 061).

## Tests

- `test/sql/cluster/acl_cluster_profile.test`: the cluster bundle sets `acl_max_acting_records`.
- `test/sql/cluster/acl_schema_window_cluster.test`: the window at build 34.
- The node's suites and e2e on the new pins; acl's own Flight e2e proves acting.
