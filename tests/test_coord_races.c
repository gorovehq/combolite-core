/* Processes opening, closing and merging at the same moment (spec 5.9.5).
 *
 * Every test is a sweep. One process runs an operation, and at its k-th call to
 * the environment another process runs a whole operation of its own; then the
 * same again at call k + 1, until the operation ends before call k. Whatever
 * the moment, no committed change may be lost and the database must open. */
#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "unity.h"
#include "cdb_coord.h"
#include "cdb_db.h"
#include "cdb_faultenv.h"

#define FCAP (128u * 1024u)
#define PAGE_LOG2 9u
#define PAGE (1u << PAGE_LOG2)
#define NODES 16u
#define DIR "races"
#define SEC 1000000000

static uint8_t env_arena[CDB_FAULTENV_MAX_FILES * 3u * FCAP];
static cdb_fault_record env_records[CDB_FAULTENV_MAX_FILES * 2048u];
static cdb_faultenv fe;
static cdb_env env, hooked; /* the environment, and the same with every call counted */
static cdb_env_ops hooked_ops;
static const uint8_t db_id[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};

struct proc {
    uint8_t arena[NODES * 2u * PAGE + 2u * PAGE];
    cdb_pager_node nodes[NODES];
    cdb_free_extent free_list[1024];
    uint8_t record_buf[1024];
    uint8_t cat_work[24u * 1024u];
    cdb_index_entry cat_entries[512];
    uint8_t cat_page[PAGE];
    cdb_db_config cfg;
    cdb_db db;
};
static struct proc p1, p2, p3;

/* ------------------------------------------------------- the interruption */

static unsigned calls, stop_at; /* run the interruption before call stop_at (from 1) */
static void (*interruption)(void);

static void count_call(void)
{
    if (stop_at == 0 || ++calls != stop_at)
        return;
    stop_at = 0; /* once, and its own calls are not counted */
    interruption();
}

static cdb_status h_open(void *ctx, const char *path, unsigned flags, cdb_storage *out)
{
    count_call();
    return env.ops->open(ctx, path, flags, out);
}
static cdb_status h_remove(void *ctx, const char *path)
{
    count_call();
    return env.ops->remove(ctx, path);
}
static cdb_status h_rename(void *ctx, const char *from, const char *to)
{
    count_call();
    return env.ops->rename(ctx, from, to);
}
static cdb_status h_mkdir(void *ctx, const char *path)
{
    count_call();
    return env.ops->mkdir(ctx, path);
}
static cdb_status h_rmdir(void *ctx, const char *path)
{
    count_call();
    return env.ops->rmdir(ctx, path);
}
static cdb_status h_exists(void *ctx, const char *path, int *exists)
{
    count_call();
    return env.ops->exists(ctx, path, exists);
}
static cdb_status h_sync_dir(void *ctx, const char *path)
{
    count_call();
    return env.ops->sync_dir(ctx, path);
}
static cdb_status h_lock_open(void *ctx, const char *path, int exclusive, cdb_lock **out)
{
    count_call();
    return env.ops->lock_open(ctx, path, exclusive, out);
}
static void h_lock_close(void *ctx, cdb_lock *l)
{
    count_call();
    env.ops->lock_close(ctx, l);
}

/* Runs op with the interruption before its k-th call; 0 once op makes fewer. */
static int interrupted(unsigned k, void (*op)(void), void (*by)(void))
{
    calls = 0;
    interruption = by;
    stop_at = k;
    op();
    if (stop_at == 0)
        return 1;
    stop_at = 0;
    return 0;
}

/* ---------------------------------------------------------- the processes */

/* Entry N is logical page N; keeps the test's key-value pages. */
static cdb_status kv_apply(void *ctx, cdb_pager *p, const cdb_delta *d)
{
    uint8_t val[PAGE];
    cdb_page_header t;
    uint64_t lid;
    cdb_status s;
    (void)ctx;
    if (d->entry_id >= 64)
        return CDB_E_INVALID_ARG;
    while (p->next_lid < 64)
        if ((s = cdb_pager_alloc(p, &lid)) != CDB_OK)
            return s;
    if (d->op == CDB_OP_DELETE)
        return cdb_pager_free(p, d->entry_id);
    if (d->len >= PAGE)
        return CDB_E_INVALID_ARG;
    memcpy(val, d->data, d->len);
    memset(&t, 0, sizeof t);
    t.type = CDB_PAGE_TYPE_DATA_TEST;
    t.store_id = d->store_id;
    return cdb_pager_write(p, d->entry_id, &t, val, d->len);
}

