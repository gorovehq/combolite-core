#define _POSIX_C_SOURCE 200809L
/* M27 CR5f: the overflow subsystem and the columnar row-group spill an enclave
 * store's large values to extra storage -- an overflow chain / extent (large doc
 * bodies, large index values) and column chunks (columnar tables). Before this
 * slice those spilled pages were written with no domain, so the pager left them
 * in the clear, and a small tail/chunk went to the shared domain-0 (plaintext)
 * nibblet. This test is the proof, pairing a known-good path with its adversary:
 *   - overflow (large enclave document body): public round-trip (no regression),
 *     enclave round-trip with the key, at-rest confidentiality (the marker is
 *     absent from the archive -- every chain page and the tail are sealed),
 *     fail-closed read without the key, and a crash sweep of the sealed insert.
 *   - column chunk (columnar enclave table): at-rest confidentiality of a flushed
 *     column value, round-trip with the key, fail-closed without it.
 * Red->green: neutering the chain stamp or the tail nibblet-skip leaks the body;
 * neutering put_chunk's nibblet-skip leaks the column value. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "unity.h"
#include "combolite/cdb_value.h"
#include "cdb_doc.h"
#include "cdb_faultenv.h"
#include "cdb_page.h"
#include "cdb_table.h"

#define FCAP (1024u * 1024u)
#define PAGE_LOG2 10u
#define PAGE (1u << PAGE_LOG2)
#define NODES 24u
#define ORDER CDB_ORDER_LITTLE
#define DOC_MAX 12288u
#define DBUF (DOC_MAX + PAGE)
/* A large body: several pages of overflow chain plus a tail, so the at-rest scan
 * exercises every chain page and the tail fragment. */
#define BODY_FILL 2600u

static uint8_t env_arena[CDB_FAULTENV_MAX_FILES * 3u * FCAP];
static cdb_fault_record env_records[CDB_FAULTENV_MAX_FILES * 8192u];
static cdb_faultenv fe;
static cdb_env env;

static uint8_t arena[NODES * 2u * PAGE + 4u * PAGE];
static cdb_pager_node nodes[NODES];
static cdb_free_extent free_list[4096];
static uint8_t record_buf[DOC_MAX + 2u * PAGE];
static uint8_t cat_work[24u * 1024u];
static cdb_index_entry cat_entries[512];
static uint8_t cat_page[PAGE];
static uint8_t doc_buffers[3u * DBUF + 5u * PAGE];
static uint8_t doc_stage[DOC_MAX + 2u * PAGE];
static uint8_t idx_stage[16u * 1024u];
static uint8_t table_buffers[4u * PAGE];
static uint8_t col_work[4u * 1024u * 1024u];
static cdb_db_config cfg;
static cdb_db db;

/* A 16-byte pattern that tiles the document body: finding one copy in the archive
 * means an overflow page (or the tail) was written unencrypted. */
static const char OVF_NEEDLE[16] = "OVF_ENCL_dead770";
/* A second body whose overflow is small enough (<= page/4) to fit a tail nibblet
 * (room is 936, inline ~867, so ~130 bytes spill): exercises the tail-skip guard. */
static const char OVF_TAIL_NEEDLE[16] = "OVF_TAIL_beef551";
#define BODY_SMALL 990u
/* A distinctive column value: finding it means a flushed column chunk leaked. */
static const char COL_MARKER[] = "COLCHUNK_ENCLAVE_f00d99";

static void init_env(void)
{
    cdb_faultenv_config c;
    c.arena = env_arena;
    c.file_capacity = FCAP;
    c.records = env_records;
    c.records_per_file = 8192;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_faultenv_init(&fe, &c, &env));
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
    cfg.idx_stage = idx_stage;
    cfg.idx_stage_size = sizeof idx_stage;
    cfg.table_buffers = table_buffers;
    cfg.col_work = col_work;
    cfg.col_work_size = sizeof col_work;
    cfg.durability = CDB_DURABILITY_FULL;
    cfg.master_key_uri = "env://CDB_TEST_MK";
    cfg.aead_alg = CDB_AEAD_AES_256_GCM;

    setenv("CDB_TEST_MK",
           "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef", 1);
    setenv("CDB_TEST_ENC",
           "11223344556677889900aabbccddeeff11223344556677889900aabbccddeeff", 1);
}

