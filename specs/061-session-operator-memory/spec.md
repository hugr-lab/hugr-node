# Spec 061: a session's memory cap is set by a script, never by the client

- **Status**: implemented
- **Date**: 2026-12-14
- **Author**: the owner (2026-12-13): a principal may not set `operator_memory_limit` at all; the node's session
  scripts may.

## Summary

Step 7 of the bootstrap locks the node's configuration and leaves open only acl's list of a client's own session
settings (spec 048). It now also leaves `operator_memory_limit`, duckdb's cap on a connection's query intermediates
(sorts, hash tables). Only SQL that runs as the node can set it: a session script (duckdb-acl spec 181) gives a role's
or a group's sessions a cap. A client cannot, because acl refuses it.

## Problem

- **A session's memory has no cap of its own.** One heavy session (a dbt model's join, a wide sort) can take the node's
  whole `memory_limit`, and every other session on the node waits or spills.
- **duckdb has the cap, per connection**: `operator_memory_limit` (session scope only, `SetLocal`).
- **The administrator's place for it is a session script**, which runs on the session's own connection before its first
  statement. On a platform node the lock refused that script's `SET operator_memory_limit`, as it refuses any setting
  outside `allowed_configs`.
- **It must not be the client's.** A cap the client may change is no cap.

## Design

- `LockSteps` (hugr_node_agent.cpp) writes `allowed_configs` as acl's `PORTABLE_SETTINGS`, then the node's own list,
  `NODE_SESSION_SETTINGS`: `operator_memory_limit`.
- **acl decides who.** A principal's `SET` is refused for anything not on `PORTABLE_SETTINGS`
  (`ClientSettingAllowed`, duckdb-acl spec 068), and this setting is not on it. The list is also what a moved session
  carries, so the setting never rides the session cookie (duckdb-acl spec 135). It is not carried on a move: the
  session's scripts run again on the node it lands on.
- A user call's connection (duckdb-acl spec 212) carries the caller's `operator_memory_limit`, so a call runs under its
  session's cap.
- **No profile item.** `allowed_configs` stays the node's hardening (spec 048). A cluster profile cannot add to it.

## Security

- Only SQL that runs as the node can set it: a boot or session script, or `ACL NATIVE`. Each already holds the node's
  power. duckdb's lock has no scope, but this setting has no global value: duckdb refuses `SET GLOBAL
  operator_memory_limit` ("cannot be set globally").
- A client cannot lift the cap either: acl refuses its `RESET operator_memory_limit` and a Flight
  `SetSessionOptions` of it by the same list (duckdb-acl spec 068).
- The cap limits what a session costs. It changes nothing about what a statement reads.
- acl keeps this setting off `PORTABLE_SETTINGS` on purpose: that list is what a principal may SET. acl's negative test
  (a principal's `SET operator_memory_limit` refused) is duckdb-acl's part of the same rule.

## Tests

- `test/sql/agent/hugr_node_bootstrap.test`: step 7's `allowed_configs` ends with `'operator_memory_limit'`.
- `test/e2e/bootstrap/run.sh`, on a node that bootstrapped and locked: a session script of `platform_admin`
  (`ON ERROR FAIL SESSION`) sets `operator_memory_limit = '256MiB'` and checks it reads `256.0 MiB` (the script runs as
  the node; a principal is granted no `current_setting`), so the client's session opens only when both hold. The
  client's own `SET operator_memory_limit` is refused by acl ("is not permitted under ACL"). The script is dropped
  after.
- Without the fix both fail: the plan's line lacks the setting, and the lock refuses the script's `SET`, so the
  client's session is refused.

## Alternatives considered

- **Add it to acl's `PORTABLE_SETTINGS`.** Rejected: a principal could then set its own cap.
- **A profile item `allowed_configs`.** Rejected (spec 048): a profile item could open any setting after the lock.
- **A cap per resource group in acl** (like spec 085's limits). Possible later. A session script already does it with
  duckdb's own setting, at the role and the group levels, with no new policy column.
