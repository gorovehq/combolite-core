/* ADR-0013 Slice C3 -- Step-6 primary election: the durable coord/primary
 * record, lock-mode rank re-election in beat_body, the non-blocking next-try
 * timer, hold_all take/remove, and the fallback unlocked write + adopt (#67).
 *
 * Adversarial battery: coord/primary is durable election state parsed from an
 * untrusted, crash-corruptible multi-process file, so this ships the standing
 * set -- a deterministic decoder fuzz (only CORRUPT/MALFORMED/OK, ASan+UBSan),
 * torn/mid-rewrite handling, the nslots>=highest+1 and reserved-zero fail-closed
 * verdicts, the three-process kill matrix (with and without the baton), and a
 * host-thread test with REAL flock.
 *
 * red->green: each negative test names the lever it guards --
 *  * a re-elected primary publishing its OWN config count (not the in-memory
 *    nslots) => the adopted count would change; test_reelection_keeps_nslots
 *    asserts the exact adopted value.
 *  * dropping the "highest-slot + 1" raise => test_corrupt_nslots_below_hi would
 *    accept an out-of-range count instead of CDB_E_CORRUPT.
 *  * skipping the CRC check => test_decode_torn_is_corrupt would accept a
 *    tampered record as valid.
 *  * dropping the settle*rank window => test_rank_delay_non_blocking would see a
 *    higher-priority (rank>0) survivor jump the queue to primary.
 *  * a long sleep reintroduced in beat_body => test_rank_delay_non_blocking's
 *    sleep-count assertion fires.
 *
 * Run under the core-cpu-debug preset (ASan + UBSan). */
#define _POSIX_C_SOURCE 200809L

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "unity.h"
#include "cdb_coord.h"
#include "cdb_crc32c.h"
#include "cdb_endian.h"
#include "cdb_faultdev.h"
#include "cdb_faultenv.h"
#include "combolite/cdb_env.h"
#include "combolite/cdb_storage.h"

#define FCAP (64u * 1024u)
#define DIR "w"
#define COORD DIR "/coord"
#define PRIMARY COORD "/primary"

static uint8_t env_arena[CDB_FAULTENV_MAX_FILES * 3u * FCAP];
static cdb_fault_record env_records[CDB_FAULTENV_MAX_FILES * 1024u];
static cdb_faultenv fe;
static cdb_env env;

static const uint8_t db_id[16] = {7, 1, 8, 2, 8, 1, 8, 2, 8, 4, 5, 9, 0, 4, 5, 2};

/* Coordinators the sleep hook keeps beating, so one joiner/elector sees the
 * others as live (fallback liveness; spec 5.8). Lock liveness needs no beats,
 * but beating is harmless and covers the settle windows. */
static cdb_coord *beating[4];
static unsigned nbeating;
static unsigned sleep_count; /* sleep-hook invocations: the stall detector */

static void beat_others(void *arg)
{
    unsigned i;
    (void)arg;
    sleep_count++;
    for (i = 0; i < nbeating; i++)
        if (beating[i]->joined && !beating[i]->lost)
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
    sleep_count = 0;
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

static int primary_exists(void)
{
    int e = 0;
    TEST_ASSERT_EQUAL_INT(CDB_OK, env.ops->exists(env.ctx, PRIMARY, &e));
    return e;
}

/* Reads the current coord/primary record, asserting it is valid. */
static void read_primary(cdb_coord_primary_rec *r)
{
    uint8_t h[CDB_COORD_HALF];
    cdb_storage st;
    TEST_ASSERT_EQUAL_INT(CDB_OK, env.ops->open(env.ctx, PRIMARY, CDB_ENV_READONLY, &st));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_storage_read(&st, 0, h, sizeof h));
    cdb_storage_close(&st);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_primary_decode(h, CDB_ORDER_LITTLE, r));
}

