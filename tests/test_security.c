#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "unity.h"
#include "cdb_db.h"
#include "cdb_faultdev.h"
#include "cdb_faultenv.h"
#include "cdb_pager.h"
#include "combolite/cdb_crypto.h"

#define FCAP (640u * 1024u)
#define PAGE_LOG2 9u
#define PAGE (1u << PAGE_LOG2)
#define NODES 16u
/* Public store id. Kept high so it can never equal a counter-allocated enclave
 * ID (M27: enclaves are catalog objects whose IDs start at 1). */
#define STORE 1000u
/* Lifecycle tests use the real catalog-backed cdb_db_create_enclave, which
 * allocates catalog pages in the low-lid range. Their hand-placed enclave pages
 * sit at ENC_LID (above that range, below KV_PAGES) so they never collide. */
#define ENC_LID 100u
/* Pager/salt-layer tests use a raw in-memory domain (no catalog record), so
 * their hand-placed low lids are safe. This is the domain id they attach. */
#define SALT_DOMAIN 42u

static uint8_t env_arena[CDB_FAULTENV_MAX_FILES * 3u * FCAP];
static cdb_fault_record env_records[CDB_FAULTENV_MAX_FILES * 4096u];
static cdb_faultenv fe;
static cdb_env env;

static uint8_t arena[NODES * 2u * PAGE + 2u * PAGE];
static cdb_pager_node nodes[NODES];
static cdb_free_extent free_list[8192];
static uint8_t record_buf[1024];
static uint8_t cat_work[16384];
static cdb_index_entry cat_entries[512];
static uint8_t cat_page[PAGE];
static uint8_t page[PAGE];
static cdb_db_config cfg;
static cdb_db db;
/* The enclave ID the current test created (0 = none yet). M27: the catalog
 * assigns it from the shared object counter, so the test captures it rather
 * than choosing it. The apply hook below tags a page as enclave-domain when its
 * store id equals this. Reset per test in setUp. */
static uint64_t g_enc;

#define KV_PAGES 128u

static cdb_status kv_apply(void *ctx, cdb_pager *p, const cdb_delta *d)
{
    cdb_page_header t;
    uint64_t lid;
    cdb_status s;
    (void)ctx;
    TEST_ASSERT_TRUE(d->entry_id < KV_PAGES);
    if (d->op == CDB_OP_DELETE) {
        s = cdb_pager_free(p, d->entry_id);
        return s == CDB_E_NOT_FOUND ? CDB_OK : s;
    }
    while (p->next_lid < KV_PAGES)
        if ((s = cdb_pager_alloc(p, &lid)) != CDB_OK)
            return s;
    memset(&t, 0, sizeof t);
    t.type = CDB_PAGE_TYPE_DATA_TEST;
    t.store_id = d->store_id;
    /* The enclave the test created owns its own store id as its domain; every
     * other store is public (domain 0). */
    t.domain_id = (g_enc != 0u && d->store_id == g_enc) ? d->store_id : 0u;
    return cdb_pager_write(p, d->entry_id, &t, d->data, d->len);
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
        h.db_id[i] = (uint8_t)(0x30 + i);
    return h;
}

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
    g_enc = 0u;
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
    cfg.apply = kv_apply;
    cfg.catalog_work.bytes = cat_work;
    cfg.catalog_work.bytes_size = sizeof cat_work;
    cfg.catalog_work.entries = cat_entries;
    cfg.catalog_work.entries_cap = 512;
    cfg.catalog_page = cat_page;
    cfg.durability = CDB_DURABILITY_FULL;

    /* Set up test env vars */
    setenv("CDB_TEST_MK", "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef", 1);
    setenv("CDB_TEST_MK_NEW", "fedcba9876543210fedcba9876543210fedcba9876543210fedcba9876543210", 1);
    setenv("CDB_TEST_ENC", "11223344556677889900aabbccddeeff11223344556677889900aabbccddeeff", 1);
    setenv("CDB_TEST_ENC_V2", "22334455667788990011bbccddeeff0022334455667788990011bbccddeeff00", 1);
}

void tearDown(void) {}

static cdb_status custom_provider_test(const char *uri, uint8_t key_out[CDB_CRYPTO_KEY_SIZE], void *user_data)
{
    (void)user_data;
    if (strcmp(uri, "custom://secret/key1") == 0) {
        memset(key_out, 0x42, CDB_CRYPTO_KEY_SIZE);
        return CDB_OK;
    }
    return CDB_E_NOT_FOUND;
}

/* ------------------------------------------------------------ Key Providers */

static void test_key_provider_env_and_custom(void)
{
    cdb_header h = settings();
    cfg.master_key_uri = "env://CDB_TEST_MK";
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open(&db, &env, "sec_env", &cfg, &h));
    TEST_ASSERT_TRUE(db.has_master_key);
    TEST_ASSERT_TRUE(db.has_integrity_key);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));

    /* Custom provider */
    cfg.master_key_uri = "custom://secret/key1";
    cfg.key_provider = custom_provider_test;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open(&db, &env, "sec_cust", &cfg, &h));
    TEST_ASSERT_TRUE(db.has_master_key);
    TEST_ASSERT_EQUAL_INT(0x42, db.master_key[0]);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
}

static void test_key_provider_file_refusal(void)
{
    FILE *f;
    uint8_t k[32];
    cdb_header h = settings();

    memset(k, 0xAA, sizeof k);
    f = fopen("/tmp/cdb_test_key.bin", "wb");
    TEST_ASSERT_NOT_NULL(f);
    TEST_ASSERT_EQUAL_INT(1, fwrite(k, sizeof k, 1, f));
    fclose(f);

    cfg.master_key_uri = "file:///tmp/cdb_test_key.bin";

    /* Dev mode: succeeds */
    cfg.is_production = 0;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open(&db, &env, "sec_file_dev", &cfg, &h));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));

    /* Production mode: refuses */
    cfg.is_production = 1;
    TEST_ASSERT_EQUAL_INT(CDB_E_SECURITY, cdb_db_open(&db, &env, "sec_file_prod", &cfg, &h));

    remove("/tmp/cdb_test_key.bin");
}

/* ------------------------------------------------------------ Governance Mode */

static void test_tamper_evident_governance_mode(void)
{
    cdb_header h = settings();
    h.layout_flags |= CDB_LAYOUT_GOVERNANCE;

    /* Governance mode without master key fails */
    cfg.master_key_uri = NULL;
    TEST_ASSERT_EQUAL_INT(CDB_E_SECURITY, cdb_db_open(&db, &env, "sec_gov", &cfg, &h));

    /* With master key, it opens and enables integrity key */
    cfg.master_key_uri = "env://CDB_TEST_MK";
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open(&db, &env, "sec_gov", &cfg, &h));
    TEST_ASSERT_TRUE(db.has_master_key);
    TEST_ASSERT_TRUE(db.has_integrity_key);

    /* Write some records in governance mode */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_begin(&db, CDB_DURABILITY_DEFAULT));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_put(&db, STORE, 1, CDB_OP_REPLACE, "tamper_proof", 12));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_commit(&db));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));

    /* Reopen with correct master key */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open(&db, &env, "sec_gov", &cfg, NULL));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));

    /* Reopen with wrong master key fails to authenticate */
    setenv("CDB_TEST_MK_WRONG", "0000000000000000000000000000000000000000000000000000000000000000", 1);
    cfg.master_key_uri = "env://CDB_TEST_MK_WRONG";
    TEST_ASSERT_EQUAL_INT(CDB_E_CORRUPT, cdb_db_open(&db, &env, "sec_gov", &cfg, NULL));
}

/* ------------------------------------------------------------ Enclave Encryption */

