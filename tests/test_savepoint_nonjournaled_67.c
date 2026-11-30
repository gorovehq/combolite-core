/* Audit #67: SAVEPOINT ROLLBACK vs NON-JOURNALED STATE (fail-closed refuse).
 *
 * cdb_tx_rollback_to drops journaled data records after a savepoint mark but
 * cannot undo non-journaled straight-through state written after the mark —
 * time-series retention, enclave create/open, master/enclave key rotation, RBAC
 * register-principal/grant-role, trigger register/unregister. Such a rollback
 * used to SUCCEED while silently leaving that change applied (a silent, incorrect
 * rollback). As of #67 it FAILS CLOSED: a rollback to a mark crossed by a
 * non-journaled change is REFUSED with CDB_E_STATE and changes nothing. A rollback
 * NOT crossed by such a change behaves exactly as before; a non-journaled change
 * taken BEFORE the mark does not block a later rollback. True reversal of those
 * changes remains future work (docs/BACKLOG.md).
 *
 * red->green on the refuse: against the pre-slice engine cdb_tx_rollback_to
 * returns CDB_OK and leaves the change applied, so the "expect CDB_E_STATE"
 * assertions below fail. Harness mirrors tests/test_savepoint.c.
 */
#define _POSIX_C_SOURCE 200809L

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "unity.h"
#include "combolite/cdb_value.h"
#include "cdb_doc.h"
#include "cdb_table.h"
#include "cdb_ts.h"
#include "cdb_trigger.h"
#include "cdb_faultenv.h"

#define FCAP (768u * 1024u)
#define PAGE_LOG2 10u
#define PAGE (1u << PAGE_LOG2)
#define NODES 16u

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
static uint8_t doc_stage[4096];
static uint8_t idx_stage[4096];
static uint8_t table_buffers[4u * PAGE];
static uint8_t ts_buffers[3u * PAGE];
static uint8_t ts_work[(CDB_TS_BLOCK_MAX_POINTS + 1u) * sizeof(cdb_ts_point)];
static cdb_db_config cfg;
static cdb_db db;

static uint8_t out[PAGE];

/* Install a synthetic 32-byte (64 hex char) key in the environment for the
 * master-key / enclave crypto path to resolve via env://. The hex is DERIVED at
 * runtime from a per-key seed, so no secret-looking literal ever appears in this
 * source file: there is nothing to leak or mis-log (CWE-532/CWE-798 — these are
 * non-secret, deterministic test vectors, not credentials). Distinct seeds yield
 * distinct keys so rotation targets differ from their originals. */
static void set_synth_key(const char *var, unsigned seed)
{
    static const char hexd[] = "0123456789abcdef";
    char hex[65];
    size_t i;
    for (i = 0; i < 64u; i++)
        hex[i] = hexd[(seed + (unsigned)i) & 0xFu];
    hex[64] = '\0';
    setenv(var, hex, 1);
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
    cfg.table_buffers = table_buffers;
    cfg.ts_buffers = ts_buffers;
    cfg.ts_work = ts_work;
    cfg.ts_work_size = sizeof ts_work;
    cfg.durability = CDB_DURABILITY_FULL;
    /* A master key (and the enclave/rotation keys) so the enclave/key ops are
     * reachable. Each is a synthetic test vector generated at runtime (no secret
     * literal in source — see set_synth_key); distinct seeds keep rotation keys
     * different from their originals (MK!=MK_NEW, ENC!=ENC_V2). */
    cfg.master_key_uri = "env://CDB_TEST_MK";
    cfg.aead_alg = CDB_AEAD_AES_256_GCM;
    set_synth_key("CDB_TEST_MK", 0u);
    set_synth_key("CDB_TEST_MK_NEW", 8u);
    set_synth_key("CDB_TEST_ENC", 1u);
    set_synth_key("CDB_TEST_ENC_V2", 9u);
    TEST_ASSERT_EQUAL_size_t(cdb_table_buffers_size(PAGE, 0), sizeof table_buffers);
}

