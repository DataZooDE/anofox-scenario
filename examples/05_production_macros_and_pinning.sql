-- examples/05_production_macros_and_pinning.sql
-- Analytics engineering workflow (optimize-production + dedicated mapping schema):
-- branch lookup rows AND SQL mapping macros together, dry-run inside the branch,
-- diff macro definitions, and pin v1 for running jobs while v2 upgrades the live base.

INSTALL anofox_scenario FROM community;
LOAD anofox_scenario;
SET active_grammar_extensions = ['scenario'];

CREATE SCHEMA mapping;
CREATE TABLE mapping.codes (src VARCHAR PRIMARY KEY, tgt VARCHAR NOT NULL);
INSERT INTO mapping.codes VALUES ('AG', 'SP'), ('WE', 'SH');

CREATE MACRO mapping.norm(c) AS upper(trim(c));
CREATE MACRO mapping.map_code(c) AS (
    SELECT tgt FROM mapping.codes WHERE src = mapping.norm(c)
);

CREATE TABLE pp_orders (
    order_id VARCHAR PRIMARY KEY,
    line_id  VARCHAR NOT NULL,
    proc_min INTEGER NOT NULL,
    code     VARCHAR NOT NULL
);
INSERT INTO pp_orders VALUES
    ('ORD-1', 'L1', 45, 'AG'),
    ('ORD-2', 'L2', 60, 'we'),
    ('ORD-3', 'L1', 30, 'RE');

CREATE MACRO effective_proc_min(mins, line) AS mins;

-- v1: add code 'RE' -> 'BP', merge & pin the mapping schema atomically
CREATE SCENARIO map_v1 COMMENT 'Add RE code mapping' ATTACH;
INSERT INTO map_v1.mapping.codes VALUES ('RE', 'BP');
MERGE SCENARIO map_v1 SNAPSHOT map_v1_pinned SCHEMA mapping;

-- Long-running production job attaches v1 READ ONLY
ATTACH SCENARIO map_v1_pinned AS run_v1 READ ONLY;

-- v2: update code 'AG', make normalization lowercase, and adjust line L1 speed macro
CREATE SCENARIO map_v2 COMMENT 'Case-insensitive v2 mapping + L1 speedup' ATTACH;
UPDATE map_v2.mapping.codes SET tgt = 'SOLD' WHERE src = 'AG';
CREATE OR REPLACE MACRO map_v2.mapping.norm(c) AS lower(trim(c));
CREATE OR REPLACE MACRO map_v2.mapping.map_code(c) AS (
    SELECT tgt FROM mapping.codes WHERE lower(src) = mapping.norm(c)
);
CREATE OR REPLACE MACRO map_v2.effective_proc_min(mins, line) AS
    CASE WHEN line = 'L1' THEN CAST(round(mins * 0.85) AS INTEGER) ELSE mins END;

-- Dry-run v2 macros over v2 rows (call via scenario alias or USE SCENARIO)
SELECT order_id,
       map_v2.mapping.map_code(code) AS mapped_v2,
       map_v2.effective_proc_min(proc_min, line_id) AS mins_v2
FROM map_v2.pp_orders
ORDER BY order_id;

DIFF SCENARIO map_v2 MACROS;

-- Merge v2 and pin a new snapshot for new runs
MERGE SCENARIO map_v2 SNAPSHOT map_v2_pinned SCHEMA mapping;

-- Live base runs v2; the pinned job still sees v1's macro AND v1's code table!
SELECT mapping.map_code(' ag ')        AS live_v2,
       run_v1.mapping.map_code(' ag ') AS pinned_v1;
SELECT src, tgt FROM run_v1.mapping.codes ORDER BY src;

-- Even after merge, macro diffs remain auditable (the row delta is now empty)
DIFF SCENARIO map_v2 MACROS;

DETACH SCENARIO run_v1;
DETACH SCENARIO map_v1;
DETACH SCENARIO map_v2;
DROP SCENARIO IF EXISTS map_v1_pinned;
DROP SCENARIO IF EXISTS map_v2_pinned;
DROP SCENARIO IF EXISTS map_v1;
DROP SCENARIO IF EXISTS map_v2;
