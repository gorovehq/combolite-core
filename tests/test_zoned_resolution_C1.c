/* ADR-0008 Slice C1 -- zoned-file resolution.
 *
 * Proves: a page_mode==1 file with two different-page-size zones resolves
 * phys->byte through the header-anchored zone table and round-trips bytes in
 * each zone (RED against the pre-slice phys * page_size, which mis-resolves the
 * second zone); a torn/CRC-failing zone table fails the open closed; a uniform
 * (page_mode 0) file is byte-for-byte unchanged; CDB_FEATURE_PAGE_ZONES gates
 * the format KNOWN-only (an old build refuses a zoned file, a uniform file never
 * sets it); the leaf/zone size-class check fails closed on a mismatch; the
 * overflow bound and the bounded entry count hold; and concurrent resolution is
 * lock-free and agrees.
 *
 * Mirrors the write-set-ring e2e + faultenv harness (test_coord_writeset_ring_e2e_f60,
 * test_pager). C2 (per-zone free-list allocator) and C3 (per-store page-size
 * create API) are deferred: this slice establishes the table and resolution only.
 */
#define _POSIX_C_SOURCE 200809L

#include <pthread.h>
#include <stdint.h>
#include <string.h>

#include "unity.h"
#include "cdb_faultdev.h"
#include "cdb_header.h"
#include "cdb_pager.h"

#define CAP (2u * 1024u * 1024u)
#define PAGE_LOG2 9u /* zone 0: 512-byte pages (the file default) */
#define PAGE (1u << PAGE_LOG2)
#define Z1_LOG2 12u /* zone 1: 4096-byte pages */
#define Z1_PAGE (1u << Z1_LOG2)
#define Z0_NPAGES 64u
#define Z1_NPAGES 16u
#define NODES 16u

static uint8_t current[CAP], durable[CAP], log_data[CAP];
static cdb_fault_record log_records[8192];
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

/* Create a uniform file, then turn it into a two-zone page_mode==1 file. */
static void make_zoned(cdb_pager *p)
{
    create_uniform(p);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_zone_establish_2(p, (uint8_t)Z1_LOG2, Z0_NPAGES,
                                                             Z1_NPAGES));
    TEST_ASSERT_EQUAL_INT(1, p->zones.zoned);
}

/* Expected byte offsets under zoned resolution. Zone 1's first page begins
 * exactly at Z0_NPAGES*PAGE, but every later page diverges from phys*PAGE. */
static uint64_t z0_expect(uint64_t phys)
{
    return phys * (uint64_t)PAGE;
}
static uint64_t z1_expect(uint64_t phys)
{
    return (uint64_t)Z0_NPAGES * PAGE + (phys - Z0_NPAGES) * (uint64_t)Z1_PAGE;
}

/* ------------------------------------------------------------ AC3: uniform unchanged */

static void test_uniform_unchanged(void)
{
    cdb_pager p;
    uint64_t b;
    uint64_t phys[5] = {0, 1, 4, 100, 12345};
    unsigned i;
    create_uniform(&p);
    TEST_ASSERT_EQUAL_INT(0, p.zones.zoned); /* uniform fast path */
    for (i = 0; i < 5; i++) {
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_resolve_phys(&p, phys[i], &b));
        TEST_ASSERT_EQUAL_UINT64(phys[i] * (uint64_t)PAGE, b); /* byte-for-byte as before */
    }
    /* A uniform file never advertises the zone feature. */
    TEST_ASSERT_EQUAL_UINT64(0, p.hs.record.incompat_flags & CDB_FEATURE_PAGE_ZONES);

    /* Regression: an ordinary write/commit/reopen/read still round-trips. */
    {
        uint64_t lid;
        uint8_t page[PAGE];
        cdb_page_header h, t;
        memset(&t, 0, sizeof t);
        t.type = CDB_PAGE_TYPE_DATA_TEST;
        t.store_id = 1;
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_alloc(&p, &lid));
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_write(&p, lid, &t, "uniform", 7));
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_commit(&p));
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_open(&p, &st, &cfg));
        TEST_ASSERT_EQUAL_INT(0, p.zones.zoned);
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_read(&p, lid, page, &h));
        TEST_ASSERT_EQUAL_UINT32(7, h.payload_len);
        TEST_ASSERT_EQUAL_MEMORY("uniform", page + cdb_page_payload_offset(p.fmt), 7);
    }
}

