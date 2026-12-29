# Running a platform node

A platform node is one process: duckdb's own CLI, which loads `hugr_node` at start (spec 055). The image's start
script (`hugr-node-start`) hardens the process, loads httpfs and `hugr_node` from the node's extension set - a mounted
folder it cannot write - through the one repository it trusts, `platform` (spec 056), and runs

```sh
PRAGMA hugr_node_run
```

`PRAGMA hugr_node_run` builds the node from its environment and the control plane's bootstrap document, applies the cluster
profile, locks the configuration, opens the doors and blocks. On SIGTERM it drains and exits 0. Nothing in the image,
the environment or the profile is a key or a secret: the node's identity is its workload identity, and every
credential comes from tresor when it is used (spec 006).

## The image

A release (a tag `v*`, spec 008) publishes `ghcr.io/hugr-lab/hugr-node:<tag>` for linux amd64 and arm64.

- **What is inside**: duckdb's own CLI (its release's build, checked against the digest its release lists), `tini` and
  the start script. No extension, no key and no secret: every extension - `hugr_node` (acl, tresor and acl_otel built
  in), httpfs, the catalog's and the profile's - comes from the node's extension set (spec 056).
- **Two folders**, both mounted read-only, kept apart on purpose: the key that checks the set never comes from where
  the set is written.
  - **The set**, at `/var/lib/hugr-node/extensions` (`HUGR_EXTENSIONS_DIR`): duckdb's extension-directory layout, the
    node's one extension directory. Every file in it is signed with one key, httpfs included: a signature is what the
    administrator approved.
  - **The discovery folder**, at `/var/lib/hugr-node/repository` (`HUGR_REPOSITORY_DIR`): only
    `.well-known/duckdb-extension-repo.json`, naming that key. The node reads it once, at its start, when it creates
    the repository `platform`; a new key reaches it by a restart. It is a local file because httpfs is in the set too:
    duckdb reads an http or https prefix only through httpfs.
  - On the platform both are hugr-platform spec 021's mounts: one set of the orchestrator's store, and a ConfigMap.
    Without the platform, `scripts/extension_store.py <out> <key.pem> <extension>... --httpfs` assembles them: it
    re-signs each file (and duckdb's own httpfs) with the key and has duckdb's own CLI install it into
    `<out>/extensions`, from a temporary repository at `<out>/repository`'s path - each file's `.info` names that path,
    so assemble the folders where the node reads them, or mount them at the same paths.
  - A new `hugr_node`, httpfs or key is a new set and a restart, never a new image: duckdb cannot reload an extension it
    loaded.
- **The base** is `ubuntu:24.04`, the glibc duckdb's linux CLI is built against.
- **The process**: it runs as uid 10001. `tini` is PID 1, so a SIGTERM reaches the node: one still bootstrapping ends
  at once, and one serving drains.
- **The emptyDir**: `HOME=/var/lib/hugr-node` is where duckdb keeps its repository record, so mount an emptyDir there.
  The node installs nothing into it.
- **The release's other assets**: one archive per platform holds the `hugr_node` loadable, unsigned (the store
  re-signs it), and the build's own CLI with `hugr_node` linked in (for development and tests; the image does not use
  it), with `manifest.json` and `SHA256SUMS`.
  - `hugr_node` is built at the image's duckdb version. The third-party extensions a profile installs
    (`postgres_scanner`, `mssql`, `ducklake`, `iceberg`, ...) are duckdb's own builds, from `core` or `community`, or
    from another of the platform's sources: the orchestrator fetches them into the store (spec 054, hugr-platform 021).
  - **The extension repository**: a platform takes `hugr_node` from hugr-lab's,
    `https://extensions.hugr-lab.com/stable` (hugr-platform spec 024), signed with that repository's key.
    - It looks for new releases once an hour and publishes the tag's build of `distribution.yml`, so a release is there
      within about an hour. It holds v0.6.21 and later ones.
    - A file is at `hugr_node/<tag>/<duckdb>/<platform>/hugr_node.duckdb_extension.gz`, the newest release also at
      `<duckdb>/<platform>/hugr_node.duckdb_extension.gz`. The tag is the footer's version.
  - **On GitHub Pages** (spec 058): each release also publishes `hugr_node` at
    `https://hugr-lab.github.io/hugr-node/repository`, in the same layout. The charts of hugr-platform
    v0.2.0 take it from there. The release's assets carry the same files:
    `hugr_node-<tag>-<platform>.duckdb_extension.gz` and `hugr_node-<tag>.pem`.
    - **Its keys**: each release signs with an RSA-2048 key made in its job; only the public half is kept, and the
      private one goes with the job. `.well-known/duckdb-extension-repo.json` lists the public keys of the releases it
      keeps.
    - **What it keeps**: the last five releases, with those a released chart of hugr-platform pins.
    - `scripts/extension_repository.py sign | site | verify` makes it. It also makes a repository from a dry run's
      dist (a commit's build), as hugr-platform's demo does.
  - `scripts/publish_to_kista.sh <kista> <config> <tenant/channel> <files>` seeds a dev or test kista with them, a
    source the platform may list.

## The environment

| variable | what |
| --- | --- |
| `HUGR_TRESOR` | tresor-server's host |
| `HUGR_IDENTITY_ISSUER`, `HUGR_IDENTITY_CLIENT_ID` | the node's issuer and client id at the IdP |
| `HUGR_IDENTITY_SCOPE` | optional: the OAuth scope of the login |
| `HUGR_TRESOR_SESSION_AUDIENCE` | optional (spec 066): the audience of the tokens users bring to this node. Set, tresor gets a session's own token as it is and exchanges it itself (its `issuers[].sessions`): what Entra needs, where the node's managed identity cannot exchange a user's token. Empty, the node's client exchanges it first (Keycloak) |
| `HUGR_IDENTITY_ASSERTION_FILE` | the projected service-account token (below) |
| `HUGR_CONTROL_PLANE` | the control plane's https base URL |
| `HUGR_CA_FILE` | optional: a CA bundle for certificates no public root signs. It replaces the system roots, so include them too when the node reaches public services |
| `HUGR_FLIGHT`, `HUGR_FLIGHT_CERT`, `HUGR_FLIGHT_KEY` | the Flight door's address and TLS files (cleartext only on localhost) |
| `HUGR_QUACK`, `HUGR_QUACK_CERT`, `HUGR_QUACK_KEY` | optional: the quack door |
| `HUGR_TDS`, `HUGR_TDS_CERT`, `HUGR_TDS_KEY` | optional, all three or none: the TDS door for SQL Server's clients, `tds://0.0.0.0:1433`. A role uses it only when the policy says so: `ALTER ROLE … SET DOORS (flight, quack, tds)` |
| `HUGR_DRAIN_DEADLINE` | seconds to wait for sessions on SIGTERM (default 25) |

The extension store's (spec 056; the start script and the node read both):

| variable | what |
| --- | --- |
| `HUGR_EXTENSIONS_DIR` | the set (default `/var/lib/hugr-node/extensions`), read-only |
| `HUGR_REPOSITORY_DIR` | the discovery folder (default `/var/lib/hugr-node/repository`), read-only |
| `HUGR_ENSURE_TIMEOUT` | how long an ensure waits for the orchestrator, in seconds (default 300) |

A missing folder fails the start, naming it. Spec 055's `HUGR_BOOT_DIR`, `HUGR_REPOSITORIES`, `HUGR_NODE_REPOSITORY`,
`HUGR_NODE_VERSION` and `HUGR_HTTPFS_VERSION` are refused, named, so a stale pod template is not half-read.

Development only - the node warns in its log when it runs on either:

| variable | what |
| --- | --- |
| `HUGR_IDENTITY_PRIVATE_KEY_FILE`, `HUGR_IDENTITY_KEY_ID` | a private_key_jwt identity instead of the projected token, where there is no Kubernetes |
| `HUGR_TRESOR_INSECURE_HTTP=1` | tresor-server and its IdP over plain http, on loopback only |

### The node's identity

The node's identity comes from Kubernetes' service-account token volume projection. kubelet writes a short-lived JWT
for the pod's service account into a file on an in-memory volume, with the IdP's audience, and renews it before it
expires. tresor sends it to the IdP as a client assertion. The IdP trusts the cluster: Keycloak 26.7+ through its
Kubernetes identity provider, Entra through a federated credential.

```yaml
spec:
  serviceAccountName: hugr-node          # the node group's identity
  containers:
  - name: node
    image: ghcr.io/hugr-lab/hugr-node:<tag>
    env:
    - name: HUGR_IDENTITY_ASSERTION_FILE
      value: /var/run/secrets/hugr/token
    volumeMounts:
    - { name: hugr-identity, mountPath: /var/run/secrets/hugr, readOnly: true }
    - { name: home, mountPath: /var/lib/hugr-node }   # duckdb's repository record
    - { name: extensions, mountPath: /var/lib/hugr-node/extensions, readOnly: true }   # the set (spec 056)
    - { name: repository, mountPath: /var/lib/hugr-node/repository, readOnly: true }   # its key
  volumes:
  - name: home
    emptyDir: {}
  - name: extensions
    <a volume holding the set>
  - name: repository
    <a volume holding the discovery folder>
  - name: hugr-identity
    projected:
      sources:
      - serviceAccountToken:
          path: token
          audience: <the IdP's audience>
          expirationSeconds: 3600
```

## The bootstrap document

The node asks the control plane at `GET <HUGR_CONTROL_PLANE>/v1/bootstrap`. It authenticates with an `http` secret in
tresor whose SCOPE is the control plane's URL. The control plane answers with pointers, never a secret:

```json
{
  "version": 1,
  "node_group": "analytics",
  "extensions": { "repository": "platform", "sources": ["core", "community"] },
  "catalog": {
    "type": "postgres", "extension": "postgres_scanner",
    "path": "", "secret": "policy_catalog", "schema": "acl"
  }
}
```

- `node_group` is optional.
- `extensions` (spec 056) names the platform's repository - `platform`, the only one a node accepts - and the sources
  the profile and the catalog may take extensions from. A document without it, or naming a `repository` of its own
  (spec 055's), is refused.
- `catalog.secret` names a secret in tresor that carries the whole login: host, port, dbname, user and password.
- `catalog.extensions` (optional, spec 055) lists what reads the catalog, in order, each installed and loaded before it
  is attached - the profile is in that catalog, so the document alone can say it. A catalog may need several: mssql
  with Entra's `azure` secrets is

  ```json
  "extensions": [{"name": "azure", "repository": "core"},
                 {"name": "mssql", "repository": "community", "version": "v0.3.0"}]
  ```

  `repository` is the extension's source, one of `extensions.sources`; without one it is duckdb's own. `version` is
  optional: what the orchestrator is asked to fetch. The node installs and loads each `FROM platform`, with no
  VERSION - the set holds one build of it.
- Without a list, the catalog's scanner (`catalog.extension`, or the secret's type in a version 2 document) comes from
  duckdb's own source: `community` for `mssql`, `core` for the other scanners (spec 054), which the platform must list.

## What the node does, in order

1. **Hardening.** The set is the one extension directory, and the repository `platform` is created from the discovery
   folder - the start script did both before httpfs loaded; the node sets them again, so a build that links httpfs and
   `hugr_node` runs the same. Autoinstall and autoload off. No secret is kept on the node's disk:
   duckdb's local file storage is given a directory that cannot exist, so it holds nothing and refuses every write,
   while persistent secrets go to the secrets service (native users, `CREATE SECRET … IN`). tresor's requests
   go through duckdb's HTTP client, so they trust `HUGR_CA_FILE`. The load report is served
   (`acl_metrics_endpoint`): the Flight Handshake `node-load` and the quack listener's `/metrics` answer only a bearer
   whose roles hold `observe`. The console reads a node's report there, and that opens no session. With an
   orchestrator, acl reads the policy catalog only when it is told of a write (`acl_policy_notices`, see
   [Policy writes](#policy-writes)); a node without one keeps acl's poll.
2. **tresor.** It logs in with the node's identity and attaches the service, acting for sessions.
3. **The bootstrap document** from the control plane. With an orchestrator, a `503` is its word to wait - another
   pod prepares the catalog (hugr-platform spec 026) - so the node asks again after its `Retry-After`, up to 10
   minutes, not ready meanwhile, and logs the orchestrator's sentence (spec 059).
5. **The policy catalog.** The node installs and loads the catalog's extensions `FROM platform` (with an orchestrator,
   each ensured in the store first), attaches the catalog with the secret from tresor, and opens the policy.
6. **The cluster profile**: settings, extensions (each ensured first with an orchestrator, then `FROM platform`),
   sources, in the profile's order.
7. **Lock.** No SET, RESET or new repository from here on: the set and the repository stay what step 1 made them.
   The lock leaves only a client's own session settings (spec 048), and what a session script sets and a client cannot:
   a session's `operator_memory_limit` (spec 061) and how its reads share the pool, `acl_read_buffers_per_thread`,
   `acl_read_free_percent`, `acl_read_max_percent` and `acl_read_warmup` (specs 076, 077), with `acl_operator_memory_limit` and
   `acl_flight_batch_bytes` (spec 079).
8. **Serve.** The doors open last, so a TCP probe on the Flight port is the readiness probe.

The first failing step stops the bootstrap. The error names the step, no port opens, and the process exits non-zero.

A source of the profile that does not attach is the exception (spec 072): the node serves without it. The log says `step
6 profile: source <alias> not attached (<class>) - retried by the tick`, and the heartbeat lists it as pending, class
`error`. The tick tries it again after 10 s, doubling, at most 5 minutes. A statement that reads it attaches it too, or
is refused with `acl: a source this statement reads could not be attached (<class>)`. A source that `DEPENDS ON` it waits
with it, and the scripts after it run once it attaches.

- **A server that does not answer.** The start script sets `PGCONNECT_TIMEOUT` to 10 seconds, unless the pod's
  environment has it. A `connect_timeout` in the source's own secret or connection string wins.
- **A node that was killed** leaves its connections open at a PostgreSQL server until the server notices, two hours by
  default, and with them the locks of a transaction it was in.
  - For the policy catalog the node asks for less itself (spec 073): its sessions there carry `tcp_keepalives_idle=10`,
    `tcp_keepalives_interval=5` and `tcp_keepalives_count=3`, so the server ends them within about 25 seconds. A
    `path` with `options` of its own, or written as a URI, is attached as written: give it the three. PgBouncer in
    between needs `options` in its `ignore_startup_parameters`, and the three on its own connections to the server.
  - A source's server is its administrator's. Give one that nodes read or write, a DuckLake's metadata above all, the
    same three settings, and a `max_connections` for all the group's nodes: each source keeps a pool of its own on
    every node (`pg_pool_max_connections`).
- **The pool of the policy catalog.** postgres_scanner keeps 1.5 connections a CPU for each attached catalog, at least
  4: six on a node of 4 CPUs. Reads of the policy over that open a connection each and close it after: under a burst a
  read then takes tens of milliseconds instead of a few. How many it needs is the group's load: a script of the
  resource group (`docs/cluster.md`) gives the policy's catalog alone, on that group's nodes, a larger pool:

  ```sql
  ACL CLUSTER ADD SCRIPT policy_pool BEFORE SOURCES
      AS 'FROM postgres_configure_pool(catalog_name=''hugr_policy'', max_connections=24)'
      ON ERROR CONTINUE IN GROUP users;
  ```

  - `SET GLOBAL pg_pool_max_connections` is not the way: every PostgreSQL source attached after it gets that pool too.
  - The server's `max_connections` has to hold the pools of all the nodes, and of the platform's other services on it.
  - A catalog in SQL Server has 64 (`mssql_connection_limit`), fixed when it is attached: before any script runs, so a
    script does not change it.

`hugr_node_bootstrap_plan('<document>')` shows the statements a document would run, and `hugr_node_profile_statements()`
shows the ones that apply this node's profile - both run nothing.

## In an orchestrated cluster

With `HUGR_ORCHESTRATOR` set, the node asks the orchestrator first (spec 010; the orchestrator is
hugr-platform's operator).

| variable | what |
| --- | --- |
| `HUGR_ORCHESTRATOR` | the operator's https base URL (no userinfo) |
| `HUGR_ORCHESTRATOR_TOKEN_FILE` | a projected service-account token with the audience `hugr-platform`: the entry, the heartbeat and the policy notices |
| `HUGR_IDENTITY_ASSERTION_FILE` | a second projected token, with the IdP's federation audience: the login to tresor |
| `HUGR_POD_MEMORY`, `HUGR_POD_CPU` | the container's memory limit and CPU request, through the Downward API (`limits.memory`, `requests.cpu`, divisor 1) |
| `HUGR_POD_THREADS` | optional (spec 060): the size's thread count, 1 to 1024 - the engine's threads apart from its cores; without it the CPU decides |
| `HUGR_TEMP_DIRECTORY`, `HUGR_TEMP_SIZE` | the spill volume's mount and its size (bytes, `600GiB` or `600Gi`) |

`HUGR_TRESOR`, `HUGR_TRESOR_SESSION_AUDIENCE`, `HUGR_IDENTITY_ISSUER`, `HUGR_IDENTITY_CLIENT_ID`,
`HUGR_IDENTITY_SCOPE` and `HUGR_CONTROL_PLANE` are refused then: the orchestrator's document names them (the audience
as `tresor.session_audience`). `HUGR_POD_*` and `HUGR_TEMP_*` work without an orchestrator too.

- **The document** (version 2) comes from `GET <HUGR_ORCHESTRATOR>/v1/bootstrap` with the first token as the bearer. It
  names the group, the node's label, tresor and the node's identity in the IdP, the platform's extension sources, the
  catalog's secret and the heartbeat's interval. The catalog's type is the secret's own type, read from tresor before
  anything is attached.
- **The store** (spec 056). Before it installs an extension its catalog or its profile names, or one a
  `CLUSTER INSTALL | UPDATE EXTENSION` names, the node asks the orchestrator to ensure it in the store:
  `POST <HUGR_ORCHESTRATOR>/v1/extensions` with the first token, waiting up to `HUGR_ENSURE_TIMEOUT` (a 503 is tried
  again). A refusal stops the step, or the statement, in the orchestrator's words. Without an orchestrator nothing is
  asked, and an extension the set lacks fails as missing.
- **The node's name.** The node sets `acl_node_group` and `acl_node_label` from the document. Its sessions carry the
  label, so a front routes by it.
- **The first policy** (spec 015). A platform installed from nothing has an empty catalog: no token verifies, and a
  node whose group the policy lacks refuses everyone. The document may carry the platform's first policy, as names,
  never SQL:

  ```json
  "first_policy": {
    "issuer": {"name": "corp", "url": "https://login.example/t/v2.0", "audiences": ["api://hugr"],
               "roles_claim": "roles"},
    "clients": [{"name": "console", "client_id": "<the console's application id>"},
                {"name": "desktop", "client_id": "<a desktop application's id>", "flows": ["authcode", "device"]}],
    "administrators": "hugr-admins",
    "resource_groups": [{"name": "etl", "default": true}, {"name": "bi"}],
    "cluster_issuer": {"name": "cluster", "url": "https://kubernetes.default.svc.cluster.local", "private": true,
                       "audiences": ["api://hugr"]},
    "services": [{"name": "mcp", "namespace": "agents", "service_account": "mcp-server",
                  "act_for": ["analysts", "engineers"], "group": "bi"}]
  }
  ```

  - A database that holds no schema yet is opened with `acl_use_db`'s `init`, which creates it (and never migrates) -
    only by the node whose document says `"catalog": {"initialize": true}`, and only that node writes the first
    policy (spec 059). The orchestrator names one such node per platform (hugr-platform spec 026), so nodes that
    start together never race acl's DDL. Any other node on an empty catalog stops at step 5: "the catalog has no
    schema and this node was not told to initialize it". A document that says both `initialize` and `migrate` is
    refused.
  - It writes the policy only while the catalog lists no role mapping and no issuer but this one. The policy: the
    issuer; a client per application, accepting only that application's tokens (`AZP`) - and a client with `flows`
    (`authcode`, `device`, `password`) also carries its id and flows (`CLIENT ID … FLOWS …`), which the doors advertise,
    so DBeaver and the JDBC driver sign in by it with nothing but host and port (spec 063); the role `platform_admin` with
    `cluster`, `policy` and `passthrough`, mapped from the `administrators` value of the roles claim for each client;
    each resource group (one default), bound to `platform_admin`.
  - The mappings are written last, so a start that stopped part-way is completed by the next one, and a catalog that
    has its policy is never written again.
  - The services next to the platform (spec 065, both fields optional): `cluster_issuer` is the cluster's ServiceAccount
    issuer - `private` when only the API server has its keys, which the node then reads with its own mounted token
    (`KUBERNETES`, duckdb-acl spec 225). Each of `services` (at most 16) gets a role of its name with no grants, the
    right to act for the users of `act_for` (duckdb-acl spec 223; a role of these the catalog lacks is created, with no
    grants), its resource group, and a client that accepts that ServiceAccount's tokens and no other's.
  - Every other field is required, nothing is named twice, and the node's own group must be among the resource groups.
  - `platform_admin` holds `passthrough`: it hands out administration and has `ACL NATIVE`, the break-glass door. Give
    the administrators' claim value to few.
- **The engine follows the pod.**
  - The defaults: `memory_limit` at 90% of the pod's memory less 2.5 GiB for what a node holds outside duckdb's pool -
    at most 80% of the pod, at least half of it (spec 075) -, `threads` at `HUGR_POD_THREADS` or else its CPU,
    `max_temp_directory_size` at 90% of the spill volume.
  - A profile item for one of them wins, but is cut to a ceiling: 90% of the memory, the same threads, 90% of the
    volume. A value that is no amount (`-1`, `none`, `95%`) is cut to the ceiling too.
  - This keeps a node from being OOM-killed, or evicted because its spill filled the node's disk.
  - Threads are not cores (spec 060). A node mostly waits on its sources, so a size may give it more threads than its
    CPU request, for example four on a quarter of a core. Its memory is still bounded by `memory_limit`.
- **The tick.** Every heartbeat interval, and every 15 s without an orchestrator, the node:
  - applies the profile's hot items it does not have yet: a new source, a new extension;
  - detaches a source it took from the profile that the profile no longer has;
  - reports what needs a restart or a drain: a setting that differs or was reset, an extension at another version or
    removed, a re-pointed source (to the same type too);
  - drains itself when its resource group is gone from the policy, and resumes when it is back;
  - leaves its report for the heartbeat: the node's versions, the profile version it has applied, what is pending and its
    drift.

  The heartbeat goes out every interval on a thread of its own, with the last finished tick's report and the load of the
  moment. A tick held by a slow source does not hold it back (spec 081). A tick of 10 s or more is logged with its time.

  A source attached by hand (`ACL NATIVE`) is never detached: it shows as drift.

### Policy writes

A node learns of another node's policy write from the orchestrator (spec 057; hugr-platform spec 023), not by reading
the catalog every second. A notice is a version, nothing else: acl reads what changed from the catalog's log and drops
only that (duckdb-acl spec 213).

- **This node's writes.** When a write commits, acl hands the agent the version it made, and the agent reports it:
  `POST <HUGR_ORCHESTRATOR>/v1/policy-written` with `{"version": N}` and the first token. The write never waits for
  the report: versions made while a report is on its way go in the next one, and a report the orchestrator does not
  take is sent again, with the newest version, after a backoff (1 s, doubling, at most 10 s).
- **The others' writes.** The agent keeps a long poll open: `GET <HUGR_ORCHESTRATOR>/v1/policy-notices?after=<seq>`.
  Each notice goes to acl, and the node's next statement reads the catalog - at most once per
  `acl_version_check_interval` (1 s), so the writes told within it apply together.
- **A notice that was lost.** A poll that the orchestrator held with no notice (its 25 s) still tells acl that
  something may have changed, so the next statement reads the catalog's version. A write whose notice never arrived
  (its node stopped before reporting it) is read within that hold, not at the next write somewhere.
- **When the orchestrator cannot be reached** (no answer, a refusal, a poll past its 30 s timeout), the node reads the
  catalog every `acl_version_check_interval`, as acl's poll would, until the orchestrator answers again. It never
  keeps an old grant because the orchestrator is down. The log says `policy notices: the orchestrator cannot be
  reached` once, and `answers again` when it does. A poll that hangs is known only at its timeout: until then the node
  cannot tell it from the orchestrator holding it.
- Without an orchestrator, acl polls the catalog as before.

## Stopping

On SIGTERM the node stops seating new sessions and waits until the sessions end or `HUGR_DRAIN_DEADLINE` passes. Then
it ends the rest, stops the doors and exits 0. Keep the pod's `terminationGracePeriodSeconds` above the deadline. A
second SIGTERM skips the wait. With an orchestrator the node stops listening for policy notices after the doors: the
sessions it drains are still told of the platform's writes, and the open poll ends within the orchestrator's 25 s, so
keep the grace 30 s above the deadline (hugr-platform does).

## What a profile may not change

The bootstrap sets the node's trust settings, and no cluster-profile item may change them. These are
`ca_cert_file`, `tresor_http_client`, `temp_directory`, `acl_policy_notices`, the autoinstall settings and the extension
repository settings, together with the hardening list in [Node groups and the cluster profile](cluster.md).
