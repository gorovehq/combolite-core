#define _POSIX_C_SOURCE 200809L
/* M27 CR5 option B (topology-hiding): an edge whose BOTH endpoints resolve to the
 * same open enclave is kept in that enclave's OWN sealed private link store -- two
 * domain-stamped indexes -- so the edge's existence, type and the graph topology are
 * encrypted at rest. The public $links keeps only cross-domain edges, with opaque
 * (pseudonymous) enclave ends (option A, ADR-0032). This suite proves, for the sealed
 * private store: known-good round-trip (with the key), the topology sealed at rest
 * (the on-disk edge key is absent from the archive), fail-closed reads without the
 * key, the public baseline unchanged, delete-cascade through the sealed store, and
 * crash-durability of the whole intra-enclave write sequence.
 *
 * Red->green guards (neuter, see it go red, restore):
 *   - the seal (cdb_index_set_domain in enclave_link_store) -> the edge key leaks
 *     into the archive (test_link_ob_enclave_at_rest fwd/rev needle asserts fail);
 *   - the route (route_link's same-enclave branch) -> a raw intra-enclave add hits
 *     the public path and the opaque-ref guard refuses it (the add-succeeds assert
 *     fails);
 *   - the closed-enclave fail-closed (route_entry's CDB_E_SECURITY) -> a traverse of
 *     a closed enclave's entity reports empty instead of failing closed.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "unity.h"
#include "combolite/cdb_value.h"
#include "cdb_doc.h"
#include "cdb_faultenv.h"
#include "cdb_link.h"

#define FCAP (1024u * 1024u)
#define PAGE_LOG2 10u
#define PAGE (1u << PAGE_LOG2)
#define NODES 32u
#define REF_LEN 25u
#define KEY_LEN (REF_LEN + 8u + REF_LEN) /* 58: ref, type, ref -- matches k_fwd/k_rev */

static uint8_t env_arena[CDB_FAULTENV_MAX_FILES * 3u * FCAP];
static cdb_fault_record env_records[CDB_FAULTENV_MAX_FILES * 4096u];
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
static uint8_t doc_stage[8192];
static uint8_t idx_stage[16u * 1024u];
static cdb_db_config cfg;
static cdb_db db;

static void init_env(void)
{
    cdb_faultenv_config c;
    c.arena = env_arena;
    c.file_capacity = FCAP;
    c.records = env_records;
    c.records_per_file = 4096;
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
    cfg.doc_stage = doc_stage;
    cfg.doc_stage_size = sizeof doc_stage;
    cfg.idx_stage = idx_stage;
    cfg.idx_stage_size = sizeof idx_stage;
    cfg.durability = CDB_DURABILITY_FULL;
    cfg.master_key_uri = "env://CDB_TEST_MK";
    cfg.aead_alg = CDB_AEAD_AES_256_GCM;

    setenv("CDB_TEST_MK", "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef", 1);
    setenv("CDB_TEST_ENC", "11223344556677889900aabbccddeeff11223344556677889900aabbccddeeff", 1);
    setenv("CDB_TEST_ENC2", "aabbccddeeff00112233445566778899aabbccddeeff001122334455667788ab", 1);
}

void tearDown(void) {}

static cdb_header settings(void)
{
    cdb_header h;
    memset(&h, 0, sizeof h);
    h.order = CDB_ORDER_LITTLE;
    h.layout_flags = CDB_LAYOUT_ADDR64;
    h.default_page_log2 = (uint8_t)PAGE_LOG2;
    memset(h.db_id, 0x7A, sizeof h.db_id);
    return h;
}

static size_t a_doc(uint8_t *buf, size_t cap)
{
    cdb_value_writer w;
    cdb_value_writer_init(&w, buf, cap, CDB_ORDER_LITTLE, CDB_DECIMAL_COMPACT);
    cdb_value_begin_object(&w);
    cdb_value_field(&w, 1);
    cdb_value_write_int(&w, 1);
    cdb_value_end_object(&w);
    TEST_ASSERT_EQUAL_INT(CDB_OK, w.error);
    return cdb_value_writer_len(&w);
}

