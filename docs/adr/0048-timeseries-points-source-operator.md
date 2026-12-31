# 48. TimeSeries points-source operator: reading time-series points through the facade

- **Status:** Proposed (human review)
- **Date:** 2026-12-31
- **Fixes:** db-combolite#206 (the read half of #202; unblocks combolite-selfdoc S4b cadence, selfdoc ADR-0008)
- **Follows:** #202 / ADR-0047 (the TS write half), #196 / ADR-0045 (traverse read op)

## Context

ADR-0047 made time-series **authoring** reachable through the facade (create store, create
series, append). Reading points back was still impossible for a facade-only consumer: `Scan`
over a TS store enumerates its **series** (one row per series), the `window` operator buckets
its **input rows**, and `cdb_ts_range` — the only point-read primitive — was called solely by
metrics and the downsample path, never by the query engine. So selfdoc S4b could ingest a
decision-cadence series but not query it.

## Decisions

- **Add a leaf query operator `TimeSeries(store: "s", series: N[, from: T0][, to: T1])`**
  (node tag `CDB_QUERY_NODE_TIMESERIES` = 0x10), a points source that streams one row per
  committed point of a single series, oldest first, with `from <= ts < to` (defaults: the full
  range). `store` and `series` are required; a missing one, or `to < from`, is a compile error
  (fail-closed). Modeled on the existing source operators (VectorSearch/Traverse/HybridRank)
  across the four layers: lexer keyword (`TIMESERIES`, already reserved), parser
  (`parse_timeseries_args`) + AST node, wire (`cdb_query_write_timeseries` + decode, with a
  range check on read), and exec.
- **Exec operator reads via `cdb_ts_range` in bounded batches** (`CDB_EXEC_TS_BATCH` = 64), its
  value buffer arena-allocated at build (no heap in core). Each emitted row carries the point's
  timestamp and the series id; the cursor continues on `cdb_ts_range`'s `*next` and stops
  fail-closed when the batch is empty, the continuation does not advance, or it reaches `to`
  (no spin on a stuck continuation).
- **Expose the point timestamp as `$timestamp`** (a computed column resolving to the row's
  `timestamp`, alongside `$entry_id`), so the source **composes**: `TimeSeries(...) |
  aggregate(n: count(*))` counts points in a `[from, to)` bucket **in-engine** (cadence),
  and `TimeSeries(...) | window(field: "$timestamp", ...)` buckets by time.

## Consequences

- A facade-only consumer can now read time-series points back through `cdb_conn_query`: raw
  points (`SELECT Field("$timestamp") FROM TimeSeries(store:, series:)`), range-bounded
  (`from`/`to`), and aggregated for cadence (count of points in a bucket), entirely in-engine.
  This closes the read half of #202; selfdoc S4b is unblocked.
- Red→green `test_facade_exec::test_facade_timeseries_points` (+ `_failclosed`) via
  `CDB_FACADE_EXEC_CHAOS`: with the APPENDs skipped the point read finds 0 rows (expected 5),
  proving the read path truly reflects the stored points.
- **Scope:** the source emits the timestamp (and series id); projecting a point's **field
  values** as columns is a later enhancement (as traverse's reached-node columns were #197) —
  cadence (counting points) needs only the timestamp. `DOWNSAMPLE` aggregate selection from
  CMBQL remains a separate gap; the read-side `window`/`aggregate` path covers cadence without
  it. Additive node tag + public writer; no wire-format break to existing nodes.
