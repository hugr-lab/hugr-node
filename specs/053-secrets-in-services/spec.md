# Spec 053: persistent secrets go to the secrets service; the node's disk keeps none

- **Status**: implemented
- **Date**: 2026-12-10

## Problem

The hardening (spec 006) turned `allow_persistent_secrets` off, so that no secret would be kept on the node's disk.
duckdb checks that switch for every persistent storage, not only its own `local_file`. With it off, the node refuses
every persistent write to the secrets service too:

- a native user (duckdb-acl specs 192 and 208): `CREATE USER` writes an `acl_user` secret to tresor, and the
  platform demo refused it with "Persistent secrets are currently disabled";
- a principal's `CREATE SECRET` landing in the service (duckdb-acl spec 082);
- tresor's own `CREATE / DROP … IN <service>`, and httpfs's `REFRESH auto` of tresor's dynamic secrets, which
  stores through the persistent path.

## Design

- The switch stays on (duckdb's default).
- `secret_directory` is set to `/dev/null/hugr-node-keeps-no-secrets`, a path under a file, where no directory can be
  made. duckdb's `local_file` storage then lists nothing at start and refuses every write: "Failed to initialize
  persistent storage directory". This also covers a persistent secret that names no storage, which is `local_file`'s.
- Like the switch, `secret_directory` is accepted only before the secret manager is first used. The hardening runs
  before that, and it remains a hardening setting: never a profile item, and locked with the configuration.
- The secrets service's storage is persistent and takes the writes. What it keeps is its own.

## Tests

- `test/sql/agent/hugr_node_bootstrap.test`: the plan's hardening line.
- `test/sql/agent/hugr_node_no_local_secrets.test`: the switch is on; a persistent secret, with or without
  `IN local_file`, is refused and none is listed there; a temporary secret is the memory's as before.
- The platform demo's native user (duckdb-acl spec 208) is the end-to-end check.