/* Writes a raw 512-byte coord/primary block (for the crafted negatives). */
static void write_raw_primary(const uint8_t *h)
{
    cdb_storage st;
    (void)env.ops->mkdir(env.ctx, COORD);
    TEST_ASSERT_EQUAL_INT(CDB_OK, env.ops->open(env.ctx, PRIMARY, CDB_ENV_CREATE, &st));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_storage_program(&st, 0, h, CDB_COORD_HALF));
    cdb_storage_close(&st);
    TEST_ASSERT_EQUAL_INT(CDB_OK, env.ops->sync_dir(env.ctx, COORD));
}

/* A well-named but garbage (zeroed) slot file, so the sizing listing counts it
 * toward hi but the scan sees it as empty. */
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

/* ---------------------------------------------- AC1: record codec round-trip */

static void test_primary_record_roundtrip(void)
{
    cdb_coord_primary_rec in, out;
    uint8_t h[CDB_COORD_HALF];
    unsigned i;

    memset(&in, 0, sizeof in);
    in.slot = 7;
    in.nslots = 64;
    memcpy(in.db_id, db_id, 16);
    for (i = 0; i < 16; i++)
        in.session[i] = (uint8_t)(0x20u + i);

    cdb_coord_primary_encode(&in, CDB_ORDER_LITTLE, h);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_primary_decode(h, CDB_ORDER_LITTLE, &out));
    TEST_ASSERT_EQUAL_UINT(7u, out.slot);
    TEST_ASSERT_EQUAL_UINT(64u, out.nslots);
    TEST_ASSERT_EQUAL_INT(0, memcmp(out.db_id, db_id, 16));
    TEST_ASSERT_EQUAL_INT(0, memcmp(out.session, in.session, 16));

    /* The byte order is part of the self-describing header: reading it the other
     * way round is torn, never a silent misparse. */
    TEST_ASSERT_EQUAL_INT(CDB_E_CORRUPT, cdb_coord_primary_decode(h, CDB_ORDER_BIG, &out));

    /* Big-endian round-trips on its own. */
    cdb_coord_primary_encode(&in, CDB_ORDER_BIG, h);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_primary_decode(h, CDB_ORDER_BIG, &out));
    TEST_ASSERT_EQUAL_UINT(64u, out.nslots);
}

/* ---------------------------------------------- AC2: fail-closed decode verdicts */

static void test_decode_bad_magic_and_epoch(void)
{
    cdb_coord_primary_rec in, out;
    uint8_t h[CDB_COORD_HALF];
    memset(&in, 0, sizeof in);
    in.slot = 1;
    in.nslots = 4;

    cdb_coord_primary_encode(&in, CDB_ORDER_LITTLE, h);
    h[0] ^= 0xFFu; /* magic */
    TEST_ASSERT_EQUAL_INT(CDB_E_CORRUPT, cdb_coord_primary_decode(h, CDB_ORDER_LITTLE, &out));

    cdb_coord_primary_encode(&in, CDB_ORDER_LITTLE, h);
    h[9] = 2; /* a future/unexpected epoch is torn, not a live state */
    /* CRC now mismatches too; both map to torn. */
    TEST_ASSERT_EQUAL_INT(CDB_E_CORRUPT, cdb_coord_primary_decode(h, CDB_ORDER_LITTLE, &out));
}

/* Lever: skipping the CRC check would accept a tampered record. A data byte
 * flipped without fixing the CRC must decode as torn (CDB_E_CORRUPT). */
static void test_decode_torn_is_corrupt(void)
{
    cdb_coord_primary_rec in, out;
    uint8_t h[CDB_COORD_HALF];
    memset(&in, 0, sizeof in);
    in.slot = 3;
    in.nslots = 9;
    cdb_coord_primary_encode(&in, CDB_ORDER_LITTLE, h);
    h[12] ^= 0x01u; /* flip a bit of nslots; CRC left stale */
    TEST_ASSERT_EQUAL_INT(CDB_E_CORRUPT, cdb_coord_primary_decode(h, CDB_ORDER_LITTLE, &out));
}

