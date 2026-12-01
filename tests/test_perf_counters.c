/* Counter unit tests for the Speed-tenet perf gate (#107 slice 1), AC1-AC3.
 *
 * The source is guarded on CDB_PERF_COUNTERS so it compiles in BOTH builds:
 *  - flag OFF (the default ctest build): a single ignored test keeps the suite
 *    green while proving nothing about counters (they do not exist here). The
 *    definitive "absent when OFF" check is the nm symbol check in
 *    tests/test_perf_gate.sh, which builds the library both ways.
 *  - flag ON (the gate's dedicated build): the real assertions on deterministic
 *    counting and reset for the cdb_key and cdb_pager hot paths.
 */
#include "unity.h"

#ifndef CDB_PERF_COUNTERS

void setUp(void) {}
void tearDown(void) {}

/* AC1 (partial): with the flag OFF the counter accessors are not compiled at all,
 * so there is nothing to run here. The structural proof that the OFF build emits
 * no counter symbols lives in tests/test_perf_gate.sh (nm on the two archives). */
static void test_counters_absent_when_flag_off(void)
{
    TEST_IGNORE_MESSAGE("CDB_PERF_COUNTERS off: counters compiled out (nm check in test_perf_gate.sh)");
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_counters_absent_when_flag_off);
    return UNITY_END();
}

#else /* CDB_PERF_COUNTERS */

#include <string.h>

#include "cdb_faultdev.h"
#include "cdb_index.h"
#include "cdb_key.h"
#include "cdb_pager.h"

#define PAGE_LOG2 9u
#define PAGE (1u << PAGE_LOG2)
#define LIDS 64u
#define NODES 12u /* the pager requires at least 10 usable node slots */
#define DEV_CAP (2u * 1024u * 1024u)

static uint8_t dev_current[DEV_CAP], dev_durable[DEV_CAP], dev_log_data[DEV_CAP];
static cdb_fault_record dev_log[4096];
static cdb_faultdev fdev;
static cdb_storage storage;

static uint8_t pager_arena[NODES * 2u * PAGE + 2u * PAGE];
static cdb_pager_node pager_nodes[NODES];
static cdb_free_extent pager_free_list[2048];
static cdb_pager_config pager_cfg;
static uint8_t read_buf[PAGE];

/* --- index + commit fixtures (#113 slice 2) --- */
#define IDX_NODES 24u
#define IDX_KEYS 96u
#define IDX_KLEN 6u

static uint8_t idev_current[DEV_CAP], idev_durable[DEV_CAP], idev_log_data[DEV_CAP];
static cdb_fault_record idev_log[4096];
static cdb_faultdev ifdev;
static cdb_storage istorage;

static uint8_t iarena[IDX_NODES * 2u * PAGE + 2u * PAGE];
static cdb_pager_node inodes[IDX_NODES];
static cdb_free_extent ifree_list[4096];
static cdb_pager_config icfg;
static uint8_t iwork_bytes[16384];
static cdb_index_entry iwork_entries[512];
static cdb_index_work iwork;
static uint8_t icursor[PAGE];
static uint8_t iscan_key[64], iscan_val[64];
static uint8_t ikey[IDX_KEYS][IDX_KLEN];

static void index_key(unsigned i)
{
    ikey[i][0] = 0xA0u;
    ikey[i][1] = (uint8_t)((i >> 24) & 0xFFu);
    ikey[i][2] = (uint8_t)((i >> 16) & 0xFFu);
    ikey[i][3] = (uint8_t)((i >> 8) & 0xFFu);
    ikey[i][4] = (uint8_t)(i & 0xFFu);
    ikey[i][5] = 0u;
}

