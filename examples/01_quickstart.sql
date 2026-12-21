-- examples/01_quickstart.sql
-- End-to-end 2-minute tour of anofox_scenario (DuckDB 2.0+ 4-tier SQL syntax).
-- For DuckDB 1.5.6, see examples/08_portable_duckdb_1_5_surface.sql.

INSTALL anofox_scenario FROM community;
LOAD anofox_scenario;
SET active_grammar_extensions = ['scenario'];

CREATE OR REPLACE TABLE products (
    id    INTEGER PRIMARY KEY,
    name  VARCHAR NOT NULL,
    price DECIMAL(10,2) NOT NULL CHECK (price > 0)
);
INSERT INTO products VALUES
    (1, 'Widget', 9.99),
    (2, 'Gadget', 24.50),
    (3, 'Gizmo',  4.75);

-- 1. Zero-write ephemeral WHAT IF (no scenario created, zero metadata touched)
WHAT IF (
    UPDATE products SET price = price * 1.15 WHERE id = 1
)
COMPARE (
    SELECT id, name, price FROM products ORDER BY id
);

-- 2. Persistent scenario: create + attach in one autocommit step
CREATE SCENARIO reprice COMMENT 'Q3 +10% price lift, add Doohickey' ATTACH;

UPDATE reprice.products SET price = round(price * 1.10, 2) WHERE id IN (1, 2);
INSERT INTO reprice.products VALUES (4, 'Doohickey', 5.00);
DELETE FROM reprice.products WHERE id = 3;

-- 3. Compare side by side without touching the base table
PIVOT (
    COMPARE SCENARIOS (main, reprice) AS (
        SELECT name, price FROM products
    )
) ON scenario USING first(price) GROUP BY name ORDER BY name;

-- 4. Summary & row-level diff
DIFF SCENARIO reprice;
DIFF SCENARIO reprice ON products;

-- 5. Preview merge actions & conflicts, then merge atomically
PREVIEW MERGE SCENARIO reprice;
MERGE SCENARIO reprice ON CONFLICT ABORT;

SELECT * FROM products ORDER BY id;
-- reprice is now frozen with merged_at set and an empty delta: this is the expected post-merge state
SHOW SCENARIOS;

-- 6. Clean up
DETACH SCENARIO reprice;
DROP SCENARIO IF EXISTS reprice;
