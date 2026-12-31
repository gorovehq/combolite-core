/* ADR-0039 F2: public facade authoring surface - writes & DDL through the facade.
 *
 * Exercises, over ONLY the public header:
 *   - cdb_conn_create_table (typed-create) + cdb_conn_exec INSERT INTO TABLE +
 *     cdb_conn_query read-back: the full author -> write -> read round-trip;
 *   - cdb_conn_exec CREATE STORE + INSERT for the document model;
 *   - cdb_conn_create_vector (typed-create);
 *   - fail-closed: null/zero/oversize/param-bound/malformed inputs rejected with a
 *     typed status (and a positional diagnostic for a malformed statement), bad
 *     table/vector configs rejected, and DDL inside a transaction rejected.
 *
 * Run twice by ctest: once plain (must pass) and once with CDB_FACADE_EXEC_CHAOS=1
 * (the lever lets a VALID statement compile but skips the mutation, so the
 * round-trip read-back finds 0 rows instead of 1 and this binary fails -> the
 * WILL_FAIL chaos variant passes, proving the write path is really exercised).
 * ASan+UBSan clean. */
#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "unity.h"

#include "combolite/cdb_db.h"
#include "combolite/cdb_env.h"
#include "combolite/cdb_value.h"

#ifndef CDB_TEST_TMPDIR
#define CDB_TEST_TMPDIR "."
#endif

static cdb_hostenv he;
static cdb_env env;
static char dir[192];
static char base[220];
static cdb_conn *cur_conn;

void setUp(void)
{
    cdb_hostenv_init(&he, &env);
    snprintf(dir, sizeof dir, "%s/facade_exec_%ld", CDB_TEST_TMPDIR, (long)getpid());
    TEST_ASSERT_EQUAL_INT(CDB_OK, env.ops->mkdir(env.ctx, dir));
    snprintf(base, sizeof base, "%s/db", dir);
    cur_conn = NULL;
}

void tearDown(void)
{
    char path[240];
    /* Close a conn the test left open (e.g. a chaos assert aborted it) before
     * removing files, so no open handle contends with the next open. */
    if (cur_conn != NULL) {
        (void)cdb_conn_close(cur_conn);
        cur_conn = NULL;
    }
    snprintf(path, sizeof path, "%s.cdbarch", base);
    (void)env.ops->remove(env.ctx, path);
    (void)env.ops->rmdir(env.ctx, dir);
}

/* Opens a fresh facade connection (create); tracks it for teardown reclaim. */
static cdb_conn *open_c(void)
{
    cdb_conn *c = NULL;
    cdb_conn_config cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.create = 1;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_conn_open(&c, &env, base, &cfg));
    TEST_ASSERT_NOT_NULL(c);
    cur_conn = c;
    return c;
}

static void close_c(cdb_conn *c)
{
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_conn_close(c));
    cur_conn = NULL;
}

/* Runs a SELECT and returns its row count. When first_str != NULL and there is at
 * least one row, copies column 0 of the first row (a string) into it. */
static int query_rows(cdb_conn *c, const char *sql, char *first_str, size_t cap)
{
    cdb_query *q = NULL;
    cdb_query_error err;
    int has = 0;
    int n = 0;
    memset(&err, 0, sizeof err);
    TEST_ASSERT_EQUAL_INT_MESSAGE(CDB_OK, cdb_conn_query(c, sql, strlen(sql), &q, &err),
                                  err.message);
    for (;;) {
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_query_next(q, &has));
        if (!has) {
            break;
        }
        if (n == 0 && first_str != NULL) {
            const void *data = NULL;
            size_t len = 0;
            cdb_value_type kind;
            TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_query_column(q, 0, &kind, &data, &len));
            if (data != NULL && len > 0) {
                if (len >= cap) {
                    len = cap - 1u;
                }
                memcpy(first_str, data, len);
                first_str[len] = '\0';
            } else {
                first_str[0] = '\0';
            }
        }
        n++;
    }
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_query_close(q));
    return n;
}

/* Creates the typed "people" table (id INT pk, name STRING) through the facade. */
static void make_people(cdb_conn *c, uint64_t *store)
{
    cdb_conn_column cols[2];
    cdb_conn_table_def def;
    unsigned pk = 0;
    memset(cols, 0, sizeof cols);
    cols[0].name = "id";
    cols[0].name_len = 2;
    cols[0].type = CDB_TYPE_INT;
    cols[0].not_null = 1;
    cols[1].name = "name";
    cols[1].name_len = 4;
    cols[1].type = CDB_TYPE_STRING;
    memset(&def, 0, sizeof def);
    def.columns = cols;
    def.ncolumns = 2;
    def.primary_key = &pk;
    def.npk = 1;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_conn_create_table(c, "people", 6, &def, store));
    TEST_ASSERT_TRUE(*store != 0);
}

/* ---- author -> write -> read round-trip through the facade (F2a exec + F1 query).
 *
 * Uses the document model: cdb_conn_exec creates the store and inserts a document,
 * then cdb_conn_query reads it back. (The JSON-string table insert still stores an
 * opaque string for bare stores; typed-table *column* population landed as the
 * col-list / VALUES form in #166 / ADR-0040, proved by test_typed_insert_cols
 * below. The facade authoring surface itself is what F2 proves here.) ---- */
static void test_exec_write_read_roundtrip(void)
{
    cdb_conn *c = open_c();
    cdb_query_error err;
    const char *cs = "CREATE STORE \"docs\" MODEL document;";
    const char *ins = "INSERT INTO \"docs\" (\"{\\\"name\\\":\\\"Ada\\\"}\", \"sum\");";
    memset(&err, 0, sizeof err);

    TEST_ASSERT_EQUAL_INT_MESSAGE(CDB_OK, cdb_conn_exec(c, cs, strlen(cs), NULL, 0, &err),
                                  err.message);
    /* The empty store scans to 0 rows. */
    TEST_ASSERT_EQUAL_INT(0, query_rows(c, "SELECT name FROM Scan(\"docs\")", NULL, 0));
    /* Write through the facade (F2a). */
    TEST_ASSERT_EQUAL_INT_MESSAGE(CDB_OK, cdb_conn_exec(c, ins, strlen(ins), NULL, 0, &err),
                                  err.message);
    /* Read it back (F1): the written document is enumerated as exactly one row.
     * Under CDB_FACADE_EXEC_CHAOS the insert is skipped, so this goes red (0 != 1),
     * proving the write path is really exercised. */
    TEST_ASSERT_EQUAL_INT(1, query_rows(c, "SELECT name FROM Scan(\"docs\")", NULL, 0));
    close_c(c);
}

/* ---- typed table create (F2b): the store is created and queryable through the
 * facade (an empty scan returns 0 rows). ---- */
static void test_create_table_queryable(void)
{
    cdb_conn *c = open_c();
    uint64_t store = 0;
    make_people(c, &store);
    TEST_ASSERT_EQUAL_INT(0, query_rows(c, "SELECT name FROM Scan(\"people\")", NULL, 0));
    close_c(c);
}

