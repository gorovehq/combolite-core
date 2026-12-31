/* db-combolite#203 F2: enclave authoring + fail-closed reads through the facade.
 *
 * Exercises, over ONLY the public header, the three gaps #203 named:
 *   - key provisioning: cdb_conn_config.master_key_uri resolves the master key at
 *     open (built-in env:// provider);
 *   - enclave authoring + id capture: cdb_conn_create_enclave returns the new id,
 *     cdb_conn_create_enclave_store places a DOCUMENT store inside it;
 *   - open: cdb_conn_open_enclave reopens the enclave on a later connection.
 *
 * Red->green security property: a document written into an enclave store is
 * encrypted at rest, so on a fresh connection a SELECT over that store WITHOUT the
 * enclave open fails closed (CDB_E_SECURITY), and only after cdb_conn_open_enclave
 * does the body read back. Plus fail-closed guards: no master key, enclave not
 * open, and null/zero args are each rejected with a typed status.
 *
 * Run twice by ctest: plain (must pass) and with CDB_FACADE_EXEC_CHAOS=1 (the lever
 * lets the INSERT compile but skips the mutation, so the enclave-open read finds 0
 * rows instead of 1 -> this binary fails -> the WILL_FAIL chaos variant passes,
 * proving the authored write is really exercised). ASan+UBSan clean. */
#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "unity.h"

#include "combolite/cdb_db.h"
#include "combolite/cdb_env.h"

#ifndef CDB_TEST_TMPDIR
#define CDB_TEST_TMPDIR "."
#endif

/* 32-byte keys as 64 hex chars (the env:// provider decodes hex). */
#define MK_HEX "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"
#define ENC_HEX "11223344556677889900aabbccddeeff11223344556677889900aabbccddeeff"

static cdb_hostenv he;
static cdb_env env;
static char dir[192];
static char base[220];

void setUp(void)
{
    cdb_hostenv_init(&he, &env);
    snprintf(dir, sizeof dir, "%s/facade_enc_%ld", CDB_TEST_TMPDIR, (long)getpid());
    TEST_ASSERT_EQUAL_INT(CDB_OK, env.ops->mkdir(env.ctx, dir));
    snprintf(base, sizeof base, "%s/db", dir);
    setenv("CDB_FENC_MK", MK_HEX, 1);
    setenv("CDB_FENC_KEY", ENC_HEX, 1);
}

void tearDown(void)
{
    char path[240];
    snprintf(path, sizeof path, "%s.cdbarch", base);
    (void)env.ops->remove(env.ctx, path);
    (void)env.ops->rmdir(env.ctx, dir);
}

static cdb_conn *open_conn(int create, const char *mk_uri)
{
    cdb_conn *c = NULL;
    cdb_conn_config cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.create = (unsigned)create;
    cfg.master_key_uri = mk_uri;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_conn_open(&c, &env, base, &cfg));
    TEST_ASSERT_NOT_NULL(c);
    return c;
}

/* Rows a SELECT yields, or -1 with *last set to the fail-closed status. */
static int count_rows(cdb_conn *c, const char *sql, cdb_status *last)
{
    cdb_query *q = NULL;
    cdb_query_error err;
    cdb_status st;
    int n = 0, has = 0;
    memset(&err, 0, sizeof err);
    if (last != NULL) {
        *last = CDB_OK;
    }
    st = cdb_conn_query(c, sql, strlen(sql), &q, &err);
    if (st != CDB_OK) {
        if (last != NULL) {
            *last = st;
        }
        return -1;
    }
    for (;;) {
        st = cdb_query_next(q, &has);
        if (st != CDB_OK) {
            if (last != NULL) {
                *last = st;
            }
            (void)cdb_query_close(q);
            return -1;
        }
        if (!has) {
            break;
        }
        n++;
    }
    (void)cdb_query_close(q);
    return n;
}

/* Red->green: author a document in an enclave store, then prove it is encrypted at
 * rest -- a fresh connection reads it only after opening the enclave. */
