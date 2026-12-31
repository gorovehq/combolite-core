# 46. VectorSearch near: accepts a bound parameter, so facade semantic search works

- **Status:** Proposed (human review)
- **Date:** 2026-12-30
- **Fixes:** db-combolite#199 (unblocks combolite-selfdoc S4a, selfdoc ADR-0008)
- **Follows:** #196 / ADR-0045 (the same facade-reachability pattern for traverse)

## Context

combolite-selfdoc runs semantic ADR search over the vector model through the public
facade (`cdb_conn_query`), the only read surface a facade-only consumer has (selfdoc
ADR-0003). The query embedding is produced at runtime (an embedding model), so it can
only reach the engine as a **bound parameter** — there is no inline vector-literal
grammar in CMBQL, and a literal would hit the 512-byte text cap anyway.

The facade **insert** lane already works: `cdb_conn_create_vector` + a `vec_insert
INTO VECTORS ("s", $0)` whose `$0` is a vector value wrapped as a BINARY param (the
proc reads it with `reg_get_str`, then decodes the vector). Only the **search** lane
was blocked:

`VectorSearch(Scan("s"), field: "$vector", near: $0, k: N)` compiled and bound fine,
but `cdb_query_next` returned `CDB_E_UNSUPPORTED` (-9). The `near` argument is
serialized with `serialize_expr`, so a bound `$0` becomes a param-ref expr; the
vector-search executor read `near` only via `exec_parse_near`, which is fail-closed to
a compile-time `CDB_QUERY_EXPR_LITERAL`:

```c
if (*p != CDB_QUERY_EXPR_LITERAL)
    return CDB_E_UNSUPPORTED;
```

A param-ref is not a literal, so a runtime query embedding could never drive a facade
search.

## Decisions

- **Resolve a bound-param `near` through the shared evaluator.** In `vec_search_build`
  (`src/cdb_exec.c`), keep the literal hot path (`near_wire[0] ==
  CDB_QUERY_EXPR_LITERAL` → `exec_parse_near`, unchanged, bounds-checked). Otherwise
  evaluate the near expr with `cdb_eval_expr_wire(&cur->eval_ctx, ...)`, which already
  reads the query's bound params (`ctx->params`), and take the resolved value's encoded
  bytes (`start`/`encoded_len`) as the query vector.
- **Fail closed.** The resolved value must be a `CDB_TYPE_VECTOR` with non-NULL,
  non-empty bytes, else `CDB_E_INVALID_ARG`. A non-vector bound `near` (e.g. a string)
  is rejected at exec, not coerced.
- **Typed, never interpolated.** The embedding stays a bound parameter copied into the
  query (`cdb_query_bind`), never spliced into query text — no CMBQL injection surface
  (std-owasp-proactive #5, std-cwe). The param bytes outlive the query per the bind
  contract; the literal path's CWE-125/787 bounds checks are untouched.

## Consequences

- Facade/consumer semantic search works with a runtime embedding: bind the query
  vector to `near: $0`. The literal path and all existing vector-search behavior are
  unchanged.
- Red→green gate: `test_facade_vecsearch_near_param` (test_facade_exec) inserts three
  vectors through the facade, binds the query embedding, and asserts the nearest hit;
  pre-fix it returned `-9` at `cdb_query_next`, post-fix it passes, and a non-vector
  bound `near` fails closed. Under `CDB_FACADE_EXEC_CHAOS` the inserts are skipped, the
  search finds 0 rows, and the WILL_FAIL twin passes — proving the writes run.
- The last of the facade-reachability gaps the selfdoc S4 survey (ADR-0008) predicted
  for the vector model; S4a's consumer slice (StubEmbedder, `adr_vectors` ingest,
  `semantic_search`) now unblocks.
