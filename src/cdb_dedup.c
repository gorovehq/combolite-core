/* Content deduplication index, links and telemetry (spec 1.6, 6.3; ADR-0041).
 *
 * Rows in the B+tree at catroot.dedup_root, told apart by key length and
 * first byte:
 *   chunk: 0x01, hash (32)          -> store (8), entry (8), raw bytes (8)
 *   event: 0x02, ts (8), seq (8)    -> hash (32), then five u64 fields
 *   blob:  domain (8), hash (32)    -> cdb_blob.c's rows; skipped here
 * All integers are big-endian; ts has its sign bit flipped so it sorts. */
#include <string.h>

#include "cdb_catalog.h"
#include "cdb_catroot.h"
#include "cdb_dedup.h"
#include "cdb_endian.h"
#include "cdb_index.h"
#include "combolite/cdb_crypto.h"

#define PFX_CHUNK 0x01u
#define PFX_EVENT 0x02u
#define CHUNK_KEY_LEN (1u + CDB_DEDUP_KEY_LEN) /* 33 */
#define CHUNK_VAL_LEN 24u
#define EVENT_KEY_LEN 17u
#define EVENT_VAL_LEN 72u
/* Large enough for any row of the shared tree, the blob index's included. */
#define ROW_KEY_CAP 64u
#define ROW_VAL_CAP 96u
#define SWEEP_BATCH 32u
#define LINK_NAME_LEN (sizeof CDB_DEDUP_LINK_NAME - 1u)

static void make_chunk_key(uint8_t out[CHUNK_KEY_LEN], const uint8_t hash[CDB_DEDUP_KEY_LEN])
{
    out[0] = PFX_CHUNK;
    memcpy(out + 1, hash, CDB_DEDUP_KEY_LEN);
}

static void make_event_key(uint8_t out[EVENT_KEY_LEN], int64_t ts, uint64_t seq)
{
    out[0] = PFX_EVENT;
    cdb_store_u64(out + 1, (uint64_t)ts ^ (UINT64_C(1) << 63), CDB_ORDER_BIG);
    cdb_store_u64(out + 9, seq, CDB_ORDER_BIG);
}

/* Opens the shared tree; *have is 0 if there is none and create is not set. */
static cdb_status open_index(cdb_db *db, cdb_index *ix, int create, int *have)
{
    cdb_status s;
    *have = 0;
    if (db->failed || db->cfg.catalog_work.bytes == NULL)
        return CDB_E_STATE;
    if (db->pager.catroot.dedup_root != 0) {
        if ((s = cdb_index_open(ix, &db->pager, db->pager.catroot.dedup_root,
                                &db->cfg.catalog_work))
            != CDB_OK)
            return s;
        *have = 1;
        return CDB_OK;
    }
    if (!create)
        return CDB_OK;
    if ((s = cdb_index_create(ix, &db->pager, 0, CDB_INDEX_FLAG_UNIQUE, &db->cfg.catalog_work))
        != CDB_OK)
        return s;
    {
        cdb_catroot r = db->pager.catroot;
        r.dedup_root = ix->root; /* fixed for the tree's life; durable with the next commit */
        cdb_pager_set_catroot(&db->pager, &r);
    }
    *have = 1;
    return CDB_OK;
}

static cdb_status put_row(cdb_db *db, const uint8_t *key, size_t klen, const uint8_t *val,
                          size_t vlen)
{
    cdb_index ix;
    int have;
    cdb_status s;
    if ((s = open_index(db, &ix, 1, &have)) != CDB_OK)
        return s;
    return cdb_index_put(&ix, key, klen, val, vlen);
}

/* -------------------------------------------------------- hashing */

