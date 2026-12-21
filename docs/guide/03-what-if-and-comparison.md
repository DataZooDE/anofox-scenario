> **User Guide (Stream 1)** · [Docs Hub](../README.md) · [API Reference](../API_REFERENCE.md) · [Architecture (Stream 2)](../architecture/README.md)

# 03 — What-If Planning, Comparisons & Ephemeral Queries

Model multiple business assumptions side by side, compare KPIs with one declarative query,
and run instant counterfactuals without polluting your database.

Runnable companion scripts:
- [`examples/02_sop_replenishment_what_if.sql`](../../examples/02_sop_replenishment_what_if.sql)
- [`examples/04_supplier_disruption_resilience.sql`](../../examples/04_supplier_disruption_resilience.sql)
- [`examples/07_ephemeral_what_if_files_and_ro.sql`](../../examples/07_ephemeral_what_if_files_and_ro.sql)

---

## 1. Multi-Variant S&OP / Demand Planning

This pattern mirrors DataZoo's `optimize-replenishment` workflow: pin a **materialized
baseline**, branch named variants off it, apply assumptions with ordinary SQL, and compare
all variants with a single `PIVOT (COMPARE SCENARIOS ...)`.

<!-- doc-snippets: new session -->
```sql
SET active_grammar_extensions = ['scenario'];

CREATE OR REPLACE TABLE wi_skus (
    sku         VARCHAR PRIMARY KEY,
    category    VARCHAR NOT NULL,
    unit_cost   DECIMAL(10,2) NOT NULL,
    safety_base INTEGER NOT NULL
);
INSERT INTO wi_skus VALUES
    ('BBQ-01', 'BBQ',    18.00, 40),
    ('DRK-01', 'Drinks',  4.50, 120),
    ('SNK-01', 'Snacks',  3.20, 90);

CREATE OR REPLACE TABLE wi_plan (
    sku       VARCHAR PRIMARY KEY,
    forecast  INTEGER NOT NULL,
    order_qty INTEGER NOT NULL
);
INSERT INTO wi_plan VALUES
    ('BBQ-01', 100, 140),
    ('DRK-01', 300, 420),
    ('SNK-01', 200, 290);

-- Pin baseline so later ERP loads cannot shift the comparison
CREATE MATERIALIZED SCENARIO wi_base COMMENT 'Frozen Q2 baseline';

-- Branch two variants off the baseline
CREATE SCENARIO wi_heatwave FROM wi_base COMMENT 'Heatwave +40% BBQ/Drinks' ATTACH;
UPDATE wi_heatwave.wi_plan p
SET forecast  = CAST(round(p.forecast * 1.4) AS INTEGER),
    order_qty = CAST(round(p.forecast * 1.4) AS INTEGER) + s.safety_base
FROM wi_heatwave.wi_skus s
WHERE p.sku = s.sku AND s.category IN ('BBQ', 'Drinks');

CREATE SCENARIO wi_crunch FROM wi_base COMMENT 'Supplier cap -20% on Drinks' ATTACH;
UPDATE wi_crunch.wi_plan p
SET order_qty = CAST(round(p.order_qty * 0.8) AS INTEGER)
FROM wi_crunch.wi_skus s
WHERE p.sku = s.sku AND s.category = 'Drinks';
```

### Side-by-side KPI table with `COMPARE SCENARIOS` + `PIVOT`

```sql
PIVOT (
    COMPARE SCENARIOS (wi_base, wi_heatwave, wi_crunch) AS (
        SELECT s.category, sum(p.order_qty * s.unit_cost) AS plan_value
        FROM wi_plan p
        JOIN wi_skus s ON p.sku = s.sku
        GROUP BY s.category
    )
) ON scenario USING first(plan_value) GROUP BY category ORDER BY category;
```

### Row-level diffs (`AGAINST` / `TO` / `VS` are synonyms)

```sql
DIFF SCENARIO wi_base AGAINST wi_heatwave ON wi_plan;
DIFF SCENARIO wi_heatwave VS wi_crunch ON wi_plan;
```

In `DIFF SCENARIO a AGAINST|TO|VS b ON t`, `old_value` always comes from `a` and `new_value`
from `b`.

---

## 2. Zero-`ATTACH` Reads & Cross-Scenario Joins

Once scenarios exist, anyone (including a read-only analyst) can read or join them without
calling `ATTACH`:

```sql
-- Join baseline, heatwave, and crunch side by side:
SELECT b.sku,
       b.order_qty AS base_qty,
       h.order_qty AS heatwave_qty,
       c.order_qty AS crunch_qty
FROM wi_plan AT (SCENARIO => 'wi_base') b
JOIN wi_plan AT (SCENARIO => 'wi_heatwave') h USING (sku)
JOIN wi_plan AT (SCENARIO => 'wi_crunch') c USING (sku)
ORDER BY b.sku;

-- Or scope an entire read-only query to one scenario (no table prefixes):
IN SCENARIO wi_heatwave SELECT sum(order_qty) AS total_units FROM wi_plan;
```

