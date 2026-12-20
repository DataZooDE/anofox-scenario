-- examples/06_approved_snapshots_and_audit.sql
-- Finance / governance workflow: atomic materialized + frozen approval baseline,
-- drift vs live actuals, branching a revision instead of unfreezing, append-only
-- audit_events log, and an atomic approved correction.

INSTALL anofox_scenario FROM community;
LOAD anofox_scenario;
SET active_grammar_extensions = ['scenario'];

CREATE OR REPLACE TABLE budget (
    cost_center VARCHAR PRIMARY KEY,
    amount      DECIMAL(12,2) NOT NULL,
    owner       VARCHAR NOT NULL
);
INSERT INTO budget VALUES
    ('CC-100', 50000, 'ops'),
    ('CC-200', 72000, 'sales'),
    ('CC-300', 31000, 'it');

-- Atomic approval: materialized copy + freeze in one transaction
BEGIN;
CREATE MATERIALIZED SCENARIO budget_2026_approved COMMENT 'Board sign-off 2026-03-14';
FREEZE SCENARIO budget_2026_approved;
COMMIT;

-- Append-only audit log in the same .duckdb file
CREATE SEQUENCE IF NOT EXISTS audit_events_seq;
CREATE TABLE IF NOT EXISTS audit_events (
    event_id  BIGINT DEFAULT nextval('audit_events_seq') PRIMARY KEY,
    scenario  VARCHAR NOT NULL,
    event     VARCHAR NOT NULL,
    actor     VARCHAR,
    logged_at TIMESTAMP DEFAULT current_timestamp,
    note      VARCHAR
);
INSERT INTO audit_events (scenario, event, actor, note) VALUES
    ('budget_2026_approved', 'approved', 'board', 'Minutes ref B-26-03');

-- Live actuals move on
UPDATE budget SET amount = 80000 WHERE cost_center = 'CC-200';
INSERT INTO budget VALUES ('CC-400', 12000, 'hr');
DELETE FROM budget WHERE cost_center = 'CC-300';

-- Compare approved snapshot (old) against live today (new) — zero ATTACH needed
DIFF SCENARIO budget_2026_approved AGAINST main ON budget;

SELECT coalesce(a.cost_center, b.cost_center) AS cost_center,
       a.amount AS approved,
       b.amount AS current_amount,
       coalesce(b.amount, 0) - coalesce(a.amount, 0) AS variance
FROM budget AT (SCENARIO => 'budget_2026_approved') a
FULL JOIN budget b USING (cost_center)
ORDER BY cost_center;

-- Revise by branching off the approved baseline instead of unfreezing it
CREATE SCENARIO budget_2026_rev1 FROM budget_2026_approved COMMENT 'Q2 sales uplift' ATTACH;
UPDATE budget_2026_rev1.budget SET amount = amount * 1.05 WHERE owner = 'sales';
INSERT INTO audit_events (scenario, event, actor, note) VALUES
    ('budget_2026_rev1', 'branched', 'cfo', 'Sales headcount moved forward to Q2');

DIFF SCENARIO budget_2026_approved TO budget_2026_rev1 ON budget;

-- Approved owner correction: unfreeze, update, refreeze, and log in one transaction
ATTACH SCENARIO budget_2026_approved AS appr;
BEGIN;
UNFREEZE SCENARIO budget_2026_approved;
UPDATE appr.budget SET owner = 'infra' WHERE cost_center = 'CC-300';
FREEZE SCENARIO budget_2026_approved;
INSERT INTO audit_events (scenario, event, actor, note) VALUES
    ('budget_2026_approved', 'corrected', 'controller', 'CC-300 owner it -> infra');
COMMIT;

SELECT event_id, scenario, event, actor, note FROM audit_events ORDER BY event_id;
SHOW SCENARIOS;

DETACH SCENARIO budget_2026_rev1;
DETACH SCENARIO appr;
DROP SCENARIO IF EXISTS budget_2026_rev1;
DROP SCENARIO IF EXISTS budget_2026_approved;
