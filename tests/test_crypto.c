#define _POSIX_C_SOURCE 200809L
/* Unit tests for cryptographic primitives and security interfaces (spec 12). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "unity.h"
#include "cdb_db.h"
#include "cdb_faultenv.h"
#include "combolite/cdb_crypto.h"
#include "cdb_endian.h"

void setUp(void) {}
void tearDown(void) {}

static void test_make_nonce(void)
{
    uint8_t nonce[CDB_AEAD_NONCE_SIZE];
    cdb_crypto_make_nonce(0x01020304u, 0x1122334455667788ULL, nonce);

    /* Verify big-endian byte layout: 4 bytes track ID, 8 bytes seq */
    TEST_ASSERT_EQUAL_HEX8(0x01, nonce[0]);
    TEST_ASSERT_EQUAL_HEX8(0x02, nonce[1]);
    TEST_ASSERT_EQUAL_HEX8(0x03, nonce[2]);
    TEST_ASSERT_EQUAL_HEX8(0x04, nonce[3]);

    TEST_ASSERT_EQUAL_HEX8(0x11, nonce[4]);
    TEST_ASSERT_EQUAL_HEX8(0x22, nonce[5]);
    TEST_ASSERT_EQUAL_HEX8(0x33, nonce[6]);
    TEST_ASSERT_EQUAL_HEX8(0x44, nonce[7]);
    TEST_ASSERT_EQUAL_HEX8(0x55, nonce[8]);
    TEST_ASSERT_EQUAL_HEX8(0x66, nonce[9]);
    TEST_ASSERT_EQUAL_HEX8(0x77, nonce[10]);
    TEST_ASSERT_EQUAL_HEX8(0x88, nonce[11]);
}

static void test_aead_aes_gcm_roundtrip(void)
{
    uint8_t key[CDB_CRYPTO_KEY_SIZE];
    uint8_t wrong_key[CDB_CRYPTO_KEY_SIZE];
    uint8_t nonce[CDB_AEAD_NONCE_SIZE];
    uint8_t tag[CDB_AEAD_TAG_SIZE];
    const char *aad_str = "combolite_page_header_aad";
    const char *plain_str = "Confidential data payload across database pages.";
    size_t aad_len = strlen(aad_str);
    size_t pt_len = strlen(plain_str) + 1;
    uint8_t ciphertext[128];
    uint8_t decrypted[128];

    memset(key, 0x42, sizeof(key));
    memset(wrong_key, 0x43, sizeof(wrong_key));
    cdb_crypto_make_nonce(CDB_TRACK_ARCHIVE_PAGE, 100, nonce);

    /* Encrypt */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_crypto_aead_encrypt(CDB_AEAD_AES_256_GCM, key, nonce,
                                                          (const uint8_t *)aad_str, aad_len,
                                                          (const uint8_t *)plain_str, pt_len,
                                                          ciphertext, tag));

    /* Ciphertext must not match plaintext */
    TEST_ASSERT_NOT_EQUAL(0, memcmp(plain_str, ciphertext, pt_len));

    /* Decrypt successfully */
    memset(decrypted, 0, sizeof(decrypted));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_crypto_aead_decrypt(CDB_AEAD_AES_256_GCM, key, nonce,
                                                          (const uint8_t *)aad_str, aad_len,
                                                          ciphertext, pt_len,
                                                          tag, decrypted));
    TEST_ASSERT_EQUAL_STRING(plain_str, (char *)decrypted);

    /* Decrypt with wrong key fails */
    TEST_ASSERT_EQUAL_INT(CDB_E_CORRUPT, cdb_crypto_aead_decrypt(CDB_AEAD_AES_256_GCM, wrong_key, nonce,
                                                                 (const uint8_t *)aad_str, aad_len,
                                                                 ciphertext, pt_len,
                                                                 tag, decrypted));

    /* Decrypt with corrupted tag fails */
    tag[0] ^= 0x01;
    TEST_ASSERT_EQUAL_INT(CDB_E_CORRUPT, cdb_crypto_aead_decrypt(CDB_AEAD_AES_256_GCM, key, nonce,
                                                                 (const uint8_t *)aad_str, aad_len,
                                                                 ciphertext, pt_len,
                                                                 tag, decrypted));
    tag[0] ^= 0x01;

    /* Decrypt with corrupted ciphertext fails */
    ciphertext[0] ^= 0x01;
    TEST_ASSERT_EQUAL_INT(CDB_E_CORRUPT, cdb_crypto_aead_decrypt(CDB_AEAD_AES_256_GCM, key, nonce,
                                                                 (const uint8_t *)aad_str, aad_len,
                                                                 ciphertext, pt_len,
                                                                 tag, decrypted));
    ciphertext[0] ^= 0x01;

    /* Decrypt with corrupted AAD fails */
    TEST_ASSERT_EQUAL_INT(CDB_E_CORRUPT, cdb_crypto_aead_decrypt(CDB_AEAD_AES_256_GCM, key, nonce,
                                                                 (const uint8_t *)"corrupted_aad", 13,
                                                                 ciphertext, pt_len,
                                                                 tag, decrypted));
}

