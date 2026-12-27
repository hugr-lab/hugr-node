//===----------------------------------------------------------------------===//
// hugr_node_agent.hpp
//
// Spec 006: the node process and its bootstrap. PRAGMA hugr_node_run builds a platform node from its pod's environment
// and the control plane's bootstrap document, serves, and stops on SIGTERM; hugr_node_bootstrap_plan(document) answers
// the statements the bootstrap would run; hugr_node_profile_statements() the ones that apply this node's profile.
// The plan is pure (the environment and the document in, statements out) - the tests and an operator read it.
// Spec 010: in an orchestrated cluster (HUGR_ORCHESTRATOR) the entry asks the orchestrator first, with the pod's own
// ServiceAccount token, for a document v2 that names tresor and the node's identity; the engine is sized from the
// pod; and the runner's loop ticks - the profile's hot items applied on every node, the rest reported pending, a
// self-drain when the node's resource group is gone, and the heartbeat.
//===----------------------------------------------------------------------===//

#pragma once

#include "acl_policy.hpp"
#include "hugr_node_engine.hpp"

namespace duckdb {
class ExtensionLoader;

namespace hugr_node {

//! The local part: what the pod's environment holds - the way into tresor and the control plane, never a credential
struct AgentEnvironment {
	string tresor;    // HUGR_TRESOR: tresor-server's host (a leading "tresor:" is cut)
	string issuer;    // HUGR_IDENTITY_ISSUER
	string client_id; // HUGR_IDENTITY_CLIENT_ID
	string scope;     // HUGR_IDENTITY_SCOPE (optional): the OAuth scope of the login
	//! spec 066: HUGR_TRESOR_SESSION_AUDIENCE (optional): sessions' own tokens go to tresor as they are, those meant
	//! for this audience; empty: tresor exchanges them as the node's client
	string session_audience;
	string assertion_file;   // HUGR_IDENTITY_ASSERTION_FILE: the projected service-account token (FLOW federated)
	string private_key_file; // HUGR_IDENTITY_PRIVATE_KEY_FILE: dev only, private_key_jwt (FLOW client_credentials)
	string key_id;           // HUGR_IDENTITY_KEY_ID (optional, with the private key)
	string control_plane;    // HUGR_CONTROL_PLANE: https base URL
	string ca_file;          // HUGR_CA_FILE (optional): ca_cert_file
	string flight, flight_cert, flight_key;
	string quack, quack_cert, quack_key;
	//! spec 078: the door for SQL Server's clients - only with a certificate
	string tds, tds_cert, tds_key;
	int64_t drain_deadline = 25; // HUGR_DRAIN_DEADLINE, seconds
	//! HUGR_TRESOR_INSECURE_HTTP=1: development only, a tresor-server (and its IdP) over plain http on loopback - for a
	//! test environment that cannot give the service and the IdP a trusted certificate (a Go service on macOS ignores
	//! SSL_CERT_FILE); never needed by the node itself, which trusts HUGR_CA_FILE through tresor_http_client = duckdb
	bool tresor_insecure_http = false;
	//! spec 010: HUGR_ORCHESTRATOR (the operator's https base URL) makes the entry orchestrated: the document v2 is
	//! fetched first with HUGR_ORCHESTRATOR_TOKEN_FILE (the projected token, audience hugr-platform), and tresor's host
	//! and the node's identity come from it - set in the environment as well, they are refused (one source per value)
	string orchestrator;
	string orchestrator_token_file;
	//! spec 010: the container, through the Downward API (HUGR_POD_MEMORY, HUGR_POD_CPU), the size's HUGR_POD_THREADS
	//! (spec 060) and the spill volume
	//! (HUGR_TEMP_DIRECTORY, HUGR_TEMP_SIZE)
	PodResources pod;
	//! spec 056: the extension set (the node's one extension directory, read-only) and the discovery folder whose
	//! key it is signed with - two mounts, apart on purpose; how long an ensure may wait (HUGR_ENSURE_TIMEOUT)
	string extensions_dir = "/var/lib/hugr-node/extensions";
	string repository_dir = "/var/lib/hugr-node/repository";
	int64_t ensure_timeout = 300;
	//! spec 056: spec 055's start variables found set - refused, so a stale pod template is not half-read
	vector<string> stale_start;

