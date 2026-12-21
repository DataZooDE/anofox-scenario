#include "catalog/scenario_scan.hpp"

#include "catalog/scenario_catalog.hpp"
#include "catalog/scenario_delta.hpp"
#include "catalog/scenario_dml.hpp"
#include "duckdb/catalog/catalog_entry/duck_table_entry.hpp"
#include "duckdb/common/types/column/column_data_collection.hpp"
#include "duckdb/execution/execution_context.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/parallel/thread_context.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/filter/conjunction_filter.hpp"
#include "duckdb/planner/filter/constant_filter.hpp"
#include "duckdb/planner/filter/in_filter.hpp"
#include "duckdb/planner/filter/optional_filter.hpp"
#include "duckdb/planner/tableref/bound_at_clause.hpp"
#include "duckdb/storage/data_table.hpp"
#include "duckdb/storage/table/scan_state.hpp"
#include "duckdb/transaction/duck_transaction.hpp"

namespace duckdb {

namespace {

//! Default for anofox_scenario_suppression_hash_limit
constexpr idx_t DEFAULT_SUPPRESSION_HASH_LIMIT = 4194304;
//! Point lookups (key = c, key IN (...)) resolve at most this many keys
//! through the delta index; larger key sets scan the delta
constexpr idx_t MAX_POINT_KEYS = STANDARD_VECTOR_SIZE;

//! Open-addressing set of 64-bit key hashes. Built once at scan init, then
//! read lock-free by every scan thread. A hit is only a candidate: callers
//! confirm it exactly (hash collisions are possible, if rare).
class KeyHashSet {
public:
	idx_t Count() const {
		return count;
	}
	void Clear() {
		slots = vector<hash_t>();
		count = 0;
		mask = 0;
	}
	void Insert(hash_t hash) {
		hash = Normalize(hash);
		if ((count + 1) * 2 > slots.size()) {
			Grow();
		}
		auto pos = hash & mask;
		while (slots[pos] != 0) {
			if (slots[pos] == hash) {
				return;
			}
			pos = (pos + 1) & mask;
		}
		slots[pos] = hash;
		count++;
	}
	bool Contains(hash_t hash) const {
		if (count == 0) {
			return false;
		}
		hash = Normalize(hash);
		auto pos = hash & mask;
		while (slots[pos] != 0) {
			if (slots[pos] == hash) {
				return true;
			}
			pos = (pos + 1) & mask;
		}
		return false;
	}

private:
	static hash_t Normalize(hash_t hash) {
		return hash == 0 ? 1 : hash; // 0 marks an empty slot
	}
	void Grow() {
		vector<hash_t> old_slots = std::move(slots);
		slots.assign(old_slots.empty() ? 1024 : old_slots.size() * 2, 0);
		mask = slots.size() - 1;
		count = 0;
		for (auto hash : old_slots) {
			if (hash != 0) {
				Insert(hash);
			}
		}
	}

	vector<hash_t> slots;
	idx_t count = 0;
	hash_t mask = 0;
};

//! Hash the key columns of `chunk` (cast to the delta's key types first, so
//! base and delta spell equal keys identically) into a flat HASH vector
void HashKeyColumns(ClientContext &context, DataChunk &chunk, const vector<idx_t> &key_positions,
                    const vector<LogicalType> &key_types, Vector &hashes) {
	auto count = chunk.size();
	for (idx_t k = 0; k < key_positions.size(); k++) {
		auto &source = chunk.data[key_positions[k]];
		unique_ptr<Vector> cast;
		reference<Vector> input(source);
		if (source.GetType() != key_types[k]) {
			cast = make_uniq<Vector>(key_types[k], count);
			VectorOperations::Cast(context, source, *cast, count);
			input = *cast;
		}
		if (k == 0) {
			VectorOperations::Hash(input.get(), hashes, count);
		} else {
			VectorOperations::CombineHash(hashes, input.get(), count);
		}
	}
	dc::Flatten(hashes, count);
}

struct ScenarioScanBindData : public TableFunctionData {
	ScenarioScanBindData(ScenarioTableEntry &entry_p, TableCatalogEntry &base_entry_p,
	                     optional_ptr<DuckTableEntry> delta_table_p, vector<idx_t> pk_columns_p)
	    : entry(entry_p), base_entry(base_entry_p), delta_table(delta_table_p), pk_columns(std::move(pk_columns_p)) {
	}

	//! The scenario table entry: the identity the planner must see
	ScenarioTableEntry &entry;
	//! The base-side source of the scan: the live host table, a materialized
	//! copy, or (Phase 4) a versioned foreign table (DuckLake)
	TableCatalogEntry &base_entry;
	//! The delta table, when this scenario has modified the table
	optional_ptr<DuckTableEntry> delta_table;
	//! Row-identity columns: the key columns, or every column for keyless
	//! tables (whole-row bag identity, delta rows carry _count)
	vector<idx_t> pk_columns;
	//! Keyless bag mode: aggregate the delta by value, suppress base rows by
	//! multiplicity budget instead of by key set
	bool keyless = false;
	//! Phase 4: non-duck bases are scanned through their own table function,
	//! bound with an AT (TIMESTAMP => created_at) pin for versioned catalogs
	bool base_is_duck = true;
	TableFunction foreign_function;
	unique_ptr<FunctionData> foreign_bind;