/* Lever: skipping the reserved-zero check would accept a forged record. A
 * nonzero reserved byte with a corrected CRC must be CDB_E_MALFORMED. */
static void test_decode_reserved_nonzero_is_malformed(void)
{
    cdb_coord_primary_rec in, out;
    uint8_t h[CDB_COORD_HALF];
    memset(&in, 0, sizeof in);
    in.slot = 0;
    in.nslots = 4;
    cdb_coord_primary_encode(&in, CDB_ORDER_LITTLE, h);
    h[48] = 1;                                                    /* a reserved byte in [48,508) */
    cdb_store_u32(h + 508, cdb_crc32c(h, 508), CDB_ORDER_LITTLE); /* fix the CRC */
    TEST_ASSERT_EQUAL_INT(CDB_E_MALFORMED, cdb_coord_primary_decode(h, CDB_ORDER_LITTLE, &out));

    /* A reserved byte in the [14,16) gap is caught too. */
    cdb_coord_primary_encode(&in, CDB_ORDER_LITTLE, h);
    h[14] = 0xFFu;
    cdb_store_u32(h + 508, cdb_crc32c(h, 508), CDB_ORDER_LITTLE);
    TEST_ASSERT_EQUAL_INT(CDB_E_MALFORMED, cdb_coord_primary_decode(h, CDB_ORDER_LITTLE, &out));
}

/* Decoder fuzz: arbitrary 512-byte blocks yield only the three verdicts, never a
 * hang, undefined behaviour, or a garbage field (ASan/UBSan). */
static uint64_t rng = 0x9E3779B97F4A7C15ull;
static uint8_t rb(void)
{
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return (uint8_t)(rng >> 24);
}

static void test_decode_fuzz(void)
{
    cdb_coord_primary_rec out;
    uint8_t h[CDB_COORD_HALF];
    unsigned k, i;
    rng = 0x1234ABCDull;
    for (k = 0; k < 4000u; k++) {
        cdb_status s;
        for (i = 0; i < CDB_COORD_HALF; i++)
            h[i] = rb();
        /* Half the time, seed a valid header so the CRC/reserved paths are
         * actually exercised, not just the magic reject. */
        if (k & 1u) {
            cdb_coord_primary_rec in;
            memset(&in, 0, sizeof in);
            in.slot = (uint16_t)(rb() | (rb() << 8));
            in.nslots = (uint16_t)(rb() | (rb() << 8));
            cdb_coord_primary_encode(&in, CDB_ORDER_LITTLE, h);
            h[(unsigned)rb() % CDB_COORD_HALF] ^= rb(); /* then corrupt one byte */
        }
        s = cdb_coord_primary_decode(h, CDB_ORDER_LITTLE, &out);
        TEST_ASSERT_TRUE(s == CDB_OK || s == CDB_E_CORRUPT || s == CDB_E_MALFORMED);
    }
}

/* ---------------------------------------------- AC3: single join creates the record */

static void test_single_join_creates_primary(void)
{
    static cdb_coord a;
    cdb_coord_primary_rec r;

    TEST_ASSERT_EQUAL_INT(CDB_OK, join_cfg(&a, 8));
    TEST_ASSERT_EQUAL_UINT(CDB_COORD_PRIMARY, a.me.role);
    TEST_ASSERT_NOT_NULL(a.primary_lock); /* the primary holds coord/primary's lock */
    TEST_ASSERT_TRUE(primary_exists());
    TEST_ASSERT_EQUAL_UINT(a.me.slot, cdb_coord_primary_slot(&a));

    read_primary(&r);
    TEST_ASSERT_EQUAL_UINT(a.me.slot, r.slot);
    TEST_ASSERT_EQUAL_UINT(a.nslots, r.nslots);
    TEST_ASSERT_EQUAL_INT(0, memcmp(r.db_id, db_id, 16));

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_leave(&a));
    /* The lone primary removes coord/primary at the last close. */
    TEST_ASSERT_FALSE(primary_exists());
    TEST_ASSERT_EQUAL_UINT(0u, cdb_faultenv_held_locks(&fe));
}

