# Spec 070: a grant's note asks what its role reaches

- **Status**: implemented
- **Date**: 2026-12-23
- **Amends**: spec 068 (its open end), spec 035 stage 3 (the note on a grant's answer)
- **Needs**: duckdb-acl spec 231 (`acl_reached_sources`)

## Problem

Spec 068 stopped the note from computing anything for a role whose groups list no sources. A role whose group does have
a list still paid for every role's rights on every object, to use its own: with 2,000 objects and 200 roles one
`GRANT TABLE` took 4.2 s, against 0.005 s for any other role.

## Design

The note asks `acl_reached_sources([role], [the profile's sources])`: one question, for one role, for all sources at
once. What the note says does not change. `acl_cluster_group_sources()`, which names every role that reaches a source,
still asks `acl_exposures`: it is a check run by hand.

## Testing

`test/sql/cluster/cluster_group_sources_reach.test`: the notes as they were; the grant to a role of the group with a
list runs no `acl_exposures` (duckdb's query log), and asks for its own role.