static cdb_status open_proc(struct proc *p)
{
    cdb_header h;
    memset(&p->cfg, 0, sizeof p->cfg);
    p->cfg.pager.arena = p->arena;
    p->cfg.pager.arena_size = sizeof p->arena;
    p->cfg.pager.nodes = p->nodes;
    p->cfg.pager.node_cap = NODES;
    p->cfg.pager.free_list = p->free_list;
    p->cfg.pager.free_cap = sizeof p->free_list / sizeof p->free_list[0];
    p->cfg.record_buf = p->record_buf;
    p->cfg.record_buf_size = sizeof p->record_buf;
    p->cfg.apply = kv_apply;
    p->cfg.catalog_work.bytes = p->cat_work;
    p->cfg.catalog_work.bytes_size = sizeof p->cat_work;
    p->cfg.catalog_work.entries = p->cat_entries;
    p->cfg.catalog_work.entries_cap = 512;
    p->cfg.catalog_page = p->cat_page;
    p->cfg.durability = CDB_DURABILITY_FULL;
    p->cfg.coord.max_coords = 0;
    memset(&h, 0, sizeof h);
    h.order = CDB_ORDER_LITTLE;
    h.layout_flags = CDB_LAYOUT_ADDR64;
    h.default_page_log2 = (uint8_t)PAGE_LOG2;
    memcpy(h.db_id, db_id, 16);
    return cdb_db_open(&p->db, &hooked, DIR "/db", &p->cfg, &h);
}

/* As a crash leaves it: every handle and lock closed, no file touched. */
static void crash_proc(struct proc *p)
{
    cdb_storage_close(&p->db.overlay_st);
    cdb_storage_close(&p->db.journal_st);
    cdb_storage_close(&p->db.archive_st);
    cdb_coord_abandon(&p->db.coord);
}

static cdb_status commit(struct proc *p, uint64_t entry, const char *text)
{
    cdb_status s = cdb_tx_begin(&p->db, CDB_DURABILITY_DEFAULT);
    if (s == CDB_OK
        && (s = cdb_tx_put(&p->db, 1, entry, CDB_OP_REPLACE, text, (uint32_t)strlen(text) + 1u))
               != CDB_OK)
        (void)cdb_tx_abort(&p->db);
    return s != CDB_OK ? s : cdb_tx_commit(&p->db);
}

static const char *value_of(struct proc *p, uint64_t entry)
{
    static uint8_t page[PAGE];
    cdb_page_header h;
    if (cdb_pager_read(&p->db.pager, entry, page, &h) != CDB_OK)
        return "";
    return (const char *)page + cdb_page_payload_offset(p->db.pager.fmt);
}

static char where[64];
static cdb_status got, got_commit; /* what the interruption's open and commit returned */

/* Everybody has closed: a new process must open the database and find it. */
static void check_all(const char *e1, const char *e2, const char *e3)
{
    TEST_ASSERT_EQUAL_INT_MESSAGE(CDB_OK, open_proc(&p1), where);
    if (e1 != NULL)
        TEST_ASSERT_EQUAL_STRING_MESSAGE(e1, value_of(&p1, 1), where);
    if (e2 != NULL)
        TEST_ASSERT_EQUAL_STRING_MESSAGE(e2, value_of(&p1, 2), where);
    if (e3 != NULL)
        TEST_ASSERT_EQUAL_STRING_MESSAGE(e3, value_of(&p1, 3), where);
    TEST_ASSERT_EQUAL_INT_MESSAGE(CDB_OK, cdb_db_close(&p1.db), where);
    {
        int exists = 1;
        TEST_ASSERT_EQUAL_INT(CDB_OK, env.ops->exists(env.ctx, DIR "/db.cdbwork", &exists));
        TEST_ASSERT_FALSE_MESSAGE(exists, where);
    }
}

static void start(void)
{
    cdb_faultenv_config c;
    c.arena = env_arena;
    c.file_capacity = FCAP;
    c.records = env_records;
    c.records_per_file = 2048;
    stop_at = 0;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_faultenv_init(&fe, &c, &env));
    TEST_ASSERT_EQUAL_INT(CDB_OK, env.ops->mkdir(env.ctx, DIR));
    TEST_ASSERT_EQUAL_INT(CDB_OK, env.ops->sync_dir(env.ctx, "."));
    hooked = env;
    hooked_ops = *env.ops;
    hooked_ops.open = h_open;
    hooked_ops.remove = h_remove;
    hooked_ops.rename = h_rename;
    hooked_ops.mkdir = h_mkdir;
    hooked_ops.rmdir = h_rmdir;
    hooked_ops.exists = h_exists;
    hooked_ops.sync_dir = h_sync_dir;
    hooked_ops.lock_open = h_lock_open;
    hooked_ops.lock_close = h_lock_close;
    hooked.ops = &hooked_ops;
    memset(&p1.db, 0, sizeof p1.db);
    memset(&p2.db, 0, sizeof p2.db);
    memset(&p3.db, 0, sizeof p3.db);
    got = got_commit = CDB_E_STATE;
}

