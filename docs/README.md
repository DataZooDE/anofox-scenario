# anofox-scenario Documentation

Welcome to **anofox-scenario** — Git-like branching, what-if planning, dry-run validation, and
snapshot auditing for DuckDB.

The documentation is organized as **two interlinked streams** so you can learn at your own
depth without wading through internals when you just want to run a query — or diving straight
into the engine when you want to understand *why* something works the way it does.

```mermaid
flowchart LR
    subgraph S1["Stream 1 — User & Practitioner Guides"]
        direction TB
        G1["01 Getting Started"] --> G2["02 Choosing Your Mode"]
        G2 --> G3["03 What-If & Comparison"]
        G2 --> G4["04 Safe Changes & Merge"]
        G2 --> G5["05 Snapshots, Macros & Audit"]
        G3 & G4 & G5 --> G6["06 Tips, Pitfalls & Recipes"]
        API["API Reference"]
        EX["examples/*.sql"]
    end

    subgraph S2["Stream 2 — Implementation & Architecture"]
        direction TB
        A0["Architecture Hub & Source Map"]
        A1["Catalog & Transactions"]
        A2["Storage & Read Path"]
        A3["Write Path & Constraints"]
        A4["Schema Evolution & Macros"]
        A5["Merge-Back & Drift"]
        A6["4-Tier SQL Syntax & WHAT IF"]
        A7["DuckDB 1.5.6 / 2.0 Compat"]
        A0 --> A1 & A2 & A3 & A4 & A5 & A6 & A7
    end

    G1 -. "Under the hood" .-> A0
    G3 -. "Under the hood" .-> A6
    G4 -. "Under the hood" .-> A5
    G5 -. "Under the hood" .-> A4
    A6 -. "See in practice" .-> G3
    A5 -. "See in practice" .-> G4
    A4 -. "See in practice" .-> G5
```

- Every **Stream 1** page links to the exact **Stream 2** internals chapter via
  **`Under the hood`** callouts.
- Every **Stream 2** chapter links back to the matching **Stream 1** guide, runnable
  `examples/*.sql` script, and test files via **`See in practice`** callouts.

---

## Pick Your Reading Path

