# Spec 066: the node sends a session's token to tresor as it is

- **Status**: implemented
- **Date**: 2026-12-22
- **Goes with**: tresor spec 063 (`EXCHANGE 'none'`), tresor-server spec 050, hugr-platform spec 033

## Problem

The node attaches tresor with `ACT_FOR_SESSIONS true` and nothing else: tresor exchanges each session's token as the
node's own client. On Entra a node logs in as its group's managed identity, which cannot exchange a user's token, so
its users' own secrets are never read.

## Design

- **`HUGR_TRESOR_SESSION_AUDIENCE`** (orchestrated: `tresor.session_audience` of the document; both are refused): the audience of the tokens
  users bring to this node. Set, the attach adds `EXCHANGE 'none', EXCHANGE_AUDIENCE '<it>'`; empty, the attach is as
  it was. Read, merged and shown in the plan as the other `HUGR_TRESOR*` settings are.
- It is an audience, not a secret; it may be in the plan and the log.
- The pins: tresor 823ef84 (spec 063); duckdb-acl c103603, which has spec 228 the azure readers need, comes with spec
  065's.
  v0.6.9: duckdb-acl a6e2b39 - a locked node reads Entra's keys (its spec 101; with v0.6.8 nobody signs in with Entra),
  and the cluster's keys are asked for as the API server writes them (its spec 225).

## Testing

- `hugr_node_bootstrap.test`: the plan with and without the audience, from the environment and from the orchestrator's
  document; the value quoted; the variable refused beside an orchestrator.
- `test/e2e/tresor`: two nodes on one service. A exchanges the session's token first, B hands it over as it is; on both a
  person reads a file with a secret of their own, and the node itself does not.
- Not here: Entra and azure. The scheme was run live on 2026-12-22 with tresor-server's, tresor's and duckdb-acl's
  branches (a node by client credentials; `abfss://` by path and by mask, a renewed token, the storage's 403). A pod's
  managed identity is run with hugr-platform spec 033, on AKS.

## Alternatives considered

- Taking it from the audiences of the policy's issuers: a user's token would start leaving the node after an edit of
  the policy.
