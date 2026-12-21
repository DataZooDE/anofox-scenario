> **User Guide (Stream 1)** · [Docs Hub](../README.md) · [API Reference](../API_REFERENCE.md) · [Architecture (Stream 2)](../architecture/README.md)

# 01 — Getting Started

Go from zero to your first what-if simulation, multi-scenario comparison, diff, and safe merge
in about five minutes — whether you are a planner exploring demand shifts, a data engineer
testing an ETL change, or a DuckDB developer embedding scenarios in an app.

## 1. Install and verify

Requires **DuckDB v1.5.6+** (source-compatible with v1.5.5+; published for **v2.0.1** and **v1.5.6** from one source tree).

```sql
INSTALL anofox_scenario FROM community;
LOAD anofox_scenario;
SELECT extension_version FROM duckdb_extensions() WHERE extension_name = 'anofox_scenario';
```

To try a local source build instead, start DuckDB with **`-unsigned`** (required on DuckDB 2.0
for locally built extensions):

```bash
git clone --recurse-submodules https://github.com/DataZooDE/anofox-scenario.git
cd anofox-scenario
GEN=ninja make
make test
./build/release/duckdb -unsigned -c "LOAD 'build/release/extension/anofox_scenario/anofox_scenario.duckdb_extension'; SELECT count(*) FROM scenario_list();"
```

## 2. DuckDB 2.0 SQL Syntax vs. DuckDB 1.5.6 Portable Functions

**Important:** on DuckDB 2.0+, the first-class 4-tier SQL syntax is **off by default** after
`LOAD anofox_scenario;` so it never alters DuckDB's parser unless you opt in. Forgetting to
enable it causes a plain parser `syntax error` on `CREATE SCENARIO` or `WHAT IF`.

Pick the activation that fits your session:

| Setting (DuckDB 2.0+) | Scope | When to use |
|---|---|---|
| `SET active_grammar_extensions = ['scenario'];` *(recommended)* | Composable | Works alongside other DuckDB 2.0 grammar extensions (e.g., `duckpgq`, pipe SQL). Clear with `SET active_grammar_extensions = [];`. |
| `SET current_dialect = 'scenario';` | Exclusive | Sets DuckDB's single active dialect slot (replaces any other dialect). Clear with `RESET current_dialect;`. |

Both settings enable the **exact same grammar rules**, and all new keywords (`scenario`,
`scenarios`, `diff`, `against`, `vs`, `preview`, `unfreeze`, `keys`, `compare`, `what`,
`macros`, `snapshot`, `conflict`, `abort`, `ours`, `theirs`, `over`, `materialized`) stay
**contextual** — tables and columns with those names continue to work.

