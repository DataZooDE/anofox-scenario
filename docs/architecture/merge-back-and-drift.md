> **Architecture (Stream 2)** · [Docs Hub](../README.md) · [User Guides (Stream 1)](../guide/01-getting-started.md) · [API Reference](../API_REFERENCE.md)

# Merge-Back, Pre-Images & 3-Way Drift Detection

> **See in practice:** [04 Safe Changes & Merge](../guide/04-safe-changes-and-merge.md) · Tests: `scenario_delta_drift.test`, `scenario_merge_keyless_drift.test`, `scenario_delta_keyless_drift.test`, `scenario_merge_fk_order.test`, `scenario_merge_empty.test`, `scenario_ducklake_merge_hardening.test`

---

## Pre-Images & 3-Way Drift (#53)

For every keyed table in a non-materialized scenario over the host, `GetOrCreateWriteDelta`
also creates `__anofox_scenario.s<id>_pre_<table>` (same base columns, PK = delta key). On a
scenario's **first** `UPDATE` or `DELETE` of a base row, the row is copied into `s<id>_pre_<table>`
before modification. Subsequent touches of the same key keep the original pre-image.

During `scenario_merge_preview` and `scenario_merge`, conflicts combine:
- **Overlay conflicts:** `I` whose key now exists in base; `U` whose key vanished from base.
- **3-way drift conflicts:** base row for a key the scenario updated/deleted differs from its
  reference — creation copy (`materialized`), pinned snapshot (`DuckLake`), or pre-image
  (`delta` keyed tables).
- **Keyless drift:** snapshot scenarios compare copy counts per distinct row; delta scenarios
  flag a `delete` whenever the base holds fewer copies than the scenario deletes.
- **Macro conflicts:** base definition differs from `origin` and from the scenario's
  definition (`ScenarioMacros::PlanMerge`).

---

## Merge Execution & DuckLake Two-Commit Tag Protocol

```mermaid
flowchart TD
    START["scenario_merge(s, on_conflict, snapshot, snapshot_schema)"] --> RO["ThrowIfHostReadOnly\nValidate snapshot options"]
    RO --> PLAN["Compute merge plan\n(CheckMergeShapes / widen narrow deltas #62)"]
    PLAN --> EMPTY{"Merge plan empty\n(rows & macros)?"}
    EMPTY -- "Yes" --> SNAP{"snapshot +\nsnapshot_schema?"}
    SNAP -- "Yes" --> CS["CreateFrozenSnapshot\nreturn 0|0|0|0 (s stays open)"]
    SNAP -- "No (with snapshot)" --> ERR1["Throw: snapshot given but\nscenario changed nothing"]
    SNAP -- "No" --> NOOP["No-op: return 0|0|0|0\n(s stays open)"]

    EMPTY -- "No" --> BASE{"Host or DuckLake\nbase?"}
    BASE -- "Host (caller txn)" --> FK["Topo-sort tables referenced-first\n(FK parents before children #54)"]
    FK --> APPLY["Apply rows (in-place update when\nkey & indexed cols unchanged;\nelse delete mask + append)\n+ Apply macros"]
    APPLY --> OPT["Optional: CreateFrozenSnapshot\n+ MarkMerged (frozen, merged_at, empty delta & pre)"]

    BASE -- "DuckLake (autocommit)" --> TAG["Check commit_extra_info tag\nfor previous lake apply"]
    TAG -- "Already committed" --> BOOK["Skip lake apply;\nfinish host MarkMerged"]
    TAG -- "Not yet committed" --> LAKE["Apply on lake in single lake txn\nwith commit_extra_info tag"]
    LAKE --> BOOK
```

### Key Details

- **FK ordering & in-place updates (#54):** tables are applied referenced-first so new parent
  rows exist before children referencing them. Updates that keep the key and every indexed
  column run in place so referencing child rows remain valid. Deleting a referenced parent and
  its children in the same transaction hits DuckDB's own FK limitation (merge children first).
- **Deleted-row unique mask:** merge-back registers every deleted base row in the
  transaction's delete indexes before appending new rows so swapped/reused `UNIQUE` values
  succeed cleanly.
- **Empty merge edge case:** without `snapshot`, an empty plan returns `0, 0, 0, 0` and leaves
  the scenario open. With `snapshot` + `snapshot_schema` (host base), the snapshot is still
  created and frozen while returning `0, 0, 0, 0` and leaving `s` open.
- **DuckLake idempotency:** because DuckDB has no cross-catalog 2PC, DuckLake merges require
  autocommit. Tagging the lake commit with `commit_extra_info` ensures that if host bookkeeping
  fails afterwards, re-running `scenario_merge` completes bookkeeping without double-applying
  (refused if the scenario was written to in between).