/* ---- #166 / ADR-0040: typed-table INSERT (col-list / VALUES) populates the
 * typed columns, read back through a relational Scan.
 *
 * Before the fix this is red two ways: the (cols) VALUES (...) grammar did not
 * exist (compile error), and the old string path never populated typed columns.
 * Under CDB_FACADE_EXEC_CHAOS the mutation is skipped, so the read-back finds 0
 * rows -> this binary fails -> the WILL_FAIL chaos variant passes, proving the
 * typed write is really exercised. ---- */
static void test_typed_insert_cols(void)
{
    cdb_conn *c = open_c();
    uint64_t store = 0;
    cdb_query_error err;
    const char *ins = "INSERT INTO TABLE \"people\" (id, name) VALUES (1, \"Ada\");";
    char got[64];
    memset(&err, 0, sizeof err);
    make_people(c, &store);

    TEST_ASSERT_EQUAL_INT_MESSAGE(CDB_OK, cdb_conn_exec(c, ins, strlen(ins), NULL, 0, &err),
                                  err.message);
    /* The typed column `name` reads back for the row whose typed column `id` == 1. */
    got[0] = '\0';
    TEST_ASSERT_EQUAL_INT(
        1, query_rows(c, "SELECT name FROM Scan(\"people\") WHERE id == 1", got, sizeof got));
    TEST_ASSERT_EQUAL_STRING("Ada", got);
    close_c(c);
}

/* ---- fail-closed: the typed col-list INSERT rejects unknown columns, a
 * column/value count mismatch, and a duplicate column; nothing is written. ---- */
static void test_typed_insert_failclosed(void)
{
    cdb_conn *c = open_c();
    uint64_t store = 0;
    cdb_query_error err;
    /* An unknown column resolves to CDB_E_NOT_FOUND at run time (no phantom field). */
    const char *unknown = "INSERT INTO TABLE \"people\" (nope) VALUES (1);";
    /* More columns than values is a compile error (never runs). */
    const char *mismatch = "INSERT INTO TABLE \"people\" (id, name) VALUES (1);";
    /* A duplicate column is rejected by the proc handler. */
    const char *dup = "INSERT INTO TABLE \"people\" (id, id) VALUES (1, 2);";
    memset(&err, 0, sizeof err);
    make_people(c, &store);

    TEST_ASSERT_TRUE(cdb_conn_exec(c, unknown, strlen(unknown), NULL, 0, &err) != CDB_OK);
    memset(&err, 0, sizeof err);
    TEST_ASSERT_TRUE(cdb_conn_exec(c, mismatch, strlen(mismatch), NULL, 0, &err) != CDB_OK);
    memset(&err, 0, sizeof err);
    TEST_ASSERT_TRUE(cdb_conn_exec(c, dup, strlen(dup), NULL, 0, &err) != CDB_OK);
    /* None of the rejects wrote a row. */
    TEST_ASSERT_EQUAL_INT(0, query_rows(c, "SELECT name FROM Scan(\"people\")", NULL, 0));
    close_c(c);
}

/* ---- Regression: a typed table with a COMPOSITE primary key that includes an
 * INT key column rejected a valid row with -4 CDB_E_MALFORMED when a later,
 * non-key STRING column held a length-prefixed (>= ~5 byte) value. The defect is
 * in cdb_table_insert's key/validate path (shared by the typed-insert handler and
 * the normal row builder), surfaced by the selfdoc ADR spine whose (repo, number)
 * composite key and `date` column are exactly this shape.
 *
 * Before the fix the INSERT returns CDB_E_MALFORMED, so the plain run goes red.
 * Under CDB_FACADE_EXEC_CHAOS the mutation is skipped, so the read-back finds 0
 * rows instead of 1 -> the WILL_FAIL chaos variant passes, proving the typed write
 * is really exercised. ---- */
static void test_composite_pk_long_string_value(void)
{
    cdb_conn *c = open_c();
    cdb_conn_column cols[6];
    cdb_conn_table_def def;
    unsigned pk[2] = {0u, 1u};
    uint64_t store = 0;
    cdb_query_error err;
    const char *ins = "INSERT INTO TABLE \"adr\" (repo, number, title, status, date, doc_entry) "
                      "VALUES (\"selfdoc\", 1, \"t\", \"proposed\", \"2026-12-27\", 0);";
    char got[64];

    memset(cols, 0, sizeof cols);
    cols[0].name = "repo";
    cols[0].name_len = 4;
    cols[0].type = CDB_TYPE_STRING;
    cols[0].not_null = 1;
    cols[1].name = "number";
    cols[1].name_len = 6;
    cols[1].type = CDB_TYPE_INT;
    cols[1].not_null = 1;
    cols[2].name = "title";
    cols[2].name_len = 5;
    cols[2].type = CDB_TYPE_STRING;
    cols[3].name = "status";
    cols[3].name_len = 6;
    cols[3].type = CDB_TYPE_STRING;
    cols[4].name = "date";
    cols[4].name_len = 4;
    cols[4].type = CDB_TYPE_STRING;
    cols[5].name = "doc_entry";
    cols[5].name_len = 9;
    cols[5].type = CDB_TYPE_INT;
    memset(&def, 0, sizeof def);
    def.columns = cols;
    def.ncolumns = 6;
    def.primary_key = pk;
    def.npk = 2;
    memset(&err, 0, sizeof err);

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_conn_create_table(c, "adr", 3, &def, &store));
    /* Pre-fix: this returns CDB_E_MALFORMED (-4). */
    TEST_ASSERT_EQUAL_INT_MESSAGE(CDB_OK, cdb_conn_exec(c, ins, strlen(ins), NULL, 0, &err),
                                  err.message);
    got[0] = '\0';
    TEST_ASSERT_EQUAL_INT(
        1, query_rows(c, "SELECT title FROM Scan(\"adr\") WHERE number == 1", got, sizeof got));
    TEST_ASSERT_EQUAL_STRING("t", got);
    close_c(c);
}

/* Reads column 0 of every row of `sql` as an INT (via cdb_value_read on the
 * borrowed encoded bytes), into out[0..*n). Returns the row count. */
static int query_ints(cdb_conn *c, const char *sql, int64_t *out, int cap, int *n)
{
    cdb_query *q = NULL;
    cdb_query_error err;
    int has = 0;
    int rows = 0;
    memset(&err, 0, sizeof err);
    TEST_ASSERT_EQUAL_INT_MESSAGE(CDB_OK, cdb_conn_query(c, sql, strlen(sql), &q, &err),
                                  err.message);
    for (;;) {
        const void *data = NULL;
        size_t len = 0;
        cdb_value_type kind;
        cdb_value val;
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_query_next(q, &has));
        if (!has) {
            break;
        }
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_query_column(q, 0, &kind, &data, &len));
        TEST_ASSERT_EQUAL_INT(CDB_TYPE_INT, kind);
        /* The whole point of the fix: a computed scalar must present decodable
         * encoded bytes, not a NULL pointer. */
        TEST_ASSERT_NOT_NULL(data);
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_value_read(data, len, CDB_ORDER_LITTLE, &val));
        TEST_ASSERT_EQUAL_INT(CDB_TYPE_INT, val.type);
        if (rows < cap) {
            out[rows] = val.as.i64;
        }
        rows++;
    }
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_query_close(q));
    if (n != NULL) {
        *n = rows;
    }
    return rows;
}

