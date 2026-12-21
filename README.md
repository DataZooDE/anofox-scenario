<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/assets/logo-dark.svg">
    <source media="(prefers-color-scheme: light)" srcset="docs/assets/logo-light.svg">
    <img alt="anofox-scenario — Git-like branching and what-if analysis for DuckDB" src="docs/assets/logo-light.svg" width="450" height="90">
  </picture>
</p>

<h3 align="center">Git-Like Branching &amp; What-If Analysis for DuckDB</h3>

<p align="center">
  <a href="https://github.com/DataZooDE/anofox-scenario/actions/workflows/MainDistributionPipeline.yml"><img src="https://github.com/DataZooDE/anofox-scenario/actions/workflows/MainDistributionPipeline.yml/badge.svg?branch=main" alt="Build Status"></a>
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-BSL_1.1-blue.svg" alt="License"></a>
  <img src="https://img.shields.io/badge/DuckDB-v2.0.1%20%7C%20v1.5.6-green.svg" alt="DuckDB Compatibility">
  <a href="#-claude-code-skills-ai-pair-programming"><img src="https://img.shields.io/badge/Claude_Code-AI_skills_plugin-8A2BE2.svg" alt="Claude Code AI skills plugin"></a>
</p>

<p align="center">
  <img src="docs/assets/architecture-overview.svg" alt="anofox-scenario architecture: DuckDB tables, DuckLake catalogs, read-only files, and parent scenarios flow through the optional DuckDB 2.0 Scenario SQL dialect or standard Scenario Catalog and portable SQL API into five core engine subsystems producing what-if KPI comparisons, typed diffs and drift reports, atomic merge-back, and frozen audit snapshots" width="880">
</p>

---

**anofox-scenario** gives you Git-like branches, multi-scenario KPI comparisons, dry-run
validation, frozen audit snapshots, and ephemeral `WHAT IF` queries directly inside DuckDB.
Change data in a branch, inspect the exact diff, then merge it back or throw it away — without
copying your tables or touching the original.

```sql
INSTALL anofox_scenario FROM community;
LOAD anofox_scenario;
SET active_grammar_extensions = ['scenario'];   -- DuckDB 2.0+ first-class scenario SQL

-- Self-contained example: nothing below modifies the real `demand` table.
CREATE OR REPLACE TABLE demand (id INTEGER PRIMARY KEY, region VARCHAR, qty DOUBLE);
INSERT INTO demand VALUES (1, 'US', 100), (2, 'US', 120), (3, 'EU', 80), (4, 'EU', 90);

-- 1. Zero-write inline WHAT IF (no scenario created!)
WHAT IF (UPDATE demand SET qty = qty * 0.9 WHERE region = 'EU')
COMPARE (SELECT region, sum(qty) AS total_qty FROM demand GROUP BY region ORDER BY region);

-- 2. Persistent branch, edit, compare side by side, and diff
CREATE SCENARIO optimistic COMMENT 'US demand +10%' ATTACH;
UPDATE optimistic.demand SET qty = qty * 1.1 WHERE region = 'US';

PIVOT (
    COMPARE SCENARIOS (main, optimistic) AS (
        SELECT region, sum(qty) AS total_qty FROM demand GROUP BY region
    )
) ON scenario USING first(total_qty) GROUP BY region ORDER BY region;

DIFF SCENARIO optimistic ON demand;
```

Only the rows you actually change are stored, so a scenario over a 100-million-row table costs
you the rows you touched — not a copy.