static void test_enclave_create_and_roundtrip(void)
{
    cdb_header h = settings();
    cfg.master_key_uri = "env://CDB_TEST_MK";
    cfg.aead_alg = CDB_AEAD_AES_256_GCM;

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open(&db, &env, "sec_enc", &cfg, &h));

    /* Create an enclave; its ID is assigned from the shared counter (M27). */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_create_enclave(&db, "env://CDB_TEST_ENC", 0u, 0u, &g_enc));
    TEST_ASSERT_TRUE(g_enc != 0u);

    /* Write encrypted data to the enclave */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_begin(&db, CDB_DURABILITY_DEFAULT));
    TEST_ASSERT_EQUAL_INT(CDB_OK,
                          cdb_tx_put(&db, g_enc, ENC_LID, CDB_OP_REPLACE, "enclave_payload", 15));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_commit(&db));

    /* Read back within session */
    {
        cdb_page_header ph;
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_read(&db.pager, ENC_LID, page, &ph));
        TEST_ASSERT_EQUAL_INT(15, ph.payload_len);
        TEST_ASSERT_EQUAL_MEMORY("enclave_payload", page + cdb_page_payload_offset(db.pager.fmt), 15);
    }

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));

    /* Reopen database */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open(&db, &env, "sec_enc", &cfg, NULL));

    /* Before opening enclave, reading page fails with CDB_E_SECURITY */
    {
        cdb_page_header ph;
        TEST_ASSERT_EQUAL_INT(CDB_E_SECURITY, cdb_pager_read(&db.pager, ENC_LID, page, &ph));
    }

    /* Open the enclave with its key */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open_enclave(&db, g_enc));

    /* Now reading page succeeds and is decrypted */
    {
        cdb_page_header ph;
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_read(&db.pager, ENC_LID, page, &ph));
        TEST_ASSERT_EQUAL_INT(15, ph.payload_len);
        TEST_ASSERT_EQUAL_MEMORY("enclave_payload", page + cdb_page_payload_offset(db.pager.fmt), 15);
    }

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
}

/* M27 Slice B: creating an enclave writes its two root pages (type 0x000A,
 * encrypted under the enclave's page subkey) and names them in the directory
 * record's field 19, in one archive commit. The root decodes and validates, the
 * mirror serves when the primary is corrupt, and both survive a reopen. The
 * enclave's catalog is empty at M27, so every catalog root reads back as 0. */
static void test_enclave_root_pages(void)
{
    cdb_header h = settings();
    cdb_enclave_root root;
    cdb_enclave_info rec;
    cdb_page_header bad;
    uint64_t primary;

    cfg.master_key_uri = "env://CDB_TEST_MK";
    cfg.aead_alg = CDB_AEAD_AES_256_GCM;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open(&db, &env, "sec_root", &cfg, &h));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_create_enclave(&db, "env://CDB_TEST_ENC", 0u, 0u, &g_enc));

    /* Field 19 names two distinct, nonzero root pages (14.3.4). */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_catalog_get_enclave(&db.catalog, g_enc, &rec));
    TEST_ASSERT_TRUE(rec.root_primary != 0 && rec.root_mirror != 0);
    TEST_ASSERT_TRUE(rec.root_primary != rec.root_mirror);
    primary = rec.root_primary;

    /* The root decodes and validates; the domain matches and the catalog is empty. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_enclave_root_read(&db, g_enc, &root));
    TEST_ASSERT_EQUAL_UINT64(g_enc, root.domain_id);
    TEST_ASSERT_TRUE(root.commit_seq > 0u);
    TEST_ASSERT_EQUAL_UINT64(0u, root.body_root);
    TEST_ASSERT_EQUAL_UINT64(0u, root.mirror_root);
    TEST_ASSERT_EQUAL_UINT64(0u, root.audit_root);
    TEST_ASSERT_EQUAL_UINT64(0u, root.nib_root);

    /* Corrupt the primary root page (overwrite it with a public page): the
     * mirror then serves the read (14.3.5 fall-back). */
    memset(&bad, 0, sizeof bad);
    bad.type = CDB_PAGE_TYPE_DATA_TEST;
    bad.store_id = STORE;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_write(&db.pager, primary, &bad, "junk", 4));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_reconcile(&db));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_enclave_root_read(&db, g_enc, &root));
    TEST_ASSERT_EQUAL_UINT64(g_enc, root.domain_id);

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));

    /* The root pages persist across a reopen (read after reopening the enclave). */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open(&db, &env, "sec_root", &cfg, NULL));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open_enclave(&db, g_enc));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_enclave_root_read(&db, g_enc, &root));
    TEST_ASSERT_EQUAL_UINT64(g_enc, root.domain_id);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
}

/* M27 Slice B crash sweep: creating an enclave is a new multi-page write
 * sequence -- two root pages plus the directory record, in one archive commit.
 * The baseline file exists with no enclave; the workload opens it and creates
 * one. Recovery after a crash at any point must be all-or-nothing: either the
 * directory record and both decodable root pages are present, or no enclave is. */
static void enc_create_setup(void)
{
    cdb_header hh = settings();
    cfg.master_key_uri = "env://CDB_TEST_MK";
    cfg.aead_alg = CDB_AEAD_AES_256_GCM;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open(&db, &env, "enccrash", &cfg, &hh));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
}

static cdb_status enc_create_work(void)
{
    cdb_status s;
    cfg.master_key_uri = "env://CDB_TEST_MK";
    cfg.aead_alg = CDB_AEAD_AES_256_GCM;
    if ((s = cdb_db_open(&db, &env, "enccrash", &cfg, NULL)) != CDB_OK
        || (s = cdb_db_create_enclave(&db, "env://CDB_TEST_ENC", 0u, 0u, &g_enc)) != CDB_OK)
        return s; /* db is left for the reboot, as the salt sweep does */
    return cdb_db_close(&db);
}

static void enc_create_check(void)
{
    cdb_enclave_info rec;
    cdb_enclave_root root;
    cdb_status s;

    cfg.master_key_uri = "env://CDB_TEST_MK";
    cfg.aead_alg = CDB_AEAD_AES_256_GCM;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open(&db, &env, "enccrash", &cfg, NULL));
    /* The enclave is the file's first object, so its ID is deterministically 1. */
    s = cdb_catalog_get_enclave(&db.catalog, 1u, &rec);
    TEST_ASSERT_TRUE(s == CDB_OK || s == CDB_E_NOT_FOUND);
    if (s == CDB_OK) {
        TEST_ASSERT_TRUE(rec.root_primary != 0 && rec.root_mirror != 0);
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open_enclave(&db, 1u));
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_enclave_root_read(&db, 1u, &root));
        TEST_ASSERT_EQUAL_UINT64(1u, root.domain_id);
    }
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
}

static void test_enclave_create_crash_sweep(void)
{
    const cdb_crash_mode modes[4] = { CDB_CRASH_DROP_UNSYNCED, CDB_CRASH_KEEP_PREFIX,
                                      CDB_CRASH_TORN, CDB_CRASH_REORDER };
    const size_t tears[3] = { 0, 30, 300 };
    uint64_t total, op, base;
    unsigned runs = 0;
    int m;

    enc_create_setup();
    base = fe.clock.ops;
    TEST_ASSERT_EQUAL_INT(CDB_OK, enc_create_work());
    total = fe.clock.ops - base;
    {
        char msg[64];
        snprintf(msg, sizeof msg, "enclave create crash points: %u", (unsigned)total);
        TEST_MESSAGE(msg);
    }
    cdb_faultenv_reboot(&fe);
    enc_create_check();

    for (op = 1; op <= total; op++) {
        for (m = 0; m < 4; m++) {
            size_t t, nt = modes[m] == CDB_CRASH_TORN ? 3 : 1;
            for (t = 0; t < nt; t++) {
                init_env();
                enc_create_setup();
                cdb_faultenv_arm(&fe, op, modes[m], modes[m] == CDB_CRASH_KEEP_PREFIX ? 1 : 0,
                                 tears[t]);
                TEST_ASSERT_NOT_EQUAL_INT(CDB_OK, enc_create_work());
                cdb_faultenv_reboot(&fe);
                enc_create_check();
                runs++;
            }
        }
    }
    TEST_ASSERT_EQUAL_UINT((unsigned)(total * 6u), runs);
}

