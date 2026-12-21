//===----------------------------------------------------------------------===//
// Phase 6: merge-back. scenario_merge_preview streams the planned actions
// with conflict flags (bind-replaced SQL over the delta changelog);
// CALL scenario_merge applies the delta to the base in the caller's
// transaction and marks the scenario merged (frozen + merged_at).
//
// Overlay-tier conflict model (honest for live bases): an 'I' row whose key
// now exists in the base, or a 'U' row whose key vanished, is a conflict.
// 'D' rows whose key vanished are already satisfied and are skipped.
// on_conflict := 'abort' (default) | 'ours' (scenario wins) | 'theirs'
// (base wins - conflicting delta rows are dropped).
//
// A scenario whose merge plan is empty (what scenario_merge_preview lists:
// no delta rows, keyless nets all zero) merges as a no-op and stays open.
//===----------------------------------------------------------------------===//

#include "lifecycle/scenario_lifecycle.hpp"

#include "catalog/scenario_catalog.hpp"
#include "catalog/scenario_delta.hpp"
#include "catalog/scenario_macros.hpp"
#include "catalog/scenario_dml.hpp"
#include "catalog/scenario_registry.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/common/value_operations/value_operations.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/catalog/catalog_entry/duck_table_entry.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/parser/constraints/foreign_key_constraint.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/tableref/subqueryref.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/storage/data_table.hpp"
#include "duckdb/storage/table/append_state.hpp"
#include "duckdb/storage/table/delete_state.hpp"
#include "duckdb/storage/table/scan_state.hpp"
#include "duckdb/storage/table/update_state.hpp"
#include "duckdb/transaction/duck_transaction.hpp"
#include "duckdb/transaction/meta_transaction.hpp"
#include "anofox_scenario_banner.hpp"

