/* ADR-0008 Slice C3 (FINAL) -- per-store page-size create API (share-zone-by-size).
 *
 * C1 shipped zoned byte resolution; C2 made allocation zone-aware and added the
 * fault-consistent zone-create machinery. C3 closes the loop: a store declares a
 * page size at create, and that store's page allocations are drawn automatically
 * from the matching page-size ZONE (at most one zone per size class, shared by
 * every store of that size), so different stores can use different page sizes in
 * one file -- while an all-default-size file stays byte-for-byte uniform.
 *
 * Two layers are exercised:
 *
 *   - the pager primitive cdb_pager_target_page_size (faultdev harness, mirroring
 *     test_zoned_alloc_C2): default size on a uniform file targets zone 0 with no
 *     table; a non-default size finds the matching zone or creates it (the
 *     uniform->zoned flip, or a new class appended to an already-zoned table)
 *     through the C2 publish-after-sync core; a page allocated through it lands in
 *     that zone's physical range, carries the zone's size class, and round-trips;
 *     two selections of one size share one zone; an out-of-range size is rejected
 *     fail-closed with the table unchanged; a non-baton (read-only / private)
 *     context may not publish a table; allocation independence is preserved.
 *
 *   - the end-to-end create + document write path (faultenv harness, mirroring
 *     test_table_atomic_create_65): cdb_db_create_store_paged records the size in
 *     the catalog; a doc written into a non-default-size store has its page drawn
 *     from (and resolved through) that size's zone and round-trips across a reopen;
 *     two same-size stores share one zone; a default-size-only file stays uniform
 *     (page_mode 0, CDB_FEATURE_PAGE_ZONES unset); an invalid size is rejected with
 *     no store and no zone created; and the first non-default-size create (which
 *     establishes the zone table) is crash-atomic: a reopen has both the store and
 *     its zone, or neither -- never a partial zone or a store pointing at a missing
 *     one.
 *
 * Deterministic and hermetic: in-memory fault devices, no wall clock, no network.
 */
#define _POSIX_C_SOURCE 200809L

#include <stdint.h>
#include <string.h>

#include "unity.h"
#include "combolite/cdb_value.h"
#include "cdb_catalog.h"
#include "cdb_db.h"
#include "cdb_doc.h"
#include "cdb_faultdev.h"
#include "cdb_faultenv.h"
#include "cdb_header.h"
#include "cdb_page.h"
#include "cdb_pager.h"

/* -------------------------------------------------- shared size classes */

#define DEF_LOG2 10u   /* file default: 1024-byte pages (zone 0) */
#define NDEF_LOG2 12u  /* a non-default class: 4096-byte pages */
#define NDEF2_LOG2 11u /* a second non-default class: 2048-byte pages */

/* ============================================================ pager-level harness
 * (cdb_pager + faultdev, mirroring test_zoned_alloc_C2) */

#define PCAP (4u * 1024u * 1024u)
#define PPAGE (1u << DEF_LOG2)
#define PNODES 32u

static uint8_t p_current[PCAP], p_durable[PCAP], p_log_data[PCAP];
static cdb_fault_record p_log_records[16384];
static cdb_faultdev p_dev;
static cdb_storage p_st;

static uint8_t p_arena[PNODES * 2u * PPAGE + 2u * PPAGE];
static cdb_pager_node p_nodes[PNODES];
static cdb_free_extent p_free_list[4096];
static cdb_pager_config p_cfg;

static void pager_init_device(void)
{
    cdb_faultdev_config fc;
    memset(&fc, 0, sizeof fc);
    fc.current = p_current;
    fc.durable = p_durable;
    fc.capacity = PCAP;
    fc.log = p_log_records;
    fc.log_cap = sizeof p_log_records / sizeof p_log_records[0];
    fc.log_data = p_log_data;
    fc.log_data_cap = PCAP;
    fc.geometry.program_unit = 1;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_faultdev_init(&p_dev, &fc, &p_st));
}

static cdb_header pager_settings(void)
{
    cdb_header h;
    unsigned i;
    memset(&h, 0, sizeof h);
    h.order = CDB_ORDER_LITTLE;
    h.layout_flags = CDB_LAYOUT_ADDR64;
    h.default_page_log2 = (uint8_t)DEF_LOG2;
    for (i = 0; i < 16; i++)
        h.db_id[i] = (uint8_t)(i * 17);
    return h;
}