static void test_facade_enclave_roundtrip(void)
{
    const char *ins = "INSERT INTO \"secrets\" (\"{\\\"name\\\":\\\"classified\\\"}\", \"s\");";
    const char *sel = "SELECT name FROM Scan(\"secrets\")";
    cdb_query_error err;
    cdb_conn *c;
    uint64_t enc = 0u, store = 0u;
    cdb_status last = CDB_OK;
    int rows;
    memset(&err, 0, sizeof err);

    /* Author: create + open the enclave, place a document store, insert a body. */
    c = open_conn(1, "env://CDB_FENC_MK");
    TEST_ASSERT_EQUAL_INT(
        CDB_OK, cdb_conn_create_enclave(c, "env://CDB_FENC_KEY", strlen("env://CDB_FENC_KEY"), 0u,
                                        0u, &enc));
    TEST_ASSERT_NOT_EQUAL(0u, enc);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_conn_create_enclave_store(c, "secrets", 7, enc, &store));
    TEST_ASSERT_NOT_EQUAL(0u, store);
    TEST_ASSERT_EQUAL_INT_MESSAGE(CDB_OK, cdb_conn_exec(c, ins, strlen(ins), NULL, 0, &err),
                                  err.message);
    /* The enclave is open (create opened it): the body reads back now. */
    TEST_ASSERT_EQUAL_INT(1, count_rows(c, sel, &last));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_conn_close(c));

    /* Fresh connection, master key present but enclave NOT opened: fail closed. */
    c = open_conn(0, "env://CDB_FENC_MK");
    rows = count_rows(c, sel, &last);
    TEST_ASSERT_EQUAL_INT(-1, rows);
    TEST_ASSERT_EQUAL_INT(CDB_E_SECURITY, last);

    /* Open the enclave: the document decrypts and reads back. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_conn_open_enclave(c, enc));
    TEST_ASSERT_EQUAL_INT(1, count_rows(c, sel, &last));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_conn_close(c));
}

/* Fail-closed: no master key provisioned -> enclave authoring is refused. */
static void test_facade_enclave_no_key_failclosed(void)
{
    cdb_conn *c = open_conn(1, NULL);
    uint64_t enc = 0u;
    TEST_ASSERT_EQUAL_INT(
        CDB_E_SECURITY, cdb_conn_create_enclave(c, "env://CDB_FENC_KEY",
                                                strlen("env://CDB_FENC_KEY"), 0u, 0u, &enc));
    TEST_ASSERT_EQUAL_UINT64(0u, enc);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_conn_close(c));
}

/* Fail-closed: a store cannot be placed in an enclave that is not open, and the
 * argument guards reject null/zero inputs. */
static void test_facade_enclave_guards(void)
{
    cdb_conn *c = open_conn(1, "env://CDB_FENC_MK");
    uint64_t enc = 0u, store = 0u;

    /* An enclave id that is not open (never created) -> CDB_E_SECURITY. */
    TEST_ASSERT_EQUAL_INT(CDB_E_SECURITY,
                          cdb_conn_create_enclave_store(c, "nope", 4, 0x424242u, &store));
    TEST_ASSERT_EQUAL_UINT64(0u, store);

    /* Null / zero argument guards (fail-closed, typed). */
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG,
                          cdb_conn_create_enclave(NULL, "x", 1, 0u, 0u, &enc));
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_conn_create_enclave(c, NULL, 1, 0u, 0u, &enc));
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG,
                          cdb_conn_create_enclave(c, "env://CDB_FENC_KEY", 0u, 0u, 0u, &enc));
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_conn_create_enclave(c, "x", 1, 0u, 0u, NULL));
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_conn_open_enclave(NULL, 1u));
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_conn_create_enclave_store(c, NULL, 4, 1u, &store));
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_conn_create_enclave_store(c, "x", 0u, 1u, &store));
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_conn_create_enclave_store(c, "x", 1, 1u, NULL));

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_conn_close(c));
}

/* Fail-closed: the facade resolves keys only through env:// (ADR-0049). A file://
 * (dev) or any other scheme is rejected -- at open for the master key, and at
 * create for an enclave key_ref -- rather than accepted with a warning. */
static void test_facade_enclave_scheme_allowlist(void)
{
    cdb_conn *c = NULL;
    cdb_conn_config cfg;
    uint64_t enc = 0u;

    /* file:// master key: rejected before the database is opened, no handle escapes. */
    memset(&cfg, 0, sizeof cfg);
    cfg.create = 1;
    cfg.master_key_uri = "file:///tmp/does-not-matter";
    TEST_ASSERT_EQUAL_INT(CDB_E_SECURITY, cdb_conn_open(&c, &env, base, &cfg));
    TEST_ASSERT_NULL(c);

    /* Any non-env scheme is likewise refused. */
    cfg.master_key_uri = "vault://secret/k";
    TEST_ASSERT_EQUAL_INT(CDB_E_SECURITY, cdb_conn_open(&c, &env, base, &cfg));
    TEST_ASSERT_NULL(c);

    /* env:// master opens; a file:// enclave key_ref is then rejected fail-closed. */
    c = open_conn(1, "env://CDB_FENC_MK");
    TEST_ASSERT_EQUAL_INT(CDB_E_SECURITY,
                          cdb_conn_create_enclave(c, "file:///tmp/k", strlen("file:///tmp/k"), 0u,
                                                  0u, &enc));
    TEST_ASSERT_EQUAL_UINT64(0u, enc);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_conn_close(c));
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_facade_enclave_roundtrip);
    RUN_TEST(test_facade_enclave_no_key_failclosed);
    RUN_TEST(test_facade_enclave_guards);
    RUN_TEST(test_facade_enclave_scheme_allowlist);
    return UNITY_END();
}