/* ------------------------------------------------------------ AC2: resolution math */

static void test_zone_resolution_math(void)
{
    cdb_pager p;
    uint64_t b;
    unsigned i;
    make_zoned(&p);

    /* Zone 0: every page resolves to phys*PAGE. */
    for (i = 0; i < Z0_NPAGES; i++) {
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_resolve_phys(&p, i, &b));
        TEST_ASSERT_EQUAL_UINT64(z0_expect(i), b);
    }
    /* Zone 1: base_byte + local*Z1_PAGE, which differs from phys*PAGE for every
     * page past the first -- the exact pre-slice mis-resolution. */
    for (i = 0; i < Z1_NPAGES; i++) {
        uint64_t phys = (uint64_t)Z0_NPAGES + i;
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_resolve_phys(&p, phys, &b));
        TEST_ASSERT_EQUAL_UINT64(z1_expect(phys), b);
        if (i > 0)
            TEST_ASSERT_TRUE(b != phys * (uint64_t)PAGE); /* zoned != uniform */
    }
    /* A phys outside every zone fails closed, never a mis-resolved offset. */
    TEST_ASSERT_EQUAL_INT(CDB_E_CORRUPT,
                          cdb_pager_resolve_phys(&p, (uint64_t)Z0_NPAGES + Z1_NPAGES, &b));
}

/* ------------------------------------------------------------ AC1: zoned round-trip */

static void test_zoned_roundtrip_two_zones(void)
{
    cdb_pager p;
    uint64_t off;
    uint8_t out0[PAGE], in0[PAGE];
    uint8_t out1[Z1_PAGE], in1[Z1_PAGE];
    uint64_t z0_phys = 20;                   /* a free zone-0 hole above metadata */
    uint64_t z1_phys = (uint64_t)Z0_NPAGES + 6; /* 7th page of zone 1 */
    unsigned i;

    make_zoned(&p);

    /* Zone 0 page (512 B) at a resolved offset == phys*PAGE. */
    for (i = 0; i < PAGE; i++)
        out0[i] = (uint8_t)(0xA0u ^ i);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_resolve_phys(&p, z0_phys, &off));
    TEST_ASSERT_EQUAL_UINT64(z0_expect(z0_phys), off);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_storage_program(&st, off, out0, PAGE));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_storage_sync(&st));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_storage_read(&st, off, in0, PAGE));
    TEST_ASSERT_EQUAL_MEMORY(out0, in0, PAGE);

    /* Zone 1 page (4096 B): the resolved offset is base_byte + local*Z1_PAGE,
     * strictly larger than the pre-slice phys*PAGE. Bytes land there and
     * round-trip. */
    for (i = 0; i < Z1_PAGE; i++)
        out1[i] = (uint8_t)(0x5Cu ^ (i * 7u));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_resolve_phys(&p, z1_phys, &off));
    TEST_ASSERT_EQUAL_UINT64(z1_expect(z1_phys), off);
    TEST_ASSERT_TRUE(off != z1_phys * (uint64_t)PAGE); /* would be wrong pre-slice */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_storage_program(&st, off, out1, Z1_PAGE));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_storage_sync(&st));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_storage_read(&st, off, in1, Z1_PAGE));
    TEST_ASSERT_EQUAL_MEMORY(out1, in1, Z1_PAGE);

    /* The zone-0 write must not have been clobbered by the zone-1 write (the
     * two land at genuinely different, zone-resolved offsets). */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_resolve_phys(&p, z0_phys, &off));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_storage_read(&st, off, in0, PAGE));
    TEST_ASSERT_EQUAL_MEMORY(out0, in0, PAGE);

    /* And the table survives a reopen (open-path decode). */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_open(&p, &st, &cfg));
    TEST_ASSERT_EQUAL_INT(1, p.zones.zoned);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_resolve_phys(&p, z1_phys, &off));
    TEST_ASSERT_EQUAL_UINT64(z1_expect(z1_phys), off);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_storage_read(&st, off, in1, Z1_PAGE));
    TEST_ASSERT_EQUAL_MEMORY(out1, in1, Z1_PAGE);
}

/* ------------------------------------------------------------ AC4: torn table fail-closed */

