/* Order-preserving key encoding (spec 14.8.4). */
#include <string.h>

#include "combolite/cdb_value.h"
#include "cdb_endian.h"
#include "cdb_key.h"
#include "cdb_perf.h"

#ifdef CDB_PERF_COUNTERS
#include <stdlib.h> /* getenv: perf-gate chaos lever (bench/gate only) */
/* TU-local work counters for the cdb_key hot path (#107 slice 1). Caller-/TU-owned
 * POD, no heap; present only under the bench/gate flag, so the shipped embeddable
 * build carries neither the counters nor the accessors. */
static cdb_perf_counters g_key_pc;

const cdb_perf_counters *cdb_key_perf_read(void)
{
    return &g_key_pc;
}

void cdb_key_perf_reset(void)
{
    memset(&g_key_pc, 0, sizeof g_key_pc);
}
#endif

void cdb_key_init(cdb_key_builder *k, uint8_t *buf, size_t cap)
{
    k->buf = buf;
    k->cap = cap;
    k->len = 0;
    k->error = buf == NULL && cap ? CDB_E_INVALID_ARG : CDB_OK;
}

/* Checks n more bytes fit; sets the sticky error if not, so a key that did
 * not fit is never used half-built. */
static cdb_status room(cdb_key_builder *k, size_t n)
{
    if (k->error != CDB_OK)
        return k->error;
    if (n > k->cap - k->len) {
        k->error = CDB_E_BUFFER_TOO_SMALL;
        return k->error;
    }
    return CDB_OK;
}

/* Writes the type-rank byte after reserving room for it and the `more`
 * bytes the component will add, so a component is written whole or not
 * at all. */
static cdb_status put_rank(cdb_key_builder *k, unsigned rank, size_t more)
{
    cdb_status s = room(k, 1 + more);
    if (s == CDB_OK) {
        k->buf[k->len++] = (uint8_t)rank;
        CDB_PERF_INC(&g_key_pc, key_build_bytes, 1); /* #107: one rank byte written */
    }
    return s;
}

/* Writes 8 bytes big-endian. Room must already be reserved. Signed values
 * are passed with their sign bit flipped by the caller, which turns signed
 * order into unsigned (memcmp) order. */
static void put_u64(cdb_key_builder *k, uint64_t v)
{
    cdb_store_u64(k->buf + k->len, v, CDB_ORDER_BIG);
    k->len += 8;
}

cdb_status cdb_key_null(cdb_key_builder *k)
{
    return put_rank(k, CDB_KEY_RANK_NULL, 0);
}

cdb_status cdb_key_bool(cdb_key_builder *k, int v)
{
    return put_rank(k, v ? CDB_KEY_RANK_TRUE : CDB_KEY_RANK_FALSE, 0);
}

cdb_status cdb_key_int(cdb_key_builder *k, int64_t v)
{
    cdb_status s = put_rank(k, CDB_KEY_RANK_INT, 8);
    if (s == CDB_OK)
        put_u64(k, (uint64_t)v ^ UINT64_C(0x8000000000000000));
    return s;
}

cdb_status cdb_key_f64(cdb_key_builder *k, double v)
{
    uint64_t bits;
    cdb_status s = put_rank(k, CDB_KEY_RANK_FLOAT, 8);
    if (s != CDB_OK)
        return s;
    memcpy(&bits, &v, sizeof bits);
    if ((bits & UINT64_C(0x7FF0000000000000)) == UINT64_C(0x7FF0000000000000)
        && (bits & UINT64_C(0x000FFFFFFFFFFFFF)) != 0)
        bits = UINT64_C(0x7FF8000000000000); /* one NaN */
    if (bits == UINT64_C(0x8000000000000000))
        bits = 0; /* -0 == +0 */
    /* Negative: invert everything (larger magnitude sorts lower).
     * Positive: set the sign bit (sorts above every negative). */
    bits = (bits & UINT64_C(0x8000000000000000)) ? ~bits : bits | UINT64_C(0x8000000000000000);
    put_u64(k, bits);
    return CDB_OK;
}

