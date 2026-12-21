//===----------------------------------------------------------------------===//
//                         anofox-scenario
//
// catalog/scenario_registry.hpp
//
// Registry v2: one lazily-created table in the host catalog that records all
// scenarios. All operations run in the caller's transaction through the
// catalog / DataTable APIs -- never through a side connection.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "catalog/scenario_macros.hpp"

namespace duckdb {

class Catalog;
class ClientContext;
class DuckTableEntry;

//! One row of __anofox_scenario.registry
struct ScenarioRegistryEntry {
	int64_t scenario_id = -1;
	string name;
	//! 'delta' (default) or 'materialized' (Phase 2)
	string mode = "delta";
	bool frozen = false;
	//! -1 = no parent
	int64_t parent_id = -1;
	//! -1 = no base snapshot recorded (Phase 4: DuckLake bases)
	int64_t base_snapshot_id = -1;
	timestamp_t created_at;
	//! Phase 6: set when the scenario has been merged back into base
	timestamp_t merged_at = timestamp_t(0);
	bool has_merged_at = false;
	string description;
	bool has_description = false;
	//! Phase 4: catalog whose tables are the scenario's base ("" = host default)
	string base_catalog;
};

//! Static helpers around the registry table. The physical layout is
//! __anofox_scenario.registry / __anofox_scenario.registry_seq in the host
//! catalog; created lazily by the first scenario_create.
class ScenarioRegistry {
public:
	static constexpr const char *SCHEMA_NAME = "__anofox_scenario";
	static constexpr const char *TABLE_NAME = "registry";
	static constexpr const char *SEQUENCE_NAME = "registry_seq";
	//! Declared row identity per (scenario, table): one row per table whose
	//! key was declared (scenario_create / scenario_refresh key_columns :=).
	//! Created lazily, like the registry, in the caller's transaction (#34)
	static constexpr const char *TABLES_TABLE_NAME = "scenario_tables";

	//! Scenario state lives in the host database: refuse a scenario function
	//! that would change it while the host is read-only - attached READ_ONLY,
	//! or the whole instance opened with access_mode = READ_ONLY (its default
	//! database is then attached read-only too). The catalog API the verbs
	//! write through does not check this itself (#66). Same message as a
	//! write through an attached scenario.
	static void ThrowIfHostReadOnly(Catalog &host_catalog, const string &scenario_name);
	//! Create schema + sequence + registry table if they do not exist yet.
	//! Runs in the caller's transaction.
	static void EnsureExists(ClientContext &context, Catalog &host_catalog);
	//! True if the registry table exists in the host catalog.
	static bool Exists(ClientContext &context, Catalog &host_catalog);

	//! Look up a scenario by name; returns nullptr when the registry or the
	//! scenario does not exist.
	static unique_ptr<ScenarioRegistryEntry> Lookup(ClientContext &context, Catalog &host_catalog,
	                                                const string &name);
	//! Look up a scenario by id; returns nullptr when not found.
	static unique_ptr<ScenarioRegistryEntry> LookupById(ClientContext &context, Catalog &host_catalog, int64_t id);
	//! List all scenarios.
	static vector<ScenarioRegistryEntry> List(ClientContext &context, Catalog &host_catalog);

	//! Allocate the next scenario id from the registry sequence.
	static int64_t NextId(ClientContext &context, Catalog &host_catalog);
	//! Append a registry row in the caller's transaction.
	static void Insert(ClientContext &context, Catalog &host_catalog, const ScenarioRegistryEntry &entry);
	//! Delete the registry row for the given scenario id.
	static void Delete(ClientContext &context, Catalog &host_catalog, int64_t scenario_id);
	//! Flip the frozen flag for the given scenario id.
	static void SetFrozen(ClientContext &context, Catalog &host_catalog, int64_t scenario_id, bool frozen);
	//! Phase 6: mark a scenario merged (frozen = true, merged_at = now).
	static void MarkMerged(ClientContext &context, Catalog &host_catalog, int64_t scenario_id);
	//! True if any scenario records the given id as its parent.
	static bool HasChildren(ClientContext &context, Catalog &host_catalog, int64_t scenario_id);

	//===--------------------------------------------------------------===//
	// __anofox_scenario.scenario_tables (declared keys, #34)
	//===--------------------------------------------------------------===//
	//! The declared key of a scenario table (logical name), if one is recorded
	static bool LookupDeclaredKey(ClientContext &context, Catalog &host_catalog, int64_t scenario_id,
	                              const string &table_name, vector<string> &key_columns);
	//! Every declared key of a scenario: logical table name -> key column names
	static map<string, vector<string>> ListDeclaredKeys(ClientContext &context, Catalog &host_catalog,
	                                                   int64_t scenario_id);
	//! Record a declared key (creates scenario_tables on first use); the
	//! caller has checked that none is recorded for the table yet.
	//! scenario_name only names the scenario in errors
	static void InsertDeclaredKey(ClientContext &context, Catalog &host_catalog, int64_t scenario_id,
	                              const string &scenario_name, const string &table_name,
	                              const vector<string> &key_columns);
	//! Remove every declared key of a scenario (scenario_drop)
	static void DeleteDeclaredKeys(ClientContext &context, Catalog &host_catalog, int64_t scenario_id);
	//! Replace the recorded declared key of one table (re-declaring a key
	//! whose column vanished from the base)
	static void ReplaceDeclaredKey(ClientContext &context, Catalog &host_catalog, int64_t scenario_id,
	                               const string &table_name, const vector<string> &key_columns);

private:
	static optional_ptr<DuckTableEntry> GetRegistryTable(ClientContext &context, Catalog &host_catalog);
	static DuckTableEntry &GetRegistryTableOrThrow(ClientContext &context, Catalog &host_catalog);
	static optional_ptr<DuckTableEntry> GetTablesTable(ClientContext &context, Catalog &host_catalog);
	//! Create scenario_tables if it does not exist yet (caller's transaction)
	static DuckTableEntry &EnsureTablesTable(ClientContext &context, Catalog &host_catalog,
	                                         const string &scenario_name);
	//! The declared keys of a scenario, cached per transaction (ScenarioClientState)
	static shared_ptr<const map<string, vector<string>>> LoadDeclaredKeys(ClientContext &context,
	                                                                      Catalog &host_catalog, int64_t scenario_id);
	//! Delete the given scenario_tables rows (caller's transaction)
	static void DeleteDeclaredKeyRows(ClientContext &context, Catalog &host_catalog, DuckTableEntry &table,
	                                  const vector<row_t> &row_ids);
};

//! Per-connection state of the extension (a ClientContextState)
class ScenarioClientState : public ClientContextState {
public:
	static ScenarioClientState &Get(ClientContext &context);

