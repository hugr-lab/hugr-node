# Spec 077: the cluster's profile sets how reads share the pool, and the policy cache

- **Status**: implemented
- **Date**: 2026-12-26
- **Author**: the owner's request, the agent
- **Extends**: spec 076 (the same settings in a session script), spec 010 (the cluster's profile)

## Problem

duckdb-acl's read settings could be set in a group's session script only: `ACL CLUSTER SET acl_read_max_percent = 50 IN
GROUP users` was refused as not among the cluster bundle's settings. duckdb-acl spec 248 adds a fourth,
`acl_read_warmup`: how long after its start a read counts for all it asked. duckdb-acl spec 249 adds four of the policy
cache: its size `acl_policy_cache_limit`, `acl_policy_settle`, `acl_policy_memory_wait` and `acl_listing_connections`.

## Design

- The bundle's allowlist (`ClusterBundleMaySet`, acl_cluster.cpp) gains `acl_read_buffers_per_thread`,
  `acl_read_free_percent`, `acl_read_max_percent` and `acl_read_warmup`: a node's tuning, like
  `acl_node_stream_budget`. It gains the four of the policy cache too.
- `NODE_SESSION_SETTINGS` (hugr_node_agent.cpp) gains `acl_read_warmup`, so a session script sets it on a locked node.
- The policy cache is the node's, not a session's, so its four settings are no session script's: a group's profile item
  sets them.
- The profile sets a node's or a group's value; a session script sets its sessions' own over it.

## Security

The read settings say when a statement starts, not what it reads. `acl_policy_settle` never delays a revoke past
`acl_version_check_interval`, which the bundle sets already. A client cannot set any of them (duckdb-acl spec 068).

## Tests

- `test/sql/cluster/acl_cluster_profile.test`: the bundle sets the eight.
- `test/sql/agent/hugr_node_bootstrap.test`: step 7's `allowed_configs`.
- `test/e2e/bootstrap/run.sh`: a session script on a locked node sets `acl_read_warmup` as well.
