//===----------------------------------------------------------------------===//
// hugr_node_extensions.hpp
//
// Spec 056: the platform's extension store as a node sees it (hugr-platform spec 021). The node's one extension
// directory is a mounted set, read-only; it trusts one repository, `platform`, created from a local discovery folder;
// what its profile and its catalog name comes from one of the platform's sources (the bootstrap document's
// `extensions.sources`), and the orchestrator ensures it in the store before the node installs it. The node fetches
// nothing itself, and without an orchestrator it asks nobody: its set holds what it needs, or the install fails.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"

#include <functional>

namespace duckdb {
class ExtensionLoader;

namespace hugr_node {

//! the one repository a node trusts (spec 056)
constexpr const char *PLATFORM_REPOSITORY = "platform";

//! an orchestrator's answer: its status (0 = none) and its body
struct OrchestratorAnswer {
	int status = 0;
	string body;
	//! spec 059: a 503's Retry-After in seconds (0: none, or not a number of seconds)
	int64_t retry_after = 0;
};

//! one request to the orchestrator with the pod's token: POST with a JSON body, GET without; a timeout in seconds
//! (0 = the HTTP client's own)
using OrchestratorTransport =
    std::function<OrchestratorAnswer(const string &path, const string *body, int64_t timeout_seconds)>;

//! what this instance knows of the platform's extensions - set by the bootstrap from the document and the environment
struct PlatformExtensionState {
	//! the bootstrap read the document's `extensions`
	bool booted = false;
	//! extensions.sources: the names an item may come from
	vector<string> sources;
	//! HUGR_EXTENSIONS_DIR: the set
	string extensions_dir;
	//! HUGR_ENSURE_TIMEOUT: how long an ensure may wait, in seconds
	int64_t ensure_timeout = 300;
	//! the orchestrator; empty without one - nothing is asked
	OrchestratorTransport orchestrator;
};

//! the instance's state (a copy), and the bootstrap's (or a test's) setting of it
PlatformExtensionState GetPlatformExtensions(DatabaseInstance &db);
void SetPlatformExtensions(DatabaseInstance &db, PlatformExtensionState state);

//! whether a source is one of the platform's (names compare without case)
bool IsPlatformSource(const vector<string> &sources, const string &source);

//! the sources as a message lists them
string SourcesText(const vector<string> &sources);

//! what a node asks the orchestrator to ensure (hugr-platform 021: the version empty when none is asked)
struct EnsureRequest {
	string name;
	string source;
	string version;
	bool update = false;
};

//! a 200's answer: the set holding it, and whether an update made a new set (the item applies at the next start)
struct EnsureResult {
	string set;
	bool next_start = false;
};

//! the request's body, the node's duckdb version and platform added
string EnsureRequestJson(const EnsureRequest &request);

//! what an answer's status means: 200 done, 403/409/502 refused in the orchestrator's words, 503 or none retried,
//! anything else a failure
enum class EnsureVerdict : uint8_t { OK, REFUSED, RETRY, FAILED };
EnsureVerdict EnsureVerdictOf(int status);

//! an orchestrator's sentence as a node repeats it: one line of printable text, at most 300 bytes
string OrchestratorWords(const string &body);

//! POST /v1/extensions until it is answered, 503 and silence retried with backoff within the state's ensure_timeout;
//! a refusal or a failure throws, naming the extension and the source
EnsureResult EnsureExtension(const PlatformExtensionState &state, const EnsureRequest &request);

//! the set's file of an extension, where `INSTALL <name> FROM platform` finds it:
//! <set>/<duckdb version>/<platform>/repositories/platform/<name>.duckdb_extension
string SetFileOf(const string &extensions_dir, const string &name);

//! platform.extension_sources and platform.extension_store (the cluster bundle's), read from the orchestrator
void RegisterPlatformExtensions(ExtensionLoader &loader);

} // namespace hugr_node
} // namespace duckdb