void tearDown(void)
{
}

static cdb_status open_db(void)
{
    cdb_header h;
    memset(&h, 0, sizeof h);
    h.order = CDB_ORDER_LITTLE;
    h.layout_flags = CDB_LAYOUT_ADDR64;
    h.default_page_log2 = (uint8_t)PAGE_LOG2;
    memset(h.db_id, 0x6A, sizeof h.db_id);
    return cdb_db_open(&db, &env, "sp67", &cfg, &h);
}

/* ------------------------------------------------------------ values */

typedef struct enc {
    uint8_t b[128];
    size_t n;
} enc;

/* { 1: text } */
static enc make_doc(const char *text)
{
    enc d;
    cdb_value_writer w;
    cdb_value_writer_init(&w, d.b, sizeof d.b, CDB_ORDER_LITTLE, CDB_DECIMAL_COMPACT);
    cdb_value_begin_object(&w);
    cdb_value_field(&w, 1);
    cdb_value_write_string(&w, text, strlen(text));
    cdb_value_end_object(&w);
    TEST_ASSERT_EQUAL_INT(CDB_OK, w.error);
    d.n = cdb_value_writer_len(&w);
    return d;
}

static uint64_t make_pool(const char *name)
{
    uint64_t id;
    TEST_ASSERT_EQUAL_INT(CDB_OK,
                          cdb_db_create_store(&db, name, strlen(name), CDB_MODEL_DOCUMENT, &id));
    return id;
}

static uint64_t insert(uint64_t pool, const char *text)
{
    enc d = make_doc(text);
    uint64_t e;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_doc_insert(&db, pool, NULL, 0, d.b, d.n, &e));
    return e;
}

/* The document as the open transaction sees it. */
static int tx_sees(uint64_t pool, uint64_t entry, const char *text)
{
    size_t len = 0;
    int live = 0;
    uint32_t schema;
    db.via_table = 0;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_doc_get_in_tx(&db, pool, entry, CDB_STAGE_OFF_NONE, out,
                                                    sizeof out, &len, &live, &schema));
    if (text == NULL)
        return !live;
    {
        enc d = make_doc(text);
        return live && len == d.n && memcmp(out, d.b, len) == 0;
    }
}

static cdb_ts_def ts_def1(void)
{
    cdb_ts_def d;
    memset(&d, 0, sizeof d);
    d.precision = CDB_TS_MILLIS;
    d.window = 60000;
    d.nfields = 1;
    d.fields[0].id = 1;
    d.fields[0].type = CDB_TYPE_INT;
    return d;
}

/* A committed time-series store with one committed series. */
static void make_ts_series(uint64_t *store, uint64_t *series)
{
    cdb_ts_def d = ts_def1();
    int created = 0;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_ts_create(&db, "m", 1, CDB_TS_LATE_ACCEPT, 0, store));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_begin(&db, CDB_DURABILITY_FULL));
    TEST_ASSERT_EQUAL_INT(CDB_OK,
                          cdb_ts_series(&db, *store, "cpu", 3, NULL, 0, &d, series, &created));
    TEST_ASSERT_TRUE(created);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_commit(&db));
}

static const uint8_t dummy_pubkey[33] = {0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                                         0,    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};

/* ---------------------------------------------------- AC1: refuse crossed */

/* A rollback to a mark crossed by a non-journaled change (an RBAC grant) is
 * refused with CDB_E_STATE and changes nothing; the transaction stays open and
 * consistent (the pre-mark data record is still visible and the tx commits). */
