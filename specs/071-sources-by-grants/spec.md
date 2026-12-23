# Spec 071: a group's nodes hold the sources its roles are granted

- **Status**: implemented (accepted by the owner 2026-12-23: `GRANTED` is switched on per group)
- **Date**: 2026-12-23
- **Author**: Claude, from the owner's idea of 2026-12-23
- **Amends**: spec 035 (a group's source set: "the set is never updated by itself")
- **Needs**: duckdb-acl specs 231 (`acl_reached_sources`) and 232 (a node is told what a policy version changed; a policy
  write attaches only the sources it probes)

## Summary

A node should keep no more sources attached than the roles of its resource group need by their grants. A group can say
so: `CLUSTER SET SOURCES GRANTED IN GROUP g`. Its nodes attach the sources those roles reach, follow the grants as they
change, and attach any other source only for as long as a statement needs it.

## Problem

Each attached source costs memory and connections. Today a group has three choices, and none of them is the owner's:

| The group's set | What its nodes hold | What is wrong |
|---|---|---|
| none | every source, except those marked `LAZY` | sources nobody in the group may read |
| a list | the list | kept by hand: a source no role reads any more stays, a new grant's is missing; the node writes no policy |
| `ALL LAZY` | what was read lately | the first read of every source waits for its attach, and listings show no live columns |

## Design

```sql
CLUSTER SET SOURCES GRANTED IN GROUP g;                       -- attached ahead, as each source is marked
CLUSTER SET SOURCES GRANTED LAZY [IDLE '30 min'] IN GROUP g;  -- the granted ones on demand too
```

**The group's roles** are those bound to it, and for the default group also every role with a grant that is bound to
none (spec 035 stage 3's rule).

**What a node of the group does with each source of the profile:**

| The source | Not marked `LAZY` | Marked `LAZY`, or the set is |
|---|---|---|
| a role of the group reaches it | attached at the start and by the tick | on the first read, detached after its `IDLE` |
| a reached source `DEPENDS ON` it | attached, before the one that needs it | does not occur (a chain is never lazy) |
| the secrets service (`TYPE tresor`) | always attached | does not occur |
| nobody of the group reaches it | on demand, detached after 1 minute without a read | the same |

So an ordinary source nobody may read is treated as a lazy one. This is what keeps the mode simple and safe:

- **A new grant works at once.** The next statement of the role attaches the source if the tick has not done so yet.
- **A revoke lets the source go**: after the tick that sees it, once no statement or transaction holds it.
- **The node can still write the policy** (it is not a partial node): the probe of a grant or a check attaches what it
  needs, and the source goes a minute later.

**An unreached source of a chain** is on demand as any other: the attach takes what it depends on first, and what an
attached source loads through is not let go before it. (The draft left such a source out of the node. No object could
then have been created over it anywhere, had every group been on `GRANTED`.)

**A source that becomes granted** while it is not attached stays attachable on demand until the tick attaches it, so no
statement falls between the two.

**The boot's scripts** (spec 047; the owner's question, 2026-12-23). `AFTER SOURCES` runs once, at the start, and stops the
node when it fails: a source it reads must be there whatever the grants say. So a source named in an `AFTER SOURCES` or
`ON SESSION` script is needed as a granted one, and what an `AFTER SOURCE x` script names is attached with `x`, as if
`x` depended on it. The script's text is searched for the alias as a word; a false hit holds a source for nothing.

**Caches.** acl's (`acl_object_chunk` and the others) are keyed by the policy's version and hold no fact of a source: a
detach leaves them right. The source's own metadata lives in its extension's attachment and goes with it: a table
changed while the source was detached is read as it is now. A granted source stays attached, so its cache stays warm.

**Where it is computed**: `ClusterEffective`, which the start, the tick and the drift already read. The node asks
`acl_reached_sources(the group's roles, the profile's sources)` once, at the start, and keeps the answer: per source,
the role, the catalog and the object that prove it is needed. 20,000 objects and 2,000 roles: 47 ms.

**After that the policy's own change log keeps it current** (the owner, 2026-12-23), the one that already drops a node's
caches name by name (duckdb-acl specs 213, 220 and 231). When acl adopts a version it hands the node the changes it read
(`NodeTraits::policy_adopted`); the tick applies what came since the last one:

| The change | What is asked |
|---|---|
| a grant or a revoke of a role outside the group, a group's limits, comment or script, a category | nothing |
| a role of the group: its grants | that role only: the sources nobody proved yet, and those it was the proof of |
| a role bound to the group, or bound elsewhere | the same for that role; for the default group, also a role that lost its last binding |
| an object, a function, or a catalog as a whole | the sources nobody proved yet; and those whose proof is in that catalog |
| the profile: a source added or removed | that source |
| a version with no rows, or too many: acl drops every cache | everything, as at the start |

A source whose proof is gone is asked again over all the group's roles before it is let go: another role may need it.
So the common write under load, a grant to a role of some other group, costs this node nothing.

Decided in `src/include/hugr_node_granted.hpp` (`PlanGranted`), asked and kept by `GrantedSources` in
`src/acl_cluster.cpp`. The tick checks the policy's version itself, so an idle node follows too.

**The worst case**: 2,000 roles of the group, each with an object grant of its own, none allowed any of a source's 20,000
objects. Everything asked: 76 ms; after one role's grant 24 ms; after a change of one object 73 ms; nothing new 3 ms.
(Before duckdb-acl spec 232 asked by what the grants say instead of name by name: 10 s at a tenth of both.)

**The note on a grant** says nothing for such a group: its nodes attach the source by themselves.
`acl_cluster_group_sources(g)` shows what the group holds and for which roles.

## Enforcement & security

- Nothing is opened: what a principal reads is still decided by the policy, and an attach follows that decision.
- A source is never detached under a statement or an open transaction (spec 035's rule).
- If the policy store does not answer, the node keeps what it holds.

**What the grants do not show** (spec 035's limits): a physical function that reads a source, a `GRANT SOURCE`, a
physical view that reads another source, the operator's own SQL and `ACL NATIVE`. A source used only that way is not
kept attached, and such SQL does not attach it. A group that needs it uses a list, or no set.

## Testing

- `test/cpp/test_hugr_node_granted.cpp`: what each kind of change asks, and 20,000 looks after random grants, revokes,
  objects, bindings and sources, the kept answer equal to one asked anew.
- `test/sql/cluster/cluster_group_granted.test`: the statement and its refusals; a source reached by a grant, through a
  view, through a grant's own predicate, through `DEPENDS ON`; an object denied by name; a revoke with and without
  another role; bindings; the default group with a role bound to none; a version with no log row; a read, a policy write
  and a chain on demand; a `LAZY` set; reset.
- `test/e2e/bootstrap/run.sh` 17d: two nodes let go a source nobody is granted, both read a new grant's at once and keep
  it, and let it go after the revoke.

## The owner's decision

`GRANTED` is not what a group without a set gets: a group asks for it. The limits above would otherwise detach a source
that a node uses today without any grant showing it.

## Alternatives considered

- **To correct a list by itself**: a list is what the operator wrote; spec 035's decision stays for it.
- **A partial node**: with every group on `GRANTED`, no node could write the policy.