static void pager_fresh(void)
{
    pager_init_device();
    memset(&p_cfg, 0, sizeof p_cfg);
    p_cfg.arena = p_arena;
    p_cfg.arena_size = sizeof p_arena;
    p_cfg.nodes = p_nodes;
    p_cfg.node_cap = PNODES;
    p_cfg.free_list = p_free_list;
    p_cfg.free_cap = sizeof p_free_list / sizeof p_free_list[0];
    p_cfg.page_cache = NULL;
    p_cfg.page_cache_size = 0;
}

static void create_uniform(cdb_pager *p)
{
    cdb_header h = pager_settings();
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_create(p, &p_st, &p_cfg, &h));
}

/* The zone index of the (single) zone of class log2, or -1 when none. */
static int zone_of_class(const cdb_pager *p, uint8_t log2)
{
    unsigned i;
    for (i = 0; i < p->zones.count; i++)
        if (p->zones.z[i].page_log2 == log2)
            return (int)i;
    return -1;
}

static cdb_page_header data_tmpl(void)
{
    cdb_page_header t;
    memset(&t, 0, sizeof t);
    t.type = CDB_PAGE_TYPE_DATA_TEST;
    t.store_id = 1;
    return t;
}

static uint64_t alloc_write(cdb_pager *p, const void *payload, uint32_t len)
{
    cdb_page_header t = data_tmpl();
    uint64_t lid;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_alloc(p, &lid));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_write(p, lid, &t, payload, len));
    return lid;
}

static int in_zone(uint64_t phys, uint64_t first, uint64_t n)
{
    return phys >= first && phys < first + n;
}

/* ------------------------------------------------------------ default -> zone 0, no table */

static void test_pager_default_targets_zone0_uniform(void)
{
    cdb_pager p;
    pager_fresh();
    create_uniform(&p);
    TEST_ASSERT_EQUAL_INT(0, p.zones.zoned);

    /* The default size on a uniform file targets zone 0 and never builds a table. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_target_page_size(&p, (uint8_t)DEF_LOG2));
    TEST_ASSERT_EQUAL_INT(0, p.zones.zoned);
    TEST_ASSERT_EQUAL_UINT(0u, p.alloc_zi);

    /* A data page then lands in zone 0 with the default class, uniform unchanged. */
    {
        cdb_anchor_entry e;
        uint64_t lid = alloc_write(&p, "d", 1);
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_lookup(&p, lid, &e));
        TEST_ASSERT_EQUAL_UINT8((uint8_t)DEF_LOG2, e.size_log2);
        TEST_ASSERT_EQUAL_INT(0, p.zones.zoned);
    }
}

/* ------------------------------------------------------------ flip + page in zone (AC2 core) */

static void test_pager_page_in_requested_zone_roundtrips(void)
{
    cdb_pager p;
    cdb_anchor_entry e;
    uint64_t lid, byte;
    int zi;
    uint8_t buf[PPAGE];
    cdb_page_header h;

    pager_fresh();
    create_uniform(&p);

    /* First non-default size flips the uniform file to zoned and targets the new
     * class zone. RED pre-slice: no size selector exists; the page would land in
     * zone 0 at the default class. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_target_page_size(&p, (uint8_t)NDEF_LOG2));
    TEST_ASSERT_EQUAL_INT(1, p.zones.zoned);
    zi = zone_of_class(&p, (uint8_t)NDEF_LOG2);
    TEST_ASSERT_TRUE(zi > 0);
    TEST_ASSERT_EQUAL_UINT((unsigned)zi, p.alloc_zi);

    lid = alloc_write(&p, "in-the-4k-zone", 14);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_lookup(&p, lid, &e));
    /* The page sits inside the requested-size zone's physical range and carries
     * that zone's size class. */
    TEST_ASSERT_TRUE(in_zone(e.phys, p.zones.z[zi].first_phys, p.zones.z[zi].npages));
    TEST_ASSERT_EQUAL_UINT8((uint8_t)NDEF_LOG2, e.size_log2);
    /* It resolves through the zone's stride, not the default. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_resolve_phys(&p, e.phys, &byte));
    TEST_ASSERT_EQUAL_UINT64(p.zones.z[zi].base_byte
                                 + (e.phys - p.zones.z[zi].first_phys) * (uint64_t)(1u << NDEF_LOG2),
                             byte);
    /* zone_check agrees the page's class matches its zone. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_zone_check(&p, e.phys, (uint8_t)NDEF_LOG2));

    /* Survives a commit + reopen (the published table makes it durable). */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_commit(&p));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_open(&p, &p_st, &p_cfg));
    TEST_ASSERT_EQUAL_INT(1, p.zones.zoned);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_read(&p, lid, buf, &h));
    TEST_ASSERT_EQUAL_UINT32(14, h.payload_len);
    TEST_ASSERT_EQUAL_MEMORY("in-the-4k-zone", buf + cdb_page_payload_offset(p.fmt), 14);
}

