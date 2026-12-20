-- examples/02_sop_replenishment_what_if.sql
-- S&OP / demand-planning workflow inspired by DataZoo's optimize-replenishment domain:
-- materialized baseline, branched promo/crunch variants, PIVOT(COMPARE SCENARIOS),
-- and an ephemeral WHAT IF budget-cap check.

INSTALL anofox_scenario FROM community;
LOAD anofox_scenario;
SET active_grammar_extensions = ['scenario'];

CREATE OR REPLACE TABLE ir_skus (
    sku         VARCHAR PRIMARY KEY,
    category    VARCHAR NOT NULL,
    unit_cost   DECIMAL(10,2) NOT NULL,
    safety_base INTEGER NOT NULL
);
INSERT INTO ir_skus VALUES
    ('BBQ-01', 'BBQ',    18.00, 40),
    ('BBQ-02', 'BBQ',    24.00, 30),
    ('DRK-01', 'Drinks',  4.50, 120),
    ('DRK-02', 'Drinks',  6.00, 90),
    ('SNK-01', 'Snacks',  3.20, 90);

CREATE OR REPLACE TABLE ir_plan (
    sku       VARCHAR PRIMARY KEY,
    forecast  INTEGER NOT NULL,
    order_qty INTEGER NOT NULL
);
INSERT INTO ir_plan VALUES
    ('BBQ-01', 100, 140),
    ('BBQ-02',  60,  90),
    ('DRK-01', 300, 420),
    ('DRK-02', 200, 290),
    ('SNK-01', 200, 290);

-- Pin baseline so live ERP refreshes cannot disturb the comparison
CREATE MATERIALIZED SCENARIO sop_base COMMENT 'Q2 S&OP baseline';

-- Variant A: heatwave lifts BBQ & Drinks demand +40%
CREATE SCENARIO heatwave_promo FROM sop_base COMMENT 'Heatwave +40% BBQ/Drinks' ATTACH;
UPDATE heatwave_promo.ir_plan p
SET forecast  = CAST(round(p.forecast * 1.40) AS INTEGER),
    order_qty = CAST(round(p.forecast * 1.40) AS INTEGER) + s.safety_base
FROM heatwave_promo.ir_skus s
WHERE p.sku = s.sku AND s.category IN ('BBQ', 'Drinks');

-- Variant B: supplier capacity cap trims Drinks orders by 20%
CREATE SCENARIO supply_crunch FROM sop_base COMMENT 'Drinks supplier cap -20%' ATTACH;
UPDATE supply_crunch.ir_plan p
SET order_qty = CAST(round(p.order_qty * 0.80) AS INTEGER)
FROM supply_crunch.ir_skus s
WHERE p.sku = s.sku AND s.category = 'Drinks';

-- Simulate later base churn; materialized sop_base stays isolated
UPDATE ir_plan SET order_qty = 999 WHERE sku = 'SNK-01';

-- Side-by-side plan value by category
PIVOT (
    COMPARE SCENARIOS (sop_base, heatwave_promo, supply_crunch) AS (
        SELECT s.category, sum(p.order_qty * s.unit_cost) AS plan_value
        FROM ir_plan p
        JOIN ir_skus s ON p.sku = s.sku
        GROUP BY s.category
    )
) ON scenario USING first(plan_value) GROUP BY category ORDER BY category;

-- Compare heatwave vs supply crunch row by row
DIFF SCENARIO heatwave_promo VS supply_crunch ON ir_plan;

-- Ephemeral WHAT IF on top of current table: cap Snacks safety buffer for budget review
WHAT IF (
    UPDATE ir_plan SET order_qty = 240 WHERE sku = 'SNK-01'
)
COMPARE (
    SELECT s.category, sum(p.order_qty * s.unit_cost) AS total_cost
    FROM ir_plan p
    JOIN ir_skus s ON p.sku = s.sku
    GROUP BY s.category
    ORDER BY s.category
);

DETACH SCENARIO heatwave_promo;
DETACH SCENARIO supply_crunch;
DROP SCENARIO IF EXISTS heatwave_promo;
DROP SCENARIO IF EXISTS supply_crunch;
DROP SCENARIO IF EXISTS sop_base;
