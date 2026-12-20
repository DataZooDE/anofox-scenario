-- examples/08_portable_duckdb_1_5_surface.sql
-- 100% portable SQL surface using NO DuckDB 2.0 PEG grammar syntax.
-- Runs identically on both DuckDB 1.5.6 and DuckDB 2.0.1!
-- Do NOT run SET active_grammar_extensions on DuckDB 1.5.6 (the setting does not exist there).

INSTALL anofox_scenario FROM community;
LOAD anofox_scenario;

CREATE OR REPLACE TABLE sales (
    id     INTEGER PRIMARY KEY,
    region VARCHAR NOT NULL,
    amount DOUBLE NOT NULL
);
INSERT INTO sales VALUES
    (1, 'US', 100.0),
    (2, 'US', 150.0),
    (3, 'EU',  80.0),
    (4, 'EU', 120.0);

-- 1. Ephemeral WHAT IF (no scenario created, zero writes to __anofox_scenario)
SELECT * FROM scenario_what_if(
    $$UPDATE sales SET amount = amount * 0.9 WHERE region = 'EU'$$,
    $$SELECT region, sum(amount) AS total FROM sales GROUP BY region ORDER BY region$$,
    compare := true
);

-- 2. Autocommit create + attach (use scenario_create + ATTACH inside BEGIN...COMMIT)
CALL scenario_create_attach('opt', 'US +10%');
CALL scenario_create_attach('pes', 'EU -15%');

UPDATE opt.sales SET amount = amount * 1.10 WHERE region = 'US';
UPDATE pes.sales SET amount = amount * 0.85 WHERE region = 'EU';

-- 3. Zero-ATTACH reads (NOTE: scenario_table puts table_name FIRST, scenario SECOND!)
SELECT * FROM scenario_table('sales', 'opt') ORDER BY id;
SELECT * FROM scenario_eval('opt', $$SELECT sum(amount) AS total_us FROM sales WHERE region = 'US'$$);

-- 4. Multi-scenario fan-out comparison
SELECT * FROM scenario_compare(
    ['main', 'opt', 'pes'],
    $$SELECT region, sum(amount) AS total FROM sales GROUP BY region$$
) ORDER BY region, scenario;

-- 5. Diff, preview, merge opt (pes is intentionally discarded without merging), and drop
SELECT * FROM scenario_diff_summary('opt');
SELECT * FROM scenario_diff('opt', 'pes', 'sales') ORDER BY id;
SELECT * FROM scenario_merge_preview('opt') ORDER BY key;
SELECT * FROM scenario_merge('opt', on_conflict := 'abort');

DETACH opt;
DETACH pes;
CALL scenario_drop('opt', if_exists := true);
CALL scenario_drop('pes', if_exists := true);
CALL scenario_drop('does_not_exist', if_exists := true);  -- returns false cleanly
