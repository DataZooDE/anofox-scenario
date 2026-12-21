-- requires: ducklake, anofox_forecast
-- examples/09_ducklake_and_forecasting.sql
-- Optional-extension showcase (run via `make check-docs-all` or after
-- `INSTALL ducklake; INSTALL anofox_forecast FROM community;`).
-- Part A: O(1) DuckLake snapshot pinning & autocommit merge-back.
-- Part B: Demand-shock forecasting per scenario with anofox_forecast.

INSTALL anofox_scenario FROM community;
INSTALL ducklake;
INSTALL anofox_forecast FROM community;
LOAD anofox_scenario;
LOAD ducklake;
LOAD anofox_forecast;
SET active_grammar_extensions = ['scenario'];

-- Part A: DuckLake O(1) snapshot pinning
ATTACH 'ducklake:scenario_example.ducklake' AS lake;
CREATE TABLE lake.orders (order_id INTEGER PRIMARY KEY, region VARCHAR, amount DOUBLE);
INSERT INTO lake.orders VALUES (1, 'US', 100), (2, 'EU', 80);

CREATE SCENARIO lake_q2 OVER lake COMMENT 'Pinned Q2 lake snapshot' ATTACH AS lq2;
UPDATE lq2.orders SET amount = 115 WHERE order_id = 1;

-- Live lake churn is invisible to the pinned scenario:
INSERT INTO lake.orders VALUES (3, 'APAC', 60);
-- AT takes the scenario name ('lake_q2'), not the attach alias ('lq2')
SELECT count(*) AS pinned_rows FROM orders AT (SCENARIO => 'lake_q2');  -- 2
SELECT count(*) AS live_rows   FROM lake.orders;                        -- 3

-- DuckLake merge requires autocommit
MERGE SCENARIO lake_q2 ON CONFLICT ABORT;
DETACH SCENARIO lq2;
DROP SCENARIO IF EXISTS lake_q2;

-- Part B: Demand-shock forecasting per scenario (anofox_forecast)
CREATE OR REPLACE TABLE daily_sales AS
SELECT 'SKU-1' AS unique_id,
       DATE '2026-01-01' + i AS ds,
       100.0 + (i % 7) * 5.0 AS y
FROM range(42) t(i);

-- Attach so ts_forecast_by can address the scenario table by name
CREATE SCENARIO stockout COMMENT 'Zero-sales week during stockout' ATTACH AS so;
UPDATE so.daily_sales SET y = 0.0 WHERE ds BETWEEN DATE '2026-02-05' AND DATE '2026-02-11';

SELECT 'base' AS scenario, unique_id, ds, yhat
FROM ts_forecast_by('daily_sales', unique_id, ds, y, 'AutoETS', 7, '1d')
UNION ALL
SELECT 'stockout' AS scenario, unique_id, ds, yhat
FROM ts_forecast_by('so.daily_sales', unique_id, ds, y, 'AutoETS', 7, '1d')
ORDER BY ds, scenario;

DETACH SCENARIO so;
DROP SCENARIO IF EXISTS so;