/* DECIMAL (spec 14.8.4, ADR-0009). The classic order-preserving decimal
 * scheme: a sign-class prefix (negative < zero < positive), then for a
 * non-zero value a body built from |value| -- a biased adjusted exponent
 * (the power-of-ten position of the most-significant digit) followed by the
 * significand, one byte per digit, terminated. A value < 1 has a negative
 * adjusted exponent, whose length and magnitude bytes are bit-complemented so
 * that a smaller number (larger |exponent|) sorts lower. For a negative value
 * the whole body is bit-complemented, the same "larger magnitude sorts lower"
 * trick cdb_key_int/cdb_key_f64 use for negatives.
 *
 * The adjusted exponent is scale-invariant and trailing significand zeros are
 * stripped, so equal values with different scales (1.0, 1.00, 10e-1) encode to
 * identical bytes. Arbitrary precision: the significand is a digit run, not a
 * fixed-width integer, so |unscaled| is not limited to 10^38.
 *
 * Bounds are fixed and checked up front; the whole key is reserved before any
 * byte is written (put_rank), so an over-long decimal fails closed with
 * CDB_E_BUFFER_TOO_SMALL and never leaves a truncated, mis-ordered key. */
enum {
    /* Largest unscaled magnitude accepted, in bytes. 256 bytes is ~617
     * decimal digits -- already far past any key buffer, so anything larger
     * cannot fit a key and is rejected as CDB_E_BUFFER_TOO_SMALL. */
    DEC_MAG_MAX = 256,
    /* ceil(DEC_MAG_MAX * 8 * log10(2)) rounded up; the most decimal digits a
     * DEC_MAG_MAX-byte magnitude can have. */
    DEC_DIG_MAX = 640,
    /* sign(1) + exp_sign(1) + exp_len(1) + exp_mag(8) + significand + term(1). */
    DEC_OUT_MAX = DEC_DIG_MAX + 12
};

