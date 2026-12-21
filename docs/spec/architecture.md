# Architecture

The architecture documentation has been reorganized into **Stream 2 — Implementation & Architecture**
under [`docs/architecture/`](../architecture/README.md) with Mermaid diagrams, a complete
Source Map, and bi-directional links to the [User Guides (Stream 1)](../guide/01-getting-started.md).

This compatibility index keeps existing links to `docs/spec/architecture.md` valid:

- **[Architecture Hub, System Topology, Source Map & Glossary](../architecture/README.md)**
- **[Catalog, Write Attribution & Transaction Pipeline](../architecture/catalog-and-transactions.md)** (`StorageExtension`, `OnFinalizePrepare`, `ResolveHostCatalog`, internal-schema guard #55)
- **[Storage Layout, Lazy Deltas & Merge-on-Read Scan](../architecture/storage-and-read-path.md)** (`__anofox_scenario.*`, `KeyHashSet`, ART probe, keyless bags, isolation tiers)
- **[Write Path, Op-Transitions & Constraints](../architecture/write-path-and-constraints.md)** (`ScenarioDeltaKeyMap`, 3-way `UNIQUE`, double-touch, `sink_lock`, `RETURNING` limits)
- **[Base Schema Evolution & Branching Macros](../architecture/schema-evolution-and-macros.md)** (`ADD COLUMN` widening #62, `__anofox_scenario.scenario_macros`, `BindMacroToScenario`, closed snapshots)
- **[Merge-Back, Pre-Images & 3-Way Drift Detection](../architecture/merge-back-and-drift.md)** (pre-images #53, FK ordering #54, DuckLake two-commit tag protocol)
- **[4-Tier SQL Syntax (DuckDB 2.0 PEG) & `WHAT IF` Engine](../architecture/sql-syntax-and-what-if.md)** (`GrammarExtension`/`DialectExtension`, Tier 1–4 lowering, algebraic CTE `WHAT IF`)
- **[DuckDB 1.5.6 & 2.0 Dual-Build Compatibility](../architecture/duckdb-compatibility.md)** (`duckdb-compat`, `scenario_compat.hpp`, CMake probes, stray-header check)

For user-facing SQL syntax and function signatures, see [API_REFERENCE.md](../API_REFERENCE.md)
and the [Documentation Hub](../README.md).
