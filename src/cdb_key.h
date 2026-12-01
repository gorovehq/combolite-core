/* Order-preserving key encoding (spec 14.8.4).
 *
 * Index keys are byte strings whose memcmp order is the natural order of the
 * values they encode. Each component starts with a type-rank byte, so values
 * of different types sort predictably (null < booleans < integers < floats <
 * timestamps < strings < binary < references). Composite keys are the
 * concatenation of their components. Strings use binary (UTF-8 byte) order;
 * language-aware collation comes later (spec 14.8.5).
 *
 * #40 FR5 (documented deferrals, not defects): a plain string key
 * (cdb_key_string) sorts by raw UTF-8 byte order only, so ordering of accented
 * or case-varying text is byte-order, not dictionary order.
 *
 * ADR-0009 slice S4 adds language-aware ordering through application "active
 * keys" (spec 6.2, 14.8.5): the application precomputes a collation sort key
 * (via its own ICU/CLDR) and cdb_key_collated keys those opaque bytes under
 * CDB_KEY_RANK_COLLATED. The order is the sort key's byte order, which can
 * legitimately differ from raw UTF-8 -- the core stores and memcmp-compares the
 * bytes and knows no locale, so there is no ICU dependency in the embeddable
 * core. A built-in default collation (a bundled DUCET/CLDR subset behind a
 * feature flag) is DEFERRED to a later slice (S5); it is not built here. */
#ifndef CDB_KEY_H
#define CDB_KEY_H

#include <stddef.h>
#include <stdint.h>

#include "combolite/cdb_common.h"
#include "combolite/cdb_value.h"

#define CDB_KEY_RANK_NULL 0x10u
#define CDB_KEY_RANK_FALSE 0x20u
#define CDB_KEY_RANK_TRUE 0x21u
#define CDB_KEY_RANK_INT 0x30u
#define CDB_KEY_RANK_DECIMAL 0x34u
#define CDB_KEY_RANK_FLOAT 0x38u
#define CDB_KEY_RANK_TIMESTAMP 0x40u
#define CDB_KEY_RANK_STRING 0x50u
/* Collated string EQUALITY-AND-ORDER rank (ADR-0009 slice S4). Strictly between
 * STRING (0x50) and BINARY (0x58), so collated strings form their own ordered
 * domain. The key is the application-supplied collation sort key ("active key",
 * spec 6.2) escaped exactly like a plain string (00 -> 00 FF, 00 00 terminator),
 * so its memcmp order is whatever order the application's sort key defines --
 * which can differ from raw UTF-8 byte order. The built-in default collation
 * (S5) is deferred. */
#define CDB_KEY_RANK_COLLATED 0x54u
#define CDB_KEY_RANK_BINARY 0x58u
#define CDB_KEY_RANK_REF 0x60u
/* Composite ranks (ADR-0009 slice S2). Placed after every scalar rank (REF
 * 0x60), so a composite column sorts after all scalars. An ARRAY/OBJECT
 * component is a rank byte, then each element/field emitted as its own
 * rank-tagged, self-delimiting sub-key in order, then a 0x00 end marker.
 * Because 0x00 sorts below every rank byte (all >= 0x10), the end marker is a
 * universal "below all" terminator: a prefix array/object sorts before any
 * extension of it, and element-wise memcmp order equals element order. */
#define CDB_KEY_RANK_ARRAY 0x68u
#define CDB_KEY_RANK_OBJECT 0x70u

/* Vector EQUALITY rank (ADR-0009 slice S3). Placed after OBJECT (0x70), so a
 * vector column sorts after all scalars and composites; no existing rank is
 * renumbered. A vector has NO meaningful total order, so this is an
 * exact-match / uniqueness / dedup key ONLY -- NOT a range or similarity key.
 * The key is the rank byte, the 1-byte element-type tag (cdb_vector_elem), the
 * 8-byte big-endian dims, then the canonical element DATA bytes verbatim. Two
 * vectors that are EQUAL (same elem, same dims, same canonical data -- which
 * already collapses +0.0/-0.0 and every NaN to one form at the value layer)
 * produce BYTE-IDENTICAL keys; any difference in elem, dims, or a single
 * element byte produces a different key. The (elem, dims) tag is mandatory so a
 * vector never collides with a different-element-type-or-dims vector that
 * happens to share data bytes. The memcmp order of two DISTINCT vectors is
 * arbitrary-but-stable (their canonical-byte order), and MUST NOT be read as
 * similarity: a vector range scan is meaningless -- use the vector/ANN index
 * for nearest-neighbour. Language-aware collation landed in slice S4
 * (cdb_key_collated / CDB_KEY_RANK_COLLATED). */
