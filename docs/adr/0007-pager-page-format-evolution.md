# 7. Pager page-format evolution: AEAD compact pages, multi-page extents, variable page sizes

Date: 2026-11-30

## Status

Accepted (design pass; no code yet). Decomposes three deferred #65/#67 page-format caps into a
coherent on-disk-format plan with per-item decisions, compatibility, and implementable slices.
**Owner decisions (2026-11-30):** FORK 1 = **A1** (compact-AEAD variant); FORK 2 = **overflow-only**
extents; FORK 3 = **C1** (commit to the zoned-file epic for true per-store page sizes — it gets its
own detailed design in ADR-0008 before any code).

## Context

The pager's on-disk page layout is fixed in three ways that three deferred items want to relax:

- **Page format is one per file.** `p->fmt` is chosen at open from the header `layout_flags`
  (`src/cdb_pager.c:938`): `CDB_LAYOUT_COMPACT_HEADER` → `CDB_PAGE_FMT_COMPACT` (28-byte header,
  2-byte IDs, ≤2^16 pages, ≤1 KiB pages), `CDB_LAYOUT_ADDR64` → `FULL64` (56-byte header, 8-byte
  IDs), else `FULL32` (40-byte header, 4-byte IDs). Every page in a file shares one `fmt` and one
  `page_size`.
