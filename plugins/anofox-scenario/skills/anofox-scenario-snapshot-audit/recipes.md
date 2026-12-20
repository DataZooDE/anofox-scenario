# Anofox Scenario — Snapshot & audit recipes

Companion to the `anofox-scenario-snapshot-audit` skill: DuckLake snapshots, exporting the
audit log, legacy databases.

## DuckLake: snapshots without copying

Over a DuckLake catalog a scenario is pinned to the lake snapshot at creation
(`AT (TIMESTAMP => created_at)`): creation copies nothing and later lake commits are invisible
to it. Branches keep their parent's snapshot. Tables the lake creates after the snapshot are
not part of the scenario.

```sql
INSTALL ducklake;
ATTACH 'ducklake:lake.ducklake' AS lake (DATA_PATH 'lake_files/');
CREATE TABLE lake.budget (cost_center VARCHAR, amount DECIMAL(12,2));
INSERT INTO lake.budget VALUES ('CC-100', 50000), ('CC-200', 72000);

CALL scenario_create('lake_budget_approved', base := 'lake',
                     key_columns := MAP {'budget': ['cost_center']});
CALL scenario_freeze('lake_budget_approved');
-- DuckDB 2.0+: CREATE SCENARIO lake_budget_approved OVER lake WITH KEYS (budget (cost_center)); FREEZE SCENARIO lake_budget_approved;
-- Zero-ATTACH read: SELECT * FROM budget AT (SCENARIO => 'lake_budget_approved');

INSERT INTO lake.budget VALUES ('CC-300', 9000);    -- later lake commit
ATTACH 'lake_budget_approved' AS lba (TYPE scenario);
SELECT count(*) FROM lba.budget;                    -- 2: pinned to the snapshot
```

What changed in the live lake since approval (`scenario_diff` against `'main'` compares with
the pinned snapshot and shows nothing):

```sql
-- requires: ducklake
SELECT coalesce(a.cost_center, l.cost_center) AS cost_center,
       a.amount AS approved, l.amount AS current
FROM lba.budget a FULL JOIN lake.budget l USING (cost_center)
WHERE a.amount IS DISTINCT FROM l.amount
ORDER BY cost_center;
```

A DuckLake-based snapshot is readable only while the lake keeps it: the DuckLake catalog file,
its `DATA_PATH` files and the snapshot itself (not expired or compacted away) must be retained
alongside the `.duckdb` file.

## Export the audit log as Markdown

```sql
-- doc-snippets: new session
CREATE TABLE IF NOT EXISTS audit_events (
    event_id BIGINT PRIMARY KEY, scenario VARCHAR NOT NULL, event VARCHAR NOT NULL,
    actor VARCHAR, logged_at TIMESTAMP DEFAULT current_timestamp, note VARCHAR);
INSERT INTO audit_events (event_id, scenario, event, actor, note) VALUES
    (1, 'budget_2026_approved', 'approved', 'board', 'minutes ref B-26-03');

COPY (SELECT '## ' || scenario || ' / ' || event || ' (' || logged_at || ', ' || coalesce(actor, '?') || ')'
             || chr(10) || coalesce(note, '')
      FROM audit_events ORDER BY event_id)
TO 'audit_events.md' (FORMAT csv, QUOTE '', HEADER false);
```

## Legacy databases (v0.1)

Databases written by v0.1 (`_scenario_registry`, `_scen_*`, `_snap_*` tables) are migrated
once, in place: archived scenarios become frozen, v0.1 snapshots become materialized + frozen
scenarios, and the `_scenario_protocols` notes are kept.

```sql
SELECT * FROM scenario_migrate();
```

## Mapping versions (macros)

A run must keep the mapping version it started with: the mapping macros, the helper macros the
version did not change, and the code tables. Keep a mapping in a schema of its own and merge
each version with `snapshot :=` and `snapshot_schema :=` (or DuckDB 2.0+
`MERGE SCENARIO map_v1 SNAPSHOT map_v1_pinned SCHEMA mapping`): in the same transaction, that
schema's tables and macros, right after the merge, are frozen as a materialized scenario.
Nothing outside the schema is copied. Runs record the snapshot's name and attach it read-only
(`ATTACH SCENARIO map_v1_pinned AS run_map READ ONLY`):

```sql
-- doc-snippets: new session
CREATE SCHEMA mapping;
CREATE TABLE mapping.codes (src VARCHAR PRIMARY KEY, tgt VARCHAR);
INSERT INTO mapping.codes VALUES ('AG', 'SP');
CREATE MACRO mapping.norm(c) AS upper(trim(c));
-- in the base, a macro in a schema names its tables with the schema
CREATE MACRO mapping.map_code(c) AS (SELECT tgt FROM mapping.codes WHERE src = mapping.norm(c));

CALL scenario_create('map_v1');
ATTACH 'map_v1' AS map_v1 (TYPE scenario);
INSERT INTO map_v1.mapping.codes VALUES ('WE', 'SH');
SELECT * FROM scenario_merge('map_v1', snapshot := 'map_v1_pinned', snapshot_schema := 'mapping');

-- a run starts on v1
ATTACH 'map_v1_pinned' AS run_map (TYPE scenario, READ_ONLY);

-- v2 changes a code row, the mapping and the helper macro
CALL scenario_create('map_v2');
ATTACH 'map_v2' AS map_v2 (TYPE scenario);
UPDATE map_v2.mapping.codes SET tgt = 'SOLD' WHERE src = 'AG';
CREATE OR REPLACE MACRO map_v2.mapping.norm(c) AS lower(trim(c));
CREATE OR REPLACE MACRO map_v2.mapping.map_code(c) AS (SELECT tgt FROM mapping.codes WHERE lower(src) = mapping.norm(c));
SELECT * FROM scenario_merge('map_v2', snapshot := 'map_v2_pinned', snapshot_schema := 'mapping');

SELECT mapping.map_code(' ag ');          -- 'SOLD': the current version
SELECT run_map.mapping.map_code(' ag ');  -- 'SP': the run keeps v1's macros and v1's codes

-- audit: what each version changed, and how the base moved since v1
SELECT macro_name, change_type FROM scenario_diff_macros('map_v2');
SELECT macro_name, change_type FROM scenario_diff_macros('map_v1_pinned', 'main') WHERE schema_name = 'mapping';
```

- Without `snapshot_schema`, the snapshot holds the schemas the scenario changed.
- The snapshot is closed: a macro in it that names a table or user macro outside the schema
  fails with "does not exist" instead of reading the live database. Keep everything a
  mapping uses in its schema.
- The merged scenario (`map_v2`) still lists what it changed (`scenario_diff_macros`); runs
  call through the `_pinned` snapshot, not through it.
- Rollback: diff the snapshot against the base, then replay its definitions
  (`CREATE OR REPLACE MACRO ...`) and rows in a new scenario, review and merge it.
- Keep snapshots while runs may use them; `scenario_drop` removes one for good.
