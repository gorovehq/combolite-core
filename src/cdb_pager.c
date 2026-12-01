/* Pager: copy-on-write anchor map, append allocation, sequence reservation
 * and the free-space list (spec 1.7, 3.2, 3.5, 12.1, 14.7).
 *
 * How it fits together, for a first-time reader:
 *
 * - The rest of the engine never sees physical file positions. It works with
 *   "logical page IDs" (lids), small integers handed out by cdb_pager_alloc.
 * - The anchor map is a tree of pages that translates a lid into the
 *   physical page number where that page currently lives. Leaves hold one
 *   entry per lid; interior nodes hold the physical numbers of their children.
 * - Nothing that the last commit can still see is ever overwritten. A changed
 *   page is written to a new physical page (copy-on-write), and the old one
 *   is put on the free-space list. Only when the file header is committed
 *   does the new state become the one a reader or a recovery will see. A crash
 *   before that leaves the previous committed state intact.
 * - Every anchor-map node and the free-space list are stored twice (a
 *   "primary" and a "mirror" copy) so one damaged page cannot lose them.
 * - Anchor-map nodes are cached in memory, in a fixed set of slots supplied by
 *   the caller (no heap). A node changed since the last commit is "dirty" and
 *   must stay in the cache until the commit writes it out.
 *
 * Physical page numbers count whole pages from the start of the file. Page 0
 * and the pages holding the header slots and location 0 are never data pages,
 * so a physical number of 0 is used to mean "none". */
#include <string.h>

#include "combolite/cdb_crypto.h"
#include "cdb_crc32c.h"
#include "cdb_endian.h"
#include "cdb_pager.h"
#include "cdb_perf.h"

#ifdef CDB_PERF_COUNTERS
#include <stdlib.h> /* getenv: commit-path chaos lever (bench/gate only) */
/* TU-local work counters for the cdb_pager logical->physical resolve path (#107
 * slice 1). Caller-/TU-owned POD, no heap; present only under the bench/gate flag. */
static cdb_perf_counters g_pager_pc;

const cdb_perf_counters *cdb_pager_perf_read(void)
{
    return &g_pager_pc;
}

void cdb_pager_perf_reset(void)
{
    memset(&g_pager_pc, 0, sizeof g_pager_pc);
}
#endif

/* Anchor-map page payload: an 8-byte node header (level, flags), then for
 * the root a 32-byte area (next logical ID, free-space chain roots), then
 * the entries. Layout in spec 14.7.6. */
#define NODE_HDR 8u
#define ROOT_AREA 32u
#define NODE_FLAG_ROOT 0x01u
#define MAX_DEPTH                                                                  \
    8u /* most levels the anchor map may have; deeper trees are treated as corrupt \
        */

/* Free-space page payload: count, reserved, next page, then extents
 * (spec 14.7.7). */
#define FREE_HDR 16u
#define MAX_CHAIN 1000000u /* loop guard: a chain longer than this is assumed to be a cycle */

#define LOCATION0_SLOTS_BYTES 1024u /* two 512-byte catalog root slots (spec 14.3.1) */

static uint64_t round_up(uint64_t v, uint64_t unit)
{
    return (v + unit - 1) / unit * unit;
}

/* -------------------------------------------------------- small helpers */

/* Physical addresses on disk are 8 bytes in a 64-bit file and 4 bytes in a
 * 32-bit or compact file (spec 14.7.2, 14.7.3). These two helpers hide that
 * difference and apply the file's byte order. */
static void store_addr(const cdb_pager *p, uint8_t *at, uint64_t v)
{
    if (p->addr_width == 8)
        cdb_store_u64(at, v, p->order);
    else
        cdb_store_u32(at, (uint32_t)v, p->order);
}

static uint64_t load_addr(const cdb_pager *p, const uint8_t *at)
{
    return p->addr_width == 8 ? cdb_load_u64(at, p->order) : cdb_load_u32(at, p->order);
}

/* Byte offset of the payload inside a page: the payload starts after the
 * common page header and the store ID slot (spec 14.2.7). */
static size_t payload_off(const cdb_pager *p)
{
    return cdb_page_payload_offset(p->fmt);
}

/* Size of one anchor-map leaf entry: the physical address, then page size
 * (1 byte), state (1 byte) and extent length (2 bytes) (spec 14.7.2). */
static size_t entry_size(const cdb_pager *p)
{
    return p->addr_width + 4u;
}

/* Nodes are named by (level, number): level 0 is the leaves, and number is
 * the node's position from the left within its level. The root is the only
 * node on the top level, so it is always number 0 there. */
static int node_is_root(const cdb_pager *p, unsigned level, uint64_t number)
{
    return level == p->depth - 1 && number == 0;
}

/* Byte offset, within a node's page image, of its first entry. The root has
 * the extra 32-byte area (next lid and free-list roots) before its entries. */
static size_t entries_off(const cdb_pager *p, int is_root)
{
    return payload_off(p) + NODE_HDR + (is_root ? ROOT_AREA : 0u);
}

/* Number of logical IDs a tree of the given depth can address. */
static uint64_t tree_capacity(const cdb_pager *p, unsigned depth)
{
    uint64_t cap;
    unsigned i;
    /* A one-level tree is a single root that is also a leaf. */
    if (depth == 1)
        return p->root_leaf_fan;
    /* Otherwise: the root's children, times each middle level's fan-out,
     * times the entries per leaf. Saturate instead of overflowing. */
    cap = (uint64_t)p->root_inner_fan * p->leaf_fan;
    for (i = 2; i < depth; i++) {
        if (cap > UINT64_MAX / p->inner_fan)
            return UINT64_MAX;
        cap *= p->inner_fan;
    }
    return cap;
}

/* -------------------------------------------------------- zone table (ADR-0008 C1) */

/* Functional core for zoned-file resolution: pure, no I/O, reentrant over an
 * immutable snapshot. This is what makes concurrent resolution lock-free and
 * trivially correct -- the search and multiply touch only read-only bytes.
 *
 * On-disk zone table ("CZ01"): a self-describing, CRC-protected byte image (not
 * a sealed page frame), mirroring the write-set-ring region so it reads verbatim
 * from the committed header snapshot. Layout (fields in the file's byte order):
 *
 *   0  magic "CZ01"                           (4)
 *   4  zone_count u16  (1..CDB_PAGER_ZONE_MAX) (2)
 *   6  pad u16 (=0)                            (2)
 *   8  entries[zone_count] x 28:
 *        first_phys u64, npages u64, base_byte u64, page_log2 u8, pad[3]=0
 *   .. crc32c u32 over bytes [0, crc_off)      (4)
 *
 * CDB_PAGER_ZONE_MAX keeps the whole table <= 8 + 8*28 + 4 = 236 bytes (one
 * page), so it reads without mapping the file (microcontroller-safe) and the
 * bounded page sizes keep every resolve multiply inside uint64_t. */
#define ZONE_MAGIC_0 'C'
#define ZONE_MAGIC_1 'Z'
#define ZONE_MAGIC_2 '0'
#define ZONE_MAGIC_3 '1'
#define ZONE_HDR_BYTES 8u
#define ZONE_ENTRY_BYTES 28u
#define ZONE_CRC_BYTES 4u

/* Bytes a table of count zones occupies. */
static size_t zone_table_len(unsigned count)
{
    return ZONE_HDR_BYTES + (size_t)count * ZONE_ENTRY_BYTES + ZONE_CRC_BYTES;
}

/* Overflow-checked span of a zone: npages pages of 1<<page_log2 bytes starting
 * at base_byte. Returns 1 and sets *end_byte to base_byte + span when both the
 * span and the sum stay within uint64_t; 0 otherwise (CWE-190 guard, AC7). */
static int zone_mul_ok(uint64_t npages, uint8_t page_log2, uint64_t base_byte, uint64_t *end_byte)
{
    uint64_t psize = (uint64_t)1 << page_log2;
    uint64_t span;
    if (npages == 0)
        return 0;
    if (npages > UINT64_MAX / psize)
        return 0; /* npages * psize would overflow */
    span = npages * psize;
    if (base_byte > UINT64_MAX - span)
        return 0; /* base_byte + span would overflow */
    *end_byte = base_byte + span;
    return 1;
}

size_t cdb_pager_zone_table_encode(uint8_t *out, size_t cap, const cdb_zone *zones, unsigned count,
                                   cdb_byte_order order)
{
    size_t len, body, i;
    if (out == NULL || zones == NULL || count == 0 || count > CDB_PAGER_ZONE_MAX)
        return 0;
    len = zone_table_len(count);
    if (cap < len)
        return 0;
    memset(out, 0, len);
    out[0] = ZONE_MAGIC_0;
    out[1] = ZONE_MAGIC_1;
    out[2] = ZONE_MAGIC_2;
    out[3] = ZONE_MAGIC_3;
    cdb_store_u16(out + 4, (uint16_t)count, order); /* bytes 6..7 (pad) stay zero */
    for (i = 0; i < count; i++) {
        uint8_t *e = out + ZONE_HDR_BYTES + i * ZONE_ENTRY_BYTES;
        cdb_store_u64(e, zones[i].first_phys, order);
        cdb_store_u64(e + 8, zones[i].npages, order);
        cdb_store_u64(e + 16, zones[i].base_byte, order);
        e[24] = zones[i].page_log2; /* bytes 25..27 (pad) stay zero */
    }
    body = ZONE_HDR_BYTES + (size_t)count * ZONE_ENTRY_BYTES;
    cdb_store_u32(out + body, cdb_crc32c(out, body), order);
    return len;
}

/* Parses and verifies a zone-table image into an immutable snapshot. Every
 * failure fails closed with CDB_E_CORRUPT and never a half-built snapshot: the
 * CRC, the bound on zone_count, the per-zone page-size bound, strict order and
 * contiguity, the header-derived zone 0, and the overflow bound are all checked
 * before the table is trusted. default_page_log2 is the header's default: zone 0
 * must match it (header-derivable, ADR-0008 D1). */
static cdb_status zone_table_decode(const uint8_t *in, size_t len, cdb_byte_order order,
                                    uint8_t default_page_log2, cdb_zone_snapshot *out)
{
    unsigned count, i;
    uint64_t next_phys = 0, next_byte = 0;
    size_t body;

    if (in == NULL || out == NULL || len < zone_table_len(1))
        return CDB_E_CORRUPT;
    if (in[0] != ZONE_MAGIC_0 || in[1] != ZONE_MAGIC_1 || in[2] != ZONE_MAGIC_2
        || in[3] != ZONE_MAGIC_3)
        return CDB_E_CORRUPT;
    count = cdb_load_u16(in + 4, order);
    if (count == 0 || count > CDB_PAGER_ZONE_MAX)
        return CDB_E_CORRUPT; /* bounded entry count (AC9) */
    if (len != zone_table_len(count))
        return CDB_E_CORRUPT;
    if (cdb_load_u16(in + 6, order) != 0)
        return CDB_E_CORRUPT; /* reserved pad must be zero */
    body = ZONE_HDR_BYTES + (size_t)count * ZONE_ENTRY_BYTES;
    if (cdb_load_u32(in + body, order) != cdb_crc32c(in, body))
        return CDB_E_CORRUPT; /* torn / tampered table (AC4) */

    memset(out, 0, sizeof *out);
    for (i = 0; i < count; i++) {
        const uint8_t *e = in + ZONE_HDR_BYTES + i * ZONE_ENTRY_BYTES;
        cdb_zone *z = &out->z[i];
        uint64_t end_byte;
        z->first_phys = cdb_load_u64(e, order);
        z->npages = cdb_load_u64(e + 8, order);
        z->base_byte = cdb_load_u64(e + 16, order);
        z->page_log2 = e[24];
        if (e[25] != 0 || e[26] != 0 || e[27] != 0)
            return CDB_E_CORRUPT;
        if (z->page_log2 < CDB_PAGER_ZONE_PAGE_LOG2_MIN
            || z->page_log2 > CDB_PAGER_ZONE_PAGE_LOG2_MAX)
            return CDB_E_CORRUPT;
        /* Strictly ordered, contiguous and non-overlapping; base_byte must equal
         * the running cumulative offset, so the precomputation cannot lie. */
        if (z->first_phys != next_phys || z->base_byte != next_byte)
            return CDB_E_CORRUPT;
        if (!zone_mul_ok(z->npages, z->page_log2, z->base_byte, &end_byte))
            return CDB_E_CORRUPT; /* overflow bound (AC7) */
        next_phys = z->first_phys + z->npages;
        if (next_phys < z->first_phys)
            return CDB_E_CORRUPT; /* phys-count wrap */
        next_byte = end_byte;
    }
    /* Zone 0 is header-derivable (ADR-0008 D1): the region page lives here and
     * is resolved by the uniform rule before the table is parsed. */
    if (out->z[0].first_phys != 0 || out->z[0].base_byte != 0
        || out->z[0].page_log2 != default_page_log2)
        return CDB_E_CORRUPT;
    out->count = count;
    out->zoned = CDB_LAYOUT_ZONED;
    return CDB_OK;
}

/* Binary-searches the ordered zone table for the zone containing phys. O(log z),
 * read-only, no lock. Returns NULL when phys falls in no zone. */
static const cdb_zone *zone_for_phys(const cdb_zone_snapshot *s, uint64_t phys)
{
    unsigned lo = 0, hi = s->count;
    while (lo < hi) {
        unsigned mid = lo + (hi - lo) / 2u;
        const cdb_zone *z = &s->z[mid];
        if (phys < z->first_phys)
            hi = mid;
        else if (phys >= z->first_phys + z->npages)
            lo = mid + 1u;
        else
            return z;
    }
    return NULL;
}

/* Resolves phys to a byte offset through the zone table. Returns 1 and sets
 * *byte on success, 0 when phys is outside every zone. The multiply is bounded
 * (local < npages, and base_byte + npages*(1<<page_log2) was validated at
 * decode), so it cannot overflow uint64_t. */
static int zone_resolve(const cdb_zone_snapshot *s, uint64_t phys, uint64_t *byte)
{
    const cdb_zone *z = zone_for_phys(s, phys);
    if (z == NULL)
        return 0;
    *byte = z->base_byte + (phys - z->first_phys) * ((uint64_t)1 << z->page_log2);
    return 1;
}

/* Byte offset in the file of physical page number phys. For a uniform file this
 * is the O(1) fast path phys * page_size (byte-for-byte unchanged). For a zoned
 * file it resolves through the published immutable snapshot, lock-free; a phys
 * outside every zone yields UINT64_MAX so the ensuing read/program fails closed
 * rather than mis-resolving. */
static uint64_t phys_offset(const cdb_pager *p, uint64_t phys)
{
    uint64_t byte;
    if (!p->zones.zoned)
        return phys * (uint64_t)p->page_size;
    if (zone_resolve(&p->zones, phys, &byte))
        return byte;
    return UINT64_MAX;
}

/* -------------------------------------------------------- sequences */

/* Hands out the next page sequence number, first making a new reservation
 * block durable whenever the current one is used up (spec 12.1).
 *
 * Why: every page write carries a sequence number that must be unique across
 * the whole file, forever (it will feed the encryption nonce, and it is how
 * the pager tells new pages from committed ones). Recording the high-water
 * mark in the header *before* using numbers below it means that after a
 * crash, numbering resumes above anything that may already be on disk. */
static cdb_status next_seq(cdb_pager *p, uint64_t *seq)
{
    /* Block used up: durably raise the mark by one block first. */
    if (p->next_seq >= p->seq_hwm) {
        uint64_t hwm = p->next_seq + CDB_SEQ_RESERVE_BLOCK;
        cdb_status s = cdb_header_checkpoint(&p->st, &p->hs, hwm, p->hs.record.commit_hwm);
        if (s != CDB_OK)
            return s;
        p->seq_hwm = hwm;
    }
    *seq = p->next_seq++;
    return CDB_OK;
}

/* Whether space freed by the commit with sequence freed may be written now.
 * Pages freed by the latest commit stay untouched: the previous header
 * slot's state may still reference them (spec 1.9, 3.5). Nor is space reused
 * that a state another process still reads may reference (spec 5.9.7). */
static int reusable(const cdb_pager *p, uint64_t freed)
{
    return freed < p->hs.record.committed_seq && (p->reuse_below == 0 || freed < p->reuse_below);
}

/* -------------------------------------------------------- zone-aware allocation (ADR-0008 C2)
 *
 * C1 shipped zoned *resolution*; allocation was still global (one free_list +
 * one append_point every writer shared). C2 makes allocation zone-aware and,
 * crucially, zone-INDEPENDENT: an allocation for zone A reads and mutates only
 * zone A's slice of the (unchanged on-disk) free list and only zone A's used
 * frontier uf[A], so it never scans, consumes or coalesces zone B's free
 * space. That is the independence property this slice exists for -- it removes
 * the shared hot structure that serialised unrelated writers and manufactured
 * cross-zone false conflicts in the commit/write-set path (#60). It is NOT a
 * new lock and NOT lock-free multi-thread allocation: the model stays
 * single-writer-baton (one writer at a time); C1 resolution stays lock-free.
 *
 * A uniform (page_mode==0) file has no zones: every zone-aware path branches to
 * the original global body, so uniform allocation is byte-for-byte unchanged.
 *
 * DEFER-NOTE (C3): a store cannot yet pick a page size; the allocation target
 * zone is set directly via cdb_pager_alloc_target. The per-store page-size
 * create API that selects a zone from a store's page size is C3. */

/* The sub-range [*lo, *hi) of the sorted free list whose extents belong to zone
 * zi -- i.e. whose start lies in [first_phys, first_phys+npages). Zones are
 * contiguous and non-overlapping and (by free_push's straddle guard) a free
 * extent never crosses a boundary, so this slice is exactly zone zi's free
 * space, found by two binary searches. O(log n), read-only. */
static void zone_free_view(const cdb_pager *p, unsigned zi, size_t *lo, size_t *hi)
{
    uint64_t z0 = p->zones.z[zi].first_phys;
    uint64_t z1 = z0 + p->zones.z[zi].npages;
    size_t a, b, L, R;
    for (L = 0, R = p->free_len; L < R;) {
        size_t m = L + (R - L) / 2u;
        if (p->cfg.free_list[m].start < z0)
            L = m + 1u;
        else
            R = m;
    }
    a = L;
    for (R = p->free_len; L < R;) {
        size_t m = L + (R - L) / 2u;
        if (p->cfg.free_list[m].start < z1)
            L = m + 1u;
        else
            R = m;
    }
    b = L;
    *lo = a;
    *hi = b;
}