void setUp(void)
{
}

void tearDown(void)
{
}

static void settle(struct proc *a, struct proc *b)
{
    int i;
    for (i = 0; i < 4; i++) {
        cdb_faultenv_advance(&fe, SEC / 8);
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_tick(&a->db));
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_tick(&b->db));
    }
}

/* The interruption's open may find the folder locked and give up (CDB_E_BUSY),
 * but nothing else may stop it. */
static void open_or_busy(struct proc *p)
{
    got = open_proc(p);
    if (got != CDB_OK)
        TEST_ASSERT_EQUAL_INT_MESSAGE(CDB_E_BUSY, got, where);
}

/* ------------------------------------------------- a close meets an open */

static void p1_closes(void)
{
    TEST_ASSERT_EQUAL_INT_MESSAGE(CDB_OK, cdb_db_close(&p1.db), where);
}
static void p2_opens(void)
{
    open_or_busy(&p2);
}

static void test_open_during_close(void)
{
    unsigned k;
    int more = 1;
    for (k = 1; more; k++) {
        start();
        snprintf(where, sizeof where, "open at call %u of the close", k);
        TEST_ASSERT_EQUAL_INT(CDB_OK, open_proc(&p1));
        TEST_ASSERT_EQUAL_INT(CDB_OK, commit(&p1, 1, "one"));
        more = interrupted(k, p1_closes, p2_opens);
        if (got != CDB_OK)
            TEST_ASSERT_EQUAL_INT_MESSAGE(CDB_OK, open_proc(&p2), where);
        cdb_faultenv_advance(&fe, SEC);
        TEST_ASSERT_EQUAL_INT_MESSAGE(CDB_OK, cdb_db_tick(&p2.db), where);
        TEST_ASSERT_EQUAL_INT_MESSAGE(CDB_OK, commit(&p2, 2, "two"), where);
        TEST_ASSERT_EQUAL_INT_MESSAGE(CDB_OK, cdb_db_close(&p2.db), where);
        check_all("one", "two", NULL);
    }
    TEST_ASSERT_GREATER_THAN_UINT(10, k);
}

/* The other way round: what the last process saves while a new one opens. */
static void p1_commits_and_closes(void)
{
    TEST_ASSERT_EQUAL_INT_MESSAGE(CDB_OK, commit(&p1, 3, "three"), where);
    p1_closes();
}

static void test_close_during_open(void)
{
    unsigned k;
    int more = 1;
    for (k = 1; more; k++) {
        start();
        snprintf(where, sizeof where, "close at call %u of the open", k);
        TEST_ASSERT_EQUAL_INT(CDB_OK, open_proc(&p1));
        TEST_ASSERT_EQUAL_INT(CDB_OK, commit(&p1, 1, "one"));
        more = interrupted(k, p2_opens, p1_commits_and_closes);
        if (!more)
            p1_commits_and_closes();
        if (got != CDB_OK)
            TEST_ASSERT_EQUAL_INT_MESSAGE(CDB_OK, open_proc(&p2), where);
        cdb_faultenv_advance(&fe, SEC);
        TEST_ASSERT_EQUAL_INT_MESSAGE(CDB_OK, cdb_db_tick(&p2.db), where);
        TEST_ASSERT_EQUAL_INT_MESSAGE(CDB_OK, commit(&p2, 2, "two"), where);
        TEST_ASSERT_EQUAL_INT_MESSAGE(CDB_OK, cdb_db_close(&p2.db), where);
        check_all("one", "two", "three");
    }
    TEST_ASSERT_GREATER_THAN_UINT(10, k);
}

/* ---------------------------------------------- recovery meets a newcomer */

static void p1_opens(void)
{
    TEST_ASSERT_EQUAL_INT_MESSAGE(CDB_OK, open_proc(&p1), where);
}
static void p2_opens_and_commits(void)
{
    open_or_busy(&p2);
    if (got == CDB_OK)
        got_commit = commit(&p2, 2, "two");
}

