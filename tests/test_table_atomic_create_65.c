/* Audit #65: atomic relational table create.
 *
 * Creating a table must be a SINGLE atomic catalog commit: a crash mid-create
 * leaves the archive exactly as before the create began (no store id consumed,
 * no version == 0 remnant, nothing for reclaim to free), and a crash after the
 * one commit leaves a fully usable table (version >= 1). The happy path is
 * unchanged.
 *
 * Red -> green oracle: a deterministic device-crash sweep over cdb_table_create
 * (faultenv). Pre-slice, some crash point lands after create_store_ex's own
 * commit but before the settings/schema commit, leaving a store that reopens
 * with version == 0 -- a droppable remnant whose name is taken. Post-slice the
 * whole create is one commit, so every mid-create crash leaves no store at all
 * (name free, retry succeeds, reclaim frees 0) while a post-commit crash leaves
 * a fully usable table. Spec 4 (catalog) + spec 14 (durability). */
#define _POSIX_C_SOURCE 200809L

#include <stdlib.h>
#include <string.h>

#include "unity.h"
#include "combolite/cdb_value.h"
#include "cdb_db.h"
#include "cdb_faultenv.h"
#include "cdb_table.h"

#define FCAP (1024u * 1024u)
#define PAGE_LOG2 10u
#define PAGE (1u << PAGE_LOG2)
#define NODES 16u
/* The open+create workload takes ~91 mutating I/O operations; sweeping well
 * past that guarantees both an interrupted create (crash before the single
 * commit -> name free) and a completed one (crash after it -> usable table). */
#define SWEEP_OPS 130u

static uint8_t env_arena[CDB_FAULTENV_MAX_FILES * 3u * FCAP];
static cdb_fault_record env_records[CDB_FAULTENV_MAX_FILES * 8192u];
static cdb_faultenv fe;
static cdb_env env;

static uint8_t arena[NODES * 2u * PAGE + 2u * PAGE];
static cdb_pager_node nodes[NODES];
static cdb_free_extent free_list[4096];
static uint8_t record_buf[2u * PAGE];
static uint8_t cat_work[24u * 1024u];
static cdb_index_entry cat_entries[512];
static uint8_t cat_page[PAGE];
static uint8_t doc_buffers[8u * PAGE];
static uint8_t doc_stage[4096];
static uint8_t idx_stage[16u * 1024u];
static uint8_t table_buffers[4u * PAGE];
static cdb_db_config cfg;
static cdb_db db;

void setUp(void) {}
void tearDown(void) {}

static void init_env(void)
{
    cdb_faultenv_config c;
    c.arena = env_arena;
    c.file_capacity = FCAP;
    c.records = env_records;
    c.records_per_file = 8192;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_faultenv_init(&fe, &c, &env));
}

static void cfg_init(void)
{
    memset(&cfg, 0, sizeof cfg);
    cfg.pager.arena = arena;
    cfg.pager.arena_size = sizeof arena;
    cfg.pager.nodes = nodes;
    cfg.pager.node_cap = NODES;
    cfg.pager.free_list = free_list;
    cfg.pager.free_cap = sizeof free_list / sizeof free_list[0];
    cfg.record_buf = record_buf;
    cfg.record_buf_size = sizeof record_buf;
    cfg.catalog_work.bytes = cat_work;
    cfg.catalog_work.bytes_size = sizeof cat_work;
    cfg.catalog_work.entries = cat_entries;
    cfg.catalog_work.entries_cap = 512;
    cfg.catalog_page = cat_page;
    cfg.doc_buffers = doc_buffers;
    cfg.doc_stage = doc_stage;
    cfg.doc_stage_size = sizeof doc_stage;
    cfg.idx_stage = idx_stage;
    cfg.idx_stage_size = sizeof idx_stage;
    cfg.table_buffers = table_buffers;
    cfg.durability = CDB_DURABILITY_FULL;
}

static cdb_status open_db(void)
{
    cdb_header h;
    memset(&h, 0, sizeof h);
    h.order = CDB_ORDER_LITTLE;
    h.layout_flags = CDB_LAYOUT_ADDR64;
    h.default_page_log2 = (uint8_t)PAGE_LOG2;
    memset(h.db_id, 0x40, sizeof h.db_id);
    return cdb_db_open(&db, &env, "t65", &cfg, &h);
}