void tearDown(void) {}

static cdb_header settings(void)
{
    cdb_header h;
    memset(&h, 0, sizeof h);
    h.order = ORDER;
    h.layout_flags = CDB_LAYOUT_ADDR64;
    h.default_page_log2 = (uint8_t)PAGE_LOG2;
    memset(h.db_id, 0x7A, sizeof h.db_id);
    return h;
}

/* A canonical object { field 1: STRING(needle tiled to BODY_FILL bytes) }. The
 * needle bytes land verbatim in the value, so they reach the overflow pages and
 * the archive scan for OVF_NEEDLE proves the spill is sealed. */
static size_t big_body(uint8_t *buf, size_t cap)
{
    static char fill[BODY_FILL];
    cdb_value_writer w;
    size_t i;
    for (i = 0; i < BODY_FILL; i++)
        fill[i] = OVF_NEEDLE[i % sizeof OVF_NEEDLE];
    cdb_value_writer_init(&w, buf, cap, ORDER, CDB_DECIMAL_COMPACT);
    cdb_value_begin_object(&w);
    cdb_value_field(&w, 1);
    cdb_value_write_string(&w, fill, BODY_FILL);
    cdb_value_end_object(&w);
    TEST_ASSERT_EQUAL_INT(CDB_OK, w.error);
    return cdb_value_writer_len(&w);
}

/* A smaller body whose spill fits a single tail nibblet (the whole-value tail
 * path), tiled with OVF_TAIL_NEEDLE: proves the overflow tail nibblet-skip guard. */
static size_t small_body(uint8_t *buf, size_t cap)
{
    static char fill[BODY_SMALL];
    cdb_value_writer w;
    size_t i;
    for (i = 0; i < BODY_SMALL; i++)
        fill[i] = OVF_TAIL_NEEDLE[i % sizeof OVF_TAIL_NEEDLE];
    cdb_value_writer_init(&w, buf, cap, ORDER, CDB_DECIMAL_COMPACT);
    cdb_value_begin_object(&w);
    cdb_value_field(&w, 1);
    cdb_value_write_string(&w, fill, BODY_SMALL);
    cdb_value_end_object(&w);
    TEST_ASSERT_EQUAL_INT(CDB_OK, w.error);
    return cdb_value_writer_len(&w);
}

/* The on-disk archive image, scanned for a plaintext leak. */
static int archive_contains(const char *db_name, const void *needle, size_t nlen)
{
    char path[64];
    cdb_faultdev *arch;
    const uint8_t *p;
    size_t n, i;
    snprintf(path, sizeof path, "%s.cdbarch", db_name);
    arch = cdb_faultenv_device(&fe, path);
    TEST_ASSERT_NOT_NULL(arch);
    p = arch->cfg.current;
    n = (size_t)arch->current_size;
    if (n < nlen)
        return 0;
    for (i = 0; i + nlen <= n; i++)
        if (memcmp(p + i, needle, nlen) == 0)
            return 1;
    return 0;
}

/* ---------------------------------------------------- overflow (document body) */

/* Known-good baseline: a large PUBLIC document body overflows, round-trips, and is
 * (expectedly) in the clear -- the no-regression anchor for the public spill path. */
static void test_ovf_public_roundtrip(void)
{
    cdb_header h = settings();
    uint64_t store = 0u, entry = 0u;
    uint8_t body[BODY_FILL + 64], out[BODY_FILL + 64];
    size_t body_len, blen = 0u, slen = 0u;
    body_len = big_body(body, sizeof body);
    TEST_ASSERT_TRUE(body_len > PAGE); /* guaranteed to overflow */

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open(&db, &env, "ovfpub", &cfg, &h));
    TEST_ASSERT_EQUAL_INT(CDB_OK,
                          cdb_db_create_store(&db, "d", 1, CDB_MODEL_DOCUMENT, &store));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_begin(&db, CDB_DURABILITY_FULL));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_doc_insert(&db, store, "s", 1, body, body_len, &entry));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_commit(&db));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open(&db, &env, "ovfpub", &cfg, &h));
    TEST_ASSERT_EQUAL_INT(CDB_OK,
                          cdb_doc_get(&db, store, entry, 0u, out, sizeof out, &blen, NULL, 0,
                                      &slen, NULL));
    TEST_ASSERT_EQUAL_UINT64((uint64_t)body_len, (uint64_t)blen);
    TEST_ASSERT_EQUAL_MEMORY(body, out, blen);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
}

