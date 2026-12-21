//===----------------------------------------------------------------------===//
// Transparent UPDATE/DELETE on scenario tables. Row identity is the base PK
// (virtual columns __scenario_origin + __scenario_key_<k>); the op-transition
// matrix is applied against the delta key map:
//
//   | delta state for PK | UPDATE arrives              | DELETE arrives      |
//   | none (base row)    | append ('U', full new row)  | append ('D', keys)  |
//   | 'I'                | rewrite payload, stays 'I'  | remove the row      |
//   | 'U'                | rewrite payload, stays 'U'  | convert to 'D'      |
//   | 'D'                | unreachable (suppressed)    | unreachable         |
//===----------------------------------------------------------------------===//

#include "catalog/scenario_catalog.hpp"
#include "catalog/scenario_delta.hpp"
#include "catalog/scenario_registry.hpp"
#include "catalog/scenario_dml.hpp"

#include "duckdb/main/attached_database.hpp"
#include "duckdb/catalog/catalog_entry/duck_table_entry.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/common/value_operations/value_operations.hpp"
#include "duckdb/planner/constraints/bound_unique_constraint.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/operator/logical_delete.hpp"
#include "duckdb/planner/operator/logical_update.hpp"
#include "duckdb/storage/data_table.hpp"
#include "duckdb/storage/table/delete_state.hpp"
#include "duckdb/storage/table/scan_state.hpp"
#include "duckdb/storage/table/update_state.hpp"
#include "duckdb/transaction/duck_transaction.hpp"

namespace duckdb {

//===----------------------------------------------------------------------===//
// Double-touch detection
//===----------------------------------------------------------------------===//

void ScenarioTouchedRows::ThrowDoubleTouch(const char *verb) {
	throw InvalidInputException(
	    "Scenario %s modified the same row twice within one statement - this is not supported (v1)", verb);
}

bool ScenarioTouchedRows::TouchKey(const string &key, bool is_delete, const char *verb) {
	auto inserted = keys.emplace(key, is_delete);
	if (inserted.second) {
		return true;
	}
	if (is_delete && inserted.first->second) {
		return false; // already deleted by this statement: deleting it again is a no-op
	}
	ThrowDoubleTouch(verb);
}

bool ScenarioTouchedRows::TouchRowno(const Value &rowno_value, bool is_delete, const char *verb) {
	// Keyless tables: identical copies share their whole-row identity, so a
	// join emitting one copy twice is only detectable by its row number
	if (rowno_value.IsNull()) {
		throw InternalException("anofox_scenario: keyless DML row without __scenario_rowno");
	}
	auto rowno = rowno_value.GetValue<int64_t>();
	if (rowno < 0) {
		throw InternalException("anofox_scenario: negative __scenario_rowno");
	}
	auto slot = NumericCast<idx_t>(rowno);
	if (slot >= rowno_touched.size()) {
		auto new_size = MaxValue<idx_t>(slot + 1, rowno_touched.size() * 2);
		rowno_touched.resize(new_size, false);
		rowno_deleted.resize(new_size, false);
	}
	if (!rowno_touched[slot]) {
		rowno_touched[slot] = true;
		rowno_deleted[slot] = is_delete;
		return true;
	}
	if (is_delete && rowno_deleted[slot]) {
		return false;
	}
	ThrowDoubleTouch(verb);
}

bool ScenarioChildCanRepeatRows(const PhysicalOperator &child) {
	switch (child.type) {
	case PhysicalOperatorType::TABLE_SCAN:
	case PhysicalOperatorType::FILTER:
	case PhysicalOperatorType::PROJECTION:
		break;
	default:
		// joins, but also anything unexpected: track conservatively
		return true;
	}
	for (auto &grandchild : child.children) {
		if (ScenarioChildCanRepeatRows(grandchild.get())) {
			return true;
		}
	}
	return false;
}

namespace {

//===----------------------------------------------------------------------===//
// Shared sink state
//===----------------------------------------------------------------------===//

class ScenarioDMLGlobalState : public GlobalSinkState {
public:
	optional_ptr<DuckTableEntry> delta_table;
	vector<unique_ptr<BoundConstraint>> delta_constraints;
	//! Keyless bag deltas: position of the trailing _count column
	optional_idx delta_count_column;
	ScenarioDeltaKeyMap delta_keys;
	vector<idx_t> pk_columns;
	//! Rows already written by this statement (double-touch detection); MERGE
	//! INTO shares one set across its action sinks instead. Only consulted
	//! when the child can repeat a row (or an UPDATE can move a key).
	ScenarioTouchedRows touched;
	//! Base-side PK (PK-moving updates claim a new key) and secondary UNIQUE
	//! verification
	ScenarioBaseUniqueProbe base_probe;
	//! Logical column sets of the base's secondary UNIQUE constraints: only
	//! rows whose unique values CHANGED are probed (cheap fast path)
	vector<vector<idx_t>> secondary_unique_sets;
	//! RETURNING: collected result rows
	unique_ptr<ColumnDataCollection> return_collection;
	idx_t affected_count = 0;
	//! Buffer for delta appends, in delta layout
	DataChunk delta_chunk;
	//! Pre-image table (#53): base rows as of the scenario's first touch of
	//! their key; null when the table keeps none (see KeepsPreImages)
	optional_ptr<DuckTableEntry> pre_table;
	vector<unique_ptr<BoundConstraint>> pre_constraints;

	//! Record the pre-images of base rows this statement touches for the first
	//! time (rows with __scenario_origin = 0: the key is not in the delta
	//! yet, so no pre-image exists for it either). Appended in the caller's
	//! transaction, next to the delta rows.
	void RecordPreImages(ClientContext &client, ScenarioTableEntry &entry, const vector<row_t> &base_row_ids) {
		if (!pre_table || base_row_ids.empty()) {
			return;
		}
		auto rows = FetchBaseRows(client, entry, base_row_ids);
		auto &storage = pre_table->GetStorage();
		DataChunk pre_chunk;
		pre_chunk.Initialize(Allocator::Get(client), storage.GetTypes());
		idx_t offset = 0;
		while (offset < rows.size()) {
			pre_chunk.Reset();
			idx_t batch = MinValue<idx_t>(rows.size() - offset, STANDARD_VECTOR_SIZE);
			for (idx_t i = 0; i < batch; i++) {
				auto &row = rows[offset + i];
				for (idx_t col = 0; col < row.size(); col++) {
					pre_chunk.data[col].SetValue(i, row[col]);
				}
			}
			pre_chunk.SetChildCardinality(batch);
			storage.LocalAppend(*pre_table, client, pre_chunk, pre_constraints);
			offset += batch;
		}
	}

