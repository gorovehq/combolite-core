/* Cryptographic primitives and security interfaces (spec 12, 14.1, 14.2.5). */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "combolite/cdb_crypto.h"
#include "combolite/cdb_env.h"
#include "cdb_endian.h"

#include "mbedtls/platform_util.h"
#include "mbedtls/gcm.h"
#include "mbedtls/chachapoly.h"
#include "mbedtls/sha256.h"
#include "mbedtls/md.h"
#include "mbedtls/hkdf.h"
#include "mbedtls/ecdsa.h"
#include "mbedtls/ecp.h"

void cdb_crypto_wipe(void *buf, size_t len)
{
    if (buf != NULL && len > 0)
        mbedtls_platform_zeroize(buf, len);
}

void cdb_crypto_make_nonce(uint32_t track_id, uint64_t seq, uint8_t nonce[CDB_AEAD_NONCE_SIZE])
{
    /* Spec 14.2.5: track ID (4 bytes) || sequence number (8 bytes), stored big-endian. */
    cdb_store_u32(nonce, track_id, CDB_ORDER_BIG);
    cdb_store_u64(nonce + 4, seq, CDB_ORDER_BIG);
}

cdb_status cdb_crypto_aead_encrypt(unsigned alg, const uint8_t key[CDB_CRYPTO_KEY_SIZE],
                                   const uint8_t nonce[CDB_AEAD_NONCE_SIZE], const uint8_t *aad,
                                   size_t aad_len, const uint8_t *in_plaintext, size_t pt_len,
                                   uint8_t *out_ciphertext, uint8_t out_tag[CDB_AEAD_TAG_SIZE])
{
    int ret;
    if (key == NULL || nonce == NULL || out_tag == NULL)
        return CDB_E_INVALID_ARG;
    if (pt_len > 0 && (in_plaintext == NULL || out_ciphertext == NULL))
        return CDB_E_INVALID_ARG;

    if (alg == CDB_AEAD_AES_256_GCM) {
        mbedtls_gcm_context ctx;
        mbedtls_gcm_init(&ctx);
        ret = mbedtls_gcm_setkey(&ctx, MBEDTLS_CIPHER_ID_AES, key, 256);
        if (ret == 0) {
            ret = mbedtls_gcm_crypt_and_tag(&ctx, MBEDTLS_GCM_ENCRYPT, pt_len, nonce,
                                            CDB_AEAD_NONCE_SIZE, aad, aad_len, in_plaintext,
                                            out_ciphertext, CDB_AEAD_TAG_SIZE, out_tag);
        }
        mbedtls_gcm_free(&ctx);
        return ret == 0 ? CDB_OK : CDB_E_CORRUPT;
    }

    if (alg == CDB_AEAD_CHACHA20_POLY1305) {
        mbedtls_chachapoly_context ctx;
        mbedtls_chachapoly_init(&ctx);
        ret = mbedtls_chachapoly_setkey(&ctx, key);
        if (ret == 0) {
            ret = mbedtls_chachapoly_encrypt_and_tag(&ctx, pt_len, nonce, aad, aad_len,
                                                     in_plaintext, out_ciphertext, out_tag);
        }
        mbedtls_chachapoly_free(&ctx);
        return ret == 0 ? CDB_OK : CDB_E_CORRUPT;
    }

    return CDB_E_UNSUPPORTED;
}