static void test_torn_zone_table_fail_closed(void)
{
    cdb_pager p;
    cdb_region_anchor a;
    make_zoned(&p);

    /* Locate the published zone-table region page and flip one bit inside its
     * CRC-protected body (both images). A reopen must fail closed, never a
     * mis-resolved read. */
    TEST_ASSERT_TRUE(cdb_header_region_find(&p.hs.record, CDB_REGION_FEATURE_PAGE_ZONES, &a) != 0);
    TEST_ASSERT_EQUAL_INT(CDB_OK,
                          cdb_faultdev_flip_bit(&dev, (uint64_t)a.anchor * PAGE + 10u, 3u));
    TEST_ASSERT_EQUAL_INT(CDB_E_CORRUPT, cdb_pager_open(&p, &st, &cfg));

    /* And prove the decoder itself rejects a CRC-failing image directly. */
    {
        cdb_zone z[2] = {{0, 1, 0, PAGE_LOG2}, {1, 4, PAGE, Z1_LOG2}};
        uint8_t img[256];
        cdb_zone_snapshot snap;
        size_t len = cdb_pager_zone_table_encode(img, sizeof img, z, 2u, CDB_ORDER_LITTLE);
        TEST_ASSERT_TRUE(len > 0);
        TEST_ASSERT_EQUAL_INT(CDB_OK,
                              cdb_pager_zone_table_decode(img, len, CDB_ORDER_LITTLE, PAGE_LOG2,
                                                          &snap));
        img[12] ^= 0x40u; /* corrupt an entry byte -> CRC must fail */
        TEST_ASSERT_EQUAL_INT(CDB_E_CORRUPT,
                              cdb_pager_zone_table_decode(img, len, CDB_ORDER_LITTLE, PAGE_LOG2,
                                                          &snap));
        img[0] = 'X'; /* bad magic */
        TEST_ASSERT_EQUAL_INT(CDB_E_CORRUPT,
                              cdb_pager_zone_table_decode(img, len, CDB_ORDER_LITTLE, PAGE_LOG2,
                                                          &snap));
    }
}

/* Zone 0 must match the header default; a table whose zone 0 differs is rejected. */
static void test_zone0_header_derivable(void)
{
    cdb_zone z[2] = {{0, 1, 0, PAGE_LOG2}, {1, 4, PAGE, Z1_LOG2}};
    uint8_t img[256];
    cdb_zone_snapshot snap;
    size_t len = cdb_pager_zone_table_encode(img, sizeof img, z, 2u, CDB_ORDER_LITTLE);
    TEST_ASSERT_TRUE(len > 0);
    /* Declaring the wrong default (zone 0 page_log2 != default) fails closed. */
    TEST_ASSERT_EQUAL_INT(CDB_E_CORRUPT, cdb_pager_zone_table_decode(img, len, CDB_ORDER_LITTLE,
                                                                     (uint8_t)(PAGE_LOG2 + 1u),
                                                                     &snap));
    /* A non-contiguous zone 1 (gap in first_phys) fails closed. */
    {
        cdb_zone bad[2] = {{0, 1, 0, PAGE_LOG2}, {5, 4, PAGE, Z1_LOG2}};
        size_t blen = cdb_pager_zone_table_encode(img, sizeof img, bad, 2u, CDB_ORDER_LITTLE);
        TEST_ASSERT_EQUAL_INT(CDB_E_CORRUPT,
                              cdb_pager_zone_table_decode(img, blen, CDB_ORDER_LITTLE, PAGE_LOG2,
                                                          &snap));
    }
    /* A wrong precomputed base_byte for zone 1 fails closed. */
    {
        cdb_zone bad[2] = {{0, 1, 0, PAGE_LOG2}, {1, 4, PAGE + 1u, Z1_LOG2}};
        size_t blen = cdb_pager_zone_table_encode(img, sizeof img, bad, 2u, CDB_ORDER_LITTLE);
        TEST_ASSERT_EQUAL_INT(CDB_E_CORRUPT,
                              cdb_pager_zone_table_decode(img, blen, CDB_ORDER_LITTLE, PAGE_LOG2,
                                                          &snap));
    }
    /* A page-size class outside [9,16] fails closed. */
    {
        cdb_zone bad[2] = {{0, 1, 0, PAGE_LOG2}, {1, 4, PAGE, 17u}};
        size_t blen = cdb_pager_zone_table_encode(img, sizeof img, bad, 2u, CDB_ORDER_LITTLE);
        TEST_ASSERT_EQUAL_INT(CDB_E_CORRUPT,
                              cdb_pager_zone_table_decode(img, blen, CDB_ORDER_LITTLE, PAGE_LOG2,
                                                          &snap));
    }
}