cdb_status cdb_dedup_compute_hash(cdb_db *db, uint64_t domain_id, const void *data, size_t len,
                                  uint8_t out_hash[CDB_DEDUP_KEY_LEN])
{
    cdb_status s = CDB_E_SECURITY; /* an enclave that is not open has no key */
    unsigned i;
    if (db == NULL || out_hash == NULL || (data == NULL && len > 0))
        return CDB_E_INVALID_ARG;
    if (domain_id == 0)
        return cdb_crypto_sha256(data, len, out_hash);
    cdb_db_lock(db);
    for (i = 0; i < sizeof(db->enclaves) / sizeof(db->enclaves[0]); i++) {
        if (db->enclaves[i].in_use && db->enclaves[i].enclave_id == domain_id) {
            s = cdb_crypto_hmac_sha256(db->enclaves[i].hash_key, data, len, out_hash);
            break;
        }
    }
    cdb_db_unlock(db);
    return s;
}

cdb_status cdb_dedup_normalize_text(const char *in, size_t in_len,
                                    char *out, size_t out_cap, size_t *out_len)
{
    size_t r = 0;
    size_t w = 0;
    unsigned pending_spaces = 0;
    unsigned pending_newlines = 0;

    if (in == NULL && in_len > 0)
        return CDB_E_INVALID_ARG;
    if (out == NULL && out_cap > 0)
        return CDB_E_INVALID_ARG;

    /* Skip leading whitespace */
    while (r < in_len && ((unsigned char)in[r] == ' ' || (unsigned char)in[r] == '\t' ||
                          (unsigned char)in[r] == '\r' || (unsigned char)in[r] == '\n'))
        r++;

    while (r < in_len) {
        unsigned char c = (unsigned char)in[r];
        if (c == '\r') {
            if (r + 1 < in_len && in[r + 1] == '\n')
                r++;
            pending_newlines++;
            pending_spaces = 0;
            r++;
        } else if (c == '\n') {
            pending_newlines++;
            pending_spaces = 0;
            r++;
        } else if (c == ' ' || c == '\t') {
            if (pending_newlines == 0)
                pending_spaces = 1;
            r++;
        } else {
            /* Flush any pending newlines or spaces before non-whitespace char */
            if (pending_newlines > 0) {
                unsigned nl_to_emit = pending_newlines >= 2u ? 2u : 1u;
                unsigned i;
                for (i = 0; i < nl_to_emit; i++) {
                    if (w >= out_cap)
                        return CDB_E_BUFFER_TOO_SMALL;
                    out[w++] = '\n';
                }
                pending_newlines = 0;
                pending_spaces = 0;
            } else if (pending_spaces > 0) {
                if (w >= out_cap)
                    return CDB_E_BUFFER_TOO_SMALL;
                out[w++] = ' ';
                pending_spaces = 0;
            }

            if (w >= out_cap)
                return CDB_E_BUFFER_TOO_SMALL;
            out[w++] = (char)c;
            r++;
        }
    }

    if (out_len != NULL)
        *out_len = w;
    return CDB_OK;
}

cdb_status cdb_dedup_next_paragraph(const char *text, size_t text_len,
                                    size_t *cursor, size_t *chunk_start, size_t *chunk_len)
{
    size_t pos;
    size_t p_start, p_end;

    if (text == NULL && text_len > 0)
        return CDB_E_INVALID_ARG;
    if (cursor == NULL || chunk_start == NULL || chunk_len == NULL)
        return CDB_E_INVALID_ARG;

    pos = *cursor;

    /* Skip leading whitespace before paragraph */
    while (pos < text_len && ((unsigned char)text[pos] == ' ' || (unsigned char)text[pos] == '\t' ||
                              (unsigned char)text[pos] == '\r' || (unsigned char)text[pos] == '\n'))
        pos++;

    if (pos >= text_len) {
        *chunk_start = text_len;
        *chunk_len = 0;
        *cursor = text_len;
        return CDB_OK;
    }

    p_start = pos;
    while (pos < text_len) {
        if (text[pos] == '\n') {
            size_t next = pos + 1;
            if (next < text_len && text[next] == '\r')
                next++;
            if (next < text_len && text[next] == '\n')
                break;
        } else if (text[pos] == '\r' && pos + 1 < text_len && text[pos + 1] == '\n') {
            size_t next = pos + 2;
            if (next < text_len && text[next] == '\r')
                next++;
            if (next < text_len && text[next] == '\n')
                break;
        }
        pos++;
    }

    p_end = pos;

    /* Trim trailing whitespace from paragraph end */
    while (p_end > p_start && ((unsigned char)text[p_end - 1] == ' ' || (unsigned char)text[p_end - 1] == '\t' ||
                               (unsigned char)text[p_end - 1] == '\r' || (unsigned char)text[p_end - 1] == '\n'))
        p_end--;

    *chunk_start = p_start;
    *chunk_len = p_end - p_start;

    /* Advance cursor past the paragraph boundary */
    while (pos < text_len && ((unsigned char)text[pos] == ' ' || (unsigned char)text[pos] == '\t' ||
                              (unsigned char)text[pos] == '\r' || (unsigned char)text[pos] == '\n')) {
        if (text[pos] == '\n') {
            pos++;
            if (pos < text_len && text[pos] == '\r')
                pos++;
            if (pos < text_len && text[pos] == '\n')
                pos++;
            break;
        }
        pos++;
    }
    *cursor = pos;
    return CDB_OK;
}

