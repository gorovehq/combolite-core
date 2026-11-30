/* ADR-0008 Slice C2 -- zone-aware, independence-preserving allocation.
 *
 * C1 landed zoned byte resolution; allocation was still global. C2 makes a data
 * page/extent draw from one page-size zone's own free space and frontier, frees
 * back to that zone, coalesces only within it, and grows a full zone fault-
 * consistently -- so an allocation in zone A never scans, consumes or coalesces
 * zone B's free space (independence; no shared hot free structure). Uniform
 * (page_mode 0) allocation stays byte-for-byte as before.
 *
 * Proves, through the public allocator + the per-zone free-space oracle
 * cdb_pager_zone_free_pages and the lid->phys lookup:
 *   - zone-aware frontier: a page targeted at zone Z lands in Z's physical range
 *     and carries Z's page-size class (RED against a global allocator that
 *     ignores the target zone);
 *   - round-trip in each zone: a page written to zone 0 and a page written to
 *     zone 1 both read back across a reopen;
 *   - independence: an allocation in one zone leaves every other zone's free
 *     accounting byte-identical;
 *   - per-zone reuse: a freed zone-A page is reused only by a later zone-A
 *     allocation, never handed to zone B;
 *   - per-zone coalesce: adjacent frees within a zone merge; frees in different
 *     zones never coalesce across the boundary;
 *   - grow: filling a zone opens a new same-size zone and allocation continues;
 *   - fault-consistent zone create: a crash mid-grow leaves no partial zone
 *     (reopen is the pre-grow state or the fully-grown one, never a torn table);
 *   - uniform unchanged: page_mode 0 allocation/free is as before, and a non-zero
 *     target zone is rejected on a uniform file.
 *
 * Mirrors the C1 zoned harness (test_zoned_resolution_C1) and the faultdev crash
 * harness (test_pager). C3 (the per-store page-size create API that selects a
 * zone from a store's page size) is deferred; this test sets the target zone
 * directly through cdb_pager_alloc_target.
 */
#define _POSIX_C_SOURCE 200809L

#include <stdint.h>
#include <string.h>

#include "unity.h"
#include "cdb_faultdev.h"
#include "cdb_header.h"
#include "cdb_pager.h"

#define CAP (4u * 1024u * 1024u)
#define PAGE_LOG2 9u /* zone 0: 512-byte pages (the file default) */
#define PAGE (1u << PAGE_LOG2)
#define Z1_LOG2 12u /* zone 1: 4096-byte pages */
#define Z0_NPAGES 64u
#define Z1_NPAGES 16u
#define NODES 32u

static uint8_t current[CAP], durable[CAP], log_data[CAP];
static cdb_fault_record log_records[16384];
static cdb_faultdev dev;
static cdb_storage st;

static uint8_t arena[NODES * 2u * PAGE + 2u * PAGE];
static cdb_pager_node nodes[NODES];
static cdb_free_extent free_list[4096];
static cdb_pager_config cfg;

static void init_device(void)
{
    cdb_faultdev_config fc;
    memset(&fc, 0, sizeof fc);
    fc.current = current;
    fc.durable = durable;
    fc.capacity = CAP;
    fc.log = log_records;
    fc.log_cap = sizeof log_records / sizeof log_records[0];
    fc.log_data = log_data;
    fc.log_data_cap = CAP;
    fc.geometry.program_unit = 1;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_faultdev_init(&dev, &fc, &st));
}

static cdb_header settings(void)
{
    cdb_header h;
    unsigned i;
    memset(&h, 0, sizeof h);
    h.order = CDB_ORDER_LITTLE;
    h.layout_flags = CDB_LAYOUT_ADDR64;
    h.default_page_log2 = (uint8_t)PAGE_LOG2;
    for (i = 0; i < 16; i++)
        h.db_id[i] = (uint8_t)(i * 17);
    return h;
}

void setUp(void)
{
    init_device();
    cfg.arena = arena;
    cfg.arena_size = sizeof arena;
    cfg.nodes = nodes;
    cfg.node_cap = NODES;
    cfg.free_list = free_list;
    cfg.free_cap = sizeof free_list / sizeof free_list[0];
    cfg.page_cache = NULL;
    cfg.page_cache_size = 0;
}