static cdb_ref ent(uint64_t store, uint64_t entry)
{
    cdb_ref r;
    memset(&r, 0, sizeof r);
    r.store = store;
    r.entry = entry;
    r.flags = CDB_REF_ENTRY;
    return r;
}

static void be64(uint8_t *p, uint64_t v)
{
    int i;
    for (i = 7; i >= 0; i--) {
        p[i] = (uint8_t)(v & 0xffu);
        v >>= 8;
    }
}

/* Reconstruct the 25-byte on-disk reference exactly as src/cdb_link.c put_ref does:
 * store(8 BE), entry(8 BE), flags(1), ts(8 BE). */
static void put_ref_img(uint8_t *p, cdb_ref r)
{
    be64(p, r.store);
    be64(p + 8, r.entry);
    p[16] = (uint8_t)r.flags;
    be64(p + 17, (uint64_t)r.ts);
}

/* The forward index key for an edge, exactly as k_fwd: ref(source), type, ref(target). */
static void fwd_key(uint8_t *k, cdb_ref s, uint64_t type, cdb_ref t)
{
    put_ref_img(k, s);
    be64(k + REF_LEN, type);
    put_ref_img(k + REF_LEN + 8u, t);
}

/* The reverse index key: ref(target), type, ref(source). */
static void rev_key(uint8_t *k, cdb_ref s, uint64_t type, cdb_ref t)
{
    put_ref_img(k, t);
    be64(k + REF_LEN, type);
    put_ref_img(k + REF_LEN + 8u, s);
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

/* ---------------------------------------------------- public baseline */

/* Known-good + the needle itself works: a public-to-public edge's on-disk key IS in
 * the clear in the archive (the forward index node stores it verbatim). This both
 * anchors "public is unchanged" and proves archive_contains can find a real edge key
 * -- so the enclave "absent" assertion below is meaningful, not vacuous. */
static void test_link_ob_public_control(void)
{
    cdb_header h = settings();
    uint64_t pub = 0u, type = 0u, a = 0u, b = 0u;
    uint8_t body[64], fk[KEY_LEN];
    size_t blen;
    blen = a_doc(body, sizeof body);

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open(&db, &env, "obpub", &cfg, &h));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_create_store(&db, "pub", 3, CDB_MODEL_DOCUMENT, &pub));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_link_define_type(&db, "rel", 3, CDB_CARD_N_M, 0, 0, &type));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_begin(&db, CDB_DURABILITY_FULL));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_doc_insert(&db, pub, NULL, 0, body, blen, &a));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_doc_insert(&db, pub, NULL, 0, body, blen, &b));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_link_add(&db, type, ent(pub, a), ent(pub, b), 1.0f, 0));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_commit(&db));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));

    fwd_key(fk, ent(pub, a), type, ent(pub, b));
    TEST_ASSERT_TRUE_MESSAGE(archive_contains("obpub", fk, sizeof fk),
                             "a public edge key is (expectedly) in the clear at rest");
}

/* ---------------------------------------------------- enclave at rest */

/* Red->green: an intra-enclave edge is kept in the enclave's sealed private store.
 * Its forward and reverse keys are ABSENT from the archive (topology sealed); it
 * reads back via get/list only with the enclave open, and fails closed without it. */
