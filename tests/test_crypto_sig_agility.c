/* Signature-algorithm agility (spec 12.5, ADR-0020): the on-disk signature is a
 * self-describing tagged blob [sig_alg:1][body], so a primitive can be swapped
 * (e.g. a post-quantum scheme) without reflowing the format. These tests pin the
 * tagged layout and the fail-closed contract of the verify path:
 *   - an identity declares its signature algorithm (sig_alg),
 *   - sign emits [tag][body] and reports the length,
 *   - cdb_sig_blob_size agrees with the emitted length and rejects unknown algs,
 *   - verify fails closed on an unknown tag, a truncated/over-long blob, a
 *     zero-length blob, and a signing identity whose algorithm is unknown.
 * Master s4 abuse paths; fail-closed contract. */
#include "unity.h"
#include "combolite/cdb_crypto.h"

#include <string.h>

void setUp(void) {}
void tearDown(void) {}

/* A freshly generated identity declares ECDSA P-256 and round-trips as a tagged
 * blob whose length and tag match cdb_sig_blob_size. */
static void test_sig_tagged_roundtrip(void)
{
    cdb_identity id;
    uint8_t sig[CDB_SIG_MAX_SIZE];
    size_t siglen = 0;
    const char *msg = "post-quantum agility anchor";

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_identity_generate(&id, 42, 1));
    TEST_ASSERT_EQUAL_UINT8(CDB_SIG_ALG_ECDSA_P256_SHA256, id.sig_alg);

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_identity_sign(&id, msg, strlen(msg), sig, &siglen));
    /* [sig_alg:1][64-byte r||s] */
    TEST_ASSERT_EQUAL_UINT(CDB_SIG_TAG_SIZE + CDB_SIGNATURE_SIZE, siglen);
    TEST_ASSERT_EQUAL_UINT(siglen, cdb_sig_blob_size(id.sig_alg));
    TEST_ASSERT_EQUAL_UINT8(CDB_SIG_ALG_ECDSA_P256_SHA256, sig[0]);

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_identity_verify(id.public_key, msg, strlen(msg), sig, siglen));
}

/* cdb_sig_blob_size returns the tagged length for a known algorithm and 0 for an
 * unknown one (lets a length-less format reserve/carve agnostically). */
static void test_sig_blob_size(void)
{
    TEST_ASSERT_EQUAL_UINT(CDB_SIG_TAG_SIZE + CDB_SIGNATURE_SIZE,
                           cdb_sig_blob_size(CDB_SIG_ALG_ECDSA_P256_SHA256));
    TEST_ASSERT_EQUAL_UINT(0u, cdb_sig_blob_size(0u));
    TEST_ASSERT_EQUAL_UINT(0u, cdb_sig_blob_size(0xFFu));
}

/* Verify fails closed when the algorithm tag names a primitive it does not
 * implement -- a forged/unknown blob is never accepted. */
static void test_verify_rejects_unknown_alg(void)
{
    cdb_identity id;
    uint8_t sig[CDB_SIG_MAX_SIZE];
    size_t siglen = 0;
    const char *msg = "m";

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_identity_generate(&id, 1, 1));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_identity_sign(&id, msg, 1, sig, &siglen));

    sig[0] = 0xFFu; /* unknown algorithm tag */
    TEST_ASSERT_EQUAL_INT(CDB_E_CORRUPT,
                          cdb_identity_verify(id.public_key, msg, 1, sig, siglen));
    sig[0] = 0x00u; /* CDB_AEAD_NONE-like zero is also not a signature algorithm */
    TEST_ASSERT_EQUAL_INT(CDB_E_CORRUPT,
                          cdb_identity_verify(id.public_key, msg, 1, sig, siglen));
}

/* Verify fails closed on a length that disagrees with the tag: a truncated
 * blob, an over-long blob, and a zero-length (stripped) blob. */
static void test_verify_rejects_bad_length(void)
{
    cdb_identity id;
    uint8_t sig[CDB_SIG_MAX_SIZE + 1];
    size_t siglen = 0;
    const char *msg = "m";

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_identity_generate(&id, 1, 1));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_identity_sign(&id, msg, 1, sig, &siglen));

    /* one byte short of the ECDSA body */
    TEST_ASSERT_EQUAL_INT(CDB_E_CORRUPT,
                          cdb_identity_verify(id.public_key, msg, 1, sig, siglen - 1u));
    /* one byte too long */
    TEST_ASSERT_EQUAL_INT(CDB_E_CORRUPT,
                          cdb_identity_verify(id.public_key, msg, 1, sig, siglen + 1u));
    /* zero-length / stripped signature */
    TEST_ASSERT_EQUAL_INT(CDB_E_CORRUPT,
                          cdb_identity_verify(id.public_key, msg, 1, sig, 0u));
}

/* Sign fails closed when the identity declares an algorithm the engine does not
 * implement, rather than emitting an unidentifiable blob. */
static void test_sign_rejects_unknown_identity_alg(void)
{
    cdb_identity id;
    uint8_t sig[CDB_SIG_MAX_SIZE];
    size_t siglen = 123u;
    const char *msg = "m";

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_identity_generate(&id, 1, 1));
    id.sig_alg = 0x7Fu; /* not a defined algorithm */
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_identity_sign(&id, msg, 1, sig, &siglen));
    /* out_sig_len NULL also fails closed */
    id.sig_alg = CDB_SIG_ALG_ECDSA_P256_SHA256;
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_identity_sign(&id, msg, 1, sig, NULL));
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_sig_tagged_roundtrip);
    RUN_TEST(test_sig_blob_size);
    RUN_TEST(test_verify_rejects_unknown_alg);
    RUN_TEST(test_verify_rejects_bad_length);
    RUN_TEST(test_sign_rejects_unknown_identity_alg);
    return UNITY_END();
}