/* ------------------------------------------------------------ AC5: leaf/zone mismatch */

static void test_leaf_zone_size_mismatch_corrupt(void)
{
    cdb_pager p;
    uint64_t z0_phys = 20, z1_phys = (uint64_t)Z0_NPAGES + 2;
    make_zoned(&p);

    /* Matching size class -> OK; a mismatch (a stale/forged leaf entry) -> fail
     * closed. This is the exact predicate the data read path enforces. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_zone_check(&p, z0_phys, (uint8_t)PAGE_LOG2));
    TEST_ASSERT_EQUAL_INT(CDB_E_CORRUPT, cdb_pager_zone_check(&p, z0_phys, (uint8_t)Z1_LOG2));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_zone_check(&p, z1_phys, (uint8_t)Z1_LOG2));
    TEST_ASSERT_EQUAL_INT(CDB_E_CORRUPT, cdb_pager_zone_check(&p, z1_phys, (uint8_t)PAGE_LOG2));
    /* A phys in no zone is corruption. */
    TEST_ASSERT_EQUAL_INT(CDB_E_CORRUPT,
                          cdb_pager_zone_check(&p, (uint64_t)Z0_NPAGES + Z1_NPAGES + 1u,
                                               (uint8_t)PAGE_LOG2));

    /* A uniform file's check is a no-op (every page is the default size). */
    {
        cdb_pager u;
        create_uniform(&u);
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_zone_check(&u, 7, (uint8_t)PAGE_LOG2));
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_zone_check(&u, 7, (uint8_t)Z1_LOG2));
    }
}

/* ------------------------------------------------------------ AC6: feature flag gate */

static void test_feature_flag_gate(void)
{
    cdb_pager p;
    cdb_header h;
    int ro = 0;
    const uint64_t old_known = CDB_FEATURES_INCOMPAT_KNOWN & ~CDB_FEATURE_PAGE_ZONES;
    const uint64_t zoned_incompat = CDB_FEATURE_IN_STORE_SLOT | CDB_FEATURE_PAGE_ZONES;

    /* KNOWN-only (design 6 / D6): the bit is known but NOT required, so uniform
     * files are not forced to carry it. */
    TEST_ASSERT_TRUE((CDB_FEATURES_INCOMPAT_KNOWN & CDB_FEATURE_PAGE_ZONES) != 0);
    TEST_ASSERT_EQUAL_UINT64(0, CDB_FEATURES_INCOMPAT_REQUIRED & CDB_FEATURE_PAGE_ZONES);

    /* This build accepts a zoned file's incompat set; an old build (KNOWN without
     * the bit) refuses it (incompat & ~KNOWN != 0 -> CDB_E_UNSUPPORTED). */
    TEST_ASSERT_EQUAL_UINT64(0, zoned_incompat & ~(uint64_t)CDB_FEATURES_INCOMPAT_KNOWN);
    TEST_ASSERT_TRUE((zoned_incompat & ~old_known) != 0);

    /* check_features accepts a real zoned header. */
    memset(&h, 0, sizeof h);
    h.incompat_flags = zoned_incompat;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_header_check_features(&h, &ro));
    TEST_ASSERT_EQUAL_INT(0, ro);

    /* A uniform file never sets the bit; a zoned file does. */
    create_uniform(&p);
    TEST_ASSERT_EQUAL_UINT64(0, p.hs.record.incompat_flags & CDB_FEATURE_PAGE_ZONES);
    TEST_ASSERT_EQUAL_INT(CDB_OK,
                          cdb_pager_zone_establish_2(&p, (uint8_t)Z1_LOG2, Z0_NPAGES, Z1_NPAGES));
    TEST_ASSERT_TRUE((p.hs.record.incompat_flags & CDB_FEATURE_PAGE_ZONES) != 0);
    TEST_ASSERT_EQUAL_UINT8(1, p.hs.record.page_mode);
    /* And the committed file is still openable by this build. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_open(&p, &st, &cfg));
    TEST_ASSERT_EQUAL_INT(1, p.zones.zoned);
}

/* ------------------------------------------------------------ AC7: overflow bound */

