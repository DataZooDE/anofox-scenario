> **User Guide (Stream 1)** · [Docs Hub](../README.md) · [API Reference](../API_REFERENCE.md) · [Architecture (Stream 2)](../architecture/README.md)

# 06 — Practical Tips, Pitfalls & Recipes

Day-2 mastery in one place: the twelve rules that prevent 95% of surprises, Python / multi-connection
usage, backup & restore, base schema changes, performance tuning, and a fast error cheat sheet.

---

## 1. Top 12 Golden Rules

1. **Enable the DuckDB 2.0 grammar per connection.** `LOAD anofox_scenario;` leaves the parser
   untouched until you run `SET active_grammar_extensions = ['scenario'];` (composable,
   recommended) or `SET current_dialect = 'scenario';` (exclusive). On DuckDB 1.5.6, use the
   portable `scenario_*` table functions.
2. **`CREATE SCENARIO ... ATTACH` is autocommit-only.** Inside `BEGIN ... COMMIT`, split it into
   `CREATE SCENARIO s;` followed by `ATTACH SCENARIO s;`.
3. **Watch `scenario_table`'s argument order.** `scenario_table(table_name, scenario)` puts
   `table_name` **first** (matching `FROM table AT (SCENARIO => 's')`), unlike
   `scenario_diff(scenario, table)` and `scenario_eval(scenario, query)`.
4. **Freezing a delta scenario is *not* a snapshot.** Untouched rows still follow live base
   changes. Use `CREATE MATERIALIZED SCENARIO` + `FREEZE SCENARIO` (or `OVER lake`).
5. **Declare `WITH KEYS` for keyless tables before the first write.** Row identity locks on the
   first write; without a PK or `WITH KEYS`, diffs emit `removed` + `added` pairs and drift
   detection is weaker.
6. **`WHAT IF` skips constraints and multi-table DML.** Because it lowers to pure CTEs,
   `PK`/`UNIQUE`/`NOT NULL`/`CHECK`/`FK` are not checked, and `UPDATE ... FROM`,
   `DELETE ... USING`, `MERGE INTO`, `ON CONFLICT`, `TRUNCATE`, `RETURNING`, tuple `SET`, and
   DML CTEs are refused. Use `CREATE SCENARIO` for validation and merges.
7. **Tier 3 macro dispatch requires `ATTACH`.** When attached, `COMPARE SCENARIOS`,
   `IN SCENARIO`, and `scenario_table` over views dispatch scenario-overridden macros; when
   detached, invoking an overridden macro raises an error asking to `ATTACH SCENARIO` first.
8. **Keep views and macros free of catalog/alias qualifiers.** A view pointing to
   `mydb.main.orders` silently reads the live base even through `opt.my_view`.
9. **Cleanup & merge order:** `DETACH` before `DROP SCENARIO`; drop child branches before
   dropping or merging their parent; never merge a parent after merging its child.
10. **Save diffs before merging.** A successful merge empties the row delta (`0` rows left to
    diff afterwards). Macro overlays remain inspectable via `DIFF SCENARIO s MACROS`.
11. **Base `ALTER TABLE`:** `ADD COLUMN` propagates to every scenario automatically; `DROP` /
    `RENAME COLUMN`, type changes, `RENAME TO`, and `DROP TABLE` are refused while any scenario
    has unmerged changes to that table.
12. **DuckLake limits:** Merge requires autocommit (no cross-catalog 2PC); keyed
    `DELETE ... RETURNING` and any `MERGE INTO ... RETURNING` on non-DuckDB bases are not
    supported yet (`SELECT` affected rows before deleting).

---

## 2. Python & Multi-Connection Workflow

Scenario data persists inside the `.duckdb` file (`__anofox_scenario`), **but `ATTACH` and
`SET active_grammar_extensions` are per-connection**. Run them on each new connection:

```python
import duckdb

con = duckdb.connect("planning.duckdb")
con.execute("LOAD anofox_scenario;")
con.execute("SET active_grammar_extensions = ['scenario'];")

# Zero-ATTACH read straight into pandas / Arrow:
df = con.execute("""
    COMPARE SCENARIOS (main, optimistic, pessimistic) AS (
        SELECT region, sum(qty) AS total_qty FROM demand GROUP BY region
    )
""").df()

# Or attach for writes:
con.execute("ATTACH SCENARIO optimistic AS opt;")
con.execute("UPDATE opt.demand SET qty = qty * 1.1 WHERE region = 'US';")
```

Note on concurrency: two connections reading their own snapshots work smoothly; concurrent
writes to the **same** key (or concurrent **first writes** to the same lazy-delta table)
produce DuckDB's retryable `TransactionException` (`ROLLBACK` and retry).

---

## 3. Backup, Restore & Tamper Hardening

`EXPORT DATABASE` only reads, so it works with no extra setting. Restoring an export that
contains `__anofox_scenario` requires temporarily enabling the internal-schema escape hatch:

```
SET anofox_scenario_allow_internal_writes = true;
IMPORT DATABASE 'backup_dir';
RESET anofox_scenario_allow_internal_writes;
```

For tamper resistance within DuckDB, load the extension and run
`SET lock_configuration = true;` (set `anofox_scenario_telemetry_enabled` first if opting out).

---

## 4. Base Schema Changes

- **`ALTER TABLE t ADD COLUMN ...`:** works whether scenarios are attached or not and widens
  every delta, pre-image, and materialized copy in the same statement. Existing changed rows
  receive the column's `DEFAULT` (or `NULL` when omitted or volatile like `nextval`/`random()`).
- **`DROP`/`RENAME`/`TYPE`/`RENAME TO`/`DROP TABLE`:** refused while any scenario has unmerged
  changes to `t`. Merge or drop those scenarios first.
- **Changes made without the extension loaded** are caught on next use; a widened table is
  synced on the next writable autocommit `ATTACH` (or during `scenario_merge`).

> **Under the hood:** See [Schema Evolution & Macros](../architecture/schema-evolution-and-macros.md).

---

## 5. Performance, Settings & Telemetry

| Setting | Default | Notes |
|---|---|---|
| `anofox_scenario_suppression_hash_limit` | `4194304` | Max updated/deleted keys per table hashed in memory (~16 B each) for lock-free parallel scans; above it, scans probe the delta PK index (less RAM, serialized). `0` always uses the index. |
| `anofox_scenario_allow_internal_writes` | `false` | Escape hatch for `IMPORT DATABASE`, `COPY FROM DATABASE`, or repair. |
| `anofox_scenario_telemetry_enabled` | `true` | Anonymous `extension_loaded` envelope only (EU PostHog cloud; see [TELEMETRY.md](../../TELEMETRY.md)). Set before `SET lock_configuration = true;`. Use env `DATAZOO_DISABLE_TELEMETRY=1` to suppress the load event itself (auto-off in CI). |
| `datazoo_banner` | `true` | Daily interactive terminal banner. Silence with `SET datazoo_banner = false;` or `DATAZOO_NO_BANNER=1`. |

- **Multi-statement `WHAT IF` in DuckDB CLI (safety warning):** DuckDB's interactive/piped
  CLI splits on lines ending in `;` even inside parentheses — a line-ending `;` inside a
  multi-line `WHAT IF` closes it early and **executes the following `DELETE` / `UPDATE` /
  `INSERT` against the live database**. Put chained statements on one line (e.g.,
  `WHAT IF (UPDATE t ...; DELETE FROM t ...) SELECT ...`) or omit the trailing `;` before `)`.
- **Lazy deltas:** `scenario_create` is O(1) even on a 3,000-table schema.
- **Point lookups:** `WHERE id = 42` or `WHERE id IN (...)` skips scanning the full delta and
  probes the delta PK ART directly.

---

## 6. Quick Error → Fix Cheat Sheet

| Symptom / Error | Cause | Fix |
|---|---|---|
| Parser `syntax error at or near "SCENARIO"` / `"IF"` | DuckDB 2.0 grammar not enabled, or running DuckDB 1.5.6 | Run `SET active_grammar_extensions = ['scenario'];` on 2.0+, or use `scenario_*` functions on 1.5.6 |
| `CREATE SCENARIO ... ATTACH requires autocommit` | Ran inside `BEGIN ...` | Split into `CREATE SCENARIO s;` + `ATTACH SCENARIO s;` |
| `is frozen. Unfreeze it` | Write to a frozen or merged scenario | Branch it, or `UNFREEZE SCENARIO s;` (if not merged) |
| `Cannot modify __anofox_scenario.… with SQL` | Direct SQL DML/DDL on internal schema | Use scenario APIs; for `IMPORT DATABASE` toggle `anofox_scenario_allow_internal_writes` |
| `WHAT IF only supports INSERT, UPDATE, and DELETE` | Used `TRUNCATE` / DDL / `MERGE INTO` inside `WHAT IF` | Use `CREATE SCENARIO` for full DML & constraint validation |
| `Catalog qualifiers are not permitted in …` | Passed `memory.main.t` to `DIFF SCENARIO` / `WITH KEYS` | Omit the catalog prefix (`t` or `schema.t`) |
| `Cannot drop a column of table '…': scenario '…' has unmerged changes` | Destructive base `ALTER`/`DROP` blocked by unmerged delta | Merge or drop the listed scenario(s) first |

Full error table and semantics: [API Reference](../API_REFERENCE.md) and the
[`anofox-scenario-reference`](../../plugins/anofox-scenario/skills/anofox-scenario-reference/SKILL.md) skill.

> **Under the hood:** See [Architecture Hub](../architecture/README.md) for the complete engine internals.
