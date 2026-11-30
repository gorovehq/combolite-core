/* ADR-0007 Slice B: multi-page extents for the overflow / large-value path.
 *
 * Deterministic, hermetic suite over a bare pager on a fault-injecting in-memory
 * device (no network, no wall clock, caller-owned arenas). Covers the pager
 * contiguous extent alloc/free + whole-span seal/read, the overflow path storing
 * a large value as one sealed extent with chain fallback, and the
 * CDB_FEATURE_MULTIPAGE_EXTENT incompatible flag that gates the format.
 *
 * Fail-closed is proven, not assumed: a corrupted page within an extent span is
 * rejected (never a partial value), an out-of-range extent_len is refused before
 * it sizes a read, and the single-page path is shown to stay today's format. The
 * store-as-extent assertion is red against the pre-slice baseline (a large value
 * is a single-page chain, extent_len 0) and green after. Spec 14.2, 14.7, 14.15;
 * ADR-0007. */
#include <stdio.h>
#include <string.h>

#include "unity.h"
#include "cdb_faultdev.h"
#include "cdb_header.h"
#include "cdb_overflow.h"
#include "cdb_page.h"
#include "cdb_pager.h"

#define CAP (2u * 1024u * 1024u)
#define PAGE_LOG2 9u /* 512-byte pages keep fan-out small and spans cheap */
#define PAGE (1u << PAGE_LOG2)
#define NODES 16u
#define STORE 5u

static uint8_t current[CAP], durable[CAP], log_data[CAP];
static cdb_fault_record log_records[8192];
static cdb_faultdev dev;
static cdb_storage st;

static uint8_t arena[NODES * 2u * PAGE + 2u * PAGE];
static cdb_pager_node nodes[NODES];
static cdb_free_extent free_list[4096];
static uint8_t extent_scratch[CDB_EXTENT_MAX_PAGES * PAGE];
static cdb_pager_config cfg;

static uint8_t data[16384];
static uint8_t outbuf[16384];
static uint8_t scratch[2u * PAGE];
static uint8_t pagebuf[2u * PAGE];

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
    size_t i;
    init_device();
    memset(&cfg, 0, sizeof cfg);
    cfg.arena = arena;
    cfg.arena_size = sizeof arena;
    cfg.nodes = nodes;
    cfg.node_cap = NODES;
    cfg.free_list = free_list;
    cfg.free_cap = sizeof free_list / sizeof free_list[0];
    for (i = 0; i < sizeof data; i++)
        data[i] = (uint8_t)(0x21u + (i % 97u));
}

void tearDown(void) {}

/* Enables extents: lends the span scratch buffer. */
static void enable_extents(void)
{
    cfg.extent_scratch = extent_scratch;
    cfg.extent_scratch_size = sizeof extent_scratch;
}

static void create(cdb_pager *p)
{
    cdb_header h = settings();
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_create(p, &st, &cfg, &h));
}

static void write_text(cdb_pager *p, uint64_t lid, const char *text)
{
    cdb_page_header t;
    memset(&t, 0, sizeof t);
    t.type = CDB_PAGE_TYPE_DATA_TEST;
    t.store_id = 1;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_write(p, lid, &t, text, strlen(text)));
}

/* Total pages on the free-space list that may be reused now (mirrors the
 * pager's own reusable() predicate). */
static uint64_t reusable_free(const cdb_pager *p)
{
    uint64_t total = 0, committed = p->hs.record.committed_seq;
    size_t i;
    for (i = 0; i < p->free_len; i++) {
        uint64_t f = p->cfg.free_list[i].freed_seq;
        if (f < committed && (p->reuse_below == 0 || f < p->reuse_below))
            total += p->cfg.free_list[i].len;
    }
    return total;
}

/* Whether the free-space list holds an extent covering exactly [start, start+len). */
static int free_has_exact(const cdb_pager *p, uint64_t start, uint64_t len)
{
    size_t i;
    for (i = 0; i < p->free_len; i++)
        if (p->cfg.free_list[i].start == start && p->cfg.free_list[i].len == len)
            return 1;
    return 0;
}

/* ---------------------------------------------------------- AC1: contiguous + split */

