//===----------------------------------------------------------------------===//
//                         anofox-scenario
//
// lifecycle/scenario_lifecycle.hpp
//
// CALL-style lifecycle verbs running in the caller's transaction
// (registry v2 path; the legacy scalar functions remain until Phase 2).
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"

namespace duckdb {

class ExtensionLoader;

class ClientContext;

class ScenarioLifecycle {
public:
	static void RegisterFunctions(ExtensionLoader &loader);
	//! The scenario-name rules of scenario_create (throws InvalidInputException)
	static void ValidateName(const string &name);
	//! scenario_create(name, description, mode := 'materialized') followed by
	//! scenario_freeze(name), in the caller's transaction: a frozen copy of
	//! every base table and every base macro as of now (scenario_merge's
	//! snapshot := pins a mapping version this way)
	//! schemas: the base schemas whose tables and macros are copied
	static void CreateFrozenSnapshot(ClientContext &context, const string &name, const string &description,
	                                 const vector<string> &schemas);
};

//! CALL scenario_migrate(): legacy v0.1 layout -> registry v2 (one-way)
class ScenarioMigrate {
public:
	static void RegisterFunctions(ExtensionLoader &loader);
};

//! Phase 6: scenario_merge_preview + CALL scenario_merge
class ScenarioMergeBack {
public:
	static void RegisterFunctions(ExtensionLoader &loader);
};

} // namespace duckdb
