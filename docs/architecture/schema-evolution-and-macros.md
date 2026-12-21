> **Architecture (Stream 2)** · [Docs Hub](../README.md) · [User Guides (Stream 1)](../guide/01-getting-started.md) · [API Reference](../API_REFERENCE.md)

# Base Schema Evolution & Branching Macros

> **See in practice:** [05 Snapshots, Macros & Audit](../guide/05-snapshots-macros-and-audit.md) · [06 Tips & Recipes](../guide/06-tips-pitfalls-and-recipes.md#4-base-schema-changes) · Tests: `scenario_base_schema_change.test`, `scenario_macros.test`

---

## Base Schema Changes (#62)

Every internal table mirrors its source table *column for column, by position*. When a base
table changes, `ScenarioBaseSchemaChange::WrapPlan` (`src/catalog/scenario_schema_change.cpp`)
intercepts `PhysicalAlter` and `PhysicalDrop` in `OnFinalizePrepare` and replaces the plan root
with `PhysicalScenarioBaseChange` (a source operator owning the original operator so execution
stays inside the caller's transaction).

- **`ALTER TABLE t ADD COLUMN`:** runs the base `ALTER`, then `ScenarioDelta::SyncTableShape`
  across every scenario over the host holding an internal table for `t`:
  - Materialized copies whose columns are a strict prefix of the base are widened first (later
    base *data* changes still never reach them).
  - Keyed deltas, pre-images, and mat copies receive `ALTER TABLE ... ADD COLUMN` via
    `scenario_compat::MakeAddColumnInfo`.
  - Bag deltas are rebuilt (buffer → drop → recreate with new payload columns before the
    trailing multiplicity column, renaming `_count` → `__count` on collision → re-append).
  - Existing changed rows receive the column's constant-evaluated `DEFAULT` (or `NULL` when
    omitted or volatile such as `nextval`, `random()`, `uuid()`).
- **Other shape changes (`DROP COLUMN`, `RENAME COLUMN`, type/struct changes, `RENAME TO`,
  `DROP TABLE`):** refused before execution when any scenario over the host has a non-empty
  delta for `t`. Otherwise the base change proceeds and empty deltas/pre-images on overlay
  scenarios are dropped.
- **Backstop:** out-of-band changes (plain DuckDB without the extension, `CREATE OR REPLACE
  TABLE`, `DROP SCHEMA ... CASCADE`) are caught by `ScenarioDelta::ThrowIfShapeDiffers` at scan,
  write, diff, merge, and branch time. `NARROW` tables widen on the next writable autocommit
  `ATTACH` (`TryWidenAtAttach`) or during `scenario_merge`.
- **Entry retirement:** `ScenarioTransaction` detects stale `base_entry` pointers after a
  same-transaction `ALTER`, rebuilds the entry, and retires the old one without freeing it.

---

## Macro Overlay (`src/catalog/scenario_macros.cpp`)

Design rationale and rejected alternatives: [docs/design/scenario-macros.md](../design/scenario-macros.md).

```mermaid
flowchart TD
    CALL["Lookup macro m via scenario s"] --> OV{"Row in\n__anofox_scenario\n.scenario_macros?"}
    OV -- "Yes, definition != NULL" --> REBIND["BindMacroToScenario\n(qualify unqualified tables, views,\nand scenario macros with alias s)"]
    OV -- "Yes, definition == NULL" --> MISS["Not found\n(dropped in scenario)"]
    OV -- "No row" --> MAT{"Materialized /\nclosed snapshot?"}
    MAT -- "Yes" --> CLOSE["Not found\n(no fall-through to live host)"]
    MAT -- "No (overlay)" --> BASE["Load base macro +\nBindMacroToScenario"]
```

- **Storage:** `__anofox_scenario.scenario_macros` stores `(scenario_id, schema_name,
  macro_name, macro_kind, definition, origin, changed_at)` — `definition = NULL` records a
  drop, and `origin` is the base's definition when first touched (the macro pre-image).
  Written via the `DataTable` API in the caller's transaction; cached per connection in
  `ScenarioClientState`.
- **Writes:** `ScenarioSchemaEntry::CreateFunction` and `DropEntry` accept `MACRO_ENTRY` and
  `TABLE_MACRO_ENTRY` only, enforce `BeginWrite`, update the overlay, and bump
  `ScenarioClientState::macro_generation` (folded into `GetCatalogVersion`). Rejected on
  DuckLake / foreign bases.
- **Call-site binding (`BindMacroToScenario`):** DuckDB binds macro bodies at the call site.
  On lookup, `BindMacroToScenario` qualifies unqualified table/view references naming scenario
  tables and unqualified macro calls the scenario resolves with the scenario catalog — leaving
  the stored canonical definition untouched so merging writes clean base SQL. In materialized
  scenarios it also binds unresolved non-file, non-built-in names so closed snapshots fail
  with "does not exist" instead of reading the live database.
- **Case-insensitive `'main'`:** `scenario_diff_macros` resolves `'main'` case-insensitively
  (`StringUtil::CIEquals`), matching `scenario_diff` and `scenario_table`.
- **Lifecycle & pinned versions:** materialized creation copies host macros (`definition =
  origin`, no fall-through); branching copies parent rows; `scenario_drop` deletes them;
  `scenario_merge` retains them so `scenario_diff_macros(s)` keeps working after merge.
  `snapshot := <name>` calls `ScenarioLifecycle::CreateFrozenSnapshot` in the same
  transaction, copying only `snapshot_schema` (or the schemas the scenario changed).