/* ------------------------------------------------------------ share one zone per size (AC3/AC7) */

static void test_pager_share_zone_by_size(void)
{
    cdb_pager p;
    int zi_a, zi_b, zi_c;
    uint64_t uf_other;

    pager_fresh();
    create_uniform(&p);

    /* Create the first non-default class: the table gains exactly one zone of it. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_target_page_size(&p, (uint8_t)NDEF_LOG2));
    zi_a = zone_of_class(&p, (uint8_t)NDEF_LOG2);
    TEST_ASSERT_EQUAL_UINT(2u, p.zones.count); /* zone 0 + the new class */

    /* Selecting the same size again shares the SAME zone -- no second zone. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_target_page_size(&p, (uint8_t)NDEF_LOG2));
    zi_b = zone_of_class(&p, (uint8_t)NDEF_LOG2);
    TEST_ASSERT_EQUAL_INT(zi_a, zi_b);
    TEST_ASSERT_EQUAL_UINT(2u, p.zones.count); /* still exactly one zone of that class */
    TEST_ASSERT_EQUAL_UINT((unsigned)zi_a, p.alloc_zi);

    /* A different class opens its own single zone (now three total). */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_target_page_size(&p, (uint8_t)NDEF2_LOG2));
    zi_c = zone_of_class(&p, (uint8_t)NDEF2_LOG2);
    TEST_ASSERT_TRUE(zi_c > 0 && zi_c != zi_a);
    TEST_ASSERT_EQUAL_UINT(3u, p.zones.count);

    /* Independence (AC7): targeting + allocating in class NDEF2 never advanced the
     * NDEF zone's used frontier; a page in NDEF only advances NDEF's. */
    uf_other = p.uf[zi_a];
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_target_page_size(&p, (uint8_t)NDEF2_LOG2));
    (void)alloc_write(&p, "x", 1);
    TEST_ASSERT_EQUAL_UINT64(uf_other, p.uf[zi_a]); /* NDEF untouched by an NDEF2 alloc */
    {
        cdb_anchor_entry e;
        uint64_t lid;
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_target_page_size(&p, (uint8_t)NDEF_LOG2));
        lid = alloc_write(&p, "y", 1);
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_lookup(&p, lid, &e));
        TEST_ASSERT_TRUE(in_zone(e.phys, p.zones.z[zi_a].first_phys, p.zones.z[zi_a].npages));
        TEST_ASSERT_TRUE(p.uf[zi_a] > uf_other); /* now NDEF advanced */
    }
}

/* ------------------------------------------------------------ already-zoned reselect across reopen */

static void test_pager_reselect_after_reopen(void)
{
    cdb_pager p;
    int zi;

    pager_fresh();
    create_uniform(&p);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_target_page_size(&p, (uint8_t)NDEF_LOG2));
    (void)alloc_write(&p, "z", 1);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_commit(&p));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_open(&p, &p_st, &p_cfg));

    /* After a reopen the class zone is found (not re-created): no new zone. */
    TEST_ASSERT_EQUAL_UINT(2u, p.zones.count);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_target_page_size(&p, (uint8_t)NDEF_LOG2));
    zi = zone_of_class(&p, (uint8_t)NDEF_LOG2);
    TEST_ASSERT_EQUAL_UINT((unsigned)zi, p.alloc_zi);
    TEST_ASSERT_EQUAL_UINT(2u, p.zones.count);
    /* The default size still targets zone 0 on the zoned file. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_target_page_size(&p, (uint8_t)DEF_LOG2));
    TEST_ASSERT_EQUAL_UINT(0u, p.alloc_zi);
}

/* ------------------------------------------------------------ fail-closed size (AC5 core) */

