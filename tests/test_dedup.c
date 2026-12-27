/* Deduplication index, "$dedup" links, telemetry and sweep (ADR-0041). */
#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "unity.h"
#include "cdb_catroot.h"
#include "cdb_db.h"
#include "cdb_dedup.h"
#include "cdb_doc.h"
#include "cdb_faultenv.h"
#include "cdb_index.h"
#include "cdb_link.h"
#include "cdb_page.h"
#include "combolite/cdb_blob.h"
#include "combolite/cdb_crypto.h"
#include "combolite/cdb_value.h"

#define FCAP (768u * 1024u)
#define PAGE_LOG2 10u
#define PAGE (1u << PAGE_LOG2)
#define NODES 32u

static uint8_t env_arena[CDB_FAULTENV_MAX_FILES * 3u * FCAP];
static cdb_fault_record env_records[CDB_FAULTENV_MAX_FILES * 8192u];
static cdb_faultenv fe;
static cdb_env env;

static uint8_t arena[NODES * 2u * PAGE + 2u * PAGE];
static cdb_pager_node nodes[NODES];
static cdb_free_extent free_list[8192];
static uint8_t record_buf[2048];
static uint8_t cat_work[24u * 1024u];
static cdb_index_entry cat_entries[512];
static uint8_t cat_page[PAGE];
static uint8_t doc_buffers[8u * PAGE];
static cdb_db_config cfg;
static cdb_db db;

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
    cfg.durability = CDB_DURABILITY_FULL;
}

void tearDown(void)
{
    (void)cdb_db_close(&db);
}

static cdb_status open_db(void)
{
    cdb_header h;
    memset(&h, 0, sizeof h);
    h.order = CDB_ORDER_LITTLE;
    h.layout_flags = CDB_LAYOUT_ADDR64;
    h.default_page_log2 = (uint8_t)PAGE_LOG2;
    memset(h.db_id, 0x5D, sizeof h.db_id);
    return cdb_db_open(&db, &env, "test_dedup_db", &cfg, &h);
}

static void test_dedup_hash_computation(void)
{
    const char text1[] = "Hello deduplication engine";
    const char text2[] = "Hello deduplication engine";
    const char text3[] = "Different text";
    uint8_t h1[CDB_DEDUP_KEY_LEN];
    uint8_t h2[CDB_DEDUP_KEY_LEN];
    uint8_t h3[CDB_DEDUP_KEY_LEN];

    TEST_ASSERT_EQUAL_INT(CDB_OK, open_db());

    /* Public domain SHA-256 */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_dedup_compute_hash(&db, 0, text1, strlen(text1), h1));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_dedup_compute_hash(&db, 0, text2, strlen(text2), h2));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_dedup_compute_hash(&db, 0, text3, strlen(text3), h3));

    /* Identical content produces identical digests */
    TEST_ASSERT_EQUAL_UINT8_ARRAY(h1, h2, CDB_DEDUP_KEY_LEN);
    /* Distinct content produces distinct digests */
    TEST_ASSERT_FALSE(memcmp(h1, h3, CDB_DEDUP_KEY_LEN) == 0);
}

static void test_dedup_lookup_empty(void)
{
    uint8_t dummy_hash[CDB_DEDUP_KEY_LEN];
    cdb_dedup_target target;
    int found = 0;

    TEST_ASSERT_EQUAL_INT(CDB_OK, open_db());

    memset(dummy_hash, 0x42, sizeof dummy_hash);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_dedup_lookup(&db, dummy_hash, &target, &found));
    TEST_ASSERT_EQUAL_INT(0, found);
}

static void test_dedup_register_and_lookup(void)
{
    const char sample[] = "Canonical passage chunk bytes";
    uint8_t hash[CDB_DEDUP_KEY_LEN];
    cdb_dedup_target in_target;
    cdb_dedup_target out_target;
    int found = 0;

    TEST_ASSERT_EQUAL_INT(CDB_OK, open_db());

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_dedup_compute_hash(&db, 0, sample, strlen(sample), hash));

    in_target.store_id = 42;
    in_target.entry_id = 1001;
    in_target.raw_bytes = strlen(sample);

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_dedup_register(&db, hash, &in_target));

    /* Verify lookup finds the registered canonical entry */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_dedup_lookup(&db, hash, &out_target, &found));
    TEST_ASSERT_EQUAL_INT(1, found);
    TEST_ASSERT_EQUAL_UINT64(42, out_target.store_id);
    TEST_ASSERT_EQUAL_UINT64(1001, out_target.entry_id);
    TEST_ASSERT_EQUAL_UINT64(strlen(sample), out_target.raw_bytes);
}

