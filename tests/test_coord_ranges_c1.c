/* ADR-0013 Slice C1 -- held-ID ranges in the coordinator slot format.
 *
 * Adversarial battery for the new range codec and claim/release FSM. This
 * parses untrusted, crash-corruptible on-disk input and mutates persistent
 * coordinator state, so it ships the standing adversarial set: exact-byte
 * round-trip, deterministic decoder fuzz (only CDB_E_CORRUPT / CDB_E_MALFORMED
 * / CDB_OK -- never a hang, UB, or garbage range), canonicalization negatives,
 * torn-half crash-consistency, claim coalescing, release split/drop with no
 * silent loss, the 14-range bound, and the CDB_FEATURE_COORD_RANGES gate.
 *
 * red->green: each test names the lever it guards -- remove that lever and the
 * asserting test fails (e.g. drop the ranges_canonical() call in decode and the
 * canonicalization negatives pass silently; this test catches it). Run under
 * the core-cpu-debug preset (ASan + UBSan). */
#define _POSIX_C_SOURCE 200809L

#include <stdint.h>
#include <string.h>

#include "unity.h"
#include "cdb_coord.h"
#include "cdb_crc32c.h"
#include "cdb_faultenv.h"
#include "cdb_header.h"

#define FCAP (64u * 1024u)
#define DIR "w"

static uint8_t env_arena[CDB_FAULTENV_MAX_FILES * 3u * FCAP];
static cdb_fault_record env_records[CDB_FAULTENV_MAX_FILES * 1024u];
static cdb_faultenv fe;
static cdb_env env;

static const uint8_t db_id[16] = { 9, 8, 7, 6, 5, 4, 3, 2, 1, 0, 1, 2, 3, 4, 5, 6 };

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
}

void tearDown(void) {}

/* A minimal, canonical record with the identity fields the decoder accepts. */
static cdb_coord_rec base_rec(void)
{
    cdb_coord_rec r;
    memset(&r, 0, sizeof r);
    r.slot = 1;
    r.role = CDB_COORD_SUB;
    r.flags = CDB_COORD_ALIVE;
    r.priority = 1;
    memcpy(r.db_id, db_id, 16);
    r.beat = 7;
    return r;
}

/* Rewrites the CRC after a deliberate change, so only the change is judged. */
static void reseal(uint8_t *h)
{
    cdb_store_u32(h + 508, cdb_crc32c(h, 508), CDB_ORDER_LITTLE);
}

/* ------------------------------------------------------------ shape + layout */

static void test_rec_shape_max_ranges(void)
{
    /* 14 * 24 = 336 bytes fills [160, 496) exactly -- no new reserved gap. */
    TEST_ASSERT_EQUAL_UINT(14u, CDB_COORD_MAX_RANGES);
    TEST_ASSERT_EQUAL_UINT(336u, 24u * CDB_COORD_MAX_RANGES);
    TEST_ASSERT_EQUAL_UINT(496u, 160u + 24u * CDB_COORD_MAX_RANGES);
    TEST_ASSERT_EQUAL_UINT(512u, CDB_COORD_HALF);
}

/* Lever: the exact 24-byte entry layout (store@+0, start_id@+8, count@+16) and
 * CRC32C@508 over [0,508). Shift any offset and this fails. */