cdb_status cdb_crypto_aead_decrypt(unsigned alg, const uint8_t key[CDB_CRYPTO_KEY_SIZE],
                                   const uint8_t nonce[CDB_AEAD_NONCE_SIZE], const uint8_t *aad,
                                   size_t aad_len, const uint8_t *in_ciphertext, size_t ct_len,
                                   const uint8_t tag[CDB_AEAD_TAG_SIZE], uint8_t *out_plaintext)
{
    int ret;
    if (key == NULL || nonce == NULL || tag == NULL)
        return CDB_E_INVALID_ARG;
    if (ct_len > 0 && (in_ciphertext == NULL || out_plaintext == NULL))
        return CDB_E_INVALID_ARG;

    if (alg == CDB_AEAD_AES_256_GCM) {
        mbedtls_gcm_context ctx;
        mbedtls_gcm_init(&ctx);
        ret = mbedtls_gcm_setkey(&ctx, MBEDTLS_CIPHER_ID_AES, key, 256);
        if (ret == 0) {
            ret = mbedtls_gcm_auth_decrypt(&ctx, ct_len, nonce, CDB_AEAD_NONCE_SIZE, aad, aad_len,
                                           tag, CDB_AEAD_TAG_SIZE, in_ciphertext, out_plaintext);
        }
        mbedtls_gcm_free(&ctx);
        return ret == 0 ? CDB_OK : CDB_E_CORRUPT;
    }

    if (alg == CDB_AEAD_CHACHA20_POLY1305) {
        mbedtls_chachapoly_context ctx;
        mbedtls_chachapoly_init(&ctx);
        ret = mbedtls_chachapoly_setkey(&ctx, key);
        if (ret == 0) {
            ret = mbedtls_chachapoly_auth_decrypt(&ctx, ct_len, nonce, aad, aad_len, tag,
                                                  in_ciphertext, out_plaintext);
        }
        mbedtls_chachapoly_free(&ctx);
        return ret == 0 ? CDB_OK : CDB_E_CORRUPT;
    }

    return CDB_E_UNSUPPORTED;
}

cdb_status cdb_crypto_sha256(const void *data, size_t len, uint8_t out_hash[CDB_CRYPTO_HASH_SIZE])
{
    int ret;
    if (out_hash == NULL || (len > 0 && data == NULL))
        return CDB_E_INVALID_ARG;
    ret = mbedtls_sha256((const unsigned char *)data, len, out_hash, 0);
    return ret == 0 ? CDB_OK : CDB_E_CORRUPT;
}

cdb_status cdb_crypto_hmac_sha256(const uint8_t key[CDB_CRYPTO_KEY_SIZE], const void *data,
                                  size_t len, uint8_t out_mac[CDB_CRYPTO_HASH_SIZE])
{
    const mbedtls_md_info_t *md;
    int ret;
    if (key == NULL || out_mac == NULL || (len > 0 && data == NULL))
        return CDB_E_INVALID_ARG;

    md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    if (md == NULL)
        return CDB_E_UNSUPPORTED;

    ret = mbedtls_md_hmac(md, key, CDB_CRYPTO_KEY_SIZE, (const unsigned char *)data, len, out_mac);
    return ret == 0 ? CDB_OK : CDB_E_CORRUPT;
}

cdb_status cdb_crypto_hash_init(cdb_crypto_hash_ctx *ctx)
{
    mbedtls_sha256_context *s;
    if (ctx == NULL)
        return CDB_E_INVALID_ARG;
    if (sizeof(mbedtls_sha256_context) > sizeof(ctx->opaque))
        return CDB_E_STATE;

    memset(ctx, 0, sizeof *ctx);
    s = (mbedtls_sha256_context *)(void *)ctx->opaque;
    mbedtls_sha256_init(s);
    if (mbedtls_sha256_starts(s, 0) != 0)
        return CDB_E_CORRUPT;
    ctx->is_hmac = 0;
    return CDB_OK;
}

cdb_status cdb_crypto_hash_init_hmac(cdb_crypto_hash_ctx *ctx,
                                     const uint8_t key[CDB_CRYPTO_KEY_SIZE])
{
    mbedtls_sha256_context *s;
    uint8_t k_ipad[64];
    size_t i;
    if (ctx == NULL || key == NULL)
        return CDB_E_INVALID_ARG;
    if (sizeof(mbedtls_sha256_context) > sizeof(ctx->opaque))
        return CDB_E_STATE;

    memset(ctx, 0, sizeof *ctx);
    for (i = 0; i < 64; i++) {
        uint8_t k = (i < CDB_CRYPTO_KEY_SIZE) ? key[i] : 0u;
        k_ipad[i] = (uint8_t)(k ^ 0x36u);
        ctx->opad[i] = (uint8_t)(k ^ 0x5Cu);
    }

    s = (mbedtls_sha256_context *)(void *)ctx->opaque;
    mbedtls_sha256_init(s);
    if (mbedtls_sha256_starts(s, 0) != 0 || mbedtls_sha256_update(s, k_ipad, 64) != 0) {
        mbedtls_platform_zeroize(k_ipad, sizeof k_ipad);
        return CDB_E_CORRUPT;
    }
    mbedtls_platform_zeroize(k_ipad, sizeof k_ipad);
    ctx->is_hmac = 1;
    return CDB_OK;
}