cdb_status cdb_key_decimal(cdb_key_builder *k, uint64_t scale, const uint8_t *unscaled_be,
                           size_t unscaled_len)
{
    uint8_t mag[DEC_MAG_MAX];    /* working magnitude, base 256, big-endian */
    uint8_t dig[DEC_DIG_MAX];    /* decimal digits, least-significant first */
    uint8_t out[DEC_OUT_MAX];    /* assembled component, after the rank byte */
    size_t ndig = 0, out_len, body_start, low, i;
    uint64_t exp_mag;
    int negative, exp_neg, nonzero, allzero;
    cdb_status s;

    if (k->error != CDB_OK)
        return k->error;
    /* Canonical is the caller's contract (spec 14.6.5). A non-canonical or
     * null unscaled integer is rejected before anything is encoded. */
    if (unscaled_be == NULL || !cdb_value_decimal_is_canonical(unscaled_be, unscaled_len))
        return k->error = CDB_E_INVALID_ARG;
    if (unscaled_len > (size_t)DEC_MAG_MAX)
        return k->error = CDB_E_BUFFER_TOO_SMALL;

    /* Magnitude = |unscaled|. Negative inputs are two's-complement negated in
     * place (invert then add one, big-endian carry). Canonical input negates
     * within its own length, so no byte is lost. */
    negative = (unscaled_be[0] & 0x80u) != 0;
    memcpy(mag, unscaled_be, unscaled_len);
    if (negative) {
        unsigned carry = 1;
        for (i = unscaled_len; i-- > 0;) {
            unsigned vv = (unsigned)(uint8_t)~mag[i] + carry;
            mag[i] = (uint8_t)vv;
            carry = vv >> 8;
        }
    }

    /* Base-256 magnitude to decimal digits by repeated division by ten; each
     * remainder is the next least-significant digit. Stops at zero, so the
     * most-significant digit is non-zero (no leading zeros). */
    allzero = 1;
    for (i = 0; i < unscaled_len; i++)
        allzero &= mag[i] == 0;
    nonzero = !allzero;
    while (nonzero) {
        unsigned rem = 0, all0 = 1;
        for (i = 0; i < unscaled_len; i++) {
            unsigned cur = (rem << 8) | mag[i];
            mag[i] = (uint8_t)(cur / 10u);
            rem = cur % 10u;
            all0 &= mag[i] == 0;
        }
        dig[ndig++] = (uint8_t)rem; /* ndig <= DEC_DIG_MAX by construction */
        if (all0)
            nonzero = 0;
    }

    /* Zero: a single sign-class byte, between every negative and positive key.
     * Any scale of zero collapses here, so 0, 0.0 and 0.00 share one key. */
    if (ndig == 0) {
        if ((s = put_rank(k, CDB_KEY_RANK_DECIMAL, 1)) != CDB_OK)
            return s;
        k->buf[k->len++] = 0x01u;
        return CDB_OK;
    }

    /* Adjusted exponent = position of the most-significant digit =
     * (ndig - 1) - scale. Scale-invariant: padding trailing zeros raises ndig
     * and scale together, leaving it unchanged. Computed as a sign plus a
     * uint64 magnitude, choosing the subtraction direction so neither side
     * underflows. */
    {
        uint64_t e_pos = (uint64_t)(ndig - 1);
        if (scale <= e_pos) {
            exp_neg = 0;
            exp_mag = e_pos - scale;
        } else {
            exp_neg = 1;
            exp_mag = scale - e_pos;
        }
    }

    out_len = 0;
    out[out_len++] = negative ? 0x00u : 0x02u; /* sign class */
    body_start = out_len;
    out[out_len++] = exp_neg ? 0x01u : 0x02u; /* exponent sign: neg sorts below */
    {
        uint8_t em[8];
        unsigned l = 0;
        uint64_t t = exp_mag;
        while (t != 0) {
            em[l++] = (uint8_t)(t & 0xFFu);
            t >>= 8;
        }
        /* Length byte then big-endian magnitude. For a negative exponent both
         * are bit-complemented so larger |exponent| (a smaller value) sorts
         * lower. */
        out[out_len++] = exp_neg ? (uint8_t)~(uint8_t)l : (uint8_t)l;
        while (l-- > 0) {
            uint8_t b = em[l];
            out[out_len++] = exp_neg ? (uint8_t)~b : b;
        }
    }

    /* Significand, most-significant digit first, trailing zeros stripped (they
     * are already captured by the adjusted exponent, so stripping them keeps
     * equal values byte-identical). One byte per digit, value digit+1, so the
     * 0x00 terminator sorts below every digit and a shorter significand sorts
     * before a longer one that extends it. */
    low = 0;
    while (low < ndig && dig[low] == 0)
        low++;
    for (i = ndig; i-- > low;)
        out[out_len++] = (uint8_t)(dig[i] + 1u);
    out[out_len++] = 0x00u;

    /* Negative value: complement the whole body so larger magnitude sorts
     * lower. The sign-class byte is left as-is. */
    if (negative)
        for (i = body_start; i < out_len; i++)
            out[i] = (uint8_t)~out[i];

    if ((s = put_rank(k, CDB_KEY_RANK_DECIMAL, out_len)) != CDB_OK)
        return s;
    memcpy(k->buf + k->len, out, out_len);
    k->len += out_len;
    return CDB_OK;
}

cdb_status cdb_key_timestamp(cdb_key_builder *k, int64_t ticks)
{
    cdb_status s = put_rank(k, CDB_KEY_RANK_TIMESTAMP, 8);
    if (s == CDB_OK)
        put_u64(k, (uint64_t)ticks ^ UINT64_C(0x8000000000000000));
    return s;
}