static void test_aead_chacha20_poly1305_roundtrip(void)
{
    uint8_t key[CDB_CRYPTO_KEY_SIZE];
    uint8_t nonce[CDB_AEAD_NONCE_SIZE];
    uint8_t tag[CDB_AEAD_TAG_SIZE];
    const char *plain_str = "Poly1305 authenticated encryption test message.";
    size_t pt_len = strlen(plain_str) + 1;
    uint8_t ciphertext[128];
    uint8_t decrypted[128];

    memset(key, 0x77, sizeof(key));
    cdb_crypto_make_nonce(0x01, 55, nonce);

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_crypto_aead_encrypt(CDB_AEAD_CHACHA20_POLY1305, key, nonce,
                                                          (const uint8_t *)"aad", 3,
                                                          (const uint8_t *)plain_str, pt_len,
                                                          ciphertext, tag));

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_crypto_aead_decrypt(CDB_AEAD_CHACHA20_POLY1305, key, nonce,
                                                          (const uint8_t *)"aad", 3,
                                                          ciphertext, pt_len,
                                                          tag, decrypted));
    TEST_ASSERT_EQUAL_STRING(plain_str, (char *)decrypted);

    /* Corrupted tag */
    tag[15] ^= 0x80;
    TEST_ASSERT_EQUAL_INT(CDB_E_CORRUPT, cdb_crypto_aead_decrypt(CDB_AEAD_CHACHA20_POLY1305, key, nonce,
                                                                 (const uint8_t *)"aad", 3,
                                                                 ciphertext, pt_len,
                                                                 tag, decrypted));
}

static void test_sha256_and_hmac(void)
{
    uint8_t hash[CDB_CRYPTO_HASH_SIZE];
    uint8_t mac1[CDB_CRYPTO_HASH_SIZE];
    uint8_t mac2[CDB_CRYPTO_HASH_SIZE];
    uint8_t key1[CDB_CRYPTO_KEY_SIZE];
    uint8_t key2[CDB_CRYPTO_KEY_SIZE];
    const char *msg = "The quick brown fox jumps over the lazy dog";

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_crypto_sha256(msg, strlen(msg), hash));
    /* Known SHA-256 for "The quick brown fox jumps over the lazy dog":
     * d7a8fbb307d7809469ca9abcb0082e4f8d5651e46d3cdb762d02d0bf37c9e592 */
    TEST_ASSERT_EQUAL_HEX8(0xd7, hash[0]);
    TEST_ASSERT_EQUAL_HEX8(0xa8, hash[1]);
    TEST_ASSERT_EQUAL_HEX8(0x92, hash[31]);

    memset(key1, 0x11, sizeof(key1));
    memset(key2, 0x22, sizeof(key2));

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_crypto_hmac_sha256(key1, msg, strlen(msg), mac1));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_crypto_hmac_sha256(key2, msg, strlen(msg), mac2));

    /* Different keys yield different HMACs */
    TEST_ASSERT_NOT_EQUAL(0, memcmp(mac1, mac2, CDB_CRYPTO_HASH_SIZE));
}