static void fresh(void)
{
    init_env();
    cfg_init();
}

/* A clean close followed by a reboot: the reboot models the process exiting,
 * which frees the environment-allocated memory the engine held (slot pools). */
static void shutdown_clean(void)
{
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
    cdb_faultenv_reboot(&fe);
}

/* A table "t" (id int PK, score int, k int). */
static cdb_status create_t(uint64_t *store)
{
    unsigned pk = 0;
    cdb_table_column cols[3];
    cdb_table_def def;
    memset(cols, 0, sizeof cols);
    cols[0].name = "id";
    cols[0].name_len = 2;
    cols[0].type = CDB_TYPE_INT;
    cols[1].name = "score";
    cols[1].name_len = 5;
    cols[1].type = CDB_TYPE_INT;
    cols[2].name = "k";
    cols[2].name_len = 1;
    cols[2].type = CDB_TYPE_INT;
    memset(&def, 0, sizeof def);
    def.columns = cols;
    def.ncolumns = 3;
    def.primary_key = &pk;
    def.npk = 1;
    return cdb_table_create(&db, "t", 1, &def, store);
}

static cdb_status insert_t(uint64_t store, int64_t id, int64_t score, int64_t k, uint64_t *entry)
{
    uint8_t b[256];
    uint64_t f_id, f_score, f_k;
    cdb_value_writer w;
    cdb_status s;
    if ((s = cdb_table_column_id(&db, store, "id", 2, &f_id)) != CDB_OK
        || (s = cdb_table_column_id(&db, store, "score", 5, &f_score)) != CDB_OK
        || (s = cdb_table_column_id(&db, store, "k", 1, &f_k)) != CDB_OK)
        return s;
    cdb_value_writer_init(&w, b, sizeof b, CDB_ORDER_LITTLE, CDB_DECIMAL_COMPACT);
    cdb_value_begin_object(&w);
    cdb_value_field(&w, f_id);
    cdb_value_write_int(&w, id);
    cdb_value_field(&w, f_score);
    cdb_value_write_int(&w, score);
    cdb_value_field(&w, f_k);
    cdb_value_write_int(&w, k);
    cdb_value_end_object(&w);
    if (w.error != CDB_OK)
        return w.error;
    return cdb_table_insert(&db, store, b, cdb_value_writer_len(&w), entry);
}

/* A fully-usable table: schema present (version >= 1), three columns, a row
 * inserts and reads back, and the primary key is enforced (a duplicate id is
 * rejected). Row data operations run inside a transaction (spec 9). */
static void assert_usable(uint64_t store)
{
    cdb_table_column_info cinf[8];
    unsigned n = 0;
    uint32_t version = 0, keep = 0;
    uint64_t e = 0, e2 = 0;
    uint8_t out[256];
    size_t rlen = 0;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_table_describe(&db, store, cinf, 8, &n, &version, &keep));
    TEST_ASSERT_EQUAL_UINT(3u, n);
    TEST_ASSERT_TRUE_MESSAGE(version >= 1u, "created table reopened with version == 0 (remnant)");
    /* Insert and commit one row. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_begin(&db, CDB_DURABILITY_FULL));
    TEST_ASSERT_EQUAL_INT(CDB_OK, insert_t(store, 1, 10, 100, &e));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_commit(&db));
    /* It reads back, and the primary key is enforced: a second committed row
     * with id = 1 is rejected as a duplicate. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_begin(&db, CDB_DURABILITY_FULL));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_table_get(&db, store, e, out, sizeof out, &rlen));
    TEST_ASSERT_TRUE(rlen > 0);
    TEST_ASSERT_EQUAL_INT(CDB_E_EXISTS, insert_t(store, 1, 20, 200, &e2));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_commit(&db));
}

/* AC6: a normal (no crash) create yields a fully usable table. */
static void test_happy_path_usable(void)
{
    uint64_t store = 0;
    fresh();
    TEST_ASSERT_EQUAL_INT(CDB_OK, open_db());
    TEST_ASSERT_EQUAL_INT(CDB_OK, create_t(&store));
    assert_usable(store);
    shutdown_clean();
}

