---
name: anofox-scenario-reference
description: >
  Supplementary lookup for the anofox_scenario DuckDB extension, loaded alongside a workflow
  skill or when a scenario statement fails. Error message -> cause -> fix table; every
  signature and output column (scenario_create, scenario_create_attach, scenario_list,
  scenario_diff, scenario_diff_summary, scenario_diff_macros, scenario_merge_preview,
  scenario_merge, scenario_freeze, scenario_unfreeze, scenario_drop, scenario_refresh,
  scenario_migrate, scenario_table, scenario_compare, scenario_eval, scenario_what_if) and
  the 4-tier SQL syntax (CREATE/ATTACH/DETACH/USE/ALTER/FREEZE/DROP/SHOW SCENARIOS, DIFF
  SCENARIO, PREVIEW MERGE SCENARIO, MERGE SCENARIO, AT (SCENARIO => ...), COMPARE SCENARIOS,
  IN SCENARIO, WHAT IF); settings; drift exceptions; transactions; USE unwrapping; macros;
  Python; sharing. Not a workflow on its own: plan variants -> anofox-scenario-what-if, dry run
  and merge -> anofox-scenario-safe-change, approved versions -> anofox-scenario-snapshot-audit.
version: 2026.11.24
user-invocable: false
---

# Anofox Scenario — Reference & Troubleshooting

**Extension:** `anofox_scenario` v2026.11.24 | **DuckDB:** v1.5.5+ and v2.0.1

Lookup table behind the workflow skills `anofox-scenario-what-if`,
`anofox-scenario-safe-change` and `anofox-scenario-snapshot-audit`. Longer semantics, Python
and sharing: [behaviour.md](behaviour.md). Full specification: `docs/API_REFERENCE.md`.

**Ask first.** Fixes marked *(ask first)* merge into the real tables, drop a scenario,
unfreeze an approved one or pick a conflict winner. Name the target and the consequence and
get the user's yes, unless they already asked for exactly that. Never choose `'ours'` /
`'theirs'` just to make an error go away.

## Errors: cause and fix

Rarer errors (`key_columns`, DuckLake pins, creation options, policy typos): [behaviour.md](behaviour.md), "More errors".

