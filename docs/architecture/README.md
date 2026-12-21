> **Architecture (Stream 2)** · [Docs Hub](../README.md) · [User Guides (Stream 1)](../guide/01-getting-started.md) · [API Reference](../API_REFERENCE.md)

# Architecture Hub

How `anofox-scenario` works internally. If you only want to *use* the extension, start with
the [User Guides (Stream 1)](../guide/01-getting-started.md) or
[API Reference](../API_REFERENCE.md) instead.

![anofox-scenario Architecture Overview](../assets/architecture-overview.svg)

---

## The Core Idea: Delta-Main + Catalog Extension

A scenario is a **branch over a base table**. Rather than copying tables, the extension stores
only changed rows in per-`(scenario, table)` delta tables inside `__anofox_scenario` and
reconstructs the merged view on read. That single changelog contract serves four consumers:
merge-on-read scans, streaming typed diffs, branching copies, and conflict-aware merge-back.

```mermaid
flowchart TB
    subgraph Surface["User SQL Surface"]
        PEG["DuckDB 2.0+ PEG Syntax\n(GrammarExtension & DialectExtension\n'scenario' — scenario_grammar.cpp)"]
        FN["Portable Table Functions\n(scenario_create / _create_attach / _drop /\n_diff / _merge / _table / _compare / _what_if)"]
        CATSQL["Standard SQL on Attached Scenario\n(SELECT / INSERT / UPDATE / DELETE /\nMERGE INTO / ON CONFLICT / MACRO DDL)"]
    end

    subgraph Hooks["Per-Connection Hook Pipeline (ScenarioClientState)"]
        OFP["OnFinalizePrepare\n1. ScenarioInternalGuard::Check (#55)\n2. ScenarioBaseSchemaChange::WrapPlan (#62)\n3. 2.0 Catalog Write-Attribution Demotion"]
    end

    subgraph Engine["Core Extension Engine"]
        CAT["ScenarioCatalog & ScenarioSchemaEntry\n(synthetic schemas, views, macro overlay,\nResolveHostCatalog)"]
        SCAN["Merge-on-Read Scan\n(KeyHashSet + ART probe + keyless bag)"]
        SINKS["Write Sinks\n(op-transition matrix, 3-way UNIQUE,\ndouble-touch, sink_lock)"]
        SYN["Query Rewriter & WHAT IF\n(scenario_syntax.cpp: bind_replace +\nalgebraic CTEs)"]
        MERGE["Diff & Merge-Back\n(pre-images, 3-way drift, FK topo sort,\nDuckLake tag protocol)"]
    end

    subgraph Store["Host Database (__anofox_scenario schema)"]
        REG["registry (10 cols incl. base_catalog)\nregistry_seq · scenario_tables · scenario_macros"]
        DATA["s<id>_delta_<table> · s<id>_pre_<table>\ns<id>_mat_<table>"]
    end

    PEG -->|"AST lowering"| FN
    CATSQL --> OFP --> CAT
    CAT --> SCAN & SINKS
    FN --> SYN & MERGE & REG
    SCAN & SINKS & MERGE --> REG & DATA
    SYN -->|"attached fast path"| CAT
    SYN -->|"unattached SQL"| DATA
```

---

## Chapters

