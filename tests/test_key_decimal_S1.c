/* ADR-0009 slice S1: order-preserving index key for DECIMAL (arbitrary
 * precision). Proves cdb_key_decimal is value-based, scale-normalised and
 * memcmp-order-preserving across sign, magnitude and precision; that it fails
 * closed on an over-long or non-canonical input; and -- end to end -- that a
 * DECIMAL column is now indexable and a range scan returns rows in decimal
 * order. The B-tree, the index node format and cdb_key_compare are unchanged;
 * the decimal key is just more rank-tagged memcmp-orderable bytes.
 *
 * S2 (array/object), S3 (vector equality) and S4 (collation) are deferred. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "unity.h"
#include "combolite/cdb_value.h"
#include "cdb_doc.h"
#include "cdb_faultenv.h"
#include "cdb_page.h"
#include "cdb_key.h"
#include "cdb_table.h"

/* ------------------------------------------------------------ key helpers */

typedef struct enc {
    uint8_t b[256];
    size_t n;
    cdb_value_writer w;
} enc;

/* Shortest canonical big-endian two's complement of a signed 64-bit value. */
static size_t be_i64(int64_t v, uint8_t *out)
{
    uint8_t tmp[8];
    uint64_t u = (uint64_t)v;
    size_t start = 0, len, i;
    for (i = 8; i-- > 0;) {
        tmp[i] = (uint8_t)(u & 0xFFu);
        u >>= 8;
    }
    while (start < 7) {
        if (tmp[start] == 0x00u && !(tmp[start + 1] & 0x80u)) {
            start++;
            continue;
        }
        if (tmp[start] == 0xFFu && (tmp[start + 1] & 0x80u)) {
            start++;
            continue;
        }
        break;
    }
    len = 8 - start;
    memcpy(out, tmp + start, len);
    return len;
}

/* Canonical big-endian two's complement of the positive integer 10^p. */
static size_t be_pow10(unsigned p, uint8_t *out)
{
    uint8_t m[64];
    size_t len = 1, i, j;
    m[0] = 1;
    for (i = 0; i < p; i++) {
        unsigned carry = 0;
        for (j = len; j-- > 0;) {
            unsigned cur = (unsigned)m[j] * 10u + carry;
            m[j] = (uint8_t)cur;
            carry = cur >> 8;
        }
        while (carry != 0) {
            memmove(m + 1, m, len);
            m[0] = (uint8_t)(carry & 0xFFu);
            len++;
            carry >>= 8;
        }
    }
    if (m[0] & 0x80u) { /* keep the sign bit clear: a positive value */
        out[0] = 0x00u;
        memcpy(out + 1, m, len);
        return len + 1;
    }
    memcpy(out, m, len);
    return len;
}

static size_t dec_key(uint64_t scale, const uint8_t *be, size_t len, uint8_t *out, size_t cap)
{
    cdb_key_builder k;
    cdb_key_init(&k, out, cap);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_key_decimal(&k, scale, be, len));
    return k.len;
}

/* A decimal key for a value whose unscaled integer fits int64. */
static enc kdec(uint64_t scale, int64_t unscaled)
{
    enc e;
    uint8_t be[8];
    size_t n = be_i64(unscaled, be);
    e.n = dec_key(scale, be, n, e.b, sizeof e.b);
    return e;
}

static int cmp(const enc *a, const enc *b)
{
    return cdb_key_compare(a->b, a->n, b->b, b->n);
}

/* ------------------------------------------------------------ key tests */

/* The real encoder orders the full spread strictly; a naive encoding that
 * keeps the raw scale + unscaled bytes does not -- the red->green hinge. */
