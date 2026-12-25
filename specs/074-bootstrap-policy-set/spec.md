# Spec 074: the cluster profile in a policy set

- **Status**: implemented (with duckdb-acl's part of spec 239)
- **Date**: 2026-12-25
- **Author**: the agent; the owner asked for the nodes' bootstrap in policy as code (2026-12-24)
- **Builds on**: duckdb-acl spec 239 (policy sets), specs 006, 035, 047, 056

## Problem

A policy set holds roles, objects, grants and scripts, and not what every node runs at its start: extensions, settings,
sources, node scripts, a group's source set. Those are `CLUSTER` statements, and their writers do three things a plan
must not:

- they apply a hot item on the writing node (`ATTACH`, `INSTALL` + `LOAD`) before the commit;
- they ask the orchestrator to fetch an extension;
- they refuse what stands already (`INSTALL` of an item, `ADD SCRIPT`), where a file states the same thing every time.

A load also writes one version, the policy's, and the profile has its own (`config_version`).

## Design

The part is named, never in `all`:

```sql
ACL ADMIN CREATE POLICY SET nodes CONTAINS (bootstrap);
ACL ADMIN SYNC POLICY SET nodes FROM (SELECT 'sql' AS kind, content AS sql, filename AS file FROM read_text('nodes/*.sql'));
```

```sql
-- nodes/etl.sql
CLUSTER INSTALL EXTENSION mssql FROM hugr;
CLUSTER ATTACH '' AS sales_pg (TYPE postgres, SECRET sales_pg);
CLUSTER SET threads = 8 IN GROUP etl;
CLUSTER SET SOURCES (sales_pg) IN GROUP etl;
```

- **Things**: an extension, a source (with what it depends on), a setting, a script, a group's source set. Each is keyed
  by its kind, name and group. In SQL only: a JSON entry has no kind for them.
- **Files state, they do not change**: `INSTALL`, `ATTACH`, `SET`, `ADD SCRIPT`. On the working copy each writes the item
  whether it stands or not. `UPDATE`, `REMOVE`, `DETACH`, `RESET`, `ALTER`, `DROP` are refused in a file.
- **On the working copy a writer checks and writes rows, nothing else**: no `ATTACH`, no `INSTALL`, no refresh of the
  node's lazy sources, no call to the orchestrator.
- **An extension is fetched at the sync**, after the plan is accepted and before the write. A failure writes nothing. The
  plan checks that its source is one of the platform's, and its note says it is to be fetched.
- **One transaction, both versions**: `config_version` is bumped with the policy's when the profile differs, and the
  items that differ carry it. A sync that changes no item leaves it as it is.
- **The writing node is as any other**: every node takes a hot item at its next tick. The plan's note says which lines
  wait for a restart or a drain.
- **A table over a new source is a later sync's**: its columns are read from the source, which no node has yet.
- **Rights**: the `cluster` bundle, as for the statement alone, beside the right to the set. A right to a set does not
  replace it, and the settings the bundle may not set stay passthrough's.
- **Removals** run the refusing forms: `DETACH` without `CASCADE` or `FORCE`. A source the policy still reads through is
  not removed, and the plan names what reads it.

- **An export** (`EXPORT POLICY SET nodes [AS SQL]`) says each item as the statement that states it
  (`ClusterItemStatement`), a file per group. An interval comes in seconds. An extension written before it named a
  source has no statement and is left out with a note. Synced into an empty profile it is the same rows.

## Two sides

- duckdb-acl: the part's name, the facts and removals of `cluster_items` / `cluster_deps`, the second version, a seam for
  what runs before the write. The tables are its schema's already.
- hugr-node: the writers on a working copy, and the fetch.

## Tests

- A plan and a refused sync leave no database attached, no extension loaded, no request at the orchestrator.
- A sync bumps `config_version` once for several items; a second one is `unchanged` and bumps nothing.
- An orchestrator that refuses the fetch leaves the profile and the policy as they were.
- Without the `cluster` bundle each line is refused, with the right to the set too.
- A source removed while a table reads it, or a script follows it, is refused; removed with them in one sync, it goes.
- Another node attaches the source at its tick.
- A backup restored into a new policy has the same profile under a later version; an orchestrator that refuses an
  extension leaves the new policy empty (`cluster_policy_backup.test`, `test_acl_cluster_policy_set.cpp`).

## Alternatives

- **The statements one by one from the tool**: a version per item, a half-applied profile when one fails, no removals.
- **The profile in a file of its own format**: a second language for what `CLUSTER` says.