- **The trailer has no room for an AEAD tag on compact pages.** Every page ends with a trailer
  whose first 4 bytes are a CRC32C; the rest is reserved "for an AEAD tag later" (spec 14.2.4).
  `cdb_page_trailer_size` is **16** bytes for full formats but **8** for compact (spec 13.4). An
  AEAD tag is 16 bytes, so `cdb_page_seal_crypto` refuses a compact page that is encrypted
  (`domain_id > 0`) or tamper-evident (`src/cdb_page.c:102-112`). **Compact pages cannot be
  encrypted.** Encryption activation (ADR-0006 / #72 CR5) therefore does not reach a compact-format
  database.
- **A logical page is exactly one physical page.** `cdb_pager.h`'s `extent_len` field exists but
  is documented unimplemented and always 0 (#42 FR4.4 DEFER): large values are chained page by
  page, never stored as one contiguous multi-page extent, even though the free-space list already
  tracks free space as extents (ranges).

Compatibility is governed by the **feature-flag system** (`cdb_header_check_features`, spec 1.2 /
14.1.10): each format addition is a feature flag; a build that meets an unknown *incompatible*
feature refuses the file (or opens it read-only for a read-compatible feature). This is the lever
every change below uses — no silent format drift; an old reader never misreads a new page.

## Decisions (per item)

### 1. AEAD-capable compact pages

**Problem:** a compact page's 8-byte trailer cannot hold a 16-byte AEAD tag, so small-page
databases cannot use at-rest encryption.

**FORK 1 — how to let a compact-format database encrypt:**
- **Option A1 — a compact-AEAD variant (16-byte trailer).** Define `CDB_LAYOUT_COMPACT_AEAD` (a new
  feature flag): a compact header (28 bytes, 2-byte IDs — the small-file benefit) with a **16-byte**
  trailer so it can carry an AEAD tag. Costs 8 bytes of payload per page vs plain compact; a plain
  compact file is unaffected. Chosen at file create when encryption may be used.
  *Pro:* keeps compact's small header/IDs for encrypted small databases; one focused format addition.
  *Con:* a third compact-ish trailer size; `cdb_page_trailer_size` and the seal/open paths branch on it.
- **Option A2 — require a full format for encryption.** Keep compact strictly plaintext; a database
  that wants encryption is created in `FULL32`/`FULL64`. `cdb_db_create` rejects an encrypted enclave
  (or refuses `store_set_enclave`) on a compact file with a clear error.
  *Pro:* zero new format; simplest. *Con:* an encrypted database loses the compact header/ID savings
  even when it is small; the restriction is a sharp edge for callers.
- **Recommendation: A1.** It closes the gap without a capability cliff for small encrypted databases,
  is a single feature-flagged format addition, and composes cleanly with ADR-0006 (the per-page AEAD
  machinery already exists; only the trailer room is missing). A2 stays the documented fallback if
  A1's extra branch is judged not worth it.

**Compat:** `CDB_LAYOUT_COMPACT_AEAD` is an **incompatible** feature (an old build must not read a
compact page expecting an 8-byte trailer). Plain compact files are byte-for-byte unchanged.

**Threat model (STRIDE, the compact-AEAD boundary):** *Tampering / Information disclosure* — the
16-byte trailer now authenticates+encrypts the compact page body exactly as a full page; a failed
tag fails closed `CDB_E_SECURITY` (existing boundary). *Spoofing/Elevation* — keys and domain_id
unchanged from ADR-0006. No new key handling; the only change is trailer room. Abuse test: a compact
enclave page with a flipped byte → `CDB_E_SECURITY`; a plain-compact page is byte-for-byte unchanged.

### 2. Multi-page extents

**Problem:** large values chain single pages; `extent_len` is inert.

**Decision:** implement contiguous multi-page extents for the **large-value / overflow** path
(`cdb_overflow` and the pager allocator), not for ordinary anchor-mapped data/index pages. The
free-space list is already extent-aware (ranges); add an allocator entry that grants a run of
`extent_len` contiguous physical pages, record `extent_len` in the owning reference, and read/write
the extent as one `extent_len * page_size` span. A single-page allocation stays `extent_len == 0`
(unchanged). Benefit: fewer chain hops and per-page headers/trailers for big blobs/overflow tails.

**FORK 2 — extent scope:** *overflow/large-value only* (recommended — bounded, high value, the
free-list already supports it) vs *general extents for any page kind* (larger; the anchor map and
every reader would need extent awareness — defer).

**Compat:** a **read-incompatible** feature flag (`CDB_FEATURE_MULTIPAGE_EXTENT`): a build that does
not understand extents must not read a file that uses them (it would misread the pages after the
first). Files that never allocate an extent do not set the flag and stay universally readable.
Fail-closed: a torn/short extent read (fewer than `extent_len` pages durable) fails the CRC/AEAD and
is rejected, never partially returned.

### 3. Variable / per-store page sizes

**Problem:** one `page_size` per file (`p->page_size` is global; `phys_offset = phys * page_size`).
A store that wants a different page size (e.g. a wide-row table at 8 KiB alongside a small KV store
at 512 B) cannot have one.

This is the **deepest and highest-blast-radius** item: every offset, the anchor map, the free-list,
and capacity math assume one uniform page size. Honest options:

**FORK 3 — how far to take it:**
- **Option C1 — true per-store page size, zoned file.** Partition the file into page-size *zones*
  (contiguous regions each with one page size); `phys_offset` resolves through a small zone table
  (zone base + local index × zone page size) instead of a single multiply. A store is bound to a
  zone at create. *Pro:* real per-store sizing. *Con:* a pervasive change to every offset computation
  and the free-list (per-zone free space); the largest slice by far; its own crash/format proof.
- **Option C2 — a fixed set of page sizes chosen per file at create, still one per file.** Does not
  actually deliver per-store; reframes the cap as "choose the page size at create." Cheap but does
  not close the item.
- **Option C3 — defer true per-store page size.** Document that page size is a deliberate file-level
  choice (pick it for the dominant workload at create) and keep per-store sizing as future work, on
  the grounds that no current consumer needs mixed sizes in one file and the zoned-file change is
  disproportionate.
- **Recommendation: C3 (defer), unless there is a concrete mixed-size need.** C1 is a multi-slice
  epic of its own with the worst blast radius of the three; it should not ride alongside items 1 and
  2. If a real need appears, C1 is the design — behind a `CDB_FEATURE_PAGE_ZONES` incompatible flag.

## Consequences & slice plan

Recommended order (independent, lowest-risk first):

1. **Slice A — compact-AEAD trailer (FORK 1 = A1).** Add `CDB_LAYOUT_COMPACT_AEAD`; `trailer_size`
   16 for it; seal/open accept encrypted compact; feature flag + compat check. Test: encrypted
   compact page round-trips + tamper → `CDB_E_SECURITY`; plain compact byte-for-byte unchanged.
   Unblocks CR5 encryption on compact databases.
2. **Slice B — multi-page extents for overflow (FORK 2 = overflow-only).** Allocator grants an
   `extent_len`-page run; overflow/large-value path stores+reads an extent; feature flag + fail-closed
   torn-extent read. Test: a large value stored as one extent round-trips; a torn extent is rejected.
3. **Slice C — variable per-store page size (FORK 3 = C1, committed).** The zoned-file design: a
   small per-file **zone table** (zone base physical page + page-size class), `phys_offset` resolving
   through it instead of a single `phys * page_size`, per-zone free space, and a store bound to a
   zone at create — behind an incompatible `CDB_FEATURE_PAGE_ZONES` flag. This is a **multi-slice
   epic with the worst blast radius of the three**; it gets its **own detailed design (ADR-0008)** —
   zone-table format, offset resolution, free-list-per-zone, allocation, crash/format proofs — before
   any code, and is sequenced **after** slices A and B so their smaller wins land first.

Each slice is feature-flagged (no silent drift; old readers refuse an unknown incompatible feature),
whole-file, red→green, with the adversarial test its risk demands (tamper for A, torn-extent for B,
crash/zone-offset for C). Gated and feature-flagged like every format change; slice A coordinates with ADR-0006 /
#72 CR5 (shares the per-page AEAD path) and should land after the CR5 activation it extends.

## Alternatives considered (summary)

- Doing all three as one change — rejected: they have independent risk and compat flags; bundling
  them makes the diff and its crash/format proofs unreviewable.
- Not feature-flagging — rejected: silent format drift would let an old build misread a new page
  (data corruption); the feature-flag refusal is the fail-closed compat contract.
- Per-store page size first — rejected: it is the deepest change; items 1 and 2 deliver value sooner
  at far lower blast radius.

## Decisions (resolved 2026-11-30)

- **FORK 1 → A1** (compact-AEAD variant, `CDB_LAYOUT_COMPACT_AEAD`, 16-byte trailer).
- **FORK 2 → overflow/large-values only** (`CDB_FEATURE_MULTIPAGE_EXTENT`).
- **FORK 3 → C1**, the zoned-file epic for true per-store page sizes — committed, with its own
  detailed design in **ADR-0008** (`CDB_FEATURE_PAGE_ZONES`) before any code, sequenced after slices
  A and B.
