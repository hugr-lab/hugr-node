// Spec 006: the node process and its bootstrap.
//
// `duckdb -c "PRAGMA hugr_node_run"` is a platform node's entrypoint. The function reads the local part from the
// pod's environment (the way into tresor and the control plane - no credential), logs in to tresor with the node's
// workload identity, takes the bootstrap document from the control plane, trusts the extension repository by its
// discovery document, attaches the policy catalog with a secret from tresor, applies the cluster profile, locks the
// configuration, opens the doors and blocks. On SIGTERM it drains, ends the stragglers, stops the doors and returns:
// the CLI then exits 0, which is what gives the database its final checkpoint (duckdb-acl spec 084).
//
// Every statement comes from the plan (BootstrapPlan + hugr_node_profile_statements), which is pure and is what the
// tests and an operator read. The first failing step stops the bootstrap with the step named; nothing listens before
// the policy is loaded and the configuration is locked.

#include "hugr_node_agent.hpp"

#include "acl_cluster.hpp"
#include "acl_door_common.hpp"
#include "acl_node_label.hpp"
#include "acl_platform.hpp"
#include "acl_result_rows.hpp"
#include "acl_session_state.hpp"
#include "hugr_node_extension.hpp"
#include "hugr_node_extensions.hpp"
#include "hugr_node_heartbeat.hpp"
#include "hugr_node_notices.hpp"
#include "hugr_node_tick.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/pragma_function.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/extension_helper.hpp"
#include "duckdb/main/http/http_util.hpp"
#include "duckdb/main/secret/secret_manager.hpp"
#include "yyjson.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <set>
#include <thread>