static void test_open_during_recovery(void)
{
    unsigned k;
    int more = 1;
    for (k = 1; more; k++) {
        start();
        snprintf(where, sizeof where, "open at call %u of a recovery", k);
        TEST_ASSERT_EQUAL_INT(CDB_OK, open_proc(&p1));
        TEST_ASSERT_EQUAL_INT(CDB_OK, commit(&p1, 1, "one"));
        crash_proc(&p1);
        more = interrupted(k, p1_opens, p2_opens_and_commits);
        if (got == CDB_OK)
            TEST_ASSERT_EQUAL_INT_MESSAGE(CDB_OK, cdb_db_close(&p2.db), where);
        p1_closes();
        check_all("one", got_commit == CDB_OK ? "two" : NULL, NULL);
    }
    TEST_ASSERT_GREATER_THAN_UINT(10, k);
}

/* --------------------------------- a merge meets a takeover or a rewrite */

static void p1_reconciles(void)
{
    TEST_ASSERT_EQUAL_INT_MESSAGE(CDB_OK, cdb_db_reconcile(&p1.db), where);
}
static void p3_opens_and_commits(void)
{
    open_or_busy(&p3);
    if (got == CDB_OK)
        got_commit = commit(&p3, 3, "three");
}

/* p2 closed with a change pending. While p1 merges it, p3 opens: were it to
 * take p2's slot over then, p1 could mark p3's first change as merged. */
static void test_takeover_during_merge(void)
{
    unsigned k, committed = 0;
    int more = 1;
    for (k = 1; more; k++) {
        start();
        snprintf(where, sizeof where, "takeover at call %u of the merge", k);
        TEST_ASSERT_EQUAL_INT(CDB_OK, open_proc(&p1));
        TEST_ASSERT_EQUAL_INT(CDB_OK, open_proc(&p2));
        settle(&p1, &p2);
        TEST_ASSERT_EQUAL_INT(CDB_OK, commit(&p2, 2, "two"));
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&p2.db));
        more = interrupted(k, p1_reconciles, p3_opens_and_commits);
        p1_reconciles();
        if (got == CDB_OK)
            TEST_ASSERT_EQUAL_INT_MESSAGE(CDB_OK, cdb_db_close(&p3.db), where);
        p1_closes();
        committed += got_commit == CDB_OK;
        check_all(NULL, "two", got_commit == CDB_OK ? "three" : NULL);
    }
    TEST_ASSERT_GREATER_THAN_UINT(10, committed);
}

static void p2_collides(void)
{
    got_commit = commit(&p2, 4, "late");
}

/* p2 is alive with two changes and an aborted one between them. While p1
 * merges, p2 loses a collision, and rewrites its journal without the aborted
 * one: the second change is now elsewhere in the file. */
static void test_journal_rewritten_during_merge(void)
{
    unsigned k, rewrites = 0;
    int more = 1;
    for (k = 1; more; k++) {
        start();
        snprintf(where, sizeof where, "rewrite at call %u of the merge", k);
        TEST_ASSERT_EQUAL_INT(CDB_OK, open_proc(&p1));
        TEST_ASSERT_EQUAL_INT(CDB_OK, open_proc(&p2));
        settle(&p1, &p2);
        TEST_ASSERT_EQUAL_INT(CDB_OK, commit(&p2, 1, "one"));
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_begin(&p2.db, CDB_DURABILITY_DEFAULT));
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_put(&p2.db, 1, 5, CDB_OP_REPLACE, "dropped", 8));
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_abort(&p2.db));
        TEST_ASSERT_EQUAL_INT(CDB_OK, commit(&p2, 3, "three"));
        TEST_ASSERT_EQUAL_INT(CDB_OK, commit(&p1, 4, "early"));
        more = interrupted(k, p1_reconciles, p2_collides);
        rewrites += got_commit == CDB_E_COLLISION;
        TEST_ASSERT_EQUAL_INT_MESSAGE(CDB_OK, cdb_db_close(&p2.db), where);
        p1_closes();
        check_all("one", NULL, "three");
    }
    TEST_ASSERT_GREATER_THAN_UINT(10, rewrites);
}

/* ---------------------------------------------------- a crash in a close */

/* Two processes, each with a change in its journal; the one that will close
 * first holds the baton. The other's journal ends with an aborted change, so
 * closing with nothing left to merge still rewrites it. */