/* ---------------------------------------------- AC4: a joiner adopts the count */

static void test_second_joiner_adopts_nslots(void)
{
    static cdb_coord a, b;

    TEST_ASSERT_EQUAL_INT(CDB_OK, join_cfg(&a, 16)); /* establishes nslots = 16 */
    beating[nbeating++] = &a;
    TEST_ASSERT_EQUAL_UINT(16u, a.nslots);

    /* b joins with a smaller config: it must adopt the record's 16, never
     * re-size to its own 4 (invariant I1, spec 5.2). */
    TEST_ASSERT_EQUAL_INT(CDB_OK, join_cfg(&b, 4));
    TEST_ASSERT_EQUAL_UINT(16u, b.nslots);
    TEST_ASSERT_EQUAL_UINT(CDB_COORD_SUB, b.me.role);
    TEST_ASSERT_NULL(b.primary_lock); /* a subordinate does not hold it */
    TEST_ASSERT_EQUAL_UINT(a.me.slot, cdb_coord_primary_slot(&b));

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_leave(&b));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_leave(&a));
}

/* ---------------------------------------------- AC5: three-process kill matrix */

/* Joins three coordinators a(prio1,primary,cfg_a), b(prio2,cfg_sub),
 * c(prio3,cfg_sub). cfg_sub < the established count, so a survivor's in-memory
 * nslots differs from its own config -- a re-election that wrongly published the
 * config (not the adopted in-memory count) would be caught. */
static void join_three(cdb_coord *a, cdb_coord *b, cdb_coord *cc, unsigned cfg_a, unsigned cfg_sub)
{
    TEST_ASSERT_EQUAL_INT(CDB_OK, join_cfg(a, cfg_a));
    beating[nbeating++] = a;
    TEST_ASSERT_EQUAL_INT(CDB_OK, join_cfg(b, cfg_sub));
    beating[nbeating++] = b;
    TEST_ASSERT_EQUAL_INT(CDB_OK, join_cfg(cc, cfg_sub));
    beating[nbeating++] = cc;
    TEST_ASSERT_EQUAL_UINT(CDB_COORD_PRIMARY, a->me.role);
    TEST_ASSERT_EQUAL_UINT(CDB_COORD_SUB, b->me.role);
    TEST_ASSERT_EQUAL_UINT(CDB_COORD_SUB, cc->me.role);
    TEST_ASSERT_TRUE(b->me.priority > a->me.priority);
    TEST_ASSERT_TRUE(cc->me.priority > b->me.priority);
}

/* Kill a coordinator the way a crash would: drop its locks and stop beating it
 * (cdb_coord_abandon releases every lock, as the OS drops flocks on death). */
static void kill_coord(cdb_coord *dead)
{
    unsigned i, w = 0;
    cdb_coord_abandon(dead);
    for (i = 0; i < nbeating; i++)
        if (beating[i] != dead)
            beating[w++] = beating[i];
    nbeating = w;
}