static void test_dedup_root_persists_across_reopen(void)
{
    const char sample[] = "Persisted canonical content across closes";
    uint8_t hash[CDB_DEDUP_KEY_LEN];
    cdb_dedup_target in_target;
    cdb_dedup_target out_target;
    int found = 0;

    TEST_ASSERT_EQUAL_INT(CDB_OK, open_db());

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_dedup_compute_hash(&db, 0, sample, strlen(sample), hash));
    in_target.store_id = 7;
    in_target.entry_id = 55;
    in_target.raw_bytes = 1024;

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_dedup_register(&db, hash, &in_target));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_reconcile(&db));

    /* Close and reopen */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open(&db, &env, "test_dedup_db", &cfg, NULL));

    /* Check lookup on reopened database */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_dedup_lookup(&db, hash, &out_target, &found));
    TEST_ASSERT_EQUAL_INT(1, found);
    TEST_ASSERT_EQUAL_UINT64(7, out_target.store_id);
    TEST_ASSERT_EQUAL_UINT64(55, out_target.entry_id);
    TEST_ASSERT_EQUAL_UINT64(1024, out_target.raw_bytes);
}

static void test_dedup_telemetry_event_log_and_query(void)
{
    cdb_dedup_event ev1, ev2, query_out[4];
    size_t count = 0;

    TEST_ASSERT_EQUAL_INT(CDB_OK, open_db());

    memset(&ev1, 0, sizeof ev1);
    ev1.ts = 1000000;
    ev1.seq = 1;
    memset(ev1.hash, 0xAA, CDB_DEDUP_KEY_LEN);
    ev1.raw_bytes = 4096;
    ev1.bytes_saved = 4000;
    ev1.source_store = 10;
    ev1.source_entry = 101;
    ev1.target_entry = 50;

    memset(&ev2, 0, sizeof ev2);
    ev2.ts = 2000000;
    ev2.seq = 2;
    memset(ev2.hash, 0xBB, CDB_DEDUP_KEY_LEN);
    ev2.raw_bytes = 8192;
    ev2.bytes_saved = 8000;
    ev2.source_store = 10;
    ev2.source_entry = 102;
    ev2.target_entry = 50;

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_dedup_log_event(&db, &ev1));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_dedup_log_event(&db, &ev2));

    /* Query range [500000, 1500000) -> should get ev1 only */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_dedup_query_events(&db, 500000, 1500000, query_out, 4, &count));
    TEST_ASSERT_EQUAL_INT(1, (int)count);
    TEST_ASSERT_EQUAL_INT64(1000000, query_out[0].ts);
    TEST_ASSERT_EQUAL_UINT64(4096, query_out[0].raw_bytes);
    TEST_ASSERT_EQUAL_UINT64(4000, query_out[0].bytes_saved);
    TEST_ASSERT_EQUAL_UINT64(101, query_out[0].source_entry);
    TEST_ASSERT_EQUAL_UINT64(50, query_out[0].target_entry);

    /* Query range [500000, 3000000) -> should get both ev1 and ev2 */
    count = 0;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_dedup_query_events(&db, 500000, 3000000, query_out, 4, &count));
    TEST_ASSERT_EQUAL_INT(2, (int)count);
    TEST_ASSERT_EQUAL_INT64(1000000, query_out[0].ts);
    TEST_ASSERT_EQUAL_INT64(2000000, query_out[1].ts);
    TEST_ASSERT_EQUAL_UINT64(8192, query_out[1].raw_bytes);
    TEST_ASSERT_EQUAL_UINT64(8000, query_out[1].bytes_saved);
    TEST_ASSERT_EQUAL_UINT64(102, query_out[1].source_entry);
}