static void test_roundtrip_0_to_14_ranges(void)
{
    unsigned n, i;
    for (n = 0; n <= CDB_COORD_MAX_RANGES; n++) {
        cdb_coord_rec r = base_rec(), back;
        uint8_t h[CDB_COORD_HALF];
        r.nranges = (uint8_t)n;
        for (i = 0; i < n; i++) {
            r.ranges[i].store = 1; /* one store, strictly ascending, gaps > count */
            r.ranges[i].start_id = 1u + (uint64_t)i * 2000u;
            r.ranges[i].count = 1000u;
        }
        cdb_coord_encode(&r, CDB_ORDER_LITTLE, h);
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_decode(h, CDB_ORDER_LITTLE, &back));
        TEST_ASSERT_EQUAL_MEMORY(&r, &back, sizeof r);
        TEST_ASSERT_EQUAL_UINT8((uint8_t)n, h[152]);
        for (i = 0; i < n; i++) {
            TEST_ASSERT_EQUAL_UINT64(1u, cdb_load_u64(h + 160 + 24u * i, CDB_ORDER_LITTLE));
            TEST_ASSERT_EQUAL_UINT64(1u + (uint64_t)i * 2000u,
                                     cdb_load_u64(h + 168 + 24u * i, CDB_ORDER_LITTLE));
            TEST_ASSERT_EQUAL_UINT64(1000u, cdb_load_u64(h + 176 + 24u * i, CDB_ORDER_LITTLE));
        }
        /* The other byte order is refused, not misread. */
        TEST_ASSERT_EQUAL_INT(CDB_E_CORRUPT, cdb_coord_decode(h, CDB_ORDER_BIG, &back));
    }
}

/* ------------------------------------------------------------ error mapping */

static void test_decode_error_mapping(void)
{
    cdb_coord_rec r = base_rec(), back;
    uint8_t h[CDB_COORD_HALF];
    r.nranges = 1;
    r.ranges[0].store = 3;
    r.ranges[0].start_id = 100;
    r.ranges[0].count = 50;

    cdb_coord_encode(&r, CDB_ORDER_LITTLE, h);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_decode(h, CDB_ORDER_LITTLE, &back));

    cdb_coord_encode(&r, CDB_ORDER_LITTLE, h);
    h[0] ^= 1u; /* wrong magic */
    TEST_ASSERT_EQUAL_INT(CDB_E_CORRUPT, cdb_coord_decode(h, CDB_ORDER_LITTLE, &back));

    cdb_coord_encode(&r, CDB_ORDER_LITTLE, h);
    h[200] ^= 1u; /* a range byte, CRC not resealed */
    TEST_ASSERT_EQUAL_INT(CDB_E_CORRUPT, cdb_coord_decode(h, CDB_ORDER_LITTLE, &back));

    cdb_coord_encode(&r, CDB_ORDER_LITTLE, h);
    h[9] = 2; /* an older epoch (was blocks) */
    reseal(h);
    TEST_ASSERT_EQUAL_INT(CDB_E_UNSUPPORTED, cdb_coord_decode(h, CDB_ORDER_LITTLE, &back));
}

/* Lever: ranges_canonical() in decode (INV I1..I6). Remove it and every case
 * below decodes as "valid" -- a forged/torn half becomes a usable range set. */
