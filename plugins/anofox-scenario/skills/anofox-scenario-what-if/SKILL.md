---
name: anofox-scenario-what-if
description: >
  What-if planning, counterfactuals, and side-by-side KPI sensitivity analysis on DuckDB tables with anofox_scenario: clone, fork
  or sandbox tables into named variants (optimistic / pessimistic), run ephemeral read-only
  WHAT IF queries (over tables, views, Parquet, or READ_ONLY DBs), compare KPIs with
  COMPARE SCENARIOS, read without ATTACH via AT (SCENARIO => ...) or IN SCENARIO, create and
  attach via CREATE SCENARIO ... ATTACH / USE SCENARIO / SHOW SCENARIOS, enable DuckDB 2.0
  syntax (SET active_grammar_extensions = ['scenario'] / SET current_dialect = 'scenario'),
  or call portable functions (scenario_what_if, scenario_compare, scenario_table,
  scenario_eval, scenario_create_attach). Forecast per scenario with anofox_forecast. Not for
  merging changes (anofox-scenario-safe-change) or frozen approvals
  (anofox-scenario-snapshot-audit).
version: 2026.12.20
user-invocable: false
---

# Anofox Scenario — What-If Planning Playbook

**Extension:** `anofox_scenario` v2026.12.20 | **DuckDB:** v2.0.1 (4-tier SQL syntax + functions) & v1.5.6+ (functions) | **Install:** `INSTALL anofox_scenario FROM community; LOAD anofox_scenario;`

Model what-if variants without modifying the real tables. Only changed rows are stored.
Errors, full signatures & edge cases: `anofox-scenario-reference`. Forecasting per scenario:
[forecast.md](forecast.md).

## Ask first

Applying a variant to the real tables is a merge: follow `anofox-scenario-safe-change` and get
the user's yes first. Drop only scenarios created in this conversation, or after asking.

## Before creating the variants

| Need | Use | Base edits after creation | Cost |
|---|---|---|---|
| One-off read-only counterfactual (incl. Parquet, views, `READ_ONLY` DBs) | `WHAT IF (...) SELECT ...` / `scenario_what_if` | Live | Zero (pure CTEs; **no constraint checks**) |
| Quick what-if on a stable base | `scenario_create('s')` / `CREATE SCENARIO s` (delta) | Show through on untouched rows | One registry row (lazy delta) |
| Variant immune to base churn | `mode := 'materialized'` / `CREATE MATERIALIZED SCENARIO s` | Invisible | Copies all host base tables |
| Same isolation over DuckLake | `base := 'lake'` / `CREATE SCENARIO s OVER lake` | Invisible (pinned) | Metadata only |

- **Keyless tables?** Declare row identity before first write: `WITH KEYS (demand (sku, month))`
  or `key_columns := MAP {'demand': ['sku', 'month']}`.
- **Sub-variants?** `FROM parent` / `from_scenario := 'parent'` copies parent's existing deltas
  (cannot combine with `materialized`).
- **DuckDB 2.0 vs 1.5.6:** On 2.0+, opt in per connection with
  `SET active_grammar_extensions = ['scenario'];` (composable) or `SET current_dialect = 'scenario';`
  (exclusive). On 1.5.6, use `scenario_create_attach`, `scenario_table(table_name, scenario)`
  *(note: **table first**, opposite of `scenario_diff`)*, `scenario_eval`, `scenario_compare`,
  and `scenario_what_if`.

## Critical gotchas

- **Qualify writes (`opt.demand`).** Plain `demand` is the real table. `USE SCENARIO opt` /
  `USE opt` unwraps the host catalog so `SHOW SCENARIOS`, `DIFF SCENARIO`, `MERGE SCENARIO`,
  and `scenario_*()` keep working (`USE memory` switches back).
- **Tier 3 macro dispatch needs `ATTACH`.** Attached scenarios dispatch overridden macros in
  `COMPARE SCENARIOS`, `IN SCENARIO`, and `scenario_table` over views; detached scenarios
  error until attached.
- **No table DDL inside a scenario** (macros excepted). Keep helper tables in `main` or `TEMP`.
- **Diff direction:** `scenario_diff(a, b, 't')` / `DIFF SCENARIO a AGAINST|TO|VS b ON t`
  takes `old` from `a` and `new` from `b`; `'main'` is the real table.
- **Cleanup order:** `DETACH` before `DROP SCENARIO [IF EXISTS]` / `scenario_drop(..., if_exists := true)`; drop branches before their parent.

## The playbook

### 1. Base table

