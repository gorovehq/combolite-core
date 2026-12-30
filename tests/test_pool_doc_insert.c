/* #188 / ADR-0042: typed document insert `INSERT INTO POOL <store> { name:
 * value, ... }` and the positional-parameter binding fix (CDB_BC_LOAD_PARAM).
 *
 * Regression coverage (each would fail against the pre-fix engine):
 *  - a POOL document literal stores NAMED fields that project back by name
 *    (before: the POOL form did not compile and the bare form stored an
 *    unnamed, unprojectable field);
 *  - a positional $N parameter binds into a mutation value (before: it mapped
 *    to a fresh register the param pre-load never reached, silently NULL);
 *  - a body larger than the proc VM's fixed object buffer (PROC_BODY_BUF) grows
 *    into query working memory and round-trips byte-exact;
 *  - an empty literal {} and a duplicate field name are rejected fail-closed.
 *
 * Harness mirrors test_bigdoc.c (doc_max > one page, so overflow + the growable
 * object buffer are exercised) driven through the CMBQL compiler + proc VM.
 */
#define _POSIX_C_SOURCE 200809L

#include "unity.h"
#include "cdb_catalog.h"
#include "cdb_compiler.h"
#include "cdb_db.h"
#include "cdb_doc.h"
#include "cdb_faultenv.h"
#include "cdb_proc.h"
#include "combolite/cdb_value.h"

#include <stdint.h>
#include <string.h>

#define FCAP (2048u * 1024u)
#define PAGE_LOG2 10u
#define PAGE (1u << PAGE_LOG2)
#define NODES 16u
#define DOC_MAX 12288u
#define DBUF (DOC_MAX + PAGE)

static uint8_t env_arena[CDB_FAULTENV_MAX_FILES * 3u * FCAP];
static cdb_fault_record env_records[CDB_FAULTENV_MAX_FILES * 8192u];
static cdb_faultenv fe;
static cdb_env env;

static uint8_t arena[NODES * 2u * PAGE + 2u * PAGE];
static cdb_pager_node nodes[NODES];
static cdb_free_extent free_list[4096];
static uint8_t record_buf[DOC_MAX + 2u * PAGE];
static uint8_t cat_work[24u * 1024u];
static cdb_index_entry cat_entries[512];
static uint8_t cat_page[PAGE];
static uint8_t doc_buffers[3u * DBUF + 5u * PAGE];
static uint8_t doc_stage[64u * 1024u];
static cdb_db_config cfg;
static cdb_db db;

static uint8_t body_out[DOC_MAX + 256u];

static void init_env(void)
{
    cdb_faultenv_config c;
    c.arena = env_arena;
    c.file_capacity = FCAP;
    c.records = env_records;
    c.records_per_file = 8192;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_faultenv_init(&fe, &c, &env));
}

static cdb_status open_db(void)
{
    cdb_header h;
    memset(&h, 0, sizeof h);
    h.order = CDB_ORDER_LITTLE;
    h.layout_flags = CDB_LAYOUT_ADDR64;
    h.default_page_log2 = (uint8_t)PAGE_LOG2;
    memset(h.db_id, 0x6E, sizeof h.db_id);
    return cdb_db_open(&db, &env, "pool", &cfg, &h);
}

void setUp(void)
{
    init_env();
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
    cfg.doc_max = DOC_MAX;
    cfg.doc_stage = doc_stage;
    cfg.doc_stage_size = sizeof doc_stage;
    cfg.durability = CDB_DURABILITY_FULL;
    TEST_ASSERT_EQUAL_INT(CDB_OK, open_db());
}

void tearDown(void)
{
    cdb_db_close(&db);
}

/* Compile + run a CMBQL statement with optional bound params. */
static cdb_status run(const char *script, const cdb_value *params, uint8_t n_params,
                      cdb_value *out_val)
{
    uint8_t bc[8192];
    size_t bc_len = 0;
    cdb_compile_error err;
    cdb_proc_vm vm;
    cdb_status s;

    memset(&err, 0, sizeof(err));
    s = cdb_compile_proc(script, strlen(script), &db.catalog, bc, sizeof bc, &bc_len, &err);
    if (s != CDB_OK)
        return s;
    cdb_proc_vm_init(&vm, &db, CDB_ORDER_LITTLE, params, n_params, 2000000);
    return cdb_proc_exec(&vm, bc, bc_len, out_val);
}

