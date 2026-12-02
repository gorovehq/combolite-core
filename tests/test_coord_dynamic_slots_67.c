/* ADR-0013 Slice C2 -- dynamic coordinator slot count + caller-owned work
 * memory + bitmap scan + accessors (#67).
 *
 * Adversarial battery: this slice sizes the slot count from an untrusted,
 * crash-corruptible on-disk slot listing and manages a per-slot work block, so
 * it ships the standing adversarial set -- sizing from a sparse/forged listing,
 * fail-closed out-of-budget on a missing/too-small buffer, env-alloc lifetime
 * (no leak, no free of caller memory), 1-5 digit name accept/reject with a
 * deterministic name fuzz, and the no-open-storm property (only listed slot
 * files are opened, never 0..cap).
 *
 * red->green: each test names the lever it guards. Drop the 1-5-digit widening
 * in on_name and the oversize-name rejects pass vacuously; drop the bitmap scan
 * (open 0..cap) and the no-storm count explodes; drop coord_free_work's owned
 * guard and the env-alloc-free / caller-buffer-untouched tests fail. Run under
 * the core-cpu-debug preset (ASan + UBSan).
 *
 * The N-writer-above-64 criterion is demonstrated here through the sized slot
 * COUNT exceeding 64 (the fault environment caps total files well below 64, so
 * 65 live slot files is not representable); multi-writer correctness beyond the
 * old fixed max rides on the existing test_multiwriter_open / test_threads. */
#define _POSIX_C_SOURCE 200809L

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "unity.h"
#include "combolite/cdb_storage.h"
#include "cdb_coord.h"
#include "cdb_db.h"
#include "cdb_faultenv.h"

#define FCAP (64u * 1024u)
#define DIR "w"
#define COORD DIR "/coord"

static uint8_t env_arena[CDB_FAULTENV_MAX_FILES * 3u * FCAP];
static cdb_fault_record env_records[CDB_FAULTENV_MAX_FILES * 1024u];
static cdb_faultenv fe;
static cdb_env env;

static const uint8_t db_id[16] = {3, 1, 4, 1, 5, 9, 2, 6, 5, 3, 5, 8, 9, 7, 9, 3};

/* Coordinators the sleep hook keeps beating, so a second joiner sees the first
 * as live (fallback liveness; spec 5.8). */
static cdb_coord *beating[4];
static unsigned nbeating;

static void beat_others(void *arg)
{
    unsigned i;
    (void)arg;
    for (i = 0; i < nbeating; i++)
        if (beating[i]->joined)
            (void)cdb_coord_beat(beating[i], 0);
}

void setUp(void)
{
    cdb_faultenv_config c;
    c.arena = env_arena;
    c.file_capacity = FCAP;
    c.records = env_records;
    c.records_per_file = 1024;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_faultenv_init(&fe, &c, &env));
    TEST_ASSERT_EQUAL_INT(CDB_OK, env.ops->mkdir(env.ctx, DIR));
    TEST_ASSERT_EQUAL_INT(CDB_OK, env.ops->sync_dir(env.ctx, "."));
    nbeating = 0;
    cdb_faultenv_on_sleep(&fe, beat_others, NULL);
}

void tearDown(void)
{
}

static cdb_status join_cfg(cdb_coord *c, unsigned max_coords)
{
    cdb_coord_config cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.max_coords = max_coords;
    return cdb_coord_join(c, &env, COORD, db_id, CDB_ORDER_LITTLE, &cfg);
}

/* Writes a slot-named file (two zeroed halves: a well-formed name, garbage
 * content, so the scan reads it, finds it invalid, and treats the slot as
 * empty). The sizing listing still counts the name toward the slot count. */