	bool SupportStatementCache() const override {
		// Both entry references are owned by the scenario *transaction*
		// (fresh per transaction, correct staleness). Cached plans / prepared
		// statements must therefore rebind on every execution so they never
		// hold these references across a transaction boundary.
		return false;
	}
};

//! How an output column is produced from the base-side scan
struct ScenarioScanOutputMapping {
	//! Position in the scanned chunk; DConstants::INVALID_INDEX means the
	//! column is the __scenario_origin constant (0 for base rows)
	idx_t scan_pos = DConstants::INVALID_INDEX;
	//! __scenario_rowno (keyless tables): a per-scan unique row number
	bool is_rowno = false;
};

//! Merge-on-read scan. The visible delta streams through a parallel
//! ColumnDataCollection scan; base row groups are handed out to threads via
//! DataTable's parallel-scan API with tombstoned/updated keys suppressed.
struct ScenarioScanGlobalState : public GlobalTableFunctionState {
	// --- shared column plumbing ---
	vector<ScenarioScanOutputMapping> out_map;
	vector<idx_t> key_positions;
	bool needs_projection = false;
	vector<StorageIndex> storage_ids;
	vector<LogicalType> scan_types;
	//! Pushed filters remapped from output positions to base scan positions;
	//! filters on __scenario_origin never reach the base scan (see InitGlobal)
	TableFilterSet base_filters;
	//! True when an origin filter excludes base rows entirely (origin = 1)
	bool base_side_disabled = false;

	// --- duck base ---
	ParallelTableScanState parallel_state;

	// --- foreign base (single-threaded) ---
	unique_ptr<GlobalTableFunctionState> foreign_global;
	unique_ptr<LocalTableFunctionState> foreign_local;
	bool foreign_exhausted = false;

	// --- delta side ---
	unique_ptr<ColumnDataCollection> visible_delta;
	ColumnDataParallelScanState delta_parallel_state;
	bool has_visible_delta = false;
	unordered_set<string> suppressed_keys;
	//! Keyed deltas with a PK index: base rows are suppressed through the
	//! index instead of materializing every U/D key as a string (#36)
	ScenarioDeltaIndexProbe suppress_probe;
	bool probe_suppression = false;
	//! Hashes of the U/D keys (#39 F10): base rows whose key hash misses are
	//! kept without touching the index, so only true candidates are probed and
	//! scan threads never serialize on the index lock. Off above
	//! anofox_scenario_suppression_hash_limit keys: every row is probed then.
	KeyHashSet suppress_hashes;
	bool hash_prefilter = false;
	vector<LogicalType> key_types;
	//! Keyless bag mode: how many base copies of each value to suppress
	//! (consumed while scanning - the scan runs single-threaded then)
	unordered_map<string, idx_t> suppress_budget;
	//! Next __scenario_rowno to hand out (delta rows take the first numbers
	//! at init, base chunks reserve ranges while scanning)
	atomic<int64_t> next_rowno {0};
	//! Pushed filters evaluated on emitted base chunks over the output layout,
	//! after suppression: filters on __scenario_rowno (the base scan never sees
	//! the synthesized column) and, for keyless tables with a suppression
	//! budget, filters on rowid (#39 F2: which copy the budget swallows must
	//! not depend on a filter)
	unique_ptr<Expression> post_filter;