/* Red->green: a large enclave document body is sealed across every overflow page
 * and its tail, reads back byte-for-byte with the key (known-good), and fails
 * closed without it. Neutering the chain stamp or the tail nibblet-skip leaks
 * OVF_NEEDLE into the archive. */
static void test_ovf_enclave_at_rest(void)
{
    cdb_header h = settings();
    uint64_t enc = 0u, store = 0u, entry = 0u, tail_entry = 0u;
    uint8_t body[BODY_FILL + 64], out[BODY_FILL + 64], sbody[BODY_SMALL + 64];
    size_t body_len, sbody_len, blen = 0u, slen = 0u;
    cdb_status rs;
    body_len = big_body(body, sizeof body);
    sbody_len = small_body(sbody, sizeof sbody);

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open(&db, &env, "ovfenc", &cfg, &h));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_create_enclave(&db, "env://CDB_TEST_ENC", 0u, 0u, &enc));
    TEST_ASSERT_EQUAL_INT(
        CDB_OK, cdb_db_create_store_in_enclave(&db, "secret", 6, CDB_MODEL_DOCUMENT, enc, &store));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_begin(&db, CDB_DURABILITY_FULL));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_doc_insert(&db, store, "s", 1, body, body_len, &entry));
    /* A second doc whose spill is a single tail nibblet, to exercise the tail-skip. */
    TEST_ASSERT_EQUAL_INT(CDB_OK,
                          cdb_doc_insert(&db, store, "t", 1, sbody, sbody_len, &tail_entry));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_commit(&db));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));

    /* At rest: neither the multi-page chain body nor the small nibblet-tail body
     * is in the clear -- every chain page and the tail fragment are sealed. */
    TEST_ASSERT_FALSE_MESSAGE(archive_contains("ovfenc", OVF_NEEDLE, sizeof OVF_NEEDLE),
                              "enclave overflowed document body must not be in the clear at rest");
    TEST_ASSERT_FALSE_MESSAGE(archive_contains("ovfenc", OVF_TAIL_NEEDLE, sizeof OVF_TAIL_NEEDLE),
                              "enclave overflow tail must not be in the clear at rest");

    /* Without the enclave key the spill reads fail closed. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open(&db, &env, "ovfenc", &cfg, &h));
    rs = cdb_doc_get(&db, store, entry, 0u, out, sizeof out, &blen, NULL, 0, &slen, NULL);
    TEST_ASSERT_TRUE_MESSAGE(rs == CDB_E_SECURITY || rs == CDB_E_CORRUPT,
                             "enclave overflow read without the key must fail closed");

    /* With the enclave open, the body decrypts byte-for-byte (known-good). */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open_enclave(&db, enc));
    TEST_ASSERT_EQUAL_INT(CDB_OK,
                          cdb_doc_get(&db, store, entry, 0u, out, sizeof out, &blen, NULL, 0,
                                      &slen, NULL));
    TEST_ASSERT_EQUAL_UINT64((uint64_t)body_len, (uint64_t)blen);
    TEST_ASSERT_EQUAL_MEMORY(body, out, blen);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
}

/* ---------------------------------------------------- column chunk (columnar) */

typedef struct enc_row {
    uint8_t b[256];
    size_t n;
    cdb_value_writer w;
} enc_row;

static uint64_t F_ID, F_NAME;

