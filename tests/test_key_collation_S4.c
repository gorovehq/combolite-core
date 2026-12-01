/* ADR-0009 slice S4 (final): string COLLATION via application "active keys".
 *
 * A collated string carries an application-supplied collation SORT KEY (the
 * "active key", spec 6.2) and a human-readable DISPLAY string. The index keys
 * the SORT KEY (cdb_key_collated, CDB_KEY_RANK_COLLATED), so ordering is whatever
 * the application's sort key defines -- locale-aware, and possibly the OPPOSITE
 * of raw UTF-8 byte order. A read returns the display string. The core stores and
 * memcmp-compares the sort key and never interprets a locale (no ICU in core).
 *
 * Proves: order comes from the sort key (collation can invert raw order); equal
 * sort keys key identically regardless of display; prefix/0x00-containing sort
 * keys are self-delimiting; the display round-trips; and a missing sort key or an
 * over-long key fails closed. cdb_key_compare, the index node format and the
 * B-tree are unchanged. The built-in default collation (feature-flagged) is
 * deferred to S5. */
#define _POSIX_C_SOURCE 200809L

#include <string.h>

#include "unity.h"
#include "combolite/cdb_value.h"
#include "cdb_key.h"

#define ORDER CDB_ORDER_LITTLE

void setUp(void) {}
void tearDown(void) {}

typedef struct {
    uint8_t v[256];
    size_t vn;
    cdb_value val;
    uint8_t key[256];
    size_t kn;
} coll;

/* Write a collated value (sortkey + display), read it back, and key its sort
 * key -- exactly what the table key path (key_part) does. */
static void build(coll *c, const uint8_t *sk, size_t skn, const char *disp, size_t dn)
{
    cdb_value_writer w;
    cdb_key_builder k;
    cdb_value_writer_init(&w, c->v, sizeof c->v, ORDER, CDB_DECIMAL_COMPACT);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_value_write_collated_string(&w, sk, skn, disp, dn));
    TEST_ASSERT_EQUAL_INT(CDB_OK, w.error);
    c->vn = cdb_value_writer_len(&w);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_value_read(c->v, c->vn, ORDER, &c->val));
    TEST_ASSERT_EQUAL_INT(CDB_TYPE_COLLATED_STRING, c->val.type);
    cdb_key_init(&k, c->key, sizeof c->key);
    TEST_ASSERT_EQUAL_INT(CDB_OK,
                          cdb_key_collated(&k, c->val.as.collated.sortkey,
                                           c->val.as.collated.sortkey_len));
    c->kn = k.len;
}

static int kcmp(const coll *a, const coll *b)
{
    return cdb_key_compare(a->key, a->kn, b->key, b->kn);
}

/* ------------------------------------------------------------ collation order */

static void test_collation_order_inverts_raw(void)
{
    coll a, z;
    uint8_t sk_a[] = {0x10};
    uint8_t sk_z[] = {0x20};
    /* Display "a" (0x61) vs "Z" (0x5A): in RAW UTF-8 'Z' < 'a', so raw order is
     * Z before a. The application's sort keys put a (0x10) BEFORE Z (0x20) -- a
     * case-insensitive-style collation. The index must follow the SORT KEY. */
    build(&a, sk_a, 1, "a", 1);
    build(&z, sk_z, 1, "Z", 1);
    TEST_ASSERT_TRUE(kcmp(&a, &z) < 0);                 /* collation: a < Z */
    TEST_ASSERT_TRUE((uint8_t)'Z' < (uint8_t)'a');      /* raw UTF-8 is the opposite */
    /* So the key order is NOT the display's raw order -- it is the sort key's. */
}

/* ------------------------------------------------------------ collation equivalence */

static void test_equal_sortkeys_key_identically(void)
{
    coll c, d;
    uint8_t sk[] = {0x30, 0x31};
    build(&c, sk, 2, "foo", 3);
    build(&d, sk, 2, "bar", 3); /* same sort key, different display */
    TEST_ASSERT_EQUAL_INT(0, kcmp(&c, &d));
    TEST_ASSERT_EQUAL_size_t(c.kn, d.kn);
    TEST_ASSERT_EQUAL_MEMORY(c.key, d.key, c.kn); /* collation-equal -> identical key */
}

/* ------------------------------------------------------------ prefix + 0x00 */