static void test_subkey_derivation(void)
{
    uint8_t base_key[CDB_CRYPTO_KEY_SIZE];
    uint8_t page_key[CDB_CRYPTO_KEY_SIZE];
    uint8_t hash_key[CDB_CRYPTO_KEY_SIZE];
    uint8_t idx_key[CDB_CRYPTO_KEY_SIZE];
    uint8_t integ_key[CDB_CRYPTO_KEY_SIZE];

    memset(base_key, 0xA5, sizeof(base_key));

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_crypto_derive_subkey(base_key, CDB_SUBKEY_PAGE, NULL, page_key));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_crypto_derive_subkey(base_key, CDB_SUBKEY_CONTENT_HASH, NULL, hash_key));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_crypto_derive_subkey(base_key, CDB_SUBKEY_INDEX, NULL, idx_key));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_crypto_derive_subkey(base_key, CDB_SUBKEY_INTEGRITY, NULL, integ_key));

    /* All derived subkeys must be mutually distinct */
    TEST_ASSERT_NOT_EQUAL(0, memcmp(page_key, hash_key, CDB_CRYPTO_KEY_SIZE));
    TEST_ASSERT_NOT_EQUAL(0, memcmp(page_key, idx_key, CDB_CRYPTO_KEY_SIZE));
    TEST_ASSERT_NOT_EQUAL(0, memcmp(page_key, integ_key, CDB_CRYPTO_KEY_SIZE));
    TEST_ASSERT_NOT_EQUAL(0, memcmp(hash_key, idx_key, CDB_CRYPTO_KEY_SIZE));
    TEST_ASSERT_NOT_EQUAL(0, memcmp(base_key, page_key, CDB_CRYPTO_KEY_SIZE));
}

/* HKDF-SHA-256 with the spec 12.2 labels: an empty salt for every subkey but
 * the page subkey, which takes the session salt (14.2.8). The expected keys
 * were computed independently with Python's hmac module. */
static void test_subkey_known_answers(void)
{
    static const uint8_t want_hash[32] = {
        0x86, 0xc0, 0x90, 0x5a, 0xb2, 0x84, 0x21, 0xf0, 0xdd, 0x0b, 0xb3, 0x33, 0x22, 0x0b, 0xc0, 0x2a,
        0x54, 0xdc, 0x58, 0x93, 0x0c, 0xf2, 0x8f, 0x07, 0xe9, 0xd7, 0xc1, 0xf1, 0xc2, 0x29, 0xa3, 0x19 };
    static const uint8_t want_page[32] = {
        0xc8, 0xba, 0x46, 0x39, 0xa7, 0x3f, 0x3b, 0xd8, 0x5f, 0xba, 0x89, 0x29, 0xb9, 0xc6, 0xcd, 0x15,
        0xf3, 0xe5, 0x54, 0x61, 0x21, 0x8e, 0x57, 0x09, 0xec, 0x44, 0x2a, 0xbf, 0xf4, 0x37, 0xbe, 0x72 };
    static const uint8_t want_seal[32] = {
        0x00, 0xae, 0x5e, 0xb0, 0x71, 0x28, 0x6e, 0xff, 0x57, 0x6c, 0xd4, 0xc3, 0xf4, 0x75, 0x76, 0x10,
        0x22, 0x00, 0x73, 0x3a, 0x19, 0x67, 0x05, 0x82, 0xaa, 0x5d, 0xce, 0x29, 0xab, 0xf7, 0xd0, 0x4a };
    uint8_t base_key[CDB_CRYPTO_KEY_SIZE], salt[CDB_SESSION_SALT_SIZE], out[CDB_CRYPTO_KEY_SIZE];
    unsigned i;

    memset(base_key, 0xA5, sizeof base_key);
    for (i = 0; i < sizeof salt; i++)
        salt[i] = (uint8_t)(i + 1u);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_crypto_derive_subkey(base_key, CDB_SUBKEY_CONTENT_HASH, NULL, out));
    TEST_ASSERT_EQUAL_MEMORY(want_hash, out, 32);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_crypto_derive_subkey(base_key, CDB_SUBKEY_PAGE, salt, out));
    TEST_ASSERT_EQUAL_MEMORY(want_page, out, 32);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_crypto_derive_subkey(base_key, CDB_SUBKEY_SEAL, NULL, out));
    TEST_ASSERT_EQUAL_MEMORY(want_seal, out, 32);
    /* Only the page subkey takes a salt. */
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_crypto_derive_subkey(base_key, CDB_SUBKEY_INDEX, salt, out));
}