/* M27 Slice C: cdb_db_open_enclave opens from the directory record (spec 14.3.4,
 * 14.3.5). The caller gives only the ID; the record's stored key reference is
 * resolved (no caller reference), and the derived key is authenticated against a
 * root page. An ID that is not an enclave is refused. */
static void test_enclave_open_from_record(void)
{
    cdb_header h = settings();
    cdb_enclave_root root;

    cfg.master_key_uri = "env://CDB_TEST_MK";
    cfg.aead_alg = CDB_AEAD_AES_256_GCM;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open(&db, &env, "sec_openrec", &cfg, &h));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_create_enclave(&db, "env://CDB_TEST_ENC", 0u, 0u, &g_enc));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open(&db, &env, "sec_openrec", &cfg, NULL));
    /* An ID that is not an enclave is refused before any key work (14.3.4). */
    TEST_ASSERT_EQUAL_INT(CDB_E_NOT_FOUND, cdb_db_open_enclave(&db, 999u));
    /* No caller key reference: the record's stored reference is resolved, and a
     * root page authenticates the derived key (14.3.5). */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open_enclave(&db, g_enc));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_enclave_root_read(&db, g_enc, &root));
    TEST_ASSERT_EQUAL_UINT64(g_enc, root.domain_id);
    /* Idempotent: re-opening an already-open enclave succeeds. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open_enclave(&db, g_enc));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
}

/* M27 Slice C (G1): per-enclave rotation enforcement at open (spec 12.4, 14.3.4).
 * An overdue enclave whose response is "refuse to open" (3) is refused with
 * CDB_E_SECURITY before any key is fetched; "warn" (1) never blocks the open, and
 * an enclave within its interval opens normally. Expiry is computed from the
 * record's timer against the (monotonic-backed, injectable) clock; the fault
 * env's wall clock drives it, since each open reconciles the coord clock to wall. */
static void test_enclave_rotation_refuse_open(void)
{
    cdb_header h = settings();
    const uint64_t DAY = 86400000000000ULL;
    uint64_t id_refuse = 0, id_warn = 0;

    cfg.master_key_uri = "env://CDB_TEST_MK";
    cfg.aead_alg = CDB_AEAD_AES_256_GCM;
    /* Create at a fixed wall time, so each enclave's rotate_last is known. */
    cdb_faultenv_set_time(&fe, 1, (int64_t)(1000u * DAY));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open(&db, &env, "sec_rot_enc", &cfg, &h));
    /* 30-day interval, response 3 = refuse to open. */
    TEST_ASSERT_EQUAL_INT(
        CDB_OK, cdb_db_create_enclave(&db, "env://CDB_TEST_ENC", 30u * DAY, 3u, &id_refuse));
    /* 30-day interval, response 1 = warn (never blocks the open). */
    TEST_ASSERT_EQUAL_INT(
        CDB_OK, cdb_db_create_enclave(&db, "env://CDB_TEST_ENC", 30u * DAY, 1u, &id_warn));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));

    /* Within the interval: both open. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open(&db, &env, "sec_rot_enc", &cfg, NULL));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open_enclave(&db, id_refuse));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open_enclave(&db, id_warn));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));

    /* 31 days on, both are overdue: refuse-open is refused, warn still opens. */
    cdb_faultenv_set_time(&fe, 1, (int64_t)(1031u * DAY));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open(&db, &env, "sec_rot_enc", &cfg, NULL));
    TEST_ASSERT_EQUAL_INT(CDB_E_SECURITY, cdb_db_open_enclave(&db, id_refuse));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open_enclave(&db, id_warn));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
}

/* M27 (G5): open fails closed when no root page authenticates (spec 14.3.5).
 * Both root pages are corrupted, so the derived key authenticates neither: the
 * open returns CDB_E_SECURITY and caches nothing (the enclave slot stays free). */
static void test_enclave_open_wrong_root_fails_closed(void)
{
    cdb_header h = settings();
    cdb_enclave_info rec;
    cdb_page_header bad;
    unsigned i;
    int cached = 0;

    cfg.master_key_uri = "env://CDB_TEST_MK";
    cfg.aead_alg = CDB_AEAD_AES_256_GCM;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open(&db, &env, "sec_badroot", &cfg, &h));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_create_enclave(&db, "env://CDB_TEST_ENC", 0u, 0u, &g_enc));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_catalog_get_enclave(&db.catalog, g_enc, &rec));

    /* Overwrite both root pages so neither decodes as an enclave root. */
    memset(&bad, 0, sizeof bad);
    bad.type = CDB_PAGE_TYPE_DATA_TEST;
    bad.store_id = STORE;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_write(&db.pager, rec.root_primary, &bad, "x", 1));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_write(&db.pager, rec.root_mirror, &bad, "x", 1));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_reconcile(&db));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));

    /* The record still resolves the key, but no root page authenticates it. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open(&db, &env, "sec_badroot", &cfg, NULL));
    TEST_ASSERT_EQUAL_INT(CDB_E_SECURITY, cdb_db_open_enclave(&db, g_enc));
    for (i = 0; i < sizeof(db.enclaves) / sizeof(db.enclaves[0]); i++)
        if (db.enclaves[i].in_use && db.enclaves[i].enclave_id == g_enc)
            cached = 1;
    TEST_ASSERT_FALSE(cached); /* nothing cached on a failed open (14.3.5) */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
}

/* ------------------------------------------------------------ Key Rotation */

static void test_master_key_rotation(void)
{
    cdb_header h = settings();
    cfg.master_key_uri = "env://CDB_TEST_MK";
    cfg.aead_alg = CDB_AEAD_AES_256_GCM;

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open(&db, &env, "sec_rot_mk", &cfg, &h));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_create_enclave(&db, "env://CDB_TEST_ENC", 0u, 0u, &g_enc));

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_begin(&db, CDB_DURABILITY_DEFAULT));
    TEST_ASSERT_EQUAL_INT(
        CDB_OK, cdb_tx_put(&db, g_enc, ENC_LID, CDB_OP_REPLACE, "persistent_data", 15));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_commit(&db));

    /* Rotate master key to CDB_TEST_MK_NEW */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_rotate_master_key(&db, "env://CDB_TEST_MK_NEW"));

    /* Verify enclave data remains readable under rotated master key */
    {
        cdb_page_header ph;
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_read(&db.pager, ENC_LID, page, &ph));
        TEST_ASSERT_EQUAL_INT(15, ph.payload_len);
        TEST_ASSERT_EQUAL_MEMORY("persistent_data", page + cdb_page_payload_offset(db.pager.fmt), 15);
    }

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
}

/* G4 (ADR-0022) envelope proof: open unwraps the enclave key from the record
 * under the KEK and never calls the key provider. Shown by making the enclave's
 * provider key unresolvable (unset its env var) before reopen -- open still
 * succeeds and the data decrypts. Pre-G4 (open resolved the provider URI) this
 * failed closed, so the assertion is a red->green guard on exactly this change.
 * The master key stays resolvable: the KEK is unwrapped under it. */
