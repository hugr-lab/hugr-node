# Spec 068: a grant's note costs nothing for the roles it is not about

- **Status**: implemented
- **Date**: 2026-12-22
- **Amends**: spec 035 stage 3 (the note on a grant's answer)

## Problem

After a grant the node says which source the granted role reads and its group's source set leaves out. To say it, it asked
`acl_exposures` for every source of the profile: every role's rights on every object. It asked as soon as any group's
sources were a list, also for a role that group does not serve.

Measured on the load's stand (hugr-platform spec 034): 2,000 objects, 200 roles, one group with a list. One
`GRANT TABLE` took 10.6 s and 20 s of CPU on the node, for a role of another group; 0.045 s with no list anywhere. The
cost grows with the roles times the objects: at the full stand's 2,000 roles and 20,000 objects no catalog could be
written.

## Design

The note is about one role, so only the groups that serve it are looked at: its own, or the default group when it is
bound to none. For the others nothing is computed. What the note says does not change.

A grant to a role whose own group has a list still computes every role's rights, to use one role's. To ask
`acl_exposures` for one role is a change of duckdb-acl's, left for a spec there.

## Testing

`test/sql/cluster/cluster_group_sources_reach.test`: with one group's list in place, a grant to a role of another group
runs no `acl_exposures` (duckdb's query log), a grant to the group's own role does.

## Alternatives considered

- **No note**: it is how an administrator learns that a grant will not work on a group's nodes.
- **A setting that turns it off**: one more thing to know before a bulk load; the cost was for nothing.
