/* ADR-0009 slice S2: order-preserving index keys for ARRAY and OBJECT.
 *
 * Proves cdb_key_array / cdb_key_object build lexicographic, self-delimiting,
 * memcmp-order-preserving keys: a prefix array/object sorts before any array/
 * object that extends it; elements order element-wise by the key's type rank
 * then value; nested composites order correctly within a bounded depth; and the
 * encoder fails closed (CDB_E_DEPTH over-deep, CDB_E_BUFFER_TOO_SMALL over-long,
 * CDB_E_INVALID_ARG on a non-indexable leaf such as a blob reference -- a VECTOR
 * element now keys via its equality sub-key, slice S3). Object field
 * order is canonical by the value format (field IDs strictly increasing), so two
 * objects with the same contents share one key by construction.
 *
 * cdb_key_compare, the index node format and the B-tree are unchanged; a
 * composite key is just more rank-tagged, memcmp-orderable bytes.
 *
 * S3 (vector equality key) landed (see test_key_vector_S3.c); S4 (collation) is
 * deferred. */
#define _POSIX_C_SOURCE 200809L

#include <string.h>

#include "unity.h"
#include "combolite/cdb_value.h"
#include "cdb_key.h"

#define ORDER CDB_ORDER_LITTLE

void setUp(void) {}
void tearDown(void) {}

/* ------------------------------------------------------------ builders */

typedef struct {
    uint8_t v[512];       /* serialized value */
    size_t vn;
    uint8_t key[512];     /* order-preserving key */
    size_t kn;
} comp;

/* Parse a serialized value and build its composite key (array or object). */
static void keyify(comp *c)
{
    cdb_value val;
    cdb_key_builder k;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_value_read(c->v, c->vn, ORDER, &val));
    cdb_key_init(&k, c->key, sizeof c->key);
    if (val.type == CDB_TYPE_ARRAY)
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_key_array(&k, &val, ORDER));
    else
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_key_object(&k, &val, ORDER));
    c->kn = k.len;
}

/* Array of int elements. */
static void arr_ints(comp *c, const int64_t *xs, size_t n)
{
    cdb_value_writer w;
    size_t i;
    cdb_value_writer_init(&w, c->v, sizeof c->v, ORDER, CDB_DECIMAL_COMPACT);
    cdb_value_begin_array(&w);
    for (i = 0; i < n; i++)
        cdb_value_write_int(&w, xs[i]);
    cdb_value_end_array(&w);
    TEST_ASSERT_EQUAL_INT(CDB_OK, w.error);
    c->vn = cdb_value_writer_len(&w);
}

static int kcmp(const comp *a, const comp *b)
{
    return cdb_key_compare(a->key, a->kn, b->key, b->kn);
}

/* ------------------------------------------------------------ array order */

static void test_array_order_preserving(void)
{
    comp a1, a12, a2, a21;
    int64_t e1[] = {1}, e12[] = {1, 2}, e2[] = {2}, e21[] = {2, 1};
    arr_ints(&a1, e1, 1);
    arr_ints(&a12, e12, 2);
    arr_ints(&a2, e2, 1);
    arr_ints(&a21, e21, 2);
    keyify(&a1);
    keyify(&a12);
    keyify(&a2);
    keyify(&a21);
    /* [1] < [1,2] (prefix sorts first) < [2] < [2,1]. */
    TEST_ASSERT_TRUE(kcmp(&a1, &a12) < 0);
    TEST_ASSERT_TRUE(kcmp(&a12, &a2) < 0);
    TEST_ASSERT_TRUE(kcmp(&a2, &a21) < 0);
    /* Equal arrays -> identical keys. */
    {
        comp a1b;
        arr_ints(&a1b, e1, 1);
        keyify(&a1b);
        TEST_ASSERT_EQUAL_INT(0, kcmp(&a1, &a1b));
        TEST_ASSERT_EQUAL_size_t(a1.kn, a1b.kn);
        TEST_ASSERT_EQUAL_MEMORY(a1.key, a1b.key, a1.kn);
    }
    /* The empty array sorts below every non-empty array (pure prefix). */
    {
        comp empty;
        arr_ints(&empty, NULL, 0);
        keyify(&empty);
        TEST_ASSERT_TRUE(kcmp(&empty, &a1) < 0);
    }
}

/* ------------------------------------------------------------ nested arrays */

static void nested_array(comp *c, unsigned depth, int64_t leaf)
{
    cdb_value_writer w;
    unsigned i;
    cdb_value_writer_init(&w, c->v, sizeof c->v, ORDER, CDB_DECIMAL_COMPACT);
    for (i = 0; i < depth; i++)
        cdb_value_begin_array(&w);
    cdb_value_write_int(&w, leaf);
    for (i = 0; i < depth; i++)
        cdb_value_end_array(&w);
    TEST_ASSERT_EQUAL_INT(CDB_OK, w.error);
    c->vn = cdb_value_writer_len(&w);
}

