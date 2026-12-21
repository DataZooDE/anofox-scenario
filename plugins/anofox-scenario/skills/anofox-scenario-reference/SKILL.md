---
name: anofox-scenario-reference
description: >
  Reference lookup for anofox_scenario (loaded alongside workflow skills or on errors):
  error -> cause -> fix table, all 17 functions (scenario_create, scenario_create_attach,
  scenario_list, scenario_diff, scenario_diff_summary, scenario_diff_macros,
  scenario_merge_preview, scenario_merge, scenario_freeze, scenario_unfreeze, scenario_drop,
  if_exists, scenario_refresh, scenario_migrate, scenario_table, scenario_compare,
  scenario_eval, scenario_what_if), 4-tier SQL syntax (CREATE SCENARIO, ATTACH SCENARIO,
  DETACH SCENARIO, USE SCENARIO, ALTER SCENARIO, FREEZE SCENARIO, UNFREEZE SCENARIO,
  DROP SCENARIO IF EXISTS, SHOW SCENARIOS, DIFF SCENARIO, PREVIEW MERGE SCENARIO,
  MERGE SCENARIO, AT (SCENARIO => ...), COMPARE SCENARIOS, IN SCENARIO, WHAT IF),
  SET active_grammar_extensions, SET current_dialect, settings (incl. datazoo_banner),
  `anofox_scenario_allow_internal_writes`), constraints (PK/UNIQUE/NOT NULL/CHECK/FK),
  `key_columns`, drift, read-only errors, transactions, and USE unwrapping. Not a workflow —
  route modelling to `anofox-scenario-what-if`, dry runs to `anofox-scenario-safe-change`,
  approvals to `anofox-scenario-snapshot-audit`.
version: 2026.12.21
user-invocable: false
---

# Anofox Scenario — Reference & Troubleshooting

**Extension:** `anofox_scenario` v2026.12.21 | **DuckDB:** v2.0.1 (4-tier SQL syntax + functions) & v1.5.6+ (functions)

Extended semantics, Python, sharing, portable-function examples, and rarer errors:
[behaviour.md](behaviour.md). Full spec: `docs/API_REFERENCE.md`.

**Ask first** before merging, dropping, unfreezing an approved scenario, or picking `'ours'` /
`'theirs'`.

## Errors: cause and fix

More errors (`key_columns`, DuckLake pins, macro/creation edge cases): [behaviour.md](behaviour.md), "More errors".