static void reelect_after_primary_death(unsigned cfg, int with_baton)
{
    static cdb_coord a, b, c;
    cdb_coord_primary_rec r;
    uint16_t established;

    join_three(&a, &b, &c, cfg, 4u); /* subs adopt; their own config is 4 */
    established = (uint16_t)a.nslots;
    TEST_ASSERT_EQUAL_UINT(established, (uint16_t)b.nslots); /* adopted, != its config 4 */

    if (with_baton) {
        /* a (alone-first) was granted the baton before b/c joined; it dies
         * holding it. Survivors re-elect regardless (fencing handles the baton). */
        TEST_ASSERT_TRUE(cdb_coord_baton_held(&a));
    }

    kill_coord(&a);

    /* The lowest-priority survivor (b, rank 0) wins at once; c (rank 1) stays a
     * subordinate until it sees the new primary. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_beat(&b, 1));
    TEST_ASSERT_EQUAL_UINT(CDB_COORD_PRIMARY, b.me.role);
    TEST_ASSERT_NOT_NULL(b.primary_lock);
    TEST_ASSERT_EQUAL_UINT(b.me.slot, cdb_coord_primary_slot(&b));

    /* Reviewer change 1: the record carries b's slot and the SAME nslots that
     * was established -- never b's own config, never a torn read-back. */
    read_primary(&r);
    TEST_ASSERT_EQUAL_UINT(b.me.slot, r.slot);
    TEST_ASSERT_EQUAL_UINT(established, r.nslots);
    TEST_ASSERT_EQUAL_UINT(established, (uint16_t)b.nslots);

    /* c adopts the new primary on its next beat; the count is unchanged. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_beat(&c, 1));
    TEST_ASSERT_EQUAL_UINT(CDB_COORD_SUB, c.me.role);
    TEST_ASSERT_EQUAL_UINT(b.me.slot, cdb_coord_primary_slot(&c));
    TEST_ASSERT_EQUAL_UINT(established, (uint16_t)c.nslots);

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_leave(&c));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_leave(&b));
}

static void test_reelection_keeps_nslots(void)
{
    /* cfg 16 differs from the post-death hi (3 slot files -> hi 3): a buggy
     * re-election writing its own config/hi count would publish != 16. */
    reelect_after_primary_death(16u, 0);
}

static void test_reelection_primary_killed_with_baton(void)
{
    /* Take the baton on a lone a (granted at once), then bring up b/c and kill a
     * while it holds the baton. */
    static cdb_coord a, b, c;
    cdb_coord_primary_rec r;
    int granted = 0;
    uint16_t established;

    TEST_ASSERT_EQUAL_INT(CDB_OK, join_cfg(&a, 16));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_baton_take(&a, 1, &granted));
    TEST_ASSERT_TRUE(granted);
    beating[nbeating++] = &a;
    TEST_ASSERT_EQUAL_INT(CDB_OK, join_cfg(&b, 4)); /* adopts 16, config is 4 */
    beating[nbeating++] = &b;
    TEST_ASSERT_EQUAL_INT(CDB_OK, join_cfg(&c, 4));
    beating[nbeating++] = &c;
    established = (uint16_t)a.nslots;
    TEST_ASSERT_EQUAL_UINT(established, (uint16_t)b.nslots);
    TEST_ASSERT_TRUE(cdb_coord_baton_held(&a));

    kill_coord(&a);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_beat(&b, 1));
    TEST_ASSERT_EQUAL_UINT(CDB_COORD_PRIMARY, b.me.role);
    read_primary(&r);
    TEST_ASSERT_EQUAL_UINT(established, r.nslots);
    TEST_ASSERT_EQUAL_UINT(b.me.slot, r.slot);

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_beat(&c, 1));
    TEST_ASSERT_EQUAL_UINT(CDB_COORD_SUB, c.me.role);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_leave(&c));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_leave(&b));
}

/* ---------------------------------------------- AC6: non-blocking rank delay */