/* Strings and binary: each 00 byte becomes 00 FF, then 00 00 ends the
 * component. Since 00 00 sorts below 00 FF and below any other byte, a
 * shorter string sorts before a longer one it prefixes, and the end of the
 * component cannot be confused with its contents. Zeros are counted first
 * so the exact size can be reserved. */
static cdb_status put_escaped(cdb_key_builder *k, unsigned rank, const uint8_t *p, size_t len)
{
    size_t zeros = 0, i;
    cdb_status s;
    for (i = 0; i < len; i++)
        zeros += p[i] == 0;
    if (len > SIZE_MAX - zeros - 3)
        return k->error = CDB_E_OVERFLOW;
    if ((s = put_rank(k, rank, len + zeros + 2)) != CDB_OK)
        return s;
    for (i = 0; i < len; i++) {
        k->buf[k->len++] = p[i];
        if (p[i] == 0)
            k->buf[k->len++] = 0xFF;
    }
    k->buf[k->len++] = 0;
    k->buf[k->len++] = 0;
    CDB_PERF_INC(&g_key_pc, key_build_bytes, len + zeros + 2u); /* #107: body + 2 terminators */
#ifdef CDB_PERF_COUNTERS
    if (getenv("CDB_PERF_CHAOS") != NULL) {
        size_t cz;
        for (cz = 0; cz < len; cz++)
            CDB_PERF_INC(&g_key_pc, key_build_bytes, 1); /* chaos lever: inflate work -> gate RED */
    }
#endif
    return CDB_OK;
}

cdb_status cdb_key_string(cdb_key_builder *k, const char *s, size_t len)
{
    if (s == NULL && len)
        return k->error = CDB_E_INVALID_ARG;
    return put_escaped(k, CDB_KEY_RANK_STRING, (const uint8_t *)s, len);
}

cdb_status cdb_key_binary(cdb_key_builder *k, const void *data, size_t len)
{
    if (data == NULL && len)
        return k->error = CDB_E_INVALID_ARG;
    return put_escaped(k, CDB_KEY_RANK_BINARY, (const uint8_t *)data, len);
}

/* COLLATED string (ADR-0009 slice S4): key the application's collation sort key
 * ("active key", spec 6.2) byte-wise under CDB_KEY_RANK_COLLATED. Reusing
 * put_escaped verbatim gives the same self-delimiting, prefix-safe, 00-escaping,
 * fail-closed-on-over-long discipline as cdb_key_string -- only the rank byte
 * (0x54, its own ordered domain) differs, so the memcmp order of two collated
 * keys is the byte order of the application's sort keys, NOT raw UTF-8. The
 * sort key defines the order; the core never interprets a locale (no ICU
 * dependency). The display string is keyed nowhere -- it lives at the value
 * layer and is returned on read. A NULL sort key with a nonzero length is
 * CDB_E_INVALID_ARG (mirroring cdb_key_string); the value layer additionally
 * requires a non-empty sort key. The built-in default collation (S5) is
 * deferred. */
cdb_status cdb_key_collated(cdb_key_builder *k, const uint8_t *sortkey, size_t len)
{
    if (sortkey == NULL && len)
        return k->error = CDB_E_INVALID_ARG;
    return put_escaped(k, CDB_KEY_RANK_COLLATED, sortkey, len);
}

cdb_status cdb_key_ref(cdb_key_builder *k, uint64_t store_id, uint64_t entry_id)
{
    cdb_status s = put_rank(k, CDB_KEY_RANK_REF, 16);
    if (s == CDB_OK) {
        put_u64(k, store_id);
        put_u64(k, entry_id);
    }
    return s;
}

/* Writes one literal byte after reserving room for it; sticky on failure, so a
 * composite sub-key is never left half-built. Used for the 0x00 end marker that
 * closes an array or object component. */
static cdb_status put_byte(cdb_key_builder *k, uint8_t b)
{
    cdb_status s = room(k, 1);
    if (s == CDB_OK)
        k->buf[k->len++] = b;
    return s;
}