/* Whether phys is the first page of a zone other than zone 0: the junctions
 * free_push must never coalesce across. Zone 0 starts at 0 and is not a coalesce
 * barrier. Always 0 for a uniform file, so the free-list guards below are inert
 * there (AC9). */
static int at_zone_boundary(const cdb_pager *p, uint64_t phys)
{
    unsigned i;
    if (!p->zones.zoned)
        return 0;
    for (i = 1; i < p->zones.count; i++)
        if (p->zones.z[i].first_phys == phys)
            return 1;
    return 0;
}

/* The page-size class (log2) of the zone that owns physical page phys -- the
 * value an anchor leaf must record so the read-path zone_check (AC5) agrees with
 * the zone the page was allocated from (ADR-0008 C2: zone-aware allocation must
 * label its pages with the target zone's size class, not the file default). For
 * a uniform file every page is the default size. A phys in no zone falls back to
 * the default; allocation only ever hands back an in-zone phys, and the
 * authoritative rejection of a genuine mis-placement stays with zone_check. */
static uint8_t zone_log2_at(const cdb_pager *p, uint64_t phys)
{
    unsigned i;
    if (p->zones.zoned) {
        for (i = 0; i < p->zones.count; i++)
            if (phys >= p->zones.z[i].first_phys
                && phys < p->zones.z[i].first_phys + p->zones.z[i].npages)
                return p->zones.z[i].page_log2;
    }
    return (uint8_t)p->hs.record.default_page_log2;
}

/* Whether [start, start+len) would cross a zone boundary (a boundary strictly
 * inside the span). A single page cannot; a run never should, because
 * alloc_phys_run_z never spans a zone. Rejected as corruption in free_push.
 * Inert for a uniform file. */
static int range_straddles_boundary(const cdb_pager *p, uint64_t start, uint64_t len)
{
    unsigned i;
    if (!p->zones.zoned)
        return 0;
    for (i = 1; i < p->zones.count; i++) {
        uint64_t b = p->zones.z[i].first_phys;
        if (b > start && b - start < len)
            return 1;
    }
    return 0;
}

/* Grows the page-size class of zone zi by at least want pages, so a subsequent
 * frontier allocation in the grown zone *gzi succeeds. Two mechanisms, both made
 * durable fault-consistently through C1's publish-after-sync contract (the new
 * zone table becomes visible only once the next commit's step-1 barrier has made
 * it durable, so a crash mid-create leaves the old table and trims the appended
 * pages -> the zone is absent, never partial):
 *
 *  - frontier-extend: when zi is the last zone and its end is the file frontier
 *    (append_point), simply enlarge its npages; no other zone's base_byte moves.
 *  - open-new: otherwise append a brand-new same-class zone at the end of the
 *    current last zone (contiguity), reserving its pages at the file frontier.
 *
 * The region page the publish writes is allocated in zone 0 (may_grow=0), so a
 * grow never re-enters another grow. FAIL-CLOSED: at CDB_PAGER_ZONE_MAX, on an
 * overflow of the span/frontier, or on a publish error -> CDB_E_OUT_OF_BUDGET
 * (or the publish status), with p->zones rolled back. */
static cdb_status zone_grow(cdb_pager *p, unsigned zi, uint64_t want, unsigned *gzi)
{
    cdb_zone_snapshot save = p->zones;
    cdb_zone_snapshot ns = p->zones;
    unsigned last = ns.count - 1u;
    uint8_t cls = ns.z[zi].page_log2;
    uint64_t end_byte;
    uint8_t img[256]; /* >= zone_table_len(CDB_PAGER_ZONE_MAX) = 236 */
    size_t len;
    cdb_status s;

    if (want == 0)
        return CDB_E_OUT_OF_BUDGET;
    if (zi == last && ns.z[zi].first_phys + ns.z[zi].npages == p->append_point) {
        /* Frontier-extend the last zone. */
        uint64_t new_np = ns.z[zi].npages + want;
        if (new_np < ns.z[zi].npages)
            return CDB_E_OUT_OF_BUDGET; /* page-count wrap (CWE-190) */
        if (!zone_mul_ok(new_np, cls, ns.z[zi].base_byte, &end_byte))
            return CDB_E_OUT_OF_BUDGET; /* span overflow */
        ns.z[zi].npages = new_np;
        *gzi = zi;
    } else {
        /* Open a new same-class zone at the end of the current last zone. */
        unsigned ni = ns.count;
        uint64_t total = ns.z[last].first_phys + ns.z[last].npages;
        uint64_t base;
        if (ni >= CDB_PAGER_ZONE_MAX)
            return CDB_E_OUT_OF_BUDGET; /* zone table full: fail closed, never reuse */
        if (total < ns.z[last].first_phys)
            return CDB_E_OUT_OF_BUDGET;
        if (!zone_mul_ok(ns.z[last].npages, ns.z[last].page_log2, ns.z[last].base_byte, &base))
            return CDB_E_OUT_OF_BUDGET;
        if (!zone_mul_ok(want, cls, base, &end_byte))
            return CDB_E_OUT_OF_BUDGET;
        ns.z[ni].first_phys = total;
        ns.z[ni].npages = want;
        ns.z[ni].base_byte = base;
        ns.z[ni].page_log2 = cls;
        ns.count = ni + 1u;
        *gzi = ni;
    }

    len = cdb_pager_zone_table_encode(img, sizeof img, ns.z, ns.count, p->order);
    if (len == 0)
        return CDB_E_OUT_OF_BUDGET;
    p->zones = ns; /* publish reads only zone 0, unchanged, so this is safe either way */
    if (*gzi == ns.count - 1u && *gzi != zi) {
        /* New zone: its frontier starts empty at its first page, and the file
         * frontier must cover up to it so its pages sit above append_point. */
        p->uf[*gzi] = ns.z[*gzi].first_phys;
        if (p->append_point < ns.z[*gzi].first_phys)
            p->append_point = ns.z[*gzi].first_phys;
    }
    s = cdb_pager_zones_publish(p, img, len);
    if (s != CDB_OK) {
        p->zones = save; /* uncommitted; a reopen recovers the old committed table */
        return s;
    }
    return CDB_OK;
}

/* Carves one physical page from zone zi: the lowest reusable free page in zone
 * zi's slice, else the zone's frontier, else (may_grow) grow the zone. For a
 * uniform file this is the original global body (lowest reusable free page, else
 * append_point++), byte-for-byte, and may_grow is irrelevant.
 *
 * FAIL-CLOSED: a target zone index out of range is corruption; an exhausted zone
 * with may_grow==0 (the metadata/commit path, which must never open a zone and
 * so never re-enter a commit) returns CDB_E_OUT_OF_BUDGET exactly as the
 * pre-slice list-full path. */
static cdb_status alloc_phys_z(cdb_pager *p, unsigned zi, int may_grow, uint64_t *phys)
{
    size_t i, lo, hi;
    uint64_t zend;

    if (!p->zones.zoned) {
        /* Original body: the list is sorted by start, so the first eligible
         * extent holds the lowest reusable page. */
        for (i = 0; i < p->free_len; i++) {
            cdb_free_extent *x = &p->cfg.free_list[i];
            if (reusable(p, x->freed_seq)) {
                uint64_t ph = x->start;
                x->start++;
                if (--x->len == 0) {
                    memmove(x, x + 1, (p->free_len - i - 1) * sizeof *x);
                    p->free_len--;
                }
                *phys = ph;
                return CDB_OK;
            }
        }
        *phys = p->append_point++;
        return CDB_OK;
    }

    if (zi >= p->zones.count)
        return CDB_E_CORRUPT;
    zone_free_view(p, zi, &lo, &hi);
    for (i = lo; i < hi; i++) {
        cdb_free_extent *x = &p->cfg.free_list[i];
        if (reusable(p, x->freed_seq)) {
            uint64_t ph = x->start;
            x->start++;
            if (--x->len == 0) {
                memmove(x, x + 1, (p->free_len - i - 1) * sizeof *x);
                p->free_len--;
            }
            *phys = ph;
            return CDB_OK;
        }
    }
    zend = p->zones.z[zi].first_phys + p->zones.z[zi].npages;
    if (p->uf[zi] < zend) {
        *phys = p->uf[zi]++;
        if (p->uf[zi] > p->append_point)
            p->append_point = p->uf[zi];
        return CDB_OK;
    }
    if (may_grow) {
        unsigned gzi;
        cdb_status s = zone_grow(p, zi, 1u, &gzi);
        if (s != CDB_OK)
            return s;
        zend = p->zones.z[gzi].first_phys + p->zones.z[gzi].npages;
        if (p->uf[gzi] < zend) {
            *phys = p->uf[gzi]++;
            if (p->uf[gzi] > p->append_point)
                p->append_point = p->uf[gzi];
            return CDB_OK;
        }
        return CDB_E_OUT_OF_BUDGET;
    }
    return CDB_E_OUT_OF_BUDGET;
}

/* Carves a contiguous run of npages from zone zi: the first reusable free run in
 * the zone's slice large enough (split at the front), else the zone frontier,
 * else (may_grow) grow the zone. The run never spans a zone boundary. Uniform
 * files take the original global body. */
static cdb_status alloc_phys_run_z(cdb_pager *p, unsigned zi, int may_grow, uint32_t npages,
                                   uint64_t *base)
{
    size_t i, lo, hi;
    uint64_t zend;

    if (!p->zones.zoned) {
        for (i = 0; i < p->free_len; i++) {
            cdb_free_extent *x = &p->cfg.free_list[i];
            if (reusable(p, x->freed_seq) && x->len >= npages) {
                *base = x->start;
                x->start += npages;
                x->len -= npages;
                if (x->len == 0) {
                    memmove(x, x + 1, (p->free_len - i - 1) * sizeof *x);
                    p->free_len--;
                }
                return CDB_OK;
            }
        }
        *base = p->append_point;
        p->append_point += npages;
        return CDB_OK;
    }

    if (zi >= p->zones.count)
        return CDB_E_CORRUPT;
    zone_free_view(p, zi, &lo, &hi);
    for (i = lo; i < hi; i++) {
        cdb_free_extent *x = &p->cfg.free_list[i];
        if (reusable(p, x->freed_seq) && x->len >= npages) {
            *base = x->start;
            x->start += npages;
            x->len -= npages;
            if (x->len == 0) {
                memmove(x, x + 1, (p->free_len - i - 1) * sizeof *x);
                p->free_len--;
            }
            return CDB_OK;
        }
    }
    zend = p->zones.z[zi].first_phys + p->zones.z[zi].npages;
    if (zend - p->uf[zi] >= npages) {
        *base = p->uf[zi];
        p->uf[zi] += npages;
        if (p->uf[zi] > p->append_point)
            p->append_point = p->uf[zi];
        return CDB_OK;
    }
    if (may_grow) {
        unsigned gzi;
        cdb_status s = zone_grow(p, zi, npages, &gzi);
        if (s != CDB_OK)
            return s;
        zend = p->zones.z[gzi].first_phys + p->zones.z[gzi].npages;
        if (zend - p->uf[gzi] >= npages) {
            *base = p->uf[gzi];
            p->uf[gzi] += npages;
            if (p->uf[gzi] > p->append_point)
                p->append_point = p->uf[gzi];
            return CDB_OK;
        }
        return CDB_E_OUT_OF_BUDGET;
    }
    return CDB_E_OUT_OF_BUDGET;
}

/* Physical page for a new data write: from the current allocation-target zone
 * (p->alloc_zi, 0 for a uniform file), growing that zone if it is full. */
static cdb_status alloc_phys(cdb_pager *p, uint64_t *phys)
{
    return alloc_phys_z(p, p->alloc_zi, 1, phys);
}

void cdb_pager_set_crypto(cdb_pager *p, unsigned aead_alg, const uint8_t *master_key,
                          const uint8_t *integrity_key, cdb_pager_key_fn domain_key_fn,
                          void *domain_key_ctx)
{
    if (p == NULL)
        return;
    p->aead_alg = (uint8_t)aead_alg;
    if (master_key != NULL) {
        memcpy(p->master_key, master_key, 32);
        p->has_master_key = 1;
    } else {
        p->has_master_key = 0;
    }
    if (integrity_key != NULL) {
        memcpy(p->integrity_key, integrity_key, 32);
        p->has_integrity_key = 1;
    } else {
        p->has_integrity_key = 0;
    }
    p->domain_key_fn = domain_key_fn;
    p->domain_key_ctx = domain_key_ctx;
}

void cdb_pager_set_session(cdb_pager *p, uint16_t slot,
                           cdb_status (*salt_assign)(void *ctx, uint16_t *index),
                           cdb_status (*precommit)(void *ctx, uint64_t commit_seq, int salt_used),
                           void *ctx)
{
    p->sess.slot = slot;
    p->sess.salt_assign = salt_assign;
    p->sess.precommit = precommit;
    p->sess.ctx = ctx;
    if (p->sess.ov_seq == 0)
        p->sess.ov_seq = 1;
}

/* The nonce track of a page (spec 14.2.5): the overlay's is 0xFFFE and the
 * slot, the archive's 0xFFFFFFFF. */
static uint32_t page_track(const cdb_pager *p, int overlay)
{
    return overlay ? (0xFFFEu << 16) | (uint32_t)p->sess.slot : CDB_TRACK_ARCHIVE_PAGE;
}

/* Seals buf with h. An encrypted page names its salt (spec 14.2.8): an
 * overlay page the overlay's own, an archive page the session's index in
 * the salt table, assigned at the first such page since the last commit.
 *
 * The encrypt-on-write hook is gated purely on the caller's h->domain_id
 * (#72 CR5): domain_id == 0 takes the legacy CRC32C/tamper-evident path,
 * byte-for-byte as before, so the mechanism is inert for every existing
 * store. #72 CR5 Slice A DEFER: no data model's create path sets a non-zero
 * domain_id yet (document, table, link, time-series, vector) — that per-model
 * wiring is the following CR5 slices (see docs/BACKLOG.md). The transient
 * per-page key lives only in key_buf and is wiped on every return path. */
/* Seals buf with h over a frame of span bytes (one page, or a whole extent of
 * npages*page_size). All the key, salt and track logic is the same as a single
 * page; only the sealed length differs, so a single header and trailer cover
 * the whole span as one unit (ADR-0007 Slice B). */
static cdb_status pager_seal_span(cdb_pager *p, uint8_t *buf, cdb_page_header *h, int overlay,
                                  size_t span)
{
    const uint8_t *key = NULL;
    uint8_t key_buf[32];
    unsigned aead_alg = CDB_AEAD_NONE;
    cdb_status s;

    h->salt_index = 0;
    if (h->domain_id > 0 && p->aead_alg != CDB_AEAD_NONE) {
        if (overlay) {
            h->salt_index = CDB_SALT_INDEX_FILE;
        } else {
            if (p->salt_index == 0) {
                if (p->sess.salt_assign == NULL)
                    return CDB_E_SECURITY;
                if ((s = p->sess.salt_assign(p->sess.ctx, &p->salt_index)) != CDB_OK)
                    return s;
                if (p->salt_index == 0 || p->salt_index == CDB_SALT_INDEX_FILE)
                    return CDB_E_STATE;
            }
            h->salt_index = p->salt_index;
            p->salt_used = 1;
        }
        if (p->domain_key_fn == NULL)
            return CDB_E_SECURITY;
        if ((s = p->domain_key_fn(p->domain_key_ctx, h->domain_id, h->key_version, h->salt_index,
                                  key_buf))
            != CDB_OK)
            return s;
        key = key_buf;
        aead_alg = p->aead_alg;
    } else if ((p->hs.record.layout_flags & CDB_LAYOUT_GOVERNANCE)
               || (h->flags & CDB_PAGE_FLAG_TAMPER_EVIDENT)) {
        if (!p->has_integrity_key)
            return CDB_E_SECURITY;
        h->flags |= CDB_PAGE_FLAG_TAMPER_EVIDENT;
        key = p->integrity_key;
    }

    s = cdb_page_seal_crypto(buf, span, p->fmt, p->order, p->checksum_alg, aead_alg, key,
                             page_track(p, overlay), h);
    cdb_crypto_wipe(key_buf, sizeof key_buf);
    return s;
}

/* Seals a single page: a span of exactly one page. Byte-for-byte the previous
 * behaviour, so the single-page path is unchanged (AC12). */
static cdb_status pager_seal_page(cdb_pager *p, uint8_t *buf, cdb_page_header *h, int overlay)
{
    CDB_PERF_INC(&g_pager_pc, commit_page_seals, 1); /* #113: one page sealed on the write path */
    return pager_seal_span(p, buf, h, overlay, p->page_size);
}

/* Verifies the page in buf and decrypts it when it is encrypted. The
 * header, read without verifying it first, names the domain and salt whose
 * key opens the page; only an overlay page names the overlay's salt.
 *
 * Fail-closed boundary (#72 CR5 Slice A, ADR-002): the on-disk page is
 * attacker-tamperable, so an enclave page (domain_id > 0) whose AEAD tag does
 * not verify is a *security* failure, not a benign corruption. The page codec
 * reports an authentication failure as CDB_E_CORRUPT (its integrity-codec
 * contract, kept for the direct unit tests); here, at the trust boundary that
 * knows the page is encrypted, that result is elevated to CDB_E_SECURITY. A
 * structural decode failure (CDB_E_MALFORMED — e.g. a downgraded salt marker)
 * stays as is; it is already fail-closed and no plaintext is ever returned.
 * The transient domain key in key_buf is wiped on every return path. */