static void test_rank_delay_non_blocking(void)
{
    static cdb_coord a, b, c;
    unsigned before;

    join_three(&a, &b, &c, 8u, 8u);
    kill_coord(&a);

    /* Beat the HIGHER-priority survivor (c, rank 1) first. It must NOT jump the
     * queue to primary: it stays a subordinate and records a next-try time,
     * without sleeping inside beat_body (reviewer change 2). */
    before = sleep_count;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_beat(&c, 1));
    TEST_ASSERT_EQUAL_UINT(CDB_COORD_SUB, c.me.role); /* rank>0 deferred (settle*rank) */
    TEST_ASSERT_TRUE(c.primary_next_try != 0);
    TEST_ASSERT_EQUAL_UINT(before, sleep_count); /* no sleep in beat_body: no stall */

    /* Now the rank-0 survivor (b) wins at once. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_beat(&b, 1));
    TEST_ASSERT_EQUAL_UINT(CDB_COORD_PRIMARY, b.me.role);

    /* After time advances past c's next-try, c re-checks, sees the new primary,
     * and stays a subordinate (never a second primary). */
    cdb_faultenv_advance(&fe, 1000 * 1000 * 1000); /* a full second */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_beat(&c, 1));
    TEST_ASSERT_EQUAL_UINT(CDB_COORD_SUB, c.me.role);
    TEST_ASSERT_EQUAL_UINT(b.me.slot, cdb_coord_primary_slot(&c));

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_leave(&c));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_leave(&b));
}

/* ---------------------------------------------- AC7: killed mid-rewrite (torn) */

static void test_primary_killed_mid_rewrite_torn(void)
{
    static cdb_coord a, b;
    cdb_faultdev *dev;
    cdb_coord_primary_rec r;

    TEST_ASSERT_EQUAL_INT(CDB_OK, join_cfg(&a, 8)); /* writes a valid record */
    kill_coord(&a);                                 /* locks released: a is dead */

    /* Corrupt coord/primary in place, as a kill mid-rewrite would leave it. */
    dev = cdb_faultenv_device(&fe, PRIMARY);
    TEST_ASSERT_NOT_NULL(dev);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_faultdev_flip_bit(dev, 12, 3)); /* flip an nslots bit */

    /* A fresh joiner finds the torn record (CRC fails -> treated as missing),
     * sizes cleanly, and rewrites a valid record -- no CORRUPT propagated. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, join_cfg(&b, 8));
    TEST_ASSERT_EQUAL_UINT(CDB_COORD_PRIMARY, b.me.role);
    read_primary(&r);
    TEST_ASSERT_EQUAL_UINT(b.me.slot, r.slot);
    TEST_ASSERT_EQUAL_UINT(b.nslots, r.nslots);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_leave(&b));
}

/* ---------------------------------------------- AC8: nslots < highest+1 -> CORRUPT */

/* Lever: dropping the "highest-slot + 1" raise would accept this out-of-range
 * count instead of failing closed. */
static void test_corrupt_nslots_below_hi(void)
{
    static cdb_coord b;
    cdb_coord_primary_rec in;
    uint8_t h[CDB_COORD_HALF];

    make_named_file("5"); /* a dead slot file: hi becomes 6 */
    memset(&in, 0, sizeof in);
    in.slot = 0;
    in.nslots = 2; /* < highest-slot(5) + 1 */
    memcpy(in.db_id, db_id, 16);
    cdb_coord_primary_encode(&in, CDB_ORDER_LITTLE, h);
    write_raw_primary(h);

    TEST_ASSERT_EQUAL_INT(CDB_E_CORRUPT, join_cfg(&b, 2));
    /* Fail-closed: nothing left half-held. */
    TEST_ASSERT_EQUAL_UINT(0u, cdb_faultenv_held_locks(&fe));
}

/* ---------------------------------------------- AC9: forged record -> MALFORMED */

static void test_join_rejects_malformed_record(void)
{
    static cdb_coord b;
    cdb_coord_primary_rec in;
    uint8_t h[CDB_COORD_HALF];

    memset(&in, 0, sizeof in);
    in.slot = 0;
    in.nslots = 4;
    memcpy(in.db_id, db_id, 16);
    cdb_coord_primary_encode(&in, CDB_ORDER_LITTLE, h);
    h[200] = 0xA5u; /* a reserved byte, then a corrected CRC: a forged record */
    cdb_store_u32(h + 508, cdb_crc32c(h, 508), CDB_ORDER_LITTLE);
    write_raw_primary(h);

    TEST_ASSERT_EQUAL_INT(CDB_E_MALFORMED, join_cfg(&b, 4));
    TEST_ASSERT_EQUAL_UINT(0u, cdb_faultenv_held_locks(&fe));
}