static void make_named_file(const char *name)
{
    char path[CDB_COORD_PATH];
    cdb_storage st;
    uint8_t zero[2u * CDB_COORD_HALF];
    (void)env.ops->mkdir(env.ctx, COORD);
    memset(zero, 0, sizeof zero);
    snprintf(path, sizeof path, "%s/%s", COORD, name);
    TEST_ASSERT_EQUAL_INT(CDB_OK, env.ops->open(env.ctx, path, CDB_ENV_CREATE, &st));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_storage_program(&st, 0, zero, sizeof zero));
    cdb_storage_close(&st);
    TEST_ASSERT_EQUAL_INT(CDB_OK, env.ops->sync_dir(env.ctx, COORD));
}

/* ------------------------------------------------------------ AC1: shape */

static void test_struct_fields_and_slots_max(void)
{
    static cdb_coord c;
    TEST_ASSERT_EQUAL_UINT(65534u, CDB_COORD_SLOTS_MAX);
    TEST_ASSERT_EQUAL_UINT(0xFFFFu, CDB_COORD_NO_PRIMARY);
    TEST_ASSERT_EQUAL_INT(CDB_OK, join_cfg(&c, 8));
    /* The published dynamic fields exist and the slot state lives in the work
     * block, not inline. */
    TEST_ASSERT_EQUAL_UINT(8u, c.nslots);
    TEST_ASSERT_TRUE(c.hi <= c.nslots);
    TEST_ASSERT_NOT_NULL(c.peers);
    TEST_ASSERT_NOT_NULL(c.work);
    TEST_ASSERT_NOT_NULL(c.primary_lock); /* C3: the primary holds coord/primary's lock */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_leave(&c));
}

/* ------------------------------------------------------------ AC2: sizing */

static void size_at(unsigned max_coords, unsigned expect_nslots)
{
    static cdb_coord c;
    TEST_ASSERT_EQUAL_INT(CDB_OK, join_cfg(&c, max_coords));
    TEST_ASSERT_EQUAL_UINT(expect_nslots, c.nslots);
    /* The work the join sized matches the public accessor exactly. */
    TEST_ASSERT_EQUAL_UINT64((uint64_t)cdb_coord_work_size(expect_nslots),
                             (uint64_t)cdb_coord_work_size(c.nslots));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_leave(&c));
}

static void test_sizing_2_64_65534(void)
{
    size_at(2u, 2u);
    size_at(64u, 64u);
    size_at(65534u, 65534u);
    /* 0 selects the host profile default (64); over the cap clamps. */
    size_at(0u, 64u);
    size_at(70000u, 65534u);
}

/* ------------------------------------------------------------ AC3: out of budget */

static void test_out_of_budget_missing_and_small(void)
{
    static cdb_coord c;
    cdb_coord_config cfg;
    cdb_env noalloc;
    cdb_env_ops ops;
    size_t need;
    static uint8_t buf[32u * 1024u];

    memset(&cfg, 0, sizeof cfg);
    cfg.max_coords = 8;
    need = cdb_coord_work_size(8u);
    TEST_ASSERT_TRUE(need <= sizeof buf);

    /* An environment with no alloc hook models the mcu / no-heap profile. */
    ops = *env.ops;
    ops.alloc = NULL;
    ops.free = NULL;
    noalloc = env;
    noalloc.ops = &ops;

    /* Missing buffer -> fail closed, nothing created. */
    TEST_ASSERT_EQUAL_INT(CDB_E_OUT_OF_BUDGET,
                          cdb_coord_join_work(&c, &noalloc, COORD, db_id, CDB_ORDER_LITTLE, &cfg,
                                              NULL, NULL, NULL, 0));
    /* One byte short -> fail closed. */
    TEST_ASSERT_EQUAL_INT(CDB_E_OUT_OF_BUDGET,
                          cdb_coord_join_work(&c, &noalloc, COORD, db_id, CDB_ORDER_LITTLE, &cfg,
                                              NULL, NULL, buf, need - 1u));
    /* A big-enough buffer opens, with no heap taken. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_join_work(&c, &noalloc, COORD, db_id, CDB_ORDER_LITTLE,
                                                      &cfg, NULL, NULL, buf, need));
    TEST_ASSERT_EQUAL_UINT(0u, cdb_faultenv_live_allocs(&fe));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_leave(&c));
}

/* ------------------------------------------------------------ AC4: env-alloc frees */

static void test_host_env_alloc_fallback_frees(void)
{
    static cdb_coord c;
    TEST_ASSERT_EQUAL_UINT(0u, cdb_faultenv_live_allocs(&fe));
    TEST_ASSERT_EQUAL_INT(CDB_OK, join_cfg(&c, 8)); /* no buffer -> host env-allocs */
    TEST_ASSERT_TRUE(c.work_owned);
    TEST_ASSERT_TRUE(cdb_faultenv_live_allocs(&fe) >= 1u);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_leave(&c));
    TEST_ASSERT_EQUAL_UINT(0u, cdb_faultenv_live_allocs(&fe)); /* freed at leave */
}