static void test_key_wrapping(void)
{
    uint8_t master[CDB_CRYPTO_KEY_SIZE];
    uint8_t enclave[CDB_CRYPTO_KEY_SIZE];
    uint8_t wrapped[CDB_WRAPPED_KEY_SIZE];
    uint8_t recovered[CDB_CRYPTO_KEY_SIZE];
    uint8_t wrong_master[CDB_CRYPTO_KEY_SIZE];

    memset(master, 0x12, sizeof(master));
    memset(enclave, 0x34, sizeof(enclave));
    memset(wrong_master, 0x56, sizeof(wrong_master));

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_crypto_wrap_key(master, enclave, wrapped));

    /* Recover with master key */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_crypto_unwrap_key(master, wrapped, recovered));
    TEST_ASSERT_EQUAL_MEMORY(enclave, recovered, CDB_CRYPTO_KEY_SIZE);

    /* Wrong master key fails */
    TEST_ASSERT_EQUAL_INT(CDB_E_CORRUPT, cdb_crypto_unwrap_key(wrong_master, wrapped, recovered));

    /* Corrupted wrapped payload fails */
    wrapped[5] ^= 0xFF;
    TEST_ASSERT_EQUAL_INT(CDB_E_CORRUPT, cdb_crypto_unwrap_key(master, wrapped, recovered));
}

static void test_key_wrapping_kat_rfc3394(void)
{
    /* Known-answer test: RFC 3394 section 4.6 ("Wrap 256 bits of Key Data with
     * a 256-bit KEK"). AES Key Wrap is deterministic, so the 40-byte output is
     * exact and checkable — a property the former random-nonce GCM wrap could
     * not offer. Proves the wrap is standard SP 800-38F KW (RFC 3394). */
    static const uint8_t kek[CDB_CRYPTO_KEY_SIZE] = {
        0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
        0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F,
        0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,
        0x18, 0x19, 0x1A, 0x1B, 0x1C, 0x1D, 0x1E, 0x1F };
    static const uint8_t key[CDB_CRYPTO_KEY_SIZE] = {
        0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
        0x88, 0x99, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF,
        0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
        0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F };
    static const uint8_t expect[CDB_WRAPPED_KEY_SIZE] = {
        0x28, 0xC9, 0xF4, 0x04, 0xC4, 0xB8, 0x10, 0xF4,
        0xCB, 0xCC, 0xB3, 0x5C, 0xFB, 0x87, 0xF8, 0x26,
        0x3F, 0x57, 0x86, 0xE2, 0xD8, 0x0E, 0xD3, 0x26,
        0xCB, 0xC7, 0xF0, 0xE7, 0x1A, 0x99, 0xF4, 0x3B,
        0xFB, 0x98, 0x8B, 0x9B, 0x7A, 0x02, 0xDD, 0x21 };
    uint8_t wrapped[CDB_WRAPPED_KEY_SIZE];
    uint8_t rec[CDB_CRYPTO_KEY_SIZE];

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_crypto_wrap_key(kek, key, wrapped));
    TEST_ASSERT_EQUAL_MEMORY(expect, wrapped, CDB_WRAPPED_KEY_SIZE);

    /* And it unwraps back to the original. */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_crypto_unwrap_key(kek, wrapped, rec));
    TEST_ASSERT_EQUAL_MEMORY(key, rec, CDB_CRYPTO_KEY_SIZE);
}