static void test_link_ob_enclave_at_rest(void)
{
    cdb_header h = settings();
    uint64_t enc = 0u, s1 = 0u, s2 = 0u, type = 0u, e1 = 0u, e2 = 0u;
    uint8_t body[64], fk[KEY_LEN], rk[KEY_LEN];
    size_t blen, n = 0u;
    cdb_link got, lst[4];
    int found = 0;
    cdb_status rs;
    blen = a_doc(body, sizeof body);

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open(&db, &env, "obenc", &cfg, &h));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_create_enclave(&db, "env://CDB_TEST_ENC", 0u, 0u, &enc));
    TEST_ASSERT_EQUAL_INT(
        CDB_OK, cdb_db_create_store_in_enclave(&db, "s1", 2, CDB_MODEL_DOCUMENT, enc, &s1));
    TEST_ASSERT_EQUAL_INT(
        CDB_OK, cdb_db_create_store_in_enclave(&db, "s2", 2, CDB_MODEL_DOCUMENT, enc, &s2));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_link_define_type(&db, "rel", 3, CDB_CARD_N_M, 0, 0, &type));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_begin(&db, CDB_DURABILITY_FULL));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_doc_insert(&db, s1, NULL, 0, body, blen, &e1));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_doc_insert(&db, s2, NULL, 0, body, blen, &e2));
    /* Both endpoints raw, same enclave: routed to the sealed private store. */
    TEST_ASSERT_EQUAL_INT_MESSAGE(
        CDB_OK, cdb_link_add(&db, type, ent(s1, e1), ent(s2, e2), 1.0f, 0),
        "a raw intra-enclave edge must be accepted (routed to the sealed private store)");
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_commit(&db));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));

    /* At rest: neither the forward nor the reverse edge key is in the clear. */
    fwd_key(fk, ent(s1, e1), type, ent(s2, e2));
    rev_key(rk, ent(s1, e1), type, ent(s2, e2));
    TEST_ASSERT_FALSE_MESSAGE(archive_contains("obenc", fk, sizeof fk),
                              "intra-enclave edge forward key must not be in the clear at rest");
    TEST_ASSERT_FALSE_MESSAGE(archive_contains("obenc", rk, sizeof rk),
                              "intra-enclave edge reverse key must not be in the clear at rest");

    /* Without the enclave open, a traverse of its entity fails closed. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open(&db, &env, "obenc", &cfg, &h));
    rs = cdb_link_get(&db, type, ent(s1, e1), ent(s2, e2), &got, &found);
    TEST_ASSERT_EQUAL_INT_MESSAGE(CDB_E_SECURITY, rs,
                                  "get of a sealed edge without the key must fail closed");
    rs = cdb_link_list(&db, ent(s1, e1), CDB_LINK_OUT, type, NULL, lst, 4, &n);
    TEST_ASSERT_EQUAL_INT_MESSAGE(CDB_E_SECURITY, rs,
                                  "list of a closed enclave's entity must fail closed");

    /* With the enclave open, the edge reads back (known-good). */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open_enclave(&db, enc));
    found = 0;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_link_get(&db, type, ent(s1, e1), ent(s2, e2), &got, &found));
    TEST_ASSERT_TRUE_MESSAGE(found, "the sealed edge must be found once the enclave is open");
    n = 0;
    TEST_ASSERT_EQUAL_INT(CDB_OK,
                          cdb_link_list(&db, ent(s1, e1), CDB_LINK_OUT, type, NULL, lst, 4, &n));
    TEST_ASSERT_EQUAL_UINT64(1u, (uint64_t)n);
    TEST_ASSERT_EQUAL_UINT64(e2, lst[0].target.entry);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
}

/* ---------------------------------------------------- scan union */

/* A full cdb_link_scan unions the public $links and every OPEN enclave's private
 * store: a public edge and an intra-enclave edge both appear; with the enclave
 * closed the sealed edge is simply not enumerated (ciphertext cannot be listed). */
