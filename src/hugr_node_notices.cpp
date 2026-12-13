// Spec 057: a node tells the orchestrator its policy writes and hears the others' (hugr_node_notices.hpp).
//
// Three threads of the agent's, and one lock of their own that none holds across a request:
//   - the sender reports the newest version this node's writes made; versions that come while it sends are coalesced
//     into the next report, and a failed report is tried again with backoff, carrying the newest version;
//   - the listener keeps a long poll open and hands each relayed version to acl; a 204 (a hold with no notice) tells
//     acl "something may have changed" and asks again at once - a lost notice is read within a hold;
//   - the fallback, while the listener has no answer, tells acl "something changed" once per
//     acl_version_check_interval - the node reads the store as often as acl's poll would, and never serves an old
//     grant because the orchestrator is down.
// A notice is a version and nothing else, both ways: what changed is read by acl from the store's log.

#include "hugr_node_notices.hpp"

#include "yyjson.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <limits>
#include <mutex>

namespace duckdb {
namespace hugr_node {

//! the shared part: the hook holds it too, so it lives as long as the trait that calls the hook
struct PolicyNoticeRelay::State {
	std::mutex lock;
	//! every change below wakes every thread; each waits on its own condition
	std::condition_variable wake;
	//! the newest version this node's writes made
	int64_t pending = -1;
	bool stopping = false;
	//! the listener has no answer from the orchestrator: the fallback runs
	bool down = false;
};

namespace {

//! the fallback's shortest period: acl_version_check_interval = 0 (a check on every batch) is not a busy loop here
constexpr int64_t FALLBACK_MIN_MS = 100;

bool IntField(duckdb_yyjson::yyjson_val *object, const char *field, int64_t &out) {
	using namespace duckdb_yyjson; // NOLINT
	auto value = yyjson_obj_get(object, field);
	if (!value) {
		return false;
	}
	if (yyjson_is_sint(value)) {
		out = yyjson_get_sint(value);
		return true;
	}
	if (yyjson_is_uint(value) && yyjson_get_uint(value) <= uint64_t(std::numeric_limits<int64_t>::max())) {
		out = int64_t(yyjson_get_uint(value));
		return true;
	}
	return false;
}

string StatusText(const OrchestratorAnswer &answer) {
	return answer.status == 0 ? string("no answer") : "status " + std::to_string(answer.status);
}

} // namespace

bool ParsePolicyNotice(const string &body, int64_t &seq, int64_t &version) {
	using namespace duckdb_yyjson; // NOLINT
	auto doc = yyjson_read(body.c_str(), body.size(), 0);
	if (!doc) {
		return false;
	}
	auto root = yyjson_doc_get_root(doc);
	bool ok = yyjson_is_obj(root) && IntField(root, "seq", seq) && IntField(root, "version", version);
	yyjson_doc_free(doc);
	return ok;
}

PolicyNoticeRelay::PolicyNoticeRelay(Options options_p)
    : options(std::move(options_p)), state(make_shared_ptr<State>()) {
}

PolicyNoticeRelay::~PolicyNoticeRelay() {
	Stop();
}

std::function<void(int64_t version)> PolicyNoticeRelay::Hook() const {
	auto shared = state;
	return [shared](int64_t version) {
		{
			std::lock_guard<std::mutex> guard(shared->lock);
			if (version <= shared->pending) {
				return;
			}
			shared->pending = version;
		}
		shared->wake.notify_all();
	};
}

void PolicyNoticeRelay::Start() {
	if (sender.joinable()) {
		return;
	}
	// nothing may escape a thread; a listener that ended by an error leaves the fallback running, never a node that is
	// told nothing
	auto guarded = [this](void (PolicyNoticeRelay::*body)(), const char *name) {
		try {
			(this->*body)();
		} catch (...) { // NOLINT: its text is not logged - the class of a failure here is no help, a value might be
			Log(string("the ") + name + " ended by an error");
		}
		if (body == &PolicyNoticeRelay::Listen) {
			{
				std::lock_guard<std::mutex> guard(state->lock);
				state->down = true;
			}
			state->wake.notify_all();
		}
	};
	sender = std::thread(guarded, &PolicyNoticeRelay::Send, "sender");
	listener = std::thread(guarded, &PolicyNoticeRelay::Listen, "listener");
	fallback = std::thread(guarded, &PolicyNoticeRelay::FallBack, "fallback");
}

void PolicyNoticeRelay::Stop() {
	{
		std::lock_guard<std::mutex> guard(state->lock);
		state->stopping = true;
	}
	state->wake.notify_all();
	for (auto thread : {&sender, &fallback, &listener}) {
		if (thread->joinable()) {
			thread->join();
		}
	}
}

OrchestratorAnswer PolicyNoticeRelay::Call(const string &path, const string *body, int64_t timeout_seconds) {
	try {
		return options.transport(path, body, timeout_seconds);
	} catch (...) { // NOLINT: no answer - the token file unread, the connection refused: the caller decides
		return OrchestratorAnswer();
	}
}

void PolicyNoticeRelay::Notice(int64_t version) {
	try {
		options.notice(version);
	} catch (...) { // NOLINT: a note in acl does not throw; nothing of a thread's may escape it
	}
}

void PolicyNoticeRelay::Log(const string &line) {
	try {
		if (options.log) {
			options.log("policy notices: " + line);
		}
	} catch (...) { // NOLINT
	}
}

int64_t PolicyNoticeRelay::NextBackoff(int64_t backoff_ms) const {
	return backoff_ms == 0 ? options.backoff_first_ms : std::min(backoff_ms * 2, options.backoff_max_ms);
}

void PolicyNoticeRelay::Send() {
	int64_t reported = -1;
	int64_t backoff_ms = 0;
	std::unique_lock<std::mutex> guard(state->lock);
	while (true) {
		if (backoff_ms > 0) {
			// after a failure: the backoff first (a newer version waits for it too), the stop cuts it short
			state->wake.wait_for(guard, std::chrono::milliseconds(backoff_ms), [&]() { return state->stopping; });
		}
		state->wake.wait(guard, [&]() { return state->stopping || state->pending > reported; });
		if (state->pending <= reported) {
			return; // stopping, everything reported
		}
		auto version = state->pending;
		auto last = state->stopping; // stopping: one more report of the newest version, then the end
		guard.unlock();
		auto body = "{\"version\":" + std::to_string(version) + "}";
		auto answer = Call("/v1/policy-written", &body, options.report_timeout_seconds);
		auto ok = answer.status >= 200 && answer.status <= 299;
		if (ok && backoff_ms > 0) {
			Log("reports reach the orchestrator again");
		} else if (!ok && backoff_ms == 0) {
			Log("a report was not taken (" + StatusText(answer) + ") - tried again with the newest version");
		}
		guard.lock();
		if (ok) {
			reported = std::max(reported, version);
			backoff_ms = 0;
		} else {
			backoff_ms = NextBackoff(backoff_ms);
		}
		if (last) {
			if (!ok) {
				Log("stopping with version " + std::to_string(version) + " not reported");
			}
			return;
		}
	}
}

void PolicyNoticeRelay::Listen() {
	bool has_after = false;
	int64_t after = 0;
	int64_t backoff_ms = 0;
	while (true) {
		{
			std::lock_guard<std::mutex> guard(state->lock);
			if (state->stopping) {
				return;
			}
		}
		// the first poll asks for the current notice (no `after`): the node starts from the platform's state
		auto path = has_after ? "/v1/policy-notices?after=" + std::to_string(after) : string("/v1/policy-notices");
		auto answer = Call(path, nullptr, options.poll_timeout_seconds);
		int64_t seq = 0, version = 0;
		bool answered = false;
		if (answer.status == 204) {
			// a hold that ended with no notice still says "something may have changed": a notice lost on its way (a
			// writer that stopped before its report, a replica restarted before it wrote) is read within a hold, 25 s
			Notice(-1);
			answered = true;
		} else if (answer.status == 200 && ParsePolicyNotice(answer.body, seq, version)) {
			Notice(version);
			after = seq;
			has_after = true;
			answered = true;
		}
		bool was_down;
		{
			std::lock_guard<std::mutex> guard(state->lock);
			was_down = state->down;
			state->down = !answered;
		}
		if (answered) {
			backoff_ms = 0;
			if (was_down) {
				Log("the orchestrator answers again - the store is read when it tells of a write");
			}
			continue; // a notice or a 204: ask again at once
		}
		if (!was_down) {
			state->wake.notify_all(); // the fallback starts now
			Log("the orchestrator cannot be reached (" + StatusText(answer) +
			    ") - the store is read every acl_version_check_interval until it answers");
		}
		backoff_ms = NextBackoff(backoff_ms);
		std::unique_lock<std::mutex> guard(state->lock);
		state->wake.wait_for(guard, std::chrono::milliseconds(backoff_ms), [&]() { return state->stopping; });
	}
}

void PolicyNoticeRelay::FallBack() {
	std::unique_lock<std::mutex> guard(state->lock);
	while (true) {
		state->wake.wait(guard, [&]() { return state->stopping || state->down; });
		if (state->stopping) {
			return;
		}
		guard.unlock();
		Notice(-1); // "something changed": the next statement whose check is due reads the store
		int64_t interval = 1000;
		try {
			interval = options.interval_ms();
		} catch (...) { // NOLINT: acl's default
		}
		guard.lock();
		state->wake.wait_for(guard, std::chrono::milliseconds(std::max(interval, FALLBACK_MIN_MS)),
		                     [&]() { return state->stopping; });
	}
}

} // namespace hugr_node
} // namespace duckdb