cdb_status cdb_dedup_compute_hash_normalized(cdb_db *db, uint64_t domain_id,
                                             const char *text, size_t len,
                                             char *scratch, size_t scratch_cap,
                                             size_t min_bytes,
                                             uint8_t out_hash[CDB_DEDUP_KEY_LEN],
                                             size_t *out_norm_len, int *skipped)
{
    cdb_status s;
    const void *target_data = text;
    size_t target_len = len;

    if (db == NULL || out_hash == NULL || (text == NULL && len > 0))
        return CDB_E_INVALID_ARG;
    if (skipped != NULL)
        *skipped = 0;

    if (scratch != NULL && scratch_cap > 0) {
        size_t norm_len = 0;
        s = cdb_dedup_normalize_text(text, len, scratch, scratch_cap, &norm_len);
        if (s != CDB_OK)
            return s;
        target_data = scratch;
        target_len = norm_len;
    }

    if (out_norm_len != NULL)
        *out_norm_len = target_len;

    if (min_bytes > 0 && target_len < min_bytes) {
        if (skipped != NULL)
            *skipped = 1;
        return CDB_OK;
    }

    return cdb_dedup_compute_hash(db, domain_id, target_data, target_len, out_hash);
}

/* -------------------------------------------------------- the index */

static cdb_status lookup_in(cdb_db *db, const uint8_t *hash, cdb_dedup_target *target, int *found)
{
    cdb_index ix;
    uint8_t k[CHUNK_KEY_LEN], val[CHUNK_VAL_LEN];
    size_t vlen = 0;
    int have;
    cdb_status s;
    if ((s = open_index(db, &ix, 0, &have)) != CDB_OK || !have)
        return s;
    make_chunk_key(k, hash);
    if ((s = cdb_index_get(&ix, k, sizeof k, val, sizeof val, &vlen, found)) != CDB_OK)
        return s;
    if (!*found)
        return CDB_OK;
    if (vlen != CHUNK_VAL_LEN) {
        *found = 0;
        return CDB_E_CORRUPT;
    }
    target->store_id = cdb_load_u64(val, CDB_ORDER_BIG);
    target->entry_id = cdb_load_u64(val + 8, CDB_ORDER_BIG);
    target->raw_bytes = cdb_load_u64(val + 16, CDB_ORDER_BIG);
    return CDB_OK;
}

cdb_status cdb_dedup_lookup(cdb_db *db, const uint8_t hash[CDB_DEDUP_KEY_LEN],
                            cdb_dedup_target *target, int *found)
{
    cdb_status s;
    if (db == NULL || hash == NULL || target == NULL || found == NULL)
        return CDB_E_INVALID_ARG;
    *found = 0;
    cdb_db_lock(db);
    s = lookup_in(db, hash, target, found);
    cdb_db_unlock(db);
    return s;
}