static void test_rollback_crossed_by_nonjournaled_refused(void)
{
    cdb_tx_mark m;
    uint64_t pool, a;
    TEST_ASSERT_EQUAL_INT(CDB_OK, open_db());
    pool = make_pool("p");
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_begin(&db, CDB_DURABILITY_FULL));
    a = insert(pool, "a1");
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_savepoint(&db, &m));
    /* Non-journaled straight-through state change after the mark. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_register_principal(&db, 101, 1, dummy_pubkey));
    /* Refused: the rollback cannot faithfully undo the registration. */
    TEST_ASSERT_EQUAL_INT(CDB_E_STATE, cdb_tx_rollback_to(&db, &m));
    /* Nothing changed: the pre-mark record is still live, the tx still commits. */
    TEST_ASSERT_TRUE(tx_sees(pool, a, "a1"));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_commit(&db));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
}

/* ---------------------------------------------------- AC2: data-only admits */

/* A rollback to a mark followed by only data-record changes still succeeds and
 * drops exactly those rows, exactly as before #67. */
static void test_rollback_dataonly_still_succeeds(void)
{
    cdb_tx_mark m;
    uint64_t pool, a, b;
    TEST_ASSERT_EQUAL_INT(CDB_OK, open_db());
    pool = make_pool("p");
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_begin(&db, CDB_DURABILITY_FULL));
    a = insert(pool, "a1");
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_savepoint(&db, &m));
    b = insert(pool, "b");
    TEST_ASSERT_TRUE(tx_sees(pool, b, "b"));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_rollback_to(&db, &m));
    /* b (after the mark) is gone; a (before) remains. */
    TEST_ASSERT_TRUE(tx_sees(pool, a, "a1"));
    TEST_ASSERT_TRUE(tx_sees(pool, b, NULL));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_commit(&db));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
}

/* ---------------------------------------------------- AC3: pre-mark no block */

/* A non-journaled change BEFORE the mark leaves the count equal at the mark, so a
 * later data-only rollback to that mark succeeds. */
static void test_premark_nonjournaled_does_not_block(void)
{
    cdb_tx_mark m;
    uint64_t pool, a, b;
    TEST_ASSERT_EQUAL_INT(CDB_OK, open_db());
    pool = make_pool("p");
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_begin(&db, CDB_DURABILITY_FULL));
    /* Non-journaled change BEFORE the mark. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_register_principal(&db, 101, 1, dummy_pubkey));
    a = insert(pool, "a1");
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_savepoint(&db, &m));
    b = insert(pool, "b"); /* only data after the mark */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_rollback_to(&db, &m));
    TEST_ASSERT_TRUE(tx_sees(pool, a, "a1"));
    TEST_ASSERT_TRUE(tx_sees(pool, b, NULL));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_commit(&db));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
}

/* ---------------------------------------------------- AC4: reset across tx */

/* tx_nonjournaled_count is 0 at begin and reset at commit and abort, so no
 * crossing state is carried across transactions. */