/* ---- Regression: the facade query presents a COMPUTED scalar ($entry_id, an
 * engine-assigned id produced by the evaluator with no stored encoding) as a
 * decodable INT. Before the fix cdb_query_column returned kind=INT with a NULL
 * data pointer (it only presented stored-backed values via start/payload), so a
 * consumer could not read a document body's entry id -- which ADR-0002's
 * spine->body `doc_entry` link depends on (combolite-selfdoc dogfood). ---- */
static void test_query_computed_scalar_entry_id(void)
{
    cdb_conn *c = open_c();
    cdb_query_error err;
    const char *cs = "CREATE STORE \"b\" MODEL document;";
    int64_t ids[4];
    int n = 0;
    int i;
    memset(&err, 0, sizeof err);
    TEST_ASSERT_EQUAL_INT_MESSAGE(CDB_OK, cdb_conn_exec(c, cs, strlen(cs), NULL, 0, &err),
                                  err.message);
    for (i = 0; i < 3; i++) {
        const char *ins = "INSERT INTO \"b\" (\"body\", \"sum\");";
        TEST_ASSERT_EQUAL_INT_MESSAGE(CDB_OK, cdb_conn_exec(c, ins, strlen(ins), NULL, 0, &err),
                                      err.message);
    }
    /* Each document's engine-assigned entry id reads back, distinct and
     * monotonically increasing by one in insert order. */
    TEST_ASSERT_EQUAL_INT(3, query_ints(c, "SELECT Field(\"$entry_id\") FROM Scan(\"b\")", ids,
                                        (int)(sizeof ids / sizeof ids[0]), &n));
    TEST_ASSERT_EQUAL_INT(3, n);
    TEST_ASSERT_EQUAL_INT64(ids[0] + 1, ids[1]);
    TEST_ASSERT_EQUAL_INT64(ids[1] + 1, ids[2]);
    close_c(c);
}

/* ---- document model DDL + DML through the facade ---- */
static void test_exec_document_ddl_dml(void)
{
    cdb_conn *c = open_c();
    cdb_query_error err;
    const char *cs = "CREATE STORE \"docs\" MODEL document;";
    const char *ins = "INSERT INTO \"docs\" (\"{\\\"n\\\":1}\", \"first\");";
    memset(&err, 0, sizeof err);
    TEST_ASSERT_EQUAL_INT_MESSAGE(CDB_OK, cdb_conn_exec(c, cs, strlen(cs), NULL, 0, &err),
                                  err.message);
    TEST_ASSERT_EQUAL_INT_MESSAGE(CDB_OK, cdb_conn_exec(c, ins, strlen(ins), NULL, 0, &err),
                                  err.message);
    close_c(c);
}

/* ---- typed vector-collection create through the facade ---- */
static void test_create_vector(void)
{
    cdb_conn *c = open_c();
    cdb_conn_vec_config cfg;
    uint64_t id = 0;
    memset(&cfg, 0, sizeof cfg);
    cfg.elem = CDB_VEC_F32;
    cfg.dims = 4;
    cfg.measure = CDB_CONN_VEC_COSINE;
    cfg.model = "test-model";
    cfg.model_len = 10;
    cfg.model_version = "v1";
    cfg.model_version_len = 2;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_conn_create_vector(c, "emb", 3, &cfg, &id));
    TEST_ASSERT_TRUE(id != 0);
    close_c(c);
}

/* Builds a BINARY value wrapping an encoded F32 vector -- the vec_insert payload
 * shape (the proc reads it with reg_get_str, then decodes the vector). */
static void build_vec_binary_param(cdb_value *out, uint8_t *bin_buf, size_t bin_cap,
                                   uint8_t *vec_buf, size_t vec_cap, const float *f, uint32_t dims)
{
    cdb_value_writer w;
    size_t vlen, blen;
    cdb_value_writer_init(&w, vec_buf, vec_cap, CDB_ORDER_LITTLE, CDB_DECIMAL_COMPACT);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_value_write_vector(&w, CDB_VEC_F32, dims, f));
    vlen = cdb_value_writer_len(&w);
    cdb_value_writer_init(&w, bin_buf, bin_cap, CDB_ORDER_LITTLE, CDB_DECIMAL_COMPACT);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_value_write_binary(&w, vec_buf, vlen));
    blen = cdb_value_writer_len(&w);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_value_read(bin_buf, blen, CDB_ORDER_LITTLE, out));
    out->start = bin_buf;
    out->encoded_len = blen;
}

/* Builds a raw encoded F32 vector VALUE -- the near-query embedding shape bound to
 * VectorSearch(... near: $0). */
static void build_vec_value_param(cdb_value *out, uint8_t *buf, size_t cap, const float *f,
                                  uint32_t dims)
{
    cdb_value_writer w;
    size_t len;
    cdb_value_writer_init(&w, buf, cap, CDB_ORDER_LITTLE, CDB_DECIMAL_COMPACT);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_value_write_vector(&w, CDB_VEC_F32, dims, f));
    len = cdb_value_writer_len(&w);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_value_read(buf, len, CDB_ORDER_LITTLE, out));
    out->start = buf;
    out->encoded_len = len;
}

/* ---- #199 / ADR-0046: VectorSearch `near:` accepts a BOUND PARAMETER, so a facade
 * consumer can run semantic search with a RUNTIME query embedding (the only lane it
 * has: there is no inline vector-literal grammar, and bound params are never
 * interpolated into text). Insert three vectors through the facade, then bind the
 * query embedding to `near: $0` and assert the nearest hit is the one aligned with
 * the query. A non-vector bound near fails closed.
 *
 * Before the fix the bound-param near reached exec as a param-ref expr and
 * exec_parse_near returned CDB_E_UNSUPPORTED. Under CDB_FACADE_EXEC_CHAOS the
 * vec_insert mutations are skipped, so the search finds 0 rows -> `has` is 0 -> the
 * binary fails -> the WILL_FAIL chaos twin passes, proving the writes are run. ---- */