cdb_status cdb_dedup_register(cdb_db *db, const uint8_t hash[CDB_DEDUP_KEY_LEN],
                              const cdb_dedup_target *target)
{
    uint8_t k[CHUNK_KEY_LEN], val[CHUNK_VAL_LEN];
    cdb_status s;
    if (db == NULL || hash == NULL || target == NULL || target->store_id == 0
        || target->entry_id == 0)
        return CDB_E_INVALID_ARG;
    make_chunk_key(k, hash);
    cdb_store_u64(val, target->store_id, CDB_ORDER_BIG);
    cdb_store_u64(val + 8, target->entry_id, CDB_ORDER_BIG);
    cdb_store_u64(val + 16, target->raw_bytes, CDB_ORDER_BIG);
    cdb_db_lock(db);
    /* The tree is plaintext: enclave IDs and sizes must not reach it. */
    s = cdb_db_store_domain(db, target->store_id) != 0 ? CDB_E_SECURITY
                                                       : put_row(db, k, sizeof k, val, sizeof val);
    cdb_db_unlock(db);
    return s;
}

/* -------------------------------------------------------- links */

/* The "$dedup" type's ID, checked to have the rules the sweep relies on: a
 * deleted end tombstones the link, and many duplicates share one target. */
static cdb_status find_type(cdb_db *db, uint64_t *type, int *found)
{
    cdb_link_type_info ti;
    cdb_status s;
    if ((s = cdb_link_find_type(db, CDB_DEDUP_LINK_NAME, LINK_NAME_LEN, type, found)) != CDB_OK
        || !*found)
        return s;
    if ((s = cdb_catalog_get_link_type(&db->catalog, *type, &ti)) != CDB_OK)
        return s;
    if (ti.cardinality != CDB_CARD_N_M || ti.on_delete != CDB_LINK_ON_DELETE_TOMBSTONE)
        return CDB_E_STATE;
    return CDB_OK;
}

static cdb_status init_in(cdb_db *db)
{
    uint64_t type;
    int found = 0;
    cdb_status s;
    if (db->in_tx || db->failed)
        return CDB_E_STATE;
    if ((s = find_type(db, &type, &found)) != CDB_OK || found)
        return s;
    s = cdb_link_define_type(db, CDB_DEDUP_LINK_NAME, LINK_NAME_LEN, CDB_CARD_N_M, 0,
                             CDB_LINK_ON_DELETE_TOMBSTONE, &type);
    if (s == CDB_E_EXISTS) /* another process made it since this one last looked */
        s = find_type(db, &type, &found);
    return s;
}

cdb_status cdb_dedup_init(cdb_db *db)
{
    cdb_status s;
    if (db == NULL)
        return CDB_E_INVALID_ARG;
    cdb_db_lock(db);
    s = init_in(db);
    cdb_db_unlock(db);
    return s;
}

cdb_status cdb_dedup_link_entry(cdb_db *db, cdb_ref source, const cdb_dedup_target *target)
{
    uint64_t type = 0;
    int found = 0;
    cdb_status s;
    if (db == NULL || target == NULL
        || (source.store == target->store_id && source.entry == target->entry_id))
        return CDB_E_INVALID_ARG;
    cdb_db_lock(db);
    if ((s = find_type(db, &type, &found)) == CDB_OK)
        s = !found ? CDB_E_STATE
                   : cdb_link_add(db, type, source,
                                  cdb_ref_entry(target->store_id, target->entry_id), 1.0f, 0);
    cdb_db_unlock(db);
    return s;
}

cdb_status cdb_dedup_link(cdb_db *db, uint64_t src_store, uint64_t src_entry, uint64_t tgt_store,
                          uint64_t tgt_entry)
{
    cdb_dedup_target tgt;
    tgt.store_id = tgt_store;
    tgt.entry_id = tgt_entry;
    tgt.raw_bytes = 0;
    return cdb_dedup_link_entry(db, cdb_ref_entry(src_store, src_entry), &tgt);
}

/* -------------------------------------------------------- telemetry */