static void test_pager_target_fail_closed(void)
{
    cdb_pager p;
    pager_fresh();
    create_uniform(&p);

    /* Below and above the 9..16 page-size class bounds are rejected, and the file
     * stays uniform (no zone created by a rejected request). */
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_pager_target_page_size(&p, 8u));
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_pager_target_page_size(&p, 17u));
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_pager_target_page_size(&p, 0u));
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_pager_target_page_size(&p, 255u));
    TEST_ASSERT_EQUAL_INT(0, p.zones.zoned);
    TEST_ASSERT_EQUAL_UINT(0u, p.alloc_zi);

    /* NULL handle is rejected. */
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_pager_target_page_size(NULL, (uint8_t)NDEF_LOG2));
}

/* ------------------------------------------------------------ single-writer baton (concurrency fail-closed) */

/* Publishing a new zone table is a coordinated metadata op reserved for the write
 * baton holder. A read-only opener (a build that can only read a zoned feature) or
 * a private-overlay writer (whose commits are refused) must NOT be able to flip a
 * uniform file to zoned: the request fails closed (CDB_E_STATE) with the file left
 * exactly uniform -- no racy, half-published table. The non-mutating paths (default
 * class -> zone 0) stay available even without the baton. */
static void test_pager_target_single_writer_guard(void)
{
    cdb_pager p;
    pager_fresh();
    create_uniform(&p);

    /* Read-only context cannot establish the first zone. */
    p.read_only = 1;
    TEST_ASSERT_EQUAL_INT(CDB_E_STATE, cdb_pager_target_page_size(&p, (uint8_t)NDEF_LOG2));
    TEST_ASSERT_EQUAL_INT(0, p.zones.zoned); /* file untouched: still uniform */
    TEST_ASSERT_EQUAL_UINT(0u, p.alloc_zi);
    /* ...but the default class still targets zone 0 (nothing to publish). */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_target_page_size(&p, (uint8_t)DEF_LOG2));
    TEST_ASSERT_EQUAL_UINT(0u, p.alloc_zi);
    p.read_only = 0;

    /* Private-overlay writer (commits refused) likewise cannot publish a table. */
    p.private_mode = 1;
    TEST_ASSERT_EQUAL_INT(CDB_E_STATE, cdb_pager_target_page_size(&p, (uint8_t)NDEF_LOG2));
    TEST_ASSERT_EQUAL_INT(0, p.zones.zoned);
    p.private_mode = 0;

    /* With the baton restored the same request now establishes the zone -- proving
     * the rejection was the guard, not an invalid size. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_target_page_size(&p, (uint8_t)NDEF_LOG2));
    TEST_ASSERT_EQUAL_INT(1, p.zones.zoned);
    TEST_ASSERT_TRUE(zone_of_class(&p, (uint8_t)NDEF_LOG2) > 0);
}

/* ============================================================ db / doc-level harness
 * (cdb_db + faultenv, mirroring test_table_atomic_create_65) */

#define FCAP (1024u * 1024u)
#define FNODES 16u

static uint8_t env_arena[CDB_FAULTENV_MAX_FILES * 3u * FCAP];
static cdb_fault_record env_records[CDB_FAULTENV_MAX_FILES * 8192u];
static cdb_faultenv fe;
static cdb_env env;

static uint8_t d_arena[FNODES * 2u * PPAGE + 2u * PPAGE];
static cdb_pager_node d_nodes[FNODES];
static cdb_free_extent d_free_list[4096];
static uint8_t record_buf[2u * PPAGE];
static uint8_t cat_work[24u * 1024u];
static cdb_index_entry cat_entries[512];
static uint8_t cat_page[PPAGE];
static uint8_t doc_buffers[8u * PPAGE];
static uint8_t doc_stage[8u * 1024u];
static cdb_db_config d_cfg;
static cdb_db db;

static void env_init(void)
{
    cdb_faultenv_config c;
    c.arena = env_arena;
    c.file_capacity = FCAP;
    c.records = env_records;
    c.records_per_file = 8192;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_faultenv_init(&fe, &c, &env));
}