static void test_decode_canonicalization_negatives(void)
{
    cdb_coord_rec r = base_rec(), back;
    uint8_t h[CDB_COORD_HALF];

    /* nranges > 14 */
    r = base_rec();
    cdb_coord_encode(&r, CDB_ORDER_LITTLE, h);
    h[152] = CDB_COORD_MAX_RANGES + 1u;
    reseal(h);
    TEST_ASSERT_EQUAL_INT(CDB_E_MALFORMED, cdb_coord_decode(h, CDB_ORDER_LITTLE, &back));

    /* count == 0 */
    r = base_rec();
    r.nranges = 1;
    r.ranges[0].store = 1;
    r.ranges[0].start_id = 10;
    r.ranges[0].count = 1;
    cdb_coord_encode(&r, CDB_ORDER_LITTLE, h);
    cdb_store_u64(h + 176, 0, CDB_ORDER_LITTLE); /* count = 0 */
    reseal(h);
    TEST_ASSERT_EQUAL_INT(CDB_E_MALFORMED, cdb_coord_decode(h, CDB_ORDER_LITTLE, &back));

    /* out of order within a store (start descending) */
    r = base_rec();
    r.nranges = 2;
    r.ranges[0].store = 1;
    r.ranges[0].start_id = 100;
    r.ranges[0].count = 10;
    r.ranges[1].store = 1;
    r.ranges[1].start_id = 200;
    r.ranges[1].count = 10;
    cdb_coord_encode(&r, CDB_ORDER_LITTLE, h);
    cdb_store_u64(h + 168, 300, CDB_ORDER_LITTLE); /* ranges[0].start_id = 300 > ranges[1] */
    reseal(h);
    TEST_ASSERT_EQUAL_INT(CDB_E_MALFORMED, cdb_coord_decode(h, CDB_ORDER_LITTLE, &back));

    /* overlap (same store) */
    r = base_rec();
    r.nranges = 2;
    r.ranges[0].store = 1;
    r.ranges[0].start_id = 100;
    r.ranges[0].count = 100; /* [100,200) */
    r.ranges[1].store = 1;
    r.ranges[1].start_id = 150; /* overlaps */
    r.ranges[1].count = 100;
    cdb_coord_encode(&r, CDB_ORDER_LITTLE, h);
    reseal(h);
    TEST_ASSERT_EQUAL_INT(CDB_E_MALFORMED, cdb_coord_decode(h, CDB_ORDER_LITTLE, &back));

    /* non-coalesced adjacent (same store, a.end == b.start) */
    r = base_rec();
    r.nranges = 2;
    r.ranges[0].store = 1;
    r.ranges[0].start_id = 100;
    r.ranges[0].count = 100; /* [100,200) */
    r.ranges[1].store = 1;
    r.ranges[1].start_id = 200; /* adjacent -- must be one range */
    r.ranges[1].count = 100;
    cdb_coord_encode(&r, CDB_ORDER_LITTLE, h);
    reseal(h);
    TEST_ASSERT_EQUAL_INT(CDB_E_MALFORMED, cdb_coord_decode(h, CDB_ORDER_LITTLE, &back));

    /* store out of order */
    r = base_rec();
    r.nranges = 2;
    r.ranges[0].store = 5;
    r.ranges[0].start_id = 1;
    r.ranges[0].count = 1;
    r.ranges[1].store = 3; /* store descending */
    r.ranges[1].start_id = 1;
    r.ranges[1].count = 1;
    cdb_coord_encode(&r, CDB_ORDER_LITTLE, h);
    reseal(h);
    TEST_ASSERT_EQUAL_INT(CDB_E_MALFORMED, cdb_coord_decode(h, CDB_ORDER_LITTLE, &back));

    /* count overflow: start_id + (count - 1) wraps u64 */
    r = base_rec();
    r.nranges = 1;
    r.ranges[0].store = 1;
    r.ranges[0].start_id = 10;
    r.ranges[0].count = UINT64_MAX; /* last ID overflows */
    cdb_coord_encode(&r, CDB_ORDER_LITTLE, h);
    reseal(h);
    TEST_ASSERT_EQUAL_INT(CDB_E_MALFORMED, cdb_coord_decode(h, CDB_ORDER_LITTLE, &back));

    /* nonzero tail past the last range */
    r = base_rec();
    r.nranges = 1;
    r.ranges[0].store = 1;
    r.ranges[0].start_id = 10;
    r.ranges[0].count = 10;
    cdb_coord_encode(&r, CDB_ORDER_LITTLE, h);
    h[160 + 24] = 1; /* first byte of entry 1, which is unused */
    reseal(h);
    TEST_ASSERT_EQUAL_INT(CDB_E_MALFORMED, cdb_coord_decode(h, CDB_ORDER_LITTLE, &back));

    /* nonzero reserved [153,160) */
    r = base_rec();
    cdb_coord_encode(&r, CDB_ORDER_LITTLE, h);
    h[155] = 1;
    reseal(h);
    TEST_ASSERT_EQUAL_INT(CDB_E_MALFORMED, cdb_coord_decode(h, CDB_ORDER_LITTLE, &back));

    /* nonzero reserved [504,508) */
    r = base_rec();
    cdb_coord_encode(&r, CDB_ORDER_LITTLE, h);
    h[505] = 1;
    reseal(h);
    TEST_ASSERT_EQUAL_INT(CDB_E_MALFORMED, cdb_coord_decode(h, CDB_ORDER_LITTLE, &back));
}