static void test_decimal_order_preserving(void)
{
    /* GREEN: strictly ascending numeric values -> strictly ascending keys,
     * across sign, fraction, integer and arbitrary (>10^38) magnitude. */
    enc v[10];
    uint8_t big30[32], big40[32];
    size_t n30 = be_pow10(30, big30), n40 = be_pow10(40, big40);
    size_t i;
    v[0] = kdec(3, -12345678); /* -12345.678 */
    v[1] = kdec(0, -1);        /* -1        */
    v[2] = kdec(3, -1);        /* -0.001    */
    v[3] = kdec(0, 0);         /*  0        */
    v[4] = kdec(3, 1);         /*  0.001    */
    v[5] = kdec(0, 1);         /*  1        */
    v[6] = kdec(0, 2);         /*  2        */
    v[7] = kdec(2, 999);       /*  9.99     */
    v[8].n = dec_key(0, big30, n30, v[8].b, sizeof v[8].b); /* 10^30 */
    v[9].n = dec_key(0, big40, n40, v[9].b, sizeof v[9].b); /* 10^40, > 10^38 */
    for (i = 0; i + 1 < sizeof v / sizeof v[0]; i++)
        TEST_ASSERT_EQUAL_INT(-1, cmp(&v[i], &v[i + 1]));

    /* RED: a naive key (rank, scale byte, raw unscaled bytes) breaks ordering
     * -- equal values with different scales diverge, and a shorter negative
     * sorts the wrong side of a longer one. The real encoder (below) fixes
     * both, which is why the scheme is value-based and scale-normalised. */
    {
        uint8_t na[16], nb[16];
        uint8_t be_a[8], be_b[8];
        size_t la, lb;
        enc ra, rb;

        /* 1.0 (unscaled 10, scale 1) == 1.00 (unscaled 100, scale 2). */
        la = be_i64(10, be_a);
        na[0] = CDB_KEY_RANK_DECIMAL;
        na[1] = 1;
        memcpy(na + 2, be_a, la);
        lb = be_i64(100, be_b);
        nb[0] = CDB_KEY_RANK_DECIMAL;
        nb[1] = 2;
        memcpy(nb + 2, be_b, lb);
        TEST_ASSERT_TRUE(cdb_key_compare(na, la + 2, nb, lb + 2) != 0); /* naive: wrong */
        ra = kdec(1, 10);
        rb = kdec(2, 100);
        TEST_ASSERT_EQUAL_INT(0, cmp(&ra, &rb)); /* real: equal */

        /* -1 (0xFF) vs -256 (0xFF 0x00): the naive memcmp puts the shorter
         * (-1) first, so it claims -1 < -256 -- numerically false. */
        la = be_i64(-1, be_a);
        na[0] = CDB_KEY_RANK_DECIMAL;
        na[1] = 0;
        memcpy(na + 2, be_a, la);
        lb = be_i64(-256, be_b);
        nb[0] = CDB_KEY_RANK_DECIMAL;
        nb[1] = 0;
        memcpy(nb + 2, be_b, lb);
        TEST_ASSERT_EQUAL_INT(-1, cdb_key_compare(na, la + 2, nb, lb + 2)); /* naive: wrong */
        ra = kdec(0, -1);
        rb = kdec(0, -256);
        TEST_ASSERT_EQUAL_INT(1, cmp(&ra, &rb)); /* real: -1 > -256 */
    }
}

/* Equal values with different scales encode to byte-identical keys, and still
 * order correctly against their neighbours. */
static void test_decimal_scale_normalised_equality(void)
{
    enc one = kdec(0, 1), one0 = kdec(1, 10), one00 = kdec(2, 100);
    enc two0 = kdec(1, 20), two00 = kdec(2, 200);
    enc lo = kdec(0, 1), mid = kdec(0, 2), hi = kdec(0, 3);

    TEST_ASSERT_EQUAL_size_t(one.n, one0.n);
    TEST_ASSERT_EQUAL_MEMORY(one.b, one0.b, one.n);
    TEST_ASSERT_EQUAL_size_t(one.n, one00.n);
    TEST_ASSERT_EQUAL_MEMORY(one.b, one00.b, one.n);
    TEST_ASSERT_EQUAL_INT(0, cmp(&one0, &one00));

    TEST_ASSERT_EQUAL_size_t(two0.n, two00.n);
    TEST_ASSERT_EQUAL_MEMORY(two0.b, two00.b, two0.n);
    TEST_ASSERT_EQUAL_INT(0, cmp(&two0, &two00));

    TEST_ASSERT_EQUAL_INT(-1, cmp(&lo, &mid)); /* 1 < 2 */
    TEST_ASSERT_EQUAL_INT(-1, cmp(&mid, &hi)); /* 2 < 3 */
}