	idx_t max_threads = 1;
	idx_t MaxThreads() const override {
		return max_threads;
	}
};

struct ScenarioScanLocalState : public LocalTableFunctionState {
	// duck base
	TableScanState scan_state;
	bool primed = false;
	bool base_done = false;
	DataChunk scan_chunk;
	// delta side
	ColumnDataLocalScanState delta_local_state;
	bool delta_done = false;
	unique_ptr<ExpressionExecutor> post_filter_executor;
};

void AddPostFilter(ScenarioScanGlobalState &state, const TableFilter &filter, const LogicalType &type, idx_t out_pos) {
	auto column_ref = make_uniq<BoundReferenceExpression>(type, out_pos);
	auto filter_expr = filter.ToExpression(*column_ref);
	if (state.post_filter) {
		auto conjunction = make_uniq<BoundConjunctionExpression>(ExpressionType::CONJUNCTION_AND);
		dc::Children(*conjunction).push_back(std::move(state.post_filter));
		dc::Children(*conjunction).push_back(std::move(filter_expr));
		state.post_filter = std::move(conjunction);
	} else {
		state.post_filter = std::move(filter_expr);
	}
}

unique_ptr<GlobalTableFunctionState> ScenarioScanInitGlobal(ClientContext &context, TableFunctionInitInput &input) {
	auto &bind_data = input.bind_data->Cast<ScenarioScanBindData>();
	auto result = make_uniq<ScenarioScanGlobalState>();
	bool has_delta = bind_data.delta_table != nullptr;

	// --- classify requested columns and build the base-side scan list -------
	// The scan list holds regular/rowid columns; __scenario_origin is a
	// constant (0) on the base side; __scenario_key_<k> maps to the PK column.
	vector<ColumnIndex> scan_columns;
	auto find_or_add_scan_column = [&](const ColumnIndex &col) -> idx_t {
		for (idx_t i = 0; i < scan_columns.size(); i++) {
			if (scan_columns[i].GetPrimaryIndex() == col.GetPrimaryIndex()) {
				return i;
			}
		}
		scan_columns.push_back(col);
		return scan_columns.size() - 1;
	};
	auto pk_to_logical = [&](idx_t pk_phys) -> idx_t {
		return bind_data.entry.GetColumns().GetColumn(PhysicalIndex(pk_phys)).Logical().index;
	};
	for (auto &col : input.column_indexes) {
		auto id = col.GetPrimaryIndex();
		ScenarioScanOutputMapping mapping;
		if (id == SCENARIO_ORIGIN_COLUMN_ID) {
			// constant on the base side
		} else if (id == SCENARIO_ROWNO_COLUMN_ID) {
			// synthesized per emitted row
			mapping.is_rowno = true;
		} else if (id >= SCENARIO_KEY_COLUMN_START && id < SCENARIO_KEY_COLUMN_START + bind_data.pk_columns.size()) {
			auto k = id - SCENARIO_KEY_COLUMN_START;
			mapping.scan_pos = find_or_add_scan_column(ColumnIndex(pk_to_logical(bind_data.pk_columns[k])));
		} else {
			mapping.scan_pos = find_or_add_scan_column(col);
		}
		result->out_map.push_back(mapping);
	}
	// PK columns are always scanned when a delta exists (suppression keys)
	if (has_delta) {
		for (auto pk_col : bind_data.pk_columns) {
			result->key_positions.push_back(find_or_add_scan_column(ColumnIndex(pk_to_logical(pk_col))));
		}
	}
	if (scan_columns.empty()) {
		// only synthesized columns projected (__scenario_rowno/origin) and no
		// delta whose keys would be scanned - a table never written (#34):
		// storage still needs a physical column to count rows by
		find_or_add_scan_column(ColumnIndex((*bind_data.entry.GetColumns().Physical().begin()).Logical().index));
	}
	// --- remap pushed filters onto the base scan list ------------------------
	// input.filters are keyed by *output* position (input.column_indexes).
	// The base scan list diverges from the output layout whenever virtual
	// columns are projected: __scenario_origin has no scan column at all and
	// __scenario_key_<k> dedupes onto its PK column. Forwarding the set
	// unremapped would filter the wrong storage column - so rebuild it keyed
	// by scan position, and fold origin filters against the base-side
	// constant (0) instead of pushing them into storage.
	// keyless rowid filters wait until the suppression budget is known
	vector<pair<idx_t, idx_t>> deferred_rowid_filters; // (output pos, scan pos)
	if (input.filters) {
		scenario_compat::ForEachTableFilter(*input.filters, [&](idx_t out_pos, const TableFilter &filter) {
			if (out_pos >= result->out_map.size()) {
				throw InternalException("anofox_scenario: pushed filter references an unprojected column");
			}
			auto scan_pos = result->out_map[out_pos].scan_pos;
			if (result->out_map[out_pos].is_rowno) {
				// synthesized after the base scan: evaluated on the emitted
				// output instead (the delta side applies every filter anyway)
				AddPostFilter(*result, filter, LogicalType::BIGINT, out_pos);
				return;
			}
			if (bind_data.keyless && has_delta && input.column_indexes[out_pos].IsRowIdColumn()) {
				deferred_rowid_filters.emplace_back(out_pos, scan_pos);
				return;
			}
			if (scan_pos == DConstants::INVALID_INDEX) {
				// __scenario_origin: constant 0 for every base row. The filter
				// either rejects all base rows (skip the base side) or none.
				auto origin_ref = make_uniq<BoundConstantExpression>(Value::TINYINT(0));
				auto folded = filter.ToExpression(*origin_ref);
				Value fold_result;
				if (!ExpressionExecutor::TryEvaluateScalar(context, *folded, fold_result)) {
					throw InternalException("anofox_scenario: could not fold filter on __scenario_origin");
				}
				if (fold_result.IsNull() || !BooleanValue::Get(fold_result.DefaultCastAs(LogicalType::BOOLEAN))) {
					result->base_side_disabled = true;
				}
				return;
			}
			// PushFilter conjuncts when two outputs (a key virtual column and
			// its PK column) dedupe onto the same scan position
			scenario_compat::PushTableFilter(result->base_filters, scan_pos, scenario_compat::CopyTableFilter(filter));
		});
	}

	// projection required unless outputs are exactly the scanned columns
	result->needs_projection = scan_columns.size() != result->out_map.size();
	if (!result->needs_projection) {
		for (idx_t i = 0; i < result->out_map.size(); i++) {
			if (result->out_map[i].scan_pos != i) {
				result->needs_projection = true;
				break;
			}
		}
	}

	// --- base scan init ------------------------------------------------------
	for (auto &col : scan_columns) {
		if (col.IsRowIdColumn()) {
			result->scan_types.push_back(LogicalType::ROW_TYPE);
		} else {
			result->scan_types.push_back(bind_data.entry.GetColumn(LogicalIndex(col.GetPrimaryIndex())).Type());
		}
	}
	if (bind_data.base_is_duck) {
		auto &data_table = bind_data.base_entry.GetStorage();
		for (auto &col : scan_columns) {
			result->storage_ids.push_back(bind_data.base_entry.GetStorageIndex(col));
		}
		data_table.InitializeParallelScan(context, result->parallel_state, scan_columns);
		result->max_threads = data_table.MaxThreads(context);
	} else {
		// Foreign base (Phase 4): drive the base's own table function.
		// Single-threaded, and our filter_pushdown is off for foreign bases,
		// so no filters are forwarded either.
		vector<idx_t> no_projection;
		TableFunctionInitInput foreign_input(bind_data.foreign_bind.get(), scan_columns, no_projection, nullptr);
		if (bind_data.foreign_function.init_global) {
			result->foreign_global = bind_data.foreign_function.init_global(context, foreign_input);
		}
		if (bind_data.foreign_function.init_local) {
			ThreadContext thread_context(context);
			ExecutionContext execution_context(context, thread_context, nullptr);
			result->foreign_local = bind_data.foreign_function.init_local(execution_context, foreign_input,
			                                                              result->foreign_global.get());
		}
		result->max_threads = 1;
	}

	// --- delta side: materialize visible rows + suppression keys -------------
	if (has_delta) {
		auto delta_table_ptr = bind_data.delta_table;
		auto &delta_table = *delta_table_ptr;

		// Output layout types (for the visible-delta collection)
		vector<LogicalType> output_types;
		for (auto &col : input.column_indexes) {
			auto id = col.GetPrimaryIndex();
			if (col.IsRowIdColumn()) {
				output_types.push_back(LogicalType::ROW_TYPE);
			} else if (id == SCENARIO_ORIGIN_COLUMN_ID) {
				output_types.push_back(LogicalType::TINYINT);
			} else if (id == SCENARIO_ROWNO_COLUMN_ID) {
				output_types.push_back(LogicalType::BIGINT);
			} else if (id >= SCENARIO_KEY_COLUMN_START) {
				auto k = id - SCENARIO_KEY_COLUMN_START;
				output_types.push_back(
				    bind_data.entry.GetColumns().GetColumn(PhysicalIndex(bind_data.pk_columns[k])).Type());
			} else {
				output_types.push_back(bind_data.entry.GetColumn(LogicalIndex(id)).Type());
			}
		}
		result->visible_delta = make_uniq<ColumnDataCollection>(Allocator::Get(context), output_types);

		// Pushed-down filters must also apply to the delta side, or filtered
		// reads would resurrect filtered-out delta rows. Rebuild them as an
		// expression over the output layout (filters are keyed by scan-list
		// position, which matches the output position for requested columns).
		unique_ptr<Expression> delta_filter;
		if (input.filters) {
			scenario_compat::ForEachTableFilter(*input.filters, [&](idx_t scan_pos, const TableFilter &filter) {
				if (scan_pos >= result->out_map.size()) {
					throw InternalException("anofox_scenario: pushed filter references an unprojected column");
				}
				auto column_ref = make_uniq<BoundReferenceExpression>(output_types[scan_pos], scan_pos);
				auto filter_expr = filter.ToExpression(*column_ref);
				if (delta_filter) {
					auto conjunction = make_uniq<BoundConjunctionExpression>(ExpressionType::CONJUNCTION_AND);
					dc::Children(*conjunction).push_back(std::move(delta_filter));
					dc::Children(*conjunction).push_back(std::move(filter_expr));
					delta_filter = std::move(conjunction);
				} else {
					delta_filter = std::move(filter_expr);
				}
			});
		}
		unique_ptr<ExpressionExecutor> filter_executor;
		if (delta_filter) {
			filter_executor = make_uniq<ExpressionExecutor>(context, *delta_filter);
		}

		// Delta scan: _op + payload columns needed for outputs and keys
		vector<StorageIndex> delta_column_ids;
		vector<LogicalType> delta_types;
		delta_column_ids.emplace_back(ScenarioDelta::OP_COL);
		delta_types.push_back(LogicalType::VARCHAR);
		auto find_or_add_delta = [&](idx_t payload_col) -> idx_t {
			for (idx_t i = 1; i < delta_column_ids.size(); i++) {
				if (delta_column_ids[i].GetPrimaryIndex() == ScenarioDelta::PAYLOAD_START + payload_col) {
					return i;
				}
			}
			delta_column_ids.emplace_back(ScenarioDelta::PAYLOAD_START + payload_col);
			delta_types.push_back(
			    delta_table.GetColumn(LogicalIndex(ScenarioDelta::PAYLOAD_START + payload_col)).Type());
			return delta_column_ids.size() - 1;
		};
		// per output: position in the delta chunk, INVALID = NULL rowid,
		// INVALID-1 = origin constant 1
		constexpr idx_t DELTA_OUT_NULL = DConstants::INVALID_INDEX;
		const idx_t DELTA_OUT_ORIGIN = DConstants::INVALID_INDEX - 1;
		const idx_t DELTA_OUT_ROWNO = DConstants::INVALID_INDEX - 2;
		int64_t delta_rowno = 0;
		vector<idx_t> delta_pos_for_output;
		for (auto &col : input.column_indexes) {
			auto id = col.GetPrimaryIndex();
			if (col.IsRowIdColumn()) {
				delta_pos_for_output.push_back(DELTA_OUT_NULL); // delta rows: NULL rowid
			} else if (id == SCENARIO_ORIGIN_COLUMN_ID) {
				delta_pos_for_output.push_back(DELTA_OUT_ORIGIN);
			} else if (id == SCENARIO_ROWNO_COLUMN_ID) {
				delta_pos_for_output.push_back(DELTA_OUT_ROWNO);
			} else if (id >= SCENARIO_KEY_COLUMN_START) {
				auto k = id - SCENARIO_KEY_COLUMN_START;
				delta_pos_for_output.push_back(find_or_add_delta(bind_data.pk_columns[k]));
			} else {
				delta_pos_for_output.push_back(
				    find_or_add_delta(bind_data.entry.GetColumn(LogicalIndex(id)).Physical().index));
			}
		}
		vector<idx_t> delta_key_positions;
		for (auto pk_col : bind_data.pk_columns) {
			delta_key_positions.push_back(find_or_add_delta(pk_col));
		}

		DataChunk append_chunk;
		append_chunk.Initialize(Allocator::Get(context), output_types);
		idx_t append_count = 0;
		auto flush = [&]() {
			if (append_count == 0) {
				return;
			}
			append_chunk.SetChildCardinality(append_count);
			if (filter_executor) {
				SelectionVector sel(append_count);
				idx_t kept = filter_executor->SelectExpression(append_chunk, sel);
				if (kept == 0) {
					append_chunk.Reset();
					append_count = 0;
					return;
				}
				append_chunk.Slice(sel, kept);
			}
			result->visible_delta->Append(append_chunk);
			append_chunk.Reset();
			append_count = 0;
		};
		auto emit_delta_row = [&](DataChunk &chunk, idx_t row) {
			for (idx_t out_idx = 0; out_idx < delta_pos_for_output.size(); out_idx++) {
				auto pos = delta_pos_for_output[out_idx];
				if (pos == DELTA_OUT_NULL) {
					append_chunk.data[out_idx].SetValue(append_count, Value(LogicalType::ROW_TYPE));
				} else if (pos == DELTA_OUT_ORIGIN) {
					append_chunk.data[out_idx].SetValue(append_count, Value::TINYINT(1));
				} else if (pos == DELTA_OUT_ROWNO) {
					append_chunk.data[out_idx].SetValue(append_count, Value::BIGINT(delta_rowno++));
				} else {
					append_chunk.data[out_idx].SetValue(append_count, chunk.GetValue(pos, row));
				}
			}
			if (++append_count == STANDARD_VECTOR_SIZE) {
				flush();
			}
		};
		if (!bind_data.keyless && result->suppress_probe.Initialize(context, delta_table, bind_data.pk_columns)) {
			// Vectorized: emit the I/U rows chunk-wise; base rows are
			// suppressed by U/D key hash (exact check through the index)
			for (auto pos : delta_key_positions) {
				result->key_types.push_back(delta_types[pos]);
			}
			auto emit_delta_chunk = [&](DataChunk &chunk) {
				UnifiedVectorFormat op_format;
				dc::ToUnifiedFormat(chunk.data[0], chunk.size(), op_format);
				auto op_data = UnifiedVectorFormat::GetData<string_t>(op_format);
				SelectionVector sel(chunk.size());
				idx_t kept = 0;
				for (idx_t row = 0; row < chunk.size(); row++) {
					auto op = op_data[op_format.sel->get_index(row)].GetData()[0];
					if (op == 'I' || op == 'U') {
						sel.set_index(kept++, row);
					}
				}
				if (kept == 0) {
					return;
				}
				DataChunk out_chunk;
				out_chunk.InitializeEmpty(output_types);
				for (idx_t out_idx = 0; out_idx < delta_pos_for_output.size(); out_idx++) {
					auto pos = delta_pos_for_output[out_idx];
					auto &target = out_chunk.data[out_idx];
					if (pos == DELTA_OUT_NULL) {
						dc::ReferenceValue(target, Value(LogicalType::ROW_TYPE), kept);
					} else if (pos == DELTA_OUT_ORIGIN) {
						dc::ReferenceValue(target, Value::TINYINT(1), kept);
					} else if (pos == DELTA_OUT_ROWNO) {
						target.Sequence(delta_rowno, 1, kept);
						delta_rowno += NumericCast<int64_t>(kept);
					} else {
						target.Slice(chunk.data[pos], sel, kept);
					}
				}
				out_chunk.SetChildCardinality(kept);
				if (filter_executor) {
					SelectionVector filter_sel(kept);
					auto passed = filter_executor->SelectExpression(out_chunk, filter_sel);
					if (passed == 0) {
						return;
					}
					if (passed < kept) {
						out_chunk.Slice(filter_sel, passed);
					}
				}
				result->visible_delta->Append(out_chunk);
			};

			// #39 F11: a scan whose pushed filters pin every key column to a
			// few values (key = c, key IN (...)) resolves just those keys
			// through the delta index instead of scanning the whole delta
			vector<vector<Value>> point_values(bind_data.pk_columns.size());
			bool point_lookup = input.filters != nullptr;
			idx_t point_key_count = 1;
			for (idx_t k = 0; point_lookup && k < bind_data.pk_columns.size(); k++) {
				scenario_compat::ForEachTableFilter(*input.filters, [&](idx_t out_pos, const TableFilter &filter) {
					auto id = input.column_indexes[out_pos].GetPrimaryIndex();
					auto pk_logical = pk_to_logical(bind_data.pk_columns[k]);
					if (!point_values[k].empty() || (id != pk_logical && id != SCENARIO_KEY_COLUMN_START + k)) {
						return;
					}
					vector<Value> values;
					if (scenario_compat::PointFilterValues(filter, values)) {
						point_values[k] = std::move(values);
					}
				});
				point_key_count *= point_values[k].size();
				point_lookup = !point_values[k].empty() && point_key_count <= MAX_POINT_KEYS;
			}
			DataChunk point_keys;
			if (point_lookup) {
				// the cross product of the pinned values, cast to the key types
				point_keys.Initialize(Allocator::Get(context), result->key_types, point_key_count);
				for (idx_t row = 0; point_lookup && row < point_key_count; row++) {
					idx_t rest = row;
					for (idx_t k = 0; k < point_values.size(); k++) {
						auto &value = point_values[k][rest % point_values[k].size()];
						rest /= point_values[k].size();
						Value cast_value;
						string error;
						if (!dc::TryCastValue(value, result->key_types[k], cast_value, &error)) {
							point_lookup = false;
							break;
						}
						point_keys.data[k].SetValue(row, cast_value);
					}
				}
				point_keys.SetChildCardinality(point_key_count);
			}
			if (point_lookup) {
				vector<idx_t> positions;
				for (idx_t k = 0; k < result->key_types.size(); k++) {
					positions.push_back(k);
				}
				vector<char> ops;
				vector<row_t> row_ids;
				result->suppress_probe.Lookup(context, point_keys, positions, ops, row_ids);
				Vector hashes(LogicalType::HASH, point_key_count);
				HashKeyColumns(context, point_keys, positions, result->key_types, hashes);
				auto hash_data = FlatVector::GetData<hash_t>(hashes);
				unordered_set<string> seen;
				DataChunk fetched;
				fetched.Initialize(Allocator::Get(context), delta_types);
				for (idx_t row = 0; row < point_key_count; row++) {
					if (ops[row] == '\0' || !seen.insert(ScenarioDelta::MakeKey(point_keys, row, positions)).second) {
						continue; // no delta row, or a duplicate IN value
					}
					if (ops[row] == 'U' || ops[row] == 'D') {
						result->suppress_hashes.Insert(hash_data[row]);
					}
					if (ops[row] == 'I' || ops[row] == 'U') {
						result->suppress_probe.FetchRow(context, row_ids[row], delta_column_ids, fetched);
						emit_delta_chunk(fetched);
					}
				}
				result->hash_prefilter = result->probe_suppression = result->suppress_hashes.Count() > 0;
			} else {
				Value limit_setting;
				idx_t hash_limit = DEFAULT_SUPPRESSION_HASH_LIMIT;
				if (context.TryGetCurrentSetting("anofox_scenario_suppression_hash_limit", limit_setting) &&
				    !limit_setting.IsNull()) {
					hash_limit = UBigIntValue::Get(limit_setting.DefaultCastAs(LogicalType::UBIGINT));
				}
				bool has_replacements = false;
				bool hashing = hash_limit > 0;
				Vector hashes(LogicalType::HASH, STANDARD_VECTOR_SIZE);
				ScenarioDelta::ScanTableChunks(
				    context, delta_table, std::move(delta_column_ids), delta_types, [&](DataChunk &chunk) {
					    UnifiedVectorFormat op_format;
					    dc::ToUnifiedFormat(chunk.data[0], chunk.size(), op_format);
					    auto op_data = UnifiedVectorFormat::GetData<string_t>(op_format);
					    bool hashed = false;
					    for (idx_t row = 0; row < chunk.size(); row++) {
						    auto op = op_data[op_format.sel->get_index(row)].GetData()[0];
						    if (op != 'U' && op != 'D') {
							    continue;
						    }
						    has_replacements = true;
						    if (!hashing) {
							    continue;
						    }
						    if (!hashed) {
							    HashKeyColumns(context, chunk, delta_key_positions, result->key_types, hashes);
							    hashed = true;
						    }
						    result->suppress_hashes.Insert(FlatVector::GetData<hash_t>(hashes)[row]);
						    if (result->suppress_hashes.Count() > hash_limit) {
							    // too many keys to hold: probe every base row instead
							    hashing = false;
							    result->suppress_hashes.Clear();
						    }
					    }
					    emit_delta_chunk(chunk);
				    });
				result->probe_suppression = has_replacements;
				result->hash_prefilter = has_replacements && hashing;
			}
		} else if (!bind_data.keyless) {
			ScenarioDelta::ScanTableRows(
			    context, delta_table, std::move(delta_column_ids), delta_types, [&](DataChunk &chunk, idx_t row) {
				    auto op = chunk.GetValue(0, row).GetValue<string>()[0];
				    // Suppression keys come from ALL U/D rows, independent of any
				    // pushed filter (a filtered-out update still hides its base row)
				    if (op == 'U' || op == 'D') {
					    if (!delta_key_positions.empty()) {
						    result->suppressed_keys.insert(
						        ScenarioDelta::MakeKey(chunk, row, delta_key_positions));
					    }
				    }
				    if (op == 'I' || op == 'U') {
					    emit_delta_row(chunk, row);
				    }
				    return true;
			    });
		} else {
			// Bag changelog: aggregate I/D multiplicities per value, then emit
			// the positive nets as scenario rows and turn the negative nets
			// into a base-side suppression budget
			// (a pre-v0.4.1 delta that could not be upgraded has no _count:
			// each of its rows is one inserted copy)
			auto delta_count_column = ScenarioDelta::CountColumnIndex(delta_table);
			optional_idx count_pos;
			if (delta_count_column.IsValid()) {
				count_pos = delta_column_ids.size();
				delta_column_ids.emplace_back(delta_count_column.GetIndex());
				delta_types.push_back(LogicalType::BIGINT);
			}
			struct BagEntry {
				int64_t net = 0;
				vector<Value> row_values; // delta scan layout, for emission
			};
			unordered_map<string, BagEntry> bag;
			auto column_count = delta_column_ids.size();
			ScenarioDelta::ScanTableRows(
			    context, delta_table, std::move(delta_column_ids), delta_types, [&](DataChunk &chunk, idx_t row) {
				    auto op = chunk.GetValue(0, row).GetValue<string>()[0];
				    int64_t count =
				        count_pos.IsValid() ? chunk.GetValue(count_pos.GetIndex(), row).GetValue<int64_t>() : 1;
				    auto key = ScenarioDelta::MakeKey(chunk, row, delta_key_positions);
				    auto &bag_entry = bag[key];
				    bag_entry.net += (op == 'I') ? count : -count;
				    if (bag_entry.row_values.empty()) {
					    for (idx_t col = 0; col < column_count; col++) {
						    bag_entry.row_values.push_back(chunk.GetValue(col, row));
					    }
				    }
				    return true;
			    });
			DataChunk value_chunk;
			value_chunk.Initialize(Allocator::Get(context), delta_types);
			for (auto &bag_pair : bag) {
				if (bag_pair.second.net > 0) {
					value_chunk.Reset();
					for (idx_t col = 0; col < column_count; col++) {
						value_chunk.data[col].SetValue(0, bag_pair.second.row_values[col]);
					}
					value_chunk.SetChildCardinality(1);
					for (int64_t n = 0; n < bag_pair.second.net; n++) {
						emit_delta_row(value_chunk, 0);
					}
				} else if (bag_pair.second.net < 0) {
					result->suppress_budget[bag_pair.first] = NumericCast<idx_t>(-bag_pair.second.net);
				}
			}
		}
		flush();
		result->next_rowno = delta_rowno;
		if (result->visible_delta->Count() > 0) {
			result->visible_delta->InitializeScan(result->delta_parallel_state);
			result->has_visible_delta = true;
		}
		if (bind_data.keyless && !result->suppress_budget.empty()) {
			// the budget is consumed while scanning; keep that single-threaded
			result->max_threads = 1;
		}
	}
	// keyless rowid filters: in storage only when no budget is consumed;
	// otherwise after suppression, or a filter would pick which copy the
	// budget swallows (#39 F2)
	for (auto &deferred : deferred_rowid_filters) {
		auto &filter = scenario_compat::GetTableFilter(*input.filters, deferred.first);
		if (result->suppress_budget.empty()) {
			scenario_compat::PushTableFilter(result->base_filters, deferred.second,
			                                 scenario_compat::CopyTableFilter(filter));
		} else {
			AddPostFilter(*result, filter, LogicalType::ROW_TYPE, deferred.first);
		}
	}
	return std::move(result);
}

unique_ptr<LocalTableFunctionState> ScenarioScanInitLocal(ExecutionContext &context, TableFunctionInitInput &input,
                                                          GlobalTableFunctionState *global_state) {
	auto &bind_data = input.bind_data->Cast<ScenarioScanBindData>();
	auto &gstate = global_state->Cast<ScenarioScanGlobalState>();
	auto result = make_uniq<ScenarioScanLocalState>();
	if (bind_data.base_is_duck) {
		auto storage_ids = gstate.storage_ids;
		optional_ptr<TableFilterSet> base_filters;
		if (scenario_compat::HasTableFilters(gstate.base_filters)) {
			base_filters = &gstate.base_filters;
		}
		result->scan_state.Initialize(std::move(storage_ids), context.client, base_filters);
	}
	result->base_done = gstate.base_side_disabled;
	if (gstate.needs_projection) {
		result->scan_chunk.Initialize(Allocator::Get(context.client), gstate.scan_types);
	}
	result->delta_done = !gstate.has_visible_delta;
	if (gstate.post_filter) {
		result->post_filter_executor = make_uniq<ExpressionExecutor>(context.client, *gstate.post_filter);
	}
	return std::move(result);
}

bool EmitBaseChunk(ClientContext &context, ScenarioScanGlobalState &gstate, ScenarioScanLocalState &lstate,
                   DataChunk &output, DataChunk &scan_target);

void ScenarioScanExecute(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &bind_data = input.bind_data->Cast<ScenarioScanBindData>();
	auto &gstate = input.global_state->Cast<ScenarioScanGlobalState>();
	auto &lstate = input.local_state->Cast<ScenarioScanLocalState>();

	// 1. stream the visible delta rows (parallel collection scan)
	if (!lstate.delta_done) {
		if (gstate.visible_delta->Scan(gstate.delta_parallel_state, lstate.delta_local_state, output) &&
		    output.size() > 0) {
			return;
		}
		lstate.delta_done = true;
		output.Reset();
	}

	// 2. stream the base, masking suppressed keys
	auto &scan_target = gstate.needs_projection ? lstate.scan_chunk : output;
	if (bind_data.base_is_duck) {
		if (lstate.base_done) {
			return;
		}
		auto &data_table = bind_data.base_entry.GetStorage();
		auto &transaction = DuckTransaction::Get(context, bind_data.base_entry.catalog);
		if (!lstate.primed) {
			lstate.primed = true;
			if (!scenario_compat::ParallelScanHasMore(
			        data_table.NextParallelScan(context, gstate.parallel_state, lstate.scan_state))) {
				lstate.base_done = true;
				return;
			}
		}
		while (true) {
			// Always reset: an exhausted scan leaves the chunk untouched, and
			// a stale non-empty chunk would loop forever when the previous
			// iteration was fully suppressed
			scan_target.Reset();
			data_table.Scan(transaction, scan_target, lstate.scan_state);
			if (scan_target.size() == 0) {
				if (!scenario_compat::ParallelScanHasMore(
				        data_table.NextParallelScan(context, gstate.parallel_state, lstate.scan_state))) {
					lstate.base_done = true;
					output.SetChildCardinality(0);
					return;
				}
				continue;
			}
			if (!EmitBaseChunk(context, gstate, lstate, output, scan_target)) {
				continue; // whole chunk suppressed; scan on
			}
			return;
		}
	}
	// foreign base: single-threaded
	if (gstate.foreign_exhausted) {
		return;
	}
	while (true) {
		scan_target.Reset();
		TableFunctionInput foreign_input(bind_data.foreign_bind.get(), gstate.foreign_local.get(),
		                                 gstate.foreign_global.get());
		bind_data.foreign_function.function(context, foreign_input, scan_target);
		if (scan_target.size() == 0) {
			gstate.foreign_exhausted = true;
			output.SetChildCardinality(0);
			return;
		}
		if (!EmitBaseChunk(context, gstate, lstate, output, scan_target)) {
			continue;
		}
		return;
	}
}

//! Apply suppression + projection to a scanned base chunk; false = fully suppressed
bool EmitBaseChunk(ClientContext &context, ScenarioScanGlobalState &gstate, ScenarioScanLocalState &lstate,
                   DataChunk &output, DataChunk &scan_target) {
	idx_t count = scan_target.size();
	if (gstate.probe_suppression) {
		// a base row is hidden when the delta holds a U/D row for its key
		vector<char> ops;
		vector<row_t> row_ids;
		SelectionVector sel(count);
		idx_t kept = 0;
		if (gstate.hash_prefilter) {
			// only rows whose key hash is a U/D key hash can be suppressed;
			// confirm those few through the index
			Vector hashes(LogicalType::HASH, count);
			HashKeyColumns(context, scan_target, gstate.key_positions, gstate.key_types, hashes);
			auto hash_data = FlatVector::GetData<hash_t>(hashes);
			SelectionVector hit_sel(count);
			idx_t hits = 0;
			for (idx_t i = 0; i < count; i++) {
				if (gstate.suppress_hashes.Contains(hash_data[i])) {
					hit_sel.set_index(hits++, i);
				}
			}
			if (hits > 0) {
				DataChunk hit_chunk;
				hit_chunk.InitializeEmpty(scan_target.GetTypes());
				hit_chunk.Slice(scan_target, hit_sel, hits);
				gstate.suppress_probe.Lookup(context, hit_chunk, gstate.key_positions, ops, row_ids);
				vector<bool> suppressed(count, false);
				for (idx_t h = 0; h < hits; h++) {
					suppressed[hit_sel.get_index(h)] = ops[h] == 'U' || ops[h] == 'D';
				}
				for (idx_t i = 0; i < count; i++) {
					if (!suppressed[i]) {
						sel.set_index(kept++, i);
					}
				}
			} else {
				kept = count;
			}
		} else {
			gstate.suppress_probe.Lookup(context, scan_target, gstate.key_positions, ops, row_ids);
			for (idx_t i = 0; i < count; i++) {
				if (ops[i] != 'U' && ops[i] != 'D') {
					sel.set_index(kept++, i);
				}
			}
		}
		if (kept == 0) {
			return false;
		}
		if (kept < count) {
			scan_target.Slice(sel, kept);
			count = kept;
		}
	} else if (!gstate.suppressed_keys.empty()) {
		SelectionVector sel(count);
		idx_t kept = 0;
		for (idx_t i = 0; i < count; i++) {
			auto key = ScenarioDelta::MakeKey(scan_target, i, gstate.key_positions);
			if (gstate.suppressed_keys.find(key) == gstate.suppressed_keys.end()) {
				sel.set_index(kept++, i);
			}
		}
		if (kept == 0) {
			return false;
		}
		scan_target.Slice(sel, kept);
		count = kept;
	}
	if (!gstate.suppress_budget.empty()) {
		// keyless bag mode: swallow up to <budget> base copies of each value
		// (single-threaded by construction, so plain decrements are safe)
		SelectionVector sel(count);
		idx_t kept = 0;
		for (idx_t i = 0; i < count; i++) {
			auto key = ScenarioDelta::MakeKey(scan_target, i, gstate.key_positions);
			auto budget = gstate.suppress_budget.find(key);
			if (budget != gstate.suppress_budget.end() && budget->second > 0) {
				budget->second--;
				continue;
			}
			sel.set_index(kept++, i);
		}
		if (kept == 0) {
			return false;
		}
		scan_target.Slice(sel, kept);
		count = kept;
	}
	if (gstate.needs_projection) {
		for (idx_t out_idx = 0; out_idx < gstate.out_map.size(); out_idx++) {
			auto &mapping = gstate.out_map[out_idx];
			if (mapping.is_rowno) {
				auto start = gstate.next_rowno.fetch_add(NumericCast<int64_t>(count));
				output.data[out_idx].Sequence(start, 1, count);
			} else if (mapping.scan_pos == DConstants::INVALID_INDEX) {
				// __scenario_origin: base rows are origin 0
				dc::ReferenceValue(output.data[out_idx], Value::TINYINT(0), count);
			} else {
				output.data[out_idx].Reference(lstate.scan_chunk.data[mapping.scan_pos]);
			}
		}
		output.SetChildCardinality(count);
	}
	if (lstate.post_filter_executor) {
		// without a projection, output is the scan chunk itself
		SelectionVector sel(count);
		idx_t kept = lstate.post_filter_executor->SelectExpression(output, sel);
		if (kept == 0) {
			output.Reset();
			return false;
		}
		if (kept < count) {
			output.Slice(sel, kept);
		}
	}
	return true;
}

//! The scenario table entry: the identity the planner must see (GetTable)
TableCatalogEntry &ScenarioScanTable(const FunctionData &bind_data) {
	return bind_data.Cast<ScenarioScanBindData>().entry;
}

//! The common-subplan optimizer dedups operators by their SERIALIZED form.
//! Without a serializer two scans of the same-named table in DIFFERENT
//! scenarios are byte-identical and get silently merged (both sides then
//! return the first world's rows). Serializing the scenario identity keeps
//! them distinct; plans are never deserialized (statement caching is off).
//! (FUNCTION: TableFunction on 1.5.6, BoundTableFunction on 2.0 - deduced
//! from the callback type it is assigned to)
template <class FUNCTION>
void ScenarioScanSerialize(Serializer &serializer, const optional_ptr<FunctionData> bind_data,
                           const FUNCTION &function) {
	auto &data = bind_data->Cast<ScenarioScanBindData>();
	serializer.WriteProperty(100, "scenario_catalog", dc::Str(data.entry.catalog.GetName()));
	serializer.WriteProperty(101, "schema", dc::Str(data.entry.ParentSchema().name));
	serializer.WriteProperty(102, "table", dc::Str(data.entry.name));
}

template <class FUNCTION>
unique_ptr<FunctionData> ScenarioScanDeserialize(Deserializer &deserializer, FUNCTION &function) {
	throw NotImplementedException("scenario table scans cannot be deserialized - they rebind per transaction");
}

} // namespace

TableFunction ScenarioScanFunction::GetFunction(ClientContext &context, ScenarioTableEntry &entry,
                                                unique_ptr<FunctionData> &bind_data) {
	TableFunction function("scenario_scan", {}, ScenarioScanExecute);
	function.init_global = ScenarioScanInitGlobal;
	function.init_local = ScenarioScanInitLocal;
	scenario_compat::SetScanTable<ScenarioScanTable>(function);
	function.serialize = ScenarioScanSerialize;
	function.deserialize = ScenarioScanDeserialize;
	function.projection_pushdown = true;

	auto &scenario_catalog = entry.GetScenarioCatalog();
	auto &host_catalog = scenario_catalog.GetHostCatalog(context);
	auto delta_table =
	    ScenarioDelta::TryGetDeltaTable(context, host_catalog, scenario_catalog.scenario_id, ScenarioDelta::LogicalName(entry));
	if (delta_table) {
		// the delta mirrors the table column for column; a base schema change
		// that did not reach it (#62) gets a clear error, not a misread
		ScenarioDelta::ThrowIfShapeDiffers(scenario_catalog.scenario_name, ScenarioDelta::LogicalName(entry),
		                                   *delta_table, true, entry.GetColumns());
	}
	auto result = make_uniq<ScenarioScanBindData>(entry, entry.base_entry, delta_table, entry.IdentityColumns());
	result->keyless = entry.key_columns.empty();
	result->base_is_duck = entry.base_entry.IsDuckTable();
	// WP2.1: duck bases honor pushed filters on both merge sides; foreign
	// scans cannot be trusted to apply someone else's filters, so pushdown
	// stays off there (the engine filters above the scan instead)
	function.filter_pushdown = result->base_is_duck;
	if (!result->base_is_duck) {
		// Phase 4: bind the foreign base's own scan; versioned bases
		// (DuckLake) are pinned to the scenario's creation time
		unique_ptr<BoundAtClause> at_clause;
		auto &base_catalog = scenario_catalog.GetBaseCatalog(context);
		if (base_catalog.GetCatalogType() == "ducklake") {
			// created_at is a UTC instant: pass it as TIMESTAMPTZ, a naive
			// TIMESTAMP is read in the session's TimeZone
			at_clause = make_uniq<BoundAtClause>(
			    "timestamp", Value::TIMESTAMPTZ(timestamp_tz_t(scenario_catalog.created_at)));
		}
		EntryLookupInfo foreign_lookup(CatalogType::TABLE_ENTRY, dc::EntryName(dc::Str(entry.base_entry.name)),
		                               at_clause.get(), QueryErrorContext());
		result->foreign_function = entry.base_entry.GetScanFunction(context, result->foreign_bind, foreign_lookup);
	}
	bind_data = std::move(result);
	return function;
}

} // namespace duckdb