static void test_counter_resets_across_tx(void)
{
    cdb_tx_mark m;
    uint64_t pool, b;
    TEST_ASSERT_EQUAL_INT(CDB_OK, open_db());
    pool = make_pool("p");

    /* A tx with a non-journaled change, then ABORT. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_begin(&db, CDB_DURABILITY_FULL));
    TEST_ASSERT_EQUAL_UINT32(0u, db.tx_nonjournaled_count);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_register_principal(&db, 101, 1, dummy_pubkey));
    TEST_ASSERT_EQUAL_UINT32(1u, db.tx_nonjournaled_count);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_abort(&db));
    TEST_ASSERT_EQUAL_UINT32(0u, db.tx_nonjournaled_count);

    /* A fresh tx starts clean: a data-only rollback is not blocked by the prior tx. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_begin(&db, CDB_DURABILITY_FULL));
    TEST_ASSERT_EQUAL_UINT32(0u, db.tx_nonjournaled_count);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_savepoint(&db, &m));
    b = insert(pool, "b");
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_rollback_to(&db, &m));
    TEST_ASSERT_TRUE(tx_sees(pool, b, NULL));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_abort(&db));

    /* COMMIT also resets: a change + data write, commit, then a clean tx. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_begin(&db, CDB_DURABILITY_FULL));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_register_principal(&db, 102, 1, dummy_pubkey));
    (void)insert(pool, "x");
    TEST_ASSERT_EQUAL_UINT32(1u, db.tx_nonjournaled_count);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_commit(&db));
    TEST_ASSERT_EQUAL_UINT32(0u, db.tx_nonjournaled_count);

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_begin(&db, CDB_DURABILITY_FULL));
    TEST_ASSERT_EQUAL_UINT32(0u, db.tx_nonjournaled_count);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_savepoint(&db, &m));
    (void)insert(pool, "y");
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_rollback_to(&db, &m));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_abort(&db));

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
}

/* ---------------------------------------------------- AC5: each op increments */

/* Each of the nine non-journaled op sites increments tx_nonjournaled_count by
 * exactly 1 on its successful in-tx mutating path, and a rollback to a mark taken
 * just before it is then refused. Chained in one tx: each fresh mark captures the
 * running count, the next op increments it, the rollback to that mark refuses. */
static void test_each_opsite_increments_only_on_success_in_tx(void)
{
    cdb_tx_mark m;
    uint64_t ts_store = 0, series = 0;
    TEST_ASSERT_EQUAL_INT(CDB_OK, open_db());
    make_ts_series(&ts_store, &series); /* committed before the counting tx */

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_begin(&db, CDB_DURABILITY_FULL));
    TEST_ASSERT_EQUAL_UINT32(0u, db.tx_nonjournaled_count);

    /* 1. register_principal */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_savepoint(&db, &m));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_register_principal(&db, 101, 1, dummy_pubkey));
    TEST_ASSERT_EQUAL_UINT32(1u, db.tx_nonjournaled_count);
    TEST_ASSERT_EQUAL_INT(CDB_E_STATE, cdb_tx_rollback_to(&db, &m));

    /* 2. grant_role */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_savepoint(&db, &m));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_grant_role(&db, 101, 1, 42, CDB_PERM_READ));
    TEST_ASSERT_EQUAL_UINT32(2u, db.tx_nonjournaled_count);
    TEST_ASSERT_EQUAL_INT(CDB_E_STATE, cdb_tx_rollback_to(&db, &m));

    /* 3. trigger_register */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_savepoint(&db, &m));
    TEST_ASSERT_EQUAL_INT(
        CDB_OK, cdb_db_trigger_register(&db, "t1", 2, 42, CDB_TRIGGER_AFTER_INSERT, "p", 1, 8));
    TEST_ASSERT_EQUAL_UINT32(3u, db.tx_nonjournaled_count);
    TEST_ASSERT_EQUAL_INT(CDB_E_STATE, cdb_tx_rollback_to(&db, &m));

    /* 4. trigger_unregister */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_savepoint(&db, &m));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_trigger_unregister(&db, "t1", 2));
    TEST_ASSERT_EQUAL_UINT32(4u, db.tx_nonjournaled_count);
    TEST_ASSERT_EQUAL_INT(CDB_E_STATE, cdb_tx_rollback_to(&db, &m));

    /* 5. ts_set_retention */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_savepoint(&db, &m));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_ts_set_retention(&db, ts_store, series, 5000));
    TEST_ASSERT_EQUAL_UINT32(5u, db.tx_nonjournaled_count);
    TEST_ASSERT_EQUAL_INT(CDB_E_STATE, cdb_tx_rollback_to(&db, &m));

    /* 6. create_enclave */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_savepoint(&db, &m));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_create_enclave(&db, 9001, "env://CDB_TEST_ENC"));
    TEST_ASSERT_EQUAL_UINT32(6u, db.tx_nonjournaled_count);
    TEST_ASSERT_EQUAL_INT(CDB_E_STATE, cdb_tx_rollback_to(&db, &m));

    /* 7. open_enclave (re-opens the existing enclave; mutates its in-memory state) */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_savepoint(&db, &m));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open_enclave(&db, 9001, "env://CDB_TEST_ENC"));
    TEST_ASSERT_EQUAL_UINT32(7u, db.tx_nonjournaled_count);
    TEST_ASSERT_EQUAL_INT(CDB_E_STATE, cdb_tx_rollback_to(&db, &m));

    /* 8. rotate_enclave_key */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_savepoint(&db, &m));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_rotate_enclave_key(&db, 9001, "env://CDB_TEST_ENC_V2"));
    TEST_ASSERT_EQUAL_UINT32(8u, db.tx_nonjournaled_count);
    TEST_ASSERT_EQUAL_INT(CDB_E_STATE, cdb_tx_rollback_to(&db, &m));

    /* 9. rotate_master_key */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_savepoint(&db, &m));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_rotate_master_key(&db, "env://CDB_TEST_MK_NEW"));
    TEST_ASSERT_EQUAL_UINT32(9u, db.tx_nonjournaled_count);
    TEST_ASSERT_EQUAL_INT(CDB_E_STATE, cdb_tx_rollback_to(&db, &m));

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_abort(&db));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
}