/* Larger-magnitude negatives sort lower: -10 < -2 < -1 < 0. */
static void test_decimal_negative_ordering(void)
{
    enc m10 = kdec(0, -10), m2 = kdec(0, -2), m1 = kdec(0, -1), z = kdec(0, 0);
    TEST_ASSERT_EQUAL_INT(-1, cmp(&m10, &m2));
    TEST_ASSERT_EQUAL_INT(-1, cmp(&m2, &m1));
    TEST_ASSERT_EQUAL_INT(-1, cmp(&m1, &z));
}

/* A non-compact decimal (|unscaled| >= 10^38) keys and orders correctly,
 * proving the encoder is not limited to compact precision. */
static void test_decimal_arbitrary_precision(void)
{
    uint8_t be38[32], be39[32], be40[32];
    size_t n38 = be_pow10(38, be38), n39 = be_pow10(39, be39), n40 = be_pow10(40, be40);
    enc small = kdec(0, 2);
    uint8_t ka[64], kb[64], kc[64];
    size_t la = dec_key(0, be38, n38, ka, sizeof ka);
    size_t lb = dec_key(0, be39, n39, kb, sizeof kb);
    size_t lc = dec_key(0, be40, n40, kc, sizeof kc);

    /* Not compact: 10^38 does not fit compact mode. */
    TEST_ASSERT_FALSE(cdb_value_decimal_fits_compact(be38, n38));
    TEST_ASSERT_EQUAL_INT(-1, cdb_key_compare(small.b, small.n, ka, la)); /* 2 < 10^38 */
    TEST_ASSERT_EQUAL_INT(-1, cdb_key_compare(ka, la, kb, lb));           /* 10^38 < 10^39 */
    TEST_ASSERT_EQUAL_INT(-1, cdb_key_compare(kb, lb, kc, lc));           /* 10^39 < 10^40 */
}

/* Fail-closed: an over-long decimal does not fit the buffer (no partial key),
 * and a magnitude past the encoder's bound is rejected the same way. */
static void test_decimal_overlong_fail_closed(void)
{
    uint8_t many[8];
    size_t nman = be_i64(1234567890123456789LL, many); /* 19 significant digits */
    uint8_t small[8];
    cdb_key_builder k;

    /* A value with many significant digits needs a 19-byte significand -- far
     * more than an eight-byte key buffer. (A power of ten would NOT: it has one
     * significant digit, so its scale-normalised key is tiny and fits.) */
    cdb_key_init(&k, small, sizeof small);
    TEST_ASSERT_EQUAL_INT(CDB_E_BUFFER_TOO_SMALL, cdb_key_decimal(&k, 0, many, nman));
    TEST_ASSERT_EQUAL_size_t(0, k.len); /* nothing written */
    TEST_ASSERT_EQUAL_INT(CDB_E_BUFFER_TOO_SMALL, cdb_key_null(&k)); /* sticky */

    /* A magnitude past the encoder's accepted width also fails closed. */
    {
        uint8_t big[300];
        uint8_t out[1024];
        cdb_key_builder k2;
        memset(big, 0, sizeof big);
        big[0] = 0x01u; /* canonical: leading byte non-zero, sign bit clear */
        cdb_key_init(&k2, out, sizeof out);
        TEST_ASSERT_EQUAL_INT(CDB_E_BUFFER_TOO_SMALL,
                              cdb_key_decimal(&k2, 0, big, sizeof big));
        TEST_ASSERT_EQUAL_size_t(0, k2.len);
    }
}

/* A non-canonical unscaled integer is rejected (canonical is the contract). */
static void test_decimal_noncanonical_rejected(void)
{
    uint8_t out[64];
    cdb_key_builder k;
    const uint8_t redundant_zero[2] = {0x00u, 0x01u};  /* leading 0x00 is redundant */
    const uint8_t redundant_sign[2] = {0xFFu, 0x80u};  /* leading 0xFF is redundant */

    cdb_key_init(&k, out, sizeof out);
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_key_decimal(&k, 0, redundant_zero, 2));
    TEST_ASSERT_EQUAL_size_t(0, k.len);

    cdb_key_init(&k, out, sizeof out);
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_key_decimal(&k, 0, redundant_sign, 2));

    cdb_key_init(&k, out, sizeof out);
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_key_decimal(&k, 0, NULL, 1)); /* null */

    cdb_key_init(&k, out, sizeof out);
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_key_decimal(&k, 0, redundant_zero, 0)); /* empty */
}