static void test_dedup_link_and_sweep(void)
{
    uint64_t pool_id = 0;
    uint64_t doc_orig = 0;
    uint64_t doc_ref = 0;
    uint8_t hash[CDB_DEDUP_KEY_LEN];
    cdb_dedup_target target;
    uint64_t reclaimed = 0;
    const char content[] = "Shared passage text between two books";
    uint8_t doc_body[64];
    cdb_value_writer w;

    TEST_ASSERT_EQUAL_INT(CDB_OK, open_db());
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_dedup_init(&db));

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_create_store(&db, "books", 5, CDB_MODEL_DOCUMENT, &pool_id));

    cdb_value_writer_init(&w, doc_body, sizeof doc_body, CDB_ORDER_LITTLE, CDB_DECIMAL_COMPACT);
    cdb_value_begin_object(&w);
    cdb_value_field(&w, 1);
    cdb_value_write_string(&w, content, strlen(content));
    cdb_value_end_object(&w);

    /* Insert canonical doc and referencing doc in a transaction */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_begin(&db, CDB_DURABILITY_FULL));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_doc_insert(&db, pool_id, NULL, 0, doc_body, cdb_value_writer_len(&w), &doc_orig));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_doc_insert(&db, pool_id, NULL, 0, doc_body, cdb_value_writer_len(&w), &doc_ref));

    /* Register canonical target */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_dedup_compute_hash(&db, 0, content, strlen(content), hash));
    target.store_id = pool_id;
    target.entry_id = doc_orig;
    target.raw_bytes = strlen(content);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_dedup_register(&db, hash, &target));

    /* Link referencing doc to canonical target */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_dedup_link_entry(&db, cdb_ref_entry(pool_id, doc_ref), &target));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_commit(&db));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_reconcile(&db));

    /* Sweep while referencing link is live -> 0 chunks reclaimed */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_dedup_sweep(&db, &reclaimed));
    TEST_ASSERT_EQUAL_UINT64(0, reclaimed);

    /* Delete the referencing document, tombstoning the inbound link */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_begin(&db, CDB_DURABILITY_FULL));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_doc_delete(&db, pool_id, doc_ref));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_commit(&db));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_reconcile(&db));

    /* Sweep again: inbound link count dropped to 0, chunk is swept */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_dedup_sweep(&db, &reclaimed));
    TEST_ASSERT_EQUAL_UINT64(1, reclaimed);
}

static void test_dedup_text_normalization(void)
{
    const char *raw = "   \t  The Project Gutenberg   eBook of Pride and  Prejudice.\r\n\r\n\r\n"
                      "It is a truth   universally \t acknowledged,  that a single man\r\n"
                      "in possession of a good fortune, must be in want of a wife.   \r\n\r\n  ";
    char norm[512];
    char tiny[10];
    size_t norm_len = 0;

    /* Buffer too small check */
    TEST_ASSERT_EQUAL_INT(CDB_E_BUFFER_TOO_SMALL,
                          cdb_dedup_normalize_text(raw, strlen(raw), tiny, sizeof tiny, &norm_len));

    /* Full normalization */
    TEST_ASSERT_EQUAL_INT(CDB_OK,
                          cdb_dedup_normalize_text(raw, strlen(raw), norm, sizeof norm, &norm_len));
    norm[norm_len] = '\0';

    /* Verify leading whitespace trimmed */
    TEST_ASSERT_EQUAL_CHAR('T', norm[0]);

    /* Verify internal spaces collapsed */
    TEST_ASSERT_NOT_NULL(strstr(norm, "Project Gutenberg eBook of Pride and Prejudice.\n\n"));
    TEST_ASSERT_NOT_NULL(strstr(norm, "truth universally acknowledged, that a single man\n"));
    TEST_ASSERT_NOT_NULL(strstr(norm, "of a wife."));

    /* Verify trailing whitespace trimmed */
    TEST_ASSERT_EQUAL_CHAR('.', norm[norm_len - 1]);

    /* Verify CRLF converted to LF and multiple blank lines collapsed to \n\n */
    TEST_ASSERT_NULL(strstr(norm, "\r"));
    TEST_ASSERT_NULL(strstr(norm, "\n\n\n"));
}

