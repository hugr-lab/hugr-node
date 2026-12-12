# Spec 057: a node tells the orchestrator its policy writes, and hears the others'

- **Status**: accepted (2026-12-13)
- **Date**: 2026-12-12

## Summary

This is the node's half of duckdb-acl spec 213's stage 3. hugr-platform spec 023 is the orchestrator's half.

When this node's acl commits a policy write, the node reports the version to the orchestrator. When another node of
the platform writes, the orchestrator relays its version, and the node passes it to acl's `PolicyNotice`. acl then
reads what changed from the store's log and drops only that.

With notices delivered, the node turns acl's poll off (`acl_policy_notices`). The owner, 2026-12-12: "a poll is not
needed".

It also re-pins duckdb-acl onto spec 213, whose policy catalog is schema 31, readable from build 30.

## Problem

- **Each node polls the policy store every second** (`acl_version_check_interval`), whether anything changed or
  not.
- **Spec 213 adds the hooks and no transport.** `NodeTraits::policy_written(version)` is empty, and nobody calls
  `PolicyStore::PolicyNotice(version)`.

## Design

### Out: this node's writes

- **The hook.** The agent fills `NodeTraits::policy_written`. acl calls it on the writer's thread, under its write
  lock, after the commit. So it only notes the version as the newest pending one, wakes the sender and returns. It
  never blocks and never writes the policy.
- **The sender,** a thread of the agent:
  - it reports the newest pending version (`POST /v1/policy-written`, through `OrchestratorRequest` with the pod's
    token, as the heartbeat);
  - versions that come while it sends are coalesced into the next report, so a burst of writes costs a few reports;
  - a failed report is retried with backoff until a newer version replaces it.

### In: the other nodes' writes

- **The listener,** a thread of the agent, keeps a long poll open: `GET /v1/policy-notices?after=<seq>`.
  - For each answer it calls `PolicyStore::PolicyNotice(version)` and remembers the orchestrator's `seq`.
  - A 204 means no notice yet: it asks again at once.
  - Its first poll sends no `after`, so it starts from the current notice. A first notice costs one read of the
    store.
- **Notes, not reads.** `PolicyNotice` only records the version. acl reads the store when the next statement's
  freshness check is due, at most once per `acl_version_check_interval`. Many writes told within a second apply
  together.

### Never stale when the relay is down

While the listener cannot reach the orchestrator (no answer, a refusal, a timeout), it calls `PolicyNotice(-1)` once
per `acl_version_check_interval`. `-1` means "something changed", so acl reads the store as often as its poll would.
A node therefore never serves an old grant because the orchestrator is down. It goes back to notices on the next
answer.

### The settings

- **Bootstrap step 1 (hardening),** when the node has an orchestrator (`HUGR_ORCHESTRATOR`): `SET GLOBAL
  acl_policy_notices = true`, before step 7 locks the configuration.
- **Without an orchestrator** (a standalone node): off. acl's poll stays, as today.
- **`acl_version_check_interval`** stays acl's default of a second: the least time between two applies.

### The re-pin

- **duckdb-acl** moves onto spec 213's merge commit; duckdb-ext-common is unchanged.
- **The policy catalog** becomes schema 31 (`policy_changes`), readable from build 30.
  - The release that carries this says so.
  - hugr-platform pins `catalogSchema: 31` and `catalogMinReader: 30` with it.
  - A node at schema 30 keeps serving a catalog migrated to 31: 30 reads it.

## Security

- **What leaves the node.** A notice carries a version only, never what changed. acl reads that from the store's
  log, which only a policy writer can write.
- **What a notice can do.** A lost, late, repeated or forged notice costs one extra read of the store at most (spec
  213 D). Trust stays with the store, as today.
- **Who it goes to.** The orchestrator, by the pod's bound token, over the CA bundle the heartbeat already uses.
- **The hook** runs under acl's write lock and does nothing but note a number. It cannot hold the lock or reenter the
  policy.

## Testing

- **C++, a fake orchestrator:**
  - a write's `policy_written` makes one report, and a burst makes few, the last with the newest version;
  - a relayed notice reaches `PolicyNotice`, and the next due check reads the store;
  - with the orchestrator down, `PolicyNotice(-1)` once per interval, back to notices on the next answer;
  - the hook never blocks: a stalled orchestrator does not slow a policy write.
- **sqllogictest, the bootstrap plan:** step 1 sets `acl_policy_notices` with an orchestrator, and not without one.
- **The bootstrap e2e:** a node with a fake orchestrator reports a write it makes. A notice relayed to it makes it
  see a role written to the store by another process.
- **The platform's demo** (hugr-platform spec 023) is the two-node proof: a role made on one node is seen on another
  within two seconds.

## Alternatives considered

- **The notice in the heartbeat** (hugr-platform 023's alternatives): too late, at a 15-second default interval.
- **Keep the poll beside the notices:** it would cost what spec 213 removes, every node reading the store every
  second. The fallback above polls only while the relay is down.
- **Report from the hook itself:** a call to the orchestrator under acl's write lock would hold every other writer of
  this node behind the network.
