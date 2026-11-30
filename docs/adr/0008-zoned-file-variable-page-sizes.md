# 8. Zoned file: true per-store / variable page sizes

Date: 2026-11-30

## Status

Accepted (design pass; no code yet). Details the zoned-file model committed in ADR-0007 (FORK 3 = C1)
for true per-store page sizes, with a first-class concurrency design for many simultaneous writers.
**Owner decisions (2026-11-30):** FORK A = **header-anchored region** for the zone table; FORK B =
**share a zone by page-size class**; FORK C = **land C1 first**, then C2/C3 as separate reviewed slices.

## Context

combolite is a clean-room C99 datastore for agentic AI with a **first-class target of many (Nth)
concurrent users/agents**. Every format and storage decision here is weighed for N-writer scale, not
only correctness — no global serialization bottleneck is acceptable where a fine-grained or
optimistic design is possible.

Today a file has **one page size**. The format already anticipates more:

- The header carries `min_page_log2`, `max_page_log2`, `default_page_log2`, and `page_mode`
  (`src/cdb_header.h`), all currently pinned to the default with `page_mode == 0` (uniform;
  enforced at create, `src/cdb_pager.c:1013`, `:1287-1289`).
- Each anchor-map **leaf entry already stores `size_log2`** (the page's size as a power of two,
  `src/cdb_pager.h:46`; read/written at `cdb_pager.c:878/886`) — so per-page size is already
  representable on disk; it is just always set to `default_page_log2` today.
- Page sizes are bounded (9..16 log2 = 512 B .. 64 KiB, `cdb_pager.c:1283`), satisfying the
  constrained-implementation goal (no unbounded pages; a reader never maps the whole file).

**The one true gap:** byte resolution is uniform — `phys_offset(p, phys) = phys * p->page_size`
(`src/cdb_pager.c:120`, 13 call sites). A physical page number cannot be multiplied by a single
page size once pages vary. This ADR replaces that with a zoned resolution.

Addressing recap: a logical page id (lid) resolves through the copy-on-write **anchor map** (a tree,
leaf = {phys, size_log2, extent_len}); `phys` then resolves to a byte offset. Only the second step
assumes uniformity.

## Decision

A file may be **zoned**: partitioned into contiguous physical **zones**, each zone a run of pages of
one size class. A store declares its page size at create (within `[min,max]_page_log2`); its pages
are allocated from a zone of that size. `page_mode` selects uniform (0, today) vs zoned (1).

### Zone table

A small, bounded **zone table** describes the partition: an ordered array of
`{ first_phys, page_log2, npages, base_byte }` entries, where `base_byte` is the cumulative byte
offset of the zone's first page (precomputed so resolution needs no running multiply). It lives in a
**header-anchored region** (reusing `cdb_header_region_find/set`, the same mechanism as the
write-set ring, `CDB_REGION_FEATURE_PAGE_ZONES`), so it is versioned, CRC-protected, and published
**after sync** before any commit that depends on it — crash-consistent by construction (a torn table
fails its CRC and the open fails closed). It is bounded (a small max zone count) and read without
mapping the file.

### Byte resolution (replaces `phys_offset`)

`phys → byte` becomes: binary-search the zone table for the zone whose `[first_phys,
first_phys+npages)` contains `phys`, then `byte = zone.base_byte + (phys - zone.first_phys) *
(1 << zone.page_log2)`. O(log zones), read-only, no lock. Page sizes and zone counts are bounded, so
the multiply cannot overflow a `uint64_t` for any representable file. For `page_mode == 0` the table
is a single implicit zone and resolution reduces to today's `phys * page_size` (no regression).

The anchor-map leaf's `size_log2` must equal the owning zone's `page_log2` — a cheap consistency
check on read (a mismatch is corruption, fail closed).

### Concurrency (first-class — Nth writers)

- **Resolution is lock-free and read-mostly.** The zone table changes only when a zone is created
  (rare); readers resolve offsets against a published, immutable snapshot (copy-on-write like the
  anchor map, published-after-sync like the ring). N readers/writers resolve `phys → byte`
  concurrently with no lock.
