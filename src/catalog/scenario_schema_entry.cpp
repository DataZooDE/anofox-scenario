#include "catalog/scenario_catalog.hpp"
#include "catalog/scenario_delta.hpp"
#include "catalog/scenario_macros.hpp"
#include "duckdb_compat/sql_ast.hpp"
#include "catalog/scenario_registry.hpp"

#include "duckdb/catalog/catalog_entry/macro_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/scalar_macro_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_macro_catalog_entry.hpp"
#include "duckdb/function/scalar_macro_function.hpp"
#include "duckdb/function/table_macro_function.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/subquery_expression.hpp"
#include "duckdb/parser/parsed_data/create_macro_info.hpp"
#include "duckdb/parser/parsed_data/drop_info.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/query_node.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
#include "duckdb/parser/tableref/subqueryref.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"

#include "duckdb/catalog/catalog_entry/duck_table_entry.hpp"
#include "duckdb/catalog/catalog_entry/view_catalog_entry.hpp"
#include "duckdb/catalog/entry_lookup_info.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/parser/parsed_data/create_view_info.hpp"

namespace duckdb {

ScenarioSchemaEntry::ScenarioSchemaEntry(Catalog &catalog, CreateSchemaInfo &info)
    : SchemaCatalogEntry(catalog, info) {
}

ScenarioCatalog &ScenarioSchemaEntry::GetScenarioCatalog() {
	return catalog.Cast<ScenarioCatalog>();
}

bool ScenarioSchemaEntry::ShouldExpose(CatalogEntry &base_entry) {
	if (base_entry.type != CatalogType::TABLE_ENTRY && base_entry.type != CatalogType::VIEW_ENTRY) {
		return false;
	}
	if (base_entry.internal) {
		return false;
	}
	// Hide the legacy v0.1 metadata tables from scenario reads
	if (StringUtil::StartsWith(dc::Str(base_entry.name), "_scenario_")) {
		return false;
	}
	return true;
}

CatalogEntry &ScenarioSchemaEntry::GetOrCreateViewEntry(ClientContext &context, ViewCatalogEntry &base_view) {
	auto &scenario_catalog = GetScenarioCatalog();
	auto &transaction = scenario_catalog.GetScenarioTransaction(context);

	auto qualified = QualifiedName(dc::Str(base_view.name));
	auto cached = transaction.FindEntry(qualified);
	if (cached) {
		return *cached;
	}

	// Mirror the view into the scenario catalog: the binder derives the view
	// SQL's search path from the entry's catalog + schema, so unqualified
	// table references rebind against the *scenario* tables. Qualified
	// references keep pointing wherever they point (documented).
	auto create_info = base_view.GetInfo();
	auto &view_info = create_info->Cast<CreateViewInfo>();
	dc::SetCatalog(view_info, dc::Str(scenario_catalog.GetName()));
	dc::SetSchema(view_info, dc::Str(name));

	return transaction.PublishEntry(qualified, make_uniq<ViewCatalogEntry>(scenario_catalog, *this, view_info));
}

string ScenarioSchemaEntry::QualifiedName(const string &table_name) const {
	// the delta/mat naming contract (ScenarioDelta::LogicalName)
	return ScenarioDelta::EncodeLogicalName(dc::Str(name), table_name);
}

CatalogEntry &ScenarioSchemaEntry::GetOrCreateTableEntry(ClientContext &context, TableCatalogEntry &base_table,
                                                         bool for_binding) {
	return GetOrCreateTableEntryAs(context, base_table, dc::Str(base_table.name), for_binding);
}

CatalogEntry &ScenarioSchemaEntry::GetOrCreateTableEntryAs(ClientContext &context, TableCatalogEntry &base_table,
                                                           const string &table_name, bool for_binding) {
	auto &scenario_catalog = GetScenarioCatalog();
	auto &transaction = scenario_catalog.GetScenarioTransaction(context);
	auto qualified = QualifiedName(table_name);
	// Two entries per table and transaction: the binder's (LookupEntry,
	// temporary-flagged, see ScenarioTableEntry) and the enumeration one
	// (Scan, a plain base table for introspection), cached in separate maps.
	bool enumeration = !for_binding;

	auto cached = transaction.FindEntry(qualified, enumeration);
	if (cached && &cached->Cast<ScenarioTableEntry>().base_entry == &base_table) {
		return *cached;
	}
	// (a cached entry over another base entry: this transaction altered the
	// base table since it cached it, e.g. ADD COLUMN (#62) - rebuild it)

	// Mirror the base table's columns and constraints. For materialized
	// bases the physical name (s<id>_mat_<t>) is replaced by the logical one.
	auto create_info = base_table.GetInfo();
	auto &table_info = create_info->Cast<CreateTableInfo>();
	dc::SetQualifiedName(table_info, dc::Str(scenario_catalog.GetName()), dc::Str(name), table_name);

	auto entry = make_uniq<ScenarioTableEntry>(scenario_catalog, *this, table_info, base_table, for_binding);
	try {
		entry->key_columns = ScenarioDelta::GetKeyColumns(context, scenario_catalog.GetHostCatalog(context),
		                                                  scenario_catalog.scenario_id, qualified, base_table);
	} catch (std::exception &ex) {
		if (!scenario_compat::IsException(ex, ExceptionType::INVALID_INPUT)) {
			throw;
		}
		// a declared key column vanished from the base (renamed or dropped)
		// and the table has no delta yet: reads are a plain base passthrough
		// and need no identity, so binding and introspection keep working.
		// The first write re-resolves the identity and raises the error
		// (ScenarioCatalog::GetOrCreateWriteDelta), as does scenario_diff
		entry->key_columns.clear();
	}
	if (cached) {
		return transaction.ReplaceEntry(qualified, *cached, std::move(entry), enumeration);
	}
	return transaction.PublishEntry(qualified, std::move(entry), enumeration);
}

void ScenarioSchemaEntry::Scan(ClientContext &context, CatalogType type,
                               const std::function<void(CatalogEntry &)> &callback) {
	// Enumeration (duckdb_tables/duckdb_columns/duckdb_constraints, hence
	// information_schema and SHOW TABLES; EXPORT DATABASE) receives the
	// non-temporary entry variant. DuckDB binds DML targets through
	// Catalog::GetEntry -> LookupEntry, never through Scan, so the binder
	// still sees the temporary-flagged entry. Should a DML ever bind an
	// enumerated entry, it would only fall back to naming the scenario
	// database as the writer (MarkHostWrite handles that case).
	auto &scenario_catalog = GetScenarioCatalog();
	auto macro_kind = ScenarioMacros::KindOf(type);
	if (!macro_kind.empty()) {
		// the macros the scenario resolves (duckdb_functions()): its overlay
		// plus the base's macros it does not shadow. Names first, entries
		// afterwards: building an entry looks up tables and macros, which
		// must not happen under the base schema's scan lock
		if (!scenario_catalog.base_catalog_name.empty()) {
			return;
		}
		auto &host = scenario_catalog.GetHostCatalog(context);
		auto schema_name = dc::Str(name);
		case_insensitive_set_t names;
		if (scenario_catalog.mat_base_scenario_id < 0) {
			auto base_schema = host.GetSchema(context, dc::Ident(schema_name), OnEntryNotFound::RETURN_NULL);
			if (base_schema && schema_name != ScenarioRegistry::SCHEMA_NAME) {
				auto expected = macro_kind == "table" ? CatalogType::TABLE_MACRO_ENTRY : CatalogType::MACRO_ENTRY;
				base_schema->Scan(context, type, [&](CatalogEntry &entry) {
					if (entry.type == expected && !entry.internal && !entry.temporary) {
						names.insert(dc::Str(entry.name));
					}
				});
			}
		}
		auto rows = ScenarioMacros::Load(context, host, scenario_catalog.scenario_id);
		for (auto &row : *rows) {
			if (row.kind == macro_kind && StringUtil::CIEquals(row.schema_name, schema_name) && row.has_definition) {
				names.insert(row.macro_name);
			}
		}
		for (auto &macro_name : names) {
			auto entry = GetOrCreateMacroEntry(context, macro_name, macro_kind);
			if (entry) {
				callback(*entry);
			}
		}
		return;
	}
	if (type == CatalogType::VIEW_ENTRY) {
		// Views are mirrored live from the base in both modes (their SQL
		// rebinds against the scenario's tables at query time)
		auto &view_catalog = scenario_catalog.GetBaseCatalog(context);
		auto view_schema_ptr = view_catalog.GetSchema(context, name, OnEntryNotFound::RETURN_NULL);
		if (!view_schema_ptr) {
			return;
		}
		auto &view_schema = *view_schema_ptr;
		view_schema.Scan(context, CatalogType::VIEW_ENTRY, [&](CatalogEntry &base_entry) {
			if (base_entry.type != CatalogType::VIEW_ENTRY || !ShouldExpose(base_entry)) {
				return;
			}
			callback(GetOrCreateViewEntry(context, base_entry.Cast<ViewCatalogEntry>()));
		});
		return;
	}
	if (type != CatalogType::TABLE_ENTRY) {
		return;
	}
	auto &host_catalog = scenario_catalog.GetHostCatalog(context);
	if (scenario_catalog.mat_base_scenario_id >= 0) {
		// Materialized base: enumerate the frozen copies, exposing them
		// under their logical names (full isolation from the live base)
		auto internal_schema =
		    host_catalog.GetSchema(context, ScenarioRegistry::SCHEMA_NAME, OnEntryNotFound::RETURN_NULL);
		if (!internal_schema) {
			return;
		}
		string prefix = "s" + to_string(scenario_catalog.mat_base_scenario_id) + "_mat_";
		// Collect first, mirror afterwards: mirroring a keyless table looks up
		// its delta in this same internal schema, which must not happen while
		// the schema's scan holds its catalog lock (deadlock)
		vector<pair<reference<TableCatalogEntry>, string>> mat_tables;
		internal_schema->Scan(context, CatalogType::TABLE_ENTRY, [&](CatalogEntry &mat_entry) {
			if (mat_entry.type != CatalogType::TABLE_ENTRY ||
			    !StringUtil::StartsWith(dc::Str(mat_entry.name), prefix)) {
				return;
			}
			string schema_name, table_name;
			ScenarioDelta::SplitLogicalName(dc::Str(mat_entry.name).substr(prefix.size()), schema_name, table_name);
			if (schema_name != dc::Str(name)) {
				return; // belongs to another mirrored schema
			}
			mat_tables.emplace_back(mat_entry.Cast<TableCatalogEntry>(), std::move(table_name));
		});
		for (auto &mat_table : mat_tables) {
			callback(GetOrCreateTableEntryAs(context, mat_table.first.get(), mat_table.second, false));
		}
		return;
	}
	auto &base_catalog = scenario_catalog.GetBaseCatalog(context);
	auto base_schema = base_catalog.GetSchema(context, name, OnEntryNotFound::RETURN_NULL);
	if (!base_schema) {
		return;
	}
	base_schema->Scan(context, CatalogType::TABLE_ENTRY, [&](CatalogEntry &base_entry) {
		// the "tables" catalog set also delivers views: this branch mirrors
		// tables only (views enumerate through the VIEW_ENTRY branch above)
		if (base_entry.type != CatalogType::TABLE_ENTRY || !ShouldExpose(base_entry)) {
			return;
		}
		callback(GetOrCreateTableEntry(context, base_entry.Cast<TableCatalogEntry>(), false));
	});
}

void ScenarioSchemaEntry::Scan(CatalogType type, const std::function<void(CatalogEntry &)> &callback) {
	// Committed-only scan without a transaction context: scenario entries are
	// per-transaction projections of the host catalog, so there is nothing to
	// enumerate here.
}

optional_ptr<CatalogEntry> ScenarioSchemaEntry::LookupEntry(CatalogTransaction transaction,
                                                            const EntryLookupInfo &lookup_info) {
	auto type = lookup_info.GetCatalogType();
	auto macro_kind = ScenarioMacros::KindOf(type);
	if (!macro_kind.empty()) {
		// a function name: the scenario's macro, else the base's (the
		// built-in functions live in the system catalog and are not mirrored)
		if (!transaction.context) {
			return nullptr;
		}
		ScenarioClientState::Get(*transaction.context);
		return GetOrCreateMacroEntry(*transaction.context, dc::Str(lookup_info.GetEntryName()), macro_kind);
	}
	if (type != CatalogType::TABLE_ENTRY && type != CatalogType::VIEW_ENTRY) {
		return nullptr;
	}
	if (!transaction.context) {
		return nullptr;
	}
	auto &context = *transaction.context;
	auto &scenario_catalog = GetScenarioCatalog();
	auto &host_catalog = scenario_catalog.GetHostCatalog(context);
	ScenarioClientState::Get(context); // see ScenarioConnectionCallback

	if (scenario_catalog.mat_base_scenario_id >= 0) {
		// Materialized base: resolve against the frozen copy
		auto mat_entry = ScenarioDelta::TryGetMatTable(context, host_catalog, scenario_catalog.mat_base_scenario_id,
		                                               QualifiedName(lookup_info.GetEntryName()));
		if (mat_entry) {
			return &GetOrCreateTableEntryAs(context, *mat_entry, lookup_info.GetEntryName());
		}
		// fall through: views are not materialized - mirror the live view,
		// whose SQL rebinds against the frozen copies
	}

	auto &base_catalog = scenario_catalog.GetBaseCatalog(context);
	auto base_schema = base_catalog.GetSchema(context, name, OnEntryNotFound::RETURN_NULL);
	if (!base_schema) {
		return nullptr;
	}
	EntryLookupInfo table_lookup(CatalogType::TABLE_ENTRY, dc::EntryName(dc::Str(lookup_info.GetEntryName())));
	auto base_entry = base_schema->LookupEntry(base_catalog.GetCatalogTransaction(context), table_lookup);
	if (!base_entry || !ShouldExpose(*base_entry)) {
		return nullptr;
	}
	if (base_entry->type == CatalogType::VIEW_ENTRY) {
		return &GetOrCreateViewEntry(context, base_entry->Cast<ViewCatalogEntry>());
	}
	if (scenario_catalog.mat_base_scenario_id >= 0) {
		// a table that exists in the live base but has no frozen copy was
		// created after the materialized scenario: invisible by design
		return nullptr;
	}
	return &GetOrCreateTableEntry(context, base_entry->Cast<TableCatalogEntry>());
}

//===----------------------------------------------------------------------===//
// Macros (docs/design/scenario-macros.md)
//===----------------------------------------------------------------------===//

bool ScenarioSchemaEntry::ResolveMacro(ClientContext &context, const string &macro_name, const string &kind,
                                       unique_ptr<CreateMacroInfo> *out) {
	auto &scenario_catalog = GetScenarioCatalog();
	if (!scenario_catalog.base_catalog_name.empty()) {
		return false; // scenarios over another catalog carry no macros
	}
	auto &host = scenario_catalog.GetHostCatalog(context);
	auto schema_name = dc::Str(name);
	auto rows = ScenarioMacros::Load(context, host, scenario_catalog.scenario_id);
	auto row = ScenarioMacros::Find(*rows, schema_name, macro_name, kind);
	if (row) {
		// the overlay wins; a dropped macro hides the base's
		if (!row->has_definition) {
			return false;
		}
		if (out) {
			*out = ScenarioMacros::Parse(context, row->definition);
		}
		return true;
	}
	if (scenario_catalog.mat_base_scenario_id >= 0) {
		// materialized scenarios copied the base's macros at creation
		return false;
	}
	auto base = ScenarioMacros::GetBaseMacro(context, host, schema_name, macro_name, kind);
	if (!base) {
		return false;
	}
	if (out) {
		*out = unique_ptr_cast<CreateInfo, CreateMacroInfo>(base->GetInfo());
	}
	return true;
}

optional_ptr<CatalogEntry> ScenarioSchemaEntry::GetOrCreateMacroEntry(ClientContext &context,
                                                                      const string &macro_name, const string &kind) {
	auto &scenario_catalog = GetScenarioCatalog();
	if (!scenario_catalog.base_catalog_name.empty()) {
		return nullptr;
	}
	auto &transaction = scenario_catalog.GetScenarioTransaction(context);
	idx_t generation = ScenarioClientState::Get(context).macro_generation.load();
	auto host_version_opt = scenario_catalog.GetHostCatalog(context).GetCatalogVersion(context);
	idx_t host_version = host_version_opt.IsValid() ? host_version_opt.GetIndex() : 0;
	auto key = kind + ":" + dc::Str(name) + "." + StringUtil::Lower(macro_name);
	auto cached = transaction.FindMacroEntry(key, generation, host_version);
	if (cached) {
		return cached;
	}
	unique_ptr<CreateMacroInfo> info;
	if (!ResolveMacro(context, macro_name, kind, &info)) {
		return nullptr;
	}
	auto entry_name = dc::CreateTarget(*info)[2];
	if (entry_name.empty()) {
		entry_name = macro_name;
	}
	BindMacroToScenario(context, *info);
	dc::SetQualifiedName(*info, dc::Str(scenario_catalog.GetName()), dc::Str(name), entry_name);
	info->temporary = false;
	info->internal = false;
	unique_ptr<CatalogEntry> entry;
	if (info->type == CatalogType::TABLE_MACRO_ENTRY) {
		entry = make_uniq<TableMacroCatalogEntry>(scenario_catalog, *this, *info);
	} else {
		entry = make_uniq<ScalarMacroCatalogEntry>(scenario_catalog, *this, *info);
	}
	return &transaction.PublishMacroEntry(key, std::move(entry), generation, host_version);
}

namespace {

//! The names a macro body references, collected before any is qualified
struct MacroBodyNames {
	//! CTE names anywhere in the body: a reference to one is never a table
	case_insensitive_set_t cte_names;
	vector<reference<BaseTableRef>> tables;
	vector<reference<FunctionExpression>> calls;
	//! the calls that are table functions (FROM f(...))
	unordered_set<const FunctionExpression *> table_calls;