static void test_facade_vecsearch_near_param(void)
{
    cdb_conn *c = open_c();
    cdb_conn_vec_config cfg;
    uint64_t id = 0;
    cdb_query_error err;
    cdb_query *q = NULL;
    int has = 0;
    int i;
    static const float vs_f[3][4] = {{1.f, 0.f, 0.f, 0.f},
                                     {0.f, 1.f, 0.f, 0.f},
                                     {0.9f, 0.1f, 0.f, 0.f}};
    static const float qv[4] = {0.f, 1.f, 0.f, 0.f}; /* matches vector #2 (entry 2) */
    uint8_t vbuf[128];
    uint8_t bbuf[192];
    cdb_value pv;
    const char *ins = "vec_insert INTO VECTORS (\"emb\", $0);";
    const char *sel = "SELECT Field(\"$entry_id\") FROM VectorSearch(Scan(\"emb\"), "
                      "field: \"$vector\", near: $0, k: 3);";

    memset(&cfg, 0, sizeof cfg);
    cfg.elem = CDB_VEC_F32;
    cfg.dims = 4;
    cfg.measure = CDB_CONN_VEC_COSINE;
    cfg.model = "stub";
    cfg.model_len = 4;
    cfg.model_version = "v1";
    cfg.model_version_len = 2;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_conn_create_vector(c, "emb", 3, &cfg, &id));

    for (i = 0; i < 3; i++) {
        cdb_value p;
        memset(&err, 0, sizeof err);
        build_vec_binary_param(&p, bbuf, sizeof bbuf, vbuf, sizeof vbuf, vs_f[i], 4);
        TEST_ASSERT_EQUAL_INT_MESSAGE(CDB_OK, cdb_conn_exec(c, ins, strlen(ins), &p, 1, &err),
                                      err.message);
    }

    /* The fix: near as a bound vector param. */
    build_vec_value_param(&pv, vbuf, sizeof vbuf, qv, 4);
    memset(&err, 0, sizeof err);
    TEST_ASSERT_EQUAL_INT_MESSAGE(CDB_OK, cdb_conn_query(c, sel, strlen(sel), &q, &err),
                                  err.message);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_query_bind(q, 0, NULL, 0, &pv));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_query_next(q, &has));
    TEST_ASSERT_TRUE(has); /* before the fix: cdb_query_next returned CDB_E_UNSUPPORTED */
    {
        const void *data = NULL;
        size_t len = 0;
        cdb_value_type kind;
        cdb_value val;
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_query_column(q, 0, &kind, &data, &len));
        TEST_ASSERT_NOT_NULL(data);
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_value_read(data, len, CDB_ORDER_LITTLE, &val));
        TEST_ASSERT_EQUAL_INT64(2, val.as.i64); /* nearest to qv is entry 2 */
    }
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_query_close(q));

    /* Fail closed: a non-vector bound near is rejected at exec. */
    {
        cdb_value sp;
        uint8_t sbuf[64];
        cdb_value_writer sw;
        size_t sl;
        cdb_query *q2 = NULL;
        int has2 = 0;
        cdb_value_writer_init(&sw, sbuf, sizeof sbuf, CDB_ORDER_LITTLE, CDB_DECIMAL_COMPACT);
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_value_write_string(&sw, "x", 1));
        sl = cdb_value_writer_len(&sw);
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_value_read(sbuf, sl, CDB_ORDER_LITTLE, &sp));
        sp.start = sbuf;
        sp.encoded_len = sl;
        memset(&err, 0, sizeof err);
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_conn_query(c, sel, strlen(sel), &q2, &err));
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_query_bind(q2, 0, NULL, 0, &sp));
        TEST_ASSERT_TRUE(cdb_query_next(q2, &has2) != CDB_OK); /* non-vector near, fail closed */
        (void)cdb_query_close(q2);
    }
    close_c(c);
}

/* ---- ADR-0044 / #194: the facade defines a link type and RETURNS its engine-
 * assigned id (the gap: CREATE LINK TYPE via exec cannot), the idempotent lookup
 * recovers the same id, and an edge authored with that id lands in $links.
 *
 * Under CDB_FACADE_EXEC_CHAOS the LINK mutation (via exec) is skipped, so the
 * final $links scan finds 0 rows instead of 1 -> the binary fails -> the WILL_FAIL
 * chaos variant passes, proving the edge write is really exercised. ---- */
static void test_create_link_type(void)
{
    cdb_conn *c = open_c();
    uint64_t store = 0;
    uint64_t t = 0;
    uint64_t t2 = 0;
    uint64_t miss = 123; /* must be zeroed on not-found */
    cdb_query_error err;
    char sql[128];
    const char *i1 = "INSERT INTO TABLE \"people\" (id, name) VALUES (1, \"A\");";
    const char *i2 = "INSERT INTO TABLE \"people\" (id, name) VALUES (2, \"B\");";
    memset(&err, 0, sizeof err);
    make_people(c, &store);
    TEST_ASSERT_EQUAL_INT_MESSAGE(CDB_OK, cdb_conn_exec(c, i1, strlen(i1), NULL, 0, &err),
                                  err.message);
    TEST_ASSERT_EQUAL_INT_MESSAGE(CDB_OK, cdb_conn_exec(c, i2, strlen(i2), NULL, 0, &err),
                                  err.message);

    /* Define a link type and recover its engine-assigned id. */
    TEST_ASSERT_EQUAL_INT(CDB_OK,
                          cdb_conn_create_link_type(c, "supersedes", 10, CDB_CONN_LINK_CARD_N_M, 0,
                                                    CDB_CONN_LINK_ON_DELETE_TOMBSTONE, &t));
    TEST_ASSERT_TRUE(t != 0);

    /* Idempotent lookup returns the same id. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_conn_link_type_id(c, "supersedes", 10, &t2));
    TEST_ASSERT_EQUAL_UINT64(t, t2);

    /* A missing type is NOT_FOUND (and zeroes the out-param); a re-create is EXISTS. */
    TEST_ASSERT_EQUAL_INT(CDB_E_NOT_FOUND, cdb_conn_link_type_id(c, "nope", 4, &miss));
    TEST_ASSERT_EQUAL_UINT64(0, miss);
    t2 = 7;
    TEST_ASSERT_EQUAL_INT(CDB_E_EXISTS,
                          cdb_conn_create_link_type(c, "supersedes", 10, CDB_CONN_LINK_CARD_N_M, 0,
                                                    CDB_CONN_LINK_ON_DELETE_TOMBSTONE, &t2));
    TEST_ASSERT_EQUAL_UINT64(0, t2); /* left 0 on error */

    /* Author an edge with the recovered id (people entries 1 and 2); it must
     * appear in the global $links store. */
    snprintf(sql, sizeof sql, "LINK %llu FROM %llu:1 TO %llu:2;", (unsigned long long)t,
             (unsigned long long)store, (unsigned long long)store);
    TEST_ASSERT_EQUAL_INT_MESSAGE(CDB_OK, cdb_conn_exec(c, sql, strlen(sql), NULL, 0, &err),
                                  err.message);
    TEST_ASSERT_EQUAL_INT(1, query_rows(c, "SELECT Field(\"$id\") FROM Scan(\"$links\")", NULL, 0));
    close_c(c);
}

/* ---- #196: a CMBQL `traverse` pipe after a SELECT ... FROM reads the $links
 * graph back through the facade. Before the fix, `SELECT ... FROM Scan(s) |
 * traverse(...)` dropped the trailing pipe (the SELECT production never consumed
 * it), so the query returned the Scan's SEED rows instead of the reached
 * neighbours. Here people entry 1 supersedes entry 2; a forward one-hop traverse
 * from entry 1 must reach entry 2 (id == 2), not return the seed (id == 1).
 *
 * Under CDB_FACADE_EXEC_CHAOS the LINK mutation is skipped, so no edge exists and
 * the traverse reaches nothing (0 rows) -> the binary fails -> the WILL_FAIL chaos
 * variant passes, proving the edge + traversal are really exercised. ---- */
