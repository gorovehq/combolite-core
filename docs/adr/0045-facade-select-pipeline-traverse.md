# 45. SELECT ... FROM consumes a trailing pipeline, so facade traverse executes

- **Status:** Proposed (human review)
- **Date:** 2026-12-30
- **Fixes:** db-combolite#196 (unblocks combolite-selfdoc S3c, selfdoc ADR-0007)
- **Follows:** #197 (relational-column projection over traverse output — enhancement)

## Context

combolite-selfdoc reads its `$links` ADR cross-reference graph back through the
public facade (`cdb_conn_query`), the only graph-read surface a facade-only
consumer has (selfdoc ADR-0003). The read path is the engine `traverse` operator:
`SELECT <cols> FROM Scan(store) | traverse(link:, dir:, min:, max:)`.

Through the facade that query did **not** execute the walk: it returned the child
`Scan`'s **seed** rows, and `$depth` was never populated (combolite-core#196). The
low-level wire/exec path works (`test_exec_traverse_live.c`), so the defect was in
the CMBQL-text parse of a `SELECT`.

**Root cause.** In `parse_query`, the `SELECT … FROM <source>` production parses the
source, JOINs, WHERE, SORT, projection and LIMIT, but **never called
`parse_pipeline`** — only the bare Flux branch (`parse_source` then
`parse_pipeline`) did. So a trailing `| traverse(…)` after a `SELECT … FROM` was
left unconsumed and silently dropped; the projection wrapped the `Scan`/filter
alone, and the query returned the seeds.

## Decisions

- **Consume a trailing pipeline in the SELECT production.** After the WHERE clause
  and before projection, `parse_query` now calls `cur = parse_pipeline(ctx, cur)`.
  `parse_pipeline` is a no-op when no `| stage` follows, so every plain `SELECT`
  query is unchanged; a `SELECT c FROM Scan(s) | traverse(…)` now nests as
  `project(traverse(filter(scan)))` and the walk runs. One-line, in the compiler;
  no exec, wire-format, or ABI change.
- **Reached rows expose `$entry_id` + `$depth`.** A traverse now streams each
  reached node with its identity and shortest-hop `$depth` (both populate — #196's
  "`$depth` unpopulated" is resolved). Projecting the reached node's *relational
  columns* (e.g. `SELECT number …`) is a separate enhancement (#197): `traverse_next`
  emits bare `(store, entry, $depth)` rows without loading the record, so a
  consumer reads the neighbour's `Field("$entry_id")` and maps it back (selfdoc S3c
  maps `$entry_id` → `(repo, number)` via the spine).
- **Red→green** `test_facade_exec::test_facade_traverse_readback`: entry 1 supersedes
  entry 2; a fwd one-hop traverse through `cdb_conn_query` reaches entry 2
  (`$entry_id == 2`) at `$depth == 1`. Before the fix it returned the seed (entry 1)
  / 0 reached. Under `CDB_FACADE_EXEC_CHAOS` the `LINK` mutation is skipped, so the
  traverse reaches nothing and the WILL_FAIL chaos variant passes — proving the edge
  and the walk are really exercised.

## Consequences

- Facade-only consumers can read a `$links` graph back (via `$entry_id` + `$depth`);
  selfdoc S3c is unblocked. The direct relational-column projection lands with #197.
- A `SELECT … FROM … | stage` now behaves like the Flux pipeline for every stage
  (filter/traverse/text/vector/…), not just the bare form — a small, consistent
  grammar widening, covered by the existing compile tests plus the new exec test.