/* AC1: one logical create is exactly one on-disk commit. Measured as the
 * committed-sequence delta being independent of column count -- pre-slice each
 * column's field_id committed on its own, so an 8-column create advanced the
 * sequence further than a 2-column one; post-slice both are a single commit, so
 * the deltas are equal. Two fresh databases keep the open/reconcile/rotate
 * overhead identical, isolating the difference to the column count. */
static uint64_t create_cols_delta(unsigned ncols)
{
    uint64_t store = 0, before, after;
    unsigned i, pk = 0;
    cdb_table_column cols[8];
    char names[8][4];
    cdb_table_def def;
    memset(cols, 0, sizeof cols);
    for (i = 0; i < ncols; i++) {
        names[i][0] = 'c';
        names[i][1] = (char)('0' + (int)i);
        names[i][2] = '\0';
        cols[i].name = names[i];
        cols[i].name_len = 2;
        cols[i].type = CDB_TYPE_INT;
    }
    memset(&def, 0, sizeof def);
    def.columns = cols;
    def.ncolumns = ncols;
    def.primary_key = &pk; /* the same single-column PK for both sizes */
    def.npk = 1;
    fresh();
    TEST_ASSERT_EQUAL_INT(CDB_OK, open_db());
    before = db.pager.hs.record.committed_seq;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_table_create(&db, "t", 1, &def, &store));
    after = db.pager.hs.record.committed_seq;
    shutdown_clean();
    TEST_ASSERT_TRUE(after >= before);
    return after - before;
}

static void test_create_single_commit_point(void)
{
    uint64_t d2 = create_cols_delta(2);
    uint64_t d8 = create_cols_delta(8);
    /* One commit regardless of column count. Pre-slice d8 > d2. */
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(d2, d8,
                                     "table create commit count depends on column count (not atomic)");
}

/* AC2/AC3/AC4/AC5: deterministic crash sweep. For each op, arm a device crash
 * after the Nth mutating I/O of a fresh create workload, then reboot (durable
 * state only) and reopen. Invariant on every reopen: either the table is fully
 * usable (the one commit landed) or the name is completely free (the create was
 * interrupted before its single commit) -- never a version == 0 remnant -- and
 * reclaim frees 0 pages. */
static void test_crash_mid_create_atomic(void)
{
    uint64_t op;
    unsigned saw_usable = 0, saw_absent = 0, crashed = 0;

    for (op = 1; op <= SWEEP_OPS; op++) {
        cdb_status ws, rs;
        uint64_t id = 0;
        int found = 0;
        uint64_t pages_freed = 999, nibs = 999;

        init_env();
        cfg_init();
        cdb_faultenv_arm(&fe, op, CDB_CRASH_DROP_UNSYNCED, 0, 0);

        ws = open_db();
        if (ws == CDB_OK) {
            uint64_t store = 0;
            ws = create_t(&store);
        }
        if (ws != CDB_OK)
            crashed = 1;
        cdb_db_close(&db);

        cdb_faultenv_reboot(&fe);
        rs = open_db();
        TEST_ASSERT_TRUE_MESSAGE(rs == CDB_OK || rs == CDB_E_NOT_FOUND,
                                 "reopen after crash neither recovered nor cleanly absent");
        if (rs == CDB_OK) {
            TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_find_store(&db, "t", 1, &id, &found));
            if (found) {
                /* A committed table must be fully usable -- never a version == 0
                 * remnant. (Pre-slice this is where a mid-create crash fails.) */
                assert_usable(id);
                saw_usable = 1;
            } else {
                /* Name free: the interrupted create must be retryable, and there
                 * must be no orphan pages for reclaim to sweep. */
                uint64_t store = 0;
                TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_reclaim(&db, &pages_freed, &nibs));
                TEST_ASSERT_EQUAL_UINT64_MESSAGE(0u, pages_freed,
                                                 "crash-interrupted create left orphan pages");
                TEST_ASSERT_EQUAL_INT_MESSAGE(CDB_OK, create_t(&store),
                                              "name not free after crash-interrupted create");
                assert_usable(store);
                saw_absent = 1;
            }
            cdb_db_close(&db);
        }
        /* process exit each iteration: frees env-allocated memory */
        cdb_faultenv_reboot(&fe);
    }

    TEST_ASSERT_TRUE_MESSAGE(crashed, "no injected crash ever fired");
    TEST_ASSERT_TRUE_MESSAGE(saw_usable,
                             "sweep never saw a post-commit create (window not covered)");
    TEST_ASSERT_TRUE_MESSAGE(saw_absent,
                             "sweep never saw an interrupted create (window not covered)");
}