static cdb_status pager_open_span(cdb_pager *p, uint8_t *buf, cdb_page_header *h, int overlay,
                                  size_t span)
{
    const uint8_t *key = NULL;
    uint8_t key_buf[32];
    unsigned aead_alg = CDB_AEAD_NONE;
    int enclave = 0;
    cdb_status s;

    if ((s = cdb_page_peek(buf, span, p->fmt, p->order, h)) != CDB_OK)
        return s;
    if (h->domain_id > 0 && p->aead_alg != CDB_AEAD_NONE) {
        enclave = 1;
        if (h->salt_index == 0 || (h->salt_index == CDB_SALT_INDEX_FILE) != (overlay != 0))
            return CDB_E_MALFORMED;
        if (p->domain_key_fn == NULL)
            return CDB_E_SECURITY;
        if ((s = p->domain_key_fn(p->domain_key_ctx, h->domain_id, h->key_version, h->salt_index,
                                  key_buf))
            != CDB_OK)
            return s;
        key = key_buf;
        aead_alg = p->aead_alg;
    } else if (h->flags & CDB_PAGE_FLAG_TAMPER_EVIDENT) {
        if (!p->has_integrity_key)
            return CDB_E_SECURITY;
        key = p->integrity_key;
    }

    s = cdb_page_open_crypto(buf, span, p->fmt, p->order, p->checksum_alg, aead_alg, key,
                             page_track(p, overlay), h);
    cdb_crypto_wipe(key_buf, sizeof key_buf);
    /* ADR-002: an enclave page that fails authentication fails closed as a
     * security error (never plaintext, never a silent plaintext fallback). */
    if (enclave && s == CDB_E_CORRUPT)
        s = CDB_E_SECURITY;
    return s;
}

/* Opens a single page: a span of exactly one page. Unchanged behaviour. */
static cdb_status pager_open_page(cdb_pager *p, uint8_t *buf, cdb_page_header *h, int overlay)
{
    return pager_open_span(p, buf, h, overlay, p->page_size);
}

/* Seals the image in buf with a fresh sequence number and writes it at phys.
 * buf must be a full page image with the payload already in place; the
 * header and checksum trailer are filled in here. h->write_seq is set. */
static cdb_status write_page_at(cdb_pager *p, uint8_t *buf, cdb_page_header *h, uint64_t phys)
{
    cdb_status s;
    if (p->guard != NULL && (s = p->guard(p->guard_ctx)) != CDB_OK)
        return s;
    if ((s = next_seq(p, &h->write_seq)) != CDB_OK)
        return s;
    if ((s = pager_seal_page(p, buf, h, 0)) != CDB_OK)
        return s;
    return cdb_storage_program(&p->st, phys_offset(p, phys), buf, p->page_size);
}

/* Seals the image in buf as one extent span of span bytes (a single header and
 * trailer over the whole run) with a fresh sequence number, and programs it at
 * physical page phys. The span's physical pages must be freshly allocated (never
 * part of the committed state), so writing them in place is safe, as for an
 * append (ADR-0007 Slice B). h->write_seq is set. */
static cdb_status write_extent_at(cdb_pager *p, uint8_t *buf, cdb_page_header *h, uint64_t phys,
                                  size_t span)
{
    cdb_status s;
    if (p->guard != NULL && (s = p->guard(p->guard_ctx)) != CDB_OK)
        return s;
    if ((s = next_seq(p, &h->write_seq)) != CDB_OK)
        return s;
    if ((s = pager_seal_span(p, buf, h, 0, span)) != CDB_OK)
        return s;
    return cdb_storage_program(&p->st, phys_offset(p, phys), buf, span);
}

/* Grants a run of npages physically-contiguous pages from the current
 * allocation-target zone (p->alloc_zi), carving the first reusable free run in
 * that zone large enough from its front, else the zone frontier, else growing
 * that zone. For a uniform file this is the original global behaviour. The run is
 * contained within one zone (never spanning a boundary). */
static cdb_status alloc_phys_run(cdb_pager *p, uint32_t npages, uint64_t *base)
{
    return alloc_phys_run_z(p, p->alloc_zi, 1, npages, base);
}

/* Seals buf and writes it at page phys of the overlay (spec 5.9.1). The
 * sequence number comes from the session's overlay counter, which no
 * rebase resets: the overlay's nonces never repeat under its salt (14.2.5). */
static cdb_status write_overlay(cdb_pager *p, uint8_t *buf, cdb_page_header *h, uint64_t phys)
{
    cdb_status s;
    if (p->sess.ov_seq == 0)
        p->sess.ov_seq = 1;
    h->write_seq = p->sess.ov_seq++;
    if ((s = pager_seal_page(p, buf, h, 1)) != CDB_OK)
        return s;
    return cdb_storage_program(&p->overlay, phys_offset(p, phys), buf, p->page_size);
}

/* Writes buf to a newly allocated physical page and reports where in *phys. The
 * allocation may fail closed in a zoned file (target zone exhausted and
 * un-growable, or a grow/publish error); it never fails for a uniform file. */
static cdb_status append_page(cdb_pager *p, uint8_t *buf, cdb_page_header *h, uint64_t *phys)
{
    cdb_status s = alloc_phys(p, phys);
    if (s != CDB_OK)
        return s;
    return write_page_at(p, buf, h, *phys);
}

/* Reads physical page phys into buf (page_size bytes), verifies its checksum
 * and checks that it has the expected page type. A page in the reserved area
 * at the start of the file, a page past the end of the file, a bad checksum
 * or the wrong type all report CDB_E_CORRUPT: a structure pointed at it. */
static cdb_status read_page(cdb_pager *p, uint64_t phys, uint8_t *buf, uint16_t type,
                            cdb_page_header *h)
{
    cdb_status s;
    if (phys < p->data_start)
        return CDB_E_CORRUPT;
    if ((s = cdb_storage_read(&p->st, phys_offset(p, phys), buf, p->page_size)) != CDB_OK)
        return s == CDB_E_TRUNCATED ? CDB_E_CORRUPT : s;
    if ((s = pager_open_page(p, buf, h, 0)) != CDB_OK)
        return s;
    return h->type == type && h->payload_len == cdb_page_capacity(p->fmt, p->page_size)
               ? CDB_OK
               : CDB_E_CORRUPT;
}

/* -------------------------------------------------------- free list */

/* Records [start, start+len) as freed by the next commit. The list stays
 * sorted by start. Touching extents merge only when they were freed by the
 * same commit, so no page is ever held back longer than its own freeing
 * commit requires.
 *
 * The extent is tagged with the sequence the *next* commit will have, which
 * is the commit that makes the page unreferenced. Errors: CDB_E_CORRUPT if
 * the range overlaps space already on the list (a double free), and
 * CDB_E_BUFFER_TOO_SMALL if the caller's free_list array is full. */
/* Inserts a reusable physical run [start, start+len) onto the sorted free list
 * with an explicit freed sequence (spec 14.7.4). freed is the commit that freed
 * the run (so reuse waits until that commit is safe); a freed of 0 means "reusable
 * now" -- used by the ADR-0008 C3 flip to donate a new zone 0's reserved-but-unused
 * headroom (pages never written, so immediately reusable) to the free list, so the
 * default-size metadata/commit path keeps finding zone-0 pages after the global
 * append frontier has moved into a higher zone (the C2 "reuse-only headroom" the
 * frontier-recovery note defers). The zone-boundary, overlap and coalescing rules
 * are identical to free_push. */
static cdb_status free_push_at(cdb_pager *p, uint64_t start, uint64_t len, uint64_t freed)
{
    cdb_free_extent *list = p->cfg.free_list;
    size_t i = 0;

    /* Physical page 0 means "no page", so there is nothing to free. */
    if (start == 0 || len == 0)
        return CDB_OK;
    /* ADR-0008 C2: a freed range must belong to exactly one zone. A range that
     * would cross a zone boundary is corruption (a forged/miscomputed extent) --
     * fail closed rather than pollute a zone's free view. Inert for a uniform
     * file (no boundaries). */
    if (range_straddles_boundary(p, start, len))
        return CDB_E_CORRUPT;
    /* Find the insertion point: the first extent starting at or after start. */
    while (i < p->free_len && list[i].start < start)
        i++;
    if ((i > 0 && list[i - 1].start + list[i - 1].len > start)
        || (i < p->free_len && start + len > list[i].start))
        return CDB_E_CORRUPT; /* freeing space that is already free */
    /* Extend the extent just before, if it ends exactly where this starts and
     * was freed by the same commit; then try to absorb the one after too. A merge
     * never spans a zone boundary (ADR-0008 C2), so a per-zone free view stays a
     * contiguous slice of the list; the at_zone_boundary guards are inert for a
     * uniform file, so its coalescing is byte-for-byte as before (AC7/AC9). */
    if (i > 0 && list[i - 1].freed_seq == freed && list[i - 1].start + list[i - 1].len == start
        && !at_zone_boundary(p, start)) {
        list[i - 1].len += len;
        if (i < p->free_len && list[i].freed_seq == freed
            && list[i - 1].start + list[i - 1].len == list[i].start
            && !at_zone_boundary(p, list[i].start)) {
            list[i - 1].len += list[i].len;
            memmove(&list[i], &list[i + 1], (p->free_len - i - 1) * sizeof *list);
            p->free_len--;
        }
        return CDB_OK;
    }
    /* Extend the extent just after backwards, under the same condition. */
    if (i < p->free_len && list[i].freed_seq == freed && start + len == list[i].start
        && !at_zone_boundary(p, list[i].start)) {
        list[i].start = start;
        list[i].len += len;
        return CDB_OK;
    }
    /* No merge possible: insert a new extent at position i. */
    if (p->free_len >= p->cfg.free_cap)
        return CDB_E_BUFFER_TOO_SMALL;
    memmove(&list[i + 1], &list[i], (p->free_len - i) * sizeof *list);
    list[i].start = start;
    list[i].len = len;
    list[i].freed_seq = freed;
    p->free_len++;
    return CDB_OK;
}

/* Frees [start, start+len), reusable once the commit that freed it is safe. */
static cdb_status free_push(cdb_pager *p, uint64_t start, uint64_t len)
{
    return free_push_at(p, start, len, p->hs.record.committed_seq + 1);
}

/* Extents that are reusable now are reusable for good: mark them 0
 * ("reusable") and merge touching extents that share a sequence
 * (spec 14.7.4). This keeps the list short. Compacts the list in place. */
static void free_normalize(cdb_pager *p)
{
    cdb_free_extent *list = p->cfg.free_list;
    size_t i, out = 0;
    for (i = 0; i < p->free_len; i++) {
        cdb_free_extent x = list[i];
        if (reusable(p, x.freed_seq))
            x.freed_seq = 0;
        /* Coalesce touching extents that share a sequence, but never across a
         * zone boundary (ADR-0008 C2), so a free extent stays within one zone.
         * The guard is inert for a uniform file (AC9). */
        if (out > 0 && list[out - 1].freed_seq == x.freed_seq
            && list[out - 1].start + list[out - 1].len == x.start
            && !at_zone_boundary(p, x.start))
            list[out - 1].len += x.len;
        else
            list[out++] = x;
    }
    p->free_len = out;
}

/* One stored extent: start and length (address width each), then the 8-byte
 * freeing sequence (spec 14.7.4). */
static size_t free_entry_size(const cdb_pager *p)
{
    return 2u * p->addr_width + 8u;
}

/* How many extents fit on one free-space page. */
static size_t free_per_page(const cdb_pager *p)
{
    return (cdb_page_capacity(p->fmt, p->page_size) - FREE_HDR) / free_entry_size(p);
}

/* Loads the chain rooted at root into the in-memory list. Each page is
 * verified; any bad page fails the whole load with CDB_E_CORRUPT, so the
 * caller can fall back to the mirror chain. root 0 means an empty list.
 * Uses p->scratch. */
static cdb_status load_free_chain(cdb_pager *p, uint64_t root)
{
    uint64_t phys = root;
    unsigned guard = 0;
    p->free_len = 0;
    while (phys != 0) {
        cdb_page_header h;
        const uint8_t *pl;
        uint32_t count, i;
        cdb_status s;
        if (++guard > MAX_CHAIN)
            return CDB_E_CORRUPT;
        if ((s = read_page(p, phys, p->scratch, CDB_PAGE_TYPE_FREE_SPACE, &h)) != CDB_OK)
            return s;
        pl = p->scratch + payload_off(p);
        count = cdb_load_u32(pl, p->order);
        if (count > free_per_page(p))
            return CDB_E_CORRUPT;
        for (i = 0; i < count; i++) {
            const uint8_t *e = pl + FREE_HDR + i * free_entry_size(p);
            if (p->free_len >= p->cfg.free_cap)
                return CDB_E_BUFFER_TOO_SMALL;
            p->cfg.free_list[p->free_len].start = load_addr(p, e);
            p->cfg.free_list[p->free_len].len = load_addr(p, e + p->addr_width);
            p->cfg.free_list[p->free_len].freed_seq =
                cdb_load_u64(e + 2u * p->addr_width, p->order);
            p->free_len++;
        }
        /* The next-page link is always 8 bytes, even in a 32-bit file. */
        phys = cdb_load_u64(pl + 8, p->order);
    }
    return CDB_OK;
}

/* The pages of the previous chain are freed by this commit. A damaged chain
 * stops the walk; its remaining pages are simply not reclaimed. Losing a few
 * pages of space is preferred to failing the commit. Uses p->scratch. */
static cdb_status free_old_chain(cdb_pager *p, uint64_t root)
{
    uint64_t phys = root;
    unsigned guard = 0;
    while (phys != 0 && ++guard <= MAX_CHAIN) {
        cdb_page_header h;
        uint64_t next;
        cdb_status s;
        if (read_page(p, phys, p->scratch, CDB_PAGE_TYPE_FREE_SPACE, &h) != CDB_OK)
            break;
        next = cdb_load_u64(p->scratch + payload_off(p) + 8, p->order);
        if ((s = free_push(p, phys, 1)) != CDB_OK)
            return s;
        phys = next;
    }
    return CDB_OK;
}

/* Writes the list as two chains, primary and mirror. All chain pages are
 * allocated first; taking them can only shorten the list, so it then fits.
 * Spare pages are written as empty links and freed by the next commit.
 * (spec 14.7.7, 14.7.8.) On success p->free_root and p->free_mirror name the
 * first page of each chain, or 0 when the list is empty. Uses p->scratch. */
static cdb_status write_free_chains(cdb_pager *p)
{
    size_t per = free_per_page(p);
    size_t n = (p->free_len + per - 1) / per; /* pages per chain, from the current length */
    size_t copy, i;

    if (n > CDB_PAGER_CHAIN_MAX)
        return CDB_E_BUFFER_TOO_SMALL; /* compact to shorten the list */
    /* Reserve every chain page up front (n for the primary, n for the
     * mirror). These allocations may consume extents, which is why the
     * extents are only written out afterwards. Free-space metadata lives in
     * zone 0 and must never open a new zone (no commit re-entrancy): a zoned
     * file with zone 0 exhausted fails closed exactly as a full list did. */
    for (i = 0; i < 2 * n; i++) {
        cdb_status s = alloc_phys_z(p, 0, 0, &p->chain_pages[i]);
        if (s != CDB_OK)
            return s;
    }
    p->free_root = 0;
    p->free_mirror = 0;
    /* Write the same list twice: copy 0 is the primary chain, copy 1 the
     * mirror. Each page links to the next page of its own chain. */
    for (copy = 0; copy < 2 && n > 0; copy++) {
        const uint64_t *pages = p->chain_pages + copy * n;
        for (i = 0; i < n; i++) {
            /* Slice of the list for page i; may be empty (a spare page). */
            size_t first = i * per;
            size_t count =
                first >= p->free_len ? 0 : (p->free_len - first < per ? p->free_len - first : per);
            uint8_t *pl = p->scratch + payload_off(p);
            cdb_page_header h;
            size_t k;
            cdb_status s;

            memset(p->scratch, 0, p->page_size);
            cdb_store_u32(pl, (uint32_t)count, p->order);
            cdb_store_u64(pl + 8, i + 1 < n ? pages[i + 1] : 0, p->order);
            for (k = 0; k < count; k++) {
                const cdb_free_extent *x = &p->cfg.free_list[first + k];
                uint8_t *e = pl + FREE_HDR + k * free_entry_size(p);
                store_addr(p, e, x->start);
                store_addr(p, e + p->addr_width, x->len);
                cdb_store_u64(e + 2u * p->addr_width, x->freed_seq, p->order);
            }
            memset(&h, 0, sizeof h);
            h.type = CDB_PAGE_TYPE_FREE_SPACE;
            h.payload_len = (uint32_t)cdb_page_capacity(p->fmt, p->page_size);
            if ((s = write_page_at(p, p->scratch, &h, pages[i])) != CDB_OK)
                return s;
        }
        if (copy == 0)
            p->free_root = pages[0];
        else
            p->free_mirror = pages[0];
    }
    return CDB_OK;
}

/* -------------------------------------------------------- node cache */

/* Returns the cached node (level, number), or NULL if it is not cached. */
static cdb_pager_node *find_node(cdb_pager *p, unsigned level, uint64_t number)
{
    size_t i;
    for (i = 0; i < p->node_count; i++) {
        cdb_pager_node *n = &p->cfg.nodes[i];
        CDB_PERF_INC(&g_pager_pc, pager_key_cmps, 1); /* #107: one node-cache comparison */
        if (n->in_use && n->level == level && n->number == number)
            return n;
    }
    return NULL;
}

/* Picks a cache slot for a node about to be loaded: an empty slot if there
 * is one, else the least recently used clean node, which is simply dropped
 * (its pages on disk are still current). Dirty nodes are never evicted
 * because their changes exist only in memory until the next commit. */
static cdb_status take_slot(cdb_pager *p, cdb_pager_node **out)
{
    cdb_pager_node *victim = NULL;
    size_t i;
    for (i = 0; i < p->node_count; i++) {
        cdb_pager_node *n = &p->cfg.nodes[i];
        if (!n->in_use) {
            victim = n;
            break;
        }
        if (!n->dirty && (victim == NULL || n->lru < victim->lru))
            victim = n;
    }
    if (victim == NULL)
        return CDB_E_BUFFER_TOO_SMALL; /* every cached node is dirty: commit first */
    victim->in_use = 0;
    victim->dirty = 0;
    *out = victim;
    return CDB_OK;
}

/* Fills both images of a node that has never been written: all entries zero
 * (state "unused"), with only the node header (level, root flag) set. */
static void init_empty_node(const cdb_pager *p, cdb_pager_node *n)
{
    int root = node_is_root(p, n->level, n->number);
    memset(n->primary, 0, p->page_size);
    n->primary[payload_off(p)] = (uint8_t)n->level;
    n->primary[payload_off(p) + 1] = root ? (uint8_t)NODE_FLAG_ROOT : 0u;
    memcpy(n->mirror, n->primary, p->page_size);
}