/* Bits per vector element for the equality key (ADR-0009 slice S3), mirroring
 * the value layer's vector_elem_size_bits. 0 marks an unknown element type, so
 * put_vector can fail closed rather than emit a key of an undefined width. */
static size_t vector_elem_bits(cdb_vector_elem elem)
{
    switch (elem) {
    case CDB_VEC_F32: return 32;
    case CDB_VEC_F16:
    case CDB_VEC_BF16: return 16;
    case CDB_VEC_I8: return 8;
    case CDB_VEC_BINARY: return 1;
    }
    return 0;
}

/* Bytes the canonical data of `dims` elements of `elem` occupies, re-derived
 * here (not trusted from the value layer -- defence in depth at the key
 * boundary) with overflow-checked arithmetic (CWE-190). Returns 0 for an
 * unknown element type, an empty vector (dims == 0), or a byte length that
 * would overflow size_t; put_vector treats every 0 result as malformed and
 * fails closed. */
static size_t vector_data_bytes(cdb_vector_elem elem, uint64_t dims)
{
    size_t bits = vector_elem_bits(elem);
    if (bits == 0 || dims == 0)
        return 0;
    if (bits == 1)
        return dims > (uint64_t)SIZE_MAX - 7u ? 0 : (size_t)((dims + 7u) / 8u);
    if (dims > (uint64_t)(SIZE_MAX / (bits / 8u)))
        return 0;
    return (size_t)dims * (bits / 8u);
}

/* VECTOR equality leaf (ADR-0009 slice S3): the single source of the vector key
 * for both cdb_key_vector and a VECTOR nested in an ARRAY/OBJECT (encode_value).
 * Emits CDB_KEY_RANK_VECTOR, the 1-byte element-type tag, the 8-byte big-endian
 * dims, then the canonical element data copied verbatim -- the (elem, dims) tag
 * makes two different-type/dims vectors with the same data bytes key
 * differently, and the verbatim canonical data makes two EQUAL vectors key
 * byte-identically (the value layer already collapsed +0.0/-0.0 and every NaN).
 *
 * This is an exact-match / unique / dedup key only; the memcmp order of two
 * distinct vectors is arbitrary-but-stable, NOT similarity (header + ADR).
 *
 * Fails closed with no partial key: an unknown element type or a dims that does
 * not re-derive (overflow-checked) to the stored data_len (or a NULL data
 * pointer) is CDB_E_INVALID_ARG; put_rank reserves the whole key up front, so an
 * over-long vector is CDB_E_BUFFER_TOO_SMALL with nothing written. The data is
 * already canonical, so it is never re-canonicalised here. */
static cdb_status put_vector(cdb_key_builder *k, const cdb_value *v)
{
    cdb_vector_elem elem = v->as.vector.elem;
    uint64_t dims = v->as.vector.dims;
    size_t data_len = v->as.vector.data_len;
    size_t expect;
    cdb_status s;

    if (k->error != CDB_OK)
        return k->error;
    if (vector_elem_bits(elem) == 0)
        return k->error = CDB_E_INVALID_ARG;
    expect = vector_data_bytes(elem, dims);
    if (expect == 0 || expect != data_len || v->as.vector.data == NULL)
        return k->error = CDB_E_INVALID_ARG;
    /* The reserved length is rank(1, via put_rank) + elem(1) + dims(8) + data.
     * Guard the addition so a near-SIZE_MAX data_len cannot wrap the reserve
     * into a small value that room() would wrongly accept. */
    if (data_len > SIZE_MAX - 9u)
        return k->error = CDB_E_BUFFER_TOO_SMALL;
    if ((s = put_rank(k, CDB_KEY_RANK_VECTOR, 1u + 8u + data_len)) != CDB_OK)
        return s;
    k->buf[k->len++] = (uint8_t)elem;
    put_u64(k, dims);
    memcpy(k->buf + k->len, v->as.vector.data, data_len);
    k->len += data_len;
    return CDB_OK;
}