/* ------------------------------------------------------------ AC5: config ABI */

static void test_config_abi_offsets_and_size(void)
{
    /* The two new fields are appended after doc_compress -- every prior field
     * keeps its offset -- and the reported size reflects them. */
    TEST_ASSERT_TRUE(offsetof(cdb_db_config, coord_work) > offsetof(cdb_db_config, doc_compress));
    TEST_ASSERT_TRUE(offsetof(cdb_db_config, coord_work_size)
                     > offsetof(cdb_db_config, coord_work));
    TEST_ASSERT_EQUAL_UINT64((uint64_t)sizeof(cdb_db_config), (uint64_t)cdb_db_config_size());
}

/* ------------------------------------------------------------ AC6: name parse */

static void test_on_name_1_to_5_digits_reject_oversize(void)
{
    static cdb_coord c;
    /* Accepted slot names: 1-5 digits, no leading zero, value < 65534. */
    make_named_file("0");
    make_named_file("5");
    make_named_file("65533");
    /* Not slot names: six digits, out of range, leading zero, trailing letter. */
    make_named_file("123456");
    make_named_file("65534");
    make_named_file("007");
    make_named_file("99999a");

    TEST_ASSERT_EQUAL_INT(CDB_OK, join_cfg(&c, 2)); /* sizes to cover 65533 */
    TEST_ASSERT_EQUAL_UINT(65534u, c.nslots);       /* max(2, 65533 + 1) */
    TEST_ASSERT_EQUAL_UINT(65534u, c.hi);           /* one past the highest accepted name */
    TEST_ASSERT_TRUE(cdb_coord_slot_listed(&c, 5u));
    TEST_ASSERT_TRUE(cdb_coord_slot_listed(&c, 65533u));
    TEST_ASSERT_FALSE(cdb_coord_slot_listed(&c, 7u));    /* "007" rejected (leading zero) */
    TEST_ASSERT_FALSE(cdb_coord_slot_listed(&c, 1234u)); /* nothing there */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_leave(&c));
}

/* ------------------------------------------------------------ AC7: no open storm */

static cdb_status (*real_open)(void *, const char *, unsigned, cdb_storage *);
static unsigned slot_file_opens;

static int is_slot_name(const char *path)
{
    const char *b = strrchr(path, '/');
    if (b == NULL || *++b == '\0')
        return 0;
    for (; *b != '\0'; b++)
        if (*b < '0' || *b > '9')
            return 0;
    return 1; /* basename is all digits -> a slot file */
}

static cdb_status counting_open(void *ctx, const char *path, unsigned flags, cdb_storage *out)
{
    if (is_slot_name(path))
        slot_file_opens++;
    return real_open(ctx, path, flags, out);
}