/* ------------------------------------------------------------ decoder fuzz */

static uint64_t xs; /* xorshift64 state, deterministic */
static uint64_t rnd(void)
{
    xs ^= xs << 13;
    xs ^= xs >> 7;
    xs ^= xs << 17;
    return xs;
}

/* Whether a decode outcome is one of the defined, fail-closed results: a clean
 * rejection (CORRUPT torn/forged, MALFORMED non-canonical, UNSUPPORTED other
 * epoch) or a canonical CDB_OK -- never a hang, UB, or a garbage range. The
 * ADR's CORRUPT/MALFORMED/OK set, plus UNSUPPORTED for the epoch guard a flip
 * can trip (also fail-closed). */
static int decode_status_ok(cdb_status s)
{
    return s == CDB_OK || s == CDB_E_CORRUPT || s == CDB_E_MALFORMED || s == CDB_E_UNSUPPORTED;
}

/* Lever: the decoder is a total function over any 512 bytes -- only ever a
 * defined fail-closed status, never a hang, UB (ASan/UBSan), or a
 * decoded-but-non-canonical range. Any out-of-bounds load or unbounded loop
 * here trips the sanitizer; any other status trips the assert. */
static void test_decode_fuzz_only_corrupt_malformed_ok(void)
{
    cdb_coord_rec back;
    uint8_t h[CDB_COORD_HALF];
    unsigned it, seen_ok = 0, seen_corrupt = 0, seen_malformed = 0;

    xs = 0x9E3779B97F4A7C15ull;

    /* Raw random halves: almost all fail the magic/CRC (CORRUPT). */
    for (it = 0; it < 60000u; it++) {
        unsigned b;
        cdb_status s;
        for (b = 0; b < CDB_COORD_HALF; b += 8) {
            uint64_t v = rnd();
            memcpy(h + b, &v, 8);
        }
        s = cdb_coord_decode(h, CDB_ORDER_LITTLE, &back);
        TEST_ASSERT_TRUE(decode_status_ok(s));
        if (s == CDB_OK) {
            seen_ok++;
            /* A CDB_OK decode must be canonical: re-encode is byte-stable. */
            uint8_t h2[CDB_COORD_HALF];
            cdb_coord_encode(&back, CDB_ORDER_LITTLE, h2);
            TEST_ASSERT_EQUAL_MEMORY(h, h2, CDB_COORD_HALF);
        } else if (s == CDB_E_CORRUPT) {
            seen_corrupt++;
        } else {
            seen_malformed++;
        }
    }
    TEST_ASSERT_TRUE(seen_corrupt > 0);

    /* Structured mutation near a valid half: flip bytes, sometimes reseal. */
    for (it = 0; it < 60000u; it++) {
        cdb_coord_rec r = base_rec();
        unsigned flips, k;
        cdb_status s;
        unsigned n = (unsigned)(rnd() % (CDB_COORD_MAX_RANGES + 1u));
        uint64_t next = 1u;
        unsigned i;
        for (i = 0; i < n; i++) {
            r.ranges[i].store = 1;
            r.ranges[i].start_id = next;
            r.ranges[i].count = 1u + (rnd() % 1000u);
            next = r.ranges[i].start_id + r.ranges[i].count + 1u + (rnd() % 100u);
        }
        r.nranges = (uint8_t)n;
        cdb_coord_encode(&r, CDB_ORDER_LITTLE, h);
        flips = 1u + (unsigned)(rnd() % 8u);
        for (k = 0; k < flips; k++)
            h[rnd() % CDB_COORD_HALF] ^= (uint8_t)(1u << (rnd() % 8u));
        if (rnd() & 1u)
            reseal(h);
        s = cdb_coord_decode(h, CDB_ORDER_LITTLE, &back);
        TEST_ASSERT_TRUE(decode_status_ok(s));
        if (s == CDB_OK) {
            uint8_t h2[CDB_COORD_HALF];
            cdb_coord_encode(&back, CDB_ORDER_LITTLE, h2);
            TEST_ASSERT_EQUAL_MEMORY(h, h2, CDB_COORD_HALF);
            seen_ok++;
        } else if (s == CDB_E_CORRUPT) {
            seen_corrupt++;
        } else {
            seen_malformed++;
        }
    }
    /* Structured mutation reaches all three outcomes. */
    TEST_ASSERT_TRUE(seen_ok > 0);
    TEST_ASSERT_TRUE(seen_malformed > 0);
}