static void test_dedup_paragraph_chunking(void)
{
    const char *doc = "First paragraph starts here.\nWith a second line.\r\n\r\n"
                      "Second paragraph after double newline.\r\n\r\n"
                      "Third paragraph at the very end.";
    size_t cursor = 0;
    size_t start = 0, len = 0;
    char chunk[128];

    /* First paragraph */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_dedup_next_paragraph(doc, strlen(doc), &cursor, &start, &len));
    TEST_ASSERT_TRUE(len > 0);
    memcpy(chunk, doc + start, len);
    chunk[len] = '\0';
    TEST_ASSERT_NOT_NULL(strstr(chunk, "First paragraph starts here."));
    TEST_ASSERT_NOT_NULL(strstr(chunk, "With a second line."));

    /* Second paragraph */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_dedup_next_paragraph(doc, strlen(doc), &cursor, &start, &len));
    TEST_ASSERT_TRUE(len > 0);
    memcpy(chunk, doc + start, len);
    chunk[len] = '\0';
    TEST_ASSERT_EQUAL_STRING("Second paragraph after double newline.", chunk);

    /* Third paragraph */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_dedup_next_paragraph(doc, strlen(doc), &cursor, &start, &len));
    TEST_ASSERT_TRUE(len > 0);
    memcpy(chunk, doc + start, len);
    chunk[len] = '\0';
    TEST_ASSERT_EQUAL_STRING("Third paragraph at the very end.", chunk);

    /* End of text */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_dedup_next_paragraph(doc, strlen(doc), &cursor, &start, &len));
    TEST_ASSERT_EQUAL_UINT64(0, len);
}

static void test_dedup_compute_hash_normalized_and_min_chunk(void)
{
    const char *text1 = "   Content-defined chunking eliminates repeated boilerplate across books.\r\n\r\n";
    const char *text2 = "Content-defined  chunking  eliminates repeated  boilerplate across books.\n\n";
    const char *tiny = "e";
    char scratch1[256];
    char scratch2[256];
    uint8_t hash1[CDB_DEDUP_KEY_LEN];
    uint8_t hash2[CDB_DEDUP_KEY_LEN];
    uint8_t raw_hash1[CDB_DEDUP_KEY_LEN];
    uint8_t raw_hash2[CDB_DEDUP_KEY_LEN];
    uint8_t tiny_hash[CDB_DEDUP_KEY_LEN];
    size_t norm_len1 = 0, norm_len2 = 0, tiny_len = 0;
    int skipped1 = 0, skipped2 = 0, tiny_skipped = 0;

    /* Raw hashes without normalization must differ due to whitespace/CRLF */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_dedup_compute_hash(&db, 0, text1, strlen(text1), raw_hash1));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_dedup_compute_hash(&db, 0, text2, strlen(text2), raw_hash2));
    TEST_ASSERT_FALSE(memcmp(raw_hash1, raw_hash2, CDB_DEDUP_KEY_LEN) == 0);

    /* Normalized hashes MUST match identical semantic content */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_dedup_compute_hash_normalized(&db, 0, text1, strlen(text1),
                                                                    scratch1, sizeof scratch1,
                                                                    CDB_DEDUP_MIN_CHUNK_BYTES,
                                                                    hash1, &norm_len1, &skipped1));
    TEST_ASSERT_EQUAL_INT(0, skipped1);
    TEST_ASSERT_TRUE(norm_len1 >= CDB_DEDUP_MIN_CHUNK_BYTES);

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_dedup_compute_hash_normalized(&db, 0, text2, strlen(text2),
                                                                    scratch2, sizeof scratch2,
                                                                    CDB_DEDUP_MIN_CHUNK_BYTES,
                                                                    hash2, &norm_len2, &skipped2));
    TEST_ASSERT_EQUAL_INT(0, skipped2);
    TEST_ASSERT_EQUAL_UINT64(norm_len1, norm_len2);
    TEST_ASSERT_EQUAL_HEX8_ARRAY(hash1, hash2, CDB_DEDUP_KEY_LEN);

    /* Tiny chunk ('e', 1 byte) below CDB_DEDUP_MIN_CHUNK_BYTES must be skipped */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_dedup_compute_hash_normalized(&db, 0, tiny, strlen(tiny),
                                                                    scratch1, sizeof scratch1,
                                                                    CDB_DEDUP_MIN_CHUNK_BYTES,
                                                                    tiny_hash, &tiny_len, &tiny_skipped));
    TEST_ASSERT_EQUAL_INT(1, tiny_skipped);
    TEST_ASSERT_EQUAL_UINT64(1, tiny_len);
}

/* ---------------------------------------------------- port regressions */

static uint64_t make_store(const char *name)
{
    uint64_t id = 0;
    TEST_ASSERT_EQUAL_INT(CDB_OK,
                          cdb_db_create_store(&db, name, strlen(name), CDB_MODEL_DOCUMENT, &id));
    return id;
}

