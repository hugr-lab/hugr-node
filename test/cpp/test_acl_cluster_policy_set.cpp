// Spec 074: the extensions of a policy set. A plan asks the orchestrator for nothing; a sync has each extension fetched
// before it writes, and writes nothing when one cannot be. The orchestrator is a fake; no extension is installed here
// (the nodes' ticks install them), so nothing is downloaded. Build + run: `GEN=ninja make && make test-cpp`.
#include "acl_test_util.hpp"

#include "hugr_node_extensions.hpp"

#include "duckdb.hpp"

using namespace duckdb;
using namespace acl_test;

namespace {

std::string One(Connection &con, const std::string &sql) {
	auto result = con.Query(sql);
	if (result->HasError()) {
		return "ERROR: " + result->GetError();
	}
	return result->RowCount() ? result->Collection().GetValue(0, 0).ToString() : "";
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
	return RunMain("the cluster profile's extensions in a policy set (spec 074)", [] {
		DuckDB db(nullptr);
		Connection con(db);
		Exec(con, "ATTACH ':memory:' AS store");
		Exec(con, "SELECT acl_use_db('store','acl',true)");
		Exec(con, "SET GLOBAL acl_allow_anonymous_admin=true");
		FakeOrchestrator fake;
		hugr_node::PlatformExtensionState state;
		state.booted = true;
		state.sources = {"core", "community"};
		state.ensure_timeout = 5;
		state.orchestrator = [&](const std::string &path, const std::string *body, int64_t) {
			return fake.Answer(path, body);
		};
		hugr_node::SetPlatformExtensions(*db.instance, std::move(state));
		auto items = [&]() {
			return One(con, "SELECT count(*) FROM acl_cluster_items()");
		};

		Scenario("a plan of the profile asks for nothing; a sync asks before it writes", [&] {
			One(con, "ACL ADMIN CREATE POLICY SET nodes CONTAINS (bootstrap)");
			const std::string files = "'{\"kind\": \"sql\", \"sql\": \"CLUSTER INSTALL EXTENSION postgres_scanner "
			                          "VERSION ''v9'' FROM core\"}'";
			auto version = One(con, "SELECT acl_cluster_version()");
			fake.Reset({{200, "{}"}});
			auto plan = One(con, "SELECT action || ' ' || name FROM acl_plan_policy_set(" + files + ", '', 'nodes')");
			Check(plan == "create postgres_scanner" && fake.asked.empty() && items() == "0", "a plan: " + plan);
			fake.Reset({{502, "the signature of postgres_scanner does not verify"}});
			Refused(con, "ACL ADMIN SYNC POLICY SET nodes " + files, "does not verify");
			Check(items() == "0" && One(con, "SELECT acl_cluster_version()") == version, "refused: nothing written");
			fake.Reset({{200, "{}"}});
			One(con, "SELECT action FROM acl_sync_policy_set(" + files + ", '', 'nodes')");
			Check(items() == "1" && fake.asked.size() == 1 && Contains(fake.asked[0], "\"version\":\"v9\"") &&
			          Contains(fake.asked[0], "\"update\":false"),
			      "asked once, then written: " + (fake.asked.empty() ? std::string() : fake.asked[0]));
			fake.Reset({{200, "{}"}});
			auto again = One(con, "SELECT action FROM acl_sync_policy_set(" + files + ", '', 'nodes')");
			Check(again == "unchanged" && fake.asked.empty(), "stated again: nothing asked");
			const std::string moved = "'{\"kind\": \"sql\", \"sql\": \"CLUSTER INSTALL EXTENSION postgres_scanner "
			                          "VERSION ''v10'' FROM core\"}'";
			One(con, "SELECT action FROM acl_sync_policy_set(" + moved + ", '', 'nodes')");
			Check(fake.asked.size() == 1 && Contains(fake.asked[0], "\"update\":true"), "another version is an update");
			auto held = One(con, "SELECT \"class\" || ' ' || spec FROM acl_cluster_items()");
			Check(Contains(held, "restart ") && Contains(held, "v10"), "the item: " + held);
			auto said = One(con, "SELECT entry FROM acl_export_policy('nodes', '', 'sql')");
			Check(said == "CLUSTER INSTALL EXTENSION \"postgres_scanner\" VERSION 'v10' FROM \"core\";", said);
		});

		Scenario("a source the platform does not list is a refusal of the plan", [&] {
			fake.Reset({{200, "{}"}});
			auto note = One(con, "SELECT note FROM acl_plan_policy_set('{\"kind\": \"sql\", \"sql\": \"CLUSTER INSTALL "
			                     "EXTENSION mssql FROM nowhere\"}', '', 'nodes')");
			Check(Contains(note, "is not one of the platform's extension sources") && fake.asked.empty(), note);
		});

		Scenario("the statement alone still refuses an item that stands", [&] {
			Refused(con, "ACL ADMIN CLUSTER INSTALL EXTENSION postgres_scanner FROM core", "already in the profile");
		});

		Scenario("a restore asks for the extensions of the backup's profile before it writes", [&] {
			Exec(con, "CREATE TABLE memory.main.kept AS SELECT entry FROM acl_backup_policy()");
			Exec(con, "ATTACH ':memory:' AS fresh");
			Exec(con, "SELECT acl_use_db('fresh','acl',true)");
			const std::string restore = "ACL ADMIN RESTORE POLICY FROM (SELECT entry FROM memory.main.kept)";
			fake.Reset({{502, "the signature of postgres_scanner does not verify"}});
			Refused(con, restore, "does not verify");
			Check(items() == "0" && One(con, "SELECT count(*) FROM fresh.acl.policy_sets") == "0", "nothing written");
			fake.Reset({{200, "{}"}});
			Exec(con, restore);
			Check(items() == "1" && fake.asked.size() == 1 && Contains(fake.asked[0], "\"version\":\"v10\""),
			      "asked once, then written: " + (fake.asked.empty() ? std::string() : fake.asked[0]));
		});
	});
}
