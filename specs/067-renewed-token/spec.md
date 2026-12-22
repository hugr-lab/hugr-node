# Spec 067: a session's renewed token reaches tresor

- **Status**: implemented
- **Date**: 2026-12-22
- **Goes with**: duckdb-ext-common spec 025 (v0.22.0, ACLC 6), duckdb-acl spec 229, tresor spec 064, acl-otel (the pin)

## Problem

A node asks tresor for a person's delegation grant when their session opens, for as long as that token lives. The
session goes on past it, and the person's own secrets stop: after an hour or so `read_parquet('abfss://…')` failed on
Azure with `NoAuthenticationInformation` while the session ran everything else (hugr-platform spec 033).

## Design

The node adds nothing of its own. It takes the three modules at the commits that speak contract version 6, together:
versions 5 and 6 refuse each other, and the build compares their headers.

- A Flight client that sends a renewed token on its connection keeps the person's secrets: duckdb-acl tells tresor,
  tresor makes a new grant and revokes the old one.
- A connection that cannot renew (quack: its protocol sends the token once) is told so when the grant is over: `this acl
  session's delegation grant has expired - connect again`.

## Testing

`test/e2e/tresor`, case 6, with Keycloak's tokens living 15 s, on the node that exchanges the token and on the one that
hands it over as it is: a read past the first token is refused with the words above; after a renewal it reads; a
renewal in time carries over the older token's end; a statement running across a renewal finishes; a quack connection
is told to connect again.
