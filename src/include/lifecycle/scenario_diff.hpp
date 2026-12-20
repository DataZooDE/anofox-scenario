//===----------------------------------------------------------------------===//
//                         anofox-scenario
//
// lifecycle/scenario_diff.hpp
//
// Streaming diff engine (Phase 3): scenario_diff / scenario_diff_summary,
// plus shared DiffTarget / MergedRelationSQL helpers for zero-ATTACH reads.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"

namespace duckdb {

class Catalog;
class ClientContext;
class ExtensionLoader;
class TableRef;

//! Fully-qualified physical names and column layout for reading/diffing a scenario table
struct DiffTarget {
	string delta_name; // host.__anofox_scenario.s<id>_delta_<t>
	string base_name;  // host.main.<t> or host.__anofox_scenario.s<mat>_mat_<t>
	//! " AT (TIMESTAMP => ...)" pinning a versioned (DuckLake) base to the
	//! scenario's creation time, like the scan and merge-back; else empty
	string base_at;
	//! The scenario's origin table in its base catalog (not a mat copy):
	//! what the 3-arg diff's 'main' side reads, pinned by origin_at
	string origin_name;
	string origin_at;
	string base_catalog_name; // the scenario's base := catalog (empty = host)
	vector<string> pk_columns;
	vector<string> payload_columns;
	//! All logical columns in base schema order
	vector<string> all_columns;
	//! Keyless table (bag delta with _count): every column is the identity
	//! (pk_columns), payload_columns is empty, and changes are net I/D counts
	bool keyless = false;
	//! Keyless multiplicity per delta row: the _count column, or 1 for a
	//! pre-v0.4.1 delta not yet upgraded (each old row is one inserted copy)
	string count_expr = "_count";
};

class ScenarioDiff {
public:
	static void RegisterFunctions(ExtensionLoader &loader);

	static Catalog &GetHostCatalog(ClientContext &context);
	static DiffTarget ResolveTarget(ClientContext &context, const string &scenario_name, const string &table_name);
	static string MergedRelationSQL(ClientContext &context, const string &side, const string &table_name,
	                                const DiffTarget &shape);
	static unique_ptr<TableRef> SQLToSubquery(ClientContext &context, const string &sql);
	static string ColumnList(const vector<string> &columns, const string &prefix = "");
};

} // namespace duckdb