/* Read-only calls inside a tx, and any call outside a tx, do not increment the
 * counter, so a later same-mark rollback is admitted. */
static void test_readonly_and_outoftx_do_not_increment(void)
{
    cdb_tx_mark m;
    uint64_t pool, b;
    TEST_ASSERT_EQUAL_INT(CDB_OK, open_db());
    pool = make_pool("p");

    /* Out of a transaction: a non-journaled op does not affect any tx counter. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_register_principal(&db, 101, 1, dummy_pubkey));

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_begin(&db, CDB_DURABILITY_FULL));
    TEST_ASSERT_EQUAL_UINT32(0u, db.tx_nonjournaled_count);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_savepoint(&db, &m));

    /* Read-only calls: no increment. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_check_key_rotation(&db));
    (void)cdb_db_check_perm(&db, 101, 42, CDB_PERM_READ); /* read-only; return ignored */
    TEST_ASSERT_EQUAL_UINT32(0u, db.tx_nonjournaled_count);

    /* Only data after the mark: the rollback is admitted (not blocked). */
    b = insert(pool, "b");
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_rollback_to(&db, &m));
    TEST_ASSERT_TRUE(tx_sees(pool, b, NULL));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_abort(&db));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
}

/* -------------------------------------------- AC6: per-mark independence */

/* Sequential savepoints each capture the live count at creation, so a crossing is
 * detected independently per mark: an inner mark not crossed admits its rollback;
 * an outer mark crossed by a change refuses. */
static void test_sequential_savepoints_detect_crossing_independently(void)
{
    cdb_tx_mark m1, m2;
    uint64_t pool, b;
    TEST_ASSERT_EQUAL_INT(CDB_OK, open_db());
    pool = make_pool("p");
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_begin(&db, CDB_DURABILITY_FULL));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_savepoint(&db, &m1)); /* count 0 */
    /* Non-journaled change crosses m1 but not the yet-to-be-taken m2. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_register_principal(&db, 101, 1, dummy_pubkey));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_savepoint(&db, &m2)); /* count 1 */
    b = insert(pool, "b");                                     /* only data after m2 */
    /* m2 was not crossed: admitted, drops b. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_rollback_to(&db, &m2));
    TEST_ASSERT_TRUE(tx_sees(pool, b, NULL));
    /* m1 was crossed by the registration: refused. */
    TEST_ASSERT_EQUAL_INT(CDB_E_STATE, cdb_tx_rollback_to(&db, &m1));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_abort(&db));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
}

/* -------------------------------------------- AC7: idempotent refusal */

/* A refused rollback is a pure compare with no side effect: repeating it yields
 * CDB_E_STATE every time and mutates nothing. */
