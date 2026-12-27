# 41. Content deduplication index, `$dedup` links and sweep (M26b port)

- **Status:** Proposed (human review)
- **Date:** 2026-12-27
- **Spec:** builds on 1.6 (deduplication stays inside one encryption boundary) and 6.3
  (content-hash keys); no spec change. Spec text for the row layouts below is still owed.

## Context

A deduplication engine (M26b, 2026-11-08) was written on a line of history that never
reached this one. Since then content-addressed blobs (#39) took over the catalog root's
`dedup_root`, and enclaves gained the rule that no real enclave ID is stored in the clear
(ADR-0032, ADR-0036). The original could not be brought over unchanged:

- it gave its link type the fixed ID `0xFE`, which the shared object counter (from 1)
  eventually hands to an ordinary store or link type;
- its sweep read any failed link lookup as "unreferenced", removed at most 64 rows a run,
  and left the pager dirty for a compaction that requires it clean;
- it wrote enclave store and entry IDs to an unencrypted index.

## Decision

- **One tree, two users.** Dedup rows share the B+tree at `dedup_root` with the blob
  index. Rows are told apart by key length: blob 40 bytes (domain, hash), chunk 33
  (`0x01`, hash), event 17 (`0x02`, ts, seq). Range scans skip lengths that are not theirs;
  the blob code only does exact lookups.
- **The link type is a catalog object** named `$dedup` (N:M, tombstone on delete), made by
  `cdb_dedup_init`. `cdb_link.c` needs no special case.
- **The sweep** drops chunk rows whose canonical entry has no live `$dedup` link into it,
  in bounded batches on the stack, and commits. An unreadable link store keeps the row; any
  other error stops the sweep. `cdb_db_compact` runs it under its own baton.
- **Public stores only.** Registering or logging an entry of an enclave store is
  `CDB_E_SECURITY`. The keyed hash for an open enclave remains available.

## Consequences

- The index is advisory. Rows are written to pages, not journaled (as blob rows are), so a
  crash before the next reconcile, or a reconcile while another process has the database
  open, can lose recent ones. The cost is a missed duplicate or telemetry event.
- The engine records duplicates; it does not remove their bytes. `bytes_saved` in an event
  is the caller's figure.
- A canonical entry that nothing links to yet is swept by the next compaction and has to be
  registered again.
- Sealed per-enclave indexes (the enclave root's own `dedup_root`, spec 14.3.5) are left to
  a later change.

## Alternatives

- **A separate root for this index:** needs a catalog-root format change. Rejected.
- **Journaled rows:** a new journal operation and apply path, so a format change, for data
  that can be rebuilt. Rejected.

## Tests

`tests/test_dedup.c`: the original suite, coexistence with blob rows, sweeps over several
batches and across a reopen, enclave refusal, link preconditions, and a crash sweep of
init, register, link and compaction in every fault mode.