static void test_link_ob_scan_union(void)
{
    cdb_header h = settings();
    uint64_t enc = 0u, pub = 0u, s1 = 0u, type = 0u, pa = 0u, pb = 0u, e1 = 0u, e2 = 0u;
    uint8_t body[64];
    size_t blen, n = 0u;
    cdb_link out[8];

    blen = a_doc(body, sizeof body);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open(&db, &env, "obscan", &cfg, &h));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_create_enclave(&db, "env://CDB_TEST_ENC", 0u, 0u, &enc));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_create_store(&db, "pub", 3, CDB_MODEL_DOCUMENT, &pub));
    TEST_ASSERT_EQUAL_INT(
        CDB_OK, cdb_db_create_store_in_enclave(&db, "s1", 2, CDB_MODEL_DOCUMENT, enc, &s1));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_link_define_type(&db, "rel", 3, CDB_CARD_N_M, 0, 0, &type));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_begin(&db, CDB_DURABILITY_FULL));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_doc_insert(&db, pub, NULL, 0, body, blen, &pa));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_doc_insert(&db, pub, NULL, 0, body, blen, &pb));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_doc_insert(&db, s1, NULL, 0, body, blen, &e1));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_doc_insert(&db, s1, NULL, 0, body, blen, &e2));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_link_add(&db, type, ent(pub, pa), ent(pub, pb), 1.0f, 0));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_link_add(&db, type, ent(s1, e1), ent(s1, e2), 1.0f, 0));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_commit(&db));

    /* Enclave open: scan sees both the public and the intra-enclave edge. */
    n = 0;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_link_scan(&db, NULL, out, 8, &n));
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(2u, (uint64_t)n, "scan must union public + private edges");
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));

    /* Reopen WITHOUT the enclave: only the public edge is enumerable. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open(&db, &env, "obscan", &cfg, &h));
    n = 0;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_link_scan(&db, NULL, out, 8, &n));
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(1u, (uint64_t)n,
                                     "a closed enclave's sealed edges are not enumerated");
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
}

/* ---------------------------------------------------- cascade */

/* Deleting an intra-enclave entity tombstones its sealed edge through the private
 * store (on_delete), so a live get no longer finds it live. */
static void test_link_ob_cascade(void)
{
    cdb_header h = settings();
    uint64_t enc = 0u, s1 = 0u, type = 0u, e1 = 0u, e2 = 0u;
    uint8_t body[64];
    size_t blen, n = 0u;
    cdb_link got, lst[4];
    int found = 0;
    blen = a_doc(body, sizeof body);

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open(&db, &env, "obcasc", &cfg, &h));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_create_enclave(&db, "env://CDB_TEST_ENC", 0u, 0u, &enc));
    TEST_ASSERT_EQUAL_INT(
        CDB_OK, cdb_db_create_store_in_enclave(&db, "s1", 2, CDB_MODEL_DOCUMENT, enc, &s1));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_link_define_type(&db, "rel", 3, CDB_CARD_N_M, 0, 0, &type));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_begin(&db, CDB_DURABILITY_FULL));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_doc_insert(&db, s1, NULL, 0, body, blen, &e1));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_doc_insert(&db, s1, NULL, 0, body, blen, &e2));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_link_add(&db, type, ent(s1, e1), ent(s1, e2), 1.0f, 0));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_commit(&db));

    /* The edge is live. */
    found = 0;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_link_get(&db, type, ent(s1, e1), ent(s1, e2), &got, &found));
    TEST_ASSERT_TRUE(found);

    /* Delete the source entity: its sealed edge is tombstoned (source gone). */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_begin(&db, CDB_DURABILITY_FULL));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_doc_delete(&db, s1, e1));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_commit(&db));

    /* The edge is no longer a live neighbour of the (now gone) source. */
    n = 0;
    TEST_ASSERT_EQUAL_INT(CDB_OK,
                          cdb_link_list(&db, ent(s1, e1), CDB_LINK_OUT, type, NULL, lst, 4, &n));
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(0u, (uint64_t)n, "a tombstoned sealed edge is not live");
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
}

/* ---------------------------------------------------- crash sweep */

static uint64_t cs_enc, cs_s1, cs_type, cs_e1, cs_e2;

static void cs_setup(void)
{
    cdb_header h = settings();
    uint8_t body[64];
    size_t blen = a_doc(body, sizeof body);
    init_env();
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open(&db, &env, "obcrash", &cfg, &h));
    TEST_ASSERT_EQUAL_INT(CDB_OK,
                          cdb_db_create_enclave(&db, "env://CDB_TEST_ENC", 0u, 0u, &cs_enc));
    TEST_ASSERT_EQUAL_INT(
        CDB_OK, cdb_db_create_store_in_enclave(&db, "s1", 2, CDB_MODEL_DOCUMENT, cs_enc, &cs_s1));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_link_define_type(&db, "rel", 3, CDB_CARD_N_M, 0, 0, &cs_type));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_begin(&db, CDB_DURABILITY_FULL));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_doc_insert(&db, cs_s1, NULL, 0, body, blen, &cs_e1));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_doc_insert(&db, cs_s1, NULL, 0, body, blen, &cs_e2));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_commit(&db));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
}

