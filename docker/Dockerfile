# The platform node's image (spec 055): duckdb's own CLI, as duckdb's release publishes it, and the start script -
# nothing else. No extension, no key, no secret: httpfs, hugr_node and every other extension come from the node's
# extension set, a read-only folder the pod mounts, through the one repository it trusts, `platform`, whose key a
# second folder names (spec 056: hugr-platform 021's store, or scripts/extension_store.py); the trust settings come
# from the start and the bootstrap (specs 006, 053, 056). A new hugr_node or httpfs is a new set and a restart - never a
# new image.
#
#   docker build -f docker/Dockerfile --build-arg VERSION=<tag> --build-arg REVISION=<sha> docker
#
# ubuntu:24.04 is the glibc duckdb's linux CLI is built for. tini is PID 1: it forwards SIGTERM, so a node stopped
# during its bootstrap ends at once (its own handler serves only once the doors are open) and one stopped while serving
# drains.
FROM ubuntu:24.04

ARG VERSION=dev
ARG REVISION=unknown
ARG DUCKDB_VERSION=v2.0.1
# duckdb's release assets, by the digests its release lists - a new duckdb is a new pair here
ARG DUCKDB_CLI_SHA256_AMD64=b676268be4d39e4e41a904442c9796c9914e645cc085c7505f048f2c992b5eca
ARG DUCKDB_CLI_SHA256_ARM64=84e37891fcc45c887e30220f51a4914995cd8174139e87f8efd311ac83c956a7
ARG TARGETARCH
LABEL org.opencontainers.image.title="hugr-node" \
      org.opencontainers.image.description="The hugr platform node: duckdb's CLI, hugr_node from the node's extension set" \
      org.opencontainers.image.source="https://github.com/hugr-lab/hugr-node" \
      org.opencontainers.image.licenses="BUSL-1.1" \
      org.opencontainers.image.version="${VERSION}" \
      org.opencontainers.image.revision="${REVISION}" \
      dev.hugr.duckdb.version="${DUCKDB_VERSION}"

RUN apt-get update \
    && apt-get install -y --no-install-recommends ca-certificates tini curl \
    && arch="${TARGETARCH:-$(dpkg --print-architecture)}" \
    && case "$arch" in \
         amd64) sum="$DUCKDB_CLI_SHA256_AMD64" ;; \
         arm64) sum="$DUCKDB_CLI_SHA256_ARM64" ;; \
         *) echo "no duckdb CLI for $arch" >&2; exit 1 ;; \
       esac \
    && curl -fsSL -o /tmp/duckdb.tar.gz \
         "https://github.com/duckdb/duckdb/releases/download/${DUCKDB_VERSION}/duckdb-cli-linux-${arch}.tar.gz" \
    && echo "$sum  /tmp/duckdb.tar.gz" | sha256sum -c - \
    && tar xzf /tmp/duckdb.tar.gz -C /usr/local/bin duckdb \
    && rm /tmp/duckdb.tar.gz \
    && apt-get purge -y curl && apt-get autoremove -y \
    && rm -rf /var/lib/apt/lists/* \
    && useradd --system --uid 10001 --user-group --home-dir /var/lib/hugr-node --create-home --shell /usr/sbin/nologin hugr-node

COPY --chmod=0755 hugr-node-start /usr/local/bin/hugr-node-start

# HOME holds duckdb's repository record: the pod's emptyDir. The set is mounted at /var/lib/hugr-node/extensions and its
# discovery folder at /var/lib/hugr-node/repository (HUGR_EXTENSIONS_DIR, HUGR_REPOSITORY_DIR name others).
ENV HOME=/var/lib/hugr-node
WORKDIR /var/lib/hugr-node
USER 10001:10001

ENTRYPOINT ["/usr/bin/tini", "--", "/usr/local/bin/hugr-node-start"]