static void test_scan_opens_only_listed_no_storm(void)
{
    static cdb_coord c;
    cdb_coord_config cfg;
    cdb_env wrapped;
    cdb_env_ops ops;

    make_named_file("60000"); /* one high, sparse slot file */

    ops = *env.ops;
    real_open = env.ops->open;
    ops.open = counting_open;
    wrapped = env;
    wrapped.ops = &ops;
    slot_file_opens = 0;

    memset(&cfg, 0, sizeof cfg);
    cfg.max_coords = 2;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_join_work(&c, &wrapped, COORD, db_id, CDB_ORDER_LITTLE,
                                                      &cfg, NULL, NULL, NULL, 0));
    TEST_ASSERT_EQUAL_UINT(60001u, c.nslots); /* sized from the high slot file */
    /* Only listed slot files are opened -- not 0..60000. A generous ceiling
     * (well under the slot count) proves there is no open storm. */
    TEST_ASSERT_TRUE_MESSAGE(slot_file_opens < 32u, "slot-file open storm (AC7)");
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_leave(&c));
}

/* ------------------------------------------------------------ AC8: high-slot sizing */

static void test_sizing_from_high_slot_file(void)
{
    static cdb_coord c;
    /* A slot file above the configured max forces the slot count up to cover
     * it (so its pending journal can be found and merged -- the db-level
     * merge-exactly-once is covered by the recovery suite). */
    make_named_file("200");
    TEST_ASSERT_EQUAL_INT(CDB_OK, join_cfg(&c, 2));
    TEST_ASSERT_EQUAL_UINT(201u, c.nslots); /* k + 1, not the configured 2 */
    TEST_ASSERT_EQUAL_UINT(201u, c.hi);
    TEST_ASSERT_TRUE(cdb_coord_slot_listed(&c, 200u));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_leave(&c));
}

/* ------------------------------------------------------------ AC9: count > 64, primary (C3) */

static void test_nslots_above_64_primary_access(void)
{
    static cdb_coord a, b;
    int exists = 0;

    TEST_ASSERT_EQUAL_INT(CDB_OK, join_cfg(&a, 70)); /* capacity beyond the old fixed 64 */
    beating[nbeating++] = &a;
    TEST_ASSERT_EQUAL_INT(CDB_OK, join_cfg(&b, 70));
    TEST_ASSERT_EQUAL_UINT(70u, a.nslots);
    TEST_ASSERT_EQUAL_UINT(70u, b.nslots);
    TEST_ASSERT_TRUE(a.me.slot < 70u && b.me.slot < 70u);
    TEST_ASSERT_TRUE(a.me.slot != b.me.slot); /* lowest free taken, distinct */

    /* C3: the first joiner is primary and publishes coord/primary; the second
     * adopts its count and names it as the primary. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, env.ops->exists(env.ctx, COORD "/primary", &exists));
    TEST_ASSERT_TRUE(exists);
    TEST_ASSERT_EQUAL_UINT(a.me.slot, cdb_coord_primary_slot(&a));
    TEST_ASSERT_EQUAL_UINT(a.me.slot, cdb_coord_primary_slot(&b));

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_leave(&b));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_leave(&a));
}

/* ------------------------------------------------------------ AC10: accessors */

static void test_accessors(void)
{
    static cdb_coord c;
    TEST_ASSERT_EQUAL_INT(CDB_OK, join_cfg(&c, 8));

    /* cdb_coord_work_size is strictly monotonic in the slot count. */
    TEST_ASSERT_TRUE(cdb_coord_work_size(2u) < cdb_coord_work_size(64u));
    TEST_ASSERT_TRUE(cdb_coord_work_size(64u) < cdb_coord_work_size(65534u));

    /* cdb_coord_peer_at is in bounds for a real slot, NULL past the count. */
    TEST_ASSERT_NOT_NULL(cdb_coord_peer_at(&c, c.me.slot));
    TEST_ASSERT_EQUAL_PTR(&c.peers[c.me.slot], cdb_coord_peer_at(&c, c.me.slot));
    TEST_ASSERT_NULL(cdb_coord_peer_at(&c, c.nslots));
    TEST_ASSERT_NULL(cdb_coord_peer_at(&c, c.nslots + 1000u));

    /* C3: the lone coordinator is the primary and names its own slot. */
    TEST_ASSERT_EQUAL_UINT(c.me.slot, cdb_coord_primary_slot(&c));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_leave(&c));
}

