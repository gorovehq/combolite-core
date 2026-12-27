# 39. Facade authoring surface (F2): writes & DDL through the public facade

- **Status:** Proposed (human review)
- **Date:** 2026-12-27
- **Builds on:** ADR-0016 (public facade intent), ADR-0017 (F0 open/tx + opaque
  boundary), ADR-0018 (F1 CMBQL read query). Unblocks the first external consumer,
  gorovehq/combolite-selfdoc (its ADR-0003 facade-only access).

## Context

The public facade `include/combolite/cdb_db.h` has F0 (environment, open/close,
transaction bracketing) and F1 (CMBQL **read** query: `cdb_conn_query` +
streaming iteration). An external consumer can open a database and read it through
the opaque, versioned ABI — but it **cannot write or create** through the facade:

- The F1 query path compiles via `cdb_compile_query` (read query → CMBQ wire).
  **Writes and DDL compile via a separate path** — `cdb_compile_proc` → CMBP
  bytecode, run by the proc VM (`cdb_proc_vm_init` / `cdb_proc_exec`) — which the
  facade does not expose. So `INSERT`/`UPDATE`/`DELETE`/`LINK`/`APPEND` and
  `CREATE STORE`/`SERIES`/`ENCLAVE KEY`/`LINK TYPE`/`GRANT` are all unreachable.
- **Typed tables have no CMBQL grammar.** `CREATE STORE … MODEL table` makes a
  *schemaless* store; a table with typed columns, a primary key and indexes is
  created only by the C-API `cdb_table_create(cdb_table_def)`. The same holds for a
  vector collection's fixed config (`cdb_vec_create(cdb_vec_config)`).

combolite-selfdoc is a **consumer, not an embedded project**, and its owner
directive is that all authoring go through the public facade, never white-box
`src/`. It must create its six-model schema (relational spine, document bodies,
`$links` graph, vectors, time-series, enclave) and write to it through the facade.
F2 is the smallest surface that makes that possible.

## Decision

Add an **authoring surface** to the facade, additive within major 0 (ABI MINOR
2 → 3; every F0/F1 symbol, signature and struct byte-for-byte unchanged). Three
new public entry points, all over the same opaque, fail-closed, bounded boundary:

1. **`cdb_conn_exec(c, cmbql, len, params, n_params, err)`** — runs a CMBQL
   statement that writes or does DDL, by compiling it with `cdb_compile_proc`
   against the connection's catalog into a facade-owned CMBP bytecode buffer and
   executing it on a facade-owned, heap-allocated proc VM bound to the connection's
   own `cdb_db`. This routes all proc-context CMBQL **as text**:
   `INSERT`/`UPDATE`/`DELETE`/`LINK`/`UNLINK`/`APPEND` and `CREATE STORE`/`SERIES`/
   `ENCLAVE KEY`/`LINK TYPE`/`GRANT`. It is **status-only**: it does not return rows
   or a result value — to read a generated id or a written row, issue a subsequent
   `cdb_conn_query` (keeps the single-shot path simple and avoids exposing a value
   whose bytes live in the transient VM). Parameters are bound as **typed**
   `cdb_value`s (never interpolated into text), encoded little-endian to match the
   VM's working order (the codebase convention — the production trigger runner and
   every proc caller use `CDB_ORDER_LITTLE`; on-disk byte order is handled at the
   pager, not the VM). Multi-statement atomicity is the caller's, via the existing
   F0 `cdb_conn_tx_begin`/`commit`; otherwise each data mutation autocommits and
   DDL commits immediately (so DDL via exec must not be wrapped in a caller tx).

2. **`cdb_conn_create_table(c, name, len, def, store)`** and
   **`cdb_conn_create_vector(c, name, len, cfg, id)`** — the two typed shapes that
   have no CMBQL grammar. They take **public mirror structs** (`cdb_conn_table_def`
   + `cdb_conn_column`, `cdb_conn_vec_config`, with public `cdb_conn_table_layout`,
   `cdb_conn_vec_measure` and `cdb_conn_model` enums) whose fields are all public or
   primitive (`cdb_value_type`, `cdb_vector_elem` are already public). The facade
   maps each to the internal `cdb_table_def`/`cdb_vec_config` and calls
   `cdb_table_create`/`cdb_vec_create`. The internal layout is **never** exposed
   (ADR-0017), so it stays free to evolve; the mirror is the ABI contract. These
   commit immediately and must not be called inside a transaction (the engine
   enforces). Secondary-index and enclave-scoped create are a near-term follow-up
   (`cdb_conn_create_index`, `…_in_enclave`), not F2.