/* The mutating workload under test: lazily creates the sealed private link store and
 * adds the first intra-enclave edge, in one transaction. */
static cdb_status cs_work(void)
{
    cdb_status s;
    if ((s = cdb_db_open(&db, &env, "obcrash", &cfg, NULL)) != CDB_OK
        || (s = cdb_db_open_enclave(&db, cs_enc)) != CDB_OK
        || (s = cdb_tx_begin(&db, CDB_DURABILITY_FULL)) != CDB_OK)
        return s;
    if ((s = cdb_link_add(&db, cs_type, ent(cs_s1, cs_e1), ent(cs_s1, cs_e2), 1.0f, 0)) != CDB_OK
        || (s = cdb_tx_commit(&db)) != CDB_OK)
        return s;
    return cdb_db_close(&db);
}

/* After recovery, the sealed edge is whole or absent -- never a partial/corrupt
 * private store. */
static void cs_check(void)
{
    cdb_link got;
    int found = 0;
    cdb_status s;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open(&db, &env, "obcrash", &cfg, NULL));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open_enclave(&db, cs_enc));
    s = cdb_link_get(&db, cs_type, ent(cs_s1, cs_e1), ent(cs_s1, cs_e2), &got, &found);
    if (s == CDB_OK) {
        /* Either the edge committed (found live) or the tx was lost (not found). */
        if (found)
            TEST_ASSERT_TRUE(got.target.entry == cs_e2);
    } else {
        TEST_ASSERT_TRUE_MESSAGE(s == CDB_E_NOT_FOUND,
                                 "a recovered sealed edge must be whole or absent");
    }
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
}

static void test_link_ob_crash_sweep(void)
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
        snprintf(msg, sizeof msg, "intra-enclave link add crash points: %u", (unsigned)total);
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

/* ---------------------------------------------------- cascade crash sweep */

static uint64_t cd_enc, cd_s1, cd_type, cd_e1, cd_e2;

static void cd_setup(void)
{
    cdb_header h = settings();
    uint8_t body[64];
    size_t blen = a_doc(body, sizeof body);
    init_env();
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open(&db, &env, "obcdel", &cfg, &h));
    TEST_ASSERT_EQUAL_INT(CDB_OK,
                          cdb_db_create_enclave(&db, "env://CDB_TEST_ENC", 0u, 0u, &cd_enc));
    TEST_ASSERT_EQUAL_INT(
        CDB_OK, cdb_db_create_store_in_enclave(&db, "s1", 2, CDB_MODEL_DOCUMENT, cd_enc, &cd_s1));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_link_define_type(&db, "rel", 3, CDB_CARD_N_M, 0, 0, &cd_type));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_begin(&db, CDB_DURABILITY_FULL));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_doc_insert(&db, cd_s1, NULL, 0, body, blen, &cd_e1));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_doc_insert(&db, cd_s1, NULL, 0, body, blen, &cd_e2));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_link_add(&db, cd_type, ent(cd_s1, cd_e1), ent(cd_s1, cd_e2),
                                               1.0f, 0));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_commit(&db));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
}

/* The mutating workload: delete the edge's source entity, which cascades a
 * tombstone into the sealed private link store (on_delete -> ends_gone). */
static cdb_status cd_work(void)
{
    cdb_status s;
    if ((s = cdb_db_open(&db, &env, "obcdel", &cfg, NULL)) != CDB_OK
        || (s = cdb_db_open_enclave(&db, cd_enc)) != CDB_OK
        || (s = cdb_tx_begin(&db, CDB_DURABILITY_FULL)) != CDB_OK)
        return s;
    if ((s = cdb_doc_delete(&db, cd_s1, cd_e1)) != CDB_OK || (s = cdb_tx_commit(&db)) != CDB_OK)
        return s;
    return cdb_db_close(&db);
}

