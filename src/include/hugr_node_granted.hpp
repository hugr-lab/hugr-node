//===----------------------------------------------------------------------===//
// hugr_node_granted.hpp - which sources the roles of a node's resource group reach, kept (spec 071)
//
// A group whose source set is GRANTED holds the sources its roles are granted. The node asks acl once
// (acl_reached_sources, duckdb-acl spec 231: per source the role, the catalog and the object that prove it is reached)
// and keeps the answer; the policy's own change log (duckdb-acl spec 232) says what to ask again:
//   - a role of the group whose grants changed, or that joined it: that role, over the sources nobody was known to
//   reach;
//   - a proof whose role changed or left, or whose catalog changed: that source, over all the group's roles - another
//     may reach it;
//   - an object, a function or a catalog as a whole: every source nobody was known to reach, over all the roles;
//   - everything (acl dropped every cache, a kind not known here): all of it, as at the start.
// A role of another group, a group's limits, a script, a function category, a source's own schema: nothing.
// Pure: what changed in, what to ask out; acl_cluster.cpp asks. Simulated in test/cpp/test_hugr_node_granted.cpp.
//===----------------------------------------------------------------------===//

#pragma once

#include "hugr_node_tick.hpp"

#include <map>
#include <set>
#include <string>
#include <vector>

namespace duckdb {
namespace hugr_node {

//! A row of the policy's change log (duckdb-acl PolicyStore::PolicyTouched)
struct GrantedChange {
	std::string kind;
	std::string vcat;
	std::string name;
};

//! What proves a source is reached: while the role's grants and the catalog stand, so does it
struct GrantedProof {
	std::string role;
	std::string vcat;
};

struct GrantedKept {
	bool loaded = false;
	std::string group;
	std::set<std::string> roles;                //! the group's, as last read
	std::set<std::string> sources;              //! the profile's, lowercased, as last asked
	std::map<std::string, GrantedProof> proofs; //! a reached source, lowercased
};

//! One question: which of `sources` do `roles` reach
struct GrantedAsk {
	std::set<std::string> roles;
	std::set<std::string> sources;
};

//! `kept` as it is without what the changes broke, and what to ask. An answer is added to `kept.proofs`
inline std::vector<GrantedAsk> PlanGranted(GrantedKept &kept, const std::string &group,
                                           const std::set<std::string> &roles, const std::set<std::string> &sources,
                                           const std::vector<GrantedChange> &changes, bool everything) {
	std::set<std::string> dirty;    // the group's roles whose grants changed, or that joined it
	std::set<std::string> catalogs; // whose objects changed
	for (auto &change : changes) {
		if (change.kind == "role" || (change.kind == "function_grants" && !change.name.empty())) {
			if (roles.count(change.name)) {
				dirty.insert(change.name);
			}
		} else if (change.kind == "object" || change.kind == "catalog" || change.kind == "function") {
			everything = everything || change.vcat.empty();
			catalogs.insert(TickLower(change.vcat));
		} else if (change.kind != "group" && change.kind != "source" && change.kind != "function_grants") {
			everything = true;
		}
	}
	std::vector<GrantedAsk> asks;
	auto ask = [&](const std::set<std::string> &of_roles, const std::set<std::string> &of_sources) {
		if (!of_roles.empty() && !of_sources.empty()) {
			asks.push_back({of_roles, of_sources});
		}
	};
	if (everything || !kept.loaded || kept.group != group) {
		kept = GrantedKept();
		ask(roles, sources);
	} else {
		for (auto &role : roles) {
			if (!kept.roles.count(role)) {
				dirty.insert(role);
			}
		}
		std::set<std::string> unknown; // asked over all the roles: new here, its proof gone, an object changed
		std::set<std::string> nobodys; // known to be reached by none: only a changed role can have changed that
		for (auto &source : sources) {
			auto proof = kept.proofs.find(source);
			if (proof == kept.proofs.end()) {
				(kept.sources.count(source) && catalogs.empty() ? nobodys : unknown).insert(source);
			} else if (dirty.count(proof->second.role) || !roles.count(proof->second.role) ||
			           catalogs.count(TickLower(proof->second.vcat))) {
				kept.proofs.erase(proof);
				unknown.insert(source);
			}
		}
		for (auto proof = kept.proofs.begin(); proof != kept.proofs.end();) {
			proof = sources.count(proof->first) ? std::next(proof) : kept.proofs.erase(proof);
		}
		ask(roles, unknown);
		ask(dirty, nobodys);
	}
	kept.loaded = true;
	kept.group = group;
	kept.roles = roles;
	kept.sources = sources;
	return asks;
}

} // namespace hugr_node
} // namespace duckdb