cdb_status cdb_crypto_hash_update(cdb_crypto_hash_ctx *ctx, const void *data, size_t len)
{
    mbedtls_sha256_context *s;
    if (ctx == NULL || (len > 0 && data == NULL))
        return CDB_E_INVALID_ARG;
    if (len == 0)
        return CDB_OK;

    s = (mbedtls_sha256_context *)(void *)ctx->opaque;
    if (mbedtls_sha256_update(s, (const unsigned char *)data, len) != 0)
        return CDB_E_CORRUPT;
    return CDB_OK;
}

cdb_status cdb_crypto_hash_final(cdb_crypto_hash_ctx *ctx, uint8_t out_hash[CDB_CRYPTO_HASH_SIZE])
{
    mbedtls_sha256_context *s;
    if (ctx == NULL || out_hash == NULL)
        return CDB_E_INVALID_ARG;

    s = (mbedtls_sha256_context *)(void *)ctx->opaque;
    if (!ctx->is_hmac) {
        if (mbedtls_sha256_finish(s, out_hash) != 0)
            return CDB_E_CORRUPT;
    } else {
        uint8_t inner[CDB_CRYPTO_HASH_SIZE];
        if (mbedtls_sha256_finish(s, inner) != 0)
            return CDB_E_CORRUPT;
        if (mbedtls_sha256_starts(s, 0) != 0 || mbedtls_sha256_update(s, ctx->opad, 64) != 0
            || mbedtls_sha256_update(s, inner, sizeof inner) != 0
            || mbedtls_sha256_finish(s, out_hash) != 0) {
            mbedtls_platform_zeroize(inner, sizeof inner);
            return CDB_E_CORRUPT;
        }
        mbedtls_platform_zeroize(inner, sizeof inner);
    }
    return CDB_OK;
}

void cdb_crypto_hash_free(cdb_crypto_hash_ctx *ctx)
{
    if (ctx != NULL) {
        mbedtls_sha256_context *s = (mbedtls_sha256_context *)(void *)ctx->opaque;
        mbedtls_sha256_free(s);
        mbedtls_platform_zeroize(ctx, sizeof *ctx);
    }
}

cdb_status cdb_crypto_derive_subkey(const uint8_t base_key[CDB_CRYPTO_KEY_SIZE],
                                    cdb_subkey_purpose purpose, const uint8_t *salt,
                                    uint8_t subkey_out[CDB_CRYPTO_KEY_SIZE])
{
    const mbedtls_md_info_t *md;
    const char *info_str;
    int ret;

    if (base_key == NULL || subkey_out == NULL)
        return CDB_E_INVALID_ARG;

    /* The labels of spec 12.2. "cdb integrity" is not in the spec's table. */
    switch (purpose) {
    case CDB_SUBKEY_PAGE: info_str = "cdb page"; break;
    case CDB_SUBKEY_CONTENT_HASH: info_str = "cdb hash"; break;
    case CDB_SUBKEY_INDEX: info_str = "cdb index"; break;
    case CDB_SUBKEY_INTEGRITY: info_str = "cdb integrity"; break;
    case CDB_SUBKEY_SEAL: info_str = "cdb seal"; break;
    case CDB_SUBKEY_SEAL_NONCE: info_str = "cdb seal nonce"; break;
    case CDB_SUBKEY_REPL: info_str = "cdb repl"; break;
    case CDB_SUBKEY_REPL_NONCE: info_str = "cdb repl nonce"; break;
    default: return CDB_E_INVALID_ARG;
    }
    /* Only the page subkey feeds a counter nonce, so only it is salted. */
    if (salt != NULL && purpose != CDB_SUBKEY_PAGE)
        return CDB_E_INVALID_ARG;

    md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    if (md == NULL)
        return CDB_E_UNSUPPORTED;

    ret = mbedtls_hkdf(md, salt, salt != NULL ? CDB_SESSION_SALT_SIZE : 0u, base_key,
                       CDB_CRYPTO_KEY_SIZE, (const unsigned char *)info_str, strlen(info_str),
                       subkey_out, CDB_CRYPTO_KEY_SIZE);
    return ret == 0 ? CDB_OK : CDB_E_CORRUPT;
}