void tearDown(void) {}

static void create_uniform(cdb_pager *p)
{
    cdb_header h = settings();
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_create(p, &st, &cfg, &h));
}

static void make_zoned(cdb_pager *p)
{
    create_uniform(p);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_zone_establish_2(p, (uint8_t)Z1_LOG2, Z0_NPAGES,
                                                             Z1_NPAGES));
    TEST_ASSERT_EQUAL_INT(1, p->zones.zoned);
}

/* A data-page write template. */
static cdb_page_header tmpl(void)
{
    cdb_page_header t;
    memset(&t, 0, sizeof t);
    t.type = CDB_PAGE_TYPE_DATA_TEST;
    t.store_id = 1;
    return t;
}

/* Allocate a logical page and write payload into it from the current target
 * zone. Returns the lid. */
static uint64_t alloc_write(cdb_pager *p, const void *payload, uint32_t len)
{
    cdb_page_header t = tmpl();
    uint64_t lid;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_alloc(p, &lid));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_write(p, lid, &t, payload, len));
    return lid;
}

static int in_zone(uint64_t phys, uint64_t first, uint64_t n)
{
    return phys >= first && phys < first + n;
}

/* ------------------------------------------------------------ uniform unchanged */

static void test_uniform_unchanged(void)
{
    cdb_pager p;
    uint64_t lid, pages = 123, extents = 123;
    uint8_t page[PAGE];
    cdb_page_header h;

    create_uniform(&p);
    TEST_ASSERT_EQUAL_INT(0, p.zones.zoned);

    /* Zone 0 is always a valid target (it is the only zone of a uniform file);
     * any other target is rejected, fail-closed, and leaves the target at 0. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_alloc_target(&p, 0));
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_pager_alloc_target(&p, 1));
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_pager_alloc_target(&p, 7));

    /* The oracle reports the whole list for zone 0 and rejects any other zone. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_zone_free_pages(&p, 0, &pages, &extents));
    TEST_ASSERT_EQUAL_UINT64(0, pages);
    TEST_ASSERT_EQUAL_UINT64(0, extents);
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_pager_zone_free_pages(&p, 1, &pages, &extents));

    /* An ordinary alloc/write/commit/reopen/read still round-trips (regression). */
    lid = alloc_write(&p, "uniform", 7);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_commit(&p));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_open(&p, &st, &cfg));
    TEST_ASSERT_EQUAL_INT(0, p.zones.zoned);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_read(&p, lid, page, &h));
    TEST_ASSERT_EQUAL_UINT32(7, h.payload_len);
    TEST_ASSERT_EQUAL_MEMORY("uniform", page + cdb_page_payload_offset(p.fmt), 7);
}

/* ------------------------------------------------------------ target fail-closed */

static void test_alloc_target_fail_closed(void)
{
    cdb_pager p;
    uint64_t pages, extents;
    make_zoned(&p);

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_alloc_target(&p, 0));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_alloc_target(&p, 1));
    /* zones.count is 2; index 2 and above are out of range. */
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_pager_alloc_target(&p, 2));
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_pager_alloc_target(&p, 99));

    /* A rejected target leaves the previous one in force: set zone 1, a bad set
     * fails, and a zone-1 allocation still lands in zone 1. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_alloc_target(&p, 1));
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_pager_alloc_target(&p, 5));
    {
        cdb_anchor_entry e;
        uint64_t lid = alloc_write(&p, "z1", 2);
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_lookup(&p, lid, &e));
        TEST_ASSERT_TRUE(in_zone(e.phys, Z0_NPAGES, Z1_NPAGES));
    }

    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_pager_zone_free_pages(&p, 2, &pages, &extents));
    /* NULL out-params are allowed. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_zone_free_pages(&p, 0, NULL, NULL));
}

/* ------------------------------------------------------------ zone-aware frontier (RED core) */

