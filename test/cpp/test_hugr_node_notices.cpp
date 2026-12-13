// Spec 057: a node tells the orchestrator its policy writes and hears the others' (duckdb-acl spec 213's stage 3). The
// relay runs against a fake orchestrator - a transport that records what it is asked, holds a long poll until a notice
// or its hold ends, and can be down or stalled - over an instance whose policy store is a database of its own: the
// hook is acl's NodeTraits::policy_written, the notices go to PolicyStore::PolicyNotice, the interval is the instance's
// acl_version_check_interval, as the agent wires them. Another node's write is a bump of the stored version (what a
// write elsewhere leaves in the store); a relayed notice of it makes the next statement read it. Build + run via
// `GEN=ninja make test-cpp`.

#include "acl_test_util.hpp"

#include "acl_policy.hpp"
#include "hugr_node_notices.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

using namespace duckdb;
using namespace acl_test;

namespace {

using Clock = std::chrono::steady_clock;

void SleepMs(int64_t ms) {
	std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

//! true once `condition` holds, polled every 10 ms for at most `ms`
bool Eventually(int64_t ms, const std::function<bool()> &condition) {
	auto deadline = Clock::now() + std::chrono::milliseconds(ms);
	while (Clock::now() < deadline) {
		if (condition()) {
			return true;
		}
		SleepMs(10);
	}
	return condition();
}

//! the fake orchestrator: hugr-platform spec 023's node API over one notice sequence
struct FakeOrchestrator {
	std::mutex lock;
	std::condition_variable changed;
	std::vector<int64_t> reports; // versions taken, in order
	std::vector<std::string> polls;
	int64_t seq = 0, version = -1; // the newest notice (none yet: {0, -1}, as the orchestrator answers it)
	int64_t hold_ms = 200;         // a long poll's hold before its 204 (the orchestrator's 25 s)
	bool down = false;             // every poll and report has no answer
	bool stall = false;            // a report or a poll waits until this is cleared
	int report_failures = 0;       // the next reports answered 503
	int64_t report_delay_ms = 0;
	bool released = false; // the end of the test: nothing waits any more

	hugr_node::OrchestratorAnswer Answer(const std::string &path, const std::string *body) {
		std::unique_lock<std::mutex> guard(lock);
		changed.wait(guard, [&]() { return !stall || released; });
		if (down) {
			return {};
		}
		if (body) {
			if (report_delay_ms > 0) {
				guard.unlock();
				SleepMs(report_delay_ms);
				guard.lock();
			}
			if (path != "/v1/policy-written") {
				return {404, ""};
			}
			if (report_failures > 0) {
				report_failures--;
				return {503, "busy"};
			}
			int64_t s = 0, v = 0;
			// the body is {"version": N}: read as a notice with seq 0
			if (!hugr_node::ParsePolicyNotice("{\"seq\":0," + body->substr(1), s, v)) {
				return {400, "send {\"version\": <the policy version>}"};
			}
			reports.push_back(v);
			changed.notify_all();
			return {204, ""};
		}
		polls.push_back(path);
		auto at = path.find("?after=");
		if (path.compare(0, 18, "/v1/policy-notices") != 0) {
			return {404, ""};
		}
		if (at == std::string::npos) {
			return {200, Notice()};
		}
		auto after = std::stoll(path.substr(at + 7));
		changed.wait_for(guard, std::chrono::milliseconds(hold_ms), [&]() { return seq != after || down || released; });
		if (down) {
			return {};
		}
		return seq != after ? hugr_node::OrchestratorAnswer {200, Notice()} : hugr_node::OrchestratorAnswer {204, ""};
	}
	std::string Notice() {
		return "{\"seq\": " + std::to_string(seq) + ", \"version\": " + std::to_string(version) + "}";
	}
	//! another node's report relayed: the sequence moves
	void Relay(int64_t v) {
		std::lock_guard<std::mutex> guard(lock);
		seq++;
		version = v;
		changed.notify_all();
	}
	template <class F>
	auto With(F f) -> decltype(f()) {
		std::lock_guard<std::mutex> guard(lock);
		auto out = f();
		changed.notify_all();
		return out;
	}
};

//! what the relay told acl, in order
struct Told {
	std::mutex lock;
	std::vector<int64_t> versions;
	void Add(int64_t v) {
		std::lock_guard<std::mutex> guard(lock);
		versions.push_back(v);
	}
	int64_t Count(int64_t v) {
		std::lock_guard<std::mutex> guard(lock);
		return std::count(versions.begin(), versions.end(), v);
	}
	idx_t Size() {
		std::lock_guard<std::mutex> guard(lock);
		return versions.size();
	}
};

} // namespace

int main() {
	return RunMain("a node tells the orchestrator its policy writes and hears the others' (spec 057)", [] {
		Scenario("a long poll's answer: {seq, version}, both integers, or nothing", [] {
			int64_t seq = 0, version = 0;
			Check(hugr_node::ParsePolicyNotice("{\"seq\": 3, \"version\": 41}", seq, version) && seq == 3 &&
			          version == 41,
			      "a notice");
			Check(hugr_node::ParsePolicyNotice("{\"seq\":0,\"version\":-1}", seq, version) && seq == 0 && version == -1,
			      "no notice yet: {0, -1}, \"something may have changed\"");
			for (auto bad :
			     {"", "[]", "{\"seq\": 1}", "{\"version\": 1}", "{\"seq\": \"1\", \"version\": 2}",
			      "{\"seq\": 1, \"version\": 2.5}", "{\"seq\": 1, \"version\": 18446744073709551615}", "not json"}) {
				Check(!hugr_node::ParsePolicyNotice(bad, seq, version), std::string("not a notice: ") + bad);
			}
		});

		DuckDB db(nullptr);
		Connection con(db);
		Exec(con, "ATTACH ':memory:' AS store");
		Exec(con, "SELECT acl_use_db('store', 'acl', true)");
		Exec(con, "SET GLOBAL acl_allow_anonymous_admin = true");
		Exec(con, "ATTACH ':memory:' AS phys");
		Exec(con, "CREATE TABLE phys.main.orders AS SELECT 1 AS id");
		ExecEach(con, "ACL ADMIN ",
		         "CREATE VIRTUAL CATALOG c; CREATE VIRTUAL TABLE c.orders AS phys.main.orders; CREATE ROLE analyst; "
		         "GRANT CATALOG c TO ROLE analyst WITH (select) MAIN");
		Connection bound(db);
		Exec(bound, "SELECT acl_bind_role('analyst')");
		auto store = acl::PolicyStore::Of(*db.instance);
		auto &instance = *db.instance;
		auto stored = [&]() {
			auto result =
			    con.Query("SELECT CAST(\"value\" AS BIGINT) FROM store.acl.meta WHERE \"key\" = 'policy_version'");
			return result->Collection().GetValue(0, 0).GetValue<int64_t>();
		};
		auto bump = [&]() { // another node's write, as the store holds it
			Exec(con, "UPDATE store.acl.meta SET \"value\" = CAST(CAST(\"value\" AS BIGINT) + 1 AS VARCHAR) WHERE "
			          "\"key\" = 'policy_version'");
		};
		auto statement = [&]() { // a principal's statement: its freshness check
			Exec(bound, "SELECT count(*) FROM information_schema.tables WHERE table_catalog = 'c'");
		};
		int role = 0;
		auto write = [&]() { // this node's policy write
			Exec(con, "ACL ADMIN CREATE ROLE r" + std::to_string(++role));
		};

		// the relay as the agent wires it, over the fake
		auto relay_over = [&](FakeOrchestrator &fake, Told &told) {
			hugr_node::PolicyNoticeRelay::Options options;
			options.transport = [&fake](const std::string &path, const std::string *body, int64_t) {
				return fake.Answer(path, body);
			};
			options.notice = [&told, store](int64_t version) {
				told.Add(version);
				store->PolicyNotice(version);
			};
			options.interval_ms = [&instance]() {
				Value value;
				if (instance.TryGetCurrentSetting("acl_version_check_interval", value) && !value.IsNull()) {
					return value.GetValue<int64_t>();
				}
				return int64_t(1000);
			};
			options.log = [](const std::string &line) {
				std::cout << "        (" << line << ")\n";
			};
			options.backoff_first_ms = 50;
			options.backoff_max_ms = 200;
			auto relay = make_uniq<hugr_node::PolicyNoticeRelay>(std::move(options));
			store->node_traits.policy_written = relay->Hook();
			return relay;
		};
		auto release = [](FakeOrchestrator &fake) {
			fake.With([&]() {
				fake.released = true;
				fake.stall = false;
				return 0;
			});
		};

		Scenario("a write makes one report of its version; a burst makes few, the last the newest", [&] {
			FakeOrchestrator fake;
			Told told;
			auto relay = relay_over(fake, told);
			relay->Start();
			write();
			auto first = stored();
			Check(Eventually(2000, [&]() { return fake.With([&]() { return fake.reports.size() == 1; }); }) &&
			          fake.With([&]() { return fake.reports[0]; }) == first,
			      "one write, one report of the version it made (" + std::to_string(first) + ")");
			fake.With([&]() { return fake.report_delay_ms = 300; });
			for (int i = 0; i < 20; i++) {
				write();
			}
			auto newest = stored();
			Check(Eventually(5000,
			                 [&]() {
				                 return fake.With(
				                     [&]() { return !fake.reports.empty() && fake.reports.back() == newest; });
			                 }),
			      "the burst's last report carries the newest version (" + std::to_string(newest) + ")");
			auto reports = fake.With([&]() { return fake.reports; });
			Check(reports.size() < 1 + 20 / 2, "20 writes while a report takes 300 ms: " +
			                                       std::to_string(reports.size() - 1) + " report(s), coalesced");
			bool rising = true;
			for (idx_t i = 1; i < reports.size(); i++) {
				rising = rising && reports[i] > reports[i - 1];
			}
			Check(rising, "each report is newer than the one before");
			release(fake);
			relay->Stop();
		});

		Scenario("a report not taken is tried again with backoff, carrying the newest version", [&] {
			FakeOrchestrator fake;
			Told told;
			fake.report_failures = 3;
			auto relay = relay_over(fake, told);
			relay->Start();
			write();
			SleepMs(60);
			write(); // while the first is retried: it replaces it
			auto newest = stored();
			Check(Eventually(3000, [&]() { return fake.With([&]() { return !fake.reports.empty(); }); }),
			      "taken after three refusals");
			auto reports = fake.With([&]() { return fake.reports; });
			Check(reports.size() == 1 && reports[0] == newest,
			      "one report taken, with the newest version (" + std::to_string(newest) + ")");
			release(fake);
			relay->Stop();
		});

		Exec(con, "SET GLOBAL acl_policy_notices = true");
		Exec(con, "SET GLOBAL acl_version_check_interval = 0");

		Scenario("a relayed notice reaches PolicyNotice, and the next statement reads the store", [&] {
			FakeOrchestrator fake;
			Told told;
			fake.hold_ms = 60000; // no 204 here: its -1 is the next scenario's
			auto relay = relay_over(fake, told);
			relay->Start();
			Check(Eventually(2000, [&]() { return told.Count(-1) == 1; }),
			      "the first poll asks for the current notice and hands it on ({0, -1} before any)");
			Check(fake.With([&]() { return fake.polls.size() >= 1 && fake.polls[0] == "/v1/policy-notices"; }),
			      "the first poll sends no after");
			statement();
			auto before = store->PolicyVersion();
			bump();
			statement();
			Check(store->PolicyVersion() == before, "another node's write, not relayed, is not read - no poll");
			fake.Relay(before + 1);
			Check(Eventually(2000, [&]() { return told.Count(before + 1) == 1; }), "the relayed version reaches acl");
			statement();
			Check(store->PolicyVersion() == before + 1,
			      "the next statement read the store: version " + std::to_string(store->PolicyVersion()));
			Check(fake.With([&]() { return fake.polls.back() == "/v1/policy-notices?after=1"; }),
			      "the next poll waits after the orchestrator's seq");
			release(fake);
			relay->Stop();
		});

		Scenario("a 204 says something may have changed: a write whose notice was lost is read after a hold", [&] {
			FakeOrchestrator fake;
			Told told;
			fake.hold_ms = 300;
			auto relay = relay_over(fake, told);
			relay->Start();
			Check(Eventually(2000, [&]() { return told.Count(-1) >= 1; }), "listening");
			statement();
			auto before = store->PolicyVersion();
			auto polls = fake.With([&]() { return fake.polls.size(); });
			bump(); // another node's write, its notice lost: nothing is relayed
			auto told_before = told.Count(-1);
			Check(Eventually(2000, [&]() { return told.Count(-1) > told_before; }), "the hold's 204 tells acl -1");
			Check(fake.With([&]() { return fake.polls.size() > polls; }), "and the listener asks again");
			statement();
			Check(store->PolicyVersion() == before + 1,
			      "the write nobody relayed is read at the next statement: version " +
			          std::to_string(store->PolicyVersion()));
			release(fake);
			relay->Stop();
		});

		Scenario("the orchestrator down: -1 once per interval, the store read; back to notices on its answer", [&] {
			Exec(con, "SET GLOBAL acl_version_check_interval = 100");
			FakeOrchestrator fake;
			Told told;
			fake.hold_ms = 60000; // a 204's -1 would read as the fallback's
			auto relay = relay_over(fake, told);
			relay->Start();
			Check(Eventually(2000, [&]() { return told.Count(-1) == 1; }), "the first answer told");
			SleepMs(150);
			statement();
			auto before = store->PolicyVersion();
			fake.With([&]() { return fake.down = true; });
			bump();
			auto start = told.Count(-1);
			SleepMs(1050);
			auto fallbacks = told.Count(-1) - start;
			Check(fallbacks >= 4 && fallbacks <= 12, // at most one per interval (a slow machine runs fewer)
			      "1050 ms down at a 100 ms interval: " + std::to_string(fallbacks) + " -1 notice(s)");
			statement();
			Check(store->PolicyVersion() == before + 1, "down, a write elsewhere is read as acl's poll would read it");
			fake.With([&]() {
				fake.down = false;
				fake.seq = 9;
				return fake.version = before + 1;
			});
			Check(Eventually(2000, [&]() { return told.Count(before + 1) == 1; }),
			      "the orchestrator answers again: its notice is handed on");
			SleepMs(150); // a fallback's period that began before the answer
			auto settled = told.Count(-1);
			SleepMs(500);
			Check(told.Count(-1) == settled, "no -1 once it answers");
			Check(fake.With([&]() { return fake.polls.back() == "/v1/policy-notices?after=9"; }),
			      "polling after its seq again");
			release(fake);
			relay->Stop();
			Exec(con, "SET GLOBAL acl_version_check_interval = 0");
		});

		Scenario("an orchestrator that refuses the route (an older one: 404) is down - acl's poll stands in", [&] {
			Exec(con, "SET GLOBAL acl_version_check_interval = 100");
			FakeOrchestrator fake;
			Told told;
			hugr_node::PolicyNoticeRelay::Options options;
			options.transport = [&fake](const std::string &path, const std::string *body, int64_t) {
				return fake.Answer(path == "/v1/policy-notices" ? "/v1/unknown" : path, body);
			};
			options.notice = [&told](int64_t version) {
				told.Add(version);
			};
			options.interval_ms = []() {
				return int64_t(100);
			};
			options.backoff_first_ms = 50;
			hugr_node::PolicyNoticeRelay relay(std::move(options));
			relay.Start();
			Check(Eventually(1000, [&]() { return told.Count(-1) >= 3; }), "-1 every interval");
			release(fake);
			relay.Stop();
			Exec(con, "SET GLOBAL acl_version_check_interval = 0");
		});

		Scenario("the hook never blocks: a stalled orchestrator does not slow a policy write", [&] {
			FakeOrchestrator fake;
			Told told;
			auto relay = relay_over(fake, told);
			relay->Start();
			Check(Eventually(2000, [&]() { return told.Count(-1) == 1; }), "listening");
			fake.With([&]() { return fake.stall = true; }); // every report and poll waits from here on
			auto start = Clock::now();
			for (int i = 0; i < 5; i++) {
				write();
			}
			auto took = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
			Check(took < 2000, "5 writes while the orchestrator stalls: " + std::to_string(took) + " ms");
			auto newest = stored();
			fake.With([&]() { return fake.stall = false; });
			Check(Eventually(3000,
			                 [&]() {
				                 return fake.With(
				                     [&]() { return !fake.reports.empty() && fake.reports.back() == newest; });
			                 }),
			      "released, the newest version is reported");
			release(fake);
			relay->Stop();
		});

		Scenario("Stop: the newest version still unreported is reported once more; the open poll ends", [&] {
			FakeOrchestrator fake;
			Told told;
			fake.hold_ms = 1000;
			auto relay = relay_over(fake, told);
			relay->Start();
			Check(Eventually(2000, [&]() { return told.Count(-1) == 1; }), "listening");
			fake.With([&]() { return fake.report_failures = 1; });
			write();
			auto newest = stored();
			SleepMs(10); // the first report refused; the retry waits its backoff
			auto start = Clock::now();
			relay->Stop();
			auto took = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
			auto reports = fake.With([&]() { return fake.reports; });
			Check(reports.size() == 1 && reports[0] == newest, "reported at the stop");
			Check(took <= 1500, "the stop waited for the open poll's hold at most: " + std::to_string(took) + " ms");
			write(); // after Stop the hook still runs, and notes into nobody
			Check(fake.With([&]() { return fake.reports.size(); }) == 1, "a write after the stop reports nothing");
		});
		store->node_traits.policy_written = nullptr;
		Exec(con, "SET GLOBAL acl_policy_notices = false");
		Exec(con, "SET GLOBAL acl_version_check_interval = 1000");
	});
}