static void test_key_wrapping_deterministic(void)
{
    /* AES-KW is nonce-free and deterministic: the same (master, key) wraps to
     * the identical 40-byte blob every time. This is the structural property
     * that retires the CWE-323 nonce-reuse class entirely (there is no nonce to
     * reuse), replacing the old per-wrap-random-nonce regression. */
    uint8_t master[CDB_CRYPTO_KEY_SIZE];
    uint8_t key_a[CDB_CRYPTO_KEY_SIZE];
    uint8_t wa[CDB_WRAPPED_KEY_SIZE];
    uint8_t wa2[CDB_WRAPPED_KEY_SIZE];
    uint8_t rec[CDB_CRYPTO_KEY_SIZE];

    memset(master, 0x11, sizeof master);
    memset(key_a, 0xAA, sizeof key_a);

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_crypto_wrap_key(master, key_a, wa));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_crypto_wrap_key(master, key_a, wa2));
    TEST_ASSERT_EQUAL_MEMORY_MESSAGE(wa, wa2, CDB_WRAPPED_KEY_SIZE,
        "AES-KW must be deterministic: identical inputs -> identical wrap");

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_crypto_unwrap_key(master, wa, rec));
    TEST_ASSERT_EQUAL_MEMORY(key_a, rec, CDB_CRYPTO_KEY_SIZE);
}

/* ---------------------------------------------- CR3 keystore read path (#72) */

/* AC1/AC3: wrap an enclave key under a master key, then read it back through
 * the in-core keystore unwrap caller db_enclave_unwrap_stored_key. It must
 * round-trip byte-for-byte. Red against the pre-slice state (the symbol does
 * not exist -> link failure); green once CR3 is wired. */
static void test_unwrap_roundtrip(void)
{
    uint8_t master[CDB_CRYPTO_KEY_SIZE];
    uint8_t enclave[CDB_CRYPTO_KEY_SIZE];
    uint8_t wrapped[CDB_WRAPPED_KEY_SIZE];
    uint8_t recovered[CDB_CRYPTO_KEY_SIZE];
    size_t i;

    for (i = 0; i < sizeof master; i++)
        master[i] = (uint8_t)(0x10u + i);
    for (i = 0; i < sizeof enclave; i++)
        enclave[i] = (uint8_t)(0xA0u ^ i);

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_crypto_wrap_key(master, enclave, wrapped));

    memset(recovered, 0, sizeof recovered);
    TEST_ASSERT_EQUAL_INT(CDB_OK, db_enclave_unwrap_stored_key(master, wrapped, recovered));
    TEST_ASSERT_EQUAL_MEMORY(enclave, recovered, CDB_CRYPTO_KEY_SIZE);
}

/* AC2/AC6: a tampered wrapped blob (any region) or the wrong master key must
 * fail closed with CDB_E_SECURITY, and NO key bytes may be written to the
 * output on failure (the sentinel is left intact). */
static void test_unwrap_tamper_fails_closed(void)
{
    uint8_t master[CDB_CRYPTO_KEY_SIZE];
    uint8_t wrong_master[CDB_CRYPTO_KEY_SIZE];
    uint8_t zero_master[CDB_CRYPTO_KEY_SIZE];
    uint8_t enclave[CDB_CRYPTO_KEY_SIZE];
    uint8_t wrapped[CDB_WRAPPED_KEY_SIZE];
    uint8_t out[CDB_CRYPTO_KEY_SIZE];
    uint8_t sentinel[CDB_CRYPTO_KEY_SIZE];
    /* Representative byte across the AES-KW blob: first wrapped semiblock, a
     * middle byte, and the trailing ICV region. Any single-byte flip must fail
     * the integrity check. */
    size_t regions[3];
    size_t r;

    regions[0] = 0;
    regions[1] = (size_t)CDB_CRYPTO_KEY_SIZE / 2u;
    regions[2] = (size_t)CDB_WRAPPED_KEY_SIZE - 1u;

    memset(master, 0x12, sizeof master);
    memset(wrong_master, 0x56, sizeof wrong_master);
    memset(zero_master, 0x00, sizeof zero_master);
    memset(enclave, 0x34, sizeof enclave);
    memset(sentinel, 0xC7, sizeof sentinel);

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_crypto_wrap_key(master, enclave, wrapped));

    /* Wrong master key: fail closed, no key written. */
    memcpy(out, sentinel, sizeof out);
    TEST_ASSERT_EQUAL_INT(CDB_E_SECURITY, db_enclave_unwrap_stored_key(wrong_master, wrapped, out));
    TEST_ASSERT_EQUAL_MEMORY(sentinel, out, CDB_CRYPTO_KEY_SIZE);

    /* Zeroed master key: fail closed, no key written. */
    memcpy(out, sentinel, sizeof out);
    TEST_ASSERT_EQUAL_INT(CDB_E_SECURITY, db_enclave_unwrap_stored_key(zero_master, wrapped, out));
    TEST_ASSERT_EQUAL_MEMORY(sentinel, out, CDB_CRYPTO_KEY_SIZE);

    /* Tamper one byte in each region (nonce, tag, ciphertext) in turn. */
    for (r = 0; r < 3; r++) {
        uint8_t blob[CDB_WRAPPED_KEY_SIZE];
        memcpy(blob, wrapped, sizeof blob);
        blob[regions[r]] ^= 0xFFu;
        memcpy(out, sentinel, sizeof out);
        TEST_ASSERT_EQUAL_INT(CDB_E_SECURITY, db_enclave_unwrap_stored_key(master, blob, out));
        TEST_ASSERT_EQUAL_MEMORY(sentinel, out, CDB_CRYPTO_KEY_SIZE);
    }

    /* NULL arguments fail closed before any pointer-offset arithmetic. */
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, db_enclave_unwrap_stored_key(NULL, wrapped, out));
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, db_enclave_unwrap_stored_key(master, NULL, out));
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, db_enclave_unwrap_stored_key(master, wrapped, NULL));
}