static uint64_t make_pool(const char *name)
{
    uint64_t id = 0;
    TEST_ASSERT_EQUAL_INT(CDB_OK,
                          cdb_db_create_store(&db, name, strlen(name), CDB_MODEL_DOCUMENT, &id));
    return id;
}

/* Build a string parameter value backed by caller memory (encode then read, so
 * the cdb_value carries type + payload like a materialized register). */
static cdb_value str_param(uint8_t *buf, size_t cap, const char *s, size_t len)
{
    cdb_value_writer w;
    cdb_value v;
    cdb_value_writer_init(&w, buf, cap, CDB_ORDER_LITTLE, CDB_DECIMAL_COMPACT);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_value_write_string(&w, s, len));
    TEST_ASSERT_EQUAL_INT(CDB_OK,
                          cdb_value_read(buf, cdb_value_writer_len(&w), CDB_ORDER_LITTLE, &v));
    return v;
}

static cdb_value int_param(uint8_t *buf, size_t cap, int64_t n)
{
    cdb_value_writer w;
    cdb_value v;
    cdb_value_writer_init(&w, buf, cap, CDB_ORDER_LITTLE, CDB_DECIMAL_COMPACT);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_value_write_int(&w, n));
    TEST_ASSERT_EQUAL_INT(CDB_OK,
                          cdb_value_read(buf, cdb_value_writer_len(&w), CDB_ORDER_LITTLE, &v));
    return v;
}

/* Read a stored document's field by NAME: resolve name -> field-id via the
 * pool dictionary (lookup only, no phantom registration), fetch the body, and
 * project the field out of the object. */
static cdb_status read_field(uint64_t store, uint64_t entry, const char *name, cdb_value *out,
                             int *found)
{
    uint64_t fid = 0;
    int name_found = 0;
    size_t blen = 0;
    cdb_value obj;
    cdb_status s;

    *found = 0;
    s = cdb_catalog_field_lookup(&db.catalog, store, name, strlen(name), &fid, &name_found);
    if (s != CDB_OK)
        return s;
    if (!name_found)
        return CDB_OK; /* name never registered -> field not projectable */
    s = cdb_doc_get(&db, store, entry, 0, body_out, sizeof body_out, &blen, NULL, 0, NULL, NULL);
    if (s != CDB_OK)
        return s;
    s = cdb_value_read(body_out, blen, CDB_ORDER_LITTLE, &obj);
    if (s != CDB_OK)
        return s;
    return cdb_value_object_get(&obj, CDB_ORDER_LITTLE, fid, out, found);
}

/* A POOL literal with scalar/string literals stores fields projectable by name. */
static void test_pool_insert_projectable_literals(void)
{
    uint64_t store = make_pool("bodies");
    cdb_value ret, md, num;
    int found = 0;

    TEST_ASSERT_EQUAL_INT(
        CDB_OK, run("INSERT INTO POOL \"bodies\" { markdown: 'hello world', number: 42 };", NULL,
                    0, &ret));

    TEST_ASSERT_EQUAL_INT(CDB_OK, read_field(store, 1, "markdown", &md, &found));
    TEST_ASSERT_TRUE_MESSAGE(found, "field 'markdown' not projectable");
    TEST_ASSERT_EQUAL_INT(CDB_TYPE_STRING, md.type);
    TEST_ASSERT_EQUAL_size_t(11u, md.payload_len);
    TEST_ASSERT_EQUAL_INT(0, memcmp(md.payload, "hello world", 11));

    TEST_ASSERT_EQUAL_INT(CDB_OK, read_field(store, 1, "number", &num, &found));
    TEST_ASSERT_TRUE(found);
    TEST_ASSERT_EQUAL_INT(CDB_TYPE_INT, num.type);
    TEST_ASSERT_EQUAL_INT64(42, num.as.i64);
}

/* A positional $N parameter binds into a POOL value (LOAD_PARAM). Pre-fix this
 * stored NULL. */