	void LazyInit(ClientContext &client, ScenarioTableEntry &entry) {
		if (delta_table) {
			return;
		}
		// the first chunk: created by the table's first write (#34)
		auto delta_ptr = &entry.GetScenarioCatalog().GetOrCreateWriteDelta(client, entry);
		delta_table = delta_ptr;
		auto binder = Binder::CreateBinder(client);
		delta_constraints = binder->BindConstraints(*delta_ptr);
		// Base probes = unique collisions only: NOT NULL/CHECK are evaluated
		// by the sink itself, and FKs are enforced at merge-back (a referenced
		// parent row may exist only in the scenario)
		base_probe.Initialize(entry, entry.key_columns);
		if (entry.base_entry.IsDuckTable()) {
			for (auto &constraint : binder->BindConstraints(entry.base_entry.Cast<DuckTableEntry>())) {
				if (constraint->type != ConstraintType::UNIQUE) {
					continue;
				}
				auto &bound_unique = constraint->Cast<BoundUniqueConstraint>();
				if (bound_unique.is_primary_key) {
					continue;
				}
				vector<idx_t> unique_set;
				for (auto &key : bound_unique.keys) {
					unique_set.push_back(key.index);
				}
				secondary_unique_sets.push_back(std::move(unique_set));
			}
		}
		pk_columns = entry.key_columns;
		if (!pk_columns.empty()) {
			delta_keys.Initialize(client, *delta_ptr, pk_columns);
		}
		delta_count_column = ScenarioDelta::CountColumnIndex(*delta_ptr);
		delta_chunk.Initialize(Allocator::Get(client), delta_ptr->GetStorage().GetTypes());
		auto &scenario_catalog = entry.GetScenarioCatalog();
		if (scenario_catalog.KeepsPreImages(entry)) {
			// absent for a delta written before pre-images existed: that
			// table keeps the overlay conflict model
			pre_table = ScenarioDelta::TryGetPreTable(client, scenario_catalog.GetHostCatalog(client),
			                                          scenario_catalog.scenario_id, ScenarioDelta::LogicalName(entry));
			if (pre_table) {
				pre_constraints = binder->BindConstraints(*pre_table);
			}
		}
	}

	//! Verify rows (full table layout) against the base's PRIMARY KEY
	void VerifyAgainstBase(ClientContext &client, ScenarioTableEntry &entry, DataChunk &full_chunk,
	                       SelectionVector &sel, idx_t count) {
		if (count == 0) {
			return;
		}
		DataChunk verify_chunk;
		verify_chunk.Initialize(Allocator::Get(client), entry.GetTypes());
		verify_chunk.Reference(full_chunk);
		verify_chunk.Slice(sel, count);
		try {
			base_probe.ProbePrimaryKey(client, verify_chunk);
		} catch (std::exception &ex) {
			if (!scenario_compat::IsException(ex, ExceptionType::CONSTRAINT)) {
				throw;
			}
			throw ConstraintException(
			    "Duplicate key violates primary key constraint on scenario table \"%s\": the key exists in the "
			    "base table",
			    dc::Str(entry.name));
		}
	}

	ScenarioTouchedRows &Touched(optional_ptr<ScenarioTouchedRows> shared) {
		return shared ? *shared : touched;
	}

	//! Fetch full base rows by rowid (old values for changed-unique checks)
	vector<vector<Value>> FetchBaseRows(ClientContext &client, ScenarioTableEntry &entry,
	                                    const vector<row_t> &row_ids) {
		vector<vector<Value>> result;
		if (row_ids.empty()) {
			return result;
		}
		auto column_count = entry.GetColumns().PhysicalColumnCount();
		auto &base_duck = entry.base_entry.Cast<DuckTableEntry>();
		auto &storage = base_duck.GetStorage();
		auto &transaction = DuckTransaction::Get(client, base_duck.catalog);
		vector<StorageIndex> fetch_columns;
		vector<LogicalType> fetch_types;
		for (idx_t col = 0; col < column_count; col++) {
			fetch_columns.emplace_back(col);
			fetch_types.push_back(entry.GetColumns().GetColumn(PhysicalIndex(col)).Type());
		}
		idx_t offset = 0;
		while (offset < row_ids.size()) {
			idx_t batch = MinValue<idx_t>(row_ids.size() - offset, STANDARD_VECTOR_SIZE);
			DataChunk fetched;
			fetched.Initialize(Allocator::Get(client), fetch_types);
			Vector fetch_rowids(LogicalType::ROW_TYPE, batch);
			for (idx_t i = 0; i < batch; i++) {
				fetch_rowids.SetValue(i, Value::BIGINT(row_ids[offset + i]));
			}
			ColumnFetchState fetch_state;
			dc::SetVectorSize(fetch_rowids, batch);
			storage.Fetch(transaction, fetched, fetch_columns, fetch_rowids, batch, fetch_state);
			for (idx_t i = 0; i < batch; i++) {
				vector<Value> row_values;
				for (idx_t col = 0; col < column_count; col++) {
					row_values.push_back(fetched.GetValue(col, i));
				}
				result.push_back(std::move(row_values));
			}
			offset += batch;
		}
		return result;
	}

	//! Fetch the full payload of delta rows by rowid (before deleting them),
	//! so the delete-index registration covers every unique index - not just
	//! the PK (secondary UNIQUE columns must be freed for replacement rows)
	vector<vector<Value>> FetchDeltaRows(ClientContext &client, ScenarioTableEntry &entry,
	                                     const vector<row_t> &row_ids) {
		vector<vector<Value>> result;
		if (row_ids.empty()) {
			return result;
		}
		auto column_count = entry.GetColumns().PhysicalColumnCount();
		auto &storage = delta_table->GetStorage();
		auto &transaction = DuckTransaction::Get(client, delta_table->catalog);
		vector<StorageIndex> fetch_columns;
		vector<LogicalType> fetch_types;
		for (idx_t col = 0; col < column_count; col++) {
			fetch_columns.emplace_back(ScenarioDelta::PAYLOAD_START + col);
			fetch_types.push_back(entry.GetColumns().GetColumn(PhysicalIndex(col)).Type());
		}
		idx_t offset = 0;
		while (offset < row_ids.size()) {
			idx_t batch = MinValue<idx_t>(row_ids.size() - offset, STANDARD_VECTOR_SIZE);
			DataChunk fetched;
			fetched.Initialize(Allocator::Get(client), fetch_types);
			Vector fetch_rowids(LogicalType::ROW_TYPE, batch);
			for (idx_t i = 0; i < batch; i++) {
				fetch_rowids.SetValue(i, Value::BIGINT(row_ids[offset + i]));
			}
			ColumnFetchState fetch_state;
			dc::SetVectorSize(fetch_rowids, batch);
			storage.Fetch(transaction, fetched, fetch_columns, fetch_rowids, batch, fetch_state);
			for (idx_t i = 0; i < batch; i++) {
				vector<Value> row_values;
				for (idx_t col = 0; col < column_count; col++) {
					row_values.push_back(fetched.GetValue(col, i));
				}
				result.push_back(std::move(row_values));
			}
			offset += batch;
		}
		return result;
	}