/* ------------------------------------------------------------ torn half */

/* Lever: the double-half scheme + CRC. A torn half fails CRC (CORRUPT); the
 * other (good) half is still canonical and readable -- never a partial range. */
static void test_torn_half_crash_consistency(void)
{
    cdb_coord_rec a = base_rec(), b = base_rec(), back;
    uint8_t ab[2u * CDB_COORD_HALF];

    a.beat = 1;
    a.nranges = 1;
    a.ranges[0].store = 2;
    a.ranges[0].start_id = 5;
    a.ranges[0].count = 1000;

    b.beat = 2; /* the newer half */
    b.nranges = 1;
    b.ranges[0].store = 2;
    b.ranges[0].start_id = 5;
    b.ranges[0].count = 2000;

    cdb_coord_encode(&a, CDB_ORDER_LITTLE, ab);
    cdb_coord_encode(&b, CDB_ORDER_LITTLE, ab + CDB_COORD_HALF);

    /* Tear the newer half (a write interrupted before its CRC settled). */
    ab[CDB_COORD_HALF + 250] ^= 0xFFu;
    TEST_ASSERT_EQUAL_INT(CDB_E_CORRUPT, cdb_coord_decode(ab + CDB_COORD_HALF, CDB_ORDER_LITTLE, &back));
    /* The previous good half is intact and canonical. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_decode(ab, CDB_ORDER_LITTLE, &back));
    TEST_ASSERT_EQUAL_MEMORY(&a, &back, sizeof a);

    /* Symmetric: tear the older half, newer still readable. */
    cdb_coord_encode(&a, CDB_ORDER_LITTLE, ab);
    cdb_coord_encode(&b, CDB_ORDER_LITTLE, ab + CDB_COORD_HALF);
    ab[300] ^= 0xFFu;
    TEST_ASSERT_EQUAL_INT(CDB_E_CORRUPT, cdb_coord_decode(ab, CDB_ORDER_LITTLE, &back));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_decode(ab + CDB_COORD_HALF, CDB_ORDER_LITTLE, &back));
    TEST_ASSERT_EQUAL_MEMORY(&b, &back, sizeof b);
}

/* ------------------------------------------------------------ claim/release */

static cdb_status join(cdb_coord *c)
{
    return cdb_coord_join(c, &env, DIR "/coord", db_id, CDB_ORDER_LITTLE, NULL);
}

/* Lever: insert_run coalescing. Claims adjacent to a held same-store run merge
 * into one entry instead of adding a second -- what lifts the per-tx ceiling. */