static void test_alloc_extent_contiguous_and_split(void)
{
    cdb_pager p;
    cdb_anchor_entry e;
    uint64_t base = 0, ap0;
    enable_extents();
    create(&p);

    /* Grow path: no reusable run, so the extent is carved from the append point
     * as four physically-contiguous pages. */
    ap0 = p.append_point;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_alloc_extent(&p, 4u, &base));
    TEST_ASSERT_TRUE(base != 0);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_lookup(&p, base, &e));
    TEST_ASSERT_EQUAL_UINT(CDB_ANCHOR_LIVE, e.state);
    TEST_ASSERT_EQUAL_UINT(4u, e.extent_len);
    TEST_ASSERT_EQUAL_UINT64(ap0, e.phys);               /* grown contiguously */
    TEST_ASSERT_EQUAL_UINT64(ap0 + 4u, p.append_point);  /* [base, base+4) */
    TEST_ASSERT_EQUAL_UINT64(e.phys * (uint64_t)PAGE, e.phys * (uint64_t)p.page_size);

    /* Build a sizeable reusable contiguous run: allocate, commit, free, then a
     * second committing pass so the freed space becomes reusable. */
    {
        uint64_t lids[24];
        unsigned i;
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_commit(&p));
        for (i = 0; i < 24; i++) {
            TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_alloc(&p, &lids[i]));
            write_text(&p, lids[i], "payload");
        }
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_commit(&p));
        for (i = 0; i < 24; i++)
            TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_free(&p, lids[i]));
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_commit(&p));
        p.dirty = 1; /* one more commit makes the freed space reusable */
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_commit(&p));
    }

    /* Split path: a five-page extent is carved from the front of a reusable run,
     * the remainder returned to the list; the file does not grow. */
    {
        uint64_t reusable_before = reusable_free(&p);
        uint64_t ap_before = p.append_point;
        TEST_ASSERT_TRUE(reusable_before >= 5u);
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_alloc_extent(&p, 5u, &base));
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_lookup(&p, base, &e));
        TEST_ASSERT_EQUAL_UINT(5u, e.extent_len);
        TEST_ASSERT_EQUAL_UINT64(ap_before, p.append_point);         /* reused, did not grow */
        TEST_ASSERT_EQUAL_UINT64(reusable_before - 5u, reusable_free(&p)); /* remainder kept */
    }
}

/* ---------------------------------------------------------- AC2: whole-run free */

static void test_free_extent_whole_run_coalesce(void)
{
    cdb_pager p;
    cdb_anchor_entry e;
    uint64_t base = 0, phys;
    enable_extents();
    create(&p);

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_alloc_extent(&p, 4u, &base));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_lookup(&p, base, &e));
    phys = e.phys;

    /* Free returns the whole [phys, phys+4) run as one coalesced range. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_free_extent(&p, base));
    TEST_ASSERT_TRUE(free_has_exact(&p, phys, 4u));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_lookup(&p, base, &e));
    TEST_ASSERT_EQUAL_UINT(CDB_ANCHOR_RELEASED, e.state);
    TEST_ASSERT_EQUAL_UINT(0u, e.extent_len);

    /* Freeing a single page via the extent free is rejected (wrong call). */
    {
        uint64_t single = 0;
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_alloc(&p, &single));
        write_text(&p, single, "x");
        TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_pager_free_extent(&p, single));
    }
}

/* ---------------------------------------------------------- AC3: bound rejected */

static void test_alloc_extent_bound_rejected(void)
{
    cdb_pager p;
    uint64_t base = 0, ap0, lid0;
    enable_extents();
    create(&p);
    ap0 = p.append_point;
    lid0 = p.next_lid;

    TEST_ASSERT_EQUAL_INT(CDB_E_OUT_OF_BUDGET, cdb_pager_alloc_extent(&p, 0u, &base));
    TEST_ASSERT_EQUAL_INT(CDB_E_OUT_OF_BUDGET, cdb_pager_alloc_extent(&p, 1u, &base));
    TEST_ASSERT_EQUAL_INT(CDB_E_OUT_OF_BUDGET,
                          cdb_pager_alloc_extent(&p, CDB_EXTENT_MAX_PAGES + 1u, &base));

    /* A rejected allocation consumes no pages and no logical id. */
    TEST_ASSERT_EQUAL_UINT64(ap0, p.append_point);
    TEST_ASSERT_EQUAL_UINT64(lid0, p.next_lid);
}

