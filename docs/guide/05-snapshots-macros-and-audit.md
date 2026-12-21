> **User Guide (Stream 1)** · [Docs Hub](../README.md) · [API Reference](../API_REFERENCE.md) · [Architecture (Stream 2)](../architecture/README.md)

# 05 — Snapshots, Audit Trails & Branching Macros

Keep approved baselines immutable while live data moves on, record who approved what and why,
and version SQL mapping macros together with their code tables.

Runnable companion scripts:
- [`examples/05_production_macros_and_pinning.sql`](../../examples/05_production_macros_and_pinning.sql)
- [`examples/06_approved_snapshots_and_audit.sql`](../../examples/06_approved_snapshots_and_audit.sql)
- [`examples/09_ducklake_and_forecasting.sql`](../../examples/09_ducklake_and_forecasting.sql)

---

## 1. Approved Baselines (Materialized + Frozen)

A **default (delta) scenario is not a snapshot** — even frozen, its untouched rows still
follow live base edits. For an approved baseline, create a **materialized** scenario and
**freeze** it in one transaction:

<!-- doc-snippets: new session -->
```sql
SET active_grammar_extensions = ['scenario'];

CREATE OR REPLACE TABLE sa_budget (
    cost_center VARCHAR PRIMARY KEY,
    amount      DECIMAL(12,2) NOT NULL,
    owner       VARCHAR NOT NULL
);
INSERT INTO sa_budget VALUES
    ('CC-100', 50000, 'ops'),
    ('CC-200', 72000, 'sales'),
    ('CC-300', 31000, 'it');

BEGIN;
CREATE MATERIALIZED SCENARIO budget_approved COMMENT 'Board sign-off 2026-03-14';
FREEZE SCENARIO budget_approved;
COMMIT;

-- This atomic pair guarantees both statements succeed or roll back together, so the
-- snapshot is consistent at the exact moment it is frozen.

-- Base moves on afterwards:
UPDATE sa_budget SET amount = 80000 WHERE cost_center = 'CC-200';
INSERT INTO sa_budget VALUES ('CC-400', 12000, 'hr');
DELETE FROM sa_budget WHERE cost_center = 'CC-300';

-- Compare approved snapshot (old) vs live today (new) — no ATTACH needed!
DIFF SCENARIO budget_approved AGAINST main ON sa_budget;
```

### Revise by branching, not by unfreezing

```sql
CREATE SCENARIO budget_rev1 FROM budget_approved COMMENT 'Q2 sales uplift' ATTACH;
UPDATE budget_rev1.sa_budget SET amount = amount * 1.05 WHERE owner = 'sales';
DIFF SCENARIO budget_approved TO budget_rev1 ON sa_budget;
```

*Note:* If you later try to merge `budget_rev1` into today's live `sa_budget`, `CC-200` is
flagged as a conflict because it moved after approval. Redo approved changes on today's base
when you only want to apply a delta without reverting newer base edits.

### Append-only audit log

Keep governance metadata in a plain, append-only SQL table inside the same `.duckdb` file
(note: [`examples/06_approved_snapshots_and_audit.sql`](../../examples/06_approved_snapshots_and_audit.sql)
uses unprefixed `audit_events` / `audit_events_seq` with the same schema):

```sql
CREATE SEQUENCE IF NOT EXISTS sa_audit_seq;
CREATE TABLE IF NOT EXISTS sa_audit_events (
    event_id  BIGINT DEFAULT nextval('sa_audit_seq') PRIMARY KEY,
    scenario  VARCHAR NOT NULL,
    event     VARCHAR NOT NULL,
    actor     VARCHAR,
    logged_at TIMESTAMP DEFAULT current_timestamp,
    note      VARCHAR
);

INSERT INTO sa_audit_events (scenario, event, actor, note) VALUES
    ('budget_approved', 'approved', 'board', 'Minutes ref B-26-03'),
    ('budget_rev1',     'branched', 'cfo',   'Q2 sales uplift +5%');

-- If a correction to the frozen baseline is approved, do it atomically:
ATTACH SCENARIO budget_approved AS appr;
BEGIN;
UNFREEZE SCENARIO budget_approved;
UPDATE appr.sa_budget SET owner = 'infra' WHERE cost_center = 'CC-300';
FREEZE SCENARIO budget_approved;
INSERT INTO sa_audit_events (scenario, event, actor, note) VALUES
    ('budget_approved', 'corrected', 'controller', 'CC-300 owner it -> infra');
COMMIT;
DETACH SCENARIO appr;
```

**Tamper resistance note:** In any session with `anofox_scenario` loaded, plain SQL cannot
modify `__anofox_scenario.registry` or internal tables. For stronger hardening inside DuckDB,
lock configuration after loading (`SET lock_configuration = true;`). For true external tamper
evidence, pair `EXPORT DATABASE` with an off-machine checksum or use DuckLake retention.