/* Whether a verified anchor-map page is the node we expected: same level,
 * and the root flag set exactly when it is the root. Guards against a
 * pointer that leads to a valid page of the wrong node. */
static int node_page_ok(const cdb_pager *p, const uint8_t *img, unsigned level, int root)
{
    const uint8_t *nh = img + payload_off(p);
    return nh[0] == level && (nh[1] & NODE_FLAG_ROOT) == (root ? NODE_FLAG_ROOT : 0u);
}

/* Loads both copies of a node. A damaged copy is replaced by the other
 * (spec 3.5, 14.7.8). CDB_E_CORRUPT only when neither copy is usable.
 * n->phys_primary and n->phys_mirror must already be set. */
static cdb_status load_node(cdb_pager *p, cdb_pager_node *n)
{
    int root = node_is_root(p, n->level, n->number);
    cdb_page_header h;
    int ok_p = 0, ok_m = 0;

    CDB_PERF_INC(&g_pager_pc, pager_node_loads, 1); /* #107: one anchor-map node load */
    if (n->phys_primary
        && read_page(p, n->phys_primary, n->primary, CDB_PAGE_TYPE_ANCHOR_MAP, &h) == CDB_OK)
        ok_p = node_page_ok(p, n->primary, n->level, root);
    /* A good primary leaf is enough: the mirror leaf has the same entries,
     * so copy instead of paying for a second read. Interior nodes differ
     * between copies (each points into its own tree), so both are read. */
    if (n->level == 0 && ok_p) {
        memcpy(n->mirror, n->primary, p->page_size); /* leaf copies hold the same entries */
        return CDB_OK;
    }
    if (n->phys_mirror
        && read_page(p, n->phys_mirror, n->mirror, CDB_PAGE_TYPE_ANCHOR_MAP, &h) == CDB_OK)
        ok_m = node_page_ok(p, n->mirror, n->level, root);
    if (!ok_p && !ok_m)
        return CDB_E_CORRUPT;
    /* Repair the bad copy in memory from the good one. For an interior node
     * this means both images now point at the same set of children. */
    if (!ok_p)
        memcpy(n->primary, n->mirror, p->page_size);
    else if (!ok_m)
        memcpy(n->mirror, n->primary, p->page_size);
    return CDB_OK;
}

/* Returns node (level, number), loading it into the cache if needed, and
 * marks it most recently used. Loading a non-root node first loads its
 * parent (recursively, up to the root) to find the child's two physical
 * pages. A node whose pointers are both 0 has never been written and starts
 * out empty. The returned pointer stays valid until the slot is evicted,
 * which can happen on any later get_node call unless the node is dirty. */
static cdb_status get_node(cdb_pager *p, unsigned level, uint64_t number, cdb_pager_node **out)
{
    cdb_pager_node *n = find_node(p, level, number);
    uint64_t phys_p, phys_m;
    cdb_status s;

    if (n == NULL) {
        /* Where are this node's two copies? The root's come from the file
         * header; any other node's come from its parent's entry. */
        if (level == p->depth - 1) {
            phys_p = p->root_primary;
            phys_m = p->root_mirror;
        } else {
            cdb_pager_node *parent;
            size_t at;
            /* Node `number` is child (number % inner_fan) of parent
             * (number / inner_fan) on the level above. */
            if ((s = get_node(p, level + 1, number / p->inner_fan, &parent)) != CDB_OK)
                return s;
            at = entries_off(p, node_is_root(p, level + 1, number / p->inner_fan))
                 + (size_t)(number % p->inner_fan) * p->addr_width;
            phys_p = load_addr(p, parent->primary + at);
            phys_m = load_addr(p, parent->mirror + at);
        }
        /* Copy the addresses out of the parent before taking a slot: taking
         * a slot may evict the (clean) parent. */
        if ((s = take_slot(p, &n)) != CDB_OK)
            return s;
        n->level = level;
        n->number = number;
        n->phys_primary = phys_p;
        n->phys_mirror = phys_m;
        if (phys_p == 0 && phys_m == 0) {
            init_empty_node(p, n);
        } else if ((s = load_node(p, n)) != CDB_OK) {
            return s;
        }
        n->in_use = 1;
    }
    n->lru = ++p->lru_clock;
    *out = n;
    return CDB_OK;
}

/* Makes sure n and every ancestor are in the cache at the same time, without
 * leaving clean nodes marked dirty if a load or a later step fails. Once
 * this succeeds, mark_dirty(p, n) finds every ancestor cached and cannot
 * fail. */
static cdb_status load_ancestors(cdb_pager *p, cdb_pager_node *n)
{
    cdb_pager_node *path[MAX_DEPTH];
    uint8_t was_dirty[MAX_DEPTH];
    unsigned count = 0, i;
    unsigned level = n->level;
    uint64_t number = n->number;
    cdb_status s = CDB_OK;

    path[count] = n;
    was_dirty[count] = (uint8_t)n->dirty;
    n->dirty = 1;
    count++;
    while (level + 1 < p->depth) {
        cdb_pager_node *parent;
        level++;
        number /= p->inner_fan;
        if ((s = get_node(p, level, number, &parent)) != CDB_OK)
            break;
        path[count] = parent;
        was_dirty[count] = (uint8_t)parent->dirty;
        parent->dirty = 1;
        count++;
    }
    for (i = 0; i < count; i++)
        path[i]->dirty = was_dirty[i];
    return s;
}

/* Marks a node and every ancestor dirty. Dirty nodes are never evicted.
 * Ancestors must be dirty too: rewriting a node moves it to new physical
 * pages, so its parent's pointer changes, and so on up to the root. The
 * commit relies on this (see flush_node). Also sets p->dirty. */
static cdb_status mark_dirty(cdb_pager *p, cdb_pager_node *n)
{
    unsigned level = n->level;
    uint64_t number = n->number;
    cdb_status s;

    if ((s = load_ancestors(p, n)) != CDB_OK)
        return s;
    n->dirty = 1;
    while (level + 1 < p->depth) {
        cdb_pager_node *parent;
        level++;
        number /= p->inner_fan;
        if ((s = get_node(p, level, number, &parent)) != CDB_OK)
            return s;
        parent->dirty = 1;
    }
    p->dirty = 1;
    return CDB_OK;
}

/* Which leaf node holds lid's entry, and at which slot in it. The anchor map
 * is indexed directly by lid (spec 14.7.1): no search is needed. */
static void entry_locate(const cdb_pager *p, uint64_t lid, uint64_t *leaf, size_t *slot)
{
    if (p->depth == 1) {
        *leaf = 0;
        *slot = (size_t)lid;
    } else {
        *leaf = lid / p->leaf_fan;
        *slot = (size_t)(lid % p->leaf_fan);
    }
}

/* Address of a slot's entry inside a leaf's page image. */
static uint8_t *entry_at(const cdb_pager *p, uint8_t *img, uint64_t leaf, size_t slot)
{
    return img + entries_off(p, node_is_root(p, 0, leaf)) + slot * entry_size(p);
}

/* Converts a leaf entry between its on-disk bytes (spec 14.7.2) and the
 * in-memory struct. */
static void entry_decode(const cdb_pager *p, const uint8_t *e, cdb_anchor_entry *out)
{
    out->phys = load_addr(p, e);
    out->size_log2 = e[p->addr_width];
    out->state = e[p->addr_width + 1];
    out->extent_len = cdb_load_u16(e + p->addr_width + 2, p->order);
}

static void entry_encode(const cdb_pager *p, uint8_t *e, const cdb_anchor_entry *in)
{
    store_addr(p, e, in->phys);
    e[p->addr_width] = in->size_log2;
    e[p->addr_width + 1] = in->state;
    cdb_store_u16(e + p->addr_width + 2, in->extent_len, p->order);
}

/* Loads the leaf that holds lid. CDB_E_NOT_FOUND for lid 0 (never issued)
 * and for any lid not yet allocated. */
static cdb_status leaf_for(cdb_pager *p, uint64_t lid, cdb_pager_node **leaf_node, size_t *slot)
{
    uint64_t leaf;
    if (lid == 0 || lid >= p->next_lid)
        return CDB_E_NOT_FOUND;
    entry_locate(p, lid, &leaf, slot);
    return get_node(p, 0, leaf, leaf_node);
}

/* Reads lid's anchor entry; also returns its leaf and slot so the caller can
 * update the entry with entry_set. */
static cdb_status entry_get(cdb_pager *p, uint64_t lid, cdb_pager_node **leaf, size_t *slot,
                            cdb_anchor_entry *e)
{
    cdb_status s = leaf_for(p, lid, leaf, slot);
    if (s != CDB_OK)
        return s;
    entry_decode(p, entry_at(p, (*leaf)->primary, (*leaf)->number, *slot), e);
    return CDB_OK;
}

/* Writes an entry into both copies of the leaf (they always hold the same
 * entries) and marks the leaf and its ancestors dirty. Only memory changes
 * here; the next commit writes the nodes out. */
static cdb_status entry_set(cdb_pager *p, cdb_pager_node *leaf, size_t slot,
                            const cdb_anchor_entry *e)
{
    entry_encode(p, entry_at(p, leaf->primary, leaf->number, slot), e);
    entry_encode(p, entry_at(p, leaf->mirror, leaf->number, slot), e);
    return mark_dirty(p, leaf);
}

/* Adds a level: the old root becomes child 0 of a new, empty root
 * (spec 14.7.6). Only the cache changes; the next commit writes both nodes.
 * CDB_E_OVERFLOW if the tree is already MAX_DEPTH levels deep. */
static cdb_status grow(cdb_pager *p)
{
    cdb_pager_node *old_root, *new_root;
    size_t from, to, len;
    int was_dirty;
    cdb_status s;

    if (p->depth >= MAX_DEPTH)
        return CDB_E_OVERFLOW;
    if ((s = get_node(p, p->depth - 1, 0, &old_root)) != CDB_OK)
        return s;
    was_dirty = old_root->dirty;
    old_root->dirty = 1; /* pin it while the new root's slot is taken */
    if ((s = take_slot(p, &new_root)) != CDB_OK) {
        old_root->dirty = was_dirty;
        return s;
    }
    /* The old root is about to become an ordinary node, which has no 32-byte
     * root area. Slide its entries down to where an ordinary node keeps
     * them, zero the freed bytes at the end, and clear its root flag. */
    from = entries_off(p, 1);
    to = entries_off(p, 0);
    len = p->page_size - cdb_page_trailer_size(p->fmt) - from;
    memmove(old_root->primary + to, old_root->primary + from, len);
    memmove(old_root->mirror + to, old_root->mirror + from, len);
    memset(old_root->primary + to + len, 0, from - to);
    memset(old_root->mirror + to + len, 0, from - to);
    old_root->primary[payload_off(p) + 1] = 0;
    old_root->mirror[payload_off(p) + 1] = 0;

    /* With the depth raised, the old root is node (depth - 2, 0), child 0 of
     * the new root. Set up the new root in the cache, pointing its first
     * child slot at the old root's current pages in each copy's tree. */
    p->depth++;
    new_root->level = p->depth - 1;
    new_root->number = 0;
    new_root->phys_primary = 0;
    new_root->phys_mirror = 0;
    init_empty_node(p, new_root);
    store_addr(p, new_root->primary + entries_off(p, 1), old_root->phys_primary);
    store_addr(p, new_root->mirror + entries_off(p, 1), old_root->phys_mirror);
    new_root->in_use = 1;
    new_root->dirty = 1;
    new_root->lru = ++p->lru_clock;
    /* The new root has no pages on disk yet; the commit will place it. */
    p->root_primary = 0;
    p->root_mirror = 0;
    p->dirty = 1;
    return CDB_OK;
}

/* -------------------------------------------------------- open/create */

/* Loads and verifies the page-size zone table for a page_mode==1 file into the
 * pager's immutable snapshot (p->zones). FAIL-CLOSED: the zone feature must be
 * advertised locally, and an absent, short, out-of-range or CRC-failing table
 * yields CDB_E_CORRUPT -- the file never resolves against an unverified table.
 * Uses p->scratch via the region read, so it must run after setup carves it. */
static cdb_status load_zone_table(cdb_pager *p)
{
    uint8_t buf[256]; /* >= zone_table_len(CDB_PAGER_ZONE_MAX) = 236 */
    size_t len = 0;
    cdb_status s;

    /* A page_mode==1 file must carry the incompat gate this build requires;
     * without it the layout is ambiguous -> refuse rather than resolve. (An old
     * build already refuses the file through the KNOWN mask.) */
    if (!(p->hs.record.incompat_flags & CDB_FEATURE_PAGE_ZONES))
        return CDB_E_CORRUPT;
    s = cdb_pager_read_zone_region(p, &p->st, &p->hs, buf, sizeof buf, &len);
    if (s != CDB_OK)
        return CDB_E_CORRUPT; /* absent / short / out-of-range: never resolve */
    if (zone_table_decode(buf, len, p->order, p->hs.record.default_page_log2, &p->zones) != CDB_OK)
        return CDB_E_CORRUPT;
    return CDB_OK;
}

/* Recovers the per-zone used frontiers uf[] from append_point and the zone table
 * (ADR-0008 C2), so no per-zone frontier need be persisted (no on-disk format
 * change). By the contiguity rule, for each zone: wholly above append_point ->
 * empty (uf = first_phys); containing it -> at the frontier (uf = append_point);
 * wholly below -> full and reuse-only (uf = first_phys + npages). Also resets the
 * allocation target to the default-size zone. A uniform file keeps uf[] zeroed
 * and never consults it.
 *
 * DEFER-NOTE (C2-3): a non-frontier zone's reserved-but-unused headroom becomes
 * reuse-only across a reopen (it reads as full). A persisted per-zone frontier
 * would recover it exactly, but that is a format change deferred to C3+. */
static void zone_frontiers_recover(cdb_pager *p)
{
    unsigned i;
    for (i = 0; i < CDB_PAGER_ZONE_MAX; i++)
        p->uf[i] = 0;
    p->alloc_zi = 0;
    if (!p->zones.zoned)
        return;
    for (i = 0; i < p->zones.count; i++) {
        uint64_t first = p->zones.z[i].first_phys;
        uint64_t end = first + p->zones.z[i].npages;
        if (p->append_point <= first)
            p->uf[i] = first;
        else if (p->append_point >= end)
            p->uf[i] = end;
        else
            p->uf[i] = p->append_point;
    }
}

/* Derives the pager's geometry from the committed header record (already in
 * p->hs) and carves the caller's arena into node images and scratch pages.
 * Errors: CDB_E_UNSUPPORTED for settings this build cannot handle yet
 * (several page sizes, a checksum other than CRC32C, a page too small to
 * hold the node and free-list headers); CDB_E_INVALID_ARG when the caller's
 * buffers are missing or too small for MAX_DEPTH + 2 cached nodes. */
static cdb_status setup(cdb_pager *p, const cdb_storage *st, const cdb_pager_config *cfg)
{
    const cdb_header *r = &p->hs.record;
    size_t cap, per_node;
    uint64_t loc0;

    p->st = *st;
    p->cfg = *cfg;
    /* Page format and address width follow from the header's layout flags
     * (spec 14.1.4, 14.2). */
    p->order = r->order;
    p->page_size = (size_t)1 << r->default_page_log2;
    p->checksum_alg = r->checksum_alg;
    if (r->layout_flags & CDB_LAYOUT_COMPACT_HEADER) {
        p->fmt = CDB_PAGE_FMT_COMPACT;
        p->addr_width = 4;
    } else if (r->layout_flags & CDB_LAYOUT_ADDR64) {
        p->fmt = CDB_PAGE_FMT_FULL64;
        p->addr_width = 8;
    } else {
        p->fmt = CDB_PAGE_FMT_FULL32;
        p->addr_width = 4;
    }
    /* #42 FR4.3 DEFER: a per-store page-size RANGE (min/max != default) is still
     * unsupported (that is C3). page_mode 0 (uniform) and page_mode 1 (zoned,
     * ADR-0008 C1) are both accepted here; a higher page_mode fails closed. */
    if (r->min_page_log2 != r->default_page_log2 || r->max_page_log2 != r->default_page_log2)
        return CDB_E_UNSUPPORTED; /* per-store page-size range comes later (C3) */
    if (r->page_mode > 1)
        return CDB_E_UNSUPPORTED;
    if (r->checksum_alg != CDB_CHECKSUM_CRC32C)
        return CDB_E_UNSUPPORTED;
    cap = cdb_page_capacity(p->fmt, p->page_size);
    if (cap <= NODE_HDR + ROOT_AREA + FREE_HDR)
        return CDB_E_UNSUPPORTED;

    /* Fan-outs: how many entries fit in a leaf and in an interior node. The
     * root holds fewer because of its 32-byte area (spec 14.7.6). */
    p->leaf_fan = (cap - NODE_HDR) / entry_size(p);
    p->inner_fan = (cap - NODE_HDR) / p->addr_width;
    p->root_leaf_fan = (cap - NODE_HDR - ROOT_AREA) / entry_size(p);
    p->root_inner_fan = (cap - NODE_HDR - ROOT_AREA) / p->addr_width;

    /* Header slots, then location 0 (the catalog root slots), then data. */
    loc0 = round_up(CDB_HEADER_SLOTS * CDB_HEADER_SLOT_SIZE, p->page_size);
    p->loc0 = loc0;
    p->data_start = round_up(loc0 + LOCATION0_SLOTS_BYTES, p->page_size) / p->page_size;

    /* Arena layout: node_count pairs of (primary, mirror) page images, then
     * two scratch pages. Every node slot gets its fixed share. */
    per_node = 2u * p->page_size;
    if (cfg->arena == NULL || cfg->nodes == NULL || cfg->free_list == NULL
        || cfg->arena_size < per_node + 2u * p->page_size)
        return CDB_E_INVALID_ARG;
    p->node_count = (cfg->arena_size - 2u * p->page_size) / per_node;
    if (p->node_count > cfg->node_cap)
        p->node_count = cfg->node_cap;
    /* Enough slots for one full root-to-leaf path at maximum depth, plus
     * room for the node being loaded. */
    if (p->node_count < MAX_DEPTH + 2u)
        return CDB_E_INVALID_ARG;
    {
        size_t i;
        for (i = 0; i < p->node_count; i++) {
            memset(&p->cfg.nodes[i], 0, sizeof p->cfg.nodes[i]);
            p->cfg.nodes[i].primary = cfg->arena + i * per_node;
            p->cfg.nodes[i].mirror = cfg->arena + i * per_node + p->page_size;
        }
    }
    p->scratch = cfg->arena + p->node_count * per_node;
    p->page2 = p->scratch + p->page_size;

    /* Uniform resolution by default: a single implicit zone, so phys_offset
     * takes the O(1) fast path phys * page_size (byte-for-byte unchanged, no
     * regression). A page_mode==1 file replaces this snapshot with the verified
     * zone table below, once the scratch page the region read uses is carved. */
    memset(&p->zones, 0, sizeof p->zones);
    p->zones.zoned = CDB_LAYOUT_UNIFORM;
    p->zones.count = 1;
    p->zones.z[0].first_phys = 0;
    p->zones.z[0].npages = 0; /* unused while uniform */
    p->zones.z[0].base_byte = 0;
    p->zones.z[0].page_log2 = r->default_page_log2;

    /* Optional data page cache in caller memory. */
    p->cache_slots = NULL;
    p->cache_count = 0;
    p->cache_sets = 0;
    p->cache_clock = 0;
    if (cfg->page_cache != NULL
        && cfg->page_cache_size >= sizeof(cdb_page_cache_slot) + p->page_size) {
        size_t slot_bytes = sizeof(cdb_page_cache_slot) + p->page_size;
        size_t n_pages = cfg->page_cache_size / slot_bytes;
        if (n_pages > 0) {
            size_t i;
            uint8_t *page_mem = cfg->page_cache + n_pages * sizeof(cdb_page_cache_slot);
            p->cache_slots = (cdb_page_cache_slot *)(void *)cfg->page_cache;
            p->cache_count = n_pages;
            p->cache_sets = n_pages / 4u;
            if (p->cache_sets == 0)
                p->cache_sets = 1u;
            for (i = 0; i < n_pages; i++) {
                memset(&p->cache_slots[i], 0, sizeof p->cache_slots[i]);
                p->cache_slots[i].page = page_mem + i * p->page_size;
            }
        }
    }

    /* Zoned file: replace the implicit uniform zone with the verified table.
     * Fail closed on any problem -- a page_mode==1 file never resolves against
     * an absent or corrupt table. */
    if (r->page_mode == 1) {
        cdb_status zs = load_zone_table(p);
        if (zs != CDB_OK)
            return zs;
    }

    return CDB_OK;
}