cdb_status cdb_dedup_log_event(cdb_db *db, const cdb_dedup_event *ev)
{
    uint8_t k[EVENT_KEY_LEN], val[EVENT_VAL_LEN];
    cdb_status s;
    if (db == NULL || ev == NULL)
        return CDB_E_INVALID_ARG;
    make_event_key(k, ev->ts, ev->seq);
    memcpy(val, ev->hash, CDB_DEDUP_KEY_LEN);
    cdb_store_u64(val + 32, ev->raw_bytes, CDB_ORDER_BIG);
    cdb_store_u64(val + 40, ev->bytes_saved, CDB_ORDER_BIG);
    cdb_store_u64(val + 48, ev->source_store, CDB_ORDER_BIG);
    cdb_store_u64(val + 56, ev->source_entry, CDB_ORDER_BIG);
    cdb_store_u64(val + 64, ev->target_entry, CDB_ORDER_BIG);
    cdb_db_lock(db);
    s = cdb_db_store_domain(db, ev->source_store) != 0 ? CDB_E_SECURITY
                                                       : put_row(db, k, sizeof k, val, sizeof val);
    cdb_db_unlock(db);
    return s;
}

static cdb_status query_events_in(cdb_db *db, int64_t from_ts, int64_t to_ts,
                                  cdb_dedup_event *events, size_t max, size_t *count)
{
    cdb_index ix;
    cdb_index_cursor cur;
    uint8_t k[ROW_KEY_CAP], val[ROW_VAL_CAP];
    size_t klen, vlen;
    int have, done;
    cdb_status s;

    if ((s = open_index(db, &ix, 0, &have)) != CDB_OK || !have)
        return s;
    if (db->cfg.catalog_page == NULL)
        return CDB_E_UNSUPPORTED;
    make_event_key(k, from_ts, 0);
    if ((s = cdb_index_seek(&cur, &ix, db->cfg.catalog_page, k, EVENT_KEY_LEN)) != CDB_OK)
        return s;
    while (*count < max) {
        cdb_dedup_event *e = &events[*count];
        if ((s = cdb_index_next(&cur, k, sizeof k, &klen, val, sizeof val, &vlen, &done)) != CDB_OK)
            return s == CDB_E_BUFFER_TOO_SMALL ? CDB_E_CORRUPT : s;
        if (done || klen == 0 || k[0] != PFX_EVENT)
            break;
        if (klen != EVENT_KEY_LEN)
            continue; /* a blob row of a domain whose ID starts with this byte */
        if (vlen != EVENT_VAL_LEN)
            return CDB_E_CORRUPT;
        e->ts = (int64_t)(cdb_load_u64(k + 1, CDB_ORDER_BIG) ^ (UINT64_C(1) << 63));
        if (e->ts >= to_ts)
            break;
        e->seq = cdb_load_u64(k + 9, CDB_ORDER_BIG);
        memcpy(e->hash, val, CDB_DEDUP_KEY_LEN);
        e->raw_bytes = cdb_load_u64(val + 32, CDB_ORDER_BIG);
        e->bytes_saved = cdb_load_u64(val + 40, CDB_ORDER_BIG);
        e->source_store = cdb_load_u64(val + 48, CDB_ORDER_BIG);
        e->source_entry = cdb_load_u64(val + 56, CDB_ORDER_BIG);
        e->target_entry = cdb_load_u64(val + 64, CDB_ORDER_BIG);
        (*count)++;
    }
    return CDB_OK;
}

cdb_status cdb_dedup_query_events(cdb_db *db, int64_t from_ts, int64_t to_ts,
                                  cdb_dedup_event *events, size_t max, size_t *count)
{
    cdb_status s;
    if (db == NULL || count == NULL || (events == NULL && max > 0))
        return CDB_E_INVALID_ARG;
    *count = 0;
    if (max == 0 || from_ts >= to_ts)
        return CDB_OK;
    cdb_db_lock(db);
    s = query_events_in(db, from_ts, to_ts, events, max, count);
    cdb_db_unlock(db);
    return s;
}

/* -------------------------------------------------------- sweep */

/* Whether the row's canonical entry must be kept. Anything but a definite "no
 * live links" keeps it: a closed enclave cannot be read, so it says yes. */