> **Under the hood:** See [Catalog & Transactions — Internal-Schema Guard](../architecture/catalog-and-transactions.md#internal-schema-guard-55).

---

## 2. DuckLake O(1) Snapshot Pinning

When your tables live in an attached DuckLake catalog, `OVER lake` creates a zero-copy
snapshot pinned to creation time:

```sql
-- requires: ducklake
SET active_grammar_extensions = ['scenario'];
CREATE SCENARIO lake_q2_approved OVER lake WITH KEYS (orders (order_id));
FREEZE SCENARIO lake_q2_approved;
SELECT * FROM orders AT (SCENARIO => 'lake_q2_approved');
```

Tables added to the lake later, or tables whose lake columns changed after the pin, are
refused on write and treated as absent by `DIFF SCENARIO`.

---

## 3. Branching SQL Macros & Schema-Scoped Run Pinning

Table DDL stays rejected in scenarios, **except** scalar and table macros (`CREATE [OR REPLACE]
MACRO` / `DROP MACRO`). That lets you version a lookup table and its mapping macro together,
dry-run them together, diff the macro definition, and pin the approved version so long-running
jobs never drift mid-run.

<!-- doc-snippets: new session -->
```sql
SET active_grammar_extensions = ['scenario'];

CREATE SCHEMA mapping;
CREATE TABLE mapping.codes (src VARCHAR PRIMARY KEY, tgt VARCHAR);
INSERT INTO mapping.codes VALUES ('AG', 'SP');

-- In the base, macros in a schema qualify their tables with the schema:
CREATE MACRO mapping.norm(c) AS upper(trim(c));
CREATE MACRO mapping.map_code(c) AS (
    SELECT tgt FROM mapping.codes WHERE src = mapping.norm(c)
);

-- v1: add a code row, merge AND pin the mapping schema in one atomic step
CREATE SCENARIO map_v1 ATTACH;
INSERT INTO map_v1.mapping.codes VALUES ('WE', 'SH');
MERGE SCENARIO map_v1 SNAPSHOT map_v1_pinned SCHEMA mapping;

-- A long-running job attaches the pinned version READ ONLY
ATTACH SCENARIO map_v1_pinned AS run_v1 READ ONLY;

-- v2: change a row AND both macros
CREATE SCENARIO map_v2 ATTACH;
UPDATE map_v2.mapping.codes SET tgt = 'SOLD' WHERE src = 'AG';
CREATE OR REPLACE MACRO map_v2.mapping.norm(c) AS lower(trim(c));
CREATE OR REPLACE MACRO map_v2.mapping.map_code(c) AS (
    SELECT tgt FROM mapping.codes WHERE lower(src) = mapping.norm(c)
);

-- Dry-run v2 macros over v2 rows (must call via alias or USE SCENARIO):
SELECT map_v2.mapping.map_code(' ag ') AS dry_run_v2;
DIFF SCENARIO map_v2 MACROS;

-- Approve v2 and pin it too:
MERGE SCENARIO map_v2 SNAPSHOT map_v2_pinned SCHEMA mapping;

-- Live base runs v2; the pinned job still sees v1's code AND v1's macro!
SELECT mapping.map_code(' ag ')       AS live_v2,
       run_v1.mapping.map_code(' ag ') AS pinned_v1;
SELECT src, tgt FROM run_v1.mapping.codes ORDER BY src;
```

### Macro rules to remember

- **Write unqualified table names inside scenario macros** (e.g., `FROM codes`, not
  `FROM v2.codes`) when targeting `main`, or schema-qualified (`FROM mapping.codes`) inside a
  dedicated schema for `SNAPSHOT ... SCHEMA`. When authoring sibling helper macros in a
  non-`main` schema, run `USE sc.<schema>` or schema-qualify the helper call after merging.
  Never hard-code the scenario alias.
- **Closed snapshots:** a materialized scenario does not fall through to the live host. A macro
  inside `map_v1_pinned` referencing a table or user macro outside `mapping` fails cleanly
  with "does not exist" instead of silently reading live data.
- **Tier 3 reminder:** `COMPARE SCENARIOS`, `IN SCENARIO`, and `scenario_table` over views
  dispatch scenario-overridden macros when the scenario is attached, and raise an error if
  detached.
- **Audit after merge:** even after merging, `DIFF SCENARIO map_v2 MACROS` still lists what
  `map_v2` changed.

> **Under the hood:** See [Schema Evolution & Macros](../architecture/schema-evolution-and-macros.md)
> and the implemented design record [docs/design/scenario-macros.md](../design/scenario-macros.md).
