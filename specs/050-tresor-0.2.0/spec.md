# Spec 050: tresor 0.2.0, with duckdb-acl and acl-otel on the re-tagged ext-common v0.17.0

- **Status**: in progress
- **Date**: 2026-11-29
- **Author**: the owner (2026-11-29): release tresor 0.2.0, then move the pins of duckdb-acl, acl-otel and hugr-node.

## Summary

duckdb-ext-common moved its v0.17.0 tag from 37d542e (spec 049) to 046e1ed (its #26), before any release used it.
The new commit amends `contracts/secret_compute.hpp`: a computed parameter holds its service's `mint+<operation>://`
reference, and the contract gains `IsComputed(value, operation)` and `ComputeRequest::operation`. `SCMP` stays
version 1. tresor 0.2.0 builds on 046e1ed. The header check compares `contracts/*` across the three halves, so the
three halves move in one step:

- **tresor** 199671e → 4e33888 (tag v0.2.0, its spec 051). It brings `unwrap` for every SQL Server backup (its spec
  050: PKCS#1 v1.5 and OAEP, RSA 1024-4096, EKM), a SPIFFE workload's login (046), `TOKEN_FILE` (047), and the
  secret type `tresor_unwrap_key` (a key the service holds). On this node a `CREATE SECRET` of that type goes to the
  secrets service, like any other (duckdb-acl spec 082).
- **duckdb-acl** 3bcb862 → fa2c473: its spec 154 test reads the audit after a flush (#326), and spec 184's addendum
  (#327) moves the submodule only.
- **acl-otel** 650651d → 5af7bf0: spec 028's addendum (#60) moves the submodule only.

No setting is added to the node, and nothing changes in the cluster profile, the hardening list or the never set.
Schema stays v29, `min_reader` 28. duckdb stays v2.0.0.

## Tests

- `HUGR_NODE_E2E=1 GEN=ninja make`: the configure-time header checks pass.
- `test/sql/*` and `make test-cpp` pass.
- CI (linux_amd64) runs the bootstrap e2e on the image.