	//! Serializes the write registrations and delta creations of this
	//! connection's scenario sinks: their global states initialize on worker
	//! threads in parallel, and MetaTransaction::ModifyDatabase /
	//! DuckTransaction::SetModifications are not synchronized. Both are
	//! per-transaction state, so a lock per connection suffices: first writes
	//! of different connections (or databases) do not serialize
	mutex write_lock;
	//! Serializes the Sink calls of this connection's scenario DML sinks. The
	//! actions of one MERGE INTO are separate sinks over the same delta; on
	//! DuckDB 2.0 they run as concurrent pipelines (fed through broadcast
	//! exchanges), and transaction-local appends to one table, like the
	//! statement's double-touch tracking, are not thread-safe.
	mutex sink_lock;

	//! The declared keys of one scenario as this transaction sees them,
	//! loaded once per (transaction, host, scenario): a table entry is built
	//! per table and transaction, and scanning scenario_tables for each of
	//! them would cost O(tables x declarations) per enumeration. A
	//! transaction's snapshot only changes through its own writes, which
	//! invalidate the cache (Insert/ReplaceDeclaredKey, DeleteDeclaredKeys)
	using DeclaredKeys = map<string, vector<string>>;
	shared_ptr<const DeclaredKeys> GetDeclaredKeys(ClientContext &context, Catalog &host_catalog, int64_t scenario_id,
	                                               const std::function<DeclaredKeys()> &load);
	void Invalidate(ClientContext &context, Catalog &host_catalog, int64_t scenario_id);

	//! The macro overlay rows of one scenario (ScenarioMacros), cached like the
	//! declared keys: a function lookup through a scenario consults them, and
	//! after USE <scenario> that is every function name of every statement
	using MacroRows = vector<ScenarioMacroRow>;
	shared_ptr<const MacroRows> GetMacroRows(ClientContext &context, Catalog &host_catalog, int64_t scenario_id,
	                                         const std::function<MacroRows()> &load);
	//! A macro write of this connection: drop the cached rows and bump the
	//! generation, so cached macro entries are rebuilt and prepared
	//! statements rebind (ScenarioCatalog::GetCatalogVersion)
	void InvalidateMacros(ClientContext &context, Catalog &host_catalog, int64_t scenario_id);
	//! Bumped by every macro write of this connection
	atomic<idx_t> macro_generation {0};

	//! Tracks DuckDB's 3-step TransformAndMaterializeAlter rewrite for
	//! `ALTER TABLE ... ADD COLUMN col <type> DEFAULT <non-literal-expr>`:
	//! 1) ADD COLUMN ... DEFAULT NULL, 2) UPDATE, 3) ALTER ... SET DEFAULT <expr>.
	struct PendingAddedDefault {
		enum class Stage : uint8_t { NONE, EXPECT_UPDATE, EXPECT_SET_DEFAULT };
		Stage stage = Stage::NONE;
		string catalog;
		string schema;
		string table;
		string column;
	};
	PendingAddedDefault pending_added_default;

	void TransactionRollback(MetaTransaction &transaction, ClientContext &context) override {
		pending_added_default.stage = PendingAddedDefault::Stage::NONE;
	}

	//! Write attribution (#31): a scenario writes only the HOST database (its
	//! sinks register it at execution, ScenarioCatalog::MarkHostWrite), so a
	//! DML statement must not register the scenario catalog as a modified
	//! database - MetaTransaction allows one per transaction, which would
	//! forbid host and scenario writes in one transaction. DuckDB 1.5.6's
	//! binder skips the registration for the temporary-flagged scenario table
	//! entries; 2.0's registers every DML target, so the scenario entries are
	//! demoted to reads here, once the statement is prepared. A no-op where
	//! the binder never registered them.
	bool CanRequestRebind() override {
		return true;
	}
	//!
	//! It also runs the internal-schema guard (#55, ScenarioInternalGuard) on
	//! every planned statement
	RebindQueryInfo OnFinalizePrepare(ClientContext &context, PreparedStatementData &prepared,
	                                  PreparedStatementMode mode) override;

private:
	mutex cache_lock;
	transaction_t cache_transaction = DConstants::INVALID_INDEX;
	map<pair<idx_t, int64_t>, shared_ptr<const DeclaredKeys>> cache;
	map<pair<idx_t, int64_t>, shared_ptr<const MacroRows>> macro_cache;
	void ResetIfStale(ClientContext &context);
};

} // namespace duckdb