/* AC8: a non-table catalog caller still commits per op (batching does not leak
 * out of the table-create path). After a table create, a document-store create
 * is durable across a clean reopen. */
static void test_non_table_caller_commit_unchanged(void)
{
    uint64_t store = 0, doc = 0, id = 0;
    int found = 0;
    fresh();
    TEST_ASSERT_EQUAL_INT(CDB_OK, open_db());
    TEST_ASSERT_EQUAL_INT(CDB_OK, create_t(&store));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_create_store(&db, "notes", 5, CDB_MODEL_DOCUMENT, &doc));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));

    cdb_faultenv_reboot(&fe);
    TEST_ASSERT_EQUAL_INT(CDB_OK, open_db());
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_find_store(&db, "notes", 5, &id, &found));
    TEST_ASSERT_TRUE_MESSAGE(found, "non-table store create was not durable (commit deferred?)");
    shutdown_clean();
}

/* AC9: the version == 0 guard is retained. A bare relational store (created
 * without a schema) reads back version == 0 and catalog ops over it still fail
 * closed with CDB_E_STATE. */
static void test_version0_guard_retained(void)
{
    uint64_t bare = 0, field = 7;
    uint32_t ix = 0;
    fresh();
    TEST_ASSERT_EQUAL_INT(CDB_OK, open_db());
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_create_store(&db, "bare", 4, CDB_MODEL_RELATIONAL, &bare));
    /* No schema was ever added: the store is version == 0. A table op through
     * the change() path must reject it. */
    TEST_ASSERT_EQUAL_INT(CDB_E_STATE, cdb_table_create_index(&db, bare, &field, 1, 1, &ix));
    shutdown_clean();
}

/* AC11: the on-disk catalog record format is unchanged -- a committed table
 * round-trips across a clean close/reopen (rows and schema read back). */
static void test_catalog_format_roundtrip(void)
{
    uint64_t store = 0, id = 0, e = 0;
    int found = 0;
    uint8_t out[256];
    size_t rlen = 0;
    cdb_table_column_info cinf[8];
    unsigned n = 0;
    uint32_t version = 0, keep = 0;

    fresh();
    TEST_ASSERT_EQUAL_INT(CDB_OK, open_db());
    TEST_ASSERT_EQUAL_INT(CDB_OK, create_t(&store));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_begin(&db, CDB_DURABILITY_FULL));
    TEST_ASSERT_EQUAL_INT(CDB_OK, insert_t(store, 42, 7, 9, &e));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_commit(&db));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));

    cdb_faultenv_reboot(&fe);
    TEST_ASSERT_EQUAL_INT(CDB_OK, open_db());
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_find_store(&db, "t", 1, &id, &found));
    TEST_ASSERT_TRUE(found);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_table_describe(&db, id, cinf, 8, &n, &version, &keep));
    TEST_ASSERT_EQUAL_UINT(3u, n);
    TEST_ASSERT_TRUE(version >= 1u);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_begin(&db, CDB_DURABILITY_FULL));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_table_get(&db, id, e, out, sizeof out, &rlen));
    TEST_ASSERT_TRUE(rlen > 0);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_commit(&db));
    shutdown_clean();
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_happy_path_usable);
    RUN_TEST(test_create_single_commit_point);
    RUN_TEST(test_crash_mid_create_atomic);
    RUN_TEST(test_non_table_caller_commit_unchanged);
    RUN_TEST(test_version0_guard_retained);
    RUN_TEST(test_catalog_format_roundtrip);
    return UNITY_END();
}