static cdb_status insert_doc(uint64_t store, uint64_t *entry)
{
    uint8_t body[16];
    cdb_value_writer w;
    cdb_value_writer_init(&w, body, sizeof body, CDB_ORDER_LITTLE, CDB_DECIMAL_COMPACT);
    cdb_value_begin_object(&w);
    cdb_value_end_object(&w);
    return cdb_doc_insert(&db, store, NULL, 0, body, cdb_value_writer_len(&w), entry);
}

/* A distinct hash per i; nothing here depends on it being a real digest. */
static void fake_hash(unsigned i, uint8_t h[CDB_DEDUP_KEY_LEN])
{
    memset(h, 0x5A, CDB_DEDUP_KEY_LEN);
    h[0] = (uint8_t)(i >> 8);
    h[1] = (uint8_t)i;
}

static cdb_status reg(unsigned i, uint64_t store, uint64_t entry)
{
    uint8_t h[CDB_DEDUP_KEY_LEN];
    cdb_dedup_target t;
    fake_hash(i, h);
    t.store_id = store;
    t.entry_id = entry;
    t.raw_bytes = 100;
    return cdb_dedup_register(&db, h, &t);
}

static int registered(unsigned i)
{
    uint8_t h[CDB_DEDUP_KEY_LEN];
    cdb_dedup_target t;
    int found = 0;
    fake_hash(i, h);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_dedup_lookup(&db, h, &t, &found));
    return found;
}

/* The link type is an ordinary catalog object, so no store or link type can
 * ever be given the same ID; init is idempotent and survives a reopen. */
static void test_dedup_link_type_is_a_catalog_object(void)
{
    uint64_t type = 0, other = 0, again = 0;
    int found = 0;
    TEST_ASSERT_EQUAL_INT(CDB_OK, open_db());
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_dedup_init(&db));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_link_find_type(&db, "$dedup", 6, &type, &found));
    TEST_ASSERT_TRUE(found);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_link_define_type(&db, "cites", 5, CDB_CARD_N_M, 0,
                                                       CDB_LINK_ON_DELETE_TOMBSTONE, &other));
    TEST_ASSERT_TRUE(other > type);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_dedup_init(&db));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
    TEST_ASSERT_EQUAL_INT(CDB_OK, open_db());
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_dedup_init(&db));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_link_find_type(&db, "$dedup", 6, &again, &found));
    TEST_ASSERT_EQUAL_UINT64(type, again);
}

/* A type of that name with other delete rules would break the sweep. */
static void test_dedup_init_refuses_a_foreign_type(void)
{
    uint64_t type;
    TEST_ASSERT_EQUAL_INT(CDB_OK, open_db());
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_link_define_type(&db, "$dedup", 6, CDB_CARD_N_M, 0,
                                                       CDB_LINK_ON_DELETE_CASCADE, &type));
    TEST_ASSERT_EQUAL_INT(CDB_E_STATE, cdb_dedup_init(&db));
}

static void test_dedup_link_preconditions(void)
{
    uint64_t st, a = 0, b = 0;
    TEST_ASSERT_EQUAL_INT(CDB_OK, open_db());
    st = make_store("docs");
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_begin(&db, CDB_DURABILITY_FULL));
    TEST_ASSERT_EQUAL_INT(CDB_OK, insert_doc(st, &a));
    TEST_ASSERT_EQUAL_INT(CDB_OK, insert_doc(st, &b));
    TEST_ASSERT_EQUAL_INT(CDB_E_STATE, cdb_dedup_link(&db, st, b, st, a)); /* before init */
    TEST_ASSERT_EQUAL_INT(CDB_E_STATE, cdb_dedup_init(&db)); /* inside a transaction */
    TEST_ASSERT_EQUAL_INT(CDB_E_STATE, cdb_dedup_sweep(&db, NULL));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_commit(&db));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_dedup_init(&db));
    TEST_ASSERT_EQUAL_INT(CDB_E_STATE, cdb_dedup_link(&db, st, b, st, a)); /* no transaction */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_begin(&db, CDB_DURABILITY_FULL));
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_dedup_link(&db, st, a, st, a));
    TEST_ASSERT_EQUAL_INT(CDB_E_NOT_FOUND, cdb_dedup_link(&db, st, b, st, 9999));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_dedup_link(&db, st, b, st, a));
    TEST_ASSERT_EQUAL_INT(CDB_E_EXISTS, cdb_dedup_link(&db, st, b, st, a));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_commit(&db));
}