/* Shared wrap body: validate, draw a fresh nonce from the supplied source,
 * then AEAD-encrypt the enclave key under the master key. env is NULL for the
 * legacy platform-entropy path and non-NULL for the env-routed path. */
static cdb_status wrap_key_common(const struct cdb_env *env,
                                  const uint8_t master_key[CDB_CRYPTO_KEY_SIZE],
                                  const uint8_t enclave_key[CDB_CRYPTO_KEY_SIZE],
                                  uint8_t wrapped_out[CDB_WRAPPED_KEY_SIZE])
{
    /*
     * #23/F5a (sibling of #15): validate pointers BEFORE forming any pointer
     * offset from wrapped_out. Deriving wrapped_out + 12 / + 28 on a NULL
     * wrapped_out is undefined behaviour ("applying non-zero offset to null
     * pointer", UBSan trap under -fno-sanitize-recover). Fail closed first,
     * mirroring cdb_crypto_unwrap_key.
     */
    uint8_t *nonce;
    uint8_t *tag;
    uint8_t *ciphertext;
    cdb_status s;

    if (master_key == NULL || enclave_key == NULL || wrapped_out == NULL)
        return CDB_E_INVALID_ARG;

    /* Layout: nonce[12] || tag[16] || ciphertext[32]. Offsets safe now. */
    nonce = wrapped_out;
    tag = wrapped_out + CDB_AEAD_NONCE_SIZE;
    ciphertext = wrapped_out + CDB_AEAD_NONCE_SIZE + CDB_AEAD_TAG_SIZE;

    /* A fresh random nonce per wrap. AES-256-GCM must never reuse a (key, nonce)
     * pair, and one master key wraps many enclave keys and re-wraps on rotation;
     * a fixed nonce would be catastrophic reuse (CWE-323). The nonce is stored
     * with the wrapped key so unwrap can reproduce it. */
    s = env != NULL ? cdb_crypto_random_bytes_env(env, nonce, CDB_AEAD_NONCE_SIZE)
                    : cdb_crypto_random_bytes(nonce, CDB_AEAD_NONCE_SIZE);
    if (s != CDB_OK)
        return s;

    return cdb_crypto_aead_encrypt(CDB_AEAD_AES_256_GCM, master_key, nonce, NULL, 0, enclave_key,
                                   CDB_CRYPTO_KEY_SIZE, ciphertext, tag);
}

cdb_status cdb_crypto_wrap_key(const uint8_t master_key[CDB_CRYPTO_KEY_SIZE],
                               const uint8_t enclave_key[CDB_CRYPTO_KEY_SIZE],
                               uint8_t wrapped_out[CDB_WRAPPED_KEY_SIZE])
{
    return wrap_key_common(NULL, master_key, enclave_key, wrapped_out);
}

cdb_status cdb_crypto_wrap_key_env(const struct cdb_env *env,
                                   const uint8_t master_key[CDB_CRYPTO_KEY_SIZE],
                                   const uint8_t enclave_key[CDB_CRYPTO_KEY_SIZE],
                                   uint8_t wrapped_out[CDB_WRAPPED_KEY_SIZE])
{
    if (env == NULL || env->ops == NULL || env->ops->random == NULL)
        return CDB_E_SECURITY; /* fail closed: no env RNG */
    return wrap_key_common(env, master_key, enclave_key, wrapped_out);
}

