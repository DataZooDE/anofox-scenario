<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/assets/logo-dark.svg">
    <source media="(prefers-color-scheme: light)" srcset="docs/assets/logo-light.svg">
    <img alt="anofox-scenario" src="docs/assets/logo-light.svg" height="80">
  </picture>
</p>

<h3 align="center">Git-Like Branching for DuckDB</h3>

<p align="center">
  <a href="https://github.com/DataZooDE/anofox-scenario/actions/workflows/MainDistributionPipeline.yml"><img src="https://github.com/DataZooDE/anofox-scenario/actions/workflows/MainDistributionPipeline.yml/badge.svg?branch=main" alt="Build Status"></a>
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-BSL_1.1-blue.svg" alt="License"></a>
  <img src="https://img.shields.io/badge/DuckDB-v1.5.5%2B%20%7C%202.0-green.svg" alt="DuckDB Compatibility">
  <a href="#-claude-code-skills-ai-pair-programming"><img src="https://img.shields.io/badge/Claude_Code-AI_skills_plugin-8A2BE2.svg" alt="Claude Code AI skills plugin"></a>
</p>

---

**anofox-scenario** gives you Git-like branches over your DuckDB tables. Change data in a
branch, see exactly what changed, then keep it or throw it away — without ever copying the
table or touching the original.

```sql
INSTALL anofox_scenario FROM community;
LOAD anofox_scenario;

-- Given any existing table, e.g. forecast(id, region, qty).
-- Branch it. Nothing below modifies the real `forecast` table.
CALL scenario_create('optimistic', 'demand +10%');
ATTACH 'optimistic' AS opt (TYPE scenario);

UPDATE opt.forecast SET qty = qty * 1.1 WHERE region = 'US';

SELECT * FROM opt.forecast;                          -- the what-if world
SELECT * FROM forecast;                              -- the real world, untouched
SELECT * FROM scenario_diff('optimistic', 'forecast');  -- exactly what differs
```

That's the whole idea. Only the rows you actually change are stored, so a scenario over a
100-million-row table costs you the rows you touched — not a copy.