/* -------------------------------------- CR2 enclave subkey setup harness (#72) */

#define H72_FCAP (640u * 1024u)
#define H72_PAGE_LOG2 9u
#define H72_PAGE (1u << H72_PAGE_LOG2)
#define H72_NODES 16u
/* Fixed enclave key (matches the KAT): 11223344...eeff repeated twice. */
#define H72_ENC_KEY_HEX "11223344556677889900aabbccddeeff11223344556677889900aabbccddeeff"

static uint8_t h72_env_arena[CDB_FAULTENV_MAX_FILES * 3u * H72_FCAP];
static cdb_fault_record h72_env_records[CDB_FAULTENV_MAX_FILES * 4096u];
static cdb_faultenv h72_fe;
static uint8_t h72_arena[H72_NODES * 2u * H72_PAGE + 2u * H72_PAGE];
static cdb_pager_node h72_nodes[H72_NODES];
static cdb_free_extent h72_free_list[8192];
static uint8_t h72_record_buf[1024];
static uint8_t h72_cat_work[16384];
static cdb_index_entry h72_cat_entries[512];
static uint8_t h72_cat_page[H72_PAGE];

static cdb_status h72_apply(void *ctx, cdb_pager *p, const cdb_delta *d)
{
    (void)ctx;
    (void)p;
    (void)d;
    return CDB_OK;
}

/* Open a db under a fresh fault env with a fixed master key and create one
 * enclave keyed with H72_ENC_KEY_HEX, returning its enclave-table index. */
static int h72_open_with_enclave(cdb_db *db, cdb_env *env, const char *name)
{
    cdb_faultenv_config c;
    cdb_db_config cfg;
    cdb_header h;
    unsigned i;
    int idx = -1;

    setenv("CDB_H72_MK", "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef", 1);
    setenv("CDB_H72_ENC", H72_ENC_KEY_HEX, 1);

    c.arena = h72_env_arena;
    c.file_capacity = H72_FCAP;
    c.records = h72_env_records;
    c.records_per_file = 4096;
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_faultenv_init(&h72_fe, &c, env));

    memset(&cfg, 0, sizeof cfg);
    cfg.pager.arena = h72_arena;
    cfg.pager.arena_size = sizeof h72_arena;
    cfg.pager.nodes = h72_nodes;
    cfg.pager.node_cap = H72_NODES;
    cfg.pager.free_list = h72_free_list;
    cfg.pager.free_cap = sizeof h72_free_list / sizeof h72_free_list[0];
    cfg.record_buf = h72_record_buf;
    cfg.record_buf_size = sizeof h72_record_buf;
    cfg.apply = h72_apply;
    cfg.catalog_work.bytes = h72_cat_work;
    cfg.catalog_work.bytes_size = sizeof h72_cat_work;
    cfg.catalog_work.entries = h72_cat_entries;
    cfg.catalog_work.entries_cap = 512;
    cfg.catalog_page = h72_cat_page;
    cfg.durability = CDB_DURABILITY_FULL;
    cfg.master_key_uri = "env://CDB_H72_MK";

    memset(&h, 0, sizeof h);
    h.order = CDB_ORDER_LITTLE;
    h.layout_flags = CDB_LAYOUT_ADDR64;
    h.default_page_log2 = (uint8_t)H72_PAGE_LOG2;
    for (i = 0; i < 16; i++)
        h.db_id[i] = (uint8_t)(0x30 + i);

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_open(db, env, name, &cfg, &h));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_enclave_attach(db, 42, "env://CDB_H72_ENC"));

    for (i = 0; i < sizeof(db->enclaves) / sizeof(db->enclaves[0]); i++) {
        if (db->enclaves[i].in_use && db->enclaves[i].enclave_id == 42) {
            idx = (int)i;
            break;
        }
    }
    TEST_ASSERT_TRUE(idx >= 0);
    return idx;
}