static void test_facade_traverse_readback(void)
{
    cdb_conn *c = open_c();
    uint64_t store = 0;
    uint64_t t = 0;
    cdb_query_error err;
    char sql[160];
    int64_t reached[4];
    int n = 0;
    const char *i1 = "INSERT INTO TABLE \"people\" (id, name) VALUES (1, \"A\");";
    const char *i2 = "INSERT INTO TABLE \"people\" (id, name) VALUES (2, \"B\");";
    memset(&err, 0, sizeof err);
    make_people(c, &store);
    TEST_ASSERT_EQUAL_INT_MESSAGE(CDB_OK, cdb_conn_exec(c, i1, strlen(i1), NULL, 0, &err),
                                  err.message);
    TEST_ASSERT_EQUAL_INT_MESSAGE(CDB_OK, cdb_conn_exec(c, i2, strlen(i2), NULL, 0, &err),
                                  err.message);
    TEST_ASSERT_EQUAL_INT(CDB_OK,
                          cdb_conn_create_link_type(c, "supersedes", 10, CDB_CONN_LINK_CARD_N_M, 0,
                                                    CDB_CONN_LINK_ON_DELETE_TOMBSTONE, &t));
    snprintf(sql, sizeof sql, "LINK %llu FROM %llu:1 TO %llu:2;", (unsigned long long)t,
             (unsigned long long)store, (unsigned long long)store);
    TEST_ASSERT_EQUAL_INT_MESSAGE(CDB_OK, cdb_conn_exec(c, sql, strlen(sql), NULL, 0, &err),
                                  err.message);

    {
        int64_t depth[4];
        int dn = 0;
        /* $entry_id of the reached neighbour: seed entry 1, one fwd hop over
         * supersedes reaches entry 2. */
        query_ints(c,
                   "SELECT Field(\"$entry_id\") FROM Scan(\"people\") WHERE id == 1 "
                   "| traverse(link: \"supersedes\", dir: \"fwd\", min: 1, max: 1)",
                   reached, (int)(sizeof reached / sizeof reached[0]), &n);
        TEST_ASSERT_EQUAL_INT(1, n);
        TEST_ASSERT_EQUAL_INT64(2, reached[0]);
        /* $depth is the shortest hop (1), no longer unpopulated (#196). */
        query_ints(c,
                   "SELECT Field(\"$depth\") FROM Scan(\"people\") WHERE id == 1 "
                   "| traverse(link: \"supersedes\", dir: \"fwd\", min: 1, max: 1)",
                   depth, (int)(sizeof depth / sizeof depth[0]), &dn);
        TEST_ASSERT_EQUAL_INT(1, dn);
        TEST_ASSERT_EQUAL_INT64(1, depth[0]);
    }
    close_c(c);
}

/* ---- fail-closed: the facade link-type fns reject bad args and a NULL/missing
 * type, leaving the out-param 0. ---- */
static void test_create_link_type_failclosed(void)
{
    cdb_conn *c = open_c();
    uint64_t t = 99;
    /* Unknown cardinality / on-delete / enforced are fail-closed INVALID_ARG. */
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG,
                          cdb_conn_create_link_type(c, "x", 1, (cdb_conn_link_cardinality)0, 0,
                                                    CDB_CONN_LINK_ON_DELETE_TOMBSTONE, &t));
    TEST_ASSERT_EQUAL_UINT64(0, t);
    t = 99;
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG,
                          cdb_conn_create_link_type(c, "x", 1, CDB_CONN_LINK_CARD_N_M, 2,
                                                    CDB_CONN_LINK_ON_DELETE_TOMBSTONE, &t));
    TEST_ASSERT_EQUAL_UINT64(0, t);
    t = 99;
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG,
                          cdb_conn_create_link_type(c, NULL, 0, CDB_CONN_LINK_CARD_N_M, 0,
                                                    CDB_CONN_LINK_ON_DELETE_TOMBSTONE, &t));
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_conn_link_type_id(c, "x", 1, NULL));
    close_c(c);
}

/* ---- fail-closed: exec argument / bound / malformed handling ---- */
static void test_exec_failclosed(void)
{
    cdb_conn *c = open_c();
    cdb_query_error err;
    const char *ok = "CREATE STORE \"d\" MODEL document;";
    cdb_value dummy;
    char *big;
    cdb_status s;
    memset(&err, 0, sizeof err);
    memset(&dummy, 0, sizeof dummy);

    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_conn_exec(NULL, ok, strlen(ok), NULL, 0, &err));
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_conn_exec(c, NULL, 5, NULL, 0, &err));
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_conn_exec(c, ok, 0, NULL, 0, &err));

    /* Oversize text is rejected before it is read (DoS bound). */
    big = malloc(70u * 1024u);
    TEST_ASSERT_NOT_NULL(big);
    memset(big, 'x', 70u * 1024u);
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_conn_exec(c, big, 70u * 1024u, NULL, 0, &err));
    free(big);

    /* Parameter bounds: NULL params with a count, and a count over the cap. */
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_conn_exec(c, ok, strlen(ok), NULL, 1, &err));
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_conn_exec(c, ok, strlen(ok), &dummy, 33, &err));

    /* A malformed statement returns a typed error with a diagnostic, never runs. */
    s = cdb_conn_exec(c, "NOT CMBQL ;;", 12, NULL, 0, &err);
    TEST_ASSERT_TRUE(s != CDB_OK);
    TEST_ASSERT_TRUE(err.code != CDB_OK);
    close_c(c);
}