#define CDB_KEY_RANK_VECTOR 0x78u

/* Recursion cap when building a composite key. Stricter than
 * CDB_VALUE_MAX_DEPTH (32) so key building fails closed earlier than value
 * decoding, keeping the C stack bounded on a microcontroller. Over-deep
 * nesting fails with CDB_E_DEPTH and no partial key. */
#define CDB_KEY_MAX_DEPTH 16u

/* Appends components to a caller buffer. Errors are sticky: after the
 * first failure (CDB_E_BUFFER_TOO_SMALL, CDB_E_INVALID_ARG) every call
 * returns it and adds nothing, so a sequence can be checked once at the end
 * through k.error. */
typedef struct cdb_key_builder {
    uint8_t *buf;
    size_t cap;
    size_t len;
    cdb_status error;
} cdb_key_builder;

void cdb_key_init(cdb_key_builder *k, uint8_t *buf, size_t cap);
cdb_status cdb_key_null(cdb_key_builder *k);
cdb_status cdb_key_bool(cdb_key_builder *k, int v);
cdb_status cdb_key_int(cdb_key_builder *k, int64_t v);
/* All NaNs encode as one value that sorts after +infinity; -0 encodes as +0. */
cdb_status cdb_key_f64(cdb_key_builder *k, double v);
/* Order-preserving, scale-normalised key for a DECIMAL whose numeric value is
 * unscaled * 10^(-scale). unscaled_be is the unscaled integer in shortest
 * big-endian two's complement (canonical, per cdb_value_decimal_is_canonical).
 * The key is value-based: two decimals of equal value encode to identical
 * bytes regardless of scale (1.0 == 1.00 == 10e-1), and memcmp order matches
 * numeric order across the full signed range at any precision (not limited to
 * compact |unscaled| < 10^38). Rejects non-canonical input with
 * CDB_E_INVALID_ARG; fails closed with CDB_E_BUFFER_TOO_SMALL and no partial
 * key when the key would exceed the builder buffer (spec 14.8.4, ADR-0009). */
cdb_status cdb_key_decimal(cdb_key_builder *k, uint64_t scale, const uint8_t *unscaled_be,
                           size_t unscaled_len);
cdb_status cdb_key_timestamp(cdb_key_builder *k, int64_t ticks);
/* Zero bytes are escaped (00 -> 00 FF) and the component ends with 00 00,
 * so a string sorts before any longer string it prefixes. */
cdb_status cdb_key_string(cdb_key_builder *k, const char *s, size_t len);
cdb_status cdb_key_binary(cdb_key_builder *k, const void *data, size_t len);
/* Order-preserving key for a COLLATED string (ADR-0009 slice S4). sortkey is the
 * application-computed collation sort key (the "active key", spec 6.2); its bytes
 * are escaped (00 -> 00 FF) and the component ends with 00 00 under
 * CDB_KEY_RANK_COLLATED, exactly as cdb_key_string, so a sort key that is a
 * prefix of another sorts before it and an embedded 0x00 does not truncate the
 * key. The resulting memcmp order IS the order the application's sort key
 * defines, which can differ from raw UTF-8 order -- the core keys the bytes and
 * knows no locale. The DISPLAY string is NOT keyed; it is stored at the value
 * layer (cdb_value_write_collated_string) and returned on read. A NULL sortkey
 * with a nonzero length is CDB_E_INVALID_ARG; an over-long sort key fails closed
 * with CDB_E_BUFFER_TOO_SMALL and no partial key (put_rank reserves the whole
 * component first). The built-in default collation (S5) is deferred. */
