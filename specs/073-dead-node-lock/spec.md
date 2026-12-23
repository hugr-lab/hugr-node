# Spec 073: a dead node does not hold the policy

- **Status**: implemented
- **Date**: 2026-12-23
- **Author**: Claude, from the load run on hugr-node v0.6.13
- **Amends**: spec 006 (the policy catalog's `ATTACH`)

## Problem

In the load run of 2026-12-23 a node was killed with no grace while it wrote the policy. PostgreSQL held its transaction
open, and with it the row of the policy version. Every later policy write of every node waited for that row and ran
into its client's timeout. Half an hour later nothing had changed. Reads went on.

A server learns that such a client is gone from TCP keepalives, and by default the first is sent after two hours. A
machine that is lost does the same as the kill.

## Design

The node attaches a PostgreSQL policy catalog with
`options='-c tcp_keepalives_idle=10 -c tcp_keepalives_interval=5 -c tcp_keepalives_count=3'` in the connection string.
They are settings a client may choose for its own session, so the database's administrator changes nothing. The server
ends a dead node's session within about 25 seconds, rolls its transaction back, and the waiting writes go on.

A `path` of the bootstrap document that has `options` of its own, or is a URI, is attached as written.

## Checked

A client that updates a row in an open transaction and then loses its network, and a second writer of that row, on
PostgreSQL 16: with the settings the writer went on after 20 seconds, without them it still waited after 70.

## Tests

`test/sql/agent/hugr_node_bootstrap.test`: the plan's `ATTACH` with an empty path, beside another parameter, with options
of its own, as a URI.

## Alternatives

- **`PGOPTIONS` for the whole process.** It would reach the sources too, and a source behind PgBouncer would refuse it.
- **`idle_in_transaction_session_timeout`.** It ends a live node's transaction that waits on something else as well.
- **Asking administrators to set the server.** The platform would hang wherever one did not.

## Not covered

A policy catalog on SQL Server or MySQL: their servers' defaults stand.