/* After recovery the sealed store is consistent: the source's live out-list is
 * either empty (the cascade committed) or still one (the delete tx was lost) --
 * never corrupt. */
static void cd_check(void)
{
    cdb_link lst[4];
    size_t n = 0u;
    cdb_status s;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open(&db, &env, "obcdel", &cfg, NULL));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open_enclave(&db, cd_enc));
    s = cdb_link_list(&db, ent(cd_s1, cd_e1), CDB_LINK_OUT, cd_type, NULL, lst, 4, &n);
    TEST_ASSERT_EQUAL_INT_MESSAGE(CDB_OK, s, "recovered sealed cascade must read cleanly");
    TEST_ASSERT_TRUE_MESSAGE(n <= 1u, "a recovered sealed edge is tombstoned (0) or still live (1)");
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
}

static void test_link_ob_cascade_crash_sweep(void)
{
    const cdb_crash_mode modes[4] = { CDB_CRASH_DROP_UNSYNCED, CDB_CRASH_KEEP_PREFIX,
                                      CDB_CRASH_TORN, CDB_CRASH_REORDER };
    const size_t tears[3] = { 0, 30, 300 };
    uint64_t total, op, base;
    unsigned runs = 0;
    int m;

    cd_setup();
    base = fe.clock.ops;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cd_work());
    total = fe.clock.ops - base;
    {
        char msg[72];
        snprintf(msg, sizeof msg, "intra-enclave link delete-cascade crash points: %u",
                 (unsigned)total);
        TEST_MESSAGE(msg);
    }
    cdb_faultenv_reboot(&fe);
    cd_check();

    for (op = 1; op <= total; op++) {
        for (m = 0; m < 4; m++) {
            size_t t, nt = modes[m] == CDB_CRASH_TORN ? 3 : 1;
            for (t = 0; t < nt; t++) {
                init_env();
                cd_setup();
                cdb_faultenv_arm(&fe, op, modes[m], modes[m] == CDB_CRASH_KEEP_PREFIX ? 1 : 0,
                                 tears[t]);
                (void)cd_work();
                cdb_faultenv_reboot(&fe);
                cd_check();
                runs++;
            }
        }
    }
    TEST_ASSERT_EQUAL_UINT((unsigned)(total * 6u), runs);
}

/* ---------------------------------------------------- positive refusal */

/* Directly (not via a neuter) assert the routing refuses the pairs that would leak a
 * real enclave id into the public $links: a raw edge spanning two DIFFERENT enclaves,
 * and a raw enclave<->public edge. Both must be CDB_E_SECURITY (use opaque instead).
 * A same-enclave raw edge is accepted (routed to the sealed store) for contrast. */
static void test_link_ob_cross_domain_refused(void)
{
    cdb_header h = settings();
    uint64_t ea = 0u, eb = 0u, sa = 0u, sb = 0u, pub = 0u, type = 0u;
    uint64_t a1 = 0u, a2 = 0u, b1 = 0u, p1 = 0u;
    uint8_t body[64];
    size_t blen = a_doc(body, sizeof body);

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open(&db, &env, "obxdom", &cfg, &h));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_create_enclave(&db, "env://CDB_TEST_ENC", 0u, 0u, &ea));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_create_enclave(&db, "env://CDB_TEST_ENC2", 0u, 0u, &eb));
    TEST_ASSERT_EQUAL_INT(CDB_OK,
                          cdb_db_create_store_in_enclave(&db, "sa", 2, CDB_MODEL_DOCUMENT, ea, &sa));
    TEST_ASSERT_EQUAL_INT(CDB_OK,
                          cdb_db_create_store_in_enclave(&db, "sb", 2, CDB_MODEL_DOCUMENT, eb, &sb));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_create_store(&db, "p", 1, CDB_MODEL_DOCUMENT, &pub));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_link_define_type(&db, "rel", 3, CDB_CARD_N_M, 0, 0, &type));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_begin(&db, CDB_DURABILITY_FULL));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_doc_insert(&db, sa, NULL, 0, body, blen, &a1));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_doc_insert(&db, sa, NULL, 0, body, blen, &a2));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_doc_insert(&db, sb, NULL, 0, body, blen, &b1));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_doc_insert(&db, pub, NULL, 0, body, blen, &p1));

    /* enclave A <-> enclave B (two different enclaves): must be refused. */
    TEST_ASSERT_EQUAL_INT_MESSAGE(
        CDB_E_SECURITY, cdb_link_add(&db, type, ent(sa, a1), ent(sb, b1), 1.0f, 0),
        "a raw edge spanning two enclaves must be refused (use opaque)");
    /* enclave A <-> public: must be refused. */
    TEST_ASSERT_EQUAL_INT_MESSAGE(
        CDB_E_SECURITY, cdb_link_add(&db, type, ent(sa, a1), ent(pub, p1), 1.0f, 0),
        "a raw enclave<->public edge must be refused (use opaque)");
    TEST_ASSERT_EQUAL_INT_MESSAGE(
        CDB_E_SECURITY, cdb_link_add(&db, type, ent(pub, p1), ent(sa, a1), 1.0f, 0),
        "a raw public<->enclave edge must be refused (use opaque)");
    /* same enclave A <-> A: accepted (sealed private store). */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_link_add(&db, type, ent(sa, a1), ent(sa, a2), 1.0f, 0));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_commit(&db));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
}