namespace duckdb {
namespace hugr_node {

namespace {

//! The one run of this process and the signal that ends it. Process-wide by nature: a signal reaches the process, and
//! the node is one per process (a second PRAGMA hugr_node_run is refused). The handler only stores (async-signal-safe).
std::atomic<bool> g_running {false};
std::atomic<int> g_stop_signal {0};

extern "C" void HugrNodeOnSignal(int signal_number) {
	g_stop_signal.store(signal_number);
}

string Quoted(const string &value) {
	return "'" + StringUtil::Replace(value, "'", "''") + "'";
}

string Ident(const string &value) {
	return "\"" + StringUtil::Replace(value, "\"", "\"\"") + "\"";
}

//! a type or an extension name goes into a statement as written: a plain identifier, nothing else
void RequirePlainName(const string &value, const char *what) {
	if (value.empty()) {
		return;
	}
	for (auto c : value) {
		if (!(StringUtil::CharacterIsAlphaNumeric(c) || c == '_')) {
			throw InvalidInputException("hugr_node: the bootstrap document's %s \"%s\" is not a plain name", what,
			                            value);
		}
	}
}

string EnvOr(const char *name, const string &fallback = string()) {
	auto value = std::getenv(name);
	return value && *value ? string(value) : fallback;
}

int64_t ParseSeconds(const string &value, const char *name) {
	if (value.empty()) {
		return 25;
	}
	char *end = nullptr;
	auto parsed = std::strtoll(value.c_str(), &end, 10);
	if (!end || *end != '\0' || parsed < 0) {
		throw InvalidInputException("hugr_node: %s is a number of seconds, not \"%s\"", name, value);
	}
	return parsed;
}

//! spec 056: how long an ensure may wait for the orchestrator to fetch, verify and re-sign - 300 s by default
int64_t ParseEnsureTimeout(const string &value) {
	if (value.empty()) {
		return 300;
	}
	char *end = nullptr;
	auto parsed = std::strtoll(value.c_str(), &end, 10);
	if (!end || *end != '\0' || parsed < 1 || parsed > 86400) {
		throw InvalidInputException("hugr_node: HUGR_ENSURE_TIMEOUT is a number of seconds, 1..86400");
	}
	return parsed;
}

//! spec 056: spec 055's start - a node given any of them refuses to start, naming it
const char *const STALE_START_VARIABLES[] = {"HUGR_BOOT_DIR", "HUGR_REPOSITORIES", "HUGR_NODE_REPOSITORY",
                                             "HUGR_NODE_VERSION", "HUGR_HTTPFS_VERSION"};

bool AllDigits(const string &value) {
	return !value.empty() && value.size() < 20 &&
	       std::all_of(value.begin(), value.end(), [](char c) { return c >= '0' && c <= '9'; });
}

//! a finite size: a byte count (the Downward API's), a duckdb size ('600GiB') or a Kubernetes quantity's binary form
//! ('600Gi' - a volume's sizeLimit as written); invalid for anything else - unlimited, a percentage, a typo
optional_idx FiniteBytes(const string &value) {
	if (AllDigits(value)) {
		return std::strtoull(value.c_str(), nullptr, 10);
	}
	auto text = value;
	if (text.size() > 2 && text.back() == 'i' && string("KMGT").find(text[text.size() - 2]) != string::npos) {
		text += "B";
	}
	try {
		return DBConfig::ParseMemoryLimit(text);
	} catch (std::exception &) {
		return optional_idx();
	}
}

//! spec 010: a byte count from the pod; '' = 0. Below 1 MiB is no pod's size - a Downward API divisor other than 1
uint64_t ParseBytes(const string &value, const char *name) {
	if (value.empty()) {
		return 0;
	}
	auto parsed = FiniteBytes(value);
	if (!parsed.IsValid() || parsed.GetIndex() < MEBIBYTE) {
		throw InvalidInputException("hugr_node: %s is a size of at least 1 MiB - a byte count (the Downward API's, "
		                            "divisor 1) or a size like '600GiB' / '600Gi'",
		                            name);
	}
	return parsed.GetIndex();
}

//! spec 010: whole cores from the pod (the Downward API's requests.cpu with divisor 1 rounds up); '' = 0
uint64_t ParseCores(const string &value, const char *name) {
	if (value.empty()) {
		return 0;
	}
	auto parsed = AllDigits(value) && value.size() < 10 ? std::strtoull(value.c_str(), nullptr, 10) : 0;
	if (parsed == 0) {
		throw InvalidInputException("hugr_node: %s is a whole number of cores (the Downward API's, divisor 1)", name);
	}
	return parsed;
}

//! spec 060: the size's thread count (threads are not cores) - a whole number 1..1024; '' = 0 (the CPU decides)
uint64_t ParseThreads(const string &value, const char *name) {
	if (value.empty()) {
		return 0;
	}
	auto parsed = AllDigits(value) && value.size() < 5 ? std::strtoull(value.c_str(), nullptr, 10) : 0;
	if (parsed == 0 || parsed > 1024) {
		throw InvalidInputException("hugr_node: %s is a whole number of threads from 1 to 1024", name);
	}
	return parsed;
}

//! spec 010: what a profile item asks of an engine quantity - anything that is not a finite amount (unlimited, a
//! percentage, '1e3' threads, a typo) asks for everything, so the pod's ceiling cuts it: the ceiling fails closed
uint64_t RequestedAmount(EngineQuantity quantity, const string &value) {
	if (quantity == EngineQuantity::THREADS) {
		return AllDigits(value) && value.size() < 10 ? std::strtoull(value.c_str(), nullptr, 10)
		                                             : std::numeric_limits<uint64_t>::max();
	}
	auto parsed = FiniteBytes(value);
	return parsed.IsValid() ? parsed.GetIndex() : std::numeric_limits<uint64_t>::max();
}

string CutTresorScheme(const string &host) {
	return StringUtil::StartsWith(host, "tresor:") ? host.substr(7) : host;
}

string TrimSlash(string url) {
	while (!url.empty() && url.back() == '/') {
		url.pop_back();
	}
	return url;
}

//! spec 006: plain http to tresor is for a tresor-server on loopback only - a host and a port, nothing that could
//! send the request elsewhere (userinfo, a path); the value never reaches the error
void RequireLoopbackTresor(const string &tresor) {
	bool plain = tresor.find_first_of("@/?#\\ ") == string::npos;
	auto colon = tresor.rfind(':');
	auto host = colon == string::npos ? tresor : tresor.substr(0, colon);
	if (!plain || (host != "127.0.0.1" && host != "localhost" && host != "[::1]")) {
		throw InvalidInputException("hugr_node: HUGR_TRESOR_INSECURE_HTTP is for a tresor-server on loopback only - "
		                            "a host:port of 127.0.0.1, localhost or [::1]");
	}
}

//! spec 054: duckdb's own repository for a catalog's scanner the document does not list - mssql is a community
//! extension, the other scanners are core's. Spec 056: the source the store takes it from
string DefaultRepository(const string &extension) {
	return StringUtil::CIEquals(extension, "mssql") ? "community" : "core";
}

//! spec 056: the source of a catalog extension of the document's list - the one it names, else duckdb's own
string CatalogExtensionSource(const BootstrapDocument::CatalogExtension &extension) {
	return extension.repository.empty() ? DefaultRepository(extension.name) : extension.repository;
}

//! JSON helpers over duckdb's bundled yyjson
string StrField(duckdb_yyjson::yyjson_val *object, const char *field) {
	using namespace duckdb_yyjson; // NOLINT
	auto value = object ? yyjson_obj_get(object, field) : nullptr;
	return value && yyjson_is_str(value) ? string(yyjson_get_str(value)) : string();
}

struct JsonDoc {
	explicit JsonDoc(const string &text, const char *what) {
		doc = duckdb_yyjson::yyjson_read(text.c_str(), text.size(), 0);
		if (!doc || !duckdb_yyjson::yyjson_is_obj(duckdb_yyjson::yyjson_doc_get_root(doc))) {
			if (doc) {
				duckdb_yyjson::yyjson_doc_free(doc);
			}
			throw InvalidInputException("hugr_node: %s is not a JSON object", what);
		}
	}
	~JsonDoc() {
		duckdb_yyjson::yyjson_doc_free(doc);
	}
	duckdb_yyjson::yyjson_val *Root() const {
		return duckdb_yyjson::yyjson_doc_get_root(doc);
	}
	duckdb_yyjson::yyjson_doc *doc;
};

//! spec 015: an issuer's, a client's or a group's name goes into a management statement as an identifier - a plain
//! name of at most 63 (a resource group is named after a Kubernetes object: letters, digits, '-', '_')
void RequireFirstPolicyName(const string &value, const char *what) {
	bool plain = !value.empty() && value.size() <= 63 && std::all_of(value.begin(), value.end(), [](char c) {
		return StringUtil::CharacterIsAlphaNumeric(c) || c == '_' || c == '-';
	});
	if (!plain) {
		throw InvalidInputException("hugr_node: the bootstrap document's first_policy names %s \"%s\" that is not a "
		                            "plain name ([A-Za-z0-9_-], at most 63)",
		                            what, value);
	}
}

const char *FIRST_ADMIN_ROLE = "platform_admin";

[[noreturn]] void RefuseFirstPolicy(const char *what) {
	throw InvalidInputException("hugr_node: the bootstrap document's first_policy %s", what);
}

//! A namespace's or a ServiceAccount's name as Kubernetes takes one: lower-case letters, digits, '-' (an account's also
//! '.') - so neither can carry the ':' that parts a token's subject
bool KubernetesName(const string &value, size_t max, bool dots) {
	auto alnum = [](char c) {
		return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
	};
	return !value.empty() && value.size() <= max && alnum(value.front()) && alnum(value.back()) &&
	       std::all_of(value.begin(), value.end(), [&](char c) { return alnum(c) || c == '-' || (dots && c == '.'); });
}

//! spec 065: the cluster's issuer and the services whose ServiceAccounts it signs for; both optional, a service never
//! without the issuer. `out` holds the rest of the first policy already
void ParseServices(duckdb_yyjson::yyjson_val *object, FirstPolicy &out) {
	using namespace duckdb_yyjson; // NOLINT
	static constexpr size_t MAX_SERVICES = 16;
	size_t idx, max;
	yyjson_val *item;
	auto issuer = yyjson_obj_get(object, "cluster_issuer");
	if (issuer && !yyjson_is_null(issuer)) {
		if (!yyjson_is_obj(issuer)) {
			RefuseFirstPolicy("has a cluster_issuer that is not an object");
		}
		out.cluster_issuer_name = StrField(issuer, "name");
		RequireFirstPolicyName(out.cluster_issuer_name, "a cluster issuer");
		out.cluster_issuer_url = StrField(issuer, "url");
		if (!StringUtil::StartsWith(out.cluster_issuer_url, "https://") ||
		    StringUtil::Contains(out.cluster_issuer_url, "@")) {
			RefuseFirstPolicy("names a cluster_issuer url that is not an https URL without userinfo");
		}
		if (StringUtil::CIEquals(out.cluster_issuer_name, out.issuer_name) ||
		    out.cluster_issuer_url == out.issuer_url) {
			RefuseFirstPolicy("names one issuer twice - the cluster_issuer has the issuer's name or url");
		}
		auto is_private = yyjson_obj_get(issuer, "private");
		if (is_private && !yyjson_is_null(is_private) && !yyjson_is_bool(is_private)) {
			RefuseFirstPolicy("has a cluster_issuer whose private is not true or false");
		}
		out.cluster_issuer_private = is_private && yyjson_is_true(is_private);
		auto audiences = yyjson_obj_get(issuer, "audiences");
		if (audiences && yyjson_is_arr(audiences)) {
			yyjson_arr_foreach(audiences, idx, max, item) {
				if (!yyjson_is_str(item) || !*yyjson_get_str(item)) {
					RefuseFirstPolicy("has a cluster_issuer audience that is not a non-empty string");
				}
				out.cluster_audiences.emplace_back(yyjson_get_str(item));
			}
		}
		if (out.cluster_audiences.empty()) {
			RefuseFirstPolicy("names no cluster_issuer audiences - the services' tokens carry them");
		}
	}
	auto services = yyjson_obj_get(object, "services");
	if (!services || yyjson_is_null(services)) {
		return;
	}
	if (!yyjson_is_arr(services)) {
		RefuseFirstPolicy("has services that are not a list");
	}
	if (yyjson_arr_size(services) == 0) {
		return;
	}
	if (out.cluster_issuer_name.empty()) {
		RefuseFirstPolicy("names services without the cluster_issuer that signs their tokens");
	}
	if (yyjson_arr_size(services) > MAX_SERVICES) {
		RefuseFirstPolicy("names more than 16 services");
	}
	std::set<string> names, subjects, targets;
	for (auto &client : out.clients) {
		names.insert(client.name); // a service's client stands beside them
	}
	yyjson_arr_foreach(services, idx, max, item) {
		FirstPolicy::Service service;
		service.name = StrField(item, "name");
		RequireFirstPolicyName(service.name, "a service");
		if (service.name == FIRST_ADMIN_ROLE) {
			RefuseFirstPolicy("names a service platform_admin - that role is the administrators'");
		}
		if (!names.insert(service.name).second) {
			RefuseFirstPolicy("names a service twice, or as a client is named");
		}
		auto name_space = StrField(item, "namespace"), account = StrField(item, "service_account");
		if (!KubernetesName(name_space, 63, false) || !KubernetesName(account, 253, true)) {
			RefuseFirstPolicy("has a service whose namespace or service_account is not a Kubernetes name");
		}
		service.subject = "system:serviceaccount:" + name_space + ":" + account;
		// two clients for one account would accept the same token - the policy refuses it where it is used
		if (!subjects.insert(service.subject).second) {
			RefuseFirstPolicy("names two services for one service_account");
		}
		auto act_for = yyjson_obj_get(item, "act_for");
		std::set<string> seen;
		size_t ridx, rmax;
		yyjson_val *role;
		if (act_for && yyjson_is_arr(act_for)) {
			yyjson_arr_foreach(act_for, ridx, rmax, role) {
				string target = yyjson_is_str(role) ? yyjson_get_str(role) : "";
				RequireFirstPolicyName(target, "a role to act for");
				if (target == FIRST_ADMIN_ROLE) {
					RefuseFirstPolicy("has a service that acts for platform_admin - no pool acts for an administrator");
				}
				if (!seen.insert(target).second) {
					RefuseFirstPolicy("has a service that acts for one role twice");
				}
				targets.insert(target);
				service.act_for.push_back(target);
			}
		}
		if (service.act_for.empty()) {
			RefuseFirstPolicy("has a service without act_for - the roles whose users it runs statements for");
		}
		auto group = yyjson_obj_get(item, "group");
		if (group && !yyjson_is_null(group)) {
			service.group = StrField(item, "group");
			bool held = std::any_of(out.resource_groups.begin(), out.resource_groups.end(),
			                        [&](const FirstPolicy::Group &known) { return known.name == service.group; });
			if (!held) {
				RefuseFirstPolicy("has a service whose group is none of its resource_groups");
			}
		}
		out.services.push_back(std::move(service));
	}
	for (auto &service : out.services) {
		if (targets.count(service.name)) {
			RefuseFirstPolicy("has a service that acts for a service's role - a pool acts for users' roles");
		}
	}
}

//! spec 015: the first policy, every field required - a partial one would write an IdP nobody can sign in through
FirstPolicy ParseFirstPolicy(duckdb_yyjson::yyjson_val *object, const string &node_group) {
	using namespace duckdb_yyjson; // NOLINT
	auto refuse = RefuseFirstPolicy;
	if (!yyjson_is_obj(object)) {
		refuse("is not an object");
	}
	FirstPolicy out;
	auto issuer = yyjson_obj_get(object, "issuer");
	if (!issuer || !yyjson_is_obj(issuer)) {
		refuse("has no issuer");
	}
	out.issuer_name = StrField(issuer, "name");
	RequireFirstPolicyName(out.issuer_name, "an issuer");
	out.issuer_url = StrField(issuer, "url");
	// its keys are read by discovery from it, over https only (acl_jwks_locations); the value never reaches an error
	if (!StringUtil::StartsWith(out.issuer_url, "https://") || StringUtil::Contains(out.issuer_url, "@")) {
		refuse("names an issuer url that is not an https URL without userinfo");
	}
	out.roles_claim = StrField(issuer, "roles_claim");
	if (out.roles_claim.empty()) {
		refuse("names no issuer roles_claim - the claim that carries the administrators' value");
	}
	auto audiences = yyjson_obj_get(issuer, "audiences");
	size_t idx, max;
	yyjson_val *item;
	if (audiences && yyjson_is_arr(audiences)) {
		yyjson_arr_foreach(audiences, idx, max, item) {
			if (!yyjson_is_str(item) || !*yyjson_get_str(item)) {
				refuse("has an issuer audience that is not a non-empty string");
			}
			out.audiences.emplace_back(yyjson_get_str(item));
		}
	}
	if (out.audiences.empty()) {
		refuse("names no issuer audiences - the platform's tokens carry them");
	}
	// names compare as the policy compares them: exactly
	std::set<string> client_names, client_ids, group_names;
	auto clients = yyjson_obj_get(object, "clients");
	if (clients && yyjson_is_arr(clients)) {
		yyjson_arr_foreach(clients, idx, max, item) {
			FirstPolicy::Client client {StrField(item, "name"), StrField(item, "client_id")};
			RequireFirstPolicyName(client.name, "a client");
			if (client.client_id.empty()) {
				refuse("names a client without its client_id");
			}
			// two clients for one application would accept the same tokens - the policy refuses them
			if (!client_names.insert(client.name).second || !client_ids.insert(client.client_id).second) {
				refuse("names a client or a client_id twice");
			}
			// spec 063: a client people sign in with - the flows a door advertises for it, each once
			auto flows = yyjson_obj_get(item, "flows");
			if (flows && !yyjson_is_null(flows)) {
				if (!yyjson_is_arr(flows)) {
					refuse("has a client whose flows are not a list");
				}
				std::set<string> seen;
				size_t fidx, fmax;
				yyjson_val *flow;
				yyjson_arr_foreach(flows, fidx, fmax, flow) {
					string name = yyjson_is_str(flow) ? yyjson_get_str(flow) : "";
					if (name != "authcode" && name != "device" && name != "password") {
						refuse("has a client flow that is not authcode, device or password");
					}
					if (!seen.insert(name).second) {
						refuse("names a client flow twice");
					}
					client.flows.push_back(name);
				}
			}
			out.clients.push_back(std::move(client));
		}
	}
	if (out.clients.empty()) {
		refuse("names no client - the console's is how the administrator gets in");
	}
	out.administrators = StrField(object, "administrators");
	if (out.administrators.empty()) {
		refuse("names no administrators - the roles claim's value that makes the platform's administrator");
	}
	auto groups = yyjson_obj_get(object, "resource_groups");
	bool has_default = false, has_own = false;
	if (groups && yyjson_is_arr(groups)) {
		yyjson_arr_foreach(groups, idx, max, item) {
			FirstPolicy::Group group;
			group.name = StrField(item, "name");
			RequireFirstPolicyName(group.name, "a resource group");
			auto is_default = yyjson_is_obj(item) ? yyjson_obj_get(item, "default") : nullptr;
			if (is_default && !yyjson_is_bool(is_default)) {
				refuse("has a resource group whose default is not true or false");
			}
			group.is_default = is_default && yyjson_get_bool(is_default);
			if (group.is_default && has_default) {
				refuse("marks more than one resource group default");
			}
			has_default = has_default || group.is_default;
			if (!group_names.insert(group.name).second) {
				refuse("names a resource group twice");
			}
			has_own = has_own || group.name == node_group;
			out.resource_groups.push_back(std::move(group));
		}
	}
	// a node whose group the policy lacks refuses everyone and drains (spec 010)
	if (!has_own) {
		refuse("names no resource group for this node's group");
	}
	ParseServices(object, out);
	return out;
}

} // namespace

//===--------------------------------------------------------------------===//
// The local part
//===--------------------------------------------------------------------===//

AgentEnvironment AgentEnvironment::FromProcess() {
	AgentEnvironment env;
	env.tresor = CutTresorScheme(EnvOr("HUGR_TRESOR"));
	env.issuer = EnvOr("HUGR_IDENTITY_ISSUER");
	env.client_id = EnvOr("HUGR_IDENTITY_CLIENT_ID");
	env.scope = EnvOr("HUGR_IDENTITY_SCOPE");
	env.session_audience = EnvOr("HUGR_TRESOR_SESSION_AUDIENCE");
	env.assertion_file = EnvOr("HUGR_IDENTITY_ASSERTION_FILE");
	env.private_key_file = EnvOr("HUGR_IDENTITY_PRIVATE_KEY_FILE");
	env.key_id = EnvOr("HUGR_IDENTITY_KEY_ID");
	env.control_plane = TrimSlash(EnvOr("HUGR_CONTROL_PLANE"));
	env.ca_file = EnvOr("HUGR_CA_FILE");
	env.flight = EnvOr("HUGR_FLIGHT");
	env.flight_cert = EnvOr("HUGR_FLIGHT_CERT");
	env.flight_key = EnvOr("HUGR_FLIGHT_KEY");
	env.quack = EnvOr("HUGR_QUACK");
	env.quack_cert = EnvOr("HUGR_QUACK_CERT");
	env.quack_key = EnvOr("HUGR_QUACK_KEY");
	env.tds = EnvOr("HUGR_TDS");
	env.tds_cert = EnvOr("HUGR_TDS_CERT");
	env.tds_key = EnvOr("HUGR_TDS_KEY");
	env.drain_deadline = ParseSeconds(EnvOr("HUGR_DRAIN_DEADLINE"), "HUGR_DRAIN_DEADLINE");
	env.tresor_insecure_http = EnvOr("HUGR_TRESOR_INSECURE_HTTP") == "1";
	env.orchestrator = TrimSlash(EnvOr("HUGR_ORCHESTRATOR"));
	env.orchestrator_token_file = EnvOr("HUGR_ORCHESTRATOR_TOKEN_FILE");
	env.pod.memory = ParseBytes(EnvOr("HUGR_POD_MEMORY"), "HUGR_POD_MEMORY");
	env.pod.cpu = ParseCores(EnvOr("HUGR_POD_CPU"), "HUGR_POD_CPU");
	env.pod.threads = ParseThreads(EnvOr("HUGR_POD_THREADS"), "HUGR_POD_THREADS");
	env.pod.temp_size = ParseBytes(EnvOr("HUGR_TEMP_SIZE"), "HUGR_TEMP_SIZE");
	env.pod.temp_directory = EnvOr("HUGR_TEMP_DIRECTORY");
	env.extensions_dir = TrimSlash(EnvOr("HUGR_EXTENSIONS_DIR", env.extensions_dir));
	env.repository_dir = TrimSlash(EnvOr("HUGR_REPOSITORY_DIR", env.repository_dir));
	env.ensure_timeout = ParseEnsureTimeout(EnvOr("HUGR_ENSURE_TIMEOUT"));
	for (auto name : STALE_START_VARIABLES) {
		if (std::getenv(name)) {
			env.stale_start.push_back(name);
		}
	}
	return env;
}

AgentEnvironment AgentEnvironment::FromJson(const string &json) {
	JsonDoc doc(json, "the environment");
	auto root = doc.Root();
	AgentEnvironment env;
	env.tresor = CutTresorScheme(StrField(root, "HUGR_TRESOR"));
	env.issuer = StrField(root, "HUGR_IDENTITY_ISSUER");
	env.client_id = StrField(root, "HUGR_IDENTITY_CLIENT_ID");
	env.scope = StrField(root, "HUGR_IDENTITY_SCOPE");
	env.session_audience = StrField(root, "HUGR_TRESOR_SESSION_AUDIENCE");
	env.assertion_file = StrField(root, "HUGR_IDENTITY_ASSERTION_FILE");
	env.private_key_file = StrField(root, "HUGR_IDENTITY_PRIVATE_KEY_FILE");
	env.key_id = StrField(root, "HUGR_IDENTITY_KEY_ID");
	env.control_plane = TrimSlash(StrField(root, "HUGR_CONTROL_PLANE"));
	env.ca_file = StrField(root, "HUGR_CA_FILE");
	env.flight = StrField(root, "HUGR_FLIGHT");
	env.flight_cert = StrField(root, "HUGR_FLIGHT_CERT");
	env.flight_key = StrField(root, "HUGR_FLIGHT_KEY");
	env.quack = StrField(root, "HUGR_QUACK");
	env.quack_cert = StrField(root, "HUGR_QUACK_CERT");
	env.quack_key = StrField(root, "HUGR_QUACK_KEY");
	env.tds = StrField(root, "HUGR_TDS");
	env.tds_cert = StrField(root, "HUGR_TDS_CERT");
	env.tds_key = StrField(root, "HUGR_TDS_KEY");
	env.drain_deadline = ParseSeconds(StrField(root, "HUGR_DRAIN_DEADLINE"), "HUGR_DRAIN_DEADLINE");
	env.tresor_insecure_http = StrField(root, "HUGR_TRESOR_INSECURE_HTTP") == "1";
	env.orchestrator = TrimSlash(StrField(root, "HUGR_ORCHESTRATOR"));
	env.orchestrator_token_file = StrField(root, "HUGR_ORCHESTRATOR_TOKEN_FILE");
	env.pod.memory = ParseBytes(StrField(root, "HUGR_POD_MEMORY"), "HUGR_POD_MEMORY");
	env.pod.cpu = ParseCores(StrField(root, "HUGR_POD_CPU"), "HUGR_POD_CPU");
	env.pod.threads = ParseThreads(StrField(root, "HUGR_POD_THREADS"), "HUGR_POD_THREADS");
	env.pod.temp_size = ParseBytes(StrField(root, "HUGR_TEMP_SIZE"), "HUGR_TEMP_SIZE");
	env.pod.temp_directory = StrField(root, "HUGR_TEMP_DIRECTORY");
	auto extensions_dir = TrimSlash(StrField(root, "HUGR_EXTENSIONS_DIR"));
	auto repository_dir = TrimSlash(StrField(root, "HUGR_REPOSITORY_DIR"));
	if (!extensions_dir.empty()) {
		env.extensions_dir = extensions_dir;
	}
	if (!repository_dir.empty()) {
		env.repository_dir = repository_dir;
	}
	env.ensure_timeout = ParseEnsureTimeout(StrField(root, "HUGR_ENSURE_TIMEOUT"));
	for (auto name : STALE_START_VARIABLES) {
		if (duckdb_yyjson::yyjson_obj_get(root, name)) {
			env.stale_start.push_back(name);
		}
	}
	return env;
}

//! spec 078: the TDS door always encrypts, on localhost too
static void RequireTdsWhole(const AgentEnvironment &env) {
	auto certified = !env.tds_cert.empty() && !env.tds_key.empty();
	if (env.tds.empty() ? !env.tds_cert.empty() || !env.tds_key.empty() : !certified) {
		throw InvalidInputException("hugr_node: HUGR_TDS, HUGR_TDS_CERT and HUGR_TDS_KEY go together - the TDS door "
		                            "has no cleartext form");
	}
}

void AgentEnvironment::Validate() const {
	auto require = [](const string &value, const char *name) {
		if (value.empty()) {
			throw InvalidInputException("hugr_node: %s is not set", name);
		}
	};
	if (!stale_start.empty()) {
		throw InvalidInputException("hugr_node: %s belongs to spec 055's start, which spec 056 replaced - the pod "
		                            "mounts the extension set (HUGR_EXTENSIONS_DIR) and the discovery folder "
		                            "(HUGR_REPOSITORY_DIR); remove it from the environment",
		                            stale_start[0]);
	}
	for (auto folder : {std::make_pair(&extensions_dir, "HUGR_EXTENSIONS_DIR"),
	                    std::make_pair(&repository_dir, "HUGR_REPOSITORY_DIR")}) {
		if (!StringUtil::StartsWith(*folder.first, "/")) {
			throw InvalidInputException("hugr_node: %s is an absolute path", folder.second);
		}
	}
	if (extensions_dir == repository_dir || StringUtil::StartsWith(repository_dir, extensions_dir + "/") ||
	    StringUtil::StartsWith(extensions_dir, repository_dir + "/")) {
		// the key that checks the set must not come from where the set is written (spec 056)
		throw InvalidInputException("hugr_node: HUGR_EXTENSIONS_DIR and HUGR_REPOSITORY_DIR are two folders, "
		                            "neither inside the other - the key that checks the set is kept apart from it");
	}
	if (pod.temp_directory.empty() != (pod.temp_size == 0)) {
		throw InvalidInputException("hugr_node: HUGR_TEMP_DIRECTORY and HUGR_TEMP_SIZE go together - the spill "
		                            "volume's mount and its size");
	}
	if (Orchestrated()) {
		// spec 010: the orchestrator's document names tresor and the node's identity - one source per value
		auto refuse = [](const string &value, const char *name) {
			if (!value.empty()) {
				throw InvalidInputException("hugr_node: %s comes in the orchestrator's document when HUGR_ORCHESTRATOR "
				                            "is set - remove it from the environment",
				                            name);
			}
		};
		refuse(tresor, "HUGR_TRESOR");
		refuse(issuer, "HUGR_IDENTITY_ISSUER");
		refuse(client_id, "HUGR_IDENTITY_CLIENT_ID");
		refuse(scope, "HUGR_IDENTITY_SCOPE");
		refuse(session_audience, "HUGR_TRESOR_SESSION_AUDIENCE");
		refuse(control_plane, "HUGR_CONTROL_PLANE");
		// the bearer goes there: https, and no userinfo (a URL's value never reaches an error or a log)
		if (!StringUtil::StartsWith(orchestrator, "https://") || StringUtil::Contains(orchestrator, "@")) {
			throw InvalidInputException("hugr_node: HUGR_ORCHESTRATOR is an https URL without userinfo");
		}
		require(orchestrator_token_file, "HUGR_ORCHESTRATOR_TOKEN_FILE");
		if (assertion_file.empty() == private_key_file.empty()) {
			throw InvalidInputException("hugr_node: the node's identity is HUGR_IDENTITY_ASSERTION_FILE (the projected "
			                            "service-account token) or, for development only, "
			                            "HUGR_IDENTITY_PRIVATE_KEY_FILE - exactly one of them");
		}
		require(flight, "HUGR_FLIGHT");
		if (flight_cert.empty() != flight_key.empty()) {
			throw InvalidInputException("hugr_node: HUGR_FLIGHT_CERT and HUGR_FLIGHT_KEY go together");
		}
		if (quack_cert.empty() != quack_key.empty()) {
			throw InvalidInputException("hugr_node: HUGR_QUACK_CERT and HUGR_QUACK_KEY go together");
		}
		RequireTdsWhole(*this);
		return;
	}
	require(tresor, "HUGR_TRESOR");
	require(issuer, "HUGR_IDENTITY_ISSUER");
	require(client_id, "HUGR_IDENTITY_CLIENT_ID");
	if (assertion_file.empty() == private_key_file.empty()) {
		throw InvalidInputException("hugr_node: the node's identity is HUGR_IDENTITY_ASSERTION_FILE (the projected "
		                            "service-account token) or, for development only, HUGR_IDENTITY_PRIVATE_KEY_FILE - "
		                            "exactly one of them");
	}
	if (tresor_insecure_http) {
		RequireLoopbackTresor(tresor);
	}
	require(control_plane, "HUGR_CONTROL_PLANE");
	if (!StringUtil::StartsWith(control_plane, "https://") || StringUtil::Contains(control_plane, "@")) {
		throw InvalidInputException("hugr_node: HUGR_CONTROL_PLANE is an https URL without userinfo");
	}
	require(flight, "HUGR_FLIGHT");
	if (flight_cert.empty() != flight_key.empty()) {
		throw InvalidInputException("hugr_node: HUGR_FLIGHT_CERT and HUGR_FLIGHT_KEY go together");
	}
	if (quack_cert.empty() != quack_key.empty()) {
		throw InvalidInputException("hugr_node: HUGR_QUACK_CERT and HUGR_QUACK_KEY go together");
	}
	RequireTdsWhole(*this);
}

//===--------------------------------------------------------------------===//
// The bootstrap document
//===--------------------------------------------------------------------===//

BootstrapDocument BootstrapDocument::Parse(const string &json) {
	using namespace duckdb_yyjson; // NOLINT
	JsonDoc doc(json, "the bootstrap document");
	auto root = doc.Root();
	BootstrapDocument out;
	auto version = yyjson_obj_get(root, "version");
	if (!version || !yyjson_is_int(version)) {
		throw InvalidInputException("hugr_node: the bootstrap document has no version");
	}
	out.version = yyjson_get_sint(version);
	if (out.version != 1 && out.version != 2) {
		throw InvalidInputException(
		    "hugr_node: the bootstrap document's version %lld is not one this node reads (1, 2)",
		    static_cast<long long>(out.version));
	}
	out.node_group = StrField(root, "node_group");
	if (out.version == 2) {
		// spec 010: the orchestrator's - the node's label (its pod), tresor and the node's identity in the IdP
		out.node_label = StrField(root, "node_label");
		if (!acl::ValidNodeLabel(out.node_label)) {
			throw InvalidInputException(
			    "hugr_node: the bootstrap document (version 2) names no node_label that is a DNS "
			    "label ([a-z0-9-], at most 63) - the node's sessions carry it (duckdb-acl spec "
			    "134)");
		}
		if (out.node_group.empty()) {
			throw InvalidInputException("hugr_node: the bootstrap document (version 2) names no node_group - an "
			                            "orchestrated node always belongs to its group");
		}
		auto tresor = yyjson_obj_get(root, "tresor");
		auto identity = tresor && yyjson_is_obj(tresor) ? yyjson_obj_get(tresor, "identity") : nullptr;
		out.tresor_host = CutTresorScheme(StrField(tresor, "host"));
		out.tresor_issuer = StrField(identity, "issuer");
		out.tresor_client_id = StrField(identity, "client_id");
		out.tresor_scope = StrField(identity, "scope");
		out.tresor_session_audience = StrField(tresor, "session_audience"); // spec 066
		if (out.tresor_host.empty() || out.tresor_issuer.empty() || out.tresor_client_id.empty()) {
			throw InvalidInputException("hugr_node: the bootstrap document (version 2) names no tresor host, issuer "
			                            "and client_id - the node logs in to tresor with them");
		}
		auto heartbeat = yyjson_obj_get(root, "heartbeat");
		auto interval = heartbeat && yyjson_is_obj(heartbeat) ? yyjson_obj_get(heartbeat, "interval_seconds") : nullptr;
		if (interval && !yyjson_is_int(interval)) {
			throw InvalidInputException("hugr_node: the bootstrap document's heartbeat interval_seconds is a whole "
			                            "number of seconds");
		}
		if (interval) {
			out.heartbeat_interval = yyjson_get_sint(interval);
		}
		if (out.heartbeat_interval < 1 || out.heartbeat_interval > 3600) {
			throw InvalidInputException(
			    "hugr_node: the bootstrap document's heartbeat interval_seconds is 1..3600, not "
			    "%lld",
			    static_cast<long long>(out.heartbeat_interval));
		}
		// spec 015: the platform's first policy, when the operator's platform names one
		auto first_policy = yyjson_obj_get(root, "first_policy");
		if (first_policy && !yyjson_is_null(first_policy)) {
			out.first_policy = ParseFirstPolicy(first_policy, out.node_group);
			out.has_first_policy = true;
		}
	}
	// spec 056: the node trusts the platform's repository alone - a document naming another one is refused, so a
	// node never creates a repository from what it is served
	auto repository = yyjson_obj_get(root, "repository");
	if (repository && !yyjson_is_null(repository)) {
		throw InvalidInputException("hugr_node: the bootstrap document names a repository - a node trusts the "
		                            "platform's repository alone, created from its mounted discovery folder (spec "
		                            "056); the document lists the platform's extension sources under `extensions`");
	}
	auto extensions_section = yyjson_obj_get(root, "extensions");
	if (!extensions_section || !yyjson_is_obj(extensions_section)) {
		throw InvalidInputException("hugr_node: the bootstrap document has no extensions - {\"repository\": "
		                            "\"platform\", \"sources\": [...]} (spec 056)");
	}
	if (StrField(extensions_section, "repository") != PLATFORM_REPOSITORY) {
		throw InvalidInputException("hugr_node: the bootstrap document's extensions name the repository \"%s\" - a "
		                            "node installs and loads from \"platform\" alone (spec 056)",
		                            StrField(extensions_section, "repository"));
	}
	auto sources = yyjson_obj_get(extensions_section, "sources");
	if (!sources || !yyjson_is_arr(sources)) {
		throw InvalidInputException("hugr_node: the bootstrap document's extensions list no sources");
	}
	{
		size_t idx, max;
		yyjson_val *source;
		yyjson_arr_foreach(sources, idx, max, source) {
			if (!yyjson_is_str(source) || !*yyjson_get_str(source)) {
				throw InvalidInputException("hugr_node: the bootstrap document's extension sources are names");
			}
			string source_name = yyjson_get_str(source);
			RequirePlainName(source_name, "extension source");
			if (IsPlatformSource(out.extension_sources, source_name)) {
				throw InvalidInputException("hugr_node: the bootstrap document lists the extension source \"%s\" twice",
				                            source_name);
			}
			out.extension_sources.push_back(source_name);
		}
	}
	auto catalog = yyjson_obj_get(root, "catalog");
	if (!catalog || !yyjson_is_obj(catalog)) {
		throw InvalidInputException("hugr_node: the bootstrap document has no catalog");
	}
	if (out.version == 1) {
		out.catalog_type = StrField(catalog, "type");
		out.catalog_extension = StrField(catalog, "extension");
		out.catalog_path = StrField(catalog, "path");
	}
	// version 2: the reserved secret's own type is the catalog's (the owner, 2026-10-17), read at the run
	out.catalog_secret = StrField(catalog, "secret");
	auto extensions = yyjson_obj_get(catalog, "extensions");
	if (extensions && !yyjson_is_null(extensions)) {
		if (!yyjson_is_arr(extensions)) {
			throw InvalidInputException("hugr_node: the bootstrap document's catalog extensions are a list");
		}
		size_t idx, max;
		yyjson_val *item;
		yyjson_arr_foreach(extensions, idx, max, item) {
			if (!yyjson_is_obj(item)) {
				throw InvalidInputException("hugr_node: the bootstrap document's catalog extensions are objects - "
				                            "{\"name\", \"repository\", \"version\"}");
			}
			BootstrapDocument::CatalogExtension extension {StrField(item, "name"), StrField(item, "repository"),
			                                               StrField(item, "version")};
			if (extension.name.empty()) {
				throw InvalidInputException("hugr_node: a catalog extension of the bootstrap document has no name");
			}
			RequirePlainName(extension.name, "catalog extension");
			RequirePlainName(extension.repository, "catalog extension's repository");
			for (auto c : extension.version) {
				if (!(StringUtil::CharacterIsAlphaNumeric(c) || c == '.' || c == '-' || c == '_')) {
					throw InvalidInputException(
					    "hugr_node: the bootstrap document's catalog extension version \"%s\" is not a version",
					    extension.version);
				}
			}
			out.catalog_extensions.push_back(std::move(extension));
		}
	}
	auto schema = StrField(catalog, "schema");
	if (!schema.empty()) {
		out.catalog_schema = schema;
	}
	// spec 017: the canary's flag - the operator's alone, never a node's own decision
	auto migrate = yyjson_obj_get(catalog, "migrate");
	if (migrate && !yyjson_is_null(migrate)) {
		if (!yyjson_is_bool(migrate)) {
			throw InvalidInputException("hugr_node: the bootstrap document's catalog migrate is true or false");
		}
		out.catalog_migrate = yyjson_get_bool(migrate);
	}
	// spec 059: the one node that prepares an empty catalog - the operator's word too (hugr-platform spec 026)
	auto initialize = yyjson_obj_get(catalog, "initialize");
	if (initialize && !yyjson_is_null(initialize)) {
		if (!yyjson_is_bool(initialize)) {
			throw InvalidInputException("hugr_node: the bootstrap document's catalog initialize is true or false");
		}
		out.catalog_initialize = yyjson_get_bool(initialize);
	}
	if (out.catalog_initialize && out.catalog_migrate) {
		throw InvalidInputException("hugr_node: the bootstrap document's catalog is to be initialized or migrated, "
		                            "never both");
	}
	if (out.version == 1 && out.catalog_type.empty()) {
		throw InvalidInputException("hugr_node: the bootstrap document's catalog has no type");
	}
	if (out.catalog_secret.empty()) {
		throw InvalidInputException("hugr_node: the bootstrap document's catalog names no secret - the node reaches "
		                            "its policy catalog with a secret from tresor");
	}
	RequirePlainName(out.catalog_type, "catalog type");
	RequirePlainName(out.catalog_extension, "catalog extension");
	// spec 056: a catalog extension comes from one of the platform's sources - the one it names, or duckdb's own
	// for its scanner (spec 054); an unknown one is refused before anything is asked
	for (auto &extension : out.catalog_extensions) {
		auto source = CatalogExtensionSource(extension);
		if (!IsPlatformSource(out.extension_sources, source)) {
			throw InvalidInputException(
			    "hugr_node: the bootstrap document's catalog extension \"%s\" comes from \"%s\", "
			    "which is not one of the platform's extension sources (%s)",
			    extension.name, source, SourcesText(out.extension_sources));
		}
	}
	if (!out.catalog_extension.empty() &&
	    !IsPlatformSource(out.extension_sources, DefaultRepository(out.catalog_extension))) {
		throw InvalidInputException("hugr_node: the catalog's extension \"%s\" comes from \"%s\", which is not one of "
		                            "the platform's extension sources (%s)",
		                            out.catalog_extension, DefaultRepository(out.catalog_extension),
		                            SourcesText(out.extension_sources));
	}
	return out;
}

//===--------------------------------------------------------------------===//
// The plan
//===--------------------------------------------------------------------===//

namespace {

const char *POLICY_ALIAS = "hugr_policy";
const char *TRESOR_ALIAS = "hugr_tresor";
const char *IDENTITY_SECRET = "hugr_node_identity";
//! spec 053: where duckdb's local_file storage would keep secrets - a path under a file, where no directory can be
//! made: the storage holds nothing and refuses every write, so nothing of a secret reaches the node's disk
const char *NO_LOCAL_SECRETS = "/dev/null/hugr-node-keeps-no-secrets";

vector<PlanStep> HardeningSteps(const AgentEnvironment &env) {
	vector<PlanStep> steps;
	auto add = [&](const string &sql) {
		steps.push_back({"1 hardening", sql});
	};
	add("SET GLOBAL allow_extension_repositories = 'allowed'");
	add("SET GLOBAL autoinstall_known_extensions = false");
	add("SET GLOBAL autoload_known_extensions = false");
	// spec 053: persistent secrets stay allowed - duckdb checks that switch for every persistent storage, the secrets
	// service's too (a native user, a principal's CREATE SECRET, tresor's CREATE / DROP IN and REFRESH auto write
	// there); what must hold none is the node's disk, so local_file gets a directory that cannot exist
	add("SET GLOBAL secret_directory = " + Quoted(NO_LOCAL_SECRETS));
	// spec 056: the set is the node's one extension directory (read-only; HARDENING_SETTINGS and step 7's lock keep
	// it), and the platform's repository is the one it trusts, its key read from the local discovery folder - the start
	// script set both before httpfs loaded; set again here, so a node started without it (a build that links httpfs
	// and hugr_node) runs the same. OR REPLACE: every start reads the key again
	add("SET GLOBAL extension_directories = [" + Quoted(env.extensions_dir) + "]");
	add("CREATE OR REPLACE EXTENSION REPOSITORY " + string(PLATFORM_REPOSITORY) + " WITH PREFIX " +
	    Quoted(env.repository_dir));
	// every request of tresor's - discovery, the IdP, the service - through duckdb's HTTP client, which verifies
	// against ca_cert_file; tresor's builtin client trusts only the system roots (reported to tresor 2026-10-15)
	add("SET GLOBAL tresor_http_client = 'duckdb'");
	// spec 010: whichever HTTP client serves a request, it verifies the server (httplib's own default does not)
	add("SET GLOBAL enable_server_cert_verification = true");
	// spec 043: the load report over the Flight Handshake `node-load` (and /metrics on the quack listener) - only to a
	// bearer holding `observe` (acl_observe_unauthenticated stays off, and the lock keeps it so); the console reads a
	// node's report there, which opens no session, so looking at a node never moves its idle_since
	add("SET GLOBAL acl_metrics_endpoint = true");
	// spec 057: with an orchestrator the platform tells the node of every policy write (PolicyNoticeRelay), so acl
	// reads the store only when told; a standalone node has nobody to tell it and keeps acl's poll
	if (env.Orchestrated()) {
		add("SET GLOBAL acl_policy_notices = true");
	}
	if (!env.ca_file.empty()) {
		add("SET GLOBAL ca_cert_file = " + Quoted(env.ca_file));
	}
	// spec 010: where the node spills is the pod's spill volume (temp_directory is a hardening setting)
	if (!env.pod.temp_directory.empty()) {
		add("SET GLOBAL temp_directory = " + Quoted(env.pod.temp_directory));
	}
	return steps;
}

vector<PlanStep> TresorSteps(const AgentEnvironment &env) {
	vector<string> params = {"TYPE tresor", "SCOPE " + Quoted("tresor:" + env.tresor)};
	if (env.DevIdentity()) {
		params.push_back("FLOW 'client_credentials'");
	} else {
		params.push_back("FLOW 'federated'");
	}
	params.push_back("ISSUER " + Quoted(env.issuer));
	params.push_back("CLIENT_ID " + Quoted(env.client_id));
	if (env.DevIdentity()) {
		params.push_back("PRIVATE_KEY_FILE " + Quoted(env.private_key_file));
		if (!env.key_id.empty()) {
			params.push_back("KEY_ID " + Quoted(env.key_id));
		}
	} else {
		params.push_back("ASSERTION_FILE " + Quoted(env.assertion_file));
	}
	if (!env.scope.empty()) {
		params.push_back("OAUTH_SCOPE " + Quoted(env.scope));
	}
	// spec 066: only the operator's word sends a session's own token out, and only one meant for the audience named
	auto acting = env.session_audience.empty() ? string()
	                                           : ", EXCHANGE 'none', EXCHANGE_AUDIENCE " + Quoted(env.session_audience);
	return {{"2 tresor", "CREATE SECRET " + string(IDENTITY_SECRET) + " (" + StringUtil::Join(params, ", ") + ")"},
	        {"2 tresor", "ATTACH " + Quoted("tresor:" + env.tresor) + " AS " + TRESOR_ALIAS + " (SECRET " +
	                         IDENTITY_SECRET + ", ACT_FOR_SESSIONS true" + acting +
	                         (env.tresor_insecure_http ? ", INSECURE_HTTP true" : "") + ")"}};
}

string DocumentFetchSql(const AgentEnvironment &env) {
	return "SELECT content FROM read_text(" + Quoted(env.control_plane + "/v1/bootstrap") + ")";
}

//! spec 010: the orchestrated entry's document is fetched with the pod's own token, not by a statement - the plan
//! shows what is asked
string DocumentFetchNote(const AgentEnvironment &env) {
	return "-- GET " + env.orchestrator + "/v1/bootstrap with Authorization: Bearer <the content of " +
	       env.orchestrator_token_file + ">";
}

//! spec 010: what to set where an extension a secret type needs is the catalog's
const char *CATALOG_TYPE_NOTE = "<the secret's type>";

//! spec 056: the catalog's extensions, each with its source - the document's list in its order, else (spec 054) the
//! type's scanner; for a version 2 document without a list, the scanner is known only once the secret's type is read
//! (ResolveCatalogType)
vector<BootstrapDocument::CatalogExtension> CatalogExtensionsOf(const BootstrapDocument &doc) {
	vector<BootstrapDocument::CatalogExtension> out;
	if (!doc.catalog_extensions.empty()) {
		for (auto &extension : doc.catalog_extensions) {
			out.push_back({extension.name, CatalogExtensionSource(extension), extension.version});
		}
	} else if (!doc.catalog_extension.empty()) {
		out.push_back({doc.catalog_extension, DefaultRepository(doc.catalog_extension), string()});
	}
	return out;
}

//! spec 056: what POST /v1/extensions asks for an extension, as the plan shows it (the node's duckdb version and
//! platform go with it)
string EnsureNote(const AgentEnvironment &env, const EnsureRequest &request) {
	return "-- POST " + env.orchestrator + "/v1/extensions: ensure " + request.name + " from " + request.source +
	       (request.version.empty() ? string() : " version " + request.version) +
	       " in the store, for this node's duckdb and platform";
}

//! spec 056: an extension from the store - ensured first when an orchestrator is there, then installed (a no-op on the
//! set's file) and loaded FROM platform, whatever source it names: the set holds one build of it, so no VERSION
vector<PlanStep> StoreExtensionSteps(const AgentEnvironment &env, const string &step,
                                     const BootstrapDocument::CatalogExtension &extension) {
	vector<PlanStep> steps;
	if (env.Orchestrated()) {
		steps.push_back({step, EnsureNote(env, {extension.name, extension.repository, extension.version, false})});
	}
	steps.push_back({step, "INSTALL " + Ident(extension.name) + " FROM " + PLATFORM_REPOSITORY});
	steps.push_back({step, "LOAD " + Ident(extension.name) + " FROM " + PLATFORM_REPOSITORY});
	return steps;
}

vector<PlanStep> CatalogExtensionSteps(const AgentEnvironment &env, const BootstrapDocument &doc) {
	vector<PlanStep> steps;
	for (auto &extension : CatalogExtensionsOf(doc)) {
		for (auto &step : StoreExtensionSteps(env, "5 policy catalog", extension)) {
			steps.push_back(step);
		}
	}
	if (steps.empty() && doc.catalog_type.empty()) {
		// spec 010 (version 2): the reserved secret's own type is the catalog's - read from tresor's descriptor at the
		// run, and its scanner taken from the store (spec 056: its source core, community for mssql)
		steps.push_back({"5 policy catalog", "-- the catalog's type: the type of secret " + Quoted(doc.catalog_secret) +
		                                         " in duckdb_secrets(), its scanner from the store (source core; "
		                                         "community for mssql)"});
	}
	return steps;
}

//! spec 073: a node that dies with no goodbye (its machine lost, its pod killed) may hold a policy write open;
//! PostgreSQL keeps the lock until it finds the connection dead - two hours by default - and every node's policy write
//! waits on it. The node asks the server, for its own sessions, to find that out within half a minute. A path that
//! carries options of its own, or is a URI, is the operator's as written
string CatalogPathOf(const BootstrapDocument &doc) {
	auto &path = doc.catalog_path;
	if (doc.catalog_type != "postgres" || StringUtil::Contains(path, "options") || StringUtil::Contains(path, "://")) {
		return path;
	}
	return path + (path.empty() ? "" : " ") +
	       "options='-c tcp_keepalives_idle=10 -c tcp_keepalives_interval=5 -c tcp_keepalives_count=3'";
}

vector<PlanStep> CatalogAttachSteps(const BootstrapDocument &doc) {
	vector<PlanStep> steps;
	steps.push_back({"5 policy catalog", "ATTACH " + Quoted(CatalogPathOf(doc)) + " AS " + POLICY_ALIAS + " (TYPE " +
	                                         (doc.catalog_type.empty() ? string(CATALOG_TYPE_NOTE) : doc.catalog_type) +
	                                         ", SECRET " + Ident(doc.catalog_secret) + ")"});
	if (!doc.node_group.empty()) {
		steps.push_back({"5 policy catalog", "SET GLOBAL acl_node_group = " + Quoted(doc.node_group)});
	}
	if (!doc.node_label.empty()) {
		// duckdb-acl spec 134: the name the node's sessions carry, for the front
		steps.push_back({"5 policy catalog", "SET GLOBAL acl_node_label = " + Quoted(doc.node_label)});
	}
	return steps;
}

//! the policy opened from the attached catalog; `init` (spec 015) creates its schema in an empty database - only
//! there: init never migrates, and a catalog that has its schema is opened as any node opens it
PlanStep UseCatalogStep(const BootstrapDocument &doc, bool init) {
	return {"5 policy catalog", "SELECT acl_use_db(" + Quoted(POLICY_ALIAS) + ", " + Quoted(doc.catalog_schema) +
	                                (init ? ", true" : "") + ")"};
}

//! spec 015: what decides whether the catalog's schema is created - shown by the plan, read by the run
string CatalogSchemaSql(const BootstrapDocument &doc) {
	return "SELECT count(*) FROM duckdb_tables() WHERE database_name = " + Quoted(POLICY_ALIAS) +
	       " AND schema_name = " + Quoted(doc.catalog_schema) + " AND table_name = 'meta'";
}

//! spec 017: the canary migrates the catalog to its build's schema before it opens it (acl's own steps, one
//! transaction; a catalog at the build's version answers "already")
PlanStep MigrateCatalogStep(const BootstrapDocument &doc) {
	return {"5 policy catalog",
	        "SELECT acl_migrate_catalog(" + Quoted(POLICY_ALIAS) + ", " + Quoted(doc.catalog_schema) + ")"};
}

const char *FIRST_POLICY_STEP = "5 first policy";

//! spec 015: what decides whether the first policy is written - shown by the plan, read by the run
string FirstPolicyGateNote(const BootstrapDocument &doc) {
	auto &cluster = doc.first_policy.cluster_issuer_name;
	return "-- only while the catalog lists no role mapping (acl_role_mappings()) and no issuer but " +
	       Ident(doc.first_policy.issuer_name) + (cluster.empty() ? "" : " and " + Ident(cluster)) +
	       " (acl_issuers()); a resource group it holds is kept as it is";
}

//! spec 015: the first policy's statements, the anonymous hatch open for them alone. Each one is IF NOT EXISTS or an
//! upsert of the same value, so a write that stopped part-way is completed by the next start; the mappings are last:
//! the gate closes only when the whole policy is in. A group the catalog already holds is not re-created (a re-create
//! replaces its limits)
vector<PlanStep> FirstPolicySteps(const BootstrapDocument &doc, const std::set<string> &held_groups) {
	auto &policy = doc.first_policy;
	vector<PlanStep> steps;
	auto add = [&](const string &sql) {
		steps.push_back({FIRST_POLICY_STEP, sql});
	};
	auto quoted_list = [](const vector<string> &values) {
		vector<string> out;
		for (auto &value : values) {
			out.push_back(Quoted(value));
		}
		return "(" + StringUtil::Join(out, ", ") + ")";
	};
	add("SET GLOBAL acl_allow_anonymous_admin = true");
	add("ACL ADMIN CREATE ROLE IF NOT EXISTS " + string(FIRST_ADMIN_ROLE));
	add("ACL ADMIN GRANT ADMIN cluster TO ROLE " + string(FIRST_ADMIN_ROLE));
	add("ACL ADMIN GRANT ADMIN policy TO ROLE " + string(FIRST_ADMIN_ROLE));
	// the owner (2026-10-20): the platform's administrator hands out administration and holds the break-glass door
	add("ACL ADMIN GRANT ADMIN passthrough TO ROLE " + string(FIRST_ADMIN_ROLE));
	for (auto &group : policy.resource_groups) {
		if (!held_groups.count(group.name)) {
			add("ACL ADMIN CREATE RESOURCE GROUP " + Ident(group.name) + (group.is_default ? " DEFAULT" : ""));
		}
		add("ACL ADMIN GRANT RESOURCE GROUP " + Ident(group.name) + " TO ROLE " + FIRST_ADMIN_ROLE);
	}
	add("ACL ADMIN CREATE ISSUER IF NOT EXISTS " + Ident(policy.issuer_name) + " URL " + Quoted(policy.issuer_url));
	// a token counts only when the application asked for it (AZP); its roles are the mapped values of the claim. A
	// client people sign in with (spec 063) also carries its id and flows, which the doors advertise
	for (auto &client : policy.clients) {
		string sign_in;
		if (!client.flows.empty()) {
			sign_in =
			    " CLIENT ID " + Quoted(client.client_id) + " FLOWS (" + StringUtil::Join(client.flows, ", ") + ")";
		}
		add("ACL ADMIN CREATE CLIENT IF NOT EXISTS " + Ident(client.name) + " ISSUER " + Ident(policy.issuer_name) +
		    " AUDIENCES " + quoted_list(policy.audiences) + " AZP (" + Quoted(client.client_id) + ") ROLES FROM (" +
		    Quoted(policy.roles_claim) + ")" + sign_in);
	}
	// spec 065: the cluster's issuer and its services - before the mappings, which close the gate
	if (!policy.cluster_issuer_name.empty()) {
		add("ACL ADMIN CREATE ISSUER IF NOT EXISTS " + Ident(policy.cluster_issuer_name) + " URL " +
		    Quoted(policy.cluster_issuer_url) + (policy.cluster_issuer_private ? " KUBERNETES" : ""));
	}
	// a pool acts only for roles that exist: they are created bare, the administrator gives them their grants
	std::set<string> targets;
	for (auto &service : policy.services) {
		for (auto &role : service.act_for) {
			if (targets.insert(role).second) {
				add("ACL ADMIN CREATE ROLE IF NOT EXISTS " + Ident(role));
			}
		}
	}
	for (auto &service : policy.services) {
		vector<string> act_for;
		for (auto &role : service.act_for) {
			act_for.push_back(Ident(role));
		}
		auto role = Ident(service.name);
		add("ACL ADMIN CREATE ROLE IF NOT EXISTS " + role);
		add("ACL ADMIN ALTER ROLE " + role + " SET ACT FOR ROLES (" + StringUtil::Join(act_for, ", ") + ")");
		if (!service.group.empty()) {
			add("ACL ADMIN GRANT RESOURCE GROUP " + Ident(service.group) + " TO ROLE " + role);
		}
		// exactly this account's tokens, for the nodes' audience; the role is the client's, never the token's to say
		add("ACL ADMIN CREATE CLIENT IF NOT EXISTS " + role + " ISSUER " + Ident(policy.cluster_issuer_name) +
		    " AUDIENCES " + quoted_list(policy.cluster_audiences) + " REQUIRE (sub = " + Quoted(service.subject) +
		    ") ROLES CONSTANT (" + Quoted(service.name) + ")");
	}
	// a role holding an admin scope is reached only through a client's own mapping (duckdb-acl spec 095)
	for (auto &client : policy.clients) {
		add("ACL ADMIN MAP CLAIM " + Quoted(policy.administrators) + " FROM CLIENT " + Ident(client.name) +
		    " TO ROLE " + FIRST_ADMIN_ROLE);
	}
	add("SET GLOBAL acl_allow_anonymous_admin = false");
	return steps;
}

//! spec 010: the engine's defaults from the pod, before the profile
vector<PlanStep> EngineSteps(const AgentEnvironment &env) {
	vector<PlanStep> steps;
	for (auto &setting : EngineDefaults(env.pod)) {
		steps.push_back({"6 engine", "SET GLOBAL " + setting.name + " = " + Quoted(setting.value)});
	}
	// spec 078: a role that states no doors has the platform's two (acl's own default is Flight alone). The TDS door is
	// a role's by name: ALTER ROLE ... SET DOORS
	steps.push_back({"6 engine", "SET GLOBAL acl_default_doors = 'flight,quack'"});
	return steps;
}

//! spec 061: what the lock leaves to SQL that runs as the node and to nobody else - a session script's per-session
//! memory cap, how the session's reads share the pool (specs 076, 077), what one operator may hold and how large a
//! Flight read's batches are (spec 079). acl refuses a principal's SET of them (they are not on PORTABLE_SETTINGS), so
//! only a boot or session script, or ACL NATIVE, sets them; a moved session does not carry them, its script runs again
//! where it lands
constexpr const char *NODE_SESSION_SETTINGS[] = {
    "operator_memory_limit", "acl_read_buffers_per_thread", "acl_read_free_percent", "acl_read_max_percent",
    "acl_read_warmup",       "acl_operator_memory_limit",   "acl_flight_batch_bytes"};

//! spec 048: the lock leaves a client what spec 068 lets it SET on its own session - acl's one list (the session
//! state's PORTABLE_SETTINGS, what a moved session carries) - and the node's own scripts spec 061's settings, nothing
//! more: without it a locked node refused a client's SET TimeZone. duckdb's lock knows no scope, so the list is open
//! to SET GLOBAL too - by whoever runs SQL as the node
vector<PlanStep> LockSteps() {
	string names;
	for (auto name : acl::PORTABLE_SETTINGS) {
		names += (names.empty() ? "" : ", ") + Quoted(name);
	}
	for (auto name : NODE_SESSION_SETTINGS) {
		names += ", " + Quoted(name);
	}
	return {{"7 lock", "SET GLOBAL allowed_configs = [" + names + "]"},
	        {"7 lock", "SET GLOBAL lock_configuration = true"}};
}

vector<PlanStep> ServeSteps(const AgentEnvironment &env, const string &quack_token) {
	vector<PlanStep> steps;
	auto flight = env.flight_cert.empty() ? "SELECT acl_flight_serve(" + Quoted(env.flight) + ")"
	                                      : "SELECT acl_flight_serve(" + Quoted(env.flight) + ", " +
	                                            Quoted(env.flight_cert) + ", " + Quoted(env.flight_key) + ")";
	steps.push_back({"8 serve", flight});
	if (!env.quack.empty()) {
		auto quack = env.quack_cert.empty()
		                 ? "SELECT acl_quack_serve(" + Quoted(env.quack) + ", " + Quoted(quack_token) + ")"
		                 : "SELECT acl_quack_serve(" + Quoted(env.quack) + ", " + Quoted(quack_token) + ", " +
		                       Quoted(env.quack_cert) + ", " + Quoted(env.quack_key) + ")";
		steps.push_back({"8 serve", quack});
	}
	if (!env.tds.empty()) {
		steps.push_back({"8 serve", "SELECT acl_tds_serve(" + Quoted(env.tds) + ", " + Quoted(env.tds_cert) + ", " +
		                                Quoted(env.tds_key) + ")"});
	}
	return steps;
}

//! a random value made per process for quack's server token (CSPRNG: the kernel's)
string RandomToken() {
	std::ifstream urandom("/dev/urandom", std::ios::binary);
	unsigned char bytes[32];
	if (!urandom.read(reinterpret_cast<char *>(bytes), sizeof(bytes))) {
		throw IOException("hugr_node: no random source for the quack door's server token");
	}
	static const char *hex = "0123456789abcdef";
	string out;
	for (auto b : bytes) {
		out += hex[b >> 4];
		out += hex[b & 0xF];
	}
	return out;
}

} // namespace

namespace {

AgentEnvironment WithDocument(const AgentEnvironment &env, const BootstrapDocument &document) {
	if (!env.Orchestrated()) {
		if (document.version == 2) {
			throw InvalidInputException("hugr_node: a bootstrap document of version 2 is the orchestrator's - set "
			                            "HUGR_ORCHESTRATOR, or answer version 1 from the control plane");
		}
		return env;
	}
	if (document.version != 2) {
		throw InvalidInputException("hugr_node: the orchestrator answered a bootstrap document of version %lld - an "
		                            "orchestrated node reads version 2",
		                            static_cast<long long>(document.version));
	}
	auto merged = env;
	merged.tresor = document.tresor_host;
	merged.issuer = document.tresor_issuer;
	merged.client_id = document.tresor_client_id;
	merged.scope = document.tresor_scope;
	merged.session_audience = document.tresor_session_audience;
	if (merged.tresor_insecure_http) {
		RequireLoopbackTresor(merged.tresor);
	}
	return merged;
}

} // namespace

vector<PlanStep> BootstrapPlan(const AgentEnvironment &env_p, const BootstrapDocument &document,
                               const string &quack_token) {
	auto env = WithDocument(env_p, document);
	auto plan = HardeningSteps(env);
	if (env.Orchestrated()) {
		// spec 010: the orchestrator first, with the pod's own token; tresor from the document
		plan.push_back({"2 bootstrap document", DocumentFetchNote(env)});
		for (auto &step : TresorSteps(env)) {
			step.step = "3 tresor";
			plan.push_back(step);
		}
	} else {
		for (auto &step : TresorSteps(env)) {
			plan.push_back(step);
		}
		plan.push_back({"3 bootstrap document", DocumentFetchSql(env)});
	}
	for (auto steps : {CatalogExtensionSteps(env, document), CatalogAttachSteps(document)}) {
		for (auto &step : steps) {
			plan.push_back(step);
		}
	}
	if (document.catalog_initialize) {
		plan.push_back({"5 policy catalog", "-- init only while the database holds no schema: " +
		                                        CatalogSchemaSql(document) + " answers 0"});
	}
	if (document.catalog_migrate) {
		plan.push_back({"5 policy catalog",
		                "-- migrate only a catalog that has its schema: " + CatalogSchemaSql(document) + " answers 1"});
		plan.push_back(MigrateCatalogStep(document));
	}
	plan.push_back(UseCatalogStep(document, document.catalog_initialize));
	if (document.has_first_policy && document.catalog_initialize) {
		plan.push_back({FIRST_POLICY_STEP, FirstPolicyGateNote(document)});
		for (auto &step : FirstPolicySteps(document, std::set<string>())) {
			plan.push_back(step);
		}
	}
	for (auto &step : EngineSteps(env)) {
		plan.push_back(step);
	}
	plan.push_back(
	    {"6 profile", "-- each item of acl_cluster_effective() in its order: hugr_node_profile_statements()"});
	for (auto &step : LockSteps()) {
		plan.push_back(step);
	}
	plan.push_back({"8 serve", "SELECT acl_cluster_applied(<the profile version read in step 6>)"});
	for (auto &step : ServeSteps(env, quack_token)) {
		plan.push_back(step);
	}
	return plan;
}

//===--------------------------------------------------------------------===//
// The SQL surface
//===--------------------------------------------------------------------===//

namespace {

struct AgentInfo : public TableFunctionInfo {
	explicit AgentInfo(shared_ptr<acl::PolicyStore> store_p) : store(std::move(store_p)) {
	}
	shared_ptr<acl::PolicyStore> store;
};

//! rows of (step, sql) - the plan and the profile's statements share the shape
struct StepsBind : public TableFunctionData {
	vector<PlanStep> steps;
};

struct StepsState : public GlobalTableFunctionState {
	idx_t next = 0;
};

void StepsColumns(vector<LogicalType> &types, vector<Identifier> &names) {
	names = {Identifier("step"), Identifier("sql")};
	types = {LogicalType::VARCHAR, LogicalType::VARCHAR};
}

unique_ptr<GlobalTableFunctionState> StepsInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<StepsState>();
}

void StepsScan(ClientContext &, TableFunctionInput &data, DataChunk &output) {
	auto &bind = data.bind_data->Cast<StepsBind>();
	auto &state = data.global_state->Cast<StepsState>();
	idx_t count = 0;
	while (state.next < bind.steps.size() && count < STANDARD_VECTOR_SIZE) {
		auto &step = bind.steps[state.next++];
		output.data[0].SetValue(count, Value(step.step));
		output.data[1].SetValue(count, Value(step.sql));
		count++;
	}
	output.SetChildCardinality(count);
}

//! hugr_node_bootstrap_plan(document_json [, environment := json]): the bootstrap's statements, nothing run
unique_ptr<FunctionData> PlanBind(ClientContext &, TableFunctionBindInput &input, vector<LogicalType> &types,
                                  vector<Identifier> &names) {
	StepsColumns(types, names);
	if (input.inputs.empty() || input.inputs[0].IsNull()) {
		throw InvalidInputException("hugr_node_bootstrap_plan: pass the bootstrap document (JSON)");
	}
	AgentEnvironment env;
	auto named = input.named_parameters.find("environment");
	if (named != input.named_parameters.end() && !named->second.IsNull()) {
		env = AgentEnvironment::FromJson(named->second.ToString());
	} else {
		env = AgentEnvironment::FromProcess();
	}
	env.Validate();
	auto document = BootstrapDocument::Parse(input.inputs[0].ToString());
	auto bind = make_uniq<StepsBind>();
	bind->steps = BootstrapPlan(env, document, "<random per process>");
	return std::move(bind);
}

//! a setting item's value as written in its spec
string SettingValueOf(const acl::PolicyStore::ClusterItem &item) {
	JsonDoc doc(item.spec, "a profile item's spec");
	return StrField(doc.Root(), "value");
}

//! spec 010: one effective item's statements, an engine setting cut to the pod's ceiling (`cut` says whether it was)
vector<string> ProfileItemStatements(const acl::PolicyStore::ClusterItem &item, const PodResources &pod, bool &cut) {
	cut = false;
	int64_t idle_seconds = 0;
	if (acl::ClusterSourceLazy(item, idle_seconds)) {
		return {}; // spec 035 stage 2: attached on demand, never at the bootstrap
	}
	auto statements = acl::ClusterItemApplyStatements(item);
	if (item.kind != "setting") {
		return statements;
	}
	auto quantity = EngineSettingOf(item.name);
	auto ceiling = EngineCeiling(quantity, pod);
	if (quantity == EngineQuantity::NONE || ceiling == 0) {
		return statements;
	}
	auto kept = ClampToCeiling(RequestedAmount(quantity, SettingValueOf(item)), ceiling, cut);
	if (!cut) {
		return statements;
	}
	return {"SET GLOBAL " + Ident(item.name) + " = " + Quoted(EngineValueOf(quantity, kept))};
}

//! spec 047: the profile's part of the bootstrap (step 6) in its order - the extensions and settings, the scripts
//! before the sources, each source followed by the scripts after it, the scripts after the sources. The bootstrap walks
//! this, and the listings show it, so the two never differ
void WalkProfileOrder(const vector<acl::PolicyStore::ClusterItem> &effective,
                      const std::function<void(const acl::PolicyStore::ClusterItem &)> &on_item,
                      const std::function<void(const string &place, const string &source)> &on_scripts) {
	for (auto &item : effective) {
		if (item.kind != "source" && item.kind != "script") {
			on_item(item);
		}
	}
	on_scripts("before_sources", string());
	for (auto &item : effective) {
		if (item.kind == "source") {
			on_item(item);
			on_scripts("after_source", item.name);
		}
	}
	on_scripts("after_sources", string());
}

//! spec 047: step 6 as rows - each item's statements, a lazy source's ATTACH marked as run on demand, each script with
//! its place, its policy and its SQL
vector<PlanStep> ProfileOrder(const vector<acl::PolicyStore::ClusterItem> &effective, const PodResources &pod) {
	vector<PlanStep> out;
	WalkProfileOrder(
	    effective,
	    [&](const acl::PolicyStore::ClusterItem &item) {
		    int64_t idle_seconds = 0;
		    if (acl::ClusterSourceLazy(item, idle_seconds)) {
			    for (auto &sql : acl::ClusterItemApplyStatements(item)) {
				    out.push_back(
				        {"6 profile: source " + item.name + " (lazy: attached when a statement first reads it)", sql});
			    }
			    return;
		    }
		    bool cut = false;
		    for (auto &sql : ProfileItemStatements(item, pod, cut)) {
			    out.push_back({"6 profile: " + item.kind + " " + item.name + (cut ? " (cut to the pod)" : ""), sql});
		    }
	    },
	    [&](const string &place, const string &source) {
		    // a lazy source's scripts run at its attach on demand, not here
		    bool at_attach = false;
		    for (auto &item : effective) {
			    int64_t idle_seconds = 0;
			    if (item.kind == "source" && StringUtil::CIEquals(item.name, source) &&
			        acl::ClusterSourceLazy(item, idle_seconds)) {
				    at_attach = true;
			    }
		    }
		    for (auto &script : acl::ClusterScriptsIn(effective, place, source)) {
			    out.push_back({"6 profile: script " + script.name + " (" + place +
			                       (source.empty() ? "" : " " + source) + ", on error " +
			                       acl::ClusterScriptField(script, "on_error") + (at_attach ? ", at its attach" : "") +
			                       ")",
			                   acl::ClusterScriptField(script, "sql")});
		    }
	    });
	return out;
}

//! spec 047: the document this node booted with (names only, by its contract), for the bootstrap's listing
class BootRecord : public ObjectCacheEntry {
public:
	static string ObjectType() {
		return "hugr_node_boot_record";
	}
	string GetObjectType() override {
		return ObjectType();
	}
	optional_idx GetEstimatedCacheMemory() const override {
		return optional_idx();
	}
	mutex lock;
	string document;
};

void RecordBootDocument(DatabaseInstance &db, const string &document) {
	auto record = db.GetObjectCache().GetOrCreate<BootRecord>(BootRecord::ObjectType());
	lock_guard<mutex> guard(record->lock);
	record->document = document;
}

//! acl_cluster_bootstrap_order([document_json]) - platform.bootstrap_order(), the cluster bundle's (spec 047): the
//! node's whole bootstrap in its order, step 6 expanded - the profile's items and the scripts in their places, with
//! their SQL. The document is this node's own (as it booted) unless one is given; with none, step 6 alone
struct OrderBind : public TableFunctionData {
	vector<PlanStep> steps;
};

unique_ptr<FunctionData> OrderBindFn(ClientContext &context, TableFunctionBindInput &input, vector<LogicalType> &types,
                                     vector<Identifier> &names) {
	names = {Identifier("pos"), Identifier("step"), Identifier("sql")};
	types = {LogicalType::BIGINT, LogicalType::VARCHAR, LogicalType::VARCHAR};
	auto &store = input.info->Cast<AgentInfo>().store;
	auto env = AgentEnvironment::FromProcess();
	auto profile = ProfileOrder(store->ClusterEffective(), env.pod);
	string document;
	if (!input.inputs.empty() && !input.inputs[0].IsNull()) {
		document = input.inputs[0].ToString();
	} else {
		auto record =
		    DatabaseInstance::GetDatabase(context).GetObjectCache().GetOrCreate<BootRecord>(BootRecord::ObjectType());
		lock_guard<mutex> guard(record->lock);
		document = record->document;
	}
	auto bind = make_uniq<OrderBind>();
	if (document.empty()) {
		bind->steps = std::move(profile);
		return std::move(bind);
	}
	for (auto &step : BootstrapPlan(env, BootstrapDocument::Parse(document), "<random per process>")) {
		if (StringUtil::StartsWith(step.step, "6 profile")) {
			bind->steps.insert(bind->steps.end(), profile.begin(), profile.end());
		} else {
			bind->steps.push_back(step);
		}
	}
	return std::move(bind);
}

void OrderScan(ClientContext &, TableFunctionInput &data, DataChunk &output) {
	auto &bind = data.bind_data->Cast<OrderBind>();
	auto &state = data.global_state->Cast<StepsState>();
	idx_t count = 0;
	while (state.next < bind.steps.size() && count < STANDARD_VECTOR_SIZE) {
		auto &step = bind.steps[state.next];
		output.data[0].SetValue(count, Value::BIGINT(int64_t(state.next) + 1));
		output.data[1].SetValue(count, Value(step.step));
		output.data[2].SetValue(count, Value(step.sql));
		state.next++;
		count++;
	}
	output.SetChildCardinality(count);
}

//! hugr_node_profile_statements([environment := json]): what applies this node's effective profile, in its order -
//! an engine setting cut to the pod the environment describes (spec 010); the scripts in their places (spec 047)
unique_ptr<FunctionData> ProfileBind(ClientContext &, TableFunctionBindInput &input, vector<LogicalType> &types,
                                     vector<Identifier> &names) {
	StepsColumns(types, names);
	auto &store = input.info->Cast<AgentInfo>().store;
	AgentEnvironment env;
	auto named = input.named_parameters.find("environment");
	if (named != input.named_parameters.end() && !named->second.IsNull()) {
		env = AgentEnvironment::FromJson(named->second.ToString());
	} else {
		env = AgentEnvironment::FromProcess();
	}
	auto bind = make_uniq<StepsBind>();
	bind->steps = ProfileOrder(store->ClusterEffective(), env.pod);
	return std::move(bind);
}

void Log(const string &line) {
	fprintf(stderr, "hugr_node: %s\n", line.c_str());
	fflush(stderr);
}

//! one bootstrap statement on its own connection; a failure names its step. The log names the step, never the
//! statement's values (they are addresses and file paths, but a log line has no business carrying them); a read that
//! decides a step (`logged` false) is not one of its statements
unique_ptr<QueryResult> RunStep(DatabaseInstance &db, const string &step, const string &sql, bool logged = true) {
	Connection con(db);
	auto result = con.Query(sql);
	if (result->HasError()) {
		throw InvalidInputException("hugr_node: bootstrap step \"%s\" failed: %s", step, result->GetError());
	}
	if (logged && step != "stop") {
		Log("step " + step + ": ok");
	}
	return result;
}

int64_t CountOf(DatabaseInstance &db, const string &step, const string &sql) {
	auto result = RunStep(db, step, sql, false);
	acl::ResultRows rows(*result);
	return rows.Count() == 0 ? 0 : rows.GetValue(0, 0).GetValue<int64_t>();
}

//! spec 015: the first policy, into a catalog nobody administers yet. A mapping is what lets a token's holder in, and
//! the first policy writes its mappings last: a catalog without one, whose only issuer is the first policy's, has
//! never been administered through it - anything else is left alone, so a later edit is never undone
void WriteFirstPolicy(DatabaseInstance &db, const BootstrapDocument &document) {
	auto mappings = CountOf(db, FIRST_POLICY_STEP, "SELECT count(*) FROM acl_role_mappings()");
	auto other_issuers =
	    CountOf(db, FIRST_POLICY_STEP,
	            "SELECT count(*) FROM acl_issuers() WHERE name <> " + Quoted(document.first_policy.issuer_name) +
	                (document.first_policy.cluster_issuer_name.empty()
	                     ? string()
	                     : " AND name <> " + Quoted(document.first_policy.cluster_issuer_name)));
	if (mappings > 0 || other_issuers > 0) {
		Log("step 5 first policy: the catalog holds its policy - nothing written");
		return;
	}
	std::set<string> held_groups;
	auto groups = RunStep(db, FIRST_POLICY_STEP, "SELECT \"group\" FROM acl_resource_groups()", false);
	acl::ResultRows group_rows(*groups);
	for (idx_t row = 0; row < group_rows.Count(); row++) {
		held_groups.insert(group_rows.GetValue(0, row).ToString());
	}
	try {
		for (auto &step : FirstPolicySteps(document, held_groups)) {
			RunStep(db, step.step, step.sql);
		}
	} catch (std::exception &) {
		// the hatch never stays open past these statements, whatever failed (the bootstrap stops here)
		Connection con(db);
		con.Query("SET GLOBAL acl_allow_anonymous_admin = false");
		throw;
	}
	Log("step 5 first policy: written - issuer " + document.first_policy.issuer_name + ", " +
	    std::to_string(document.first_policy.clients.size()) + " client(s), " +
	    std::to_string(document.first_policy.resource_groups.size()) + " resource group(s)" +
	    (document.first_policy.services.empty()
	         ? string()
	         : ", " + std::to_string(document.first_policy.services.size()) + " service(s)"));
}

int64_t LiveSessions(DatabaseInstance &db) {
	auto result = RunStep(db, "stop", "SELECT acl_drain()");
	acl::ResultRows rows(*result);
	return rows.Count() == 0 ? 0 : rows.GetValue(0, 0).GetValue<int64_t>();
}

//! drain, wait for the sessions or the deadline, end the rest, stop the doors; the sessions still live when the doors
//! stopped
int64_t Stop(DatabaseInstance &db, const AgentEnvironment &env) {
	using namespace duckdb_yyjson; // NOLINT
	Log("stopping: draining");
	auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(env.drain_deadline);
	g_stop_signal.store(0); // a second SIGTERM during the wait skips straight to stopping the doors
	auto live = LiveSessions(db);
	while (live > 0 && std::chrono::steady_clock::now() < deadline && g_stop_signal.load() == 0) {
		std::this_thread::sleep_for(std::chrono::milliseconds(500));
		live = LiveSessions(db);
	}
	int64_t killed = 0;
	if (live > 0) {
		auto listing = RunStep(db, "stop", "SELECT acl_sessions()");
		acl::ResultRows rows(*listing);
		if (rows.Count() > 0) {
			auto text = rows.GetValue(0, 0).ToString();
			auto doc = yyjson_read(text.c_str(), text.size(), 0);
			if (doc) {
				auto root = yyjson_doc_get_root(doc);
				size_t idx, max;
				yyjson_val *session;
				yyjson_arr_foreach(root, idx, max, session) {
					auto id = StrField(session, "id");
					if (!id.empty()) {
						RunStep(db, "stop", "SELECT acl_session_kill(" + Quoted(id) + ")");
						killed++;
					}
				}
				yyjson_doc_free(doc);
			}
		}
		Log("ended " + std::to_string(killed) + " session(s) at the deadline");
	}
	RunStep(db, "stop", "SELECT acl_flight_stop(" + Quoted(env.flight) + ")");
	if (!env.quack.empty()) {
		RunStep(db, "stop", "SELECT acl_quack_stop(" + Quoted(env.quack) + ")");
	}
	if (!env.tds.empty()) {
		RunStep(db, "stop", "SELECT acl_tds_stop(" + Quoted(env.tds) + ")");
	}
	Log("stopped");
	return live;
}

//===--------------------------------------------------------------------===//
// spec 010: the orchestrator, the catalog's type, the tick, the heartbeat
//===--------------------------------------------------------------------===//

//! the projected token, read at each call (kubelet renews it); never kept, never logged. A token is one line of
//! printable ASCII (a JWT) of at most 64 KiB - anything else is refused before it reaches a header
string ReadTokenFile(const string &path) {
	static constexpr idx_t MAX_TOKEN = 64 * 1024;
	std::ifstream in(path, std::ios::binary);
	if (!in) {
		throw IOException("hugr_node: the orchestrator's token file cannot be read (HUGR_ORCHESTRATOR_TOKEN_FILE)");
	}
	string token;
	char buffer[4096];
	while (in.read(buffer, sizeof(buffer)) || in.gcount() > 0) {
		token.append(buffer, static_cast<size_t>(in.gcount()));
		if (token.size() > MAX_TOKEN) {
			throw IOException("hugr_node: the orchestrator's token file is larger than a token "
			                  "(HUGR_ORCHESTRATOR_TOKEN_FILE)");
		}
	}
	StringUtil::Trim(token);
	if (token.empty() || std::any_of(token.begin(), token.end(), [](char c) { return c <= ' ' || c > '~'; })) {
		throw IOException("hugr_node: the orchestrator's token file holds no token (HUGR_ORCHESTRATOR_TOKEN_FILE)");
	}
	return token;
}

//! one request to the orchestrator through duckdb's HTTP client (so ca_cert_file applies), with the pod's token as the
//! bearer, never redirected; the server is verified by the hardening (enable_server_cert_verification, and neither
//! the client nor its verification is a profile item). `quick` (the heartbeat): one attempt, 5 s - a stalled
//! orchestrator never holds the tick, nor the SIGTERM behind it. `timeout_seconds` (spec 056's ensure): one attempt
//! that may take that long
OrchestratorAnswer OrchestratorRequest(DatabaseInstance &db, const AgentEnvironment &env, const string &path,
                                       const string *body, bool quick, int64_t timeout_seconds = 0) {
	auto url = env.orchestrator + path;
	auto &http = HTTPUtil::Get(db);
	auto params = http.InitializeParameters(db, url);
	// the bearer is the pod's own token: a redirect would carry it to wherever the answer points
	params->follow_location = false;
	if (quick) {
		params->timeout = 5;
		params->timeout_usec = 0;
		params->retries = 0;
	} else if (timeout_seconds > 0) {
		params->timeout = static_cast<uint64_t>(timeout_seconds);
		params->timeout_usec = 0;
		params->retries = 0;
	}
	HTTPHeaders headers;
	headers.Insert("Authorization", "Bearer " + ReadTokenFile(env.orchestrator_token_file));
	unique_ptr<HTTPResponse> response;
	OrchestratorAnswer answer;
	// try_request: an answer that is not a 2xx comes back with its status and body (spec 056: a refusal is the
	// orchestrator's sentence), never as an exception that carries the URL
	if (body) {
		headers.Insert("Content-Type", "application/json");
		PostRequestInfo request(url, headers, *params, const_data_ptr_cast(body->data()), body->size());
		request.try_request = true;
		response = http.Request(request);
		answer.body = request.buffer_out;
	} else {
		GetRequestInfo request(
		    url, headers, *params, [](const HTTPResponse &) { return true; },
		    [&](const_data_ptr_t data, idx_t length) {
			    answer.body.append(const_char_ptr_cast(data), length);
			    return true;
		    });
		request.try_request = true;
		response = http.Request(request);
	}
	if (!response) {
		return OrchestratorAnswer();
	}
	answer.status = static_cast<int>(response->status);
	if (answer.body.empty()) {
		answer.body = response->body;
	}
	// spec 059: how long a 503 asks the node to wait - whole seconds only (an HTTP date is not read)
	if (response->headers.HasHeader("Retry-After")) {
		auto value = response->headers.GetHeaderValue("Retry-After");
		StringUtil::Trim(value);
		if (!value.empty() && value.size() <= 6 &&
		    std::all_of(value.begin(), value.end(), [](char c) { return c >= '0' && c <= '9'; })) {
			answer.retry_after = std::stoll(value);
		}
	}
	return answer;
}

//! the body of a 2xx; throws the status otherwise (never the token, never the body)
string OrchestratorCall(DatabaseInstance &db, const AgentEnvironment &env, const string &path, const string *body) {
	auto answer = OrchestratorRequest(db, env, path, body, false);
	if (answer.status == 0) {
		throw IOException("hugr_node: the orchestrator did not answer %s", path);
	}
	if (answer.status < 200 || answer.status > 299) {
		throw IOException("hugr_node: the orchestrator answered %s with %d", path, answer.status);
	}
	return answer.body;
}

//! spec 059 (hugr-platform spec 026): the document, once the orchestrator serves it. A 503 is its word that the node
//! waits - another pod prepares the catalog, or the orchestrator cannot read the platform now - so the node asks again
//! after its Retry-After (1..60 s, 10 without one), for at most BOOTSTRAP_WAIT_SECONDS, not ready meanwhile; then it
//! fails as any other answer does. The orchestrator's sentence is logged (it names a pod, never a credential).
constexpr int64_t BOOTSTRAP_WAIT_SECONDS = 600;
constexpr int64_t BOOTSTRAP_REQUEST_SECONDS = 30;

string BootstrapDocumentWhenServed(DatabaseInstance &db, const AgentEnvironment &env) {
	auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(BOOTSTRAP_WAIT_SECONDS);
	while (true) {
		// a timeout of its own: no retries in the HTTP client, which would take a 503 back without its Retry-After
		auto answer = OrchestratorRequest(db, env, "/v1/bootstrap", nullptr, false, BOOTSTRAP_REQUEST_SECONDS);
		if (answer.status >= 200 && answer.status <= 299) {
			return answer.body;
		}
		if (answer.status != 503 || std::chrono::steady_clock::now() >= deadline) {
			if (answer.status == 0) {
				throw IOException("hugr_node: the orchestrator did not answer /v1/bootstrap");
			}
			throw IOException("hugr_node: the orchestrator answered /v1/bootstrap with %d", answer.status);
		}
		auto said = answer.body.substr(0, answer.body.find('\n'));
		if (said.size() > 200) {
			said = said.substr(0, 200);
		}
		auto pause = answer.retry_after > 0 ? MinValue<int64_t>(answer.retry_after, 60) : 10;
		Log("step 2 bootstrap document: waiting " + std::to_string(pause) + " s - " +
		    (said.empty() ? string("the orchestrator answered 503") : said));
		std::this_thread::sleep_for(std::chrono::seconds(pause));
	}
}

//! spec 056: one ensure of the bootstrap's, its failure naming the step
void EnsureStep(const PlatformExtensionState &platform, const string &step, const EnsureRequest &request) {
	try {
		EnsureExtension(platform, request);
	} catch (std::exception &ex) {
		throw InvalidInputException("hugr_node: bootstrap step \"%s\" failed: %s", step, ErrorData(ex).RawMessage());
	}
	Log("step " + step + ": ensured from " + request.source);
}

//! spec 056: what a profile's extension item asks - its source and version as the item has them
EnsureRequest ProfileEnsureRequest(const acl::PolicyStore::ClusterItem &item) {
	JsonDoc doc(item.spec, "a profile item's spec");
	return {item.name, StrField(doc.Root(), "repository"), StrField(doc.Root(), "version"), false};
}

//! spec 056: step 5's extensions from the store - each ensured (with an orchestrator), installed and loaded FROM
//! platform
void InstallCatalogExtensions(DatabaseInstance &db, const AgentEnvironment &env, const PlatformExtensionState &platform,
                              const BootstrapDocument &document) {
	for (auto &extension : CatalogExtensionsOf(document)) {
		if (platform.orchestrator) {
			EnsureStep(platform, "5 policy catalog", {extension.name, extension.repository, extension.version, false});
		}
		for (auto &step : StoreExtensionSteps(env, "5 policy catalog", extension)) {
			if (!StringUtil::StartsWith(step.sql, "--")) {
				RunStep(db, step.step, step.sql);
			}
		}
	}
}

//! spec 010 (version 2): the catalog's type is its reserved secret's - tresor lists a descriptor with its type before
//! anything is attached (tresor spec 004: duckdb_secrets() shows descriptors only)
void ResolveCatalogType(DatabaseInstance &db, BootstrapDocument &document) {
	static const case_insensitive_set_t CATALOG_TYPES = {"postgres", "mysql", "mssql"};
	auto result = RunStep(db, "5 policy catalog",
	                      "SELECT type FROM duckdb_secrets() WHERE name = " + Quoted(document.catalog_secret));
	acl::ResultRows rows(*result);
	if (rows.Count() == 0) {
		throw InvalidInputException("hugr_node: bootstrap step \"5 policy catalog\" failed: the secret \"%s\" is not "
		                            "one the node may use",
		                            document.catalog_secret);
	}
	auto type = rows.GetValue(0, 0).ToString();
	if (!CATALOG_TYPES.count(type)) {
		throw InvalidInputException("hugr_node: bootstrap step \"5 policy catalog\" failed: the secret \"%s\" is of "
		                            "type \"%s\", which is not a policy catalog's (postgres, mysql, mssql)",
		                            document.catalog_secret, type);
	}
	document.catalog_type = StringUtil::Lower(type);
	auto extension = acl::ClusterExtensionOfType(document.catalog_type);
	// spec 055: the document's list says what reads the catalog; without one, the type's scanner - unless it is loaded
	// already (a build that links it)
	if (!extension.empty() && document.catalog_extensions.empty()) {
		auto loaded =
		    RunStep(db, "5 policy catalog",
		            "SELECT count(*) FROM duckdb_extensions() WHERE loaded AND extension_name = " + Quoted(extension));
		acl::ResultRows loaded_rows(*loaded);
		if (loaded_rows.Count() == 0 || loaded_rows.GetValue(0, 0).GetValue<int64_t>() == 0) {
			document.catalog_extension = extension;
		}
	}
}

//! the tick's own memory between ticks
struct TickState {
	int64_t applied = -1;
	TickTaken taken; // what this node took from the profile, with the spec it applied
	bool self_drained = false;
	//! the orchestrator's last heartbeat answer, as this tick read it: drain for a scale-down (hugr-platform spec 011),
	//! and whether this node's own drain was for it (the log when it resumes)
	bool scale_down = false;
	bool drained_for_scale_down = false;
	std::vector<TickPending> pending;
	bool needs_restart = false;
	std::map<string, int64_t> drift_counts;
	//! spec 047: a source detached because a script after it failed, by its lowercased alias - held (DETACH SOURCE,
	//! or FAIL NODE once serving) until its spec changes or the node restarts, or tried again at `next_try` (RETRY)
	struct Held {
		string spec;
		bool retry = false;
		std::chrono::steady_clock::time_point next_try;
		int64_t backoff_s = 0;
		string why;
		//! spec 072: it did not attach (or what it loads through did not): a statement that reads it attaches it too
		bool unattached = false;
	};
	std::map<string, Held> held;
	//! spec 047: AFTER SOURCES scripts that failed with RETRY: tried again at `next_try` until they pass
	std::map<string, Held> scripts_retry;
};

//! spec 047: the next try of a RETRY - 10 s, doubling, at most 5 minutes
void Backoff(TickState::Held &held) {
	held.backoff_s = held.backoff_s == 0 ? 10 : std::min<int64_t>(held.backoff_s * 2, 300);
	held.next_try = std::chrono::steady_clock::now() + std::chrono::seconds(held.backoff_s);
}

//! spec 047: what a held source is held for - its identity and the scripts after it; a change of either lets it go
//! (the source attached again with its scripts as they are now); '' when the profile has no such source
string HoldSignature(const vector<acl::PolicyStore::ClusterItem> &items, const string &alias) {
	for (auto &item : items) {
		if (item.kind == "source" && StringUtil::CIEquals(item.name, alias)) {
			auto out = acl::ClusterSourceIdentity(item.spec);
			for (auto &script : acl::ClusterScriptsIn(items, "after_source", item.name)) {
				out += "|" + StringUtil::Lower(script.name) + "=" + script.spec;
			}
			return out;
		}
	}
	return string();
}

//! spec 047: an AFTER SOURCES script queued for its retry, still the profile's as it was
bool ScriptStill(const vector<acl::PolicyStore::ClusterItem> &items, const string &name, const string &spec) {
	for (auto &item : items) {
		if (item.kind == "script" && StringUtil::Lower(item.name) == name) {
			return item.spec == spec;
		}
	}
	return false;
}

//! an item as the tick reads it: an extension by its canonical name (`postgres` is loaded as `postgres_scanner`)
TickItem TickItemOf(const acl::PolicyStore::ClusterItem &item) {
	auto name = item.kind == "extension" ? ExtensionHelper::ApplyExtensionAlias(item.name) : item.name;
	// spec 035 stage 2: a source as where it is - a change of its lazy marks alone re-points nothing
	return {item.kind, name, item.kind == "source" ? acl::ClusterSourceIdentity(item.spec) : item.spec};
}

TickKey TickKeyOf(const TickItem &item) {
	return {item.kind, TickLower(item.name)};
}

//! spec 010: the drift as the tick reads it - an engine setting the node holds at the pod's ceiling is "cut", not
//! pending: the profile asked for more than the pod has, and the node runs what the pod allows
vector<TickDrift> TickDriftOf(const vector<acl::PolicyStore::DriftRow> &rows, const PodResources &pod) {
	vector<TickDrift> out;
	for (auto &row : rows) {
		auto state = row.state;
		auto quantity = row.kind == "setting" ? EngineSettingOf(row.name) : EngineQuantity::NONE;
		auto ceiling = EngineCeiling(quantity, pod);
		if (state == "differs" && quantity != EngineQuantity::NONE && ceiling > 0) {
			bool cut = false;
			auto kept = ClampToCeiling(RequestedAmount(quantity, row.profile_value), ceiling, cut);
			bool holds;
			if (quantity == EngineQuantity::THREADS) {
				holds = row.node_value == std::to_string(kept);
			} else {
				// the node holds what the bootstrap set - the ceiling in whole MiB - and duckdb shows it rounded
				// (3.5 GiB): the same rendering of the same amount is the same amount
				auto set = kept / MEBIBYTE * MEBIBYTE;
				holds = row.node_value == StringUtil::BytesToHumanReadableString(set);
			}
			if (cut && holds) {
				state = "cut";
			}
		}
		out.push_back({row.kind, row.name, state});
	}
	return out;
}

//! the class of a failed statement's error - never its text, which may carry a path or a DSN
string ErrorClassOf(QueryResult &result) {
	return Exception::ExceptionTypeToString(result.GetErrorType());
}

string ErrorClassOf(std::exception &ex) {
	return Exception::ExceptionTypeToString(ErrorData(ex).Type());
}

//! one of the tick's own statements: no "step ok" line every interval, the error's class only when it fails
unique_ptr<QueryResult> TickQuery(DatabaseInstance &db, const string &sql) {
	Connection con(db);
	auto result = con.Query(sql);
	if (result->HasError()) {
		throw InvalidInputException("hugr_node: a tick statement failed (%s)", ErrorClassOf(*result));
	}
	return result;
}

//! one hot item's statements; '' when they hold, else the error's class
string ApplyHot(DatabaseInstance &db, const acl::PolicyStore::ClusterItem &item, const PodResources &pod) {
	try {
		if (acl::ClusterSourceNamesSecret(item)) {
			acl::RefreshSecretsLists(db); // spec 046: a secret made with the item is the node's
		}
		bool cut = false;
		for (auto &sql : ProfileItemStatements(item, pod, cut)) {
			Connection con(db);
			auto result = con.Query(sql);
			if (result->HasError()) {
				return ErrorClassOf(*result);
			}
		}
	} catch (std::exception &ex) {
		return ErrorClassOf(ex);
	}
	return string();
}

//! one convergence tick: the hot items applied, the rest pending, the version recorded when every hot item holds
void Converge(DatabaseInstance &db, acl::PolicyStore &store, const AgentEnvironment &env, TickState &state) {
	auto version = store.ClusterVersion();
	auto items = store.ClusterEffective();
	acl::RefreshLazySources(db, items);
	// the notes before the drift: what is applied after this read is seen by the next tick, never lost between the two
	// (an attach on demand leaves its note once)
	std::set<TickKey> applied_here;
	for (auto &note : acl::TakeAppliedHere(db)) {
		auto name = note.first == "extension" ? ExtensionHelper::ApplyExtensionAlias(note.second) : note.second;
		applied_here.insert({note.first, TickLower(name)});
	}
	auto drift = TickDriftOf(store.ClusterDrift(), env.pod);
	vector<TickItem> tick_items;
	for (auto &item : items) {
		tick_items.push_back(TickItemOf(item));
	}
	auto decision = DecideTick(tick_items, drift, state.taken, applied_here);
	for (auto index : decision.adopt) {
		state.taken[TickKeyOf(tick_items[index])] = tick_items[index].spec;
	}
	for (auto &key : decision.forget) {
		state.taken.erase(key);
	}
	bool hot_failed = false;
	auto now = std::chrono::steady_clock::now();
	// spec 047: a hold or a retry the profile no longer backs goes - the source or its scripts changed or left, the
	// script changed or left - and the item is then applied as the profile has it now
	for (auto it = state.held.begin(); it != state.held.end();) {
		// spec 072: one that did not attach is held no more once a statement attached it
		bool attached = it->second.unattached && DatabaseManager::Get(db).GetDatabase(Identifier(it->first));
		it = !attached && HoldSignature(items, it->first) == it->second.spec ? std::next(it) : state.held.erase(it);
	}
	for (auto it = state.scripts_retry.begin(); it != state.scripts_retry.end();) {
		it = ScriptStill(items, it->first, it->second.spec) ? std::next(it) : state.scripts_retry.erase(it);
	}
	for (auto index : decision.apply) {
		auto &item = items[index];
		// spec 047: a source its script holds detached - until its spec changes (DETACH SOURCE), or its next try
		// (RETRY)
		if (item.kind == "source") {
			auto held = state.held.find(StringUtil::Lower(item.name));
			if (held != state.held.end() && (!held->second.retry || now < held->second.next_try)) {
				// reported, never a block on the version applied: the rest of the profile holds
				decision.pending.push_back({item.kind, item.name, "error", held->second.why});
				continue;
			}
			if (DatabaseManager::Get(db).GetDatabase(Identifier(item.name))) {
				continue; // spec 071: a statement attached it since the drift was read - its note is the next tick's
			}
		}
		auto error = ApplyHot(db, item, env.pod);
		if (!error.empty()) {
			if (item.kind == "source") {
				acl::KeepSourceOnDemand(db, item);
				auto held = state.held.find(StringUtil::Lower(item.name));
				if (held != state.held.end()) {
					// spec 072: the boot's or a retry's - reported, and tried again later each time
					Backoff(held->second);
					held->second.unattached = true;
					held->second.why = "it did not attach (" + error + ")";
					decision.pending.push_back({item.kind, item.name, "error", held->second.why});
					Log("tick: source " + item.name + " not attached (" + error + ") - tried again in " +
					    std::to_string(held->second.backoff_s) + " s");
					continue;
				}
			}
			// listed, and the rest still apply
			decision.pending.push_back({item.kind, item.name, "hot", error});
			hot_failed = true;
			Log("tick: " + item.kind + " " + item.name + " could not be applied (" + error + ")");
			continue;
		}
		if (item.kind == "source") {
			acl::ClusterScriptFailure failure;
			if (!acl::RunClusterScripts(db, "after_source", item.name, failure)) {
				// once serving, FAIL NODE holds the source as DETACH SOURCE does: the node stays up without it
				auto why = "script " + failure.name + " failed (" + failure.error_class + ")";
				Connection con(db);
				auto detached = con.Query("DETACH " + Ident(item.name));
				if (detached->HasError()) {
					// in use: the node keeps it as attached (taken) and it goes with a drain
					state.taken[TickKeyOf(tick_items[index])] = tick_items[index].spec;
					decision.pending.push_back({item.kind, item.name, "drain", why + "; in use, not detached"});
					Log("tick: source " + item.name + " - " + why + ", and in use: not detached");
					continue;
				}
				auto &held = state.held[StringUtil::Lower(item.name)];
				held.spec = HoldSignature(items, item.name);
				held.retry = failure.policy == "retry";
				held.unattached = false;
				held.why = why;
				if (held.retry) {
					Backoff(held);
				}
				decision.pending.push_back({item.kind, item.name, "error", held.why});
				Log("tick: source " + item.name + " detached - " + held.why);
				continue;
			}
			state.held.erase(StringUtil::Lower(item.name));
		}
		state.taken[TickKeyOf(tick_items[index])] = tick_items[index].spec;
		Log("tick: " + item.kind + " " + item.name + " applied (profile version " + std::to_string(version) + ")");
	}
	// spec 047: the AFTER SOURCES scripts that failed with RETRY, at their next try
	for (auto it = state.scripts_retry.begin(); it != state.scripts_retry.end();) {
		if (now < it->second.next_try) {
			decision.pending.push_back({"script", it->first, "error", it->second.why});
			++it;
			continue;
		}
		bool passed = true;
		for (auto &script : acl::ClusterScriptsAt(db, "after_sources")) {
			if (StringUtil::Lower(script.name) != it->first) {
				continue;
			}
			auto error = acl::RunClusterScript(db, script);
			if (!error.empty()) {
				passed = false;
				it->second.why = "script " + script.name + " failed (" + error + ")";
			}
		}
		if (passed) {
			Log("tick: script " + it->first + " passed on retry");
			it = state.scripts_retry.erase(it);
			continue;
		}
		Backoff(it->second);
		decision.pending.push_back({"script", it->first, "error", it->second.why});
		++it;
	}
	for (auto &alias : decision.detach) {
		Connection con(db);
		auto result = con.Query("DETACH " + Ident(alias));
		if (result->HasError()) {
			// in use: it goes with a drain, like a re-pointed source; the node's still, so a later tick tries again
			// (one it never took - spec 035 stage 2b's applied-here source - is taken now)
			decision.pending.push_back({"source", alias, "drain", ErrorClassOf(*result)});
			state.taken.emplace(TickKey {"source", TickLower(alias)}, string());
		} else {
			state.taken.erase({"source", TickLower(alias)});
			Log("tick: source " + alias + " detached (profile version " + std::to_string(version) + ")");
		}
	}
	// spec 035 stage 2: a lazy source nobody read for its idle time goes; the next statement that reads it attaches it
	std::set<string> taken_sources;
	for (auto &took : state.taken) {
		if (took.first.first == "source") {
			taken_sources.insert(took.first.second);
		}
	}
	for (auto &alias : acl::DetachIdleLazySources(db, taken_sources)) {
		state.taken.erase({"source", TickLower(alias)}); // the next attach on demand is taken again
		Log("tick: lazy source " + alias + " detached (idle)");
	}
	if (!hot_failed && version != state.applied) {
		TickQuery(db, "SELECT acl_cluster_applied(" + std::to_string(version) + ")");
		state.applied = version;
	}
	state.drift_counts.clear();
	for (auto &row : drift) {
		state.drift_counts[row.state]++;
	}
	state.pending = decision.pending;
	state.needs_restart = false;
	for (auto &pending : state.pending) {
		// spec 047: a failing script is reported ("error"), and a restart does not mend it
		state.needs_restart = state.needs_restart || (pending.item_class != "hot" && pending.item_class != "error");
	}
}

//! spec 010: a node whose resource group the policy lacks refuses new sessions already (duckdb-acl spec 096); the tick
//! says so by draining it - and resumes only a drain it made itself, never one an operator ordered (DecideGroup).
//! spec 045: the orchestrator's scale-down drains it the same way, and its end resumes it
void WatchGroup(DatabaseInstance &db, acl::PolicyStore &store, TickState &state) {
	auto has_group = !store.NodeGroup().empty();
	auto known = has_group && store.NodeGroupKnown();
	auto decision = DecideGroup(has_group, known, store.Draining(), state.self_drained, state.scale_down);
	if (decision.drain) {
		TickQuery(db, "SELECT acl_drain()");
		state.drained_for_scale_down = !(has_group && !known);
		Log(state.drained_for_scale_down
		        ? "tick: the orchestrator scales the group down - draining until this node's sessions end"
		        : "tick: the node's resource group is not in the policy - draining");
	}
	if (decision.resume) {
		TickQuery(db, "SELECT acl_resume()");
		Log(state.drained_for_scale_down ? "tick: the orchestrator no longer scales the group down - resumed"
		                                 : "tick: the node's resource group is back - resumed");
	}
	state.self_drained = decision.self_drained;
}

//! spec 045: the heartbeat's answer - 204 says nothing (no drain), a JSON object may say {"drain": "scale-down"}
bool ScaleDownOf(const OrchestratorAnswer &answer) {
	if (answer.status != 200 || answer.body.empty()) {
		return false;
	}
	try {
		JsonDoc doc(answer.body, "the heartbeat's answer");
		return StrField(doc.Root(), "drain") == "scale-down";
	} catch (std::exception &) {
		return false; // an answer we do not read is no order
	}
}

//! spec 017: the catalog as this build judges it (acl_catalog_schema(), its fields by name - `catalog` is reported as
//! `schema`), its type, and the extension the node installed from the repository for it ('' when its build links it)
string CatalogStateJson(acl::PolicyStore &store, const BootstrapDocument &document) {
	// spec 055: the document's list, by name, else the scanner the node installed
	string extensions = document.catalog_extension;
	if (!document.catalog_extensions.empty()) {
		extensions.clear();
		for (auto &extension : document.catalog_extensions) {
			extensions += (extensions.empty() ? "" : ",") + extension.name;
		}
	}
	string out = "{\"type\":" + acl::JsonQuote(document.catalog_type) + ",\"extension\":" + acl::JsonQuote(extensions);
	try {
		auto state = store.CatalogSchemaState();
		auto &children = StructValue::GetChildren(state);
		for (idx_t i = 0; i < children.size(); i++) {
			auto name = StructType::GetChildName(state.type(), i).GetIdentifierName();
			auto &v = children[i];
			string json;
			if (v.IsNull()) {
				json = "null";
			} else if (v.type().id() == LogicalTypeId::BIGINT) {
				json = std::to_string(v.GetValue<int64_t>());
			} else {
				json = acl::JsonQuote(v.ToString());
			}
			out += "," + acl::JsonQuote(name == "catalog" ? string("schema") : name) + ":" + json;
		}
	} catch (std::exception &) { // NOLINT: the report says what it can
	}
	return out + "}";
}

//! spec 081: what the heartbeat says of the tick - what the last finished one left, and never the policy catalog's word
//! read anew: a tick that waits (a source slow to attach, the catalog's database) holds no heartbeat back
struct TickReport {
	int64_t target = -1;
	int64_t applied = -1;
	std::vector<TickPending> pending;
	bool needs_restart = false;
	std::map<string, int64_t> drift_counts;
	string catalog = "null";
};

//! what the tick's thread and the heartbeat's share
struct HeartbeatState {
	std::mutex lock;
	TickReport report;
	//! the orchestrator's last answer: drain for a scale-down (hugr-platform spec 011)
	std::atomic<bool> scale_down {false};
};

TickReport ReportOf(acl::PolicyStore &store, const BootstrapDocument &document, const TickState &state) {
	TickReport out;
	try {
		out.target = store.ClusterVersion();
	} catch (std::exception &) { // NOLINT: the report says what it can
	}
	out.applied = state.applied;
	out.pending = state.pending;
	out.needs_restart = state.needs_restart;
	out.drift_counts = state.drift_counts;
	out.catalog = CatalogStateJson(store, document);
	return out;
}

//! the heartbeat's body: hugr-platform spec 001's contract, and spec 017's build and catalog
string HeartbeatBody(DatabaseInstance &db, const BootstrapDocument &document, const TickReport &report) {
	string pending = "[";
	for (idx_t i = 0; i < report.pending.size(); i++) {
		auto &p = report.pending[i];
		pending += (i ? "," : "") + string("{\"kind\":") + acl::JsonQuote(p.kind) +
		           ",\"name\":" + acl::JsonQuote(p.name) + ",\"class\":" + acl::JsonQuote(p.item_class) +
		           ",\"error\":" + acl::JsonQuote(p.error) + "}";
	}
	pending += "]";
	string drift = "{";
	idx_t n = 0;
	for (auto &count : report.drift_counts) {
		drift += (n++ ? "," : "") + acl::JsonQuote(count.first) + ":" + std::to_string(count.second);
	}
	drift += "}";
	// the load is the moment's
	auto load = TickQuery(db, "SELECT acl_node_load()");
	acl::ResultRows load_rows(*load);
	auto load_json = load_rows.Count() == 0 ? string("null") : load_rows.GetValue(0, 0).ToString();
	return "{\"node_id\":" + acl::JsonQuote(document.node_label) +
	       ",\"image\":" + acl::JsonQuote(HugrNodeExtension().Version()) +
	       ",\"duckdb\":" + acl::JsonQuote(DuckDB::SourceID()) +
	       ",\"duckdb_version\":" + acl::JsonQuote(DuckDB::LibraryVersion()) +
	       ",\"platform\":" + acl::JsonQuote(DuckDB::Platform()) + ",\"catalog\":" + report.catalog +
	       ",\"config\":{\"target\":" + std::to_string(report.target) +
	       ",\"applied\":" + std::to_string(report.applied) +
	       ",\"needs_restart\":" + (report.needs_restart ? "true" : "false") + ",\"pending\":" + pending +
	       "},\"drift\":" + drift + ",\"load\":" + load_json + "}";
}

//! one heartbeat, on its own thread (spec 081)
void Beat(DatabaseInstance &db, const AgentEnvironment &env, const BootstrapDocument &document,
          HeartbeatState &shared) {
	try {
		TickReport report;
		{
			std::lock_guard<std::mutex> guard(shared.lock);
			report = shared.report;
		}
		auto body = HeartbeatBody(db, document, report);
		auto answer = OrchestratorRequest(db, env, "/v1/heartbeat", &body, true);
		if (answer.status < 200 || answer.status > 299) {
			// the status is the orchestrator's own (a 409: another pod beats as this node), never a value of ours
			Log("the heartbeat was answered " + std::to_string(answer.status) + " - the next one is sent on time");
		} else {
			// what the orchestrator says now; a heartbeat it did not answer keeps the last word
			shared.scale_down = ScaleDownOf(answer);
		}
	} catch (std::exception &ex) {
		Log("the heartbeat failed (" + ErrorClassOf(ex) + ") - the next one is sent on time");
	}
}

//! one tick: converge, watch the group, leave the heartbeat its report - each part on its own, so that one failing does
//! not stop the others
void Tick(DatabaseInstance &db, acl::PolicyStore &store, const AgentEnvironment &env, const BootstrapDocument &document,
          TickState &state, HeartbeatState &shared) {
	auto began = std::chrono::steady_clock::now();
	auto seconds = [](std::chrono::steady_clock::duration d) {
		return std::to_string(std::chrono::duration_cast<std::chrono::seconds>(d).count()) + " s";
	};
	try {
		Converge(db, store, env, state);
	} catch (std::exception &ex) {
		Log("tick: convergence failed (" + ErrorClassOf(ex) + ") - the next tick tries again");
	}
	auto converged = std::chrono::steady_clock::now();
	state.scale_down = shared.scale_down;
	try {
		WatchGroup(db, store, state);
	} catch (std::exception &ex) {
		Log("tick: the resource group could not be checked (" + ErrorClassOf(ex) + ")");
	}
	if (env.Orchestrated()) {
		auto report = ReportOf(store, document, state);
		std::lock_guard<std::mutex> guard(shared.lock);
		shared.report = std::move(report);
	}
	auto took = std::chrono::steady_clock::now() - began;
	if (took >= std::chrono::seconds(10)) {
		Log("tick: it took " + seconds(took) + ", the profile " + seconds(converged - began) + " of it");
	}
}

struct AgentPragmaInfo : public PragmaFunctionInfo {
	explicit AgentPragmaInfo(shared_ptr<acl::PolicyStore> store_p) : store(std::move(store_p)) {
	}
	shared_ptr<acl::PolicyStore> store;
};

//! PRAGMA hugr_node_run: a pragma that returns a query runs in the statement preprocessor, on the calling connection's
//! own thread - never on a scheduler worker. That matters: a thread-count change (`SET threads`, a profile item)
//! joins every worker, and a node blocked on a worker for its whole life would be one of them (found in CI as
//! "Resource deadlock avoided" when the profile set `threads`). Answers a one-row query: why the node stopped and the
//! sessions still live when the doors stopped.
string RunPragma(ClientContext &context, const FunctionParameters &parameters) {
	// once per process, whatever happens next: a bootstrap that failed half-way is not retried in place (the CLI
	// exits non-zero and the pod restarts), and a node that ran is not started again
	if (g_running.exchange(true)) {
		throw InvalidInputException("hugr_node_run: runs once per process - the previous run ended or failed; start a "
		                            "new process");
	}
	auto &store = parameters.function->function_info->Cast<AgentPragmaInfo>().store;
	auto &db = *context.db;
	auto env = AgentEnvironment::FromProcess();
	env.Validate();
	// spec 056: both mounts, before anything is read - a missing one fails the start, named
	auto &fs = db.GetFileSystem();
	if (!fs.DirectoryExists(env.extensions_dir)) {
		throw InvalidInputException("hugr_node: no extension set at HUGR_EXTENSIONS_DIR - the pod mounts the platform "
		                            "store's set there (or scripts/extension_store.py assembles one)");
	}
	if (!fs.FileExists(env.repository_dir + "/.well-known/duckdb-extension-repo.json")) {
		throw InvalidInputException("hugr_node: no discovery folder at HUGR_REPOSITORY_DIR - its "
		                            ".well-known/duckdb-extension-repo.json names the key the set is signed with");
	}
	// spec 010: a pod has no more cores than its machine - more is a Downward API divisor other than 1 (millicores)
	auto cores = std::thread::hardware_concurrency();
	if (env.pod.cpu > 0 && cores > 0 && env.pod.cpu > cores) {
		throw InvalidInputException(
		    "hugr_node: HUGR_POD_CPU says more cores than this machine has (%llu) - the Downward "
		    "API's requests.cpu is read with divisor 1",
		    static_cast<unsigned long long>(cores));
	}
	if (env.DevIdentity()) {
		Log("WARNING: the node runs on a DEVELOPMENT identity (HUGR_IDENTITY_PRIVATE_KEY_FILE), never in production");
	}
	if (env.tresor_insecure_http) {
		Log("WARNING: tresor over plain http on loopback (HUGR_TRESOR_INSECURE_HTTP) - development only, never in "
		    "production");
	}
	auto quack_token = env.quack.empty() ? string() : RandomToken();

	for (auto &step : HardeningSteps(env)) {
		// spec 055: a node started by its image's start script has its secret directory set already - before
		// anything used the secret manager (an INSTALL may), after which duckdb refuses the setting
		if (step.sql == "SET GLOBAL secret_directory = " + Quoted(NO_LOCAL_SECRETS) &&
		    SecretManager::Get(db).PersistentSecretPath() == NO_LOCAL_SECRETS) {
			continue;
		}
		RunStep(db, step.step, step.sql);
	}
	BootstrapDocument document;
	if (env.Orchestrated()) {
		// spec 010: the orchestrator first, with the pod's own token; tresor and the node's identity from its answer
		string text;
		try {
			text = BootstrapDocumentWhenServed(db, env);
		} catch (std::exception &ex) {
			throw InvalidInputException("hugr_node: bootstrap step \"2 bootstrap document\" failed: %s",
			                            ErrorData(ex).RawMessage());
		}
		Log("step 2 bootstrap document: ok");
		document = BootstrapDocument::Parse(text);
		RecordBootDocument(db, text);
		env = WithDocument(env, document);
		for (auto &step : TresorSteps(env)) {
			RunStep(db, "3 tresor", step.sql);
		}
	} else {
		for (auto &step : TresorSteps(env)) {
			RunStep(db, step.step, step.sql);
		}
		auto fetched = RunStep(db, "3 bootstrap document", DocumentFetchSql(env));
		acl::ResultRows fetched_rows(*fetched);
		if (fetched_rows.Count() == 0) {
			throw InvalidInputException("hugr_node: bootstrap step \"3 bootstrap document\" failed: the control plane "
			                            "answered nothing");
		}
		document = BootstrapDocument::Parse(fetched_rows.GetValue(0, 0).ToString());
		RecordBootDocument(db, fetched_rows.GetValue(0, 0).ToString());
	}
	// spec 056: what the node knows of the platform's extensions - the cluster rules and the views read it
	PlatformExtensionState platform;
	platform.booted = true;
	platform.sources = document.extension_sources;
	platform.extensions_dir = env.extensions_dir;
	platform.ensure_timeout = env.ensure_timeout;
	if (env.Orchestrated()) {
		auto instance = &db; // the state lives in this instance's object cache: it never outlives the instance
		auto orchestrator_env = env;
		platform.orchestrator = [instance, orchestrator_env](const string &path, const string *body,
		                                                     int64_t timeout_seconds) {
			return OrchestratorRequest(*instance, orchestrator_env, path, body, false, timeout_seconds);
		};
	}
	SetPlatformExtensions(db, platform);
	// spec 057: with an orchestrator the node tells it its policy writes and hears the others'. The hook from here on,
	// so the first policy (step 5) is reported too; the threads start when the node is about to serve
	unique_ptr<PolicyNoticeRelay> notices;
	if (env.Orchestrated()) {
		PolicyNoticeRelay::Options options;
		options.transport = platform.orchestrator;
		auto notified_store = store;
		options.notice = [notified_store](int64_t policy_version) {
			notified_store->PolicyNotice(policy_version);
		};
		auto instance = &db; // the threads end before this function returns
		options.interval_ms = [instance]() {
			Value value;
			if (instance->TryGetCurrentSetting("acl_version_check_interval", value) && !value.IsNull()) {
				return value.GetValue<int64_t>();
			}
			return int64_t(1000);
		};
		options.log = [](const string &line) {
			Log(line);
		};
		notices = make_uniq<PolicyNoticeRelay>(std::move(options));
		// set while no statement runs (nothing serves yet), and never again: a write after Stop notes into nobody
		store->node_traits.policy_written = notices->Hook();
	}
	if (document.catalog_type.empty()) {
		// version 2: the document's list first (what the secret's type needs may be in it), then the type
		InstallCatalogExtensions(db, env, platform, document);
		ResolveCatalogType(db, document);
		if (document.catalog_extensions.empty() && !document.catalog_extension.empty()) {
			if (!IsPlatformSource(platform.sources, DefaultRepository(document.catalog_extension))) {
				throw InvalidInputException("hugr_node: bootstrap step \"5 policy catalog\" failed: the catalog's "
				                            "extension \"%s\" comes from \"%s\", which is not one of the platform's "
				                            "extension sources (%s)",
				                            document.catalog_extension, DefaultRepository(document.catalog_extension),
				                            SourcesText(platform.sources));
			}
			InstallCatalogExtensions(db, env, platform, document);
		}
	} else {
		InstallCatalogExtensions(db, env, platform, document);
	}
	for (auto &step : CatalogAttachSteps(document)) {
		RunStep(db, step.step, step.sql);
	}
	// read only when it decides something: the listing walks every attached catalog, tresor's included
	auto has_schema = (document.catalog_initialize || document.catalog_migrate) &&
	                  CountOf(db, "5 policy catalog", CatalogSchemaSql(document)) > 0;
	// spec 059: only the node the operator names creates the schema - nodes that start together never race acl's DDL
	auto init = document.catalog_initialize && !has_schema;
	if (document.catalog_migrate && has_schema) {
		auto migrate = MigrateCatalogStep(document);
		auto answer = RunStep(db, migrate.step, migrate.sql, false);
		acl::ResultRows answer_rows(*answer);
		Log("step 5 policy catalog: migrate - " +
		    (answer_rows.Count() == 0 ? string("no answer") : answer_rows.GetValue(0, 0).ToString()));
	}
	auto use = UseCatalogStep(document, init);
	try {
		RunStep(db, use.step, use.sql);
	} catch (std::exception &) {
		// spec 059: an empty catalog is the named node's to create - said in words, not as acl's own refusal
		if (!init && !document.catalog_initialize && CountOf(db, "5 policy catalog", CatalogSchemaSql(document)) == 0) {
			throw InvalidInputException("hugr_node: bootstrap step \"5 policy catalog\" failed: the catalog has no "
			                            "schema and this node was not told to initialize it");
		}
		throw;
	}
	if (document.has_first_policy && document.catalog_initialize) {
		WriteFirstPolicy(db, document);
	}
	for (auto &step : EngineSteps(env)) {
		RunStep(db, step.step, step.sql);
	}
	TickState tick;
	auto version = store->ClusterVersion();
	auto effective = store->ClusterEffective();
	// spec 035 stage 2: a lazy source is not attached here - the first statement that reads it does
	acl::RefreshLazySources(db, effective); // spec 047: the scripts' registry too
	// spec 047: the scripts in their places - the profile's extensions and settings first, then the scripts before
	// the sources, each source followed by its scripts, the scripts after the sources
	auto scripts_at = [&](const string &place, const string &source) {
		acl::ClusterScriptFailure failure;
		vector<acl::ClusterScriptFailure> queued;
		bool passed = acl::RunClusterScripts(db, place, source, failure, place == "after_sources" ? &queued : nullptr);
		// RETRY after the sources: the node serves, the tick tries each again; the place's other scripts ran
		for (auto &retry : queued) {
			auto &held = tick.scripts_retry[StringUtil::Lower(retry.name)];
			held.retry = true;
			held.why = "script " + retry.name + " failed (" + retry.error_class + ")";
			for (auto &item : effective) {
				if (item.kind == "script" && StringUtil::CIEquals(item.name, retry.name)) {
					held.spec = item.spec;
				}
			}
			Backoff(held);
			Log("step 6 profile: " + held.why + " - retried by the tick");
		}
		if (passed) {
			return true;
		}
		if (failure.policy == "fail_node") {
			throw InvalidInputException(
			    "hugr_node: bootstrap step 6 profile: script %s (%s) failed (%s) - its ON ERROR "
			    "FAIL NODE stops the node",
			    failure.name, place, failure.error_class);
		}
		auto &held = tick.held[StringUtil::Lower(source)];
		held.retry = failure.policy == "retry";
		held.why = "script " + failure.name + " failed (" + failure.error_class + ")";
		if (held.retry) {
			Backoff(held);
		}
		return false;
	};
	auto take = [&](const acl::PolicyStore::ClusterItem &item) {
		auto tick_item = TickItemOf(item);
		tick.taken[TickKeyOf(tick_item)] = tick_item.spec;
	};
	std::set<string> attached; // the sources this boot attached (lowercased): their scripts follow
	WalkProfileOrder(
	    effective,
	    [&](const acl::PolicyStore::ClusterItem &item) {
		    if (item.kind == "source") {
			    // what loads through a source a script holds detached is held with it (its ATTACH would fail)
			    for (auto &dependency : item.depends_on) {
				    auto held = tick.held.find(StringUtil::Lower(dependency));
				    if (held != tick.held.end()) {
					    auto &own = tick.held[StringUtil::Lower(item.name)];
					    own.retry = held->second.retry;
					    own.next_try = held->second.next_try;
					    own.why = "it depends on " + dependency + ", held: " + held->second.why;
					    own.spec = HoldSignature(effective, item.name);
					    own.unattached = held->second.unattached;
					    if (own.unattached) {
						    acl::KeepSourceOnDemand(db, item);
					    }
					    Log("step 6 profile: source " + item.name + " not attached - " + own.why);
					    return;
				    }
			    }
		    }
		    if (item.kind == "extension" && platform.orchestrator) {
			    // spec 056: the orchestrator ensures it in the store first; the node installs FROM platform
			    EnsureStep(platform, "6 profile: extension " + item.name, ProfileEnsureRequest(item));
		    }
		    int64_t idle_seconds = 0;
		    if (item.kind == "source" && !acl::ClusterSourceLazy(item, idle_seconds)) {
			    // spec 072: a source that does not attach is not the node's end - it serves the others, and the tick
			    // and the statements that read it try again. The class only: the error may carry a connection string
			    auto error = ApplyHot(db, item, env.pod);
			    if (!error.empty()) {
				    auto &own = tick.held[StringUtil::Lower(item.name)];
				    own.spec = HoldSignature(effective, item.name);
				    own.retry = true;
				    own.unattached = true;
				    own.why = "it did not attach (" + error + ")";
				    Backoff(own);
				    acl::KeepSourceOnDemand(db, item);
				    Log("step 6 profile: source " + item.name + " not attached (" + error + ") - retried by the tick");
				    return;
			    }
			    Log("step 6 profile: source " + item.name + ": ok");
			    attached.insert(StringUtil::Lower(item.name));
			    take(item);
			    return;
		    }
		    bool cut = false;
		    for (auto &sql : ProfileItemStatements(item, env.pod, cut)) {
			    RunStep(db, "6 profile: " + item.kind + " " + item.name, sql);
		    }
		    if (cut) {
			    Log("step 6 profile: " + item.name + " cut to the pod's ceiling");
		    }
		    if (item.kind == "source") {
			    return; // lazy: the node takes it when a statement attaches it (its applied-here note)
		    }
		    take(item);
	    },
	    [&](const string &place, const string &source) {
		    if (place != "after_source") {
			    scripts_at(place, source);
			    return;
		    }
		    // a source's scripts, once it attached here (a lazy one's run at its attach on demand)
		    if (!attached.count(StringUtil::Lower(source)) || scripts_at(place, source)) {
			    return;
		    }
		    // its script failed: the node serves without it (DETACH SOURCE), or the tick tries again (RETRY)
		    RunStep(db, "6 profile: source " + source + " detached", "DETACH " + Ident(source));
		    tick.taken.erase({"source", TickLower(source)});
		    auto &held = tick.held[StringUtil::Lower(source)];
		    held.spec = HoldSignature(effective, source);
		    Log("step 6 profile: source " + source + " detached - " + held.why +
		        (held.retry ? ", retried by the tick"
		                    : ", held until it or its scripts change in the profile, or the node restarts"));
	    });
	for (auto &item : effective) {
		if (item.kind == "script") {
			take(item); // a change of it is a restart's (the owner): the tick lists it pending
		}
	}
	for (auto &step : LockSteps()) {
		RunStep(db, step.step, step.sql);
	}
	RunStep(db, "8 serve", "SELECT acl_cluster_applied(" + std::to_string(version) + ")");
	tick.applied = version;

	// spec 057: the relay before the doors - the version step 5's first policy made is reported now, and the first
	// poll answers the platform's current notice (a write since step 5 read the store is read again)
	if (notices) {
		notices->Start();
	}
	// the doors open last: a TCP probe on the Flight port is the readiness probe
	g_stop_signal.store(0);
	auto previous_term = std::signal(SIGTERM, HugrNodeOnSignal);
	auto previous_int = std::signal(SIGINT, HugrNodeOnSignal);
	for (auto &step : ServeSteps(env, quack_token)) {
		RunStep(db, step.step, step.sql);
	}
	Log("ready - profile version " + std::to_string(version) + ", serving " + env.flight);
	// spec 010: the tick, on this thread (never a worker); the first one right away, so the orchestrator hears of the
	// node as soon as it serves
	auto interval = std::chrono::seconds(document.heartbeat_interval);
	auto next_tick = std::chrono::steady_clock::now();
	// spec 081: the heartbeats on a thread of their own, from the first tick's report on
	HeartbeatState shared;
	HeartbeatThread heartbeat(interval, [&]() { Beat(db, env, document, shared); });
	while (g_stop_signal.load() == 0) {
		if (std::chrono::steady_clock::now() >= next_tick) {
			Tick(db, *store, env, document, tick, shared);
			if (env.Orchestrated()) {
				heartbeat.Start();
			}
			// on the interval's own clock: a slow tick does not push every later beat back
			next_tick += interval;
			if (next_tick < std::chrono::steady_clock::now()) {
				next_tick = std::chrono::steady_clock::now();
			}
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(250));
	}
	auto signal_number = g_stop_signal.load();
	heartbeat.Stop();
	auto left = Stop(db, env);
	if (notices) {
		// after the doors: the sessions draining until then were still told of the platform's writes
		notices->Stop();
	}
	std::signal(SIGTERM, previous_term);
	std::signal(SIGINT, previous_int);
	return "SELECT " + Quoted(signal_number == SIGINT ? "SIGINT" : "SIGTERM") + " AS reason, " + std::to_string(left) +
	       "::BIGINT AS sessions_left";
}

} // namespace

void RegisterHugrNodeAgent(ExtensionLoader &loader, const shared_ptr<acl::PolicyStore> &store) {
	auto info = make_shared_ptr<AgentInfo>(store);

	auto run = PragmaFunction::PragmaStatement(Identifier("hugr_node_run"), RunPragma);
	run.function_info = make_shared_ptr<AgentPragmaInfo>(store);
	loader.RegisterFunction(run);

	TableFunction plan(Identifier("hugr_node_bootstrap_plan"), {LogicalType::VARCHAR}, StepsScan, PlanBind, StepsInit);
	plan.GetSignature().WithTypedKwargs("options",
	                                    [](TypedKwargs &options) { options.Add("environment", LogicalType::VARCHAR); });
	plan.function_info = info;
	loader.RegisterFunction(plan);

	TableFunction profile(Identifier("hugr_node_profile_statements"), {}, StepsScan, ProfileBind, StepsInit);
	// spec 010: the pod the statements are cut to, like the plan's
	profile.GetSignature().WithTypedKwargs(
	    "options", [](TypedKwargs &options) { options.Add("environment", LogicalType::VARCHAR); });
	profile.function_info = info;
	loader.RegisterFunction(profile);

	// spec 047: the node's bootstrap in its order, scripts and all - platform.bootstrap_order(), the cluster bundle's
	for (auto &arguments : {vector<LogicalType> {}, vector<LogicalType> {LogicalType::VARCHAR}}) {
		TableFunction order(Identifier("acl_cluster_bootstrap_order"), arguments, OrderScan, OrderBindFn, StepsInit);
		order.function_info = info;
		loader.RegisterFunction(order);
	}
	acl::RegisterPlatformFunction({"bootstrap_order",
	                               "acl_cluster_bootstrap_order",
	                               {acl::PlatformParam {"document", false, "VARCHAR"}},
	                               {0, 1},
	                               -1,
	                               acl::PlatformRight::INFRASTRUCTURE,
	                               true,
	                               "TABLE",
	                               "the node's bootstrap in its order: its steps, the profile's items and the "
	                               "administrator's scripts in their places, with their SQL"});
}

} // namespace hugr_node
} // namespace duckdb