/* Builds a fresh index pager and a unique index of IDX_KEYS short keys, committed. */
static cdb_status index_build(cdb_pager *p, cdb_index *ix)
{
    cdb_faultdev_config fc;
    cdb_header h;
    unsigned i;
    cdb_status s;

    memset(&fc, 0, sizeof fc);
    fc.current = idev_current;
    fc.durable = idev_durable;
    fc.capacity = DEV_CAP;
    fc.log = idev_log;
    fc.log_cap = sizeof idev_log / sizeof idev_log[0];
    fc.log_data = idev_log_data;
    fc.log_data_cap = DEV_CAP;
    fc.geometry.program_unit = 1;
    if ((s = cdb_faultdev_init(&ifdev, &fc, &istorage)) != CDB_OK)
        return s;

    memset(&icfg, 0, sizeof icfg);
    icfg.arena = iarena;
    icfg.arena_size = sizeof iarena;
    icfg.nodes = inodes;
    icfg.node_cap = IDX_NODES;
    icfg.free_list = ifree_list;
    icfg.free_cap = sizeof ifree_list / sizeof ifree_list[0];

    memset(&h, 0, sizeof h);
    h.order = CDB_ORDER_LITTLE;
    h.layout_flags = CDB_LAYOUT_ADDR64;
    h.default_page_log2 = (uint8_t)PAGE_LOG2;
    for (i = 0; i < 16; i++)
        h.db_id[i] = (uint8_t)(i * 29);
    if ((s = cdb_pager_create(p, &istorage, &icfg, &h)) != CDB_OK)
        return s;

    iwork.bytes = iwork_bytes;
    iwork.bytes_size = sizeof iwork_bytes;
    iwork.entries = iwork_entries;
    iwork.entries_cap = 512u;
    if ((s = cdb_index_create(ix, p, 1u, CDB_INDEX_FLAG_UNIQUE, &iwork)) != CDB_OK)
        return s;

    for (i = 0; i < IDX_KEYS; i++) {
        uint8_t val[4] = {0, 0, 0, 0};
        index_key(i);
        val[0] = (uint8_t)(i & 0xFFu);
        if ((s = cdb_index_put(ix, ikey[i], IDX_KLEN, val, sizeof val)) != CDB_OK)
            return s;
        if ((i % 32u) == 31u && (s = cdb_pager_commit(p)) != CDB_OK)
            return s;
    }
    return cdb_pager_commit(p);
}

void setUp(void) {}
void tearDown(void) {}

/* AC1 (ON side): in the instrumented build the accessors exist and the hot-path
 * macro compiles to a real increment. The complementary OFF-absence guarantee is
 * structural (the #ifdef) and is checked by the nm step in test_perf_gate.sh. */
static void test_counters_absent_when_flag_off(void)
{
    cdb_key_builder kb;
    uint8_t buf[16];
    cdb_key_perf_reset();
    cdb_key_init(&kb, buf, sizeof buf);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_key_string(&kb, "x", 1));
    /* Instrumentation is live: a single-byte string wrote rank(1)+escaped(1+0+2). */
    TEST_ASSERT_EQUAL_UINT64(4u, cdb_key_perf_read()->key_build_bytes);
}

/* AC2: building a known key then comparing it with itself increments the
 * build-byte and compared-byte counters to exact deterministic values; reset
 * zeroes them. "abc" -> rank(1) + 'a''b''c'(3) + terminator(2) = 6 bytes. */
static void test_cdb_key_counters_count_and_reset(void)
{
    cdb_key_builder kb;
    uint8_t buf[32];
    const cdb_perf_counters *c;

    cdb_key_perf_reset();
    c = cdb_key_perf_read();
    TEST_ASSERT_EQUAL_UINT64(0u, c->key_build_bytes);
    TEST_ASSERT_EQUAL_UINT64(0u, c->key_cmp_bytes);

    cdb_key_init(&kb, buf, sizeof buf);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_key_string(&kb, "abc", 3));
    TEST_ASSERT_EQUAL_UINT(6u, kb.len);
    TEST_ASSERT_EQUAL_UINT64(6u, c->key_build_bytes);
    TEST_ASSERT_EQUAL_UINT64(0u, c->key_cmp_bytes);

    (void)cdb_key_compare(buf, kb.len, buf, kb.len);
    TEST_ASSERT_EQUAL_UINT64(6u, c->key_cmp_bytes);

    cdb_key_perf_reset();
    TEST_ASSERT_EQUAL_UINT64(0u, c->key_build_bytes);
    TEST_ASSERT_EQUAL_UINT64(0u, c->key_cmp_bytes);
}

