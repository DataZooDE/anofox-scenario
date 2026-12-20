> **User Guide (Stream 1)** · [Docs Hub](../README.md) · [API Reference](../API_REFERENCE.md) · [Architecture (Stream 2)](../architecture/README.md)

# 04 — Safe Changes, Dry Runs, Drift & Merge-Back

Run a bulk `UPDATE`, `DELETE`, `MERGE INTO`, or ETL backfill inside an isolated scenario,
validate constraints and KPIs, review the exact diff and conflict report, then merge atomically
— or drop the scenario and leave zero trace.

Runnable companion script: [`examples/03_etl_dry_run_and_merge.sql`](../../examples/03_etl_dry_run_and_merge.sql).

---

## 1. The Safe-Change Workflow

<!-- doc-snippets: new session -->
```sql
SET active_grammar_extensions = ['scenario'];

CREATE OR REPLACE TABLE sc_products (
    id    INTEGER PRIMARY KEY,
    name  VARCHAR NOT NULL,
    price DECIMAL(10,2) NOT NULL CHECK (price > 0)
);
INSERT INTO sc_products VALUES
    (1, 'Widget', 9.99),
    (2, 'Gadget', 24.50),
    (3, 'Gizmo', 4.75),
    (4, 'Doohickey', 12.00);

CREATE OR REPLACE TABLE sc_import (id INTEGER, name VARCHAR, price DECIMAL(10,2));
INSERT INTO sc_import VALUES (2, 'Gadget', 26.00), (3, 'Gizmo', 4.75), (5, 'Thingamajig', 7.50);

-- Step 1: Create + attach a staging scenario
CREATE SCENARIO sc_reprice COMMENT 'upsert sc_import, retire Doohickey' ATTACH AS dry;

-- Step 2: Run the exact DML you plan to ship (constraints enforced on merged state)
MERGE INTO dry.sc_products p
USING sc_import s ON p.id = s.id
WHEN MATCHED AND p.price <> s.price THEN UPDATE SET price = s.price
WHEN NOT MATCHED THEN INSERT VALUES (s.id, s.name, s.price);

DELETE FROM dry.sc_products WHERE name = 'Doohickey';

-- Step 3: Validate KPIs before touching production tables
SELECT count(*) AS products, min(price) AS min_price, max(price) AS max_price
FROM dry.sc_products;
```

### Step 4: Review counts first, then bounded details

```sql
-- Fast rollup per table
DIFF SCENARIO sc_reprice;

-- Planned merge actions and conflict flags (streaming, no side effects)
SELECT table_name, action, conflict, count(*) AS n
FROM (PREVIEW MERGE SCENARIO sc_reprice)
GROUP BY ALL ORDER BY ALL;

-- Sample the column-level diff
SELECT id, change_type, column_name, old_value, new_value
FROM (DIFF SCENARIO sc_reprice ON sc_products)
ORDER BY id
LIMIT 50;
```

### Step 5: Merge (or discard)

```sql
MERGE SCENARIO sc_reprice ON CONFLICT ABORT;
SELECT * FROM sc_products ORDER BY id;
```

`scenario_merge` / `MERGE SCENARIO` returns four columns:
`tables_changed`, `rows_applied`, `conflicts_resolved`, `macros_changed`.
On success:
- the scenario ends **`frozen`** with **`merged_at`** set and an **empty row delta**,
- its **macro definitions** are retained as a record (`DIFF SCENARIO sc_reprice MACROS`),
- a second merge attempt is refused.

> **Empty merge is a no-op:** If `PREVIEW MERGE SCENARIO` lists zero rows (no delta rows, or
> keyless changes that net to zero per row), merging returns `0, 0, 0, 0`, writes nothing, and
> leaves the scenario open and unfrozen. (The one exception: passing explicit
> `SNAPSHOT <snap> SCHEMA <schema>` still freezes `<snap>` while leaving the source scenario open.)

> **Under the hood:** See [Write Path & Constraints](../architecture/write-path-and-constraints.md)
> for the op-transition matrix and 3-way `UNIQUE` enforcement, and
> [Merge-Back & Drift](../architecture/merge-back-and-drift.md) for FK topological ordering
> and in-place parent updates.

---

## 2. Handling Conflicts & 3-Way Drift

Every scenario checks **overlay conflicts** *and* **3-way drift** (the base row changed after
the scenario captured its reference — creation copy for materialized, pinned timestamp for
DuckLake, or **pre-image** at first touch for keyed delta tables):

| Conflict | When it happens |
|---|---|
| Insert over existing key | Scenario inserts a key that now exists in the base |
| Update of vanished row | Scenario updates a row the base deleted since |
| 3-way drift (keyed) | Base row of a key the scenario updated/deleted changed since its reference |
| Keyless copy count | Delta scenario tries to delete more copies of a row than the base still holds |