static void make_enc_coltable(uint64_t enc_id, uint64_t *store)
{
    cdb_table_column cols[2];
    unsigned pk[1];
    cdb_table_def def;
    memset(cols, 0, sizeof cols);
    cols[0].name = "id";
    cols[0].name_len = 2;
    cols[0].type = CDB_TYPE_INT;
    cols[0].not_null = 1;
    cols[1].name = "name";
    cols[1].name_len = 4;
    cols[1].type = CDB_TYPE_STRING;
    pk[0] = 0;
    memset(&def, 0, sizeof def);
    def.columns = cols;
    def.ncolumns = 2;
    def.primary_key = pk;
    def.npk = 1;
    def.layout = CDB_TABLE_LAYOUT_COLUMN;
    def.group_rows = 4u; /* small groups so a handful of rows flush to chunks */
    def.chunk_cap = 4096u;
    TEST_ASSERT_EQUAL_INT(
        CDB_OK, cdb_table_create_in_enclave(&db, "metrics", 7, &def, enc_id, store));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_table_column_id(&db, *store, "id", 2, &F_ID));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_table_column_id(&db, *store, "name", 4, &F_NAME));
}

static void enc_row_build(enc_row *e, int64_t id, const char *name)
{
    cdb_value_writer_init(&e->w, e->b, sizeof e->b, ORDER, CDB_DECIMAL_COMPACT);
    cdb_value_begin_object(&e->w);
    cdb_value_field(&e->w, F_ID);
    cdb_value_write_int(&e->w, id);
    cdb_value_field(&e->w, F_NAME);
    cdb_value_write_string(&e->w, name, strlen(name));
    cdb_value_end_object(&e->w);
    TEST_ASSERT_EQUAL_INT(CDB_OK, e->w.error);
    e->n = cdb_value_writer_len(&e->w);
}

/* Red->green: a columnar enclave table's flushed column chunk is sealed at rest.
 * The marked row's name value, once folded from pending into a column chunk, is
 * absent from the archive; it reads back with the key and fails closed without.
 * Neutering put_chunk's nibblet-skip (or its overflow domain) leaks COL_MARKER. */
static void test_colchunk_enclave_at_rest(void)
{
    cdb_header h = settings();
    uint64_t enc = 0u, store = 0u, e = 0u;
    enc_row row;
    uint8_t out[256];
    size_t out_len = 0u;
    int i;
    cdb_status rs;

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open(&db, &env, "colenc", &cfg, &h));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_create_enclave(&db, "env://CDB_TEST_ENC", 0u, 0u, &enc));
    make_enc_coltable(enc, &store);

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_begin(&db, CDB_DURABILITY_FULL));
    enc_row_build(&row, 1, COL_MARKER);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_table_insert(&db, store, row.b, row.n, &e));
    for (i = 2; i <= 6; i++) { /* > group_rows so the marked group folds to chunks */
        char nm[16];
        snprintf(nm, sizeof nm, "row%d", i);
        enc_row_build(&row, i, nm);
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_table_insert(&db, store, row.b, row.n, &e));
    }
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_commit(&db));
    /* Force pending -> column chunks so the value is spilled, not sealed in pending. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_table_col_fold_pending(&db, store));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));

    /* At rest: the flushed column value is not in the clear. */
    TEST_ASSERT_FALSE_MESSAGE(
        archive_contains("colenc", COL_MARKER, sizeof COL_MARKER - 1u),
        "enclave column chunk value must not be in the clear at rest");

    /* Without the enclave key, reading the chunk-backed row fails closed. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open(&db, &env, "colenc", &cfg, &h));
    rs = cdb_table_get(&db, store, 1u, out, sizeof out, &out_len);
    TEST_ASSERT_TRUE_MESSAGE(rs == CDB_E_SECURITY || rs == CDB_E_CORRUPT,
                             "enclave column read without the key must fail closed");

    /* With the enclave open, the row decrypts and the marker is intact (known-good). */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open_enclave(&db, enc));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_table_get(&db, store, 1u, out, sizeof out, &out_len));
    {
        cdb_value v, fld;
        int found = 0;
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_value_read(out, out_len, ORDER, &v));
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_value_object_get(&v, ORDER, F_NAME, &fld, &found));
        TEST_ASSERT_TRUE(found);
        TEST_ASSERT_EQUAL_STRING_LEN(COL_MARKER, fld.payload, fld.payload_len);
    }
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
}