static void db_cfg_init(void)
{
    memset(&d_cfg, 0, sizeof d_cfg);
    d_cfg.pager.arena = d_arena;
    d_cfg.pager.arena_size = sizeof d_arena;
    d_cfg.pager.nodes = d_nodes;
    d_cfg.pager.node_cap = FNODES;
    d_cfg.pager.free_list = d_free_list;
    d_cfg.pager.free_cap = sizeof d_free_list / sizeof d_free_list[0];
    d_cfg.record_buf = record_buf;
    d_cfg.record_buf_size = sizeof record_buf;
    d_cfg.catalog_work.bytes = cat_work;
    d_cfg.catalog_work.bytes_size = sizeof cat_work;
    d_cfg.catalog_work.entries = cat_entries;
    d_cfg.catalog_work.entries_cap = 512;
    d_cfg.catalog_page = cat_page;
    d_cfg.doc_buffers = doc_buffers;
    d_cfg.doc_stage = doc_stage;
    d_cfg.doc_stage_size = sizeof doc_stage;
    d_cfg.durability = CDB_DURABILITY_FULL;
}

static cdb_status open_db(void)
{
    cdb_header h;
    memset(&h, 0, sizeof h);
    h.order = CDB_ORDER_LITTLE;
    h.layout_flags = CDB_LAYOUT_ADDR64;
    h.default_page_log2 = (uint8_t)DEF_LOG2;
    memset(h.db_id, 0x3C, sizeof h.db_id);
    return cdb_db_open(&db, &env, "c3", &d_cfg, &h);
}

static void db_fresh(void)
{
    env_init();
    db_cfg_init();
}

/* A document body large enough to force a dedicated page (len > page/4, so not a
 * nibblet) yet small enough to stay inline in one page (no overflow chain): a
 * single long string field. */
typedef struct bigdoc {
    uint8_t b[768];
    size_t n;
} bigdoc;

static bigdoc make_bigdoc(char fill)
{
    bigdoc d;
    char text[480];
    cdb_value_writer w;
    memset(text, fill, sizeof text);
    cdb_value_writer_init(&w, d.b, sizeof d.b, CDB_ORDER_LITTLE, CDB_DECIMAL_COMPACT);
    cdb_value_begin_object(&w);
    cdb_value_field(&w, 1);
    cdb_value_write_string(&w, text, sizeof text);
    cdb_value_end_object(&w);
    TEST_ASSERT_EQUAL_INT(CDB_OK, w.error);
    d.n = cdb_value_writer_len(&w);
    return d;
}

static uint64_t insert_doc(uint64_t store, const bigdoc *d)
{
    uint64_t entry;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_begin(&db, CDB_DURABILITY_FULL));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_doc_insert(&db, store, NULL, 0, d->b, d->n, &entry));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_commit(&db));
    return entry;
}

static void expect_doc(uint64_t store, uint64_t entry, const bigdoc *want)
{
    uint8_t out[768];
    size_t len = 0;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_doc_get(&db, store, entry, 0, out, sizeof out, &len, NULL, 0,
                                              NULL, NULL));
    TEST_ASSERT_EQUAL_size_t(want->n, len);
    TEST_ASSERT_EQUAL_MEMORY(want->b, out, len);
}

static uint32_t catalog_page_log2(uint64_t store)
{
    cdb_store_info info;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_catalog_get_store(&db.catalog, store, &info));
    return info.page_log2;
}

/* ------------------------------------------------------------ records the size (AC1) */

static void test_db_create_paged_records_size(void)
{
    uint64_t paged = 0, plain = 0;
    db_fresh();
    TEST_ASSERT_EQUAL_INT(CDB_OK, open_db());

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_create_store_paged(&db, "big", 3, CDB_MODEL_DOCUMENT,
                                                            NDEF_LOG2, &paged));
    TEST_ASSERT_EQUAL_UINT32(NDEF_LOG2, catalog_page_log2(paged));

    /* The plain create still records the file default (unchanged API). */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_create_store(&db, "plain", 5, CDB_MODEL_DOCUMENT, &plain));
    TEST_ASSERT_EQUAL_UINT32(DEF_LOG2, catalog_page_log2(plain));

    /* It is durable across a clean reopen. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
    cdb_faultenv_reboot(&fe);
    TEST_ASSERT_EQUAL_INT(CDB_OK, open_db());
    TEST_ASSERT_EQUAL_UINT32(NDEF_LOG2, catalog_page_log2(paged));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
    cdb_faultenv_reboot(&fe);
}

/* ------------------------------------------------------------ doc page in zone + round-trip (AC2) */

