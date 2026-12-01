/* ADR-0009 slice S3: EQUALITY index key for VECTOR.
 *
 * A vector has no meaningful total order, so cdb_key_vector builds a
 * canonical-bytes EQUALITY key (rank + element-type + dims + canonical data):
 * equal vectors key byte-identical (exact-match / unique / dedup), and a vector
 * never collides with another of a different element type or dims that happens
 * to share data bytes -- the (elem, dims) tag is part of the key. The relative
 * memcmp order of two DIFFERENT vectors is arbitrary but stable; it is NOT
 * similarity (nearest-neighbour stays with the vector/ANN index). A VECTOR also
 * keys inside an ARRAY/OBJECT (composing with slice S2).
 *
 * cdb_key_compare, the index node format and the B-tree are unchanged.
 * Collation (S4) is deferred. -0.0/+0.0 and NaN canonicalisation are the value
 * format's responsibility (the stored data is already canonical), not the key
 * encoder, so they are not re-tested here. */
#define _POSIX_C_SOURCE 200809L

#include <string.h>

#include "unity.h"
#include "combolite/cdb_value.h"
#include "cdb_key.h"

#define ORDER CDB_ORDER_LITTLE

void setUp(void) {}
void tearDown(void) {}

typedef struct {
    uint8_t v[512];
    size_t vn;
    uint8_t key[512];
    size_t kn;
} comp;

/* Build an F32 vector value and its equality key. */
static void f32_key(comp *c, const float *elems, uint64_t dims)
{
    cdb_value_writer w;
    cdb_value val;
    cdb_key_builder k;
    cdb_value_writer_init(&w, c->v, sizeof c->v, ORDER, CDB_DECIMAL_COMPACT);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_value_write_vector(&w, CDB_VEC_F32, dims, elems));
    TEST_ASSERT_EQUAL_INT(CDB_OK, w.error);
    c->vn = cdb_value_writer_len(&w);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_value_read(c->v, c->vn, ORDER, &val));
    cdb_key_init(&k, c->key, sizeof c->key);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_key_vector(&k, &val));
    c->kn = k.len;
}

/* Build an I8 vector value and its equality key. */
static void i8_key(comp *c, const int8_t *elems, uint64_t dims)
{
    cdb_value_writer w;
    cdb_value val;
    cdb_key_builder k;
    cdb_value_writer_init(&w, c->v, sizeof c->v, ORDER, CDB_DECIMAL_COMPACT);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_value_write_vector(&w, CDB_VEC_I8, dims, elems));
    TEST_ASSERT_EQUAL_INT(CDB_OK, w.error);
    c->vn = cdb_value_writer_len(&w);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_value_read(c->v, c->vn, ORDER, &val));
    cdb_key_init(&k, c->key, sizeof c->key);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_key_vector(&k, &val));
    c->kn = k.len;
}

static int kcmp(const comp *a, const comp *b)
{
    return cdb_key_compare(a->key, a->kn, b->key, b->kn);
}

/* ------------------------------------------------------------ equality */

static void test_vector_equality(void)
{
    comp a, b, c;
    float e_ab[] = {1.0f, 2.0f};
    float e_c[] = {1.0f, 3.0f};
    f32_key(&a, e_ab, 2);
    f32_key(&b, e_ab, 2);
    f32_key(&c, e_c, 2);
    /* Equal vectors -> byte-identical keys. */
    TEST_ASSERT_EQUAL_INT(0, kcmp(&a, &b));
    TEST_ASSERT_EQUAL_size_t(a.kn, b.kn);
    TEST_ASSERT_EQUAL_MEMORY(a.key, b.key, a.kn);
    /* A vector differing in one element -> a different key. */
    TEST_ASSERT_TRUE(kcmp(&a, &c) != 0);
}

/* ------------------------------------------------------------ (elem,dims) tag */

/* Same data BYTES, different element type and dims -> different keys. The 4
 * IEEE-754 little-endian bytes of F32 1.0 are 00 00 80 3F; an I8 vector of those
 * same four bytes shares the data run but differs in (elem, dims). RED against a
 * key that omits the (elem, dims) tag: the two collide. */