static void test_claim_coalesces_adjacent(void)
{
    static cdb_coord c;
    uint64_t a, b, d;

    TEST_ASSERT_EQUAL_INT(CDB_OK, join(&c));

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_claim_range(&c, 1, 1, 1000, &a));
    TEST_ASSERT_EQUAL_UINT64(1u, a);
    TEST_ASSERT_EQUAL_UINT(1u, c.me.nranges);

    /* Sequential claim coalesces: still one range, now count 1500. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_claim_range(&c, 1, 1, 500, &b));
    TEST_ASSERT_EQUAL_UINT64(1001u, b);
    TEST_ASSERT_EQUAL_UINT(1u, c.me.nranges);
    TEST_ASSERT_EQUAL_UINT64(1u, c.me.ranges[0].start_id);
    TEST_ASSERT_EQUAL_UINT64(1500u, c.me.ranges[0].count);

    /* A gapped claim is a second, non-adjacent range. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_claim_range(&c, 1, 5000, 100, &d));
    TEST_ASSERT_EQUAL_UINT64(5000u, d);
    TEST_ASSERT_EQUAL_UINT(2u, c.me.nranges);

    /* Filling the gap exactly coalesces left AND right into one range. The gap
     * is [1501, 5000) (3499 IDs): [1,1501) holds 1..1500, [5000,5100) holds
     * 5000..5099. */
    {
        uint64_t g;
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_claim_range(&c, 1, 1501, 3499, &g));
        TEST_ASSERT_EQUAL_UINT64(1501u, g);
        TEST_ASSERT_EQUAL_UINT(1u, c.me.nranges);
        TEST_ASSERT_EQUAL_UINT64(1u, c.me.ranges[0].start_id);
        TEST_ASSERT_EQUAL_UINT64(5099u, c.me.ranges[0].count); /* [1, 5100) */
    }

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_leave(&c));
}

/* Lever: release_run split/trim/drop and the "no silent loss" split overflow
 * guard. An interior release splits into <= 2; a whole release drops. */
static void test_release_split_and_drop_no_loss(void)
{
    static cdb_coord c;
    uint64_t a;

    TEST_ASSERT_EQUAL_INT(CDB_OK, join(&c));

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_claim_range(&c, 1, 1, 3000, &a));
    TEST_ASSERT_EQUAL_UINT(1u, c.me.nranges);

    /* Interior release [1001, 2001) splits [1, 3001) into two. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_release_range(&c, 1, 1001, 1000));
    TEST_ASSERT_EQUAL_UINT(2u, c.me.nranges);
    TEST_ASSERT_EQUAL_UINT64(1u, c.me.ranges[0].start_id);
    TEST_ASSERT_EQUAL_UINT64(1000u, c.me.ranges[0].count); /* [1, 1001) */
    TEST_ASSERT_EQUAL_UINT64(2001u, c.me.ranges[1].start_id);
    TEST_ASSERT_EQUAL_UINT64(1000u, c.me.ranges[1].count); /* [2001, 3001) */

    /* Releasing a span that is not held is an idempotent no-op. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_release_range(&c, 1, 50000, 10));
    TEST_ASSERT_EQUAL_UINT(2u, c.me.nranges);

    /* Edge trim and whole drops. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_release_range(&c, 1, 1, 1000)); /* drop first */
    TEST_ASSERT_EQUAL_UINT(1u, c.me.nranges);
    TEST_ASSERT_EQUAL_UINT64(2001u, c.me.ranges[0].start_id);

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_release_range(&c, 1, 2001, 1000)); /* drop last */
    TEST_ASSERT_EQUAL_UINT(0u, c.me.nranges);

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_leave(&c));
}

