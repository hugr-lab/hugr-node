# Spec 084: duckdb-acl with its hardening of December

- **Status**: implemented
- **Date**: 2026-12-31
- **Author**: the agent, for the owner
- **Extends**: spec 083 (the pins), spec 077 (the profile's settings)

## Problem

duckdb-acl was reviewed as a whole and hardened (its specs 264-281): what a client may send, what a write may read, what a
definition may call, how long a node serves on the rights it holds, how much one client may take. A node gets it by the
pin.

## Design

**The pin**: duckdb-acl at the end of its spec 281, with duckdb-tsql 0.1.2. acl_otel and tresor stay: the audit contract is
the same (6), and so is the version of the policy catalog's schema (38).

**The profile's settings.** A cluster administrator sets, for the cluster or a group:

- `acl_policy_max_staleness` (272): how long a node serves on the rights it holds while the policy catalog does not
  answer, 60 s by default; then it refuses principals' statements until the catalog answers. With an orchestrator a node
  reads the catalog when it is told of a write (spec 057), and the time counts from there;
- `acl_max_user_calls` (270): the calls in a user's context open at once;
- `acl_quack_heartbeat_max` (269): the longest heartbeat a quack client gets;
- `acl_max_unidentified_per_address` (280): the unknown clients of one address, no limit by default. Behind the platform's
  front all clients have the front's address: it stays off there.

## What an operator may notice

- A node that cannot read the policy for more than a minute - with an orchestrator, a write it was told of - refuses the
  principals' statements; before, it served on without an end.
- SQL Server clients name the schema they mean: `dbo` is no other name of `main` (duckdb-tsql 0.1.2).
- A policy set is synced by the policy bundle or by who holds SYNC on it, not by a catalog's administrator.
- Definitions a catalog's administrator writes name a function that is not the system's by its whole name.
- A user reads of a source's error only that a source failed; the operator reads the cause. A user's session that a
  secrets service no longer accepts is still told to connect again.
- A trace keeps `CREATE SECRET s (redacted)` of a statement that carries a credential.

## Tests

- `test/sql/cluster/acl_cluster_profile.test`: a cluster administrator sets each of the four for a group.
- `test/sql/cluster/acl_node_group.test` found a full node refusing a client that authenticated again (fixed in duckdb-acl
  280).
- `test/e2e/federation/run.sh`: a session ended on a node frees its quack seat at once (269), so the scenario of a node at
  its capacity has a live client hold the seat.
- `test/e2e/tresor/run.sh`: the words of a grant that ended (duckdb-acl 274). Its client takes a token a second shorter
  than asked: the IdP counts whole seconds.