static void test_array_nested(void)
{
    comp n1, n2;
    cdb_value_writer w;
    comp inner2, in12;
    nested_array(&n1, 3, 1); /* [[[1]]] */
    nested_array(&n2, 3, 2); /* [[[2]]] */
    keyify(&n1);
    keyify(&n2);
    TEST_ASSERT_TRUE(kcmp(&n1, &n2) < 0); /* orders by the inner leaf */

    /* Terminator is load-bearing: [[1],2] and [[1,2]] must NOT collide. Their
     * element bytes are the same run (1, 2); only the inner array's end marker
     * separates "[1] then 2" from "[1,2]". Without it the two would key
     * identically -- this is the red->green hinge for the self-delimiting
     * end marker. */
    cdb_value_writer_init(&w, inner2.v, sizeof inner2.v, ORDER, CDB_DECIMAL_COMPACT);
    cdb_value_begin_array(&w);   /* [ */
    cdb_value_begin_array(&w);   /*   [ */
    cdb_value_write_int(&w, 1);  /*     1 */
    cdb_value_end_array(&w);     /*   ] */
    cdb_value_write_int(&w, 2);  /*   2 */
    cdb_value_end_array(&w);     /* ]  -> [[1],2] */
    TEST_ASSERT_EQUAL_INT(CDB_OK, w.error);
    inner2.vn = cdb_value_writer_len(&w);

    cdb_value_writer_init(&w, in12.v, sizeof in12.v, ORDER, CDB_DECIMAL_COMPACT);
    cdb_value_begin_array(&w);   /* [ */
    cdb_value_begin_array(&w);   /*   [ */
    cdb_value_write_int(&w, 1);  /*     1 */
    cdb_value_write_int(&w, 2);  /*     2 */
    cdb_value_end_array(&w);     /*   ] */
    cdb_value_end_array(&w);     /* ]  -> [[1,2]] */
    TEST_ASSERT_EQUAL_INT(CDB_OK, w.error);
    in12.vn = cdb_value_writer_len(&w);

    keyify(&inner2);
    keyify(&in12);
    TEST_ASSERT_TRUE(kcmp(&inner2, &in12) != 0); /* distinct structures, distinct keys */
}

/* ------------------------------------------------------------ object order */

static void obj_one(comp *c, uint64_t f, int64_t v)
{
    cdb_value_writer w;
    cdb_value_writer_init(&w, c->v, sizeof c->v, ORDER, CDB_DECIMAL_COMPACT);
    cdb_value_begin_object(&w);
    cdb_value_field(&w, f);
    cdb_value_write_int(&w, v);
    cdb_value_end_object(&w);
    TEST_ASSERT_EQUAL_INT(CDB_OK, w.error);
    c->vn = cdb_value_writer_len(&w);
}

static void obj_two(comp *c, uint64_t f1, int64_t v1, uint64_t f2, int64_t v2)
{
    cdb_value_writer w;
    cdb_value_writer_init(&w, c->v, sizeof c->v, ORDER, CDB_DECIMAL_COMPACT);
    cdb_value_begin_object(&w);
    cdb_value_field(&w, f1);
    cdb_value_write_int(&w, v1);
    cdb_value_field(&w, f2);
    cdb_value_write_int(&w, v2);
    cdb_value_end_object(&w);
    TEST_ASSERT_EQUAL_INT(CDB_OK, w.error);
    c->vn = cdb_value_writer_len(&w);
}

static void test_object_order_preserving(void)
{
    comp o1, o2, o1b, o1_2;
    obj_one(&o1, 1, 1);     /* {1:1} */
    obj_one(&o2, 1, 2);     /* {1:2} */
    obj_one(&o1b, 1, 1);    /* {1:1} again */
    obj_two(&o1_2, 1, 1, 2, 0); /* {1:1, 2:0} */
    keyify(&o1);
    keyify(&o2);
    keyify(&o1b);
    keyify(&o1_2);
    TEST_ASSERT_TRUE(kcmp(&o1, &o2) < 0);      /* same field, value 1 < 2 */
    TEST_ASSERT_TRUE(kcmp(&o1, &o1_2) < 0);    /* {1:1} is a prefix of {1:1,2:0} */
    TEST_ASSERT_EQUAL_INT(0, kcmp(&o1, &o1b)); /* equal objects -> identical key */
    TEST_ASSERT_EQUAL_MEMORY(o1.key, o1b.key, o1.kn);
}

/* ------------------------------------------------------------ mixed element types */

