> **User Guide (Stream 1)** · [Docs Hub](../README.md) · [API Reference](../API_REFERENCE.md) · [Architecture (Stream 2)](../architecture/README.md)

# 02 — Choosing Your Mode, Row Identity & Addressing

Three decisions at the start of a workflow save almost every surprise later:
1. **Which isolation mode** (`WHAT IF`, `delta`, `materialized`, or `DuckLake snapshot`)?
2. **What is the row identity** (`PRIMARY KEY`, `WITH KEYS`, or keyless bag)?
3. **How will you address the scenario** (`ATTACH`, `USE SCENARIO`, or zero-`ATTACH` reads)?

---

## 1. Decision Matrix: Which Mode?

| You want to… | Use | Create with | Isolation from later base edits | Storage cost | Constraints checked? | Mergeable? |
|---|---|---|---|---|---|---|
| Test a quick read-only tweak on tables, views, Parquet, or a `READ_ONLY` DB | **Ephemeral `WHAT IF`** | *(nothing to create)* | Live at query time | Zero | **No** (pure CTE rewrite) | No |
| Run a short-lived what-if, ETL dry run, or price change against a stable base | **Delta (overlay)** *(default)* | `CREATE SCENARIO s` | Untouched rows see base edits; touched keyed rows track pre-images for drift | Metadata + changed rows only (lazy deltas) | Yes (`NOT NULL`, `CHECK`, `PK`, `UNIQUE`; `FK` at merge) | Yes |
| Freeze an approved plan, baseline, or audit copy that must never move | **Materialized** | `CREATE MATERIALIZED SCENARIO s` | Complete (full table & macro copy) | Full copy of host base tables | Yes (against copy) | Yes |
| Branch an existing scenario to test sub-variants | **Branch** | `CREATE SCENARIO c FROM p` | Inherits `p`'s base source (live, materialized, or DuckLake pin) | Copies `p`'s existing deltas & macros | Yes | Yes (carries parent's changes) |
| Pin an O(1) isolated snapshot of a DuckLake catalog | **DuckLake snapshot** | `CREATE SCENARIO s OVER lake` | Complete (pinned to `created_at`) | Metadata + changed rows only | Yes | Yes (autocommit) |

### The "Delta vs. Materialized" Aha!

Create one delta scenario and one materialized scenario over the same `budget` table, then
update an **untouched** row in `main`:

<!-- doc-snippets: new session -->
```sql
SET active_grammar_extensions = ['scenario'];

CREATE OR REPLACE TABLE cm_budget (cost_center VARCHAR PRIMARY KEY, amount INTEGER);
INSERT INTO cm_budget VALUES ('ops', 500), ('sales', 700);

CREATE SCENARIO cm_delta;
CREATE MATERIALIZED SCENARIO cm_mat;

-- The base moves on after both scenarios were created:
UPDATE cm_budget SET amount = 999 WHERE cost_center = 'sales';

COMPARE SCENARIOS (main, cm_delta, cm_mat) AS (
    SELECT cost_center, amount FROM cm_budget ORDER BY cost_center
);
```

In the comparison output, `main` and `cm_delta` both show `999` for `sales` (the live base
shows through in `cm_delta`), while `cm_mat` still shows `700` (completely isolated). That is
why **freezing a delta scenario is *not* a point-in-time snapshot** — freeze a *materialized*
or *DuckLake* scenario instead.

> **Under the hood:** See [Storage & Read Path — Isolation Tiers](../architecture/storage-and-read-path.md#isolation-tiers)
> for how lazy deltas, materialized `s<id>_mat_*` copies, and DuckLake `AT (TIMESTAMP => ...)`
> pins are resolved at scan time.

---

## 2. Row Identity: Why `WITH KEYS` Matters for Keyless Tables

Analytical tables loaded from CSV, Parquet, staging pipelines, or DuckLake often have **no
`PRIMARY KEY`**. A table's row identity is locked permanently on its **first write** in this
precedence order:

1. Declared `WITH KEYS (tbl (col1, col2))` (or `key_columns := MAP {'tbl': ['col1', 'col2']}`)
2. The base table's `PRIMARY KEY`
3. **Keyless bag semantics** (whole row is the identity, tracked via a trailing multiplicity column)

### The "Keyless vs. `WITH KEYS`" Aha!

<!-- doc-snippets: new session -->
```sql
SET active_grammar_extensions = ['scenario'];

CREATE OR REPLACE TABLE cm_prices (sku VARCHAR, region VARCHAR, price DECIMAL(10,2));
INSERT INTO cm_prices VALUES ('A', 'US', 10.00), ('B', 'EU', 20.00);

CREATE SCENARIO cm_bag ATTACH;
CREATE SCENARIO cm_keyed WITH KEYS (cm_prices (sku, region)) ATTACH;

UPDATE cm_bag.cm_prices   SET price = 12.00 WHERE sku = 'A';
UPDATE cm_keyed.cm_prices SET price = 12.00 WHERE sku = 'A';

-- Keyless bag diff emits removed + added (cannot tell it was the same row):
DIFF SCENARIO cm_bag ON cm_prices;

-- Keyed diff emits a clean column-level modification:
DIFF SCENARIO cm_keyed ON cm_prices;
```

**Golden rule:** Whenever a keyless table has a natural business key (e.g., `(sku, region)` or
`(supplier_id, start_date)`), declare it with `WITH KEYS` at creation. You get:
- column-level `modified` diffs instead of `removed` + `added` pairs,
- full 3-way drift detection via pre-images on merge-back, and
- key-indexed O(log delta) single-row lookups and updates.

*(Note: `INSERT ... ON CONFLICT (cols)` still requires a base `PRIMARY KEY` or `UNIQUE`
constraint — on `WITH KEYS` tables without one, use `MERGE INTO` instead.)*

> **Under the hood:** See [Storage & Read Path — Keyless Bag Changelog](../architecture/storage-and-read-path.md#keyless-tables-bag-changelog)
> and [Merge-Back & Drift](../architecture/merge-back-and-drift.md) for how multiplicity
> counting and pre-images differ between keyed and keyless deltas.

---

## 3. Addressing Scenarios: `ATTACH` vs. `USE SCENARIO` vs. Zero-`ATTACH`

| Pattern | Writes allowed? | Rewrites branched macros? | Best for |
|---|---|---|---|
| `ATTACH SCENARIO s [AS alias] [READ ONLY]` + `alias.table` | Yes (unless `READ ONLY`) | Yes (`alias.my_macro(...)`) | Multi-step DML, joins across two attached scenarios, macro dry runs, `anofox_forecast` |
| `USE SCENARIO alias` *(or `USE alias`)* | Yes (unless `READ ONLY`) | Yes (`my_macro(...)`) | Interactive exploration when you don't want to prefix every table; host-catalog unwrapping keeps `SHOW SCENARIOS`, `DIFF SCENARIO`, `MERGE SCENARIO`, and `scenario_*()` working! |
| `FROM tbl AT (SCENARIO => 's')` | Read-only | Only if attached (errors if detached & overridden) | Ad-hoc reads & side-by-side joins without `ATTACH` (automatically takes the attached fast path when `s` is already attached!) |
| `COMPARE SCENARIOS (a, b) AS (...)` | Read-only | Only if attached (errors if detached & overridden) | Multi-variant KPI tables, `PIVOT`, chart inputs |
| `IN SCENARIO s SELECT ...` | Read-only | Only if attached (errors if detached & overridden) | Single-scenario read-only queries without prefixing tables |

*Note on `USE SCENARIO`:* Run `USE memory;` (or `USE <db_stem>;`) when you want unqualified table
names to resolve back to the base tables.

> **Under the hood:** See [Catalog & Transactions — Host Catalog Unwrapping](../architecture/catalog-and-transactions.md#host-catalog-unwrapping-resolvehostcatalog).

---

## 4. Branching Trees & Lifecycle Rules

- A branch (`CREATE SCENARIO child FROM parent`) copies `parent`'s **existing** deltas,
  declared keys, and macros — so `K` branches of a heavily edited parent store `K` copies of
  that parent's delta (still far cheaper than copying full base tables).
- A branch inherits its parent's base source (live host, materialized ancestor, or DuckLake
  snapshot pin). You cannot combine `MATERIALIZED` with `FROM` or `OVER`.
- **Order rules:**
  - Always `DETACH` before `DROP SCENARIO`.
  - Drop child branches **before** dropping or merging a parent (a merged branch still counts
    until dropped).
  - Merging a branch applies **its parent's changes too** — do not merge the parent afterwards
    (re-merging the parent then flags every changed row as a conflict; see
    [04 §4](04-safe-changes-and-merge.md#4-merging-a-branch)).

> **Under the hood:** See [Catalog & Transactions](../architecture/catalog-and-transactions.md)
> and [Merge-Back & Drift](../architecture/merge-back-and-drift.md).