static void test_db_doc_page_in_zone_and_roundtrips(void)
{
    bigdoc d = make_bigdoc('Z');
    uint64_t store = 0, entry;
    int zi;
    uint64_t uf_before;

    db_fresh();
    TEST_ASSERT_EQUAL_INT(CDB_OK, open_db());
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_create_store_paged(&db, "docs", 4, CDB_MODEL_DOCUMENT,
                                                            NDEF_LOG2, &store));
    /* Creating the non-default store flipped the file to zoned and co-committed a
     * zone of the requested class. */
    TEST_ASSERT_EQUAL_INT(1, db.pager.zones.zoned);
    TEST_ASSERT_EQUAL_UINT8(1u, db.pager.hs.record.page_mode);
    TEST_ASSERT_TRUE((db.pager.hs.record.incompat_flags & CDB_FEATURE_PAGE_ZONES) != 0);
    zi = zone_of_class(&db.pager, (uint8_t)NDEF_LOG2);
    TEST_ASSERT_TRUE(zi > 0);
    uf_before = db.pager.uf[zi];
    TEST_ASSERT_EQUAL_UINT64(db.pager.zones.z[zi].first_phys, uf_before); /* empty zone */

    /* Writing a doc draws its page from the store's size zone: the zone's used
     * frontier advances (RED pre-slice: pages land in zone 0 and uf[zi] stays). */
    entry = insert_doc(store, &d);
    zi = zone_of_class(&db.pager, (uint8_t)NDEF_LOG2);
    TEST_ASSERT_TRUE(zi > 0);
    TEST_ASSERT_TRUE_MESSAGE(db.pager.uf[zi] > db.pager.zones.z[zi].first_phys,
                             "doc page did not land in the store's page-size zone");
    /* Airtight AC2: the first used physical page of the zone (allocated through the
     * doc write path's size selector) actually carries the requested class -- proving
     * the page was drawn from the NDEF zone, not merely that a frontier moved. RED
     * pre-slice: the create hardcodes the default class, so no NDEF zone exists and
     * the doc page would resolve as a default-class page in zone 0. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_zone_check(&db.pager, db.pager.zones.z[zi].first_phys,
                                                       (uint8_t)NDEF_LOG2));

    /* The doc round-trips now and across a clean reopen. */
    expect_doc(store, entry, &d);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
    cdb_faultenv_reboot(&fe);
    TEST_ASSERT_EQUAL_INT(CDB_OK, open_db());
    TEST_ASSERT_EQUAL_INT(1, db.pager.zones.zoned);
    TEST_ASSERT_TRUE(zone_of_class(&db.pager, (uint8_t)NDEF_LOG2) > 0);
    expect_doc(store, entry, &d);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
    cdb_faultenv_reboot(&fe);
}

/* ------------------------------------------------------------ share one zone (AC3 e2e) */

static void test_db_two_same_size_stores_share_zone(void)
{
    bigdoc da = make_bigdoc('A'), db_ = make_bigdoc('B');
    uint64_t s1 = 0, s2 = 0, e1, e2;
    unsigned matches, i;

    db_fresh();
    TEST_ASSERT_EQUAL_INT(CDB_OK, open_db());
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_create_store_paged(&db, "s1", 2, CDB_MODEL_DOCUMENT,
                                                            NDEF_LOG2, &s1));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_create_store_paged(&db, "s2", 2, CDB_MODEL_DOCUMENT,
                                                            NDEF_LOG2, &s2));
    /* Exactly ONE zone of the shared class, not two. */
    matches = 0;
    for (i = 0; i < db.pager.zones.count; i++)
        if (db.pager.zones.z[i].page_log2 == (uint8_t)NDEF_LOG2)
            matches++;
    TEST_ASSERT_EQUAL_UINT(1u, matches);
    TEST_ASSERT_EQUAL_UINT32(NDEF_LOG2, catalog_page_log2(s1));
    TEST_ASSERT_EQUAL_UINT32(NDEF_LOG2, catalog_page_log2(s2));

    /* Both stores' docs resolve in the shared zone and round-trip. */
    e1 = insert_doc(s1, &da);
    e2 = insert_doc(s2, &db_);
    expect_doc(s1, e1, &da);
    expect_doc(s2, e2, &db_);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
    cdb_faultenv_reboot(&fe);
}