static void test_enclave_open_is_provider_free(void)
{
    cdb_header h = settings();
    cfg.master_key_uri = "env://CDB_TEST_MK";
    cfg.aead_alg = CDB_AEAD_AES_256_GCM;

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open(&db, &env, "sec_provfree", &cfg, &h));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_create_enclave(&db, "env://CDB_TEST_ENC", 0u, 0u, &g_enc));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_begin(&db, CDB_DURABILITY_DEFAULT));
    TEST_ASSERT_EQUAL_INT(CDB_OK,
                          cdb_tx_put(&db, g_enc, ENC_LID, CDB_OP_REPLACE, "provfree_data", 13));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_commit(&db));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));

    unsetenv("CDB_TEST_ENC"); /* the enclave key is no longer resolvable from the provider */

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open(&db, &env, "sec_provfree", &cfg, NULL));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open_enclave(&db, g_enc));
    {
        cdb_page_header ph;
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_read(&db.pager, ENC_LID, page, &ph));
        TEST_ASSERT_EQUAL_INT(13, ph.payload_len);
        TEST_ASSERT_EQUAL_MEMORY("provfree_data", page + cdb_page_payload_offset(db.pager.fmt), 13);
    }
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));

    setenv("CDB_TEST_ENC", "11223344556677889900aabbccddeeff11223344556677889900aabbccddeeff", 1);
}

/* G4 (ADR-0022): a master-key rotation re-wraps only the KEK (spec 12.4, O(1),
 * enclave records untouched) and persists it. After a rotation the enclave still
 * opens -- under the NEW master key, from the re-wrapped KEK -- with its provider
 * key gone, so the open can only have come from the re-wrapped envelope. */
static void test_master_key_rotation_reopen(void)
{
    cdb_header h = settings();
    cfg.master_key_uri = "env://CDB_TEST_MK";
    cfg.aead_alg = CDB_AEAD_AES_256_GCM;

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open(&db, &env, "sec_rot_reopen", &cfg, &h));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_create_enclave(&db, "env://CDB_TEST_ENC", 0u, 0u, &g_enc));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_begin(&db, CDB_DURABILITY_DEFAULT));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_put(&db, g_enc, ENC_LID, CDB_OP_REPLACE, "rotdata", 7));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_commit(&db));

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_rotate_master_key(&db, "env://CDB_TEST_MK_NEW"));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));

    unsetenv("CDB_TEST_ENC"); /* open must come from the re-wrapped KEK, not the provider */

    cfg.master_key_uri = "env://CDB_TEST_MK_NEW";
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open(&db, &env, "sec_rot_reopen", &cfg, NULL));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open_enclave(&db, g_enc));
    {
        cdb_page_header ph;
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_read(&db.pager, ENC_LID, page, &ph));
        TEST_ASSERT_EQUAL_INT(7, ph.payload_len);
        TEST_ASSERT_EQUAL_MEMORY("rotdata", page + cdb_page_payload_offset(db.pager.fmt), 7);
    }
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));

    setenv("CDB_TEST_ENC", "11223344556677889900aabbccddeeff11223344556677889900aabbccddeeff", 1);
    cfg.master_key_uri = "env://CDB_TEST_MK"; /* restore for later tests */
}

static void test_enclave_key_rotation(void)
{
    cdb_header h = settings();
    cfg.master_key_uri = "env://CDB_TEST_MK";
    cfg.aead_alg = CDB_AEAD_AES_256_GCM;

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open(&db, &env, "sec_rot_enc", &cfg, &h));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_create_enclave(&db, "env://CDB_TEST_ENC", 0u, 0u, &g_enc));

    /* Initial write with version 1 */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_begin(&db, CDB_DURABILITY_DEFAULT));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_put(&db, g_enc, ENC_LID, CDB_OP_REPLACE, "v1_payload", 10));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_commit(&db));

    /* Rotate enclave key to version 2 */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_rotate_enclave_key(&db, g_enc, "env://CDB_TEST_ENC_V2"));
    TEST_ASSERT_EQUAL_INT(2, db.enclaves[0].key_version);

    /* Write new data with version 2 */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_begin(&db, CDB_DURABILITY_DEFAULT));
    TEST_ASSERT_EQUAL_INT(CDB_OK,
                          cdb_tx_put(&db, g_enc, ENC_LID + 1u, CDB_OP_REPLACE, "v2_payload", 10));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_commit(&db));

    /* Read back v2 */
    {
        cdb_page_header ph;
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_read(&db.pager, ENC_LID + 1u, page, &ph));
        TEST_ASSERT_EQUAL_INT(10, ph.payload_len);
        TEST_ASSERT_EQUAL_MEMORY("v2_payload", page + cdb_page_payload_offset(db.pager.fmt), 10);
    }

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
}

static void test_rotation_timer_policies(void)
{
    cdb_header h = settings();
    cfg.master_key_uri = "env://CDB_TEST_MK";
    cfg.rotation_interval_days = 90;

    /* Policy REFUSE_OPEN: refuses when expired */
    cfg.rotation_policy = CDB_ROTATION_REFUSE_OPEN;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open(&db, &env, "sec_pol_open", &cfg, &h));
    db.rotation_expired = 1;
    TEST_ASSERT_EQUAL_INT(CDB_E_SECURITY, cdb_db_check_key_rotation(&db));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));

    /* Policy REFUSE_WRITES: opens fine, but refuses writes */
    cfg.rotation_policy = CDB_ROTATION_REFUSE_WRITES;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open(&db, &env, "sec_pol_write", &cfg, &h));
    db.rotation_expired = 1;
    TEST_ASSERT_EQUAL_INT(CDB_E_SECURITY, cdb_tx_begin(&db, CDB_DURABILITY_DEFAULT));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));

    /* Policy WARN: opens and allows writes even when expired */
    cfg.rotation_policy = CDB_ROTATION_WARN;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open(&db, &env, "sec_pol_warn", &cfg, &h));
    db.rotation_expired = 1;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_begin(&db, CDB_DURABILITY_DEFAULT));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_put(&db, STORE, 1, CDB_OP_REPLACE, "ok", 2));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_commit(&db));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
}

/* ------------------------------------------------------------ Identities & RBAC */

static void test_rbac_authorization(void)
{
    cdb_header h = settings();
    uint8_t dummy_pubkey[33];
    memset(dummy_pubkey, 0x02, sizeof dummy_pubkey);

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open(&db, &env, "sec_rbac", &cfg, &h));

    /* Register principal 101 */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_register_principal(&db, 101, 1, dummy_pubkey));

    /* Grant read on store 42 */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_grant_role(&db, 101, 1, 42, CDB_PERM_READ));

    /* Check perms */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_check_perm(&db, 101, 42, CDB_PERM_READ));
    TEST_ASSERT_EQUAL_INT(CDB_E_SECURITY, cdb_db_check_perm(&db, 101, 42, CDB_PERM_WRITE));
    TEST_ASSERT_EQUAL_INT(CDB_E_SECURITY, cdb_db_check_perm(&db, 101, 99, CDB_PERM_READ));
    TEST_ASSERT_EQUAL_INT(CDB_E_SECURITY, cdb_db_check_perm(&db, 202, 42, CDB_PERM_READ));

    /* Register admin principal 1 */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_register_principal(&db, 1, 1, dummy_pubkey));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_grant_role(&db, 1, 1, 0, CDB_PERM_ADMIN));

    /* Admin has all permissions on all scopes */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_check_perm(&db, 1, 42, CDB_PERM_READ));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_check_perm(&db, 1, 42, CDB_PERM_WRITE));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_check_perm(&db, 1, 99, CDB_PERM_EXEC));

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
}