static cdb_status pager_setup(cdb_pager *p)
{
    cdb_faultdev_config fc;
    cdb_header h;
    cdb_page_header tmpl;
    unsigned i;
    cdb_status s;

    memset(&fc, 0, sizeof fc);
    fc.current = dev_current;
    fc.durable = dev_durable;
    fc.capacity = DEV_CAP;
    fc.log = dev_log;
    fc.log_cap = sizeof dev_log / sizeof dev_log[0];
    fc.log_data = dev_log_data;
    fc.log_data_cap = DEV_CAP;
    fc.geometry.program_unit = 1;
    if ((s = cdb_faultdev_init(&fdev, &fc, &storage)) != CDB_OK)
        return s;

    memset(&pager_cfg, 0, sizeof pager_cfg);
    pager_cfg.arena = pager_arena;
    pager_cfg.arena_size = sizeof pager_arena;
    pager_cfg.nodes = pager_nodes;
    pager_cfg.node_cap = NODES;
    pager_cfg.free_list = pager_free_list;
    pager_cfg.free_cap = sizeof pager_free_list / sizeof pager_free_list[0];

    memset(&h, 0, sizeof h);
    h.order = CDB_ORDER_LITTLE;
    h.layout_flags = CDB_LAYOUT_ADDR64;
    h.default_page_log2 = (uint8_t)PAGE_LOG2;
    for (i = 0; i < 16; i++)
        h.db_id[i] = (uint8_t)(i * 17);
    if ((s = cdb_pager_create(p, &storage, &pager_cfg, &h)) != CDB_OK)
        return s;

    memset(&tmpl, 0, sizeof tmpl);
    tmpl.type = CDB_PAGE_TYPE_DATA_TEST;
    tmpl.store_id = 1;
    for (i = 0; i < LIDS; i++) {
        uint64_t lid;
        uint8_t body[8];
        if ((s = cdb_pager_alloc(p, &lid)) != CDB_OK)
            return s;
        memset(body, (int)(i & 0xFFu), sizeof body);
        if ((s = cdb_pager_write(p, lid, &tmpl, body, sizeof body)) != CDB_OK)
            return s;
    }
    if ((s = cdb_pager_commit(p)) != CDB_OK)
        return s;
    return cdb_pager_open(p, &storage, &pager_cfg);
}

static cdb_status read_all(cdb_pager *p)
{
    unsigned i;
    for (i = 0; i < LIDS; i++) {
        cdb_page_header h;
        cdb_status s = cdb_pager_read(p, (uint64_t)i + 1u, read_buf, &h);
        if (s != CDB_OK)
            return s;
    }
    return CDB_OK;
}

/* AC3: a logical->physical resolve sweep increments the node-load and
 * node-cache-comparison counters to non-zero, reset zeroes them, and a second
 * identical sweep over a freshly re-created store yields the SAME counts --
 * i.e. the resolve oracle is deterministic and reproducible. */