/* The blob index has its rows in the same tree. Neither side may see, count
 * or sweep the other's. */
static void test_dedup_shares_the_tree_with_blobs(void)
{
    static uint8_t scratch[PAGE], back[600], content[600];
    cdb_blob_writer w;
    cdb_blob_reader r;
    cdb_blob_ref ref[2];
    cdb_dedup_event ev, out[2];
    uint64_t st, swept = 0;
    size_t n = 0, got = 0;
    int i;

    TEST_ASSERT_EQUAL_INT(CDB_OK, open_db());
    st = make_store("docs");
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_dedup_init(&db));
    memset(content, 0xC3, sizeof content);
    for (i = 0; i < 2; i++) { /* the second copy exercises the blob refcount row */
        TEST_ASSERT_EQUAL_INT(CDB_OK, reg((unsigned)i, st, 1));
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_blob_write_begin(&db, st, scratch, &w));
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_blob_write_chunk(&w, content, sizeof content));
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_blob_write_end(&w, &ref[i]));
    }
    TEST_ASSERT_EQUAL_UINT64(ref[0].first_page, ref[1].first_page);
    memset(&ev, 0, sizeof ev);
    ev.ts = -5; /* before the epoch: the key must still sort */
    ev.source_store = st;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_dedup_log_event(&db, &ev));

    /* Blob keys start with the domain ID, so a large one falls among ours. */
    for (i = 1; i <= 2; i++) {
        cdb_index ix;
        uint8_t key[40] = { 0 }, val[36] = { 0 };
        key[0] = (uint8_t)i;
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_index_open(&ix, &db.pager, db.pager.catroot.dedup_root,
                                                     &cfg.catalog_work));
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_index_put(&ix, key, sizeof key, val, sizeof val));
    }

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_dedup_sweep(&db, &swept));
    TEST_ASSERT_EQUAL_UINT64(2, swept);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_dedup_query_events(&db, INT64_MIN, INT64_MAX, out, 2, &n));
    TEST_ASSERT_EQUAL_size_t(1, n);
    TEST_ASSERT_EQUAL_INT64(-5, out[0].ts);

    /* Still two references: one free keeps the content, readable and intact. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_blob_free(&db, st, &ref[0], scratch));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_blob_read_begin(&db, st, &ref[1], scratch, 1, &r));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_blob_read_chunk(&r, back, sizeof back, &got));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_blob_read_end(&r));
    TEST_ASSERT_EQUAL_size_t(sizeof content, got);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(content, back, sizeof content);
}

/* More rows than one batch, with referenced ones among them, over several
 * leaves: one compaction removes exactly the unreferenced ones, for good. */
#define MANY 150u
static void test_dedup_compact_sweeps_every_batch(void)
{
    uint64_t st, e, dup = 0, moved, reclaimed;
    unsigned i;
    TEST_ASSERT_EQUAL_INT(CDB_OK, open_db());
    st = make_store("docs");
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_dedup_init(&db));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_begin(&db, CDB_DURABILITY_FULL));
    TEST_ASSERT_EQUAL_INT(CDB_OK, insert_doc(st, &dup));
    for (i = 0; i < MANY; i++) {
        e = 1000u + i; /* unreferenced rows may as well name entries that are gone */
        if (i % 10u == 0) {
            TEST_ASSERT_EQUAL_INT(CDB_OK, insert_doc(st, &e));
            TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_dedup_link(&db, st, dup, st, e));
        }
        TEST_ASSERT_EQUAL_INT(CDB_OK, reg(i, st, e));
    }
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_commit(&db));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_compact(&db, UINT64_MAX, &moved, &reclaimed));
    for (i = 0; i < MANY; i++)
        TEST_ASSERT_EQUAL_INT_MESSAGE(i % 10u == 0, registered(i), "after compaction");
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
    TEST_ASSERT_EQUAL_INT(CDB_OK, open_db());
    for (i = 0; i < MANY; i++)
        TEST_ASSERT_EQUAL_INT_MESSAGE(i % 10u == 0, registered(i), "after a reopen");
}

