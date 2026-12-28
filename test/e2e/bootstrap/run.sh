#!/usr/bin/env bash
# A node bootstraps itself (spec 006): `duckdb -c "PRAGMA hugr_node_run"` with nothing but its environment. Around it:
# Keycloak (the node's identity - the realm's keynode client, private_key_jwt: the dev flow, as there is no Kubernetes
# here), tresor-server (the catalog's Postgres login and the control plane's token, static secrets - it and Keycloak
# over plain http on loopback, HUGR_TRESOR_INSECURE_HTTP: a Go service on macOS cannot be made to trust a test CA), a
# Postgres holding the policy catalog and its cluster profile, the node's extension store (spec 056: a read-only set and
# its discovery folder, assembled by scripts/extension_store.py with a key made for the run - duckdb's postgres_scanner
# in it, and the release's own extensions with ASSETS_DIR) and a fake control plane over https serving the bootstrap
# document - every https server behind a CA made for this run. Checked:
#   1. the node fetches the bootstrap document with the control plane's token from tresor;
#   2. it installs postgres_scanner FROM platform - a no-op on the set's file - and every extension it loaded from a file
#      is in the set, signed with the run's key (unsigned extensions off); a profile item the set lacks, with no
#      orchestrator to ask, fails the start as missing;
#   3. it attaches the policy catalog with the secret from tresor;
#   4. it applies the cluster profile (a setting, a source) and reports the profile's version;
#   5. it serves Flight;
#   6. on SIGTERM it drains, stops and exits 0;
#   7. a broken step (a secret the service does not have) stops the bootstrap with the step named, and no port opens.
# Then the orchestrated entry (spec 010): a fake orchestrator over https answers a document v2 to each node's token
# and records their heartbeats and their ensures (spec 056), and two nodes run on the one catalog:
#   8. both enter through the orchestrator, log in to tresor with the document's identity, take the catalog's type from
#      its secret, ask the orchestrator to ensure its scanner from core before installing it, and serve;
#   9. the engine's defaults follow HUGR_POD_*, and a profile memory_limit and threads above the pod are cut - drift,
#      not pending; node b's size gives it four threads on one core (HUGR_POD_THREADS, spec 060), so its threads stay;
#  10. a hot ATTACH written on the catalog is in effect on both within a tick, reported applied at the new version;
#      re-pointed to the same type it is pending a drain on both, and dropped it is detached by both;
#  11. a hot item failing on a node (a file the other holds) is listed there with its error's class, its version not
#      recorded, the rest of the write applied;
#  11b. a group's source set (spec 035): SET SOURCES leaves a source out - both detach it; RESET brings it back;
#  12. a restart-class item (SET ... IN GROUP) is reported by both as needs_restart, with the item pending; withdrawn
#      before it ran it waits no more, while a setting the nodes took at their bootstrap and the profile dropped does;
#  13. a dropped resource group drains both by themselves, and recreating it resumes them;
#  14. the heartbeat's node_id is the document's label, and the load report carries it as acl_node_label;
#  14b. the orchestrator's scale-down (its heartbeat answer) drains one node, and its end resumes it (spec 045).
#  14c. both nodes listen for the platform's policy notices, the orchestrator answering (spec 057).
# Then the first policy (spec 015), on a catalog schema nobody wrote yet:
#  15. the first node writes it (an issuer, the console's client, platform_admin, the resource groups) and serves;
#  16. the second node finds it and writes nothing;
#  17. a token of the administrators' claim from the console's client is the platform's administrator (cluster,
#      policy, passthrough); the same token from another application is refused.
#  17b. a lazy source (spec 035 stage 2), written on the first node over Flight by the administrator: neither node
#      attaches it (the second's bootstrap skips it), the first attaches it for a policy write and for a read,
#      detaches it after its idle minute, and a read attaches it again (needs python's adbc_driver_flightsql);
#  17d. a granted source set (spec 071): both nodes let go a source no role is granted, read a new grant's at once,
#      keep it, and let it go after the revoke (needs python's adbc_driver_flightsql);
#  17e. SQL Server's clients (spec 078): a driver without a token is told where to get one, and signs in with it once its
#      role has the TDS door - not before (needs python's adbc_driver_flightsql);
#  17c. spec 056's cluster rules over Flight: an install names its source, one of the platform's; the orchestrator's
#      refusal comes back in its words; an install it ensures is written and loaded FROM platform; the store's views
#      read the orchestrator (needs python's adbc_driver_flightsql).
# Then an upgrade's catalog migration (spec 017), on the first catalog stamped one schema version back:
#  18. a node not told to migrate stops at step 5 with acl's "migrate it first", and opens no port;
#  19. a node told (the document's catalog.migrate) migrates it, serves, and its heartbeat carries its DuckDB release,
#      its platform and the catalog's state at its build's version.
# Needs docker, go, python3, curl, openssl and the hugr_node build (GEN=ninja make); duckdb's postgres_scanner is
# fetched from extensions.duckdb.org (spec 054). A missing tool or build is a SKIP (exit 0) on a developer's machine; CI asserts the
# run happened.
#
#   test/e2e/bootstrap/run.sh   # TRESOR_SERVER_DIR = a checkout to build; otherwise its main is cloned
#
# The release (spec 008) runs it on what it is about to publish: NODE_IMAGE=<image> starts the node as that image's
# container (docker run --network host, its own user, tini as PID 1 - Linux only, the run's folders mounted at their
# own paths: each .info names the discovery folder's), and ASSETS_DIR=<release assets> puts every extension of the
# release into the set; the catalog's extension still comes from duckdb's core (spec 054).
#
# spec 056: NODE_CLI=<duckdb's own CLI> starts the node as the image does - the start script on that CLI, httpfs and
# hugr_node loaded FROM platform out of the set (the build's hugr_node, or the release's with ASSETS_DIR, and duckdb's
# own httpfs, re-signed with the run's key); and the start's refusals - a missing folder, spec 055's variables, a set
# without hugr_node, a discovery document naming another key. NODE_IMAGE starts the image on the same set.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"
DUCKDB="${DUCKDB:-$ROOT/build/release/duckdb}"
NODE_IMAGE="${NODE_IMAGE:-}"
NODE_CLI="${NODE_CLI:-}"
ASSETS_DIR="${ASSETS_DIR:-}"
# spec 054: the release builds no third-party extension - the node installs the catalog's postgres_scanner from duckdb's
# core repository; the operator's own CLI here loads duckdb's build of it too (PGEXT names another)
SEED=()
if [ -n "$ASSETS_DIR" ]; then
	SEED=("$ASSETS_DIR"/*.duckdb_extension)
fi
PGEXT="${PGEXT:-}"
KC_PORT="${KEYCLOAK_PORT:-18680}"
TS_PORT="${TRESOR_SERVER_PORT:-18643}"
CP_PORT="${CONTROL_PLANE_PORT:-18745}"
ORCH_PORT="${ORCHESTRATOR_PORT:-18746}"
IDP_PORT="${IDP_PORT:-18747}"
FLIGHT_A_PORT="${FLIGHT_A_PORT:-18311}"
FLIGHT_B_PORT="${FLIGHT_B_PORT:-18312}"
TDS_A_PORT="${TDS_A_PORT:-18313}"
TDS_B_PORT="${TDS_B_PORT:-18314}"
PG_PORT="${POSTGRES_PORT:-18546}"
FLIGHT_PORT="${FLIGHT_PORT:-18310}"
ISSUER="http://127.0.0.1:$KC_PORT/realms/tresor"
TS_HOST="127.0.0.1:$TS_PORT"

skip() {
	echo "SKIP: $*"
	exit 0
}
fail() {
	echo "FAIL: $*" >&2
	exit 1
}
redact() { sed -E -e 's/eyJ[A-Za-z0-9._-]*/<token>/g'; }

for tool in docker go python3 curl openssl; do command -v "$tool" >/dev/null || skip "$tool not found"; done
docker info >/dev/null 2>&1 || skip "docker is not running"
[ -x "$DUCKDB" ] || skip "no hugr_node build at $DUCKDB (GEN=ninja make)"
if [ -n "$NODE_IMAGE" ]; then
	docker image inspect "$NODE_IMAGE" >/dev/null 2>&1 || fail "no image $NODE_IMAGE"
fi
if [ -n "$NODE_CLI" ]; then
	[ -x "$NODE_CLI" ] || fail "no duckdb CLI at $NODE_CLI (NODE_CLI)"
fi
[ -f "$ROOT/tresor/server/docker-compose.yml" ] || skip "no tresor submodule (git submodule update --init tresor)"
for port in "$TS_PORT" "$CP_PORT" "$PG_PORT" "$FLIGHT_PORT" "$ORCH_PORT" "$IDP_PORT" "$FLIGHT_A_PORT" \
	"$FLIGHT_B_PORT" "$TDS_A_PORT" "$TDS_B_PORT"; do
	if (exec 3<>"/dev/tcp/127.0.0.1/$port") 2>/dev/null; then fail "127.0.0.1:$port is taken"; fi
done

TMP="$(mktemp -d)"
COMPOSE=(docker compose -p hugr-node-bootstrap-kc -f "$ROOT/tresor/server/docker-compose.yml")
PG_CONTAINER="hugr-node-bootstrap-pg"
cleanup() {
	for pid in "${NODE_PID:-}" "${NODE_A_PID:-}" "${NODE_B_PID:-}" "${SERVER_PID:-}" "${CP_PID:-}" "${ORCH_PID:-}" \
		"${IDP_PID:-}"; do
		[ -n "$pid" ] && kill "$pid" 2>/dev/null || true
	done
	docker rm -f "$PG_CONTAINER" >/dev/null 2>&1 || true
	for container in "${NODE_CONTAINER:-}" "${NODE_A_CONTAINER:-}" "${NODE_B_CONTAINER:-}"; do
		[ -z "$container" ] || docker rm -f "$container" >/dev/null 2>&1 || true
	done
	[ "${KEEP_KEYCLOAK:-0}" = 1 ] || "${COMPOSE[@]}" down >/dev/null 2>&1 || true
	chmod -R u+w "$TMP" 2>/dev/null || true # the set is read-only
	rm -rf "$TMP"
}
trap cleanup EXIT

echo "a node bootstraps itself e2e (hugr-node spec 006)"

# --- a CA made for this run, one server certificate for every https server here --------------------------------------
openssl req -x509 -newkey rsa:2048 -nodes -keyout "$TMP/ca.key" -out "$TMP/ca.pem" -days 1 -subj /CN=e2e-ca 2>/dev/null
openssl req -newkey rsa:2048 -nodes -keyout "$TMP/tls.key" -out "$TMP/tls.csr" -subj /CN=localhost 2>/dev/null
printf 'subjectAltName=DNS:localhost,IP:127.0.0.1\n' >"$TMP/san.cnf"
openssl x509 -req -in "$TMP/tls.csr" -CA "$TMP/ca.pem" -CAkey "$TMP/ca.key" -CAcreateserial -out "$TMP/tls.crt" \
	-days 1 -extfile "$TMP/san.cnf" 2>/dev/null
# the node's HUGR_CA_FILE replaces the system roots (docs/node.md), and the node reaches duckdb's core too: this run's CA
# and the system's roots (macOS refuses extensions.duckdb.org under the run's CA alone)
cat "$TMP/ca.pem" >"$TMP/ca-bundle.pem"
for roots in /etc/ssl/certs/ca-certificates.crt /etc/ssl/cert.pem; do
	if [ -f "$roots" ]; then
		cat "$roots" >>"$TMP/ca-bundle.pem"
		break
	fi
done

# --- Keycloak, and the node's key registered on its keynode client -------------------------------------------------
echo "  Keycloak on 127.0.0.1:$KC_PORT"
KEYCLOAK_PORT="$KC_PORT" "${COMPOSE[@]}" up -d >/dev/null 2>&1 || fail "Keycloak did not start"
for _ in $(seq 120); do curl -sf "$ISSUER/.well-known/openid-configuration" >/dev/null && break; sleep 2; done
curl -sf "$ISSUER/.well-known/openid-configuration" >/dev/null || fail "Keycloak did not come up"
kc_admin="$(curl -sf -d grant_type=password -d client_id=admin-cli -d username=admin -d password=admin \
	"http://127.0.0.1:$KC_PORT/realms/master/protocol/openid-connect/token" |
	python3 -c 'import json,sys; print(json.load(sys.stdin)["access_token"])')"
openssl genpkey -algorithm RSA -pkeyopt rsa_keygen_bits:2048 -out "$TMP/node-key.pem" 2>/dev/null
chmod 600 "$TMP/node-key.pem"
openssl req -x509 -new -key "$TMP/node-key.pem" -subj /CN=keynode -days 1 -out "$TMP/node-key.crt" 2>/dev/null
node_cert="$(openssl x509 -in "$TMP/node-key.crt" -outform der | base64 | tr -d '\n')"
admin_api="http://127.0.0.1:$KC_PORT/admin/realms/tresor/clients"
keynode_uuid="$(curl -sf -H "Authorization: Bearer $kc_admin" "$admin_api?clientId=keynode" |
	python3 -c 'import json,sys; print(json.load(sys.stdin)[0]["id"])')"
curl -sf -o /dev/null -X PUT -H "Authorization: Bearer $kc_admin" -H 'Content-Type: application/json' \
	"$admin_api/$keynode_uuid" \
	-d '{"clientId":"keynode","clientAuthenticatorType":"client-jwt","attributes":{"jwt.credential.certificate":"'"$node_cert"'","use.jwks.url":"false"}}' ||
	fail "the node's key could not be registered on Keycloak"

# --- tresor-server on loopback http (see above): the operator (etl) admin, the node (keynode) an actor -----------------
if [ -n "${TRESOR_SERVER_DIR:-}" ]; then
	server_src="$(cd "$TRESOR_SERVER_DIR" && pwd)"