/* ---- every statement length: written whole, or an error and nothing ---- */
static void test_exec_long_statements(void)
{
    static char sql[9000];
    static char text[4200];
    static char back[4200];
    static const size_t extra[] = {255, 256, 500, 505, 511, 512, 513, 1000, 2000};
    cdb_conn *c = open_c();
    cdb_query_error err;
    uint64_t store = 0;
    size_t n, k;
    int rows = 0;

    memset(&err, 0, sizeof err);
    TEST_ASSERT_EQUAL_INT(
        CDB_OK, cdb_conn_exec(c, "CREATE STORE \"d\" MODEL document;", 32, NULL, 0, &err));
    make_people(c, &store);

    /* 1..160 covers every place the compiled body can cross 127 bytes, for one
     * statement and for several in one call; then some longer ones. */
    for (k = 1; k <= 160 + sizeof extra / sizeof extra[0]; k++) {
        n = k <= 160 ? k : extra[k - 161];
        memset(text, 'z', n);
        text[n] = '\0';
        snprintf(sql, sizeof sql, "INSERT INTO \"d\" (\"{}\", \"%s\");", text);
        TEST_ASSERT_EQUAL_INT_MESSAGE(CDB_OK, cdb_conn_exec(c, sql, strlen(sql), NULL, 0, &err),
                                      sql);
        TEST_ASSERT_EQUAL_INT_MESSAGE(
            ++rows, query_rows(c, "SELECT summary FROM Scan(\"d\")", NULL, 0), sql);

        snprintf(sql, sizeof sql,
                 "INSERT INTO \"d\" (\"{}\", \"%s\"); INSERT INTO \"d\" (\"{}\", \"b\"); "
                 "INSERT INTO \"d\" (\"{}\", \"c\");",
                 text);
        TEST_ASSERT_EQUAL_INT_MESSAGE(CDB_OK, cdb_conn_exec(c, sql, strlen(sql), NULL, 0, &err),
                                      sql);
        rows += 3;
        TEST_ASSERT_EQUAL_INT_MESSAGE(
            rows, query_rows(c, "SELECT summary FROM Scan(\"d\")", NULL, 0), sql);

        snprintf(sql, sizeof sql, "INSERT INTO TABLE \"people\" (id, name) VALUES (%u, \"%s\");",
                 (unsigned)k, text);
        TEST_ASSERT_EQUAL_INT_MESSAGE(CDB_OK, cdb_conn_exec(c, sql, strlen(sql), NULL, 0, &err),
                                      sql);
        snprintf(sql, sizeof sql, "SELECT name FROM Scan(\"people\") WHERE id == %u", (unsigned)k);
        back[0] = '\0';
        TEST_ASSERT_EQUAL_INT(1, query_rows(c, sql, back, sizeof back));
        TEST_ASSERT_EQUAL_STRING(text, back);

        /* The document body too, not only its summary. */
        snprintf(sql, sizeof sql, "INSERT INTO \"d\" (\"%s\", \"s\");", text);
        TEST_ASSERT_EQUAL_INT_MESSAGE(CDB_OK, cdb_conn_exec(c, sql, strlen(sql), NULL, 0, &err),
                                      sql);
        rows++;
    }

    /* More than the engine can take is an error, and nothing is written. */
    memset(sql, 'q', sizeof sql);
    {
        int len = snprintf(sql, sizeof sql, "INSERT INTO \"d\" (\"");
        memset(sql + len, 'q', 8900u - (size_t)len);
        memcpy(sql + 8900, "\", \"s\");", 9);
    }
    TEST_ASSERT_TRUE(cdb_conn_exec(c, sql, strlen(sql), NULL, 0, &err) != CDB_OK);
    TEST_ASSERT_EQUAL_INT(rows, query_rows(c, "SELECT summary FROM Scan(\"d\")", NULL, 0));
    close_c(c);
}

/* A summary is optional, but one that can't be stored is an error: it must not
 * leave the row with the summary of the statement before it. */
static void test_exec_bad_optional_literal(void)
{
    static const char *const bad = "INSERT INTO \"d\" (\"{}\", \"first\"); "
                                   "INSERT INTO \"d\" (\"{}\", \"bad\xff\");";
    cdb_conn *c = open_c();
    cdb_query_error err;

    memset(&err, 0, sizeof err);
    TEST_ASSERT_EQUAL_INT(
        CDB_OK, cdb_conn_exec(c, "CREATE STORE \"d\" MODEL document;", 32, NULL, 0, &err));
    TEST_ASSERT_TRUE(cdb_conn_exec(c, bad, strlen(bad), NULL, 0, &err) != CDB_OK);
    TEST_ASSERT_EQUAL_INT(0, query_rows(c, "SELECT summary FROM Scan(\"d\")", NULL, 0));
    close_c(c);
}

/* ---- fail-closed: typed table-create validation ---- */
static void test_create_table_failclosed(void)
{
    cdb_conn *c = open_c();
    cdb_conn_column cols[2];
    cdb_conn_table_def def;
    uint64_t store = 0;
    unsigned badpk = 9;
    memset(cols, 0, sizeof cols);
    cols[0].name = "id";
    cols[0].name_len = 2;
    cols[0].type = CDB_TYPE_INT;
    cols[1].name = "name";
    cols[1].name_len = 4;
    cols[1].type = CDB_TYPE_STRING;
    memset(&def, 0, sizeof def);
    def.columns = cols;
    def.ncolumns = 2;

    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_conn_create_table(NULL, "t", 1, &def, &store));
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_conn_create_table(c, NULL, 1, &def, &store));
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_conn_create_table(c, "t", 1, NULL, &store));
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_conn_create_table(c, "t", 1, &def, NULL));
    {
        cdb_conn_table_def d0 = def;
        d0.ncolumns = 0;
        TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_conn_create_table(c, "t", 1, &d0, &store));
    }
    {
        cdb_conn_table_def dn = def;
        dn.ncolumns = 257u; /* over CDB_FACADE_MAX_COLUMNS */
        TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_conn_create_table(c, "t", 1, &dn, &store));
    }
    {
        cdb_conn_table_def dp = def;
        dp.primary_key = &badpk; /* position 9 >= ncolumns 2 */
        dp.npk = 1;
        TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_conn_create_table(c, "t", 1, &dp, &store));
    }
    {
        cdb_conn_table_def dl = def;
        dl.layout = (cdb_conn_table_layout)99; /* unknown layout */
        TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_conn_create_table(c, "t", 1, &dl, &store));
    }
    TEST_ASSERT_EQUAL_UINT64(0, store); /* nothing created: *store stayed 0 */
    close_c(c);
}

/* ---- fail-closed: typed vector-create validation ---- */
static void test_create_vector_failclosed(void)
{
    cdb_conn *c = open_c();
    cdb_conn_vec_config cfg;
    uint64_t id = 0;
    memset(&cfg, 0, sizeof cfg);
    cfg.elem = CDB_VEC_F32;
    cfg.dims = 4;
    cfg.measure = CDB_CONN_VEC_COSINE;

    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_conn_create_vector(NULL, "v", 1, &cfg, &id));
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_conn_create_vector(c, NULL, 1, &cfg, &id));
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_conn_create_vector(c, "v", 1, NULL, &id));
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_conn_create_vector(c, "v", 1, &cfg, NULL));
    {
        cdb_conn_vec_config z = cfg;
        z.dims = 0;
        TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_conn_create_vector(c, "v", 1, &z, &id));
    }
    {
        cdb_conn_vec_config bigdim = cfg;
        bigdim.dims = 70000u; /* over 65535 */
        TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_conn_create_vector(c, "v", 1, &bigdim, &id));
    }
    {
        cdb_conn_vec_config bm = cfg;
        bm.measure = (cdb_conn_vec_measure)99; /* unknown measure */
        TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_conn_create_vector(c, "v", 1, &bm, &id));
    }
    TEST_ASSERT_EQUAL_UINT64(0, id);
    close_c(c);
}

/* ---- fail-closed: DDL inside a transaction is rejected (commits immediately) ---- */
static void test_create_in_tx_rejected(void)
{
    cdb_conn *c = open_c();
    uint64_t store = 0;
    cdb_status st;
    cdb_conn_column cols[1];
    cdb_conn_table_def def;
    memset(cols, 0, sizeof cols);
    cols[0].name = "x";
    cols[0].name_len = 1;
    cols[0].type = CDB_TYPE_INT;
    memset(&def, 0, sizeof def);
    def.columns = cols;
    def.ncolumns = 1;

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_conn_tx_begin(c, CDB_CONN_DURABILITY_DEFAULT));
    st = cdb_conn_create_table(c, "intx", 4, &def, &store);
    TEST_ASSERT_TRUE_MESSAGE(st != CDB_OK, "create_table inside a transaction must be rejected");
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_conn_tx_abort(c));
    close_c(c);
}