| Error contains | Cause | Fix |
|---|---|---|
| `Scenario '…' not found` (any scenario function) | typo, or the scenario lives in another attached database (`USE alias` unwraps the host catalog, so `USE` alone no longer hides it) | check `scenario_list()`; `USE <host db>` if the scenario is in another database |
| `Scenario '…' not found in database '…'` (ATTACH) | not in the session's default database | create it, or `USE` the database holding it |
| `CREATE SCENARIO ... ATTACH requires autocommit` | `CREATE SCENARIO ... ATTACH` / `scenario_create_attach` inside `BEGIN ...` | commit/roll back first, or `CREATE SCENARIO` without `ATTACH` |
| `Catalog qualifiers are not permitted in …` | `db.schema.tbl` in `WITH KEYS`, `ADD KEYS`, or `DIFF SCENARIO ... ON` | omit the catalog qualifier (`tbl` or `schema.tbl`) |
| `WHAT IF does not support …; use a persistent scenario (CREATE SCENARIO) instead` | `UPDATE ... FROM`, `DELETE ... USING`, `ON CONFLICT` / `OR REPLACE` / `OR IGNORE` / `BY NAME` / `DEFAULT VALUES`, `MERGE INTO`, `RETURNING`, DML `WITH` CTEs, or DDL in `WHAT IF` | use `CREATE SCENARIO` + `ATTACH` instead |
| `cannot be combined with scenario table rewriting` / `cannot be combined with WHAT IF` | `AT (VERSION\|TIMESTAMP => ...)` inside `COMPARE SCENARIOS`, `IN SCENARIO`, or `WHAT IF` | query that table outside the rewrite, or omit `AT (VERSION\|TIMESTAMP)` |
| `DDL operations are not permitted in scenarios` | `CREATE` / `ALTER` / `DROP` of a table, view, index, ... on a scenario catalog (macros are allowed) | change the base schema ("Schema changes" below) |
| `Macro Function with name "…" already exists in scenario '…'` | `CREATE MACRO alias.m` while the scenario resolves `m` (its own or the base's) | `CREATE OR REPLACE MACRO` |
| `Cannot merge scenario '…': snapshot_schema '…' does not exist` | typo in `snapshot_schema`; nothing was merged | name an existing schema |
| `Cannot merge scenario '…': snapshot scenario '…' already exists` | `snapshot :=` names an existing scenario; nothing was merged | pick another name |
| `Cannot merge scenario '…': … (macro conflict: '…' …)` | the base changed or dropped the macro since the scenario first touched it | compare with `scenario_diff_macros('main', '<s>')`, then `on_conflict := 'ours'` / `'theirs'` *(ask first)* |
| `… macros branch only in scenarios over the host …` | macro DDL in a DuckLake-based scenario | draft the macro in a scenario over the host |
| `Cannot … table '…': scenario '…' has unmerged changes to it` | base `DROP COLUMN` / `RENAME COLUMN` / column type change / `RENAME TO` / `DROP TABLE` on a table a scenario changed | merge the scenario (or drop it, *ask first*), then change the base; `ADD COLUMN` works anyway |
| `Scenario '…' cannot use table '…'` | the base table changed shape without the extension loaded (another process, plain DuckDB) | for a gained column: `DETACH`, then `ATTACH` the scenario in autocommit; for a dropped/renamed/retyped column: restore it, or drop the scenario *(ask first)* |
| `Cannot modify … with SQL` | SQL write/DDL on `__anofox_scenario` (also `IMPORT DATABASE` / `COPY FROM DATABASE` with scenarios) | use the functions; for restore/repair set `anofox_scenario_allow_internal_writes`, then `RESET` |
| `Scenario '…' already exists` | name taken | pick another name, or `scenario_drop` the old one *(ask first)* |
| `Invalid scenario name` / `exceeds the maximum length of 63 characters` | letters, digits, `_` only, starting with a letter or `_`, ≤ 63 chars | e.g. `price_import` instead of `price-import` |
| `is attached as '…'. DETACH it before dropping` | `scenario_drop` of an attached scenario | `DETACH alias`, then drop *(ask first)* |
| `other scenarios branch from it` | drop or merge of a scenario with branches | drop the branches first *(ask first)*; a merged branch counts until dropped |
| `is frozen. Unfreeze it with CALL scenario_unfreeze` | write to a frozen scenario | branch it with `from_scenario`; or unfreeze *(ask first, log why)* |
| `is frozen. Unfreeze it before merging` | `scenario_merge` of a frozen scenario | unfreeze *(ask first)*, then merge *(ask first)* |
| `was already merged back into the base` | second merge, or unfreeze of a merged scenario (`merged_at` is set in `scenario_list()`) | nothing to do; a new scenario for further changes |
| `the base changed underneath it` | merge conflict under `on_conflict := 'abort'` (overlay or drift, keyed or keyless) | show `scenario_merge_preview(s)` `WHERE conflict`; the user picks `'ours'` / `'theirs'` *(ask first)* or redoes the change over the current base |
| `Violates foreign key constraint` (merge) | a merged row references a parent missing in the base | add the parent to the scenario or base; nothing was applied |
| `is still referenced by a foreign key` (merge) | the scenario deletes a parent row with its children, or changes a referenced key | merge the child changes first in a scenario of their own |
| `the key exists in the base table` / `the key was already inserted or modified in this scenario` | `INSERT` of an existing key | `UPDATE`, `INSERT OR REPLACE` / `ON CONFLICT`, or delete it first |
| `UNIQUE constraint on scenario table` / `NOT NULL constraint failed` / `CHECK constraint failed` | the merged row violates a base constraint | fix the values |
| `modified the same row twice` | one statement updates a row through several source rows | deduplicate the source (`DISTINCT ON`, aggregate) |
| `There are no UNIQUE/PRIMARY KEY constraints that refer to this table` | `ON CONFLICT` / `INSERT OR REPLACE` on a keyless table | `MERGE INTO`, or a PK on the base table |
| `attached in read-only mode` / `transaction is launched in read-only mode` | write through `READ_ONLY` / in `BEGIN TRANSACTION READ ONLY`; a changing `scenario_*` function on a read-only host database | re-`ATTACH` without `READ_ONLY` / read-write transaction / open the host read-write |
| `this transaction already modified database` | the transaction already wrote another attached database | commit first; host + its scenarios count as one database |
| `Cannot change configuration option` | `SET` after `SET lock_configuration = true` | set options (telemetry opt-out) before locking |

## Functions

Every verb is a table function: `CALL f(...)` and `SELECT * FROM f(...)` both work.

| Call | Returns | Notes |
|---|---|---|
| `scenario_create(name, [description], mode := 'delta'\|'materialized', from_scenario := parent, base := catalog, key_columns := MAP {'t': ['col', ...]})` | `success` | Unbranched delta (default): one registry row. `materialized`: copies every base table. `from_scenario`: a delta over the parent's current state that copies the parent's existing deltas and pre-images, declared keys, base catalog and DuckLake pin. `base`: another attached catalog as base (DuckLake: pinned to creation time). `materialized` excludes `from_scenario` and `base`, which also exclude each other. |
| `scenario_create_attach(name, [description], mode := ..., from_scenario := ..., base := ..., key_columns := ..., alias := name)` | `success` | Registers and immediately `ATTACH`es a scenario (**autocommit-only**); attach failure rolls back creation atomically. |
| `scenario_drop(name, if_exists := false)` | `success` | Removes deltas, copies, declared keys. With `if_exists := true`, missing scenarios return `false` instead of throwing. Still refuses while attached or while branches exist. |
| `scenario_freeze(name)` / `scenario_unfreeze(name)` | `success` | Rejects / allows writes through every handle; reads keep working. A merged scenario stays frozen. |
| `scenario_list()` | `scenario_id, name, mode, frozen, parent, created_at, description, merged_at` | `parent` is the parent's name; `merged_at` is NULL until merged. Works even while `USE alias` / `USE SCENARIO alias` is active (unwraps host catalog). |
| `ATTACH 'name' AS alias (TYPE scenario [, READ_ONLY])` / `DETACH alias` | | The read/write surface: `alias.t`. Per connection; re-attach in every new session. |
| `scenario_table(table_name, scenario)` | `<table columns>` | Zero-ATTACH read of a table or view as of `scenario` (attached fast path when attached; `'main'` falls back to host). Backs `AT (SCENARIO => ...)`. |
| `scenario_compare(scenarios, query_sql)` | `scenario, <query columns>` | Fans `query_sql` (`SELECT`) over `scenarios VARCHAR[]` and combines via `UNION ALL`. Backs `COMPARE SCENARIOS (...) AS (...)`. |
| `scenario_eval(scenario, query_sql)` | `<query columns>` | Evaluates `query_sql` against `scenario` without `ATTACH`. Backs `IN SCENARIO`. |
| `scenario_what_if(dml_sql, query_sql, compare := false)` | `<query columns>` (or `scenario, ...`) | Ephemeral algebraic CTE rewrite of `INSERT`/`UPDATE`/`DELETE` in `dml_sql` with zero `__anofox_scenario` writes. `compare := true` adds `'main'` vs `'what_if'`. Backs `WHAT IF (...)`. |
| `scenario_diff(scenario, table)` | `<key columns>, change_type, column_name, old_value, new_value` | Scenario vs. its origin. One row per changed column (`modified`) or per `added` / `removed` key; values as text, no values for `removed`. |
| `scenario_diff(a, b, table)` | same | `old` = `a`, `new` = `b`; `'main'` = the base table (for a DuckLake scenario: at its pinned snapshot). |
| `scenario_diff_summary(scenario)` | `table_name, rows_added, rows_modified, rows_removed` | One row per table the scenario wrote: "which tables did it touch". |
| `scenario_diff_macros(scenario)` / `scenario_diff_macros(a, b)` | `schema_name, macro_name, macro_type, change_type, old_definition, new_definition` | Macro changes vs. the origin, or between two sides (`'main'` or a scenario). A merged scenario still lists what it changed. |
| `scenario_merge_preview(scenario)` | `table_name, key, action, conflict` | No side effects. `key` as text; keyless tables list one row per copy, `key` = the whole row. Macro changes: `table_name` NULL, `key` the macro, `action` `create macro` / `replace macro` / `drop macro`. |
| `scenario_merge(scenario, on_conflict := 'abort'\|'ours'\|'theirs', snapshot := name, snapshot_schema := schema)` | `tables_changed, rows_applied, conflicts_resolved, macros_changed` | Applies the delta and the macro changes. `snapshot` freezes `snapshot_schema` (default: the schemas changed) as a materialized scenario. On success: frozen, `merged_at` set, delta empty, macro definitions kept. An empty plan (preview lists no rows) is a no-op: `0, 0, 0, 0`, the scenario stays open and unfrozen. A branch's merge includes its parent's changes. Referenced tables first. Drift exceptions below. |
| `scenario_refresh(name, key_columns := MAP {...})` | `refreshed_tables` | Deprecated; only to declare `key_columns` for a keyless table not written yet. |
| `scenario_migrate()` | `migrated_scenarios, migrated_snapshots` | One-way upgrade of a v0.1 database. |

## Settings

| Setting | Default | Meaning |
|---|---|---|
| `anofox_scenario_telemetry_enabled` | `true` | Anonymous usage telemetry (`extension_loaded`: version, platform). Opt out with `SET anofox_scenario_telemetry_enabled = false` after `LOAD`, **before** `SET lock_configuration = true`. The load event itself fires during `LOAD`: to stop it too, set env `DATAZOO_DISABLE_TELEMETRY=1`. Off in CI. |
| `anofox_scenario_suppression_hash_limit` | `4194304` | Updated/deleted keys per table hashed in memory for scans (~16 bytes each). Above it, scans probe the delta's index: less memory, no parallel scan. `0` = always the index. |
| `anofox_scenario_allow_internal_writes` | `false` | Lets SQL write `__anofox_scenario` (restore, repair). Set it only for that, then `RESET` it. |

## Base edits a merge does not detect

A merge treats a base edit to a row the scenario updated or deleted as a conflict (*drift*),
compared with the materialized copy, the pinned lake snapshot, or (delta scenarios) the row as
it was when the scenario first touched it. Exceptions:

- **Keyless tables of delta scenarios** (no PK, no `key_columns`): a delete whose copies are
  no longer all in the base *is* a conflict (`abort` refuses; `theirs` deletes nothing for that
  value; `ours` deletes the copies that remain). Not flagged: a delete that still finds enough
  copies. Keyless inserts always apply, so with `ours` / `theirs` a changed row can end up in
  both versions.
- **Deltas written by v2026.11.13 or earlier** (before pre-images): a base edit is overwritten.
- **Rows a branch inherited from a materialized parent**: a base edit is overwritten.

Remedy: declare `key_columns`, merge right after the dry run, or redo the change in a fresh
scenario over the current base.

## Transactions (the one place for BEGIN / COMMIT advice)

- Scenario writes, `scenario_create` / `_freeze` / `_unfreeze` / `_drop` and host-base
  `scenario_merge` run in the caller's transaction: `ROLLBACK` undoes them. Host writes and
  any number of scenarios on the same host commit atomically together.
- Wrap a host-base merge in `BEGIN ... COMMIT` to check the base before anyone sees it;
  `ROLLBACK` leaves the scenario mergeable.
- A DuckLake merge needs autocommit (no `BEGIN`): the lake commits on its own and cannot be
  rolled back.
- Writing a *different* attached database in the same transaction is refused.

Example: [behaviour.md](behaviour.md), "Transactions".

## Macros

`CREATE [OR REPLACE] MACRO alias.m(...)` and `DROP MACRO alias.m` work in a scenario and leave
the base alone until the merge. `alias.m(...)` (or `m(...)` after `USE alias`) finds the
scenario's definition, else the base's; a dropped one is gone. A macro resolved through a
scenario reads the scenario's tables and macros (unqualified names only), so
`alias.mapping()` is the dry run. After the merge the base macro reads the base. A run pins
a version through `scenario_merge(s, snapshot := 'v3_pinned', snapshot_schema := 'mapping')`:
a frozen materialized copy of that schema's tables and macros right after the merge, attached
`READ_ONLY`. Inside it, names it does not hold fail ("does not exist") instead of reading the
live database.
Materialized scenarios copy the base's macros at creation. Recipe: `anofox-scenario-safe-change`,
"Mapping macros".

## Schema changes

DDL inside a scenario is rejected, except macros; change the base instead. New base tables appear in delta
scenarios automatically (materialized ones keep their table set).

- **`ALTER TABLE t ADD COLUMN`** on the base reaches every scenario, attached or not, also
  when it has changed `t`, and in materialized scenarios and branches. Rows the scenario
  changed before show the value the base rows got: the column's `DEFAULT`, NULL without one
  (also NULL for a volatile default such as `nextval(...)`). Scenarios can then write the
  column, and `scenario_diff` / `scenario_merge` include it.
- **`DROP COLUMN`, `RENAME COLUMN`, a column type change, `RENAME TO`, `DROP TABLE`** on a base
  table are refused while any scenario has unmerged changes to it (`… has unmerged changes to
  it`): merge the scenario first. A scenario without changes to the table does not block it.
  Materialized copies keep their old columns.

Example: [behaviour.md](behaviour.md), "Base schema changes".

## 4-Tier SQL Syntax (DuckDB 2.0+)

Activate with `SET active_grammar_extensions = ['scenario'];` or `SET current_dialect = 'scenario';`
(contextual keywords only — no reserved-keyword regressions; quote literal names `freeze` or `at`).
On DuckDB 1.5.6, call the backing `scenario_*` functions directly.

| Tier | Syntax | Notes |
|---|---|---|
| **1 (DDL)** | `CREATE [MATERIALIZED] SCENARIO s [FROM p \| OVER cat] [WITH KEYS (t (c1, ...))] [COMMENT '...'] [ATTACH [AS a]]` | Without `ATTACH`: transactional. With `ATTACH`: autocommit-only (`CREATE SCENARIO ... ATTACH requires autocommit`). |
| **1 (DDL)** | `ATTACH SCENARIO s [AS a] [READ ONLY]`, `DETACH SCENARIO [IF EXISTS] a`, `USE SCENARIO a`, `ALTER SCENARIO s FREEZE\|UNFREEZE\|ADD KEYS (...)`, `FREEZE\|UNFREEZE SCENARIO s`, `DROP SCENARIO [IF EXISTS] s`, `SHOW SCENARIOS` | `USE SCENARIO` unwraps the host catalog; `SHOW SCENARIOS` is composable in subqueries/CTEs. |
| **2 (Diff/Merge)** | `DIFF SCENARIO s`, `DIFF SCENARIO s ON t`, `DIFF SCENARIO a AGAINST\|TO\|VS b ON t`, `DIFF SCENARIO s [AGAINST\|TO\|VS b] MACROS`, `PREVIEW MERGE SCENARIO s`, `MERGE SCENARIO s [ON CONFLICT ABORT\|OURS\|THEIRS] [SNAPSHOT snap [SCHEMA sch]]` | All `DIFF` and `PREVIEW MERGE` forms are composable `SelectAtom`s. `MERGE SCENARIO` never collides with `MERGE INTO`. |
| **3 (Reads)** | `FROM t AT (SCENARIO => 's')`, `COMPARE SCENARIOS (s1, s2, ...) AS (SELECT ...)`, `IN SCENARIO s (SELECT ...)` | Backed by `scenario_table`, `scenario_compare`, `scenario_eval`. Attached fast path when attached; preserves aliases & CTE scope. |
| **4 (What-If)** | `WHAT IF (<dml>; ...) SELECT ...` / `WHAT IF (...) COMPARE (SELECT ...)` | Backed by `scenario_what_if`. Pure algebraic CTEs, zero `__anofox_scenario` writes, NULL-safe predicates; works on read-only DBs, views, DuckLake, Parquet. Unsupported DML (`UPDATE ... FROM`, `DELETE ... USING`, `ON CONFLICT`, `MERGE INTO`, `RETURNING`, DML `WITH` CTEs, DDL) errors with `use a persistent scenario (CREATE SCENARIO) instead`. |
