// Spec 056: the platform's extension store as a node sees it (hugr-platform spec 021) - the instance's state, the
// orchestrator's ensure, and the two views of the store in the `platform` catalog.
#include "hugr_node_extensions.hpp"

#include "acl_door_common.hpp"
#include "acl_platform.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/extension_helper.hpp"
#include "duckdb/storage/object_cache.hpp"
#include "yyjson.hpp"

#include <algorithm>
#include <chrono>
#include <thread>

namespace duckdb {
namespace hugr_node {

namespace {

//! the state lives in the instance's object cache: two instances in one process know their own platform
class PlatformExtensionsEntry : public ObjectCacheEntry {
public:
	static string ObjectType() {
		return "hugr_node_platform_extensions";
	}
	string GetObjectType() override {
		return ObjectType();
	}
	optional_idx GetEstimatedCacheMemory() const override {
		return optional_idx();
	}
	mutex lock;
	PlatformExtensionState state;
};

shared_ptr<PlatformExtensionsEntry> EntryOf(DatabaseInstance &db) {
	return db.GetObjectCache().GetOrCreate<PlatformExtensionsEntry>(PlatformExtensionsEntry::ObjectType());
}

} // namespace

PlatformExtensionState GetPlatformExtensions(DatabaseInstance &db) {
	auto entry = EntryOf(db);
	lock_guard<mutex> guard(entry->lock);
	return entry->state;
}

void SetPlatformExtensions(DatabaseInstance &db, PlatformExtensionState state) {
	auto entry = EntryOf(db);
	lock_guard<mutex> guard(entry->lock);
	entry->state = std::move(state);
}

bool IsPlatformSource(const vector<string> &sources, const string &source) {
	return std::any_of(sources.begin(), sources.end(),
	                   [&](const string &known) { return StringUtil::CIEquals(known, source); });
}

string SourcesText(const vector<string> &sources) {
	return sources.empty() ? string("none") : StringUtil::Join(sources, ", ");
}

string EnsureRequestJson(const EnsureRequest &request) {
	return "{\"name\":" + acl::JsonQuote(request.name) + ",\"source\":" + acl::JsonQuote(request.source) +
	       ",\"version\":" + acl::JsonQuote(request.version) + ",\"update\":" + (request.update ? "true" : "false") +
	       ",\"duckdb\":" + acl::JsonQuote(DuckDB::LibraryVersion()) +
	       ",\"platform\":" + acl::JsonQuote(DuckDB::Platform()) + "}";
}

EnsureVerdict EnsureVerdictOf(int status) {
	switch (status) {
	case 200:
		return EnsureVerdict::OK;
	case 403:
	case 409:
	case 502:
		return EnsureVerdict::REFUSED;
	case 0:
	case 503:
		return EnsureVerdict::RETRY;
	default:
		return EnsureVerdict::FAILED;
	}
}

string OrchestratorWords(const string &body) {
	string out;
	for (auto c : body) {
		if (out.size() >= 300) {
			break;
		}
		// printable ASCII alone: a cut never splits a character, and nothing else reaches the error
		auto byte = static_cast<unsigned char>(c);
		if (byte == '\n' || byte == '\r' || byte == '\t') {
			if (!out.empty() && out.back() != ' ') {
				out += ' ';
			}
		} else if (byte >= 0x20 && byte < 0x7f) {
			out += c;
		} else if (byte >= 0x80) {
			out += '?';
		}
	}
	StringUtil::Trim(out);
	return out.empty() ? string("(no reason given)") : out;
}

EnsureResult EnsureExtension(const PlatformExtensionState &state, const EnsureRequest &request) {
	using namespace duckdb_yyjson; // NOLINT
	if (!state.orchestrator) {
		throw InvalidInputException("hugr_node: no orchestrator to ensure extension \"%s\"", request.name);
	}
	auto body = EnsureRequestJson(request);
	auto what = "extension \"" + request.name + "\" from \"" + request.source + "\"";
	auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(state.ensure_timeout);
	int64_t backoff_ms = 1000;
	int last_status = 0;
	while (true) {
		auto remaining =
		    std::chrono::duration_cast<std::chrono::seconds>(deadline - std::chrono::steady_clock::now()).count();
		if (remaining < 1) {
			throw IOException("hugr_node: the orchestrator could not ensure %s within %lld s (HUGR_ENSURE_TIMEOUT)%s",
			                  what, static_cast<long long>(state.ensure_timeout),
			                  last_status == 0 ? string(" - it did not answer")
			                                   : " - it answered " + std::to_string(last_status));
		}
		auto answer = state.orchestrator("/v1/extensions", &body, remaining);
		last_status = answer.status;
		switch (EnsureVerdictOf(answer.status)) {
		case EnsureVerdict::OK: {
			auto doc = yyjson_read(answer.body.c_str(), answer.body.size(), 0);
			auto root = doc ? yyjson_doc_get_root(doc) : nullptr;
			if (!root || !yyjson_is_obj(root)) {
				if (doc) {
					yyjson_doc_free(doc);
				}
				throw IOException("hugr_node: the orchestrator's answer to ensure %s is not one this node reads", what);
			}
			EnsureResult result;
			auto set = yyjson_obj_get(root, "set");
			result.set = set && yyjson_is_str(set) ? yyjson_get_str(set) : "";
			auto next_start = yyjson_obj_get(root, "next_start");
			result.next_start = next_start && yyjson_is_bool(next_start) && yyjson_get_bool(next_start);
			yyjson_doc_free(doc);
			return result;
		}
		case EnsureVerdict::REFUSED:
			throw InvalidInputException("hugr_node: the orchestrator refused %s (%d): %s", what, answer.status,
			                            OrchestratorWords(answer.body));
		case EnsureVerdict::FAILED:
			throw IOException("hugr_node: the orchestrator answered %d to ensure %s", answer.status, what);
		case EnsureVerdict::RETRY:
			break;
		}
		// 503 or silence: the store is busy or the orchestrator restarts - again, later, within the deadline
		auto left_ms =
		    std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
		std::this_thread::sleep_for(std::chrono::milliseconds(std::max<int64_t>(0, std::min(backoff_ms, left_ms))));
		backoff_ms = std::min<int64_t>(backoff_ms * 2, 30000);
	}
}

string SetFileOf(const string &extensions_dir, const string &name) {
	return extensions_dir + "/" + ExtensionHelper::GetVersionDirectoryName() + "/" + DuckDB::Platform() +
	       "/repositories/" + PLATFORM_REPOSITORY + "/" + name + ".duckdb_extension";
}

//===--------------------------------------------------------------------===//
// platform.extension_sources, platform.extension_store
//===--------------------------------------------------------------------===//

namespace {

struct RowsBind : public TableFunctionData {
	vector<vector<Value>> rows;
};

struct RowsState : public GlobalTableFunctionState {
	idx_t next = 0;
};

unique_ptr<GlobalTableFunctionState> RowsInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<RowsState>();
}

void RowsScan(ClientContext &, TableFunctionInput &data, DataChunk &output) {
	auto &bind = data.bind_data->Cast<RowsBind>();
	auto &state = data.global_state->Cast<RowsState>();
	idx_t count = 0;
	while (state.next < bind.rows.size() && count < STANDARD_VECTOR_SIZE) {
		auto &row = bind.rows[state.next++];
		for (idx_t c = 0; c < row.size(); c++) {
			output.data[c].SetValue(count, row[c]);
		}
		count++;
	}
	output.SetChildCardinality(count);
}

void VarcharColumns(const vector<const char *> &columns, vector<LogicalType> &types, vector<Identifier> &names) {
	for (auto name : columns) {
		names.push_back(Identifier(name));
		types.push_back(LogicalType::VARCHAR);
	}
}

//! a JSON field as a column's value: a string as it is, null or absent as NULL, anything else as its JSON
Value FieldValue(duckdb_yyjson::yyjson_val *object, const char *field) {
	using namespace duckdb_yyjson; // NOLINT
	auto value = object ? yyjson_obj_get(object, field) : nullptr;
	if (!value || yyjson_is_null(value)) {
		return Value(LogicalType::VARCHAR);
	}
	if (yyjson_is_str(value)) {
		return Value(yyjson_get_str(value));
	}
	size_t length = 0;
	auto text = yyjson_val_write(value, 0, &length);
	if (!text) {
		return Value(LogicalType::VARCHAR);
	}
	string out(text, length);
	free(text);
	return Value(out);
}

//! the orchestrator's answer to a GET of the store's routes, parsed; throws when it does not answer 200 with JSON
struct JsonAnswer {
	explicit JsonAnswer(const PlatformExtensionState &state, const string &path) {
		auto answer = state.orchestrator(path, nullptr, 0);
		if (answer.status != 200) {
			throw IOException("hugr_node: the orchestrator answered %d to %s", answer.status, path);
		}
		doc = duckdb_yyjson::yyjson_read(answer.body.c_str(), answer.body.size(), 0);
		if (!doc || !duckdb_yyjson::yyjson_is_obj(duckdb_yyjson::yyjson_doc_get_root(doc))) {
			if (doc) {
				duckdb_yyjson::yyjson_doc_free(doc);
			}
			throw IOException("hugr_node: the orchestrator's answer to %s is not one this node reads", path);
		}
	}
	~JsonAnswer() {
		duckdb_yyjson::yyjson_doc_free(doc);
	}
	duckdb_yyjson::yyjson_val *Field(const char *name) const {
		return duckdb_yyjson::yyjson_obj_get(duckdb_yyjson::yyjson_doc_get_root(doc), name);
	}
	duckdb_yyjson::yyjson_doc *doc;
};

//! acl_platform_extension_sources(): the platform's sources, as the orchestrator says - none without one
unique_ptr<FunctionData> SourcesBind(ClientContext &context, TableFunctionBindInput &, vector<LogicalType> &types,
                                     vector<Identifier> &names) {
	using namespace duckdb_yyjson; // NOLINT
	VarcharColumns(
	    {"name", "url", "keys", "auth", "auth_state", "last_fetch_at", "last_fetch_outcome", "last_fetch_reason"},
	    types, names);
	auto bind = make_uniq<RowsBind>();
	auto state = GetPlatformExtensions(DatabaseInstance::GetDatabase(context));
	if (!state.orchestrator) {
		return std::move(bind);
	}
	JsonAnswer answer(state, "/v1/extensions/sources");
	auto sources = answer.Field("sources");
	if (!sources || !yyjson_is_arr(sources)) {
		throw IOException("hugr_node: the orchestrator's sources are not a list");
	}
	size_t idx, max;
	yyjson_val *source;
	yyjson_arr_foreach(sources, idx, max, source) {
		auto last = yyjson_obj_get(source, "last_fetch");
		bind->rows.push_back({FieldValue(source, "name"), FieldValue(source, "url"), FieldValue(source, "keys"),
		                      FieldValue(source, "auth"), FieldValue(source, "auth_state"), FieldValue(last, "at"),
		                      FieldValue(last, "outcome"), FieldValue(last, "reason")});
	}
	return std::move(bind);
}

const vector<const char *> STORE_COLUMNS = {"set",     "duckdb",         "name",       "platform", "source",
                                            "version", "footer_version", "source_key", "sha256",   "fetched_at"};

//! acl_platform_extension_store(): the node's set and its entries with their provenance, as the orchestrator says -
//! without one, the set's own files (their name, duckdb, platform and footer's version)
unique_ptr<FunctionData> StoreBind(ClientContext &context, TableFunctionBindInput &, vector<LogicalType> &types,
                                   vector<Identifier> &names) {
	using namespace duckdb_yyjson; // NOLINT
	VarcharColumns(STORE_COLUMNS, types, names);
	auto bind = make_uniq<RowsBind>();
	auto &db = DatabaseInstance::GetDatabase(context);
	auto state = GetPlatformExtensions(db);
	auto null = Value(LogicalType::VARCHAR);
	if (!state.orchestrator) {
		if (state.extensions_dir.empty()) {
			return std::move(bind);
		}
		auto &fs = FileSystem::GetFileSystem(db);
		auto pattern = state.extensions_dir + "/*/*/repositories/" + PLATFORM_REPOSITORY + "/*.duckdb_extension";
		auto files = fs.Glob(pattern);
		std::sort(files.begin(), files.end(),
		          [](const OpenFileInfo &a, const OpenFileInfo &b) { return a.path < b.path; });
		for (auto &file : files) {
			// <set>/<duckdb>/<platform>/repositories/platform/<name>.duckdb_extension
			auto parts = StringUtil::Split(file.path, '/');
			if (parts.size() < 5) {
				continue;
			}
			auto name = parts.back().substr(0, parts.back().size() - string(".duckdb_extension").size());
			auto footer = null;
			try {
				auto handle = fs.OpenFile(file.path, FileFlags::FILE_FLAGS_READ);
				auto meta = ExtensionHelper::ParseExtensionMetaData(*handle);
				if (meta.AppearsValid()) {
					footer = Value(meta.extension_version);
				}
			} catch (std::exception &) { // NOLINT: a file it cannot read shows without its version
			}
			bind->rows.push_back({null, Value(parts[parts.size() - 5]), Value(name), Value(parts[parts.size() - 4]),
			                      null, null, footer, null, null, null});
		}
		return std::move(bind);
	}
	JsonAnswer answer(state, "/v1/extensions/store");
	auto root = yyjson_doc_get_root(answer.doc);
	auto set = FieldValue(root, "set");
	auto duckdb = FieldValue(root, "duckdb");
	auto entries = answer.Field("entries");
	if (!entries || !yyjson_is_arr(entries)) {
		throw IOException("hugr_node: the orchestrator's store entries are not a list");
	}
	size_t idx, max;
	yyjson_val *entry;
	yyjson_arr_foreach(entries, idx, max, entry) {
		bind->rows.push_back({set, duckdb, FieldValue(entry, "name"), FieldValue(entry, "platform"),
		                      FieldValue(entry, "source"), FieldValue(entry, "version"),
		                      FieldValue(entry, "footer_version"), FieldValue(entry, "source_key"),
		                      FieldValue(entry, "sha256"), FieldValue(entry, "fetched_at")});
	}
	return std::move(bind);
}

} // namespace

void RegisterPlatformExtensions(ExtensionLoader &loader) {
	loader.RegisterFunction(
	    TableFunction(Identifier("acl_platform_extension_sources"), {}, RowsScan, SourcesBind, RowsInit));
	loader.RegisterFunction(
	    TableFunction(Identifier("acl_platform_extension_store"), {}, RowsScan, StoreBind, RowsInit));
	constexpr const char *V = "VARCHAR";
	acl::PlatformView sources {
	    "extension_sources",
	    acl::PlatformViewClass::CLUSTER,
	    {{"name", V},
	     {"url", V},
	     {"keys", V},
	     {"auth", V},
	     {"auth_state", V},
	     {"last_fetch_at", V},
	     {"last_fetch_outcome", V},
	     {"last_fetch_reason", V}},
	    "the platform's extension sources, as the orchestrator keeps them (hugr-platform spec 021)"};
	sources.body = "SELECT * FROM acl_platform_extension_sources()";
	acl::RegisterPlatformView(std::move(sources));
	vector<acl::PlatformColumn> store_columns;
	for (auto name : STORE_COLUMNS) {
		store_columns.push_back({name, V});
	}
	acl::PlatformView store {"extension_store", acl::PlatformViewClass::CLUSTER, std::move(store_columns),
	                         "this node's extension set and its entries, with the manifest's provenance (hugr-platform "
	                         "spec 021)"};
	store.body = "SELECT * FROM acl_platform_extension_store()";
	acl::RegisterPlatformView(std::move(store));
}

} // namespace hugr_node
} // namespace duckdb
