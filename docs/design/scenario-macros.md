# Design: branching macros in scenarios

> **Status: implemented** (macro branching, `scenario_diff_macros`, `macros_changed`, and
> `snapshot :=` / `snapshot_schema :=` shipped).
> See also: [User Guide: Snapshots, Macros & Audit](../guide/05-snapshots-macros-and-audit.md) ·
> [Architecture: Schema Evolution & Macros](../architecture/schema-evolution-and-macros.md) ·
> [API Reference](../API_REFERENCE.md#macros).
> Changes a deliberate rule: until macro branching shipped, *all* DDL inside a scenario was rejected.

## Why

Integration mappings are SQL macros, and their qualifier and code-list tables are ordinary tables
next to them. A mapping change should get the same cycle as a data change:

draft in a scenario → `scenario_diff_macros` / `scenario_merge_preview` → dry run in the branch →
`scenario_merge` (approval by the mapping owner) → frozen, merged scenario (approved state, audit,
rollback).

So `CREATE [OR REPLACE] MACRO` and `DROP MACRO` (scalar and table macros) become allowed inside an
attached scenario. Every other DDL stays rejected.

## Mechanism: a macro overlay stored in the host

Macro changes are stored as rows, like row changes, not as catalog entries:

```
__anofox_scenario.scenario_macros
  scenario_id BIGINT, schema_name VARCHAR, macro_name VARCHAR, macro_kind VARCHAR ('scalar'|'table'),
  definition  VARCHAR   -- canonical CREATE MACRO statement, unqualified; NULL = dropped in the scenario
  origin      VARCHAR   -- the base's definition when the scenario first touched the name; NULL = none
  changed_at  TIMESTAMP
  PRIMARY KEY (scenario_id, schema_name, macro_name, macro_kind)
```

- Created lazily by the first macro write (or by a materialized `scenario_create`), in the caller's
  transaction, like `scenario_tables`. `ROLLBACK` removes the change; the internal-schema guard
  (#55) already rejects SQL writes to it.
- `definition` is rendered from the parsed macro (`CREATE MACRO name(params) AS ...;`), never
  catalog- or schema-qualified; the schema is its own column. Comparisons re-parse and re-render
  both sides with the running DuckDB, so a formatting change between DuckDB versions is not a
  change.
- `origin` is the *pre-image* of the macro, exactly like the row pre-images of #53: the base
  definition the scenario replaced or dropped. It is what conflict detection compares against.

Why rows and not real catalog entries in a private schema: the scenario catalog has no storage of
its own (everything lives in the host), entries are rebuilt per transaction, branching, diff,
merge and drop already work on internal tables, and a row is trivially copied to a branch, diffed,
retained after merge and dropped with the scenario.

Write transitions (per schema, name and kind):

| Overlay row | Statement | Result |
|-------------|-----------|--------|
| none | `CREATE MACRO` (name free in the scenario) | row, `origin = NULL` |
| none | `CREATE OR REPLACE MACRO` over a base macro | row, `origin` = base definition |
| none | `DROP MACRO` of a base macro | row with `definition = NULL`, `origin` = base definition |
| any | `CREATE OR REPLACE MACRO` | `definition` replaced, `origin` kept |
| `origin = NULL` | `DROP MACRO` | row deleted (the macro never existed outside the scenario) |
| `origin` set | `DROP MACRO` | `definition = NULL` |

`CREATE MACRO` without `OR REPLACE` on a name the scenario already resolves fails like in core,
`IF NOT EXISTS` / `DROP ... IF EXISTS` behave like core. Writes go through
`ScenarioCatalog::BeginWrite`: refused for frozen scenarios, read-only transactions, `READ_ONLY`
attaches and read-only hosts, and attributed to the host database. The binder registers the
scenario catalog as the modified database for `CREATE`/`DROP` statements;
`ScenarioClientState::OnFinalizePrepare` demotes that registration exactly as it already does for
DML on DuckDB 2.0, so macro DDL and host or scenario DML can share one transaction.

## Name resolution

`ScenarioSchemaEntry::LookupEntry` now answers function lookups (`SCALAR_FUNCTION_ENTRY` /
`MACRO_ENTRY` for scalar macros, `TABLE_FUNCTION_ENTRY` / `TABLE_MACRO_ENTRY` for table macros):

1. an overlay row of the scenario for that schema, name and kind wins; a dropped row
   (`definition = NULL`) hides the base macro ("not found");
2. otherwise the base's macro of the same name in the same schema (overlay and materialized
   modes differ, see below);
3. otherwise not found, so DuckDB continues with its search path (built-in functions live in the
   `system` catalog and are not mirrored; a scenario only shadows one if it explicitly defines
   a macro of that name).

Only macros fall through. Built-ins and extension functions are not mirrored.

- `s.map_partner(x)` resolves inside scenario `s` from anywhere.
- After `USE s`, an unqualified `map_partner(x)` resolves the same way, because the scenario is
  then first on the search path.
- Materialized scenarios (and branches of one) do not fall through to the live base: their
  `scenario_create` copies every base macro into the overlay (`definition = origin`), so they keep
  the macros as of creation, like they keep the tables. Materialized scenarios created before this
  change have no such copy and resolve no base macros, as before.
- Scenarios over another catalog (`base := '<lake>'`) keep rejecting macro DDL and resolve no
  macros: the merge into a lake runs on its own connection and has no macro path yet.

## Binding: a scenario's macro reads the scenario

DuckDB binds a macro body at the call site: unqualified names in the body resolve on the
caller's search path. A mapping called as `s.map_partner(code)` from the host would then read the
*host's* qualifier table, which defeats the dry run.

So the entry the scenario hands to the binder is rewritten (the stored definition is not):

- an unqualified table or view reference whose name is a table or view of the scenario, and
- an unqualified function call whose name is a macro of the scenario

are qualified with the scenario catalog and the macro's schema. Qualified names stay where they
point, and so do names that are not scenario objects (built-in functions, CTE names, file paths
used as replacement scans, tables of other catalogs). This is the same rule the scenario already
applies to views: "unqualified table references rebind against the scenario's tables".

Consequences:

- A dry run in the branch uses the branch's macros *and* the branch's rows together, whether the
  macro is called qualified (`s.map_partner`) or after `USE s`. A base macro called through the
  scenario reads the scenario's tables too.
- The stored definition stays unqualified, so after the merge the base macro binds to the base's
  tables, as it did before. Write mapping macros with unqualified table names; a macro that
  names `s.q` explicitly would keep pointing at the scenario after the merge.
- Calling the base macro from the host (`map_partner(x)` without `USE`) is unchanged.

## Diff and merge preview

`scenario_diff` is per table and its key columns are the table's, so macros get a sibling in the
same family instead of a mode switch inside it:

- `scenario_diff_macros(scenario)` - what the scenario changed relative to its origin: one row per
  overlay row whose definition differs from its origin.
- `scenario_diff_macros(a, b)` - any two sides (`'main'` or a scenario), compared on their
  resolved macro sets; `old_definition` from `a`, `new_definition` from `b`.

Columns: `schema_name, macro_name, macro_type ('macro'|'table_macro'), change_type
('added'|'removed'|'modified'), old_definition, new_definition`.

`scenario_merge_preview` lists one extra row per pending macro change, with the same four
columns as before so existing queries keep working:

| table_name | key | action | conflict |
|------------|-----|--------|----------|
| NULL | `map_partner` (logical name, `schema.name` outside `main`) | `create macro` / `replace macro` / `drop macro` (`table macro` for table macros) | see below |

**Conflict** (consistent with the row pre-images): the base's current definition differs from
`origin` *and* from the scenario's definition. A base that already holds exactly the scenario's
definition is not a conflict; a base that changed or dropped the macro since the scenario first
touched it is.

## Merge

`scenario_merge` applies macro changes in the same call and the same (caller's) transaction as
the rows, so a failure rolls back both:

- `abort` throws if any macro conflicts, before anything is written;
- `ours` applies the scenario's definition (`CREATE OR REPLACE MACRO` in the host, or `DROP` when
  the scenario dropped it);
- `theirs` leaves the base macro alone.

Counts: a fourth result column, `macros_changed`, counts the applied macro changes
(`tables_changed` counts tables only); `conflicts_resolved` counts one per conflicting
macro as for rows. A scenario whose only
change is a macro has a merge plan, so it is merged and frozen, not treated as an empty merge.

## Freeze, versions and run pinning

- A frozen scenario rejects macro DDL like DML; its macros stay callable.
- A **merged scenario keeps its macro rows** (the row delta is still emptied). A merged scenario
  is frozen for good (`scenario_unfreeze` refuses), so its overlay is an immutable record of the
  approved definitions: `scenario_diff_macros('<merged>')` still shows what it changed, and
  `scenario_diff_macros('main', '<merged>')` shows how the base has moved since.
- **Run pinning (schema-scoped version snapshots).** A run must keep
  the mapping version it started with: the macros the version changed, the helper macros it did
  not change, and the qualifier and code tables. Mappings live in a schema of their own
  (`mapping`), so the merge can freeze that schema:
  `scenario_merge('mapping_v3', snapshot := 'mapping_v3_pinned', snapshot_schema := 'mapping')`
  applies the changes and then, in the same transaction, creates a frozen **materialized**
  scenario of that name holding a copy of the tables and macros of `mapping` as of the merge,
  and nothing else. Runs record the snapshot's name, `ATTACH 'mapping_v3_pinned' AS m (TYPE
  scenario, READ_ONLY)` and call `m.mapping.map_partner(...)`, or `USE m.mapping` and call
  `map_partner(...)` unqualified.
  - `snapshot_schema` defaults to the schemas the scenario changed (tables it wrote, macros it
    changed). A scenario that changed nothing needs it spelled out. Naming the scope after
    the schema, not a table list, matches how mappings are organised and needs no new concept.
  - **Inside the snapshot.** Unqualified names in a macro body resolve in the macro's schema of
    the snapshot, schema-qualified names (`mapping.uom`) in that schema of the snapshot. A
    materialized scenario is *closed*: a table or user macro it does not hold (`big_facts` in
    `main`, a helper macro in `main`) is bound to the snapshot as well and fails there ("does
    not exist"), instead of silently reading the live database. File names (replacement
    scans) and built-in functions are left alone. Tables outside the schema are not reachable
    through the snapshot at all (`m.big_facts` does not exist).
  - DuckDB binds a base macro's body at the call site, so in the base a macro in `mapping`
    must schema-qualify its tables (`FROM mapping.uom`); the snapshot rebinds that name to its
    copy.
  - Why a merge option: one statement, one transaction, so the snapshot is exactly the state
    the merge produced, and an invalid snapshot name or schema refuses the merge before
    anything is written. It reuses materialized mode (freeze, diff, drop, introspection work).
  - Alternatives considered: versioned names in the base (`map_partner__v2`) pin neither
    tables nor helpers and pollute the namespace; copying the whole database per version was
    rejected in review.
  - The merged scenario itself keeps its macro rows as the record of what it changed
    (`scenario_diff_macros('<merged>')`); calling through it pins only those definitions.
- Rollback: diff the frozen snapshot against the base (`scenario_diff_macros('main', '<snapshot>')`,
  `scenario_diff('main', '<snapshot>', '<table>')`), then replay its definition in a new
  scenario (`CREATE OR REPLACE MACRO ...` from `new_definition`) and merge that.

## Branching, drop, enumeration

- `scenario_create(from_scenario := p)` copies the parent's macro rows (definition and origin),
  as it copies deltas and pre-images.
- `scenario_drop` deletes the scenario's macro rows.
- `duckdb_functions()` (and with it `SHOW FUNCTIONS`-style introspection) lists the scenario's
  resolved macros under the scenario's database name.
- Within one transaction a macro write bumps a per-connection generation that is folded into the
  scenario catalog's version, so a statement prepared before `CREATE OR REPLACE MACRO` rebinds.

## What stays rejected

`CREATE TABLE/VIEW/INDEX/SEQUENCE/TYPE/SCHEMA`, every `ALTER` (including `COMMENT ON MACRO`), `DROP`
of anything but a macro, and macro DDL in scenarios over another catalog (DuckLake). `CREATE TEMP
MACRO` never reaches the scenario (temporary macros live in the `temp` catalog).

## Risks

- **`USE <scenario>` now resolves function names through the scenario.** Every unqualified
  function name probes the overlay (cached per transaction) and the base schema first. Built-ins
  are unaffected (the base has no entries for them).
- **Rewriting bodies.** A table name that is both a CTE name and a scenario table, inside the same
  macro, is left alone (CTE wins, as in core). A body that relies on dynamic scoping (reading the
  *caller's* table of the same name) now reads the scenario's when resolved through the scenario.
- **Write attribution.** Demoting the `CREATE`/`DROP` registration only applies to statements
  whose modified database is a scenario catalog; the schema still rejects every non-macro DDL.
- **Stored SQL across DuckDB versions.** A definition that no longer parses on a later DuckDB
  version would fail at lookup, diff and merge with the parser's error. Canonical comparison
  re-renders both sides, so reformatting alone is not a change.
- **Merge into a base whose macro was dropped and recreated with another kind** (scalar vs table)
  is two different overlay keys; the preview lists both.
