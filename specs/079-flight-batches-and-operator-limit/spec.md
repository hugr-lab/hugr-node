# Spec 079: duckdb-acl a2472ab - a linked server of SQL Server 2022, larger Flight batches, the wait for a CPU

- **Status**: implemented
- **Date**: 2026-12-28
- **Author**: the agent, for the node of the run on EKS (hugr-platform spec 038)
- **Extends**: spec 077 (the profile and the scripts set the reads' share), spec 078 (the TDS door)

## Problem

1. SQL Server 2022 closed a linked server's connection when an answer was longer than one TDS packet (duckdb-acl spec 257).
2. A node takes duckdb-acl's new settings only when its two lists name them: a locked node refuses the rest to a session
   script, and the `cluster` bundle refuses them to the profile.

## Design

duckdb-acl e694a44 -> a2472ab, its main:

| Spec | What a node gets |
| --- | --- |
| 254 | a busy node starts more reads with fewer threads each; `acl_operator_memory_limit`, `auto` or a size |
| #446 | a Flight listing with schemas parses each type once |
| 256 | a Flight read is made into Arrow by the query's own threads; `acl_flight_batch_bytes`, 2 MiB |
| 257 | duckdb-tsql 9701e42 and mssql-extension c13cfce: the linked server of SQL Server 2022 |
| 258 | `cpu.wait_percent` in `acl_node_load()`, which the heartbeat sends as it is |

- `ClusterBundleMaySet` (acl_cluster.cpp) and `NODE_SESSION_SETTINGS` (hugr_node_agent.cpp) gain the two settings.
- No default of the node changes: neither setting is set by the bootstrap.
- duckdb, tresor and acl-otel stay as they are. The contracts of duckdb-ext-common did not move.

## Security

Both settings say how much memory a statement holds, not what it reads. A client cannot set them (duckdb-acl refuses it).

## Tests

- `test/sql/cluster/acl_cluster_profile.test`: the bundle sets both.
- `test/sql/agent/hugr_node_bootstrap.test`: step 7's `allowed_configs`.
- `test/e2e/bootstrap/run.sh`: a session script on a locked node sets both.
