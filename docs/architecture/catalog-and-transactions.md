> **Architecture (Stream 2)** · [Docs Hub](../README.md) · [User Guides (Stream 1)](../guide/01-getting-started.md) · [API Reference](../API_REFERENCE.md)

# Catalog, Write Attribution & Transaction Pipeline

> **See in practice:** [01 Getting Started](../guide/01-getting-started.md) · [05 Snapshots & Audit](../guide/05-snapshots-macros-and-audit.md) · Tests: `attach_txn.test`, `attach_mixed_txn.test`, `attach_internal_guard.test`, `attach_write_checks.test`

---

## Why a Catalog Extension

`anofox-scenario` registers a DuckDB `StorageExtension` named `"scenario"`, so
`ATTACH 'name' (TYPE scenario)` produces a real `ScenarioCatalog`:

- **Ordinary SQL works** for attached-catalog reads and DML (`SELECT`, `INSERT`, `UPDATE`,
  `DELETE`, `MERGE INTO`, `ON CONFLICT`, joins, CTEs, prepared statements) without a custom
  optimizer rule. *(Tier 3/4 `bind_replace` functions add AST/SQL rewriting on top; see
  [4-Tier SQL Syntax & WHAT IF](sql-syntax-and-what-if.md).)*
- **Transactions ride the host's.** Scenario DML physically writes `__anofox_scenario` in the
  host database inside the caller's `DuckTransaction`. `ROLLBACK`, commit, WAL, and write-write
  conflict detection are inherited verbatim.
- **Per-transaction entries & catalog version.** Scenario table and macro entries are built
  for the current transaction and cached inside `ScenarioTransaction`. When invalidated, stale
  entries are **retired** (kept alive for the transaction) rather than freed so bound physical
  plans never dangle.

### `ScenarioCatalog::GetCatalogVersion` 3-Tuple

`ScenarioCatalog::GetCatalogVersion` folds three values into the version DuckDB checks before
reusing a prepared statement:
1. the host catalog's version (tracks base DDL and lazy-delta creation),
2. `ScenarioTransaction::serial` (re-binds prepared statements in each new transaction), and
3. `ScenarioClientState::macro_generation` (invalidates on macro `CREATE`/`DROP`).

Write checks (read-only transaction, `READ_ONLY` attach, read-only host, frozen flag) run at
**execution** inside `BeginWrite`, never at `PREPARE`.

### Multi-Schema Mirroring & Views

`ScenarioCatalog` mirrors **every** non-internal, non-`__anofox_scenario` schema of its base
source (not just `main`). `ScenarioSchemaEntry` mirrors both base tables and views
(`GetOrCreateViewEntry`), rejects table/schema DDL with `ThrowScenarioDDLError`, and handles
macro overlay DDL (`CreateFunction`, `DropEntry`, `LookupEntry`).

---

## Unified `ScenarioClientState::OnFinalizePrepare` Pipeline

Every connection attaches a `ScenarioClientState` (`ExtensionCallback::OnConnectionOpened`,
plus retroactive attachment for connections already open at `LOAD` via
`ConnectionManager::GetConnectionList`). Three subsystems execute in strict order inside
`OnFinalizePrepare` (`src/catalog/scenario_registry.cpp`):

