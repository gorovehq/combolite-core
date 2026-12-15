/* ADR-0019 F2: ABI version + public-struct layout lock (ctest).
 *
 * The public ABI is a pinnable contract. This test is the deterministic C half
 * of the F2 stability gate (the shell gate tools/check_abi_inventory.sh is the
 * portable textual half):
 *   - macro <-> runtime consistency: the compile-time CDB_ABI_VERSION_* macros
 *     this TU was built against must agree with the LINKED cdb_abi_version();
 *   - the combined CDB_ABI_VERSION integer equals its derived parts;
 *   - the current version is LOCKED to 0.2.0, so any bump is deliberate and
 *     forces this test + the baseline to be updated together;
 *   - the two caller-visible, by-value public structs (cdb_conn_config,
 *     cdb_query_error) have their binary layout LOCKED - field order via
 *     offsetof monotonicity (always), plus exact sizes/offsets on the LP64 ABI
 *     - so a reorder, inserted field, or resize cannot slip past unversioned.
 * Public-header-only: this TU needs no src/ internals (additive-only, opaque). */
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "unity.h"

#include "combolite/cdb_db.h"

void setUp(void)
{
}
void tearDown(void)
{
}

/* AC4: the parsed MAJOR.MINOR.PATCH string equals the linked runtime version,
 * and the combined integer equals MAJOR*10000 + MINOR*100 + PATCH. */
static void test_macro_runtime_consistency(void)
{
    char expect[32];
    const char *v = cdb_abi_version();

    TEST_ASSERT_NOT_NULL(v);
    TEST_ASSERT_TRUE(strlen(v) > 0u);

    snprintf(expect, sizeof expect, "%d.%d.%d", CDB_ABI_VERSION_MAJOR, CDB_ABI_VERSION_MINOR,
             CDB_ABI_VERSION_PATCH);
    TEST_ASSERT_EQUAL_STRING(expect, v);

    TEST_ASSERT_EQUAL_INT((CDB_ABI_VERSION_MAJOR * 10000) + (CDB_ABI_VERSION_MINOR * 100)
                              + CDB_ABI_VERSION_PATCH,
                          CDB_ABI_VERSION);
}

/* AC5: the version is LOCKED to 0.2.0. F1 (ADR-0018) bumped MINOR 1 -> 2 for the
 * additive query surface; F2 adds NO public symbol, so the version is unchanged.
 * Additive-only-within-major semantics: a new symbol/enum value needs only a
 * MINOR bump; any removed/renamed symbol, changed signature, reordered/resized
 * public struct, or renumbered enum needs a MAJOR bump. Changing the version
 * without updating this lock (and the committed ABI baseline) fails the build. */
static void test_version_locked_0_2_0(void)
{
    TEST_ASSERT_EQUAL_INT(0, CDB_ABI_VERSION_MAJOR);
    TEST_ASSERT_EQUAL_INT(2, CDB_ABI_VERSION_MINOR);
    TEST_ASSERT_EQUAL_INT(0, CDB_ABI_VERSION_PATCH);
    TEST_ASSERT_EQUAL_INT(200, CDB_ABI_VERSION);
}

/* AC5 (layout half): cdb_conn_config is caller-allocated by value, so its field
 * ORDER and SIZE are part of the pinned contract. Lock both. */
static void test_conn_config_layout_locked(void)
{
    /* Field order (always, every ABI): strictly increasing offsets. */
    TEST_ASSERT_EQUAL_size_t(0u, offsetof(cdb_conn_config, create));
    TEST_ASSERT_TRUE(offsetof(cdb_conn_config, page_log2) > offsetof(cdb_conn_config, create));
    TEST_ASSERT_TRUE(offsetof(cdb_conn_config, durability) > offsetof(cdb_conn_config, page_log2));
    TEST_ASSERT_TRUE(offsetof(cdb_conn_config, max_open_stores)
                     > offsetof(cdb_conn_config, durability));
    TEST_ASSERT_TRUE(offsetof(cdb_conn_config, max_record_bytes)
                     > offsetof(cdb_conn_config, max_open_stores));
    /* The last field fits wholly inside the struct (no truncation). */
    TEST_ASSERT_TRUE(sizeof(cdb_conn_config)
                     >= offsetof(cdb_conn_config, max_record_bytes) + sizeof(size_t));

    /* Exact layout on the LP64 ABI the gate is pinned against (the dev/CI
     * target). Guarded so an exotic ABI still runs the order asserts above. */
    if (sizeof(void *) == 8u && sizeof(size_t) == 8u && sizeof(cdb_conn_durability) == 4u) {
        TEST_ASSERT_EQUAL_size_t(24u, sizeof(cdb_conn_config));
        TEST_ASSERT_EQUAL_size_t(0u, offsetof(cdb_conn_config, create));
        TEST_ASSERT_EQUAL_size_t(4u, offsetof(cdb_conn_config, page_log2));
        TEST_ASSERT_EQUAL_size_t(8u, offsetof(cdb_conn_config, durability));
        TEST_ASSERT_EQUAL_size_t(12u, offsetof(cdb_conn_config, max_open_stores));
        TEST_ASSERT_EQUAL_size_t(16u, offsetof(cdb_conn_config, max_record_bytes));
    }
}

/* AC5 (layout half): cdb_query_error is caller-allocated by value and carries a
 * fixed-capacity inline message buffer; its layout is part of the contract. */
static void test_query_error_layout_locked(void)
{
    cdb_query_error e;

    /* The message capacity macro and the inline array size agree. */
    TEST_ASSERT_EQUAL_size_t((size_t)CDB_QUERY_ERR_MSG_CAP, sizeof e.message);
    TEST_ASSERT_EQUAL_size_t(128u, (size_t)CDB_QUERY_ERR_MSG_CAP);

    /* Field order (always): code, line, column, then the trailing message. */
    TEST_ASSERT_EQUAL_size_t(0u, offsetof(cdb_query_error, code));
    TEST_ASSERT_TRUE(offsetof(cdb_query_error, line) > offsetof(cdb_query_error, code));
    TEST_ASSERT_TRUE(offsetof(cdb_query_error, column) > offsetof(cdb_query_error, line));
    TEST_ASSERT_TRUE(offsetof(cdb_query_error, message) > offsetof(cdb_query_error, column));
    TEST_ASSERT_TRUE(sizeof(cdb_query_error)
                     >= offsetof(cdb_query_error, message) + CDB_QUERY_ERR_MSG_CAP);

    /* Exact layout on the LP64 ABI the gate is pinned against. */
    if (sizeof(cdb_status) == 4u && sizeof(void *) == 8u) {
        TEST_ASSERT_EQUAL_size_t(140u, sizeof(cdb_query_error));
        TEST_ASSERT_EQUAL_size_t(0u, offsetof(cdb_query_error, code));
        TEST_ASSERT_EQUAL_size_t(4u, offsetof(cdb_query_error, line));
        TEST_ASSERT_EQUAL_size_t(8u, offsetof(cdb_query_error, column));
        TEST_ASSERT_EQUAL_size_t(12u, offsetof(cdb_query_error, message));
    }

    /* A zeroed struct is the valid "no error" state (documented contract). */
    memset(&e, 0, sizeof e);
    TEST_ASSERT_EQUAL_INT(CDB_OK, e.code);
    TEST_ASSERT_EQUAL_UINT32(0u, e.line);
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_macro_runtime_consistency);
    RUN_TEST(test_version_locked_0_2_0);
    RUN_TEST(test_conn_config_layout_locked);
    RUN_TEST(test_query_error_layout_locked);
    return UNITY_END();
}