static int h72_is_zero(const uint8_t *b, size_t len)
{
    size_t i;
    for (i = 0; i < len; i++)
        if (b[i] != 0)
            return 0;
    return 1;
}

/* AC4: after enclave key setup the enclave holds derived SEAL and REPL subkeys
 * (non-zero), distinct from each other and from the enclave/page/hash/index
 * keys. */
static void test_enclave_set_key_derives_seal_repl(void)
{
    static cdb_env env;
    static cdb_db db;
    int idx = h72_open_with_enclave(&db, &env, "h72_derive");

    TEST_ASSERT_FALSE(h72_is_zero(db.enclaves[idx].seal_key, 32));
    TEST_ASSERT_FALSE(h72_is_zero(db.enclaves[idx].repl_key, 32));

    /* Distinct from each other and from the enclave key and sibling subkeys. */
    TEST_ASSERT_NOT_EQUAL(0, memcmp(db.enclaves[idx].seal_key, db.enclaves[idx].repl_key, 32));
    TEST_ASSERT_NOT_EQUAL(0, memcmp(db.enclaves[idx].seal_key, db.enclaves[idx].enclave_key, 32));
    TEST_ASSERT_NOT_EQUAL(0, memcmp(db.enclaves[idx].repl_key, db.enclaves[idx].enclave_key, 32));
    TEST_ASSERT_NOT_EQUAL(0, memcmp(db.enclaves[idx].seal_key, db.enclaves[idx].page_key, 32));
    TEST_ASSERT_NOT_EQUAL(0, memcmp(db.enclaves[idx].seal_key, db.enclaves[idx].hash_key, 32));
    TEST_ASSERT_NOT_EQUAL(0, memcmp(db.enclaves[idx].seal_key, db.enclaves[idx].index_key, 32));
    TEST_ASSERT_NOT_EQUAL(0, memcmp(db.enclaves[idx].repl_key, db.enclaves[idx].index_key, 32));

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_db_close(&db));
}

static cdb_status custom_mock_provider(const char *uri, uint8_t key_out[CDB_CRYPTO_KEY_SIZE], void *user_data)
{
    (void)user_data;
    if (strcmp(uri, "vault://secret/app/db") == 0) {
        memset(key_out, 0xEE, CDB_CRYPTO_KEY_SIZE);
        return CDB_OK;
    }
    return CDB_E_NOT_FOUND;
}