/* cdb_key_compare is still a plain memcmp with the shorter key first on a tie
 * -- the decimal key did not change the comparison contract. */
static void test_key_compare_still_memcmp(void)
{
    const uint8_t a[] = {0x34u, 0x02u, 0x00u};
    const uint8_t b[] = {0x34u, 0x02u, 0x01u};
    TEST_ASSERT_EQUAL_INT(-1, cdb_key_compare(a, sizeof a, b, sizeof b));
    TEST_ASSERT_EQUAL_INT(1, cdb_key_compare(b, sizeof b, a, sizeof a));
    TEST_ASSERT_EQUAL_INT(0, cdb_key_compare(a, sizeof a, a, sizeof a));
    TEST_ASSERT_EQUAL_INT(-1, cdb_key_compare(a, 2, a, 3)); /* shorter first on a tie */
}

/* ------------------------------------------------------------ e2e harness */

#define FCAP (1024u * 1024u)
#define PAGE_LOG2 10u
#define PAGE (1u << PAGE_LOG2)
#define NODES 16u

static uint8_t env_arena[CDB_FAULTENV_MAX_FILES * 3u * FCAP];
static cdb_fault_record env_records[CDB_FAULTENV_MAX_FILES * 8192u];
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
static uint8_t idx_stage[16u * 1024u];
static uint8_t table_buffers[4u * PAGE];
static cdb_db_config cfg;
static cdb_db db;

static uint64_t T, F_ID, F_AMT;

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
    cfg.doc_stage = doc_stage;
    cfg.doc_stage_size = sizeof doc_stage;
    cfg.idx_stage = idx_stage;
    cfg.idx_stage_size = sizeof idx_stage;
    cfg.table_buffers = table_buffers;
    cfg.durability = CDB_DURABILITY_FULL;
    TEST_ASSERT_EQUAL_size_t(cdb_table_buffers_size(PAGE, 0), sizeof table_buffers);
}

void tearDown(void) {}

static cdb_status open_db(void)
{
    cdb_header h;
    memset(&h, 0, sizeof h);
    h.order = CDB_ORDER_LITTLE;
    h.layout_flags = CDB_LAYOUT_ADDR64;
    h.default_page_log2 = (uint8_t)PAGE_LOG2;
    memset(h.db_id, 0x7A, sizeof h.db_id);
    return cdb_db_open(&db, &env, "r", &cfg, &h);
}

static void begin(void)
{
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_begin(&db, CDB_DURABILITY_FULL));
}

static void commit(void)
{
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_tx_commit(&db));
}

/* orders: an int id (primary key) and a not-null decimal amount. */
static cdb_status make_table(void)
{
    cdb_table_column cols[2];
    unsigned pk = 0;
    cdb_table_def def;
    cdb_status s;
    memset(cols, 0, sizeof cols);
    cols[0].name = "id";
    cols[0].name_len = 2;
    cols[0].type = CDB_TYPE_INT;
    cols[1].name = "amount";
    cols[1].name_len = 6;
    cols[1].type = CDB_TYPE_DECIMAL;
    cols[1].not_null = 1;
    memset(&def, 0, sizeof def);
    def.columns = cols;
    def.ncolumns = 2;
    def.primary_key = &pk;
    def.npk = 1;
    if ((s = cdb_table_create(&db, "orders", 6, &def, &T)) != CDB_OK)
        return s;
    if ((s = cdb_table_column_id(&db, T, "id", 2, &F_ID)) != CDB_OK)
        return s;
    return cdb_table_column_id(&db, T, "amount", 6, &F_AMT);
}

static enc order_row(int64_t id, uint64_t scale, int64_t unscaled)
{
    enc e;
    cdb_value_writer_init(&e.w, e.b, sizeof e.b, CDB_ORDER_LITTLE, CDB_DECIMAL_COMPACT);
    cdb_value_begin_object(&e.w);
    cdb_value_field(&e.w, F_ID);
    cdb_value_write_int(&e.w, id);
    cdb_value_field(&e.w, F_AMT);
    cdb_value_write_decimal_i64(&e.w, scale, unscaled);
    cdb_value_end_object(&e.w);
    TEST_ASSERT_EQUAL_INT(CDB_OK, e.w.error);
    e.n = cdb_value_writer_len(&e.w);
    return e;
}