static void test_overflow_bound(void)
{
    uint8_t img[256];
    cdb_zone_snapshot snap;
    size_t len;

    /* A zone whose npages*(1<<page_log2) overflows uint64_t is rejected. */
    {
        cdb_zone z[2] = {{0, 1, 0, PAGE_LOG2}, {1, UINT64_MAX, PAGE, CDB_PAGER_ZONE_PAGE_LOG2_MAX}};
        len = cdb_pager_zone_table_encode(img, sizeof img, z, 2u, CDB_ORDER_LITTLE);
        TEST_ASSERT_TRUE(len > 0);
        TEST_ASSERT_EQUAL_INT(CDB_E_CORRUPT, cdb_pager_zone_table_decode(img, len, CDB_ORDER_LITTLE,
                                                                         PAGE_LOG2, &snap));
    }
    /* A zone whose base_byte + span overflows uint64_t is rejected: zone 0
     * nearly fills the address space, so zone 1's one max-size page cannot fit. */
    {
        uint64_t n0 = (UINT64_MAX / PAGE) - 10u;
        uint64_t base1 = n0 * (uint64_t)PAGE; /* == zone 0's cumulative span */
        cdb_zone z[2] = {{0, n0, 0, PAGE_LOG2}, {n0, 1, base1, CDB_PAGER_ZONE_PAGE_LOG2_MAX}};
        len = cdb_pager_zone_table_encode(img, sizeof img, z, 2u, CDB_ORDER_LITTLE);
        TEST_ASSERT_TRUE(len > 0);
        TEST_ASSERT_EQUAL_INT(CDB_E_CORRUPT, cdb_pager_zone_table_decode(img, len, CDB_ORDER_LITTLE,
                                                                         PAGE_LOG2, &snap));
    }
    /* The largest in-bound configuration (max page-size class, span just inside
     * uint64_t) is accepted and resolves without overflow. */
    {
        uint64_t psize = (uint64_t)1 << CDB_PAGER_ZONE_PAGE_LOG2_MAX;
        uint64_t max_np = (UINT64_MAX - PAGE) / psize; /* base_byte(zone1) = PAGE */
        cdb_zone z[2] = {{0, 1, 0, PAGE_LOG2}, {1, max_np, PAGE, CDB_PAGER_ZONE_PAGE_LOG2_MAX}};
        len = cdb_pager_zone_table_encode(img, sizeof img, z, 2u, CDB_ORDER_LITTLE);
        TEST_ASSERT_TRUE(len > 0);
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_zone_table_decode(img, len, CDB_ORDER_LITTLE,
                                                                  PAGE_LOG2, &snap));
        /* Resolve a small local offset in the giant zone: no UB, correct value. */
        TEST_ASSERT_EQUAL_UINT64(PAGE + 3u * psize,
                                 snap.z[1].base_byte + 3u * ((uint64_t)1 << snap.z[1].page_log2));
    }
}

/* ------------------------------------------------------------ AC9: bounded entry count */