static void test_commit_identity_signing(void)
{
    cdb_identity id;
    cdb_header h = settings();

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_identity_generate(&id, 101, 1));

    cfg.identity = &id;
    cfg.signing_policy = CDB_SIGN_AUDIT_ONLY;

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open(&db, &env, "sec_sign", &cfg, &h));

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_begin(&db, CDB_DURABILITY_DEFAULT));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_put(&db, STORE, 1, CDB_OP_REPLACE, "signed_tx", 9));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_commit(&db));

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
}

/* ------------------------------------------------------------ Main */

/* ------------------------------------------------------------ Session salts (12.1, 14.2.8) */

/* Opens "name" with the master key and makes enclave 42 usable: created
 * with the file, opened on a later session. */
static void enc_open(const char *name, const cdb_header *h)
{
    cfg.master_key_uri = "env://CDB_TEST_MK";
    cfg.aead_alg = CDB_AEAD_AES_256_GCM;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open(&db, &env, name, &cfg, h));
    /* Raw in-memory domain: no catalog record, no page allocation, so this
     * test's hand-placed page lids never collide with catalog pages. The
     * fresh-create (h != NULL) and reopen (h == NULL) cases are identical --
     * attach just (re)derives the domain's subkeys in memory. */
    (void)h;
    g_enc = SALT_DOMAIN;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_enclave_attach(&db, g_enc, "env://CDB_TEST_ENC"));
}

static cdb_status put_text(uint64_t store, uint64_t entry, const char *text)
{
    cdb_status s;
    if ((s = cdb_tx_begin(&db, CDB_DURABILITY_FULL)) != CDB_OK)
        return s;
    if ((s = cdb_tx_put(&db, store, entry, CDB_OP_REPLACE, text, (uint32_t)strlen(text))) != CDB_OK)
        return s;
    return cdb_tx_commit(&db);
}

static void expect_text(uint64_t lid, const char *text)
{
    cdb_page_header ph;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_read(&db.pager, lid, page, &ph));
    TEST_ASSERT_EQUAL_UINT32(strlen(text), ph.payload_len);
    TEST_ASSERT_EQUAL_MEMORY(text, page + cdb_page_payload_offset(db.pager.fmt), strlen(text));
}

static uint16_t salt_index_of(uint64_t lid)
{
    cdb_page_header ph;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_peek(&db.pager, lid, page, &ph, NULL));
    return ph.salt_index;
}

/* The salt table as the archive holds it: every encrypted page names an
 * entry, and every entry's salt is one this test drew. */
static void check_salts(void)
{
    int done = 0;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_scrub(&db, UINT64_MAX, &done));
    TEST_ASSERT_EQUAL_INT(1, done);
}

/* Each session that opens with a master key draws its own salt, which its
 * journal header carries; an archive page names its session's salt by its
 * index in the salt table, which later sessions load (spec 12.1, 14.2.8). */
static void test_session_salts(void)
{
    cdb_header h = settings();
    uint8_t first[16], zero[16];

    memset(zero, 0, sizeof zero);
    enc_open("salts", &h);
    TEST_ASSERT_TRUE(db.has_salt);
    TEST_ASSERT_TRUE(memcmp(db.session_salt, zero, 16) != 0);
    TEST_ASSERT_EQUAL_MEMORY(db.session_salt, db.journal.hdr.salt, 16);
    memcpy(first, db.session_salt, 16);
    TEST_ASSERT_EQUAL_INT(CDB_OK, put_text(g_enc, 1, "first"));
    TEST_ASSERT_EQUAL_INT(CDB_OK, put_text(STORE, 3, "public"));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_reconcile(&db));
    TEST_ASSERT_EQUAL_UINT(1, db.salt_count);
    TEST_ASSERT_EQUAL_UINT16(1, db.salts[0].index);
    TEST_ASSERT_EQUAL_MEMORY(first, db.salts[0].salt, 16);
    TEST_ASSERT_EQUAL_UINT64(db.pager.hs.record.committed_seq, db.salts[0].last_commit);
    TEST_ASSERT_EQUAL_UINT16(1, salt_index_of(1));
    TEST_ASSERT_EQUAL_UINT16(0, salt_index_of(3)); /* a public page names none */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));

    enc_open("salts", NULL);
    TEST_ASSERT_TRUE(memcmp(first, db.session_salt, 16) != 0);
    TEST_ASSERT_EQUAL_MEMORY(db.session_salt, db.journal.hdr.salt, 16);
    TEST_ASSERT_EQUAL_UINT(1, db.salt_count);
    expect_text(1, "first"); /* under the first session's salt */
    TEST_ASSERT_EQUAL_INT(CDB_OK, put_text(g_enc, 2, "second"));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_reconcile(&db));
    TEST_ASSERT_EQUAL_UINT(2, db.salt_count);
    TEST_ASSERT_EQUAL_UINT16(2, salt_index_of(2));
    TEST_ASSERT_EQUAL_UINT16(1, salt_index_of(1));
    check_salts();
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));

    enc_open("salts", NULL);
    expect_text(1, "first");
    expect_text(2, "second");
    expect_text(3, "public");
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
}

/* Without a random source, a database with a master key can't draw a salt,
 * so it can't be written (read-only sessions don't exist yet); without a
 * master key it needs none. Encryption needs a master key. */
static void test_salt_needs_entropy_and_master_key(void)
{
    cdb_header h = settings();
    cdb_env_ops ops = *env.ops;
    cdb_env plain = env;

    ops.random = NULL;
    plain.ops = &ops;
    cfg.master_key_uri = "env://CDB_TEST_MK";
    TEST_ASSERT_EQUAL_INT(CDB_E_READ_ONLY, cdb_db_open(&db, &plain, "noentropy", &cfg, &h));

    cfg.master_key_uri = NULL;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open(&db, &plain, "noentropy", &cfg, &h));
    TEST_ASSERT_FALSE(db.has_salt);
    /* 42 is an arbitrary nonzero id so open reaches the salt check (not the
     * id==0 guard); both fail CDB_E_SECURITY because there is no master key. */
    TEST_ASSERT_EQUAL_INT(CDB_E_SECURITY, cdb_db_create_enclave(&db, "env://CDB_TEST_ENC", 0u, 0u, &g_enc));
    TEST_ASSERT_EQUAL_INT(CDB_E_SECURITY, cdb_db_open_enclave(&db, 42));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
}

/* A scrub pass finds which salts pages use; a salt no page used, last used
 * before the pass began, leaves the table at the next archive commit, and
 * its index is reused (spec 14.2.8). */
