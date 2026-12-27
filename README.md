# hugr-node

The hugr platform's part of a node, on top of [duckdb-acl](https://github.com/hugr-lab/duckdb-acl):

- the **cluster profile** - the shared part of every node's bootstrap (extensions, sources, settings), kept in the
  policy catalog as desired state (`ACL CLUSTER …`);
- **node groups** - a resource group as a set of nodes, and placement of principals onto them;
- **drift** - what a node carries against its profile;
- the **`cluster`** admin bundle; a hugr_node node is a cluster node by construction (a cluster may be one node) and
  keeps secrets only in its secrets service - tresor, built in;
- **the node process** - duckdb's own CLI loads httpfs and `hugr_node` from the node's extension set, a read-only
  mount, through the one repository it trusts, `platform` (specs 055, 056), and `PRAGMA hugr_node_run` bootstraps the
  node from its pod's environment and the control plane, applies the profile, serves and stops on SIGTERM; no key or
  secret in the image, env or profile (spec 006, [docs/node.md](docs/node.md));
- **the extension store** - every extension a node loads is the set's, re-signed with the platform's key; the node
  fetches nothing, and asks the orchestrator to ensure what its catalog, its profile or a `CLUSTER INSTALL` names
  (spec 056, hugr-platform spec 021; `scripts/extension_store.py` assembles a set without the platform);
- **the release** - a tag `v*` publishes the image `ghcr.io/hugr-lab/hugr-node:<tag>` (linux amd64 and arm64) after
  the bootstrap e2e has passed on it, and the `hugr_node` loadable as the release's asset, for a node's extension set
  (specs 008, 054, 056);
- **OpenTelemetry** - acl_otel built in (spec 005): the audit, metrics, spans and lineage of acl and tresor exported
  over OTLP and OpenLineage, nothing until an endpoint is set; the destination is one for the whole cluster (a cluster
  profile item, never a group's);
- **the node in an orchestrated cluster** - with `HUGR_ORCHESTRATOR` the node enters through hugr-platform's operator
  with its pod's own token, sizes its engine from the pod, and ticks: the profile's hot items applied on every node,
  restart and drain items reported pending, a self-drain when its resource group is gone, and the heartbeat
  (spec 010, [docs/node.md](docs/node.md));
- **the first policy** - a platform installed from nothing: the first node on a catalog nobody administers writes the
  IdP, the console's client, `platform_admin` and the resource groups its bootstrap document names (spec 015,
  [docs/node.md](docs/node.md)).

duckdb-acl is the open node's access control (MIT), tresor its client of the secrets service (MIT), acl-otel its
OpenTelemetry export (BUSL). This repository builds one extension, `hugr_node`, from the three and its own part, which plugs into acl through the registration points
of duckdb-acl's spec 126 (design: duckdb-acl `design/080`). A platform node loads `hugr_node` instead of `acl`, `tresor`
and `acl_otel`, never beside them. Distributed for Linux amd64 and arm64 only (spec 002); it builds anywhere duckdb-acl
does, for development.

> **Status: in progress** - the code moved here from duckdb-acl with its history (spec 001; duckdb-acl spec 127).

**User docs** are read on the platform's documentation site, https://hugr-lab.github.io/hugr-platform/, in its section
"The node". The site takes this repository's `docs/` at the release the platform's chart pins, so `docs/` is still
where a change to the node documents itself (hugr-platform spec 029).

## Build

```sh
git submodule update --init
git -C duckdb-acl submodule update --init third_party/quack duckdb-ext-common third_party/tsql
git -C duckdb-acl/third_party/tsql submodule update --init third_party/mssql-extension
git -C tresor submodule update --init duckdb-ext-common
git -C acl-otel submodule update --init duckdb-ext-common
make vcpkg-setup                    # once (or VCPKG_TOOLCHAIN_PATH=<an existing vcpkg>/scripts/buildsystems/vcpkg.cmake)
GEN=ninja make                      # the hugr_node extension (acl, tresor and acl_otel built in) and its test binary
HUGR_NODE_DEV=1 GEN=ninja make      # + json, autocomplete and httpfs linked in: the CLI acl-clients' dev node runs
                                    #   (ACL_CLUSTER=1 dev/node.sh - an IdP's discovery is read through httpfs; spec 004)
build/release/test/unittest 'test/sql/*'
make test-cpp
make test-e2e                       # tresor inside the cluster (docker, go), acl_otel's export (python), the bootstrap
                                    #   (docker, go; HUGR_NODE_E2E=1 GEN=ninja make first, for its postgres_scanner)
```

vcpkg is part of every build: the built-in acl's Flight door takes Arrow from it, the built-in tresor OpenSSL, the
built-in acl_otel the OpenTelemetry SDK (its gRPC is the Flight door's), the linked azure extension the Azure SDK.
httpfs and azure are linked into the build's own CLI, for the tests and development (spec 006); the node's image is
duckdb's own CLI, which loads them from repositories (spec 055). duckdb-acl, tresor and acl-otel must carry the
same duckdb-ext-common (tresor's and acl-otel's configure refuse otherwise).

## Contributing

See [CONTRIBUTING.md](CONTRIBUTING.md): issues first for larger changes, and a signed CLA before a first merge.

## License

Business Source License 1.1 - see [LICENSE](LICENSE). Production use is permitted except as a hosted or managed
service offered to third parties; each version becomes Apache-2.0 four years after its release. The parameters
(Additional Use Grant, Change Date, Change License) are the licensor's and may be revised before the first release.