/* Composite key encoding (ADR-0009 slice S2). A single recursive dispatcher is
 * the one source of element/field encoding, shared by cdb_key_array,
 * cdb_key_object and every nested level, so scalar handling cannot diverge
 * between the top level and a nested one.
 *
 * Scalars emit their existing rank-tagged, self-delimiting sub-key. A container
 * emits its rank byte, then every element (array) or field-sub-key + value
 * (object) in order, then a 0x00 end marker. Because 0x00 sorts below every
 * rank byte (all >= 0x10) and below the integer field-key rank (0x30), the end
 * marker is a universal below-all terminator: a prefix composite sorts before
 * any composite that extends it, and element-wise memcmp order equals element
 * order. Objects iterate in ascending field-ID (canonical) order, so two
 * objects with the same contents key byte-identical regardless of declared
 * order.
 *
 * A VECTOR element keys via its equality sub-key (put_vector, slice S3); the
 * only non-indexable leaves left are a blob ref and an unknown variable tag.
 *
 * Fails closed with no usable partial key: the depth guard at each container
 * entry returns CDB_E_DEPTH; a non-indexable leaf (blob ref, unknown tag) or a
 * malformed/un-iterable value sets CDB_E_INVALID_ARG; an over-long key sets
 * CDB_E_BUFFER_TOO_SMALL through room(). Every error is sticky, so once one is
 * set every later call no-ops and the caller discards the key. */
static cdb_status encode_value(cdb_key_builder *k, const cdb_value *v, cdb_byte_order order,
                               unsigned depth)
{
    cdb_status s;
    if (k->error != CDB_OK)
        return k->error;
    switch (v->type) {
    case CDB_TYPE_NULL: return cdb_key_null(k);
    case CDB_TYPE_BOOL: return cdb_key_bool(k, v->as.boolean);
    case CDB_TYPE_INT: return cdb_key_int(k, v->as.i64);
    case CDB_TYPE_F64: return cdb_key_f64(k, v->as.f64);
    case CDB_TYPE_F32: return cdb_key_f64(k, (double)v->as.f32);
    case CDB_TYPE_DECIMAL:
        return cdb_key_decimal(k, v->as.decimal.scale, v->as.decimal.unscaled,
                               v->as.decimal.unscaled_len);
    case CDB_TYPE_TIMESTAMP: return cdb_key_timestamp(k, v->as.ts.ticks);
    case CDB_TYPE_REF: return cdb_key_ref(k, v->as.ref.store_id, v->as.ref.entry_id);
    case CDB_TYPE_STRING: return cdb_key_string(k, (const char *)v->payload, v->payload_len);
    case CDB_TYPE_BINARY: return cdb_key_binary(k, v->payload, v->payload_len);
    case CDB_TYPE_VECTOR: return put_vector(k, v);
    case CDB_TYPE_ARRAY: {
        cdb_value_iter it;
        cdb_value item;
        int done;
        if (depth >= CDB_KEY_MAX_DEPTH)
            return k->error = CDB_E_DEPTH;
        if ((s = put_rank(k, CDB_KEY_RANK_ARRAY, 0)) != CDB_OK)
            return s;
        if (cdb_value_array_iter(v, order, &it) != CDB_OK)
            return k->error = CDB_E_INVALID_ARG;
        for (;;) {
            if (cdb_value_array_next(&it, &item, &done) != CDB_OK)
                return k->error = CDB_E_INVALID_ARG;
            if (done)
                break;
            if ((s = encode_value(k, &item, order, depth + 1u)) != CDB_OK)
                return s;
        }
        return put_byte(k, 0x00u);
    }
    case CDB_TYPE_OBJECT: {
        cdb_value_iter it;
        cdb_value val;
        uint64_t field_id;
        int done;
        if (depth >= CDB_KEY_MAX_DEPTH)
            return k->error = CDB_E_DEPTH;
        if ((s = put_rank(k, CDB_KEY_RANK_OBJECT, 0)) != CDB_OK)
            return s;
        if (cdb_value_object_iter(v, order, &it) != CDB_OK)
            return k->error = CDB_E_INVALID_ARG;
        for (;;) {
            if (cdb_value_object_next(&it, &field_id, &val, &done) != CDB_OK)
                return k->error = CDB_E_INVALID_ARG;
            if (done)
                break;
            /* Field IDs are schema-assigned and bounded well below 2^63, so the
             * cast is value-preserving and cdb_key_int stays monotonic in the
             * field ID; its rank byte (0x30) also keeps the field sub-key above
             * the 0x00 end marker (the empty-object prefix case). */
            if ((s = cdb_key_int(k, (int64_t)field_id)) != CDB_OK)
                return s;
            if ((s = encode_value(k, &val, order, depth + 1u)) != CDB_OK)
                return s;
        }
        return put_byte(k, 0x00u);
    }
    default:
        /* A blob ref or an unknown variable tag: no indexable leaf key,
         * rejected the same as the scalar gate. VECTOR is handled above (slice
         * S3), so this no longer rejects it. */
        return k->error = CDB_E_INVALID_ARG;
    }
}