/* ---------------------------------------------------------- AC4: store roundtrip */

static void test_extent_store_roundtrip_redgreen(void)
{
    cdb_pager p;
    cdb_anchor_entry e;
    size_t room, len;
    uint64_t first = 0, chain_pages;
    enable_extents();
    create(&p);

    room = cdb_overflow_room(&p);
    len = 3u * room + 7u; /* several pages; a chain would take four */
    chain_pages = cdb_overflow_pages(&p, len);
    TEST_ASSERT_TRUE(chain_pages >= 3u);

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_overflow_write(&p, STORE, data, len, scratch, &first));
    TEST_ASSERT_TRUE(first != 0);

    /* GREEN: one multi-page extent (red pre-slice: a single-page chain, extent_len 0). */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_lookup(&p, first, &e));
    TEST_ASSERT_TRUE(e.extent_len >= 2u);
    TEST_ASSERT_TRUE((uint64_t)e.extent_len < chain_pages); /* fewer pages than the chain */

    /* Round-trips byte for byte. */
    memset(outbuf, 0, len);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_overflow_read(&p, first, STORE, outbuf, len, pagebuf));
    TEST_ASSERT_EQUAL_MEMORY(data, outbuf, len);

    /* Survives a commit + reopen. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_commit(&p));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_open(&p, &st, &cfg));
    memset(outbuf, 0, len);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_overflow_read(&p, first, STORE, outbuf, len, pagebuf));
    TEST_ASSERT_EQUAL_MEMORY(data, outbuf, len);

    /* Free returns the whole run; the value is then gone. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_overflow_free(&p, first, STORE, len, pagebuf));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_lookup(&p, first, &e));
    TEST_ASSERT_EQUAL_UINT(0u, e.extent_len);
}

/* ---------------------------------------------------------- AC5: seal/open one unit */

static void test_extent_seal_open_single_unit(void)
{
    cdb_pager p;
    cdb_page_header t, h;
    const uint8_t *body = NULL;
    size_t len = 3u * PAGE - 200u, vlen = 0;
    uint64_t base = 0;
    enable_extents();
    create(&p);

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_alloc_extent(&p, 3u, &base));
    memset(&t, 0, sizeof t);
    t.type = CDB_PAGE_TYPE_OVERFLOW;
    t.flags = (uint8_t)(CDB_PAGE_FLAG_OVERFLOW | CDB_PAGE_FLAG_EXTENT);
    t.store_id = STORE;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_write_extent(&p, base, 3u, &t, data, len));

    /* The whole span opens as one frame with one header+trailer. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_read_extent(&p, base, 3u, &h, &body, &vlen));
    TEST_ASSERT_EQUAL_UINT(len, vlen);
    TEST_ASSERT_EQUAL_UINT(CDB_PAGE_TYPE_OVERFLOW, h.type);
    TEST_ASSERT_TRUE((h.flags & CDB_PAGE_FLAG_EXTENT) != 0);
    TEST_ASSERT_EQUAL_UINT64(STORE, h.store_id);
    TEST_ASSERT_EQUAL_UINT((uint32_t)len, h.payload_len);
    TEST_ASSERT_NOT_NULL(body);
    TEST_ASSERT_EQUAL_MEMORY(data, body, len);

    /* Reading at the wrong span length is rejected (forged extent_len). */
    TEST_ASSERT_EQUAL_INT(CDB_E_CORRUPT, cdb_pager_read_extent(&p, base, 2u, &h, &body, &vlen));
    TEST_ASSERT_EQUAL_INT(CDB_E_CORRUPT, cdb_pager_read_extent(&p, base, 4u, &h, &body, &vlen));

    /* A single-page read cannot decode a span frame: the one trailer is at the
     * span end, not one page in. Fails closed, never a partial page. */
    TEST_ASSERT_NOT_EQUAL(CDB_OK, cdb_pager_read(&p, base, pagebuf, &h));
}