	//! Append rows to the delta in one batch; rows given as (op, values).
	//! deleted_row_ids/deleted_rows register same-statement deletions (op
	//! transitions) so the delta unique indexes accept the replacement rows.
	void FlushAppends(ClientContext &client, ScenarioTableEntry &entry, const vector<char> &ops,
	                  const vector<vector<Value>> &rows, const vector<row_t> &deleted_row_ids = {},
	                  const vector<vector<Value>> &deleted_rows = {}) {
		if (rows.empty()) {
			return;
		}
		auto now = Timestamp::GetCurrentTimestamp();
		optional_ptr<DataChunk> deleted_chunk_ptr;
		DataChunk deleted_chunk;
		if (!deleted_row_ids.empty()) {
			auto delta_types = delta_table->GetStorage().GetTypes();
			deleted_chunk.Initialize(Allocator::Get(client), delta_types);
			for (idx_t i = 0; i < deleted_rows.size(); i++) {
				// every column must hold a value, not just the payload
				for (idx_t col = 0; col < delta_types.size(); col++) {
					deleted_chunk.data[col].SetValue(i, Value(delta_types[col]));
				}
				for (idx_t col = 0; col < deleted_rows[i].size(); col++) {
					deleted_chunk.data[ScenarioDelta::PAYLOAD_START + col].SetValue(i, deleted_rows[i][col]);
				}
			}
			deleted_chunk.SetChildCardinality(deleted_rows.size());
			deleted_chunk_ptr = &deleted_chunk;
		}
		idx_t offset = 0;
		while (offset < rows.size()) {
			delta_chunk.Reset();
			idx_t batch = MinValue<idx_t>(rows.size() - offset, STANDARD_VECTOR_SIZE);
			for (idx_t i = 0; i < batch; i++) {
				auto &row = rows[offset + i];
				delta_chunk.data[ScenarioDelta::OP_COL].SetValue(i, Value(string(1, ops[offset + i])));
				delta_chunk.data[ScenarioDelta::TS_COL].SetValue(i, Value::TIMESTAMP(now));
				for (idx_t col = 0; col < row.size(); col++) {
					delta_chunk.data[ScenarioDelta::PAYLOAD_START + col].SetValue(i, row[col]);
				}
				if (delta_count_column.IsValid()) {
					delta_chunk.data[delta_count_column.GetIndex()].SetValue(i, Value::BIGINT(1));
				}
			}
			delta_chunk.SetChildCardinality(batch);
			ScenarioDeltaAppendChunk(client, *delta_table, delta_constraints, delta_chunk,
			                         offset == 0 ? deleted_row_ids : vector<row_t>(), deleted_chunk_ptr);
			offset += batch;
		}
	}

	//! Delete delta rows by rowid in one batch
	void FlushDeletes(ClientContext &client, const vector<row_t> &row_ids_to_delete) {
		if (row_ids_to_delete.empty()) {
			return;
		}
		auto &storage = delta_table->GetStorage();
		auto delete_state = storage.InitializeDelete(*delta_table, client, delta_constraints);
		idx_t offset = 0;
		while (offset < row_ids_to_delete.size()) {
			idx_t batch = MinValue<idx_t>(row_ids_to_delete.size() - offset, STANDARD_VECTOR_SIZE);
			Vector row_ids(LogicalType::ROW_TYPE);
			for (idx_t i = 0; i < batch; i++) {
				row_ids.SetValue(i, Value::BIGINT(row_ids_to_delete[offset + i]));
			}
			dc::SetVectorSize(row_ids, batch);
			scenario_compat::TableDelete(storage, *delete_state, client, *delta_table, row_ids, batch);
			offset += batch;
		}
	}
};

//===----------------------------------------------------------------------===//
// PhysicalScenarioUpdate
//===----------------------------------------------------------------------===//

SourceResultType ScenarioDMLGetData(const ScenarioDMLGlobalState &gstate, bool return_chunk, DataChunk &chunk,
                                    OperatorSourceInput &input) {
	auto &source = input.global_state.Cast<ScenarioDMLSourceState>();
	if (return_chunk) {
		if (!gstate.return_collection) {
			return SourceResultType::FINISHED;
		}
		if (!source.initialized) {
			gstate.return_collection->InitializeScan(source.scan_state);
			source.initialized = true;
		}
		gstate.return_collection->Scan(source.scan_state, chunk);
		return chunk.size() == 0 ? SourceResultType::FINISHED : SourceResultType::HAVE_MORE_OUTPUT;
	}
	if (source.count_emitted) {
		return SourceResultType::FINISHED;
	}
	source.count_emitted = true;
	chunk.data[0].SetValue(0, Value::BIGINT(NumericCast<int64_t>(gstate.affected_count)));
	chunk.SetChildCardinality(1);
	return SourceResultType::FINISHED;
}

class PhysicalScenarioUpdate : public PhysicalOperator {
public:
	PhysicalScenarioUpdate(PhysicalPlan &physical_plan, vector<LogicalType> types, ScenarioTableEntry &entry,
	                       vector<PhysicalIndex> columns, vector<unique_ptr<Expression>> expressions,
	                       vector<unique_ptr<Expression>> bound_defaults,
	                       vector<unique_ptr<BoundConstraint>> bound_constraints, idx_t estimated_cardinality,
	                       bool return_chunk, optional_idx explicit_row_id_start,
	                       shared_ptr<ScenarioTouchedRows> shared_touched, bool track_touches, const char *operation)
	    : PhysicalOperator(physical_plan, PhysicalOperatorType::EXTENSION, std::move(types), estimated_cardinality),
	      entry(entry), columns(std::move(columns)), expressions(std::move(expressions)),
	      bound_defaults(std::move(bound_defaults)), bound_constraints(std::move(bound_constraints)),
	      return_chunk(return_chunk), explicit_row_id_start(explicit_row_id_start),
	      shared_touched(std::move(shared_touched)), track_touches(track_touches || this->shared_touched),
	      operation(operation) {
	}