| Chapter | Covers | Companion User Guide |
|---|---|---|
| [Catalog & Transactions](catalog-and-transactions.md) | `StorageExtension`, multi-schema mirroring, `GetCatalogVersion`, write attribution (1.5 vs 2.0), unified `OnFinalizePrepare` 3-stage pipeline, `ResolveHostCatalog`, internal-schema guard (#55) | [01 Getting Started](../guide/01-getting-started.md) · [05 Snapshots & Audit](../guide/05-snapshots-macros-and-audit.md) |
| [Storage & Read Path](storage-and-read-path.md) | `__anofox_scenario.*` layout (incl. `base_catalog`), logical names, lazy deltas (#34), merge-on-read scan (`KeyHashSet` + ART probe + snapshot visibility), keyless bag changelog, isolation tiers | [02 Choosing Your Mode](../guide/02-choosing-your-mode.md) |
| [Write Path & Constraints](write-path-and-constraints.md) | Op-transition matrix, `ScenarioDeltaKeyMap`, 3-way `UNIQUE` probe + lazy delete masks, double-touch tracking, 2.0 concurrent `MERGE` `sink_lock`, `INSERT` / foreign-base `RETURNING` limits | [04 Safe Changes & Merge](../guide/04-safe-changes-and-merge.md) |
| [Schema Evolution & Macros](schema-evolution-and-macros.md) | Base `ALTER`/`DROP TABLE` interception & `ADD COLUMN` widening (#62), macro overlay storage, `BindMacroToScenario`, closed snapshots | [05 Snapshots, Macros & Audit](../guide/05-snapshots-macros-and-audit.md) · [06 Tips](../guide/06-tips-pitfalls-and-recipes.md) |
| [Merge-Back & Drift](merge-back-and-drift.md) | Pre-images (#53), 3-way drift (keyed & keyless), FK topological ordering & in-place updates (#54), empty merges, DuckLake two-commit tag protocol | [04 Safe Changes & Merge](../guide/04-safe-changes-and-merge.md) |
| [4-Tier SQL Syntax & WHAT IF](sql-syntax-and-what-if.md) | Packrat PEG `GrammarExtension` + `DialectExtension`, contextual keywords, rule precedence, raw spans, `scenario_create_attach` atomicity, Tier 3 & Tier 4 algebraic CTE `WHAT IF` | [03 What-If & Comparison](../guide/03-what-if-and-comparison.md) |
| [DuckDB 1.5.6 / 2.0 Compatibility](duckdb-compatibility.md) | Single-source dual-build design, `duckdb-compat` + `scenario_compat.hpp` SFINAE shims, CMake feature probes, `check_compat_stray_headers.sh`, macOS `IsException` | [UPDATING.md](../UPDATING.md) |

Design record: [docs/design/scenario-macros.md](../design/scenario-macros.md) (implemented).

---

## Complete Source Map

| File | Responsibility |
|---|---|
| `src/anofox_scenario_extension.cpp` | Entry point: registers `StorageExtension("scenario")`, `ScenarioConnectionCallback`, lifecycle/diff/macro/migrate/merge/syntax functions, `ScenarioGrammar::Register`, options, telemetry, banner |
| `src/catalog/scenario_storage_extension.cpp` | `ATTACH ... (TYPE scenario)`: resolves host catalog, legacy keyless upgrade, attach-time widening, `BaseSource` (materialized ancestor / DuckLake pin) |
| `src/catalog/scenario_catalog.cpp` | `ScenarioCatalog`: multi-schema mirroring (all non-internal, non-`__anofox_scenario` schemas), `GetCatalogVersion` 3-tuple hash, `BeginWrite`, `MarkHostWrite`, `ResolveHostCatalog` |
| `src/catalog/scenario_schema_entry.cpp` | `ScenarioSchemaEntry`: mirrors base tables & views, rejects DDL except macro DDL, implements `BindMacroToScenario` qualification |
| `src/catalog/scenario_table_entry.cpp` | `ScenarioTableEntry`: base mirror, `temporary` dual-entry split, virtual identity columns (`__scenario_origin`, `__scenario_key_<k>`, `__scenario_rowno`) |
| `src/catalog/scenario_scan.cpp` | Merge-on-read scan: delta-first emission, `KeyHashSet`, ART point lookups, keyless suppression budget & post-filter |
| `src/catalog/scenario_delta.cpp` | Delta/mat/pre table lifecycle, logical name encoding, `ScenarioDeltaIndexProbe`, keyless multiplicity detection, legacy upgrade, shape validation & widening |
| `src/catalog/scenario_insert.cpp` | `INSERT` sink, `ScenarioDeltaKeyMap` ART probe, PK collision policy, constraint checks |
| `src/catalog/scenario_update_delete.cpp` | `UPDATE`/`DELETE` sinks, op-transition matrix, `ScenarioTouchedRows` double-touch, keyed foreign-base `DELETE ... RETURNING` guard |
| `src/catalog/scenario_unique.cpp` | `ScenarioBaseUniqueProbe`: 3-way `UNIQUE` checking via base ART + lazy delete masks + keyless bag counting |
| `src/catalog/scenario_merge_into.cpp` | `MERGE INTO` / `ON CONFLICT` planning with shared double-touch set and foreign-base `RETURNING` guard |
| `src/catalog/scenario_transaction.cpp` | Per-transaction shim & entry caching / retirement (ACID rides the host `DuckTransaction`) |
| `src/catalog/scenario_registry.cpp` | Registry v2 (`registry`, `registry_seq`, `scenario_tables`), `ThrowIfHostReadOnly`, `ScenarioClientState` (`OnFinalizePrepare` hook, `write_lock`, `sink_lock`, `macro_generation`) |
| `src/catalog/scenario_macros.cpp` | Macro overlay (`__anofox_scenario.scenario_macros`), lookup/write/branch/drop, `scenario_diff_macros`, `PlanMerge`, `Apply` |
| `src/catalog/scenario_internal_guard.cpp` | Walks physical plan in `OnFinalizePrepare`, rejects SQL writes/DDL targeting `__anofox_scenario` (#55) |
| `src/catalog/scenario_schema_change.cpp` | `PhysicalScenarioBaseChange`: intercepts base `ALTER`/`DROP TABLE` (#62), widens internal tables on `ADD COLUMN`, refuses shape changes with unmerged deltas |
| `src/catalog/scenario_grammar.cpp` | DuckDB 2.0+ Packrat PEG `GrammarExtension("scenario")` + `DialectExtension("scenario")`, Tier 1–4 rules, raw span slicing (no-op when `ANOFOX_SCENARIO_HAS_PEG_GRAMMAR=0`) |
| `src/lifecycle/scenario_lifecycle.cpp` | `scenario_create`, `scenario_create_attach`, `scenario_drop`, `scenario_freeze`, `scenario_unfreeze`, `scenario_list`, `scenario_refresh`, `CreateFrozenSnapshot` |
| `src/lifecycle/scenario_diff.cpp` | Streaming `bind_replace` diff engine (`scenario_diff`, `scenario_diff_summary`) + shared `ResolveTarget` / `MergedRelationSQL` |
| `src/lifecycle/scenario_merge.cpp` | `scenario_merge_preview` + `scenario_merge` (drift, FK topo sort, in-place updates, macros, `snapshot`, DuckLake tag recovery) |
| `src/lifecycle/scenario_migrate.cpp` | One-way legacy v0.1 → v2 migration (`scenario_migrate`) |
| `src/lifecycle/scenario_syntax.cpp` | Portable Tier 3 & 4 `bind_replace` functions: `scenario_table`, `scenario_compare`, `scenario_eval`, `scenario_what_if` (algebraic CTE engine) |
| `src/include/catalog/scenario_compat.hpp` | Scenario-specific DuckDB 1.5.6 / 2.0 SFINAE compatibility shims (ART, `AddColumnInfo`, `IsException`, AST helpers) |
| `src/include/catalog/scenario_dml.hpp` | Virtual column IDs (`SCENARIO_ORIGIN/KEY/ROWNO_COLUMN_ID`), `ScenarioTouchedRows`, `ScenarioDeltaKeyMap`, `ScenarioBaseUniqueProbe`, `ScenarioDMLSourceState`, sink operator factories, `ScenarioDeltaAppendChunk` |
| `src/include/anofox_scenario_banner.hpp` | `BannerInfo` declaration for `DATAZOO_GUARD` |

#### Headers (`src/include/`)

| Header | Role |
|---|---|
| `anofox_scenario_extension.hpp` · `anofox_scenario_banner.hpp` | Extension entry point & `BannerInfo` declaration |
| `catalog/scenario_catalog.hpp` · `scenario_storage_extension.hpp` | `ScenarioCatalog`, `ScenarioSchemaEntry`, `ScenarioTableEntry`, `StorageExtension` |
| `catalog/scenario_scan.hpp` · `scenario_delta.hpp` · `scenario_dml.hpp` | Merge-on-read scan, delta/pre/mat management, shared write-path declarations |
| `catalog/scenario_registry.hpp` · `scenario_macros.hpp` | Registry v2, `ScenarioClientState`, macro overlay API |
| `catalog/scenario_internal_guard.hpp` · `scenario_schema_change.hpp` | Internal-schema write guard (#55) & base `ALTER`/`DROP TABLE` interception (#62) |
| `catalog/scenario_grammar.hpp` · `scenario_compat.hpp` | DuckDB 2.0+ PEG registration & 1.5.6/2.0 SFINAE compatibility shims |
| `lifecycle/scenario_lifecycle.hpp` · `scenario_diff.hpp` · `scenario_syntax.hpp` | Lifecycle verbs, diff/merge-back engine, portable Tier 3/4 table functions |

### Test Inventory

- **`test/sql/` (58 portable SQLLogicTest files):** run on both DuckDB v1.5.6 and v2.0.1; cover lifecycle, DML op-transitions, constraints, DDL rejection, macros, transactions, mixed-txn host attribution, concurrency, freeze, persistence, internal guard (#55), base schema changes (#62), lazy deltas (#34), pre-images & drift (#53), FK ordering (#54), keyless bags/merges/upgrades, DuckLake integration (`DUCKLAKE_TESTS=1`), and `scenario_exploratory_portable.test`.
- **`test/sql_peg/` (7 DuckDB 2.0+ PEG SQLLogicTest files, `.test_peg`):** `scenario_grammar_activation.test_peg`, `scenario_ddl_syntax.test_peg`, `scenario_diff_merge_syntax.test_peg`, `scenario_tier3_reads.test_peg`, `scenario_what_if.test_peg`, `scenario_anofox_domains.test_peg`, and `scenario_exploratory_fixes.test_peg`, executed by `test/cpp/test_peg_syntax.cpp` when `ANOFOX_SCENARIO_HAS_PEG_GRAMMAR=1` (skipped on DuckDB 1.5.6).
- **`test/cpp/` (3 Catch2 suites):** `test_prepared_insert.cpp` (client-API prepared `INSERT` across transactions), `test_internal_guard.cpp` (prepared statements & connections open before `LOAD`), and `test_peg_syntax.cpp` (runs `test/sql_peg/*.test_peg` on DuckDB 2.0+).

---

## Glossary

| Term | Meaning |
|---|---|
| **Base / Origin** | The immutable table(s) a scenario overlays: live host, nearest materialized ancestor, or DuckLake snapshot at `created_at` |
| **Delta** | Per-`(scenario, table)` changelog `s<id>_delta_<table>` storing only net `I`/`U`/`D` rows (keyed) or bag multiplicities (keyless) |
| **Pre-image** | Row snapshot in `s<id>_pre_<table>` captured when a keyed delta scenario first updates/deletes a base row (#53) |
| **3-way drift** | Conflict when the base row of a key the scenario updated or deleted changed since its reference (mat copy, DuckLake pin, or pre-image) |
| **Macro overlay** | Per-scenario macro definitions and `origin` pre-images in `__anofox_scenario.scenario_macros` |
| **Closed snapshot** | Materialized scenario whose macros do not fall through to the host — missing external references error cleanly instead of reading live data |
| **Internal-schema guard** | `OnFinalizePrepare` plan walk rejecting SQL DML/DDL targeting `__anofox_scenario` unless `anofox_scenario_allow_internal_writes = true` (#55) |
| **Host catalog unwrapping** | `ScenarioCatalog::ResolveHostCatalog` resolving `host_catalog_name` when `USE <scenario>` / `USE SCENARIO <scenario>` is active |
| **Contextual keyword / PEG lowering** | Grammar keywords recognized only inside scenario rules (never added to `ReservedKeyword`), lowered directly to native DuckDB AST nodes |
| **Logical table name** | Canonical spelling of a table: bare for `main`, `<schema>.<table>` otherwise, with parts containing `.` (or starting with `"`) double-quoted |
| **Bag changelog** | Keyless delta layout with no PK and a trailing `BIGINT NOT NULL` multiplicity column (`_count`, or `__count` on collision) |
