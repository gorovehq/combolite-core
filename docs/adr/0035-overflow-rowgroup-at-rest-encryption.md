# 0035 — Overflow chains and columnar chunks sealed at rest in an enclave (M27 CR5f)

- **Status:** Proposed (human review)
- **Date:** 2026-12-24
- **Spec:** 12.8 (enclave confidentiality), 14.9/14.15 (large document bodies),
  9.12/14.10.2 (columnar row groups), 16.1/16.5 (nibblets), ADR-0007 (overflow extents).
- **Builds on / fixes:** [0025](0025-enclave-document-store-at-rest.md) (CR5a) /
  [0030](0030-relational-table-at-rest-encryption.md) (CR5b) /
  [0033](0033-vector-at-rest-encryption.md) (CR5d) and the time-series slice (CR5e).
- **Milestone:** M27 **CR5f** — the **spill-path** slice of #72. The earlier CR5 slices
  sealed each model's *primary* pages and indexes; this seals the shared storage their
  **large values overflow into**, which those slices did not exercise with a marker.

## Context — a confidentiality gap the per-model slices missed

CR5a..e each bound an enclave store's own pages and `cdb_index` members so the pager
seals them at rest. But a value too large for its primary page does not stay there: it
**spills**, through one of two shared subsystems that the per-model slices never routed a
domain into.

1. **Overflow** (`cdb_overflow.c`) stores a large value as a single-page **chain** or a
   contiguous **extent**, with a small final fragment optionally packed into a **tail
   nibblet**. It is reached by a large **document body** (`cdb_doc.c`), a large **index
   value** (`cdb_index.c`), and a large **column chunk** (`cdb_rowgroup.c`). Every one of
   its page writes set `store_id` but **never stamped a domain**, and the pager encrypts a
   page only when its header carries a non-zero `domain_id` (`cdb_pager.c`: "the
   encrypt-on-write hook is gated purely on the caller's `h->domain_id`"). So an enclave
   value that overflowed was written **in the clear**, and its tail went to the shared
   **domain-0 (plaintext) nibblet**.

2. **Columnar chunks** (`cdb_rowgroup.c` `put_chunk`) store a column-layout table's
   folded column values as a nibblet (small) or an overflow chain (large). `cdb_rg` carried
   no domain, so an enclave table's column values leaked by the same two routes.

Every existing enclave at-rest test used a **small** value that stayed inline, and the
fail-closed tests stop at the first (encrypted) inline page — so none reached the spill.
The leak was real for any enclave document body, index value, or columnar table value
large enough to overflow.

## Decision

Thread the store's enclave **domain** into both subsystems and apply the established
mechanism (stamp pages; never use the shared domain-0 nibblet for an enclave store).

- **`cdb_overflow_write_db` gains a `domain` parameter.** When non-zero it stamps every
  spilled page header via `cdb_db_domain_stamp(db, domain, &h)` before `cdb_pager_write`
  (chain) and `cdb_pager_write_extent` (extent), so the pager seals them; the chain's
  shared header is stamped once and reused across its pages. The tail-nibblet fast path is
  taken only when `domain == 0` (plus the pre-existing `db != NULL`, 64-bit-address, and
  fit conditions) — an enclave tail spills to a stamped page instead. The pager-only
  `cdb_overflow_write` wrapper passes `domain = 0` (unchanged public behaviour).
- **Callers pass their domain:** `cdb_doc.c` passes `pool->domain_id`; `cdb_index.c` routes
  through `cdb_overflow_write_db` with `ix->db`/`ix->domain_id` (a public index has
  `db == NULL` + domain 0 → the unchanged pager-only path; it never tail-nibblets, as it
  passes no key); `cdb_rowgroup.c` passes `g->domain_id`.
- **`cdb_rg` gains `domain_id`,** inherited in `cdb_rg_init` from the already-domain-bound
  `groups` index (`groups->domain_id`, bound at table open by CR5b) — no new `cdb_rg_init`
  parameter or caller change. `put_chunk` skips the nibblet when `g->domain_id != 0` (small
  enclave chunks take a stamped overflow page). The chunk **read** canonical rule becomes
  domain-aware: a public chunk is a nibblet iff it fits one; an **enclave** chunk is never a
  nibblet, so a nibblet address on an enclave chunk is **non-canonical** (fail-closed —
  spec 14.6.5) and rejected.

## Consequences

- **Security:** an enclave store's overflowed documents, index values, and columnar column
  values are encrypted at rest across chain pages, extents, and tails. Fail-closed: a read
  without the enclave key reads an encrypted spill page and returns
  `CDB_E_SECURITY`/`CDB_E_CORRUPT`. The domain-aware canonical rule rejects a crafted file
  that nibblets an enclave chunk.
- **Efficiency / Speed:** the domain is cached (on the pool / index / rg) and stamping
  resolves the open enclave's key version in memory — **no catalog I/O on the write path**.
  Enclave spills trade the tail/chunk nibblet for a stamped page (confidentiality over
  density, matching the document and time-series layers); public stores are unchanged (the
  tail nibblet and chunk fast paths are preserved and regression-tested).
- **No format / ABI / `binding.py` change:** the only signature change is
  `cdb_overflow_write_db`'s new `domain` parameter (internal); page encoding is unchanged
  (`domain_id`/`key_version` are header fields since S1).
- **New write sequence** (the enclave overflow insert) → covered by a crash sweep.
- **Breaking (pre-1.0):** none at the public API — the new sealing is automatic for any
  store already created in an enclave.

## Gate — known-good *and* arbitrary-bad, red→green + chaos

`test_overflow_enclave` pairs each secured path with its adversary:

- **Known-good:** a large **public** document body overflows and round-trips in the clear
  (the no-regression anchor); a large **enclave** body and a flushed **enclave column**
  value round-trip byte-for-byte with the key.
- **Arbitrary-bad (at rest):** the enclave body's marker is absent from the archive across
  **every chain page and the small nibblet-tail**; the flushed column value's marker is
  absent; reads **without** the key fail closed.
- **Chaos:** the enclave overflow-insert write sequence is crash-swept (77 crash points × 6
  fault modes incl. REORDER; the recovered document is whole or absent).
- **Red→green (each guard proven load-bearing, then restored, `grep NEUTER` clean):**
  neutering the **chain stamp** leaks both the body and the column value (enclave chunks
  spill to overflow pages); neutering the **tail nibblet-skip** routes an enclave tail to
  the plaintext nibblet (leaks, and for the key-less index path a nonnull-`memcpy` UB abort
  under UBSan — the guard also closes that); neutering **`put_chunk`'s nibblet-skip** leaks
  the column value.

Full suite green on `core-cpu-debug` (ASan+UBSan).

## Note — this completes CR5's at-rest coverage

The per-model slices (document, relational, graph/link, vector, time-series) sealed each
model's own pages and indexes; CR5f seals the shared **overflow** and **row-group** spill
paths they all depend on. With it, an enclave store is sealed at rest **regardless of value
size**.

## Deferred

- The overflow **extent** stamp uses the same `cdb_db_domain_stamp` mechanism as the chain
  (proven); a harness with extents enabled to exercise it directly is a follow-up (this
  harness leaves extents off, the default).
- CR2 (SEAL/REPL subkey consumption, gated on CRDT #58); the deferred link option B.
