# Spec 065: the first policy names the cluster's issuer and the services next to the platform

- **Status**: implemented
- **Date**: 2026-12-21
- **Author**: hugr-platform spec 031 (the owner, 2026-12-20: a service's identity is its ServiceAccount's, no
  credential pinned anywhere); this is its node part.

## Summary

A service that runs beside the platform (an MCP server for agents, a REST interface) proves itself with its projected
ServiceAccount token, and its pool runs statements as its users (duckdb-acl spec 223). The first policy (spec 015) may
now name the cluster's issuer and such services: for each the node writes a role, the roles it may act for, its
resource group and a client that accepts that one account.

## Design

- **The document**: two optional fields of `first_policy`.

  ```json
  "cluster_issuer": {"name": "cluster", "url": "https://kubernetes.default.svc.cluster.local", "private": true,
                     "audiences": ["api://hugr"]},
  "services": [{"name": "mcp", "namespace": "agents", "service_account": "mcp-server",
                "act_for": ["analysts", "engineers"], "group": "interactive"}]
  ```

  - `cluster_issuer` is the ServiceAccounts' issuer. `private` (default false): its keys are on the API server only,
    so it is written `KUBERNETES` (duckdb-acl spec 225) and the node reads them with its own mounted token.
    `audiences` is what a service asks its token for: the nodes' audience.
  - `services` needs `cluster_issuer`; at most 16. `name` is the role's and the client's name; `act_for` is one role or
    more; `group` is optional, one of the document's `resource_groups`.
- **The statements**, after the organisation's clients and before the mappings:

  ```sql
  ACL ADMIN CREATE ISSUER IF NOT EXISTS "cluster" URL '…' KUBERNETES;
  ACL ADMIN CREATE ROLE IF NOT EXISTS "analysts";      -- each role a service acts for, once
  ACL ADMIN CREATE ROLE IF NOT EXISTS "mcp";
  ACL ADMIN ALTER ROLE "mcp" SET ACT FOR ROLES ("analysts", "engineers");
  ACL ADMIN GRANT RESOURCE GROUP "interactive" TO ROLE "mcp";
  ACL ADMIN CREATE CLIENT IF NOT EXISTS "mcp" ISSUER "cluster" AUDIENCES ('api://hugr')
      REQUIRE (sub = 'system:serviceaccount:agents:mcp-server') ROLES CONSTANT ("mcp");
  ```

- **The roles a service acts for are created**, with no grants: `SET ACT FOR ROLES` refuses a role that does not exist,
  and a catalog nobody administers has none. The administrator gives them their grants and mappings afterwards.
- **The gate** (spec 015) lets the cluster's issuer in beside the organisation's: without it a write that stopped after
  that issuer would never be completed. The mappings are still last.
- **Refused before anything is written**, naming what is wrong: a cluster issuer without a plain name, an https URL
  without userinfo or audiences, or with the name or URL of the organisation's; services without it; more than 16; a
  service's name that is not plain, is a client's, is `platform_admin` or is a role some service acts for; the same
  account twice (two clients would accept one token); a namespace or an account Kubernetes would not take as a name; an
  empty `act_for`, a role in it twice, or `platform_admin` in it; a group the document does not hold.
- **An older node** ignores the two fields.
- **The pins**: duckdb-acl a786b3d → c103603 (specs 225: policy catalog schema 35, min_reader 34; 226, 227 and 228
  come with it), tresor 5368042 → ad1cbf0, acl-otel 77ea53c → 8d2f215 - all three on duckdb-ext-common v0.21.0 (the
  build refuses copies that differ).

## Security

- The cluster's issuer signs for every ServiceAccount of the cluster. Each client names one account by its exact
  `sub`, for the nodes' audience; any other token of the issuer is refused.
- A service's role holds no data grant and no administration: a call that names no user reads nothing. `platform_admin`
  is never among the roles a service acts for: refused here, and by acl.
- Fields, never SQL: names are written as quoted identifiers, the account inside a quoted literal.

## Testing

- `test/sql/agent/hugr_node_bootstrap.test`: the plan's statements with a private and a public issuer; each run twice on
  a catalog, the listings showing the policy once; every refusal.
- `test/e2e/bootstrap/run.sh`: the first node writes a first policy with a service, and its role, its right and its
  client are in the catalog.
- A real cluster's token is hugr-platform's demo (its spec 031).

## Alternatives considered

- **Refusing a service whose roles do not exist**: then no first policy could name one.
- **The service's roles from a claim**: a ServiceAccount token carries none that says what it may do.
