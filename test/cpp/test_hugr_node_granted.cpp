// spec 071: what is asked again after a policy change, for a group whose nodes hold the sources its roles are granted
// (hugr_node_granted.hpp) - each kind of change by itself, and random writes after which the kept answer is the one a
// node that asks everything would get. Pure: a policy in memory, no database.
// Build + run via `GEN=ninja make test-cpp`.

#include "hugr_node_granted.hpp"

#include <cstdio>
#include <random>

using namespace duckdb::hugr_node;

namespace {

int failures = 0;

void Check(bool ok, const std::string &what) {
	std::printf("  %s: %s\n", ok ? "ok" : "FAIL", what.c_str());
	failures += ok ? 0 : 1;
}

using Names = std::set<std::string>;

//! a node that knows: `sales` reached by `loader` in catalog `c`, nobody reaches `crm`
GrantedKept Known() {
	GrantedKept kept;
	kept.loaded = true;
	kept.group = "etl";
	kept.roles = {"loader", "writer"};
	kept.sources = {"crm", "sales"};
	kept.proofs["sales"] = {"loader", "c"};
	return kept;
}

std::string Join(const Names &names) {
	std::string out;
	for (auto &name : names) {
		out += (out.empty() ? "" : ",") + name;
	}
	return out;
}

//! the asks as text: `roles -> sources; ...`
std::string Asked(const std::vector<GrantedChange> &changes, bool everything = false,
                  const Names &roles = {"loader", "writer"}, const Names &sources = {"crm", "sales"},
                  const std::string &group = "etl") {
	auto kept = Known();
	std::string out;
	for (auto &ask : PlanGranted(kept, group, roles, sources, changes, everything)) {
		out += (out.empty() ? "" : "; ") + Join(ask.roles) + " -> " + Join(ask.sources);
	}
	return out;
}

void Expect(const std::string &what, const std::string &asked, const std::string &wanted) {
	Check(asked == wanted, what + " asks [" + wanted + "], got [" + asked + "]");
}

//! a policy of roles, catalogs, objects and bindings, written at random
struct World {
	std::mt19937 random {71};
	Names group_roles;                          // bound to the group
	std::map<std::string, std::string> objects; // "<catalog>.<object>" -> the source it reads
	std::map<std::string, Names> holds;         // role -> catalogs granted
	std::map<std::string, Names> denied;        // role -> objects refused by its own grant
	Names sources;

	std::string Pick(const char *prefix, int count) {
		return prefix + std::to_string(std::uniform_int_distribution<int>(0, count - 1)(random));
	}

	bool Reaches(const std::string &role, const std::string &source, std::string &catalog) {
		for (auto &object : objects) {
			catalog = object.first.substr(0, object.first.find('.'));
			if (object.second == source && holds[role].count(catalog) && !denied[role].count(object.first)) {
				return true;
			}
		}
		return false;
	}

	void Answer(const GrantedAsk &ask, std::map<std::string, GrantedProof> &proofs) {
		for (auto &source : ask.sources) {
			for (auto &role : ask.roles) {
				std::string catalog;
				if (Reaches(role, source, catalog)) {
					proofs[source] = {role, catalog};
					break;
				}
			}
		}
	}

	//! one write, and the rows the policy's log has for it
	GrantedChange Write() {
		auto role = Pick("r", 6), catalog = Pick("c", 3), object = catalog + "." + Pick("o", 5);
		auto flip = [](Names &names, const std::string &name) {
			if (!names.erase(name)) {
				names.insert(name);
			}
		};
		switch (std::uniform_int_distribution<int>(0, 6)(random)) {
		case 0:
			flip(holds[role], catalog);
			return {"role", catalog, role};
		case 1:
			flip(denied[role], object);
			return {"role", catalog, role};
		case 2:
			flip(group_roles, role);
			return {"role", "etl", role};
		case 3:
			objects.erase(object);
			return {"object", catalog, object.substr(object.find('.') + 1)};
		case 4:
			objects[object] = Pick("s", 4);
			// the log's spelling is not the proof's
			catalog[0] = 'C';
			return {"object", catalog, object.substr(object.find('.') + 1)};
		case 5:
			flip(sources, Pick("s", 4)); // the profile's: no row of the policy
			return {"group", "", "etl"};
		default:
			for (auto it = objects.begin(); it != objects.end();) {
				it = it->first.compare(0, catalog.size() + 1, catalog + ".") == 0 ? objects.erase(it) : std::next(it);
			}
			return {"catalog", catalog, ""};
		}
	}
};

} // namespace

