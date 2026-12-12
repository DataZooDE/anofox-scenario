# Changelog

Release notes are published with each GitHub release
(<https://github.com/DataZooDE/anofox-scenario/releases>). This file collects the entries for
the next release while they are being developed; they move into the release notes when the
release is cut.

## Unreleased

### Changed (output)

- **`scenario_merge` returns a fourth column, `macros_changed`.** The result is now
  `tables_changed, rows_applied, conflicts_resolved, macros_changed`. The first three columns
  keep their positions and meaning (`tables_changed` counts tables only). `SELECT *` consumers
  that check the column count, and SQLLogicTest expectations (`query III` -> `query IIII`),
  need updating. An empty merge returns `0, 0, 0, 0`.

### Added

- **Macros branch in scenarios.** `CREATE [OR REPLACE] MACRO` and `DROP MACRO` (scalar and
  table macros) work inside an attached scenario; every other DDL stays rejected. A macro
  resolved through a scenario reads the scenario's tables and macros. New
  `scenario_diff_macros(scenario)` / `(a, b)`; `scenario_merge_preview` lists macro changes
  (`table_name` NULL); `scenario_merge` applies them with the rows, in one transaction, with
  the usual conflict policies. Materialized scenarios copy the base's macros; branches inherit
  their parent's. Design: `docs/design/scenario-macros.md`.
- **Pinned mapping versions.** `scenario_merge(s, snapshot := 'name', snapshot_schema :=
  'mapping')` freezes that schema's tables and macros right after the merge, in the same
  transaction, as a materialized scenario that runs attach read-only. A materialized scenario
  is closed: names its macros use but it does not hold fail instead of reading the live
  database.
