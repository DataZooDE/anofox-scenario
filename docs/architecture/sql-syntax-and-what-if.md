> **Architecture (Stream 2)** · [Docs Hub](../README.md) · [User Guides (Stream 1)](../guide/01-getting-started.md) · [API Reference](../API_REFERENCE.md)

# 4-Tier SQL Syntax (DuckDB 2.0 PEG) & `WHAT IF` Engine

> **See in practice:** [01 Getting Started](../guide/01-getting-started.md) · [03 What-If & Comparison](../guide/03-what-if-and-comparison.md) · [API Reference: 4-Tier SQL Syntax](../API_REFERENCE.md#4-tier-sql-syntax-duckdb-20) · Tests (`test/sql_peg/`): `scenario_grammar_activation.test_peg`, `scenario_ddl_syntax.test_peg`, `scenario_diff_merge_syntax.test_peg`, `scenario_tier3_reads.test_peg`, `scenario_what_if.test_peg`, `scenario_anofox_domains.test_peg`, `scenario_exploratory_fixes.test_peg`

---

## Architecture Overview

```mermaid
flowchart LR
    CHG["BuildScenarioGrammarChanges()\n(contextual keywords only,\nzero ReservedKeyword additions)"]
    CHG --> GE["ScenarioGrammarExtension\nGrammarExtension('scenario')\nSET active_grammar_extensions = ['scenario']"]
    CHG --> DE["ScenarioDialectExtension\nDialectExtension('scenario')\nSET current_dialect = 'scenario'"]

    GE --> BOTH["Shared rule set\n(BuildScenarioGrammarChanges)"]
    DE --> BOTH

    BOTH --> T1["Tier 1 — DDL\nCallStatement / Attach / Detach /\nSetVariable('schema') / Describe"]
    BOTH --> T2["Tier 2 — Diff & Merge\nSelectStatement (diff / preview)\nCallStatement (scenario_merge)"]
    BOTH --> T3["Tier 3 — Zero-ATTACH Reads\nscenario_table / scenario_compare /\nscenario_eval (bind_replace)"]
    BOTH --> T4["Tier 4 — Ephemeral WHAT IF\nscenario_what_if\n(algebraic CTE chain, zero writes)"]

    T1 & T2 --> CORE["Existing Engine\n(Lifecycle / Diff / Merge)"]
    T3 --> FAST{"Scenario\nattached?"}
    FAST -- "Yes" --> SCAN["Attached ScenarioCatalog\n(parallel ScenarioScan)"]
    FAST -- "No" --> MR["ScenarioDiff::MergedRelationSQL\n(read-only subquery)"]
    T4 --> CTE["Probe-bind schema + Chained CTEs\n(__anofox_wif_0 .. n)\n+ NULL-safe CASE / WHERE / UNION ALL"]
```

---

## Dual Registration & Contextual Keywords (`src/catalog/scenario_grammar.cpp`)

`ScenarioGrammar::Register` is gated by CMake flag `ANOFOX_SCENARIO_HAS_PEG_GRAMMAR` (`1` on
DuckDB 2.0, `0` no-op on DuckDB 1.5.6 — see [DuckDB Compatibility](duckdb-compatibility.md)).
Both registrations share the single `BuildScenarioGrammarChanges()` helper so their grammars
never diverge, and catch `INVALID_INPUT` containing `"already"` for idempotent double-load:

- **`GrammarExtension("scenario")`** (`SET active_grammar_extensions = ['scenario']`):
  composable with other grammar extensions (e.g., `duckpgq`, pipe SQL).
- **`DialectExtension("scenario")`** (`SET current_dialect = 'scenario'`): occupies the
  single exclusive dialect slot (for parity with `anofox-decide`).

All rules use DuckDB's default tokenizer with **zero `ReservedKeyword` additions**. Keywords
such as `scenario`, `scenarios`, `diff`, `against`, `vs`, `preview`, `unfreeze`, `keys`,
`compare`, `what`, `macros`, `snapshot`, `conflict`, `abort`, `ours`, `theirs`, `over`, and
`materialized` stay plain identifiers (`FREEZE` and `AT` are existing `TypeNameKeyword`s).

### Rule Precedence & Ambiguity Control

- **`ScenarioAtTableRef`** (`AT (SCENARIO => Expression)`) is prepended to
  **`InnerTableRef`** (ahead of `BaseTableRef`'s `AT (VERSION|TIMESTAMP => ...)`), so
  non-scenario `AT` clauses backtrack cleanly. Supports colon aliases, pre-`AT`/post-`AT`
  aliases, column aliases, and `TABLESAMPLE`.
- **`MergeScenarioStmt`** (`MERGE SCENARIO ...`) is prepended to the `Statement` choice list,
  ahead of the existing `MergeIntoStatement` alternative (`MERGE INTO ...`), so even
  `MERGE INTO scenario ...` backtracks cleanly at `'SCENARIO'`.
- **`SelectAtom` ordering:** prepended least-specific first (`DiffScenarioSummary`,
  `DiffScenarioTable`, `DiffScenarioCompareTable`, `DiffScenarioMacros`; and
  `WhatIfSelectAtom` before `WhatIfCompareAtom`) so the most specific rule always matches first.
- **`ShowScenarios`** is prepended to `DescribeStatement` ahead of `ShowByName`.
- **Catalog qualifier policy:** `DIFF SCENARIO ... ON` (`EncodeBaseTableLogicalName` in
  `scenario_grammar.cpp`) rejects **all** catalog qualifiers (including the host catalog like
  `memory.main.t`). By contrast, `AT (SCENARIO => ...)` / `scenario_table` accepts the host
  catalog qualifier and rejects only foreign catalogs (`scenario_syntax.cpp`).

### Raw Source-Span Preservation

`ExtractRawSpanText` / `ExtractRawParensText` slices directly from
`transformer.token_iterator.Source()` (falling back to AST `ToString()`) so `COMPARE
SCENARIOS`, `IN SCENARIO`, and `WHAT IF` preserve original user SQL formatting and expressions
without lossy round-tripping.

---

## Tier 1 & Tier 2 Lowering

- **Tier 1:** `CREATE [MATERIALIZED] SCENARIO` lowers to `CallStatement("scenario_create")`,
  or `scenario_create_attach` when `ATTACH` is present. `ScenarioCreateAttachExecute` checks
  `context.transaction.IsAutoCommit()` before touching the registry: `ScenarioCreateVerb` and
  `DatabaseManager::AttachDatabase` share that single autocommit transaction, so an attach
  failure rolls back the registry insert atomically. `ATTACH`/`DETACH`/`USE SCENARIO` lower to
  `AttachStatement`, `DetachStatement`, and `SetVariableStatement("schema", ...)`.
- **Tier 2:** `DIFF SCENARIO` and `PREVIEW MERGE SCENARIO` lower to composable
  `SelectStatement`s over `scenario_diff`, `scenario_diff_summary`, `scenario_diff_macros`, and
  `scenario_merge_preview`. `MERGE SCENARIO` lowers to `CallStatement("scenario_merge")`.

---

## Tier 3 — Zero-`ATTACH` Reads & Fan-Out (`src/lifecycle/scenario_syntax.cpp`)

`ScenarioDiff::ResolveTarget` and `ScenarioDiff::MergedRelationSQL` are exported from
`include/lifecycle/scenario_diff.hpp` so `scenario_table`, `scenario_compare`, and
`scenario_eval` reuse the exact same snapshot pinning, materialized copy resolution, keyless
multiplicity, and shape validation as `scenario_diff`.

- **`scenario_table(table_name, scenario)`:** *(table first, matching `AT (SCENARIO => ...)`)*
  uses an attached `ScenarioCatalog` fast path when attached on the current host, otherwise
  emits a read-only subquery from `MergedRelationSQL` (also expanding views via
  `RewriteToScenarioTable`).
- **`scenario_compare(scenarios, query_sql)` / `scenario_eval(scenario, query_sql)`:** parse
  `query_sql`, verify a single read-only `SelectStatement`, clone per scenario, walk
  `BaseTableRef`s with `RewriteToScenarioTable` (skipping CTEs, qualified foreign refs, and
  file paths; respecting active non-`main` schema), and for `scenario_compare` wrap each arm
  with `'<name>' AS scenario` joined by `UNION ALL`.
- **Macro dispatch:** `RewriteToScenarioTable` rewrites calls to scenario-overridden macros
  through the attached scenario catalog when the scenario is attached, and raises an explicit
  error asking to `ATTACH SCENARIO` first when the scenario is detached.

---

## Tier 4 — Ephemeral Inline `WHAT IF` (Algebraic CTE Engine)

`scenario_what_if(dml_sql, query_sql [, compare := false])` executes zero writes against
`__anofox_scenario` by compiling hypothetical `INSERT`/`UPDATE`/`DELETE` statements into a
chain of read-only CTEs:

1. **Target schema discovery (`ResolveWhatIfTarget`):** runs a probe bind
   (`SELECT * FROM <source> LIMIT 0`) using a fresh `Binder` so columns and types are
   discovered uniformly for base tables, views, DuckLake tables, and file paths
   (`.parquet`, `.csv`, `.tsv`, `.json`, `.jsonl`, `.ndjson`, `.xlsx`, or paths with `/` / `\`).
2. **Algebraic rewrite:**
   - `UPDATE t SET c = e [WHERE p]` → `CASE WHEN coalesce(p, false) THEN e ELSE c END AS c`
   - `DELETE FROM t [WHERE p]` → `WHERE NOT coalesce(p, false)` (preserves `NULL` rows!)
   - `INSERT INTO t [(cols)] VALUES (...) | SELECT ...` → `<prev_t> UNION ALL <projected>`
3. **Subquery, view & macro handling (`RewriteExpressionToWhatIfCtes`,
   `RewriteToWhatIfCtes`, `MacroBodyTouchesWhatIfTarget`):** scalar/correlated subqueries
   inside `SET` or `WHERE` see earlier chained `WHAT IF` CTEs; views whose definition reads a
   modified table expand into rewritten subqueries (cycle-guarded); scalar/table macros whose
   body reads a modified table fail with an explicit error.
4. **Generated-column recomputation:** tables with generated columns wrap modifications in an
   outer `__anofox_gen_src` projection that recomputes generated expressions from updated or
   inserted values (direct writes to generated columns are refused).
5. **`INSERT ... SELECT` arity probe:** probe-binds `WITH <prior_ctes> SELECT * FROM (<src>)
   LIMIT 0` to report column-count mismatches cleanly before execution.
6. **Constraint boundary:** because no storage sink runs, `PRIMARY KEY`, `UNIQUE`,
   `NOT NULL`, `CHECK`, and `FOREIGN KEY` constraints are **not enforced** in `WHAT IF`.
   Unsupported constructs (`UPDATE ... FROM`, `DELETE ... USING`, `MERGE INTO`, `ON CONFLICT`,
   `TRUNCATE`, `RETURNING`, tuple `SET (a, b) = ...`, `AT` on DML target, DML CTEs, DDL) throw
   explicit errors pointing to `CREATE SCENARIO`.