| Error contains | Cause | Fix |
|---|---|---|
| `syntax error at or near` (e.g. "SCENARIO" / "IF") | DuckDB 2.0 grammar not enabled, or running 1.5.6 | `SET active_grammar_extensions = ['scenario'];` on 2.0+, or use `scenario_*` on 1.5.6 |
| `Scenario '…' not found` | typo, or scenario lives in another DB (incl. AT, COMPARE, IN SCENARIO) | check `scenario_list()`; `USE <host db>` |
| `CREATE SCENARIO ... ATTACH requires autocommit` | ran inside `BEGIN ...` | split into `CREATE SCENARIO` + `ATTACH` |
| `Catalog qualifiers are not permitted in …` | `db.schema.tbl` in `WITH KEYS`, `ADD KEYS`, or `DIFF ... ON` | omit catalog qualifier (`tbl` or `schema.tbl`) |
| `Catalog qualifier '…' does not match host database '…'` | foreign catalog in `AT (SCENARIO => ...)` / `scenario_table` | omit foreign catalog prefix |
| `WHAT IF does not support …; use a persistent scenario (CREATE SCENARIO) instead` | `UPDATE ... FROM`, `DELETE ... USING`, `ON CONFLICT`, `MERGE INTO`, `RETURNING`, tuple `SET`, `AT` on target, DML CTEs, DDL | use `CREATE SCENARIO` + `ATTACH` |
| `WHAT IF only supports INSERT, UPDATE, and DELETE` | e.g. `TRUNCATE` in `WHAT IF` (note: CLI line-ending `;` runs later DML live!) | use `CREATE SCENARIO` |
| `WHAT IF cannot propagate mutations into macro` | macro reads modified table | inline or `CREATE SCENARIO` |
| `overrides macro` | detached Tier 3 macro call | `ATTACH SCENARIO` first |
| `WHAT IF cannot update generated column` / `WHAT IF cannot insert into generated column` | targeted a generated column directly | write base columns; generated cols recompute |
| `cannot be combined with scenario table rewriting` / `cannot be combined with WHAT IF` | `AT (VERSION\|TIMESTAMP => ...)` inside `COMPARE`/`IN`/`WHAT IF` | omit `AT (VERSION\|TIMESTAMP)` or query outside |
| `DDL operations are not permitted in scenarios` | table/view/index DDL in a scenario | change the base (macros excepted) |
| `Cannot … table '…': scenario '…' has unmerged changes to it` | base `DROP/RENAME/TYPE/DROP TABLE` blocked | merge or drop blocking scenario *(ask first)* |
| `Cannot modify … with SQL` | direct SQL DML/DDL on `__anofox_scenario` | use APIs; `anofox_scenario_allow_internal_writes` for `IMPORT` |
| `is attached as '…'. DETACH it before dropping` | drop while attached | `DETACH alias` first |
| `other scenarios branch from it` | drop/merge with child branches | drop branches first *(ask first)* |
| `is frozen. Unfreeze it` / `was already merged back into the base` | write/merge on frozen, or re-merge/unfreeze merged | branch, or unfreeze if unmerged *(ask first)* |
| `the base changed underneath it` | merge conflict under `abort` (overlay or 3-way drift) | show `PREVIEW MERGE SCENARIO`; user picks `'ours'`/`'theirs'` *(ask first)* |
| `Violates foreign key constraint` / `is still referenced by a foreign key` | FK error at merge time | add missing parent, or merge child deletes first |
| `modified the same row twice` | join updated same row twice | deduplicate source |
| `attached in read-only mode` / `transaction is launched in read-only mode` | write on RO txn/attach/host | open/attach read-write |
| `this transaction already modified database` | mixed write across two DBs | commit first (host + scenarios = one DB) |

## Functions (17 total)

Every verb is a table function (`CALL f(...)` and `SELECT * FROM f(...)` both work).

| Call | Returns | Notes |
|---|---|---|
| `scenario_create(name, [desc], mode, from_scenario, base, key_columns)` | `success` | Default `delta` is O(1) lazy. `materialized` copies tables+macros; excludes `from_scenario`/`base`. |
| `scenario_create_attach(name, [desc], ..., alias)` | `success` | **Autocommit-only** create + `ATTACH`; rolls back on attach error. |
| `scenario_drop(name, if_exists := false)` | `success` | Deletes deltas, copies, declared keys, **and macros**. `if_exists := true` returns `false` if missing. |
| `scenario_freeze(name)` / `scenario_unfreeze(name)` | `success` | Reject/allow writes. Merged scenarios stay frozen. |
| `scenario_list()` | `scenario_id, name, mode, frozen, parent, created_at, description, merged_at` | Works under `USE <scenario>`. |
| `scenario_table(table_name, scenario)` | `<table cols>` | **Table FIRST** (opposite of `scenario_diff`). Fast path if attached. Backs `AT (SCENARIO => ...)`. |
| `scenario_compare(scenarios, query_sql)` | `scenario, <query cols>` | Fan-out `UNION ALL`. Attached macros dispatch. |
| `scenario_eval(scenario, query_sql)` | `<query cols>` | Zero-ATTACH single query. Attached macros dispatch. |
| `scenario_what_if(dml_sql, query_sql, compare := false)` | `<query cols>` | CTE rewrite, no constraints; views expand. |
| `scenario_diff(s, table)` / `(a, b, table)` | `<keys>, change_type, column_name, old_value, new_value` | `old` = `a`, `new` = `b`; `'main'` = origin/pin. |
| `scenario_diff_summary(s)` | `table_name, rows_added, rows_modified, rows_removed` | Tables written only. |
| `scenario_diff_macros(s)` / `(a, b)` | `schema_name, macro_name, macro_type, change_type, old_definition, new_definition` | Kept after merge. `'main'` case-insensitive. |
| `scenario_merge_preview(s)` | `table_name, key, action, conflict` | Macro rows: `table_name` NULL, `create\|replace\|drop [table] macro`. |
| `scenario_merge(s, on_conflict, snapshot, snapshot_schema)` | `tables_changed, rows_applied, conflicts_resolved, macros_changed` | Empty plan = `0,0,0,0` (stays open; explicit `snapshot`+`snapshot_schema` still pins). |
| `scenario_refresh(name, key_columns)` | `refreshed_tables` | Deprecated; declares keys for unwritten keyless tables only. |
| `scenario_migrate()` | `migrated_scenarios, migrated_snapshots` | One-way v0.1 → v2 upgrade. |

