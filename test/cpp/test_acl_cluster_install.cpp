// Spec 093 / hugr-node spec 056: ACL CLUSTER INSTALL | UPDATE EXTENSION under the platform's store. The item names
// its source - one of the platform's (the bootstrap document's extensions.sources), FROM required for an install, an
// update keeping the item's - and the orchestrator ensures it in the store before the item is written; the node then
// installs (a no-op on the set's file) and loads it FROM platform, the one repository it trusts. Without an
// orchestrator nothing is asked: the set holds it, or the install is refused before any item. Spec 103: the item is a
// version and a source, and a SHA256 clause is refused.
//
// The store here is a set filled the way the orchestrator fills it - postgres_scanner as DuckDB publishes it for this
// build (extensions.duckdb.org; skipped offline), installed into the set by a writer instance from a repository at the
// discovery folder's path, then the folder left with its discovery document alone. The orchestrator is a fake
// transport (hugr_node::SetPlatformExtensions) that records what it is asked and answers as told. The loadable is
// signed by DuckDB's key while the folder names another: allow_unsigned_extensions admits it in this test only - the
// e2e loads a set signed with its own key. Build + run via `GEN=ninja make test-cpp`.

#include "acl_test_util.hpp"

#include "hugr_node_extensions.hpp"

#include "duckdb.hpp"
#include "duckdb/main/extension_helper.hpp"

#include <cstdlib>
#include <fstream>
#include <unistd.h>

using namespace duckdb;
using namespace acl_test;

namespace {

const char *const PUBLISHED = "https://extensions.duckdb.org";

//! A valid RSA public key (duckdb's own repository test key): the discovery document names it
const char *const PUBLIC_KEY =
    "MIIBIjANBgkqhkiG9w0BAQEFAAOCAQ8AMIIBCgKCAQEAt9+KeDkWJa7SiBb7AMdXAPV2qpRunztoC2c7DtRmN9+Lq2YQm4rMQmmAQcwyxTxcK8vwPK"
    "OiE4mLMwmQMvTty9tL+buREfvg5KJ+FY3Bv05cZYsf7VuYgUDcw41zSEE5W1thh5PiafcrMn7CPF0jN0oFfVvAHB/fAM0yaZGPKs3WYqnHAHa6v/cV"
    "MeiWZ/lQORCBqqL2hii1fEiuIqw6AOEoZVsN0/lqm7GfnD899zrzLOPRuP4YFg46drL1UyNdg+4TquJ2OV9kR4CAfdGRexqHFWLmoxkTfnUxJ4yL+g"
    "kV57K1H+smEdKrDhDX68pEFM/34E2eVKZoRU/0paxDZQIDAQAB";

std::string One(Connection &con, const std::string &sql) {
	auto result = con.Query(sql);
	if (result->HasError()) {
		return "ERROR: " + result->GetError();
	}
	return result->RowCount() ? result->Collection().GetValue(0, 0).ToString() : "";
}

//! A CLUSTER statement's answer (duckdb-acl spec 179: `ok, message`, then the item's fields) as `{'name': value, …}`
std::string Answer(Connection &con, const std::string &sql) {
	auto result = con.Query(sql);
	if (result->HasError()) {
		return "ERROR: " + result->GetError();
	}
	if (!result->RowCount()) {
		return "";
	}
	std::string out = "{";
	for (idx_t c = 0; c < result->ColumnCount(); c++) {
		auto value = result->Collection().GetValue(c, 0);
		out += (c ? ", '" : "'") + result->ColumnName(c).GetIdentifierName() +
		       "': " + (value.IsNull() ? std::string("NULL") : value.ToString());
	}
	return out + "}";
}

bool Refused(Connection &con, const std::string &sql, const std::string &why) {
	auto result = con.Query(sql);
	return Check(result->HasError() && result->GetError().find(why) != std::string::npos,
	             "refused (" + why + "): " + (result->HasError() ? result->GetError() : "it ran"));
}

bool Contains(const std::string &text, const std::string &part) {
	return text.find(part) != std::string::npos;
}

//! the fake orchestrator: what it was asked, and what it answers next (the last answer repeats)
struct FakeOrchestrator {
	std::vector<std::string> asked;
	std::vector<hugr_node::OrchestratorAnswer> answers;
	idx_t next = 0;
	hugr_node::OrchestratorAnswer Answer(const std::string &path, const std::string *body) {
		asked.push_back(path + " " + (body ? *body : std::string()));
		if (answers.empty()) {
			return {500, "no answer configured"};
		}
		auto answer = answers[std::min<idx_t>(next, answers.size() - 1)];
		next++;
		return answer;
	}
	void Reset(std::vector<hugr_node::OrchestratorAnswer> to) {
		asked.clear();
		answers = std::move(to);
		next = 0;
	}
};

} // namespace

