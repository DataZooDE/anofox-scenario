#include "catalog/scenario_macros.hpp"

#include "anofox_scenario_banner.hpp"
#include "catalog/scenario_catalog.hpp"
#include "catalog/scenario_compat.hpp"
#include "duckdb_compat/sql_ast.hpp"
#include "catalog/scenario_delta.hpp"
#include "catalog/scenario_registry.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/duck_table_entry.hpp"
#include "duckdb/catalog/catalog_entry/macro_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/entry_lookup_info.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/constraints/not_null_constraint.hpp"
#include "duckdb/parser/parsed_data/create_macro_info.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/parser/parsed_data/drop_info.hpp"
#include "duckdb/parser/statement/create_statement.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/storage/data_table.hpp"
#include "duckdb/storage/table/append_state.hpp"
#include "duckdb/storage/table/delete_state.hpp"
#include "duckdb/transaction/local_storage.hpp"
#include "duckdb/transaction/meta_transaction.hpp"

namespace duckdb {

constexpr const char *ScenarioMacros::TABLE_NAME;

namespace {

// scenario_macros column positions -- keep in sync with EnsureMacrosTable
constexpr idx_t MAC_COL_SCENARIO_ID = 0;
constexpr idx_t MAC_COL_SCHEMA = 1;
constexpr idx_t MAC_COL_NAME = 2;
constexpr idx_t MAC_COL_KIND = 3;
constexpr idx_t MAC_COL_DEFINITION = 4;
constexpr idx_t MAC_COL_ORIGIN = 5;
constexpr idx_t MAC_COL_CHANGED_AT = 6;
constexpr idx_t MAC_COL_COUNT = 7;

void MarkHostModified(ClientContext &context, Catalog &host_catalog, DatabaseModificationType type) {
	MetaTransaction::Get(context).ModifyDatabase(host_catalog.GetAttached(), type);
}

optional_ptr<DuckTableEntry> GetMacrosTable(ClientContext &context, Catalog &host_catalog) {
	auto schema = host_catalog.GetSchema(context, ScenarioRegistry::SCHEMA_NAME, OnEntryNotFound::RETURN_NULL);
	if (!schema) {
		return nullptr;
	}
	auto entry =
	    schema->GetEntry(schema->GetCatalogTransaction(context), CatalogType::TABLE_ENTRY, ScenarioMacros::TABLE_NAME);
	if (!entry || entry->type != CatalogType::TABLE_ENTRY) {
		return nullptr;
	}
	return &entry->Cast<DuckTableEntry>();
}

DuckTableEntry &EnsureMacrosTable(ClientContext &context, Catalog &host_catalog) {
	auto existing = GetMacrosTable(context, host_catalog);
	if (existing) {
		return *existing;
	}
	ScenarioRegistry::EnsureExists(context, host_catalog);
	MarkHostModified(context, host_catalog, DatabaseModificationType::CREATE_CATALOG_ENTRY);
	auto info = make_uniq<CreateTableInfo>();
	dc::SetQualifiedName(*info, dc::Str(host_catalog.GetName()), ScenarioRegistry::SCHEMA_NAME,
	                     ScenarioMacros::TABLE_NAME);
	info->on_conflict = OnCreateConflict::ERROR_ON_CONFLICT;
	info->columns.AddColumn(ColumnDefinition("scenario_id", LogicalType::BIGINT));
	info->columns.AddColumn(ColumnDefinition("schema_name", LogicalType::VARCHAR));
	info->columns.AddColumn(ColumnDefinition("macro_name", LogicalType::VARCHAR));
	info->columns.AddColumn(ColumnDefinition("macro_kind", LogicalType::VARCHAR));
	info->columns.AddColumn(ColumnDefinition("definition", LogicalType::VARCHAR));
	info->columns.AddColumn(ColumnDefinition("origin", LogicalType::VARCHAR));
	info->columns.AddColumn(ColumnDefinition("changed_at", LogicalType::TIMESTAMP));
	info->constraints.push_back(
	    dc::MakeUniqueConstraint({"scenario_id", "schema_name", "macro_name", "macro_kind"}, true));
	info->constraints.push_back(make_uniq<NotNullConstraint>(LogicalIndex(MAC_COL_CHANGED_AT)));
	try {
		host_catalog.CreateTable(context, std::move(info));
	} catch (std::exception &ex) {
		if (!scenario_compat::IsException(ex, ExceptionType::TRANSACTION)) {
			throw;
		}
		throw TransactionException("Cannot record a scenario macro: another transaction concurrently recorded the "
		                           "first one on this database and created %s.%s. ROLLBACK and retry the transaction",
		                           ScenarioRegistry::SCHEMA_NAME, ScenarioMacros::TABLE_NAME);
	}
	auto created = GetMacrosTable(context, host_catalog);
	if (!created) {
		throw InternalException("anofox_scenario: failed to create %s.%s", ScenarioRegistry::SCHEMA_NAME,
		                        ScenarioMacros::TABLE_NAME);
	}
	return *created;
}

vector<ScenarioMacroRow> ScanRows(ClientContext &context, DuckTableEntry &table, int64_t scenario_id) {
	vector<ScenarioMacroRow> result;
	vector<StorageIndex> column_ids;
	column_ids.emplace_back(COLUMN_IDENTIFIER_ROW_ID);
	for (idx_t i = 0; i < MAC_COL_COUNT; i++) {
		column_ids.emplace_back(i);
	}
	vector<LogicalType> types {LogicalType::ROW_TYPE};
	for (auto &type : table.GetStorage().GetTypes()) {
		types.push_back(type);
	}
	ScenarioDelta::ScanTableRows(context, table, std::move(column_ids), types, [&](DataChunk &chunk, idx_t row) {
		if (chunk.GetValue(1 + MAC_COL_SCENARIO_ID, row).GetValue<int64_t>() != scenario_id) {
			return true;
		}
		ScenarioMacroRow macro;
		macro.row_id = chunk.GetValue(0, row).GetValue<row_t>();
		macro.schema_name = chunk.GetValue(1 + MAC_COL_SCHEMA, row).GetValue<string>();
		macro.macro_name = chunk.GetValue(1 + MAC_COL_NAME, row).GetValue<string>();
		macro.kind = chunk.GetValue(1 + MAC_COL_KIND, row).GetValue<string>();
		auto definition = chunk.GetValue(1 + MAC_COL_DEFINITION, row);
		macro.has_definition = !definition.IsNull();
		if (macro.has_definition) {
			macro.definition = definition.GetValue<string>();
		}
		auto origin = chunk.GetValue(1 + MAC_COL_ORIGIN, row);
		macro.has_origin = !origin.IsNull();
		if (macro.has_origin) {
			macro.origin = origin.GetValue<string>();
		}
		result.push_back(std::move(macro));
		return true;
	});
	return result;
}

void MakeRowChunk(ClientContext &context, DataTable &data_table, DataChunk &chunk, int64_t scenario_id,
                  const ScenarioMacroRow &row) {
	chunk.Initialize(Allocator::Get(context), data_table.GetTypes());
	chunk.data[MAC_COL_SCENARIO_ID].SetValue(0, Value::BIGINT(scenario_id));
	chunk.data[MAC_COL_SCHEMA].SetValue(0, Value(row.schema_name));
	chunk.data[MAC_COL_NAME].SetValue(0, Value(row.macro_name));
	chunk.data[MAC_COL_KIND].SetValue(0, Value(row.kind));
	chunk.data[MAC_COL_DEFINITION].SetValue(0, row.has_definition ? Value(row.definition) : Value(LogicalType::VARCHAR));
	chunk.data[MAC_COL_ORIGIN].SetValue(0, row.has_origin ? Value(row.origin) : Value(LogicalType::VARCHAR));
	chunk.data[MAC_COL_CHANGED_AT].SetValue(0, Value::TIMESTAMP(Timestamp::GetCurrentTimestamp()));
	chunk.SetChildCardinality(1);
}

void AppendRow(ClientContext &context, Catalog &host_catalog, int64_t scenario_id, const ScenarioMacroRow &row) {
	auto &table = EnsureMacrosTable(context, host_catalog);
	MarkHostModified(context, host_catalog, DatabaseModificationType::INSERT_DATA);
	auto &data_table = table.GetStorage();
	DataChunk chunk;
	MakeRowChunk(context, data_table, chunk, scenario_id, row);
	auto binder = Binder::CreateBinder(context);
	auto bound_constraints = binder->BindConstraints(table);
	data_table.LocalAppend(table, context, chunk, bound_constraints);
}

void DeleteRows(ClientContext &context, Catalog &host_catalog, DuckTableEntry &table, const vector<row_t> &row_ids) {
	if (row_ids.empty()) {
		return;
	}
	MarkHostModified(context, host_catalog, DatabaseModificationType::DELETE_DATA);
	auto &data_table = table.GetStorage();
	auto binder = Binder::CreateBinder(context);
	auto bound_constraints = binder->BindConstraints(table);
	auto delete_state = data_table.InitializeDelete(table, context, bound_constraints);
	for (idx_t offset = 0; offset < row_ids.size(); offset += STANDARD_VECTOR_SIZE) {
		auto count = MinValue<idx_t>(STANDARD_VECTOR_SIZE, row_ids.size() - offset);
		Vector row_id_vector(LogicalType::ROW_TYPE);
		for (idx_t i = 0; i < count; i++) {
			row_id_vector.SetValue(i, Value::BIGINT(row_ids[offset + i]));
		}
		dc::SetVectorSize(row_id_vector, count);
		scenario_compat::TableDelete(data_table, *delete_state, context, table, row_id_vector, count);
	}
}

//! Replace an overlay row: delete it and append its successor. The deleted
//! key goes into the transaction's delete index first, so re-inserting the
//! same primary key does not conflict with it (as ReplaceDeclaredKey does)
void ReplaceRow(ClientContext &context, Catalog &host_catalog, DuckTableEntry &table, int64_t scenario_id,
                const ScenarioMacroRow &old_row, const ScenarioMacroRow &new_row) {
	MarkHostModified(context, host_catalog,
	                 DatabaseModificationType::DELETE_DATA | DatabaseModificationType::INSERT_DATA);
	auto &data_table = table.GetStorage();
	auto binder = Binder::CreateBinder(context);
	auto bound_constraints = binder->BindConstraints(table);
	DataChunk old_chunk, new_chunk;
	MakeRowChunk(context, data_table, old_chunk, scenario_id, old_row);
	MakeRowChunk(context, data_table, new_chunk, scenario_id, new_row);
	Vector row_ids(LogicalType::ROW_TYPE);
	row_ids.SetValue(0, Value::BIGINT(old_row.row_id));
	dc::SetVectorSize(row_ids, 1);
	{
		auto delete_state = data_table.InitializeDelete(table, context, bound_constraints);
		scenario_compat::TableDelete(data_table, *delete_state, context, table, row_ids, 1);
	}
	LocalAppendState append_state;
	data_table.InitializeLocalAppend(append_state, table, context, bound_constraints);
	append_state.storage->AppendToDeleteIndexes(row_ids, old_chunk);
	scenario_compat::TableLocalAppend(data_table, append_state, table, context, new_chunk, false);
	data_table.FinalizeLocalAppend(append_state);
}

//! The rows changed since the cache was filled: drop the cached overlay and
//! the transaction's macro entries built from it
void Invalidate(ClientContext &context, Catalog &host_catalog, int64_t scenario_id) {
	auto &state = ScenarioClientState::Get(context);
	state.InvalidateMacros(context, host_catalog, scenario_id);
}

string Lower(const string &value) {
	return StringUtil::Lower(value);
}

string MacroTypeName(const string &kind) {
	return kind == "table" ? "table_macro" : "macro";
}

Catalog &HostCatalog(ClientContext &context) {
	return ScenarioCatalog::ResolveHostCatalog(context);
}

} // namespace

bool ScenarioMacroKey::operator<(const ScenarioMacroKey &other) const {
	auto a = std::make_tuple(Lower(schema_name), Lower(macro_name), kind);
	auto b = std::make_tuple(Lower(other.schema_name), Lower(other.macro_name), other.kind);
	return a < b;
}

string ScenarioMacros::KindOf(CatalogType type) {
	switch (type) {
	case CatalogType::SCALAR_FUNCTION_ENTRY:
	case CatalogType::MACRO_ENTRY:
		return "scalar";
	case CatalogType::TABLE_FUNCTION_ENTRY:
	case CatalogType::TABLE_MACRO_ENTRY:
		return "table";
	default:
		return string();
	}
}

string ScenarioMacros::KindOfMacroType(CatalogType type) {
	return type == CatalogType::TABLE_MACRO_ENTRY ? "table" : "scalar";
}

shared_ptr<const vector<ScenarioMacroRow>> ScenarioMacros::Load(ClientContext &context, Catalog &host_catalog,
                                                                int64_t scenario_id) {
	return ScenarioClientState::Get(context).GetMacroRows(context, host_catalog, scenario_id, [&]() {
		auto table = GetMacrosTable(context, host_catalog);
		if (!table) {
			return vector<ScenarioMacroRow>();
		}
		return ScanRows(context, *table, scenario_id);
	});
}

const ScenarioMacroRow *ScenarioMacros::Find(const vector<ScenarioMacroRow> &rows, const string &schema_name,
                                             const string &macro_name, const string &kind) {
	for (auto &row : rows) {
		if (row.kind == kind && StringUtil::CIEquals(row.macro_name, macro_name) &&
		    StringUtil::CIEquals(row.schema_name, schema_name)) {
			return &row;
		}
	}
	return nullptr;
}

string ScenarioMacros::Render(const CreateMacroInfo &info, const string &macro_name) {
	string definitions;
	for (auto &function : info.macros) {
		if (!definitions.empty()) {
			definitions += ", ";
		}
		definitions += function->ToSQL();
	}
	return "CREATE MACRO " + SQLIdentifier::ToString(macro_name) + " " + definitions + ";";
}

unique_ptr<CreateMacroInfo> ScenarioMacros::Parse(ClientContext &context, const string &definition) {
	auto statements = dc::ParseStatements(context, definition);
	if (statements.size() != 1 || statements[0]->type != StatementType::CREATE_STATEMENT) {
		throw InternalException("anofox_scenario: stored macro definition is not a CREATE MACRO statement: %s",
		                        definition);
	}
	auto &create = statements[0]->Cast<CreateStatement>();
	if (create.info->type != CatalogType::MACRO_ENTRY && create.info->type != CatalogType::TABLE_MACRO_ENTRY) {
		throw InternalException("anofox_scenario: stored macro definition is not a CREATE MACRO statement: %s",
		                        definition);
	}
	return unique_ptr_cast<CreateInfo, CreateMacroInfo>(std::move(create.info));
}

string ScenarioMacros::Canonical(ClientContext &context, const string &definition) {
	auto info = Parse(context, definition);
	return Render(*info, dc::CreateTarget(*info)[2]);
}

optional_ptr<CatalogEntry> ScenarioMacros::GetBaseMacro(ClientContext &context, Catalog &host_catalog,
                                                        const string &schema_name, const string &macro_name,
                                                        const string &kind) {
	if (schema_name == ScenarioRegistry::SCHEMA_NAME) {
		return nullptr;
	}
	auto schema = host_catalog.GetSchema(context, dc::Ident(schema_name), OnEntryNotFound::RETURN_NULL);
	if (!schema) {
		return nullptr;
	}
	auto type = kind == "table" ? CatalogType::TABLE_FUNCTION_ENTRY : CatalogType::SCALAR_FUNCTION_ENTRY;
	EntryLookupInfo lookup(type, dc::EntryName(macro_name));
	auto entry = schema->LookupEntry(host_catalog.GetCatalogTransaction(context), lookup);
	if (!entry || entry->internal || entry->temporary) {
		return nullptr;
	}
	auto expected = kind == "table" ? CatalogType::TABLE_MACRO_ENTRY : CatalogType::MACRO_ENTRY;
	if (entry->type != expected) {
		return nullptr;
	}
	return entry;
}

ScenarioMacroSet ScenarioMacros::ListBaseMacros(ClientContext &context, Catalog &host_catalog) {
	// collect first, render afterwards: rendering takes no catalog locks, but
	// keep the scans short anyway
	vector<reference<MacroCatalogEntry>> macros;
	host_catalog.ScanSchemas(context, [&](SchemaCatalogEntry &schema) {
		if (dc::Str(schema.name) == ScenarioRegistry::SCHEMA_NAME) {
			return;
		}
		for (auto type : {CatalogType::SCALAR_FUNCTION_ENTRY, CatalogType::TABLE_FUNCTION_ENTRY}) {
			schema.Scan(context, type, [&](CatalogEntry &entry) {
				if ((entry.type != CatalogType::MACRO_ENTRY && entry.type != CatalogType::TABLE_MACRO_ENTRY) ||
				    entry.internal || entry.temporary) {
					return;
				}
				macros.push_back(entry.Cast<MacroCatalogEntry>());
			});
		}
	});
	ScenarioMacroSet result;
	for (auto &macro_ref : macros) {
		auto &macro = macro_ref.get();
		auto info = macro.GetInfo();
		ScenarioMacroKey key {dc::Str(macro.ParentSchema().name), dc::Str(macro.name), KindOfMacroType(macro.type)};
		result[key] = Render(info->Cast<CreateMacroInfo>(), dc::Str(macro.name));
	}
	return result;
}

bool ScenarioMacros::IsIsolated(ClientContext &context, Catalog &host_catalog, const ScenarioRegistryEntry &entry) {
	if (!entry.base_catalog.empty()) {
		return true;
	}
	if (entry.mode == "materialized") {
		return true;
	}
	// a branch of a materialized scenario reads its ancestor's copies
	auto parent_id = entry.parent_id;
	while (parent_id >= 0) {
		auto parent = ScenarioRegistry::LookupById(context, host_catalog, parent_id);
		if (!parent) {
			break;
		}
		if (parent->mode == "materialized") {
			return true;
		}
		parent_id = parent->parent_id;
	}
	return false;
}

ScenarioMacroSet ScenarioMacros::Resolve(ClientContext &context, Catalog &host_catalog,
                                         const ScenarioRegistryEntry &entry) {
	ScenarioMacroSet result;
	if (!IsIsolated(context, host_catalog, entry)) {
		result = ListBaseMacros(context, host_catalog);
	}
	auto rows = Load(context, host_catalog, entry.scenario_id);
	for (auto &row : *rows) {
		ScenarioMacroKey key {row.schema_name, row.macro_name, row.kind};
		if (row.has_definition) {
			result[key] = row.definition;
		} else {
			result.erase(key);
		}
	}
	return result;
}

void ScenarioMacros::Write(ClientContext &context, Catalog &host_catalog, int64_t scenario_id,
                           const string &schema_name, const string &macro_name, const string &kind,
                           bool has_definition, const string &definition, bool has_origin, const string &origin) {
	auto rows = Load(context, host_catalog, scenario_id);
	auto existing = Find(*rows, schema_name, macro_name, kind);
	if (existing) {
		auto &table = EnsureMacrosTable(context, host_catalog);
		if (!has_definition && !existing->has_origin) {
			// the macro never existed outside the scenario: forget it
			DeleteRows(context, host_catalog, table, {existing->row_id});
		} else {
			ScenarioMacroRow replacement = *existing;
			replacement.has_definition = has_definition;
			replacement.definition = has_definition ? definition : string();
			ReplaceRow(context, host_catalog, table, scenario_id, *existing, replacement);
		}
	} else if (has_definition || has_origin) {
		ScenarioMacroRow row;
		row.schema_name = schema_name;
		row.macro_name = macro_name;
		row.kind = kind;
		row.has_definition = has_definition;
		row.definition = definition;
		row.has_origin = has_origin;
		row.origin = origin;
		AppendRow(context, host_catalog, scenario_id, row);
	}
	Invalidate(context, host_catalog, scenario_id);
}

void ScenarioMacros::CopyAll(ClientContext &context, Catalog &host_catalog, int64_t from_scenario_id,
                             int64_t to_scenario_id) {
	auto rows = Load(context, host_catalog, from_scenario_id);
	for (auto &row : *rows) {
		AppendRow(context, host_catalog, to_scenario_id, row);
	}
	Invalidate(context, host_catalog, to_scenario_id);
}

void ScenarioMacros::SnapshotBase(ClientContext &context, Catalog &host_catalog, int64_t scenario_id,
                                  const vector<string> &schemas) {
	for (auto &macro : ListBaseMacros(context, host_catalog)) {
		if (!schemas.empty()) {
			bool in_scope = false;
			for (auto &schema : schemas) {
				in_scope = in_scope || StringUtil::CIEquals(schema, macro.first.schema_name);
			}
			if (!in_scope) {
				continue;
			}
		}
		ScenarioMacroRow row;
		row.schema_name = macro.first.schema_name;
		row.macro_name = macro.first.macro_name;
		row.kind = macro.first.kind;
		row.has_definition = true;
		row.definition = macro.second;
		row.has_origin = true;
		row.origin = macro.second;
		AppendRow(context, host_catalog, scenario_id, row);
	}
	Invalidate(context, host_catalog, scenario_id);
}

void ScenarioMacros::DeleteAll(ClientContext &context, Catalog &host_catalog, int64_t scenario_id) {
	auto table = GetMacrosTable(context, host_catalog);
	if (!table) {
		return;
	}
	vector<row_t> row_ids;
	for (auto &row : ScanRows(context, *table, scenario_id)) {
		row_ids.push_back(row.row_id);
	}
	DeleteRows(context, host_catalog, *table, row_ids);
	Invalidate(context, host_catalog, scenario_id);
}

vector<ScenarioMacroAction> ScenarioMacros::PlanMerge(ClientContext &context, Catalog &host_catalog,
                                                      const ScenarioRegistryEntry &entry) {
	vector<ScenarioMacroAction> result;
	if (entry.has_merged_at || !entry.base_catalog.empty()) {
		return result;
	}
	auto rows = Load(context, host_catalog, entry.scenario_id);
	for (auto &row : *rows) {
		auto definition = row.has_definition ? Canonical(context, row.definition) : string();
		auto origin = row.has_origin ? Canonical(context, row.origin) : string();
		if (row.has_definition == row.has_origin && definition == origin) {
			continue; // unchanged (a materialized scenario's copy of a base macro)
		}
		ScenarioMacroAction action;
		action.row = row;
		auto current = GetBaseMacro(context, host_catalog, row.schema_name, row.macro_name, row.kind);
		action.has_current = current != nullptr;
		if (current) {
			action.current = Render(current->GetInfo()->Cast<CreateMacroInfo>(), dc::Str(current->name));
		}
		bool equals_origin = action.has_current == row.has_origin && (!row.has_origin || action.current == origin);
		bool equals_ours = action.has_current == row.has_definition && (!row.has_definition || action.current == definition);
		action.conflict = !equals_origin && !equals_ours;
		auto noun = row.kind == "table" ? string("table macro") : string("macro");
		if (!row.has_definition) {
			action.action = "drop " + noun;
		} else if (row.has_origin) {
			action.action = "replace " + noun;
		} else {
			action.action = "create " + noun;
		}
		action.key = ScenarioDelta::EncodeLogicalName(row.schema_name, row.macro_name);
		result.push_back(std::move(action));
	}
	return result;
}

void ScenarioMacros::Apply(ClientContext &context, Catalog &host_catalog, const ScenarioMacroAction &action) {
	auto &row = action.row;
	if (row.has_definition) {
		auto info = Parse(context, row.definition);
		dc::SetQualifiedName(*info, dc::Str(host_catalog.GetName()), row.schema_name, row.macro_name);
		info->on_conflict = OnCreateConflict::REPLACE_ON_CONFLICT;
		info->temporary = false;
		host_catalog.CreateFunction(context, *info);
		return;
	}
	if (!action.has_current) {
		return; // already gone
	}
	DropInfo info;
	info.type = row.kind == "table" ? CatalogType::TABLE_MACRO_ENTRY : CatalogType::MACRO_ENTRY;
	dc::SetQualifiedName(info, dc::Str(host_catalog.GetName()), row.schema_name, row.macro_name);
	info.if_not_found = OnEntryNotFound::RETURN_NULL;
	host_catalog.DropEntry(context, info);
}

//===----------------------------------------------------------------------===//
// scenario_diff_macros(scenario) / scenario_diff_macros(a, b)
//===----------------------------------------------------------------------===//

namespace {

struct MacroDiffRow {
	string schema_name;
	string macro_name;
	string macro_type;
	string change_type;
	bool has_old = false;
	string old_definition;
	bool has_new = false;
	string new_definition;
};

struct MacroDiffBindData : public TableFunctionData {
	vector<MacroDiffRow> rows;
};

struct MacroDiffState : public GlobalTableFunctionState {
	idx_t offset = 0;
};

unique_ptr<ScenarioRegistryEntry> LookupSide(ClientContext &context, Catalog &host, const Value &value) {
	if (value.IsNull()) {
		throw InvalidInputException("Scenario name cannot be NULL");
	}
	auto name = value.GetValue<string>();
	auto entry = ScenarioRegistry::Lookup(context, host, name);
	if (!entry) {
		throw InvalidInputException("Scenario '%s' not found", name);
	}
	return entry;
}

ScenarioMacroSet ResolveSide(ClientContext &context, Catalog &host, const Value &value) {
	if (!value.IsNull() && StringUtil::CIEquals(value.GetValue<string>(), "main")) {
		return ScenarioMacros::ListBaseMacros(context, host);
	}
	return ScenarioMacros::Resolve(context, host, *LookupSide(context, host, value));
}

void AddDiffRow(vector<MacroDiffRow> &rows, const ScenarioMacroKey &key, bool has_old, const string &old_definition,
                bool has_new, const string &new_definition) {
	MacroDiffRow row;
	row.schema_name = key.schema_name;
	row.macro_name = key.macro_name;
	row.macro_type = MacroTypeName(key.kind);
	row.change_type = !has_old ? "added" : !has_new ? "removed" : "modified";
	row.has_old = has_old;
	row.old_definition = old_definition;
	row.has_new = has_new;
	row.new_definition = new_definition;
	rows.push_back(std::move(row));
}

unique_ptr<FunctionData> MacroDiffBind(ClientContext &context, TableFunctionBindInput &input,
                                       vector<LogicalType> &return_types, dc::BindNames &names) {
	auto result = make_uniq<MacroDiffBindData>();
	auto &host = HostCatalog(context);
	if (input.inputs.size() == 1) {
		// against the scenario's origin: its overlay rows that differ from it
		auto entry = LookupSide(context, host, input.inputs[0]);
		auto rows = ScenarioMacros::Load(context, host, entry->scenario_id);
		for (auto &row : *rows) {
			auto definition = row.has_definition ? ScenarioMacros::Canonical(context, row.definition) : string();
			auto origin = row.has_origin ? ScenarioMacros::Canonical(context, row.origin) : string();
			if (row.has_definition == row.has_origin && definition == origin) {
				continue;
			}
			AddDiffRow(result->rows, ScenarioMacroKey {row.schema_name, row.macro_name, row.kind}, row.has_origin,
			           row.origin, row.has_definition, row.definition);
		}
	} else {
		auto old_side = ResolveSide(context, host, input.inputs[0]);
		auto new_side = ResolveSide(context, host, input.inputs[1]);
		for (auto &old_macro : old_side) {
			auto new_macro = new_side.find(old_macro.first);
			if (new_macro == new_side.end()) {
				AddDiffRow(result->rows, old_macro.first, true, old_macro.second, false, string());
			} else if (ScenarioMacros::Canonical(context, old_macro.second) !=
			           ScenarioMacros::Canonical(context, new_macro->second)) {
				AddDiffRow(result->rows, old_macro.first, true, old_macro.second, true, new_macro->second);
			}
		}
		for (auto &new_macro : new_side) {
			if (old_side.find(new_macro.first) == old_side.end()) {
				AddDiffRow(result->rows, new_macro.first, false, string(), true, new_macro.second);
			}
		}
	}
	return_types = {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
	                LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR};
	names = {"schema_name", "macro_name", "macro_type", "change_type", "old_definition", "new_definition"};
	return std::move(result);
}

unique_ptr<GlobalTableFunctionState> MacroDiffInit(ClientContext &context, TableFunctionInitInput &input) {
	return make_uniq<MacroDiffState>();
}

void MacroDiffExecute(ClientContext &context, TableFunctionInput &data, DataChunk &output) {
	auto &state = data.global_state->Cast<MacroDiffState>();
	auto &bind_data = data.bind_data->Cast<MacroDiffBindData>();
	idx_t count = 0;
	while (state.offset < bind_data.rows.size() && count < STANDARD_VECTOR_SIZE) {
		auto &row = bind_data.rows[state.offset++];
		output.data[0].SetValue(count, Value(row.schema_name));
		output.data[1].SetValue(count, Value(row.macro_name));
		output.data[2].SetValue(count, Value(row.macro_type));
		output.data[3].SetValue(count, Value(row.change_type));
		output.data[4].SetValue(count, row.has_old ? Value(row.old_definition) : Value(LogicalType::VARCHAR));
		output.data[5].SetValue(count, row.has_new ? Value(row.new_definition) : Value(LogicalType::VARCHAR));
		count++;
	}
	output.SetChildCardinality(count);
}

} // namespace

void ScenarioMacros::RegisterFunctions(ExtensionLoader &loader) {
	TableFunctionSet set("scenario_diff_macros");
	TableFunction one("scenario_diff_macros", {LogicalType::VARCHAR},
	                  DATAZOO_GUARD(ANOFOX_SCENARIO_BANNER, MacroDiffExecute),
	                  DATAZOO_GUARD(ANOFOX_SCENARIO_BANNER, MacroDiffBind), MacroDiffInit);
	dc::NameParameters(one, {"scenario"});
	set.AddFunction(one);
	TableFunction two("scenario_diff_macros", {LogicalType::VARCHAR, LogicalType::VARCHAR},
	                  DATAZOO_GUARD(ANOFOX_SCENARIO_BANNER, MacroDiffExecute),
	                  DATAZOO_GUARD(ANOFOX_SCENARIO_BANNER, MacroDiffBind), MacroDiffInit);
	dc::NameParameters(two, {"a", "b"});
	set.AddFunction(two);

	CreateTableFunctionInfo info(std::move(set));
	FunctionDescription against_origin;
	against_origin.description =
	    "Diff a scenario's macros against its origin: schema_name, macro_name, macro_type ('macro' or "
	    "'table_macro'), change_type ('added', 'removed' or 'modified'), old_definition and new_definition.";
	against_origin.examples = {"SELECT * FROM scenario_diff_macros('mapping_v2');"};
	against_origin.parameter_names = {"scenario"};
	against_origin.parameter_types = {LogicalType::VARCHAR};
	against_origin.categories = {"scenario"};
	info.descriptions.push_back(std::move(against_origin));
	FunctionDescription two_sides;
	two_sides.description = "Diff the macros of any two sides -- 'main' or any scenario name -- where "
	                        "old_definition comes from side a and new_definition from side b.";
	two_sides.examples = {"SELECT * FROM scenario_diff_macros('main', 'mapping_v2');"};
	two_sides.parameter_names = {"a", "b"};
	two_sides.parameter_types = {LogicalType::VARCHAR, LogicalType::VARCHAR};
	two_sides.categories = {"scenario"};
	info.descriptions.push_back(std::move(two_sides));
	loader.RegisterFunction(std::move(info));
}

} // namespace duckdb