/* Chooses the catalog root (spec 14.3.1): the newest valid slot whose commit
 * sequence is not above the header's. A slot written by a commit that never
 * completed is ignored (C-R4).
 *
 * Besides choosing the root, this works out which slot the next catalog
 * write goes to (the one not written most recently, judged by write
 * counter), and keeps the highest write counter seen so counters keep rising
 * even when the newest slot was ignored. */
static cdb_status load_catroot(cdb_pager *p)
{
    uint64_t committed = p->hs.record.committed_seq;
    uint64_t newest_counter = 0;
    unsigned i, newest = 1, corrupt = 0;
    int have = 0;

    for (i = 0; i < 2; i++) {
        /* A slot beyond the end of a short file, or one never written, is
         * simply absent. A slot that fails verification is counted. */
        uint8_t img[CDB_CATROOT_SLOT_SIZE];
        cdb_catroot r;
        cdb_status s =
            cdb_storage_read(&p->st, p->loc0 + i * CDB_CATROOT_SLOT_SIZE, img, sizeof img);
        if (s == CDB_E_TRUNCATED)
            continue;
        if (s != CDB_OK)
            return s;
        s = cdb_catroot_decode(img, &r, p->order);
        if (s == CDB_E_NOT_FOUND)
            continue;
        if (s != CDB_OK) {
            corrupt++;
            continue;
        }
        if (r.write_counter >= newest_counter) {
            newest_counter = r.write_counter;
            newest = i;
        }
        /* Written by a commit whose header never landed: not in force. */
        if (r.commit_seq > committed)
            continue;
        /* Prefer the higher commit sequence, then the higher write counter. */
        if (!have || r.commit_seq > p->catroot.commit_seq
            || (r.commit_seq == p->catroot.commit_seq
                && r.write_counter > p->catroot.write_counter)) {
            p->catroot = r;
            have = 1;
        }
    }
    /* Both slots damaged: the catalog is lost (spec 3.5). One damaged slot
     * with nothing else written is a first catalog commit cut short. */
    if (!have && corrupt == 2)
        return CDB_E_CORRUPT;
    p->cat_exists = have;
    if (!have)
        memset(&p->catroot, 0, sizeof p->catroot);
    p->cat_next_slot = (newest + 1u) % 2u;
    if (newest_counter > p->catroot.write_counter)
        p->catroot.write_counter = newest_counter;
    return CDB_OK;
}

/* The write counter is owned by the pager (it must keep rising across both
 * slots), so the caller's value is ignored and the current one kept. */
void cdb_pager_set_catroot(cdb_pager *p, const cdb_catroot *r)
{
    uint64_t counter = p->catroot.write_counter;
    p->catroot = *r;
    p->catroot.write_counter = counter;
    p->cat_dirty = 1;
    p->dirty = 1;
}

/* Writes the catalog root slot for the commit in progress (spec 3.2 step 3).
 * Normally one slot: the one not written most recently, so the other slot
 * still holds the root of the previous commit if this write is torn. The
 * very first catalog commit writes both slots so neither is left empty.
 * The slot is stamped with the sequence the header commit is about to get;
 * until that header lands, load_catroot ignores it. */
static cdb_status write_catroot(cdb_pager *p)
{
    uint8_t img[CDB_CATROOT_SLOT_SIZE];
    unsigned copies = p->cat_exists ? 1u : 2u, i;
    cdb_status s;

    p->catroot.commit_seq = p->hs.record.committed_seq + 1;
    for (i = 0; i < copies; i++) {
        p->catroot.write_counter++;
        p->catroot.slot_index = (uint8_t)p->cat_next_slot;
        cdb_catroot_encode(&p->catroot, img, p->order);
        if ((s = cdb_storage_program(&p->st, p->loc0 + p->cat_next_slot * CDB_CATROOT_SLOT_SIZE,
                                     img, sizeof img))
            != CDB_OK)
            return s;
        p->cat_next_slot = (p->cat_next_slot + 1u) % 2u;
    }
    return CDB_OK;
}

/* Opens an existing file: reads the header, sets up geometry, finds the
 * anchor-map root and its depth, then loads the free-space list and the
 * catalog root. Nothing is written. */
cdb_status cdb_pager_open(cdb_pager *p, const cdb_storage *st, const cdb_pager_config *cfg)
{
    const cdb_header *r;
    cdb_status s;
    unsigned saved_alg = p ? p->aead_alg : 0;
    int saved_hmk = p ? p->has_master_key : 0;
    int saved_hik = p ? p->has_integrity_key : 0;
    uint8_t saved_mk[32];
    uint8_t saved_ik[32];
    cdb_pager_key_fn saved_fn = p ? p->domain_key_fn : NULL;
    void *saved_ctx = p ? p->domain_key_ctx : NULL;

    if (p == NULL || st == NULL || cfg == NULL)
        return CDB_E_INVALID_ARG;
    if (saved_hmk)
        memcpy(saved_mk, p->master_key, 32);
    if (saved_hik)
        memcpy(saved_ik, p->integrity_key, 32);
    memset(p, 0, sizeof *p);
    p->aead_alg = (uint8_t)saved_alg;
    p->has_master_key = saved_hmk;
    p->has_integrity_key = saved_hik;
    if (saved_hmk)
        memcpy(p->master_key, saved_mk, 32);
    if (saved_hik)
        memcpy(p->integrity_key, saved_ik, 32);
    p->domain_key_fn = saved_fn;
    p->domain_key_ctx = saved_ctx;
    if ((s = cdb_header_open(st, &p->hs)) != CDB_OK)
        return s;
    if ((s = setup(p, st, cfg)) != CDB_OK)
        return s;
    r = &p->hs.record;
    p->read_only = p->hs.read_only;
    p->append_point = r->append_point < p->data_start ? p->data_start : r->append_point;
    /* Per-zone used frontiers for zone-aware allocation (ADR-0008 C2), derived
     * from append_point and the (already loaded) zone table. A uniform file
     * leaves uf[] zeroed and unused. */
    zone_frontiers_recover(p);
    /* Resume numbering at the reservation mark: anything below it may have
     * been used before a crash (spec 12.1). */
    p->next_seq = r->page_seq_hwm;
    p->seq_hwm = r->page_seq_hwm;
    p->seq_at_commit = p->next_seq;
    p->root_primary = r->anchor_root;
    p->root_mirror = r->anchor_mirror_root;
    /* Defaults for a file with no anchor map yet: a single empty root, and
     * lid 0 is never issued. */
    p->depth = 1;
    p->next_lid = 1;

    /* An anchor map exists: read the next lid and the free-space chain
     * roots from the root's 32-byte area (spec 14.7.6). */
    if (p->root_primary != 0 || p->root_mirror != 0) {
        cdb_pager_node *root;
        const uint8_t *area;
        cdb_page_header h;
        uint64_t phys = p->root_primary;
        /* The root's level gives the depth. Peek at it through either copy. */
        if (read_page(p, phys, p->scratch, CDB_PAGE_TYPE_ANCHOR_MAP, &h) != CDB_OK
            || (p->scratch[payload_off(p) + 1] & NODE_FLAG_ROOT) == 0
            || (unsigned)p->scratch[payload_off(p)] >= MAX_DEPTH) {
            phys = p->root_mirror;
            if ((s = read_page(p, phys, p->scratch, CDB_PAGE_TYPE_ANCHOR_MAP, &h)) != CDB_OK)
                return s;
            if ((p->scratch[payload_off(p) + 1] & NODE_FLAG_ROOT) == 0
                || (unsigned)p->scratch[payload_off(p)] >= MAX_DEPTH)
                return CDB_E_CORRUPT;
        }
        p->depth = (unsigned)p->scratch[payload_off(p)] + 1u;
        if ((s = get_node(p, p->depth - 1, 0, &root)) != CDB_OK)
            return s;
        area = root->primary + payload_off(p) + NODE_HDR;
        p->next_lid = cdb_load_u64(area, p->order);
        p->free_root = cdb_load_u64(area + 8, p->order);
        p->free_mirror = cdb_load_u64(area + 16, p->order);
        if (p->next_lid == 0)
            return CDB_E_CORRUPT;
    }
    /* Free-space list: the primary chain, or the mirror if it is damaged. */
    if (load_free_chain(p, p->free_root) != CDB_OK) {
        if ((s = load_free_chain(p, p->free_mirror)) != CDB_OK)
            return s;
    }
    return load_catroot(p);
}

/* Writes a fresh header (with no anchor map and no catalog) and then opens
 * the new file the normal way. The caller's h is copied and adjusted; it is
 * not modified. */
cdb_status cdb_pager_create(cdb_pager *p, const cdb_storage *st, const cdb_pager_config *cfg,
                            const cdb_header *h)
{
    cdb_header rec = *h;
    cdb_header_state hs;
    uint64_t page, loc0;
    cdb_status s;

    if (p == NULL || st == NULL || cfg == NULL || h == NULL)
        return CDB_E_INVALID_ARG;
    /* Page sizes from 512 bytes to 64 KiB. */
    if (rec.default_page_log2 < 9 || rec.default_page_log2 > 16)
        return CDB_E_INVALID_ARG;
    /* One page size for every page in this milestone; data starts on the
     * first page after the header slots and location 0. */
    rec.min_page_log2 = rec.default_page_log2;
    rec.max_page_log2 = rec.default_page_log2;
    rec.page_mode = 0;
    if (rec.checksum_alg == 0)
        rec.checksum_alg = (uint8_t)CDB_CHECKSUM_CRC32C;
    page = (uint64_t)1 << rec.default_page_log2;
    loc0 = round_up(CDB_HEADER_SLOTS * CDB_HEADER_SLOT_SIZE, page);
    rec.append_point = round_up(loc0 + LOCATION0_SLOTS_BYTES, page) / page;
    rec.anchor_root = 0;
    rec.anchor_mirror_root = 0;
    rec.page_seq_hwm = 1; /* sequence 0 is never issued */
    if ((s = cdb_header_create(st, &rec, &hs)) != CDB_OK)
        return s;
    return cdb_pager_open(p, st, cfg);
}

/* -------------------------------------------------------- public ops */

/* Hands out the next lid. The lid has no page yet (its entry is "unused")
 * until cdb_pager_write is called for it. */
cdb_status cdb_pager_alloc(cdb_pager *p, uint64_t *lid)
{
    cdb_pager_node *root;
    cdb_status s;

    if (p->read_only)
        return CDB_E_READ_ONLY;
    /* The compact page header stores lids in 16 bits (spec 14.2.3). */
    if (p->fmt == CDB_PAGE_FMT_COMPACT && p->next_lid > UINT16_MAX)
        return CDB_E_OVERFLOW;
    /* Add levels until the tree can address the new lid. */
    while (p->next_lid >= tree_capacity(p, p->depth))
        if ((s = grow(p)) != CDB_OK)
            return s;
    if ((s = get_node(p, p->depth - 1, 0, &root)) != CDB_OK)
        return s;
    *lid = p->next_lid++;
    return mark_dirty(p, root); /* the root records the next logical ID */
}

/* Whether the page at phys was written since the last commit. Its sealed
 * sequence is then at or above the mark: sequences are never reused, so
 * every page of a committed state is below it. No committed state refers to
 * such a page, so it may be overwritten in place. A page that does not
 * verify is not trusted. The logical-ID check guards against a page that
 * was since reused for something else. Uses p->scratch. */
static int written_since_commit(cdb_pager *p, uint64_t phys, uint64_t lid)
{
    cdb_page_header h;
    if (phys < p->data_start
        || cdb_storage_read(&p->st, phys_offset(p, phys), p->scratch, p->page_size) != CDB_OK
        || pager_open_page(p, p->scratch, &h, 0) != CDB_OK)
        return 0;
    return h.write_seq >= p->seq_at_commit && h.logical_id == lid;
}

/* Writes lid. A page already written since the last commit is overwritten
 * in place (unless moving it is the point), so a page changed many times
 * between commits takes one physical page, not one per change.
 *
 * may_rewrite is 0 only for compaction, whose whole purpose is to move the
 * page to a new (lower) physical location. Errors: CDB_E_NOT_FOUND for a lid
 * never allocated or already freed; CDB_E_INVALID_ARG for a payload larger
 * than one page can hold. The payload is copied; the caller keeps its buffer.
 * Uses p->scratch. */
static cdb_status pager_write(cdb_pager *p, uint64_t lid, const cdb_page_header *tmpl,
                              const void *payload, size_t len, int may_rewrite)
{
    cdb_pager_node *leaf;
    cdb_anchor_entry e;
    cdb_page_header h;
    size_t slot;
    uint64_t phys;
    cdb_status s;

    if (p->read_only)
        return CDB_E_READ_ONLY;
    if (len > cdb_page_capacity(p->fmt, p->page_size) || (payload == NULL && len != 0))
        return CDB_E_INVALID_ARG;
    if ((s = entry_get(p, lid, &leaf, &slot, &e)) != CDB_OK)
        return s;
    if (e.state == CDB_ANCHOR_RELEASED)
        return CDB_E_NOT_FOUND;
    /* Private mode (spec 5.9.1): the new version goes to the overlay, in
     * place if it is there already. The archive page is left alone and not
     * put on the free list, since this pager never commits. */
    if (p->private_mode) {
        memset(p->scratch, 0, p->page_size);
        if (len)
            memcpy(p->scratch + payload_off(p), payload, len);
        h = *tmpl;
        h.logical_id = lid;
        h.payload_len = (uint32_t)len;
        if (e.state == CDB_ANCHOR_PRIVATE)
            return write_overlay(p, p->scratch, &h, e.phys);
        if ((s = load_ancestors(p, leaf)) != CDB_OK)
            return s;
        phys = p->ov_next;
        if ((s = write_overlay(p, p->scratch, &h, phys)) != CDB_OK)
            return s;
        p->ov_next++;
        e.phys = phys;
        e.size_log2 = (uint8_t)p->hs.record.default_page_log2;
        e.state = CDB_ANCHOR_PRIVATE;
        e.extent_len = 0;
        return entry_set(p, leaf, slot, &e);
    }
    /* Case 1: the current page is already a private, uncommitted copy.
     * Overwrite it where it is; the anchor entry does not change. */
    if (may_rewrite && e.state == CDB_ANCHOR_LIVE && written_since_commit(p, e.phys, lid)) {
        memset(p->scratch, 0, p->page_size);
        if (len)
            memcpy(p->scratch + payload_off(p), payload, len);
        h = *tmpl;
        h.logical_id = lid;
        h.payload_len = (uint32_t)len;
        return write_page_at(p, p->scratch, &h, e.phys);
    }

    /* Case 2: copy-on-write. Write the new version to a fresh physical page,
     * put the old page (if any) on the free list, and point the anchor entry
     * at the new page. The old page stays intact for the committed state. */
    if ((s = load_ancestors(p, leaf)) != CDB_OK)
        return s;
    memset(p->scratch, 0, p->page_size);
    if (len)
        memcpy(p->scratch + payload_off(p), payload, len);
    h = *tmpl;
    h.logical_id = lid;
    h.payload_len = (uint32_t)len;
    if ((s = append_page(p, p->scratch, &h, &phys)) != CDB_OK)
        return s;
    if (e.state == CDB_ANCHOR_LIVE && (s = free_push(p, e.phys, 1)) != CDB_OK)
        return s;
    e.phys = phys;
    e.size_log2 = zone_log2_at(p, phys); /* the target zone's size class (C2) */
    e.state = CDB_ANCHOR_LIVE;
    e.extent_len = 0;
    return entry_set(p, leaf, slot, &e);
}

size_t cdb_pager_cache_size(size_t page_size, size_t n_pages)
{
    return n_pages * (sizeof(cdb_page_cache_slot) + page_size);
}

void cdb_pager_cache_wipe_domain(cdb_pager *p, uint64_t domain_id)
{
    size_t i;
    if (p == NULL || p->cache_slots == NULL)
        return;
    for (i = 0; i < p->cache_count; i++) {
        cdb_page_cache_slot *s = &p->cache_slots[i];
        if (s->lid != 0 && (domain_id == 0 || s->hdr.domain_id == domain_id)) {
            cdb_crypto_wipe(s->page, p->page_size);
            memset(&s->hdr, 0, sizeof s->hdr);
            s->lid = 0;
            s->phys = 0;
            s->state = 0;
            s->lru = 0;
        }
    }
}