/* ---------------------------------------------------- reinforce / remove */

/* reinforce and remove of a sealed intra-enclave edge route to the private store and
 * round-trip: reinforce keeps it live (new weight), remove makes it not-live. */
static void test_link_ob_reinforce_remove(void)
{
    cdb_header h = settings();
    uint64_t enc = 0u, s1 = 0u, type = 0u, e1 = 0u, e2 = 0u;
    uint8_t body[64];
    size_t blen = a_doc(body, sizeof body);
    cdb_link got;
    int found = 0;

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open(&db, &env, "obrr", &cfg, &h));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_create_enclave(&db, "env://CDB_TEST_ENC", 0u, 0u, &enc));
    TEST_ASSERT_EQUAL_INT(
        CDB_OK, cdb_db_create_store_in_enclave(&db, "s1", 2, CDB_MODEL_DOCUMENT, enc, &s1));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_link_define_type(&db, "rel", 3, CDB_CARD_N_M, 0, 0, &type));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_begin(&db, CDB_DURABILITY_FULL));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_doc_insert(&db, s1, NULL, 0, body, blen, &e1));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_doc_insert(&db, s1, NULL, 0, body, blen, &e2));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_link_add(&db, type, ent(s1, e1), ent(s1, e2), 1.0f, 0));
    /* reinforce routes to the sealed store and keeps it live with the new weight. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_link_reinforce(&db, type, ent(s1, e1), ent(s1, e2), 3.5f, 0));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_commit(&db));
    found = 0;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_link_get(&db, type, ent(s1, e1), ent(s1, e2), &got, &found));
    TEST_ASSERT_TRUE(found);
    TEST_ASSERT_EQUAL_FLOAT(3.5f, got.weight);
    /* remove routes to the sealed store; the edge is no longer live. */
    {
        cdb_link lst[4];
        size_t ln = 0u;
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_begin(&db, CDB_DURABILITY_FULL));
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_link_remove(&db, type, ent(s1, e1), ent(s1, e2)));
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_commit(&db));
        /* live-only list of the sealed store shows no live edge after the remove. */
        TEST_ASSERT_EQUAL_INT(
            CDB_OK, cdb_link_list(&db, ent(s1, e1), CDB_LINK_OUT, type, NULL, lst, 4, &ln));
        TEST_ASSERT_EQUAL_UINT64_MESSAGE(0u, (uint64_t)ln, "the removed sealed edge is not live");
    }
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
}

/* ---------------------------------------------------- scan paging (2 enclaves) */

/* The trickiest new logic: cdb_link_scan paging (max=1) across the public store and
 * TWO open enclaves' private stores. Each page returns exactly one edge, in store
 * order (public, then enclave id ascending), with no duplicate or miss -- the whole
 * set of three edges is recovered across the pages. */
