# Spec 083: duckdb-acl, acl_otel and tresor on the audit contract 6

- **Status**: implemented
- **Date**: 2026-12-29
- **Author**: the agent, for the owner
- **Extends**: spec 077 (the profile's settings)

## Problem

A node lost the sources of a column made with `sum`, `avg` or any other function that duckdb keeps in an extension:
duckdb-acl bound the lineage of a statement without them. The fix also names the functions behind an edge, which
changes the audit contract from 5 to 6. The three extensions of a node must be of one contract, so they move together.

## Design

The pins:

- **duckdb-acl** c589ca8: lineage with every function of the node (its specs 261, 262), a node that keeps answering when
  its container's memory runs out (259), listings that cost less (260), a policy write tried again by time (263), an
  Entra token a SQL Server linked server got itself (duckdb-tsql 6d74672).
- **acl_otel** 690333b: the functions as the `description` of OpenLineage's transformation (034), its queues counted in
  `memory_limit` and bounded in bytes (035).
- **tresor** 0460bf0: the same contract.

`acl_policy_write_wait` (duckdb-acl 263) is a setting of the cluster's profile, beside `acl_policy_memory_wait`: how
long a policy write that met another node's commit is tried again.

## Tests

- `test/sql/cluster/acl_cluster_profile.test`: a cluster administrator sets it for a group.