static void test_pool_param_binding(void)
{
    uint64_t store = make_pool("p");
    uint8_t pbuf[64];
    cdb_value params[1];
    cdb_value ret, k;
    int found = 0;

    params[0] = str_param(pbuf, sizeof pbuf, "bound text", 10);
    TEST_ASSERT_EQUAL_INT(CDB_OK, run("INSERT INTO POOL \"p\" { k: $0 };", params, 1, &ret));

    TEST_ASSERT_EQUAL_INT(CDB_OK, read_field(store, 1, "k", &k, &found));
    TEST_ASSERT_TRUE_MESSAGE(found, "param field 'k' not projectable");
    TEST_ASSERT_EQUAL_INT(CDB_TYPE_STRING, k.type);
    TEST_ASSERT_EQUAL_size_t(10u, k.payload_len);
    TEST_ASSERT_EQUAL_INT(0, memcmp(k.payload, "bound text", 10));
}

/* Params in declared order map to the right fields. */
static void test_pool_multi_param_order(void)
{
    uint64_t store = make_pool("m");
    uint8_t b0[64], b1[8];
    cdb_value params[2];
    cdb_value ret, title, n;
    int found = 0;

    params[0] = str_param(b0, sizeof b0, "ADR-0001", 8);
    params[1] = int_param(b1, sizeof b1, 7);
    TEST_ASSERT_EQUAL_INT(
        CDB_OK, run("INSERT INTO POOL \"m\" { title: $0, number: $1 };", params, 2, &ret));

    TEST_ASSERT_EQUAL_INT(CDB_OK, read_field(store, 1, "title", &title, &found));
    TEST_ASSERT_TRUE(found);
    TEST_ASSERT_EQUAL_INT(0, memcmp(title.payload, "ADR-0001", 8));
    TEST_ASSERT_EQUAL_INT(CDB_OK, read_field(store, 1, "number", &n, &found));
    TEST_ASSERT_TRUE(found);
    TEST_ASSERT_EQUAL_INT64(7, n.as.i64);
}

/* A body larger than PROC_BODY_BUF (8 KiB) grows into query memory and
 * round-trips byte-exact. */
static void test_pool_large_body(void)
{
    static uint8_t big[11000];
    static uint8_t pbuf[11200];
    uint64_t store = make_pool("big");
    cdb_value params[1];
    cdb_value ret, b;
    int found = 0;
    size_t i;

    for (i = 0; i < sizeof big; i++)
        big[i] = (uint8_t)('A' + (i % 26u));
    params[0] = str_param(pbuf, sizeof pbuf, (const char *)big, sizeof big);
    TEST_ASSERT_EQUAL_INT(CDB_OK, run("INSERT INTO POOL \"big\" { body: $0 };", params, 1, &ret));

    TEST_ASSERT_EQUAL_INT(CDB_OK, read_field(store, 1, "body", &b, &found));
    TEST_ASSERT_TRUE_MESSAGE(found, "large body not projectable");
    TEST_ASSERT_EQUAL_INT(CDB_TYPE_STRING, b.type);
    TEST_ASSERT_EQUAL_size_t(sizeof big, b.payload_len);
    TEST_ASSERT_EQUAL_INT(0, memcmp(b.payload, big, sizeof big));
}

/* Empty literal {} is rejected fail-closed (a document needs >=1 field). */
static void test_pool_empty_rejected(void)
{
    cdb_value ret;
    make_pool("e");
    TEST_ASSERT_NOT_EQUAL(CDB_OK, run("INSERT INTO POOL \"e\" {};", NULL, 0, &ret));
}

/* A duplicate field name is rejected fail-closed. */
static void test_pool_duplicate_field_rejected(void)
{
    uint8_t b0[8], b1[8];
    cdb_value params[2];
    cdb_value ret;
    make_pool("d");
    params[0] = str_param(b0, sizeof b0, "x", 1);
    params[1] = str_param(b1, sizeof b1, "y", 1);
    TEST_ASSERT_NOT_EQUAL(CDB_OK,
                          run("INSERT INTO POOL \"d\" { a: $0, a: $1 };", params, 2, &ret));
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_pool_insert_projectable_literals);
    RUN_TEST(test_pool_param_binding);
    RUN_TEST(test_pool_multi_param_order);
    RUN_TEST(test_pool_large_body);
    RUN_TEST(test_pool_empty_rejected);
    RUN_TEST(test_pool_duplicate_field_rejected);
    return UNITY_END();
}