	void AddCTEs(QueryNode &node) {
		for (auto &cte : node.cte_map.map) {
			cte_names.insert(dc::Str(cte.first));
		}
	}
	void Node(QueryNode &node) {
		AddCTEs(node);
		ParsedExpressionIterator::EnumerateQueryNodeChildren(
		    node, [&](unique_ptr<ParsedExpression> &child) { Expr(child); }, [&](TableRef &ref) { Ref(ref); });
	}
	void Ref(TableRef &ref) {
		switch (ref.type) {
		case TableReferenceType::BASE_TABLE:
			tables.push_back(ref.Cast<BaseTableRef>());
			break;
		case TableReferenceType::TABLE_FUNCTION: {
			auto &function_ref = ref.Cast<TableFunctionRef>();
			if (function_ref.function && function_ref.function->GetExpressionClass() == ExpressionClass::FUNCTION) {
				table_calls.insert(&function_ref.function->Cast<FunctionExpression>());
			}
			break;
		}
		case TableReferenceType::SUBQUERY: {
			auto &subquery_ref = ref.Cast<SubqueryRef>();
			if (subquery_ref.subquery && subquery_ref.subquery->node) {
				AddCTEs(*subquery_ref.subquery->node);
			}
			break;
		}
		default:
			break;
		}
	}
	void Expr(unique_ptr<ParsedExpression> &expr) {
		if (!expr) {
			return;
		}
		if (expr->GetExpressionClass() == ExpressionClass::FUNCTION) {
			calls.push_back(expr->Cast<FunctionExpression>());
		} else if (expr->GetExpressionClass() == ExpressionClass::SUBQUERY) {
			auto &subquery = dc::Subquery(expr->Cast<SubqueryExpression>());
			if (subquery && subquery->node) {
				Node(*subquery->node);
			}
		}
		ParsedExpressionIterator::EnumerateChildren(*expr,
		                                            [&](unique_ptr<ParsedExpression> &child) { Expr(child); });
	}
};

} // namespace

void ScenarioSchemaEntry::BindMacroToScenario(ClientContext &context, CreateMacroInfo &info) {
	// DuckDB binds a macro body at the call site. A macro the scenario hands
	// out must read the scenario instead - its rows and its macros - however
	// it is called, so the names in the body that the scenario resolves are
	// qualified with it. Qualified names and names the scenario does not
	// resolve (built-ins, CTEs, files, other catalogs) are left alone
	MacroBodyNames names;
	for (auto &function : info.macros) {
		if (function->type == MacroType::SCALAR_MACRO) {
			names.Expr(function->Cast<ScalarMacroFunction>().expression);
		} else if (function->type == MacroType::TABLE_MACRO) {
			auto &query_node = function->Cast<TableMacroFunction>().query_node;
			if (query_node) {
				names.Node(*query_node);
			}
		}
		for (auto &parameter : function->default_parameters) {
			names.Expr(parameter.second);
		}
	}
	auto &scenario_catalog = GetScenarioCatalog();
	auto catalog_name = dc::Str(scenario_catalog.GetName());
	auto schema_name = dc::Str(name);
	auto catalog_transaction = catalog.GetCatalogTransaction(context);
	// A materialized scenario (a pinned snapshot) is closed: a name in the
	// body that it does not hold must not fall back to the caller's - live -
	// database either, so it is bound to the scenario too and fails there.
	// Names that look like files (replacement scans) are left alone
	bool closed = scenario_catalog.mat_base_scenario_id >= 0;
	auto looks_like_file = [](const string &table_name) {
		return table_name.find_first_of("./\\:") != string::npos;
	};
	// the schema a reference names: its own (schema.name, when the scenario
	// mirrors that schema) or, unqualified, the macro's. Not a scenario schema
	// (another catalog's name, say): left alone
	auto target_schema = [&](const string &named_schema) -> optional_ptr<ScenarioSchemaEntry> {
		if (named_schema.empty()) {
			return this;
		}
		EntryLookupInfo schema_lookup(CatalogType::SCHEMA_ENTRY, dc::EntryName(named_schema));
		auto schema = scenario_catalog.LookupSchema(catalog_transaction, schema_lookup, OnEntryNotFound::RETURN_NULL);
		if (!schema) {
			return nullptr;
		}
		return &schema->Cast<ScenarioSchemaEntry>();
	};
	for (auto &table_ref : names.tables) {
		auto target = scenario_compat::RefTarget(table_ref.get());
		if (!target[0].empty() || (target[1].empty() && names.cte_names.count(target[2]))) {
			continue;
		}
		auto schema = target_schema(target[1]);
		if (!schema) {
			continue;
		}
		EntryLookupInfo lookup(CatalogType::TABLE_ENTRY, dc::EntryName(target[2]));
		if ((closed && !looks_like_file(target[2])) || schema->LookupEntry(catalog_transaction, lookup)) {
			scenario_compat::SetRefQualifier(table_ref.get(), catalog_name, dc::Str(schema->name));
		}
	}
	for (auto &call_ref : names.calls) {
		auto &call = call_ref.get();
		auto target = scenario_compat::RefTarget(call);
		if (!target[0].empty()) {
			continue;
		}
		auto schema = target_schema(target[1]);
		if (!schema) {
			continue;
		}
		auto resolved_schema = dc::Str(schema->name);
		auto kind = names.table_calls.count(&call) ? "table" : "scalar";
		bool resolved = schema->ResolveMacro(context, target[2], kind, nullptr);
		if (!resolved && closed) {
			// a user macro of the live database (built-ins are not in it)
			auto &host = scenario_catalog.GetHostCatalog(context);
			resolved = ScenarioMacros::GetBaseMacro(context, host, resolved_schema, target[2], kind) ||
			           (target[1].empty() &&
			            ScenarioMacros::GetBaseMacro(context, host, DEFAULT_SCHEMA, target[2], kind));
		}
		if (resolved) {
			scenario_compat::SetRefQualifier(call, catalog_name, resolved_schema);
		}
	}
}

void ScenarioSchemaEntry::WriteMacro(ClientContext &context, const char *operation, const string &macro_name,
                                     const string &kind, bool has_definition, const string &definition) {
	auto &scenario_catalog = GetScenarioCatalog();
	if (!scenario_catalog.base_catalog_name.empty()) {
		throw NotImplementedException("Cannot %s in scenario '%s': macros branch only in scenarios over the host "
		                              "database, not over '%s'",
		                              operation, scenario_catalog.scenario_name, scenario_catalog.base_catalog_name);
	}
	// frozen, read-only and single-writer checks; the write lands in the host
	scenario_catalog.BeginWrite(context, operation,
	                            DatabaseModificationType::INSERT_DATA | DatabaseModificationType::DELETE_DATA |
	                                DatabaseModificationType::CREATE_CATALOG_ENTRY);
	auto &host = scenario_catalog.GetHostCatalog(context);
	auto schema_name = dc::Str(name);
	// the pre-image: the base's definition as the scenario sees it now
	// (materialized scenarios hold theirs in the overlay already)
	bool has_origin = false;
	string origin;
	if (scenario_catalog.mat_base_scenario_id < 0) {
		auto base = ScenarioMacros::GetBaseMacro(context, host, schema_name, macro_name, kind);
		if (base) {
			has_origin = true;
			origin = ScenarioMacros::Render(base->GetInfo()->Cast<CreateMacroInfo>(), dc::Str(base->name));
		}
	}
	ScenarioMacros::Write(context, host, scenario_catalog.scenario_id, schema_name, macro_name, kind, has_definition,
	                      definition, has_origin, origin);
}

//===----------------------------------------------------------------------===//
// DDL: rejected, except CREATE [OR REPLACE] MACRO / DROP MACRO
//===----------------------------------------------------------------------===//

optional_ptr<CatalogEntry> ScenarioSchemaEntry::CreateIndex(CatalogTransaction transaction, CreateIndexInfo &info,
                                                            TableCatalogEntry &table) {
	ThrowScenarioDDLError(GetScenarioCatalog());
}

optional_ptr<CatalogEntry> ScenarioSchemaEntry::CreateFunction(CatalogTransaction transaction,
                                                               CreateFunctionInfo &info) {
	if ((info.type != CatalogType::MACRO_ENTRY && info.type != CatalogType::TABLE_MACRO_ENTRY) ||
	    !transaction.context) {
		ThrowScenarioDDLError(GetScenarioCatalog());
	}
	auto &context = *transaction.context;
	auto &macro_info = info.Cast<CreateMacroInfo>();
	auto macro_name = dc::CreateTarget(macro_info)[2];
	auto kind = ScenarioMacros::KindOfMacroType(info.type);
	if (ResolveMacro(context, macro_name, kind, nullptr)) {
		if (info.on_conflict == OnCreateConflict::ERROR_ON_CONFLICT) {
			throw CatalogException("Macro Function with name \"%s\" already exists in scenario '%s'!", macro_name,
			                       GetScenarioCatalog().scenario_name);
		}
		if (info.on_conflict == OnCreateConflict::IGNORE_ON_CONFLICT) {
			return nullptr;
		}
	}
	WriteMacro(context, "CREATE MACRO", macro_name, kind, true, ScenarioMacros::Render(macro_info, macro_name));
	return nullptr;
}

optional_ptr<CatalogEntry> ScenarioSchemaEntry::CreateTable(CatalogTransaction transaction,
                                                            BoundCreateTableInfo &info) {
	ThrowScenarioDDLError(GetScenarioCatalog());
}

optional_ptr<CatalogEntry> ScenarioSchemaEntry::CreateView(CatalogTransaction transaction, CreateViewInfo &info) {
	ThrowScenarioDDLError(GetScenarioCatalog());
}

optional_ptr<CatalogEntry> ScenarioSchemaEntry::CreateSequence(CatalogTransaction transaction,
                                                               CreateSequenceInfo &info) {
	ThrowScenarioDDLError(GetScenarioCatalog());
}

optional_ptr<CatalogEntry> ScenarioSchemaEntry::CreateTableFunction(CatalogTransaction transaction,
                                                                    CreateTableFunctionInfo &info) {
	ThrowScenarioDDLError(GetScenarioCatalog());
}

optional_ptr<CatalogEntry> ScenarioSchemaEntry::CreateCopyFunction(CatalogTransaction transaction,
                                                                   CreateCopyFunctionInfo &info) {
	ThrowScenarioDDLError(GetScenarioCatalog());
}

optional_ptr<CatalogEntry> ScenarioSchemaEntry::CreatePragmaFunction(CatalogTransaction transaction,
                                                                     CreatePragmaFunctionInfo &info) {
	ThrowScenarioDDLError(GetScenarioCatalog());
}

optional_ptr<CatalogEntry> ScenarioSchemaEntry::CreateCollation(CatalogTransaction transaction,
                                                                CreateCollationInfo &info) {
	ThrowScenarioDDLError(GetScenarioCatalog());
}

optional_ptr<CatalogEntry> ScenarioSchemaEntry::CreateType(CatalogTransaction transaction, CreateTypeInfo &info) {
	ThrowScenarioDDLError(GetScenarioCatalog());
}

void ScenarioSchemaEntry::DropEntry(ClientContext &context, DropInfo &info) {
	if (info.type != CatalogType::MACRO_ENTRY && info.type != CatalogType::TABLE_MACRO_ENTRY) {
		ThrowScenarioDDLError(GetScenarioCatalog());
	}
	auto macro_name = dc::CreateTarget(info)[2];
	auto kind = ScenarioMacros::KindOfMacroType(info.type);
	if (!ResolveMacro(context, macro_name, kind, nullptr)) {
		if (info.if_not_found == OnEntryNotFound::THROW_EXCEPTION) {
			throw CatalogException("Macro Function with name %s does not exist in scenario '%s'!", macro_name,
			                       GetScenarioCatalog().scenario_name);
		}
		return;
	}
	WriteMacro(context, "DROP MACRO", macro_name, kind, false, string());
}

void ScenarioSchemaEntry::Alter(CatalogTransaction transaction, AlterInfo &info) {
	ThrowScenarioDDLError(GetScenarioCatalog());
}

} // namespace duckdb