/* ---------------------------------------------- AC10: hold_all removes the record */

static void test_hold_all_takes_and_removes_primary(void)
{
    static cdb_coord a;
    int all = 0;

    TEST_ASSERT_EQUAL_INT(CDB_OK, join_cfg(&a, 4));
    TEST_ASSERT_TRUE(primary_exists());

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_hold_all(&a, 1, &all));
    TEST_ASSERT_TRUE(all); /* alone: holds everything, incl. coord/primary */
    TEST_ASSERT_NOT_NULL(a.primary_lock);

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_remove_dir_lock(&a)); /* removes coord/primary */
    TEST_ASSERT_FALSE(primary_exists());

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_leave(&a));
    cdb_coord_release_all(&a);
    TEST_ASSERT_EQUAL_UINT(0u, cdb_faultenv_held_locks(&fe));
}

/* ---------------------------------------------- AC11: fallback write + adopt */

static void test_fallback_primary_writes_and_adopts(void)
{
    static cdb_coord a, b;
    cdb_coord_primary_rec r;
    cdb_env nolock = env;

    cdb_faultenv_without_locks(&nolock);

    {
        cdb_coord_config cfg;
        memset(&cfg, 0, sizeof cfg);
        cfg.max_coords = 12;
        TEST_ASSERT_EQUAL_INT(CDB_OK,
                              cdb_coord_join(&a, &nolock, COORD, db_id, CDB_ORDER_LITTLE, &cfg));
    }
    TEST_ASSERT_FALSE(a.use_locks);
    TEST_ASSERT_EQUAL_UINT(CDB_COORD_PRIMARY, a.me.role);
    TEST_ASSERT_NULL(a.primary_lock); /* fallback writes it unlocked (D2) */
    TEST_ASSERT_TRUE(primary_exists());
    read_primary(&r);
    TEST_ASSERT_EQUAL_UINT(a.me.slot, r.slot);
    TEST_ASSERT_EQUAL_UINT(12u, r.nslots);
    beating[nbeating++] = &a; /* a keeps heartbeating so b sees it live */

    {
        cdb_coord_config cfg;
        memset(&cfg, 0, sizeof cfg);
        cfg.max_coords = 3; /* a smaller config: must adopt 12 */
        TEST_ASSERT_EQUAL_INT(CDB_OK,
                              cdb_coord_join(&b, &nolock, COORD, db_id, CDB_ORDER_LITTLE, &cfg));
    }
    /* The fallback joiner adopts the count and does NOT claim primary while the
     * primary's slot heartbeats (PROPOSAL, adopted). */
    TEST_ASSERT_EQUAL_UINT(12u, b.nslots);
    TEST_ASSERT_EQUAL_UINT(CDB_COORD_SUB, b.me.role);
    TEST_ASSERT_EQUAL_UINT(a.me.slot, cdb_coord_primary_slot(&b));

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_leave(&b));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_leave(&a));
}

/* ---------------------------------------------- AC12: host-thread REAL flock */

struct host_ctx {
    cdb_env env;
    char dir[256];
    cdb_coord *b;
    cdb_status rc;
    unsigned nslots;
    uint8_t role;
};

static void *host_joiner(void *arg)
{
    struct host_ctx *hc = (struct host_ctx *)arg;
    char coord[300];
    cdb_coord_config cfg;
    snprintf(coord, sizeof coord, "%s/coord", hc->dir);
    memset(&cfg, 0, sizeof cfg);
    cfg.max_coords = 4; /* smaller than the primary's 32: must adopt */
    hc->rc = cdb_coord_join(hc->b, &hc->env, coord, db_id, CDB_ORDER_LITTLE, &cfg);
    if (hc->rc == CDB_OK) {
        hc->nslots = hc->b->nslots;
        hc->role = hc->b->me.role;
    }
    return NULL;
}