static void test_prefix_and_zero_byte(void)
{
    coll e, f, g, h;
    uint8_t sk_e[] = {0x10};
    uint8_t sk_f[] = {0x10, 0x20};
    uint8_t sk_g[] = {0x10, 0x00, 0x20}; /* a 0x00 inside the sort key */
    uint8_t sk_h[] = {0x10, 0x00, 0x21};
    build(&e, sk_e, 1, "e", 1);
    build(&f, sk_f, 2, "f", 1);
    build(&g, sk_g, 3, "g", 1);
    build(&h, sk_h, 3, "h", 1);
    TEST_ASSERT_TRUE(kcmp(&e, &f) < 0);  /* prefix sorts first */
    TEST_ASSERT_TRUE(kcmp(&g, &h) < 0);  /* 0x00 escaped, last byte decides, not truncated */
    TEST_ASSERT_TRUE(kcmp(&e, &g) < 0);  /* {10} < {10,00,20} */
}

/* ------------------------------------------------------------ display preserved */

static void test_display_round_trips(void)
{
    cdb_value_writer w;
    cdb_value val;
    uint8_t buf[128];
    uint8_t sk[] = {0x40};
    cdb_value_writer_init(&w, buf, sizeof buf, ORDER, CDB_DECIMAL_COMPACT);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_value_write_collated_string(&w, sk, 1, "hello", 5));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_value_read(buf, cdb_value_writer_len(&w), ORDER, &val));
    TEST_ASSERT_EQUAL_INT(CDB_TYPE_COLLATED_STRING, val.type);
    TEST_ASSERT_EQUAL_size_t(5, val.as.collated.display_len);
    TEST_ASSERT_EQUAL_MEMORY("hello", val.as.collated.display, 5);
    TEST_ASSERT_EQUAL_size_t(1, val.as.collated.sortkey_len);
    TEST_ASSERT_EQUAL_UINT8(0x40, val.as.collated.sortkey[0]);
}

/* ------------------------------------------------------------ fail-closed */

static void test_fail_closed(void)
{
    cdb_value_writer w;
    cdb_value val;
    cdb_key_builder k;
    uint8_t buf[256];
    uint8_t sk[1] = {0x10};
    uint8_t big[200];
    uint8_t tiny[8];
    unsigned i;

    /* Missing active key: NULL or zero-length sort key is rejected. */
    cdb_value_writer_init(&w, buf, sizeof buf, ORDER, CDB_DECIMAL_COMPACT);
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_value_write_collated_string(&w, NULL, 0, "x", 1));
    cdb_value_writer_init(&w, buf, sizeof buf, ORDER, CDB_DECIMAL_COMPACT);
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_value_write_collated_string(&w, sk, 0, "x", 1));

    /* NULL display with a nonzero length is rejected. */
    cdb_value_writer_init(&w, buf, sizeof buf, ORDER, CDB_DECIMAL_COMPACT);
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_value_write_collated_string(&w, sk, 1, NULL, 3));

    /* Empty display is fine (a collated string may have no display). */
    cdb_value_writer_init(&w, buf, sizeof buf, ORDER, CDB_DECIMAL_COMPACT);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_value_write_collated_string(&w, sk, 1, NULL, 0));

    /* Over-long sort key into a tiny key buffer fails closed, no partial key. */
    for (i = 0; i < sizeof big; i++)
        big[i] = (uint8_t)(i + 1);
    cdb_value_writer_init(&w, buf, sizeof buf, ORDER, CDB_DECIMAL_COMPACT);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_value_write_collated_string(&w, big, sizeof big, "x", 1));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_value_read(buf, cdb_value_writer_len(&w), ORDER, &val));
    cdb_key_init(&k, tiny, sizeof tiny);
    TEST_ASSERT_EQUAL_INT(CDB_E_BUFFER_TOO_SMALL,
                          cdb_key_collated(&k, val.as.collated.sortkey,
                                           val.as.collated.sortkey_len));
    TEST_ASSERT_EQUAL_size_t(0, k.len);
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_collation_order_inverts_raw);
    RUN_TEST(test_equal_sortkeys_key_identically);
    RUN_TEST(test_prefix_and_zero_byte);
    RUN_TEST(test_display_round_trips);
    RUN_TEST(test_fail_closed);
    return UNITY_END();
}