cdb_status cdb_crypto_unwrap_key(const uint8_t master_key[CDB_CRYPTO_KEY_SIZE],
                                 const uint8_t wrapped_in[CDB_WRAPPED_KEY_SIZE],
                                 uint8_t enclave_key_out[CDB_CRYPTO_KEY_SIZE])
{
    /*
     * #15: validate pointers BEFORE forming any pointer offsets. Deriving
     * wrapped_in + 12 / + 28 on a NULL wrapped_in is undefined behaviour
     * ("applying non-zero offset to null pointer", UBSan). Fail closed first.
     */
    if (master_key == NULL || wrapped_in == NULL || enclave_key_out == NULL)
        return CDB_E_INVALID_ARG;

    /* Layout: nonce[12] || tag[16] || ciphertext[32]. Offsets safe now. */
    const uint8_t *nonce = wrapped_in;
    const uint8_t *tag = wrapped_in + CDB_AEAD_NONCE_SIZE;
    const uint8_t *ciphertext = wrapped_in + CDB_AEAD_NONCE_SIZE + CDB_AEAD_TAG_SIZE;

    return cdb_crypto_aead_decrypt(CDB_AEAD_AES_256_GCM, master_key, nonce, NULL, 0, ciphertext,
                                   CDB_CRYPTO_KEY_SIZE, tag, enclave_key_out);
}

/* Parses 32 bytes from either a 64-hex-character string or raw bytes. */
static int parse_key_bytes(const char *src, size_t len, uint8_t out[CDB_CRYPTO_KEY_SIZE])
{
    size_t i;
    int is_hex = 1;

    if (len >= 64) {
        for (i = 0; i < 64; ++i) {
            char c = src[i];
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) {
                is_hex = 0;
                break;
            }
        }
        if (is_hex) {
            for (i = 0; i < 32; ++i) {
                unsigned v = 0;
                char hex[3];
                hex[0] = src[2 * i];
                hex[1] = src[2 * i + 1];
                hex[2] = '\0';
                if (sscanf(hex, "%02x", &v) != 1)
                    return 0;
                out[i] = (uint8_t)v;
            }
            return 1;
        }
    }

    if (len >= CDB_CRYPTO_KEY_SIZE) {
        memcpy(out, src, CDB_CRYPTO_KEY_SIZE);
        return 1;
    }

    return 0;
}

cdb_status cdb_crypto_resolve_key(const char *uri, int is_production,
                                  cdb_key_provider_fn custom_provider, void *user_data,
                                  uint8_t key_out[CDB_CRYPTO_KEY_SIZE])
{
    if (uri == NULL || key_out == NULL)
        return CDB_E_INVALID_ARG;

    if (strncmp(uri, "env://", 6) == 0) {
        const char *var_name = uri + 6;
        const char *val = getenv(var_name);
        if (val == NULL)
            return CDB_E_NOT_FOUND;
        if (!parse_key_bytes(val, strlen(val), key_out))
            return CDB_E_MALFORMED;
        return CDB_OK;
    }

    if (strncmp(uri, "file://", 7) == 0) {
        const char *path = uri + 7;
        char buf[128];
        size_t nread;
        FILE *f;

        if (is_production) {
            fprintf(stderr, "combolite: ERROR: file:// key provider is prohibited in production "
                            "mode! (spec 12.3)\n");
            return CDB_E_SECURITY;
        }

        fprintf(stderr, "combolite: WARNING: file:// key provider is for development only! Do not "
                        "use in production. (spec 12.3)\n");

        f = fopen(path, "rb");
        if (f == NULL)
            return CDB_E_NOT_FOUND;

        nread = fread(buf, 1, sizeof(buf) - 1, f);
        fclose(f);

        while (nread > 0
               && (buf[nread - 1] == '\r' || buf[nread - 1] == '\n' || buf[nread - 1] == ' '))
            nread--;

        if (!parse_key_bytes(buf, nread, key_out)) {
            cdb_crypto_wipe(buf, sizeof(buf));
            return CDB_E_MALFORMED;
        }
        cdb_crypto_wipe(buf, sizeof(buf));
        return CDB_OK;
    }

    if (custom_provider != NULL)
        return custom_provider(uri, key_out, user_data);

    return CDB_E_UNSUPPORTED;
}

