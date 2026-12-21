> **Architecture (Stream 2)** · [Docs Hub](../README.md) · [User Guides (Stream 1)](../guide/01-getting-started.md) · [API Reference](../API_REFERENCE.md)

# DuckDB 1.5.6 & 2.0 Dual-Build Compatibility

> **See in practice:** [UPDATING.md](../UPDATING.md) · [01 Getting Started — 1.5.6 vs 2.0](../guide/01-getting-started.md#2-duckdb-20-sql-syntax-vs-duckdb-156-portable-functions) · `CMakeLists.txt` · `scripts/check_compat_stray_headers.sh`

---

## Single Source Tree

`anofox-scenario` builds for both **DuckDB v1.5.6** and **DuckDB v2.0.1** from one C++17
source tree. API differences live behind two header-only layers — never `#if` version checks
scattered through call sites:

1. **`duckdb-compat/` (shared DataZoo submodule):** generic differences (`dc::Ident`,
   `dc::Str`, `dc::NameParameters`, `dc::AddNamedParameter`, `dc::BindNames`,
   `dc::ParseStatements`, `dc::CreateTriggerTarget`, `SchemaTarget` / `CreateTarget`).
2. **`src/include/catalog/scenario_compat.hpp` (scenario-specific):** shape-based SFINAE
   shims covering storage internals, indexes, table filters, and AST mutators:
   - **Exceptions:** `IsException(ex, ExceptionType::...)` (non-template, macOS-safe)
   - **DataTable DML & scans:** `ParallelScanHasMore`, `TableDelete`, `TableUpdate`, `TableLocalAppend`
   - **Transactions:** `OlderTransactionActive`
   - **Indexes / ART:** `ForEachIndexEntry`, `IsBoundUniqueART`, `IndexColumns`, `WithART`,
     `CollectARTRowIds`, `LookupInlinedRowId`, `VerifyAppend`, `MakeUniqueMask`, `MaskAppend`,
     `MaskVerifyAppend`
   - **Pushed table filters:** `ForEachTableFilter`, `HasTableFilters`, `GetTableFilter`,
     `PushTableFilter`, `CopyTableFilter`, `PointFilterValues`
   - **Catalog scans / physical ops / ALTER:** `SetScanTable`, `MakeMergeInto`, `MakeAddColumnInfo`
   - **AST traversal & mutation** (used by `scenario_syntax.cpp` and `scenario_schema_entry.cpp`):
     `ForEachSetChildMutable`, `CteQueryMutable`, `ColumnNamesMutable`, `SubqueryMutable`,
     `DmlNodeMutable`, `HasDmlCteMap`, `InsertColumnsStr`, `InsertIsByName`,
     `UpdateColumnsStr`, `RefTarget`, `SetRefQualifier`, `SetBaseTableTarget`,
     `MakeBaseTableRef`, `CopyTableRefProperties`, `ResolveActiveSchema`,
     `ResolveActiveCatalog`, `HasGeneratedExpression`, `StarRelationName`,
     `SetStarRelationName`, `SetDefaultColumnName`.

---

## CMake Feature Probes (Never `__has_include`)

A `__has_include("duckdb/...")` probe searches system directories such as
`/usr/include/duckdb` if the bundled DuckDB tree lacks a header, breaking v1.5.6 builds on
developer machines. `CMakeLists.txt` therefore probes **`${ANOFOX_SCENARIO_DUCKDB_SOURCE_DIR}`**
explicitly:

| CMake Macro | Probed Header(s) | Effect |
|---|---|---|
| `DUCKDB_COMPAT_CREATE_TRIGGER` | `src/include/duckdb/execution/operator/schema/physical_create_trigger.hpp` | Enables 2.0 `PhysicalCreateTrigger` inspection in `ScenarioInternalGuard` (guarded by `static_assert`) |
| `ANOFOX_SCENARIO_HAS_PEG_GRAMMAR` | `src/include/duckdb/parser/grammar_extension.hpp` & `src/include/duckdb/parser/peg/dialect_extension.hpp` | `1` on DuckDB 2.0 (registers `GrammarExtension` + `DialectExtension`), `0` on 1.5.6 (no-op; backing table functions still compile and run) |

`scripts/check_compat_stray_headers.sh` enforces this invariant by planting `#error` stub
headers on `-isystem` for every known 2.0-only header (including `grammar_extension.hpp` and
`dialect_extension.hpp`) and compiling `duckdb_compat.hpp`, `duckdb_compat/create_trigger.hpp`,
and `catalog/scenario_compat.hpp` with `-fsyntax-only`.

---

## macOS `type_info` Exception Catching

On macOS, loadable extensions compiled against DuckDB can hold distinct `type_info` addresses
for DuckDB exception classes, causing `catch (TransactionException &)` to miss. Use
`catch (std::exception &ex)` and check `scenario_compat::IsException(ex, ExceptionType::TRANSACTION)`
(passing the `ExceptionType` enum) instead.

---

## Verification Gate Compatibility (`check_doc_snippets.py`)

`scripts/check_doc_snippets.py` probes `duckdb_settings()` for `active_grammar_extensions` at
startup (without touching `allowed_configs`). On DuckDB 2.0 it executes all 4-tier SQL blocks
and examples; on DuckDB 1.5.6 it omits `allowed_configs` and marks PEG blocks/examples
`SKIP-EXTERNAL` while still running every portable `scenario_*` block and checking `STALE`
entries. Simulate the 1.5.6 path locally on a 2.0 binary with:

```bash
DOC_SNIPPETS_FORCE_NO_PEG=1 python3 scripts/check_doc_snippets.py
```
