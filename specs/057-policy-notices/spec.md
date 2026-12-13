# Spec 057: a node tells the orchestrator its policy writes, and hears the others'

- **Status**: implemented (2026-12-13)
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
  - A 204 means no notice within the orchestrator's hold: it calls `PolicyNotice(-1)` and asks again at once (see
    "A lost notice" below).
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
- **What a notice can do.** A late, repeated or forged notice costs one extra read of the store at most (spec 213 D).
  A lost one is made up within a poll's hold, 25 s (As built). Trust stays with the store, as today.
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

## As built (2026-12-13)

Where the text above left a choice open, the code took these (`src/hugr_node_notices.cpp`, `PolicyNoticeRelay`):

- **When.** The hook is installed before step 5, so the first policy's version is reported too; the threads start
  just before the doors open, and stop after the doors have stopped, so the sessions a node drains are still told of
  the platform's writes. A version noted before the threads start is reported when they do.
- **Three threads, one lock of their own.** The sender, the listener, and the fallback apart from the listener: a poll
  that waits for its timeout would otherwise hold the `-1`s back. No thread holds the lock across a request, and none
  calls into acl under it, so the hook (under acl's write lock) only waits for a few instructions. Nothing escapes a
  thread: a listener that ends by an error leaves the fallback running, never a node that is told nothing.
- **Timeouts and backoff.** A report waits 5 s; a long poll 30 s (the orchestrator's 25 s hold and a margin). A failed
  report, and a poll that got no answer, are tried again after 1 s, doubling, at most 10 s. The fallback's period is
  `acl_version_check_interval`, read each time, at least 100 ms.
- **What counts as no answer:** no connection, a timeout, any status but 200 and 204, and a 200 whose body is not
  `{"seq": S, "version": V}`. An orchestrator without the routes (404) leaves the node on the fallback, which is
  acl's poll; the log says so once, and again when the orchestrator answers.
- **A poll that hangs** is known only at its timeout, 30 s: until then the node cannot tell it from the orchestrator
  holding it, and is told of nothing.
- **At the stop** the sender reports a version it has not reported yet once more, and the listener ends with its open
  poll (within the orchestrator's 25 s; the pod's grace is the drain deadline and 30 s).
- **`acl_policy_notices` is a hardening setting** (`HARDENING_SETTINGS`): a profile item may not set it. Notices
  turned on where nobody relays them would leave the node on its old grants; turned off they would only cost.
- **Tests:** `test/cpp/test_hugr_node_notices.cpp` (the C++ list above, a 404 orchestrator, the stop);
  `test/sql/agent/hugr_node_bootstrap.test` (step 1 with and without an orchestrator);
  `test/sql/cluster/acl_cluster_profile.test` (the setting refused as a profile item); `test/e2e/bootstrap/run.sh`
  (the fake orchestrator relays reports to the long polls: both nodes listen without falling back; node a reports its
  first policy and an administrator's write; node b does not read a role written by another process until a notice
  is relayed, then does). The e2e verifies a token on node b before the role is written: acl reads a part of the
  policy (here the identity model) the first time a statement needs it, at the store's state then, so a node that had
  never read it would see the role untold.
- **A lost notice** (the owner, 2026-12-13: "Да давай"). A write whose report never reaches the orchestrator - its
  node stopped first, or a replica restarted before writing it - would be read by the other nodes only at the next
  notice. A revoked grant could then be served indefinitely. So each 204 (a 25 s hold with no notice) calls
  `PolicyNotice(-1)`:
  - every node reads the store's version once per hold, not every second as acl's poll did;
  - a lost write is read within 25 s.
  The test: a write nobody relayed is read at the statement after the hold's 204.

## Alternatives considered

- **The notice in the heartbeat** (hugr-platform 023's alternatives): too late, at a 15-second default interval.
- **Keep the poll beside the notices:** it would cost what spec 213 removes, every node reading the store every
  second. The fallback above polls only while the relay is down.
- **Report from the hook itself:** a call to the orchestrator under acl's write lock would hold every other writer of
  this node behind the network.