/* Legacy platform entropy source (reads /dev/urandom), kept ONLY for the
 * no-env public API used by standalone/library callers and their tests. Engine
 * code never reaches this: it routes through env_f_rng below so randomness
 * honours the environment abstraction (spec 1.3) and works on non-POSIX/MCU
 * targets. */
static int platform_entropy_rng(void *ctx, unsigned char *buf, size_t len)
{
    FILE *f;
    size_t n;
    (void)ctx;
    f = fopen("/dev/urandom", "rb");
    if (f == NULL)
        return MBEDTLS_ERR_ECP_RANDOM_FAILED;
    n = fread(buf, 1, len, f);
    fclose(f);
    return n == len ? 0 : MBEDTLS_ERR_ECP_RANDOM_FAILED;
}

/* mbedtls f_rng adapter whose context is a const cdb_env*. Draws entropy from
 * the environment's RNG hook. Fails closed (no fallback entropy) when the env
 * offers no random hook or the hook reports failure, so a hostile or absent
 * env RNG can never be silently bypassed (FR1, AC2). */
static int env_f_rng(void *ctx, unsigned char *buf, size_t len)
{
    const cdb_env *env = (const cdb_env *)ctx;
    if (env == NULL || env->ops == NULL || env->ops->random == NULL)
        return MBEDTLS_ERR_ECP_RANDOM_FAILED;
    return env->ops->random(env->ctx, buf, len) == CDB_OK ? 0 : MBEDTLS_ERR_ECP_RANDOM_FAILED;
}

cdb_status cdb_crypto_random_bytes(void *buf, size_t len)
{
    if (buf == NULL)
        return CDB_E_INVALID_ARG;
    return platform_entropy_rng(NULL, (unsigned char *)buf, len) == 0 ? CDB_OK : CDB_E_IO;
}

cdb_status cdb_crypto_random_bytes_env(const cdb_env *env, void *buf, size_t len)
{
    if (buf == NULL)
        return CDB_E_INVALID_ARG;
    if (env == NULL || env->ops == NULL || env->ops->random == NULL)
        return CDB_E_SECURITY; /* fail closed: no env RNG, no hardcoded fallback */
    if (len == 0)
        return CDB_OK;
    return env->ops->random(env->ctx, buf, len) == CDB_OK ? CDB_OK : CDB_E_IO;
}

/* Shared key generation taking an explicit mbedtls f_rng. */
static cdb_status identity_generate_rng(cdb_identity *out_id, uint64_t principal_id,
                                        uint32_t tenant_id,
                                        int (*f_rng)(void *, unsigned char *, size_t), void *p_rng)
{
    mbedtls_ecdsa_context ctx;
    size_t olen = 0;
    int ret;

    if (out_id == NULL)
        return CDB_E_INVALID_ARG;

    memset(out_id, 0, sizeof(*out_id));
    out_id->principal_id = principal_id;
    out_id->tenant_id = tenant_id;
    out_id->sig_alg = CDB_SIG_ALG_ECDSA_P256_SHA256;

    mbedtls_ecdsa_init(&ctx);
    ret = mbedtls_ecdsa_genkey(&ctx, MBEDTLS_ECP_DP_SECP256R1, f_rng, p_rng);
    if (ret != 0) {
        mbedtls_ecdsa_free(&ctx);
        return CDB_E_CORRUPT;
    }

    ret = mbedtls_mpi_write_binary(&ctx.MBEDTLS_PRIVATE(d), out_id->secret_key,
                                   CDB_IDENTITY_SECKEY_SIZE);
    if (ret == 0) {
        ret = mbedtls_ecp_point_write_binary(&ctx.MBEDTLS_PRIVATE(grp), &ctx.MBEDTLS_PRIVATE(Q),
                                             MBEDTLS_ECP_PF_COMPRESSED, &olen, out_id->public_key,
                                             CDB_IDENTITY_PUBKEY_SIZE);
    }

    mbedtls_ecdsa_free(&ctx);
    return (ret == 0 && olen == CDB_IDENTITY_PUBKEY_SIZE) ? CDB_OK : CDB_E_CORRUPT;
}