/* ---------------------------------------------------------- AC6: torn / corrupt */

static void corrupt_and_expect_reject(const char *label, uint64_t byte_off)
{
    cdb_pager p;
    cdb_anchor_entry e;
    size_t room, len;
    uint64_t first = 0;
    cdb_status s;
    (void)label;
    enable_extents();
    create(&p);

    room = cdb_overflow_room(&p);
    len = 3u * room + 11u;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_overflow_write(&p, STORE, data, len, scratch, &first));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_lookup(&p, first, &e));
    TEST_ASSERT_TRUE(e.extent_len >= 2u);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_commit(&p));

    /* Damage one page inside the sealed span. The single CRC over the whole span
     * then rejects on read -- a torn/corrupt extent is never partially returned. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_faultdev_flip_bit(&dev, e.phys * (uint64_t)PAGE + byte_off, 3));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_open(&p, &st, &cfg));
    memset(outbuf, 0xEE, len);
    s = cdb_overflow_read(&p, first, STORE, outbuf, len, pagebuf);
    TEST_ASSERT_TRUE(s == CDB_E_CORRUPT || s == CDB_E_SECURITY);
}

static void test_torn_extent_fail_closed(void)
{
    /* Corruption in the first page of the span... */
    corrupt_and_expect_reject("first-page", (uint64_t)cdb_page_payload_offset(CDB_PAGE_FMT_FULL64)
                                                 + 4u);
    /* ...and in a later page of the span: either fails closed. */
    corrupt_and_expect_reject("later-page", 2u * PAGE + 16u);
}

/* ---------------------------------------------------------- AC7: back-compat chain */

static void test_back_compat_old_chain_read(void)
{
    cdb_pager p;
    cdb_anchor_entry e;
    size_t room, len;
    uint64_t first = 0;
    /* Extents OFF (no scratch lent): a large value stores as a single-page chain. */
    create(&p);

    room = cdb_overflow_room(&p);
    len = 3u * room + 5u;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_overflow_write(&p, STORE, data, len, scratch, &first));
    TEST_ASSERT_TRUE(first != 0);

    /* It is a chain, not an extent. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_lookup(&p, first, &e));
    TEST_ASSERT_EQUAL_UINT(0u, e.extent_len);

    /* Reads back correctly, including after a reopen with extents enabled (the
     * read dispatches on extent_len == 0 to the unchanged chain walk). */
    memset(outbuf, 0, len);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_overflow_read(&p, first, STORE, outbuf, len, pagebuf));
    TEST_ASSERT_EQUAL_MEMORY(data, outbuf, len);

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_commit(&p));
    enable_extents();
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_open(&p, &st, &cfg));
    memset(outbuf, 0, len);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_overflow_read(&p, first, STORE, outbuf, len, pagebuf));
    TEST_ASSERT_EQUAL_MEMORY(data, outbuf, len);
}

/* ---------------------------------------------------------- AC8: no-space fallback */

static void test_no_space_fallback(void)
{
    cdb_pager p;
    cdb_anchor_entry e;
    size_t len;
    uint64_t first = 0;
    enable_extents();
    create(&p);

    /* A value whose extent would exceed the page cap falls back to a chain,
     * stores and round-trips (fail-open) -- never a partial allocation. */
    len = (size_t)CDB_EXTENT_MAX_PAGES * PAGE + 800u;
    TEST_ASSERT_TRUE(len <= sizeof data);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_overflow_write(&p, STORE, data, len, scratch, &first));
    TEST_ASSERT_TRUE(first != 0);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_lookup(&p, first, &e));
    TEST_ASSERT_EQUAL_UINT(0u, e.extent_len); /* a chain, not an extent */

    memset(outbuf, 0, len);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_overflow_read(&p, first, STORE, outbuf, len, pagebuf));
    TEST_ASSERT_EQUAL_MEMORY(data, outbuf, len);

    /* And the pager-level bound is a clean refusal, not a partial grant. */
    {
        uint64_t base = 0;
        TEST_ASSERT_EQUAL_INT(CDB_E_OUT_OF_BUDGET,
                              cdb_pager_alloc_extent(&p, CDB_EXTENT_MAX_PAGES + 1u, &base));
    }
}