else
	git clone -q --depth 1 https://github.com/hugr-lab/tresor-server "$TMP/tresor-server" || fail "no tresor-server"
	server_src="$TMP/tresor-server"
fi
(cd "$server_src" && GOWORK=off CGO_ENABLED=0 go build -o "$TMP/bin/tresor-server" ./cmd/tresor-server) ||
	fail "tresor-server did not build"
cat >"$TMP/server.yaml" <<EOF
listen: $TS_HOST
public_url: http://$TS_HOST
state: {kind: memory}
issuers:
  - issuer: $ISSUER
    audience: duckdb-secrets
    client_id: duckdb
    scopes: [openid]
    human_flows: [authorization_code, device_code]
    service_flows: [client_credentials, private_key_jwt]
    roles_claim: realm_access.roles
    service: {claim: client_id}
policy:
  admins: [client:etl]
  actors:
    - {principal: client:keynode, verbs: [use]}
EOF
echo "  tresor-server on http://$TS_HOST"
"$TMP/bin/tresor-server" -config "$TMP/server.yaml" >"$TMP/server.log" 2>&1 &
SERVER_PID=$!
for _ in $(seq 150); do curl -sf "http://$TS_HOST/.well-known/duckdb-secrets" >/dev/null && break; sleep 0.2; done
curl -sf "http://$TS_HOST/.well-known/duckdb-secrets" >/dev/null || {
	cat "$TMP/server.log" >&2
	fail "tresor-server did not come up"
}

# --- Postgres for the policy catalog --------------------------------------------------------------------------------
echo "  Postgres on 127.0.0.1:$PG_PORT"
docker run -d --rm --name "$PG_CONTAINER" -e POSTGRES_PASSWORD=pg-e2e -p "127.0.0.1:$PG_PORT:5432" postgres:16 \
	>/dev/null || fail "Postgres did not start"
for _ in $(seq 60); do docker exec "$PG_CONTAINER" pg_isready -U postgres >/dev/null 2>&1 && break; sleep 1; done
docker exec "$PG_CONTAINER" pg_isready -U postgres >/dev/null 2>&1 || fail "Postgres did not come up"

# --- duckdb's postgres_scanner for this build's version and platform --------------------------------------------------
if [ -z "$PGEXT" ]; then
	read -r ddb_version ddb_platform < <("$DUCKDB" -no-agent -noheader -list -c \
		"SELECT library_version || ' ' || (SELECT platform FROM pragma_platform()) FROM pragma_version()")
	PGEXT="$TMP/postgres_scanner.duckdb_extension"
	curl -sf "https://extensions.duckdb.org/$ddb_version/$ddb_platform/postgres_scanner.duckdb_extension.gz" |
		gunzip >"$PGEXT" && [ -s "$PGEXT" ] ||
		skip "duckdb's postgres_scanner for $ddb_version/$ddb_platform could not be fetched (offline?)"
fi

# --- spec 056: the extension store - a set and its discovery folder, every file re-signed with a key made for the run -
# duckdb's postgres_scanner (the catalog's scanner), and for duckdb's own CLI (NODE_CLI, NODE_IMAGE) hugr_node and
# httpfs; with ASSETS_DIR, every extension of the release. Installed into the set by the build's CLI (the same duckdb
# version and platform), at the folders' own paths, which a node reads them at; the set is then made read-only
read -r ddb_version ddb_platform < <("$DUCKDB" -no-agent -noheader -list -c \
	"SELECT library_version || ' ' || (SELECT platform FROM pragma_platform()) FROM pragma_version()")
STORE="$TMP/store"
SET_FILES="$STORE/extensions/$ddb_version/$ddb_platform/repositories/platform"
store_files=("$PGEXT")
store_flags=()
if [ -n "$NODE_CLI" ] || [ -n "$NODE_IMAGE" ]; then
	boot_node="$ROOT/build/release/extension/hugr_node/hugr_node.duckdb_extension"
	[ -z "$ASSETS_DIR" ] || boot_node="$ASSETS_DIR/hugr_node.duckdb_extension"
	[ -f "$boot_node" ] || fail "no hugr_node loadable at $boot_node for the set"
	store_files+=("$boot_node")
	store_flags+=(--httpfs)
fi
for seed in ${SEED[@]+"${SEED[@]}"}; do
	[ "$(basename "$seed")" = hugr_node.duckdb_extension ] || store_files+=("$seed")
done
openssl genpkey -algorithm RSA -pkeyopt rsa_keygen_bits:2048 -out "$TMP/store-key.pem" 2>/dev/null
python3 "$ROOT/scripts/extension_store.py" "$STORE" "$TMP/store-key.pem" "${store_files[@]}" ${store_flags[@]+"${store_flags[@]}"} \
	--duckdb "$DUCKDB" >"$TMP/store.log" 2>&1 || {
	rm -f "$TMP/store-key.pem"
	cat "$TMP/store.log" >&2
	fail "the extension store was not assembled"
}
rm -f "$TMP/store-key.pem"
sed -n 's/^  \([a-z_0-9]* .*\)$/  set: \1/p' "$TMP/store.log"
chmod -R a-w "$STORE/extensions"
echo "  the set at $STORE/extensions (read-only), its discovery folder at $STORE/repository"