static void test_cdb_pager_resolve_counters(void)
{
    cdb_pager p;
    uint64_t loads1, cmps1, loads2, cmps2;

    TEST_ASSERT_EQUAL_INT(CDB_OK, pager_setup(&p));
    cdb_pager_perf_reset();
    TEST_ASSERT_EQUAL_UINT64(0u, cdb_pager_perf_read()->pager_node_loads);
    TEST_ASSERT_EQUAL_UINT64(0u, cdb_pager_perf_read()->pager_key_cmps);
    TEST_ASSERT_EQUAL_INT(CDB_OK, read_all(&p));
    loads1 = cdb_pager_perf_read()->pager_node_loads;
    cmps1 = cdb_pager_perf_read()->pager_key_cmps;
    TEST_ASSERT_GREATER_THAN_UINT64(0u, loads1);
    TEST_ASSERT_GREATER_THAN_UINT64(0u, cmps1);

    cdb_pager_perf_reset();
    TEST_ASSERT_EQUAL_UINT64(0u, cdb_pager_perf_read()->pager_node_loads);
    TEST_ASSERT_EQUAL_UINT64(0u, cdb_pager_perf_read()->pager_key_cmps);

    /* Reopen (drops the node cache to cold) and resolve the same lids again:
     * the deterministic cold-cache sweep must reproduce the counts exactly --
     * reproducibility is what makes the work-count oracle a valid gate. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_open(&p, &storage, &pager_cfg));
    cdb_pager_perf_reset();
    TEST_ASSERT_EQUAL_INT(CDB_OK, read_all(&p));
    loads2 = cdb_pager_perf_read()->pager_node_loads;
    cmps2 = cdb_pager_perf_read()->pager_key_cmps;
    TEST_ASSERT_EQUAL_UINT64(loads1, loads2);
    TEST_ASSERT_EQUAL_UINT64(cmps1, cmps2);
}

/* AC2 (#113): a cursor range scan (seek + next) increments the index-scan
 * node and comparison counters to non-zero deterministic values; reset zeroes
 * them, and a second identical scan reproduces the counts exactly. */
static void test_cdb_index_scan_counters_count_and_reset(void)
{
    cdb_pager p;
    cdb_index ix;
    cdb_index_cursor cur;
    uint64_t nodes1, cmps1, nodes2, cmps2;
    unsigned n;
    int done = 0;
    size_t kl, vl;

    TEST_ASSERT_EQUAL_INT(CDB_OK, index_build(&p, &ix));

    cdb_index_perf_reset();
    TEST_ASSERT_EQUAL_UINT64(0u, cdb_index_perf_read()->index_scan_nodes);
    TEST_ASSERT_EQUAL_UINT64(0u, cdb_index_perf_read()->index_scan_cmps);

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_index_seek(&cur, &ix, icursor, iscan_key, 0));
    for (n = 0; n < 64u; n++) {
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_index_next(&cur, iscan_key, sizeof iscan_key, &kl,
                                                     iscan_val, sizeof iscan_val, &vl, &done));
        if (done)
            break;
    }
    nodes1 = cdb_index_perf_read()->index_scan_nodes;
    cmps1 = cdb_index_perf_read()->index_scan_cmps;
    TEST_ASSERT_GREATER_THAN_UINT64(0u, nodes1);
    TEST_ASSERT_GREATER_THAN_UINT64(0u, cmps1);

    cdb_index_perf_reset();
    TEST_ASSERT_EQUAL_UINT64(0u, cdb_index_perf_read()->index_scan_nodes);
    TEST_ASSERT_EQUAL_UINT64(0u, cdb_index_perf_read()->index_scan_cmps);

    /* Same scan over the same (committed) tree -> identical counts: the scan
     * oracle is deterministic and reproducible. */
    done = 0;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_index_seek(&cur, &ix, icursor, iscan_key, 0));
    for (n = 0; n < 64u; n++) {
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_index_next(&cur, iscan_key, sizeof iscan_key, &kl,
                                                     iscan_val, sizeof iscan_val, &vl, &done));
        if (done)
            break;
    }
    nodes2 = cdb_index_perf_read()->index_scan_nodes;
    cmps2 = cdb_index_perf_read()->index_scan_cmps;
    TEST_ASSERT_EQUAL_UINT64(nodes1, nodes2);
    TEST_ASSERT_EQUAL_UINT64(cmps1, cmps2);
}

/* AC3 (#113): put/get leave the scan counters at zero -- only the seek+next
 * scan path increments them (the scan-active flag isolates them). */