	ScenarioTableEntry &entry;
	vector<PhysicalIndex> columns;
	vector<unique_ptr<Expression>> expressions;
	vector<unique_ptr<Expression>> bound_defaults;
	vector<unique_ptr<BoundConstraint>> bound_constraints;
	bool return_chunk;
	//! Position of the row-id columns in the child chunk. For plain UPDATE
	//! they trail the projection; MERGE INTO supplies op.row_id_start.
	optional_idx explicit_row_id_start;
	//! MERGE INTO: rows touched by any of its actions
	shared_ptr<ScenarioTouchedRows> shared_touched;
	//! Double-touch tracking on: MERGE, a child that can repeat rows, or a
	//! keyed update that can move keys
	bool track_touches;
	//! Statement kind named in BeginWrite's errors
	const char *operation;

public:
	string GetName() const override {
		return "SCENARIO_UPDATE";
	}
	bool IsSink() const override {
		return true;
	}
	bool ParallelSink() const override {
		return false;
	}
	unique_ptr<GlobalSinkState> GetGlobalSinkState(ClientContext &context) const override {
		// keyed updates also delete superseded delta rows
		entry.GetScenarioCatalog().BeginWrite(context, operation,
		                                      entry.key_columns.empty()
		                                          ? DatabaseModificationType::INSERT_DATA
		                                          : DatabaseModificationType::UPDATE_DATA |
		                                                DatabaseModificationType::INSERT_DATA |
		                                                DatabaseModificationType::DELETE_DATA);
		return make_uniq<ScenarioDMLGlobalState>();
	}
	SinkResultType Sink(ExecutionContext &context, DataChunk &chunk, OperatorSinkInput &input) const override;