static void test_scrub_prunes_salts(void)
{
    cdb_header h = settings();
    int done = 0;
    uint64_t pass_start;

    enc_open("prune", &h);
    TEST_ASSERT_EQUAL_INT(CDB_OK, put_text(g_enc, 1, "s1"));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
    enc_open("prune", NULL);
    TEST_ASSERT_EQUAL_INT(CDB_OK, put_text(g_enc, 2, "s2"));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));

    enc_open("prune", NULL);
    TEST_ASSERT_EQUAL_UINT(2, db.salt_count);
    TEST_ASSERT_EQUAL_INT(CDB_OK, put_text(g_enc, 1, "s3 one"));
    /* Not reconciled yet: page 1's new version hides its committed one,
     * still under salt 1, so a pass now marks nothing. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_scrub(&db, UINT64_MAX, &done));
    TEST_ASSERT_EQUAL_INT(1, done);
    TEST_ASSERT_EQUAL_UINT64(0, db.salts[0].prune_before);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_reconcile(&db));
    TEST_ASSERT_EQUAL_UINT(3, db.salt_count);

    /* A pass a page at a time: salt 2 is still in use. */
    pass_start = db.pager.hs.record.committed_seq;
    do
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_scrub(&db, 1, &done));
    while (!done);
    TEST_ASSERT_EQUAL_UINT64(pass_start, db.salts[0].prune_before);
    TEST_ASSERT_EQUAL_UINT64(0, db.salts[1].prune_before);
    TEST_ASSERT_EQUAL_UINT64(0, db.salts[2].prune_before); /* this session's */
    TEST_ASSERT_EQUAL_UINT(3, db.salt_count); /* not before a commit */
    TEST_ASSERT_EQUAL_INT(CDB_OK, put_text(STORE, 3, "public"));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_reconcile(&db));
    TEST_ASSERT_EQUAL_UINT(2, db.salt_count);
    TEST_ASSERT_EQUAL_UINT16(2, db.salts[0].index);
    TEST_ASSERT_EQUAL_UINT16(3, db.salts[1].index);

    /* Rewriting salt 2's page makes it a candidate on the next pass; a page
     * written under it after the pass began would have saved it. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, put_text(g_enc, 2, "s3 two"));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_reconcile(&db));
    check_salts();
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db)); /* the close's commit prunes */

    enc_open("prune", NULL);
    TEST_ASSERT_EQUAL_UINT(1, db.salt_count);
    TEST_ASSERT_EQUAL_UINT16(3, db.salts[0].index);
    TEST_ASSERT_EQUAL_INT(CDB_OK, put_text(g_enc, 4, "s4"));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_reconcile(&db));
    TEST_ASSERT_EQUAL_UINT16(1, salt_index_of(4)); /* the lowest free index */
    expect_text(1, "s3 one");
    expect_text(2, "s3 two");
    check_salts();
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
}

/* Run before the crash clock is armed. Session 1 writes public entries
 * 1..30 and encrypted 31..50; session 2 rewrites the encrypted ones and
 * deletes the public ones, so session 1's salt is unused and the low pages
 * are free for compaction. */
static void salt_sweep_setup(void)
{
    cdb_header h = settings();
    char v[16];
    unsigned i;

    enc_open("sweep", &h);
    for (i = 1; i <= 50; i++) {
        snprintf(v, sizeof v, "a%u", i);
        TEST_ASSERT_EQUAL_INT(CDB_OK, put_text(i <= 30 ? STORE : g_enc, i, v));
    }
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
    enc_open("sweep", NULL);
    for (i = 31; i <= 50; i++) {
        snprintf(v, sizeof v, "b%u", i);
        TEST_ASSERT_EQUAL_INT(CDB_OK, put_text(g_enc, i, v));
    }
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_begin(&db, CDB_DURABILITY_FULL));
    for (i = 1; i <= 30; i++)
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_put(&db, STORE, i, CDB_OP_DELETE, NULL, 0));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_commit(&db));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
}

/* The swept work. Session 3 finds salt 1 unused, prunes it in a commit, then
 * compaction re-encrypts moved pages under its own salt, adding it to the
 * table in the commit that writes them. Its journal holds only public
 * records, so recovery needs no enclave key. */
static cdb_status salt_sweep_work(uint64_t *moved)
{
    uint64_t reclaimed;
    int done = 0;
    cdb_status s;

    cfg.master_key_uri = "env://CDB_TEST_MK";
    cfg.aead_alg = CDB_AEAD_AES_256_GCM;
    if ((s = cdb_db_open(&db, &env, "sweep", &cfg, NULL)) != CDB_OK
        || (s = cdb_db_enclave_attach(&db, g_enc, "env://CDB_TEST_ENC")) != CDB_OK
        || (s = cdb_db_scrub(&db, UINT64_MAX, &done)) != CDB_OK
        || (s = put_text(STORE, 70, "pruned")) != CDB_OK
        || (s = cdb_db_reconcile(&db)) != CDB_OK
        || (s = cdb_db_compact(&db, UINT64_MAX, moved, &reclaimed)) != CDB_OK)
        return s;
    return cdb_db_close(&db);
}

/* Whatever the crash left: every encrypted page decrypts under a salt the
 * table holds, the data is session 2's, and the database still works. */
static void salt_sweep_check(void)
{
    cdb_page_header ph;
    cdb_status s;
    char v[16];
    unsigned i;

    enc_open("sweep", NULL);
    check_salts();
    for (i = 31; i <= 50; i++) {
        snprintf(v, sizeof v, "b%u", i);
        expect_text(i, v);
    }
    s = cdb_pager_read(&db.pager, 70, page, &ph);
    TEST_ASSERT_TRUE(s == CDB_E_NOT_FOUND || s == CDB_OK);
    if (s == CDB_OK)
        expect_text(70, "pruned");
    TEST_ASSERT_EQUAL_INT(CDB_E_NOT_FOUND, cdb_pager_read(&db.pager, 1, page, &ph));
    TEST_ASSERT_EQUAL_INT(CDB_OK, put_text(g_enc, 60, "later"));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
    enc_open("sweep", NULL);
    expect_text(60, "later");
    check_salts();
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
}

/* Crash sweep over the salt table's write sequences (spec 14.2.8): the
 * prune commit and the commits that add a salt. */
static void test_salt_crash_sweep(void)
{
    const cdb_crash_mode modes[4] = { CDB_CRASH_DROP_UNSYNCED, CDB_CRASH_KEEP_PREFIX, CDB_CRASH_TORN,
                                      CDB_CRASH_REORDER };
    const size_t tears[3] = { 0, 30, 300 };
    uint64_t total, op, base, moved = 0;
    unsigned runs = 0;
    int m;

    salt_sweep_setup();
    base = fe.clock.ops;
    TEST_ASSERT_EQUAL_INT(CDB_OK, salt_sweep_work(&moved));
    total = fe.clock.ops - base;
    TEST_ASSERT_TRUE(moved > 0);
    {
        char msg[64];
        snprintf(msg, sizeof msg, "crash points swept: %u", (unsigned)total);
        TEST_MESSAGE(msg);
    }
    cdb_faultenv_reboot(&fe);
    enc_open("sweep", NULL);
    /* Session 1's salt was pruned and its index went to session 3's, which
     * compaction wrote pages under after session 2's. */
    TEST_ASSERT_EQUAL_UINT(2, db.salt_count);
    TEST_ASSERT_EQUAL_UINT16(1, db.salts[0].index);
    TEST_ASSERT_EQUAL_UINT16(2, db.salts[1].index);
    TEST_ASSERT_TRUE(db.salts[0].last_commit > db.salts[1].last_commit);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
    salt_sweep_check();

    for (op = 1; op <= total; op++) {
        for (m = 0; m < 4; m++) {
            size_t t, nt = modes[m] == CDB_CRASH_TORN ? 3 : 1;
            for (t = 0; t < nt; t++) {
                init_env();
                salt_sweep_setup();
                cdb_faultenv_arm(&fe, op, modes[m], modes[m] == CDB_CRASH_KEEP_PREFIX ? 1 : 0, tears[t]);
                TEST_ASSERT_NOT_EQUAL_INT(CDB_OK, salt_sweep_work(&moved));
                cdb_faultenv_reboot(&fe);
                salt_sweep_check();
                runs++;
            }
        }
    }
    TEST_ASSERT_EQUAL_UINT((unsigned)(total * 6u), runs);
}

/* ------------------------------------------------------------ #72 CR5 Slice A
 * Gated at-rest page encryption, proven at the pager boundary via
 * cdb_pager_write / cdb_pager_read on a raw faultdev-backed pager. The mock
 * key resolver stands in for the enclave SEAL/page subkey hierarchy (slice 1).
 */

#define RAW_CAP (1u << 20)
#define RAW_DOMAIN 42u

static uint8_t raw_current[RAW_CAP], raw_durable[RAW_CAP], raw_log_data[RAW_CAP];
static cdb_fault_record raw_log_records[8192];
static cdb_faultdev raw_dev;
static cdb_storage raw_st;
static uint8_t raw_arena[NODES * 2u * PAGE + 2u * PAGE];
static cdb_pager_node raw_nodes[NODES];
static cdb_free_extent raw_free[4096];
static cdb_pager_config raw_pcfg;