/* ------------------------------------------------------------ default stays uniform (AC4) */

static void test_db_default_size_stays_uniform(void)
{
    uint64_t a = 0, b = 0, e;
    bigdoc d = make_bigdoc('U');

    db_fresh();
    TEST_ASSERT_EQUAL_INT(CDB_OK, open_db());
    /* A plain create and an explicit paged(default) create both keep the file
     * uniform (page_mode 0), the feature bit unset, and record the default size. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_create_store(&db, "n1", 2, CDB_MODEL_DOCUMENT, &a));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_create_store_paged(&db, "n2", 2, CDB_MODEL_DOCUMENT,
                                                            DEF_LOG2, &b));
    TEST_ASSERT_EQUAL_UINT32(DEF_LOG2, catalog_page_log2(a));
    TEST_ASSERT_EQUAL_UINT32(DEF_LOG2, catalog_page_log2(b));
    TEST_ASSERT_EQUAL_INT(0, db.pager.zones.zoned);
    TEST_ASSERT_EQUAL_UINT8(0u, db.pager.hs.record.page_mode);
    TEST_ASSERT_TRUE((db.pager.hs.record.incompat_flags & CDB_FEATURE_PAGE_ZONES) == 0);

    /* Docs still write and round-trip (zone 0), and the file stays uniform. */
    e = insert_doc(a, &d);
    expect_doc(a, e, &d);
    TEST_ASSERT_EQUAL_INT(0, db.pager.zones.zoned);
    TEST_ASSERT_EQUAL_UINT8(0u, db.pager.hs.record.page_mode);

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
    cdb_faultenv_reboot(&fe);
    TEST_ASSERT_EQUAL_INT(CDB_OK, open_db());
    TEST_ASSERT_EQUAL_INT(0, db.pager.zones.zoned); /* reopens uniform */
    TEST_ASSERT_EQUAL_UINT8(0u, db.pager.hs.record.page_mode);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
    cdb_faultenv_reboot(&fe);
}

/* ------------------------------------------------------------ invalid size fail-closed (AC5) */

static void test_db_invalid_size_fail_closed(void)
{
    uint64_t id = 0;
    int found = 1;

    db_fresh();
    TEST_ASSERT_EQUAL_INT(CDB_OK, open_db());

    /* Out-of-range sizes are rejected; no store, no zone. */
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG,
                          cdb_db_create_store_paged(&db, "bad", 3, CDB_MODEL_DOCUMENT, 8u, &id));
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG,
                          cdb_db_create_store_paged(&db, "bad", 3, CDB_MODEL_DOCUMENT, 17u, &id));
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG,
                          cdb_db_create_store_paged(&db, "bad", 3, CDB_MODEL_DOCUMENT, 0u, &id));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_find_store(&db, "bad", 3, &id, &found));
    TEST_ASSERT_FALSE(found); /* no store was created */
    TEST_ASSERT_EQUAL_INT(0, db.pager.zones.zoned); /* file stays uniform */
    TEST_ASSERT_TRUE((db.pager.hs.record.incompat_flags & CDB_FEATURE_PAGE_ZONES) == 0);

    /* A subsequent valid create still works (the rejected ones left no residue). */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_create_store_paged(&db, "ok", 2, CDB_MODEL_DOCUMENT,
                                                            NDEF_LOG2, &id));
    TEST_ASSERT_EQUAL_UINT32(NDEF_LOG2, catalog_page_log2(id));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
    cdb_faultenv_reboot(&fe);
}

/* ------------------------------------------------------------ fault-consistent first zone (AC6) */