cdb_status cdb_identity_generate(cdb_identity *out_id, uint64_t principal_id, uint32_t tenant_id)
{
    return identity_generate_rng(out_id, principal_id, tenant_id, platform_entropy_rng, NULL);
}

cdb_status cdb_identity_generate_env(const cdb_env *env, cdb_identity *out_id,
                                     uint64_t principal_id, uint32_t tenant_id)
{
    if (env == NULL || env->ops == NULL || env->ops->random == NULL)
        return CDB_E_SECURITY; /* fail closed: no env RNG */
    return identity_generate_rng(out_id, principal_id, tenant_id, env_f_rng, (void *)env);
}

/* Shared signing taking an explicit mbedtls f_rng. mbedtls uses the RNG to
 * blind even the deterministic (RFC 6979) signature, so a genuine entropy
 * source is required; env_f_rng fails closed when none is available. */
/* Writes the tagged signature blob [sig_alg:1][body] into out_sig and reports
 * its length. Dispatches on id->sig_alg (spec 12.5, ADR-0020); an unknown
 * algorithm fails closed. */
static cdb_status identity_sign_rng(const cdb_identity *id, const void *msg, size_t msg_len,
                                    uint8_t out_sig[CDB_SIG_MAX_SIZE], size_t *out_sig_len,
                                    int (*f_rng)(void *, unsigned char *, size_t), void *p_rng)
{
    mbedtls_ecp_group grp;
    mbedtls_mpi r, s, d;
    uint8_t hash[CDB_CRYPTO_HASH_SIZE];
    cdb_status status;
    int ret;

    if (id == NULL || out_sig == NULL || out_sig_len == NULL || (msg_len > 0 && msg == NULL))
        return CDB_E_INVALID_ARG;
    if (id->sig_alg != CDB_SIG_ALG_ECDSA_P256_SHA256)
        return CDB_E_INVALID_ARG; /* fail closed: unknown signature algorithm */

    status = cdb_crypto_sha256(msg, msg_len, hash);
    if (status != CDB_OK)
        return status;

    mbedtls_ecp_group_init(&grp);
    mbedtls_mpi_init(&r);
    mbedtls_mpi_init(&s);
    mbedtls_mpi_init(&d);

    ret = mbedtls_ecp_group_load(&grp, MBEDTLS_ECP_DP_SECP256R1);
    if (ret == 0)
        ret = mbedtls_mpi_read_binary(&d, id->secret_key, CDB_IDENTITY_SECKEY_SIZE);

    if (ret == 0) {
        /* Deterministic ECDSA signature (RFC 6979). */
        ret = mbedtls_ecdsa_sign_det_ext(&grp, &r, &s, &d, hash, CDB_CRYPTO_HASH_SIZE,
                                         MBEDTLS_MD_SHA256, f_rng, p_rng);
    }

    if (ret == 0) {
        out_sig[0] = CDB_SIG_ALG_ECDSA_P256_SHA256; /* self-describing tag */
        ret = mbedtls_mpi_write_binary(&r, out_sig + CDB_SIG_TAG_SIZE, 32);
        if (ret == 0)
            ret = mbedtls_mpi_write_binary(&s, out_sig + CDB_SIG_TAG_SIZE + 32, 32);
    }

    mbedtls_mpi_free(&d);
    mbedtls_mpi_free(&s);
    mbedtls_mpi_free(&r);
    mbedtls_ecp_group_free(&grp);
    cdb_crypto_wipe(hash, sizeof(hash));

    if (ret != 0)
        return CDB_E_CORRUPT;
    *out_sig_len = CDB_SIG_TAG_SIZE + CDB_SIGNATURE_SIZE;
    return CDB_OK;
}