static void test_zone_aware_frontier(void)
{
    cdb_pager p;
    cdb_anchor_entry e0, e1;
    uint64_t l0, l1;
    make_zoned(&p);

    /* A page targeted at zone 1 lands in zone 1's physical range and carries
     * zone 1's page-size class. RED against a global allocator that ignores the
     * target: the page would land in zone 0 (phys < Z0_NPAGES). */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_alloc_target(&p, 1));
    l1 = alloc_write(&p, "one", 3);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_lookup(&p, l1, &e1));
    TEST_ASSERT_TRUE(in_zone(e1.phys, Z0_NPAGES, Z1_NPAGES));
    TEST_ASSERT_EQUAL_UINT8((uint8_t)Z1_LOG2, e1.size_log2); /* size class matches the zone */

    /* A page targeted at zone 0 lands in zone 0 with the default size class. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_alloc_target(&p, 0));
    l0 = alloc_write(&p, "zero", 4);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_lookup(&p, l0, &e0));
    TEST_ASSERT_TRUE(in_zone(e0.phys, 1, Z0_NPAGES - 1u)); /* above page 0, inside zone 0 */
    TEST_ASSERT_EQUAL_UINT8((uint8_t)PAGE_LOG2, e0.size_log2);

    /* The two pages are in genuinely different physical zones. */
    TEST_ASSERT_TRUE(e1.phys >= Z0_NPAGES && e0.phys < Z0_NPAGES);
}

/* ------------------------------------------------------------ round-trip each zone */

static void test_zone_roundtrip_each_zone(void)
{
    cdb_pager p;
    uint64_t l0, l1;
    uint8_t buf[PAGE];
    cdb_page_header h;
    make_zoned(&p);

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_alloc_target(&p, 0));
    l0 = alloc_write(&p, "in-zone-0", 9);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_alloc_target(&p, 1));
    l1 = alloc_write(&p, "in-zone-1", 9);

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_commit(&p));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_open(&p, &st, &cfg));
    TEST_ASSERT_EQUAL_INT(1, p.zones.zoned);

    /* Both pages read back through the zoned resolution + size-class check. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_read(&p, l0, buf, &h));
    TEST_ASSERT_EQUAL_UINT32(9, h.payload_len);
    TEST_ASSERT_EQUAL_MEMORY("in-zone-0", buf + cdb_page_payload_offset(p.fmt), 9);

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_read(&p, l1, buf, &h));
    TEST_ASSERT_EQUAL_UINT32(9, h.payload_len);
    TEST_ASSERT_EQUAL_MEMORY("in-zone-1", buf + cdb_page_payload_offset(p.fmt), 9);
}

/* ------------------------------------------------------------ independence */

static void test_zone_independence(void)
{
    cdb_pager p;
    uint64_t l1, z1_pages_before, z1_ext_before, z1_pages_after, z1_ext_after;
    unsigned i;
    make_zoned(&p);

    /* Put a free page on zone 1's list: write a zone-1 page, free it, commit. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_alloc_target(&p, 1));
    l1 = alloc_write(&p, "z1", 2);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_free(&p, l1));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_commit(&p));

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_zone_free_pages(&p, 1, &z1_pages_before, &z1_ext_before));
    TEST_ASSERT_EQUAL_UINT64(1, z1_pages_before); /* one free page in zone 1 */
    TEST_ASSERT_EQUAL_UINT64(1, z1_ext_before);

    /* Hammer zone 0 with allocations. None of them may touch zone 1's free
     * accounting -- the no-cross-zone-contention property. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_alloc_target(&p, 0));
    for (i = 0; i < 20; i++) {
        char msg[8];
        msg[0] = (char)('a' + (i % 26));
        (void)alloc_write(&p, msg, 1);
    }
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_zone_free_pages(&p, 1, &z1_pages_after, &z1_ext_after));
    TEST_ASSERT_EQUAL_UINT64(z1_pages_before, z1_pages_after); /* byte-identical */
    TEST_ASSERT_EQUAL_UINT64(z1_ext_before, z1_ext_after);
}

/* ------------------------------------------------------------ per-zone reuse */

