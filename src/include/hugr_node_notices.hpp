//===----------------------------------------------------------------------===//
// hugr_node_notices.hpp
//
// Spec 057: a node tells the orchestrator its policy writes and hears the others' - duckdb-acl spec 213's stage 3, the
// node's half (hugr-platform spec 023 is the orchestrator's). acl calls NodeTraits::policy_written on the writer's
// thread, under its write lock: the hook notes the newest version and wakes the sender, which reports it (POST
// /v1/policy-written). The listener keeps a long poll open (GET /v1/policy-notices?after=<seq>) and hands each version
// to PolicyStore::PolicyNotice. While the orchestrator cannot be reached, the fallback tells acl "something changed"
// (-1) once per acl_version_check_interval, so the node reads the store as often as acl's own poll would.
//===----------------------------------------------------------------------===//

#pragma once

#include "hugr_node_extensions.hpp"

#include <functional>
#include <thread>

namespace duckdb {
namespace hugr_node {

class PolicyNoticeRelay {
public:
	struct Options {
		//! the orchestrator with the pod's token (OrchestratorRequest); a throw counts as no answer
		OrchestratorTransport transport;
		//! PolicyStore::PolicyNotice
		std::function<void(int64_t version)> notice;
		//! acl_version_check_interval in milliseconds, read at each use
		std::function<int64_t()> interval_ms;
		std::function<void(const string &line)> log;
		//! a long poll's timeout: the orchestrator holds one up to 25 s, so a poll that takes longer has no answer
		int64_t poll_timeout_seconds = 30;
		//! a report's timeout
		int64_t report_timeout_seconds = 5;
		//! the wait after a failed report or poll: the first, doubled up to the longest
		int64_t backoff_first_ms = 1000;
		int64_t backoff_max_ms = 10000;
	};

	explicit PolicyNoticeRelay(Options options);
	~PolicyNoticeRelay();
	PolicyNoticeRelay(const PolicyNoticeRelay &) = delete;
	PolicyNoticeRelay &operator=(const PolicyNoticeRelay &) = delete;

	//! NodeTraits::policy_written: notes the version as the newest pending one and wakes the sender. It takes only the
	//! relay's own lock, which no thread holds across a request, and never calls into acl. It holds the relay's state,
	//! not the relay: installed once, it outlives Stop (a version noted then is reported by nobody)
	std::function<void(int64_t version)> Hook() const;
	//! the sender, the listener and the fallback; a version noted before is reported at once
	void Start();
	//! ends the threads: the sender reports the newest unreported version once more, the listener ends with its open
	//! poll (which the orchestrator answers within 25 s)
	void Stop();

	struct State;

private:
	Options options;
	shared_ptr<State> state;
	std::thread sender, listener, fallback;

	OrchestratorAnswer Call(const string &path, const string *body, int64_t timeout_seconds);
	void Notice(int64_t version);
	void Log(const string &line);
	int64_t NextBackoff(int64_t backoff_ms) const;
	void Send();
	void Listen();
	void FallBack();
};

//! a long poll's 200: {"seq": S, "version": V}, both integers; false for anything else
bool ParsePolicyNotice(const string &body, int64_t &seq, int64_t &version);

} // namespace hugr_node
} // namespace duckdb