1. **`ScenarioInternalGuard::Check` (#55):** walks the physical plan and throws a
   `PermissionException` on any SQL operator writing to or altering `__anofox_scenario`.
2. **`ScenarioBaseSchemaChange::WrapPlan` (#62):** wraps base `ALTER TABLE` / `DROP TABLE`
   plans in `PhysicalScenarioBaseChange` so `ADD COLUMN` widens internal tables atomically and
   destructive shape changes with unmerged deltas are refused at execution.
3. **DuckDB 2.0 write-attribution demotion:** demotes scenario catalogs that 2.0 binders
   registered as modified (for `INSERT`/`UPDATE`/`DELETE`/`MERGE` and macro `CREATE`/`DROP`)
   to reads so `BeginWrite` attributes the physical write to the host database instead.

---

## Write Attribution (DuckDB 1.5 vs. 2.0)

DuckDB allows one modified attached database per transaction (`MetaTransaction::ModifyDatabase`).
Because scenario rows physically land in the host database, attributing writes to the scenario
catalog would break mixed transactions (`BEGIN; INSERT INTO main.t ...; UPDATE s.t ...; COMMIT;`).

- **DuckDB 1.5.6:** `ScenarioTableEntry` sets `temporary = true` on the binder entry returned
  by `LookupEntry` (skipping `RegisterDBModify`). Enumeration (`ScenarioSchemaEntry::Scan`)
  caches a separate non-temporary entry in `enumeration_entries` so `duckdb_tables()`,
  `information_schema`, and `SHOW TABLES` still report `BASE TABLE`.
- **DuckDB 2.0:** binders register every DML and macro target as modified regardless of
  `temporary`. Stage 3 of `OnFinalizePrepare` demotes scenario catalogs to reads (preserving
  catalog identity so prepared statements still re-bind on catalog changes).
- **`BeginWrite` (`write_lock`):** executes inside `GetGlobalSinkState` (serialized per
  connection because `PipelineInitializeTask`s run in parallel), checks `ThrowIfNotWritable`,
  and calls `MarkHostWrite` → `ModifyDatabase(host)`.
- **`COPY FROM DATABASE ... TO <scenario>`** is the one statement registering the scenario
  catalog directly; `GetOrCreateWriteDelta` handles it by creating the delta through a
  context-less host `CatalogTransaction`.
- **Mutating verbs** (`scenario_create`, `scenario_create_attach`, `scenario_drop`,
  `scenario_freeze`, `scenario_unfreeze`, `scenario_merge`, `scenario_refresh`,
  `scenario_migrate`) call `ScenarioRegistry::ThrowIfHostReadOnly` first — before any lookup
  or DuckLake commit (#66).

---

## Host Catalog Unwrapping (`ResolveHostCatalog`)

When `USE <alias>` or `USE SCENARIO <alias>` is active, `DatabaseManager::GetDefaultDatabase`
points to the `ScenarioCatalog` rather than the host database.
`ScenarioCatalog::ResolveHostCatalog(ClientContext &)` unwraps
`ScenarioCatalog::host_catalog_name` across every host-lookup site:
- `src/lifecycle/scenario_lifecycle.cpp`
- `src/lifecycle/scenario_diff.cpp`
- `src/lifecycle/scenario_merge.cpp`
- `src/lifecycle/scenario_migrate.cpp`
- `src/lifecycle/scenario_syntax.cpp`
- `src/catalog/scenario_macros.cpp`
- `src/catalog/scenario_storage_extension.cpp`

Unqualified table names resolve to the active scenario while `SHOW SCENARIOS`,
`DIFF SCENARIO`, `PREVIEW MERGE SCENARIO`, `MERGE SCENARIO`, Tier 3/4 functions, and all
`scenario_*()` verbs continue to target the host registry transparently.

---

## Internal-Schema Guard (#55)

Every internal write performed by the extension uses the C++ catalog / `DataTable` APIs (and
DuckLake merge writes only the lake + temp tables), never SQL against `__anofox_scenario`.
Therefore `ScenarioInternalGuard::Check` (`src/catalog/scenario_internal_guard.cpp`) rejects
any SQL operator targeting `__anofox_scenario` in any catalog:

- DML: `PhysicalInsert` / `PhysicalBatchInsert` (covers `INSERT`, `COPY ... FROM`, `CTAS`),
  `PhysicalUpdate`, `PhysicalDelete` (covers `TRUNCATE`), `PhysicalMergeInto` action sinks.
- DDL / helper: `PhysicalCreateTable`, `CreateIndex`, `CreateView`, `CreateSequence`,
  `CreateFunction`, `CreateType`, `CreateSchema`, `PhysicalDrop`, `PhysicalAlter` (covers
  `COMMENT ON`), `PhysicalCopyDatabase`, `PhysicalExecute`.
- DuckDB 2.0 `PhysicalCreateTrigger`: accessed via `dc::CreateTriggerTarget`
  (`DUCKDB_COMPAT_CREATE_TRIGGER`). Trigger bodies are checked whenever statements fire them.

When `anofox_scenario_allow_internal_writes = true`, the statement is allowed but marked
`always_require_rebind` so a prepared statement cannot bypass the guard after the setting is
reset (DuckDB 2.0 removed 1.5's `OnExecutePrepared` hook). On DuckDB 1.5 a rejected error in
`OnFinalizePrepare` leaves an explicit transaction usable; on DuckDB 2.0 it aborts the
transaction.
