# 40. Typed-table INSERT: the column-list / VALUES form (spec 11 InsertStmt)

- **Status:** Proposed (human review)
- **Date:** 2026-12-27
- **Fixes:** combolite-core#166 (CMBQL could not populate a typed table's columns).
- **Spec:** implements the already-specified grammar in `docs/spec/11-query.md` §11
  (`InsertStmt ::= 'INSERT' 'INTO' 'TABLE' Ident '(' IdentList ')' 'VALUES' '(' ArgList ')'`);
  no spec change.

## Context

CMBQL `INSERT INTO TABLE "t" ("{...json...}")` stored the argument as an opaque
string: `ensure_doc_object` wraps a non-encoded string arg as `{field 1: <string>}`,
and nothing parses the JSON. That populates a *bare/schemaless* store but never a
*typed* table's columns, so an external consumer (combolite-selfdoc's relational ADR
spine, ADR-0002) could create + query a typed table through the facade but not write
typed rows (#166). There is no JSON parser in the engine, and table column field-ids
are a **per-store runtime registry** (`cdb_catalog_field_id` / `info.next_field_id++`),
not a name hash — so a row's named fields can only be mapped to field-ids at runtime,
against a known store.

The spec already defines the canonical typed-insert as a SQL-style column list +
VALUES (§11 `InsertStmt`). That form carries the column *names* and the *values*
explicitly, needs no JSON parser, and maps cleanly to the per-store field-id registry
at runtime. It was simply unimplemented.

## Decision

Implement the spec's `INSERT INTO TABLE t (col, ...) VALUES (val, ...)` form.

- **Compiler** (`src/cdb_compiler.c`, the INSERT statement handler): after
  `INTO TABLE <store>`, if the next token is `(` and the op is a table insert, parse
  the parenthesized **IdentList** of column names and the following `VALUES ( ArgList )`.
  Each column name is emitted as a string constant into a register (via the existing
  `encode_string_val` + `cdb_proc_write_load_const`); each value is parsed into a
  register (`proc_parse_val_to_reg`). The statement compiles to a new mutation op
  carrying `[store, name0, val0, name1, val1, ...]`. The count of names must equal the
  count of values (else a typed compile error). Bounded at `CDB_PROC_MAX_INSERT_COLS`.
- **CMBP op** `CDB_MUT_TABLE_INSERT_COLS` (`0x28`): a data mutation (joins the
  autocommit/tx set like `CDB_MUT_TABLE_INSERT`).
- **Proc VM** (`src/cdb_proc.c`): the handler resolves the store, then for each
  `(name, value)` pair resolves the name to its **existing** column field-id with
  `cdb_table_column_id` (an unknown column is `CDB_E_NOT_FOUND` — fail-closed, and it
  never auto-creates a phantom field, unlike `cdb_catalog_field_id`). It sorts the
  pairs by field-id (the value encoding requires strictly increasing field-ids —
  canonical encoding, spec 14.6.5), rejects a duplicate column, builds the row object,
  and calls the existing `cdb_table_insert` (no new write sequence — its crash-safety
  already covers this). The row is built into a bounded stack buffer; an oversize row
  fails closed (`CDB_E_BUFFER_TOO_SMALL`).

### v1 scope (fail-closed on the rest)

- **Typed tables only.** The column form requires existing columns; a bare/schemaless
  store keeps the string form `INSERT INTO TABLE t ("{...}")`.
- **VALUES are literals or bound parameters.** These compile to encoded register
  values; the handler copies each with `cdb_value_write_encoded`. A computed value
  with no encoded backing is rejected `CDB_E_UNSUPPORTED` (documented limit, not silent
  corruption). This covers every authoring need of selfdoc's spine; richer value
  expressions are a later slice.
- Bounded column count and row-buffer size (DoS controls).

## Consequences

- combolite-selfdoc's ADR-0002 relational `adr` spine writes through the facade:
  `cdb_conn_exec("INSERT INTO TABLE \"adr\" (repo, number, title) VALUES (\"core\", 39, \"...\")")`.
- The existing string/`{json}` insert path is unchanged (bare stores, documents).
- No JSON parser is added; the untrusted-text surface stays within the existing CMBQL
  lexer/compiler (already fuzzed), plus the new grammar branch (fuzzed here).

## Alternatives

- **JSON-string parser** (make `("{json}")` populate typed columns): a second
  untrusted parser in the engine, larger fuzz surface, and it duplicates what the
  spec's typed form already expresses. Rejected.
- **DocLiteral `{col: val}` object literal** (spec defines `DocLiteral` for
  LINK/POOL): needs a new brace token in the lexer (none exists) and the object-literal
  path is unimplemented. Deferred; the SQL column form is the specified typed-insert.

## Tests

Red->green: a typed table created, `INSERT INTO TABLE t (cols) VALUES (...)` run, then
`SELECT ... WHERE pk == ...` reads the typed column back (fails on the pre-fix engine,
passes after). Fail-closed: unknown column, duplicate column, name/value count
mismatch, over-cap column count, oversize row, computed value. Grammar fuzzed in the
CMBQL compiler fuzz target. The write reuses `cdb_table_insert`'s crash sweeps.