int main() {
	return RunMain("the cluster profile installs from the platform's store (specs 093, 103; hugr-node spec 056)", [] {
		Scenario("an answer's status decides: done, refused, retried or failed; the words kept to one line", [&] {
			using hugr_node::EnsureVerdict;
			Check(hugr_node::EnsureVerdictOf(200) == EnsureVerdict::OK, "200 is done");
			for (int status : {403, 409, 502}) {
				Check(hugr_node::EnsureVerdictOf(status) == EnsureVerdict::REFUSED,
				      std::to_string(status) + " is a refusal in the orchestrator's words");
			}
			Check(hugr_node::EnsureVerdictOf(503) == EnsureVerdict::RETRY, "503 is retried");
			Check(hugr_node::EnsureVerdictOf(0) == EnsureVerdict::RETRY, "no answer is retried");
			Check(hugr_node::EnsureVerdictOf(404) == EnsureVerdict::FAILED, "404 (an older orchestrator) fails");
			Check(hugr_node::OrchestratorWords("a\nb\r\tc\x01") == "a b c", "control characters do not pass");
			Check(hugr_node::OrchestratorWords(std::string(1000, 'x')).size() == 300, "at most 300 bytes");
			Check(hugr_node::OrchestratorWords("") == "(no reason given)", "an empty body says so");
			auto body = hugr_node::EnsureRequestJson({"spatial", "core", "", true});
			Check(Contains(body, "\"name\":\"spatial\"") && Contains(body, "\"source\":\"core\"") &&
			          Contains(body, "\"version\":\"\"") && Contains(body, "\"update\":true") &&
			          Contains(body, "\"duckdb\":\"" + std::string(DuckDB::LibraryVersion()) + "\"") &&
			          Contains(body, "\"platform\":\"" + std::string(DuckDB::Platform()) + "\""),
			      "the request is hugr-platform 021's: " + body);
		});

		char root[] = "/tmp/acl-cluster-XXXXXX";
		if (!Check(mkdtemp(root) != nullptr, "a directory of the test's own")) {
			return;
		}
		std::string base(root);
		auto set = base + "/set";
		auto discovery = base + "/repository";
		auto layout = discovery + "/" + ExtensionHelper::GetVersionDirectoryName() + "/" + DuckDB::Platform();
		Check(std::system(("mkdir -p '" + layout + "' '" + discovery + "/.well-known' '" + set + "' '" + base +
		                   "/repos' '" + base + "/writer-repos'")
		                      .c_str()) == 0,
		      "the folders");
		std::ofstream(discovery + "/.well-known/duckdb-extension-repo.json")
		    << "{\"version\": 1, \"signature_keys\": [\"" << PUBLIC_KEY << "\"]}";
		auto url = std::string(PUBLISHED) + "/" + ExtensionHelper::GetVersionDirectoryName() + "/" +
		           DuckDB::Platform() + "/postgres_scanner.duckdb_extension.gz";
		if (std::system(
		        ("curl -fsSL --max-time 120 -o '" + layout + "/postgres_scanner.duckdb_extension.gz' '" + url + "'")
		            .c_str()) != 0) {
			std::cout << "  SKIP: " << url << " could not be fetched\n";
			return;
		}
		auto configure = [&](DBConfig &config, const std::string &repositories) {
			config.SetOptionByName("allow_extension_repositories", Value("allowed"));
			config.SetOptionByName("allow_unsigned_extensions", Value::BOOLEAN(true));
			config.SetOptionByName("extension_repository_directory", Value(repositories));
			config.SetOptionByName("extension_directories", Value::LIST({Value(set)}));
			config.SetOptionByName("autoload_known_extensions", Value::BOOLEAN(false));
			config.SetOptionByName("autoinstall_known_extensions", Value::BOOLEAN(false));
		};
		{
			// the orchestrator's part: the set filled with the file and its .info, both naming the folder's path
			DBConfig config;
			configure(config, base + "/writer-repos");
			DuckDB writer(nullptr, &config);
			Connection con(writer);
			Exec(con, "CREATE EXTENSION REPOSITORY platform WITH PREFIX '" + discovery + "'");
			Exec(con, "INSTALL postgres_scanner FROM platform");
		}
		// the folder keeps its discovery document alone, as the node's mount does
		Check(std::system(("rm -rf '" + discovery + "/" + ExtensionHelper::GetVersionDirectoryName() + "'").c_str()) ==
		          0,
		      "the discovery folder holds its document alone");
		Check(access(hugr_node::SetFileOf(set, "postgres_scanner").c_str(), F_OK) == 0,
		      "the set holds postgres_scanner where INSTALL ... FROM platform finds it");

		DBConfig config;
		configure(config, base + "/repos");
		DuckDB db(nullptr, &config);
		Connection con(db);
		Exec(con, "CREATE EXTENSION REPOSITORY platform WITH PREFIX '" + discovery + "'");
		Exec(con, "ATTACH ':memory:' AS store");
		Exec(con, "SELECT acl_use_db('store','acl',true)");
		Exec(con, "SET GLOBAL acl_allow_anonymous_admin=true");
		auto &instance = *db.instance;
		FakeOrchestrator fake;
		auto platform = [&](bool booted, std::vector<std::string> sources, bool orchestrated) {
			hugr_node::PlatformExtensionState state;
			state.booted = booted;
			state.sources = std::move(sources);
			state.extensions_dir = set;
			state.ensure_timeout = 20;
			if (orchestrated) {
				state.orchestrator = [&](const std::string &path, const std::string *body, int64_t) {
					return fake.Answer(path, body);
				};
			}
			hugr_node::SetPlatformExtensions(instance, std::move(state));
		};
		auto items = [&]() {
			return One(con, "SELECT count(*) FROM acl_cluster_items()");
		};

		Scenario("a node that read no bootstrap document has no sources: nothing is installed", [&] {
			platform(false, {}, true);
			fake.Reset({{200, "{}"}});
			Refused(con, "ACL ADMIN CLUSTER INSTALL EXTENSION postgres_scanner FROM core",
			        "this node has no extension sources");
			Check(fake.asked.empty() && items() == "0", "nothing asked, nothing written");
		});

		platform(true, {"core", "community"}, true);

		Scenario("an install names its source; an unknown one is refused before the orchestrator is asked", [&] {
			fake.Reset({{200, "{}"}});
			Refused(con, "ACL ADMIN CLUSTER INSTALL EXTENSION postgres_scanner",
			        "name the source with FROM <source> - an install names its source; the platform's are: core, "
			        "community");
			Refused(con, "ACL ADMIN CLUSTER INSTALL EXTENSION postgres_scanner FROM kista",
			        "\"kista\" is not one of the platform's extension sources (core, community)");
			Refused(con,
			        "ACL ADMIN CLUSTER INSTALL EXTENSION postgres_scanner FROM core SHA256 "
			        "'0000000000000000000000000000000000000000000000000000000000000000'",
			        "SHA256 is no longer part of the cluster profile (spec 103)");
			Check(fake.asked.empty(), "the orchestrator was not asked");
			Check(items() == "0" && One(con, "SELECT acl_cluster_version()") == "0", "the profile is unchanged");
		});

		Scenario("403, 409 and 502 refuse in the orchestrator's words and write nothing", [&] {
			for (auto &answer : std::vector<hugr_node::OrchestratorAnswer> {
			         {403, "the platform does not trust source core"},
			         {409, "the set holds postgres_scanner from community at v9"},
			         {502, "the signature of postgres_scanner does not verify"}}) {
				fake.Reset({answer});
				Refused(con, "ACL ADMIN CLUSTER INSTALL EXTENSION postgres_scanner FROM core",
				        "the orchestrator refused extension \"postgres_scanner\" from \"core\" (" +
				            std::to_string(answer.status) + "): " + answer.body);
				Check(fake.asked.size() == 1 && items() == "0", "asked once, nothing written");
			}
		});

		Scenario("a 503 is retried within the timeout, then the item; installed and loaded FROM platform", [&] {
			fake.Reset({{503, "busy"},
			            {200, "{\"name\": \"postgres_scanner\", \"source\": \"core\", \"version\": \"\", \"set\": "
			                  "\"v2.0.1-3\", \"next_start\": false}"}});
			auto answer = Answer(con, "ACL ADMIN CLUSTER INSTALL EXTENSION postgres_scanner FROM core");
			Check(Contains(answer, "'applied_here': true"), "applied on this node: " + answer);
			Check(fake.asked.size() == 2 && Contains(fake.asked[1], "/v1/extensions ") &&
			          Contains(fake.asked[1], "\"name\":\"postgres_scanner\"") &&
			          Contains(fake.asked[1], "\"source\":\"core\"") && Contains(fake.asked[1], "\"update\":false"),
			      "asked twice, the second answered: " + (fake.asked.empty() ? std::string() : fake.asked.back()));
			Check(One(con, "SELECT count(*) FROM duckdb_functions() WHERE function_name = 'postgres_query'") != "0",
			      "loaded: its functions are registered");
			// duckdb lists a repository's install beside the name's default row: the loaded one is the set's
			auto from = One(con, "SELECT install_mode || ' ' || installed_from FROM duckdb_extensions() WHERE "
			                     "extension_name = 'postgres_scanner' AND loaded");
			Check(from == "REPOSITORY platform", "from the platform's repository: " + from);
			auto spec = One(con, "SELECT spec FROM acl_cluster_items() WHERE name = 'postgres_scanner'");
			Check(Contains(spec, "\"repository\": \"core\"") && Contains(spec, "\"version\": \"\""),
			      "the item names its source and no version: " + spec);
			Refused(con, "ACL ADMIN CLUSTER INSTALL EXTENSION postgres_scanner FROM core", "already in the profile");
		});

		Scenario("an update keeps the source it does not name; a new set applies at the next start", [&] {
			fake.Reset({{200, "{\"set\": \"v2.0.1-4\", \"next_start\": true}"}});
			auto answer = Answer(con, "ACL ADMIN CLUSTER UPDATE EXTENSION postgres_scanner VERSION 'v9.9.10'");
			Check(Contains(answer, "'class': restart") && Contains(answer, "next start"),
			      "restart class, at the next start: " + answer);
			Check(fake.asked.size() == 1 && Contains(fake.asked[0], "\"source\":\"core\"") &&
			          Contains(fake.asked[0], "\"version\":\"v9.9.10\"") && Contains(fake.asked[0], "\"update\":true"),
			      "asked with the item's source: " + (fake.asked.empty() ? std::string() : fake.asked[0]));
			auto spec = One(con, "SELECT spec FROM acl_cluster_items() WHERE name = 'postgres_scanner'");
			Check(Contains(spec, "\"repository\": \"core\"") && Contains(spec, "\"version\": \"v9.9.10\""),
			      "the item's source kept, its version moved: " + spec);
			fake.Reset({{200, "{}"}});
			One(con, "ACL ADMIN CLUSTER UPDATE EXTENSION postgres_scanner FROM community");
			Check(Contains(One(con, "SELECT spec FROM acl_cluster_items() WHERE name = 'postgres_scanner'"),
			               "\"repository\": \"community\""),
			      "FROM moves the item to another of the platform's sources");
			Refused(con, "ACL ADMIN CLUSTER UPDATE EXTENSION postgres_scanner FROM nowhere",
			        "\"nowhere\" is not one of the platform's extension sources");
			// the platform no longer lists the item's source: an update naming none is refused
			platform(true, {"core"}, true);
			fake.Reset({{200, "{}"}});
			Refused(
			    con, "ACL ADMIN CLUSTER UPDATE EXTENSION postgres_scanner VERSION 'v9.9.11'",
			    "comes from \"community\", which the platform's sources no longer list - name its source with FROM");
			Check(fake.asked.empty(), "and the orchestrator is not asked");
			platform(true, {"core", "community"}, true);
			One(con, "ACL ADMIN CLUSTER REMOVE EXTENSION postgres_scanner");
			Check(items() == "0", "removed");
		});

		Scenario("without an orchestrator nothing is asked: the set holds it, or the install is refused", [&] {
			platform(true, {"core", "community"}, false);
			Refused(con, "ACL ADMIN CLUSTER INSTALL EXTENSION mysql_scanner FROM core",
			        "extension \"mysql_scanner\" is not in this node's set, and no orchestrator fetches it");
			Check(items() == "0", "refused before any item");
			auto answer = Answer(con, "ACL ADMIN CLUSTER INSTALL EXTENSION postgres_scanner FROM core");
			Check(Contains(answer, "'applied_here': true"), "what the set holds installs: " + answer);
			One(con, "ACL ADMIN CLUSTER REMOVE EXTENSION postgres_scanner");
		});

		Scenario("the store's views read the orchestrator; without one, no sources and the set's own files", [&] {
			platform(true, {"core", "community"}, false);
			Check(One(con, "SELECT count(*) FROM acl_platform_extension_sources()") == "0", "no sources");
			auto row =
			    One(con, "SELECT name || ' ' || platform || ' ' || duckdb || ' ' || (footer_version IS NOT NULL) "
			             "|| ' ' || (source IS NULL) FROM acl_platform_extension_store()");
			Check(row == "postgres_scanner " + std::string(DuckDB::Platform()) + " " +
			                 ExtensionHelper::GetVersionDirectoryName() + " true true",
			      "the set's own file, its footer's version read: " + row);
			platform(true, {"core", "community"}, true);
			fake.Reset({{200, "{\"sources\": [{\"name\": \"core\", \"url\": \"https://extensions.duckdb.org\", "
			                  "\"keys\": \"core\", \"auth\": \"\", \"auth_state\": \"public\", \"last_fetch\": "
			                  "{\"at\": \"2026-12-12T10:00:00Z\", \"outcome\": \"stored\", \"reason\": \"\"}}]}"}});
			row = One(con, "SELECT name || ' ' || auth_state || ' ' || last_fetch_outcome || ' ' || (auth IS NULL OR "
			               "auth = '') FROM acl_platform_extension_sources()");
			Check(row == "core public stored true" && fake.asked.size() == 1 &&
			          Contains(fake.asked[0], "/v1/extensions/sources"),
			      "the sources, from GET /v1/extensions/sources: " + row);
			fake.Reset({{200, "{\"set\": \"v2.0.1-3\", \"duckdb\": \"v2.0.1\", \"entries\": [{\"name\": "
			                  "\"postgres_scanner\", \"platform\": \"linux_amd64\", \"source\": \"core\", \"sha256\": "
			                  "\"ab\"}]}"}});
			row =
			    One(con, "SELECT \"set\" || ' ' || name || ' ' || platform || ' ' || source || ' ' || sha256 || ' ' || "
			             "(fetched_at IS NULL) FROM acl_platform_extension_store()");
			Check(row == "v2.0.1-3 postgres_scanner linux_amd64 core ab true" &&
			          Contains(fake.asked[0], "/v1/extensions/store"),
			      "the set and its entries, from GET /v1/extensions/store: " + row);
			fake.Reset({{503, "busy"}});
			auto refused = con.Query("SELECT * FROM acl_platform_extension_sources()");
			Check(refused->HasError() && Contains(refused->GetError(), "the orchestrator answered 503"),
			      "an orchestrator that cannot answer says so: " +
			          (refused->HasError() ? refused->GetError() : std::string("it answered")));
		});

		Scenario("a source whose path names its type keeps its extension in the profile (spec 020)", [&] {
			platform(true, {"core", "community"}, true);
			fake.Reset({{200, "{}"}});
			One(con, "ACL ADMIN CLUSTER INSTALL EXTENSION postgres_scanner FROM core");
			// a group's item is not applied on this node (it belongs to no group): the profile only
			Exec(con, "ACL ADMIN CREATE RESOURCE GROUP far (max_sessions 1)");
			One(con, "ACL ADMIN CLUSTER ATTACH 'postgres:dbname=x host=127.0.0.1' AS pgx (SECRET pg) IN GROUP far");
			Refused(con, "ACL ADMIN CLUSTER REMOVE EXTENSION postgres_scanner",
			        "source \"pgx\" needs extension \"postgres_scanner\"");
			One(con, "ACL ADMIN CLUSTER DETACH pgx IN GROUP far");
			auto answer = Answer(con, "ACL ADMIN CLUSTER REMOVE EXTENSION postgres_scanner");
			Check(Contains(answer, "'class': restart"), "a removal is restart class: " + answer);
			Check(items() == "0", "the item left the profile");
		});
	});
}