### Security & bounds (fail-closed, ADR-0017/0018 discipline)

`cdb_conn_exec` is an untrusted-input boundary identical in spirit to F1: CMBQL text
is **compiled, never string-built**, so a malformed statement returns a typed,
positional error and never executes; the text length is bounded
(`CDB_FACADE_MAX_EXEC_TEXT`, a DoS control); the proc VM runs under a bounded
**instruction budget** (`CDB_FACADE_PROC_BUDGET`); parameters are bounded
(`CDB_FACADE_MAX_PARAMS`) and typed; the bytecode buffer is bounded and the compile
fails closed if it overflows; on **any** error every byte the facade allocated is
freed and the typed status is returned (owner-bound, no partial effect escapes).
`cdb_conn_create_table` bounds its column count (`CDB_FACADE_MAX_COLUMNS`).

### Gates (strengthened, not weakened — mirrors the F1 move)

The two deterministic facade gates are amended and remain fail-closed, mirrored
in-process by `tests/test_facade_opaque.c`:

- `tools/check_no_engine_logic.sh`: the authoring primitives (`cdb_compile_proc`,
  `cdb_proc_vm_init`, `cdb_proc_exec`, `cdb_table_create`, `cdb_vec_create`) move
  from blanket-forbidden to an explicit **allow-list** and the positive
  required-presence list; every real engine operation stays forbidden — the bundled
  query entry, the evaluators, `cdb_db_create_store` (CREATE STORE goes through the
  compiled proc, not a direct call), `cdb_table_insert` (DML goes through the proc),
  and all enclave/blob/crdt/reconcile/trigger surface.
- `tools/check_opaque_boundary.sh`: the internal authoring types
  (`cdb_table_def`, `cdb_table_column`, `cdb_vec_config`, `cdb_proc_vm`,
  `cdb_proc_exec`, `cdb_compile_proc`) are added to the public-header blocklist, so
  the header can never name the internal shapes its public mirrors stand in for.

A `test_facade_exec` adversarial suite (round-trip write-then-read, typed-create,
malformed/oversize/null fail-closed, create-in-tx rejection) plus a `WILL_FAIL`
chaos variant (`CDB_FACADE_EXEC_CHAOS` skips the write so the read-back assert goes
red) proves the surface, under ASan+UBSan.

## Consequences

- combolite-selfdoc (and any external consumer) can author + query every model
  through the public facade alone — which also makes selfdoc a standing functional
  test that the public facade is *sufficient*, not just the white-box API.
- Two authoring mechanisms coexist (CMBQL text for most; two typed-create C calls
  for the no-grammar shapes). This is the **Approach A** of
  combolite-selfdoc/docs/dev/facade-create-analysis.md.
- ABI consumers pinning 0.2 keep working unchanged; 0.3 adds only new symbols.

## Alternatives

- **B — full CMBQL typed DDL grammar** (`CREATE TABLE (col type, …) INDEX …`,
  `CREATE VECTOR …`) via the strict-parser epic (combolite-core#10): the purest
  "all authoring is one CMBQL text lane", no public C mirror structs. **Chosen as
  the end goal**, not now — it is the largest, highest-blast-radius engine change
  (untrusted text → schema mutation) and contends with #10. Migrate the typed-create
  C calls into text grammar when #10 matures.
- **C — white-box bootstrap for creation, facade for data only**: smallest, but a
  consumer touching white-box `src/` even once concedes the facade-only directive.
  Rejected.

## Tenets

- **Efficiency:** the facade (heap-backed consumer layer, ADR-0011/0016) heap-
  allocates the transient proc VM per `exec` and frees it; the embeddable no-heap
  core is untouched. Column/param/text/budget all bounded.
- **Speed:** thin pass-throughs; no new engine path; compile-then-run, no
  interpretation of text in the facade.
- **Security:** merge-blocking fail-closed gates (amended, mirrored, chaos-proven);
  compiled-not-string-built writes; bounded untrusted input; typed parameters.