static void cache_invalidate(cdb_pager *p, uint64_t lid)
{
    if (p->cache_slots != NULL && p->cache_count > 0) {
        size_t set_idx = (size_t)((lid * 2654435761ULL) % (uint64_t)p->cache_sets);
        size_t base = set_idx * 4u;
        size_t count = p->cache_sets == 1 ? p->cache_count : 4u;
        size_t i;
        for (i = 0; i < count; i++) {
            if (p->cache_slots[base + i].lid == lid) {
                cdb_crypto_wipe(p->cache_slots[base + i].page, p->page_size);
                memset(&p->cache_slots[base + i].hdr, 0, sizeof p->cache_slots[base + i].hdr);
                p->cache_slots[base + i].lid = 0;
                p->cache_slots[base + i].phys = 0;
                p->cache_slots[base + i].state = 0;
                p->cache_slots[base + i].lru = 0;
                break;
            }
        }
    }
}

cdb_status cdb_pager_write(cdb_pager *p, uint64_t lid, const cdb_page_header *tmpl,
                           const void *payload, size_t len)
{
    cdb_status s = pager_write(p, lid, tmpl, payload, len, 1);
    if (s == CDB_OK)
        cache_invalidate(p, lid);
    return s;
}

cdb_status cdb_pager_peek(cdb_pager *p, uint64_t lid, uint8_t *page, cdb_page_header *h,
                          int *committed)
{
    cdb_pager_node *leaf;
    cdb_anchor_entry e;
    size_t slot;
    cdb_status s;

    if ((s = entry_get(p, lid, &leaf, &slot, &e)) != CDB_OK)
        return s;
    if (e.state != CDB_ANCHOR_LIVE && e.state != CDB_ANCHOR_PRIVATE)
        return CDB_E_NOT_FOUND;
    if ((s = cdb_storage_read(e.state == CDB_ANCHOR_PRIVATE ? &p->overlay : &p->st,
                              phys_offset(p, e.phys), page, p->page_size))
        != CDB_OK)
        return s == CDB_E_TRUNCATED ? CDB_E_CORRUPT : s;
    if ((s = cdb_page_peek(page, p->page_size, p->fmt, p->order, h)) != CDB_OK)
        return s;
    if (committed != NULL)
        *committed = e.state == CDB_ANCHOR_LIVE && h->write_seq < p->seq_at_commit;
    return CDB_OK;
}

/* Reads the current version of lid, including changes not yet committed.
 * CDB_E_NOT_FOUND if the lid has no live page; CDB_E_CORRUPT if the page
 * fails verification or carries a different lid (a stale pointer). */
cdb_status cdb_pager_read(cdb_pager *p, uint64_t lid, uint8_t *page, cdb_page_header *h)
{
    cdb_pager_node *leaf;
    cdb_anchor_entry e;
    size_t slot;
    cdb_status s;

    if ((s = entry_get(p, lid, &leaf, &slot, &e)) != CDB_OK)
        return s;
    if (e.state != CDB_ANCHOR_LIVE && e.state != CDB_ANCHOR_PRIVATE)
        return CDB_E_NOT_FOUND;
    /* ADR-0008 C1 (AC5): on a zoned file the leaf's recorded page-size class must
     * match the zone owning its physical page. A mismatch is a stale or forged
     * entry -> fail closed, never a span resolved at the wrong size. A no-op for
     * a uniform file (every page is the default size), so no regression. */
    if (e.state == CDB_ANCHOR_LIVE && (s = cdb_pager_zone_check(p, e.phys, e.size_log2)) != CDB_OK)
        return s;

    if (p->cache_slots != NULL && p->cache_count > 0) {
        size_t set_idx = (size_t)((lid * 2654435761ULL) % (uint64_t)p->cache_sets);
        size_t base = set_idx * 4u;
        size_t count = p->cache_sets == 1 ? p->cache_count : 4u;
        size_t i;
        for (i = 0; i < count; i++) {
            cdb_page_cache_slot *cs = &p->cache_slots[base + i];
            if (cs->lid == lid && cs->phys == e.phys && cs->state == e.state) {
                if (cs->hdr.domain_id > 0 && p->aead_alg != CDB_AEAD_NONE) {
                    uint8_t key_buf[32];
                    if (p->domain_key_fn == NULL
                        || p->domain_key_fn(p->domain_key_ctx, cs->hdr.domain_id,
                                            cs->hdr.key_version, cs->hdr.salt_index, key_buf)
                               != CDB_OK) {
                        cdb_crypto_wipe(key_buf, sizeof key_buf);
                        return CDB_E_SECURITY;
                    }
                    cdb_crypto_wipe(key_buf, sizeof key_buf);
                } else if (cs->hdr.flags & CDB_PAGE_FLAG_TAMPER_EVIDENT) {
                    if (!p->has_integrity_key)
                        return CDB_E_SECURITY;
                }
                cs->lru = ++p->cache_clock;
                memcpy(page, cs->page, p->page_size);
                if (h != NULL)
                    *h = cs->hdr;
                return CDB_OK;
            }
        }
    }

    if ((s = cdb_storage_read(e.state == CDB_ANCHOR_PRIVATE ? &p->overlay : &p->st,
                              phys_offset(p, e.phys), page, p->page_size))
        != CDB_OK)
        return s == CDB_E_TRUNCATED ? CDB_E_CORRUPT : s;
    if ((s = pager_open_page(p, page, h, e.state == CDB_ANCHOR_PRIVATE)) != CDB_OK)
        return s;
    if (h->logical_id != lid)
        return CDB_E_CORRUPT;

    if (p->cache_slots != NULL && p->cache_count > 0) {
        size_t set_idx = (size_t)((lid * 2654435761ULL) % (uint64_t)p->cache_sets);
        size_t base = set_idx * 4u;
        size_t count = p->cache_sets == 1 ? p->cache_count : 4u;
        size_t best_i = 0;
        uint64_t min_lru = UINT64_MAX;
        size_t i;
        for (i = 0; i < count; i++) {
            cdb_page_cache_slot *cs = &p->cache_slots[base + i];
            if (cs->lid == 0) {
                best_i = i;
                break;
            }
            if (cs->lru < min_lru) {
                min_lru = cs->lru;
                best_i = i;
            }
        }
        cdb_page_cache_slot *victim = &p->cache_slots[base + best_i];
        victim->lid = lid;
        victim->phys = e.phys;
        victim->state = e.state;
        victim->hdr = *h;
        victim->lru = ++p->cache_clock;
        memcpy(victim->page, page, p->page_size);
    }
    return CDB_OK;
}

/* Marks lid released and puts its physical page on the free list. The page
 * itself is not touched: the committed state may still reference it until
 * the next commit lands. CDB_E_NOT_FOUND if lid has no live page. */
cdb_status cdb_pager_free(cdb_pager *p, uint64_t lid)
{
    cdb_pager_node *leaf;
    cdb_anchor_entry e;
    size_t slot;
    cdb_status s;

    if (p->read_only)
        return CDB_E_READ_ONLY;
    if ((s = entry_get(p, lid, &leaf, &slot, &e)) != CDB_OK)
        return s;
    if (e.state != CDB_ANCHOR_LIVE && e.state != CDB_ANCHOR_PRIVATE)
        return CDB_E_NOT_FOUND;
    if ((s = load_ancestors(p, leaf)) != CDB_OK)
        return s;
    if (!p->private_mode && (s = free_push(p, e.phys, 1)) != CDB_OK)
        return s;
    e.phys = 0;
    e.state = CDB_ANCHOR_RELEASED;
    cache_invalidate(p, lid);
    return entry_set(p, leaf, slot, &e);
}

/* Returns lid's raw anchor entry, whatever its state. */
cdb_status cdb_pager_lookup(cdb_pager *p, uint64_t lid, cdb_anchor_entry *out)
{
    cdb_pager_node *leaf;
    size_t slot;
    return entry_get(p, lid, &leaf, &slot, out);
}

/* -------------------------------------------------------- multi-page extents */

cdb_status cdb_pager_alloc_extent(cdb_pager *p, uint32_t npages, uint64_t *base_lid)
{
    cdb_pager_node *leaf;
    cdb_anchor_entry e;
    size_t slot;
    uint64_t lid, base;
    cdb_status s;

    if (p == NULL || base_lid == NULL)
        return CDB_E_INVALID_ARG;
    if (p->read_only)
        return CDB_E_READ_ONLY;
    /* Extents are an archive-only format; the overlay keeps its single-page
     * layout (fail closed so the caller falls back to a chain). */
    if (p->private_mode)
        return CDB_E_STATE;
    /* Bound the span (CWE-190): a single page is not an extent, and a run above
     * the cap is refused rather than driving an oversized allocation. */
    if (npages < 2 || npages > CDB_EXTENT_MAX_PAGES)
        return CDB_E_OUT_OF_BUDGET;

    /* Do the fallible steps (lid, leaf, ancestors) before consuming physical
     * pages, so a failure never leaves an orphaned run. */
    if ((s = cdb_pager_alloc(p, &lid)) != CDB_OK)
        return s;
    if ((s = entry_get(p, lid, &leaf, &slot, &e)) != CDB_OK)
        return s;
    if ((s = load_ancestors(p, leaf)) != CDB_OK)
        return s;

    if ((s = alloc_phys_run(p, npages, &base)) != CDB_OK)
        return s;
    e.phys = base;
    e.size_log2 = zone_log2_at(p, base); /* the target zone's size class (C2) */
    e.state = CDB_ANCHOR_LIVE;
    e.extent_len = (uint16_t)npages;
    if ((s = entry_set(p, leaf, slot, &e)) != CDB_OK)
        return s;

    /* Advertise the format the first time an extent exists, carried into the
     * next commit header (header.c keeps it; an old build then refuses the file
     * via the unknown-incompatible check). */
    p->hs.record.incompat_flags |= CDB_FEATURE_MULTIPAGE_EXTENT;
    p->dirty = 1;
    *base_lid = lid;
    return CDB_OK;
}

cdb_status cdb_pager_free_extent(cdb_pager *p, uint64_t base_lid)
{
    cdb_pager_node *leaf;
    cdb_anchor_entry e;
    size_t slot;
    cdb_status s;

    if (p == NULL)
        return CDB_E_INVALID_ARG;
    if (p->read_only)
        return CDB_E_READ_ONLY;
    if ((s = entry_get(p, base_lid, &leaf, &slot, &e)) != CDB_OK)
        return s;
    if (e.state != CDB_ANCHOR_LIVE && e.state != CDB_ANCHOR_PRIVATE)
        return CDB_E_NOT_FOUND;
    if (e.extent_len < 2)
        return CDB_E_INVALID_ARG; /* a single page: use cdb_pager_free */
    if ((s = load_ancestors(p, leaf)) != CDB_OK)
        return s;
    /* The whole run returns to the free-space list as one range; free_push
     * coalesces it exactly as the single-page free path does. */
    if (!p->private_mode && (s = free_push(p, e.phys, e.extent_len)) != CDB_OK)
        return s;
    e.phys = 0;
    e.state = CDB_ANCHOR_RELEASED;
    e.extent_len = 0;
    cache_invalidate(p, base_lid);
    return entry_set(p, leaf, slot, &e);
}

cdb_status cdb_pager_write_extent(cdb_pager *p, uint64_t base_lid, uint32_t npages,
                                  const cdb_page_header *tmpl, const void *payload, size_t len)
{
    cdb_anchor_entry e;
    cdb_page_header h;
    size_t span, cap;
    cdb_status s;

    if (p == NULL || tmpl == NULL || (payload == NULL && len != 0))
        return CDB_E_INVALID_ARG;
    if (p->read_only)
        return CDB_E_READ_ONLY;
    if (p->private_mode)
        return CDB_E_STATE;
    if (npages < 2 || npages > CDB_EXTENT_MAX_PAGES)
        return CDB_E_INVALID_ARG;
    if (p->cfg.extent_scratch == NULL)
        return CDB_E_STATE;
    span = (size_t)npages * p->page_size;
    if (span > p->cfg.extent_scratch_size)
        return CDB_E_BUFFER_TOO_SMALL;
    cap = cdb_page_capacity(p->fmt, span);
    if (cap == 0 || len > cap)
        return CDB_E_INVALID_ARG;
    if ((s = cdb_pager_lookup(p, base_lid, &e)) != CDB_OK)
        return s;
    if (e.state != CDB_ANCHOR_LIVE || e.extent_len != npages)
        return CDB_E_STATE;

    memset(p->cfg.extent_scratch, 0, span);
    if (len)
        memcpy(p->cfg.extent_scratch + payload_off(p), payload, len);
    h = *tmpl;
    h.logical_id = base_lid;
    h.payload_len = (uint32_t)len;
    s = write_extent_at(p, p->cfg.extent_scratch, &h, e.phys, span);
    if (s == CDB_OK)
        cache_invalidate(p, base_lid);
    return s;
}

cdb_status cdb_pager_read_extent(cdb_pager *p, uint64_t base_lid, uint32_t npages,
                                 cdb_page_header *h, const uint8_t **body, size_t *vlen)
{
    cdb_anchor_entry e;
    cdb_page_header hh;
    size_t span, cap;
    cdb_status s;

    if (p == NULL || h == NULL || body == NULL || vlen == NULL)
        return CDB_E_INVALID_ARG;
    *body = NULL;
    *vlen = 0;
    /* Treat extent_len as untrusted: an out-of-range value is a forged/corrupt
     * entry, rejected before it sizes the read (CWE-20/CWE-190). */
    if (npages < 2 || npages > CDB_EXTENT_MAX_PAGES)
        return CDB_E_CORRUPT;
    if (p->cfg.extent_scratch == NULL)
        return CDB_E_STATE;
    span = (size_t)npages * p->page_size;
    if (span > p->cfg.extent_scratch_size)
        return CDB_E_BUFFER_TOO_SMALL;
    if ((s = cdb_pager_lookup(p, base_lid, &e)) != CDB_OK)
        return s;
    if (e.state != CDB_ANCHOR_LIVE)
        return CDB_E_NOT_FOUND;
    if (e.extent_len != npages || e.phys < p->data_start)
        return CDB_E_CORRUPT;

    /* Read and verify the whole span as one sealed unit. A short read (fewer
     * than npages pages durable) or a tag/CRC mismatch fails closed; no value
     * bytes are exposed until the span verifies (FR8). */
    if ((s = cdb_storage_read(&p->st, phys_offset(p, e.phys), p->cfg.extent_scratch, span))
        != CDB_OK)
        return s == CDB_E_TRUNCATED ? CDB_E_CORRUPT : s;
    if ((s = pager_open_span(p, p->cfg.extent_scratch, &hh, 0, span)) != CDB_OK)
        return s;
    if (hh.logical_id != base_lid)
        return CDB_E_CORRUPT;
    cap = cdb_page_capacity(p->fmt, span);
    if (cap == 0 || hh.payload_len > cap)
        return CDB_E_CORRUPT;
    *h = hh;
    *body = p->cfg.extent_scratch + payload_off(p);
    *vlen = hh.payload_len;
    return CDB_OK;
}

/* Writes one dirty node's two copies at the given pages, then points its
 * parent at them. Nodes must be flushed from the leaves up, so that each
 * parent is still dirty (and so still unwritten) when its child's new
 * addresses are stored into it. The root's new pages go to p->root_primary
 * and p->root_mirror, which the header commit then records. */
static cdb_status flush_node(cdb_pager *p, cdb_pager_node *n, uint64_t new_p, uint64_t new_m)
{
    int root = node_is_root(p, n->level, n->number);
    cdb_page_header h;
    cdb_status s;

#ifdef CDB_PERF_COUNTERS
    CDB_PERF_INC(&g_pager_pc, commit_node_flushes, 1); /* #113: one dirty node flushed */
    if (getenv("CDB_PERF_CHAOS") != NULL)
        CDB_PERF_INC(&g_pager_pc, commit_node_flushes, 1); /* chaos: inflate commit work -> RED */
#endif

    /* The root carries the allocation counter and the free-list chain roots
     * (spec 14.7.6); refresh them in both copies. */
    if (root) {
        size_t i;
        for (i = 0; i < 2; i++) {
            uint8_t *area = (i ? n->mirror : n->primary) + payload_off(p) + NODE_HDR;
            cdb_store_u64(area, p->next_lid, p->order);
            cdb_store_u64(area + 8, p->free_root, p->order);
            cdb_store_u64(area + 16, p->free_mirror, p->order);
        }
    }
    if (n->level == 0) /* leaf copies hold identical entries */
        memcpy(n->mirror + payload_off(p), n->primary + payload_off(p),
               p->page_size - payload_off(p) - cdb_page_trailer_size(p->fmt));

    memset(&h, 0, sizeof h);
    h.type = CDB_PAGE_TYPE_ANCHOR_MAP;
    h.payload_len = (uint32_t)cdb_page_capacity(p->fmt, p->page_size);
    if ((s = write_page_at(p, n->primary, &h, new_p)) != CDB_OK)
        return s;
    if ((s = write_page_at(p, n->mirror, &h, new_m)) != CDB_OK)
        return s;
    n->phys_primary = new_p;
    n->phys_mirror = new_m;
    n->dirty = 0;

    /* Record the new locations one level up: in the pager for the root, or
     * in the parent's matching entry (primary into primary, mirror into
     * mirror) for any other node. */
    if (root) {
        p->root_primary = new_p;
        p->root_mirror = new_m;
    } else {
        cdb_pager_node *parent = find_node(p, n->level + 1, n->number / p->inner_fan);
        size_t at;
        if (parent == NULL || !parent->dirty)
            return CDB_E_STATE; /* ancestors of a dirty node are always dirty */
        at = entries_off(p, node_is_root(p, parent->level, parent->number))
             + (size_t)(n->number % p->inner_fan) * p->addr_width;
        store_addr(p, parent->primary + at, new_p);
        store_addr(p, parent->mirror + at, new_m);
    }
    return CDB_OK;
}

/* The commit (spec 3.2, 14.7.8). The ordering is what makes it crash safe:
 * every new page is made durable (barrier) before the header that points at
 * it is written, and the header write is the single step that switches the
 * file to the new state. A crash anywhere before that leaves the previous
 * header, and everything it references, untouched. */