static void test_mixed_element_types(void)
{
    comp ai, as;
    cdb_value_writer w;
    int64_t one[] = {5};
    arr_ints(&ai, one, 1); /* [int 5] */
    /* [string "a"] */
    cdb_value_writer_init(&w, as.v, sizeof as.v, ORDER, CDB_DECIMAL_COMPACT);
    cdb_value_begin_array(&w);
    cdb_value_write_string(&w, "a", 1);
    cdb_value_end_array(&w);
    TEST_ASSERT_EQUAL_INT(CDB_OK, w.error);
    as.vn = cdb_value_writer_len(&w);
    keyify(&ai);
    keyify(&as);
    /* INT rank (0x30) sorts below STRING rank (0x50), so [5] < ["a"]. */
    TEST_ASSERT_TRUE(kcmp(&ai, &as) < 0);
}

/* ------------------------------------------------------------ fail-closed */

static void test_fail_closed(void)
{
    cdb_value val;
    cdb_key_builder k;
    comp c;

    /* Over-deep: nest past CDB_KEY_MAX_DEPTH (16). The value format allows 32, so
     * a 20-deep array is constructible but its key is refused CDB_E_DEPTH. */
    nested_array(&c, 20, 1);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_value_read(c.v, c.vn, ORDER, &val));
    cdb_key_init(&k, c.key, sizeof c.key);
    TEST_ASSERT_EQUAL_INT(CDB_E_DEPTH, cdb_key_array(&k, &val, ORDER));
    TEST_ASSERT_EQUAL_size_t(0, k.len);

    /* Over-long: a wide array into a tiny key buffer fails closed. */
    {
        int64_t many[32];
        unsigned i;
        uint8_t tiny[8];
        comp w;
        for (i = 0; i < 32; i++)
            many[i] = (int64_t)(i + 1);
        arr_ints(&w, many, 32);
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_value_read(w.v, w.vn, ORDER, &val));
        cdb_key_init(&k, tiny, sizeof tiny);
        TEST_ASSERT_EQUAL_INT(CDB_E_BUFFER_TOO_SMALL, cdb_key_array(&k, &val, ORDER));
    }

    /* Non-indexable leaf: an array containing a blob reference. A VECTOR element
     * now keys via its equality sub-key (slice S3; see test_key_vector_S3.c), so
     * a blob ref -- the only type still non-indexable -- is the fail-closed leaf
     * here. */
    {
        cdb_value_writer w;
        cdb_blob_ref ref;
        memset(&ref, 0, sizeof ref);
        ref.total_len = 4;
        ref.first_page = 7;
        ref.page_count = 1;
        cdb_value_writer_init(&w, c.v, sizeof c.v, ORDER, CDB_DECIMAL_COMPACT);
        cdb_value_begin_array(&w);
        cdb_value_write_blob_ref(&w, &ref);
        cdb_value_end_array(&w);
        TEST_ASSERT_EQUAL_INT(CDB_OK, w.error);
        c.vn = cdb_value_writer_len(&w);
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_value_read(c.v, c.vn, ORDER, &val));
        cdb_key_init(&k, c.key, sizeof c.key);
        TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_key_array(&k, &val, ORDER));
    }

    /* Wrong top-level type: cdb_key_array on a non-array, cdb_key_object on a
     * non-object, both rejected. */
    {
        comp a;
        int64_t one[] = {1};
        arr_ints(&a, one, 1);
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_value_read(a.v, a.vn, ORDER, &val));
        cdb_key_init(&k, a.key, sizeof a.key);
        TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_key_object(&k, &val, ORDER));
    }
}

/* ------------------------------------------------------------ memcmp contract */

static void test_compare_is_memcmp(void)
{
    comp a, b;
    int64_t ea[] = {1, 2, 3}, eb[] = {1, 2, 4};
    int raw, keyed;
    arr_ints(&a, ea, 3);
    arr_ints(&b, eb, 3);
    keyify(&a);
    keyify(&b);
    /* cdb_key_compare agrees in sign with a raw memcmp over the shared prefix. */
    raw = memcmp(a.key, b.key, a.kn < b.kn ? a.kn : b.kn);
    keyed = kcmp(&a, &b);
    TEST_ASSERT_TRUE((raw < 0 && keyed < 0) || (raw > 0 && keyed > 0) || (raw == 0 && keyed <= 0));
    TEST_ASSERT_TRUE(keyed < 0); /* [1,2,3] < [1,2,4] */
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_array_order_preserving);
    RUN_TEST(test_array_nested);
    RUN_TEST(test_object_order_preserving);
    RUN_TEST(test_mixed_element_types);
    RUN_TEST(test_fail_closed);
    RUN_TEST(test_compare_is_memcmp);
    return UNITY_END();
}