static void test_per_zone_reuse(void)
{
    cdb_pager p;
    cdb_anchor_entry e;
    uint64_t lids[6], z0_free_before, z0_free_after;
    unsigned i;
    make_zoned(&p);

    /* Free a batch of zone-0 pages onto zone 0's free list. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_alloc_target(&p, 0));
    for (i = 0; i < 6; i++)
        lids[i] = alloc_write(&p, "0", 1);
    for (i = 0; i < 6; i++)
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_free(&p, lids[i]));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_commit(&p));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_zone_free_pages(&p, 0, &z0_free_before, NULL));
    TEST_ASSERT_TRUE(z0_free_before >= 6); /* at least the six freed pages wait in zone 0 */

    /* Every zone-1 allocation lands in zone 1 and leaves zone 0's free
     * accounting byte-identical: a freed zone-0 page is never handed to zone 1
     * (wrong zone, wrong size). */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_alloc_target(&p, 1));
    for (i = 0; i < 6; i++) {
        uint64_t l = alloc_write(&p, "1", 1);
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_lookup(&p, l, &e));
        TEST_ASSERT_TRUE(in_zone(e.phys, Z0_NPAGES, Z1_NPAGES));
    }
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_zone_free_pages(&p, 0, &z0_free_after, NULL));
    TEST_ASSERT_EQUAL_UINT64(z0_free_before, z0_free_after); /* zone 1 took nothing from zone 0 */

    /* A freed zone-0 page is only ever reused inside zone 0: every zone-0
     * allocation lands in zone 0's physical range. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_alloc_target(&p, 0));
    for (i = 0; i < 6; i++) {
        uint64_t l = alloc_write(&p, "0", 1);
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_lookup(&p, l, &e));
        TEST_ASSERT_TRUE(e.phys < Z0_NPAGES);
    }
}

/* ------------------------------------------------------------ per-zone coalesce */

static void test_per_zone_coalesce(void)
{
    cdb_pager p;
    uint64_t lids[4], z0_pages, z0_ext, z1_pages, z1_ext;
    cdb_anchor_entry e[4];
    unsigned i;
    make_zoned(&p);

    /* Allocate four consecutive zone-0 pages so their phys are adjacent. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_alloc_target(&p, 0));
    for (i = 0; i < 4; i++) {
        lids[i] = alloc_write(&p, "p", 1);
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_lookup(&p, lids[i], &e[i]));
    }
    /* They are contiguous (frontier allocation). Free two adjacent ones in one
     * commit -- they coalesce into a single zone-0 extent. */
    TEST_ASSERT_EQUAL_UINT64(e[1].phys + 1u, e[2].phys);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_free(&p, lids[1]));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_free(&p, lids[2]));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_zone_free_pages(&p, 0, &z0_pages, &z0_ext));
    TEST_ASSERT_EQUAL_UINT64(2, z0_pages);
    TEST_ASSERT_EQUAL_UINT64(1, z0_ext); /* coalesced into one extent */

    /* A zone-1 free is a separate extent that never merges across the boundary. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_alloc_target(&p, 1));
    {
        uint64_t l1 = alloc_write(&p, "q", 1);
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_free(&p, l1));
    }
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_zone_free_pages(&p, 0, &z0_pages, &z0_ext));
    TEST_ASSERT_EQUAL_UINT64(2, z0_pages); /* zone 0 unchanged by the zone-1 free */
    TEST_ASSERT_EQUAL_UINT64(1, z0_ext);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_zone_free_pages(&p, 1, &z1_pages, &z1_ext));
    TEST_ASSERT_EQUAL_UINT64(1, z1_pages);
    TEST_ASSERT_EQUAL_UINT64(1, z1_ext);
}

/* ------------------------------------------------------------ grow */

