> **Architecture (Stream 2)** · [Docs Hub](../README.md) · [User Guides (Stream 1)](../guide/01-getting-started.md) · [API Reference](../API_REFERENCE.md)

# Storage Layout, Lazy Deltas & Merge-on-Read Scan

> **See in practice:** [02 Choosing Your Mode](../guide/02-choosing-your-mode.md) · [API Reference: Internal Layout](../API_REFERENCE.md#internal-layout) · Tests: `attach_lazy_delta.test`, `attach_scan_suppression.test`, `attach_delta_key_probe.test`, `scenario_keyless_upgrade.test`

---

## Internal Schema Layout (`__anofox_scenario`)

All scenario state lives inside the host `.duckdb` file for single-file portability:

```text
__anofox_scenario.registry         (scenario_id BIGINT PK, name VARCHAR UNIQUE NOT NULL,
                                    mode VARCHAR NOT NULL, frozen BOOLEAN NOT NULL,
                                    parent_id BIGINT, base_snapshot_id BIGINT,
                                    created_at TIMESTAMP NOT NULL, merged_at TIMESTAMP,
                                    description VARCHAR, base_catalog VARCHAR)
__anofox_scenario.registry_seq     id sequence
__anofox_scenario.scenario_tables  (scenario_id BIGINT, table_name VARCHAR,
                                    key_columns VARCHAR[], PK (scenario_id, table_name))
__anofox_scenario.scenario_macros  (scenario_id, schema_name, macro_name, macro_kind,
                                    definition, origin, changed_at)
__anofox_scenario.s<id>_delta_<t>  created on first write: (_op 'I'|'U'|'D', _ts, <base cols>)
                                    keyed: PK = base PK or declared key_columns
                                    keyless: no PK, trailing _count BIGINT NOT NULL
__anofox_scenario.s<id>_pre_<t>    pre-images (#53): <base cols>, PK = delta key
__anofox_scenario.s<id>_mat_<t>    materialized base copies (FOREIGN KEYs stripped)
```

- `base_catalog` (column 10, `REG_COL_BASE_CATALOG = 9` in `scenario_registry.cpp`) persists
  `base := '<catalog>'` / `OVER <catalog>`. `base_snapshot_id` is currently unused (`NULL`);
  DuckLake pinning uses `created_at`.
- **Logical table names (`ScenarioDelta::EncodeLogicalName` / `SplitLogicalName`):** bare for
  `main`, `<schema>.<table>` otherwise. Any part containing `.` or starting with `"` is
  double-quoted with inner quotes doubled (`"a.b"` = `main` table `a.b`, `a.b` = table `b` in
  schema `a`).

---

## Lazy Deltas & Row Identity (#34)

`scenario_create` in delta mode writes only one registry row (plus `scenario_tables` rows for
declared keys) — zero delta tables are created until a table's **first non-empty write**
(`GetOrCreateWriteDelta`).

- **Identity resolution precedence** on first write:
  1. `__anofox_scenario.scenario_tables` row (`WITH KEYS` / `key_columns :=`)
  2. Base table `PRIMARY KEY`
  3. Keyless bag changelog
- Once created, the **delta's physical shape is authoritative** even if a concurrent
  `scenario_refresh` raced the first write.
- Concurrent first writes to the same table collide on `CREATE TABLE s<id>_delta_<t>`; the
  loser receives a retryable `TransactionException`.
- Readers treat a missing delta as an empty changelog everywhere (`ScenarioScan`,
  `scenario_diff`, `scenario_diff_summary`, `scenario_merge_preview`, `scenario_merge`,
  branching, `scenario_drop`, `scenario_migrate`).

---

## Merge-on-Read Scan (`src/catalog/scenario_scan.cpp`)

```mermaid
flowchart TD
    Q["Scan s.<table>\n(with pushed filters)"] --> HD{"Delta table\nexists?"}
    HD -- "No" --> BP["Pass-through Base Scan\n(parallel columnar)"]
    HD -- "Yes" --> KL{"Keyed or\nKeyless bag?"}

    KL -- "Keyed" --> PL{"Filters pin all key cols\nto <= STANDARD_VECTOR_SIZE\n(2048 default)?"}
    PL -- "Yes (point lookup)" --> ART1["ScenarioDeltaIndexProbe\n(ART lookup + FetchRow)\nO(log delta)"]
    PL -- "No" --> DS["Scan Delta\nEmit 'I'/'U' rows,\ninsert 'U'/'D' hashes into KeyHashSet"]
    ART1 --> BS["Parallel Base Scan"]
    DS --> LIM{"> suppression_hash_limit\n(default 4,194,304)?"}
    LIM -- "No" --> BS["Parallel Base Scan\n(KeyHashSet check; ART probe confirms\nhash hits under lock / read handle)"]
    LIM -- "Yes" --> BS2["Base Scan\n(serialized per-row ART probe)"]

    KL -- "Keyless" --> BD["Build per-value suppression budget\nEmit delta 'I' rows (_count copies)"]
    BD --> PF{"Budget\nnon-empty?"}
    PF -- "Yes" --> K1["Hold back rowid filters\n(eval post-suppression)"]
    PF -- "No" --> K2["Push rowid filters\nto base scan"]
```

### Snapshot Visibility of `ScenarioDeltaIndexProbe` (#39)

Because every delta update deletes the old row and appends a replacement, older transactions
must still find their snapshot's version of a key. Under `IndexEntry::lock` (on 2.0 via
`GetReadHandle<ART>()` / `FindDelta` through `scenario_compat::WithART`), the probe runs
read-only `ARTOperator` lookups across:
1. the main PK ART,
2. `deleted_rows_in_use`,
3. `added_data_during_checkpoint`, and
4. the transaction's own `append_indexes` (whose hits supersede committed ones),

keeping the row id accepted by `DataTable::CanFetch`.

---

## Keyless Tables (Bag Changelog)

- **Structural detection (`ScenarioDelta::CountColumnIndex`):** a delta with no PK whose last
  column is `BIGINT NOT NULL`. Deltas never mirror base `NOT NULL` constraints, so no payload
  column can collide. Column name is `_count` (or `__count`, adding underscores until free).
- **Virtual identity columns:** `__scenario_origin`, one `__scenario_key_<k>` per column, and
  per-scan unique **`__scenario_rowno`** (delta rows `0..n-1`, base chunks via atomic counter).
- **Post-suppression `rowid` filtering:** when the suppression budget is non-empty, keyless
  `rowid` filters (including dynamic join filters) are held back from storage and evaluated
  after suppression so they cannot alter which duplicate copy consumes the budget.
- **Pre-v0.4.1 legacy upgrade (`TryUpgradeLegacyKeylessDeltas`):** runs at `ATTACH` only when
  writable, not `READ_ONLY`, not inside an explicit txn that doesn't already write the host,
  and no older active txn exists (`LowestActiveStart()`). Until upgraded, readers treat legacy
  rows as implicit `_count = 1`; keyless `UPDATE`/`DELETE` asks to re-`ATTACH`.

---

## Isolation Tiers

| Tier | `BaseSource` | Scan Target |
|---|---|---|
| `overlay` (`delta`, default) | `mat_base_scenario_id = -1`, `base_catalog = ""` | Live host tables |
| `materialized` | Nearest materialized ancestor id (`self` or parent) | `__anofox_scenario.s<mat>_mat_<t>` |
| `snapshot` (DuckLake) | `base_is_versioned = true` | `<lake>.<s>.<t> AT (TIMESTAMP => created_at)` |
