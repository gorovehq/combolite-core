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

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_counters_absent_when_flag_off);
    RUN_TEST(test_cdb_key_counters_count_and_reset);
    RUN_TEST(test_cdb_pager_resolve_counters);
    return UNITY_END();
}

#endif /* CDB_PERF_COUNTERS */