/* ------------------------------------------------------------ crash sweep */

static uint64_t cs_enc, cs_store;

static void cs_setup(void)
{
    cdb_header hh = settings();
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open(&db, &env, "ovfcrash", &cfg, &hh));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_create_enclave(&db, "env://CDB_TEST_ENC", 0u, 0u, &cs_enc));
    TEST_ASSERT_EQUAL_INT(
        CDB_OK,
        cdb_db_create_store_in_enclave(&db, "secret", 6, CDB_MODEL_DOCUMENT, cs_enc, &cs_store));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
}

static cdb_status cs_work(void)
{
    uint8_t body[BODY_FILL + 64];
    size_t body_len = big_body(body, sizeof body);
    uint64_t entry = 0u;
    cdb_status s;
    if ((s = cdb_db_open(&db, &env, "ovfcrash", &cfg, NULL)) != CDB_OK
        || (s = cdb_db_open_enclave(&db, cs_enc)) != CDB_OK
        || (s = cdb_tx_begin(&db, CDB_DURABILITY_FULL)) != CDB_OK)
        return s;
    if ((s = cdb_doc_insert(&db, cs_store, "s", 1, body, body_len, &entry)) != CDB_OK
        || (s = cdb_tx_commit(&db)) != CDB_OK)
        return s;
    return cdb_db_close(&db);
}

/* After recovery, opening the enclave yields the overflowed body whole or absent --
 * never a partial or corrupt chain. */
static void cs_check(void)
{
    uint8_t body[BODY_FILL + 64], out[BODY_FILL + 64];
    size_t body_len = big_body(body, sizeof body), blen = 0u, slen = 0u;
    cdb_status s;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open(&db, &env, "ovfcrash", &cfg, NULL));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open_enclave(&db, cs_enc));
    s = cdb_doc_get(&db, cs_store, 1u, 0u, out, sizeof out, &blen, NULL, 0, &slen, NULL);
    if (s == CDB_OK) {
        TEST_ASSERT_EQUAL_UINT64((uint64_t)body_len, (uint64_t)blen);
        TEST_ASSERT_EQUAL_MEMORY(body, out, blen);
    } else {
        TEST_ASSERT_TRUE_MESSAGE(s == CDB_E_NOT_FOUND,
                                 "recovered overflow doc must be whole or absent");
    }
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
}

static void test_ovf_enclave_crash_sweep(void)
{
    const cdb_crash_mode modes[4] = { CDB_CRASH_DROP_UNSYNCED, CDB_CRASH_KEEP_PREFIX,
                                      CDB_CRASH_TORN, CDB_CRASH_REORDER };
    const size_t tears[3] = { 0, 30, 300 };
    uint64_t total, op, base;
    unsigned runs = 0;
    int m;

    cs_setup();
    base = fe.clock.ops;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cs_work());
    total = fe.clock.ops - base;
    {
        char msg[64];
        snprintf(msg, sizeof msg, "enclave overflow insert crash points: %u", (unsigned)total);
        TEST_MESSAGE(msg);
    }
    cdb_faultenv_reboot(&fe);
    cs_check();

    for (op = 1; op <= total; op++) {
        for (m = 0; m < 4; m++) {
            size_t t, nt = modes[m] == CDB_CRASH_TORN ? 3 : 1;
            for (t = 0; t < nt; t++) {
                init_env();
                cs_setup();
                cdb_faultenv_arm(&fe, op, modes[m], modes[m] == CDB_CRASH_KEEP_PREFIX ? 1 : 0,
                                 tears[t]);
                (void)cs_work();
                cdb_faultenv_reboot(&fe);
                cs_check();
                runs++;
            }
        }
    }
    TEST_ASSERT_EQUAL_UINT((unsigned)(total * 6u), runs);
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_ovf_public_roundtrip);
    RUN_TEST(test_ovf_enclave_at_rest);
    RUN_TEST(test_colchunk_enclave_at_rest);
    RUN_TEST(test_ovf_enclave_crash_sweep);
    return UNITY_END();
}
