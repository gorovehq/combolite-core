# 49. Enclave authoring through the facade: key provisioning, typed primitives, and the gate

- **Status:** Proposed (human review)
- **Date:** 2026-12-31
- **Fixes:** db-combolite#203 (unblocks combolite-selfdoc S4c, the sixth/last model; selfdoc ADR-0008)
- **Follows:** ADR-0017/0018 (facade opaque boundary + no-engine-logic gate), #194/ADR-0044
  (link-type typed-create + id capture), #202 (TS facade), ADR-0039 (F2 typed-create primitives)

## Context

A facade-only consumer could not author or open an enclave (an encryption domain, spec 12).
Issue #203 named three gaps against core a7e94c6: (1) no key provisioning on `cdb_conn_config`
— enclave keys resolve against the database master key (`cdb_db_config.master_key_uri` + an
optional `key_provider`), which `cdb_conn_open` offered no way to supply, so every enclave call
failed closed without a key; (2) no facade path to place a store inside an enclave
(`cdb_db_create_store_in_enclave` is C-API, document-model-only, with no CMBQL grammar); (3) no
enclave-id capture — `cdb_db_create_enclave` assigns the id from a counter but `cdb_conn_exec`
returns status only (the same id-recovery gap solved for link types in #194).

The ADR-0017/0018 **no-engine-logic gate** keeps the facade a thin pass-through: data operations
go through the compiled proc (CMBQL), and only typed-create primitives with no clean CMBQL
grammar (table/vector, later TS/link) call the engine directly. The gate forbade the entire
enclave surface.

## Decisions

- **Key provisioning (gap 1):** add `const char *master_key_uri` to `cdb_conn_config` (appended
  last, so existing field offsets and bindings are unchanged). When set, `cdb_conn_open` copies it
  into owned memory and resolves the master key at open (the built-in `env://VAR` provider, or a
  C-API `key_provider` the facade intentionally does **not** expose — a KMS/vault provider is a
  function pointer, not a facade concern), selecting AES-256-GCM at rest. **Security:** the URI
  references a secret; a real key is never inlined, logged, or placed in the handle's debug
  surface. Without it, every enclave call fails closed (`CDB_E_SECURITY`).
  **Scheme allow-list (security audit hardening):** the facade accepts **only** `env://` for both
  `master_key_uri` and the enclave `key_ref` — the engine's `file://` dev provider (accepted with
  a stderr warning when `is_production` is unset, which the facade cannot set) and any other scheme
  are rejected fail-closed (`CDB_E_SECURITY`) at the facade boundary, so a facade consumer cannot
  silently use a weak key source. A master-key scheme check in `cdb_conn_open` runs before the
  database is opened (no handle escapes); the `key_ref` check is in `cdb_conn_create_enclave`.
- **Typed authoring primitives (gaps 2 + 3):** add three thin facade entry points, the same
  category as `cdb_table_create` / `cdb_vec_create` (id-returning, no clean CMBQL grammar):
  `cdb_conn_create_enclave` (returns the new id — id capture), `cdb_conn_open_enclave`, and
  `cdb_conn_create_enclave_store` (document model only; the engine refuses any other with
  `CDB_E_UNSUPPORTED`). Each is a pass-through to the engine, which takes its own re-entrant lock;
  `cdb_db_create_enclave` rejects being inside a transaction, so (unlike `cdb_conn_create_ts_series`)
  there is no facade-side transaction. Row authoring and reads use the ordinary `cdb_conn_exec` /
  `cdb_conn_query` paths once the store exists and the enclave is open.
- **Gate decision:** the no-engine-logic gate (`tools/check_no_engine_logic.sh` +
  `tests/test_facade_opaque.c`) moves the three enclave **authoring** primitives from
  blanket-forbidden to allowed, exactly as F2 added table/vector create. The generic
  `cdb_db_create_store(` (CREATE STORE goes through the proc) and the rest of the enclave surface
  (rotate, drop, raw `cdb_db_enclave_attach`, `cdb_open_enclave`) stay **forbidden**. The forbidden
  token for the generic create gained a trailing `(` so it no longer substring-matches
  `cdb_db_create_store_in_enclave`.

## Consequences

- A facade-only consumer can now provision a master key, create + open an enclave, place a
  document store inside it, author bodies and read them back — entirely through `cdb_conn_*`. This
  closes #203; combolite-selfdoc S4c (embargoed ADRs) is unblocked — the sixth and last model.
- **Fail-closed, proven:** `tests/test_facade_enclave.c` — a document authored into an enclave
  store is encrypted at rest, so on a fresh connection a `SELECT` over it **without** the enclave
  open returns `CDB_E_SECURITY`, and only after `cdb_conn_open_enclave` does it read back. Plus
  guards: no master key → `CDB_E_SECURITY`; store in an unopened enclave → `CDB_E_SECURITY`;
  null/zero args → `CDB_E_INVALID_ARG`. Red→green via `CDB_FACADE_EXEC_CHAOS` (INSERT skipped →
  the enclave-open read finds 0 of 1).
- **Security audit (PR #208):** an independent appsec review returned APPROVE, no High/Critical.
  It confirmed clean secret handling (no logging of the URI or key bytes, CWE-532), no
  use-after-free of the owned URI copy (consumed only at open; the engine stashes `key_provider`/
  `ctx`, not the URI — CWE-416), and complete fail-closed coverage. Two Low items: **F2** (facade
  could not reject `file://`/weak key sources) is **fixed here** by the `env://` allow-list above;
  **F1** (the engine does not zeroize `db->master_key` on a *failed* `open_db` — pre-existing, now
  reachable from the facade) is filed as an engine follow-up, not a merge blocker.
- **Scope:** document model only (the engine's current enclave membership); rotate/compact/drop
  and a non-document enclave store are future work. The `key_provider` function-pointer path (KMS)
  is deliberately not on the facade; `env://` is the only accepted scheme. Additive config field +
  new symbols; no ABI break to existing fields. **Binding note:** studio `binding.py` and selfdoc
  `facade.py` mirror `cdb_conn_config` — both gain the trailing `master_key_uri` field (done in the
  selfdoc S4c consumer slice; studio follows if/when it exercises enclaves).