| You are… | Start here | Next |
|---|---|---|
| **Brand new to anofox-scenario** | [01 Getting Started](guide/01-getting-started.md) | [examples/01_quickstart.sql](../examples/01_quickstart.sql) |
| **S&OP / Budget / Demand Planner** | [02 Choosing Your Mode](guide/02-choosing-your-mode.md) | [03 What-If & Comparison](guide/03-what-if-and-comparison.md) |
| **Data / Analytics Engineer (dry runs, ETL, macros)** | [04 Safe Changes & Merge](guide/04-safe-changes-and-merge.md) | [05 Snapshots, Macros & Audit](guide/05-snapshots-macros-and-audit.md) |
| **Finance / Governance / Compliance** | [05 Snapshots, Macros & Audit](guide/05-snapshots-macros-and-audit.md) | [examples/06_approved_snapshots_and_audit.sql](../examples/06_approved_snapshots_and_audit.sql) |
| **DuckDB 1.5.6 or Python Embedder** | [01 Getting Started — 1.5.6 vs 2.0](guide/01-getting-started.md#2-duckdb-20-sql-syntax-vs-duckdb-156-portable-functions) | [examples/08_portable_duckdb_1_5_surface.sql](../examples/08_portable_duckdb_1_5_surface.sql) · [API Reference](API_REFERENCE.md#function-reference) |
| **Extension Contributor / Reviewer** | [Architecture Hub](architecture/README.md) | [DuckDB Compatibility](architecture/duckdb-compatibility.md) · [UPDATING.md](UPDATING.md) |

---

## Stream 1 — User & Practitioner Stream

| Document | Focus |
|---|---|
| [01 Getting Started](guide/01-getting-started.md) | Inclusive 5-minute onboarding: install, DuckDB 2.0 grammar activation vs 1.5.6 portable functions, 4-step ladder, first `WHAT IF`, first create/diff/compare/merge |
| [02 Choosing Your Mode](guide/02-choosing-your-mode.md) | Decision guide: `WHAT IF` vs `delta` vs `materialized` vs DuckLake snapshot, row identity (`PK` / `WITH KEYS` / keyless), `ATTACH` vs `USE SCENARIO` vs zero-`ATTACH` reads, branching |
| [03 What-If & Comparison](guide/03-what-if-and-comparison.md) | Multi-variant S&OP & budgeting, `COMPARE SCENARIOS` + `PIVOT`, `AT (SCENARIO => ...)`, `IN SCENARIO`, ephemeral `WHAT IF`, forecasting & visualization |
| [04 Safe Changes & Merge](guide/04-safe-changes-and-merge.md) | Dry-running `UPDATE`/`DELETE`/`MERGE INTO`, constraint checks, `DIFF SCENARIO`, `PREVIEW MERGE SCENARIO`, 3-way drift & conflict policies, `BEGIN..ROLLBACK`, undo logs |
| [05 Snapshots, Macros & Audit](guide/05-snapshots-macros-and-audit.md) | Materialized + frozen baselines, DuckLake O(1) pins, append-only `audit_events`, branching SQL mapping macros & schema-scoped version pinning |
| [06 Tips, Pitfalls & Recipes](guide/06-tips-pitfalls-and-recipes.md) | Top 12 golden rules, Python / multi-connection patterns, `EXPORT`/`IMPORT DATABASE`, performance & telemetry settings, quick error cheat sheet |
| [API Reference](API_REFERENCE.md) | Canonical reference: 4-tier SQL syntax, all 17 functions, all 4 settings, internal schema layout, remaining limitations |
| [Runnable Examples](../examples/README.md) | 9 self-contained `.sql` scripts covering quickstart, S&OP, ETL dry runs, supply chain, macros, snapshots, zero-write `WHAT IF`, 1.5.6 portability, DuckLake & forecasting |

---

## Stream 2 — Implementation & Architecture Stream

| Document | Focus |
|---|---|
| [Architecture Hub](architecture/README.md) | Full-system Mermaid topology, subsystem map, complete Source Map, test inventory, Glossary |
| [Catalog & Transactions](architecture/catalog-and-transactions.md) | `StorageExtension`, multi-schema mirroring, `GetCatalogVersion`, write attribution (1.5 vs 2.0), `OnFinalizePrepare` 3-stage pipeline, `ResolveHostCatalog`, internal-schema guard (#55) |
| [Storage & Read Path](architecture/storage-and-read-path.md) | `__anofox_scenario.*` schema (incl. `base_catalog`), lazy deltas (#34), merge-on-read (`KeyHashSet` + ART probe + snapshot visibility), keyless bag changelog, isolation tiers |
| [Write Path & Constraints](architecture/write-path-and-constraints.md) | Op-transition matrix, `ScenarioDeltaKeyMap`, 3-way `UNIQUE` enforcement & delete masks, double-touch tracking, concurrent `MERGE` `sink_lock`, `RETURNING` boundaries |
| [Schema Evolution & Macros](architecture/schema-evolution-and-macros.md) | Base `ALTER`/`DROP TABLE` interception & `ADD COLUMN` widening (#62), macro overlay storage, `BindMacroToScenario`, closed snapshots |
| [Merge-Back & Drift](architecture/merge-back-and-drift.md) | Pre-images (#53), 3-way drift detection (keyed & keyless), FK topological ordering & in-place updates (#54), empty merges, DuckLake two-commit tag protocol |
| [4-Tier SQL Syntax & WHAT IF](architecture/sql-syntax-and-what-if.md) | DuckDB 2.0 Packrat PEG `GrammarExtension`/`DialectExtension`, contextual keywords, rule precedence, raw spans, Tier 1–3 lowering, Tier 4 algebraic CTE `WHAT IF` engine |
| [DuckDB 1.5.6 / 2.0 Compatibility](architecture/duckdb-compatibility.md) | Single-source dual-build design, `duckdb-compat` + `scenario_compat.hpp` SFINAE shims, CMake header probes, `check_compat_stray_headers.sh`, macOS `IsException` |
| [Design: Scenario Macros](design/scenario-macros.md) | Implemented design record for macro branching, binding, diff, merge, and version pinning |
| [Updating DuckDB](UPDATING.md) | Maintainer runbook for bumping the bundled DuckDB 1.5.6 and 2.0 lines |

---

## AI Pair-Programming (Claude Code Plugin)

`anofox-scenario` ships an installable Claude Code plugin under
[`plugins/anofox-scenario/`](../plugins/anofox-scenario/README.md) with four task-oriented
skills (`what-if`, `safe-change`, `snapshot-audit`, `reference`). Every SQL snippet in both
this documentation and the plugin is verified automatically against the release build via
`make check-docs` and `make check-examples`.
