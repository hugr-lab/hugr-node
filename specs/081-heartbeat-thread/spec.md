# Spec 081: a heartbeat does not wait for the tick

- **Status**: implemented
- **Date**: 2026-12-28
- **Author**: the agent, for the owner (found by hugr-platform's load run on EKS, its spec 038)
- **Extends**: spec 010 (the tick and the heartbeat)

## Problem

The node sent its heartbeat at the end of the tick, on the tick's thread. The tick first applies the profile: it attaches
sources, runs their scripts, detaches idle ones. The orchestrator's Lease of a node lasts three intervals (15 s by
default). A tick longer than that let the Lease run out, and the front seated nobody on a node that served well.

In a load run the Lease of a group's only node ran out for about 25 seconds, and eight clients that connected then were
answered 503. What that tick waited for is not known: nothing said how long a tick took.

## Design

- The heartbeat has a thread of its own (`HeartbeatThread`, hugr_node_heartbeat.hpp): the first beat after the first tick,
  as before, then one every interval on the interval's own clock.
- It says what the last finished tick left (`TickReport`: the profile's versions, what is pending, the drift, the
  catalog's state) and the load of the moment (`acl_node_load()`). It does not wait for a tick that runs.
- The orchestrator's answer (drain for a scale-down) is read by the next tick, as before.
- A tick of 10 s or more is logged: `tick: it took 26 s, the profile 25 s of it`.
- On SIGTERM the heartbeats end before the drain, as before.

The orchestrator sees a long tick as an `applied` version behind its own. Nothing changes in the heartbeat's contract.

## What it does not cover

`acl_node_load()` asks the policy whether the node's group exists. If the policy catalog's database does not answer, the
heartbeat waits with it, and the node is taken as lost. That is right: such a node cannot seat a session either.

## Tests

- `test/cpp/test_hugr_node_heartbeat.cpp`: the beats keep their interval while the caller waits and when one throws; no
  burst after a slow one; Stop ends at once.
- `test/e2e/bootstrap/run.sh`: a script of 12 s after a new source holds both nodes' ticks, and no heartbeat is late.

## Alternatives

- **A longer Lease**: every node that dies is then found later, and a tick has no longest time.
- **The tick's slow parts on a thread**: the tick's state would be shared by several threads; the heartbeat needs only a
  copy of it.