	static AgentEnvironment FromProcess();
	//! the same variables as a JSON object (hugr_node_bootstrap_plan's `environment :=`)
	static AgentEnvironment FromJson(const string &json);
	//! refuses what the bootstrap cannot run on, naming the variable
	void Validate() const;
	bool DevIdentity() const {
		return assertion_file.empty() && !private_key_file.empty();
	}
	bool Orchestrated() const {
		return !orchestrator.empty();
	}
};

//! Spec 015 (version 2): the platform's first policy - an IdP, the applications whose tokens count, the claim value
//! that makes the administrators, the deployment's resource groups. Names and values, never SQL nor a secret
struct FirstPolicy {
	string issuer_name, issuer_url, roles_claim;
	vector<string> audiences;
	struct Client {
		string name, client_id;
		//! spec 063: the flows a client signs in with (authcode, device, password) - written as CLIENT ID ... FLOWS, so
		//! the doors advertise it; none: the client is token-only (AZP)
		vector<string> flows;
	};
	vector<Client> clients;
	string administrators;
	struct Group {
		string name;
		bool is_default = false;
	};
	vector<Group> resource_groups;
	//! spec 065: the cluster's own issuer ("" = none) and the services that prove themselves with its tokens
	string cluster_issuer_name, cluster_issuer_url;
	bool cluster_issuer_private = false; // its keys are the API server's alone: KUBERNETES (duckdb-acl spec 225)
	vector<string> cluster_audiences;
	struct Service {
		string name;    // its role and its client
		string subject; // system:serviceaccount:<namespace>:<account>
		vector<string> act_for;
		string group; // "" = none
	};
	vector<Service> services;
};

//! What the control plane answers at GET <HUGR_CONTROL_PLANE>/v1/bootstrap (version 1), or the orchestrator at
//! GET <HUGR_ORCHESTRATOR>/v1/bootstrap (version 2, spec 010): pointers and names, never a secret
struct BootstrapDocument {
	int64_t version = 0;
	string node_group;
	//! spec 056: the platform's extension sources (`extensions.sources`) - what the profile and the catalog's
	//! extensions may come from; everything is installed and loaded FROM platform
	vector<string> extension_sources;
	//! version 2 names the catalog's secret only: its type (and so the extension) is the secret's, read at the run
	string catalog_type, catalog_extension, catalog_path, catalog_secret, catalog_schema = "acl";
	//! spec 055: the extensions the catalog needs, in order, each installed and loaded before it is attached - the
	//! profile is in the catalog, so the document alone says what reads it. Without a list, the type's scanner (spec
	//! 054: from core; community for mssql). Spec 056: `repository` is its source, one of extension_sources
	struct CatalogExtension {
		string name, repository, version;
	};
	vector<CatalogExtension> catalog_extensions;
	//! version 2: the node's label (its pod's name - duckdb-acl spec 134 acl_node_label), tresor and the node's
	//! identity in the IdP, the heartbeat's interval
	string node_label;
	string tresor_host, tresor_issuer, tresor_client_id, tresor_scope, tresor_session_audience;
	int64_t heartbeat_interval = 15;
	//! version 2 (spec 015): written by the node that attaches a catalog nobody administers yet
	bool has_first_policy = false;
	FirstPolicy first_policy;
	//! spec 017: the operator's word that this node (the upgrade's canary) migrates the catalog at step 5
	bool catalog_migrate = false;
	//! spec 059 (hugr-platform spec 026): the operator's word that this node alone prepares an empty catalog - creates
	//! its schema and writes the first policy; every other node opens a catalog that has its schema, or stops
	bool catalog_initialize = false;

	//! refuses an unknown version, a missing field (named), spec 055's `repository` and a catalog extension whose
	//! source the platform does not list
	static BootstrapDocument Parse(const string &json);
};

struct PlanStep {
	string step;
	string sql;
};

//! The bootstrap's statements in order, the profile's one placeholder row standing for hugr_node_profile_statements()
vector<PlanStep> BootstrapPlan(const AgentEnvironment &env, const BootstrapDocument &document,
                               const string &quack_token);

void RegisterHugrNodeAgent(ExtensionLoader &loader, const shared_ptr<acl::PolicyStore> &store);

} // namespace hugr_node
} // namespace duckdb
