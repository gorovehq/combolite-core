# 44. Facade link-type authoring: return the assigned id

- **Status:** Proposed (human review)
- **Date:** 2026-12-30
- **Fixes:** db-combolite#194 (unblocks combolite-selfdoc S2.2b, selfdoc ADR-0005)

## Context

The public facade (`cdb_conn_*`, ADR-0011/0039) is the authoring lane for a
consumer that cannot include `src/`. The two typed-create shapes with no CMBQL
grammar — `cdb_conn_create_table`, `cdb_conn_create_vector` — each return the
engine-assigned store id via an out-param, so a consumer can use the new object
immediately.

Authoring a `$links` edge needs a **numeric link-type id**: the CMBQL form is
`LINK <type_id> FROM <store>:<entry> TO <store>:<entry>`. A consumer can *define*
a type (`cdb_conn_exec("CREATE LINK TYPE \"n\" CARDINALITY N:M;")`) but cannot
recover its assigned id: `cdb_conn_exec` returns only a `cdb_status`;
`cdb_conn_query` cannot run a mutation; there is no link-type catalog pseudo-store
to scan; `LINK "n" FROM ...` (a type **name**) is refused — the operand is
numeric; and the id comes from an opaque shared counter, so it is not
predictable. So the facade could define a link type but never author an edge of
it. (Discovered dogfooding the self-documenting ADR store; the gap itself is
general — any graph-authoring consumer hits it. The core learns nothing about
ADRs; governance stays in the consumer.)

## Decision

Add two public facade functions, mirroring the existing typed-create fns:

- `cdb_conn_create_link_type(c, name, len, card, enforced, on_delete, uint64_t *type)`
  — defines a link type and writes its assigned id to `*type`. A thin wrapper
  over the white-box `cdb_link_define_type` (which already takes the db lock and
  commits the catalog write); the facade only validates args and maps the public
  mirror enums, adding no engine logic (the facade no-engine-logic gate).
- `cdb_conn_link_type_id(c, name, len, uint64_t *type)` — the idempotent
  companion: recover an existing type's id by name (so a consumer can create, and
  on `CDB_E_EXISTS` look up). A thin wrapper over `cdb_link_find_type`; read-only.

Plus two public mirror enums (`cdb_conn_link_cardinality`,
`cdb_conn_link_on_delete`) mapping 1:1 to the engine constants without exposing
them — the same pattern as `cdb_conn_vec_measure` / `cdb_conn_table_layout`.

Both validate fail-closed (NULL args, zero len, out-of-range card/on_delete/
enforced → `CDB_E_INVALID_ARG`), and leave `*type = 0` on any error (including
not-found). ABI MINOR bumped 3 → 4: new symbols and enums only, additive within
major 0; the runtime `cdb_abi_version()` and the version test derive from the
macros, so no consumer break.

## Alternatives rejected

- **A name-typed `LINK "n" FROM ...` operand.** Rejected: the type operand is
  numeric by design across the compiler/mutation path; overloading it to accept a
  name is a wider, riskier change than surfacing the id.
- **A link-type catalog pseudo-store** (`Scan("$link_types")`) for CMBQL read.
  Larger surface; deferred — the direct `cdb_conn_link_type_id` lookup covers the
  consumer need now.
- **Let consumers hardcode / compute the id** from construction order. Rejected
  (selfdoc ADR-0005): the shared counter is opaque and includes lazy allocations,
  so any id is brittle and a landmine for schema changes.

## Consequences

- Unblocks the `$links` edge-write in combolite-selfdoc S2.2b (a thin addition
  on the consumer side).
- No new write sequence: `cdb_conn_create_link_type` reuses `cdb_link_define_type`'s
  existing catalog commit (the same path `CREATE LINK TYPE` already uses and that
  was crash-swept when link types landed), so no new crash sweep — as with
  `cdb_conn_create_table` wrapping `cdb_table_create`.
- `combolite-studio/.../binding.py` gains the two fns if/when the studio lane
  exercises them (no struct change, so no mirror-struct ABI-sync impact).

## Verification

- `test_facade_exec::test_create_link_type` — create returns a nonzero id; the
  by-name lookup returns the **same** id; a missing name is `CDB_E_NOT_FOUND` and
  zeroes the out-param; a duplicate create is `CDB_E_EXISTS` (out-param left 0);
  an edge authored with the recovered id lands in `$links` (one row).
- `test_facade_exec::test_create_link_type_failclosed` — unknown cardinality /
  on-delete / `enforced != {0,1}` / NULL name → `CDB_E_INVALID_ARG`, out-param 0;
  NULL out-param → `CDB_E_INVALID_ARG`.
- Red→green: under `CDB_FACADE_EXEC_CHAOS` the `LINK` mutation (via exec) is
  skipped, so the `$links` scan finds 0 rows instead of 1 → the binary fails →
  the `test_facade_exec_chaos` WILL_FAIL variant passes, proving the edge write
  is really exercised.
- ASan+UBSan (`core-cpu-debug`) green across the suite.
