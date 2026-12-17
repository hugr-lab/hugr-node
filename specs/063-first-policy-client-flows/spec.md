# Spec 063: a first-policy client people sign in with

- **Status**: implemented
- **Date**: 2026-12-17
- **Author**: the owner accepted hugr-platform spec 030 (2026-12-17), the console's "Connect from DBeaver" card; this is
  its node part.

## Summary

The first policy (spec 015) writes every client token-only: `CREATE CLIENT … AZP ('<id>') ROLES FROM (…)`. A door
advertises a client only when it carries a client id and a flow (duckdb-acl specs 062, 064), so a platform installed
from nothing advertised none, and DBeaver and the JDBC driver, which ask the door whom to sign in with, could not sign
in until an administrator wrote one by hand (hugr-platform's demo did, in `seed.sh`).

A first-policy client may now name its `flows`. The node writes it with `CLIENT ID '<id>' FLOWS (…)` beside its `AZP`,
and the doors advertise it.

## Design

- **The document**: `first_policy.clients[].flows`, optional, a list of `authcode`, `device`, `password`, each at most
  once. Anything else refuses the document: "has a client flow that is not authcode, device or password", "names a
  client flow twice", "has a client whose flows are not a list".
- **The statement**: a client with flows is written
  `CREATE CLIENT IF NOT EXISTS <name> ISSUER <issuer> AUDIENCES (…) AZP ('<id>') ROLES FROM ('<claim>') CLIENT ID '<id>'
  FLOWS (<flows>)`: the id it signs in with is the id its tokens carry. A client without flows is written as before.
- **Once**: the first policy is written once, while the catalog has no mapping (spec 015). A catalog that has its policy
  gets such a client from SQL (`CREATE CLIENT … CLIENT ID … FLOWS …`).

## Security

- A client id and its flows are public: the door's discovery document serves them to anyone, unauthenticated. The
  client is a public one (PKCE, a loopback redirect, or the device flow): no secret is named or written.
- `password` is written only when the platform's values list it; whether it works is the IdP's policy (duckdb-acl
  spec 064: the door runs it, and only for a client that names it).

## Testing

- `test/sql/agent/hugr_node_bootstrap.test`: the plan writes the dbeaver client with `CLIENT ID 'it''s' FLOWS
  (authcode, device)` and the console's token-only; written, `acl_clients()` lists the client id and flows; an unknown
  flow, a flow twice and flows that are not a list refuse the document.
- `test/e2e/bootstrap/run.sh`: the first policy names a desktop client with flows; the Flight door's `discover-auth`
  handshake advertises it alone (the console's client stays token-only).