	bool IsSource() const override {
		return true;
	}
	unique_ptr<GlobalSourceState> GetGlobalSourceState(ClientContext &context) const override {
		return make_uniq<ScenarioDMLSourceState>();
	}

protected:
	SourceResultType GetDataInternal(ExecutionContext &context, DataChunk &chunk,
	                                 OperatorSourceInput &input) const override {
		return ScenarioDMLGetData(sink_state->Cast<ScenarioDMLGlobalState>(), return_chunk, chunk, input);
	}
};

SinkResultType PhysicalScenarioUpdate::Sink(ExecutionContext &context, DataChunk &chunk,
                                            OperatorSinkInput &input) const {
	lock_guard<mutex> sink_guard(ScenarioClientState::Get(context.client).sink_lock);
	auto &gstate = input.global_state.Cast<ScenarioDMLGlobalState>();
	auto &client = context.client;
	if (chunk.size() == 0) {
		return SinkResultType::NEED_MORE_INPUT; // no row, no delta
	}
	gstate.LazyInit(client, entry);
	chunk.Flatten();

	// Evaluate the SET expressions (BindUpdateConstraints projected every
	// column, so this yields the complete post-image row)
	auto table_column_count = entry.GetColumns().PhysicalColumnCount();
	DataChunk full_chunk;
	full_chunk.Initialize(Allocator::Get(client), entry.GetTypes());
	full_chunk.SetChildCardinality(chunk.size());
	ExpressionExecutor default_executor(client, bound_defaults);
	default_executor.SetChunk(chunk);
	for (idx_t i = 0; i < expressions.size(); i++) {
		auto target_column = columns[i].index;
		if (expressions[i]->GetExpressionType() == ExpressionType::VALUE_DEFAULT) {
			default_executor.ExecuteExpression(target_column, full_chunk.data[target_column]);
			continue;
		}
		auto &binding = expressions[i]->Cast<BoundReferenceExpression>();
		full_chunk.data[target_column].Reference(chunk.data[dc::ReferenceIndex(binding)]);
	}
	(void)table_column_count;

	// Base NOT NULL + CHECK constraints hold for the post-image
	ScenarioVerifyNotNullAndCheck(client, entry, bound_constraints, full_chunk);

	// [__scenario_origin, __scenario_key_0..n-1, (duck bases) rowid]
	idx_t row_id_count = entry.GetRowIdColumns().size();
	idx_t row_id_start =
	    explicit_row_id_start.IsValid() ? explicit_row_id_start.GetIndex() : chunk.ColumnCount() - row_id_count;

	if (gstate.pk_columns.empty()) {
		// keyless bag: an update is D(old row) + I(new row), multiplicity 1
		// each - the reader aggregates. The identity virtuals carry the old
		// row; full_chunk carries the post-image.
		auto identity_count = entry.GetColumns().PhysicalColumnCount();
		auto rowno_pos = row_id_start + 1 + identity_count;
		auto &touched = gstate.Touched(shared_touched.get());
		vector<char> bag_ops;
		vector<vector<Value>> bag_rows;
		for (idx_t i = 0; i < chunk.size(); i++) {
			if (track_touches) {
				touched.TouchRowno(chunk.GetValue(rowno_pos, i), false, operation);
			}
			vector<Value> old_row;
			for (idx_t col = 0; col < identity_count; col++) {
				old_row.push_back(chunk.GetValue(row_id_start + 1 + col, i));
			}
			bag_ops.push_back('D');
			bag_rows.push_back(std::move(old_row));
			vector<Value> new_row;
			for (idx_t col = 0; col < identity_count; col++) {
				new_row.push_back(full_chunk.GetValue(col, i));
			}
			bag_ops.push_back('I');
			bag_rows.push_back(std::move(new_row));
			gstate.affected_count++;
		}
		if (gstate.base_probe.HasSecondary()) {
			// no mirrored UNIQUE index on a bag delta: count the post-images
			// on the merged relation, net of the old rows this chunk deletes
			vector<vector<Value>> pending_deleted;
			for (idx_t i = 0; i < bag_ops.size(); i++) {
				if (bag_ops[i] == 'D') {
					pending_deleted.push_back(bag_rows[i]);
				}
			}
			gstate.base_probe.ProbeKeyless(client, *gstate.delta_table, full_chunk, pending_deleted);
		}
		gstate.FlushAppends(client, entry, bag_ops, bag_rows);
		if (return_chunk) {
			if (!gstate.return_collection) {
				gstate.return_collection = make_uniq<ColumnDataCollection>(Allocator::Get(client), entry.GetTypes());
			}
			gstate.return_collection->Append(full_chunk);
		}
		return SinkResultType::NEED_MORE_INPUT;
	}
	vector<idx_t> old_key_positions;
	for (idx_t k = 0; k < gstate.pk_columns.size(); k++) {
		old_key_positions.push_back(row_id_start + 1 + k);
	}

	auto &touched = gstate.Touched(shared_touched.get());
	// Apply the matrix. PK-moving updates decompose into DELETE(old key) +
	// INSERT/tombstone-replace(new key).
	auto column_count = entry.GetColumns().PhysicalColumnCount();
	vector<char> append_ops;
	vector<vector<Value>> append_rows;
	vector<row_t> rows_to_remove;
	SelectionVector base_verify_sel(chunk.size());
	idx_t base_verify_count = 0;
	// rows whose secondary-unique values must be compared old vs new
	struct SecCandidate {
		idx_t row;
		int8_t origin;
		row_t old_row_id;
	};
	vector<SecCandidate> sec_candidates;
	vector<row_t> pre_rowids; // base rows touched for the first time (#53)
	bool check_secondary = gstate.base_probe.HasSecondary();
	idx_t base_rowid_pos = row_id_start + 1 + gstate.pk_columns.size();
	auto null_payload_row = [&](DataChunk &keys_chunk, const vector<idx_t> &positions, idx_t row) {
		vector<Value> row_values;
		for (idx_t col = 0; col < column_count; col++) {
			row_values.push_back(Value(entry.GetColumns().GetColumn(PhysicalIndex(col)).Type()));
		}
		for (idx_t k = 0; k < gstate.pk_columns.size(); k++) {
			row_values[gstate.pk_columns[k]] = keys_chunk.GetValue(positions[k], row);
		}
		return row_values;
	};
	vector<idx_t> new_key_positions;
	for (auto pk_col : gstate.pk_columns) {
		new_key_positions.push_back(pk_col);
	}
	gstate.delta_keys.Resolve(client, chunk, old_key_positions);
	gstate.delta_keys.Resolve(client, full_chunk, new_key_positions);
	for (idx_t i = 0; i < chunk.size(); i++) {
		auto origin = chunk.GetValue(row_id_start, i).GetValue<int8_t>();
		auto old_key = ScenarioDelta::MakeKey(chunk, i, old_key_positions);
		auto new_key = ScenarioDelta::MakeKey(full_chunk, i, new_key_positions);
		if (track_touches) {
			touched.TouchKey(old_key, false, operation);
		}

		vector<Value> row_values;
		for (idx_t col = 0; col < column_count; col++) {
			row_values.push_back(full_chunk.GetValue(col, i));
		}
		if (origin == 0 && gstate.pre_table) {
			// first touch of a base row: keep its pre-image (#53)
			pre_rowids.push_back(chunk.GetValue(base_rowid_pos, i).GetValue<row_t>());
		}
		if (new_key == old_key) {
			if (origin == 0) {
				// base row: record the update in the delta
				if (check_secondary) {
					sec_candidates.push_back({i, 0, chunk.GetValue(base_rowid_pos, i).GetValue<row_t>()});
				}
				append_ops.push_back('U');
				append_rows.push_back(std::move(row_values));
				ScenarioDeltaKeyInfo info;
				info.op = 'U';
				info.row_id = -1;
				gstate.delta_keys.keys[old_key] = info;
			} else {
				// delta row ('I' or 'U'): replace it (remove + re-append with
				// the same op - in-place updates cannot touch indexed columns)
				auto existing = gstate.delta_keys.keys.find(old_key);
				if (existing == gstate.delta_keys.keys.end()) {
					throw InternalException("anofox_scenario: delta row for updated key not found in key map");
				}
				if (check_secondary) {
					sec_candidates.push_back({i, 1, existing->second.row_id});
				}
				rows_to_remove.push_back(existing->second.row_id);
				append_ops.push_back(existing->second.op);
				append_rows.push_back(std::move(row_values));
				existing->second.row_id = -1;
			}
			gstate.affected_count++;
			continue;
		}

		// --- PK move ------------------------------------------------------
		if (track_touches) {
			touched.TouchKey(new_key, false, operation);
		}
		if (check_secondary) {
			if (origin == 0) {
				sec_candidates.push_back({i, 0, chunk.GetValue(base_rowid_pos, i).GetValue<row_t>()});
			}
			// origin==1 handled below once the old delta row is resolved
		}
		// old side: vacate the key
		if (origin == 0) {
			append_ops.push_back('D');
			append_rows.push_back(null_payload_row(chunk, old_key_positions, i));
			ScenarioDeltaKeyInfo info;
			info.op = 'D';
			info.row_id = -1;
			gstate.delta_keys.keys[old_key] = info;
		} else {
			auto existing = gstate.delta_keys.keys.find(old_key);
			if (existing == gstate.delta_keys.keys.end()) {
				throw InternalException("anofox_scenario: delta row for moved key not found in key map");
			}
			if (check_secondary) {
				sec_candidates.push_back({i, 1, existing->second.row_id});
			}
			rows_to_remove.push_back(existing->second.row_id);
			if (existing->second.op == 'U') {
				append_ops.push_back('D');
				append_rows.push_back(null_payload_row(chunk, old_key_positions, i));
				existing->second.op = 'D';
				existing->second.row_id = -1;
			} else {
				gstate.delta_keys.keys.erase(existing);
			}
		}
		// new side: claim the key
		auto target = gstate.delta_keys.keys.find(new_key);
		if (target != gstate.delta_keys.keys.end()) {
			if (target->second.op == 'D') {
				// moving onto a tombstoned base key: net effect is an update
				rows_to_remove.push_back(target->second.row_id);
				append_ops.push_back('U');
				append_rows.push_back(std::move(row_values));
				target->second.op = 'U';
				target->second.row_id = -1;
			} else {
				throw ConstraintException(
				    "Duplicate key violates primary key constraint on scenario table \"%s\": the key was "
				    "already inserted or modified in this scenario",
				    dc::Str(entry.name));
			}
		} else {
			// must not collide with a visible base row
			base_verify_sel.set_index(base_verify_count++, i);
			append_ops.push_back('I');
			append_rows.push_back(std::move(row_values));
			ScenarioDeltaKeyInfo info;
			info.op = 'I';
			info.row_id = -1;
			gstate.delta_keys.keys[new_key] = info;
		}
		gstate.affected_count++;
	}
	// Secondary UNIQUEs: probe the base only for rows whose unique values
	// actually changed (an unchanged value only matches the row itself).
	// Base rows the scenario replaced - including the ones this statement
	// turns into 'D'/'U' - do not hold their values any more.
	if (check_secondary && !sec_candidates.empty()) {
		vector<row_t> base_ids, delta_ids;
		vector<idx_t> base_slots, delta_slots;
		for (auto &cand : sec_candidates) {
			if (cand.origin == 0) {
				base_ids.push_back(cand.old_row_id);
				base_slots.push_back(cand.row);
			} else {
				delta_ids.push_back(cand.old_row_id);
				delta_slots.push_back(cand.row);
			}
		}
		auto base_old = gstate.FetchBaseRows(client, entry, base_ids);
		auto delta_old = gstate.FetchDeltaRows(client, entry, delta_ids);
		vector<const vector<Value> *> old_rows(chunk.size(), nullptr);
		for (idx_t i = 0; i < base_slots.size(); i++) {
			old_rows[base_slots[i]] = &base_old[i];
		}
		for (idx_t i = 0; i < delta_slots.size(); i++) {
			old_rows[delta_slots[i]] = &delta_old[i];
		}
		SelectionVector probe_sel(chunk.size());
		idx_t probe_count = 0;
		for (auto &cand : sec_candidates) {
			auto &old_row = *old_rows[cand.row];
			bool changed = false;
			for (auto &unique_set : gstate.secondary_unique_sets) {
				for (auto col : unique_set) {
					if (ValueOperations::DistinctFrom(old_row[col], full_chunk.GetValue(col, cand.row))) {
						changed = true;
						break;
					}
				}
				if (changed) {
					break;
				}
			}
			if (changed) {
				probe_sel.set_index(probe_count++, cand.row);
			}
		}
		if (probe_count > 0) {
			DataChunk verify_chunk;
			verify_chunk.Initialize(Allocator::Get(client), entry.GetTypes());
			verify_chunk.Reference(full_chunk);
			verify_chunk.Slice(probe_sel, probe_count);
			vector<vector<Value>> pending_replaced;
			for (idx_t i = 0; i < append_ops.size(); i++) {
				if (append_ops[i] == 'D' || append_ops[i] == 'U') {
					pending_replaced.push_back(append_rows[i]);
				}
			}
			try {
				gstate.base_probe.ProbeSecondary(client, *gstate.delta_table, verify_chunk, pending_replaced);
			} catch (std::exception &ex) {
				if (!scenario_compat::IsException(ex, ExceptionType::CONSTRAINT)) {
					throw;
				}
				throw ConstraintException(
				    "Duplicate value violates a UNIQUE constraint on scenario table \"%s\": the value exists in "
				    "the base table",
				    dc::Str(entry.name));
			}
		}
	}
	gstate.VerifyAgainstBase(client, entry, full_chunk, base_verify_sel, base_verify_count);
	auto removed_rows = gstate.FetchDeltaRows(client, entry, rows_to_remove);
	gstate.FlushDeletes(client, rows_to_remove);
	gstate.FlushAppends(client, entry, append_ops, append_rows, rows_to_remove, removed_rows);
	gstate.RecordPreImages(client, entry, pre_rowids);
	if (return_chunk) {
		if (!gstate.return_collection) {
			gstate.return_collection = make_uniq<ColumnDataCollection>(Allocator::Get(client), entry.GetTypes());
		}
		gstate.return_collection->Append(full_chunk);
	}
	return SinkResultType::NEED_MORE_INPUT;
}

//===----------------------------------------------------------------------===//
// PhysicalScenarioDelete
//===----------------------------------------------------------------------===//

class PhysicalScenarioDelete : public PhysicalOperator {
public:
	PhysicalScenarioDelete(PhysicalPlan &physical_plan, vector<LogicalType> types, ScenarioTableEntry &entry,
	                       vector<idx_t> row_id_positions, idx_t estimated_cardinality, bool return_chunk,
	                       shared_ptr<ScenarioTouchedRows> shared_touched, bool track_touches, const char *operation)
	    : PhysicalOperator(physical_plan, PhysicalOperatorType::EXTENSION, std::move(types), estimated_cardinality),
	      entry(entry), row_id_positions(std::move(row_id_positions)), return_chunk(return_chunk),
	      shared_touched(std::move(shared_touched)), track_touches(track_touches || this->shared_touched),
	      operation(operation) {
	}