static void test_bounded_entry_count(void)
{
    uint8_t img[256];
    cdb_zone_snapshot snap;
    unsigned i;

    /* Exactly CDB_PAGER_ZONE_MAX contiguous zones decode. */
    {
        cdb_zone z[CDB_PAGER_ZONE_MAX];
        size_t len;
        for (i = 0; i < CDB_PAGER_ZONE_MAX; i++) {
            z[i].first_phys = i;
            z[i].npages = 1;
            z[i].base_byte = (uint64_t)i * PAGE;
            z[i].page_log2 = (uint8_t)PAGE_LOG2;
        }
        len = cdb_pager_zone_table_encode(img, sizeof img, z, CDB_PAGER_ZONE_MAX, CDB_ORDER_LITTLE);
        TEST_ASSERT_TRUE(len > 0);
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_zone_table_decode(img, len, CDB_ORDER_LITTLE,
                                                                  PAGE_LOG2, &snap));
        TEST_ASSERT_EQUAL_UINT(CDB_PAGER_ZONE_MAX, snap.count);
    }
    /* A zone_count above the bound is rejected before any entry is trusted. */
    {
        memset(img, 0, sizeof img);
        img[0] = 'C';
        img[1] = 'Z';
        img[2] = '0';
        img[3] = '1';
        img[4] = (uint8_t)(CDB_PAGER_ZONE_MAX + 1u); /* count low byte */
        img[5] = 0;
        TEST_ASSERT_EQUAL_INT(CDB_E_CORRUPT, cdb_pager_zone_table_decode(img, sizeof img,
                                                                         CDB_ORDER_LITTLE, PAGE_LOG2,
                                                                         &snap));
        img[4] = 0; /* count == 0 is also rejected */
        TEST_ASSERT_EQUAL_INT(CDB_E_CORRUPT, cdb_pager_zone_table_decode(img, sizeof img,
                                                                         CDB_ORDER_LITTLE, PAGE_LOG2,
                                                                         &snap));
    }
    /* Encode refuses to over-run its bound too. */
    {
        cdb_zone z1 = {0, 1, 0, PAGE_LOG2};
        TEST_ASSERT_EQUAL_UINT(0, cdb_pager_zone_table_encode(img, sizeof img, &z1,
                                                              CDB_PAGER_ZONE_MAX + 1u,
                                                              CDB_ORDER_LITTLE));
        TEST_ASSERT_EQUAL_UINT(0, cdb_pager_zone_table_encode(img, 4u, &z1, 1u, CDB_ORDER_LITTLE));
    }
}

/* ------------------------------------------------------------ AC8: concurrent resolution */

#define SMOKE_THREADS 8u
#define SMOKE_PHYS 24u

typedef struct {
    const cdb_pager *p;
    uint64_t out[SMOKE_PHYS];
    int ok;
} smoke_arg;

static void *smoke_worker(void *v)
{
    smoke_arg *a = (smoke_arg *)v;
    unsigned iter, i;
    a->ok = 1;
    /* Hammer the same immutable snapshot many times: no lock, no contention. */
    for (iter = 0; iter < 2000u; iter++) {
        for (i = 0; i < SMOKE_PHYS; i++) {
            uint64_t b;
            if (cdb_pager_resolve_phys(a->p, i, &b) != CDB_OK) {
                a->ok = 0;
                return NULL;
            }
            a->out[i] = b;
        }
    }
    return NULL;
}

static void test_concurrent_resolution_smoke(void)
{
    cdb_pager p;
    pthread_t th[SMOKE_THREADS];
    smoke_arg args[SMOKE_THREADS];
    unsigned t, i;
    uint64_t expect[SMOKE_PHYS];

    make_zoned(&p);
    for (i = 0; i < SMOKE_PHYS; i++) {
        uint64_t b;
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_resolve_phys(&p, i, &b));
        expect[i] = b; /* all of SMOKE_PHYS land in zone 0 here */
    }
    for (t = 0; t < SMOKE_THREADS; t++) {
        args[t].p = &p;
        args[t].ok = 0;
        TEST_ASSERT_EQUAL_INT(0, pthread_create(&th[t], NULL, smoke_worker, &args[t]));
    }
    for (t = 0; t < SMOKE_THREADS; t++)
        TEST_ASSERT_EQUAL_INT(0, pthread_join(th[t], NULL));
    for (t = 0; t < SMOKE_THREADS; t++) {
        TEST_ASSERT_EQUAL_INT(1, args[t].ok);
        for (i = 0; i < SMOKE_PHYS; i++)
            TEST_ASSERT_EQUAL_UINT64(expect[i], args[t].out[i]); /* every thread agrees */
    }
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_uniform_unchanged);
    RUN_TEST(test_zone_resolution_math);
    RUN_TEST(test_zoned_roundtrip_two_zones);
    RUN_TEST(test_torn_zone_table_fail_closed);
    RUN_TEST(test_zone0_header_derivable);
    RUN_TEST(test_leaf_zone_size_mismatch_corrupt);
    RUN_TEST(test_feature_flag_gate);
    RUN_TEST(test_overflow_bound);
    RUN_TEST(test_bounded_entry_count);
    RUN_TEST(test_concurrent_resolution_smoke);
    return UNITY_END();
}
