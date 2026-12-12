//===----------------------------------------------------------------------===//
//                         anofox-scenario
//
// catalog/scenario_macros.hpp
//
// Macros branch like rows (docs/design/scenario-macros.md): CREATE [OR
// REPLACE] MACRO / DROP MACRO inside an attached scenario write an overlay
// row to __anofox_scenario.scenario_macros instead of the catalog. Lookups
// resolve the overlay first and fall through to the base's macros; diff,
// merge preview and merge read the overlay. All writes go through the
// catalog / DataTable APIs in the caller's transaction, like the registry.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"
#include "duckdb/common/enums/catalog_type.hpp"

namespace duckdb {

class Catalog;
class CatalogEntry;
class ClientContext;
class CreateMacroInfo;
class ExtensionLoader;
class SchemaCatalogEntry;
struct ScenarioRegistryEntry;

//! One overlay row of a scenario
struct ScenarioMacroRow {
	row_t row_id = -1;
	string schema_name;
	string macro_name;
	//! "scalar" or "table"
	string kind;
	//! The scenario's definition (canonical CREATE MACRO statement, unqualified);
	//! absent = the scenario dropped the macro
	bool has_definition = false;
	string definition;
	//! The base's definition when the scenario first touched the name;
	//! absent = the base had no such macro
	bool has_origin = false;
	string origin;
};

//! A macro of some side (base or scenario), resolved: (schema, name, kind) -> definition
struct ScenarioMacroKey {
	string schema_name;
	string macro_name;
	string kind;
	bool operator<(const ScenarioMacroKey &other) const;
};
using ScenarioMacroSet = map<ScenarioMacroKey, string>;

//! One pending macro change of a scenario, as merge-back sees it
struct ScenarioMacroAction {
	ScenarioMacroRow row;
	//! the base's definition now (canonical); absent = no such macro now
	bool has_current = false;
	string current;
	//! the base changed since the scenario first touched the macro
	bool conflict = false;
	//! "create macro" / "replace macro" / "drop macro" ("table macro" for table macros)
	string action;
	//! logical name: bare in main, "<schema>.<name>" otherwise
	string key;
};

class ScenarioMacros {
public:
	static constexpr const char *TABLE_NAME = "scenario_macros";

	//! "scalar" for (scalar) function / macro lookups, "table" for table
	//! function / table macro lookups, "" for anything else
	static string KindOf(CatalogType type);
	//! The kind of a macro catalog entry or create info type
	static string KindOfMacroType(CatalogType type);

	//! The overlay rows of a scenario, cached per transaction and connection
	static shared_ptr<const vector<ScenarioMacroRow>> Load(ClientContext &context, Catalog &host_catalog,
	                                                       int64_t scenario_id);
	//! The overlay row for (schema, name, kind), if any
	static const ScenarioMacroRow *Find(const vector<ScenarioMacroRow> &rows, const string &schema_name,
	                                    const string &macro_name, const string &kind);

	//! Canonical statement of a macro: CREATE MACRO <name> <definitions>;
	//! unqualified (the schema is stored apart)
	static string Render(const CreateMacroInfo &info, const string &macro_name);
	//! Re-render a stored definition with the running DuckDB, so formatting
	//! differences between versions do not count as changes
	static string Canonical(ClientContext &context, const string &definition);
	//! Parse a stored definition
	static unique_ptr<CreateMacroInfo> Parse(ClientContext &context, const string &definition);

	//! The base macro (schema, name, kind) in the host, if any
	static optional_ptr<CatalogEntry> GetBaseMacro(ClientContext &context, Catalog &host_catalog,
	                                               const string &schema_name, const string &macro_name,
	                                               const string &kind);
	//! Every user macro of the host (all schemas but the internal one), canonical
	static ScenarioMacroSet ListBaseMacros(ClientContext &context, Catalog &host_catalog);
	//! The macros a scenario resolves: its overlay over the base's live macros
	//! (overlay scenarios over the host) or its overlay alone (materialized
	//! scenarios and their branches, which copied the base's macros at creation)
	static ScenarioMacroSet Resolve(ClientContext &context, Catalog &host_catalog, const ScenarioRegistryEntry &entry);
	//! True when the scenario resolves no base macros by falling through:
	//! materialized scenarios and branches of one
	static bool IsIsolated(ClientContext &context, Catalog &host_catalog, const ScenarioRegistryEntry &entry);

	//! Record a scenario's CREATE [OR REPLACE] MACRO (definition set) or DROP
	//! MACRO (definition absent), following the overlay transitions of the
	//! design note. origin is the base definition the scenario sees now
	//! (absent: none); it is only stored when no overlay row exists yet
	static void Write(ClientContext &context, Catalog &host_catalog, int64_t scenario_id, const string &schema_name,
	                  const string &macro_name, const string &kind, bool has_definition, const string &definition,
	                  bool has_origin, const string &origin);
	//! Copy every overlay row of one scenario to another (branching)
	static void CopyAll(ClientContext &context, Catalog &host_catalog, int64_t from_scenario_id,
	                    int64_t to_scenario_id);
	//! Copy every base macro (of the given schemas; empty = all) into the
	//! overlay unchanged (materialized create)
	static void SnapshotBase(ClientContext &context, Catalog &host_catalog, int64_t scenario_id,
	                         const vector<string> &schemas = {});
	//! Delete every overlay row of a scenario (scenario_drop)
	static void DeleteAll(ClientContext &context, Catalog &host_catalog, int64_t scenario_id);

	//! The scenario's pending macro changes with their conflict state (empty
	//! for merged scenarios: their overlay is the record of an applied merge)
	static vector<ScenarioMacroAction> PlanMerge(ClientContext &context, Catalog &host_catalog,
	                                             const ScenarioRegistryEntry &entry);
	//! Apply one change to the host (CREATE OR REPLACE / DROP MACRO)
	static void Apply(ClientContext &context, Catalog &host_catalog, const ScenarioMacroAction &action);

	//! scenario_diff_macros(scenario) / scenario_diff_macros(a, b)
	static void RegisterFunctions(ExtensionLoader &loader);
};

} // namespace duckdb