/* Sweep a device crash after the Nth mutating I/O of the first non-default-size
 * store create (which establishes the zone table), then reboot (durable state
 * only) and reopen. Invariant on every reopen: either the store AND its zone are
 * durable (the store is found, the file is zoned, and the store's doc round-trips)
 * OR the store is absent (name free) and the file is still uniform -- never a
 * partial zone, never a store pointing at a missing zone. */
#define SWEEP_OPS 160u

static void test_db_fault_consistent_first_zone(void)
{
    bigdoc d = make_bigdoc('F');
    uint64_t op;
    unsigned saw_durable = 0, saw_absent = 0, crashed = 0;

    for (op = 1; op <= SWEEP_OPS; op++) {
        cdb_status ws, rs;
        uint64_t store = 0, id = 0;
        int found = 0;

        env_init();
        db_cfg_init();
        cdb_faultenv_arm(&fe, op, CDB_CRASH_DROP_UNSYNCED, 0, 0);

        ws = open_db();
        if (ws == CDB_OK)
            ws = cdb_db_create_store_paged(&db, "zdoc", 4, CDB_MODEL_DOCUMENT, NDEF_LOG2, &store);
        if (ws != CDB_OK)
            crashed = 1;
        (void)cdb_db_close(&db);

        cdb_faultenv_reboot(&fe);
        rs = open_db();
        TEST_ASSERT_TRUE_MESSAGE(rs == CDB_OK || rs == CDB_E_CORRUPT || rs == CDB_E_NOT_FOUND,
                                 "reopen after crash was neither recovered nor cleanly absent");
        if (rs == CDB_OK) {
            TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_find_store(&db, "zdoc", 4, &id, &found));
            if (found) {
                /* Durable store: its page-size zone must exist and its data must
                 * round-trip (no store pointing at a missing zone). */
                TEST_ASSERT_EQUAL_UINT32(NDEF_LOG2, catalog_page_log2(id));
                TEST_ASSERT_EQUAL_INT(1, db.pager.zones.zoned);
                TEST_ASSERT_TRUE_MESSAGE(zone_of_class(&db.pager, (uint8_t)NDEF_LOG2) > 0,
                                         "durable paged store but its size zone is missing");
                {
                    uint64_t e = insert_doc(id, &d);
                    expect_doc(id, e, &d);
                }
                saw_durable = 1;
            } else {
                /* Absent store: the interrupted create left nothing -- the file is
                 * still uniform and the name is free for a retry. */
                TEST_ASSERT_EQUAL_INT(0, db.pager.zones.zoned);
                TEST_ASSERT_TRUE((db.pager.hs.record.incompat_flags & CDB_FEATURE_PAGE_ZONES) == 0);
                TEST_ASSERT_EQUAL_INT(CDB_OK,
                                      cdb_db_create_store_paged(&db, "zdoc", 4, CDB_MODEL_DOCUMENT,
                                                                NDEF_LOG2, &store));
                saw_absent = 1;
            }
            (void)cdb_db_close(&db);
        }
        cdb_faultenv_reboot(&fe);
    }

    TEST_ASSERT_TRUE_MESSAGE(crashed, "no injected crash ever fired");
    TEST_ASSERT_TRUE_MESSAGE(saw_durable, "sweep never saw a completed first-zone create");
    TEST_ASSERT_TRUE_MESSAGE(saw_absent, "sweep never saw an interrupted first-zone create");
}

int main(void)
{
    UNITY_BEGIN();
    /* pager primitive */
    RUN_TEST(test_pager_default_targets_zone0_uniform);
    RUN_TEST(test_pager_page_in_requested_zone_roundtrips);
    RUN_TEST(test_pager_share_zone_by_size);
    RUN_TEST(test_pager_reselect_after_reopen);
    RUN_TEST(test_pager_target_fail_closed);
    RUN_TEST(test_pager_target_single_writer_guard);
    /* db / doc end-to-end */
    RUN_TEST(test_db_create_paged_records_size);
    RUN_TEST(test_db_doc_page_in_zone_and_roundtrips);
    RUN_TEST(test_db_two_same_size_stores_share_zone);
    RUN_TEST(test_db_default_size_stays_uniform);
    RUN_TEST(test_db_invalid_size_fail_closed);
    RUN_TEST(test_db_fault_consistent_first_zone);
    return UNITY_END();
}

void setUp(void) {}
void tearDown(void) {}
