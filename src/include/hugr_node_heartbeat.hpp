//===----------------------------------------------------------------------===//
// hugr_node_heartbeat.hpp
//
// Spec 081: the heartbeat's own thread. The orchestrator takes a node it has not heard of for three intervals as lost,
// and the front seats nobody there; the tick, which applies the profile, may take longer than that - a source that is
// slow to attach. So the beat does not wait for the tick: it says what the last finished tick left.
//===----------------------------------------------------------------------===//

#pragma once

#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>
#include <utility>

namespace duckdb {
namespace hugr_node {

class HeartbeatThread {
public:
	//! `beat` sends one heartbeat and logs its own failures: what it throws is dropped, and the next one is sent on
	//! time
	HeartbeatThread(std::chrono::milliseconds interval, std::function<void()> beat)
	    : interval(interval), beat(std::move(beat)) {
	}
	~HeartbeatThread() {
		Stop();
	}
	HeartbeatThread(const HeartbeatThread &) = delete;
	HeartbeatThread &operator=(const HeartbeatThread &) = delete;

	//! the first beat at once, then on the interval's own clock; a second Start does nothing
	void Start() {
		if (!thread.joinable()) {
			thread = std::thread([this]() { Run(); });
		}
	}
	//! ends the thread after the beat it is sending, if any
	void Stop() {
		{
			std::lock_guard<std::mutex> guard(lock);
			stopping = true;
		}
		wake.notify_all();
		if (thread.joinable()) {
			thread.join();
		}
	}

private:
	std::chrono::milliseconds interval;
	std::function<void()> beat;
	std::thread thread;
	std::mutex lock;
	std::condition_variable wake;
	bool stopping = false;

	void Run() {
		auto next = std::chrono::steady_clock::now();
		std::unique_lock<std::mutex> guard(lock);
		while (!stopping) {
			guard.unlock();
			try {
				beat();
			} catch (...) { // NOLINT: nothing may escape a thread
			}
			guard.lock();
			// a slow beat does not push every later one back, nor is a missed one made up for
			next += interval;
			auto now = std::chrono::steady_clock::now();
			if (next < now) {
				next = now;
			}
			wake.wait_until(guard, next, [this]() { return stopping; });
		}
	}
};

} // namespace hugr_node
} // namespace duckdb
