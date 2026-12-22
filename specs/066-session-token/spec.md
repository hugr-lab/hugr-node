# Spec 066: the node sends a session's token to tresor as it is

- **Status**: accepted (the owner, 2026-12-22), not implemented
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
- The pin: tresor with spec 063. duckdb-acl with spec 228, which the azure readers need.

## Testing

- The plan with and without the variable; from the environment and from the orchestrator's document.
- `test/e2e/tresor`: with the variable, the subject token the service receives is the session's own; a secret of the
  user's is read under a grant `AS USER`.
- azure in the image: `read_parquet('abfss://…')` with a token the storage refuses answers the storage's refusal.

## Alternatives considered

- Taking it from the audiences of the policy's issuers: a user's token would start leaving the node after an edit of
  the policy.