	ScenarioTableEntry &entry;
	//! Child-chunk position of each row-id column, in GetRowIdColumns order:
	//! __scenario_origin, the identity keys, then (keyed duck bases) the base
	//! rowid or (keyless) __scenario_rowno. Not necessarily contiguous: the
	//! binder reuses a column the WHERE clause already projected.
	vector<idx_t> row_id_positions;
	bool return_chunk;
	//! MERGE INTO: rows touched by any of its actions
	shared_ptr<ScenarioTouchedRows> shared_touched;
	//! Double-touch tracking on: MERGE, or a child that can repeat rows
	bool track_touches;
	//! Statement kind named in BeginWrite's errors
	const char *operation;

public:
	string GetName() const override {
		return "SCENARIO_DELETE";
	}
	bool IsSink() const override {
		return true;
	}
	bool ParallelSink() const override {
		return false;
	}
	unique_ptr<GlobalSinkState> GetGlobalSinkState(ClientContext &context) const override {
		entry.GetScenarioCatalog().BeginWrite(context, operation,
		                                      DatabaseModificationType::DELETE_DATA |
		                                          DatabaseModificationType::INSERT_DATA);
		return make_uniq<ScenarioDMLGlobalState>();
	}
	SinkResultType Sink(ExecutionContext &context, DataChunk &chunk, OperatorSinkInput &input) const override;