size_t cdb_sig_blob_size(cdb_sig_alg alg)
{
    return alg == CDB_SIG_ALG_ECDSA_P256_SHA256 ? CDB_SIG_TAG_SIZE + CDB_SIGNATURE_SIZE : 0u;
}

cdb_status cdb_identity_sign(const cdb_identity *id, const void *msg, size_t msg_len,
                             uint8_t out_sig[CDB_SIG_MAX_SIZE], size_t *out_sig_len)
{
    return identity_sign_rng(id, msg, msg_len, out_sig, out_sig_len, platform_entropy_rng, NULL);
}

cdb_status cdb_identity_sign_env(const cdb_env *env, const cdb_identity *id, const void *msg,
                                 size_t msg_len, uint8_t out_sig[CDB_SIG_MAX_SIZE],
                                 size_t *out_sig_len)
{
    if (env == NULL || env->ops == NULL || env->ops->random == NULL)
        return CDB_E_SECURITY; /* fail closed: no env RNG */
    return identity_sign_rng(id, msg, msg_len, out_sig, out_sig_len, env_f_rng, (void *)env);
}

cdb_status cdb_identity_verify(const uint8_t public_key[CDB_IDENTITY_PUBKEY_SIZE], const void *msg,
                               size_t msg_len, const uint8_t *sig, size_t sig_len)
{
    mbedtls_ecp_group grp;
    mbedtls_ecp_point Q;
    mbedtls_mpi r, s;
    uint8_t hash[CDB_CRYPTO_HASH_SIZE];
    cdb_status status;
    int ret;

    if (public_key == NULL || sig == NULL || (msg_len > 0 && msg == NULL))
        return CDB_E_INVALID_ARG;
    /* Self-describing tag (spec 12.5, ADR-0020): read and validate the
     * algorithm and body length before dispatch. An unknown tag or a length
     * that disagrees with the tag is unverifiable and fails closed. */
    if (sig_len < CDB_SIG_TAG_SIZE)
        return CDB_E_CORRUPT;
    if (sig[0] != CDB_SIG_ALG_ECDSA_P256_SHA256)
        return CDB_E_CORRUPT; /* unknown signature algorithm */
    if (sig_len != CDB_SIG_TAG_SIZE + CDB_SIGNATURE_SIZE)
        return CDB_E_CORRUPT; /* wrong body length for this algorithm */

    status = cdb_crypto_sha256(msg, msg_len, hash);
    if (status != CDB_OK)
        return status;

    mbedtls_ecp_group_init(&grp);
    mbedtls_ecp_point_init(&Q);
    mbedtls_mpi_init(&r);
    mbedtls_mpi_init(&s);

    ret = mbedtls_ecp_group_load(&grp, MBEDTLS_ECP_DP_SECP256R1);
    if (ret == 0)
        ret = mbedtls_ecp_point_read_binary(&grp, &Q, public_key, CDB_IDENTITY_PUBKEY_SIZE);
    if (ret == 0)
        ret = mbedtls_mpi_read_binary(&r, sig + CDB_SIG_TAG_SIZE, 32);
    if (ret == 0)
        ret = mbedtls_mpi_read_binary(&s, sig + CDB_SIG_TAG_SIZE + 32, 32);

    if (ret == 0)
        ret = mbedtls_ecdsa_verify(&grp, hash, CDB_CRYPTO_HASH_SIZE, &Q, &r, &s);

    mbedtls_mpi_free(&s);
    mbedtls_mpi_free(&r);
    mbedtls_ecp_point_free(&Q);
    mbedtls_ecp_group_free(&grp);

    return ret == 0 ? CDB_OK : CDB_E_CORRUPT;
}