cdb_status cdb_key_array(cdb_key_builder *k, const cdb_value *array, cdb_byte_order order)
{
    size_t start;
    cdb_status s;
    if (k->error != CDB_OK)
        return k->error;
    if (array == NULL || array->type != CDB_TYPE_ARRAY)
        return k->error = CDB_E_INVALID_ARG;
    /* Honour the header contract: on any failure (over-deep, over-long,
     * non-indexable leaf) leave NO partial key -- the incremental encoder may
     * have appended sub-keys before the fault, so roll the length back. The
     * sticky error stays set. */
    start = k->len;
    s = encode_value(k, array, order, 0u);
    if (s != CDB_OK)
        k->len = start;
    return s;
}

cdb_status cdb_key_object(cdb_key_builder *k, const cdb_value *object, cdb_byte_order order)
{
    size_t start;
    cdb_status s;
    if (k->error != CDB_OK)
        return k->error;
    if (object == NULL || object->type != CDB_TYPE_OBJECT)
        return k->error = CDB_E_INVALID_ARG;
    start = k->len;
    s = encode_value(k, object, order, 0u);
    if (s != CDB_OK)
        k->len = start; /* no partial key on failure (header contract) */
    return s;
}

cdb_status cdb_key_vector(cdb_key_builder *k, const cdb_value *vec)
{
    size_t start;
    cdb_status s;
    if (k->error != CDB_OK)
        return k->error;
    if (vec == NULL || vec->type != CDB_TYPE_VECTOR)
        return k->error = CDB_E_INVALID_ARG;
    /* put_vector reserves the whole key before writing, so a failure never
     * leaves a partial key; roll k->len back anyway to mirror cdb_key_array/
     * cdb_key_object and honour the header's no-partial-key contract. */
    start = k->len;
    s = put_vector(k, vec);
    if (s != CDB_OK)
        k->len = start;
    return s;
}

cdb_status cdb_key_u64(cdb_key_builder *k, uint64_t v)
{
    cdb_status s = room(k, 8);
    if (s == CDB_OK)
        put_u64(k, v);
    return s;
}

int cdb_key_compare(const uint8_t *a, size_t alen, const uint8_t *b, size_t blen)
{
    size_t n = alen < blen ? alen : blen;
    int c = n ? memcmp(a, b, n) : 0;
    CDB_PERF_INC(&g_key_pc, key_cmp_bytes, n); /* #107: bytes this compare examined */
    if (c != 0)
        return c < 0 ? -1 : 1;
    return alen < blen ? -1 : alen > blen ? 1 : 0;
}