int main() {
	std::printf("spec 071: what a policy change asks again\n");
	Expect("nothing new", Asked({}), "");
	Expect("a grant to a role of another group", Asked({{"role", "c", "stranger"}}), "");
	Expect("a group's limits", Asked({{"group", "", "etl"}}), "");
	Expect("a function category", Asked({{"function_grants", "", ""}}), "");
	Expect("a source's own table", Asked({{"source", "sales", "main.t"}}), "");
	Expect("a role that proves nothing", Asked({{"role", "c", "writer"}}), "writer -> crm");
	Expect("the role that is the proof", Asked({{"role", "c", "loader"}}), "loader,writer -> sales; loader -> crm");
	Expect("a role that joined", Asked({}, false, {"loader", "newcomer", "writer"}), "newcomer -> crm");
	Expect("the proof's role left", Asked({}, false, {"writer"}), "writer -> sales");
	Expect("another role left", Asked({}, false, {"loader"}), "");
	Expect("an object of the proof's catalog", Asked({{"object", "C", "t"}}), "loader,writer -> crm,sales");
	Expect("an object of another catalog", Asked({{"object", "d", "t"}}), "loader,writer -> crm");
	Expect("a catalog as a whole", Asked({{"catalog", "c", ""}}), "loader,writer -> crm,sales");
	Expect("a source added", Asked({}, false, {"loader", "writer"}, {"crm", "erp", "sales"}), "loader,writer -> erp");
	Expect("a source removed", Asked({}, false, {"loader", "writer"}, {"crm"}), "");
	Expect("a full flush", Asked({}, true), "loader,writer -> crm,sales");
	Expect("a kind not known here", Asked({{"tomorrow", "", "x"}}), "loader,writer -> crm,sales");
	Expect("another group", Asked({}, false, {"loader", "writer"}, {"crm", "sales"}, "web"),
	       "loader,writer -> crm,sales");
	Expect("a group with no role", Asked({}, true, {}), "");
	{
		auto kept = Known();
		PlanGranted(kept, "etl", kept.roles, {"crm"}, {}, false);
		Check(kept.proofs.empty(), "a source the profile dropped is no longer held");
	}

	// random writes, several between two looks at times: the kept answer is what asking everything answers
	World world;
	GrantedKept kept;
	int wrong = 0, reached = 0, questions = 0;
	for (int look = 0; look < 20000; look++) {
		std::vector<GrantedChange> changes;
		for (int i = std::uniform_int_distribution<int>(0, 3)(world.random); i > 0; i--) {
			changes.push_back(world.Write());
		}
		for (auto &ask : PlanGranted(kept, "etl", world.group_roles, world.sources, changes, false)) {
			world.Answer(ask, kept.proofs);
			questions++;
		}
		std::map<std::string, GrantedProof> fresh;
		world.Answer({world.group_roles, world.sources}, fresh);
		bool same = fresh.size() == kept.proofs.size();
		for (auto &proof : fresh) {
			same = same && kept.proofs.count(proof.first);
		}
		wrong += same ? 0 : 1;
		reached += fresh.empty() ? 0 : 1;
	}
	Check(wrong == 0, "20000 looks after random writes: " + std::to_string(wrong) + " differ from asking everything");
	Check(reached > 5000 && questions > 5000, "... and they reached sources (" + std::to_string(reached) +
	                                              ") and asked (" + std::to_string(questions) + ")");
	std::printf("%s\n", failures ? "FAIL" : "PASS");
	return failures ? 1 : 0;
}