namespace duckdb {

namespace {

string QM(const string &identifier) {
	return SQLIdentifier::ToString(identifier);
}

//! SQL single-quoted string literal with proper escaping
string QML(const string &value) {
	return "'" + StringUtil::Replace(value, "'", "''") + "'";
}

//! Catalog names that do not convert to string implicitly (2.0's Identifier)
template <class T, class = typename std::enable_if<!std::is_convertible<T, string>::value>::type>
string QM(const T &identifier) {
	return QM(dc::Str(identifier));
}
template <class T, class = typename std::enable_if<!std::is_convertible<T, string>::value>::type>
string QML(const T &value) {
	return QML(dc::Str(value));
}

Catalog &MergeHostCatalog(ClientContext &context) {
	return ScenarioCatalog::ResolveHostCatalog(context);
}

//! Enumerate (delta table name, logical table name) pairs of a scenario
vector<pair<string, string>> ListDeltaTables(ClientContext &context, Catalog &host, int64_t scenario_id) {
	vector<pair<string, string>> result;
	string prefix = "s" + to_string(scenario_id) + "_delta_";
	auto schema = host.GetSchema(context, ScenarioRegistry::SCHEMA_NAME, OnEntryNotFound::RETURN_NULL);
	if (!schema) {
		return result;
	}
	schema->Scan(context, CatalogType::TABLE_ENTRY, [&](CatalogEntry &entry) {
		if (entry.type == CatalogType::TABLE_ENTRY && StringUtil::StartsWith(dc::Str(entry.name), prefix)) {
			result.emplace_back(dc::Str(entry.name), dc::Str(entry.name).substr(prefix.size()));
		}
	});
	return result;
}

//! The scenario's pre-image tables (#53)
vector<string> ListPreTables(ClientContext &context, Catalog &host, int64_t scenario_id) {
	vector<string> result;
	string prefix = "s" + to_string(scenario_id) + "_pre_";
	auto schema = host.GetSchema(context, ScenarioRegistry::SCHEMA_NAME, OnEntryNotFound::RETURN_NULL);
	if (!schema) {
		return result;
	}
	schema->Scan(context, CatalogType::TABLE_ENTRY, [&](CatalogEntry &entry) {
		if (entry.type == CatalogType::TABLE_ENTRY && StringUtil::StartsWith(dc::Str(entry.name), prefix)) {
			result.push_back(dc::Str(entry.name));
		}
	});
	return result;
}

//! Merge-back applies delta rows (and compares pre-images) column for column
//! with the live base table: every non-empty delta must mirror it (#62). A
//! scenario over the host whose tables gained columns while the extension was
//! not loaded gets them first when the caller may write (scenario_merge).
void CheckMergeShapes(ClientContext &context, Catalog &host, const ScenarioRegistryEntry &entry, bool may_widen) {
	if (!entry.base_catalog.empty()) {
		return; // DuckLake / foreign bases: applied by column name over SQL
	}
	if (may_widen && ScenarioDelta::ScenarioNeedsWidening(context, host, entry.scenario_id)) {
		MetaTransaction::Get(context).ModifyDatabase(
		    host.GetAttached(), DatabaseModificationType::ALTER_TABLE | DatabaseModificationType::DROP_CATALOG_ENTRY |
		                            DatabaseModificationType::CREATE_CATALOG_ENTRY |
		                            DatabaseModificationType::INSERT_DATA);
		ScenarioDelta::SyncScenarioShapes(context, host, entry.scenario_id, true, false);
	}
	for (auto &delta_pair : ListDeltaTables(context, host, entry.scenario_id)) {
		auto &logical_name = delta_pair.second;
		string schema_name, table_name;
		ScenarioDelta::SplitLogicalName(logical_name, schema_name, table_name);
		auto base_entry =
		    dc::GetEntry<TableCatalogEntry>(host, context, schema_name, table_name, OnEntryNotFound::RETURN_NULL);
		auto delta_entry = ScenarioDelta::TryGetDeltaTable(context, host, entry.scenario_id, logical_name);
		if (!base_entry || !delta_entry || !ScenarioDelta::HasRows(context, *delta_entry)) {
			continue; // a vanished base table is reported by the merge itself
		}
		ScenarioDelta::ThrowIfShapeDiffers(dc::Str(entry.name), logical_name, *delta_entry, true,
		                                   base_entry->GetColumns());
		auto pre_entry = ScenarioDelta::TryGetPreTable(context, host, entry.scenario_id, logical_name);
		if (pre_entry) {
			ScenarioDelta::ThrowIfShapeDiffers(dc::Str(entry.name), logical_name, *pre_entry, false,
			                                   base_entry->GetColumns());
		}
		if (entry.mode == "materialized") {
			auto mat_entry = ScenarioDelta::TryGetMatTable(context, host, entry.scenario_id, logical_name);
			if (mat_entry) {
				ScenarioDelta::ThrowIfShapeDiffers(dc::Str(entry.name), logical_name, *mat_entry, false,
				                                   base_entry->GetColumns());
			}
		}
	}
}

//! Delete every row of a table, in the caller's transaction
void DeleteAllRows(ClientContext &context, DuckTableEntry &table) {
	vector<row_t> row_ids_all;
	vector<StorageIndex> rowid_col;
	rowid_col.emplace_back(COLUMN_IDENTIFIER_ROW_ID);
	vector<LogicalType> rowid_type = {LogicalType::ROW_TYPE};
	ScenarioDelta::ScanTableRows(context, table, std::move(rowid_col), rowid_type, [&](DataChunk &chunk, idx_t row) {
		row_ids_all.push_back(chunk.GetValue(0, row).GetValue<row_t>());
		return true;
	});
	if (row_ids_all.empty()) {
		return;
	}
	auto binder = Binder::CreateBinder(context);
	auto constraints = binder->BindConstraints(table);
	auto &storage = table.GetStorage();
	auto delete_state = storage.InitializeDelete(table, context, constraints);
	idx_t offset = 0;
	while (offset < row_ids_all.size()) {
		idx_t batch = MinValue<idx_t>(row_ids_all.size() - offset, STANDARD_VECTOR_SIZE);
		Vector row_ids(LogicalType::ROW_TYPE);
		for (idx_t i = 0; i < batch; i++) {
			row_ids.SetValue(i, Value::BIGINT(row_ids_all[offset + i]));
		}
		dc::SetVectorSize(row_ids, batch);
		scenario_compat::TableDelete(storage, *delete_state, context, table, row_ids, batch);
		offset += batch;
	}
}

//! Order (delta table, logical name) pairs so that a table comes after every
//! table it references by FOREIGN KEY (#54): new parent rows are then in
//! place before the child rows that reference them are appended. Tables in
//! a reference cycle keep their catalog order.
vector<pair<string, string>> OrderByForeignKeys(ClientContext &context, Catalog &host,
                                                vector<pair<string, string>> tables) {
	unordered_map<string, idx_t> position; // logical name -> index in `tables`
	for (idx_t i = 0; i < tables.size(); i++) {
		position[tables[i].second] = i;
	}
	vector<vector<idx_t>> parents(tables.size());
	for (idx_t i = 0; i < tables.size(); i++) {
		string schema_name, table_name;
		ScenarioDelta::SplitLogicalName(tables[i].second, schema_name, table_name);
		auto base_entry =
		    dc::GetEntry<TableCatalogEntry>(host, context, schema_name, table_name, OnEntryNotFound::RETURN_NULL);
		if (!base_entry) {
			continue;
		}
		for (auto &constraint : base_entry->GetConstraints()) {
			if (constraint->type != ConstraintType::FOREIGN_KEY) {
				continue;
			}
			auto &fk = constraint->Cast<ForeignKeyConstraint>();
			if (fk.info.type != ForeignKeyType::FK_TYPE_FOREIGN_KEY_TABLE) {
				continue; // the referenced side's entry, or a self-reference
			}
			string parent_schema = dc::Str(fk.info.schema);
			if (parent_schema.empty()) {
				parent_schema = schema_name;
			}
			auto parent = position.find(ScenarioDelta::EncodeLogicalName(parent_schema, dc::Str(fk.info.table)));
			if (parent != position.end() && parent->second != i) {
				parents[i].push_back(parent->second);
			}
		}
	}
	vector<pair<string, string>> ordered;
	vector<bool> placed(tables.size(), false);
	bool progress = true;
	while (ordered.size() < tables.size() && progress) {
		progress = false;
		for (idx_t i = 0; i < tables.size(); i++) {
			if (placed[i]) {
				continue;
			}
			bool ready = true;
			for (auto parent : parents[i]) {
				ready = ready && placed[parent];
			}
			if (ready) {
				placed[i] = true;
				ordered.push_back(tables[i]);
				progress = true;
			}
		}
	}
	for (idx_t i = 0; i < tables.size(); i++) {
		if (!placed[i]) {
			ordered.push_back(tables[i]); // cycle: catalog order
		}
	}
	return ordered;
}

//===----------------------------------------------------------------------===//
// scenario_merge_preview(name): bind-replaced streaming SQL
//===----------------------------------------------------------------------===//

unique_ptr<TableRef> MergePreviewBindReplace(ClientContext &context, TableFunctionBindInput &input) {
	auto scenario_name = input.inputs[0].GetValue<string>();
	auto &host = MergeHostCatalog(context);
	auto entry = ScenarioRegistry::Lookup(context, host, scenario_name);
	if (!entry) {
		throw InvalidInputException("Scenario '%s' not found", scenario_name);
	}
	CheckMergeShapes(context, host, *entry, false);

	string sql;
	auto host_prefix = QM(dc::Str(host.GetName())) + ".";
	auto internal_prefix = host_prefix + QM(ScenarioRegistry::SCHEMA_NAME) + ".";
	optional_ptr<Catalog> preview_base = &host;
	if (!entry->base_catalog.empty()) {
		preview_base = Catalog::GetCatalogEntry(context, dc::Ident(entry->base_catalog));
		if (!preview_base) {
			throw InvalidInputException("Scenario '%s': base catalog '%s' is not attached", scenario_name,
			                            entry->base_catalog);
		}
	}
	for (auto &delta_pair : ListDeltaTables(context, host, entry->scenario_id)) {
		auto &logical_name = delta_pair.second;
		string schema_name, table_name;
		ScenarioDelta::SplitLogicalName(logical_name, schema_name, table_name);
		auto base_entry = dc::GetEntry<TableCatalogEntry>(*preview_base, context, schema_name, table_name,
		                                                  OnEntryNotFound::RETURN_NULL);
		if (!base_entry) {
			auto delta_entry = ScenarioDelta::TryGetDeltaTable(context, host, entry->scenario_id, logical_name);
			if (delta_entry && ScenarioDelta::HasRows(context, *delta_entry)) {
				throw InvalidInputException("Cannot preview merge of scenario '%s': base table '%s' no longer exists",
				                            scenario_name, logical_name);
			}
			continue; // empty delta for a dropped table
		}
		auto pk_columns =
		    ScenarioDelta::GetKeyColumns(context, host, entry->scenario_id, logical_name, *base_entry);
		auto base_name = QM(dc::Str(preview_base->GetName())) + "." + QM(schema_name) + "." + QM(table_name);
		auto delta_ref = internal_prefix + QM(delta_pair.first);

		// Scenarios with a creation snapshot (materialized: the mat copy;
		// cross-catalog/DuckLake: the AT-pinned base) get 3-way conflicts:
		// base drift on a touched key mirrors scenario_merge's check
		string snapshot_ref; // includes the "m" alias (AT clauses follow the alias)
		if (entry->mode == "materialized") {
			snapshot_ref =
			    internal_prefix + QM(ScenarioDelta::MatTableName(entry->scenario_id, logical_name)) + " m";
		} else if (!entry->base_catalog.empty()) {
			snapshot_ref =
			    base_name + " AS m AT (TIMESTAMP => " + ScenarioDelta::PinLiteral(entry->created_at) + ")";
		} else if (!pk_columns.empty() &&
		           ScenarioDelta::TryGetPreTable(context, host, entry->scenario_id, logical_name)) {
			// delta scenario: the pre-images of the base rows it touched (#53)
			snapshot_ref =
			    internal_prefix + QM(ScenarioDelta::PreTableName(entry->scenario_id, logical_name)) + " m";
		}

		if (pk_columns.empty()) {
			// keyless bag: the merge applies per-value nets, so the preview
			// lists that plan - one row per copy the merge deletes or inserts,
			// keyed by the row's values. A deleted value (negative net) of a
			// snapshot scenario conflicts when its base count differs from
			// its snapshot count - mirrors scenario_merge's bag check.
			auto delta_entry = ScenarioDelta::TryGetDeltaTable(context, host, entry->scenario_id, logical_name);
			string count_expr = delta_entry && !ScenarioDelta::CountColumnName(*delta_entry).empty()
			                        ? "d." + QM(ScenarioDelta::CountColumnName(*delta_entry))
			                        : string("1"); // legacy delta: one copy per row
			string payload_cols, n_cols, match_b, match_m;
			for (auto &col : base_entry->GetColumns().Physical()) {
				auto name = QM(col.Name());
				if (!payload_cols.empty()) {
					payload_cols += ", ";
					n_cols += ", ";
					match_b += " AND ";
					match_m += " AND ";
				}
				payload_cols += "d." + name;
				n_cols += "n." + name;
				match_b += "b." + name + " IS NOT DISTINCT FROM n." + name;
				match_m += "m." + name + " IS NOT DISTINCT FROM n." + name;
			}
			string bag_conflict;
			if (!snapshot_ref.empty()) {
				bag_conflict = "n.__anofox_net < 0 AND (SELECT count(*) FROM " + base_name + " b WHERE " + match_b +
				               ") <> (SELECT count(*) FROM " + snapshot_ref + " WHERE " + match_m + ")";
			} else {
				// delta scenario, no snapshot: the delete conflicts when the
				// base no longer holds the copies it removes
				bag_conflict = "n.__anofox_net < 0 AND (SELECT count(*) FROM " + base_name + " b WHERE " + match_b +
				               ") < -n.__anofox_net";
			}
			if (!sql.empty()) {
				sql += " UNION ALL ";
			}
			sql += "SELECT CAST(" + QML(logical_name) +
			       " AS VARCHAR) AS table_name, __anofox_key AS key, __anofox_action AS action, __anofox_conflict AS "
			       "conflict FROM (SELECT CAST(row(" + n_cols + ") AS VARCHAR) AS __anofox_key, CASE WHEN "
			       "n.__anofox_net > 0 THEN 'insert' ELSE 'delete' END AS __anofox_action, (" + bag_conflict +
			       ") AS __anofox_conflict, unnest(range(abs(n.__anofox_net))) AS __anofox_copy FROM (SELECT " +
			       payload_cols + ", CAST(sum(CASE WHEN d._op = 'I' THEN " + count_expr + " ELSE -" + count_expr +
			       " END) AS BIGINT) AS __anofox_net FROM " + delta_ref + " d GROUP BY ALL) n WHERE n.__anofox_net <> 0)";
			continue;
		}

		string key_expr, pk_match;
		for (auto pk_col : pk_columns) {
			auto &name = base_entry->GetColumns().GetColumn(PhysicalIndex(pk_col)).Name();
			if (!key_expr.empty()) {
				key_expr += " || '|' || ";
				pk_match += " AND ";
			}
			key_expr += "CAST(d." + QM(name) + " AS VARCHAR)";
			pk_match += "b." + QM(name) + " = d." + QM(name);
		}
		string exists_clause = "EXISTS (SELECT 1 FROM " + base_name + " b WHERE " + pk_match + ")";
		string drift_clause = "false";
		if (!snapshot_ref.empty()) {
			string mat_match, drift_columns;
			unordered_set<idx_t> pk_set(pk_columns.begin(), pk_columns.end());
			for (auto pk_col : pk_columns) {
				auto &name = base_entry->GetColumns().GetColumn(PhysicalIndex(pk_col)).Name();
				if (!mat_match.empty()) {
					mat_match += " AND ";
				}
				mat_match += "m." + QM(name) + " = d." + QM(name);
			}
			for (idx_t col = 0; col < base_entry->GetColumns().PhysicalColumnCount(); col++) {
				if (pk_set.find(col) != pk_set.end()) {
					continue;
				}
				auto &name = base_entry->GetColumns().GetColumn(PhysicalIndex(col)).Name();
				if (!drift_columns.empty()) {
					drift_columns += " OR ";
				}
				drift_columns += "b." + QM(name) + " IS DISTINCT FROM m." + QM(name);
			}
			if (!drift_columns.empty()) {
				drift_clause = "EXISTS (SELECT 1 FROM " + base_name + " b, " + snapshot_ref + " WHERE " + pk_match +
				               " AND " + mat_match + " AND (" + drift_columns + "))";
			}
		}
		if (!sql.empty()) {
			sql += " UNION ALL ";
		}
		sql += "SELECT CAST(" + QML(logical_name) + " AS VARCHAR) AS table_name, " + key_expr +
		       " AS key, CASE d._op WHEN 'I' THEN 'insert' WHEN 'U' THEN 'update' ELSE 'delete' END AS action, "
		       "CASE WHEN d._op = 'I' THEN " +
		       exists_clause + " WHEN d._op = 'U' THEN (NOT " + exists_clause + " OR " + drift_clause +
		       ") ELSE " + drift_clause + " END AS conflict FROM " + delta_ref + " d";
	}
	// macro changes (docs/design/scenario-macros.md): one row each, with no
	// table_name; the conflict mirrors scenario_merge's macro check
	for (auto &action : ScenarioMacros::PlanMerge(context, host, *entry)) {
		if (!sql.empty()) {
			sql += " UNION ALL ";
		}
		sql += "SELECT CAST(NULL AS VARCHAR) AS table_name, CAST(" + QML(action.key) + " AS VARCHAR) AS key, CAST(" +
		       QML(action.action) + " AS VARCHAR) AS action, " + (action.conflict ? "true" : "false") +
		       " AS conflict";
	}
	if (sql.empty()) {
		sql = "SELECT CAST(NULL AS VARCHAR) AS table_name, CAST(NULL AS VARCHAR) AS key, CAST(NULL AS VARCHAR) AS "
		      "action, CAST(false AS BOOLEAN) AS conflict WHERE 1 = 0";
	}
	auto statements = dc::ParseStatements(context, sql);
	auto select = unique_ptr_cast<SQLStatement, SelectStatement>(std::move(statements[0]));
	return make_uniq<SubqueryRef>(std::move(select));
}

//===----------------------------------------------------------------------===//
// CALL scenario_merge(name [, on_conflict])
//===----------------------------------------------------------------------===//

enum class MergeConflictPolicy { ABORT, OURS, THEIRS };

struct MergeBindData : public TableFunctionData {
	string name;
	MergeConflictPolicy policy = MergeConflictPolicy::ABORT;
	//! snapshot := '<name>': after the merge, freeze the base (every table and
	//! macro) as a materialized scenario of that name, in the same transaction
	string snapshot;
	//! snapshot_schema := '<schema>': the one schema the snapshot copies
	//! (default: the schemas the scenario changed)
	string snapshot_schema;
};

struct MergeState : public GlobalTableFunctionState {
	bool done = false;
};

unique_ptr<FunctionData> MergeBind(ClientContext &context, TableFunctionBindInput &input,
                                   vector<LogicalType> &return_types, dc::BindNames &names) {
	auto result = make_uniq<MergeBindData>();
	if (input.inputs[0].IsNull()) {
		throw InvalidInputException("Scenario name cannot be NULL");
	}
	result->name = input.inputs[0].GetValue<string>();
	for (auto &param : input.named_parameters) {
		if (param.first == "snapshot_schema" && !param.second.IsNull()) {
			result->snapshot_schema = param.second.GetValue<string>();
			continue;
		}
		if (param.first == "snapshot" && !param.second.IsNull()) {
			result->snapshot = param.second.GetValue<string>();
			ScenarioLifecycle::ValidateName(result->snapshot);
			continue;
		}
		if (param.first == "on_conflict" && !param.second.IsNull()) {
			auto policy = StringUtil::Lower(param.second.GetValue<string>());
			if (policy == "abort") {
				result->policy = MergeConflictPolicy::ABORT;
			} else if (policy == "ours") {
				result->policy = MergeConflictPolicy::OURS;
			} else if (policy == "theirs") {
				result->policy = MergeConflictPolicy::THEIRS;
			} else {
				throw InvalidInputException(
				    "Invalid on_conflict policy '%s': expected 'abort', 'ours' or 'theirs'", policy);
			}
		}
	}
	if (!result->snapshot_schema.empty() && result->snapshot.empty()) {
		throw InvalidInputException("snapshot_schema := '%s' needs snapshot := '<name>': it selects what the "
		                            "snapshot copies",
		                            result->snapshot_schema);
	}
	// macros_changed is appended, so positional readers of the first three keep working
	return_types = {LogicalType::BIGINT, LogicalType::BIGINT, LogicalType::BIGINT, LogicalType::BIGINT};
	names = {"tables_changed", "rows_applied", "conflicts_resolved", "macros_changed"};
	return std::move(result);
}

unique_ptr<GlobalTableFunctionState> MergeInit(ClientContext &context, TableFunctionInitInput &input) {
	return make_uniq<MergeState>();
}

//! One decoded delta row
struct MergeRow {
	char op;
	row_t delta_row_id;
	int64_t count = 1;     // keyless bag deltas: multiplicity
	vector<Value> payload; // base-table layout
};

//! Whole-row bag identity of a keyless payload (NULL-safe), the same string
//! ScenarioDelta::MakeKey builds from a base row
string BagValueKey(const vector<Value> &payload) {
	string key;
	for (auto &value : payload) {
		if (value.IsNull()) {
			key += "N|";
		} else {
			auto str = value.ToString();
			key += to_string(str.size()) + ":" + str;
		}
	}
	return key;
}

//! Every row of a delta table, decoded (op, multiplicity, base-layout payload)
vector<MergeRow> LoadDeltaRows(ClientContext &context, DuckTableEntry &delta_table) {
	auto delta_types = delta_table.GetStorage().GetTypes();
	auto count_column = ScenarioDelta::CountColumnIndex(delta_table);
	idx_t payload_count = delta_types.size() - ScenarioDelta::PAYLOAD_START - (count_column.IsValid() ? 1 : 0);
	vector<StorageIndex> column_ids;
	vector<LogicalType> scan_types;
	column_ids.emplace_back(COLUMN_IDENTIFIER_ROW_ID);
	scan_types.push_back(LogicalType::ROW_TYPE);
	for (idx_t i = 0; i < delta_types.size(); i++) {
		column_ids.emplace_back(i);
		scan_types.push_back(delta_types[i]);
	}
	vector<MergeRow> rows;
	ScenarioDelta::ScanTableRows(context, delta_table, std::move(column_ids), scan_types,
	                             [&](DataChunk &chunk, idx_t row) {
		                             MergeRow merge_row;
		                             merge_row.delta_row_id = chunk.GetValue(0, row).GetValue<row_t>();
		                             merge_row.op = chunk.GetValue(1, row).GetValue<string>()[0];
		                             for (idx_t i = 0; i < payload_count; i++) {
			                             merge_row.payload.push_back(
			                                 chunk.GetValue(1 + ScenarioDelta::PAYLOAD_START + i, row));
		                             }
		                             if (count_column.IsValid()) {
			                             merge_row.count =
			                                 chunk.GetValue(1 + count_column.GetIndex(), row).GetValue<int64_t>();
		                             }
		                             rows.push_back(std::move(merge_row));
		                             return true;
	                             });
	return rows;
}

//! Whether the merge has anything to apply: the plan scenario_merge_preview
//! lists. Keyed deltas plan every row; keyless deltas plan the values whose
//! I/D multiplicities do not cancel out. A delta whose base table vanished
//! counts as planned (the merge reports the missing table).
bool ScenarioHasMergePlan(ClientContext &context, Catalog &host, const ScenarioRegistryEntry &entry) {
	optional_ptr<Catalog> base_catalog = &host;
	if (!entry.base_catalog.empty()) {
		base_catalog = Catalog::GetCatalogEntry(context, dc::Ident(entry.base_catalog));
		if (!base_catalog) {
			throw InvalidInputException("Scenario '%s': base catalog '%s' is not attached", dc::Str(entry.name),
			                            entry.base_catalog);
		}
	}
	for (auto &delta_pair : ListDeltaTables(context, host, entry.scenario_id)) {
		auto &logical_name = delta_pair.second;
		auto delta_entry = ScenarioDelta::TryGetDeltaTable(context, host, entry.scenario_id, logical_name);
		if (!delta_entry) {
			continue;
		}
		auto rows = LoadDeltaRows(context, *delta_entry);
		if (rows.empty()) {
			continue;
		}
		string schema_name, table_name;
		ScenarioDelta::SplitLogicalName(logical_name, schema_name, table_name);
		auto base_entry = dc::GetEntry<TableCatalogEntry>(*base_catalog, context, schema_name, table_name,
		                                                  OnEntryNotFound::RETURN_NULL);
		if (!base_entry ||
		    !ScenarioDelta::GetKeyColumns(context, host, entry.scenario_id, logical_name, *base_entry).empty()) {
			return true;
		}
		unordered_map<string, int64_t> nets;
		for (auto &row : rows) {
			nets[BagValueKey(row.payload)] += row.op == 'I' ? row.count : -row.count;
		}
		for (auto &net : nets) {
			if (net.second != 0) {
				return true;
			}
		}
	}
	return false;
}

//! Merge-back into a cross-catalog (e.g. DuckLake) base. DuckDB transactions
//! write a single attached database (no 2PC), so the lake apply runs
//! atomically in its OWN transaction on a second connection (lake = sole
//! writer, host deltas only read), after which the caller's transaction does
//! the host bookkeeping. Requires autocommit.
//!
//! If the host bookkeeping fails after the lake committed (crash, host
//! write-write conflict), the delta and the registry are left unmerged. A
//! keyless net insert never conflicts, so a plain re-merge would append its
//! copies a second time. DuckLake bases therefore get the lake commit tagged
//! (commit_extra_info) with the scenario's identity, a fingerprint of the
//! delta, and the counts; a later merge that finds its tag in the lake's
//! snapshots skips the lake apply and only finishes the host bookkeeping.
//!
//! Returns false when there was nothing to merge (`has_plan` false and no
//! tag of an earlier apply): nothing was committed, and the caller leaves
//! the scenario open.
bool MergeIntoForeignBase(ClientContext &context, Catalog &host, const ScenarioRegistryEntry &entry,
                          MergeConflictPolicy policy, bool has_plan, idx_t &tables_changed, idx_t &rows_applied,
                          idx_t &conflicts_resolved) {
	if (!context.transaction.IsAutoCommit()) {
		throw NotImplementedException(
		    "Merging scenario '%s' into base catalog '%s' requires autocommit: the two catalogs cannot commit in "
		    "one transaction (single-writer rule)",
		    dc::Str(entry.name), entry.base_catalog);
	}
	auto base_catalog = Catalog::GetCatalogEntry(context, dc::Ident(entry.base_catalog));
	if (!base_catalog) {
		throw InvalidInputException("Scenario '%s': base catalog '%s' is not attached", dc::Str(entry.name),
		                            entry.base_catalog);
	}

	Connection con(*context.db);
	con.BeginTransaction();
	auto run = [&](const string &sql) {
		auto result = con.Query(sql);
		if (result->HasError()) {
			con.Rollback();
			result->ThrowError();
		}
		return result;
	};
	auto count_of = [&](const string &sql) {
		auto result = run(sql);
		auto chunk = result->Fetch();
		return NumericCast<idx_t>(chunk->GetValue(0, 0).GetValue<int64_t>());
	};

	auto host_prefix = QM(dc::Str(host.GetName())) + ".";
	auto internal_prefix = host_prefix + QM(ScenarioRegistry::SCHEMA_NAME) + ".";
	auto delta_tables = ListDeltaTables(context, host, entry.scenario_id);
	std::sort(delta_tables.begin(), delta_tables.end());

	// merge tag (DuckLake only: other catalogs have no commit metadata).
	// The fingerprint covers every delta row, so a delta written after a
	// tagged apply is detected instead of being silently discarded.
	bool tag_commit = base_catalog->GetCatalogType() == "ducklake";
	string tag_prefix, fingerprint;
	if (tag_commit) {
		tag_prefix = "anofox_scenario.merge/v1 scenario=" + to_string(entry.scenario_id) +
		             " created=" + to_string(Timestamp::GetEpochMicroSeconds(entry.created_at));
		string parts;
		for (auto &delta_pair : delta_tables) {
			auto result = run("SELECT CAST(count(*) AS VARCHAR) || ':' || CAST(coalesce(sum(hash(d)), 0) AS VARCHAR) "
			                  "FROM " + internal_prefix + QM(delta_pair.first) + " d");
			parts += delta_pair.second + "=" + result->Fetch()->GetValue(0, 0).ToString() + ";";
		}
		fingerprint = run("SELECT md5(" + QML(parts) + ")")->Fetch()->GetValue(0, 0).ToString();
		auto prior = run("SELECT snapshot_id, commit_extra_info FROM ducklake_snapshots(" +
		                 QML(base_catalog->GetName()) + ") WHERE starts_with(commit_extra_info, " +
		                 QML(tag_prefix + " ") + ") ORDER BY snapshot_id DESC LIMIT 1");
		auto prior_chunk = prior->Fetch();
		if (prior_chunk && prior_chunk->size() > 0) {
			auto snapshot_id = prior_chunk->GetValue(0, 0).ToString();
			auto info = prior_chunk->GetValue(1, 0).ToString();
			// "<prefix> delta=<md5> tables_changed=<n> rows_applied=<n> conflicts_resolved=<n>"
			auto fields = StringUtil::Split(info.substr(tag_prefix.size() + 1), ' ');
			unordered_map<string, string> kv;
			for (auto &field : fields) {
				auto eq = field.find('=');
				if (eq != string::npos) {
					kv[field.substr(0, eq)] = field.substr(eq + 1);
				}
			}
			con.Rollback();
			if (kv["delta"] != fingerprint) {
				throw InvalidInputException(
				    "Cannot merge scenario '%s': it was already applied to base catalog '%s' (snapshot %s), but its "
				    "delta changed since, after the merge's host bookkeeping failed. Inspect the lake and the "
				    "scenario, "
				    "then merge the remaining changes by hand",
				    dc::Str(entry.name), entry.base_catalog, snapshot_id);
			}
			// already applied: report the original counts, finish the host side
			tables_changed += std::stoull(kv["tables_changed"]);
			rows_applied += std::stoull(kv["rows_applied"]);
			conflicts_resolved += std::stoull(kv["conflicts_resolved"]);
			return true;
		}
	}
	if (!has_plan) {
		// empty plan: no lake commit (the tag check above still ran, so an
		// applied merge whose delta was emptied since is refused)
		con.Rollback();
		return false;
	}

	for (auto &delta_pair : delta_tables) {
		auto &logical_name = delta_pair.second;
		string schema_name, table_name;
		ScenarioDelta::SplitLogicalName(logical_name, schema_name, table_name);
		auto base_entry = dc::GetEntry<TableCatalogEntry>(*base_catalog, context, schema_name, table_name,
		                                                  OnEntryNotFound::RETURN_NULL);
		if (!base_entry) {
			con.Rollback();
			throw InvalidInputException("Cannot merge scenario '%s': base table '%s' no longer exists in '%s'",
			                            dc::Str(entry.name), logical_name, entry.base_catalog);
		}
		auto delta_ref = internal_prefix + QM(delta_pair.first);
		auto base_ref = QM(base_catalog->GetName()) + "." + QM(schema_name) + "." + QM(table_name);
		auto snapshot_ref =
		    base_ref + " AS m AT (TIMESTAMP => " + ScenarioDelta::PinLiteral(entry.created_at) + ")";
		auto pk_columns = ScenarioDelta::GetKeyColumns(context, host, entry.scenario_id, logical_name, *base_entry);

		// payload column list, delta side
		string payload_cols;
		for (auto &col : base_entry->GetColumns().Physical()) {
			if (!payload_cols.empty()) {
				payload_cols += ", ";
			}
			payload_cols += "d." + QM(col.Name());
		}

		if (pk_columns.empty()) {
			// keyless bag: whole-row identity. Net multiplicity per value;
			// negative nets delete exactly that many lake copies (picked by
			// DuckLake rowid), positive nets insert copies. A deleted value
			// whose lake count differs from its snapshot count drifted
			// (3-way conflict, like a changed row under a touched key).
			// legacy (pre-v0.4.1) deltas lack _count: one copy per row
			auto delta_entry = ScenarioDelta::TryGetDeltaTable(context, host, entry.scenario_id, logical_name);
			string count_expr = delta_entry && !ScenarioDelta::CountColumnName(*delta_entry).empty()
			                        ? "d." + QM(ScenarioDelta::CountColumnName(*delta_entry))
			                        : string("1");
			// a user column named rowid shadows DuckLake's row-id pseudo
			// column, so copies cannot be picked by rowid on such tables
			bool rowid_shadowed = false;
			string cols, b_cols, n_cols, match_b, match_m;
			for (auto &col : base_entry->GetColumns().Physical()) {
				if (StringUtil::CIEquals(dc::Str(col.Name()), "rowid")) {
					rowid_shadowed = true;
				}
				auto name = QM(col.Name());
				if (!cols.empty()) {
					cols += ", ";
					b_cols += ", ";
					n_cols += ", ";
					match_b += " AND ";
					match_m += " AND ";
				}
				cols += name;
				b_cols += "b." + name;
				n_cols += "n." + name;
				match_b += "b." + name + " IS NOT DISTINCT FROM n." + name;
				match_m += "m." + name + " IS NOT DISTINCT FROM n." + name;
			}
			// per-value nets + lake/snapshot counts, captured before the lake
			// is touched
			run("CREATE OR REPLACE TEMP TABLE __anofox_merge_bag AS WITH net AS (SELECT " + payload_cols +
			    ", CAST(sum(CASE WHEN d._op = 'I' THEN " + count_expr + " ELSE -" + count_expr + " END) AS BIGINT) AS __anofox_net FROM " + delta_ref +
			    " d GROUP BY ALL) SELECT " + n_cols + ", n.__anofox_net, CASE WHEN n.__anofox_net < 0 THEN (SELECT "
			    "count(*) FROM " + base_ref + " b WHERE " + match_b + ") END AS __anofox_now, CASE WHEN "
			    "n.__anofox_net < 0 THEN (SELECT count(*) FROM " + snapshot_ref + " WHERE " + match_m +
			    ") END AS __anofox_snap FROM net n WHERE n.__anofox_net <> 0");
			string drifted = "n.__anofox_net < 0 AND n.__anofox_now <> n.__anofox_snap";
			auto n_conflicts = count_of("SELECT count(*) FROM __anofox_merge_bag n WHERE " + drifted);
			if (n_conflicts > 0 && policy == MergeConflictPolicy::ABORT) {
				auto sample = run("SELECT CAST((" + n_cols + ") AS VARCHAR) FROM __anofox_merge_bag n WHERE " +
				                  drifted + " LIMIT 1");
				auto sample_row = sample->Fetch()->GetValue(0, 0).ToString();
				con.Rollback();
				throw ConstraintException(
				    "Cannot merge scenario '%s': the base changed underneath it (e.g. the copies of row %s of "
				    "keyless table '%s'). Rerun with on_conflict := 'ours' (scenario wins) or 'theirs' (base wins)",
				    dc::Str(entry.name), sample_row, logical_name);
			}
			conflicts_resolved += n_conflicts;
			// copies to delete / add per value: clean values apply the net;
			// drifted values keep the lake ('theirs') or end at the
			// scenario's count snap + net ('ours')
			string target = "greatest(n.__anofox_snap + n.__anofox_net, 0)";
			string del_expr, add_expr;
			if (policy == MergeConflictPolicy::OURS) {
				del_expr = "CASE WHEN n.__anofox_net >= 0 THEN 0 WHEN n.__anofox_now <> n.__anofox_snap THEN "
				           "greatest(n.__anofox_now - " + target + ", 0) ELSE least(-n.__anofox_net, n.__anofox_now) END";
				add_expr = "CASE WHEN n.__anofox_net > 0 THEN n.__anofox_net WHEN n.__anofox_now <> n.__anofox_snap "
				           "THEN greatest(" + target + " - n.__anofox_now, 0) ELSE 0 END";
			} else {
				del_expr = "CASE WHEN n.__anofox_net >= 0 OR n.__anofox_now <> n.__anofox_snap THEN 0 ELSE "
				           "least(-n.__anofox_net, n.__anofox_now) END";
				add_expr = "greatest(n.__anofox_net, 0)";
			}
			run("CREATE OR REPLACE TEMP TABLE __anofox_merge_bag_plan AS SELECT " + n_cols + ", " + del_expr +
			    " AS __anofox_del, " + add_expr + " AS __anofox_add, n.__anofox_now FROM __anofox_merge_bag n");
			auto planned_del = count_of("SELECT coalesce(sum(n.__anofox_del), 0) FROM __anofox_merge_bag_plan n");
			idx_t deleted = 0;
			if (planned_del > 0 && !rowid_shadowed) {
				// delete exactly __anofox_del copies of each value (lowest rowids)
				deleted = count_of(
				    "DELETE FROM " + base_ref + " WHERE rowid IN (SELECT __anofox_rid FROM (SELECT b.rowid AS "
				    "__anofox_rid, n.__anofox_del, row_number() OVER (PARTITION BY " + b_cols +
				    " ORDER BY b.rowid) AS __anofox_rn FROM " + base_ref + " b JOIN __anofox_merge_bag_plan n ON " +
				    match_b + " WHERE n.__anofox_del > 0) WHERE __anofox_rn <= __anofox_del)");
			} else if (planned_del > 0) {
				// rowid is a user column: replace every copy of each affected
				// value and re-add the copies that survive (copies of a value
				// are indistinguishable, so the outcome is the same multiset)
				auto expected = count_of("SELECT coalesce(sum(n.__anofox_now), 0) FROM __anofox_merge_bag_plan n "
				                         "WHERE n.__anofox_del > 0");
				auto removed = count_of("DELETE FROM " + base_ref + " b WHERE EXISTS (SELECT 1 FROM "
				                        "__anofox_merge_bag_plan n WHERE n.__anofox_del > 0 AND " + match_b + ")");
				if (removed != expected) {
					con.Rollback();
					throw InternalException("anofox_scenario: keyless merge of '%s' removed %llu copies, expected %llu",
					                        logical_name, removed, expected);
				}
				count_of("INSERT INTO " + base_ref + " SELECT " + cols + " FROM (SELECT " + n_cols +
				         ", unnest(range(n.__anofox_now - n.__anofox_del)) FROM __anofox_merge_bag_plan n WHERE "
				         "n.__anofox_del > 0 AND n.__anofox_now > n.__anofox_del)");
				deleted = planned_del;
			}
			if (deleted != planned_del) {
				// never over- or under-delete a bag: roll the lake back
				con.Rollback();
				throw InternalException("anofox_scenario: keyless merge of '%s' deleted %llu copies, planned %llu",
				                        logical_name, deleted, planned_del);
			}
			auto inserted = count_of("INSERT INTO " + base_ref + " SELECT " + cols + " FROM (SELECT " + n_cols +
			                         ", unnest(range(n.__anofox_add)) FROM __anofox_merge_bag_plan n WHERE "
			                         "n.__anofox_add > 0)");
			run("DROP TABLE __anofox_merge_bag");
			run("DROP TABLE __anofox_merge_bag_plan");
			rows_applied += deleted + inserted;
			if (deleted + inserted > 0) {
				tables_changed++;
			}
			continue;
		}

		unordered_set<idx_t> pk_set(pk_columns.begin(), pk_columns.end());
		string pk_match_b, pk_match_b2, pk_match_m, pk_match_c, pk_list, key_expr, drift_columns;
		for (auto pk_col : pk_columns) {
			auto &name = base_entry->GetColumns().GetColumn(PhysicalIndex(pk_col)).Name();
			if (!pk_match_b.empty()) {
				pk_match_b += " AND ";
				pk_match_b2 += " AND ";
				pk_match_m += " AND ";
				pk_match_c += " AND ";
				pk_list += ", ";
				key_expr += " || '|' || ";
			}
			pk_match_b += "b." + QM(name) + " = d." + QM(name);
			pk_match_b2 += "b2." + QM(name) + " = d." + QM(name);
			pk_match_m += "m." + QM(name) + " = d." + QM(name);
			pk_match_c += "c." + QM(name) + " = d." + QM(name);
			pk_list += "d." + QM(name);
			key_expr += "CAST(d." + QM(name) + " AS VARCHAR)";
		}
		for (idx_t col = 0; col < base_entry->GetColumns().PhysicalColumnCount(); col++) {
			if (pk_set.find(col) != pk_set.end()) {
				continue;
			}
			auto &name = base_entry->GetColumns().GetColumn(PhysicalIndex(col)).Name();
			if (!drift_columns.empty()) {
				drift_columns += " OR ";
			}
			drift_columns += "b2." + QM(name) + " IS DISTINCT FROM m." + QM(name);
		}
		string exists_b = "EXISTS (SELECT 1 FROM " + base_ref + " b WHERE " + pk_match_b + ")";
		string drift = drift_columns.empty()
		                   ? string("false")
		                   : "EXISTS (SELECT 1 FROM " + base_ref + " b2, " + snapshot_ref + " WHERE " +
		                         pk_match_b2 + " AND " + pk_match_m + " AND (" + drift_columns + "))";
		string conflict_pred = "(d._op = 'I' AND " + exists_b + ") OR (d._op = 'U' AND NOT " + exists_b +
		                       ") OR (d._op IN ('U', 'D') AND (" + drift + "))";

		// conflict keys + pre-mutation counts (the lake must not have been
		// touched yet when these are evaluated)
		run("CREATE OR REPLACE TEMP TABLE __anofox_merge_conflicts AS SELECT " + pk_list + " FROM " + delta_ref +
		    " d WHERE " + conflict_pred);
		string in_conflicts = "EXISTS (SELECT 1 FROM __anofox_merge_conflicts c WHERE " + pk_match_c + ")";
		auto n_conflicts = count_of("SELECT count(*) FROM __anofox_merge_conflicts");
		if (n_conflicts > 0 && policy == MergeConflictPolicy::ABORT) {
			auto sample = run("SELECT " + key_expr + " FROM " + delta_ref + " d WHERE " + conflict_pred + " LIMIT 1");
			auto sample_key = sample->Fetch()->GetValue(0, 0).ToString();
			con.Rollback();
			throw ConstraintException(
			    "Cannot merge scenario '%s': the base changed underneath it (e.g. key %s of table '%s'). Rerun "
			    "with on_conflict := 'ours' (scenario wins) or 'theirs' (base wins)",
			    dc::Str(entry.name), sample_key, logical_name);
		}
		conflicts_resolved += n_conflicts;

		string theirs_filter = policy == MergeConflictPolicy::THEIRS ? " AND NOT " + in_conflicts : "";
		auto d_hits = count_of("SELECT count(*) FROM " + delta_ref + " d WHERE d._op = 'D' AND " + exists_b +
		                       theirs_filter);

		// deletes: U/D keys vacate; with 'ours', I over an existing row replaces
		string delete_ops = policy == MergeConflictPolicy::OURS ? "('U', 'D', 'I')" : "('U', 'D')";
		auto deleted = count_of("WITH doomed AS (SELECT " + pk_list + " FROM " + delta_ref +
		                        " d WHERE d._op IN " + delete_ops + theirs_filter + ") DELETE FROM " + base_ref +
		                        " b WHERE EXISTS (SELECT 1 FROM doomed d WHERE " + pk_match_b + ")");
		auto inserted = count_of("INSERT INTO " + base_ref + " SELECT " + payload_cols + " FROM " + delta_ref +
		                         " d WHERE d._op IN ('I', 'U')" + theirs_filter);
		run("DROP TABLE __anofox_merge_conflicts");
		rows_applied += inserted + d_hits;
		if (inserted + deleted > 0) {
			tables_changed++;
		}
	}
	if (tag_commit) {
		run("CALL " + QM(base_catalog->GetName()) + ".set_commit_message('anofox_scenario', " +
		    QML("merge scenario '" + entry.name + "'") + ", extra_info => " +
		    QML(tag_prefix + " delta=" + fingerprint + " tables_changed=" + to_string(tables_changed) +
		        " rows_applied=" + to_string(rows_applied) + " conflicts_resolved=" + to_string(conflicts_resolved)) +
		    ")");
	}
	con.Commit();
	return true;
}

//! Register base rows a merge deletes in the transaction's delete indexes
//! (the old values are fetched first), so the merge's appends may reuse their
//! UNIQUE values - a scenario can hand a deleted row's value to another row
static void RegisterDeletedBaseRows(ClientContext &context, DuckTableEntry &base_duck,
                                    const vector<unique_ptr<BoundConstraint>> &base_constraints,
                                    const vector<row_t> &row_ids) {
	auto &base_storage = base_duck.GetStorage();
	auto &transaction = DuckTransaction::Get(context, base_duck.catalog);
	vector<StorageIndex> all_cols;
	for (idx_t i = 0; i < base_duck.GetColumns().PhysicalColumnCount(); i++) {
		all_cols.emplace_back(i);
	}
	idx_t offset = 0;
	while (offset < row_ids.size()) {
		idx_t batch = MinValue<idx_t>(row_ids.size() - offset, STANDARD_VECTOR_SIZE);
		DataChunk deleted_chunk;
		deleted_chunk.Initialize(Allocator::Get(context), base_storage.GetTypes());
		Vector fetch_row_ids(LogicalType::ROW_TYPE, batch);
		for (idx_t i = 0; i < batch; i++) {
			fetch_row_ids.SetValue(i, Value::BIGINT(row_ids[offset + i]));
		}
		ColumnFetchState fetch_state;
		dc::SetVectorSize(fetch_row_ids, batch);
		base_storage.Fetch(transaction, deleted_chunk, all_cols, fetch_row_ids, batch, fetch_state);
		LocalAppendState append_state;
		base_storage.InitializeLocalAppend(append_state, base_duck, context, base_constraints);
		append_state.storage->AppendToDeleteIndexes(fetch_row_ids, deleted_chunk);
		base_storage.FinalizeLocalAppend(append_state);
		offset += batch;
	}
}

void MergeExecute(ClientContext &context, TableFunctionInput &data, DataChunk &output) {
	auto &state = data.global_state->Cast<MergeState>();
	if (state.done) {
		output.SetChildCardinality(0);
		return;
	}
	state.done = true;
	auto &bind_data = data.bind_data->Cast<MergeBindData>();
	auto &host = MergeHostCatalog(context);
	// before anything else: a DuckLake base would otherwise be committed to
	// before the host bookkeeping fails (#66)
	ScenarioRegistry::ThrowIfHostReadOnly(host, bind_data.name);

	auto entry = ScenarioRegistry::Lookup(context, host, bind_data.name);
	if (!entry) {
		throw InvalidInputException("Scenario '%s' not found", dc::Str(bind_data.name));
	}
	if (entry->has_merged_at) {
		throw InvalidInputException("Scenario '%s' was already merged back into the base", dc::Str(bind_data.name));
	}
	// Materialized scenarios merge like delta scenarios (writes live in the
	// delta; the mat tables are the immutable creation snapshot) - and the
	// snapshot upgrades conflict detection to a true 3-way: base drift on a
	// touched row is a conflict even when the overlay model cannot see it.
	bool is_materialized = entry->mode == "materialized";
	if (entry->frozen) {
		throw InvalidInputException("Scenario '%s' is frozen. Unfreeze it before merging", dc::Str(bind_data.name));
	}
	if (ScenarioRegistry::HasChildren(context, host, entry->scenario_id)) {
		throw InvalidInputException("Cannot merge scenario '%s': other scenarios branch from it",
		                            dc::Str(bind_data.name));
	}
	idx_t macros_changed = 0;
	auto emit_counts = [&](idx_t tables_changed, idx_t rows_applied, idx_t conflicts_resolved) {
		output.data[3].SetValue(0, Value::BIGINT(NumericCast<int64_t>(macros_changed)));
		output.data[0].SetValue(0, Value::BIGINT(NumericCast<int64_t>(tables_changed)));
		output.data[1].SetValue(0, Value::BIGINT(NumericCast<int64_t>(rows_applied)));
		output.data[2].SetValue(0, Value::BIGINT(NumericCast<int64_t>(conflicts_resolved)));
		output.SetChildCardinality(1);
	};
	// nothing to merge (the preview's plan is empty): a no-op that leaves the
	// scenario open - not frozen, merged_at NULL, deltas untouched
	// the deltas must still fit the base's columns (#62)
	CheckMergeShapes(context, host, *entry, true);
	if (!bind_data.snapshot.empty()) {
		// checked before anything is written
		if (!entry->base_catalog.empty()) {
			throw NotImplementedException("Cannot merge scenario '%s' with snapshot := '%s': snapshots are "
			                              "materialized scenarios, which need the host database as base",
			                              dc::Str(bind_data.name), bind_data.snapshot);
		}
		if (ScenarioRegistry::Lookup(context, host, bind_data.snapshot)) {
			throw InvalidInputException("Cannot merge scenario '%s': snapshot scenario '%s' already exists",
			                            dc::Str(bind_data.name), bind_data.snapshot);
		}
	}
	// what the snapshot copies: one schema (snapshot_schema :=) or the schemas
	// the scenario changed (its deltas and macro changes), never the whole host
	vector<string> snapshot_schemas;
	if (!bind_data.snapshot.empty()) {
		if (!bind_data.snapshot_schema.empty()) {
			auto schema = host.GetSchema(context, dc::Ident(bind_data.snapshot_schema), OnEntryNotFound::RETURN_NULL);
			if (!schema || bind_data.snapshot_schema == ScenarioRegistry::SCHEMA_NAME) {
				throw InvalidInputException("Cannot merge scenario '%s': snapshot_schema '%s' does not exist in "
				                            "database '%s'",
				                            dc::Str(bind_data.name), bind_data.snapshot_schema,
				                            dc::Str(host.GetName()));
			}
			snapshot_schemas.push_back(dc::Str(schema->name));
		} else {
			case_insensitive_set_t touched;
			for (auto &delta_pair : ListDeltaTables(context, host, entry->scenario_id)) {
				string schema_name, table_name;
				ScenarioDelta::SplitLogicalName(delta_pair.second, schema_name, table_name);
				touched.insert(schema_name);
			}
			for (auto &action : ScenarioMacros::PlanMerge(context, host, *entry)) {
				touched.insert(action.row.schema_name);
			}
			if (touched.empty()) {
				throw InvalidInputException("Cannot merge scenario '%s' with snapshot := '%s': the scenario changed "
				                            "nothing, so there is no schema to snapshot. Name one with "
				                            "snapshot_schema := '<schema>'",
				                            dc::Str(bind_data.name), bind_data.snapshot);
			}
			snapshot_schemas.assign(touched.begin(), touched.end());
		}
	}
	auto create_snapshot = [&]() {
		if (!bind_data.snapshot.empty()) {
			ScenarioLifecycle::CreateFrozenSnapshot(
			    context, bind_data.snapshot,
			    "snapshot of " + StringUtil::Join(snapshot_schemas, ", ") + " after merging scenario '" +
			        bind_data.name + "'",
			    snapshot_schemas);
		}
	};
	// macro changes merge together with the rows (docs/design/scenario-macros.md)
	auto macro_actions = ScenarioMacros::PlanMerge(context, host, *entry);
	bool has_plan = ScenarioHasMergePlan(context, host, *entry) || !macro_actions.empty();
	if (!has_plan && entry->base_catalog.empty()) {
		create_snapshot();
		emit_counts(0, 0, 0);
		return;
	}
	if (bind_data.policy == MergeConflictPolicy::ABORT) {
		// before anything is written
		for (auto &action : macro_actions) {
			if (action.conflict) {
				throw ConstraintException(
				    "Cannot merge scenario '%s': the base changed underneath it (macro conflict: '%s' changed in the "
				    "base since the scenario first touched it). Rerun with on_conflict := 'ours' (scenario wins) or "
				    "'theirs' (base wins)",
				    dc::Str(bind_data.name), action.key);
			}
		}
	}
	MetaTransaction::Get(context).ModifyDatabase(
	    host.GetAttached(), DatabaseModificationType::INSERT_DATA | DatabaseModificationType::UPDATE_DATA |
	                            DatabaseModificationType::DELETE_DATA);

	if (!macro_actions.empty()) {
		MetaTransaction::Get(context).ModifyDatabase(host.GetAttached(),
		                                             DatabaseModificationType::CREATE_CATALOG_ENTRY |
		                                                 DatabaseModificationType::DROP_CATALOG_ENTRY);
	}

	idx_t tables_changed = 0;
	idx_t rows_applied = 0;
	idx_t conflicts_resolved = 0;

	if (!entry->base_catalog.empty()) {
		// cross-catalog base: apply on a second connection (lake commits
		// atomically on its own), then do host bookkeeping below
		if (!MergeIntoForeignBase(context, host, *entry, bind_data.policy, has_plan, tables_changed, rows_applied,
		                          conflicts_resolved)) {
			emit_counts(0, 0, 0);
			return;
		}
		// empty the deltas in the caller's transaction
		for (auto &delta_pair : ListDeltaTables(context, host, entry->scenario_id)) {
			auto delta_entry =
			    ScenarioDelta::TryGetDeltaTable(context, host, entry->scenario_id, delta_pair.second);
			if (!delta_entry) {
				continue;
			}
			vector<row_t> delta_row_ids;
			vector<StorageIndex> rowid_col;
			rowid_col.emplace_back(COLUMN_IDENTIFIER_ROW_ID);
			vector<LogicalType> rowid_type = {LogicalType::ROW_TYPE};
			ScenarioDelta::ScanTableRows(context, *delta_entry, std::move(rowid_col), rowid_type,
			                             [&](DataChunk &chunk, idx_t row) {
				                             delta_row_ids.push_back(chunk.GetValue(0, row).GetValue<row_t>());
				                             return true;
			                             });
			if (delta_row_ids.empty()) {
				continue;
			}
			auto binder = Binder::CreateBinder(context);
			auto delta_constraints = binder->BindConstraints(*delta_entry);
			auto &delta_storage = delta_entry->GetStorage();
			auto delete_state = delta_storage.InitializeDelete(*delta_entry, context, delta_constraints);
			idx_t offset = 0;
			while (offset < delta_row_ids.size()) {
				idx_t batch = MinValue<idx_t>(delta_row_ids.size() - offset, STANDARD_VECTOR_SIZE);
				Vector row_ids(LogicalType::ROW_TYPE);
				for (idx_t i = 0; i < batch; i++) {
					row_ids.SetValue(i, Value::BIGINT(delta_row_ids[offset + i]));
				}
				dc::SetVectorSize(row_ids, batch);
				scenario_compat::TableDelete(delta_storage, *delete_state, context, *delta_entry, row_ids, batch);
				offset += batch;
			}
		}
		ScenarioRegistry::MarkMerged(context, host, entry->scenario_id);
		ScenarioRegistry::SetFrozen(context, host, entry->scenario_id, true);
		emit_counts(tables_changed, rows_applied, conflicts_resolved);
		return;
	}

	// referenced (parent) tables first, so new parent rows exist before the
	// child rows that reference them are appended (#54)
	for (auto &delta_pair :
	     OrderByForeignKeys(context, host, ListDeltaTables(context, host, entry->scenario_id))) {
		auto &logical_name = delta_pair.second;
		auto delta_entry =
		    ScenarioDelta::TryGetDeltaTable(context, host, entry->scenario_id, logical_name);
		if (!delta_entry) {
			continue;
		}
		auto &delta_table = *delta_entry;

		auto rows = LoadDeltaRows(context, delta_table);
		if (rows.empty()) {
			continue;
		}

		string schema_name, table_name;
		ScenarioDelta::SplitLogicalName(logical_name, schema_name, table_name);
		auto base_entry =
		    dc::GetEntry<TableCatalogEntry>(host, context, schema_name, table_name, OnEntryNotFound::RETURN_NULL);
		if (!base_entry) {
			throw InvalidInputException("Cannot merge scenario '%s': base table '%s' no longer exists",
			                            dc::Str(bind_data.name), logical_name);
		}
		auto &base_duck = base_entry->Cast<DuckTableEntry>();
		auto pk_columns =
		    ScenarioDelta::GetKeyColumns(context, host, entry->scenario_id, logical_name, *base_entry);


		// resolve base rowids for the delta's keys
		unordered_map<string, row_t> base_row_ids;
		if (!pk_columns.empty()) {
			unordered_set<string> wanted;
			vector<idx_t> payload_key_positions; // pk positions within payload
			for (auto pk_col : pk_columns) {
				payload_key_positions.push_back(pk_col);
			}
			auto key_of = [&](const MergeRow &row) {
				string key;
				for (auto pos : payload_key_positions) {
					auto &value = row.payload[pos];
					if (value.IsNull()) {
						key += "N|";
					} else {
						auto str = value.ToString();
						key += to_string(str.size()) + ":" + str;
					}
				}
				return key;
			};
			auto display_key_of = [&](const MergeRow &row) {
				string out;
				for (idx_t i = 0; i < payload_key_positions.size(); i++) {
					if (i > 0) {
						out += "|";
					}
					auto &value = row.payload[payload_key_positions[i]];
					out += value.IsNull() ? string("NULL") : value.ToString();
				}
				return out;
			};
			for (auto &row : rows) {
				wanted.insert(key_of(row));
			}
			auto column_count = base_entry->GetColumns().PhysicalColumnCount();
			vector<StorageIndex> base_cols;
			vector<LogicalType> base_scan_types;
			base_cols.emplace_back(COLUMN_IDENTIFIER_ROW_ID);
			base_scan_types.push_back(LogicalType::ROW_TYPE);
			vector<idx_t> key_positions;
			// full payloads: 3-way drift detection and in-place updates
			// compare the current base row with the snapshot / the delta row
			for (idx_t col = 0; col < column_count; col++) {
				base_cols.emplace_back(col);
				base_scan_types.push_back(base_entry->GetColumns().GetColumn(PhysicalIndex(col)).Type());
			}
			for (auto pk_col : pk_columns) {
				key_positions.push_back(1 + pk_col);
			}
			unordered_map<string, vector<Value>> base_payloads;
			ScenarioDelta::ScanTableRows(context, base_duck, std::move(base_cols), base_scan_types,
			                             [&](DataChunk &chunk, idx_t row) {
				                             auto key = ScenarioDelta::MakeKey(chunk, row, key_positions);
				                             if (wanted.find(key) != wanted.end()) {
					                             base_row_ids[key] = chunk.GetValue(0, row).GetValue<row_t>();
					                             vector<Value> payload;
					                             for (idx_t col = 0; col < column_count; col++) {
						                             payload.push_back(chunk.GetValue(1 + col, row));
					                             }
					                             base_payloads[key] = std::move(payload);
				                             }
				                             return true;
			                             });

			// the snapshot's values for the touched keys: the mat copy of a
			// materialized scenario, else the pre-images a delta scenario
			// recorded at its first touch of each base row (#53). Keys with no
			// snapshot row (inserted by the scenario, or written before
			// pre-images existed) only get the overlay checks.
			unordered_map<string, vector<Value>> mat_payloads;
			optional_ptr<DuckTableEntry> snapshot_entry;
			if (is_materialized) {
				snapshot_entry = ScenarioDelta::TryGetMatTable(context, host, entry->scenario_id, logical_name);
			} else {
				snapshot_entry = ScenarioDelta::TryGetPreTable(context, host, entry->scenario_id, logical_name);
			}
			{
				auto mat_entry = snapshot_entry;
				if (mat_entry) {
					vector<StorageIndex> mat_cols;
					vector<LogicalType> mat_types;
					vector<idx_t> mat_key_positions;
					for (idx_t col = 0; col < column_count; col++) {
						mat_cols.emplace_back(col);
						mat_types.push_back(base_entry->GetColumns().GetColumn(PhysicalIndex(col)).Type());
					}
					for (auto pk_col : pk_columns) {
						mat_key_positions.push_back(pk_col);
					}
					ScenarioDelta::ScanTableRows(context, *mat_entry, std::move(mat_cols), mat_types,
					                             [&](DataChunk &chunk, idx_t row) {
						                             auto key = ScenarioDelta::MakeKey(chunk, row, mat_key_positions);
						                             if (wanted.find(key) != wanted.end()) {
							                             vector<Value> payload;
							                             for (idx_t col = 0; col < column_count; col++) {
								                             payload.push_back(chunk.GetValue(col, row));
							                             }
							                             mat_payloads[key] = std::move(payload);
						                             }
						                             return true;
					                             });
				}
			}

			// In-place updates (#54): DuckDB refuses deleting a row other rows
			// reference by FOREIGN KEY, so an update that keeps the key and every
			// index-backed column (PK, UNIQUE, FK) is applied as an UPDATE of the
			// remaining scalar/struct columns (DuckDB does not support in-place
			// updates of LIST/ARRAY/MAP columns); anything else is delete + append.
			std::function<bool(const LogicalType &)> type_supports_in_place = [&](const LogicalType &t) -> bool {
				switch (t.id()) {
				case LogicalTypeId::LIST:
				case LogicalTypeId::MAP:
				case LogicalTypeId::ARRAY:
					return false;
				case LogicalTypeId::STRUCT:
					for (auto &child : StructType::GetChildTypes(t)) {
						if (!type_supports_in_place(child.second)) {
							return false;
						}
					}
					return true;
				case LogicalTypeId::UNION:
					for (idx_t i = 0; i < UnionType::GetMemberCount(t); i++) {
						if (!type_supports_in_place(UnionType::GetMemberType(t, i))) {
							return false;
						}
					}
					return true;
				default:
					return true;
				}
			};
			vector<PhysicalIndex> in_place_columns; // non-indexed, in-place-updatable physical columns
			vector<idx_t> non_inplace_columns;      // physical columns that force delete + append if changed
			bool in_place_possible = true;
			unordered_set<idx_t> indexed_columns;   // physical ids
			for (auto &col : base_entry->GetColumns().Logical()) {
				if (col.Generated()) {
					in_place_possible = false;
				}
			}
			if (in_place_possible) {
				scenario_compat::ForEachIndexEntry(
				    base_duck.GetStorage().GetDataTableInfo()->GetIndexes(),
				    [&](const scenario_compat::IndexEntryRef &index_entry) {
					    for (auto physical : scenario_compat::IndexColumns(index_entry)) {
						    indexed_columns.insert(NumericCast<idx_t>(physical));
					    }
				    });
				for (idx_t col = 0; col < column_count; col++) {
					if (indexed_columns.find(col) != indexed_columns.end()) {
						continue;
					}
					if (type_supports_in_place(base_entry->GetColumns().GetColumn(PhysicalIndex(col)).Type())) {
						in_place_columns.emplace_back(col);
					} else {
						non_inplace_columns.push_back(col);
					}
				}
			}
			auto can_update_in_place = [&](const vector<Value> &base_row, const vector<Value> &new_row) {
				if (!in_place_possible || base_row.size() != new_row.size()) {
					return false;
				}
				for (auto col : indexed_columns) {
					if (col >= base_row.size() || ValueOperations::DistinctFrom(base_row[col], new_row[col])) {
						return false;
					}
				}
				for (auto col : non_inplace_columns) {
					if (col >= base_row.size() || ValueOperations::DistinctFrom(base_row[col], new_row[col])) {
						return false;
					}
				}
				return true;
			};
			vector<pair<row_t, idx_t>> update_rows; // (base row id, index into `rows`)

			// classify, resolve conflicts, and apply
			vector<row_t> base_rows_to_delete;      // rows replaced or deleted
			vector<idx_t> append_rows;              // indexes into `rows` to append
			idx_t table_conflicts = 0;
			for (idx_t row_idx = 0; row_idx < rows.size(); row_idx++) {
				auto &row = rows[row_idx];
				auto key = key_of(row);
				auto base_hit = base_row_ids.find(key);
				bool in_base = base_hit != base_row_ids.end();
				// 3-way: the base row drifted away from the snapshot (mat copy
				// or pre-image) while the scenario touched the same key
				bool drift = false;
				if (snapshot_entry && in_base) {
					auto mat_it = mat_payloads.find(key);
					auto base_it = base_payloads.find(key);
					if (mat_it != mat_payloads.end() && base_it != base_payloads.end()) {
						for (idx_t col = 0; col < mat_it->second.size(); col++) {
							if (ValueOperations::DistinctFrom(mat_it->second[col], base_it->second[col])) {
								drift = true;
								break;
							}
						}
					}
				}
				bool conflict = (row.op == 'I' && in_base) || (row.op == 'U' && !in_base) || drift;
				if (conflict) {
					table_conflicts++;
					if (bind_data.policy == MergeConflictPolicy::ABORT) {
						throw ConstraintException(
						    "Cannot merge scenario '%s': the base changed underneath it (e.g. key %s of table "
						    "'%s'). Rerun with on_conflict := 'ours' (scenario wins) or 'theirs' (base wins)",
						    dc::Str(bind_data.name), display_key_of(row), logical_name);
					}
					if (bind_data.policy == MergeConflictPolicy::THEIRS) {
						continue; // base wins: drop the delta row
					}
					// OURS: apply anyway - I over an existing row replaces it;
					// U of a vanished row re-inserts it
				}
				switch (row.op) {
				case 'I':
					if (in_base) {
						base_rows_to_delete.push_back(base_hit->second);
					}
					append_rows.push_back(row_idx);
					rows_applied++;
					break;
				case 'U':
					if (in_base && can_update_in_place(base_payloads[key], row.payload)) {
						// same key, unchanged indexed columns: update the row in
						// place, so rows referencing it by FOREIGN KEY stay valid
						// (a delete would be refused while they exist)
						update_rows.emplace_back(base_hit->second, row_idx);
					} else {
						if (in_base) {
							base_rows_to_delete.push_back(base_hit->second);
						}
						append_rows.push_back(row_idx);
					}
					rows_applied++;
					break;
				case 'D':
					if (in_base) {
						base_rows_to_delete.push_back(base_hit->second);
						rows_applied++;
					}
					break;
				default:
					throw InternalException("anofox_scenario: unknown delta op");
				}
			}
			conflicts_resolved += table_conflicts;

			auto binder = Binder::CreateBinder(context);
			auto base_constraints = binder->BindConstraints(base_duck);
			auto &base_storage = base_duck.GetStorage();
			auto &transaction = DuckTransaction::Get(context, base_duck.catalog);

			// every deleted base row - replaced or plainly deleted - so the
			// appends may reuse its UNIQUE values (before deleting: the
			// registration fetches the old values)
			if (!append_rows.empty()) {
				RegisterDeletedBaseRows(context, base_duck, base_constraints, base_rows_to_delete);
			}

			// deletes
			if (!base_rows_to_delete.empty()) {
				auto delete_state = base_storage.InitializeDelete(base_duck, context, base_constraints);
				idx_t offset = 0;
				while (offset < base_rows_to_delete.size()) {
					idx_t batch = MinValue<idx_t>(base_rows_to_delete.size() - offset, STANDARD_VECTOR_SIZE);
					Vector row_ids(LogicalType::ROW_TYPE);
					for (idx_t i = 0; i < batch; i++) {
						row_ids.SetValue(i, Value::BIGINT(base_rows_to_delete[offset + i]));
					}
					dc::SetVectorSize(row_ids, batch);
					scenario_compat::TableDelete(base_storage, *delete_state, context, base_duck, row_ids, batch);
					offset += batch;
				}
			}

			// in-place updates of the non-indexed columns
			if (!update_rows.empty() && !in_place_columns.empty()) {
				vector<LogicalType> update_types;
				for (auto &col : in_place_columns) {
					update_types.push_back(base_entry->GetColumns().GetColumn(PhysicalIndex(col.index)).Type());
				}
				auto update_state = base_storage.InitializeUpdate(base_duck, context, base_constraints);
				idx_t offset = 0;
				while (offset < update_rows.size()) {
					idx_t batch = MinValue<idx_t>(update_rows.size() - offset, STANDARD_VECTOR_SIZE);
					Vector row_ids(LogicalType::ROW_TYPE);
					DataChunk update_chunk;
					update_chunk.Initialize(Allocator::Get(context), update_types);
					for (idx_t i = 0; i < batch; i++) {
						auto &update = update_rows[offset + i];
						row_ids.SetValue(i, Value::BIGINT(update.first));
						auto &payload = rows[update.second].payload;
						for (idx_t c = 0; c < in_place_columns.size(); c++) {
							update_chunk.data[c].SetValue(i, payload[in_place_columns[c].index]);
						}
					}
					update_chunk.SetChildCardinality(batch);
					dc::SetVectorSize(row_ids, batch);
					scenario_compat::TableUpdate(base_storage, *update_state, context, base_duck, row_ids,
					                             in_place_columns, update_chunk);
					offset += batch;
				}
			}

			// appends (for self-referencing FKs, order parents before children
			// and flush each depth level separately so local indexes see parents)
			if (!append_rows.empty()) {
				auto serialize_cols = [&](const vector<Value> &payload, const vector<idx_t> &cols) {
					string out;
					bool has_null = false;
					for (auto col : cols) {
						if (payload[col].IsNull()) {
							has_null = true;
							break;
						}
						auto str = payload[col].ToString();
						out += to_string(str.size()) + ":" + str;
					}
					return has_null ? string() : out;
				};
				struct SelfFk {
					vector<idx_t> fk_cols;
					vector<idx_t> pk_cols;
				};
				vector<SelfFk> self_fks;
				for (auto &constraint : base_entry->GetConstraints()) {
					if (constraint->type != ConstraintType::FOREIGN_KEY) {
						continue;
					}
					auto &fk = constraint->Cast<ForeignKeyConstraint>();
					if (fk.info.type != ForeignKeyType::FK_TYPE_SELF_REFERENCE_TABLE &&
					    fk.info.type != ForeignKeyType::FK_TYPE_FOREIGN_KEY_TABLE) {
						continue;
					}
					string fk_schema = dc::Str(fk.info.schema);
					if (fk_schema.empty()) {
						fk_schema = schema_name;
					}
					if (!StringUtil::CIEquals(dc::Str(fk.info.table), table_name) ||
					    !StringUtil::CIEquals(fk_schema, schema_name)) {
						continue;
					}
					if (fk.fk_columns.size() != fk.pk_columns.size() || fk.fk_columns.empty()) {
						continue;
					}
					SelfFk sfk;
					for (auto &name : fk.fk_columns) {
						sfk.fk_cols.push_back(base_entry->GetColumn(name).Physical().index);
					}
					for (auto &name : fk.pk_columns) {
						sfk.pk_cols.push_back(base_entry->GetColumn(name).Physical().index);
					}
					self_fks.push_back(std::move(sfk));
				}

				vector<vector<idx_t>> append_batches;
				if (self_fks.empty() || append_rows.size() == 1) {
					append_batches.push_back(append_rows);
				} else {
					unordered_set<string> pending_pks;
					for (auto row_idx : append_rows) {
						for (auto &sfk : self_fks) {
							auto pk_s = serialize_cols(rows[row_idx].payload, sfk.pk_cols);
							if (!pk_s.empty()) {
								pending_pks.insert(pk_s);
							}
						}
					}
					vector<idx_t> remaining = append_rows;
					while (!remaining.empty()) {
						vector<idx_t> level;
						vector<idx_t> next_remaining;
						for (auto row_idx : remaining) {
							bool blocked = false;
							for (auto &sfk : self_fks) {
								auto fk_s = serialize_cols(rows[row_idx].payload, sfk.fk_cols);
								if (fk_s.empty()) {
									continue;
								}
								auto pk_s = serialize_cols(rows[row_idx].payload, sfk.pk_cols);
								if (fk_s != pk_s && pending_pks.count(fk_s) > 0) {
									blocked = true;
									break;
								}
							}
							if (blocked) {
								next_remaining.push_back(row_idx);
							} else {
								level.push_back(row_idx);
							}
						}
						if (level.empty()) {
							// cycle: append remainder together
							append_batches.push_back(std::move(next_remaining));
							break;
						}
						for (auto row_idx : level) {
							for (auto &sfk : self_fks) {
								pending_pks.erase(serialize_cols(rows[row_idx].payload, sfk.pk_cols));
							}
						}
						append_batches.push_back(std::move(level));
						remaining = std::move(next_remaining);
					}
				}

				DataChunk append_chunk;
				append_chunk.Initialize(Allocator::Get(context), base_storage.GetTypes());
				for (auto &batch_rows : append_batches) {
					idx_t count = 0;
					auto flush = [&]() {
						if (count == 0) {
							return;
						}
						append_chunk.SetChildCardinality(count);
						base_storage.LocalAppend(base_duck, context, append_chunk, base_constraints);
						append_chunk.Reset();
						count = 0;
					};
					for (auto row_idx : batch_rows) {
						auto &row = rows[row_idx];
						for (idx_t col = 0; col < row.payload.size(); col++) {
							append_chunk.data[col].SetValue(count, row.payload[col]);
						}
						if (++count == STANDARD_VECTOR_SIZE) {
							flush();
						}
					}
					flush();
				}
			}
			if (!append_rows.empty() || !base_rows_to_delete.empty() || !update_rows.empty()) {
				tables_changed++;
			}
		} else {
			// keyless bag: aggregate net multiplicity per value, delete that
			// many matching base rows for negative nets, append for positive
			struct BagNet {
				int64_t net = 0;
				const vector<Value> *payload = nullptr;
				vector<row_t> base_rows; // negative nets: every matching base copy
				idx_t snap = 0;          // materialized: copies in the creation snapshot
				idx_t add = 0;           // copies to append
			};
			unordered_map<string, BagNet> nets;
			for (auto &row : rows) {
				auto &net = nets[BagValueKey(row.payload)];
				net.net += (row.op == 'I') ? row.count : -row.count;
				if (!net.payload) {
					net.payload = &row.payload;
				}
			}
			bool any_negative = false;
			for (auto &net_pair : nets) {
				any_negative = any_negative || net_pair.second.net < 0;
			}
			auto column_count = base_entry->GetColumns().PhysicalColumnCount();
			if (any_negative) {
				// negative nets: collect the base copies of each deleted value
				vector<StorageIndex> base_cols;
				vector<LogicalType> base_scan_types;
				base_cols.emplace_back(COLUMN_IDENTIFIER_ROW_ID);
				base_scan_types.push_back(LogicalType::ROW_TYPE);
				vector<idx_t> value_positions;
				for (idx_t col = 0; col < column_count; col++) {
					value_positions.push_back(base_cols.size());
					base_cols.emplace_back(col);
					base_scan_types.push_back(base_entry->GetColumns().GetColumn(PhysicalIndex(col)).Type());
				}
				ScenarioDelta::ScanTableRows(context, base_duck, std::move(base_cols), base_scan_types,
				                             [&](DataChunk &chunk, idx_t row) {
					                             auto key = ScenarioDelta::MakeKey(chunk, row, value_positions);
					                             auto net = nets.find(key);
					                             if (net != nets.end() && net->second.net < 0) {
						                             net->second.base_rows.push_back(
						                                 chunk.GetValue(0, row).GetValue<row_t>());
					                             }
					                             return true;
				                             });
				// materialized: the creation snapshot's copy counts (3-way drift)
				if (is_materialized) {
					auto mat_entry = ScenarioDelta::TryGetMatTable(context, host, entry->scenario_id, logical_name);
					if (mat_entry) {
						vector<StorageIndex> mat_cols;
						vector<LogicalType> mat_types;
						vector<idx_t> mat_positions;
						for (idx_t col = 0; col < column_count; col++) {
							mat_positions.push_back(col);
							mat_cols.emplace_back(col);
							mat_types.push_back(base_entry->GetColumns().GetColumn(PhysicalIndex(col)).Type());
						}
						ScenarioDelta::ScanTableRows(context, *mat_entry, std::move(mat_cols), mat_types,
						                             [&](DataChunk &chunk, idx_t row) {
							                             auto key = ScenarioDelta::MakeKey(chunk, row, mat_positions);
							                             auto net = nets.find(key);
							                             if (net != nets.end() && net->second.net < 0) {
								                             net->second.snap++;
							                             }
							                             return true;
						                             });
					}
				}
			}
			// per value: clean deletes apply the net; a drifted value conflicts -
			// 'theirs' keeps the base copies, 'ours' sets the base to the
			// scenario's count. Materialized: the base count differs from the
			// snapshot's. Delta scenarios have no snapshot, only its lower bound
			// (the scenario saw at least the copies it deletes): the base holds
			// fewer copies than the delete removes. 'ours' then targets the
			// smallest consistent snapshot (count 0): it deletes the copies
			// still there and re-adds none.
			vector<row_t> base_rows_to_delete;
			for (auto &net_pair : nets) {
				auto &net = net_pair.second;
				if (net.net >= 0) {
					net.add = NumericCast<idx_t>(net.net);
					continue;
				}
				idx_t now = net.base_rows.size();
				idx_t del = MinValue<idx_t>(NumericCast<idx_t>(-net.net), now);
				bool drifted = is_materialized ? now != net.snap : now < NumericCast<idx_t>(-net.net);
				if (drifted) {
					conflicts_resolved++;
					if (bind_data.policy == MergeConflictPolicy::ABORT) {
						string rendered;
						for (auto &value : *net.payload) {
							rendered += (rendered.empty() ? "" : ", ") + value.ToString();
						}
						throw ConstraintException(
						    "Cannot merge scenario '%s': the base changed underneath it (e.g. the copies of row (%s) "
						    "of keyless table '%s'). Rerun with on_conflict := 'ours' (scenario wins) or 'theirs' "
						    "(base wins)",
						    dc::Str(bind_data.name), rendered, logical_name);
					}
					if (bind_data.policy == MergeConflictPolicy::THEIRS) {
						del = 0;
					} else if (is_materialized) {
						auto target_signed = static_cast<int64_t>(net.snap) + net.net;
						idx_t target = target_signed > 0 ? NumericCast<idx_t>(target_signed) : 0;
						del = now > target ? now - target : 0;
						net.add = target > now ? target - now : 0;
					}
				}
				for (idx_t i = 0; i < del; i++) {
					base_rows_to_delete.push_back(net.base_rows[i]);
				}
			}
			auto binder = Binder::CreateBinder(context);
			auto base_constraints = binder->BindConstraints(base_duck);
			if (!base_rows_to_delete.empty()) {
				auto &base_storage = base_duck.GetStorage();
				// the appends below may reuse the deleted rows' UNIQUE values
				RegisterDeletedBaseRows(context, base_duck, base_constraints, base_rows_to_delete);
				auto delete_state = base_storage.InitializeDelete(base_duck, context, base_constraints);
				idx_t offset = 0;
				while (offset < base_rows_to_delete.size()) {
					idx_t batch = MinValue<idx_t>(base_rows_to_delete.size() - offset, STANDARD_VECTOR_SIZE);
					Vector row_ids(LogicalType::ROW_TYPE);
					for (idx_t i = 0; i < batch; i++) {
						row_ids.SetValue(i, Value::BIGINT(base_rows_to_delete[offset + i]));
					}
					dc::SetVectorSize(row_ids, batch);
					scenario_compat::TableDelete(base_storage, *delete_state, context, base_duck, row_ids, batch);
					offset += batch;
				}
				rows_applied += base_rows_to_delete.size();
			}
			// positive nets: append that many copies
			DataChunk append_chunk;
			append_chunk.Initialize(Allocator::Get(context), base_duck.GetStorage().GetTypes());
			idx_t count = 0;
			auto flush_appends = [&]() {
				if (count == 0) {
					return;
				}
				append_chunk.SetChildCardinality(count);
				base_duck.GetStorage().LocalAppend(base_duck, context, append_chunk, base_constraints);
				append_chunk.Reset();
				count = 0;
			};
			idx_t inserted = 0;
			for (auto &net_pair : nets) {
				for (idx_t n = 0; n < net_pair.second.add; n++) {
					auto &payload = *net_pair.second.payload;
					for (idx_t col = 0; col < payload.size(); col++) {
						append_chunk.data[col].SetValue(count, payload[col]);
					}
					inserted++;
					if (++count == STANDARD_VECTOR_SIZE) {
						flush_appends();
					}
				}
			}
			flush_appends();
			rows_applied += inserted;
			if (inserted + base_rows_to_delete.size() > 0) {
				tables_changed++;
			}
		}

		// empty the delta (the scenario has been absorbed)
		vector<row_t> delta_row_ids;
		for (auto &row : rows) {
			delta_row_ids.push_back(row.delta_row_id);
		}
		auto binder = Binder::CreateBinder(context);
		auto delta_constraints = binder->BindConstraints(delta_table);
		auto delete_state = delta_table.GetStorage().InitializeDelete(delta_table, context, delta_constraints);
		idx_t offset = 0;
		while (offset < delta_row_ids.size()) {
			idx_t batch = MinValue<idx_t>(delta_row_ids.size() - offset, STANDARD_VECTOR_SIZE);
			Vector row_ids(LogicalType::ROW_TYPE);
			for (idx_t i = 0; i < batch; i++) {
				row_ids.SetValue(i, Value::BIGINT(delta_row_ids[offset + i]));
			}
			dc::SetVectorSize(row_ids, batch);
			scenario_compat::TableDelete(delta_table.GetStorage(), *delete_state, context, delta_table, row_ids, batch);
			offset += batch;
		}
	}
	// the pre-images belonged to the absorbed delta rows
	for (auto &pre_name : ListPreTables(context, host, entry->scenario_id)) {
		auto pre_table = dc::GetEntry<TableCatalogEntry>(host, context, ScenarioRegistry::SCHEMA_NAME, pre_name,
		                                                 OnEntryNotFound::RETURN_NULL);
		if (pre_table) {
			DeleteAllRows(context, pre_table->Cast<DuckTableEntry>());
		}
	}

	// macros: CREATE OR REPLACE / DROP in the host, in this transaction. The
	// scenario keeps its overlay rows: a merged scenario is the frozen record
	// of the definitions it approved (and stays callable as that version)
	for (auto &action : macro_actions) {
		if (action.conflict) {
			conflicts_resolved++;
			if (bind_data.policy == MergeConflictPolicy::THEIRS) {
				continue;
			}
		}
		ScenarioMacros::Apply(context, host, action);
		macros_changed++;
	}

	ScenarioRegistry::MarkMerged(context, host, entry->scenario_id);
	// the pinned version: the base right after this merge (every table and
	// macro), frozen, in the merge's transaction
	create_snapshot();
	emit_counts(tables_changed, rows_applied, conflicts_resolved);
}

} // namespace

void ScenarioMergeBack::RegisterFunctions(ExtensionLoader &loader) {
	// Descriptions come from the function table in README.md.
	TableFunction preview("scenario_merge_preview", {LogicalType::VARCHAR}, nullptr);
	dc::NameParameters(preview, {"scenario"});
	preview.bind_replace = MergePreviewBindReplace;
	{
		CreateTableFunctionInfo info(std::move(preview));
		FunctionDescription desc;
		desc.description =
		    "Show the actions a merge would take as (table_name, key, action, conflict). Streaming, with "
		    "no side effects.";
		desc.examples = {"SELECT * FROM scenario_merge_preview('price_increase');"};
		desc.parameter_names = {"scenario"};
		desc.categories = {"scenario"};
		info.descriptions.push_back(std::move(desc));
		loader.RegisterFunction(std::move(info));
	}

	TableFunction merge("scenario_merge", {LogicalType::VARCHAR}, DATAZOO_GUARD(ANOFOX_SCENARIO_BANNER, MergeExecute),
	                      DATAZOO_GUARD(ANOFOX_SCENARIO_BANNER, MergeBind), MergeInit);
	dc::NameParameters(merge, {"scenario"});
	dc::AddNamedParameter(merge, "on_conflict", LogicalType::VARCHAR);
	dc::AddNamedParameter(merge, "snapshot", LogicalType::VARCHAR);
	dc::AddNamedParameter(merge, "snapshot_schema", LogicalType::VARCHAR);
	{
		CreateTableFunctionInfo info(std::move(merge));
		FunctionDescription desc;
		desc.description = "Apply a scenario's changes back to its base tables.";
		desc.examples = {"SELECT * FROM scenario_merge('price_increase', on_conflict := 'abort');"};
		// The named parameter has to be listed too: a non-empty parameter_names replaces
		// the whole rendered list, so naming only the positional argument would turn
		// on_conflict into "col1".
		desc.parameter_names = {"scenario", "on_conflict", "snapshot", "snapshot_schema"};
		desc.categories = {"scenario"};
		info.descriptions.push_back(std::move(desc));
		loader.RegisterFunction(std::move(info));
	}
}

} // namespace duckdb
