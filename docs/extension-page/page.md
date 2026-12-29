---
description: The node of the hugr platform: access control, secrets and telemetry of a DuckDB cluster in one extension.
license: BUSL-1.1
docs: https://hugr-lab.github.io/hugr-platform/
note: The hugr platform installs it for you. For one DuckDB, take acl.
---

## What makes a DuckDB a node of the hugr platform

The hugr platform runs DuckDB as a cluster on Kubernetes: several nodes, one set of rules, one place to manage them.
hugr_node is the part inside each node. The platform installs it, starts it and updates it.

## What you get

- **Three extensions in one.** [acl](https://hugr-lab.com/extensions/acl/) for access rules,
  [tresor](https://hugr-lab.com/extensions/tresor/) for secrets and
  [acl_otel](https://hugr-lab.com/extensions/acl_otel/) for telemetry are built in.
- **The same setup on every node.** Extensions, sources and settings are kept once for the cluster, and each node
  applies them when it starts.
- **Groups of nodes.** Each group has its own size and its own users, so a heavy load does not slow down everybody.
- **Drift is visible.** You see where a node differs from what the cluster asks for.

## Do you need it?

- **You run the hugr platform:** you have it already, and there is nothing to install by hand.
- **You have one DuckDB with several users:** take [acl](https://hugr-lab.com/extensions/acl/). It needs no cluster.
- **You want to look at the parts:** each of the three has its own page and can be installed alone.

## Good to know

- Only for Linux, amd64 and arm64.
- Load it instead of acl, tresor and acl_otel, never beside them.
- It is made for the platform, which gives it a catalog for the rules that all nodes share and a tresor server for the
  secrets.
- You may use it in production. Offering it to others as a hosted or managed service needs a commercial license.
  Each version becomes Apache 2.0 four years after its release.

How a platform is installed is in [the documentation](https://hugr-lab.github.io/hugr-platform/).
