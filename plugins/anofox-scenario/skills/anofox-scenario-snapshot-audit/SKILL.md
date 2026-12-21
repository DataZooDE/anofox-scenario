---
name: anofox-scenario-snapshot-audit
description: >
  Approved, signed-off versions and audit trails with anofox_scenario: freeze, lock, or seal an
  approved plan, budget or forecast so base changes cannot alter it, capture a winning what-if variant,
  diff approved vs live actuals, log corrections, pin DuckLake snapshots or mapping macro
  versions, or use CREATE MATERIALIZED SCENARIO, FREEZE SCENARIO, UNFREEZE SCENARIO,
  ALTER SCENARIO, SHOW SCENARIOS, DIFF SCENARIO ... AGAINST ... ON,
  MERGE SCENARIO ... SNAPSHOT ... SCHEMA, AT (SCENARIO => ...), SET active_grammar_extensions,
  or SET current_dialect. Not for exploring variants (anofox-scenario-what-if) or dry runs
  (anofox-scenario-safe-change).
version: 2026.12.21
user-invocable: false
---

# Anofox Scenario — Snapshot & Audit Playbook

**Extension:** `anofox_scenario` v2026.12.21 | **DuckDB:** v2.0.1 (4-tier SQL syntax + functions) & v1.5.6+ (functions)

A snapshot is a scenario that does not move with the base (materialized, or pinned to a
DuckLake snapshot) and is frozen against writes. Errors & settings:
`anofox-scenario-reference`. DuckLake pins, Markdown export, legacy migration, and mapping
macro version pinning: [recipes.md](recipes.md).

## Ask first

Unfreezing an approved scenario, dropping it, or merging a revision changes the record. Name
the scenario and consequence, get the user's yes, and log it. Prefer branching an approved
version over unfreezing it.

## What are you approving?

| Approving | Do |
|---|---|
| Current base tables | `CREATE MATERIALIZED SCENARIO s` + `FREEZE SCENARIO s` (or `mode := 'materialized'` + `scenario_freeze`) |
| Existing delta variant | Capture into a new materialized scenario (§7); freezing a delta is not enough |
| Variant still being planned | Materialized baseline → branch → freeze winning branch |
| Tables in DuckLake | `CREATE SCENARIO s OVER lake` (or `base := 'lake'`) + freeze ([recipes.md](recipes.md)) |
| Mapping macros + code tables | Dedicated schema + `MERGE SCENARIO s SNAPSHOT p SCHEMA sch` ([recipes.md](recipes.md)) |

## Critical gotchas

- **A delta scenario is *not* a snapshot.** Untouched rows follow the live base, frozen or not.
- **Frozen is guarded, not sealed.** Plain SQL cannot edit `__anofox_scenario` with the
  extension loaded (`SET lock_configuration = true` prevents turning the escape hatch on). For
  external tamper evidence, pair `EXPORT DATABASE` with an off-machine checksum.
- **Materialized creation copies all host base tables** (FKs stripped; enforced at merge).
- **DuckDB 2.0 vs 1.5.6:** Activate 4-tier SQL with `SET active_grammar_extensions = ['scenario'];`
  or `SET current_dialect = 'scenario';`. On 1.5.6 use the `scenario_*` table functions.

## The playbook

### 1. Materialize and freeze atomically

```sql
CREATE TABLE budget (cost_center VARCHAR PRIMARY KEY, amount DECIMAL(12,2), owner VARCHAR);
INSERT INTO budget VALUES ('CC-100', 50000, 'ops'), ('CC-200', 72000, 'sales'), ('CC-300', 31000, 'it');

BEGIN;
CALL scenario_create('budget_2026_approved', 'approved by the board 2026-03-14', mode := 'materialized');
CALL scenario_freeze('budget_2026_approved');
COMMIT;
```

### 2. Read approved state & verify write protection

```sql
ATTACH 'budget_2026_approved' AS approved (TYPE scenario);
SELECT * FROM approved.budget ORDER BY cost_center;
```

```sql
-- fails: is frozen. Unfreeze it with CALL scenario_unfreeze
UPDATE approved.budget SET amount = 0;
```

```sql
-- fails: Cannot modify __anofox_scenario.registry with SQL
UPDATE __anofox_scenario.registry SET frozen = false WHERE name = 'budget_2026_approved';
```

### 3. Base moves on; diff approved vs live today

```sql
UPDATE budget SET amount = 80000 WHERE cost_center = 'CC-200';
INSERT INTO budget VALUES ('CC-400', 12000, 'hr');
DELETE FROM budget WHERE cost_center = 'CC-300';
```

