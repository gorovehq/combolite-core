# 0036 — Per-enclave private link store hides intra-enclave topology (M27 CR5 option B)

- **Status:** Proposed (human review)
- **Date:** 2026-12-24
- **Spec:** 6.1 / 6.11 (references), 12.8 (enclave confidentiality), 14.3.4 (enclave directory record), 5.9.5 / 14.4.7 (recovery deferral of domained records).
- **Builds on:** [0032](0032-link-enclave-opaque-ref-enforcement.md) (CR5c option A: opaque refs pseudonymize enclave ends in the public `$links`); [0025](0025-enclave-document-store-at-rest.md) / [0030](0030-relational-table-at-rest-encryption.md) (CR5a/b: the per-store `domain_id` stamp pattern); [0022](0022-enclave-key-wrap-kek.md) (KEK) / S1 key-version persistence.
- **Milestone:** M27 **CR5 option B** — the deferred topology-hiding half of the graph/link slice of #72. Option A (0032) composes under it unchanged.

## Context

Option A (ADR-0032) closed the *real-id* leak for links touching an enclave: a raw
enclave endpoint is refused, so the public `$links` index records only pseudonymous
opaque tokens. Its **accepted residual** was that edge *existence*, *type*, and graph
*topology* stay visible in the public index — only the ids are hidden. Hiding the
shape of the graph needs a sealed store, which 0032 deferred as "option B, a milestone
on its own."

The link model does not fit the per-store `domain_id` stamp of CR5a/b directly: the
link store (`$links`) is a **global singleton** of edges that deliberately span every
store and domain, so there is no single domain to stamp it with. But an edge whose
**both** endpoints live in the *same* enclave is wholly internal to that enclave — and
that subset *can* live in a sealed, per-enclave store.

## Decision

Give each enclave its **own private link store** — a domained pair of indexes — and
route wholly-intra-enclave edges there; keep cross-domain edges in the public `$links`
under option A.

- **Routing (`route_link` / `route_entry`).** When **both** endpoints are raw refs
  resolving to the **same open enclave**, the edge goes to that enclave's private
  store (real ids are safe inside a sealed index). Otherwise it goes to `$links`, and
  the option-A guard still refuses a raw enclave endpoint there (it must be opaque).
  An opaque ref is always treated as public (pseudonymous) and never routed to a
  sealed store — so the caller chooses sealing by passing raw same-enclave refs.
- **The private store is an ordinary domained store.** It is created lazily on the
  first intra-enclave edge via `cdb_catalog_create_store_domained(... CDB_MODEL_LINK,
  enclave_id ...)`; its two indexes are bound to the enclave domain
  (`cdb_index_set_domain`), so `cdb_pager_write` seals every node page. Its id is
  recorded in the enclave's **directory record (field 24)** and cached in the open
  enclave's slot, so a later open finds it. This reuses the whole CR5 machinery for
  free: `cdb_tx_put` stamps the record's `domain_id`, the journal encrypts it
  (`cdb_journal_append_crypto`), **recovery defers** a domained record a session
  cannot decrypt (spec 5.9.5), and `cdb_link_apply` re-folds it — only ever by a
  session that holds the enclave key.
- **Traversal.** `get`/`list` read the single store the entry/pair routes to (an
  entity's edges-by-raw-ref live in exactly one store). `scan` unions the public store
  and every **open** enclave's private store, in a stable order (public, then enclave
  id ascending), resuming by the cursor source's domain.
- **Closed-enclave reads fail closed.** A targeted `get`/`list`/`check_delete` of an
  entity whose enclave is closed returns `CDB_E_SECURITY` rather than silently
  reporting an empty neighbour list — the sealed edges exist but cannot be read.
- **Cascades** (`on_delete`, `on_drop`) route to the entity/store's link store, so an
  intra-enclave entity's deletion tombstones its edges in the sealed store.

## Consequences

- **Security (the goal):** an intra-enclave relationship — its existence, type, and
  the graph's shape — is encrypted at rest. The on-disk edge keys are absent from the
  archive; reads fail closed without the enclave key.
- **Efficiency / Speed:** no change to the public path or hot reads; the private store
  opens lazily (no I/O for a link-less enclave) and routing costs one
  `cdb_db_store_domain` resolve per endpoint on the mutation/read path only. The
  enclave slot grows by one `cdb_link_store` (~216 B × 16 slots) in the caller-owned
  db struct.
- **Format:** additive — enclave directory record **field 24** (the private link
  store id), *omitted when 0* so a link-less enclave's record is byte-identical to
  before (canonical: absent ⇔ 0). No `binding.py` change (the enclave record is not a
  `cdb_db_config` / `cdb_exec_row` struct). Pre-1.0, no migration.
- **Breaking semantic (intended):** a raw same-enclave link, previously *refused* by
  the option-A guard, now *succeeds* — sealed in the private store. Mixed/cross-domain
  raw enclave refs are still refused (must be opaque).
- **Residual (accepted, documented):** the public catalog still reveals that an
  enclave *has* a private link store (one record + its id), not its edges. Cross-domain
  edges remain in `$links` under opaque tokens (option A) — hiding an edge that spans
  two enclaves would need both keys, out of scope. A cross-domain refuse/cascade keyed
  by an opaque token cannot be matched by a raw delete, so opaque unlinkability stays
  the application's responsibility (unchanged from 0032).

## Gate

`test_link_optionb` (ASan+UBSan, `core-cpu-debug`):
- **public control** — a public edge's 58-byte on-disk key *is* in the archive (anchors
  "public unchanged" and proves the needle search is not vacuous);
- **enclave at rest** — an intra-enclave edge's forward *and* reverse keys are **absent**
  from the archive; `get`/`list` fail closed without the key and round-trip with it;
- **scan union** — a full scan returns both a public and an intra-enclave edge with the
  enclave open, and only the public one with it closed;
- **cascade** — deleting an intra-enclave entity tombstones its sealed edge;
- **crash sweep** — the first intra-enclave add (lazy private-store create + the edge),
  crashed at every mutating op in all 6 fault modes (incl. REORDER), recovers whole or
  absent — never a partial/corrupt private store.

**Red→green proven** (neuter, see red, restore, `grep NEUTER` clean): neutering the
seal (`cdb_index_set_domain`) leaks the edge key into the archive; neutering the route
sends a raw intra-enclave add down the public path where the guard refuses it
(`CDB_E_SECURITY`); neutering the closed-enclave `CDB_E_SECURITY` makes a sealed-edge
read report empty instead of failing closed. Full suite green.

## Alternatives considered

- **Also seal cross-domain edges** (store a copy in each endpoint's private store): the
  only way to hide an edge spanning two enclaves, but it needs double-write, dedup, and
  cross-enclave consistency, and both keys to read — a separate design. **Rejected** for
  this slice; `$links` + opaque (option A) remains the cross-domain path.
- **A separate per-enclave catalog for the store record** (vs. a directory-record
  field): deferred to M28 (stores-in-enclaves); the field 24 approach mirrors the
  existing root-pages / blob-hash-key fields and needs nothing from M28.
- **Eager open of the private store at enclave open:** rejected — lazy open avoids
  index I/O for enclaves that never use links (Efficiency).

## Closes

Option B (per-enclave encrypted link sub-store) for topology-hiding — the last deferred
item from ADR-0032. CR5 at-rest is now complete for every data model, every value size,
and the graph's shape. M27 #72 remaining: CR2 SEAL/REPL subkey consumption (gated on
CRDT #58).