/* ------------------------------------------------------------ AC11: ownership */

static void test_leave_frees_owned_not_caller_owned(void)
{
    static cdb_coord c;
    cdb_coord_config cfg;
    static uint8_t buf[32u * 1024u];
    size_t need = cdb_coord_work_size(8u);
    unsigned i;

    /* (a) env-owned: freed at leave, no leak. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, join_cfg(&c, 8));
    TEST_ASSERT_TRUE(c.work_owned);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_leave(&c));
    TEST_ASSERT_EQUAL_UINT(0u, cdb_faultenv_live_allocs(&fe));

    /* (b) caller-owned: never freed by the core; the buffer stays the caller's. */
    TEST_ASSERT_TRUE(need <= sizeof buf);
    for (i = 0; i < sizeof buf; i++)
        buf[i] = 0xA5u; /* a canary the core must never corrupt after leave */
    memset(&cfg, 0, sizeof cfg);
    cfg.max_coords = 8;
    {
        cdb_env noalloc = env;
        cdb_env_ops ops = *env.ops;
        ops.alloc = NULL; /* force caller memory: no env-alloc available */
        ops.free = NULL;
        noalloc.ops = &ops;
        TEST_ASSERT_EQUAL_INT(CDB_OK,
                              cdb_coord_join_work(&c, &noalloc, COORD, db_id, CDB_ORDER_LITTLE,
                                                  &cfg, NULL, NULL, buf, sizeof buf));
        TEST_ASSERT_FALSE(c.work_owned);
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_leave(&c));
        /* The tail of the buffer, past the work the core used, is untouched:
         * the core neither freed nor wrote beyond its sized block. */
        for (i = (unsigned)need; i < sizeof buf; i++)
            TEST_ASSERT_EQUAL_UINT8(0xA5u, buf[i]);
        /* Re-open into the same handle is idempotent (no double free / leak). */
        TEST_ASSERT_EQUAL_INT(CDB_OK,
                              cdb_coord_join_work(&c, &noalloc, COORD, db_id, CDB_ORDER_LITTLE,
                                                  &cfg, NULL, NULL, buf, sizeof buf));
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_leave(&c));
    }
    TEST_ASSERT_EQUAL_UINT(0u, cdb_faultenv_live_allocs(&fe));
}

/* ------------------------------------------------------------ AC14: fuzz + bounds */

/* A deterministic name generator injected into the real listing: for arbitrary
 * byte names on_name must only accept (set a bit in range) or reject -- never
 * hang, overflow, or set a bit out of bounds. The coordinator then reads each
 * "listed" phantom slot, finds no file, and treats it as empty. */
static cdb_status (*real_list)(void *, const char *, int (*)(void *, const char *), void *);
static uint64_t fuzz_state;

static uint64_t fuzz_next(void)
{
    fuzz_state = fuzz_state * 6364136223846793005ull + 1442695040888963407ull;
    return fuzz_state >> 33;
}

static cdb_status fuzzing_list(void *ctx, const char *dir, int (*fn)(void *, const char *),
                               void *arg)
{
    char name[12];
    unsigned k, len, i;
    cdb_status s = real_list(ctx, dir, fn, arg);
    if (s != CDB_OK)
        return s;
    for (k = 0; k < 400u; k++) {
        len = (unsigned)(fuzz_next() % 8u); /* 0..7 chars: spans the 1-5 window and past it */
        for (i = 0; i < len; i++) {
            unsigned r = (unsigned)(fuzz_next() % 12u);
            name[i] = r < 10u ? (char)('0' + r) : (r == 10u ? 'a' : '-');
        }
        name[len] = '\0';
        if (fn(arg, name) != 0)
            break;
    }
    return CDB_OK;
}

