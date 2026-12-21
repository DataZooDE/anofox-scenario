---
name: anofox-scenario-safe-change
description: >
  Dry-run a data change on DuckDB tables with anofox_scenario, review the diff and merge
  preview, then merge atomically or discard. Use for bulk UPDATE / DELETE / MERGE INTO / ETL
  backfills, repricing, data fixes, quick read-only WHAT IF dry runs, conflict resolution
  (ON CONFLICT ABORT|OURS|THEIRS), undoing or reverting a merge, branching mapping macros, or SQL using
  (TYPE scenario), CREATE SCENARIO, DIFF SCENARIO, PREVIEW MERGE, MERGE SCENARIO,
  DROP SCENARIO IF EXISTS, SET active_grammar_extensions, SET current_dialect,
  scenario_create_attach, scenario_what_if, or scenario_merge. Not for comparing variants
  (anofox-scenario-what-if) or approved baselines (anofox-scenario-snapshot-audit).
version: 2026.12.21
user-invocable: false
---

# Anofox Scenario — Safe Change Playbook

**Extension:** `anofox_scenario` v2026.12.21 | **DuckDB:** v2.0.1 (4-tier SQL syntax + functions) & v1.5.6+ (functions)

Run the change in a scenario, validate it, read the diff and preview, then merge atomically
or drop it. Errors, transactions & edge cases: `anofox-scenario-reference`. Undo records,
branch merges, keyless tables, DuckLake, schema changes, and mapping macros:
[recipes.md](recipes.md).

## Ask first

Before `scenario_merge` / `MERGE SCENARIO`, before choosing `'ours'` / `'theirs'`, and before
`scenario_drop` / `DROP SCENARIO` or `scenario_unfreeze` / `UNFREEZE SCENARIO`: show the user
the summary, preview counts and conflicts, name the scenario and tables, and wait for a yes.

## Before creating the scenario

1. **Quick read-only check vs. validated dry run:** Ephemeral `WHAT IF` / `scenario_what_if`
   writes nothing to `__anofox_scenario`, **but does NOT enforce table constraints** and
   rejects `UPDATE ... FROM`, `DELETE ... USING`, `ON CONFLICT`, `MERGE INTO`, `TRUNCATE`,
   `RETURNING`, tuple `SET`, and DML CTEs. Use `CREATE SCENARIO` for constraint checks or merges.
2. **Schema change?** Table DDL inside a scenario fails (`DDL operations are not permitted in
   scenarios`); see "Schema changes" in [recipes.md](recipes.md). Macros are allowed.
3. **Row identity:** Declare `WITH KEYS (ledger (entry_no))` /
   `key_columns := MAP {'ledger': ['entry_no']}` for keyless tables before the first write.
4. **DuckLake base?** `base := 'lake'` / `OVER lake` (autocommit merge; see [recipes.md](recipes.md)).

## Critical gotchas

- **Preview first.** `scenario_merge_preview(s)` / `PREVIEW MERGE SCENARIO s` has no side
  effects. Default `abort` fails before writing on any conflict.
- **Successful merge closes the scenario:** frozen, `merged_at` set, delta empty (save a
  record first). Empty plan is a no-op returning `0, 0, 0, 0` (stays open).
- **Merge refuses while branches exist or while frozen.** Merging a branch applies its
  parent's changes too — never merge the parent afterwards.
- **FKs are checked at merge time** (atomic rollback on violation).
- **DuckDB 2.0 vs 1.5.6:** Activate 4-tier SQL with `SET active_grammar_extensions = ['scenario'];`
  (composable) or `SET current_dialect = 'scenario';` (exclusive). Use `scenario_*` on 1.5.6.

## The playbook

### 1. Base data and staging input

```sql
CREATE TABLE products (id INTEGER PRIMARY KEY, name VARCHAR NOT NULL, price DECIMAL(10,2) CHECK (price > 0));
INSERT INTO products VALUES (1, 'Widget', 9.99), (2, 'Gadget', 24.50), (3, 'Gizmo', 4.75), (4, 'Doohickey', 12.00);

CREATE TABLE price_import (id INTEGER, name VARCHAR, price DECIMAL(10,2));
INSERT INTO price_import VALUES (2, 'Gadget', 26.00), (3, 'Gizmo', 4.75), (5, 'Thingamajig', 7.50);
```

### 2. Create scenario and run DML (constraints enforced on merged state)

```sql
CALL scenario_create('price_import_2026_03', 'upsert price_import, retire Doohickey');
ATTACH 'price_import_2026_03' AS dry (TYPE scenario);

MERGE INTO dry.products p
USING price_import s ON p.id = s.id
WHEN MATCHED AND p.price <> s.price THEN UPDATE SET price = s.price
WHEN NOT MATCHED THEN INSERT VALUES (s.id, s.name, s.price);

DELETE FROM dry.products WHERE name = 'Doohickey';
SELECT count(*) AS products, min(price) AS min_price, max(price) AS max_price FROM dry.products;
```