static void test_index_scan_counters_scan_path_only(void)
{
    cdb_pager p;
    cdb_index ix;
    cdb_index_cursor cur;
    uint8_t val[4] = {7, 0, 0, 0};
    uint8_t out[8];
    size_t vl;
    int found = 0, done = 0;
    size_t kl;

    TEST_ASSERT_EQUAL_INT(CDB_OK, index_build(&p, &ix));
    cdb_index_perf_reset();

    /* A put and a get drive descend()/child_slot_inplace()/lower_bound() too, but
     * the scan-active flag is only raised inside cdb_index_seek -- so neither
     * touches the scan counters. */
    index_key(5);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_index_put(&ix, ikey[5], IDX_KLEN, val, sizeof val));
    TEST_ASSERT_EQUAL_INT(CDB_OK,
                          cdb_index_get(&ix, ikey[5], IDX_KLEN, out, sizeof out, &vl, &found));
    TEST_ASSERT_EQUAL_INT(1, found);
    TEST_ASSERT_EQUAL_UINT64(0u, cdb_index_perf_read()->index_scan_nodes);
    TEST_ASSERT_EQUAL_UINT64(0u, cdb_index_perf_read()->index_scan_cmps);

    /* Now a scan does increment them. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_index_seek(&cur, &ix, icursor, iscan_key, 0));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_index_next(&cur, iscan_key, sizeof iscan_key, &kl, iscan_val,
                                                 sizeof iscan_val, &vl, &done));
    TEST_ASSERT_GREATER_THAN_UINT64(0u, cdb_index_perf_read()->index_scan_nodes);
    TEST_ASSERT_GREATER_THAN_UINT64(0u, cdb_index_perf_read()->index_scan_cmps);
}

/* AC4 (#113): staging dirty pages and committing increments the commit flush +
 * seal counters to non-zero; reset isolates the snapshot, and an identical
 * fresh commit reproduces the counts exactly. */
static void test_cdb_pager_commit_counters(void)
{
    cdb_pager p;
    cdb_index ix;
    cdb_page_header tmpl;
    uint64_t flushes1, seals1, flushes2, seals2;
    unsigned i;

    memset(&tmpl, 0, sizeof tmpl);
    tmpl.type = CDB_PAGE_TYPE_DATA_TEST;
    tmpl.store_id = 1;

    TEST_ASSERT_EQUAL_INT(CDB_OK, index_build(&p, &ix));
    cdb_pager_perf_reset();
    TEST_ASSERT_EQUAL_UINT64(0u, cdb_pager_perf_read()->commit_node_flushes);
    TEST_ASSERT_EQUAL_UINT64(0u, cdb_pager_perf_read()->commit_page_seals);

    for (i = 0; i < 16u; i++) {
        uint64_t lid;
        uint8_t body[16];
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_alloc(&p, &lid));
        memset(body, (int)(i & 0xFFu), sizeof body);
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_write(&p, lid, &tmpl, body, sizeof body));
    }
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_commit(&p));
    flushes1 = cdb_pager_perf_read()->commit_node_flushes;
    seals1 = cdb_pager_perf_read()->commit_page_seals;
    TEST_ASSERT_GREATER_THAN_UINT64(0u, flushes1);
    TEST_ASSERT_GREATER_THAN_UINT64(0u, seals1);

    /* A freshly rebuilt tree + the identical staged writes reproduce the counts. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, index_build(&p, &ix));
    cdb_pager_perf_reset();
    for (i = 0; i < 16u; i++) {
        uint64_t lid;
        uint8_t body[16];
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_alloc(&p, &lid));
        memset(body, (int)(i & 0xFFu), sizeof body);
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_write(&p, lid, &tmpl, body, sizeof body));
    }
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_commit(&p));
    flushes2 = cdb_pager_perf_read()->commit_node_flushes;
    seals2 = cdb_pager_perf_read()->commit_page_seals;
    TEST_ASSERT_EQUAL_UINT64(flushes1, flushes2);
    TEST_ASSERT_EQUAL_UINT64(seals1, seals2);
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_counters_absent_when_flag_off);
    RUN_TEST(test_cdb_key_counters_count_and_reset);
    RUN_TEST(test_cdb_pager_resolve_counters);
    RUN_TEST(test_cdb_index_scan_counters_count_and_reset);
    RUN_TEST(test_index_scan_counters_scan_path_only);
    RUN_TEST(test_cdb_pager_commit_counters);
    return UNITY_END();
}

#endif /* CDB_PERF_COUNTERS */