static void test_zone_grow(void)
{
    cdb_pager p;
    cdb_anchor_entry e;
    uint64_t lid, b;
    unsigned i;
    make_zoned(&p);

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_alloc_target(&p, 1));
    /* Fill zone 1 to its capacity from the frontier. */
    for (i = 0; i < Z1_NPAGES; i++) {
        lid = alloc_write(&p, "f", 1);
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_lookup(&p, lid, &e));
        TEST_ASSERT_TRUE(in_zone(e.phys, Z0_NPAGES, Z1_NPAGES));
    }
    /* One more zone-1 allocation grows the zone (its last-zone frontier extends
     * at the file frontier) and lands in the newly grown region with zone 1's
     * page-size class -- still a 4096-byte zone, not a spill into zone 0. */
    lid = alloc_write(&p, "g", 1);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_lookup(&p, lid, &e));
    TEST_ASSERT_TRUE(p.zones.z[1].npages > Z1_NPAGES);      /* zone 1 grew */
    TEST_ASSERT_EQUAL_UINT8((uint8_t)Z1_LOG2, e.size_log2); /* same size class */
    TEST_ASSERT_TRUE(e.phys >= (uint64_t)Z0_NPAGES + Z1_NPAGES); /* in the grown region */
    TEST_ASSERT_TRUE(in_zone(e.phys, Z0_NPAGES, p.zones.z[1].npages)); /* still inside zone 1 */
    /* It resolves through the extended zone's size class, not zone 0's. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_resolve_phys(&p, e.phys, &b));
    TEST_ASSERT_EQUAL_UINT64((uint64_t)Z0_NPAGES * PAGE
                                 + (e.phys - Z0_NPAGES) * (uint64_t)(1u << Z1_LOG2),
                             b);

    /* The grown table survives a commit + reopen and still carries the growth. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_commit(&p));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_open(&p, &st, &cfg));
    TEST_ASSERT_EQUAL_INT(1, p.zones.zoned);
    TEST_ASSERT_TRUE(p.zones.z[1].npages > Z1_NPAGES);
}

/* ------------------------------------------------------------ fault-consistent zone create */

static void test_fault_consistent_zone_create(void)
{
    cdb_crash_mode modes[3] = {CDB_CRASH_DROP_UNSYNCED, CDB_CRASH_KEEP_PREFIX, CDB_CRASH_TORN};
    unsigned m;
    uint64_t op;

    /* Arm a crash at each early mutating op of the fill-then-grow sequence, under
     * several crash modes. After reboot + reopen the file must be consistent:
     * either openable (and then resolution of a known zone-0 page agrees) or
     * fail-closed CDB_E_CORRUPT -- never a torn table that mis-resolves. */
    for (m = 0; m < 3; m++) {
        for (op = 1; op <= 24; op++) {
            cdb_pager p;
            cdb_status s;
            unsigned i;

            init_device();
            make_zoned(&p);
            TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_alloc_target(&p, 1));

            cdb_faultdev_arm(&dev, op, modes[m], modes[m] == CDB_CRASH_KEEP_PREFIX ? 1 : 0, 0);
            /* Drive fill-then-grow until a write/commit is cut by the crash. */
            for (i = 0; i < Z1_NPAGES + 4u; i++) {
                cdb_page_header t = tmpl();
                uint64_t lid;
                if (cdb_pager_alloc(&p, &lid) != CDB_OK)
                    break;
                if (cdb_pager_write(&p, lid, &t, "x", 1) != CDB_OK)
                    break;
                if (cdb_pager_commit(&p) != CDB_OK)
                    break;
            }
            cdb_faultdev_reboot(&dev);

            s = cdb_pager_open(&p, &st, &cfg);
            TEST_ASSERT_TRUE(s == CDB_OK || s == CDB_E_CORRUPT); /* fail-closed */
            if (s == CDB_OK) {
                uint64_t b;
                /* A surviving zoned file still resolves zone 0 correctly; zone
                 * count is a sane, fully-published value (>= the original 2). */
                TEST_ASSERT_TRUE(p.zones.count >= 2u && p.zones.count <= CDB_PAGER_ZONE_MAX);
                if (p.zones.zoned) {
                    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_resolve_phys(&p, 1, &b));
                    TEST_ASSERT_EQUAL_UINT64((uint64_t)PAGE, b);
                }
            }
        }
    }
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_uniform_unchanged);
    RUN_TEST(test_alloc_target_fail_closed);
    RUN_TEST(test_zone_aware_frontier);
    RUN_TEST(test_zone_roundtrip_each_zone);
    RUN_TEST(test_zone_independence);
    RUN_TEST(test_per_zone_reuse);
    RUN_TEST(test_per_zone_coalesce);
    RUN_TEST(test_zone_grow);
    RUN_TEST(test_fault_consistent_zone_create);
    return UNITY_END();
}
