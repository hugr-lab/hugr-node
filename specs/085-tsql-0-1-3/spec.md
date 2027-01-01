# Spec 085: duckdb-acl with duckdb-tsql 0.1.3

- **Status**: implemented
- **Date**: 2027-01-01
- **Author**: the agent, for the owner
- **Extends**: spec 084 (the pin)

## Problem

duckdb-tsql 0.1.3 is a release with security fixes for the SQL Server door, which a node has by duckdb-acl.

## Design

**The pin**: duckdb-acl at its spec 282. acl_otel and tresor stay: the audit contract (6) and the version of the policy
catalog's schema (38) are the same.

## What an operator may notice

- A client that began to sign in to the SQL Server door and stopped makes room for the next one after two seconds, when
  all places are taken. `tsql_login_grace` changes the time (0 is never), set before the door starts.

## Tests

The node's suite and its e2e runs. The door's own are duckdb-acl's `make test-tds`.