| Policy | Behavior |
|---|---|
| `ON CONFLICT ABORT` *(default)* | Refuses before anything is written; base untouched |
| `ON CONFLICT OURS` | Scenario wins per conflicting row (keyless: deletes remaining copies; inserts still apply) |
| `ON CONFLICT THEIRS` | Base wins per conflicting row; non-conflicting rows still apply |

<!-- doc-snippets: new session -->
```sql
SET active_grammar_extensions = ['scenario'];

CREATE OR REPLACE TABLE sc_item (id INTEGER PRIMARY KEY, name VARCHAR, price INTEGER);
INSERT INTO sc_item VALUES (1, 'old name', 10), (2, 'bolt', 5);

CREATE SCENARIO sc_drift ATTACH;
UPDATE sc_drift.sc_item SET price = 11 WHERE id = 1;
UPDATE sc_drift.sc_item SET price = 6  WHERE id = 2;

-- Someone else renames row 1 on the base after our dry run:
UPDATE sc_item SET name = 'new name' WHERE id = 1;

SELECT table_name, key, action, conflict
FROM (PREVIEW MERGE SCENARIO sc_drift)
ORDER BY key;

-- Base wins row 1 ('new name', 10); scenario wins non-conflicting row 2 ('bolt', 6):
MERGE SCENARIO sc_drift ON CONFLICT THEIRS;
SELECT * FROM sc_item ORDER BY id;
```

**Important:** conflict policies decide **per row**, not per column. `ON CONFLICT OURS` would
write `(1, 'old name', 11)` and undo the base rename. To keep both edits, redo the change in a
fresh scenario over the current base.

> **Under the hood:** See [Merge-Back & Drift](../architecture/merge-back-and-drift.md) for
> pre-images (#53), keyless drift rules, and FK-ordered merge application (#54).

---

## 3. Transactional Test Merge & Undo Pattern

On a host database, `MERGE SCENARIO` runs inside your caller transaction — so you can test the
merged state and `ROLLBACK` before committing:

<!-- doc-snippets: new session -->
```sql
SET active_grammar_extensions = ['scenario'];

CREATE OR REPLACE TABLE sc_txn_prod (id INTEGER PRIMARY KEY, qty INTEGER);
INSERT INTO sc_txn_prod VALUES (1, 10), (2, 20), (3, 30);

CREATE SCENARIO sc_drop3 ATTACH;
DELETE FROM sc_drop3.sc_txn_prod WHERE id = 3;

BEGIN;
MERGE SCENARIO sc_drop3;
SELECT count(*) AS inside_txn FROM sc_txn_prod;   -- 2
ROLLBACK;

SELECT count(*) AS after_rollback FROM sc_txn_prod;   -- 3: merge undone, sc_drop3 still mergeable
```

### Saving an Undo Record Before Committing

Because a successful merge empties the scenario's row delta, save a lightweight record before
merging if you may need to undo later:

```sql
-- Continues from the session above (sc_drop3)
CREATE TABLE IF NOT EXISTS merge_log (
    scenario VARCHAR, table_name VARCHAR, key_id VARCHAR,
    change_type VARCHAR, column_name VARCHAR, old_value VARCHAR, new_value VARCHAR
);
INSERT INTO merge_log
SELECT 'sc_drop3', 'sc_txn_prod', CAST(id AS VARCHAR), change_type, column_name, old_value, new_value
FROM (DIFF SCENARIO sc_drop3 ON sc_txn_prod);
```

To undo a committed merge later, create a new undo scenario, replay `old_value` (re-inserting
`removed` rows and deleting `added` rows), review, and merge the undo scenario.

---

## 4. Merging a Branch

A branch carries its parent's changes. To apply a chosen variant from a branching tree:
1. Merge **the winning branch** (never the ancestor too — its changes are already applied, so
   re-merging it flags every row as a conflict).
2. `DETACH` and `DROP SCENARIO` the branch first, then drop its parent.

## 5. DuckLake & `RETURNING` Notes

- **DuckLake merges require autocommit** (no cross-catalog 2PC). The lake commit is tagged
  with `commit_extra_info`; if host bookkeeping fails after the lake commit, re-running
  `MERGE SCENARIO` finishes bookkeeping idempotently without re-applying.
- On non-DuckDB bases (e.g., DuckLake), keyed `DELETE ... RETURNING` and any
  `MERGE INTO ... RETURNING` are not supported yet — `SELECT` affected rows beforehand.
- For bulk dry runs that need schema changes (`ADD COLUMN` + backfill), see
  [06 Tips, Pitfalls & Recipes](06-tips-pitfalls-and-recipes.md#4-base-schema-changes).
