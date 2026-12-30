# 42. Typed document INSERT (POOL literal), positional-parameter binding, and large bodies

- **Status:** Proposed (human review)
- **Date:** 2026-12-29
- **Fixes:** combolite-core#188 (the facade could not read a document's body back —
  document fields were stored unnamed and unprojectable, and a positional `$N`
  parameter silently bound NULL into a mutation value).
- **Spec:** implements the already-specified grammar in `docs/spec/11-query.md` §11
  (`InsertStmt ::= 'INSERT' 'INTO' 'POOL' Ident DocLiteral`, where
  `DocLiteral ::= '{' ( NamedArg ( ',' NamedArg )* )? '}'`); no spec change. Complements
  the typed-table form (ADR-0040 / #166).

## Context

A document store authored through the facade could be created and inserted into, but its
contents could not be read back by field name. Three distinct defects compounded:

1. **No named-document insert.** The spec's `INSERT INTO POOL <store> { name: value, ... }`
   (§11 `DocLiteral`) was never implemented — the compiler rejected it as malformed. The
   only working document insert was the bare `INSERT INTO <store> (<value>)` form, which
   routes a non-encoded value through `ensure_doc_object`, wrapping it as `{field 1:
   <value>}` — field id 1, with **no dictionary name**. Projection resolves a name to a
   field-id via the pool's field dictionary (spec 14.6.3); an unnamed field is therefore
   unprojectable, so `Field("summary")` and every other name read NULL. The document's
   body was effectively write-only.

2. **Positional parameters bound NULL.** The VM pre-loads bound parameters into registers
   `0..n-1` by index (`vm->regs[i] = vm->params[i]`). But the compiler compiled a
   positional `$N` to a **named-variable** register allocated by first-encounter order
   (`proc_get_or_alloc_var("N")`), then a `MOVE` from it. Once a statement had already
   allocated temp registers, that fresh variable register sat **above** the param window
   and was never filled, so the value read back NULL. This hit the bare document insert,
   the typed-table `VALUES` form, and the new POOL form equally. Because the facade caps
   inline CMBQL literals at 512 bytes, an ADR body *must* ride a parameter — so this bug
   meant document bodies could not be stored correctly at all. (combolite-selfdoc's ingest
   had been silently storing NULL bodies; its test only counted rows.)

3. **No room for a large body.** The proc VM built an insert object in a fixed 8 KiB stack
   buffer (`PROC_BODY_BUF`), so even with the two fixes above a body over ~8 KiB would
   overflow the build buffer.

## Decision

Implement the spec's named document insert, bind positional parameters directly, and let a
large document body grow into query working memory.

- **Compiler** (`src/cdb_compiler.c`, INSERT handler): after `INTO`, `POOL` selects the new
  op. The store name is parsed, then the `DocLiteral` `{ ident : value , ... }`: each field
  name is emitted as a string constant, each value parsed into a register, producing
  `[store, name0, val0, name1, val1, ...]` — the same shape as the table form (ADR-0040),
  bounded at `CDB_PROC_MAX_INSERT_COLS`. An empty literal `{}` and a duplicate field name
  are rejected fail-closed at compile time (a document object cannot carry zero fields or
  two fields of one name).
- **CMBP op** `CDB_MUT_DOC_INSERT_NAMED` (`0x29`): a data mutation. It resolves each field
  name to a field-id via **`cdb_catalog_field_id`** (which registers a new name — a
  document pool is schemaless, unlike the table form's existing-only `cdb_table_column_id`),
  sorts by field-id (canonical encoding requires strictly increasing ids), builds the
  object, and calls `cdb_doc_insert`. Fields are then projectable by `Field("name")`.
- **Positional-parameter binding** (`src/cdb_compiler.c`, `proc_parse_val_to_reg`): a `$N`
  whose name is all digits now compiles to the existing-but-unused **`CDB_BC_LOAD_PARAM`**
  opcode, which loads `vm->params[N]` directly into the destination register regardless of
  register layout (NULL when `N >= n_params`). A named `$foo` keeps the named-variable path.
  This fixes positional parameters for every statement, not just the POOL form.
- **Growable object buffer** (`CDB_MUT_DOC_INSERT_NAMED`): the object is sized from the
  field values; if it exceeds `PROC_BODY_BUF` it grows into query working memory via the
  environment allocator, bounded by `cfg.query_mem` (spec 17). With no allocator (the mcu
  profile) or past the budget it fails closed with `CDB_E_OUT_OF_BUDGET` rather than
  truncating. The heap buffer is freed on every exit path. The embeddable floor is
  preserved: a document that fits the stack buffer needs no allocation.

The bare unnamed document insert is **left working** for back-compatibility (it is the
`ensure_doc_object` wrap path); consumers that need projectable fields use the POOL form.

### Consumer note (not a core change)

The largest document body is bounded by `cfg.doc_max`, which the facade derives from
`cdb_conn_config.max_record_bytes` (default 4 KiB, hard cap `CDB_FACADE_MAX_RECORD` = 1 MiB,
a DoS bound). A consumer that stores large bodies raises `max_record_bytes` at open; the
doc layer then keeps the body in overflow pages (spec 14.9). combolite-selfdoc's facade
and ingest are updated separately to set this and to author via the POOL form.

## Consequences

- Documents are authored with named, projectable fields through the facade — closing #188
  and unblocking combolite-selfdoc's document body lane (ADR-0003 facade-only access).
- Positional parameters now bind correctly everywhere; a class of silent-NULL data loss is
  removed (fail-closed: an out-of-range `$N` reads NULL, an unprojectable insert can no
  longer masquerade as success).
- Large bodies store via the growable buffer + overflow pages, up to the consumer's
  configured `doc_max` / the 1 MiB facade cap.
- New opcode value `0x29` is consumed; `CDB_BC_LOAD_PARAM` (`0x02`, previously defined but
  unused) is now emitted.

## Tests

`tests/test_pool_doc_insert.c` (red→green against the pre-fix engine): a POOL literal's
named fields project back by name; a positional `$N` binds into a value; declared param
order maps to the right fields; a body larger than `PROC_BODY_BUF` round-trips byte-exact
through the growable buffer and overflow pages; empty `{}` and duplicate field names are
rejected fail-closed. Runs under ASan+UBSan.
