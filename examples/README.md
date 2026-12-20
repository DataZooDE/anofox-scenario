# Runnable Examples

Self-contained SQL scripts demonstrating `anofox_scenario` across typical DataZoo / Anofox
workflows. Run any script from the repository root:

```bash
# With the extension installed from community:
duckdb < examples/01_quickstart.sql

# Or with a local release build (pass -unsigned on DuckDB 2.0):
duckdb -unsigned -c "LOAD 'build/release/extension/anofox_scenario/anofox_scenario.duckdb_extension';" < examples/01_quickstart.sql
```

All scripts are verified automatically by `make check-examples` (scripts needing optional
extensions skip cleanly unless enabled with `make check-docs-all`, or run them manually after
installing the `INSTALL` prerequisites listed at the top of the file).

| Script | Domain / Persona | What it shows | DuckDB |
|---|---|---|---|
| [`01_quickstart.sql`](01_quickstart.sql) | Everyone (2 min) | End-to-end tour: `WHAT IF`, `CREATE SCENARIO ... ATTACH`, DML, `DIFF`, `COMPARE`, `PREVIEW MERGE`, `MERGE`, `DROP IF EXISTS` | 2.0+ *(1.5.6 hints inside)* |
| [`02_sop_replenishment_what_if.sql`](02_sop_replenishment_what_if.sql) | S&OP (`optimize-replenishment`) | Materialized baseline, branched `heatwave_promo` & `supply_crunch`, `PIVOT (COMPARE SCENARIOS ...)`, ephemeral `WHAT IF` budget cap | 2.0+ |
| [`03_etl_dry_run_and_merge.sql`](03_etl_dry_run_and_merge.sql) | Data Engineer (`inventory-twin`) | `USE SCENARIO`, `MERGE INTO`, constraint validation, drift conflict → `ON CONFLICT THEIRS`, `BEGIN..ROLLBACK`, `merge_log` undo | 2.0+ |
| [`04_supplier_disruption_resilience.sql`](04_supplier_disruption_resilience.sql) | Supply Chain (`supplier-lead-times`) | Keyless `disruptions` with `WITH KEYS`, cross-scenario `AT (SCENARIO => ...)` join, drift resolution + `MERGE ... SNAPSHOT` | 2.0+ |
| [`05_production_macros_and_pinning.sql`](05_production_macros_and_pinning.sql) | Analytics Engineer (`optimize-production`) | Branching `mapping` macros & code tables, `DIFF ... MACROS`, `MERGE ... SNAPSHOT ... SCHEMA mapping`, `READ ONLY` run pinning | 2.0+ |
| [`06_approved_snapshots_and_audit.sql`](06_approved_snapshots_and_audit.sql) | Finance / Governance | Atomic materialized + frozen baseline, `DIFF ... AGAINST main`, revision branch, append-only `audit_events` + atomic correction | 2.0+ |
| [`07_ephemeral_what_if_files_and_ro.sql`](07_ephemeral_what_if_files_and_ro.sql) | Analyst / Explorer | Zero-write `WHAT IF` over Parquet, host view, and `READ_ONLY` DB; NULL-safe predicates, generated columns, zero `__anofox_scenario` writes | 2.0+ |
| [`08_portable_duckdb_1_5_surface.sql`](08_portable_duckdb_1_5_surface.sql) | DuckDB 1.5.6 & Embedders | Zero PEG syntax: `scenario_create_attach`, `scenario_table`, `scenario_compare`, `scenario_eval`, `scenario_what_if`, `scenario_diff`, `scenario_merge` | **1.5.6 & 2.0+** |
| [`09_ducklake_and_forecasting.sql`](09_ducklake_and_forecasting.sql) | Lakehouse & Forecasting | O(1) DuckLake snapshot pinning (`OVER lake`) + demand-shock forecasting with `anofox_forecast` | Needs `ducklake`, `anofox_forecast` |

Pair these with the [User Guides (Stream 1)](../docs/guide/01-getting-started.md) and
[Architecture Deep-Dives (Stream 2)](../docs/architecture/README.md).