static void test_key_providers(void)
{
    uint8_t key[CDB_CRYPTO_KEY_SIZE];
    FILE *f;
    const char *tmp_keyfile = CDB_TEST_TMPDIR "/test_key.hex";

    /* env:// provider with 64 hex characters */
    setenv("CDB_TEST_KEY_ENV", "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef", 1);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_crypto_resolve_key("env://CDB_TEST_KEY_ENV", 0, NULL, NULL, key));
    TEST_ASSERT_EQUAL_HEX8(0x01, key[0]);
    TEST_ASSERT_EQUAL_HEX8(0x23, key[1]);
    TEST_ASSERT_EQUAL_HEX8(0xef, key[31]);

    /* Missing env variable */
    TEST_ASSERT_EQUAL_INT(CDB_E_NOT_FOUND, cdb_crypto_resolve_key("env://CDB_NONEXISTENT_KEY_VAR", 0, NULL, NULL, key));

    /* file:// provider in development mode */
    f = fopen(tmp_keyfile, "wb");
    TEST_ASSERT_NOT_NULL(f);
    fprintf(f, "00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff\n");
    fclose(f);

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_crypto_resolve_key("file://" CDB_TEST_TMPDIR "/test_key.hex", 0, NULL, NULL, key));
    TEST_ASSERT_EQUAL_HEX8(0x00, key[0]);
    TEST_ASSERT_EQUAL_HEX8(0x11, key[1]);
    TEST_ASSERT_EQUAL_HEX8(0xff, key[31]);

    /* file:// provider refused in production mode (spec 12.3) */
    TEST_ASSERT_EQUAL_INT(CDB_E_SECURITY, cdb_crypto_resolve_key("file://" CDB_TEST_TMPDIR "/test_key.hex", 1, NULL, NULL, key));

    /* Custom provider */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_crypto_resolve_key("vault://secret/app/db", 1, custom_mock_provider, NULL, key));
    TEST_ASSERT_EQUAL_HEX8(0xEE, key[0]);

    remove(tmp_keyfile);
}

static void test_identities_and_signatures(void)
{
    cdb_identity id1, id2;
    uint8_t sig[CDB_SIG_MAX_SIZE];
    size_t siglen = 0;
    const char *msg = "Attributed transaction revision audit event";

    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_identity_generate(&id1, 1001, 1));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_identity_generate(&id2, 1002, 1));

    /* Public keys are 33 bytes compressed */
    TEST_ASSERT_TRUE(id1.public_key[0] == 0x02 || id1.public_key[0] == 0x03);

    /* Sign message with id1 */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_identity_sign(&id1, msg, strlen(msg), sig, &siglen));

    /* Verify with id1's public key */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_identity_verify(id1.public_key, msg, strlen(msg), sig, siglen));

    /* Verify with wrong public key fails */
    TEST_ASSERT_EQUAL_INT(CDB_E_CORRUPT, cdb_identity_verify(id2.public_key, msg, strlen(msg), sig, siglen));

    /* Verify with tampered message fails */
    TEST_ASSERT_EQUAL_INT(CDB_E_CORRUPT, cdb_identity_verify(id1.public_key, "Tampered message", 16, sig, siglen));

    /* Verify with corrupted signature fails (flip a byte of the signature body) */
    sig[CDB_SIG_TAG_SIZE] ^= 0x01;
    TEST_ASSERT_EQUAL_INT(CDB_E_CORRUPT, cdb_identity_verify(id1.public_key, msg, strlen(msg), sig, siglen));
}

static void test_crypto_wipe(void)
{
    uint8_t sensitive[64];
    size_t i;
    memset(sensitive, 0x5A, sizeof(sensitive));

    cdb_crypto_wipe(sensitive, sizeof(sensitive));
    for (i = 0; i < sizeof(sensitive); ++i)
        TEST_ASSERT_EQUAL_HEX8(0, sensitive[i]);
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_make_nonce);
    RUN_TEST(test_aead_aes_gcm_roundtrip);
    RUN_TEST(test_aead_chacha20_poly1305_roundtrip);
    RUN_TEST(test_sha256_and_hmac);
    RUN_TEST(test_subkey_derivation);
    RUN_TEST(test_subkey_known_answers);
    RUN_TEST(test_key_wrapping);
    RUN_TEST(test_key_wrapping_kat_rfc3394);
    RUN_TEST(test_key_wrapping_deterministic);
    RUN_TEST(test_unwrap_roundtrip);
    RUN_TEST(test_unwrap_tamper_fails_closed);
    RUN_TEST(test_enclave_set_key_derives_seal_repl);
    RUN_TEST(test_key_providers);
    RUN_TEST(test_identities_and_signatures);
    RUN_TEST(test_crypto_wipe);
    return UNITY_END();
}