- **Per-zone free lists.** Free space is tracked per zone, so writers allocating pages in **different
  zones (different page sizes / different stores) do not contend** on one global free list. Within a
  zone, allocation uses the existing free-list/append path; make that per-zone state so the common
  case (writers in distinct zones) is contention-free. This directly serves the multi-writer
  coordinator work (#67) — zone allocation must not reintroduce a global writer lock.
- **Zone creation is the only coordinated step** and is rare (a new page-size class or a full zone);
  it goes through the committing baton holder like any archive structural change, so it does not sit
  on the per-write hot path.
- Weigh any zone-table or free-list change against N-writer scale before adopting it; prefer
  optimistic/compare-and-publish over a held lock.

### Store → zone binding

A store's `cdb_store_info` already records `page_log2` (`cdb_catalog.c:594`). At create a store
chooses its page size; its pages allocate from a zone of that `page_log2` — **sharing** an existing
zone of that size (recommended; less fragmentation, better space use) rather than a fresh zone per
store. New stores of a new size append a new zone.

## Compatibility

`CDB_FEATURE_PAGE_ZONES` is an **incompatible** feature flag: a build that does not understand zones
refuses a zoned file (it would misresolve every offset). A `page_mode == 0` file never sets it and
stays readable by old builds. The zone-table region fails closed on a torn/CRC-failing read.

## Alternatives considered

- **Model B — byte-offset anchor map.** Store each page's byte offset (or a (segment, offset)) in
  the leaf instead of a physical page number; `phys_offset` becomes the stored offset (trivial), page
  size is pure per-leaf metadata, and the free list tracks free byte ranges.
  *Pro:* no zone table; naturally variable. *Con:* it redefines `phys` (a page number) across the
  whole pager as a byte offset, turns the free list byte-range-based, and loses the dense-integer page
  numbering the anchor map and coordinator rely on — a larger, riskier change than zones, and the
  byte-range free list is harder to make N-writer-scalable than per-zone page free lists. Rejected in
  favor of zones (also the committed ADR-0007 direction); the per-leaf `size_log2` already present
  makes the zone approach the smaller delta.
- **Stay uniform (status quo).** Rejected: the owner committed to true per-store page sizes; a wide-row
  table and a small KV store in one file want different page sizes.
- **Per-store files.** Rejected: breaks the single-archive-file property.

## Slice decomposition (multi-slice epic)

Feature-flagged, whole-file, red→green, each with the adversarial test its risk demands, and each
**concurrency-tested** (N-writer / fault-injection):

1. **Slice C1 — zoned resolution.** Zone-table region format (CRC, published-after-sync); replace
   `phys_offset` with zone resolution; `page_mode` 1; leaf `size_log2`↔zone consistency check;
   `CDB_FEATURE_PAGE_ZONES`. Uniform (`page_mode 0`) stays the default and byte-for-byte unchanged.
   Test: a zoned file with two page-size zones round-trips every page; a torn zone table fails closed;
   a uniform file is unchanged; a simulated old build refuses the zoned file.
2. **Slice C2 — per-zone free lists + concurrency-safe zone-aware allocation.** Split free space per
   zone; zone-aware append; writers in distinct zones allocate without contending. Test: concurrent
   multi-writer allocation across zones makes progress without a global lock; a fault mid-zone-create
   leaves the file consistent (no partial zone); free/coalesce stays per-zone.
3. **Slice C3 — per-store page size at create.** A store declares `page_log2` (within `[min,max]`);
   its pages bind to a zone of that size (shared); the public create API + catalog wiring. Test: two
   stores at different page sizes coexist in one file, each reads/writes correctly and concurrently;
   an out-of-range page size is rejected.

Sequenced after ADR-0007 slices A/B. C1 is foundational; C2 adds the concurrency-critical allocator;
C3 exposes it to callers.

## Risks

- The deepest change in the pager: 13 `phys_offset` sites plus the free list and append path. Mitigated
  by keeping `page_mode 0` the unchanged default and gating everything behind the feature flag.
- Crash-consistency of the zone table — handled by the published-after-sync, CRC-protected region
  (same contract as the write-set ring).
- Concurrency correctness under N writers — the primary design axis above; each slice ships a
  multi-writer / fault-injection test, not just a single-threaded one.
- Integer-overflow of `base_byte + local * page_size` — bounded page sizes and zone counts keep it
  within `uint64_t`; asserted and tested.

## Decisions (resolved 2026-11-30)

- **FORK A → header-anchored region** for the zone table (`CDB_REGION_FEATURE_PAGE_ZONES`), reusing
  the write-set-ring mechanism: versioned, CRC-protected, published-after-sync, growable.
- **FORK B → share a zone by page-size class** — stores of the same page size share a zone; the
  per-zone free list keeps writers in different zones contention-free.
- **FORK C → land C1 (zoned resolution) first**, then C2 (per-zone concurrency-safe allocator) and C3
  (per-store page-size API) as separate reviewed slices.