/* The tree is not encrypted, so nothing about an enclave's entries goes in. */
static void test_dedup_refuses_enclave_entries(void)
{
    uint64_t enc = 0, st = 0;
    uint8_t pub[CDB_DEDUP_KEY_LEN], priv[CDB_DEDUP_KEY_LEN];
    cdb_dedup_event ev;
    setenv("CDB_TEST_MK", "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef", 1);
    setenv("CDB_TEST_ENC", "11223344556677889900aabbccddeeff11223344556677889900aabbccddeeff", 1);
    cfg.master_key_uri = "env://CDB_TEST_MK";
    cfg.aead_alg = CDB_AEAD_AES_256_GCM;
    TEST_ASSERT_EQUAL_INT(CDB_OK, open_db());
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_create_enclave(&db, "env://CDB_TEST_ENC", 0, 0, &enc));
    TEST_ASSERT_EQUAL_INT(
        CDB_OK, cdb_db_create_store_in_enclave(&db, "secret", 6, CDB_MODEL_DOCUMENT, enc, &st));
    TEST_ASSERT_EQUAL_INT(CDB_E_SECURITY, reg(1, st, 1));
    memset(&ev, 0, sizeof ev);
    ev.source_store = st;
    TEST_ASSERT_EQUAL_INT(CDB_E_SECURITY, cdb_dedup_log_event(&db, &ev));
    TEST_ASSERT_EQUAL_UINT64(0, db.pager.catroot.dedup_root); /* not even the tree was made */
    /* The keyed hash is available, differs from the public one, and needs the key. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_dedup_compute_hash(&db, 0, "x", 1, pub));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_dedup_compute_hash(&db, enc, "x", 1, priv));
    TEST_ASSERT_FALSE(memcmp(pub, priv, sizeof pub) == 0);
    TEST_ASSERT_EQUAL_INT(CDB_E_SECURITY, cdb_dedup_compute_hash(&db, enc + 100, "x", 1, priv));
}

static void test_dedup_rejects_bad_arguments(void)
{
    uint8_t h[CDB_DEDUP_KEY_LEN] = { 0 };
    cdb_dedup_event ev;
    size_t n = 7;
    TEST_ASSERT_EQUAL_INT(CDB_OK, open_db());
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, reg(1, 0, 1));
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, reg(1, 1, 0));
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_dedup_register(&db, h, NULL));
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_dedup_lookup(&db, h, NULL, NULL));
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_dedup_compute_hash(&db, 0, NULL, 1, h));
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_dedup_query_events(&db, 0, 1, &ev, 1, NULL));
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_dedup_query_events(&db, 0, 1, NULL, 1, &n));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_dedup_query_events(&db, 0, 1, &ev, 1, &n)); /* no tree yet */
    TEST_ASSERT_EQUAL_size_t(0, n);
}

/* ---------------------------------------------------- crash sweep */

/* Two documents, b a duplicate of a: registered and linked, reconciled, then b
 * deleted and the row swept by a compaction. */
static cdb_status workload(int *acked)
{
    uint64_t st, a, b, moved, reclaimed;
    cdb_status s;
    *acked = 0;
#define TRY(call)                  \
    do {                           \
        if ((s = (call)) != CDB_OK) \
            return s;              \
    } while (0)
    TRY(open_db());
    TRY(cdb_db_create_store(&db, "docs", 4, CDB_MODEL_DOCUMENT, &st));
    TRY(cdb_dedup_init(&db));
    TRY(cdb_tx_begin(&db, CDB_DURABILITY_FULL));
    TRY(insert_doc(st, &a));
    TRY(insert_doc(st, &b));
    TRY(reg(1, st, a));
    TRY(cdb_dedup_link(&db, st, b, st, a));
    TRY(cdb_tx_commit(&db));
    *acked = 1; /* the link is durable; the row not yet */
    TRY(cdb_db_reconcile(&db));
    *acked = 2; /* the row too */
    TRY(cdb_tx_begin(&db, CDB_DURABILITY_FULL));
    TRY(cdb_doc_delete(&db, st, b));
    TRY(cdb_tx_commit(&db));
    *acked = 3;
    TRY(cdb_db_compact(&db, UINT64_MAX, &moved, &reclaimed));
    *acked = 4; /* swept */
    TRY(cdb_db_close(&db));
#undef TRY
    return CDB_OK;
}

