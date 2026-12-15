/* ADR-0019 F2: the ABI-stability inventory gate, driven as a ctest.
 *
 * Exercises tools/check_abi_inventory.sh HERMETICALLY in a temp copy of the
 * public headers + committed inventory/baseline (CDB_ABI_ROOT override), so the
 * gate's red->green behaviour is proven without touching the real tree:
 *   - the committed inventory matches a fresh regenerate (freshness, AC1);
 *   - the gate is wired into scripts/check.sh and is executable (AC2);
 *   - the gate goes RED on an unversioned breaking change and GREEN on the
 *     current surface / an additive change carried by a MINOR bump (AC3);
 *   - no new public symbol vs the frozen baseline (AC8).
 *
 * The gate runs are via system() with FIXED, trusted command templates and a
 * mkdtemp-controlled path (no user input); CDB_FACADE_SRCDIR (the repo root) is
 * injected by CMake, as in test_facade_opaque.c. */
#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>

#include "unity.h"

#ifndef CDB_FACADE_SRCDIR
#define CDB_FACADE_SRCDIR "."
#endif
#ifndef CDB_TEST_TMPDIR
#define CDB_TEST_TMPDIR "."
#endif

static char g_tmp[256]; /* current test's temp ABI root */

void setUp(void)
{
    g_tmp[0] = '\0';
}

void tearDown(void)
{
    if (g_tmp[0] != '\0') {
        char cmd[512];
        snprintf(cmd, sizeof cmd, "rm -rf '%s'", g_tmp);
        (void)system(cmd); /* fixed template, mkdtemp path - no user input */ /* NOLINT */
        g_tmp[0] = '\0';
    }
}

/* Runs a shell command from a fixed template; returns its exit status (or -1). */
static int sh(const char *cmd)
{
    int rc = system(cmd); /* trusted, build-fixed templates only */ /* NOLINT */
    if (rc == -1) {
        return -1;
    }
    return WEXITSTATUS(rc);
}

/* Builds a hermetic temp ABI root: the 3 public headers + committed inventory +
 * frozen baseline, copied out of the repo. Sets g_tmp. */
static void make_temp_root(void)
{
    char tmpl[256];
    char cmd[4096];
    char *made;

    snprintf(tmpl, sizeof tmpl, "%s/abi_gate_XXXXXX", CDB_TEST_TMPDIR);
    made = mkdtemp(tmpl);
    TEST_ASSERT_NOT_NULL_MESSAGE(made, "mkdtemp failed");
    snprintf(g_tmp, sizeof g_tmp, "%s", made);

    snprintf(cmd, sizeof cmd,
             "set -e; mkdir -p '%s/include/combolite' '%s/docs/abi'; "
             "cp '%s/include/combolite/cdb_db.h' '%s/include/combolite/cdb_common.h' "
             "'%s/include/combolite/cdb_value.h' '%s/include/combolite/'; "
             "cp '%s/docs/abi/abi_inventory.txt' '%s/docs/abi/abi_baseline.txt' '%s/docs/abi/'",
             g_tmp, g_tmp, CDB_FACADE_SRCDIR, CDB_FACADE_SRCDIR, CDB_FACADE_SRCDIR, g_tmp,
             CDB_FACADE_SRCDIR, CDB_FACADE_SRCDIR, g_tmp);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, sh(cmd), "temp-root setup failed");
}

/* Runs the gate against the temp root with the given args; returns exit status. */
static int run_gate(const char *args)
{
    char cmd[768];
    snprintf(cmd, sizeof cmd,
             "CDB_ABI_ROOT='%s' bash '%s/tools/check_abi_inventory.sh' %s "
             ">/dev/null 2>&1",
             g_tmp, CDB_FACADE_SRCDIR, args);
    return sh(cmd);
}

/* Applies a sed edit to a header inside the temp root. */
static int edit_header(const char *header, const char *sed_expr)
{
    char cmd[768];
    snprintf(cmd, sizeof cmd, "sed -i '%s' '%s/include/combolite/%s'", sed_expr, g_tmp, header);
    return sh(cmd);
}

static char *slurp(const char *rel)
{
    char path[512];
    FILE *f;
    long n;
    char *buf;
    size_t got;

    snprintf(path, sizeof path, "%s/%s", CDB_FACADE_SRCDIR, rel);
    f = fopen(path, "rb"); /* trusted in-repo path, test-only */ /* NOLINT */
    TEST_ASSERT_NOT_NULL_MESSAGE(f, path);
    TEST_ASSERT_EQUAL_INT(0, fseek(f, 0, SEEK_END));
    n = ftell(f);
    TEST_ASSERT_TRUE(n > 0);
    TEST_ASSERT_EQUAL_INT(0, fseek(f, 0, SEEK_SET));
    buf = malloc((size_t)n + 1u);
    TEST_ASSERT_NOT_NULL(buf);
    got = fread(buf, 1, (size_t)n, f);
    TEST_ASSERT_EQUAL_UINT((unsigned)n, (unsigned)got);
    buf[n] = '\0';
    fclose(f);
    return buf;
}