cdb_status cdb_pager_commit(cdb_pager *p)
{
    cdb_pager_node *root;
    uint64_t root_p, root_m;
    cdb_header rec;
    unsigned level;
    size_t i;
    cdb_status s;

    if (p->read_only)
        return CDB_E_READ_ONLY;
    if (!p->dirty)
        return CDB_OK;
    if (p->private_mode)
        return CDB_E_STATE; /* only the baton holder commits (spec 5.9.1) */
    /* The salt table (spec 14.2.8) changes in the commit whose pages use it. */
    if (p->sess.precommit != NULL
        && (s = p->sess.precommit(p->sess.ctx, p->hs.record.committed_seq + 1u, p->salt_used))
               != CDB_OK)
        return s;

    /* Step 1 barrier: data pages written since the last commit are durable. */
    if ((s = cdb_storage_sync(&p->st)) != CDB_OK)
        return s;

    /* Space freed by commits before the latest one is now reusable. */
    free_normalize(p);

    /* Every commit rewrites the root, since the root records the chains. */
    if ((s = get_node(p, p->depth - 1, 0, &root)) != CDB_OK)
        return s;
    root->dirty = 1;

    /* Everything this commit replaces becomes free: the previous free-space
     * chains and the old copies of every node about to be rewritten. */
    if ((s = free_old_chain(p, p->free_root)) != CDB_OK)
        return s;
    if ((s = free_old_chain(p, p->free_mirror)) != CDB_OK)
        return s;
    for (i = 0; i < p->node_count; i++) {
        cdb_pager_node *n = &p->cfg.nodes[i];
        if (n->in_use && n->dirty) {
            if ((s = free_push(p, n->phys_primary, 1)) != CDB_OK)
                return s;
            if ((s = free_push(p, n->phys_mirror, 1)) != CDB_OK)
                return s;
        }
    }

    /* Step 2: the anchor map from the leaves up. The root's pages and the
     * chains are allocated last, so the chains record the final list. */
    for (level = 0; level + 1 < p->depth; level++) {
        for (i = 0; i < p->node_count; i++) {
            cdb_pager_node *n = &p->cfg.nodes[i];
            if (n->in_use && n->dirty && n->level == level) {
                uint64_t np, nm;
                /* Anchor-map metadata lives in zone 0 and must never open a
                 * zone (no commit re-entrancy); zone 0 exhaustion fails closed. */
                if ((s = alloc_phys_z(p, 0, 0, &np)) != CDB_OK)
                    return s;
                if ((s = alloc_phys_z(p, 0, 0, &nm)) != CDB_OK)
                    return s;
                if ((s = flush_node(p, n, np, nm)) != CDB_OK)
                    return s;
            }
        }
    }
    /* Steps 3 to 6 of spec 14.7.8: reserve the root's pages, write both
     * free-space chains, write the root (which records the chain roots),
     * then a barrier so all of it is durable before any header points to
     * it. */
    if ((s = alloc_phys_z(p, 0, 0, &root_p)) != CDB_OK)
        return s;
    if ((s = alloc_phys_z(p, 0, 0, &root_m)) != CDB_OK)
        return s;
    free_normalize(p);
    if ((s = write_free_chains(p)) != CDB_OK)
        return s;
    if ((s = flush_node(p, root, root_p, root_m)) != CDB_OK)
        return s;
    if ((s = cdb_storage_sync(&p->st)) != CDB_OK)
        return s;

    /* Step 3: the catalog root slot, when the catalog changed. */
    if (p->cat_dirty) {
        if ((s = write_catroot(p)) != CDB_OK)
            return s;
        if ((s = cdb_storage_sync(&p->st)) != CDB_OK)
            return s;
    }

    /* Step 4: the header commit. This is the switch-over point: once the
     * new header slot is durable, the new anchor map is the committed state.
     * cdb_header_commit raises committed_seq by one. */
    rec = p->hs.record;
    rec.anchor_root = p->root_primary;
    rec.anchor_mirror_root = p->root_mirror;
    rec.append_point = p->append_point;
    rec.page_seq_hwm = p->seq_hwm;
    if (p->guard != NULL && (s = p->guard(p->guard_ctx)) != CDB_OK)
        return s;
    if ((s = cdb_header_commit(&p->st, &p->hs, &rec)) != CDB_OK)
        return s;
    /* Pages written from now on are newer than this commit, so they may be
     * overwritten in place until the next one (see written_since_commit). */
    p->dirty = 0;
    p->seq_at_commit = p->next_seq;
    p->salt_index = 0; /* the table may change before the next commit */
    p->salt_used = 0;
    if (p->cat_dirty) {
        p->cat_dirty = 0;
        p->cat_exists = 1;
    }
    return CDB_OK;
}

/* -------------------------------------------------------- compaction */

/* Lowest page that may be reused now, or 0 if none. */
static uint64_t lowest_reusable(const cdb_pager *p)
{
    size_t i;
    for (i = 0; i < p->free_len; i++)
        if (reusable(p, p->cfg.free_list[i].freed_seq))
            return p->cfg.free_list[i].start;
    return 0;
}

/* See cdb_pager.h. The append point is lowered by a normal commit first, and
 * only after that commit is durable is the file truncated: a crash between
 * the two leaves a slightly longer file, which is harmless. */
cdb_status cdb_pager_reclaim_tail(cdb_pager *p, uint64_t *reclaimed)
{
    uint64_t end = p->append_point, size;
    cdb_status s;

    *reclaimed = 0;
    if (p->read_only)
        return CDB_E_READ_ONLY;
    if (p->dirty || p->private_mode)
        return CDB_E_STATE; /* commit first; only the baton holder writes */
    /* The free tail: extents that reach the append point and may be reused. */
    while (p->free_len > 0) {
        cdb_free_extent *last = &p->cfg.free_list[p->free_len - 1];
        if (last->start + last->len != end || !reusable(p, last->freed_seq))
            break;
        end = last->start;
        p->free_len--;
    }
    if (end < p->append_point) {
        *reclaimed = p->append_point - end;
        p->append_point = end;
        p->dirty = 1;
        if ((s = cdb_pager_commit(p)) != CDB_OK)
            return s;
    }
    /* Neither header slot's state references anything past the append point,
     * including pages a crash left behind (spec 3.7). */
    if ((s = cdb_storage_size(&p->st, &size)) != CDB_OK)
        return s;
    if (size > phys_offset(p, p->append_point)) {
        s = cdb_storage_truncate(&p->st, phys_offset(p, p->append_point));
        if (s == CDB_E_UNSUPPORTED)
            return CDB_OK; /* this medium keeps its size */
        if (s != CDB_OK)
            return s;
        s = cdb_storage_sync(&p->st);
        if (s != CDB_OK)
            return s;
    }
    if (*reclaimed > 0)
        cdb_pager_cache_wipe_domain(p, 0);
    return CDB_OK;
}

/* Number of cache slots holding dirty (unevictable) nodes. */
static size_t dirty_nodes(const cdb_pager *p)
{
    size_t i, n = 0;
    for (i = 0; i < p->node_count; i++)
        if (p->cfg.nodes[i].in_use && p->cfg.nodes[i].dirty)
            n++;
    return n;
}

/* Marks every anchor-map node with a copy at or beyond target dirty, so the
 * next commit rewrites it into lower space. Commits along the way whenever
 * the node cache is nearly full of dirty nodes. */
static cdb_status relocate_nodes(cdb_pager *p, uint64_t target, uint64_t max_moves, uint64_t *moved)
{
    /* count = number of nodes on the current level; starts with the leaves. */
    uint64_t count = p->depth == 1 ? 1 : (p->next_lid + p->leaf_fan - 1) / p->leaf_fan;
    unsigned level;
    cdb_status s;

    /* Every level except the root, which is rewritten by every commit
     * anyway. */
    for (level = 0; level + 1 < p->depth; level++) {
        uint64_t number;
        for (number = 0; number < count && *moved < max_moves; number++) {
            cdb_pager_node *n;
            if ((s = get_node(p, level, number, &n)) != CDB_OK)
                return s;
            if (n->dirty || (n->phys_primary < target && n->phys_mirror < target))
                continue;
            if (n->phys_primary == 0 && n->phys_mirror == 0)
                continue; /* never written: nothing to move */
            if ((s = mark_dirty(p, n)) != CDB_OK)
                return s;
            (*moved)++;
            if (dirty_nodes(p) + p->depth + 2u >= p->node_count
                && (s = cdb_pager_commit(p)) != CDB_OK)
                return s;
        }
        count = (count + p->inner_fan - 1) / p->inner_fan;
    }
    return CDB_OK;
}

cdb_status cdb_pager_compact(cdb_pager *p, uint64_t max_moves, uint64_t *moved, uint64_t *reclaimed)
{
    uint64_t lid, target;
    cdb_status s;

    *moved = 0;
    *reclaimed = 0;
    if (p->read_only)
        return CDB_E_READ_ONLY;
    if (p->dirty || p->private_mode)
        return CDB_E_STATE; /* commit first; only the baton holder writes */

    /* Space freed by the latest commit is not reusable yet. A fence commit
     * makes everything freed so far eligible. */
    {
        size_t i;
        for (i = 0; i < p->free_len; i++) {
            if (p->cfg.free_list[i].freed_seq >= p->hs.record.committed_seq) {
                p->dirty = 1;
                if ((s = cdb_pager_commit(p)) != CDB_OK)
                    return s;
                break;
            }
        }
    }

    /* Step 1: move live data pages.
     * The file could end at `target` if every reusable page were filled.
     * Copy live pages at or beyond it down into holes below it
     * (spec 3.4 step 1). Pages already below it stay where they are, so
     * compacting a compact file moves nothing. */
    {
        uint64_t free_pages = 0;
        size_t i;
        for (i = 0; i < p->free_len; i++)
            if (reusable(p, p->cfg.free_list[i].freed_seq))
                free_pages += p->cfg.free_list[i].len;
        target = p->append_point - free_pages;
    }
    for (lid = 1; lid < p->next_lid && *moved < max_moves; lid++) {
        cdb_anchor_entry e;
        cdb_page_header h;
        uint64_t hole = lowest_reusable(p);
        if (hole == 0 || hole >= target)
            break;
        if ((s = cdb_pager_lookup(p, lid, &e)) != CDB_OK)
            return s;
        if (e.state != CDB_ANCHOR_LIVE || e.phys < target)
            continue;
        /* Read into page2 (pager_write uses scratch) and rewrite with
         * may_rewrite = 0, which forces a new page; alloc_phys hands out the
         * lowest reusable hole. The header template is kept as read. */
        if ((s = cdb_pager_read(p, lid, p->page2, &h)) != CDB_OK)
            return s;
        if ((s = pager_write(p, lid, &h, p->page2 + payload_off(p), h.payload_len, 0)) != CDB_OK)
            return s;
        (*moved)++;
        if (dirty_nodes(p) + p->depth + 2u >= p->node_count && (s = cdb_pager_commit(p)) != CDB_OK)
            return s;
    }
    /* Anchor-map nodes living in the high region must move too. */
    if ((s = relocate_nodes(p, target, max_moves, moved)) != CDB_OK)
        return s;
    if (*moved > 0) {
        /* Steps 2 and 3: the anchors and the header. The old copies are freed
         * by this commit, so they become reusable one commit later. */
        p->dirty = 1;
        if ((s = cdb_pager_commit(p)) != CDB_OK)
            return s;
        p->dirty = 1;
        if ((s = cdb_pager_commit(p)) != CDB_OK)
            return s;
    }
    /* Step 4: release the freed tail. */
    s = cdb_pager_reclaim_tail(p, reclaimed);
    if (*moved > 0)
        cdb_pager_cache_wipe_domain(p, 0);
    return s;
}

/* -------------------------------------------------------- sharing */

cdb_status cdb_pager_set_private(cdb_pager *p, const cdb_storage *overlay)
{
    if (p->dirty)
        return CDB_E_STATE;
    cdb_pager_cache_wipe_domain(p, 0);
    if (overlay == NULL) {
        p->private_mode = 0;
        return CDB_OK;
    }
    p->overlay = *overlay;
    p->private_mode = 1;
    p->ov_next = 1;
    return CDB_OK;
}

/* Opening again is exactly "load the committed state"; the settings for
 * sharing and the session are the only things that outlive it. */
cdb_status cdb_pager_reload(cdb_pager *p)
{
    cdb_storage st = p->st, overlay = p->overlay;
    cdb_pager_config cfg = p->cfg;
    int private_mode = p->private_mode;
    uint64_t reuse_below = p->reuse_below;
    cdb_status (*guard)(void *) = p->guard;
    void *guard_ctx = p->guard_ctx;
    cdb_pager_session sess = p->sess;
    cdb_status s = cdb_pager_open(p, &st, &cfg);
    p->sess = sess;
    p->private_mode = private_mode;
    p->overlay = overlay;
    p->ov_next = 1;
    p->reuse_below = reuse_below;
    p->guard = guard;
    p->guard_ctx = guard_ctx;
    return s;
}

void cdb_pager_set_reuse_below(cdb_pager *p, uint64_t seq)
{
    p->reuse_below = seq;
}

void cdb_pager_set_guard(cdb_pager *p, cdb_status (*guard)(void *ctx), void *ctx)
{
    p->guard = guard;
    p->guard_ctx = ctx;
}

/* -------------------------------------------------- reconciled-write-set ring */

/* See cdb_pager.h. The ring region is one pinned page of the ring's own
 * self-describing, CRC-protected bytes, rooted by the header region anchor for
 * CDB_REGION_FEATURE_WRITESET_RING. It is not wrapped in a sealed page frame, so
 * a committer reads it verbatim from an archive snapshot (no anchor-map walk),
 * and a torn or half-published region is caught by the ring's own CRC on decode
 * (fail-closed) rather than requiring page-frame verification here. */

cdb_status cdb_pager_read_wsring_region(const cdb_pager *p, const cdb_storage *archive_st,
                                        const cdb_header_state *hs, uint8_t *buf, size_t cap,
                                        size_t *len)
{
    cdb_region_anchor a;
    size_t rlen;
    cdb_status s;

    if (len != NULL)
        *len = 0;
    if (p == NULL || archive_st == NULL || hs == NULL || buf == NULL || len == NULL)
        return CDB_E_INVALID_ARG;
    if (!cdb_header_region_find(&hs->record, CDB_REGION_FEATURE_WRITESET_RING, &a))
        return CDB_E_NOT_FOUND; /* absent anchor: the conservative gate applies */
    /* The region is one pinned page; a size that does not fit the page or the
     * caller's buffer, or a page below the data area, is a cannot-read -> the
     * caller takes the conservative reject (fail-closed). */
    rlen = a.size_hint;
    if (rlen == 0 || rlen > p->page_size || rlen > cap || a.anchor < p->data_start)
        return CDB_E_CORRUPT;
    s = cdb_storage_read(archive_st, phys_offset(p, a.anchor), buf, rlen);
    if (s != CDB_OK)
        return s == CDB_E_TRUNCATED ? CDB_E_CORRUPT : s; /* short/torn -> reject */
    *len = rlen;
    return CDB_OK;
}

cdb_status cdb_pager_wsring_publish(cdb_pager *p, const uint8_t *region, size_t len)
{
    uint64_t old_phys = 0, new_phys;
    cdb_region_anchor a;
    cdb_status s;

    if (p == NULL || region == NULL)
        return CDB_E_INVALID_ARG;
    if (p->read_only || p->private_mode)
        return CDB_E_STATE; /* only the baton holder publishes (spec 5.9.1) */
    if (len == 0 || len > p->page_size)
        return CDB_E_INVALID_ARG;
    if (cdb_header_region_find(&p->hs.record, CDB_REGION_FEATURE_WRITESET_RING, &a))
        old_phys = a.anchor;

    /* Copy-on-write: a fresh page in zone 0 (resolvable by the uniform rule), so
     * a committer reading the old anchor from a still-pinned snapshot keeps
     * seeing intact bytes. Metadata zone, no grow. */
    if ((s = alloc_phys_z(p, 0, 0, &new_phys)) != CDB_OK)
        return s;
    if (p->guard != NULL && (s = p->guard(p->guard_ctx)) != CDB_OK)
        return s;
    if ((s = cdb_storage_program(&p->st, phys_offset(p, new_phys), region, len)) != CDB_OK)
        return s;
    if (!cdb_header_region_set(&p->hs.record, CDB_REGION_FEATURE_WRITESET_RING, new_phys,
                               (uint32_t)len))
        return CDB_E_STATE; /* no anchor slot free: stays unadvertised (conservative) */
    /* Reclaim the previous ring page. A full free list is not fatal here: the
     * new ring is already rooted, so the worst case is one unreclaimed page
     * (space, never correctness). */
    if (old_phys != 0 && old_phys >= p->data_start)
        (void)free_push(p, old_phys, 1);
    p->dirty = 1;
    return CDB_OK;
}

/* -------------------------------------------------- page-size zone table (ADR-0008 C1) */

cdb_status cdb_pager_zone_table_decode(const uint8_t *in, size_t len, cdb_byte_order order,
                                       uint8_t default_page_log2, cdb_zone_snapshot *out)
{
    return zone_table_decode(in, len, order, default_page_log2, out);
}

cdb_status cdb_pager_resolve_phys(const cdb_pager *p, uint64_t phys, uint64_t *byte)
{
    if (p == NULL || byte == NULL)
        return CDB_E_INVALID_ARG;
    if (!p->zones.zoned) {
        *byte = phys * (uint64_t)p->page_size;
        return CDB_OK;
    }
    if (zone_resolve(&p->zones, phys, byte))
        return CDB_OK;
    return CDB_E_CORRUPT; /* phys in no zone: fail closed, never a mis-resolved offset */
}

cdb_status cdb_pager_zone_check(const cdb_pager *p, uint64_t phys, uint8_t size_log2)
{
    const cdb_zone *z;
    if (p == NULL)
        return CDB_E_INVALID_ARG;
    if (!p->zones.zoned)
        return CDB_OK; /* uniform: every page is the default size */
    z = zone_for_phys(&p->zones, phys);
    if (z == NULL)
        return CDB_E_CORRUPT;
    return z->page_log2 == size_log2 ? CDB_OK : CDB_E_CORRUPT;
}

