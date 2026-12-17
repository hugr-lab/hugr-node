# Spec 062: duckdb-acl's client tracing on the platform's node

- **Status**: implemented
- **Date**: 2026-12-17
- **Author**: the owner (2026-12-17): the client-enabled tracing mode goes into the release («режим трассировки в
  релиз»); duckdb-acl spec 222 built it.

## Summary

The node re-pins duckdb-acl to 53209d7, which brings spec 222: a principal with the `trace` capability on its main
grant switches tracing on for its own session (`SET SESSION TRACE [FOR n MINUTES]`), and reads its statements' records
from `platform.traces`. The node adds two things:

- the cluster bundle may set the trace registry's four limits in the cluster profile, as it sets acl's other limits;
- the user docs' link to acl's lineage page is fixed for the platform's documentation site (hugr-platform spec 029).

## Design

- **The re-pin.** duckdb-acl c8b115f → 53209d7: #396 (docs) and #397 (spec 222). duckdb-ext-common is the same
  commit, so acl-otel (03ed75d) stays. The new gauges `acl.trace.held_bytes` / `records` / `dropped` and the counter
  `acl.trace.switched{door,to}` are registered on acl's own registries, which acl-otel exports as they are.
- **The settings are tuning.** `acl_trace_max_minutes` (how long a session may trace), `acl_trace_keep_minutes` (how
  long a record is kept), `acl_trace_max_records` and `acl_trace_max_bytes` (the registry's size) join
  `ClusterBundleMaySet`'s allowlist, beside `acl_lineage_buffer_bytes`. Shrinking them drops trace records, which are
  the client's own debugging aid, never the audit: the audit's queue and ring stay passthrough's.
- **The docs.** `docs/cluster.md` linked a `lineage.md` this repository does not have. It now links duckdb-acl's page.
  The README says where the node's user docs are read: the platform's documentation site, which takes `docs/` at the
  release the platform's chart pins (hugr-platform spec 029).

## Security

- The capability and its judgement are duckdb-acl's (spec 222): `trace` is explicit and never inherited; a principal
  reads its own records, `observe` everyone's with literals as `?`, and tracing another session is `operate`'s.
- A trace record is statement text, kept in the node's memory and never an audit event (duckdb-acl spec 069), so the
  allowlisted settings bound how much and how long a node holds; none of them opens a path, a key or a sink.

## Testing

- `test/sql/cluster/acl_cluster_profile.test`: the cluster bundle sets each of the four limits. Without the allowlist
  entry each is refused as "not among the settings the cluster bundle sets".
- The whole gate on the re-pin: `test/sql/*`, `make test-cpp`, the e2e.