/*
 * db-combolite#202: time-series series authoring through the facade. CMBQL
 * CREATE SERIES cannot express a field schema (it calls cdb_ts_series with
 * def=NULL, which is lookup-only and fails CDB_E_CORRUPT on a fresh store).
 * cdb_conn_create_ts_series supplies the schema, so a series can be created,
 * appended to, and enumerated via Scan. Under CDB_FACADE_EXEC_CHAOS the APPEND
 * mutation is skipped; create + series enumeration still hold.
 */
static void test_create_ts_series(void)
{
    cdb_conn *c = open_c();
    cdb_query_error err;
    cdb_conn_ts_config cfg;
    uint64_t series = 0, series2 = 0, store = 0;
    int64_t ids[4];
    int n = 0;
    char app[160];
    memset(&err, 0, sizeof err);

    /* A usable TS store comes from the typed create, not "CREATE STORE ... MODEL
     * timeseries" (which makes a generic, unusable store -- db-combolite#202). */
    TEST_ASSERT_EQUAL_INT(
        CDB_OK, cdb_conn_create_ts_store(c, "metrics", 7, CDB_CONN_TS_LATE_ACCEPT, 0, &store));
    TEST_ASSERT_TRUE(store > 0);

    memset(&cfg, 0, sizeof cfg);
    cfg.precision = CDB_TS_MILLIS;
    cfg.window = 60000;
    cfg.nfields = 1;
    cfg.fields[0].id = 1;
    cfg.fields[0].type = CDB_TYPE_F64;
    TEST_ASSERT_EQUAL_INT(CDB_OK,
                          cdb_conn_create_ts_series(c, "metrics", 7, "cpu", 3, &cfg, &series));
    TEST_ASSERT_TRUE(series > 0);

    /* Idempotent: creating the same series name returns the same id. */
    TEST_ASSERT_EQUAL_INT(CDB_OK,
                          cdb_conn_create_ts_series(c, "metrics", 7, "cpu", 3, &cfg, &series2));
    TEST_ASSERT_EQUAL_UINT64(series, series2);

    /* Append a point to the created series (now that it has a schema). */
    snprintf(app, sizeof app,
             "APPEND INTO TIMESERIES \"metrics\" SERIES %llu TIME 1000 VALUE 42.5;",
             (unsigned long long)series);
    TEST_ASSERT_EQUAL_INT_MESSAGE(CDB_OK, cdb_conn_exec(c, app, strlen(app), NULL, 0, &err),
                                  err.message);

    /* Scan over the TS store enumerates its series; the created series shows up,
     * its $entry_id equal to the returned series id. */
    TEST_ASSERT_EQUAL_INT(
        1, query_ints(c, "SELECT Field(\"$entry_id\") FROM Scan(\"metrics\")", ids, 4, &n));
    TEST_ASSERT_EQUAL_INT(1, n);
    TEST_ASSERT_EQUAL_INT64((int64_t)series, ids[0]);

    close_c(c);
}

static void test_create_ts_series_failclosed(void)
{
    cdb_conn *c = open_c();
    cdb_query_error err;
    cdb_conn_ts_config cfg;
    uint64_t series = 7, store = 0;
    memset(&err, 0, sizeof err);
    TEST_ASSERT_EQUAL_INT(
        CDB_OK, cdb_conn_create_ts_store(c, "m", 1, CDB_CONN_TS_LATE_ACCEPT, 0, &store));

    /* create_ts_store fail-closed: NULL args, zero len, bad late mode. */
    {
        uint64_t s2 = 5;
        TEST_ASSERT_EQUAL_INT(
            CDB_E_INVALID_ARG,
            cdb_conn_create_ts_store(NULL, "x", 1, CDB_CONN_TS_LATE_ACCEPT, 0, &s2));
        TEST_ASSERT_EQUAL_UINT64(0, s2);
        TEST_ASSERT_EQUAL_INT(
            CDB_E_INVALID_ARG,
            cdb_conn_create_ts_store(c, NULL, 1, CDB_CONN_TS_LATE_ACCEPT, 0, &s2));
        TEST_ASSERT_EQUAL_INT(
            CDB_E_INVALID_ARG, cdb_conn_create_ts_store(c, "x", 0, CDB_CONN_TS_LATE_ACCEPT, 0, &s2));
        TEST_ASSERT_EQUAL_INT(
            CDB_E_INVALID_ARG, cdb_conn_create_ts_store(c, "x", 1, (cdb_conn_ts_late_mode)99, 0, &s2));
        TEST_ASSERT_EQUAL_INT(
            CDB_E_INVALID_ARG, cdb_conn_create_ts_store(c, "x", 1, CDB_CONN_TS_LATE_ACCEPT, 0, NULL));
    }

    memset(&cfg, 0, sizeof cfg);
    cfg.precision = CDB_TS_MILLIS;
    cfg.nfields = 1;
    cfg.fields[0].id = 1;
    cfg.fields[0].type = CDB_TYPE_F64;

    /* NULL / zero-length args: fail-closed, *series left 0. */
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG,
                          cdb_conn_create_ts_series(NULL, "m", 1, "s", 1, &cfg, &series));
    TEST_ASSERT_EQUAL_UINT64(0, series);
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG,
                          cdb_conn_create_ts_series(c, NULL, 1, "s", 1, &cfg, &series));
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG,
                          cdb_conn_create_ts_series(c, "m", 0, "s", 1, &cfg, &series));
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG,
                          cdb_conn_create_ts_series(c, "m", 1, NULL, 1, &cfg, &series));
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG,
                          cdb_conn_create_ts_series(c, "m", 1, "s", 0, &cfg, &series));
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG,
                          cdb_conn_create_ts_series(c, "m", 1, "s", 1, NULL, &series));
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG,
                          cdb_conn_create_ts_series(c, "m", 1, "s", 1, &cfg, NULL));

    /* nfields 0 and over-bound: fail-closed. */
    {
        cdb_conn_ts_config bad = cfg;
        bad.nfields = 0;
        TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG,
                              cdb_conn_create_ts_series(c, "m", 1, "s", 1, &bad, &series));
        bad.nfields = (uint16_t)(CDB_CONN_TS_MAX_FIELDS + 1u);
        TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG,
                              cdb_conn_create_ts_series(c, "m", 1, "s", 1, &bad, &series));
    }

    /* Precision out of range: fail-closed. */
    {
        cdb_conn_ts_config bad = cfg;
        bad.precision = (uint8_t)(CDB_TS_NANOS + 1u);
        TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG,
                              cdb_conn_create_ts_series(c, "m", 1, "s", 1, &bad, &series));
    }

    /* Nonexistent store: fail-closed NOT_FOUND, *series left 0. */
    series = 9;
    TEST_ASSERT_EQUAL_INT(CDB_E_NOT_FOUND,
                          cdb_conn_create_ts_series(c, "nope", 4, "s", 1, &cfg, &series));
    TEST_ASSERT_EQUAL_UINT64(0, series);

    close_c(c);
}