static void test_vector_type_dims_distinct(void)
{
    comp f, i;
    float ef[] = {1.0f};                 /* F32 dims 1 -> data 00 00 80 3F */
    int8_t ei[] = {0, 0, -128, 63};      /* I8 dims 4  -> data 00 00 80 3F */
    f32_key(&f, ef, 1);
    i8_key(&i, ei, 4);
    /* Same 4 data bytes, but the keys differ because elem (F32 vs I8) and dims
     * (1 vs 4) are tagged into the key. */
    TEST_ASSERT_TRUE(kcmp(&f, &i) != 0);

    /* Different dims alone (same type) -> different keys. */
    {
        comp a, b;
        float e1[] = {1.0f};
        float e2[] = {1.0f, 0.0f};
        f32_key(&a, e1, 1);
        f32_key(&b, e2, 2);
        TEST_ASSERT_TRUE(kcmp(&a, &b) != 0);
    }
}

/* ------------------------------------------------------------ composite-with-vector */

static void test_vector_in_array(void)
{
    cdb_value_writer w;
    cdb_value val;
    cdb_key_builder k;
    uint8_t v1[256], v2[256], k1[256], k2[256];
    size_t n1, n2, kn1, kn2;
    float e[] = {1.0f, 2.0f};

    /* An array [ <vec> ] keys successfully (encode_value now handles VECTOR). */
    cdb_value_writer_init(&w, v1, sizeof v1, ORDER, CDB_DECIMAL_COMPACT);
    cdb_value_begin_array(&w);
    cdb_value_write_vector(&w, CDB_VEC_F32, 2, e);
    cdb_value_end_array(&w);
    TEST_ASSERT_EQUAL_INT(CDB_OK, w.error);
    n1 = cdb_value_writer_len(&w);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_value_read(v1, n1, ORDER, &val));
    cdb_key_init(&k, k1, sizeof k1);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_key_array(&k, &val, ORDER));
    kn1 = k.len;

    /* An identical array-with-vector keys identically. */
    cdb_value_writer_init(&w, v2, sizeof v2, ORDER, CDB_DECIMAL_COMPACT);
    cdb_value_begin_array(&w);
    cdb_value_write_vector(&w, CDB_VEC_F32, 2, e);
    cdb_value_end_array(&w);
    TEST_ASSERT_EQUAL_INT(CDB_OK, w.error);
    n2 = cdb_value_writer_len(&w);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_value_read(v2, n2, ORDER, &val));
    cdb_key_init(&k, k2, sizeof k2);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_key_array(&k, &val, ORDER));
    kn2 = k.len;

    TEST_ASSERT_EQUAL_size_t(kn1, kn2);
    TEST_ASSERT_EQUAL_MEMORY(k1, k2, kn1);
}

/* ------------------------------------------------------------ fail-closed */

static void test_vector_fail_closed(void)
{
    cdb_value_writer w;
    cdb_value val;
    cdb_key_builder k;
    uint8_t vbuf[4096];
    uint8_t tiny[8];
    float big[256];
    unsigned i;

    /* A large vector into a tiny key buffer fails closed, no partial key. */
    for (i = 0; i < 256; i++)
        big[i] = (float)i;
    cdb_value_writer_init(&w, vbuf, sizeof vbuf, ORDER, CDB_DECIMAL_COMPACT);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_value_write_vector(&w, CDB_VEC_F32, 256, big));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_value_read(vbuf, cdb_value_writer_len(&w), ORDER, &val));
    cdb_key_init(&k, tiny, sizeof tiny);
    TEST_ASSERT_EQUAL_INT(CDB_E_BUFFER_TOO_SMALL, cdb_key_vector(&k, &val));
    TEST_ASSERT_EQUAL_size_t(0, k.len);

    /* Wrong top-level type: cdb_key_vector on a non-vector is rejected. */
    {
        uint8_t ib[16];
        cdb_value_writer_init(&w, ib, sizeof ib, ORDER, CDB_DECIMAL_COMPACT);
        cdb_value_write_int(&w, 5);
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_value_read(ib, cdb_value_writer_len(&w), ORDER, &val));
        cdb_key_init(&k, tiny, sizeof tiny);
        TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_key_vector(&k, &val));
    }
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_vector_equality);
    RUN_TEST(test_vector_type_dims_distinct);
    RUN_TEST(test_vector_in_array);
    RUN_TEST(test_vector_fail_closed);
    return UNITY_END();
}
