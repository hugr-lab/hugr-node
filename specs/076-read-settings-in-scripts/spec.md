# Spec 076: a group's script sets how its reads share the pool

- **Status**: implemented
- **Date**: 2026-12-26
- **Author**: the owner (2026-12-26): these settings belong in a resource group's scripts; the code holds defaults only
- **Extends**: spec 061 (what the lock leaves to the node's scripts)

## Problem

duckdb-acl spec 247 gives reads a part of the pool and lets the next one wait. Three settings say how much, for the node
or for the sessions of a role or a resource group. A platform node locks its configuration at step 7 and leaves a script
`operator_memory_limit` alone, so a group's script could not set them.

## Design

- `NODE_SESSION_SETTINGS` (hugr_node_agent.cpp) gains `acl_read_buffers_per_thread`, `acl_read_free_percent` and
  `acl_read_max_percent`. Step 7 writes them into `allowed_configs`.
- The node's own values stay profile settings, set before the lock.

## Security

- A client cannot set or reset them: acl refuses whatever is not on `PORTABLE_SETTINGS`, and they are not on it.
- Unlike `operator_memory_limit` they have a global value, and duckdb's lock knows no scope: SQL that runs as the node
  can also `SET GLOBAL` them. It already holds the node's power, and they say only who waits, not what is read.
- A moved session does not carry them: its scripts run again on the node it lands on.

## Tests

- `test/sql/agent/hugr_node_bootstrap.test`: step 7's `allowed_configs`.
- `test/e2e/bootstrap/run.sh`, on a locked node: a session script sets the three beside `operator_memory_limit` and
  checks the values; the client's own `SET` is refused.