/* Lever: the CDB_COORD_MAX_RANGES bound, fail-closed on exhaustion with no loss. */
static void test_claim_refused_on_14_range_bound(void)
{
    static cdb_coord c;
    unsigned i;
    uint64_t s;
    cdb_coord_rec before;

    TEST_ASSERT_EQUAL_INT(CDB_OK, join(&c));

    /* 14 distinct stores -> 14 non-adjacent ranges. */
    for (i = 0; i < CDB_COORD_MAX_RANGES; i++)
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_claim_range(&c, 100u + i, 1, 10, &s));
    TEST_ASSERT_EQUAL_UINT((unsigned)CDB_COORD_MAX_RANGES, c.me.nranges);

    /* The 15th distinct run is refused; the held set is unchanged (no loss). */
    before = c.me;
    TEST_ASSERT_EQUAL_INT(CDB_E_OVERFLOW, cdb_coord_claim_range(&c, 999, 1, 10, &s));
    TEST_ASSERT_EQUAL_UINT((unsigned)CDB_COORD_MAX_RANGES, c.me.nranges);
    TEST_ASSERT_EQUAL_MEMORY(before.ranges, c.me.ranges, sizeof before.ranges);

    /* Freeing one makes room again. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_release_range(&c, 100u, 1, 10));
    TEST_ASSERT_EQUAL_UINT((unsigned)(CDB_COORD_MAX_RANGES - 1u), c.me.nranges);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_claim_range(&c, 999, 1, 10, &s));
    TEST_ASSERT_EQUAL_UINT((unsigned)CDB_COORD_MAX_RANGES, c.me.nranges);

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_leave(&c));
}

/* Lever: a count == 0 claim is rejected as a total function, never UB. */
static void test_claim_zero_count_rejected(void)
{
    static cdb_coord c;
    uint64_t s = 0;
    TEST_ASSERT_EQUAL_INT(CDB_OK, join(&c));
    TEST_ASSERT_EQUAL_INT(CDB_E_MALFORMED, cdb_coord_claim_range(&c, 1, 1, 0, &s));
    TEST_ASSERT_EQUAL_UINT(0u, c.me.nranges);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_coord_leave(&c));
}

/* ------------------------------------------------------------ feature gate */

/* Lever: CDB_FEATURE_COORD_RANGES in the incompat-KNOWN set + set on create.
 * An old build whose KNOWN mask lacks bit 3 refuses a new-format store. */
static void test_feature_gate_old_build_refuses(void)
{
    cdb_header h;
    cdb_header_state hs;
    cdb_storage st;
    int ro = 0;
    uint64_t old_known = CDB_FEATURES_INCOMPAT_KNOWN & ~CDB_FEATURE_COORD_RANGES;

    /* The new build knows the bit; an old build's KNOWN mask does not, so the
     * bit lands in (incompat & ~KNOWN) and the store is refused. */
    TEST_ASSERT_TRUE((CDB_FEATURE_COORD_RANGES & ~old_known) != 0);

    memset(&h, 0, sizeof h);
    h.incompat_flags = CDB_FEATURE_IN_STORE_SLOT | CDB_FEATURE_COORD_RANGES;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_header_check_features(&h, &ro)); /* new build accepts */

    h.incompat_flags = CDB_FEATURE_IN_STORE_SLOT | (UINT64_C(1) << 40); /* unknown bit */
    TEST_ASSERT_EQUAL_INT(CDB_E_UNSUPPORTED, cdb_header_check_features(&h, &ro));

    /* A store the new build creates actually carries the bit. */
    memset(&h, 0, sizeof h);
    h.order = CDB_ORDER_LITTLE;
    h.layout_flags = CDB_LAYOUT_ADDR64;
    h.min_page_log2 = 9u;
    h.default_page_log2 = 9u;
    h.max_page_log2 = 16u;
    h.checksum_alg = 1u;
    memcpy(h.db_id, db_id, 16);
    TEST_ASSERT_EQUAL_INT(CDB_OK, env.ops->open(env.ctx, "hdr", CDB_ENV_CREATE, &st));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_header_create(&st, &h, &hs));
    TEST_ASSERT_TRUE((hs.record.incompat_flags & CDB_FEATURE_COORD_RANGES) != 0);
    cdb_storage_close(&st);
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_rec_shape_max_ranges);
    RUN_TEST(test_roundtrip_0_to_14_ranges);
    RUN_TEST(test_decode_error_mapping);
    RUN_TEST(test_decode_canonicalization_negatives);
    RUN_TEST(test_decode_fuzz_only_corrupt_malformed_ok);
    RUN_TEST(test_torn_half_crash_consistency);
    RUN_TEST(test_claim_coalesces_adjacent);
    RUN_TEST(test_release_split_and_drop_no_loss);
    RUN_TEST(test_claim_refused_on_14_range_bound);
    RUN_TEST(test_claim_zero_count_rejected);
    RUN_TEST(test_feature_gate_old_build_refuses);
    return UNITY_END();
}
