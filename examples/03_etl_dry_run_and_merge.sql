-- examples/03_etl_dry_run_and_merge.sql
-- Data engineering dry-run workflow (inventory-twin + repricing):
-- USE SCENARIO (host unwrapping), MERGE INTO, constraint checks, drift conflict,
-- transactional ROLLBACK test merge, and merge_log undo record.

INSTALL anofox_scenario FROM community;
LOAD anofox_scenario;
SET active_grammar_extensions = ['scenario'];

CREATE OR REPLACE TABLE twin_stock (
    sku      VARCHAR PRIMARY KEY,
    name     VARCHAR NOT NULL,
    on_hand  INTEGER NOT NULL CHECK (on_hand >= 0),
    price    DECIMAL(10,2) NOT NULL CHECK (price > 0)
);
INSERT INTO twin_stock VALUES
    ('SKU-1', 'Valve',   100, 12.50),
    ('SKU-2', 'Pump',     40, 85.00),
    ('SKU-3', 'Gasket',  250,  2.20),
    ('SKU-4', 'Sensor',   15, 42.00);

CREATE OR REPLACE TABLE calibration_feed (
    sku     VARCHAR,
    name    VARCHAR,
    on_hand INTEGER,
    price   DECIMAL(10,2)
);
INSERT INTO calibration_feed VALUES
    ('SKU-2', 'Pump',     38, 89.00),
    ('SKU-4', 'Sensor',   15, 44.00),
    ('SKU-5', 'Bracket',  75,  7.95);

CREATE SCENARIO twin_calib COMMENT 'Nightly inventory calibration dry run' ATTACH;
USE SCENARIO twin_calib;

-- Unqualified table name targets the active scenario; SHOW/DIFF/MERGE still see the host!
MERGE INTO twin_stock t
USING calibration_feed s ON t.sku = s.sku
WHEN MATCHED THEN UPDATE SET on_hand = s.on_hand, price = s.price
WHEN NOT MATCHED THEN INSERT VALUES (s.sku, s.name, s.on_hand, s.price);

DELETE FROM twin_stock WHERE sku = 'SKU-3';

SHOW SCENARIOS;
DIFF SCENARIO twin_calib;

-- Switch back to host database to simulate concurrent base edit on SKU-2
-- (Replace 'memory' with your database stem if running against a .duckdb file.)
USE memory;
UPDATE twin_stock SET name = 'Pump Gen-2' WHERE sku = 'SKU-2';

-- Preview flags SKU-2 as drifted (conflict = true)
SELECT table_name, key, action, conflict
FROM (PREVIEW MERGE SCENARIO twin_calib)
ORDER BY key;

-- Test merge inside a transaction and roll back first
BEGIN;
MERGE SCENARIO twin_calib ON CONFLICT THEIRS;
SELECT sku, name, on_hand, price FROM twin_stock ORDER BY sku;
ROLLBACK;

-- Save a pre-merge undo record before committing the merge
CREATE TABLE merge_log (
    scenario VARCHAR, table_name VARCHAR, key_id VARCHAR,
    change_type VARCHAR, column_name VARCHAR, old_value VARCHAR, new_value VARCHAR
);
INSERT INTO merge_log
SELECT 'twin_calib', 'twin_stock', sku, change_type, column_name, old_value, new_value
FROM (DIFF SCENARIO twin_calib ON twin_stock);

-- Commit merge: base wins SKU-2 ('Pump Gen-2'), scenario applies SKU-3, SKU-4, SKU-5
MERGE SCENARIO twin_calib ON CONFLICT THEIRS;
SELECT sku, name, on_hand, price FROM twin_stock ORDER BY sku;

DETACH SCENARIO twin_calib;
DROP SCENARIO IF EXISTS twin_calib;