/*
 * db-combolite#206: the TimeSeries leaf points source. After authoring a series
 * and appending points (#205), a facade-only consumer reads the points back —
 * raw ($timestamp), bounded by from/to, and aggregated in-engine for cadence
 * (count of points in a time bucket). Under CDB_FACADE_EXEC_CHAOS the APPENDs are
 * skipped, so the read-backs find fewer rows (the gate goes red).
 */
static void test_facade_timeseries_points(void)
{
    cdb_conn *c = open_c();
    cdb_query_error err;
    cdb_conn_ts_config cfg;
    uint64_t series = 0, store = 0;
    int64_t ids[8];
    int n = 0, i;
    const int64_t times[5] = {10, 100, 150, 5000, 5100};
    char app[160];
    char q[256];
    memset(&err, 0, sizeof err);

    TEST_ASSERT_EQUAL_INT(
        CDB_OK, cdb_conn_create_ts_store(c, "metrics", 7, CDB_CONN_TS_LATE_ACCEPT, 0, &store));
    memset(&cfg, 0, sizeof cfg);
    cfg.precision = CDB_TS_MILLIS;
    cfg.nfields = 1;
    cfg.fields[0].id = 1;
    cfg.fields[0].type = CDB_TYPE_F64;
    TEST_ASSERT_EQUAL_INT(CDB_OK,
                          cdb_conn_create_ts_series(c, "metrics", 7, "events", 6, &cfg, &series));

    for (i = 0; i < 5; i++) {
        snprintf(app, sizeof app,
                 "APPEND INTO TIMESERIES \"metrics\" SERIES %llu TIME %lld VALUE 1.0;",
                 (unsigned long long)series, (long long)times[i]);
        TEST_ASSERT_EQUAL_INT_MESSAGE(CDB_OK, cdb_conn_exec(c, app, strlen(app), NULL, 0, &err),
                                      err.message);
    }

    /* Raw points: all five, oldest first, $timestamp == the appended times. */
    snprintf(q, sizeof q,
             "SELECT Field(\"$timestamp\") FROM TimeSeries(store: \"metrics\", series: %llu)",
             (unsigned long long)series);
    TEST_ASSERT_EQUAL_INT(5, query_ints(c, q, ids, 8, &n));
    TEST_ASSERT_EQUAL_INT(5, n);
    for (i = 0; i < 5; i++) {
        TEST_ASSERT_EQUAL_INT64(times[i], ids[i]);
    }

    /* Bounded by from/to [0,1000): the first three points only. */
    snprintf(q, sizeof q,
             "SELECT Field(\"$timestamp\") FROM TimeSeries(store: \"metrics\", series: %llu, "
             "from: 0, to: 1000)",
             (unsigned long long)series);
    TEST_ASSERT_EQUAL_INT(3, query_ints(c, q, ids, 8, &n));

    /* Cadence in-engine: COUNT of points in a bucket (count-in-range). */
    snprintf(q, sizeof q,
             "SELECT n FROM TimeSeries(store: \"metrics\", series: %llu, from: 0, to: 1000) | "
             "aggregate(n: count(*))",
             (unsigned long long)series);
    TEST_ASSERT_EQUAL_INT(1, query_ints(c, q, ids, 8, &n));
    TEST_ASSERT_EQUAL_INT64(3, ids[0]);
    snprintf(q, sizeof q,
             "SELECT n FROM TimeSeries(store: \"metrics\", series: %llu, from: 5000, to: 6000) | "
             "aggregate(n: count(*))",
             (unsigned long long)series);
    TEST_ASSERT_EQUAL_INT(1, query_ints(c, q, ids, 8, &n));
    TEST_ASSERT_EQUAL_INT64(2, ids[0]);

    close_c(c);
}

static void test_facade_timeseries_failclosed(void)
{
    cdb_conn *c = open_c();
    cdb_query_error err;
    cdb_query *qh = NULL;
    uint64_t store = 0;
    memset(&err, 0, sizeof err);
    TEST_ASSERT_EQUAL_INT(
        CDB_OK, cdb_conn_create_ts_store(c, "m", 1, CDB_CONN_TS_LATE_ACCEPT, 0, &store));

    /* Unknown store: fail-closed (NOT_FOUND) at open, surfaced by the first next. */
    TEST_ASSERT_EQUAL_INT(CDB_OK,
                          cdb_conn_query(c, "SELECT Field(\"$timestamp\") FROM TimeSeries(store: "
                                            "\"nope\", series: 1)",
                                         strlen("SELECT Field(\"$timestamp\") FROM TimeSeries(store: "
                                                "\"nope\", series: 1)"),
                                         &qh, &err));
    {
        int has = 0;
        TEST_ASSERT_EQUAL_INT(CDB_E_NOT_FOUND, cdb_query_next(qh, &has));
    }
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_query_close(qh));
    qh = NULL;

    /* Missing required args and a bad range are compile errors (fail-closed). */
    TEST_ASSERT_NOT_EQUAL(CDB_OK,
                          cdb_conn_query(c, "SELECT Field(\"$timestamp\") FROM TimeSeries(store: "
                                            "\"m\")",
                                         strlen("SELECT Field(\"$timestamp\") FROM TimeSeries(store: "
                                                "\"m\")"),
                                         &qh, &err));
    TEST_ASSERT_NOT_EQUAL(CDB_OK,
                          cdb_conn_query(c, "SELECT Field(\"$timestamp\") FROM TimeSeries(store: "
                                            "\"m\", series: 1, from: 100, to: 10)",
                                         strlen("SELECT Field(\"$timestamp\") FROM TimeSeries(store: "
                                                "\"m\", series: 1, from: 100, to: 10)"),
                                         &qh, &err));

    close_c(c);
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_exec_write_read_roundtrip);
    RUN_TEST(test_create_table_queryable);
    RUN_TEST(test_typed_insert_cols);
    RUN_TEST(test_typed_insert_failclosed);
    RUN_TEST(test_composite_pk_long_string_value);
    RUN_TEST(test_query_computed_scalar_entry_id);
    RUN_TEST(test_exec_document_ddl_dml);
    RUN_TEST(test_create_vector);
    RUN_TEST(test_facade_vecsearch_near_param);
    RUN_TEST(test_create_link_type);
    RUN_TEST(test_create_link_type_failclosed);
    RUN_TEST(test_facade_traverse_readback);
    RUN_TEST(test_exec_failclosed);
    RUN_TEST(test_exec_long_statements);
    RUN_TEST(test_exec_bad_optional_literal);
    RUN_TEST(test_create_table_failclosed);
    RUN_TEST(test_create_vector_failclosed);
    RUN_TEST(test_create_ts_series);
    RUN_TEST(test_create_ts_series_failclosed);
    RUN_TEST(test_facade_timeseries_points);
    RUN_TEST(test_facade_timeseries_failclosed);
    RUN_TEST(test_create_in_tx_rejected);
    return UNITY_END();
}
