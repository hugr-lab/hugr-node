# Spec 078: the TDS door on a node

- **Status**: implemented (accepted by the owner 2026-12-27)
- **Date**: 2026-12-27
- **Author**: the owner's request, the agent
- **Follows**: duckdb-acl specs 250 (the TDS door) and 251 (the doors of a role); hugr-platform spec 037 (the front)

## Problem

duckdb-acl has a third door, for SQL Server's clients. A node has to open it when its deployment says so, and to close it
when it stops. The same release of acl says which doors a role may use, and by its own default that is Flight alone: a
node would refuse the quack clients it serves today.

## Design

- **`HUGR_TDS`, `HUGR_TDS_CERT`, `HUGR_TDS_KEY`**: all three or none. The door always encrypts, so there is no form
  without a certificate, on localhost neither. Without them there is no TDS door. Step 8 opens it after the other two;
  the stop closes it. A renewed certificate is taken as at the other doors (duckdb-acl spec 140).
- **`acl_default_doors = 'flight,quack'`** at step 6, before the profile: who came through a door before still does.
  Whoever may use TDS is said by the policy: `ALTER ROLE … SET DOORS (flight, quack, tds)`. The setting is not among the
  cluster bundle's (`ClusterBundleMaySet`): it says who comes in, which is the policy's; `passthrough` sets it.
- **The build**: acl compiles duckdb-tsql in, so its submodule and that one's mssql-extension are checked out, and
  simdutf comes from vcpkg. tsql is under the BSL 1.1, as this repository is.
- **The policy's schema is v38**, `min_reader` 38: nodes of an older image do not read a catalog that a new one migrated.

## Tests

- `test/sql/agent/hugr_node_bootstrap.test`: the plan with the door, each incomplete set of the variables refused, the
  default doors before the profile and the lock. `test/sql/cluster/acl_node_group.test`, `hugr_type/hugr_type.test` and
  the federation and tresor e2e: a role that states nothing comes through the quack door under the node's default.
- `test/e2e/bootstrap/run.sh` (17e): two nodes with the door; a driver without a token is told of the policy's IdP
  client, is refused while its role does not name the door, and comes in once it does.
- hugr-platform's `test/front/tds.sh` (two nodes behind the front) and its demo (`check_tds`, in a cluster).