static cdb_status is_referenced(cdb_db *db, uint64_t type, const uint8_t *val, int *yes)
{
    cdb_ref target = cdb_ref_entry(cdb_load_u64(val, CDB_ORDER_BIG),
                                   cdb_load_u64(val + 8, CDB_ORDER_BIG));
    cdb_link l;
    size_t n = 0;
    cdb_status s;
    *yes = 1;
    s = cdb_link_list(db, target, CDB_LINK_IN, type, NULL, &l, 1, &n); /* live links only */
    if (s == CDB_E_SECURITY)
        return CDB_OK;
    if (s == CDB_OK)
        *yes = n > 0;
    return s;
}

/* Works in batches because the link lookups use the page and work memory a
 * cursor needs: read a batch of rows, then check and delete them, then seek
 * past the last one. */
cdb_status cdb_dedup_sweep_held(cdb_db *db, uint64_t *reclaimed_chunks)
{
    uint8_t keys[SWEEP_BATCH][CHUNK_KEY_LEN], vals[SWEEP_BATCH][CHUNK_VAL_LEN];
    uint8_t pos[CHUNK_KEY_LEN + 1u];
    size_t pos_len = 1;
    uint64_t type = 0, swept = 0;
    cdb_index ix;
    int have, have_type = 0, done = 0;
    cdb_status s;

    if ((s = open_index(db, &ix, 0, &have)) != CDB_OK || !have)
        return s;
    if (db->cfg.catalog_page == NULL)
        return CDB_E_UNSUPPORTED;
    if ((s = find_type(db, &type, &have_type)) != CDB_OK)
        return s;
    memset(pos, 0, sizeof pos);
    pos[0] = PFX_CHUNK;
    while (!done) {
        cdb_index_cursor cur;
        size_t n = 0, i;
        if ((s = cdb_index_seek(&cur, &ix, db->cfg.catalog_page, pos, pos_len)) != CDB_OK)
            return s;
        while (n < SWEEP_BATCH) {
            uint8_t k[ROW_KEY_CAP], val[ROW_VAL_CAP];
            size_t klen, vlen;
            if ((s = cdb_index_next(&cur, k, sizeof k, &klen, val, sizeof val, &vlen, &done))
                != CDB_OK)
                return s == CDB_E_BUFFER_TOO_SMALL ? CDB_E_CORRUPT : s;
            if (done || klen == 0 || k[0] != PFX_CHUNK) {
                done = 1;
                break;
            }
            if (klen != CHUNK_KEY_LEN)
                continue; /* a blob row, as in query_events_in */
            if (vlen != CHUNK_VAL_LEN)
                return CDB_E_CORRUPT;
            memcpy(keys[n], k, CHUNK_KEY_LEN);
            memcpy(vals[n], val, CHUNK_VAL_LEN);
            n++;
        }
        if (n > 0) { /* the smallest key after the last one read: that key, then 0x00 */
            memcpy(pos, keys[n - 1u], CHUNK_KEY_LEN);
            pos_len = sizeof pos;
        }
        for (i = 0; i < n; i++) {
            int keep = 0, deleted = 0;
            if (have_type && (s = is_referenced(db, type, vals[i], &keep)) != CDB_OK)
                return s;
            if (keep)
                continue;
            if ((s = cdb_index_delete(&ix, keys[i], CHUNK_KEY_LEN, &deleted)) != CDB_OK)
                return s;
            if (deleted)
                swept++;
        }
    }
    if (swept > 0 && (s = cdb_pager_commit(&db->pager)) != CDB_OK)
        return s;
    if (reclaimed_chunks != NULL)
        *reclaimed_chunks = swept;
    return CDB_OK;
}

cdb_status cdb_dedup_sweep(cdb_db *db, uint64_t *reclaimed_chunks)
{
    cdb_status s;
    if (db == NULL)
        return CDB_E_INVALID_ARG;
    if (reclaimed_chunks != NULL)
        *reclaimed_chunks = 0;
    cdb_db_lock(db);
    if ((s = cdb_db_catalog_begin(db)) == CDB_OK)
        s = cdb_db_catalog_end(db, cdb_dedup_sweep_held(db, reclaimed_chunks));
    cdb_db_unlock(db);
    return s;
}
