# 47. Time-series authoring through the facade: create store, create series, append

- **Status:** Proposed (human review)
- **Date:** 2026-12-31
- **Fixes:** db-combolite#202 (partial — the write side; unblocks combolite-selfdoc S4b authoring, selfdoc ADR-0008)
- **Follows:** #194 / ADR-0044, #196 / ADR-0045, #199 / ADR-0046 (the facade-reachability pattern)

## Context

combolite-selfdoc exercises the time-series model (decision cadence) through the public
facade only (selfdoc ADR-0003). Surveying that lane for #202 found the whole TS write
path unreachable, from three separate defects — each caught at a different depth:

1. **No usable TS store.** CMBQL `CREATE STORE … MODEL timeseries` routes to the generic
   `cdb_db_create_store`, which tags a store with the model but does not run the
   TS-specific initialization that `cdb_ts_create` (→ `ts_create_in`) does. The result is
   not a usable time-series store — exactly as vector and table stores need their own
   `cdb_conn_create_vector` / `cdb_conn_create_table`, not the generic create.
2. **No series schema.** A TS series is created by `cdb_ts_series` only when given a
   `cdb_ts_def` field schema (names/types); with `def = NULL` it is lookup-only. Every
   CMBQL `CREATE SERIES` / `series()` / `create_series()` passes `def = NULL`, so a new
   series can never be created — it fails `CDB_E_CORRUPT`. CMBQL has no grammar to express
   a field schema.
3. **Append encoding wrong.** `cdb_ts_append` requires the point's `values` to decode as a
   `CDB_TYPE_OBJECT` keyed by field id. The CMBQL `APPEND … VALUE x` exec wrote a **bare**
   scalar (no `begin_object` / field tag), so a runtime append failed `CDB_E_INVALID_ARG`.
   This path was only ever `assert_compiles`-tested, never executed.

A facade-only consumer could therefore create neither a TS store nor a series, nor append
a point. (The read of **points** — windowed cadence buckets — is a separate, larger
surface; see Consequences.)

## Decisions

- **Add `cdb_conn_create_ts_store(name, late_mode, lateness, *store)`** (public header
  `include/combolite/cdb_db.h`, impl `src/cdb_db_facade.c`), a thin wrapper over
  `cdb_ts_create`. It is the TS store authoring shape, as `cdb_conn_create_vector` /
  `cdb_conn_create_table` are for their models. `late_mode` is a public mirror enum
  `cdb_conn_ts_late_mode` (ACCEPT/WITHIN/REJECT/HOLD) mapping 1:1 to the engine's
  `CDB_TS_LATE_*`, kept in step by a compile-time assertion. Commits immediately; rejected
  inside a transaction; fail-closed on NULL/zero-length/unknown-late-mode.
- **Add `cdb_conn_create_ts_series(store, name, cfg, *series)`** with public mirror structs
  `cdb_conn_ts_field` (`{id, type}`) and `cdb_conn_ts_config` (`precision`, `window`,
  `change_of_value`, `nfields`, `fields[CDB_CONN_TS_MAX_FIELDS]`). It resolves the store by
  name (`cdb_db_find_store`), builds a `cdb_ts_def`, and calls `cdb_ts_series` with that
  schema inside its own transaction. The whole run is held under `cdb_db_lock` (the
  re-entrant lock makes `cdb_ts_series`'s own take a no-op) so begin+series+commit is atomic
  against other sessions. Idempotent: an existing series name returns its id. Fail-closed on
  NULL/zero-length args, `nfields` 0 or over `CDB_CONN_TS_MAX_FIELDS`, bad precision, or an
  unknown store. `CDB_CONN_TS_MAX_FIELDS` mirrors `CDB_TS_MAX_FIELDS` (compile-time assert).
- **Fix the CMBQL `APPEND` encoding** (`src/cdb_proc.c`, `CDB_MUT_TS_APPEND`): wrap a bare
  scalar `VALUE` as a one-field object — `begin_object` → `field(1)` → value → `end_object`
  — so `cdb_ts_append` sees a field-keyed object. A bare scalar `VALUE` is the single-field
  convention (field id 1); a multi-field point is passed pre-encoded as a STRING/BINARY
  object (the existing branch), unchanged. No grammar/ABI change.

## Consequences

- A facade-only consumer can now author time series end to end on the write side: create a
  TS store, create a series with a field schema, append points, and enumerate the store's
  series via `Scan` (`$entry_id` = series id). Red→green `test_facade_exec::test_create_ts_series`
  (+ `_failclosed`) under `CDB_FACADE_EXEC_CHAOS`; the pre-fix path failed `CDB_E_CORRUPT`
  then `CDB_E_INVALID_ARG`.
- **Not yet reachable: reading points back** (the cadence buckets). `Scan` over a TS store
  enumerates *series*, not points; the `window` operator buckets its input rows, not series
  points; `cdb_ts_range` (the point read) is called only by metrics and downsample, never by
  the query engine. So selfdoc S4b cadence (count points per time bucket) still needs a
  facade points-read surface — tracked as the #202 follow-up. `DOWNSAMPLE`'s per-field
  aggregate is likewise unselectable from CMBQL (a related gap). This ADR delivers the write
  half; the read half is the next slice.
- The APPEND fix is scoped to the single-field `VALUE` convention (field id 1). Multi-field
  series via a one-`VALUE` statement remain out of reach from that grammar; they are authored
  with a pre-encoded object. No existing behavior regressed (the bare-scalar path never
  executed successfully before).