cdb_status cdb_key_collated(cdb_key_builder *k, const uint8_t *sortkey, size_t len);
cdb_status cdb_key_ref(cdb_key_builder *k, uint64_t store_id, uint64_t entry_id);
/* Order-preserving composite key for an ARRAY value (ADR-0009 slice S2). Each
 * element is emitted as its own rank-tagged, self-delimiting sub-key in element
 * order under CDB_KEY_RANK_ARRAY, then a 0x00 end marker, so element-wise
 * memcmp order equals array order and a prefix array sorts before any array
 * that extends it. Nested arrays/objects recurse within CDB_KEY_MAX_DEPTH.
 * Fails closed with no partial key: CDB_E_DEPTH (over-deep), CDB_E_INVALID_ARG
 * (wrong-typed argument, malformed value, or a non-indexable leaf such as a
 * blob reference -- a VECTOR element now keys via its equality sub-key, slice
 * S3), CDB_E_BUFFER_TOO_SMALL (over-long, which the table gate maps to
 * CDB_E_OVERFLOW). The error is sticky, so a sequence can be checked once
 * through k->error. */
cdb_status cdb_key_array(cdb_key_builder *k, const cdb_value *array, cdb_byte_order order);
/* As cdb_key_array for an OBJECT value (ADR-0009 slice S2). Fields are emitted
 * in ascending field-ID order (the canonical stored order), each as a
 * rank-tagged integer field sub-key followed by its value sub-key, under
 * CDB_KEY_RANK_OBJECT, then a 0x00 end marker. Two objects with the same
 * contents in different declared order therefore key byte-identical. Same
 * fail-closed contract as cdb_key_array. */
cdb_status cdb_key_object(cdb_key_builder *k, const cdb_value *object, cdb_byte_order order);
/* EQUALITY key for a VECTOR value (ADR-0009 slice S3). Emits CDB_KEY_RANK_VECTOR,
 * the 1-byte element-type tag, the 8-byte big-endian dims, then the canonical
 * element data bytes copied verbatim from vec->as.vector.data (already canonical
 * at the value layer -- F32 canonical on write, F16/BF16 via
 * cdb_value_half_canonical, BINARY zero-filled, I8 raw -- so this never
 * re-canonicalises). Two EQUAL vectors (same elem, dims, canonical data) key
 * BYTE-IDENTICALLY; any difference in elem, dims, or one element byte keys
 * differently; the (elem, dims) tag prevents a cross-type/dims collision between
 * vectors that share data bytes.
 *
 * This is an exact-match / unique / dedup key ONLY. It gives the B-tree a
 * correct equality key; the relative memcmp order of two DIFFERENT vectors is
 * arbitrary-but-stable (canonical-byte order) and is NOT similarity -- a vector
 * range scan is meaningless, so use the vector/ANN index for nearest-neighbour.
 * cdb_key_compare, the index node format and the B-tree are unchanged. Collation
 * via application active keys landed in slice S4 (cdb_key_collated).
 *
 * Fails closed with NO partial key: CDB_E_INVALID_ARG (wrong-typed argument,
 * unknown element type, or a dims/data-length mismatch -- the length is
 * re-derived with overflow-checked arithmetic and must equal the stored
 * data_len), CDB_E_BUFFER_TOO_SMALL (over-long, which the table gate maps to
 * CDB_E_OVERFLOW). The error is sticky, so a sequence can be checked once
 * through k->error. */
cdb_status cdb_key_vector(cdb_key_builder *k, const cdb_value *vec);
/* Raw big-endian 64-bit suffix, used to make non-unique index keys unique by
 * appending the entry ID (spec 14.8.3). */
cdb_status cdb_key_u64(cdb_key_builder *k, uint64_t v);

/* memcmp order with the shorter key first on a tie. */
int cdb_key_compare(const uint8_t *a, size_t alen, const uint8_t *b, size_t blen);

#ifdef CDB_PERF_COUNTERS
#include "cdb_perf.h"
/* Perf-gate accessors (#107 slice 1), instrumented build only. Return/zero the
 * live TU-local cdb_key work counters (key_build_bytes, key_cmp_bytes). */
const cdb_perf_counters *cdb_key_perf_read(void);
void cdb_key_perf_reset(void);
#endif

#endif