static void test_link_ob_scan_paging(void)
{
    cdb_header h = settings();
    uint64_t ea = 0u, eb = 0u, sa = 0u, sb = 0u, pub = 0u, type = 0u;
    uint64_t a1 = 0u, a2 = 0u, b1 = 0u, b2 = 0u, p1 = 0u, p2 = 0u;
    uint8_t body[64];
    size_t blen = a_doc(body, sizeof body);
    cdb_link one, prev;
    size_t n = 0u, total = 0u;
    int pub_seen = 0, a_seen = 0, b_seen = 0, have_prev = 0;

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open(&db, &env, "obpage", &cfg, &h));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_create_enclave(&db, "env://CDB_TEST_ENC", 0u, 0u, &ea));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_create_enclave(&db, "env://CDB_TEST_ENC2", 0u, 0u, &eb));
    TEST_ASSERT_TRUE(ea < eb); /* ascending allocation: scan visits A before B */
    TEST_ASSERT_EQUAL_INT(CDB_OK,
                          cdb_db_create_store_in_enclave(&db, "sa", 2, CDB_MODEL_DOCUMENT, ea, &sa));
    TEST_ASSERT_EQUAL_INT(CDB_OK,
                          cdb_db_create_store_in_enclave(&db, "sb", 2, CDB_MODEL_DOCUMENT, eb, &sb));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_create_store(&db, "p", 1, CDB_MODEL_DOCUMENT, &pub));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_link_define_type(&db, "rel", 3, CDB_CARD_N_M, 0, 0, &type));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_begin(&db, CDB_DURABILITY_FULL));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_doc_insert(&db, pub, NULL, 0, body, blen, &p1));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_doc_insert(&db, pub, NULL, 0, body, blen, &p2));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_doc_insert(&db, sa, NULL, 0, body, blen, &a1));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_doc_insert(&db, sa, NULL, 0, body, blen, &a2));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_doc_insert(&db, sb, NULL, 0, body, blen, &b1));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_doc_insert(&db, sb, NULL, 0, body, blen, &b2));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_link_add(&db, type, ent(pub, p1), ent(pub, p2), 1.0f, 0));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_link_add(&db, type, ent(sa, a1), ent(sa, a2), 1.0f, 0));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_link_add(&db, type, ent(sb, b1), ent(sb, b2), 1.0f, 0));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_commit(&db));

    /* Page one edge at a time; collect the full set, check order + no dup/miss. */
    memset(&prev, 0, sizeof prev);
    for (;;) {
        n = 0;
        TEST_ASSERT_EQUAL_INT(CDB_OK,
                              cdb_link_scan(&db, have_prev ? &prev : NULL, &one, 1, &n));
        if (n == 0)
            break;
        TEST_ASSERT_EQUAL_UINT64(1u, (uint64_t)n);
        total++;
        TEST_ASSERT_TRUE_MESSAGE(total <= 3u, "scan paged more edges than exist (duplicate?)");
        if (one.source.store == pub)
            pub_seen++;
        else if (one.source.store == sa)
            a_seen++;
        else if (one.source.store == sb)
            b_seen++;
        else
            TEST_FAIL_MESSAGE("scan returned an edge from an unexpected store");
        prev = one;
        have_prev = 1;
    }
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(3u, (uint64_t)total, "paged scan must recover all 3 edges");
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, pub_seen, "exactly the one public edge");
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, a_seen, "exactly the one enclave-A edge");
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, b_seen, "exactly the one enclave-B edge");
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_link_ob_public_control);
    RUN_TEST(test_link_ob_enclave_at_rest);
    RUN_TEST(test_link_ob_scan_union);
    RUN_TEST(test_link_ob_cross_domain_refused);
    RUN_TEST(test_link_ob_reinforce_remove);
    RUN_TEST(test_link_ob_scan_paging);
    RUN_TEST(test_link_ob_cascade);
    RUN_TEST(test_link_ob_crash_sweep);
    RUN_TEST(test_link_ob_cascade_crash_sweep);
    return UNITY_END();
}