*Tip:* `AT (SCENARIO => ...)` accepts any constant `VARCHAR` expression and also supports
DuckDB aliases (`p: wi_plan AT (SCENARIO => 'wi_base')`, `wi_plan b AT (...)`, `wi_plan AT (...) AS b`)
and `TABLESAMPLE`. If the scenario is already attached, it automatically routes through the
parallel attached `ScenarioScan`.

> **Macro dispatch:** When a scenario is attached, `COMPARE SCENARIOS`, `IN SCENARIO`, and
> `scenario_table` over views dispatch scenario-overridden macros through the attached catalog.
> When detached, invoking an overridden macro raises an error asking you to `ATTACH SCENARIO`
> first.

---

## 3. Ephemeral Inline `WHAT IF` (Zero-Write Counterfactuals)

When you just want to test a hypothesis *right now* — without creating, naming, attaching, or
dropping a scenario — use `WHAT IF`. It compiles into pure chained CTEs and writes **nothing**
to `__anofox_scenario`, so it works on `READ_ONLY` databases, views, DuckLake, and Parquet/CSV/JSON/XLSX files.

> **CLI safety warning:** DuckDB's interactive/piped CLI splits statements on any line ending
> in `;`, even inside `WHAT IF (...)`. A line-ending `;` inside a multi-line `WHAT IF` closes
> the statement early and **executes the following `DELETE` / `UPDATE` / `INSERT` against the
> live database**. Always put chained DML on one line or omit the trailing `;` before `)`.

```sql
-- Chain multiple hypothetical DML statements (NULL-safe predicates).
WHAT IF (
    UPDATE wi_plan SET order_qty = order_qty + 50 WHERE sku = 'BBQ-01'; DELETE FROM wi_plan WHERE sku = 'SNK-01'; INSERT INTO wi_plan VALUES ('ICE-01', 150, 190)
)
COMPARE (
    SELECT count(*) AS skus, sum(order_qty) AS total_units FROM wi_plan
);
```

Output includes a `scenario` column with `'main'` and `'what_if'` so you can wrap
it in `PIVOT` or feed it straight into `anofox_plot`.

**Omit `COMPARE` to return only the counterfactual world:**

```sql
WHAT IF (
    UPDATE wi_plan SET order_qty = order_qty * 2 WHERE sku = 'DRK-01'
)
SELECT sku, order_qty FROM wi_plan ORDER BY sku;
```

### Important `WHAT IF` boundaries

> **Not a constraint validator:** Because `WHAT IF` lowers directly to CTEs (`CASE WHEN coalesce(p, false) ...`, `WHERE NOT coalesce(p, false)`, `UNION ALL`), it does **not** enforce `PRIMARY KEY`, `UNIQUE`, `NOT NULL`, `CHECK`, or `FOREIGN KEY` constraints. Always use a persistent `CREATE SCENARIO` when validating constraints or planning a merge.

- **Supported DML:** `INSERT`, `UPDATE`, and `DELETE` (including subqueries referencing earlier
  chained mutations, `DEFAULT` expressions, expanding views that read modified tables, and
  recomputing generated columns — targeting a generated column directly is refused).
- **Refused (use `CREATE SCENARIO` instead):** `UPDATE ... FROM`, `DELETE ... USING`,
  `MERGE INTO`, `ON CONFLICT`, `RETURNING`, `TRUNCATE`, tuple assignments (`SET (a, b) = ...`),
  `AT` clauses on DML target tables, macros whose body reads a modified table, DML CTEs, and DDL.
- **Supported sources:** base tables, views, DuckLake tables, and relative/file paths ending in
  `.parquet`, `.csv`, `.tsv`, `.json`, `.jsonl`, `.ndjson`, or `.xlsx` (or containing `/` or `\`).

> **Under the hood:** See [4-Tier SQL Syntax & WHAT IF](../architecture/sql-syntax-and-what-if.md#tier-4--ephemeral-inline-what-if-algebraic-cte-engine)
> for how probe-binding, generated-column recomputation, subquery rewriting, and NULL-safe
> lowering work.

---

## 4. Forecasting & Visualization Integration

- **Forecasting per scenario (`anofox_forecast`):** Attach each scenario (because
  `ts_forecast_by` takes a table-name string like `'stockout.sales'`), run forecasts into
  ordinary comparison tables, and chart the curves side by side. See
  [`examples/09_ducklake_and_forecasting.sql`](../../examples/09_ducklake_and_forecasting.sql).
- **Charting (`anofox-visualization`):** Because `COMPARE SCENARIOS` and `WHAT IF ... COMPARE`
  emit a tidy `(scenario, <dimension>, <metric>)` table, their output plugs directly into
  `anofox_plot` or BI tools with no extra reshaping.

---

## Cleanup

```sql
DETACH SCENARIO wi_heatwave;
DETACH SCENARIO wi_crunch;
DROP SCENARIO IF EXISTS wi_heatwave;
DROP SCENARIO IF EXISTS wi_crunch;
DROP SCENARIO IF EXISTS wi_base;
```