/* AC1: the committed inventory reproduces byte-identically from the headers, and
 * the gate passes GREEN on the unmodified surface. */
static void test_committed_inventory_matches_regenerated(void)
{
    char cmd[768];
    make_temp_root();

    /* Default run (freshness + compatibility) is GREEN on the pristine copy. */
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, run_gate(""), "gate not green on current surface");

    /* Regenerate in the temp copy leaves it byte-identical to the repo's
     * committed inventory (freshness: the generator is deterministic). */
    TEST_ASSERT_EQUAL_INT(0, run_gate("--regenerate"));
    snprintf(cmd, sizeof cmd,
             "diff -q '%s/docs/abi/abi_inventory.txt' '%s/docs/abi/abi_inventory.txt' "
             ">/dev/null 2>&1",
             CDB_FACADE_SRCDIR, g_tmp);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, sh(cmd), "regenerated inventory drifted from committed");
}

/* AC2: scripts/check.sh invokes the inventory gate (wired, not skipped), and the
 * gate script exists and is executable. */
static void test_gate_wired_into_check_sh(void)
{
    char *check = slurp("scripts/check.sh");
    char cmd[512];

    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(check, "check_abi_inventory.sh"),
                                 "scripts/check.sh does not invoke the ABI inventory gate");
    free(check);

    snprintf(cmd, sizeof cmd, "test -x '%s/tools/check_abi_inventory.sh'", CDB_FACADE_SRCDIR);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, sh(cmd), "gate script is not executable");
}

/* AC3: red->green. A seeded unversioned breaking change goes RED (both the
 * freshness path when not regenerated, and the compatibility path when
 * regenerated without a bump); the current surface and an additive change
 * carried by a MINOR bump go GREEN. */
static void test_gate_red_on_unversioned_break(void)
{
    make_temp_root();

    /* GREEN baseline. */
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, run_gate(""), "pristine surface should be GREEN");

    /* Breaking edit (rename an exported function), NOT regenerated: freshness
     * RED - the committed inventory no longer matches the headers. */
    TEST_ASSERT_EQUAL_INT(0, edit_header("cdb_db.h", "s/cdb_conn_tx_abort/cdb_conn_tx_rollback/g"));
    TEST_ASSERT_NOT_EQUAL_MESSAGE(0, run_gate(""), "freshness gate failed to catch a stale header");

    /* Now regenerate (freshness passes) but DON'T bump the major: compatibility
     * RED - a removed/renamed symbol without a MAJOR bump. */
    TEST_ASSERT_EQUAL_INT(0, run_gate("--regenerate"));
    TEST_ASSERT_NOT_EQUAL_MESSAGE(
        0, run_gate(""), "compatibility gate failed to catch an unversioned breaking change");
    tearDown(); /* reclaim this temp root before the next */

    /* Additive + MINOR bump => GREEN. Add a new exported function and bump MINOR. */
    make_temp_root();
    TEST_ASSERT_EQUAL_INT(
        0,
        edit_header("cdb_db.h", "s/#define CDB_ABI_VERSION_MINOR 2/#define CDB_ABI_VERSION_MINOR "
                                "3/"));
    TEST_ASSERT_EQUAL_INT(0, edit_header("cdb_db.h",
                                         "s|^cdb_status cdb_conn_close(cdb_conn \\*c);|cdb_status "
                                         "cdb_conn_close(cdb_conn *c);\\ncdb_status "
                                         "cdb_conn_flush(cdb_conn *c);|"));
    TEST_ASSERT_EQUAL_INT(0, run_gate("--regenerate"));
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, run_gate(""),
                                  "additive change with a MINOR bump should be GREEN");

    /* Same additive change WITHOUT the bump => RED. */
    TEST_ASSERT_EQUAL_INT(
        0,
        edit_header("cdb_db.h", "s/#define CDB_ABI_VERSION_MINOR 3/#define CDB_ABI_VERSION_MINOR "
                                "2/"));
    TEST_ASSERT_EQUAL_INT(0, run_gate("--regenerate"));
    TEST_ASSERT_NOT_EQUAL_MESSAGE(0, run_gate(""),
                                  "additive change without a MINOR bump should be RED");
}

/* AC8: no new public symbol vs the frozen baseline - the committed inventory's
 * surface is identical to the baseline (the gate reports exactly that). */
static void test_no_new_public_symbols(void)
{
    char cmd[768];
    make_temp_root();

    snprintf(cmd, sizeof cmd,
             "CDB_ABI_ROOT='%s' bash '%s/tools/check_abi_inventory.sh' 2>/dev/null "
             "| grep -q 'surface identical to baseline'",
             g_tmp, CDB_FACADE_SRCDIR);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, sh(cmd),
                                  "committed surface is not identical to the frozen baseline "
                                  "(a public symbol was added/removed without updating baseline)");
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_committed_inventory_matches_regenerated);
    RUN_TEST(test_gate_wired_into_check_sh);
    RUN_TEST(test_gate_red_on_unversioned_break);
    RUN_TEST(test_no_new_public_symbols);
    return UNITY_END();
}