/* Best-effort cleanup of our own mkdtemp tree -- explicit unlink/rmdir of the
 * known coordinator files, no shell (no command-injection surface). After both
 * coordinators leave, coord/ holds only its lock file (coord/primary was removed
 * by the last close); any slot file a crash could leave is cleared too. */
static void rm_rf(const char *dir)
{
    char p[512];
    unsigned s;
    snprintf(p, sizeof p, "%s/coord/primary", dir);
    (void)remove(p);
    snprintf(p, sizeof p, "%s/coord/lock", dir);
    (void)remove(p);
    for (s = 0; s < 64u; s++) {
        snprintf(p, sizeof p, "%s/coord/%u", dir, s);
        (void)remove(p);
    }
    snprintf(p, sizeof p, "%s/coord", dir);
    (void)rmdir(p);
    (void)rmdir(dir);
}

static void test_host_thread_real_flock(void)
{
    static cdb_hostenv he;
    static cdb_coord a, b;
    struct host_ctx hc;
    pthread_t th;
    char tmpl[] = "/tmp/cdbc3.XXXXXX";
    char coord[300];
    cdb_coord_config cfg;
    char *dir;

    dir = mkdtemp(tmpl);
    TEST_ASSERT_NOT_NULL(dir);
    cdb_hostenv_init(&he, &hc.env);

    snprintf(coord, sizeof coord, "%s/coord", dir);
    memset(&cfg, 0, sizeof cfg);
    cfg.max_coords = 32;
    TEST_ASSERT_EQUAL_INT(CDB_OK,
                          cdb_coord_join(&a, &hc.env, coord, db_id, CDB_ORDER_LITTLE, &cfg));
    TEST_ASSERT_EQUAL_UINT(CDB_COORD_PRIMARY, a.me.role);
    TEST_ASSERT_NOT_NULL(a.primary_lock); /* real flock held on coord/primary */

    /* A second thread opens its own file descriptors: real flock arbitrates, so
     * it sees coord/primary BUSY, adopts the primary's count, and is a
     * subordinate while the primary's slot flock is held. */
    hc.b = &b;
    snprintf(hc.dir, sizeof hc.dir, "%s", dir);
    hc.rc = CDB_E_STATE;
    TEST_ASSERT_EQUAL_INT(0, pthread_create(&th, NULL, host_joiner, &hc));
    TEST_ASSERT_EQUAL_INT(0, pthread_join(th, NULL));

    TEST_ASSERT_EQUAL_INT(CDB_OK, hc.rc);
    TEST_ASSERT_EQUAL_UINT(32u, hc.nslots); /* adopted the primary's count */
    TEST_ASSERT_EQUAL_UINT(CDB_COORD_SUB, hc.role);

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_leave(&b));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_leave(&a));
    rm_rf(dir);
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_primary_record_roundtrip);
    RUN_TEST(test_decode_bad_magic_and_epoch);
    RUN_TEST(test_decode_torn_is_corrupt);
    RUN_TEST(test_decode_reserved_nonzero_is_malformed);
    RUN_TEST(test_decode_fuzz);
    RUN_TEST(test_single_join_creates_primary);
    RUN_TEST(test_second_joiner_adopts_nslots);
    RUN_TEST(test_reelection_keeps_nslots);
    RUN_TEST(test_reelection_primary_killed_with_baton);
    RUN_TEST(test_rank_delay_non_blocking);
    RUN_TEST(test_primary_killed_mid_rewrite_torn);
    RUN_TEST(test_corrupt_nslots_below_hi);
    RUN_TEST(test_join_rejects_malformed_record);
    RUN_TEST(test_hold_all_takes_and_removes_primary);
    RUN_TEST(test_fallback_primary_writes_and_adopts);
    RUN_TEST(test_host_thread_real_flock);
    return UNITY_END();
}