### 3. Review counts, preview, and bounded diff

```sql
SELECT * FROM scenario_diff_summary('price_import_2026_03');
SELECT table_name, action, conflict, count(*) AS n
FROM scenario_merge_preview('price_import_2026_03')
GROUP BY ALL ORDER BY ALL;
```

```sql
SELECT id, change_type, column_name, old_value, new_value
FROM scenario_diff('price_import_2026_03', 'products')
ORDER BY id
LIMIT 100;
```

### 4. Merge (returns `tables_changed, rows_applied, conflicts_resolved, macros_changed`)

```sql
SELECT * FROM scenario_merge('price_import_2026_03');
SELECT * FROM products ORDER BY id;
SELECT name, frozen, merged_at IS NOT NULL AS merged FROM scenario_list();
```

Clean up when done (`DETACH` before drop; ask first): `DETACH dry; CALL scenario_drop('price_import_2026_03', if_exists := true);`.

### Test merge inside a transaction (host base)

```sql
CALL scenario_create('retire_gizmo');
ATTACH 'retire_gizmo' AS rg (TYPE scenario);
DELETE FROM rg.products WHERE id = 3;

BEGIN;
SELECT * FROM scenario_merge('retire_gizmo');
SELECT count(*) FROM products;   -- 3
ROLLBACK;
SELECT count(*) FROM products;   -- 4: rg is still mergeable
```

## Conflicts & 3-way drift

| Conflict | Meaning |
|---|---|
| Insert over existing key | Scenario inserts a key now present in base |
| Update of vanished row | Scenario updates a row deleted from base |
| 3-way drift (keyed) | Base row changed since scenario's reference (copy, lake pin, or first-touch pre-image) |
| Keyless copy count | Delta scenario deletes more copies than base still holds |

| `on_conflict` | Effect |
|---|---|
| `'abort'` *(default)* | Fails cleanly, changes nothing |
| `'ours'` | Scenario wins **per row** (reverts concurrent base edits on drifted rows) |
| `'theirs'` | Base wins per conflicting row; non-conflicting rows still apply |

```sql
-- doc-snippets: new session
CREATE TABLE stock (sku VARCHAR PRIMARY KEY, qty INTEGER);
INSERT INTO stock VALUES ('A', 10), ('B', 20);
CALL scenario_create('restock');
ATTACH 'restock' AS r (TYPE scenario);
INSERT INTO r.stock VALUES ('C', 5);
UPDATE r.stock SET qty = 25 WHERE sku = 'B';
DETACH r;
INSERT INTO stock VALUES ('C', 7);
SELECT key, action, conflict FROM scenario_merge_preview('restock') ORDER BY key;
```

```sql
SELECT * FROM scenario_merge('restock', on_conflict := 'theirs');
SELECT * FROM stock ORDER BY sku;   -- B=25, C=7
```

```sql
-- doc-snippets: new session
CREATE TABLE item (id INTEGER PRIMARY KEY, name VARCHAR, price INTEGER);
INSERT INTO item VALUES (1, 'old name', 10);
CALL scenario_create('reprice');
ATTACH 'reprice' AS rp (TYPE scenario);
UPDATE rp.item SET price = 11;
UPDATE item SET name = 'new name';
SELECT key, action, conflict FROM scenario_merge_preview('reprice');   -- conflict = true
SELECT * FROM scenario_merge('reprice', on_conflict := 'theirs');
SELECT * FROM item;                                                    -- (1, 'new name', 10)
```

## SQL syntax & quick `WHAT IF` (DuckDB 2.0+)

```sql
-- doc-snippets: new session
SET active_grammar_extensions = ['scenario'];
CREATE TABLE stock (sku VARCHAR PRIMARY KEY, qty INTEGER);
INSERT INTO stock VALUES ('A', 10), ('B', 20);

-- Read-only dry run (zero __anofox_scenario writes; NO constraint checks)
WHAT IF (UPDATE stock SET qty = qty + 5 WHERE sku = 'A')
COMPARE (SELECT sku, qty FROM stock ORDER BY sku);

-- Persistent dry run, composable diff/preview, merge & idempotent drop
CREATE SCENARIO restock ATTACH AS r;
UPDATE r.stock SET qty = 25 WHERE sku = 'B';
DETACH SCENARIO r;

SELECT table_name, rows_modified FROM (DIFF SCENARIO restock);
SELECT key, action, conflict FROM (PREVIEW MERGE SCENARIO restock);
MERGE SCENARIO restock ON CONFLICT ABORT;
DROP SCENARIO IF EXISTS restock;
```

For mapping macros + `MERGE SCENARIO ... SNAPSHOT ... SCHEMA ...`, undo logs, branch merges,
keyless bags, DuckLake merges, and schema changes, see [recipes.md](recipes.md).
