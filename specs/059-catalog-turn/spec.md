# Spec 059: a node initializes the policy catalog only when it is told to, and waits while another does

- **Status**: implemented
- **Date**: 2026-12-17
- **Author**: the node's half of hugr-platform spec 026 (accepted 2026-12-13). The owner: "сначала что бы стартанула
  одна нода (как минимум одна должна быть запущена) а потом уже другие".

## Problem

- **Every node that carries the first policy initializes an empty catalog.** Two replicas, or two groups starting at
  once, run acl's `CREATE TABLE IF NOT EXISTS` on the same schema together. On PostgreSQL the loser fails at step 5
  and the kubelet restarts it (the 2026-12-13 load run, both nodes of group a).
- **Waiting is a crash loop.** A node the orchestrator cannot serve yet fails at step 2 and is restarted with the
  kubelet's growing backoff, up to 5 minutes. Every status and log shows failures that are not failures.

## Design

- **The document's `catalog.initialize`** (a boolean, the operator's word like spec 017's `migrate`): the node creates
  an empty catalog's schema (`acl_use_db(…, init)`) only with it, and writes the first policy only with it. A document
  with both `initialize` and `migrate` is refused.
- **Without it, an empty catalog stops the node** at step 5: "the catalog has no schema and this node was not told to
  initialize it". acl's own refusal is replaced only in that case; any other failure of the step stays acl's.
- **Step 2 waits on a 503.** The orchestrator answers `503` with `Retry-After` while another pod prepares the catalog.
  The node asks again after `Retry-After` (1..60 s; 10 without one), for at most 10 minutes, then fails as any other
  answer does. It is not ready meanwhile, and each wait logs one line: "step 2 bootstrap document: waiting <n> s -
  <the orchestrator's sentence>", cut at 200 characters (the sentence names a pod, never a credential).
  `OrchestratorAnswer` carries the `Retry-After`; an HTTP date is not read.
- **The plan** shows the init note and the first policy's statements only for a document with `initialize`.

## Security

- The flag is the orchestrator's, in a document served only to the pod's own token (spec 010). A node never decides by
  itself to create a catalog.
- A 503's text is logged as the orchestrator wrote it, at most 200 characters of its first line.

## Tests

- `test/sql/agent/hugr_node_bootstrap.test`:
  - a document with the first policy and `initialize` plans the init and the policy;
  - without `initialize` it plans neither (`acl_use_db` without `init`);
  - a non-boolean `initialize`, and `initialize` with `migrate`, are refused.
- `test/e2e/bootstrap/run.sh`, against the fake orchestrator:
  - a node whose document carries the first policy but not `initialize` stops on the empty catalog with the sentence,
    writing nothing;
  - the named node is answered 503 (`Retry-After: 1`) twice, logs two waits, then creates the catalog, writes the
    first policy and serves;
  - the later nodes are not named and open the catalog it made.
- Without the change the first node would initialize regardless of the flag, so the unnamed node would not stop, and
  a 503 at step 2 would fail the bootstrap.

## Alternatives considered

- **A lock in the catalog** (an advisory lock around acl's init). It is per database type, and it does not hold a node
  of a new build during a migration. The orchestrator's choice covers both (hugr-platform spec 026).
- **Keep crash-looping as the wait.** It works, but slowly, and it reads as failures.