static void test_refusal_is_idempotent(void)
{
    cdb_tx_mark m;
    uint64_t pool, a;
    TEST_ASSERT_EQUAL_INT(CDB_OK, open_db());
    pool = make_pool("p");
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_begin(&db, CDB_DURABILITY_FULL));
    a = insert(pool, "a1");
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_savepoint(&db, &m));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_register_principal(&db, 101, 1, dummy_pubkey));
    TEST_ASSERT_EQUAL_INT(CDB_E_STATE, cdb_tx_rollback_to(&db, &m));
    TEST_ASSERT_EQUAL_INT(CDB_E_STATE, cdb_tx_rollback_to(&db, &m));
    TEST_ASSERT_EQUAL_INT(CDB_E_STATE, cdb_tx_rollback_to(&db, &m));
    TEST_ASSERT_EQUAL_UINT32(1u, db.tx_nonjournaled_count);
    TEST_ASSERT_TRUE(tx_sees(pool, a, "a1"));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_commit(&db));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
}

/* ===================================================================== */
/* NEGATIVE / ABUSE PATHS                                                 */
/*                                                                        */
/* Invalid input, state-abuse, and hostile/corrupt mark data — the       */
/* refuse mechanism and the surrounding validity guards must fail closed  */
/* on these, never crash, corrupt, or silently admit an un-undoable       */
/* rollback. These complement the happy/fail-closed behaviour above.      */
/* ===================================================================== */

/* AABUSE-1 (invalid input): cdb_tx_rollback_to with a NULL mark is rejected
 * with CDB_E_INVALID_ARG and changes nothing — the open transaction's pre-call
 * record stays live and the tx still commits. A NULL mark must not be mistaken
 * for "nothing crossed" and silently admitted, nor dereferenced. */
static void test_rollback_null_mark_rejected(void)
{
    uint64_t pool, a;
    TEST_ASSERT_EQUAL_INT(CDB_OK, open_db());
    pool = make_pool("p");
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_begin(&db, CDB_DURABILITY_FULL));
    a = insert(pool, "a1");
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_tx_rollback_to(&db, NULL));
    TEST_ASSERT_TRUE(tx_sees(pool, a, "a1"));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_commit(&db));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
}

/* AABUSE-2 (state abuse — stale mark reuse across transactions): a mark captured
 * in one transaction, carried past that transaction's commit and presented to a
 * fresh transaction, is refused with CDB_E_STATE (its tx_id no longer matches the
 * live tx). The validity guard still fires — the #67 count check never bypasses
 * it — and the new transaction's post-begin data is untouched. This is the abuse
 * where a caller replays an old savepoint handle to try to unwind unrelated work. */
static void test_rollback_stale_mark_cross_tx_refused(void)
{
    cdb_tx_mark stale;
    uint64_t pool, a, b;
    TEST_ASSERT_EQUAL_INT(CDB_OK, open_db());
    pool = make_pool("p");

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_begin(&db, CDB_DURABILITY_FULL));
    a = insert(pool, "a1");
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_savepoint(&db, &stale));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_commit(&db)); /* stale now belongs to a dead tx */

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_begin(&db, CDB_DURABILITY_FULL));
    b = insert(pool, "b");
    TEST_ASSERT_EQUAL_INT(CDB_E_STATE, cdb_tx_rollback_to(&db, &stale));
    /* The stale rollback changed nothing: b (this tx) is still live, a persisted. */
    TEST_ASSERT_TRUE(tx_sees(pool, b, "b"));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_commit(&db));
    TEST_ASSERT_TRUE(tx_sees(pool, a, "a1"));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
}

/* AABUSE-3 (hostile/corrupt mark data): a mark whose fields are tampered to point
 * past the live transaction (off beyond the journal end, data beyond the next
 * ordinal) is refused with CDB_E_STATE and changes nothing — the malformed handle
 * cannot drive an out-of-range drop. The intact mark taken alongside it still
 * admits a legitimate data-only rollback afterward, proving the refusals had no
 * side effect (fail closed, then continue correctly). */