```sql
CREATE TABLE demand (
    sku VARCHAR, region VARCHAR, month DATE, qty DECIMAL(12, 2),
    PRIMARY KEY (sku, region, month));
INSERT INTO demand VALUES
    ('A', 'US', DATE '2026-01-01', 100), ('A', 'EU', DATE '2026-01-01', 80),
    ('B', 'US', DATE '2026-01-01', 50),  ('B', 'EU', DATE '2026-01-01', 40),
    ('A', 'US', DATE '2026-02-01', 110), ('A', 'EU', DATE '2026-02-01', 85),
    ('B', 'US', DATE '2026-02-01', 55),  ('B', 'EU', DATE '2026-02-01', 45);
```

### 2. Create variants and apply assumptions

```sql
CALL scenario_create('optimistic', 'US demand +10%');
CALL scenario_create('pessimistic', 'EU demand -20%, SKU B delisted in EU');

ATTACH 'optimistic' AS opt (TYPE scenario);
ATTACH 'pessimistic' AS pes (TYPE scenario);

UPDATE opt.demand SET qty = qty * 1.1 WHERE region = 'US';
UPDATE pes.demand SET qty = qty * 0.8 WHERE region = 'EU';
DELETE FROM pes.demand WHERE sku = 'B' AND region = 'EU';
```

Assumptions in a table apply as a join (`UPDATE mod.demand SET qty = demand.qty * u.factor FROM uplift u ...`).

### 3. Compare KPIs across variants

```sql
CREATE VIEW demand_by_region AS SELECT region, sum(qty) AS total_qty FROM demand GROUP BY region;
SELECT 'optimistic' AS variant, * FROM opt.demand_by_region
UNION ALL SELECT 'pessimistic', * FROM pes.demand_by_region
ORDER BY region, variant;
```

### 4. Row-level differences

```sql
SELECT * FROM scenario_diff_summary('pessimistic');
SELECT * FROM scenario_diff('pessimistic', 'demand') ORDER BY ALL;
SELECT * FROM scenario_diff('optimistic', 'pessimistic', 'demand') ORDER BY ALL;
```

### 5. Branches (variants of a variant)

```sql
CALL scenario_create('optimistic_promo', from_scenario := 'optimistic');
ATTACH 'optimistic_promo' AS promo (TYPE scenario);
UPDATE promo.demand SET qty = qty + 20 WHERE sku = 'A' AND month = DATE '2026-02-01';
SELECT * FROM scenario_diff('optimistic', 'optimistic_promo', 'demand');
```

To apply a winning branch, follow `anofox-scenario-safe-change` (drop branches before parent).

### 6. Inventory and cleanup

```sql
SELECT name, mode, frozen, parent, merged_at, description FROM scenario_list() ORDER BY name;
DETACH promo;
CALL scenario_drop('optimistic_promo');
```

### 7. DuckDB 2.0+ SQL syntax: `AT`, `COMPARE SCENARIOS`, `IN SCENARIO`, `WHAT IF`

```sql
SET active_grammar_extensions = ['scenario'];

-- Create & attach in one autocommit step, then detach
CREATE SCENARIO upside COMMENT 'US +15%' ATTACH AS up;
UPDATE up.demand SET qty = qty * 1.15 WHERE region = 'US';
DETACH SCENARIO up;

-- Read without ATTACH, or compare scenarios in one query
SELECT * FROM demand AT (SCENARIO => 'upside') WHERE region = 'US' ORDER BY sku, month;
IN SCENARIO upside SELECT region, sum(qty) AS total_qty FROM demand GROUP BY region;
PIVOT (
    COMPARE SCENARIOS (main, upside, optimistic) AS (
        SELECT region, sum(qty) AS total_qty FROM demand GROUP BY region
    )
) ON scenario USING sum(total_qty) ORDER BY region;

-- Ephemeral WHAT IF (zero __anofox_scenario writes; no constraints; views expand, macros over modified tables error)
-- CLI safety: never end a line with ';' inside multi-line WHAT IF (...) or later DML runs against the LIVE DB!
WHAT IF (UPDATE demand SET qty = qty * 0.9 WHERE region = 'EU')
COMPARE (SELECT region, sum(qty) AS total_qty FROM demand GROUP BY region);

DROP SCENARIO IF EXISTS upside;
```

*(Note: `AT (SCENARIO => ...)` takes the scenario name `'upside'`, not an attach alias.)*

## When not to use a scenario

- Multiple writers editing the same scenario concurrently on the same rows.
- Table DDL experiments inside a branch (base `ALTER TABLE ... ADD COLUMN` does propagate).
- Data that does not fit one DuckDB process.
