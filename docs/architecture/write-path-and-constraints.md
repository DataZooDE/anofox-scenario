> **Architecture (Stream 2)** · [Docs Hub](../README.md) · [User Guides (Stream 1)](../guide/01-getting-started.md) · [API Reference](../API_REFERENCE.md)

# Write Path, Op-Transitions & Constraints

> **See in practice:** [04 Safe Changes & Merge](../guide/04-safe-changes-and-merge.md) · Tests: `attach_write.test`, `attach_constraints.test`, `attach_keyless_unique.test`, `attach_double_touch.test`, `attach_keyless_merge.test`

---

## Write & Attribution Pipeline

```mermaid
sequenceDiagram
    participant SQL as User DML / MERGE / Macro DDL
    participant OFP as OnFinalizePrepare (ScenarioClientState)
    participant Sink as Scenario DML Sink (Insert / Update / Delete)
    participant Cat as ScenarioCatalog (write_lock / sink_lock)
    participant Delta as __anofox_scenario (delta + pre-image)

    SQL->>OFP: Prepare / Plan
    OFP->>OFP: 1. ScenarioInternalGuard::Check (#55)
    OFP->>OFP: 2. ScenarioBaseSchemaChange::WrapPlan (#62)
    OFP->>OFP: 3. 2.0: demote scenario catalog to read
    SQL->>Sink: GetGlobalSinkState
    Sink->>Cat: BeginWrite (under write_lock)
    Cat-->>Cat: ThrowIfNotWritable (RO txn / RO attach / RO host / frozen)
    Cat-->>Cat: MarkHostWrite -> ModifyDatabase(host)
    Sink->>Cat: GetOrCreateWriteDelta (on first non-empty chunk)
    Cat->>Delta: Lazy CREATE s<id>_delta_<t> [+ s<id>_pre_<t>]
    loop Each chunk (under sink_lock)
        Sink->>Delta: ScenarioDeltaKeyMap ART lookup + op-transition
        Sink->>Delta: 3-way UNIQUE probe + double-touch check
        Sink->>Delta: Capture pre-image (first U/D of base row)
    end
```

---

## Op-Transition Matrix

Each keyed write collapses directly to net effect so delta size stays proportional to *rows
touched* rather than *statements executed*:

| Existing delta row | New operation | Resulting delta row |
|---|---|---|
| *(none)* | `INSERT` | `I` |
| *(none)* | `UPDATE` | `U` (pre-image captured) |
| *(none)* | `DELETE` | `D` (pre-image captured) |
| `I` | `UPDATE` | `I` (new values) |
| `I` | `DELETE` | Row removed from delta |
| `U` | `UPDATE` | `U` (values replaced; original pre-image kept) |
| `U` | `DELETE` | `D` (original pre-image kept) |
| `D` | `INSERT` | `U` (resurrected modification; original pre-image kept) |

`ScenarioDeltaKeyMap` (`src/catalog/scenario_insert.cpp`) resolves only the keys referenced by
the current chunk through the delta's PK ART (committed index + transaction's own appends),
caching each key once per statement for start-of-statement snapshot semantics and O(rows touched)
cost even inside large delta tables (#36).

---

## 3-Way `UNIQUE` Enforcement (`src/catalog/scenario_unique.cpp`)

The merged relation is `(delta I/U rows) ∪ (untouched base rows)`:

- **Keyed tables:**
  1. Scenario vs. scenario: delta's mirrored `UNIQUE` indexes (`D` tombstones store NULL
     payloads and never collide).
  2. Base vs. base: untouched base indexes.
  3. Scenario vs. base: `ScenarioBaseUniqueProbe` probes base ART indexes. Only on a fast
     unmasked hit does it lazily construct a delete mask for rows the scenario replaced (`U`/`D`,
     including unflushed rows in the current statement) so freed unique values can be reused
     within the same statement.
- **Keyless tables (`ProbeKeyless`):** bag deltas cannot carry mirrored `UNIQUE` indexes
  because `D` rows hold full payloads. Uniqueness is counted directly on the merged relation:
  `base_has(v) + Σ_I _count − Σ_D _count`.

---

## Double-Touch Tracking & DuckDB 2.0 Concurrency

- **`ScenarioTouchedRows`:** tracks modified keys (serialized key on keyed tables; two growable
  bitmaps `touched`/`deleted` on keyless tables). Repeated deletes of the same row are skipped
  once (matching core). Any other repeat (two updates, or update + delete in `MERGE`) throws
  `modified the same row twice`.
- **Shared across `MERGE` actions:** `PlanMergeInto` passes one `ScenarioTouchedRows` to every
  `WHEN` action sink.
- **DuckDB 2.0 `sink_lock`:** DuckDB 2.0 runs `MERGE` actions as concurrent pipelines fed by
  broadcast exchanges. Every scenario DML sink executes `Sink` under per-connection
  `ScenarioClientState::sink_lock` so transaction-local delta storage and double-touch state
  stay race-free.
- **`PlanDelete` row-id positions:** user `WHERE` clauses may reference virtual columns;
  `Binder::BindRowIdColumns` reuses already-projected slots, so `PlanDelete` records each
  row-id column's individual position from `LogicalDelete::expressions`.

---

## DML Boundaries & Foreign-Base Limits

- **`INSERT` without a source** (`INSERT INTO t DEFAULT VALUES`) fails with
  `INSERT without a source is not supported for scenario tables`
  (`src/catalog/scenario_insert.cpp`).
- **Keyed `DELETE ... RETURNING` on non-DuckDB bases (e.g., DuckLake)** fails with
  `DELETE ... RETURNING on scenarios over non-DuckDB bases` (`src/catalog/scenario_update_delete.cpp`). Keyless DuckLake
  `DELETE ... RETURNING` works because whole-row identity travels in the scan.
- **`MERGE INTO ... RETURNING` on any non-DuckDB base** fails with
  `RETURNING on MERGE INTO scenarios over non-DuckDB bases`
  (`src/catalog/scenario_merge_into.cpp`).