static void check_recovered(int acked)
{
    uint64_t st = 0, type = 0, moved, reclaimed;
    cdb_dedup_target t;
    uint8_t h[CDB_DEDUP_KEY_LEN];
    cdb_link l;
    size_t live = 0;
    int have_store, have_type, row = 0;

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_find_store(&db, "docs", 4, &st, &have_store));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_link_find_type(&db, "$dedup", 6, &type, &have_type));
    TEST_ASSERT_TRUE_MESSAGE(acked < 1 || (have_store && have_type), "a catalog change was lost");
    fake_hash(1, h);
    TEST_ASSERT_EQUAL_INT_MESSAGE(CDB_OK, cdb_dedup_lookup(&db, h, &t, &row), "index unreadable");
    if (have_type)
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_link_list(&db, cdb_ref_entry(st, 1), CDB_LINK_IN, type,
                                                    NULL, &l, 1, &live));
    if (row) {
        TEST_ASSERT_EQUAL_UINT64(st, t.store_id);
        TEST_ASSERT_EQUAL_UINT64(1, t.entry_id);
    }
    if (acked == 1)
        TEST_ASSERT_EQUAL_size_t_MESSAGE(1, live, "an acknowledged link was lost");
    if (acked == 2)
        TEST_ASSERT_TRUE_MESSAGE(row, "a reconciled row was lost");
    if (acked >= 3)
        TEST_ASSERT_EQUAL_size_t(0, live);
    if (acked == 4)
        TEST_ASSERT_FALSE_MESSAGE(row, "a swept row came back");
    TEST_ASSERT_FALSE_MESSAGE(live && acked == 2 && !row, "swept while referenced");
    /* Whatever was recovered, a compaction works and keeps just what is linked. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_compact(&db, UINT64_MAX, &moved, &reclaimed));
    TEST_ASSERT_EQUAL_INT(row && live, registered(1));
}

static void test_dedup_crash_sweep(void)
{
    const cdb_crash_mode modes[4] = { CDB_CRASH_DROP_UNSYNCED, CDB_CRASH_KEEP_PREFIX,
                                      CDB_CRASH_TORN, CDB_CRASH_REORDER };
    const size_t tears[2] = { 0, 300 };
    uint64_t total, op;
    int acked;
    unsigned m;

    TEST_ASSERT_EQUAL_INT(CDB_OK, workload(&acked));
    total = fe.clock.ops;
    TEST_ASSERT_TRUE(total > 50);
    for (op = 1; op <= total; op++) {
        for (m = 0; m < 4; m++) {
            size_t t, nt = modes[m] == CDB_CRASH_TORN ? 2 : 1;
            for (t = 0; t < nt; t++) {
                init_env();
                cdb_faultenv_arm(&fe, op, modes[m], modes[m] == CDB_CRASH_KEEP_PREFIX ? 1 : 0,
                                 tears[t]);
                TEST_ASSERT_NOT_EQUAL_INT(CDB_OK, workload(&acked));
                cdb_faultenv_reboot(&fe);
                TEST_ASSERT_EQUAL_INT_MESSAGE(CDB_OK, open_db(), "recovery open failed");
                check_recovered(acked);
                TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
            }
        }
    }
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_dedup_hash_computation);
    RUN_TEST(test_dedup_lookup_empty);
    RUN_TEST(test_dedup_register_and_lookup);
    RUN_TEST(test_dedup_root_persists_across_reopen);
    RUN_TEST(test_dedup_telemetry_event_log_and_query);
    RUN_TEST(test_dedup_link_and_sweep);
    RUN_TEST(test_dedup_text_normalization);
    RUN_TEST(test_dedup_paragraph_chunking);
    RUN_TEST(test_dedup_compute_hash_normalized_and_min_chunk);
    RUN_TEST(test_dedup_link_type_is_a_catalog_object);
    RUN_TEST(test_dedup_init_refuses_a_foreign_type);
    RUN_TEST(test_dedup_link_preconditions);
    RUN_TEST(test_dedup_shares_the_tree_with_blobs);
    RUN_TEST(test_dedup_compact_sweeps_every_batch);
    RUN_TEST(test_dedup_refuses_enclave_entries);
    RUN_TEST(test_dedup_rejects_bad_arguments);
    RUN_TEST(test_dedup_crash_sweep);
    return UNITY_END();
}