	bool IsSource() const override {
		return true;
	}
	unique_ptr<GlobalSourceState> GetGlobalSourceState(ClientContext &context) const override {
		return make_uniq<ScenarioDMLSourceState>();
	}

protected:
	SourceResultType GetDataInternal(ExecutionContext &context, DataChunk &chunk,
	                                 OperatorSourceInput &input) const override {
		return ScenarioDMLGetData(sink_state->Cast<ScenarioDMLGlobalState>(), return_chunk, chunk, input);
	}
};

SinkResultType PhysicalScenarioDelete::Sink(ExecutionContext &context, DataChunk &chunk,
                                            OperatorSinkInput &input) const {
	lock_guard<mutex> sink_guard(ScenarioClientState::Get(context.client).sink_lock);
	auto &gstate = input.global_state.Cast<ScenarioDMLGlobalState>();
	auto &client = context.client;
	if (chunk.size() == 0) {
		return SinkResultType::NEED_MORE_INPUT; // no row, no delta
	}
	gstate.LazyInit(client, entry);
	chunk.Flatten();

	auto origin_pos = row_id_positions[0];
	auto column_count = entry.GetColumns().PhysicalColumnCount();
	auto &touched = gstate.Touched(shared_touched.get());

	if (gstate.pk_columns.empty()) {
		// keyless bag: append D(row, 1) per doomed visible row; the identity
		// virtuals carry the whole row, so RETURNING needs no fetch
		vector<char> bag_ops;
		vector<vector<Value>> bag_rows;
		auto rowno_pos = row_id_positions[1 + column_count];
		for (idx_t i = 0; i < chunk.size(); i++) {
			if (track_touches && !touched.TouchRowno(chunk.GetValue(rowno_pos, i), true, operation)) {
				continue; // this copy is already deleted by the statement
			}
			vector<Value> row_values;
			for (idx_t col = 0; col < column_count; col++) {
				row_values.push_back(chunk.GetValue(row_id_positions[1 + col], i));
			}
			bag_ops.push_back('D');
			bag_rows.push_back(std::move(row_values));
			gstate.affected_count++;
		}
		if (return_chunk && !bag_rows.empty()) {
			if (!gstate.return_collection) {
				gstate.return_collection = make_uniq<ColumnDataCollection>(Allocator::Get(client), entry.GetTypes());
			}
			DataChunk out_chunk;
			out_chunk.Initialize(Allocator::Get(client), entry.GetTypes());
			for (idx_t i = 0; i < bag_rows.size(); i++) {
				for (idx_t col = 0; col < column_count; col++) {
					out_chunk.data[col].SetValue(i, bag_rows[i][col]);
				}
			}
			out_chunk.SetChildCardinality(bag_rows.size());
			gstate.return_collection->Append(out_chunk);
		}
		gstate.FlushAppends(client, entry, bag_ops, bag_rows);
		return SinkResultType::NEED_MORE_INPUT;
	}

	vector<idx_t> key_positions;
	for (idx_t k = 0; k < gstate.pk_columns.size(); k++) {
		key_positions.push_back(row_id_positions[1 + k]);
	}
	gstate.delta_keys.Resolve(client, chunk, key_positions);

	// Rows this chunk deletes: a key the statement already deleted (a join
	// matched it again) is skipped - no second tombstone, count or RETURNING row
	vector<idx_t> doomed;
	for (idx_t i = 0; i < chunk.size(); i++) {
		if (track_touches && !touched.TouchKey(ScenarioDelta::MakeKey(chunk, i, key_positions), true, operation)) {
			continue;
		}
		doomed.push_back(i);
	}

	// RETURNING: fetch the visible values of the doomed rows *before* the
	// delta is mutated. Base rows come by rowid (trails the keys in the child
	// chunk); scenario rows come from their delta row (full payload for I/U).
	vector<vector<Value>> returning_rows;
	if (return_chunk) {
		returning_rows.resize(doomed.size());
		idx_t rowid_pos = row_id_positions[1 + gstate.pk_columns.size()];
		vector<row_t> base_rowids, delta_rowids;
		vector<idx_t> base_slots, delta_slots;
		for (idx_t d = 0; d < doomed.size(); d++) {
			auto i = doomed[d];
			auto origin = chunk.GetValue(origin_pos, i).GetValue<int8_t>();
			if (origin == 0) {
				base_rowids.push_back(chunk.GetValue(rowid_pos, i).GetValue<row_t>());
				base_slots.push_back(d);
			} else {
				auto key = ScenarioDelta::MakeKey(chunk, i, key_positions);
				auto existing = gstate.delta_keys.keys.find(key);
				if (existing == gstate.delta_keys.keys.end()) {
					throw InternalException("anofox_scenario: delta row for deleted key not found in key map");
				}
				delta_rowids.push_back(existing->second.row_id);
				delta_slots.push_back(d);
			}
		}
		auto fetch_rows = [&](TableCatalogEntry &table, const vector<row_t> &rowids, idx_t first_storage_col,
		                      const vector<idx_t> &slots) {
			if (rowids.empty()) {
				return;
			}
			auto &storage = table.GetStorage();
			auto &transaction = DuckTransaction::Get(client, table.catalog);
			vector<StorageIndex> fetch_columns;
			vector<LogicalType> fetch_types;
			for (idx_t col = 0; col < column_count; col++) {
				fetch_columns.emplace_back(first_storage_col + col);
				fetch_types.push_back(entry.GetColumns().GetColumn(PhysicalIndex(col)).Type());
			}
			DataChunk fetched;
			fetched.Initialize(Allocator::Get(client), fetch_types);
			Vector fetch_rowids(LogicalType::ROW_TYPE, rowids.size());
			for (idx_t i = 0; i < rowids.size(); i++) {
				fetch_rowids.SetValue(i, Value::BIGINT(rowids[i]));
			}
			dc::SetVectorSize(fetch_rowids, rowids.size());
			ColumnFetchState fetch_state;
			storage.Fetch(transaction, fetched, fetch_columns, fetch_rowids, rowids.size(), fetch_state);
			for (idx_t i = 0; i < rowids.size(); i++) {
				vector<Value> row_values;
				for (idx_t col = 0; col < column_count; col++) {
					row_values.push_back(fetched.GetValue(col, i));
				}
				returning_rows[slots[i]] = std::move(row_values);
			}
		};
		fetch_rows(entry.base_entry, base_rowids, 0, base_slots);
		fetch_rows(*gstate.delta_table, delta_rowids, ScenarioDelta::PAYLOAD_START, delta_slots);
	}

	vector<char> append_ops;
	vector<vector<Value>> append_rows;
	vector<row_t> rows_to_remove;
	vector<row_t> pre_rowids; // base rows touched for the first time (#53)
	for (auto i : doomed) {
		auto origin = chunk.GetValue(origin_pos, i).GetValue<int8_t>();
		auto key = ScenarioDelta::MakeKey(chunk, i, key_positions);

		if (origin == 0 && gstate.pre_table) {
			pre_rowids.push_back(chunk.GetValue(row_id_positions[1 + gstate.pk_columns.size()], i).GetValue<row_t>());
		}
		if (origin == 0) {
			// base row: tombstone (keys set, other payload NULL)
			vector<Value> row_values;
			for (idx_t col = 0; col < column_count; col++) {
				row_values.push_back(Value(entry.GetColumns().GetColumn(PhysicalIndex(col)).Type()));
			}
			for (idx_t k = 0; k < gstate.pk_columns.size(); k++) {
				row_values[gstate.pk_columns[k]] = chunk.GetValue(key_positions[k], i);
			}
			append_ops.push_back('D');
			append_rows.push_back(std::move(row_values));
			ScenarioDeltaKeyInfo info;
			info.op = 'D';
			info.row_id = -1;
			gstate.delta_keys.keys[key] = info;
		} else {
			auto existing = gstate.delta_keys.keys.find(key);
			if (existing == gstate.delta_keys.keys.end()) {
				throw InternalException("anofox_scenario: delta row for deleted key not found in key map");
			}
			// remove the delta row; 'U' rows get a fresh tombstone ('I' rows
			// simply vanish - the scenario never saw them)
			rows_to_remove.push_back(existing->second.row_id);
			if (existing->second.op == 'U') {
				vector<Value> row_values;
				for (idx_t col = 0; col < column_count; col++) {
					row_values.push_back(Value(entry.GetColumns().GetColumn(PhysicalIndex(col)).Type()));
				}
				for (idx_t k = 0; k < gstate.pk_columns.size(); k++) {
					row_values[gstate.pk_columns[k]] = chunk.GetValue(key_positions[k], i);
				}
				append_ops.push_back('D');
				append_rows.push_back(std::move(row_values));
				existing->second.op = 'D';
				existing->second.row_id = -1;
			} else {
				gstate.delta_keys.keys.erase(existing);
			}
		}
		gstate.affected_count++;
	}
	auto removed_rows = gstate.FetchDeltaRows(client, entry, rows_to_remove);
	gstate.FlushDeletes(client, rows_to_remove);
	gstate.FlushAppends(client, entry, append_ops, append_rows, rows_to_remove, removed_rows);
	gstate.RecordPreImages(client, entry, pre_rowids);

	if (return_chunk && !returning_rows.empty()) {
		if (!gstate.return_collection) {
			gstate.return_collection = make_uniq<ColumnDataCollection>(client, entry.GetTypes());
		}
		DataChunk out_chunk;
		out_chunk.Initialize(Allocator::Get(client), entry.GetTypes());
		for (idx_t i = 0; i < returning_rows.size(); i++) {
			for (idx_t col = 0; col < column_count; col++) {
				out_chunk.data[col].SetValue(i, returning_rows[i][col]);
			}
		}
		out_chunk.SetChildCardinality(returning_rows.size());
		gstate.return_collection->Append(out_chunk);
	}
	return SinkResultType::NEED_MORE_INPUT;
}

} // namespace

PhysicalOperator &MakeScenarioUpdateOperator(PhysicalPlanGenerator &planner, vector<LogicalType> types,
                                             ScenarioTableEntry &entry, vector<PhysicalIndex> columns,
                                             vector<unique_ptr<Expression>> expressions,
                                             vector<unique_ptr<Expression>> bound_defaults,
                                             vector<unique_ptr<BoundConstraint>> bound_constraints,
                                             idx_t estimated_cardinality, bool return_chunk,
                                             optional_idx row_id_start,
                                             shared_ptr<ScenarioTouchedRows> shared_touched, const char *operation) {
	return planner.Make<PhysicalScenarioUpdate>(std::move(types), entry, std::move(columns), std::move(expressions),
	                                            std::move(bound_defaults), std::move(bound_constraints),
	                                            estimated_cardinality, return_chunk, row_id_start,
	                                            std::move(shared_touched), true, operation);
}

PhysicalOperator &MakeScenarioDeleteOperator(PhysicalPlanGenerator &planner, vector<LogicalType> types,
                                             ScenarioTableEntry &entry, idx_t row_id_start,
                                             idx_t estimated_cardinality, bool return_chunk,
                                             shared_ptr<ScenarioTouchedRows> shared_touched, const char *operation) {
	vector<idx_t> row_id_positions;
	for (idx_t i = 0; i < entry.GetRowIdColumns().size(); i++) {
		row_id_positions.push_back(row_id_start + i);
	}
	return planner.Make<PhysicalScenarioDelete>(std::move(types), entry, std::move(row_id_positions),
	                                            estimated_cardinality, return_chunk, std::move(shared_touched), true,
	                                            operation);
}

//===----------------------------------------------------------------------===//
// Plan hooks
//===----------------------------------------------------------------------===//

//! Keyless tables get bag-mode UPDATE/DELETE/MERGE when their delta carries
//! the _count column. Pre-v0.4.1 deltas lack it until ATTACH upgrades them,
//! which is skipped when the attaching transaction could not write the host
void ThrowIfKeylessUnsupported(ClientContext &context, ScenarioTableEntry &entry) {
	if (!entry.key_columns.empty()) {
		return;
	}
	auto &scenario_catalog = entry.GetScenarioCatalog();
	auto delta = ScenarioDelta::TryGetDeltaTable(context, scenario_catalog.GetHostCatalog(context),
	                                             scenario_catalog.scenario_id, ScenarioDelta::LogicalName(entry));
	if (!delta) {
		// not written yet: the first write creates a bag delta (#34)
		return;
	}
	if (!ScenarioDelta::CountColumnIndex(*delta).IsValid()) {
		auto &host_db = scenario_catalog.GetHostCatalog(context).GetAttached();
		if (host_db.IsReadOnly()) {
			// the real obstacle: nothing could be written here anyway
			throw InvalidInputException(
			    "Cannot write to scenario '%s': its host database '%s' is attached in read-only mode",
			    scenario_catalog.scenario_name, dc::Str(host_db.GetName()));
		}
		throw NotImplementedException(
		    "UPDATE/DELETE/MERGE on keyless table '%s' needs its pre-v0.4.1 delta upgraded (it lacks the _count "
		    "column), which happens at ATTACH. DETACH and re-ATTACH the scenario outside an explicit "
		    "transaction, with its host database writable",
		    dc::Str(entry.name));
	}
}

PhysicalOperator &ScenarioCatalog::PlanUpdate(ClientContext &context, PhysicalPlanGenerator &planner,
                                              LogicalUpdate &op, PhysicalOperator &plan) {
	// read-only/freeze checks run at execution (BeginWrite), not here
	auto &entry = op.table.Cast<ScenarioTableEntry>();
	ThrowIfKeylessUnsupported(context, entry);
	// Track touched rows only when they can repeat (a join), or when a keyed
	// update may move a key onto one another row of the statement touches
	bool track_touches = ScenarioChildCanRepeatRows(plan);
	for (auto &column : op.columns) {
		for (auto key_column : entry.key_columns) {
			if (entry.GetColumns().LogicalToPhysical(LogicalIndex(key_column)) == column) {
				track_touches = true;
			}
		}
	}
	auto &update = planner.Make<PhysicalScenarioUpdate>(
	    op.types, entry, op.columns, std::move(op.expressions), std::move(op.bound_defaults),
	    std::move(op.bound_constraints), op.estimated_cardinality, op.return_chunk, optional_idx(), nullptr,
	    track_touches, "UPDATE");
	update.children.push_back(plan);
	return update;
}

PhysicalOperator &ScenarioCatalog::PlanDelete(ClientContext &context, PhysicalPlanGenerator &planner,
                                              LogicalDelete &op, PhysicalOperator &plan) {
	auto &entry = op.table.Cast<ScenarioTableEntry>();
	if (op.return_chunk && !entry.base_entry.IsDuckTable() && !entry.key_columns.empty()) {
		// keyless tables carry the whole row in their identity columns, so
		// RETURNING needs no base fetch even for foreign bases
		throw NotImplementedException("DELETE ... RETURNING on scenarios over non-DuckDB bases (e.g. DuckLake) is "
		                              "not supported yet - SELECT the rows before deleting them");
	}
	ThrowIfKeylessUnsupported(context, entry);
	// One expression per row-id column. Their positions need not be
	// contiguous: a WHERE clause that referenced a virtual identity column
	// (e.g. __scenario_rowno) already projected it, and the binder reuses it.
	vector<idx_t> row_id_positions;
	for (auto &expr : op.expressions) {
		row_id_positions.push_back(dc::ReferenceIndex(expr->Cast<BoundReferenceExpression>()));
	}
	if (row_id_positions.size() != entry.GetRowIdColumns().size()) {
		throw InternalException("anofox_scenario: DELETE row-id column count mismatch");
	}
	auto &del = planner.Make<PhysicalScenarioDelete>(op.types, entry, std::move(row_id_positions),
	                                                 op.estimated_cardinality, op.return_chunk, nullptr,
	                                                 ScenarioChildCanRepeatRows(plan), "DELETE");
	del.children.push_back(plan);
	return del;
}

} // namespace duckdb