# --- the operator seeds the service and the policy catalog -----------------------------------------------------------
cat >"$TMP/seed.sql" <<EOF
LOAD '$PGEXT';
SET GLOBAL ca_cert_file = '$TMP/ca.pem';
CREATE SECRET etl (TYPE tresor, SCOPE 'tresor:$TS_HOST', FLOW 'client_credentials', CLIENT_ID 'etl', CLIENT_SECRET 'etl-secret', ISSUER '$ISSUER');
SET GLOBAL tresor_http_client = 'duckdb';
ATTACH 'tresor:$TS_HOST' AS owner (INSECURE_HTTP true, SECRET etl);
CREATE PERSISTENT SECRET policy_catalog IN owner (TYPE postgres, HOST '127.0.0.1', PORT '$PG_PORT', DATABASE 'postgres', USER 'postgres', PASSWORD 'pg-e2e');
CREATE PERSISTENT SECRET control_plane IN owner (TYPE http, SCOPE 'https://127.0.0.1:$CP_PORT/', BEARER_TOKEN 'cp-e2e-token');
CALL owner.grant_secret('policy_catalog', 'role:default-roles-tresor', ['use']);
-- spec 010: the reserved name an orchestrated node finds its catalog by - the secret's own type is the catalog's
CREATE PERSISTENT SECRET hugr_policy_catalog IN owner (TYPE postgres, HOST '127.0.0.1', PORT '$PG_PORT', DATABASE 'postgres', USER 'postgres', PASSWORD 'pg-e2e');
CALL owner.grant_secret('hugr_policy_catalog', 'role:default-roles-tresor', ['use']);
CALL owner.grant_secret('control_plane', 'role:default-roles-tresor', ['use']);
ATTACH 'host=127.0.0.1 port=$PG_PORT dbname=postgres user=postgres password=pg-e2e' AS pg (TYPE postgres);
SELECT acl_use_db('pg', 'acl', true);
SET GLOBAL acl_allow_anonymous_admin = true;
-- a thread-count change joins every scheduler worker, so it proves the node does not run on one (spec 006)
ACL ADMIN CLUSTER SET threads = 3;
ACL ADMIN CLUSTER ATTACH ':memory:' AS e2e_src (TYPE duckdb);
-- spec 047: the scripts in their places - the last reads what the one after e2e_src wrote
ACL ADMIN CLUSTER ADD SCRIPT 10_first BEFORE SOURCES AS 'SET GLOBAL preserve_insertion_order = true';
ACL ADMIN CLUSTER ADD SCRIPT 20_after_src AFTER SOURCE e2e_src AS 'CREATE TABLE e2e_src.main.marked AS SELECT getvariable(''acl_node_label'') IS NOT NULL AS labelled';
ACL ADMIN CLUSTER ADD SCRIPT 25_retry AFTER SOURCES AS 'SELECT * FROM e2e_later' ON ERROR RETRY;
ACL ADMIN CLUSTER ADD SCRIPT 30_last AFTER SOURCES AS 'SELECT CASE WHEN (SELECT labelled FROM e2e_src.main.marked) THEN 1 ELSE error(''unlabelled'') END';
-- spec 056: a node serves only when every extension it loaded from a file is the set's, and unsigned ones are off
ACL ADMIN CLUSTER ADD SCRIPT 40_store AFTER SOURCES AS 'SELECT CASE WHEN count(*) FILTER (WHERE starts_with(install_path, ''$STORE/extensions/'')) > 0 AND count(*) FILTER (WHERE install_mode <> ''STATICALLY_LINKED'' AND NOT starts_with(coalesce(install_path, ''''), ''$STORE/extensions/'')) = 0 AND NOT current_setting(''allow_unsigned_extensions'') THEN 1 ELSE error(''an extension loaded from outside the set'') END FROM duckdb_extensions() WHERE loaded' ON ERROR FAIL NODE;
SELECT 'version:' || acl_cluster_version();
EOF
"$DUCKDB" -no-agent -unsigned -bail -csv -noheader <"$TMP/seed.sql" >"$TMP/seed.log" 2>&1 || true
VERSION="$(sed -n 's/^version://p' "$TMP/seed.log")"
[ -n "$VERSION" ] || {
	redact <"$TMP/seed.log" >&2
	fail "the operator could not seed the service and the catalog"
}

# --- the control plane: the bootstrap document, only with the token tresor hands the node -----------------------------
document() { # <secret name>
	cat <<EOF
{"version": 1, "extensions": {"repository": "platform", "sources": ["core"]},
 "catalog": {"type": "postgres", "extension": "postgres_scanner", "path": "", "secret": "$1", "schema": "acl"}}
EOF
}
document policy_catalog >"$TMP/bootstrap.json"
cat >"$TMP/cp.py" <<'PY'
import http.server, ssl, sys
doc_file, cert, key, port = sys.argv[1], sys.argv[2], sys.argv[3], int(sys.argv[4])
class Handler(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        if self.path != "/v1/bootstrap" or self.headers.get("Authorization") != "Bearer cp-e2e-token":
            self.send_response(401); self.send_header("Content-Length", "0"); self.end_headers(); return
        body = open(doc_file, "rb").read()
        self.send_response(200); self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body))); self.end_headers(); self.wfile.write(body)
    def log_message(self, *args): pass
server = http.server.ThreadingHTTPServer(("127.0.0.1", port), Handler)
ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER); ctx.load_cert_chain(cert, key)
server.socket = ctx.wrap_socket(server.socket, server_side=True)
server.serve_forever()
PY
python3 "$TMP/cp.py" "$TMP/bootstrap.json" "$TMP/tls.crt" "$TMP/tls.key" "$CP_PORT" &
CP_PID=$!
for _ in $(seq 50); do curl -s -o /dev/null --cacert "$TMP/ca.pem" "https://127.0.0.1:$CP_PORT/" && break; sleep 0.1; done

# --- spec 056: the start on duckdb's own CLI, and what it refuses ---------------------------------------------------
NODE_PATH="$PATH"
if [ -n "$NODE_CLI" ]; then
	mkdir -p "$TMP/node-bin" && ln -sf "$NODE_CLI" "$TMP/node-bin/duckdb"
	NODE_PATH="$TMP/node-bin:$PATH"
	start_refused() { # <log> <what the refusal says> <variable=value>...: the start fails, saying it
		local log="$1" expected="$2"
		shift 2
		mkdir -p "$TMP/refused-home"
		if env -i PATH="$NODE_PATH" HOME="$TMP/refused-home" "$@" sh "$ROOT/docker/hugr-node-start" >"$log" 2>&1; then
			fail "the node started, which should have been refused for: $expected"
		fi
		grep -q "$expected" "$log" || {
			cat "$log" >&2
			fail "the start was not refused for: $expected"
		}
	}
	store_env=(HUGR_EXTENSIONS_DIR="$STORE/extensions" HUGR_REPOSITORY_DIR="$STORE/repository")
	start_refused "$TMP/no-set.log" "no extension set at" HUGR_EXTENSIONS_DIR="$TMP/nowhere" \
		HUGR_REPOSITORY_DIR="$STORE/repository"
	start_refused "$TMP/no-folder.log" "no discovery folder at" HUGR_EXTENSIONS_DIR="$STORE/extensions" \
		HUGR_REPOSITORY_DIR="$TMP/nowhere"
	for stale in HUGR_BOOT_DIR HUGR_REPOSITORIES HUGR_NODE_REPOSITORY HUGR_NODE_VERSION HUGR_HTTPFS_VERSION; do
		start_refused "$TMP/stale.log" "$stale belongs to spec 055's start" "${store_env[@]}" "$stale=x"
	done
	# a set without hugr_node: a copy of the set, its hugr_node gone
	cp -R "$STORE/extensions" "$TMP/set-without" && chmod -R u+w "$TMP/set-without"
	find "$TMP/set-without" -name 'hugr_node.duckdb_extension*' -exec rm -f {} +
	start_refused "$TMP/no-hugr-node.log" "the set holds no hugr_node" HUGR_EXTENSIONS_DIR="$TMP/set-without" \
		HUGR_REPOSITORY_DIR="$STORE/repository"
	# a discovery document naming another key: the set's httpfs does not verify, the node does not start
	discovery="$STORE/repository/.well-known/duckdb-extension-repo.json"
	cp "$discovery" "$TMP/discovery.json"
	openssl genpkey -algorithm RSA -pkeyopt rsa_keygen_bits:2048 -out "$TMP/other-key.pem" 2>/dev/null
	printf '{"version": 1, "signature_keys": ["%s"]}' \
		"$(openssl rsa -in "$TMP/other-key.pem" -pubout -outform DER 2>/dev/null | base64 | tr -d '\n')" >"$discovery"
	rm -f "$TMP/other-key.pem"
	start_refused "$TMP/other.log" "httpfs.duckdb_extension\" could not be loaded because its signature is either missing or invalid" \
		"${store_env[@]}"
	cp "$TMP/discovery.json" "$discovery"
	echo "ok: the start refuses a missing set or discovery folder, spec 055's variables, a set without hugr_node, and a discovery document naming another key (httpfs does not verify)"
fi

# --- the node: nothing but its environment ---------------------------------------------------------------------------
node_env=(env -i PATH="$NODE_PATH" HOME="$TMP/node-home" HUGR_EXTENSIONS_DIR="$STORE/extensions"
	HUGR_REPOSITORY_DIR="$STORE/repository"
	HUGR_TRESOR="$TS_HOST" HUGR_TRESOR_INSECURE_HTTP=1 HUGR_IDENTITY_ISSUER="$ISSUER" HUGR_IDENTITY_CLIENT_ID=keynode
	HUGR_IDENTITY_PRIVATE_KEY_FILE="$TMP/node-key.pem" HUGR_CONTROL_PLANE="https://127.0.0.1:$CP_PORT"
	HUGR_CA_FILE="$TMP/ca-bundle.pem" HUGR_FLIGHT="grpc://localhost:$FLIGHT_PORT" HUGR_DRAIN_DEADLINE=5)
# spec 056: the image's start on duckdb's own CLI, or the build's CLI with hugr_node and httpfs linked in
node_cmd=("$DUCKDB" -no-agent -c "PRAGMA hugr_node_run")
[ -z "$NODE_CLI" ] || node_cmd=(sh "$ROOT/docker/hugr-node-start")
port_open() { (exec 3<>"/dev/tcp/127.0.0.1/$FLIGHT_PORT") 2>/dev/null; }
start_node() { # <log>
	mkdir -p "$TMP/node-home"
	if [ -z "$NODE_IMAGE" ]; then
		"${node_env[@]}" "${node_cmd[@]}" >"$1" 2>&1 &
		NODE_PID=$!
		return
	fi
	# the image as a pod runs it: its own user, HOME in the image, only the HUGR_* variables. The files they name are
	# this run's, mounted read-only and readable the way a pod's fsGroup makes a secret volume readable: the group may
	# read (0640), others nothing - tresor refuses a key others may read
	local docker_env=() kv
	for kv in "${node_env[@]}"; do
		case "$kv" in HUGR_*) docker_env+=(-e "$kv") ;; esac
	done
	chmod 750 "$TMP" && chmod 640 "$TMP/ca.pem" "$TMP/ca-bundle.pem" "$TMP/node-key.pem"
	NODE_CONTAINER="hugr-node-e2e-$$-$RANDOM"
	docker run --rm --name "$NODE_CONTAINER" --network host --group-add "$(id -g)" -v "$TMP:$TMP:ro" \
		"${docker_env[@]}" "$NODE_IMAGE" >"$1" 2>&1 &
	NODE_PID=$! # the docker client: it hands SIGTERM to the container (tini, then the node) and returns its exit code
}
wait_ready_or_exit() { # <log>: 0 ready, 1 exited
	for _ in $(seq 120); do
		grep -q 'hugr_node: ready' "$1" && return 0
		kill -0 "$NODE_PID" 2>/dev/null || return 1
		sleep 0.5
	done
	return 1
}

start_node "$TMP/node.log"
wait_ready_or_exit "$TMP/node.log" || {
	redact <"$TMP/node.log" >&2
	fail "the node did not become ready"
}
grep -q 'step 3 bootstrap document: ok' "$TMP/node.log" || fail "no bootstrap document"
echo "ok: the node fetched the bootstrap document with the control plane's token from tresor"
! grep -q 'step 4 repository\|ensured from' "$TMP/node.log" && grep -q 'step 5 policy catalog: ok' "$TMP/node.log" ||
	fail "the catalog's extension did not take from the set (or something was asked without an orchestrator)"
grep -q 'script 40_store (after_sources) ran' "$TMP/node.log" || {
	redact <"$TMP/node.log" >&2
	fail "the node loaded an extension from outside the set"
}
echo "ok: the node installed postgres_scanner FROM platform, asking nobody, and every extension it loaded from a file is the set's, signed with the run's key (unsigned off)"
grep -c 'step 5 policy catalog: ok' "$TMP/node.log" | grep -q '^[3-9]' || fail "the policy catalog did not attach"
echo "ok: the node attached the policy catalog with the secret from tresor"
grep -q 'step 6 profile: setting threads: ok' "$TMP/node.log" && grep -q 'step 6 profile: source e2e_src: ok' "$TMP/node.log" &&
	grep -q "ready - profile version $VERSION," "$TMP/node.log" || fail "the profile was not applied (version $VERSION)"
echo "ok: the node applied the cluster profile (a setting, a source) at version $VERSION"
# spec 047: each script ran, in its place: before the source, after it, after every source
first="$(grep -n 'script 10_first (before_sources) ran' "$TMP/node.log" | cut -d: -f1)"
src="$(grep -n 'step 6 profile: source e2e_src: ok' "$TMP/node.log" | head -1 | cut -d: -f1)"
after="$(grep -n 'script 20_after_src (after_source e2e_src) ran' "$TMP/node.log" | cut -d: -f1)"
last="$(grep -n 'script 30_last (after_sources) ran' "$TMP/node.log" | cut -d: -f1)"
[ -n "$first" ] && [ -n "$src" ] && [ -n "$after" ] && [ -n "$last" ] && [ "$first" -lt "$src" ] &&
	[ "$src" -lt "$after" ] && [ "$after" -lt "$last" ] || {
	grep 'script \|step 6' "$TMP/node.log" >&2
	fail "the profile's scripts did not run in their places"
}
grep -q 'script 25_retry (after_sources) failed' "$TMP/node.log" && grep -q 'script 25_retry failed (.*) - retried by the tick' "$TMP/node.log" || {
	grep 'script \|step 6' "$TMP/node.log" >&2
	fail "the RETRY script after the sources was not queued for the tick"
}
echo "ok: the scripts ran in their places - before the sources, after e2e_src (its write, with the node's label, read by the last), after the sources; a RETRY there failed, was queued, and the place went on"
port_open || fail "the Flight port is not open"
echo "ok: the node serves Flight on localhost:$FLIGHT_PORT"
# spec 043: the load report is served over the Handshake, and only to a bearer holding observe - a Handshake without
# one is refused for the token, not answered "off"
if python3 -c 'import pyarrow.flight' 2>/dev/null; then
	got="$(python3 - "$FLIGHT_PORT" <<'PY' 2>&1
import sys
import pyarrow.flight as fl
class NodeLoad(fl.ClientAuthHandler):
    def authenticate(self, outgoing, incoming):
        outgoing.write(b"node-load")
        incoming.read()
    def get_token(self):
        return b""
try:
    fl.FlightClient("grpc://localhost:" + sys.argv[1]).authenticate(NodeLoad())
    print("answered without a token")
except Exception as e:
    print(type(e).__name__, e)
PY
)"
	case "$got" in *Unauthenticated*"needs a valid bearer token"*) ;; *) fail "the load report is not served behind a token: $got";; esac
	echo "ok: the node serves its load report over the Handshake, only to a bearer"
else
	echo "note: pyarrow is not installed - the load report's Handshake is not checked"
fi
kill -TERM "$NODE_PID"
status=0
wait "$NODE_PID" || status=$?
NODE_PID=""
[ "$status" = 0 ] && grep -q 'hugr_node: stopped' "$TMP/node.log" || {
	redact <"$TMP/node.log" >&2
	fail "the node did not stop cleanly on SIGTERM (exit $status)"
}
echo "ok: on SIGTERM the node drained, stopped its doors and exited 0"

# --- a broken step: a secret the service does not have -----------------------------------------------------------------
document no_such_secret >"$TMP/bootstrap.json"
start_node "$TMP/broken.log"
if wait_ready_or_exit "$TMP/broken.log"; then fail "a node with a missing catalog secret became ready"; fi
status=0
wait "$NODE_PID" || status=$?
NODE_PID=""
[ "$status" != 0 ] && grep -q 'bootstrap step "5 policy catalog" failed' "$TMP/broken.log" && ! port_open || {
	redact <"$TMP/broken.log" >&2
	fail "a broken step did not stop the bootstrap with the step named (exit $status)"
}
echo "ok: a broken step stopped the bootstrap with the step named, and no port opened"

# --- spec 047: a script whose ON ERROR is FAIL NODE stops the bootstrap -------------------------------------------------
script_sql() {
	printf "LOAD '%s';\nATTACH 'host=127.0.0.1 port=%s dbname=postgres user=postgres password=pg-e2e' AS pg (TYPE postgres);\nSELECT acl_use_db('pg', 'acl');\nSET GLOBAL acl_allow_anonymous_admin = true;\n%s\n" "$PGEXT" "$PG_PORT" "$1" |
		"$DUCKDB" -no-agent -unsigned -bail -csv -noheader >"$TMP/script.log" 2>&1 || {
		redact <"$TMP/script.log" >&2
		fail "the operator could not write: $1"
	}
}
script_sql "ACL ADMIN CLUSTER ADD SCRIPT 05_broken BEFORE SOURCES AS 'SELECT * FROM e2e_nowhere';"
document policy_catalog >"$TMP/bootstrap.json"
start_node "$TMP/script_broken.log"
if wait_ready_or_exit "$TMP/script_broken.log"; then fail "a node whose FAIL NODE script failed became ready"; fi
status=0
wait "$NODE_PID" || status=$?
NODE_PID=""
[ "$status" != 0 ] && grep -q 'script 05_broken (before_sources) failed' "$TMP/script_broken.log" && ! port_open || {
	redact <"$TMP/script_broken.log" >&2
	fail "a failed FAIL NODE script did not stop the bootstrap (exit $status)"
}
script_sql "ACL ADMIN CLUSTER DROP SCRIPT 05_broken;"
script_sql "ACL ADMIN CLUSTER DROP SCRIPT 25_retry;" # the later nodes boot with nothing pending
echo "ok: a script whose ON ERROR is FAIL NODE failed, and the node never served"

# --- spec 056: without an orchestrator nothing is asked - a profile item the set lacks fails the start as missing -----
# (written straight into the catalog: through a node, an install the set cannot hold is refused before any item)
raw_item_sql() { # <sql>: plain SQL on the catalog's database, outside acl
	printf "LOAD '%s';\nATTACH 'host=127.0.0.1 port=%s dbname=postgres user=postgres password=pg-e2e' AS pg (TYPE postgres);\n%s\n" \
		"$PGEXT" "$PG_PORT" "$1" | "$DUCKDB" -no-agent -unsigned -bail -csv -noheader >"$TMP/raw.log" 2>&1 || {
		redact <"$TMP/raw.log" >&2
		fail "the catalog could not be written: $1"
	}
}
bump="UPDATE pg.acl.meta SET \"value\" = CAST(CAST(\"value\" AS BIGINT) + 1 AS VARCHAR) WHERE \"key\" = 'config_version';"
raw_item_sql "$bump INSERT INTO pg.acl.cluster_items VALUES ('', 'extension', 'mysql_scanner', '{\"version\": \"\", \"repository\": \"core\"}', 'hot', (SELECT CAST(\"value\" AS BIGINT) FROM pg.acl.meta WHERE \"key\" = 'config_version'), (SELECT coalesce(max(\"pos\"), 0) + 1 FROM pg.acl.cluster_items), '');"
start_node "$TMP/missing.log"
if wait_ready_or_exit "$TMP/missing.log"; then fail "a node whose profile names an extension the set lacks became ready"; fi
status=0
wait "$NODE_PID" || status=$?
NODE_PID=""
[ "$status" != 0 ] && grep -q 'bootstrap step "6 profile: extension mysql_scanner" failed' "$TMP/missing.log" &&
	! grep -q 'ensured from' "$TMP/missing.log" && ! port_open || {
	redact <"$TMP/missing.log" >&2
	fail "a profile item the set lacks did not stop the bootstrap as missing (exit $status)"
}
raw_item_sql "$bump DELETE FROM pg.acl.cluster_items WHERE \"kind\" = 'extension' AND \"name\" = 'mysql_scanner';"
echo "ok: without an orchestrator, a profile item the set lacks fails the start as missing - nothing asked, no port"

# --- spec 010: the orchestrated entry - two nodes, one catalog, a fake orchestrator ---------------------------------------
# the operator's SQL on the catalog, from outside any node (what an administrator's statement does through a node)
operator_sql() { # <sql>...
	{
		echo "LOAD '$PGEXT';"
		echo "ATTACH 'host=127.0.0.1 port=$PG_PORT dbname=postgres user=postgres password=pg-e2e' AS pg (TYPE postgres);"
		echo "SELECT acl_use_db('pg', 'acl');"
		echo "SET GLOBAL acl_allow_anonymous_admin = true;"
		printf '%s\n' "$@"
		echo "SELECT 'version:' || acl_cluster_version();"
	} >"$TMP/operator.sql"
	"$DUCKDB" -no-agent -unsigned -bail -csv -noheader <"$TMP/operator.sql" >"$TMP/operator.log" 2>&1 || {
		redact <"$TMP/operator.log" >&2
		fail "the operator's statements failed"
	}
	sed -n 's/^version://p' "$TMP/operator.log"
}
operator_sql "ACL ADMIN CREATE RESOURCE GROUP e2e;" "ACL ADMIN CLUSTER SET memory_limit = '500GB';" >/dev/null
# spec 057: the store's policy version (in a schema), and the newest version a node reported to the orchestrator
stored_version() { # <schema>
	{
		echo "LOAD '$PGEXT';"
		echo "ATTACH 'host=127.0.0.1 port=$PG_PORT dbname=postgres user=postgres password=pg-e2e' AS pg (TYPE postgres);"
		echo "SELECT \"value\" FROM pg.$1.meta WHERE \"key\" = 'policy_version';"
	} | "$DUCKDB" -no-agent -unsigned -bail -csv -noheader 2>&1 | tail -1
}
last_report() { # <label>
	python3 - "$TMP/reports.jsonl" "$1" <<'PY'
import json, sys
last = ""
try:
    for line in open(sys.argv[1]):
        report = json.loads(line)
        if report["node"] == sys.argv[2]: last = str(report["version"])
except FileNotFoundError:
    pass
print(last)
PY
}

# the projected tokens' stand-ins: a token per node, and the label the orchestrator answers it with
printf 'orch-token-a' >"$TMP/orch-token-a"
printf 'orch-token-b' >"$TMP/orch-token-b"
printf 'orch-token-operator' >"$TMP/orch-token-operator" # spec 057: a report of a write made outside the nodes
cat >"$TMP/orch.py" <<'PY'
import http.server, json, os, ssl, sys, threading, time, urllib.parse
set_files, ts_host, issuer, cert, key, port, beats, overlay, ensures, duckdb, reports, polls = sys.argv[1:13]
labels = {"Bearer orch-token-a": "hugr-node-e2e-a", "Bearer orch-token-b": "hugr-node-e2e-b"}
# spec 057 (hugr-platform spec 023's node API): the platform's notice - {0, -1} before any report - and the long polls
# waiting on it, held 3 s here (the orchestrator's 25 s) so a stopping node is not kept waiting
notice = {"seq": 0, "version": -1}
moved = threading.Condition()
HOLD = 3.0
# a 204 tells a node "something may have changed" (it reads the store): the check of an untold write holds the polls
# longer while it looks (POST /e2e/hold {"seconds": N}, the operator's token - this fake's own route)
hold = {"seconds": HOLD}
class Handler(http.server.BaseHTTPRequestHandler):
    def answer(self, status, body=b"", kind="application/json"):
        self.send_response(status); self.send_header("Content-Length", str(len(body)))
        if body: self.send_header("Content-Type", kind)
        self.end_headers(); self.wfile.write(body)
    def words(self, status, text):   # a refusal: one sentence of text/plain (hugr-platform spec 021)
        self.answer(status, text.encode(), "text/plain")
    def do_GET(self):
        label = labels.get(self.headers.get("Authorization"))
        if not label: return self.answer(401)
        url = urllib.parse.urlsplit(self.path)
        if url.path == "/v1/policy-notices":   # spec 057: the newest notice once its seq is not `after`, else 204
            with open(polls, "a") as f: f.write(label + "\n")
            after = urllib.parse.parse_qs(url.query).get("after")
            with moved:
                if after is not None:
                    start = time.monotonic()   # the hold read again as it waits: a changed hold applies to the open polls
                    while notice["seq"] == int(after[0]) and time.monotonic() - start < hold["seconds"]:
                        moved.wait(timeout=0.2)
                answer = None if after is not None and notice["seq"] == int(after[0]) else json.dumps(notice).encode()
            return self.answer(204) if answer is None else self.answer(200, answer)
        if self.path == "/v1/extensions/sources":   # spec 056: platform.extension_sources
            return self.answer(200, json.dumps({"sources": [{"name": "core", "url": "https://extensions.duckdb.org",
                "keys": "core", "auth": "", "auth_state": "public", "last_fetch": None}]}).encode())
        if self.path == "/v1/extensions/store":     # spec 056: platform.extension_store, the set's files
            entries = [{"name": f[:-len(".duckdb_extension")], "platform": os.path.basename(os.path.dirname(
                os.path.dirname(os.path.dirname(set_files)))), "source": "core", "version": "", "footer_version": "",
                "source_key": "", "sha256": "", "fetched_at": ""}
                for f in sorted(os.listdir(set_files)) if f.endswith(".duckdb_extension")]
            return self.answer(200, json.dumps({"set": "e2e", "duckdb": duckdb, "entries": entries}).encode())
        if self.path != "/v1/bootstrap": return self.answer(404)
        try:   # spec 059: the orchestrator holds this many bootstraps back - another pod prepares the catalog
            busy = int(open(overlay + ".busy").read())
        except (FileNotFoundError, ValueError):
            busy = 0
        if busy > 0:
            with open(overlay + ".busy", "w") as f: f.write(str(busy - 1))
            said = b"the catalog is being prepared by hugr-node-e2e-other"
            self.send_response(503); self.send_header("Retry-After", "1")
            self.send_header("Content-Type", "text/plain"); self.send_header("Content-Length", str(len(said)))
            self.end_headers(); return self.wfile.write(said)
        doc = {"version": 2, "node_group": "e2e", "node_label": label,
               "tresor": {"host": ts_host, "identity": {"issuer": issuer, "client_id": "keynode", "scope": ""}},
               "extensions": {"repository": "platform", "sources": ["core"]},
               "catalog": {"secret": "hugr_policy_catalog", "schema": "acl"}, "heartbeat": {"interval_seconds": 2}}
        try:
            doc.update(json.load(open(overlay)))   # what a later part of the run answers instead
        except FileNotFoundError:
            pass
        self.answer(200, json.dumps(doc).encode())
    def do_POST(self):
        label = labels.get(self.headers.get("Authorization"))
        body = self.rfile.read(int(self.headers.get("Content-Length", "0")))
        if self.path in ("/v1/policy-written", "/e2e/hold") and \
                self.headers.get("Authorization") == "Bearer orch-token-operator":
            label = "operator"
        if self.path == "/e2e/hold" and label == "operator":
            with moved:
                hold["seconds"] = float(json.loads(body)["seconds"])
            return self.answer(204)
        if not label: return self.answer(401)
        if self.path == "/v1/policy-written":   # spec 057: a node's report, relayed to every long poll
            version = json.loads(body)["version"]
            with open(reports, "a") as f: f.write(json.dumps({"node": label, "version": version}) + "\n")
            with moved:
                notice["seq"] += 1
                notice["version"] = max(notice["version"], version)
                moved.notify_all()
            return self.answer(204)
        if self.path == "/v1/extensions":   # spec 056: the store holds what this run assembled, from core alone
            ask = json.loads(body)
            with open(ensures, "a") as f: f.write(json.dumps(dict(ask, node=label)) + "\n")
            if ask.get("source") != "core":
                return self.words(403, "the platform does not trust the source %s" % ask.get("source"))
            if not os.path.exists(os.path.join(set_files, ask.get("name", "") + ".duckdb_extension")):
                return self.words(502, "%s could not be fetched in this run" % ask.get("name"))
            return self.answer(200, json.dumps({"name": ask["name"], "source": "core", "version": ask.get("version", ""),
                                                "set": "e2e", "next_start": False}).encode())
        if self.path != "/v1/heartbeat": return self.answer(404)
        beat = json.loads(body)
        if beat.get("node_id") != label: return self.answer(409)   # a node speaks only for itself
        with open(beats, "a") as f: f.write(json.dumps(dict(beat, at=time.time())) + "\n")   # spec 081: and when
        try:   # spec 045: the labels the orchestrator scales down, one per line - the others hear nothing
            down = open(overlay + ".scale-down").read().split()
        except FileNotFoundError:
            down = []
        if label in down: return self.answer(200, json.dumps({"drain": "scale-down"}).encode())
        self.answer(204)
    def log_message(self, *args): pass
server = http.server.ThreadingHTTPServer(("127.0.0.1", int(port)), Handler)
ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER); ctx.load_cert_chain(cert, key)
server.socket = ctx.wrap_socket(server.socket, server_side=True)
server.serve_forever()
PY
python3 "$TMP/orch.py" "$SET_FILES" "$TS_HOST" "$ISSUER" "$TMP/tls.crt" "$TMP/tls.key" "$ORCH_PORT" "$TMP/beats.jsonl" \
	"$TMP/doc-overlay.json" "$TMP/ensures.jsonl" "$ddb_version" "$TMP/reports.jsonl" "$TMP/polls.log" &
ORCH_PID=$!
for _ in $(seq 50); do curl -s -o /dev/null --cacert "$TMP/ca.pem" "https://127.0.0.1:$ORCH_PORT/" && break; sleep 0.1; done

start_orchestrated_node() { # <a|b> <flight port> <log>
	mkdir -p "$TMP/node-home-$1" "$TMP/spill-$1"
	# spec 060: node b's size gives it four threads on one core - a's runs its two cores' threads
	local pod=(HUGR_POD_CPU=2)
	[ "$1" != b ] || pod=(HUGR_POD_CPU=1 HUGR_POD_THREADS=4)
	local tds="$TDS_A_PORT"
	[ "$1" != b ] || tds="$TDS_B_PORT"
	local env_vars=(HUGR_ORCHESTRATOR="https://127.0.0.1:$ORCH_PORT" HUGR_ORCHESTRATOR_TOKEN_FILE="$TMP/orch-token-$1"
		HUGR_TRESOR_INSECURE_HTTP=1 HUGR_IDENTITY_PRIVATE_KEY_FILE="$TMP/node-key.pem" HUGR_CA_FILE="$TMP/ca-bundle.pem"
		HUGR_FLIGHT="grpc://localhost:$2" HUGR_DRAIN_DEADLINE=5 HUGR_POD_MEMORY=4294967296 "${pod[@]}"
		HUGR_TDS="tds://127.0.0.1:$tds" HUGR_TDS_CERT="$TMP/tls.crt" HUGR_TDS_KEY="$TMP/tls.key"
		HUGR_TEMP_DIRECTORY="$TMP/spill-$1" HUGR_TEMP_SIZE=1GiB HUGR_EXTENSIONS_DIR="$STORE/extensions"
		HUGR_REPOSITORY_DIR="$STORE/repository")
	if [ -z "$NODE_IMAGE" ]; then
		env -i PATH="$NODE_PATH" HOME="$TMP/node-home-$1" "${env_vars[@]}" "${node_cmd[@]}" >"$3" 2>&1 &
		eval "NODE_$(echo "$1" | tr a-z A-Z)_PID=$!"
		return
	fi
	local docker_env=() kv
	for kv in "${env_vars[@]}"; do docker_env+=(-e "$kv"); done
	chmod 640 "$TMP/orch-token-$1" "$TMP/tls.key" && chmod 770 "$TMP/spill-$1"
	local name="hugr-node-e2e-$1-$$-$RANDOM"
	eval "NODE_$(echo "$1" | tr a-z A-Z)_CONTAINER=$name"
	docker run --rm --name "$name" --network host --group-add "$(id -g)" -v "$TMP:$TMP" "${docker_env[@]}" \
		"$NODE_IMAGE" >"$3" 2>&1 &
	eval "NODE_$(echo "$1" | tr a-z A-Z)_PID=$!"
}
wait_for() { # <seconds> <command...>: 0 when the command succeeds within the time
	local deadline=$((SECONDS + $1))
	shift
	while [ "$SECONDS" -lt "$deadline" ]; do
		"$@" && return 0
		sleep 0.5
	done
	return 1
}
# the latest heartbeat of a node, as one field: <label> <python expression over the beat `b`>
beat() {
	python3 - "$TMP/beats.jsonl" "$1" "$2" <<'PY'
import json, sys
beats, label, expr = sys.argv[1], sys.argv[2], sys.argv[3]
last = None
try:
    for line in open(beats):
        b = json.loads(line)
        if b.get("node_id") == label: last = b
except FileNotFoundError:
    pass
print("" if last is None else eval(expr, {"b": last}))
PY
}

start_orchestrated_node a "$FLIGHT_A_PORT" "$TMP/node-a.log"
start_orchestrated_node b "$FLIGHT_B_PORT" "$TMP/node-b.log"
for node in a b; do
	grep_ready() { grep -q 'hugr_node: ready' "$TMP/node-$node.log"; }
	wait_for 90 grep_ready || {
		redact <"$TMP/node-$node.log" >&2
		fail "orchestrated node $node did not become ready"
	}
	grep -q 'step 2 bootstrap document: ok' "$TMP/node-$node.log" && grep -q 'step 3 tresor: ok' "$TMP/node-$node.log" ||
		fail "node $node did not enter through the orchestrator"
	# spec 056: the catalog's scanner, its type read from the secret, ensured from core before it is installed
	grep -q 'step 5 policy catalog: ensured from core' "$TMP/node-$node.log" &&
		grep -q "\"name\": \"postgres_scanner\", \"source\": \"core\", \"version\": \"\", \"update\": false.*\"node\": \"hugr-node-e2e-$node\"" \
			"$TMP/ensures.jsonl" || {
		cat "$TMP/ensures.jsonl" >&2 || true
		fail "node $node did not ask the orchestrator to ensure the catalog's scanner from core"
	}
	[ "$(grep -c 'step 6 engine: ok' "$TMP/node-$node.log")" = 4 ] || fail "node $node did not size its engine from the pod"
	grep -q "step 6 profile: memory_limit cut to the pod's ceiling" "$TMP/node-$node.log" ||
		fail "node $node did not cut the profile's memory_limit to the pod"
	# the profile's threads (3): above a's two cores, cut; under b's size's four threads, kept on its one core
	if [ "$node" = a ]; then
		grep -q "step 6 profile: threads cut to the pod's ceiling" "$TMP/node-$node.log" ||
			fail "node a did not cut the profile's threads to its CPU"
	elif grep -q "step 6 profile: threads cut to the pod's ceiling" "$TMP/node-$node.log"; then
		fail "node b cut the profile's threads to its one core, not to its size's four threads (HUGR_POD_THREADS)"
	fi
done
echo "ok: both nodes entered through the orchestrator, took tresor's identity and the catalog's type from it, had the orchestrator ensure its scanner from core, and serve"
echo "ok: the engine follows the pod - three defaults and the doors set, a memory_limit above the pod cut; the profile's threads cut to a's CPU, kept under b's size's thread count (spec 060)"

has_beat() { [ -n "$(beat "$1" 'b["config"]["applied"]')" ]; }
for label in hugr-node-e2e-a hugr-node-e2e-b; do
	wait_for 20 has_beat "$label" || fail "no heartbeat from $label"
	[ "$(beat "$label" 'b["load"]["label"]')" = "$label" ] || fail "$label's load report does not carry its label"
	[ "$(beat "$label" '[p["name"] for p in b["config"]["pending"]]')" = "[]" ] ||
		fail "$label reports pending items at start: $(beat "$label" 'b["config"]["pending"]')"
	# the profile's memory_limit (500GB) is above both pods (4 GiB); its threads (3) above a's 2 cores, under b's size's
	# 4 threads (spec 060)
	cuts=2
	[ "$label" != hugr-node-e2e-b ] || cuts=1
	[ "$(beat "$label" 'b["drift"].get("cut", 0)')" = "$cuts" ] ||
		fail "$label does not report $cuts setting(s) cut to the pod: $(beat "$label" 'b["drift"]')"
done
echo "ok: each heartbeat names its node by the document's label, the load report carries it, nothing is pending, the cut is drift"

# spec 057: both nodes keep a long poll open for the platform's policy notices, and the orchestrator answers it - no
# node falls back to reading the store every interval
for node in a b; do
	listens() { grep -q "hugr-node-e2e-$node" "$TMP/polls.log" 2>/dev/null; }
	wait_for 10 listens || fail "node $node does not listen for the platform's policy notices"
	! grep -q 'policy notices: the orchestrator cannot be reached' "$TMP/node-$node.log" ||
		fail "node $node fell back to reading the store every interval: $(grep 'policy notices' "$TMP/node-$node.log")"
done
echo "ok: both nodes listen for the platform's policy notices"

HOT="$(operator_sql "ACL ADMIN CLUSTER ATTACH ':memory:' AS e2e_hot (TYPE duckdb);")"
for node in a b; do
	label="hugr-node-e2e-$node"
	took() { grep -q "tick: source e2e_hot applied (profile version $HOT)" "$TMP/node-$node.log"; }
	wait_for 20 took || fail "node $node did not take the hot ATTACH on its tick"
	applied_at() { [ "$(beat "$label" 'b["config"]["applied"]')" = "$HOT" ]; }
	wait_for 10 applied_at || fail "$label does not report version $HOT applied"
done
echo "ok: a hot ATTACH reached both nodes within a tick, reported applied at version $HOT"

# spec 074: a source a policy set's sync writes is no node's yet - both take it at their tick, the writer's as well
operator_sql "ACL ADMIN CREATE POLICY SET e2e_nodes CONTAINS (bootstrap);" \
	"ACL ADMIN SYNC POLICY SET e2e_nodes '{\"kind\": \"sql\", \"sql\": \"CLUSTER ATTACH '':memory:'' AS e2e_set (TYPE duckdb)\"}';" \
	"ACL ADMIN DROP POLICY SET e2e_nodes;" >/dev/null
for node in a b; do
	synced() { grep -q "tick: source e2e_set applied" "$TMP/node-$node.log"; }
	wait_for 20 synced || fail "node $node did not take the source of the policy set's sync on its tick"
done
operator_sql "ACL ADMIN CLUSTER DETACH e2e_set;" >/dev/null
echo "ok: a source written by a policy set's sync reached both nodes within a tick"

# re-pointed to the same type: the drift cannot tell (one type), the node can - it is not what the node attached
operator_sql "ACL ADMIN CLUSTER ATTACH '$TMP/e2e_hot2.duckdb' AS e2e_hot (TYPE duckdb);" >/dev/null
for label in hugr-node-e2e-a hugr-node-e2e-b; do
	repointed() { [ "$(beat "$label" 'any(p["name"] == "e2e_hot" and p["class"] == "drain" for p in b["config"]["pending"])')" = True ]; }
	wait_for 20 repointed || fail "$label does not report the re-pointed source pending a drain: $(beat "$label" 'b["config"]')"
done
operator_sql "ACL ADMIN CLUSTER DETACH e2e_hot;" >/dev/null
for node in a b; do
	label="hugr-node-e2e-$node"
	detached() { grep -q "tick: source e2e_hot detached" "$TMP/node-$node.log" &&
		[ "$(beat "$label" '[p["name"] for p in b["config"]["pending"]]')" = "[]" ]; }
	wait_for 20 detached || fail "node $node did not detach the source the profile dropped: $(beat "$label" 'b["config"]')"
done
echo "ok: a source re-pointed to the same type is pending a drain on both; dropped, it is detached by both"

# a hot item that fails on a node (both attach one file: the second finds it locked - in the image, where the file is
# the host's, neither may write it) is listed there with its error's class, and the rest of the write still applies
operator_sql "ACL ADMIN CLUSTER ATTACH '$TMP/e2e_lock.duckdb' AS e2e_lock (TYPE duckdb);" \
	"ACL ADMIN CLUSTER ATTACH ':memory:' AS e2e_mem (TYPE duckdb);" >/dev/null
both_seen() {
	for label in hugr-node-e2e-a hugr-node-e2e-b; do
		grep -q "tick: source e2e_mem applied" "$TMP/node-${label##*-}.log" || return 1
	done
	[ "$(python3 - "$TMP/beats.jsonl" <<'PY'
import json, sys
last = {}
for line in open(sys.argv[1]):
    b = json.loads(line); last[b["node_id"]] = b
hot = [l for l, b in last.items() if any(p["name"] == "e2e_lock" and p["class"] == "hot" and p["error"] for p in b["config"]["pending"])]
print(len(hot) >= 1 and all(b["config"]["applied"] < b["config"]["target"] for l, b in last.items() if l in hot))
PY
)" = True ]
}
wait_for 20 both_seen || fail "the failing item is listed on no node (or its version recorded), or e2e_mem did not apply on both: $(beat hugr-node-e2e-a 'b["config"]') $(beat hugr-node-e2e-b 'b["config"]')"
operator_sql "ACL ADMIN CLUSTER DETACH e2e_lock;" "ACL ADMIN CLUSTER DETACH e2e_mem;" >/dev/null
for label in hugr-node-e2e-a hugr-node-e2e-b; do
	settled() { [ "$(beat "$label" '[p["name"] for p in b["config"]["pending"]]')" = "[]" ]; }
	wait_for 20 settled || fail "$label still reports pending items: $(beat "$label" 'b["config"]')"
done
echo "ok: a hot item failing on a node is listed there with its error's class, the rest applied; dropped, nothing waits"

# spec 081: a slow script after a source holds the tick, never the heartbeats - the front seats nobody on a node whose
# Lease ran out
since="$(python3 -c 'import time; print(time.time())')"
held() { # both nodes' ticks were held by the script
	local node
	for node in a b; do
		grep -q "tick: it took 1[0-9] s, the profile 1[0-9] s of it" "$TMP/node-$node.log" || return 1
	done
}
for try in 1 2 3; do # a tick between the two writes takes the source without its script: then with another source
	operator_sql "ACL ADMIN CLUSTER ATTACH ':memory:' AS e2e_slow$try (TYPE duckdb);" \
		"ACL ADMIN CLUSTER ADD SCRIPT 50_slow$try AFTER SOURCE e2e_slow$try AS 'SELECT sleep_ms(12000)';" >/dev/null
	! wait_for 30 held || break
done
held || fail "the nodes' ticks were not held by the slow script"
python3 - "$TMP/beats.jsonl" "$since" <<'PY' || fail "a node's heartbeats waited for its tick"
import json, sys, time
gaps = {}
for label in ("hugr-node-e2e-a", "hugr-node-e2e-b"):
    at = [b["at"] for b in map(json.loads, open(sys.argv[1])) if b.get("node_id") == label and b["at"] >= float(sys.argv[2])]
    gaps[label] = max(y - x for x, y in zip([float(sys.argv[2])] + at, at + [time.time()]))
print("the longest time without a heartbeat, s:", {label: round(gap, 1) for label, gap in gaps.items()})
sys.exit(0 if max(gaps.values()) < 6 else 1)   # the interval is 2 s, a Lease three of them, the tick was held for 12
PY
for n in $(seq "$try"); do
	operator_sql "ACL ADMIN CLUSTER DROP SCRIPT 50_slow$n;" "ACL ADMIN CLUSTER DETACH e2e_slow$n;" >/dev/null
done
for label in hugr-node-e2e-a hugr-node-e2e-b; do
	settled() { [ "$(beat "$label" '[p["name"] for p in b["config"]["pending"]]')" = "[]" ]; }
	wait_for 60 settled || fail "$label still reports pending items: $(beat "$label" 'b["config"]')"
done
echo "ok: a slow script held both nodes' ticks, and their heartbeats went on"

# spec 035: the group's nodes attach only the sources its set names - one left out is detached, back on RESET
operator_sql "ACL ADMIN CLUSTER ATTACH ':memory:' AS e2e_kept (TYPE duckdb);" \
	"ACL ADMIN CLUSTER ATTACH ':memory:' AS e2e_left (TYPE duckdb);" >/dev/null
for node in a b; do
	both_taken() { grep -q "tick: source e2e_kept applied" "$TMP/node-$node.log" &&
		grep -q "tick: source e2e_left applied" "$TMP/node-$node.log"; }
	wait_for 20 both_taken || fail "node $node did not take both sources"
done
operator_sql "ACL ADMIN CLUSTER SET SOURCES (e2e_kept) IN GROUP e2e;" >/dev/null
for node in a b; do
	left() { grep -q "tick: source e2e_left detached" "$TMP/node-$node.log"; }
	wait_for 20 left || fail "node $node did not detach the source its group's set leaves out"
	grep -q "tick: source e2e_kept detached" "$TMP/node-$node.log" && fail "node $node detached the listed source"
done
operator_sql "ACL ADMIN CLUSTER RESET SOURCES IN GROUP e2e;" >/dev/null
for node in a b; do
	back() { [ "$(grep -c "tick: source e2e_left applied" "$TMP/node-$node.log")" -ge 2 ]; }
	wait_for 20 back || fail "node $node did not attach the source again once the set was reset"
done
operator_sql "ACL ADMIN CLUSTER DETACH e2e_kept;" "ACL ADMIN CLUSTER DETACH e2e_left;" >/dev/null
for label in hugr-node-e2e-a hugr-node-e2e-b; do
	settled() { [ "$(beat "$label" '[p["name"] for p in b["config"]["pending"]]')" = "[]" ]; }
	wait_for 20 settled || fail "$label still reports pending items: $(beat "$label" 'b["config"]')"
done
echo "ok: a group's source set leaves a source out - both nodes detach it; reset, both attach it again"

operator_sql "ACL ADMIN CLUSTER SET acl_max_sessions = 77 IN GROUP e2e;" >/dev/null
for label in hugr-node-e2e-a hugr-node-e2e-b; do
	waits() { [ "$(beat "$label" 'b["config"]["needs_restart"] and any(p["name"] == "acl_max_sessions" and p["class"] == "restart" for p in b["config"]["pending"])')" = True ]; }
	wait_for 20 waits || fail "$label does not report the restart item: $(beat "$label" 'b["config"]')"
done
echo "ok: a restart-class item is reported by both as needs_restart, the item pending"
operator_sql "ACL ADMIN CLUSTER RESET acl_max_sessions IN GROUP e2e;" >/dev/null
for label in hugr-node-e2e-a hugr-node-e2e-b; do
	withdrawn() { [ "$(beat "$label" 'b["config"]["needs_restart"]')" = False ]; }
	wait_for 20 withdrawn || fail "$label still waits for a restart item withdrawn before it ran: $(beat "$label" 'b["config"]')"
done
# a setting the node took at its bootstrap and the profile dropped (RESET) needs the restart to go
operator_sql "ACL ADMIN CLUSTER RESET memory_limit;" >/dev/null
for label in hugr-node-e2e-a hugr-node-e2e-b; do
	reset_waits() { [ "$(beat "$label" 'b["config"]["needs_restart"] and any(p["name"] == "memory_limit" and p["class"] == "restart" for p in b["config"]["pending"])')" = True ]; }
	wait_for 20 reset_waits || fail "$label does not report the RESET memory_limit pending a restart: $(beat "$label" 'b["config"]')"
done
echo "ok: a restart item withdrawn before it ran waits no more; a setting the node took and the profile dropped waits for the restart"

operator_sql "ACL ADMIN DROP RESOURCE GROUP e2e;" >/dev/null
for node in a b; do
	label="hugr-node-e2e-$node"
	drained() { grep -q 'tick: the node.s resource group is not in the policy - draining' "$TMP/node-$node.log" &&
		[ "$(beat "$label" 'b["load"]["draining"]')" = True ]; }
	wait_for 20 drained || fail "node $node did not drain when its resource group went"
done
operator_sql "ACL ADMIN CREATE RESOURCE GROUP e2e;" >/dev/null
for node in a b; do
	label="hugr-node-e2e-$node"
	resumed() { grep -q 'tick: the node.s resource group is back - resumed' "$TMP/node-$node.log" &&
		[ "$(beat "$label" 'b["load"]["draining"]')" = False ]; }
	wait_for 20 resumed || fail "node $node did not resume when its resource group came back"
done
echo "ok: a dropped resource group drained both nodes by themselves, and recreating it resumed them"

# spec 045: the orchestrator's scale-down - its heartbeat answer drains node a (and only a), its end resumes it
echo hugr-node-e2e-a >"$TMP/doc-overlay.json.scale-down"
scaled_down() { grep -q "tick: the orchestrator scales the group down - draining" "$TMP/node-a.log" &&
	[ "$(beat hugr-node-e2e-a 'b["load"]["draining"]')" = True ]; }
wait_for 20 scaled_down || fail "node a did not drain for the orchestrator's scale-down"
[ "$(beat hugr-node-e2e-b 'b["load"]["draining"]')" = False ] || fail "node b drained for node a's scale-down"
rm -f "$TMP/doc-overlay.json.scale-down"
scaled_up() { grep -q "tick: the orchestrator no longer scales the group down - resumed" "$TMP/node-a.log" &&
	[ "$(beat hugr-node-e2e-a 'b["load"]["draining"]')" = False ]; }
wait_for 20 scaled_up || fail "node a did not resume when the scale-down ended"
echo "ok: the orchestrator's scale-down drained node a alone, and its end resumed it"

for node in a b; do
	pid_var="NODE_$(echo "$node" | tr a-z A-Z)_PID"
	kill -TERM "${!pid_var}"
	status=0
	wait "${!pid_var}" || status=$?
	eval "$pid_var="
	[ "$status" = 0 ] && grep -q 'hugr_node: stopped' "$TMP/node-$node.log" || {
		redact <"$TMP/node-$node.log" >&2
		fail "orchestrated node $node did not stop cleanly (exit $status)"
	}
done
echo "ok: both orchestrated nodes stopped cleanly on SIGTERM"

# --- spec 015: the first policy - written by the first node on a catalog nobody wrote yet ---------------------------
# the platform's IdP: a discovery document and its keys over https (the node reads keys over https only), and tokens
# signed with its key here
IDP="https://127.0.0.1:$IDP_PORT/idp"
openssl genpkey -algorithm RSA -pkeyopt rsa_keygen_bits:2048 -out "$TMP/idp-key.pem" 2>/dev/null
cat >"$TMP/idp.py" <<'PY'
import base64, http.server, json, ssl, subprocess, sys
key, cert, tls_key, port = sys.argv[1:5]
iss = "https://127.0.0.1:%s/idp" % port
modulus = subprocess.run(["openssl", "rsa", "-in", key, "-noout", "-modulus"], capture_output=True, text=True,
                         check=True).stdout.strip().split("=", 1)[1]
b64 = lambda b: base64.urlsafe_b64encode(b).rstrip(b"=").decode()
docs = {"/idp/.well-known/openid-configuration": {"issuer": iss, "jwks_uri": iss + "/jwks",
                                                  "id_token_signing_alg_values_supported": ["RS256"]},
        "/idp/jwks": {"keys": [{"kty": "RSA", "kid": "e2e", "use": "sig", "alg": "RS256",
                                "n": b64(bytes.fromhex(modulus)), "e": "AQAB"}]}}
class Handler(http.server.BaseHTTPRequestHandler):
    def head(self):
        body = json.dumps(docs[self.path]).encode() if self.path in docs else b""
        self.send_response(200 if body else 404); self.send_header("Content-Length", str(len(body)))
        self.send_header("Content-Type", "application/json"); self.end_headers()
        return body
    def do_HEAD(self): self.head()
    def do_GET(self): self.wfile.write(self.head())
    def log_message(self, *args): pass
server = http.server.ThreadingHTTPServer(("127.0.0.1", int(port)), Handler)
ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER); ctx.load_cert_chain(cert, tls_key)
server.socket = ctx.wrap_socket(server.socket, server_side=True)
server.serve_forever()
PY
cat >"$TMP/mint.py" <<'PY'
import base64, json, subprocess, sys, time
key, iss, aud, azp, roles = sys.argv[1:6]
b64 = lambda b: base64.urlsafe_b64encode(b).rstrip(b"=").decode()
now = int(time.time())
head = b64(json.dumps({"alg": "RS256", "typ": "JWT", "kid": "e2e"}).encode())
body = b64(json.dumps({"iss": iss, "aud": aud, "azp": azp, "sub": "admin-1", "roles": json.loads(roles), "iat": now,
                       "exp": now + 600}).encode())
sig = subprocess.run(["openssl", "dgst", "-sha256", "-sign", key], input=(head + "." + body).encode(),
                     capture_output=True, check=True).stdout
print(head + "." + body + "." + b64(sig))
PY
python3 "$TMP/idp.py" "$TMP/idp-key.pem" "$TMP/tls.crt" "$TMP/tls.key" "$IDP_PORT" &
IDP_PID=$!
for _ in $(seq 50); do curl -sf -o /dev/null --cacert "$TMP/ca.pem" "$IDP/jwks" && break; sleep 0.1; done

# the operator's platform names its first policy: the orchestrator answers it from here on, with a catalog schema
# nobody wrote and a group of its own - first to a node it did not name to initialize the catalog (spec 059,
# hugr-platform spec 026): that one stops at step 5, the empty catalog not its to create
first_overlay() { # [initialize]: the document's catalog with the operator's word, or without
	local flag=""
	[ -z "${1:-}" ] || flag=', "initialize": true'
	cat >"$TMP/doc-overlay.json" <<JSON
{"node_group": "first", "catalog": {"secret": "hugr_policy_catalog", "schema": "acl_first"$flag},
 "first_policy": {"issuer": {"name": "platform_idp", "url": "$IDP", "audiences": ["api://hugr"], "roles_claim": "roles"},
                  "clients": [{"name": "console", "client_id": "hugr-console"},
                              {"name": "desktop", "client_id": "hugr-desktop", "flows": ["authcode", "device"]}],
                  "administrators": "hugr-admins",
                  "resource_groups": [{"name": "first", "default": true}, {"name": "second"}],
                  "cluster_issuer": {"name": "cluster", "url": "https://kubernetes.default.svc.cluster.local",
                                     "private": true, "audiences": ["api://hugr"]},
                  "services": [{"name": "mcp", "namespace": "agents", "service_account": "mcp-server",
                                "act_for": ["analysts", "engineers"], "group": "second"}]}}
JSON
}
first_overlay
start_orchestrated_node a "$FLIGHT_A_PORT" "$TMP/node-a-unnamed.log"
unnamed_exited() { ! kill -0 "$NODE_A_PID" 2>/dev/null; }
wait_for 90 unnamed_exited || fail "a node not named to initialize the empty catalog did not stop"
status=0
wait "$NODE_A_PID" || status=$?
NODE_A_PID=""
[ "$status" != 0 ] &&
	grep -q 'the catalog has no schema and this node was not told to initialize it' "$TMP/node-a-unnamed.log" &&
	! grep -q 'step 5 first policy: written' "$TMP/node-a-unnamed.log" || {
	redact <"$TMP/node-a-unnamed.log" >&2
	fail "a node not named to initialize did not stop at step 5 with its sentence (exit $status)"
}
echo "ok: a node the orchestrator did not name stopped at step 5 on the empty catalog, writing nothing"
# the named one - held back twice first (503 with Retry-After: another pod prepares the catalog): it waits, then
# creates the schema and writes the first policy
first_overlay initialize
echo 2 >"$TMP/doc-overlay.json.busy"
: >"$TMP/reports.jsonl" # this part's reports only
start_orchestrated_node a "$FLIGHT_A_PORT" "$TMP/node-a-first.log"
grep_ready() { grep -q 'hugr_node: ready' "$TMP/node-a-first.log"; }
wait_for 90 grep_ready || {
	redact <"$TMP/node-a-first.log" >&2
	fail "the node on an empty catalog did not become ready"
}
[ "$(grep -c 'step 2 bootstrap document: waiting 1 s - the catalog is being prepared by hugr-node-e2e-other' \
	"$TMP/node-a-first.log")" = 2 ] || {
	redact <"$TMP/node-a-first.log" >&2
	fail "the node did not wait out the orchestrator's two 503s"
}
grep -q 'step 5 first policy: written - issuer platform_idp, 2 client(s), 2 resource group(s), 1 service(s)' "$TMP/node-a-first.log" ||
	fail "the first node did not write the first policy"
echo "ok: the node named to initialize waited out two 503s, then created the catalog, wrote the first policy and serves"
# spec 065: the service in the catalog - its issuer read with a ServiceAccount, its client for that one account, whom it
# acts for, its resource group
service_written="$({
	echo "LOAD '$PGEXT';"
	echo "ATTACH 'host=127.0.0.1 port=$PG_PORT dbname=postgres user=postgres password=pg-e2e' AS pg (TYPE postgres);"
	echo "SELECT (SELECT kubernetes FROM pg.acl_first.issuers WHERE name = 'cluster'),
	    (SELECT issuer || ' ' || (requires LIKE '%system:serviceaccount:agents:mcp-server%') FROM pg.acl_first.clients WHERE name = 'mcp'),
	    (SELECT string_agg(target, ' ' ORDER BY target) FROM pg.acl_first.role_act_for WHERE role = 'mcp'),
	    (SELECT string_agg(\"group\", ' ') FROM pg.acl_first.role_resource_groups WHERE role = 'mcp');"
} | "$DUCKDB" -no-agent -unsigned -bail -csv -noheader 2>&1 | tail -1)"
[ "$service_written" = "true,cluster true,analysts engineers,second" ] ||
	fail "the first policy's service is not in the catalog: $service_written"
echo "ok: the first policy holds the service mcp: known by its ServiceAccount, acting for analysts and engineers, in the group second"
# spec 063: the first policy's desktop client carries its id and flows, so the door advertises it - the Flight door's
# discover-auth handshake (duckdb-acl spec 064), unauthenticated; the console's client stays token-only, not advertised
if python3 -c 'import pyarrow.flight' 2>/dev/null; then
	cat >"$TMP/discover.py" <<'DISCOVER'
import sys
import pyarrow.flight as fl
class Discover(fl.ClientAuthHandler):
    doc = b""
    def authenticate(self, outgoing, incoming):
        outgoing.write(b"discover-auth")
        Discover.doc = incoming.read()
    def get_token(self):
        return b""
fl.FlightClient("grpc://localhost:" + sys.argv[1]).authenticate(Discover())
print(Discover.doc.decode())
DISCOVER
	doc="$(python3 "$TMP/discover.py" "$FLIGHT_A_PORT" 2>&1)" || fail "the door's discovery: $doc"
	python3 -c '
import json, sys
doc = json.loads(sys.argv[1])
clients = [c for i in doc["issuers"] if i["name"] == "platform_idp" for c in i.get("clients", [])]
assert clients == [{"name": "desktop", "client_id": "hugr-desktop", "flows": ["authcode", "device"]}], clients
' "$doc" || fail "the door does not advertise the first policy's desktop client alone: $doc"
	echo "ok: the door advertises the first policy's desktop client with its flows; the console's stays token-only"
fi
rm -f "$TMP/doc-overlay.json.busy"
first_overlay # the others are not named: they open the catalog it made
# spec 057: the node tells the orchestrator the version its writes made - the first policy's, once it serves
reported_by_a() {
	local v
	v="$(stored_version acl_first)"
	[ -n "$v" ] && [ "$(last_report hugr-node-e2e-a)" = "$v" ]
}
wait_for 10 reported_by_a ||
	fail "node a did not report the version its first policy made ($(stored_version acl_first)): $(cat "$TMP/reports.jsonl")"
echo "ok: the first node reported the version its first policy made to the orchestrator"

# spec 035 stage 2: a lazy source, written on node a by the administrator over Flight - before node b starts, so its
# bootstrap reads it
LAZY_ADBC=""
python3 -c 'import adbc_driver_flightsql.dbapi' 2>/dev/null && LAZY_ADBC=1
cat >"$TMP/flight_sql.py" <<'PY'
import os, sys
import adbc_driver_flightsql.dbapi as flightsql
port, token = sys.argv[1:3]
kwargs = {"adbc.flight.sql.authorization_header": "Bearer " + token}
if os.environ.get("FLIGHT_SESSION"):  # the node's cookie kept: every statement on one session of the client's own
    kwargs["adbc.flight.sql.rpc.with_cookie_middleware"] = "true"
con = flightsql.connect("grpc://localhost:" + port, db_kwargs=kwargs, autocommit=True)
for sql in sys.argv[3:]:
    cur = con.cursor()
    try:
        cur.execute(sql)
        for row in cur.fetchall():
            print("|".join("" if v is None else str(v) for v in row))
    except Exception as e:
        print("ERROR", type(e).__name__, str(e).splitlines()[0])
    finally:
        cur.close()
con.close()
PY
admin_sql() { # <flight port> <sql>...: each statement's rows, or its error's first line
	local port="$1" token
	shift
	token="$(python3 "$TMP/mint.py" "$TMP/idp-key.pem" "$IDP" api://hugr hugr-console '["hugr-admins"]')"
	python3 "$TMP/flight_sql.py" "$port" "$token" "$@" 2>&1 | redact
}
if [ -n "$LAZY_ADBC" ]; then
	"$DUCKDB" -no-agent "$TMP/lazy.duckdb" -c "CREATE TABLE t AS SELECT 7 AS v" >/dev/null
	got="$(admin_sql "$FLIGHT_A_PORT" \
		"CLUSTER ATTACH '$TMP/lazy.duckdb' AS e2e_lazy (TYPE duckdb, READ_ONLY) LAZY IDLE '1 min'" \
		"SELECT state FROM platform.drift WHERE name = 'e2e_lazy'")"
	[[ "$got" == *"attached on this node by the first statement that reads it"* && "$got" == *$'\n'lazy* ]] ||
		fail "the lazy source was not written as lazy on node a: $got"
	got="$(admin_sql "$FLIGHT_A_PORT" "CREATE VIRTUAL CATALOG lz" "CREATE VIRTUAL TABLE lz.t AS e2e_lazy.main.t" \
		"GRANT CATALOG lz TO ROLE platform_admin WITH (select) MAIN" \
		"SELECT state FROM platform.drift WHERE name = 'e2e_lazy'")"
	[[ "$got" != *ERROR* && "$got" == *same ]] ||
		fail "a policy write over the lazy source did not have it attached on node a: $got"
	# spec 057: an administrator's write through node a is reported with the version it made
	wait_for 10 reported_by_a ||
		fail "node a did not report its administrator's write ($(stored_version acl_first)): $(cat "$TMP/reports.jsonl")"
	echo "ok: node a reported its administrator's policy write to the orchestrator"
fi
# spec 048: the node locked its configuration at step 7 - a client still SETs what spec 068 leaves it, on its session
if [ -n "$LAZY_ADBC" ]; then
	# a SET answers no row, a refusal its ERROR line; the zone is read back as a TIMESTAMPTZ renders in it
	got="$(FLIGHT_SESSION=1 admin_sql "$FLIGHT_A_PORT" "SET TimeZone = 'Asia/Tokyo'" "SET acl_correlation_id = 'e2e-048'" \
		"SELECT CAST(TIMESTAMPTZ '2026-01-01 00:00:00+00' AS VARCHAR)")"
	[ "$got" = "2026-01-01 09:00:00+09" ] || fail "a client's SET of its own session settings on a locked node: $got"
	echo "ok: on a locked node a client SETs its session's TimeZone and correlation id"
fi
# spec 061, 076: the lock leaves operator_memory_limit and the reads' share of the pool to SQL that runs as the node - a
# session script sets them on a client's session, and the client itself cannot (acl refuses it: not a setting of the
# client's). The script checks the values itself (it runs as the node; a principal is granted no current_setting): a
# refused SET or another value fails the script, and FAIL SESSION refuses the client's session
if [ -n "$LAZY_ADBC" ]; then
	script="SET operator_memory_limit = ''256MiB''; SELECT CASE WHEN current_setting(''operator_memory_limit'') = ''256.0 MiB'' THEN 1 ELSE error(''the cap is not set'') END"
	for setting in acl_read_buffers_per_thread:50MB acl_read_free_percent:40 acl_read_max_percent:60 acl_read_warmup:7 \
		acl_operator_memory_limit:auto acl_flight_batch_bytes:4194304; do
		name="${setting%%:*}" value="${setting##*:}"
		script="$script; SET $name = ''$value''; SELECT CASE WHEN current_setting(''$name'')::VARCHAR = ''$value'' THEN 1 ELSE error(''$name is not set'') END"
	done
	got="$(admin_sql "$FLIGHT_A_PORT" "ALTER ROLE platform_admin SET SESSION SCRIPT '$script' ON ERROR FAIL SESSION")"
	[[ "$got" != *ERROR* ]] || fail "the session script that sets operator_memory_limit was not written: $got"
	got="$(FLIGHT_SESSION=1 admin_sql "$FLIGHT_A_PORT" "SELECT 61")"
	[ "$got" = "61" ] || fail "a session script's operator_memory_limit on a locked node: $got"
	got="$(FLIGHT_SESSION=1 admin_sql "$FLIGHT_A_PORT" "SET operator_memory_limit = '1GB'")"
	[[ "$got" == *ERROR* && "$got" == *"is not permitted under ACL"* ]] ||
		fail "a client set operator_memory_limit on its own session: $got"
	got="$(FLIGHT_SESSION=1 admin_sql "$FLIGHT_A_PORT" "SET acl_read_max_percent = 90")"
	[[ "$got" == *ERROR* && "$got" == *"is not permitted under ACL"* ]] ||
		fail "a client set acl_read_max_percent on its own session: $got"
	got="$(admin_sql "$FLIGHT_A_PORT" "ALTER ROLE platform_admin DROP SESSION SCRIPT")"
	[[ "$got" != *ERROR* ]] || fail "the session script was not dropped: $got"
	echo "ok: on a locked node a session script sets operator_memory_limit and the reads' share, and the client cannot"
fi
# spec 078: SQL Server's clients at the third door, the way of a driver that signs in through the IdP
if [ -n "$LAZY_ADBC" ]; then
	python3 "$TMP/mint.py" "$TMP/idp-key.pem" "$IDP" api://hugr hugr-sql '["hugr-admins"]' >"$TMP/tds-token"
	tds_client() { python3 "$ROOT/duckdb-acl/test/e2e/tds/token_source.py" "$TDS_A_PORT" "$TMP/tds-token" 2>&1 | redact | tr '\n' ' '; }
	got="$(admin_sql "$FLIGHT_A_PORT" "CREATE CLIENT sql ISSUER platform_idp AUDIENCES ('api://hugr') AZP ('hugr-sql') ROLES FROM ('roles') CLIENT ID 'hugr-sql' FLOWS (tds)" \
		"MAP CLAIM 'hugr-admins' FROM CLIENT sql TO ROLE platform_admin")"
	[[ "$got" != *ERROR* ]] || fail "the policy's client for SQL Server's drivers was not written: $got"
	got="$(tds_client)"
	[[ "$got" == "$IDP "*"api://hugr"*" refused: 18456/1 "* ]] || fail "a role that names no door came in by TDS, or was not told of the IdP: $got"
	got="$(admin_sql "$FLIGHT_A_PORT" "ALTER ROLE platform_admin SET DOORS (flight, quack, tds)")"
	[[ "$got" != *ERROR* ]] || fail "the role was not given the TDS door: $got"
	got="$(tds_client)"
	[[ "$got" == "$IDP "*"api://hugr"*" who="* ]] || fail "a role with the TDS door did not come in: $got"
	echo "ok: SQL Server's clients: a driver is told where to get a token, and comes in once its role has the door"
fi
# spec 072: two sources of the profile that are away while node b starts (their folder is moved): it serves without them
if [ -n "$LAZY_ADBC" ]; then
	mkdir "$TMP/away"
	for n in 1 2; do "$DUCKDB" -no-agent "$TMP/away/s$n.duckdb" -c "CREATE TABLE t AS SELECT $n AS v" >/dev/null; done
	got="$(admin_sql "$FLIGHT_A_PORT" "CLUSTER ATTACH '$TMP/away/s1.duckdb' AS e2e_away1 (TYPE duckdb, READ_ONLY)" \
		"CLUSTER ATTACH '$TMP/away/s2.duckdb' AS e2e_away2 (TYPE duckdb, READ_ONLY)" \
		"CREATE VIRTUAL CATALOG aw" "CREATE VIRTUAL TABLE aw.t AS e2e_away1.main.t" \
		"GRANT CATALOG aw TO ROLE platform_admin WITH (select)")"
	[[ "$got" != *ERROR* ]] || fail "the sources that go away were not written on node a: $got"
	mv "$TMP/away" "$TMP/away-gone"
fi
# node b named in its turn - the first preparer's Lease lapsed (hugr-platform spec 026): it finishes what the first
# left, and finds the catalog made and the policy written
first_overlay initialize
start_orchestrated_node b "$FLIGHT_B_PORT" "$TMP/node-b-first.log"
grep_ready() { grep -q 'hugr_node: ready' "$TMP/node-b-first.log"; }
wait_for 90 grep_ready || {
	redact <"$TMP/node-b-first.log" >&2
	fail "the second node on the first policy's catalog did not become ready"
}
first_overlay
grep -q 'step 5 first policy: the catalog holds its policy - nothing written' "$TMP/node-b-first.log" &&
	! grep -q 'first policy: written\|step 5 first policy: ok' "$TMP/node-b-first.log" ||
	fail "the second node, named after the first, wrote the first policy again"
echo "ok: the second node, named after the first, found the first policy and wrote nothing"

if [ -n "$LAZY_ADBC" ]; then
	for n in 1 2; do
		grep -q "step 6 profile: source e2e_away$n not attached (.*) - retried by the tick" "$TMP/node-b-first.log" ||
			fail "node b did not say it starts without e2e_away$n"
	done
	away_beat() { [ "$(beat hugr-node-e2e-b 'sorted(p["name"] for p in b["config"]["pending"] if p["class"] == "error" and "did not attach" in p["error"])')" = "['e2e_away1', 'e2e_away2']" ]; }
	wait_for 20 away_beat || fail "node b does not report the sources it serves without: $(beat hugr-node-e2e-b 'b["config"]')"
	[ "$(beat hugr-node-e2e-b 'b["config"]["needs_restart"]')" = False ] || fail "a source that is away asks for a restart"
	got="$(admin_sql "$FLIGHT_B_PORT" "SELECT v FROM aw.t" "SELECT 6 * 7")"
	[[ "$got" == *"a source this statement reads could not be attached"*$'\n'42 && "$got" != *e2e_away* ]] ||
		fail "a read of a source that is away, and another statement, on node b: $got"
	mv "$TMP/away-gone" "$TMP/away"
	got="$(admin_sql "$FLIGHT_B_PORT" "SELECT v FROM aw.t")"
	[ "$got" = 1 ] || fail "a statement did not attach the source once it was back: $got"
	came_back() { grep -q "tick: source e2e_away2 applied" "$TMP/node-b-first.log" &&
		[ "$(beat hugr-node-e2e-b '[p["name"] for p in b["config"]["pending"]]')" = "[]" ]; }
	wait_for 90 came_back || fail "node b's tick did not attach the source once it was back: $(beat hugr-node-e2e-b 'b["config"]')"
	got="$(admin_sql "$FLIGHT_A_PORT" "DROP VIRTUAL CATALOG aw CASCADE" "CLUSTER DETACH e2e_away1 CASCADE FORCE" \
		"CLUSTER DETACH e2e_away2 CASCADE FORCE")"
	[[ "$got" != *ERROR* ]] || fail "the sources that were away were not dropped: $got"
	echo "ok: a node starts without a source that does not attach and reports it; its reader is refused, others are not; back, a statement or the tick attaches it"
fi

# the administrators' token from the console's client is the platform's administrator; from another application, no one
as_principal() { # <azp> <sql>: an operator's process on the catalog, the statement under the token
	local token
	token="$(python3 "$TMP/mint.py" "$TMP/idp-key.pem" "$IDP" api://hugr "$1" '["hugr-admins"]')"
	echo "LOAD '$PGEXT';"
	echo "SET GLOBAL ca_cert_file = '$TMP/ca.pem';"
	echo "ATTACH 'host=127.0.0.1 port=$PG_PORT dbname=postgres user=postgres password=pg-e2e' AS pg (TYPE postgres);"
	echo "SELECT acl_use_db('pg', 'acl_first');"
	echo "ACL TOKEN '$token' $2;"
}
as_principal hugr-console "SELECT bundles FROM platform.console_info()" >"$TMP/fp-admin.sql"
"$DUCKDB" -no-agent -unsigned -csv -noheader <"$TMP/fp-admin.sql" >"$TMP/fp-admin.log" 2>&1 || true
bundles="$(grep -E '^"?\[' "$TMP/fp-admin.log" || true)" # the row, not an error's text
[[ "$bundles" == *cluster* && "$bundles" == *policy* && "$bundles" == *passthrough* ]] || {
	redact <"$TMP/fp-admin.log" >&2
	fail "the administrators' token from the console's client is not the platform's administrator"
}
as_principal another-app "SELECT bundles FROM platform.console_info()" >"$TMP/fp-other.sql"
"$DUCKDB" -no-agent -unsigned -csv -noheader <"$TMP/fp-other.sql" >"$TMP/fp-other.log" 2>&1 || true
grep -q 'token rejected: no client of issuer "platform_idp" accepts this token' "$TMP/fp-other.log" || {
	redact <"$TMP/fp-other.log" >&2
	fail "a token of another application was not refused"
}
echo "ok: the administrators' token from the console's client holds cluster, policy and passthrough; from another application it is refused"

# spec 057: a role and its mapping written straight into the store by another process - nobody reports it, so node b,
# told of writes instead of polling (acl_policy_notices), keeps the policy it holds; a notice relayed to it, and its next
# statement reads the store
if [ -n "$LAZY_ADBC" ]; then
	mapped_on_b() { # a statement on node b under a token whose claim only the new mapping knows
		local token
		token="$(python3 "$TMP/mint.py" "$TMP/idp-key.pem" "$IDP" api://hugr hugr-console '["hugr-notice"]')"
		python3 "$TMP/flight_sql.py" "$FLIGHT_B_PORT" "$token" "SELECT 'mapped:' || 42" 2>&1 | redact
	}
	# node b holds its identity policy from here on (acl reads it once per version): the claim maps to nothing yet
	got="$(mapped_on_b)"
	[[ "$got" == *"acl: authentication failed"* ]] || fail "a claim no mapping knows was not refused on node b: $got"
	# a poll's 204 makes a node read the store (a lost notice is read within a hold): no 204 while the check looks -
	# the polls held from here on, and one held 3 s before it has ended by the time the role is written
	hold_polls() {
		curl -sf -o /dev/null --cacert "$TMP/ca.pem" -H "Authorization: Bearer $(cat "$TMP/orch-token-operator")" \
			-H 'Content-Type: application/json' -d "{\"seconds\": $1}" "https://127.0.0.1:$ORCH_PORT/e2e/hold" ||
			fail "the fake orchestrator did not take the hold"
	}
	hold_polls 120
	sleep 4
	# a 204 answered before the hold changed noted "something may have changed": a statement takes it (its freshness
	# check is due, past acl's interval) before the role is written
	got="$(mapped_on_b)"
	[[ "$got" == *"acl: authentication failed"* ]] || fail "a claim no mapping knows was not refused on node b: $got"
	{
		echo "LOAD '$PGEXT';"
		echo "ATTACH 'host=127.0.0.1 port=$PG_PORT dbname=postgres user=postgres password=pg-e2e' AS pg (TYPE postgres);"
		echo "SELECT acl_use_db('pg', 'acl_first');"
		echo "SET GLOBAL acl_allow_anonymous_admin = true;"
		echo "ACL ADMIN CREATE ROLE e2e_notice;"
		echo "ACL ADMIN MAP CLAIM 'hugr-notice' FROM CLIENT console TO ROLE e2e_notice;"
	} >"$TMP/notice.sql"
	"$DUCKDB" -no-agent -unsigned -bail -csv -noheader <"$TMP/notice.sql" >"$TMP/notice.log" 2>&1 || {
		redact <"$TMP/notice.log" >&2
		fail "the role could not be written into the store"
	}
	NOTICE_VERSION="$(stored_version acl_first)"
	sleep 2 # longer than acl's poll interval: a node that polled would have read the write by now
	got="$(mapped_on_b)"
	[[ "$got" == *"acl: authentication failed"* ]] ||
		fail "node b read a write nobody told it of (is acl_policy_notices off?): $got"
	curl -sf -o /dev/null --cacert "$TMP/ca.pem" -H "Authorization: Bearer $(cat "$TMP/orch-token-operator")" \
		-H 'Content-Type: application/json' -d "{\"version\": $NOTICE_VERSION}" \
		"https://127.0.0.1:$ORCH_PORT/v1/policy-written" || fail "the orchestrator did not take the report"
	mapped() { [[ "$(mapped_on_b)" == *mapped:42* ]]; }
	wait_for 5 mapped || fail "node b did not read the role once told: $(mapped_on_b)"
	hold_polls 3 # the polls the notice answered are held 3 s again from their next
	echo "ok: a role written to the store by another process - node b does not read it untold, and a notice relayed to it makes its next statement read it"
fi

if [ -n "$LAZY_ADBC" ]; then
	! grep -q "e2e_lazy" "$TMP/node-b-first.log" || fail "node b attached the lazy source (bootstrap or tick)"
	got="$(admin_sql "$FLIGHT_A_PORT" "SELECT v FROM t" "SELECT state FROM platform.drift WHERE name = 'e2e_lazy'")"
	[ "$got" = $'7\nsame' ] || fail "a read of the lazy source on node a: $got"
	# the read is the last use: the idle detach that counts is one after it
	idle_before="$(grep -c "tick: lazy source e2e_lazy detached (idle)" "$TMP/node-a-first.log" || true)"
	idled() { [ "$(grep -c "tick: lazy source e2e_lazy detached (idle)" "$TMP/node-a-first.log")" -gt "$idle_before" ]; }
	wait_for 120 idled || fail "node a did not detach the lazy source after its idle minute"
	got="$(admin_sql "$FLIGHT_A_PORT" "SELECT state FROM platform.drift WHERE name = 'e2e_lazy'" "SELECT v FROM t" \
		"SELECT state FROM platform.drift WHERE name = 'e2e_lazy'")"
	[ "$got" = $'lazy\n7\nsame' ] || fail "the lazy source after its idle detach, then read again: $got"
	echo "ok: a lazy source - node b's bootstrap skips it, node a attaches it for a policy write and a read, detaches it idle, a read attaches it again"
else
	echo "note: python's adbc_driver_flightsql is not installed - the lazy source is not checked"
fi

# spec 071: a group whose set is GRANTED holds the sources its roles are granted - one nobody reads is let go after its
# minute, a grant's is read at once on a node that does not hold it, a revoke lets it go
if [ -n "$LAZY_ADBC" ]; then
	"$DUCKDB" -no-agent "$TMP/granted.duckdb" -c "CREATE TABLE t AS SELECT 9 AS v" >/dev/null
	let_go() { # <times>: both nodes detached it that often, on demand's idle minute over
		for log in node-a-first node-b-first; do
			[ "$(grep -c "tick: lazy source e2e_granted detached (idle)" "$TMP/$log.log")" -ge "$1" ] || return 1
		done
	}
	got="$(admin_sql "$FLIGHT_A_PORT" "CLUSTER ATTACH '$TMP/granted.duckdb' AS e2e_granted (TYPE duckdb, READ_ONLY)" \
		"CREATE VIRTUAL CATALOG gr" "CREATE VIRTUAL TABLE gr.t AS e2e_granted.main.t")"
	[[ "$got" != *ERROR* ]] || fail "the source of the granted set was not written on node a: $got"
	taken_b() { grep -q "tick: source e2e_granted applied" "$TMP/node-b-first.log"; }
	wait_for 20 taken_b || fail "node b did not attach a source of the profile"
	got="$(admin_sql "$FLIGHT_A_PORT" "CLUSTER SET SOURCES GRANTED IN GROUP first")"
	[[ "$got" == *"hold the sources its roles are granted"* ]] || fail "the granted set was not written: $got"
	wait_for 120 let_go 1 || fail "the nodes still hold a source no role is granted"
	got="$(admin_sql "$FLIGHT_A_PORT" "GRANT CATALOG gr TO ROLE platform_admin WITH (select)")"
	[[ "$got" != *ERROR* ]] || fail "the grant was refused on a node of a granted set: $got"
	granted_b() { [ "$(admin_sql "$FLIGHT_B_PORT" "SELECT v FROM gr.t")" = 9 ]; }
	wait_for 10 granted_b || fail "node b did not read a new grant's source: $(admin_sql "$FLIGHT_B_PORT" "SELECT v FROM gr.t")"
	sleep 80 # past the minute a source nobody is granted has
	let_go 2 && fail "the nodes let go a source a role is granted"
	for port in "$FLIGHT_A_PORT" "$FLIGHT_B_PORT"; do
		got="$(admin_sql "$port" "SELECT state FROM platform.drift WHERE name = 'e2e_granted'")"
		[ "$got" = same ] || fail "a source a role is granted is not held (port $port): $got"
	done
	got="$(admin_sql "$FLIGHT_A_PORT" "REVOKE CATALOG gr FROM ROLE platform_admin")"
	[[ "$got" != *ERROR* ]] || fail "the revoke was refused: $got"
	wait_for 120 let_go 2 || fail "the nodes still hold the source after the revoke"
	got="$(admin_sql "$FLIGHT_A_PORT" "CLUSTER RESET SOURCES IN GROUP first" "CLUSTER DETACH e2e_granted CASCADE FORCE")"
	[[ "$got" != *ERROR* ]] || fail "the granted set was not reset: $got"
	echo "ok: a group's nodes hold the sources its roles are granted - one nobody reads goes, a new grant's is read at once, a revoke lets it go"
fi

# spec 056: the cluster rules over Flight, on node a - the source named, one of the platform's; the orchestrator asked
# before any item; its refusal in its words; the store's views read from it
if [ -n "$LAZY_ADBC" ]; then
	asked_before="$(wc -l <"$TMP/ensures.jsonl")"
	got="$(admin_sql "$FLIGHT_A_PORT" "CLUSTER INSTALL EXTENSION postgres_scanner" \
		"CLUSTER INSTALL EXTENSION postgres_scanner FROM kista")"
	[[ "$got" == *"name the source with FROM <source>"* && "$got" == *'"kista" is not one of the platform'"'"'s extension sources (core)'* ]] ||
		fail "an install without FROM, or from a source the platform does not list, was not refused: $got"
	[ "$(wc -l <"$TMP/ensures.jsonl")" = "$asked_before" ] || fail "a refused source still asked the orchestrator"
	got="$(admin_sql "$FLIGHT_A_PORT" "CLUSTER INSTALL EXTENSION mysql_scanner FROM core" \
		"SELECT count(*) FROM platform.cluster_items WHERE name = 'mysql_scanner'")"
	[[ "$got" == *'the orchestrator refused extension "mysql_scanner" from "core" (502): mysql_scanner could not be fetched in this run'* && "$got" == *$'\n0' ]] ||
		fail "the orchestrator's refusal did not come back in its words, or an item was written: $got"
	# the answer (ok, message, version, class, applied_here): applied here - installed and loaded FROM platform
	got="$(admin_sql "$FLIGHT_A_PORT" "CLUSTER INSTALL EXTENSION postgres_scanner FROM core" \
		"SELECT spec['repository'] FROM platform.cluster_items WHERE name = 'postgres_scanner'")"
	[[ "$got" != *ERROR* && "$got" == *"|hot|True"* && "$got" == *$'\ncore' ]] ||
		fail "an install the orchestrator ensured was not written with its source and applied FROM platform: $got"
	tail -1 "$TMP/ensures.jsonl" | grep -q '"name": "postgres_scanner", "source": "core", "version": "", "update": false.*"node": "hugr-node-e2e-a"' ||
		fail "the install did not ask the orchestrator: $(tail -1 "$TMP/ensures.jsonl")"
	got="$(admin_sql "$FLIGHT_A_PORT" "SELECT name || ' ' || keys || ' ' || auth_state FROM platform.extension_sources" \
		"SELECT name || ' ' || source FROM platform.extension_store WHERE name = 'postgres_scanner'")"
	[ "$got" = $'core core public\npostgres_scanner core' ] || fail "the store's views did not read the orchestrator: $got"
	admin_sql "$FLIGHT_A_PORT" "CLUSTER REMOVE EXTENSION postgres_scanner" >/dev/null
	echo "ok: an install names its source, one of the platform's; the orchestrator's refusal comes back in its words with no item; an install it ensures is written and loaded FROM platform; the store's views read it"
fi

for node in a b; do
	pid_var="NODE_$(echo "$node" | tr a-z A-Z)_PID"
	kill -TERM "${!pid_var}"
	status=0
	wait "${!pid_var}" || status=$?
	eval "$pid_var="
	[ "$status" = 0 ] || fail "node $node on the first policy's catalog did not stop cleanly (exit $status)"
done

# --- spec 017: an upgrade's catalog migration - the canary alone migrates, on the operator's word ---------------------
# plain SQL on the catalog's database, outside acl: what a release older than the node's build left there
catalog_sql() { # <sql>...
	{
		echo "LOAD '$PGEXT';"
		echo "ATTACH 'host=127.0.0.1 port=$PG_PORT dbname=postgres user=postgres password=pg-e2e' AS pg (TYPE postgres);"
		printf '%s\n' "$@"
	} >"$TMP/catalog.sql"
	"$DUCKDB" -no-agent -unsigned -bail -csv -noheader <"$TMP/catalog.sql" 2>&1
}
stamp() { catalog_sql "SELECT \"value\" FROM pg.acl.meta WHERE \"key\" = 'schema_version';" | tail -1; }
BUILD_SCHEMA="$(stamp)"
[[ "$BUILD_SCHEMA" =~ ^[0-9]+$ ]] || fail "the catalog's schema version cannot be read: $BUILD_SCHEMA"
# one version back: the build's last step runs again on the next migration (acl's steps are written to allow it)
catalog_sql "UPDATE pg.acl.meta SET \"value\" = '$((BUILD_SCHEMA - 1))' WHERE \"key\" IN ('schema_version', 'min_reader_version');" \
	>/dev/null
rm -f "$TMP/doc-overlay.json" # the orchestrated document again: group e2e, schema acl, no flag
flight_a_open() { (exec 3<>"/dev/tcp/127.0.0.1/$FLIGHT_A_PORT") 2>/dev/null; }
start_orchestrated_node a "$FLIGHT_A_PORT" "$TMP/node-a-old.log"
a_exited() { ! kill -0 "$NODE_A_PID" 2>/dev/null; }
wait_for 90 a_exited || fail "a node on an older catalog, not told to migrate, did not stop"
status=0
wait "$NODE_A_PID" || status=$?
NODE_A_PID=""
[ "$status" != 0 ] && grep -q 'bootstrap step "5 policy catalog" failed' "$TMP/node-a-old.log" &&
	grep -q 'migrate it first' "$TMP/node-a-old.log" && ! flight_a_open || {
	redact <"$TMP/node-a-old.log" >&2
	fail "a node on an older catalog, not told to migrate, did not stop at step 5 with acl's refusal (exit $status)"
}
[ "$(stamp)" = "$((BUILD_SCHEMA - 1))" ] || fail "a node not told to migrate changed the catalog's stamp"
echo "ok: a node on a catalog one schema version back, not told to migrate, stopped at step 5 and changed nothing"

cat >"$TMP/doc-overlay.json" <<'EOF'
{"catalog": {"secret": "hugr_policy_catalog", "schema": "acl", "migrate": true}}
EOF
: >"$TMP/beats.jsonl" # this run's heartbeats only
start_orchestrated_node a "$FLIGHT_A_PORT" "$TMP/node-a-migrate.log"
grep_ready() { grep -q 'hugr_node: ready' "$TMP/node-a-migrate.log"; }
wait_for 90 grep_ready || {
	redact <"$TMP/node-a-migrate.log" >&2
	fail "the node told to migrate did not become ready"
}
grep -q "step 5 policy catalog: migrate - .* migrated from schema version $((BUILD_SCHEMA - 1)) to $BUILD_SCHEMA" \
	"$TMP/node-a-migrate.log" || {
	redact <"$TMP/node-a-migrate.log" >&2
	fail "the node told to migrate did not say it migrated the catalog"
}
[ "$(stamp)" = "$BUILD_SCHEMA" ] || fail "the catalog is not at the build's schema version after the migration"
label=hugr-node-e2e-a
wait_for 20 has_beat "$label" || fail "no heartbeat from $label after the migration"
expected_release="$("$DUCKDB" -no-agent -csv -noheader -c "SELECT library_version FROM pragma_version()")"
expected_platform="$("$DUCKDB" -no-agent -csv -noheader -c "SELECT platform FROM pragma_platform()")"
[ -n "$NODE_IMAGE" ] || [ "$(beat "$label" 'b["duckdb_version"]')" = "$expected_release" ] ||
	fail "$label's heartbeat does not carry its DuckDB release: $(beat "$label" 'b.get("duckdb_version")')"
[ -n "$NODE_IMAGE" ] || [ "$(beat "$label" 'b["platform"]')" = "$expected_platform" ] ||
	fail "$label's heartbeat does not carry its platform: $(beat "$label" 'b.get("platform")')"
[ "$(beat "$label" '(b["catalog"]["type"], b["catalog"]["extension"], b["catalog"]["schema"] == b["catalog"]["build"], b["catalog"]["mode"])')" = \
	"('postgres', 'postgres_scanner', True, 'current')" ] ||
	fail "$label's heartbeat does not carry the catalog's state at its build: $(beat "$label" 'b.get("catalog")')"
[ "$(beat "$label" 'b["catalog"]["schema"]')" = "$BUILD_SCHEMA" ] ||
	fail "$label reports schema $(beat "$label" 'b["catalog"]["schema"]'), the catalog is at $BUILD_SCHEMA"
echo "ok: told to migrate, the node migrated the catalog to schema $BUILD_SCHEMA, serves, and its heartbeat says its DuckDB release, its platform and the catalog's state"
kill -TERM "$NODE_A_PID"
status=0
wait "$NODE_A_PID" || status=$?
NODE_A_PID=""
[ "$status" = 0 ] || fail "the node that migrated the catalog did not stop cleanly (exit $status)"
echo "PASS: a node bootstraps itself"
