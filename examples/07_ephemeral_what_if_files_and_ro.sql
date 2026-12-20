-- examples/07_ephemeral_what_if_files_and_ro.sql
-- Zero-write ephemeral WHAT IF queries over:
--   1. a base table with NULLs and a generated column,
--   2. a host view,
--   3. a local Parquet file, and
--   4. a READ_ONLY attached DuckDB database.
-- Note: WHAT IF compiles to pure CTEs — zero __anofox_scenario writes, no constraint checks.
-- Leaves whatif_sample.parquet and ro_base.duckdb in the current working directory.

INSTALL anofox_scenario FROM community;
LOAD anofox_scenario;
SET active_grammar_extensions = ['scenario'];

CREATE OR REPLACE TABLE line_items (
    id       INTEGER PRIMARY KEY,
    category VARCHAR,
    qty      INTEGER,
    price    DOUBLE,
    revenue  DOUBLE GENERATED ALWAYS AS (coalesce(qty, 0) * price)
);
INSERT INTO line_items (id, category, qty, price) VALUES
    (1, 'Hardware', 10, 50.0),
    (2, 'Hardware', NULL, 25.0),  -- NULL qty stays untouched by WHERE qty < 20!
    (3, 'Software', 5, 120.0);

-- 1. Chained DELETE + UPDATE + INSERT with NULL-safe predicates & generated col recomputation
-- (Keep semicolons mid-line inside WHAT IF so piped DuckDB CLI does not split early.)
WHAT IF (
    UPDATE line_items SET price = price * 1.2 WHERE qty < 20; DELETE FROM line_items WHERE category = 'Software' AND qty = 5; INSERT INTO line_items (id, category, qty, price) VALUES (4, 'Services', 2, 200.0)
)
SELECT id, category, qty, price, revenue FROM line_items ORDER BY id;

-- 2. WHAT IF over a host view
CREATE OR REPLACE VIEW category_totals AS
    SELECT category, sum(revenue) AS total_rev FROM line_items GROUP BY category;

WHAT IF (
    UPDATE line_items SET price = 60.0 WHERE id = 1
)
COMPARE (
    SELECT category, total_rev FROM category_totals ORDER BY category
);

-- 3. WHAT IF directly over a Parquet file (relative path inside cwd/sandbox)
COPY (SELECT * FROM line_items) TO 'whatif_sample.parquet' (FORMAT parquet);

WHAT IF (
    UPDATE 'whatif_sample.parquet' SET price = price * 1.5 WHERE category = 'Hardware'
)
COMPARE (
    SELECT category, sum(qty * price) AS hw_rev
    FROM 'whatif_sample.parquet'
    WHERE category IS NOT NULL
    GROUP BY category
    ORDER BY category
);

-- 4. WHAT IF over a READ_ONLY attached DuckDB database
ATTACH 'ro_base.duckdb' AS ro_seed;
CREATE OR REPLACE TABLE ro_seed.ro_prices (id INTEGER PRIMARY KEY, price DOUBLE);
INSERT INTO ro_seed.ro_prices VALUES (1, 100.0), (2, 50.0);
DETACH ro_seed;

ATTACH 'ro_base.duckdb' AS ro_db (READ_ONLY);
WHAT IF (
    UPDATE ro_db.ro_prices SET price = price * 1.1 WHERE id = 1
)
COMPARE (
    SELECT id, price FROM ro_db.ro_prices ORDER BY id
);
DETACH ro_db;

-- 5. Verify zero metadata was created in __anofox_scenario
SELECT count(*) AS scenario_schema_count
FROM duckdb_schemas()
WHERE schema_name = '__anofox_scenario';
