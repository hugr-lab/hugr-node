# Spec 052: duckdb-acl after its spec 200 - no parser override, one statement per prefix

- **Status**: implemented
- **Date**: 2026-12-08

duckdb-acl moves from 0821b51 (spec 186) to 6844da4 (#351), its specs 187-200:

- 187-191: what a quack stream, a Flight ingest, acl's caches, its registries and the audit's queues hold, inside
  duckdb's buffer pool; no cache of acl's is the process's. `acl_quack_stream_reserve_bytes` is gone; new are
  `acl_flight_max_message_bytes` (188), `acl_audit_queue_bytes`, `acl_audit_buffer_bytes` and
  `acl_lineage_buffer_bytes` (190).
- 192: native users (`CREATE USER`, the `acl_user` secret - in the secrets service on a cluster node),
  `acl_user_ticket_lifetime`.
- 193-196: which statements are acl's, and every text acl reads, on duckdb's grammar and parser.
- 197-199: the release mechanics, one transaction per policy write, `PRAGMA acl_wait_term`.
- 200: the principal on the connection. A door binds the connection it makes for a client; an ordinary connection
  parses with acl's grammar (`acl`, put on as it opens) - no parser override, and an `ACL …` prefix covers one
  statement, the last of its text. `ACL CLAIMS (…) ROLE "r"` (the claims before the role).

What it changes here:

- **The cluster bundle's settings.** `acl_quack_stream_reserve_bytes` leaves the allowlist (the setting is gone).
  `acl_flight_max_message_bytes` and `acl_lineage_buffer_bytes` join it - tuning, as `acl_flight_ingest_idle` and
  `acl_lineage_buffer` are. `acl_audit_queue_bytes` / `acl_audit_buffer_bytes` stay passthrough's, as
  `acl_audit_level` is: a cluster admin who shrinks them drops audit events. `acl_user_ticket_lifetime` - a
  credential's lifetime - stays passthrough's too.
- **`allow_parser_override_extension` stays in the hardening.** acl registers no override now, so the only safe value
  is duckdb's `DEFAULT`: under it no extension's parser override reads a text before acl's grammar. The profile must
  not change it.
- **The load order.** hugr_node registers CLUSTER's rules after `LoadAclCore`. duckdb-acl 200's first build of stage
  4b compiled its grammars inside `LoadAclCore`, which froze the rules registry, and hugr_node did not load (every
  test failed: "registered after the first management statement was read") - found by this re-pin, fixed in
  duckdb-acl before its merge (the grammars are compiled when the load of the extension that loads acl ends, its
  `test_acl_module_after_core.cpp`).
- 6844da4 (#351) adds a fix the DBeaver plugin's tests found after 4b: on a bound connection a management statement's
  body (`CREATE VIRTUAL TABLE FUNCTION … AS SELECT …`) was judged by a parse the connection's grammar decided as the
  role's own read, and refused.
- Nothing here writes several statements under one prefix, nor `ROLE … CLAIMS`: the agent's bootstrap runs one
  statement per step, and the tests and e2e scripts likewise.
- Schema stays v29, `min_reader` 28. Sources: duckdb-acl's `acl_sources.cmake` adds its new translation units; ext-common
  and quack pins unchanged, so the hugr type's quack copy and the contracts are as they were. tresor and acl-otel stay.

## Tests

- `test/sql/cluster/acl_cluster_profile.test`: the cluster bundle sets `acl_flight_max_message_bytes` and
  `acl_lineage_buffer_bytes`, is refused `acl_audit_queue_bytes` / `acl_audit_buffer_bytes`, and the removed
  `acl_quack_stream_reserve_bytes` is no longer allowed.
- On macOS, `HUGR_NODE_E2E=1 GEN=ninja make`: `test/sql/*` 1426 assertions in 19 test cases, `make test-cpp` 4,
  `make test-e2e`: all five pass (tresor in the cluster, acl_otel, a node bootstraps itself, the hugr type across
  processes and its identity through tresor).