cdb_status cdb_pager_read_zone_region(const cdb_pager *p, const cdb_storage *archive_st,
                                      const cdb_header_state *hs, uint8_t *buf, size_t cap,
                                      size_t *len)
{
    cdb_region_anchor a;
    size_t rlen;
    cdb_status s;

    if (len != NULL)
        *len = 0;
    if (p == NULL || archive_st == NULL || hs == NULL || buf == NULL || len == NULL)
        return CDB_E_INVALID_ARG;
    if (!cdb_header_region_find(&hs->record, CDB_REGION_FEATURE_PAGE_ZONES, &a))
        return CDB_E_NOT_FOUND; /* absent anchor: the conservative gate applies */
    /* One pinned page; a size that does not fit the page or the caller's buffer,
     * or a page below the data area, is a cannot-read -> fail closed. */
    rlen = a.size_hint;
    if (rlen == 0 || rlen > p->page_size || rlen > cap || a.anchor < p->data_start)
        return CDB_E_CORRUPT;
    /* The region page lives in zone 0, resolved by the uniform rule (phys *
     * 1<<default_page_log2) before the table is parsed: this is what breaks the
     * bootstrap chicken-and-egg (ADR-0008 D1). At open time p->zones.zoned is 0,
     * so phys_offset already applies that rule; afterwards a zone-0 phys resolves
     * identically, so the read is correct either way. */
    s = cdb_storage_read(archive_st, phys_offset(p, a.anchor), buf, rlen);
    if (s != CDB_OK)
        return s == CDB_E_TRUNCATED ? CDB_E_CORRUPT : s; /* short / torn -> reject */
    *len = rlen;
    return CDB_OK;
}

cdb_status cdb_pager_zones_publish(cdb_pager *p, const uint8_t *region, size_t len)
{
    uint64_t old_phys = 0, new_phys;
    cdb_region_anchor a;
    cdb_status s;

    if (p == NULL || region == NULL)
        return CDB_E_INVALID_ARG;
    if (p->read_only || p->private_mode)
        return CDB_E_STATE; /* only the baton holder publishes (spec 5.9.1) */
    if (len == 0 || len > p->page_size)
        return CDB_E_INVALID_ARG;
    if (cdb_header_region_find(&p->hs.record, CDB_REGION_FEATURE_PAGE_ZONES, &a))
        old_phys = a.anchor;

    /* Copy-on-write: a fresh page in zone 0 (resolvable by the uniform rule
     * before the table is parsed), so a committer reading the old anchor from a
     * still-pinned snapshot keeps seeing intact bytes. Zone 0, no grow: a grow's
     * own republish allocates here without re-entering a grow. */
    if ((s = alloc_phys_z(p, 0, 0, &new_phys)) != CDB_OK)
        return s;
    if (p->guard != NULL && (s = p->guard(p->guard_ctx)) != CDB_OK)
        return s;
    if ((s = cdb_storage_program(&p->st, phys_offset(p, new_phys), region, len)) != CDB_OK)
        return s;
    if (!cdb_header_region_set(&p->hs.record, CDB_REGION_FEATURE_PAGE_ZONES, new_phys,
                               (uint32_t)len))
        return CDB_E_STATE; /* no anchor slot free: stays unadvertised (conservative) */
    if (old_phys != 0 && old_phys >= p->data_start)
        (void)free_push(p, old_phys, 1);
    p->dirty = 1;
    return CDB_OK;
}

cdb_status cdb_pager_zone_establish_2(cdb_pager *p, uint8_t z1_page_log2, uint64_t z0_npages,
                                      uint64_t z1_npages)
{
    uint8_t img[256]; /* >= zone_table_len(CDB_PAGER_ZONE_MAX) */
    cdb_zone zones[2];
    uint64_t z0_byte_span, end_byte;
    size_t len;
    cdb_status s;

    if (p == NULL)
        return CDB_E_INVALID_ARG;
    if (p->read_only || p->private_mode || p->dirty)
        return CDB_E_STATE; /* establish on a clean, writable, committed file only */
    if (z1_page_log2 < CDB_PAGER_ZONE_PAGE_LOG2_MIN || z1_page_log2 > CDB_PAGER_ZONE_PAGE_LOG2_MAX)
        return CDB_E_INVALID_ARG;
    if (z0_npages == 0 || z1_npages == 0)
        return CDB_E_INVALID_ARG;
    /* Zone 0 must hold everything already written plus the region page this
     * publish allocates; the subsequent commit also stays within zone 0. The
     * caller gives zone 0 generous room (no allocator runs into zone 1 in C1). */
    if (z0_npages <= p->append_point)
        return CDB_E_INVALID_ARG;
    if (!zone_mul_ok(z0_npages, p->hs.record.default_page_log2, 0, &z0_byte_span))
        return CDB_E_INVALID_ARG;

    zones[0].first_phys = 0;
    zones[0].npages = z0_npages;
    zones[0].base_byte = 0;
    zones[0].page_log2 = p->hs.record.default_page_log2;
    zones[1].first_phys = z0_npages;
    zones[1].npages = z1_npages;
    zones[1].base_byte = z0_byte_span;
    zones[1].page_log2 = z1_page_log2;
    if (!zone_mul_ok(z1_npages, z1_page_log2, z0_byte_span, &end_byte))
        return CDB_E_INVALID_ARG; /* second zone would overflow uint64_t */

    len = cdb_pager_zone_table_encode(img, sizeof img, zones, 2u, p->order);
    if (len == 0)
        return CDB_E_INVALID_ARG;
    if ((s = cdb_pager_zones_publish(p, img, len)) != CDB_OK)
        return s;
    /* Flip the file to zoned and advertise the gate; the publish rooted the
     * anchor and set p->dirty, so the commit makes page_mode, the feature bit
     * and the region all durable together (publish-after-sync). */
    p->hs.record.page_mode = 1;
    p->hs.record.incompat_flags |= CDB_FEATURE_PAGE_ZONES;
    p->dirty = 1;
    if ((s = cdb_pager_commit(p)) != CDB_OK)
        return s;
    /* Make this handle resolve through the just-published table (a reopen would
     * reach the same snapshot through setup's load_zone_table). */
    if ((s = load_zone_table(p)) != CDB_OK)
        return s;
    /* Recover the per-zone frontiers so this handle allocates zone-aware without
     * a reopen (ADR-0008 C2): zone 0 holds the committed frontier, higher zones
     * start empty. */
    zone_frontiers_recover(p);
    return CDB_OK;
}

/* -------------------------------------------------- zone-aware allocation target (ADR-0008 C2) */

cdb_status cdb_pager_alloc_target(cdb_pager *p, unsigned zone_index)
{
    if (p == NULL)
        return CDB_E_INVALID_ARG;
    /* Zone 0 (the default-size zone) is always a valid target, uniform or zoned;
     * any other index is valid only for a zoned file within its zone count. */
    if (zone_index != 0) {
        if (!p->zones.zoned || zone_index >= p->zones.count)
            return CDB_E_INVALID_ARG;
    }
    p->alloc_zi = zone_index;
    return CDB_OK;
}

/* -------------------------------------------- zone selection by page size (ADR-0008 C3) */

/* Well-formedness guard for the page-layout FSM (see cdb_page_layout): the mode
 * and the zone count must agree. UNIFORM carries no zones; ZONED carries between
 * two and CDB_PAGER_ZONE_MAX. Every transition validates the candidate snapshot
 * through this BEFORE publishing, so an illegal combination (a "zoned" table with
 * one zone, or a "uniform" one that still holds zones) is rejected fail-closed
 * rather than becoming resolvable state. Returns 1 if well-formed, 0 otherwise. */
static int zone_snapshot_wf(const cdb_zone_snapshot *s)
{
    if (s->zoned == CDB_LAYOUT_UNIFORM)
        return s->count <= 1u; /* 0, or the degenerate zone-0 placeholder at open */
    if (s->zoned == CDB_LAYOUT_ZONED)
        return s->count >= 2u && s->count <= CDB_PAGER_ZONE_MAX;
    return 0; /* no other state exists in the FSM */
}

/* Zone 0 headroom reserved when a uniform file flips to zoned (C3): zone 0 must
 * hold everything already written, the flip's own region page, the co-committed
 * record pages, and leave room for further default-size writes before it would
 * need an open-new grow. A fixed, bounded reservation (pages are not materialised
 * until written, so this costs no storage) keeps the one-zone-per-default-class
 * share invariant stable for ordinary workloads. */
#define CDB_PAGER_ZONE_FLIP_Z0_HEADROOM 256u
/* Initial size of a freshly created non-default zone. It is always the last zone,
 * so it frontier-extends in place (one zone per class, never open-new) as it
 * fills; a modest initial span avoids an immediate grow on first write. */
#define CDB_PAGER_ZONE_NEW_NPAGES 64u

/* Flips an open, committed uniform file to a two-zone page_mode==1 file whose new
 * zone 1 carries page-size class page_log2 (!= the default). Mirrors
 * cdb_pager_zone_establish_2 but WITHOUT its self-commit: it only publishes the
 * table through the C2 publish-after-sync core and advertises the gate, so the
 * CALLER's next commit makes the table, the page_mode/feature flip and the
 * caller's own record durable together (C3 co-commit; a crash before that commit
 * recovers the old uniform table -> no zone, no store). On success p->alloc_zi
 * targets the new zone. FAIL-CLOSED: a span/frontier overflow (CWE-190) or a
 * publish error rolls p->zones back and returns the status. */
static cdb_status zone_flip_to_class(cdb_pager *p, uint8_t page_log2)
{
    cdb_zone_snapshot save = p->zones;
    cdb_zone_snapshot ns;
    uint8_t def = (uint8_t)p->hs.record.default_page_log2;
    uint64_t z0_np, z0_span, z1_end;
    uint8_t img[256]; /* >= zone_table_len(CDB_PAGER_ZONE_MAX) */
    size_t len;
    cdb_status s;

    z0_np = p->append_point + CDB_PAGER_ZONE_FLIP_Z0_HEADROOM;
    if (z0_np <= p->append_point)
        return CDB_E_OUT_OF_BUDGET; /* page-count wrap */
    if (!zone_mul_ok(z0_np, def, 0, &z0_span))
        return CDB_E_OUT_OF_BUDGET;
    if (!zone_mul_ok(CDB_PAGER_ZONE_NEW_NPAGES, page_log2, z0_span, &z1_end))
        return CDB_E_OUT_OF_BUDGET;

    memset(&ns, 0, sizeof ns);
    ns.zoned = CDB_LAYOUT_ZONED;
    ns.count = 2u;
    ns.z[0].first_phys = 0;
    ns.z[0].npages = z0_np;
    ns.z[0].base_byte = 0;
    ns.z[0].page_log2 = def;
    ns.z[1].first_phys = z0_np;
    ns.z[1].npages = CDB_PAGER_ZONE_NEW_NPAGES;
    ns.z[1].base_byte = z0_span;
    ns.z[1].page_log2 = page_log2;

    /* FSM guard: the UNIFORM->ZONED transition must land a well-formed ZONED
     * snapshot (mode and count agree) before anything is published. */
    if (!zone_snapshot_wf(&ns))
        return CDB_E_STATE;

    len = cdb_pager_zone_table_encode(img, sizeof img, ns.z, ns.count, p->order);
    if (len == 0)
        return CDB_E_OUT_OF_BUDGET;
    /* Publish reads only zone 0 (unchanged bytes), so swapping the snapshot first
     * is safe. Recover the per-zone frontiers: zone 0 keeps the committed frontier
     * (so the publish's region page is carved there), zone 1 starts empty. */
    p->zones = ns;
    zone_frontiers_recover(p);
    s = cdb_pager_zones_publish(p, img, len);
    if (s != CDB_OK) {
        p->zones = save; /* uncommitted; a reopen recovers the old uniform table */
        zone_frontiers_recover(p);
        return s;
    }
    /* Donate zone 0's reserved-but-unused headroom [uf[0], z0_np) to the free list
     * as immediately reusable (freed_seq 0: pages never written). Once data lands
     * in the higher zone the global append frontier moves past zone 0, so a reopen
     * marks zone 0's frontier full (contiguity rule) and its untouched headroom
     * would otherwise be stranded. On the free list it stays reusable across the
     * reopen, so the default-size metadata/commit path (which carves zone 0 with
     * may_grow=0) keeps finding pages -- realising the "reuse-only headroom" the C2
     * frontier-recovery note defers, without a new on-disk frontier format. Setting
     * the frontier to the zone end then routes every zone-0 allocation through the
     * free list (never the now-donated frontier range), so no page is handed out
     * twice. This free-list change co-commits with the published table. */
    if (p->uf[0] < z0_np) {
        cdb_status fs = free_push_at(p, p->uf[0], z0_np - p->uf[0], 0);
        if (fs != CDB_OK) {
            p->zones = save;
            zone_frontiers_recover(p);
            return fs;
        }
        p->uf[0] = z0_np;
    }
    p->hs.record.page_mode = 1;
    p->hs.record.incompat_flags |= CDB_FEATURE_PAGE_ZONES;
    p->dirty = 1;
    p->alloc_zi = 1u;
    return CDB_OK;
}

/* Appends a brand-new zone of page-size class page_log2 to an already-zoned
 * table, at the end of the current last zone (contiguity), reserving its pages at
 * the file frontier -- the same open-new mechanism and publish core as C2's
 * zone_grow, differing only in that the new zone's class is the requested one, not
 * the grown zone's. Publishes (marks the pager dirty) but does not commit, for the
 * caller's co-commit. On success p->alloc_zi targets the new zone. FAIL-CLOSED: a
 * full zone table, a span/frontier overflow (CWE-190), or a publish error rolls
 * p->zones back and returns the status. */
static cdb_status zone_open_class(cdb_pager *p, uint8_t page_log2)
{
    cdb_zone_snapshot save = p->zones;
    cdb_zone_snapshot ns = p->zones;
    unsigned last = ns.count - 1u;
    unsigned ni = ns.count;
    uint64_t total, base, end_byte;
    uint8_t img[256]; /* >= zone_table_len(CDB_PAGER_ZONE_MAX) */
    size_t len;
    cdb_status s;

    if (ni >= CDB_PAGER_ZONE_MAX)
        return CDB_E_OUT_OF_BUDGET; /* zone table full: fail closed, never reuse */
    total = ns.z[last].first_phys + ns.z[last].npages;
    if (total < ns.z[last].first_phys)
        return CDB_E_OUT_OF_BUDGET;
    if (!zone_mul_ok(ns.z[last].npages, ns.z[last].page_log2, ns.z[last].base_byte, &base))
        return CDB_E_OUT_OF_BUDGET;
    if (!zone_mul_ok(CDB_PAGER_ZONE_NEW_NPAGES, page_log2, base, &end_byte))
        return CDB_E_OUT_OF_BUDGET;
    ns.z[ni].first_phys = total;
    ns.z[ni].npages = CDB_PAGER_ZONE_NEW_NPAGES;
    ns.z[ni].base_byte = base;
    ns.z[ni].page_log2 = page_log2;
    ns.count = ni + 1u;

    /* FSM guard: a ZONED->ZONED append must keep the snapshot well-formed (stays
     * zoned, count within 2..MAX) before it is published. */
    if (!zone_snapshot_wf(&ns))
        return CDB_E_STATE;

    len = cdb_pager_zone_table_encode(img, sizeof img, ns.z, ns.count, p->order);
    if (len == 0)
        return CDB_E_OUT_OF_BUDGET;
    p->zones = ns; /* publish reads only zone 0, unchanged, so this is safe */
    /* The new zone's frontier starts empty at its first page, and the file
     * frontier must cover up to it so its pages sit above append_point. */
    p->uf[ni] = ns.z[ni].first_phys;
    if (p->append_point < ns.z[ni].first_phys)
        p->append_point = ns.z[ni].first_phys;
    s = cdb_pager_zones_publish(p, img, len);
    if (s != CDB_OK) {
        p->zones = save; /* uncommitted; a reopen recovers the old committed table */
        return s;
    }
    p->alloc_zi = ni;
    return CDB_OK;
}

cdb_status cdb_pager_target_page_size(cdb_pager *p, uint8_t page_log2)
{
    unsigned i;

    if (p == NULL)
        return CDB_E_INVALID_ARG;
    /* Fail-closed class bound (512 B .. 64 KiB): an unsupported size never selects
     * or creates a zone. */
    if (page_log2 < CDB_PAGER_ZONE_PAGE_LOG2_MIN || page_log2 > CDB_PAGER_ZONE_PAGE_LOG2_MAX)
        return CDB_E_INVALID_ARG;

    if (!p->zones.zoned) {
        /* Uniform file: the default size is zone 0 and needs no table. */
        if (page_log2 == (uint8_t)p->hs.record.default_page_log2) {
            p->alloc_zi = 0;
            return CDB_OK;
        }
        /* First non-default size: creating the zone publishes a table, so only the
         * baton holder may do it. */
        if (p->read_only || p->private_mode)
            return CDB_E_STATE;
        return zone_flip_to_class(p, page_log2);
    }

    /* Zoned: share the existing zone of this class if there is one (there is at
     * most one per class). */
    for (i = 0; i < p->zones.count; i++) {
        if (p->zones.z[i].page_log2 == page_log2) {
            p->alloc_zi = i;
            return CDB_OK;
        }
    }
    if (p->read_only || p->private_mode)
        return CDB_E_STATE;
    return zone_open_class(p, page_log2);
}

cdb_status cdb_pager_zone_free_pages(const cdb_pager *p, unsigned zone_index, uint64_t *pages,
                                     uint64_t *extents)
{
    uint64_t pg = 0, ex = 0;
    size_t i, lo, hi;

    if (p == NULL)
        return CDB_E_INVALID_ARG;
    if (p->zones.zoned) {
        if (zone_index >= p->zones.count)
            return CDB_E_INVALID_ARG;
    } else if (zone_index != 0) {
        return CDB_E_INVALID_ARG;
    }
    if (!p->zones.zoned) {
        lo = 0;
        hi = p->free_len;
    } else {
        zone_free_view(p, zone_index, &lo, &hi);
    }
    for (i = lo; i < hi; i++) {
        pg += p->cfg.free_list[i].len;
        ex++;
    }
    if (pages != NULL)
        *pages = pg;
    if (extents != NULL)
        *extents = ex;
    return CDB_OK;
}