```sql
SELECT * FROM scenario_diff('budget_2026_approved', 'main', 'budget') ORDER BY cost_center;
```

```sql
SELECT coalesce(a.cost_center, b.cost_center) AS cost_center,
       a.amount AS approved, b.amount AS current, b.amount - a.amount AS delta
FROM approved.budget a FULL JOIN budget b USING (cost_center)
ORDER BY cost_center;
```

### 4. Revise by branching (keep the approved version intact)

```sql
CALL scenario_create('budget_2026_rev1', 'Q2 revision', from_scenario := 'budget_2026_approved');
ATTACH 'budget_2026_rev1' AS rev1 (TYPE scenario);
UPDATE rev1.budget SET amount = amount * 1.05 WHERE owner = 'sales';
SELECT * FROM scenario_diff('budget_2026_approved', 'budget_2026_rev1', 'budget');
SELECT key, action, conflict FROM scenario_merge_preview('budget_2026_rev1');
```

## Audit notes & approved corrections

```sql
CREATE SEQUENCE IF NOT EXISTS audit_events_seq;
CREATE TABLE IF NOT EXISTS audit_events (
    event_id BIGINT DEFAULT nextval('audit_events_seq') PRIMARY KEY,
    scenario VARCHAR NOT NULL, event VARCHAR NOT NULL, actor VARCHAR,
    logged_at TIMESTAMP DEFAULT current_timestamp, note VARCHAR);

INSERT INTO audit_events (scenario, event, actor, note) VALUES
    ('budget_2026_approved', 'approved', 'board', 'minutes ref B-26-03');

BEGIN;
CALL scenario_unfreeze('budget_2026_approved');
UPDATE approved.budget SET owner = 'infra' WHERE cost_center = 'CC-300';
CALL scenario_freeze('budget_2026_approved');
INSERT INTO audit_events (scenario, event, actor, note) VALUES
    ('budget_2026_approved', 'corrected', 'controller', 'CC-300 owner it -> infra');
COMMIT;
SELECT frozen FROM scenario_list() WHERE name = 'budget_2026_approved';
SELECT cost_center, owner FROM approved.budget WHERE cost_center = 'CC-300';
```

## Capture an approved what-if variant

```sql
-- doc-snippets: new session
CREATE TABLE demand (sku VARCHAR, region VARCHAR, qty INTEGER, PRIMARY KEY (sku, region));
INSERT INTO demand VALUES ('A', 'US', 100), ('A', 'EU', 80), ('B', 'US', 50);
CALL scenario_create('optimistic', 'US +10');
ATTACH 'optimistic' AS opt (TYPE scenario);
UPDATE opt.demand SET qty = qty + 10 WHERE region = 'US';
SELECT table_name FROM scenario_diff_summary('optimistic');
```

```sql
CALL scenario_create('optimistic_approved', 'optimistic, approved 2026-03-14', mode := 'materialized');
ATTACH 'optimistic_approved' AS oa (TYPE scenario);
BEGIN;
DELETE FROM oa.demand;
INSERT INTO oa.demand SELECT * FROM opt.demand;
CALL scenario_freeze('optimistic_approved');
COMMIT;

SELECT count(*) AS differences FROM scenario_diff('optimistic', 'optimistic_approved', 'demand');
UPDATE demand SET qty = 0;
SELECT * FROM oa.demand ORDER BY ALL;
```

## Snapshot & audit SQL syntax (DuckDB 2.0+)

```sql
-- doc-snippets: new session
SET active_grammar_extensions = ['scenario'];
CREATE TABLE budget (cost_center VARCHAR PRIMARY KEY, amount DECIMAL(12,2));
INSERT INTO budget VALUES ('CC-100', 50000), ('CC-200', 72000);

CREATE MATERIALIZED SCENARIO q2_approved COMMENT 'signed off';
FREEZE SCENARIO q2_approved;

UPDATE budget SET amount = 80000 WHERE cost_center = 'CC-200';
SELECT name, mode, frozen FROM (SHOW SCENARIOS);
SELECT * FROM budget AT (SCENARIO => 'q2_approved') ORDER BY cost_center;
SELECT * FROM (DIFF SCENARIO q2_approved AGAINST main ON budget);

UNFREEZE SCENARIO q2_approved;
ALTER SCENARIO q2_approved FREEZE;
DROP SCENARIO IF EXISTS q2_approved;
```

For **mapping macro version pinning** (`MERGE SCENARIO ... SNAPSHOT ... SCHEMA ...`),
**DuckLake O(1) pins**, Markdown audit export, and `scenario_migrate()`, see
[recipes.md](recipes.md).