> **DuckDB 1.5.6?** The PEG syntax above requires DuckDB 2.0+ (and is **off by default** until
> you run `SET active_grammar_extensions = ['scenario'];`). On DuckDB 1.5.6 — or in parameterized
> apps — use the identical portable table functions (`scenario_create_attach`, `scenario_table`,
> `scenario_compare`, `scenario_eval`, `scenario_what_if`). See [§5, the DuckDB 1.5.6 Portable Surface](#5-duckdb-156-portable-surface).

> **Built for AI pair-programming.** Install the bundled
> **[Claude Code plugin](#-claude-code-skills-ai-pair-programming)** so your assistant writes
> correct branching, `WHAT IF`, `COMPARE SCENARIOS`, diff, macro, and merge SQL from plain
> English: `/plugin marketplace add DataZooDE/anofox-scenario` → `/plugin install anofox-scenario@anofox-scenario`.

---

## Contents

- [Is This for You?](#is-this-for-you)
- [Installation](#installation)
- [Quick Start](#quick-start)
  - [1. Create, Edit & Inspect a Scenario](#1-create-edit--inspect-a-scenario)
  - [2. Branch & Freeze](#2-branch--freeze)
  - [3. Preview, Merge Back & Clean Up](#3-preview-merge-back--clean-up)
  - [4. Branch SQL Macros](#4-branch-sql-macros)
  - [5. DuckDB 1.5.6 Portable Surface](#5-duckdb-156-portable-surface)
- [Core Concepts](#core-concepts)
- [Multi-Language Support (Python)](#multi-language-support-python)
- [Documentation & Runnable Examples](#documentation--runnable-examples)
- [API Reference Summary](#api-reference-summary)
- [Claude Code Skills (AI pair-programming)](#-claude-code-skills-ai-pair-programming)
- [Development](#development)
- [Limitations](#limitations)
- [Feedback & Telemetry](#feedback--telemetry)
- [License](#license)
- [Related Projects](#related-projects)

---

### Is This for You?

**A good fit if** you want to:

- **S&OP and demand planning** — branch demand shifts, promotions, or supply disruptions and compare KPIs with `COMPARE SCENARIOS`
- **Quick counterfactuals** — run zero-write `WHAT IF` queries over tables, views, Parquet/CSV/JSON files, or `READ_ONLY` databases
- **Budget planning** — keep baseline, optimistic, and pessimistic variants side by side inside one `.duckdb` file
- **Safe ETL & repricing dry runs** — validate `UPDATE`/`DELETE`/`MERGE INTO` against real constraints before merging back
- **Audit trails & pinned mappings** — freeze materialized baselines, pin DuckLake snapshots, and version SQL mapping macros with schema-scoped snapshots

**Not a fit if** you need multiple people writing to the same scenario concurrently, cluster-scale
distributed writes, table DDL inside a branch (table schema changes are rejected by design;
`CREATE [OR REPLACE] MACRO` / `DROP MACRO` are the intentional exception), or constraint-checked
edits inside ephemeral `WHAT IF` (which compiles to pure CTEs and skips PK/UNIQUE/CHECK/FK —
use `CREATE SCENARIO` instead).

---

## Installation

Requires DuckDB **v1.5.6+** (source-compatible with v1.5.5+). Builds are published for
**v2.0.1** and **v1.5.6** from the same source tree (see [docs/UPDATING.md](docs/UPDATING.md)).

```sql
INSTALL anofox_scenario FROM community;
LOAD anofox_scenario;
SELECT extension_version FROM duckdb_extensions() WHERE extension_name = 'anofox_scenario';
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
On DuckDB 2.0, launch the shell with `-unsigned` before loading a local build.

</details>

---

## Quick Start

Enable the composable DuckDB 2.0 grammar (or `SET current_dialect = 'scenario';` for the
exclusive dialect slot):

<!-- doc-snippets: new session -->
```sql
SET active_grammar_extensions = ['scenario'];
```

### 1. Create, Edit & Inspect a Scenario

```sql
CREATE OR REPLACE TABLE products (id INTEGER PRIMARY KEY, name VARCHAR, price DECIMAL(10,2));
INSERT INTO products VALUES (1, 'Widget', 9.99), (2, 'Gadget', 24.50);

-- Register AND attach in one autocommit step (use CREATE SCENARIO + ATTACH inside BEGIN...COMMIT)
CREATE SCENARIO price_increase COMMENT 'Analyzing 10% price increase' ATTACH AS pi;

UPDATE pi.products SET price = price * 1.1 WHERE id = 1;
INSERT INTO pi.products VALUES (3, 'Doohickey', 5.00);
DELETE FROM pi.products WHERE id = 2;

-- Base is untouched; AT (SCENARIO => ...) takes the scenario name (not the attach alias)
SELECT count(*) FROM products;                                    -- 2
SELECT count(*) FROM products AT (SCENARIO => 'price_increase');  -- 2 (zero-ATTACH read!)
DIFF SCENARIO price_increase;                                     -- per-table summary
DIFF SCENARIO price_increase ON products;                         -- column-level diff
```

| id | change_type | column_name | old_value | new_value |
|----|-------------|-------------|-----------|-----------|
| 1  | modified    | price       | 9.99      | 10.99     |
| 2  | removed     | NULL        | NULL      | NULL      |
| 3  | added       | NULL        | NULL      | NULL      |

### 2. Branch & Freeze

```sql
CREATE SCENARIO price_increase_eu FROM price_increase;
CREATE MATERIALIZED SCENARIO q2_approved COMMENT 'Board sign-off';
FREEZE SCENARIO q2_approved;
```

### 3. Preview, Merge Back & Clean Up

```sql
-- Inspect planned actions & 3-way drift conflicts first (no side effects)
PREVIEW MERGE SCENARIO price_increase;

-- Drop child branch before merging or dropping its parent
DROP SCENARIO price_increase_eu;

-- Apply changes atomically (ABORT | OURS | THEIRS)
MERGE SCENARIO price_increase ON CONFLICT ABORT;

DETACH SCENARIO pi;
DROP SCENARIO IF EXISTS price_increase;
```

A successful merge returns `(tables_changed, rows_applied, conflicts_resolved, macros_changed)`,
freezes the scenario, sets `merged_at`, and empties its row delta (keeping its macro overlay).

### 4. Branch SQL Macros

Draft a new version of a mapping macro alongside its code table, dry-run both together, diff
the definition, and merge atomically:

<!-- doc-snippets: new session -->
```sql
SET active_grammar_extensions = ['scenario'];

CREATE OR REPLACE TABLE codes (src VARCHAR PRIMARY KEY, tgt VARCHAR);
INSERT INTO codes VALUES ('AG', 'SP'), ('WE', 'SH');
CREATE MACRO map_code(c) AS (SELECT tgt FROM codes WHERE src = c);

CREATE SCENARIO mapping_v2 COMMENT 'map RE, ignore case' ATTACH AS v2;
INSERT INTO v2.codes VALUES ('RE', 'BP');
CREATE OR REPLACE MACRO v2.map_code(c) AS (SELECT tgt FROM codes WHERE src = upper(c));

SELECT v2.map_code('re') AS dry_run, map_code('re') AS live_base;  -- 'BP', NULL
DIFF SCENARIO mapping_v2 MACROS;
MERGE SCENARIO mapping_v2;
```

To pin a mapping version for long-running jobs, keep it in a dedicated schema and run
`MERGE SCENARIO mapping_v2 SNAPSHOT mapping_v2_pinned SCHEMA mapping`. See
[05 Snapshots, Macros & Audit](docs/guide/05-snapshots-macros-and-audit.md) and the
[design record](docs/design/scenario-macros.md).

### 5. DuckDB 1.5.6 Portable Surface

Every scenario operation in Tiers 1–4 has a portable backing table function that works
identically on **DuckDB 1.5.6 and 2.0.1** (plain `ATTACH`/`DETACH` and `PIVOT` are stock DuckDB
and work on both):

<!-- doc-snippets: new session -->
```sql
CREATE OR REPLACE TABLE p_demand (id INTEGER PRIMARY KEY, region VARCHAR, qty DOUBLE);
INSERT INTO p_demand VALUES (1, 'US', 100), (2, 'EU', 80);

SELECT * FROM scenario_what_if(
    $$UPDATE p_demand SET qty = qty * 0.9 WHERE region = 'EU'$$,
    $$SELECT region, sum(qty) AS total_qty FROM p_demand GROUP BY region ORDER BY region$$,
    compare := true
);

CALL scenario_create_attach('p_opt', 'US +10%');
UPDATE p_opt.p_demand SET qty = qty * 1.1 WHERE region = 'US';

SELECT * FROM scenario_table('p_demand', 'p_opt') ORDER BY id;
SELECT * FROM scenario_compare(
    ['main', 'p_opt'],
    $$SELECT region, sum(qty) AS total_qty FROM p_demand GROUP BY region$$
) ORDER BY region, scenario;
SELECT * FROM scenario_eval('p_opt', $$SELECT sum(qty) AS total_qty FROM p_demand$$);

DETACH p_opt;
CALL scenario_drop('p_opt', if_exists := true);
```

---

## Core Concepts

### Delta-Main Architecture

`anofox-scenario` stores only modifications per `(scenario, table)` in `__anofox_scenario` and
merges them on read. Plain `SELECT * FROM products` **always reads the untouched base table**;
only scenario-scoped reads merge the delta:

```text
   SELECT * FROM opt.products
   SELECT * FROM products AT (SCENARIO => 'opt')
   IN SCENARIO opt SELECT * FROM products
                        │
                        ▼
            ┌───────────────────────┐
            │  Merge-on-Read Scan   │
            │ (delta first + mask)  │
            └───────────────────────┘
               │                 │
               ▼                 ▼
     ┌───────────────────┐  ┌──────────────────────────┐
     │   Base Table      │  │   Delta Table (changes)  │
     │   (untouched)     │  │   __anofox_scenario      │
     │   main.products   │  │   .s1_delta_products     │
     └───────────────────┘  └──────────────────────────┘
```

Because everything lives inside the host `.duckdb` file, copying the file copies every scenario
and snapshot with it. With the extension loaded, `__anofox_scenario` is read-only for plain SQL
(`UPDATE`/`DELETE`/`DROP` fail with a permission error; restores use
`anofox_scenario_allow_internal_writes`).

### Choosing a Scenario Mode

| Mode | How to start | Base changes after creation… | Storage cost | Constraints? |
|---|---|---|---|---|
| **Ephemeral `WHAT IF`** | `WHAT IF (...) SELECT ...` | Live at query time | Zero (pure CTEs) | Not enforced |
| **Delta** *(default)* | `CREATE SCENARIO s` | Show through on untouched rows; pre-images detect drift on touched keyed rows | Metadata + changed rows (lazy deltas) | Enforced |
| **Materialized** | `CREATE MATERIALIZED SCENARIO s` | Completely invisible (isolated copy) | Full copy of host base tables | Enforced |
| **DuckLake snapshot** | `CREATE SCENARIO s OVER lake` | Completely invisible (pinned to `created_at`) | Metadata + changed rows | Enforced |

See [02 Choosing Your Mode](docs/guide/02-choosing-your-mode.md) for the "Delta vs Materialized"
and "Keyless vs `WITH KEYS`" walkthroughs.

---

## Multi-Language Support (Python)

Scenarios persist in the `.duckdb` file; `ATTACH` and `SET active_grammar_extensions` are
per-connection:

```python
import duckdb

con = duckdb.connect("planning.duckdb")
con.execute("LOAD anofox_scenario;")
con.execute("SET active_grammar_extensions = ['scenario'];")

df = con.execute("""
    COMPARE SCENARIOS (main, optimistic, pessimistic) AS (
        SELECT region, sum(qty) AS total_qty FROM demand GROUP BY region
    )
""").df()

# DuckDB 1.5.6 portable equivalent (omit SET active_grammar_extensions):
df_156 = con.execute("""
    SELECT * FROM scenario_compare(
        ['main', 'optimistic', 'pessimistic'],
        $$SELECT region, sum(qty) AS total_qty FROM demand GROUP BY region$$
    )
""").df()
```

---

## Documentation & Runnable Examples

Documentation is structured as **two interlinked streams** — jump straight to the hub at
[`docs/README.md`](docs/README.md):

| Stream | Document | What's inside |
|---|---|---|
| **Stream 1 · User Guides** | [01 Getting Started](docs/guide/01-getting-started.md) | 5-min onboarding, 2.0 vs 1.5.6, 4-step ladder |
| **Stream 1 · User Guides** | [02 Choosing Your Mode](docs/guide/02-choosing-your-mode.md) | Mode matrix, `WITH KEYS` vs keyless, `ATTACH` vs `AT`/`COMPARE` |
| **Stream 1 · User Guides** | [03 What-If & Comparison](docs/guide/03-what-if-and-comparison.md) | S&OP variants, `COMPARE SCENARIOS`, `AT`, inline `WHAT IF` |
| **Stream 1 · User Guides** | [04 Safe Changes & Merge](docs/guide/04-safe-changes-and-merge.md) | Dry runs, `DIFF`, `PREVIEW MERGE`, 3-way drift, `ROLLBACK`, undo |
| **Stream 1 · User Guides** | [05 Snapshots, Macros & Audit](docs/guide/05-snapshots-macros-and-audit.md) | Frozen baselines, DuckLake pins, audit logs, macro version pinning |
| **Stream 1 · User Guides** | [06 Tips, Pitfalls & Recipes](docs/guide/06-tips-pitfalls-and-recipes.md) | Top 12 golden rules, Python, backup/restore, settings, error cheat sheet |
| **Stream 1 · Reference** | [docs/API_REFERENCE.md](docs/API_REFERENCE.md) | Complete 4-tier syntax, all 17 functions, all 4 settings, internal layout, limits |
| **Stream 2 · Architecture** | [docs/architecture/](docs/architecture/README.md) | 8 chapters with 6 Mermaid diagrams, Source Map, Glossary ([compat index](docs/spec/architecture.md)) |
| **Stream 2 · Design / Ops** | [scenario-macros.md](docs/design/scenario-macros.md) · [UPDATING.md](docs/UPDATING.md) | Macro design record & DuckDB 1.5.6 / 2.0 bump guide |
| **Runnable Examples** | [examples/](examples/README.md) | 9 self-contained `.sql` scripts verified by `make check-examples` |

---

## API Reference Summary

### Catalog & 4-Tier SQL Syntax (DuckDB 2.0+)

| Tier | Syntax |
|---|---|
| Catalog SQL | `ATTACH 'name' AS alias (TYPE scenario [, READ_ONLY])` · `DETACH alias` · `SELECT / INSERT / UPDATE / DELETE / TRUNCATE / MERGE INTO / ON CONFLICT / RETURNING / CREATE OR REPLACE MACRO` |
| Tier 1 (DDL) | `CREATE [MATERIALIZED] SCENARIO <name> [FROM \| OVER \| WITH KEYS \| COMMENT] [ATTACH [AS <alias>]]` · `ATTACH/DETACH/USE/ALTER/FREEZE/UNFREEZE/DROP SCENARIO [IF EXISTS]` · `SHOW SCENARIOS` |
| Tier 2 (Diff/Merge) | `DIFF SCENARIO <s> [ON <t>]` · `DIFF SCENARIO <a> AGAINST\|TO\|VS <b> ON <t>` · `DIFF SCENARIO <s> [AGAINST\|TO\|VS <b>] MACROS` · `PREVIEW MERGE SCENARIO <s>` · `MERGE SCENARIO <s> [ON CONFLICT ABORT\|OURS\|THEIRS] [SNAPSHOT <snap> [SCHEMA <sch>]]` |
| Tier 3 (Reads) | `FROM <t> AT (SCENARIO => '<s>')` · `COMPARE SCENARIOS (s1, s2, ...) AS (<select>)` · `IN SCENARIO <s> <select>` |
| Tier 4 (Ephemeral) | `WHAT IF (<dml>; ...) SELECT ...` · `WHAT IF (<dml>; ...) COMPARE (<select>)` |

### All 17 Registered Table Functions (DuckDB 1.5.6 & 2.0.1)

| Group | Functions |
|---|---|
| **Lifecycle** (8) | `scenario_create`, `scenario_create_attach` *(autocommit-only)*, `scenario_drop(name [, if_exists := false])`, `scenario_freeze`, `scenario_unfreeze` *(refuses merged)*, `scenario_list`, `scenario_refresh` *(deprecated)*, `scenario_migrate` |
| **Diff** (3) | `scenario_diff(s, t)` / `(a, b, t)`, `scenario_diff_summary(s)`, `scenario_diff_macros(s)` / `(a, b)` |
| **Merge-Back** (2) | `scenario_merge_preview(s)`, `scenario_merge(s [, on_conflict := 'abort'\|'ours'\|'theirs'] [, snapshot := ...] [, snapshot_schema := ...])` |
| **Tier 3 / 4** (4) | `scenario_table(table_name, scenario)` *(table first!)*, `scenario_compare(scenarios, query_sql)`, `scenario_eval(scenario, query_sql)`, `scenario_what_if(dml_sql, query_sql [, compare := false])` |

### Settings (4)

| Setting | Default | Purpose |
|---|---|---|
| `anofox_scenario_suppression_hash_limit` | `4194304` | Max `U`/`D` keys hashed in memory per table for parallel scans (`0` = always index probe) |
| `anofox_scenario_allow_internal_writes` | `false` | Escape hatch allowing SQL writes/DDL on `__anofox_scenario` (for `IMPORT DATABASE` / repair) |
| `anofox_scenario_telemetry_enabled` | `true` | Anonymous load-event telemetry to EU PostHog cloud (also `DATAZOO_DISABLE_TELEMETRY=1`; auto-off in CI). See [TELEMETRY.md](TELEMETRY.md) |
| `datazoo_banner` | `true` | Daily interactive terminal banner (also `DATAZOO_NO_BANNER=1`) |

Full parameter details, edge cases, and examples: [docs/API_REFERENCE.md](docs/API_REFERENCE.md).

---

## 🤖 Claude Code Skills (AI pair-programming)

Install the bundled [Claude Code](https://claude.com/claude-code) plugin so your assistant knows
every 4-tier SQL statement, portable function, constraint rule, and error message:

```text
/plugin marketplace add DataZooDE/anofox-scenario
/plugin install anofox-scenario@anofox-scenario
```

| Skill | Use it to |
|---|---|
| `anofox-scenario-what-if` | Build plan variants (S&OP, budgets), branch them, run `COMPARE SCENARIOS` / `AT (SCENARIO => ...)` / ephemeral `WHAT IF`, forecast per scenario |
| `anofox-scenario-safe-change` | Dry-run bulk DML / `MERGE INTO` / mapping macros, review `DIFF SCENARIO` and `PREVIEW MERGE SCENARIO`, resolve 3-way drift conflicts |
| `anofox-scenario-snapshot-audit` | Freeze approved materialized or DuckLake baselines, pin mapping macro schemas, diff vs live actuals, keep audit logs |
| `anofox-scenario-reference` | Look up all 17 functions, 4-tier syntax, settings, transactions, concurrency, and error → cause → fix |

See [`plugins/anofox-scenario/README.md`](plugins/anofox-scenario/README.md). Test locally with
`claude --plugin-dir ./plugins/anofox-scenario`.

---

## Development

Prerequisites: CMake 3.5+, a C++17 compiler, Ninja (recommended), and OpenSSL development
libraries. Supported on Linux (x86_64), macOS (x86_64 and ARM64), and Windows.

```bash
git clone --recurse-submodules https://github.com/DataZooDE/anofox-scenario.git
cd anofox-scenario

GEN=ninja make          # fast incremental build
make debug              # debug build with symbols
make test               # 3,800+ assertions across 58 portable SQL + 7 DuckDB 2.0 PEG + 3 C++ tests
GEN=ninja make release && make check-docs && make check-examples
scripts/check_compat_stray_headers.sh

./build/release/test/unittest "test/sql/attach_basic.test"   # one test file
```

Try a locally built extension (pass `-unsigned` on DuckDB 2.0):

```bash
./build/release/duckdb -unsigned
```

```sql
LOAD 'build/release/extension/anofox_scenario/anofox_scenario.duckdb_extension';
SELECT * FROM duckdb_extensions() WHERE extension_name = 'anofox_scenario';
```

Internals & architecture: [docs/architecture/README.md](docs/architecture/README.md).

---

## Limitations

- **DDL restrictions:** table DDL is rejected inside scenarios; `CREATE [OR REPLACE] MACRO` and
  `DROP MACRO` are supported.
- **Keyless tables:** tables without a PK or `WITH KEYS` / `key_columns :=` use bag semantics.
- **Overlay isolation:** default delta scenarios show live base edits on untouched rows — use
  `MATERIALIZED` or `OVER <ducklake>` for complete isolation.
- **`WHAT IF` scope:** pure algebraic CTE rewrite does **not** enforce table constraints,
  rejects `UPDATE ... FROM`, `DELETE ... USING`, `MERGE INTO`, `ON CONFLICT`, `TRUNCATE`,
  `RETURNING`, tuple `SET`, DML CTEs, and macros reading modified tables (views expand). In
  DuckDB's CLI, avoid line-ending `;` inside multi-line `WHAT IF (...)` or the following
  statement executes against the **live database**.
- **Tier 3 macro dispatch:** attached scenarios dispatch overridden macros in `COMPARE SCENARIOS`,
  `IN SCENARIO`, and `scenario_table` over views; detached scenarios error until attached.
- **DuckLake:** merge requires autocommit; keyed `DELETE ... RETURNING` and any
  `MERGE INTO ... RETURNING` on non-DuckDB bases are not supported yet.

Complete list: [docs/API_REFERENCE.md](docs/API_REFERENCE.md#macros).

---

## Feedback & Telemetry

If `anofox_scenario` misbehaves, please [open an issue](https://github.com/DataZooDE/anofox-scenario/issues)
with a minimal reproducer. Unexpected internal errors from scenario functions include that link.

The extension emits an anonymous `extension_loaded` telemetry event to the EU PostHog cloud
(envelope only — version, platform, no user data or SQL; details in
[TELEMETRY.md](TELEMETRY.md)). Disable with `SET anofox_scenario_telemetry_enabled = false;`
(or env `DATAZOO_DISABLE_TELEMETRY=1`, auto-off in CI). Silence the daily interactive terminal
banner with `SET datazoo_banner = false;` or `DATAZOO_NO_BANNER=1`.

---

## License

This project is licensed under the **Business Source License 1.1 (BSL)**.

| | |
|---|---|
| **License** | [BSL 1.1](LICENSE) |
| **Production Use** | Allowed — use it internally in your business |
| **Development, research, evaluation** | Allowed |
| **Modification and distribution** | Allowed — under BSL terms |
| **Hosted or embedded offering** | Not allowed without a commercial license from [DataZoo GmbH](https://www.datazoo.de) *(i.e., exposing the scenario API as a managed service or inside a product shipped to third parties; internal use is fine)* |
| **Change Date** | 5 years from first publication → MPL 2.0 |

---

## Related Projects

- [DuckDB](https://duckdb.org/) — The in-process analytical database
- [anofox-forecast](https://github.com/DataZooDE/anofox-forecast) — Statistical timeseries forecasting
- [anofox-decide](https://github.com/DataZooDE/anofox-decide) — Calibrated decision models & PEG SQL dialect for DuckDB
- [anofox-visualization](https://github.com/DataZooDE/anofox-visualization) — Declarative charting inside DuckDB SQL
- [DuckLake](https://github.com/duckdb/ducklake) — Lakehouse metadata management

---

<p align="center">
  <sub>Built with care by <a href="https://www.datazoo.de">DataZoo GmbH</a></sub>
</p>
