-- examples/04_supplier_disruption_resilience.sql
-- Supply-chain resilience workflow (supplier-lead-times):
-- keyless disruptions table given row identity via WITH KEYS, cross-scenario join
-- via AT (SCENARIO => ...), drift resolution, and frozen post-merge snapshot.

INSTALL anofox_scenario FROM community;
LOAD anofox_scenario;
SET active_grammar_extensions = ['scenario'];

CREATE OR REPLACE TABLE suppliers (
    supplier_id VARCHAR PRIMARY KEY,
    name        VARCHAR NOT NULL,
    lead_days   INTEGER NOT NULL CHECK (lead_days > 0)
);
INSERT INTO suppliers VALUES
    ('SUP-A', 'Nordic Metals', 14),
    ('SUP-B', 'Alpen Parts',   10),
    ('SUP-C', 'Rhein Plastics', 7);

-- Keyless staging table (no PRIMARY KEY): declare logical key with WITH KEYS
CREATE OR REPLACE TABLE disruptions (
    supplier_id VARCHAR NOT NULL,
    start_date  DATE NOT NULL,
    extra_days  INTEGER NOT NULL,
    reason      VARCHAR
);
INSERT INTO disruptions VALUES
    ('SUP-A', DATE '2026-04-01', 5, 'port congestion');

CREATE SCENARIO q2_strike
    WITH KEYS (disruptions (supplier_id, start_date))
    COMMENT 'Q2 dock strike + supplier reroute'
    ATTACH;

UPDATE q2_strike.suppliers SET lead_days = lead_days + 12 WHERE supplier_id = 'SUP-A';
INSERT INTO q2_strike.disruptions VALUES ('SUP-B', DATE '2026-05-10', 8, 'rail strike');
UPDATE q2_strike.disruptions SET extra_days = 10 WHERE supplier_id = 'SUP-A';

-- Clean column-level diff (enabled by WITH KEYS)
DIFF SCENARIO q2_strike ON disruptions;

-- Cross-scenario join using AT (SCENARIO => ...) (no AT needed for base/main)
SELECT m.supplier_id,
       m.lead_days AS base_days,
       q.lead_days AS strike_days,
       q.lead_days - m.lead_days AS delta_days
FROM suppliers m
JOIN suppliers AT (SCENARIO => 'q2_strike') q USING (supplier_id)
ORDER BY m.supplier_id;

-- Concurrent base update triggers drift on SUP-A
UPDATE suppliers SET lead_days = 16 WHERE supplier_id = 'SUP-A';
SELECT table_name, key, action, conflict
FROM (PREVIEW MERGE SCENARIO q2_strike)
ORDER BY table_name, key;

-- Resolve in favor of scenario AND pin the resulting main schema as a detached frozen snapshot
-- (SCHEMA main snapshots all of main; use a dedicated schema for closed macro snapshots — see example 05)
MERGE SCENARIO q2_strike ON CONFLICT OURS SNAPSHOT q2_resilience SCHEMA main;

SELECT * FROM suppliers AT (SCENARIO => 'q2_resilience') ORDER BY supplier_id;

DETACH SCENARIO q2_strike;
DROP SCENARIO IF EXISTS q2_strike;
-- q2_resilience was created detached, so no DETACH is needed
DROP SCENARIO IF EXISTS q2_resilience;