static void two_to_close(void)
{
    start();
    TEST_ASSERT_EQUAL_INT(CDB_OK, open_proc(&p1));
    TEST_ASSERT_EQUAL_INT(CDB_OK, open_proc(&p2));
    settle(&p1, &p2);
    TEST_ASSERT_EQUAL_INT(CDB_OK, commit(&p2, 2, "two"));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_reconcile(&p1.db));
    settle(&p1, &p2);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_begin(&p2.db, CDB_DURABILITY_DEFAULT));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_put(&p2.db, 1, 5, CDB_OP_REPLACE, "dropped", 8));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_abort(&p2.db));
    TEST_ASSERT_EQUAL_INT(CDB_OK, commit(&p1, 1, "one"));
}

/* The machine stops at each write of one process's close while the other is
 * open, in every way a disk can lose what was not synced. first: which. */
static void crash_in_close(struct proc *first)
{
    static const cdb_crash_mode modes[] = {CDB_CRASH_DROP_UNSYNCED, CDB_CRASH_KEEP_PREFIX,
                                           CDB_CRASH_TORN, CDB_CRASH_REORDER};
    uint64_t ops, op;
    unsigned m;
    two_to_close();
    ops = fe.clock.ops;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&first->db));
    ops = fe.clock.ops - ops;
    TEST_ASSERT_TRUE(ops > 3);
    crash_proc(first == &p1 ? &p2 : &p1);
    for (m = 0; m < sizeof modes / sizeof modes[0]; m++) {
        for (op = 1; op <= ops; op++) {
            snprintf(where, sizeof where, "crash at write %u of the close, mode %u", (unsigned)op,
                     m);
            two_to_close();
            cdb_faultenv_arm(&fe, op, modes[m], 1, 100);
            (void)cdb_db_close(&first->db);
            cdb_faultenv_crash_now(&fe, modes[m], 1, 100);
            cdb_faultenv_reboot(&fe);
            check_all("one", "two", NULL);
        }
    }
}
static void test_crash_in_close_with_baton(void)
{
    crash_in_close(&p1);
}
static void test_crash_in_close_without_baton(void)
{
    crash_in_close(&p2);
}

/* ------------------------------------------------------ the lock itself */

/* On real files: a lock taken on a file that its last holder removes excludes
 * nobody. Processes take the lock, make a marker that must not exist yet,
 * remove both and let go. */
static void test_lock_on_removed_file(void)
{
    enum { PROCS = 4, ROUNDS = 1500 };
    char dir[] = "/tmp/cdb_racesXXXXXX", lock[64], marker[64];
    pid_t pids[PROCS];
    int i, bad = 0;
    TEST_ASSERT_NOT_NULL(mkdtemp(dir));
    snprintf(lock, sizeof lock, "%s/lock", dir);
    snprintf(marker, sizeof marker, "%s/marker", dir);
    for (i = 0; i < PROCS; i++) {
        pids[i] = fork();
        TEST_ASSERT_TRUE(pids[i] >= 0);
        if (pids[i] == 0) {
            static cdb_hostenv he;
            cdb_env h;
            int done = 0;
            cdb_hostenv_init(&he, &h);
            while (done < ROUNDS) {
                cdb_lock *l;
                cdb_storage st;
                cdb_status s = h.ops->lock_open(h.ctx, lock, 1, &l);
                if (s == CDB_E_BUSY)
                    continue;
                if (s != CDB_OK
                    || h.ops->open(h.ctx, marker, CDB_ENV_CREATE | CDB_ENV_EXCL, &st) != CDB_OK)
                    _exit(1); /* another process is in here too */
                cdb_storage_close(&st);
                if (h.ops->remove(h.ctx, marker) != CDB_OK || h.ops->remove(h.ctx, lock) != CDB_OK)
                    _exit(1);
                h.ops->lock_close(h.ctx, l);
                done++;
            }
            _exit(0);
        }
    }
    for (i = 0; i < PROCS; i++) {
        int st = 1;
        TEST_ASSERT_EQUAL_INT(pids[i], waitpid(pids[i], &st, 0));
        bad += st != 0;
    }
    (void)unlink(marker);
    (void)unlink(lock);
    (void)rmdir(dir);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, bad, "two processes held the lock at once");
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_open_during_close);
    RUN_TEST(test_close_during_open);
    RUN_TEST(test_open_during_recovery);
    RUN_TEST(test_takeover_during_merge);
    RUN_TEST(test_journal_rewritten_during_merge);
    RUN_TEST(test_crash_in_close_with_baton);
    RUN_TEST(test_crash_in_close_without_baton);
    RUN_TEST(test_lock_on_removed_file);
    return UNITY_END();
}
