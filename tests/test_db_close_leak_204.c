/* Regression reproducer for #204 (follow-up to #191/#192): a cdb_db_close that
 * takes one of its ERROR early-return paths must still stop/join the background
 * responder (heartbeat) thread, so no thread outlives its cdb_db and faults at
 * process teardown (~3-7% SIGSEGV under CDB_CONCURRENT=ON after multi-open-exit).
 *
 * cdb_db_close reaches its normal thread-teardown point only on success; its
 * error exits (failed in-tx abort, failed hold-all, failed reconcile) returned
 * BEFORE that point, leaving db->hb_running == 1 and the pthread alive. This test
 * opens a real host environment (so the responder thread actually spawns), forces
 * an error exit by failing the first file-open the close performs (the coordinator
 * hold / reconcile IO, which runs before the teardown point), and asserts the
 * responder was joined anyway (db.hb_running == 0). It is the deterministic
 * red->green replay for the fix:
 *   - pre-fix: close returns an error AND hb_running stays 1  -> FAIL
 *   - post-fix: close returns an error AND hb_running is 0    -> PASS
 *
 * House style matches tests/test_db.c: plain C + Unity, a private per-pid temp
 * db, caller-owned bounded buffers, hostenv wrapped with a one-shot IO fault. The
 * error exit deliberately leaves the db half-closed (coord/handles not reclaimed
 * -- an orthogonal pre-existing concern, not #204), so this test runs with ASan
 * leak detection off (see CMakeLists); UAF/SEGV detection stays on, which is the
 * other half of the proof (a leaked responder faults at exit under ASan).
 */
#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "unity.h"

#include "combolite/cdb_env.h"

#include "cdb_db.h"
#include "cdb_header.h"
#include "cdb_pager.h"

#define PAGE_LOG2 9u
#define PAGE (1u << PAGE_LOG2)
#define NODES 16u

static cdb_db db;
static cdb_db_config cfg;

static uint8_t arena[NODES * 2u * PAGE + 2u * PAGE];
static cdb_pager_node nodes[NODES];
static cdb_free_extent free_list[8192];
static uint8_t record_buf[1024];
static uint8_t cat_work[16384];
static cdb_index_entry cat_entries[512];
static uint8_t cat_page[PAGE];

/* --- hostenv wrapper: a one-shot open() failure, everything else delegated --- */
static cdb_hostenv g_he;
static cdb_env g_real;    /* the genuine host environment (threads + IO) */
static cdb_env_ops g_ops; /* a copy of the host ops with open() overridden */
static cdb_env env;       /* what the db opens against */
static int g_fail_next_open; /* set to 1 to make the next open() return CDB_E_IO */

static char base_path[200];

/* Never actually invoked (the test never commits), but a non-NULL apply spares
 * the test from supplying cfg.doc_buffers for the built-in apply (cdb_db_open
 * requires one of the two). */
static cdb_status stub_apply(void *ctx, cdb_pager *p, const cdb_delta *d)
{
    (void)ctx;
    (void)p;
    (void)d;
    return CDB_OK;
}

static cdb_status wrap_open(void *ctx, const char *path, unsigned flags, cdb_storage *out)
{
    (void)ctx;
    if (g_fail_next_open) {
        g_fail_next_open = 0; /* one-shot: fail exactly one open */
        return CDB_E_IO;
    }
    return g_real.ops->open(g_real.ctx, path, flags, out);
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

static void cleanup_files(void)
{
    char p[512];
    snprintf(p, sizeof p, "%s.cdbarch", base_path);
    unlink(p);
    snprintf(p, sizeof p, "%s.cdbwork/main.0.cdb", base_path);
    unlink(p);
    snprintf(p, sizeof p, "%s.cdbwork/pages.0.cdb", base_path);
    unlink(p);
    snprintf(p, sizeof p, "%s.cdbwork/coord/slot.0", base_path);
    unlink(p);
    snprintf(p, sizeof p, "%s.cdbwork/coord/lock", base_path);
    unlink(p);
    snprintf(p, sizeof p, "%s.cdbwork/coord", base_path);
    rmdir(p);
    snprintf(p, sizeof p, "%s.cdbwork", base_path);
    rmdir(p);
}

void setUp(void)
{
    cdb_hostenv_init(&g_he, &g_real);
    g_ops = *g_real.ops;
    g_ops.open = wrap_open;
    env.ops = &g_ops;
    env.ctx = g_real.ctx; /* delegated ops run against the real host ctx */
    env.accel = NULL;
    env.accel_ctx = NULL;
    g_fail_next_open = 0;

    snprintf(base_path, sizeof base_path, "%s/leak204_%ld", CDB_TEST_TMPDIR, (long)getpid());
    cleanup_files();

    memset(&cfg, 0, sizeof cfg);
    cfg.pager.arena = arena;
    cfg.pager.arena_size = sizeof arena;
    cfg.pager.nodes = nodes;
    cfg.pager.node_cap = NODES;
    cfg.pager.free_list = free_list;
    cfg.pager.free_cap = sizeof free_list / sizeof free_list[0];
    cfg.record_buf = record_buf;
    cfg.record_buf_size = sizeof record_buf;
    cfg.apply = stub_apply;
    cfg.catalog_work.bytes = cat_work;
    cfg.catalog_work.bytes_size = sizeof cat_work;
    cfg.catalog_work.entries = cat_entries;
    cfg.catalog_work.entries_cap = 512;
    cfg.catalog_page = cat_page;
    cfg.durability = CDB_DURABILITY_FULL;
}

void tearDown(void)
{
    cleanup_files();
}

/* The responder thread must spawn on open (so there is something to leak), and
 * must be joined even when close fails. */
static void test_close_error_joins_responder(void)
{
    cdb_header h = settings();
    cdb_status s;

    s = cdb_db_open(&db, &env, base_path, &cfg, &h);
    TEST_ASSERT_EQUAL_INT_MESSAGE(CDB_OK, s, "open failed");

    /* The host environment has thread hooks, so the responder is running. If this
     * ever fails the test is vacuous (nothing to leak) -- treat as a hard error. */
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, db.hb_running, "responder did not start; test is vacuous");

    /* Force an error exit of cdb_db_close: the next file-open it performs (the
     * coordinator hold / reconcile IO, before the normal thread-teardown point)
     * returns CDB_E_IO. */
    g_fail_next_open = 1;
    s = cdb_db_close(&db);
    TEST_ASSERT_NOT_EQUAL_MESSAGE(CDB_OK, s, "close took its success path; adjust the injected op");

    /* #204: the responder must have been joined on the error exit. Pre-fix this
     * is still 1 (thread leaked, outlives the cdb_db -> teardown SIGSEGV). */
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, db.hb_running,
                                  "responder thread outlived a failed cdb_db_close (#204)");
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_close_error_joins_responder);
    return UNITY_END();
}