**On DuckDB 1.5.6** (which lacks DuckDB 2.0's PEG grammar API), use the portable backing table
functions (`scenario_create_attach`, `scenario_table`, `scenario_compare`, `scenario_eval`,
`scenario_what_if`, `scenario_diff`, `scenario_merge`). They run the exact same engine and
work identically on **both** 1.5.6 and 2.0.1.

> **Under the hood:** See [4-Tier SQL Syntax & WHAT IF](../architecture/sql-syntax-and-what-if.md)
> for how `GrammarExtension` and `DialectExtension` share one rule set and lower directly to
> standard DuckDB AST nodes, and [DuckDB 1.5.6 / 2.0 Compatibility](../architecture/duckdb-compatibility.md)
> for the dual-build architecture.

## 3. The 4-Step Progressive Mental Model

You don't need to commit to full Git-style ceremony for a quick calculation. Start at the
lightest rung that fits your question:

| Rung | You write | Persists to DB? | Base changes show through? | Best for |
|---|---|---|---|---|
| **1. Ephemeral `WHAT IF`** | `WHAT IF (UPDATE ...) SELECT ...` | No (pure CTEs) | Live | Quick read-only counterfactuals on tables, views, Parquet, or `READ_ONLY` DBs |
| **2. Delta scenario** *(default)* | `CREATE SCENARIO s` | Yes (lazy delta) | On untouched rows | Short-lived what-if variants, ETL dry runs, merge-back |
| **3. Materialized scenario** | `CREATE MATERIALIZED SCENARIO s` | Yes (full copy) | No (isolated) | Approved plans, baselines, audit snapshots (+ `FREEZE`) |
| **4. DuckLake snapshot** | `CREATE SCENARIO s OVER lake` | Metadata only | No (pinned) | O(1) isolated snapshots over an attached DuckLake catalog |

For the full comparison and executable "Aha!" demos, see
[02 Choosing Your Mode](02-choosing-your-mode.md).

## 4. Your First 5 Minutes (Self-Contained Walkthrough)

Every block below runs verbatim in a fresh DuckDB 2.0 session.

<!-- doc-snippets: new session -->
```sql
SET active_grammar_extensions = ['scenario'];

CREATE OR REPLACE TABLE gs_forecast (
    id     INTEGER PRIMARY KEY,
    region VARCHAR NOT NULL,
    qty    DOUBLE  NOT NULL CHECK (qty >= 0)
);
INSERT INTO gs_forecast VALUES
    (1, 'US', 100), (2, 'US', 120),
    (3, 'EU', 80),  (4, 'EU', 90);
```

### Step A — Try an instant read-only `WHAT IF` (no scenario created)

```sql
WHAT IF (UPDATE gs_forecast SET qty = qty * 1.15 WHERE region = 'US')
COMPARE (
    SELECT region, sum(qty) AS total_qty FROM gs_forecast GROUP BY region ORDER BY region
);
```

Nothing was created or written — `__anofox_scenario` does not even exist yet.

### Step B — Create a persistent scenario, attach it, and edit it

`CREATE SCENARIO ... ATTACH` registers **and** attaches in one autocommit step:

```sql
CREATE SCENARIO gs_opt COMMENT 'US demand +10%' ATTACH;

UPDATE gs_opt.gs_forecast SET qty = qty * 1.10 WHERE region = 'US';
INSERT INTO gs_opt.gs_forecast VALUES (5, 'APAC', 60);
```

Your real table `gs_forecast` is untouched (still 4 rows). Only the 3 changed/added rows are
stored in `__anofox_scenario`.

### Step C — Compare across variants and inspect the diff

```sql
-- Multi-scenario KPI comparison (works without ATTACH too!)
PIVOT (
    COMPARE SCENARIOS (main, gs_opt) AS (
        SELECT region, sum(qty) AS total_qty FROM gs_forecast GROUP BY region
    )
) ON scenario USING first(total_qty) GROUP BY region ORDER BY region;
```

```sql
-- Per-table counts first, then exact row/column diff
DIFF SCENARIO gs_opt;
DIFF SCENARIO gs_opt ON gs_forecast;
```

### Step D — Preview, merge back, and clean up

```sql
PREVIEW MERGE SCENARIO gs_opt;
MERGE SCENARIO gs_opt ON CONFLICT ABORT;
```

The base table `gs_forecast` now holds the 5 updated rows, and `gs_opt` is automatically frozen
with an empty delta (`SHOW SCENARIOS;` shows `merged_at` populated). When you are done:

```sql
DETACH SCENARIO gs_opt;
DROP SCENARIO IF EXISTS gs_opt;
```

### Same workflow on DuckDB 1.5.6 (or in parameterized apps)

<!-- doc-snippets: new session -->
```sql
CREATE OR REPLACE TABLE gs_p_forecast (id INTEGER PRIMARY KEY, region VARCHAR, qty DOUBLE);
INSERT INTO gs_p_forecast VALUES (1, 'US', 100), (2, 'EU', 80);

-- Ephemeral WHAT IF (no scenario created)
SELECT * FROM scenario_what_if(
    $$UPDATE gs_p_forecast SET qty = qty * 1.15 WHERE region = 'US'$$,
    $$SELECT region, sum(qty) AS total_qty FROM gs_p_forecast GROUP BY region ORDER BY region$$,
    compare := true
);

-- Persistent create + attach, edit, compare, diff, preview, merge, drop
CALL scenario_create_attach('gs_p_opt', 'US +10%');
UPDATE gs_p_opt.gs_p_forecast SET qty = qty * 1.10 WHERE region = 'US';

SELECT * FROM scenario_table('gs_p_forecast', 'gs_p_opt') ORDER BY id;
SELECT * FROM scenario_compare(
    ['main', 'gs_p_opt'],
    $$SELECT region, sum(qty) AS total_qty FROM gs_p_forecast GROUP BY region$$
) ORDER BY region, scenario;
SELECT * FROM scenario_diff('gs_p_opt', 'gs_p_forecast') ORDER BY id;
SELECT * FROM scenario_merge_preview('gs_p_opt');
SELECT * FROM scenario_merge('gs_p_opt', on_conflict := 'abort');

DETACH gs_p_opt;
CALL scenario_drop('gs_p_opt', if_exists := true);
```

> **Watch the argument order:** `scenario_table(table_name, scenario)` puts the **table name
> first** (matching `FROM table AT (SCENARIO => 's')`), whereas `scenario_diff(scenario, table)`
> and `scenario_eval(scenario, query)` put the **scenario first**.

## 5. Where does scenario data live?

Everything lives inside your host `.duckdb` file under the `__anofox_scenario` schema — copy
the file and every scenario travels with it. With the extension loaded, plain SQL can `SELECT`
from `__anofox_scenario` but cannot tamper with it (`UPDATE`, `DELETE`, `DROP`, etc. fail with
a permission error).

> **Under the hood:** See [Catalog & Transactions](../architecture/catalog-and-transactions.md)
> for how `ATTACH` exposes a real DuckDB catalog and protects `__anofox_scenario`, and
> [Storage & Read Path](../architecture/storage-and-read-path.md) for the delta-main layout.

## Next Steps

- Run the full script: [`examples/01_quickstart.sql`](../../examples/01_quickstart.sql)
- Choose the right mode & row identity: [02 Choosing Your Mode](02-choosing-your-mode.md)
- Explore multi-scenario S&OP & inline `WHAT IF`: [03 What-If & Comparison](03-what-if-and-comparison.md)
- Learn safe dry runs & conflict resolution: [04 Safe Changes & Merge](04-safe-changes-and-merge.md)