> **🤖 Built for AI pair-programming.** anofox-scenario ships an installable
> **[Claude Code plugin](#-claude-code-skills-ai-pair-programming)** whose skills follow the
> ways people use scenarios — what-if planning, dry-running a change before merging it,
> freezing an approved plan — so your assistant writes correct branching, diff and merge SQL
> from a plain-English request. Install with
> `/plugin marketplace add DataZooDE/anofox-scenario` → `/plugin install anofox-scenario@anofox-scenario`.

### Is this for you?

**A good fit if** you want to model what-ifs on data that fits on one machine, test a change
before applying it, keep several named variants of a dataset side by side, or hand someone a
single file containing both a baseline and the alternatives. Typical uses:

- **S&OP and demand planning** — model demand shifts, supply disruptions, or price changes
- **Budget planning** — keep optimistic, pessimistic, and baseline variants side by side
- **Data validation** — try an ETL or migration change in a branch before applying it for real
- **Audit trails** — freeze an approved plan as a point-in-time record you can diff against later

**Not a fit if** you need multiple people writing to the same scenario concurrently, you're
working at data-lake scale across a cluster, or you need to change the *schema* inside a
branch — DDL in scenarios is rejected by design. The one exception is macros: `CREATE [OR
REPLACE] MACRO` and `DROP MACRO` branch like rows, so a SQL mapping can be drafted, dry-run,
reviewed and merged like data.

---

## Installation

Requires DuckDB v1.5.5 or later; builds are published for DuckDB v2.0.1 and v1.5.6 from the same
source (see [docs/UPDATING.md](docs/UPDATING.md)).

```sql
INSTALL anofox_scenario FROM community;
LOAD anofox_scenario;
```

<details>
<summary>Build from source instead</summary>

```bash
git clone --recurse-submodules https://github.com/DataZooDE/anofox-scenario.git
cd anofox-scenario
GEN=ninja make
make test
```

The extension is built at
`build/release/extension/anofox_scenario/anofox_scenario.duckdb_extension`.

</details>

---

## Quick Start

### 1. Create a Scenario

```sql
LOAD anofox_scenario;

CREATE TABLE products (id INTEGER PRIMARY KEY, name VARCHAR, price DECIMAL(10,2));
INSERT INTO products VALUES (1, 'Widget', 9.99), (2, 'Gadget', 24.50);

-- Register a scenario for what-if analysis
CALL scenario_create('price_increase', 'Analyzing 10% price increase impact');
```

### 2. Make Modifications

A scenario is an **attached catalog** — you edit it with ordinary SQL, and the base
table is never written to.

```sql
ATTACH 'price_increase' AS pi (TYPE scenario);

UPDATE pi.products SET price = price * 1.1 WHERE id = 1;
INSERT INTO pi.products VALUES (3, 'Doohickey', 5.00);
DELETE FROM pi.products WHERE id = 2;
```

```sql
SELECT count(*) FROM products;     -- 2, base untouched
SELECT count(*) FROM pi.products;  -- 2, merged view (1 updated, 1 added, 1 removed)
```

### 3. Compare Changes

```sql
SELECT * FROM scenario_diff('price_increase', 'products');
```

| id | change_type | column_name | old_value | new_value |
|----|-------------|-------------|-----------|-----------|
| 1  | modified    | price       | 9.99      | 10.99     |
| 2  | removed     | NULL        | NULL      | NULL      |
| 3  | added       | NULL        | NULL      | NULL      |

```sql
-- Per-table rollup
SELECT * FROM scenario_diff_summary('price_increase');

-- Diff any two sides, not just against the base
SELECT * FROM scenario_diff('main', 'price_increase', 'products');
```

### 4. Branch and Freeze

```sql
-- Branch off an existing scenario, inheriting its changes
CALL scenario_create('price_increase_eu', from_scenario := 'price_increase');

-- Full copy instead of a delta: immune to later base changes
CALL scenario_create('q2_approved', mode := 'materialized');

-- Reject further writes through the scenario; reads keep working. A frozen
-- materialized scenario is a point-in-time snapshot.
CALL scenario_freeze('q2_approved');
```

### 5. Merge Back

```sql
-- Inspect the planned actions and any conflicts first (no side effects)
SELECT * FROM scenario_merge_preview('price_increase');
```

| table_name | key | action | conflict |
|------------|-----|--------|----------|
| products   | 1   | update | false    |
| products   | 3   | insert | false    |
| products   | 2   | delete | false    |

```sql
-- Merge refuses while branches exist, so drop the child from step 4 first
CALL scenario_drop('price_increase_eu');

-- Apply the scenario's changes to the base table
SELECT * FROM scenario_merge('price_increase', on_conflict := 'abort');
```

On success the scenario ends up frozen with an empty delta. Use `on_conflict := 'ours'` to let
the scenario win or `'theirs'` to let the base win, instead of aborting.

A base edit to a row the scenario also changed, made after the scenario's change, is reported
as a conflict too: the scenario remembers each base row as it was when it first touched it.

```sql
DETACH pi;  -- handle gone, scenario data persists
```

### 6. Branch Macros

Macros branch like rows: draft a new version of a mapping macro in a scenario, dry-run it on
the scenario's rows, review the definition diff, merge it. Every other DDL stays rejected.

<!-- doc-snippets: new session -->
```sql
CREATE TABLE codes (src VARCHAR PRIMARY KEY, tgt VARCHAR);
INSERT INTO codes VALUES ('AG', 'SP'), ('WE', 'SH');
CREATE MACRO map_code(c) AS (SELECT tgt FROM codes WHERE src = c);

CALL scenario_create('mapping_v2', 'map RE, ignore case');
ATTACH 'mapping_v2' AS v2 (TYPE scenario);
INSERT INTO v2.codes VALUES ('RE', 'BP');
CREATE OR REPLACE MACRO v2.map_code(c) AS (SELECT tgt FROM codes WHERE src = upper(c));

SELECT v2.map_code('re');   -- 'BP': the scenario's macro over the scenario's rows
SELECT map_code('re');      -- NULL: the base is untouched

SELECT macro_name, change_type FROM scenario_diff_macros('mapping_v2');
SELECT * FROM scenario_merge('mapping_v2');   -- rows and macro, one transaction
```

To pin a version for the runs that use it, keep the mapping in a schema of its own and merge
with `snapshot := 'mapping_v2_pinned', snapshot_schema := 'mapping'`: that schema's tables and
macros, right after the merge, are frozen as a materialized scenario that runs attach
read-only, so later merges never change a run in flight. See
[Macros in the API reference](docs/API_REFERENCE.md) and the
[design note](docs/design/scenario-macros.md).

---

## Core Concepts

### Delta-Main Architecture

anofox-scenario uses the **Delta-Main pattern** for efficient copy-on-write storage:

```
┌─────────────────────────────────────────────────┐
│                   User Query                    │
│         SELECT * FROM products                  │
└─────────────────────────────────────────────────┘
                        │
                        ▼
┌─────────────────────────────────────────────────┐
│              Merge-on-Read View                 │
│    Combines base data + scenario deltas         │
└─────────────────────────────────────────────────┘
         │                           │
         ▼                           ▼
┌─────────────────┐       ┌─────────────────────┐
│   Base Table    │       │    Delta Table      │
│   (Immutable)   │       │   (Modifications)   │
│   main.products │       │ s1_delta_products   │
└─────────────────┘       └─────────────────────┘
```

Delta tables live in the host database under the internal `__anofox_scenario` schema, named
`s<scenario_id>_delta_<table>`. Because everything is inside the host database, a `.duckdb` file
carries its scenarios with it — copy the file and the branches come along. With the extension
loaded, that schema is read-only for SQL: only the scenario functions and attached scenarios
change it, so a frozen scenario cannot be unfrozen or edited with a plain `UPDATE` (restores and
repairs use the `anofox_scenario_allow_internal_writes` setting, see the
[API reference](docs/API_REFERENCE.md#sql-access-to-the-internal-schema)).

**Benefits:**
- **Cheap scenario creation** — delta mode writes one registry row, whatever the size of the schema; a table's delta is created by its first write
- **Storage proportional to changes** — only deltas stored
- **Full analytical performance** — DuckDB columnar scans on unchanged data

### Choosing a scenario mode

This is the one real decision at `scenario_create`, and it comes down to whether the scenario
should notice later changes to the base table.

| Mode | Create with | Base changes after creation… | Cost |
|------|-------------|------------------------------|------|
| **Delta** (default) | `scenario_create('s')` | …show through, except on rows the scenario already touched | Metadata only |
| **Materialized** | `mode := 'materialized'` | …are invisible; the scenario is fully isolated | Copies every base table |
| **DuckLake snapshot** | `base := '<attached lake>'` | …are invisible; reads pinned to creation time | No copy |

Use the default for a short-lived what-if against a stable base. Use `materialized` when the
scenario must stay reproducible even while the base keeps moving — for example an approved plan
you'll be audited on later.

### Scenario Lifecycle

```
scenario_create()                      Register a scenario
        │
        ├── ATTACH (TYPE scenario)     Read/write it with ordinary SQL
        │
        ├── scenario_create(           Branch a child scenario
        │       from_scenario := ...)
        │
        ├── scenario_diff()            Diff against baseline or another scenario
        │
        ├── scenario_freeze()          Reject writes (a point-in-time snapshot when materialized)
        │
        ├── scenario_merge()           Apply changes back to the base
        │
        └── scenario_drop()            Clean up when done
```

---

## API Reference

### Reading and Writing

| Statement | Description |
|-----------|-------------|
| `ATTACH 'name' AS alias (TYPE scenario)` | Expose the scenario as a catalog — this is the entire read/write UX |
| `SELECT / INSERT / UPDATE / DELETE / TRUNCATE` on `alias.<table>` | Ordinary SQL; reads merge base + delta, writes go to the delta |
| `DETACH alias` | Drop the handle; scenario data persists |

### Scenario Management

| Function | Description |
|----------|-------------|
| `CALL scenario_create(name, [desc], [mode := 'delta'\|'materialized'], [from_scenario := parent], [base := catalog], [key_columns := MAP {...}])` | Register a scenario. `materialized` copies every base table; `from_scenario` branches; `base` uses another attached catalog (DuckLake bases pin to creation time); `key_columns` declares row identity for tables without a PK |
| `CALL scenario_drop(name)` | Remove the scenario and its delta/materialized tables. Refuses while attached or while branches exist |
| `CALL scenario_freeze(name)` / `scenario_unfreeze(name)` | Reject/allow writes; reads keep working. A frozen materialized scenario is a snapshot |
| `SELECT * FROM scenario_list()` | `scenario_id, name, mode, frozen, parent, created_at, description, merged_at` |
| `SELECT * FROM scenario_refresh(name, [key_columns := MAP {...}])` | Deprecated: tables added to the base after `scenario_create` are writable without it. Only declares `key_columns` for keyless tables the scenario does not track yet |
| `SELECT * FROM scenario_migrate()` | One-way migration of a legacy v0.1 database into the v2 layout |

### Comparison

| Function | Description |
|----------|-------------|
| `SELECT * FROM scenario_diff(scenario, table)` | Diff against origin: `<key cols>` (every column for keyless tables), `change_type` (`added`/`removed`/`modified`), `column_name`, `old_value`, `new_value` |
| `SELECT * FROM scenario_diff(a, b, table)` | Diff any two sides (`'main'` or any scenario); `old` = side a, `new` = side b |
| `SELECT * FROM scenario_diff_summary(scenario)` | Per-table `rows_added / rows_modified / rows_removed` |
| `SELECT * FROM scenario_diff_macros(scenario)` / `(a, b)` | Macro changes: `schema_name, macro_name, macro_type, change_type, old_definition, new_definition` |

Diffs stream through the engine, so filters and aggregates compose normally and PK columns
keep their native types. Tables without a PK or a declared `key_columns` are compared as bags
of rows: every column is the identity and a changed row shows as `removed` + `added`.

### Merge-Back

| Function | Description |
|----------|-------------|
| `SELECT * FROM scenario_merge_preview(scenario)` | Planned actions: `table_name, key, action, conflict`. Streaming, no side effects; macro changes have `table_name` NULL |
| `SELECT * FROM scenario_merge(scenario, [on_conflict := 'abort'\|'ours'\|'theirs'], [snapshot := name], [snapshot_schema := schema])` | Apply the delta to the base; returns `tables_changed, rows_applied, conflicts_resolved, macros_changed`. `snapshot` also freezes one schema of the result as a materialized scenario (a pinned version). `abort` (default) throws on conflict; `ours` = scenario wins; `theirs` = base wins. On success the scenario ends frozen with an empty delta; a scenario with nothing to merge is a no-op and stays open |

### Snapshots and Audit Notes

There is no separate snapshot or protocol API. For a point-in-time capture, create a
materialized scenario and freeze it:

<!-- doc-snippets: new session -->
```sql
CALL scenario_create('q2_approved', mode := 'materialized');
CALL scenario_freeze('q2_approved');
```

For audit notes, use a plain table — see the recipe in
[docs/API_REFERENCE.md](docs/API_REFERENCE.md#protocols--audit-notes).

For complete API documentation, including isolation tiers and current limitations, see
[docs/API_REFERENCE.md](docs/API_REFERENCE.md).

---

## 🤖 Claude Code Skills (AI pair-programming)

**Branching is easier when your AI assistant knows the semantics.** anofox-scenario ships an
installable [Claude Code](https://claude.com/claude-code) plugin. Its skills are organised by
what you are trying to do rather than by function, and every SQL example in them is executed
against the extension before a release. Ask for *"model US demand +10% and EU -20% as two
variants and compare them by region"* or *"dry-run this price import, show me the diff, and
merge it with base winning conflicts"*, and Claude writes the `scenario_create` / `ATTACH` /
`scenario_diff` / `scenario_merge` SQL.

Install in any Claude Code session:

```
/plugin marketplace add DataZooDE/anofox-scenario
/plugin install anofox-scenario@anofox-scenario
```

| Skill | Use it to |
|-------|-----------|
| `anofox-scenario-what-if` | Build plan variants (S&OP, budgets), branch them, compare KPIs and rows across variants, forecast per scenario with `anofox_forecast` |
| `anofox-scenario-safe-change` | Dry-run an ETL step, migration or bulk fix, review the diff and merge preview, merge with a conflict policy or discard |
| `anofox-scenario-snapshot-audit` | Freeze an approved plan, pin to a DuckLake snapshot, see what changed since approval, keep audit notes |
| `anofox-scenario-reference` | Look up signatures, row identity, constraints, transactions and concurrency, and the cause and fix for each error message |

The skills live in [`plugins/anofox-scenario/`](plugins/anofox-scenario/). For in-repo
development, load them directly with `claude --plugin-dir ./plugins/anofox-scenario`.
Combine with the [anofox-forecast plugin](https://github.com/DataZooDE/anofox-forecast#-claude-code-skills-ai-pair-programming)
for forecasting inside scenarios.

---

## Development

Prerequisites: CMake 3.5+, a C++17 compiler, Ninja (recommended), and OpenSSL development
libraries. Supported on Linux (x86_64), macOS (x86_64 and ARM64), and Windows.

```bash
git clone --recurse-submodules https://github.com/DataZooDE/anofox-scenario.git
cd anofox-scenario

GEN=ninja make          # fast incremental build
make debug              # debug build with symbols
make test               # 1,100+ assertions across 28 test files

./build/release/test/unittest "test/sql/attach_basic.test"   # one test file
```

To try a locally built extension:

```bash
./build/release/duckdb
```

```sql
LOAD 'build/release/extension/anofox_scenario/anofox_scenario.duckdb_extension';
SELECT * FROM duckdb_extensions() WHERE extension_name = 'anofox_scenario';
```

For how the extension works internally — the read and write paths, the delta contract, the
isolation tiers, and a map of the source tree — see
[docs/spec/architecture.md](docs/spec/architecture.md).

---

## Limitations

- **DDL restrictions**: schema modifications are not permitted inside scenarios, except
  `CREATE [OR REPLACE] MACRO` / `DROP MACRO`
- **Keyless tables**: tables with no PRIMARY KEY use bag semantics for UPDATE/DELETE/MERGE
  INTO, `scenario_diff` and merge-back (host and DuckLake bases). `ON CONFLICT` needs a `UNIQUE`
  conflict target. Declare `key_columns :=` for keyed matching
- **Overlay isolation**: in the default `delta` mode, base changes show through unless the
  scenario touched the same key — use `mode := 'materialized'` or a DuckLake `base :=` for
  full isolation

See [docs/API_REFERENCE.md](docs/API_REFERENCE.md) for the complete list.

---

## Contributing

Contributions are welcome. Development is test-first: add a failing case in `test/sql/`, make it
pass, and keep `make test` green. See [Development](#development) for build commands and
[docs/spec/architecture.md](docs/spec/architecture.md) for how the internals fit together.

Bug reports are most useful with a minimal reproducer — the `CREATE TABLE`, the
`scenario_create`, and the statement that misbehaves.

---

## Feedback

If `anofox_scenario` misbehaves or does something surprising, please
[open an issue](https://github.com/DataZooDE/anofox-scenario/issues). Scenario
lifecycles interact with real schemas and constraints we cannot reproduce here, so a
report with your setup is the fastest path to a fix. Errors from the lifecycle
functions end with that link.

If it saved you time, a star on the repo helps other people find it.

The first time you load the extension in an interactive terminal each day, a small
banner says the same thing. It never prints when output is piped, in notebooks, or in
CI. Silence it with `SET datazoo_banner = false;` or `DATAZOO_NO_BANNER=1`.

## License

This project is licensed under the **Business Source License 1.1 (BSL)**.

| | |
|---|---|
| 📜 **License** | [BSL 1.1](LICENSE) |
| ✅ **Production Use** | Allowed — use it internally in your business |
| ✅ **Development, research, evaluation** | Allowed |
| ✅ **Modification and distribution** | Allowed — under BSL terms |
| ❌ **Hosted or embedded offering** | Not allowed — no SaaS offering or embedding in a product for third parties without a commercial license from [DataZoo GmbH](https://www.datazoo.de) |
| 📅 **Change Date** | 5 years from first publication → MPL 2.0 |

See the [LICENSE](LICENSE) file for the complete license text.

---

## Related Projects

- [DuckDB](https://duckdb.org/) - The in-process analytical database
- [anofox-forecast](https://github.com/DataZooDE/anofox-forecast) - Statistical timeseries forecasting
- [DuckLake](https://github.com/duckdb/ducklake) - Lakehouse metadata management

---

<p align="center">
  <sub>Built with care by <a href="https://www.datazoo.de">DataZoo GmbH</a></sub>
</p>