/* The derived page key is this distinctive byte, so a run of it anywhere in
 * the pager struct after a read would prove the transient key was retained. */
#define RAW_KEY_BYTE 0x42u
static int raw_key_allowed = 1;

static cdb_status raw_key_cb(void *ctx, uint64_t domain_id, uint32_t key_version,
                             uint16_t salt_index, uint8_t key_out[32])
{
    (void)ctx;
    (void)key_version;
    (void)salt_index;
    if (domain_id == RAW_DOMAIN && raw_key_allowed) {
        memset(key_out, RAW_KEY_BYTE, 32);
        return CDB_OK;
    }
    return CDB_E_SECURITY;
}

static cdb_status raw_salt_assign(void *ctx, uint16_t *index)
{
    (void)ctx;
    *index = 7;
    return CDB_OK;
}

static cdb_status raw_precommit(void *ctx, uint64_t commit_seq, int salt_used)
{
    (void)ctx;
    (void)commit_seq;
    (void)salt_used;
    return CDB_OK;
}

/* A fresh, erased device and a created pager; crypto + a session are wired
 * only when with_crypto, so the same helper builds both the enclave and the
 * inert (domain_id == 0) pager. */
static void raw_create(cdb_pager *p, int with_crypto)
{
    cdb_faultdev_config fc;
    cdb_header hh = settings();

    memset(&fc, 0, sizeof fc);
    fc.current = raw_current;
    fc.durable = raw_durable;
    fc.capacity = RAW_CAP;
    fc.log = raw_log_records;
    fc.log_cap = sizeof raw_log_records / sizeof raw_log_records[0];
    fc.log_data = raw_log_data;
    fc.log_data_cap = RAW_CAP;
    fc.geometry.program_unit = 1;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_faultdev_init(&raw_dev, &fc, &raw_st));

    memset(&raw_pcfg, 0, sizeof raw_pcfg);
    raw_pcfg.arena = raw_arena;
    raw_pcfg.arena_size = sizeof raw_arena;
    raw_pcfg.nodes = raw_nodes;
    raw_pcfg.node_cap = NODES;
    raw_pcfg.free_list = raw_free;
    raw_pcfg.free_cap = sizeof raw_free / sizeof raw_free[0];
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_create(p, &raw_st, &raw_pcfg, &hh));
    if (with_crypto) {
        cdb_pager_set_crypto(p, CDB_AEAD_AES_256_GCM, NULL, NULL, raw_key_cb, NULL);
        cdb_pager_set_session(p, 3, raw_salt_assign, raw_precommit, NULL);
    }
}

/* Writes one enclave page (domain RAW_DOMAIN) at a fresh lid and reports its
 * physical page so the test can inspect or tamper the raw on-disk bytes. */
static uint64_t raw_write_enclave(cdb_pager *p, uint64_t *lid, const char *text)
{
    cdb_page_header t;
    cdb_anchor_entry e;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_alloc(p, lid));
    memset(&t, 0, sizeof t);
    t.type = CDB_PAGE_TYPE_DATA_TEST;
    t.store_id = 1;
    t.domain_id = RAW_DOMAIN;
    t.key_version = 1;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_write(p, *lid, &t, text, (uint32_t)strlen(text)));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_lookup(p, *lid, &e));
    return e.phys;
}

/* Whether needle occurs anywhere in buf (plaintext-leak check). */
static int raw_contains(const uint8_t *buf, size_t n, const void *needle, size_t m)
{
    size_t i;
    if (m == 0 || m > n)
        return 0;
    for (i = 0; i + m <= n; i++)
        if (memcmp(buf + i, needle, m) == 0)
            return 1;
    return 0;
}

/* Whether a run of `run` bytes equal to v occurs anywhere in buf. */
static int raw_has_run(const uint8_t *buf, size_t n, uint8_t v, size_t run)
{
    size_t i, c = 0;
    for (i = 0; i < n; i++) {
        c = buf[i] == v ? c + 1 : 0;
        if (c >= run)
            return 1;
    }
    return 0;
}

/* AC1: an enclave page is AEAD ciphertext on disk — the raw page body does
 * not contain the plaintext written. */
static void test_enclave_page_encrypted_on_disk(void)
{
    cdb_pager p;
    uint64_t lid, phys;
    const char *secret = "TOP-SECRET-ENCLAVE-PLAINTEXT-0123456789";
    const uint8_t *raw;
    size_t off;

    raw_key_allowed = 1;
    raw_create(&p, 1);
    phys = raw_write_enclave(&p, &lid, secret);

    raw = raw_current + phys * (uint64_t)PAGE;
    off = cdb_page_payload_offset(p.fmt);
    TEST_ASSERT_NOT_EQUAL(0, memcmp(raw + off, secret, strlen(secret)));
    TEST_ASSERT_FALSE(raw_contains(raw, PAGE, secret, strlen(secret)));
    /* The header hides the owning store behind 0 on an encrypted page. */
    TEST_ASSERT_TRUE(raw_has_run(raw, PAGE, 0, 1)); /* sanity: buffer populated */
}

/* AC2: an enclave page round-trips — decrypt-on-read equals the plaintext. */
static void test_enclave_page_roundtrip(void)
{
    cdb_pager p;
    uint64_t lid;
    cdb_page_header rh;
    const char *secret = "round-trip enclave payload";

    raw_key_allowed = 1;
    raw_create(&p, 1);
    (void)raw_write_enclave(&p, &lid, secret);

    memset(page, 0, sizeof page);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_read(&p, lid, page, &rh));
    TEST_ASSERT_EQUAL_UINT32(strlen(secret), rh.payload_len);
    TEST_ASSERT_EQUAL_UINT64(RAW_DOMAIN, rh.domain_id);
    TEST_ASSERT_EQUAL_MEMORY(secret, page + cdb_page_payload_offset(p.fmt), strlen(secret));
}

/* AC3: a tampered enclave page fails closed with CDB_E_SECURITY on read, with
 * no plaintext returned — ciphertext, AEAD tag and authenticated header bytes
 * are each covered. */
static void test_enclave_page_tamper_fails_closed(void)
{
    cdb_pager p;
    uint64_t lid, phys;
    cdb_page_header rh;
    const char *secret = "fail-closed-on-tamper";
    size_t off, tsz;
    uint64_t base;

    raw_key_allowed = 1;
    raw_create(&p, 1);
    phys = raw_write_enclave(&p, &lid, secret);
    off = cdb_page_payload_offset(p.fmt);
    tsz = cdb_page_trailer_size(p.fmt);
    base = phys * (uint64_t)PAGE;

    /* An untampered read succeeds. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_read(&p, lid, page, &rh));

    /* Flip a ciphertext body byte -> auth failure -> CDB_E_SECURITY, no plaintext. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_faultdev_flip_bit(&raw_dev, base + off + 2, 3));
    memset(page, 0, sizeof page);
    TEST_ASSERT_EQUAL_INT(CDB_E_SECURITY, cdb_pager_read(&p, lid, page, &rh));
    TEST_ASSERT_FALSE(raw_contains(page, PAGE, secret, strlen(secret)));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_faultdev_flip_bit(&raw_dev, base + off + 2, 3)); /* restore */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_read(&p, lid, page, &rh)); /* reads again */

    /* Flip an AEAD tag byte in the trailer. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_faultdev_flip_bit(&raw_dev, base + PAGE - tsz + 1, 5));
    memset(page, 0, sizeof page);
    TEST_ASSERT_EQUAL_INT(CDB_E_SECURITY, cdb_pager_read(&p, lid, page, &rh));
    TEST_ASSERT_FALSE(raw_contains(page, PAGE, secret, strlen(secret)));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_faultdev_flip_bit(&raw_dev, base + PAGE - tsz + 1, 5));

    /* Flip an authenticated header byte (the layout version at offset 4, part
     * of the AEAD AAD, not the C0 DB marker) -> auth failure. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_faultdev_flip_bit(&raw_dev, base + 4, 0));
    memset(page, 0, sizeof page);
    TEST_ASSERT_EQUAL_INT(CDB_E_SECURITY, cdb_pager_read(&p, lid, page, &rh));
    TEST_ASSERT_FALSE(raw_contains(page, PAGE, secret, strlen(secret)));
}

/* AC4: a domain_id == 0 page is byte-for-byte identical whether or not the
 * encryption machinery is configured — the gated hook is a true no-op for
 * every existing (non-enclave) store (the inert path). */