/* ---------------------------------------------------------- AC9: feature flag gate */

static void test_feature_flag_gates_format(void)
{
    cdb_pager p;
    size_t room, len;
    uint64_t first = 0;
    uint64_t old_known = CDB_FEATURES_INCOMPAT_KNOWN & ~CDB_FEATURE_MULTIPAGE_EXTENT;
    int ro = 0;

    /* A file that allocates an extent sets the incompatible flag. */
    enable_extents();
    create(&p);
    room = cdb_overflow_room(&p);
    len = 3u * room + 3u;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_overflow_write(&p, STORE, data, len, scratch, &first));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_commit(&p));

    TEST_ASSERT_TRUE((p.hs.record.incompat_flags & CDB_FEATURE_MULTIPAGE_EXTENT) != 0);
    /* This build understands the feature and opens the file. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_header_check_features(&p.hs.record, &ro));
    /* A build lacking the feature (old KNOWN set) refuses it as unknown-incompatible. */
    TEST_ASSERT_TRUE((p.hs.record.incompat_flags & ~old_known) != 0);

    /* A file that never allocates an extent does not set the flag, and an old
     * build still accepts it. */
    init_device();
    memset(&cfg, 0, sizeof cfg);
    cfg.arena = arena;
    cfg.arena_size = sizeof arena;
    cfg.nodes = nodes;
    cfg.node_cap = NODES;
    cfg.free_list = free_list;
    cfg.free_cap = sizeof free_list / sizeof free_list[0];
    create(&p);
    {
        uint64_t lid = 0;
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_alloc(&p, &lid));
        write_text(&p, lid, "plain");
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_commit(&p));
    }
    TEST_ASSERT_TRUE((p.hs.record.incompat_flags & CDB_FEATURE_MULTIPAGE_EXTENT) == 0);
    TEST_ASSERT_TRUE((p.hs.record.incompat_flags & ~old_known) == 0); /* old build accepts */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_header_check_features(&p.hs.record, &ro));
}

/* ---------------------------------------------------------- AC12: single-page path */

static void test_single_page_path_unchanged(void)
{
    cdb_pager p;
    cdb_anchor_entry e;
    cdb_page_header h;
    size_t room, len;
    uint64_t first = 0;
    enable_extents(); /* extents ON, yet a small value must not become an extent */
    create(&p);

    room = cdb_overflow_room(&p);
    len = room / 2u; /* fits a single overflow page */
    TEST_ASSERT_TRUE(len > 0u && len < room);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_overflow_write(&p, STORE, data, len, scratch, &first));
    TEST_ASSERT_TRUE(first != 0);

    /* Still the single-page chain form: extent_len 0, no EXTENT flag on the page. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_lookup(&p, first, &e));
    TEST_ASSERT_EQUAL_UINT(0u, e.extent_len);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_read(&p, first, pagebuf, &h));
    TEST_ASSERT_EQUAL_UINT(CDB_PAGE_TYPE_OVERFLOW, h.type);
    TEST_ASSERT_TRUE((h.flags & CDB_PAGE_FLAG_OVERFLOW) != 0);
    TEST_ASSERT_TRUE((h.flags & CDB_PAGE_FLAG_EXTENT) == 0);

    memset(outbuf, 0, len);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_overflow_read(&p, first, STORE, outbuf, len, pagebuf));
    TEST_ASSERT_EQUAL_MEMORY(data, outbuf, len);
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_alloc_extent_contiguous_and_split);
    RUN_TEST(test_free_extent_whole_run_coalesce);
    RUN_TEST(test_alloc_extent_bound_rejected);
    RUN_TEST(test_extent_store_roundtrip_redgreen);
    RUN_TEST(test_extent_seal_open_single_unit);
    RUN_TEST(test_torn_extent_fail_closed);
    RUN_TEST(test_back_compat_old_chain_read);
    RUN_TEST(test_no_space_fallback);
    RUN_TEST(test_feature_flag_gates_format);
    RUN_TEST(test_single_page_path_unchanged);
    return UNITY_END();
}
