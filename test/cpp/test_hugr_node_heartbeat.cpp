// Spec 081: the heartbeat's own thread (hugr_node_heartbeat.hpp) - the beats keep their interval while the caller's
// thread waits, one that throws or is slow stops nothing, and Stop ends at once. Build + run via
// `GEN=ninja make test-cpp`.

#include "acl_test_util.hpp"

#include "hugr_node_heartbeat.hpp"

#include <atomic>
#include <stdexcept>

using namespace acl_test;
using duckdb::hugr_node::HeartbeatThread;
using Clock = std::chrono::steady_clock;
using std::chrono::milliseconds;

int main() {
	return RunMain("the heartbeat's own thread (spec 081)", [] {
		// the first beat comes at once, the next ones while this thread waits, an error of one ends nothing
		Scenario("the beats keep their interval", [] {
			std::atomic<int> beats {0};
			HeartbeatThread heartbeat(milliseconds(20), [&]() {
				if (beats++ % 2 == 0) {
					throw std::runtime_error("no answer");
				}
			});
			Check(beats == 0, "nothing is sent before Start");
			heartbeat.Start();
			heartbeat.Start();
			std::this_thread::sleep_for(milliseconds(500));
			Check(beats >= 5, "the beats go on while the tick's thread waits, whatever one of them throws");
			heartbeat.Stop();
			auto sent = beats.load();
			std::this_thread::sleep_for(milliseconds(100));
			Check(beats == sent, "nothing is sent after Stop");
			heartbeat.Stop();
		});
		// a beat slower than the interval is not made up for by a burst
		Scenario("a slow beat", [] {
			std::atomic<int> beats {0};
			HeartbeatThread heartbeat(milliseconds(10), [&]() {
				if (beats++ == 0) {
					std::this_thread::sleep_for(milliseconds(300));
				}
			});
			heartbeat.Start();
			std::this_thread::sleep_for(milliseconds(330));
			heartbeat.Stop();
			Check(beats < 15, "the beats a slow one missed are not sent together after it");
		});
		// Stop does not wait for the interval, and one never started stops
		Scenario("the end", [] {
			std::atomic<int> beats {0};
			HeartbeatThread heartbeat(milliseconds(60000), [&]() { beats++; });
			heartbeat.Start();
			while (beats == 0) {
				std::this_thread::sleep_for(milliseconds(1));
			}
			auto began = Clock::now();
			heartbeat.Stop();
			Check(Clock::now() - began < milliseconds(5000), "Stop does not wait for the next beat");
			HeartbeatThread never(milliseconds(10), [&]() { beats++; });
			never.Stop();
			Check(beats == 1, "one beat in a minute's interval, none from the thread never started");
		});
	});
}