static void test_rollback_malformed_mark_refused(void)
{
    cdb_tx_mark good, bad;
    uint64_t pool, a, b;
    TEST_ASSERT_EQUAL_INT(CDB_OK, open_db());
    pool = make_pool("p");
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_begin(&db, CDB_DURABILITY_FULL));
    a = insert(pool, "a1");
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_savepoint(&db, &good));

    /* journal offset past the live end. */
    bad = good;
    bad.off = (uint64_t)-1;
    TEST_ASSERT_EQUAL_INT(CDB_E_STATE, cdb_tx_rollback_to(&db, &bad));
    /* data ordinal past the next one to be written. */
    bad = good;
    bad.data = db.tx_data + 1000u;
    TEST_ASSERT_EQUAL_INT(CDB_E_STATE, cdb_tx_rollback_to(&db, &bad));

    /* No side effect from the refusals: the intact mark still admits a rollback. */
    b = insert(pool, "b");
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_rollback_to(&db, &good));
    TEST_ASSERT_TRUE(tx_sees(pool, a, "a1"));
    TEST_ASSERT_TRUE(tx_sees(pool, b, NULL));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_commit(&db));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
}

/* AABUSE-4 (malformed op input must not DoS a legitimate rollback): feeding a
 * non-journaled op invalid arguments (principal_id 0, enclave_id 0) rejects it
 * with CDB_E_INVALID_ARG on the FAILED path — the counter does NOT increment
 * (tx_note_nonjournaled runs only on success). A later data-only rollback to a
 * mark taken before those rejected ops is therefore still admitted. A failed/
 * hostile op must never trip the fail-closed guard and refuse unrelated, faithfully
 * reversible rollbacks (an availability abuse). */
static void test_failed_nonjournaled_op_does_not_block_rollback(void)
{
    cdb_tx_mark m;
    uint64_t pool, a, b;
    TEST_ASSERT_EQUAL_INT(CDB_OK, open_db());
    pool = make_pool("p");
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_begin(&db, CDB_DURABILITY_FULL));
    a = insert(pool, "a1");
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_savepoint(&db, &m));

    /* Invalid/hostile arguments: each op fails and leaves the counter at 0. */
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_db_register_principal(&db, 0, 1, dummy_pubkey));
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_db_grant_role(&db, 0, 1, 42, CDB_PERM_READ));
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_db_create_enclave(&db, 0, "env://CDB_TEST_ENC"));
    TEST_ASSERT_EQUAL_UINT32(0u, db.tx_nonjournaled_count);

    /* Only data after the mark, no successful non-journaled change: admitted. */
    b = insert(pool, "b");
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_rollback_to(&db, &m));
    TEST_ASSERT_TRUE(tx_sees(pool, a, "a1"));
    TEST_ASSERT_TRUE(tx_sees(pool, b, NULL));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_commit(&db));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_rollback_crossed_by_nonjournaled_refused);
    RUN_TEST(test_rollback_dataonly_still_succeeds);
    RUN_TEST(test_premark_nonjournaled_does_not_block);
    RUN_TEST(test_counter_resets_across_tx);
    RUN_TEST(test_each_opsite_increments_only_on_success_in_tx);
    RUN_TEST(test_readonly_and_outoftx_do_not_increment);
    RUN_TEST(test_sequential_savepoints_detect_crossing_independently);
    RUN_TEST(test_refusal_is_idempotent);
    /* negative / abuse paths */
    RUN_TEST(test_rollback_null_mark_rejected);
    RUN_TEST(test_rollback_stale_mark_cross_tx_refused);
    RUN_TEST(test_rollback_malformed_mark_refused);
    RUN_TEST(test_failed_nonjournaled_op_does_not_block_rollback);
    return UNITY_END();
}