## Settings (4)

| Setting | Default | Meaning |
|---|---|---|
| `anofox_scenario_suppression_hash_limit` | `4194304` | Max `U`/`D` keys hashed per table (~16 B each); `0` = always index probe |
| `anofox_scenario_allow_internal_writes` | `false` | Escape hatch for `IMPORT DATABASE` / repair; `RESET` afterwards |
| `anofox_scenario_telemetry_enabled` | `true` | Anonymous load event (set before `lock_configuration`; env `DATAZOO_DISABLE_TELEMETRY=1`) |
| `datazoo_banner` | `true` | Interactive terminal banner (env `DATAZOO_NO_BANNER=1`) |

DuckDB 2.0 grammar settings: `SET active_grammar_extensions = ['scenario'];` (composable) or `SET current_dialect = 'scenario';` (exclusive).

## 4-Tier SQL Syntax (DuckDB 2.0+)

Contextual keywords only (quote literal names `freeze` or `at`). On 1.5.6 use the functions above.

| Tier | Syntax |
|---|---|
| **1 (DDL)** | `CREATE [MATERIALIZED] SCENARIO s [FROM p \| OVER cat] [WITH KEYS (t (c1, ...))] [COMMENT '...'] [ATTACH [AS a]]` · `ATTACH SCENARIO s [AS a] [READ ONLY]` · `DETACH SCENARIO [IF EXISTS] a` · `USE SCENARIO a` · `ALTER SCENARIO s FREEZE\|UNFREEZE\|ADD KEYS (...)` · `FREEZE\|UNFREEZE SCENARIO s` · `DROP SCENARIO [IF EXISTS] s` · `SHOW SCENARIOS` |
| **2 (Diff/Merge)** | `DIFF SCENARIO s [ON t]` · `DIFF SCENARIO a AGAINST\|TO\|VS b ON t` · `DIFF SCENARIO s [AGAINST\|TO\|VS b] MACROS` · `PREVIEW MERGE SCENARIO s` · `MERGE SCENARIO s [ON CONFLICT ABORT\|OURS\|THEIRS] [SNAPSHOT snap [SCHEMA sch]]` |
| **3 (Reads)** | `FROM t AT (SCENARIO => 's')` · `COMPARE SCENARIOS (s1, s2, ...) AS (SELECT ...)` · `IN SCENARIO s SELECT ...` or `IN SCENARIO s (SELECT ...)` |
| **4 (What-If)** | `WHAT IF (<dml>; ...) SELECT ...` · `WHAT IF (<dml>; ...) COMPARE (SELECT ...)` |

## Quick Reminders

- **Drift exceptions:** keyless delta deletes with enough remaining copies, pre-v2026.11.13 deltas, and rows inherited from a materialized parent. See [behaviour.md](behaviour.md).
- **Transactions:** host writes + scenario writes + host `scenario_merge` share one transaction (`ROLLBACK` undoes all). DuckLake merge requires autocommit.
- **Macros & base schema changes:** details and runnable examples in [behaviour.md](behaviour.md), `anofox-scenario-safe-change`, and `anofox-scenario-snapshot-audit`.