static enc amount_bound(uint64_t scale, int64_t unscaled)
{
    enc e;
    cdb_value_writer_init(&e.w, e.b, sizeof e.b, CDB_ORDER_LITTLE, CDB_DECIMAL_COMPACT);
    cdb_value_begin_array(&e.w);
    cdb_value_write_decimal_i64(&e.w, scale, unscaled);
    cdb_value_end_array(&e.w);
    TEST_ASSERT_EQUAL_INT(CDB_OK, e.w.error);
    e.n = cdb_value_writer_len(&e.w);
    return e;
}

static int64_t id_of(uint64_t entry)
{
    uint8_t out[PAGE];
    size_t len;
    cdb_value obj, v;
    int found;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_table_get(&db, T, entry, out, sizeof out, &len));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_value_read(out, len, CDB_ORDER_LITTLE, &obj));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_value_object_get(&obj, CDB_ORDER_LITTLE, F_ID, &v, &found));
    TEST_ASSERT_TRUE(found);
    return v.as.i64;
}

/* DECIMAL is indexable now (previously CDB_E_INVALID_ARG), and a scan over a
 * DECIMAL index returns rows in decimal-numeric order -- key_part's new
 * DECIMAL dispatch and cdb_key_decimal, end to end through the B-tree. */
static void test_decimal_index_range_scan_order(void)
{
    /* amount ascending maps to id 0..7; insert them scrambled. */
    static const uint64_t scale[8] = {1, 0, 0, 3, 1, 0, 0, 3};
    static const int64_t unscaled[8] = {-125, -1, 0, 1, 15, 2, 100, 12345678};
    static const unsigned order[8] = {5, 2, 7, 0, 4, 1, 6, 3};
    uint64_t entry;
    uint32_t ix;
    cdb_table_cursor cur;
    uint64_t got[16];
    size_t n, total, i;

    TEST_ASSERT_EQUAL_INT(CDB_OK, open_db());
    TEST_ASSERT_EQUAL_INT(CDB_OK, make_table());

    /* Admission: an index on a DECIMAL column now succeeds. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_table_create_index(&db, T, &F_AMT, 1, 0, &ix));

    begin();
    for (i = 0; i < 8; i++) {
        unsigned r = order[i];
        enc e = order_row((int64_t)r, scale[r], unscaled[r]);
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_table_insert(&db, T, e.b, e.n, &entry));
    }
    commit();

    /* Full scan over the decimal index: ids come back strictly ascending. */
    memset(&cur, 0, sizeof cur);
    total = 0;
    do {
        TEST_ASSERT_EQUAL_INT(CDB_OK,
                              cdb_table_scan(&db, T, ix, NULL, 0, NULL, 0, &cur, got, 16, &n));
        for (i = 0; i < n; i++)
            TEST_ASSERT_EQUAL_INT64((int64_t)(total + i), id_of(got[i]));
        total += n;
    } while (n > 0);
    TEST_ASSERT_EQUAL_size_t(8, total);

    /* Range [0, 2] inclusive -> ids 2,3,4,5 (values 0, 0.001, 1.5, 2). */
    {
        enc lo = amount_bound(0, 0), hi = amount_bound(0, 2);
        memset(&cur, 0, sizeof cur);
        TEST_ASSERT_EQUAL_INT(CDB_OK,
                              cdb_table_scan(&db, T, ix, lo.b, lo.n, hi.b, hi.n, &cur, got, 16, &n));
        TEST_ASSERT_EQUAL_size_t(4, n);
        TEST_ASSERT_EQUAL_INT64(2, id_of(got[0]));
        TEST_ASSERT_EQUAL_INT64(3, id_of(got[1]));
        TEST_ASSERT_EQUAL_INT64(4, id_of(got[2]));
        TEST_ASSERT_EQUAL_INT64(5, id_of(got[3]));
    }

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_decimal_order_preserving);
    RUN_TEST(test_decimal_scale_normalised_equality);
    RUN_TEST(test_decimal_negative_ordering);
    RUN_TEST(test_decimal_arbitrary_precision);
    RUN_TEST(test_decimal_overlong_fail_closed);
    RUN_TEST(test_decimal_noncanonical_rejected);
    RUN_TEST(test_key_compare_still_memcmp);
    RUN_TEST(test_decimal_index_range_scan_order);
    return UNITY_END();
}