static void test_fuzz_on_name_and_worksize_bounds(void)
{
    static cdb_coord c;
    cdb_coord_config cfg;
    cdb_env wrapped;
    cdb_env_ops ops;
    size_t prev, n;

    /* on_name fuzz through the real join path: arbitrary names never crash and
     * never push the slot count past the cap (fail-closed sizing). */
    fuzz_state = 0x1234567u;
    ops = *env.ops;
    real_list = env.ops->list;
    ops.list = fuzzing_list;
    wrapped = env;
    wrapped.ops = &ops;
    memset(&cfg, 0, sizeof cfg);
    cfg.max_coords = 4;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_join_work(&c, &wrapped, COORD, db_id, CDB_ORDER_LITTLE,
                                                      &cfg, NULL, NULL, NULL, 0));
    TEST_ASSERT_TRUE(c.nslots >= 4u && c.nslots <= CDB_COORD_SLOTS_MAX);
    TEST_ASSERT_TRUE(c.hi <= c.nslots);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_leave(&c));

    /* cdb_coord_work_size is finite, monotonic, and overflow-free to the cap. */
    prev = 0;
    for (n = 1; n <= CDB_COORD_SLOTS_MAX; n = n < 1000 ? n + 137 : n * 3) {
        size_t w = cdb_coord_work_size((unsigned)n);
        TEST_ASSERT_TRUE(w > prev); /* strictly grows: no wrap */
        TEST_ASSERT_TRUE(w > n);    /* at least a byte per slot */
        prev = w;
    }
    /* The cap's block is bounded and sane (no integer overflow, CWE-190). */
    TEST_ASSERT_TRUE(cdb_coord_work_size(CDB_COORD_SLOTS_MAX) < 64u * 1024u * 1024u);
    TEST_ASSERT_EQUAL_UINT64((uint64_t)cdb_coord_work_size(0u),
                             (uint64_t)cdb_coord_work_size(1u)); /* 0 clamps up to 1 */
}

/* ------------------------------------------------------------ AC15: red->green levers */

static void test_red_green_levers(void)
{
    static cdb_coord c;

    /* Lever: 1-5-digit on_name. "65533" grows hi to 65534; the oversize/foreign
     * names do not. Narrow the accept window and these flip. */
    make_named_file("65533");
    make_named_file("65534");  /* out of range */
    make_named_file("123456"); /* six digits */
    TEST_ASSERT_EQUAL_INT(CDB_OK, join_cfg(&c, 2));
    TEST_ASSERT_EQUAL_UINT(65534u, c.hi); /* only "65533" counted */
    TEST_ASSERT_EQUAL_UINT(65534u, c.nslots);
    TEST_ASSERT_TRUE(cdb_coord_slot_listed(&c, 65533u));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_leave(&c));

    /* Lever: PRIORITY_LIMIT = 2*nslots sizing grows the work block with the
     * slot count (not a fixed 64). */
    TEST_ASSERT_TRUE(cdb_coord_work_size(128u) > cdb_coord_work_size(64u));
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_struct_fields_and_slots_max);
    RUN_TEST(test_sizing_2_64_65534);
    RUN_TEST(test_out_of_budget_missing_and_small);
    RUN_TEST(test_host_env_alloc_fallback_frees);
    RUN_TEST(test_config_abi_offsets_and_size);
    RUN_TEST(test_on_name_1_to_5_digits_reject_oversize);
    RUN_TEST(test_scan_opens_only_listed_no_storm);
    RUN_TEST(test_sizing_from_high_slot_file);
    RUN_TEST(test_nslots_above_64_primary_access);
    RUN_TEST(test_accessors);
    RUN_TEST(test_leave_frees_owned_not_caller_owned);
    RUN_TEST(test_fuzz_on_name_and_worksize_bounds);
    RUN_TEST(test_red_green_levers);
    return UNITY_END();
}