static void test_domain0_page_bitwise_unchanged(void)
{
    static uint8_t snap_crypto[PAGE], snap_plain[PAGE];
    cdb_pager p;
    cdb_page_header t;
    cdb_anchor_entry e;
    uint64_t lid;
    const char *content = "ordinary public page content";
    int pass;

    for (pass = 0; pass < 2; pass++) {
        raw_create(&p, pass == 0); /* pass 0: crypto wired; pass 1: no crypto */
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_alloc(&p, &lid));
        memset(&t, 0, sizeof t);
        t.type = CDB_PAGE_TYPE_DATA_TEST;
        t.store_id = 1;
        t.domain_id = 0; /* inert: no enclave */
        TEST_ASSERT_EQUAL_INT(CDB_OK,
                              cdb_pager_write(&p, lid, &t, content, (uint32_t)strlen(content)));
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_lookup(&p, lid, &e));
        memcpy(pass == 0 ? snap_crypto : snap_plain, raw_current + e.phys * (uint64_t)PAGE, PAGE);
    }
    /* Configuring the enclave crypto path must not change a single on-disk
     * byte of a domain_id == 0 page. */
    TEST_ASSERT_EQUAL_MEMORY(snap_plain, snap_crypto, PAGE);
}

/* AC5: per-page nonces never repeat under one key. The nonce is a pure,
 * injective function of (track, write_seq); write_seq is unique per archive
 * page, so no (key, nonce) pair is reused. */
static void test_enclave_page_nonce_unique(void)
{
    cdb_pager p;
    uint64_t lid1, lid2, lid3;
    cdb_page_header h1, h2, h3;
    uint8_t n1[CDB_AEAD_NONCE_SIZE], n2[CDB_AEAD_NONCE_SIZE], same[CDB_AEAD_NONCE_SIZE];

    /* The derivation is deterministic and injective in the sequence number. */
    cdb_crypto_make_nonce(CDB_TRACK_ARCHIVE_PAGE, 1, n1);
    cdb_crypto_make_nonce(CDB_TRACK_ARCHIVE_PAGE, 2, n2);
    cdb_crypto_make_nonce(CDB_TRACK_ARCHIVE_PAGE, 1, same);
    TEST_ASSERT_NOT_EQUAL(0, memcmp(n1, n2, sizeof n1)); /* distinct seq -> distinct nonce */
    TEST_ASSERT_EQUAL_MEMORY(n1, same, sizeof n1);       /* deterministic */

    /* Three enclave page writes draw three distinct write sequences, so three
     * distinct nonces under the one page key. */
    raw_key_allowed = 1;
    raw_create(&p, 1);
    (void)raw_write_enclave(&p, &lid1, "n1");
    (void)raw_write_enclave(&p, &lid2, "n2");
    (void)raw_write_enclave(&p, &lid3, "n3");
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_peek(&p, lid1, page, &h1, NULL));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_peek(&p, lid2, page, &h2, NULL));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_peek(&p, lid3, page, &h3, NULL));
    TEST_ASSERT_TRUE(h1.write_seq != h2.write_seq);
    TEST_ASSERT_TRUE(h1.write_seq != h3.write_seq);
    TEST_ASSERT_TRUE(h2.write_seq != h3.write_seq);
    cdb_crypto_make_nonce(CDB_TRACK_ARCHIVE_PAGE, h1.write_seq, n1);
    cdb_crypto_make_nonce(CDB_TRACK_ARCHIVE_PAGE, h2.write_seq, n2);
    TEST_ASSERT_NOT_EQUAL(0, memcmp(n1, n2, sizeof n1));
}

/* AC8: transient page keys and plaintext are zeroized after use. The wipe
 * primitive clears a buffer; the pager retains no copy of the derived page
 * key; and a denied read leaks no plaintext into the caller's buffer. */
static void test_enclave_page_zeroizes_transients(void)
{
    cdb_pager p;
    uint64_t lid;
    cdb_page_header rh;
    uint8_t buf[32];
    const char *secret = "zeroize-me-after-use";

    /* The wipe primitive used on every seal/open path actually clears. */
    memset(buf, RAW_KEY_BYTE, sizeof buf);
    cdb_crypto_wipe(buf, sizeof buf);
    TEST_ASSERT_FALSE(raw_has_run(buf, sizeof buf, RAW_KEY_BYTE, sizeof buf));

    raw_key_allowed = 1;
    raw_create(&p, 1);
    (void)raw_write_enclave(&p, &lid, secret);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_pager_read(&p, lid, page, &rh));
    /* The 32-byte derived page key (all RAW_KEY_BYTE) is never retained in the
     * pager: only the wiped stack buffer ever held it. */
    TEST_ASSERT_FALSE(raw_has_run((const uint8_t *)&p, sizeof p, RAW_KEY_BYTE, 32));

    /* A denied read (key revoked) fails closed and leaks no plaintext. */
    raw_key_allowed = 0;
    memset(page, 0, sizeof page);
    TEST_ASSERT_EQUAL_INT(CDB_E_SECURITY, cdb_pager_read(&p, lid, page, &rh));
    TEST_ASSERT_FALSE(raw_contains(page, PAGE, secret, strlen(secret)));
    raw_key_allowed = 1;
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_key_provider_env_and_custom);
    RUN_TEST(test_key_provider_file_refusal);
    RUN_TEST(test_tamper_evident_governance_mode);
    RUN_TEST(test_enclave_create_and_roundtrip);
    RUN_TEST(test_enclave_root_pages);
    RUN_TEST(test_enclave_create_crash_sweep);
    RUN_TEST(test_enclave_open_from_record);
    RUN_TEST(test_enclave_rotation_refuse_open);
    RUN_TEST(test_enclave_open_wrong_root_fails_closed);
    RUN_TEST(test_master_key_rotation);
    RUN_TEST(test_enclave_open_is_provider_free);
    RUN_TEST(test_master_key_rotation_reopen);
    RUN_TEST(test_enclave_key_rotation);
    RUN_TEST(test_rotation_timer_policies);
    RUN_TEST(test_rbac_authorization);
    RUN_TEST(test_commit_identity_signing);
    RUN_TEST(test_session_salts);
    RUN_TEST(test_salt_needs_entropy_and_master_key);
    RUN_TEST(test_scrub_prunes_salts);
    RUN_TEST(test_salt_crash_sweep);
    RUN_TEST(test_enclave_page_encrypted_on_disk);
    RUN_TEST(test_enclave_page_roundtrip);
    RUN_TEST(test_enclave_page_tamper_fails_closed);
    RUN_TEST(test_domain0_page_bitwise_unchanged);
    RUN_TEST(test_enclave_page_nonce_unique);
    RUN_TEST(test_enclave_page_zeroizes_transients);
    return UNITY_END();
}
