/* Time series (spec 10, 14.11).
 *
 * The same two-sided pattern as documents and vectors: the public calls
 * check a change inside the open transaction (series exists, values have
 * the declared types, late points are allowed by the store's mode) and
 * journal it; cdb_ts_apply writes blocks at commit and on recovery, and
 * never fails for logical reasons.
 *
 * Each series record keeps the encoder state after the newest block's last
 * point, so the common case (a point newer than every stored one, in the
 * newest block's window) appends to that block without decoding it
 * (cdb_tsblock_append). Older points are merged into the block of their
 * window, which is decoded, edited and rebuilt. */
#include <string.h>

#include "combolite/cdb_value.h"
#include "cdb_decimal_agg.h"
#include "cdb_doc.h"
#include "cdb_endian.h"
#include "cdb_audit.h"
#include "cdb_key.h"
#include "cdb_nib.h"
#include "cdb_ts.h"
#include "cdb_varint.h"

/* Settings fields (spec 14.11.1), in store record field 16. */
enum { S_LATE_MODE = 1, S_LATENESS, S_KEYS, S_SERIES, S_BLOCKS, S_HELD };

#define REC_HDR 48u /* series record before its fields */
#define REC_MAX (REC_HDR + CDB_TS_MAX_FIELDS * 18u)
#define BLOCK_VAL 20u /* page (8), count (4), last timestamp (8) */
#define KEY_MAX 512u  /* series key buffer; the keys index's own limit applies first */
#define DEFAULT_WINDOW_NS INT64_C(3600000000000) /* one hour */

/* Downsampling (spec 10.4): FIRST/LAST string/binary values are captured in
 * full into a bounded per-field work area; a single value larger than this
 * fails closed (CDB_E_OVERFLOW) rather than being silently truncated (FR2).
 * The summary bucket is encoded into a buffer sized to one page's capacity
 * (the real limit of a destination block); the writer error is the
 * authoritative overflow gate (FR3). CDB_TS_DS_ENC_MAX bounds the summary any
 * one bucket can produce (every field at the capture cap), so the stack buffer
 * is sized without a VLA and the writer is capped at the smaller of it and the
 * page capacity. */
#define CDB_TS_DS_PAYLOAD_MAX 1024u
#define CDB_TS_DS_ENC_MAX (CDB_TS_MAX_FIELDS * (CDB_TS_DS_PAYLOAD_MAX + 16u) + 16u)

typedef struct cdb_ts_store ts_store;

/* -------------------------------------------------------- buffers */

/* The three page buffers of cfg.ts_buffers: a block page read, a block
 * payload being built, and an index cursor's page. */
enum { B_READ = 0, B_OUT = 1, B_CURSOR = 2 };

static uint8_t *tbuf(cdb_db *db, unsigned i)
{
    return db->cfg.ts_buffers + (size_t)i * db->pager.page_size;
}

static size_t capacity(const cdb_db *db)
{
    return cdb_page_capacity(db->pager.fmt, db->pager.page_size);
}

/* ts_work holds the decoded points of one full block plus one more (the
 * point being merged in). */
size_t cdb_ts_work_size(void)
{
    return (CDB_TS_BLOCK_MAX_POINTS + 1u) * sizeof(cdb_ts_point);
}

static cdb_ts_point *work(cdb_db *db)
{
    return (cdb_ts_point *)(void *)db->cfg.ts_work;
}

/* -------------------------------------------------------- settings and stores */

/* The store's settings object (spec 14.11.1), kept in store record field
 * 16 (the field the catalog calls `vector`). */
static cdb_status encode_settings(cdb_db *db, const ts_store *t, uint8_t *out, size_t cap,
                                  size_t *len)
{
    cdb_value_writer w;
    cdb_value_writer_init(&w, out, cap, db->pager.order, CDB_DECIMAL_COMPACT);
    cdb_value_begin_object(&w);
    cdb_value_field(&w, S_LATE_MODE);
    cdb_value_write_int(&w, t->late_mode);
    cdb_value_field(&w, S_LATENESS);
    cdb_value_write_int(&w, t->lateness);
    cdb_value_field(&w, S_KEYS);
    cdb_value_write_int(&w, (int64_t)t->keys.root);
    cdb_value_field(&w, S_SERIES);
    cdb_value_write_int(&w, (int64_t)t->series.root);
    cdb_value_field(&w, S_BLOCKS);
    cdb_value_write_int(&w, (int64_t)t->blocks.root);
    cdb_value_field(&w, S_HELD);
    cdb_value_write_int(&w, (int64_t)t->held.root);
    cdb_value_end_object(&w);
    *len = cdb_value_writer_len(&w);
    return w.error;
}

static cdb_status get_int(const cdb_value *obj, cdb_byte_order o, uint64_t f, int64_t lo,
                          int64_t hi, int64_t *out)
{
    cdb_value v;
    int found;
    if (cdb_value_object_get(obj, o, f, &v, &found) != CDB_OK || !found || v.type != CDB_TYPE_INT
        || v.as.i64 < lo || v.as.i64 > hi)
        return CDB_E_CORRUPT;
    *out = v.as.i64;
    return CDB_OK;
}

/* Records the series counter, staged for reconciliation. */
static cdb_status save_store(cdb_db *db, void *slot)
{
    ts_store *t = (ts_store *)slot;
    cdb_status s;
    if (!t->dirty)
        return CDB_OK;
    if ((s = cdb_catalog_stage_next_entry(&db->catalog, t->slot.store_id, t->next_entry)) != CDB_OK)
        return s;
    t->dirty = 0;
    return CDB_OK;
}

/* Held points stay unseen until reconciliation folds them in, which only
 * reaches open stores. */
static int store_pinned(const void *slot)
{
    return ((const ts_store *)slot)->held_any;
}

const cdb_slot_ops cdb_ts_slot_ops = {store_pinned, save_store};

/* Finds an open store or opens it from its catalog record into a slot:
 * decodes the settings (late mode 0..3, lateness >= 0, index roots >= 1),
 * opens the four indexes, and notes whether any held points wait.
 * CDB_E_INVALID_ARG: not a time-series store; CDB_E_NOT_FOUND: unknown or
 * dropped; CDB_E_UNSUPPORTED without the time-series buffers. */
static cdb_status ts_get(cdb_db *db, uint64_t store, ts_store **out)
{
    ts_store *free_slot = (ts_store *)cdb_slots_find(&db->ts_slots, store);
    cdb_store_info info;
    cdb_value obj;
    int64_t v[6];
    cdb_byte_order o = db->pager.order;
    unsigned i;
    cdb_status s;
    void *slot;

    if (free_slot != NULL) {
        cdb_slots_touch(db, &db->ts_slots, free_slot);
        *out = free_slot;
        return CDB_OK;
    }
    if (!db->has_catalog || db->cfg.ts_buffers == NULL || db->cfg.ts_work == NULL
        || db->cfg.ts_work_size < cdb_ts_work_size())
        return CDB_E_UNSUPPORTED;
    if ((s = cdb_catalog_get_store(&db->catalog, store, &info)) != CDB_OK)
        return s;
    if (info.model != CDB_MODEL_TIME_SERIES)
        return CDB_E_INVALID_ARG;
    if (info.flags & CDB_STORE_DROPPED)
        return CDB_E_NOT_FOUND;
    if (cdb_value_read(info.vector, info.vector_len, o, &obj) != CDB_OK
        || obj.type != CDB_TYPE_OBJECT)
        return CDB_E_CORRUPT;
    for (i = 0; i < 6; i++)
        if ((s = get_int(&obj, o, i + 1u,
                         i == 0   ? 0
                         : i == 1 ? 0
                                  : 1,
                         i == 0 ? CDB_TS_LATE_HOLD : INT64_MAX, &v[i]))
            != CDB_OK)
            return s;
    if ((s = cdb_slots_claim(db, &db->ts_slots, &slot)) != CDB_OK)
        return s;
    free_slot = (ts_store *)slot;
    free_slot->slot.store_id = store;
    free_slot->next_entry = info.next_entry_id ? info.next_entry_id : 1;
    free_slot->late_mode = (uint8_t)v[0];
    free_slot->lateness = v[1];
    if ((s = cdb_index_open(&free_slot->keys, &db->pager, (uint64_t)v[2], &db->cfg.catalog_work))
            != CDB_OK
        || (s = cdb_index_open(&free_slot->series, &db->pager, (uint64_t)v[3],
                               &db->cfg.catalog_work))
               != CDB_OK
        || (s = cdb_index_open(&free_slot->blocks, &db->pager, (uint64_t)v[4],
                               &db->cfg.catalog_work))
               != CDB_OK
        || (s = cdb_index_open(&free_slot->held, &db->pager, (uint64_t)v[5], &db->cfg.catalog_work))
               != CDB_OK)
        return s;
    {
        /* Whether late points wait to be folded in; a value too large for
         * no buffer at all is one. */
        cdb_index_cursor c;
        uint8_t k[16];
        size_t klen, vlen;
        int done = 1;
        s = cdb_index_seek(&c, &free_slot->held, tbuf(db, B_CURSOR), NULL, 0);
        if (s == CDB_OK)
            s = cdb_index_next(&c, k, sizeof k, &klen, NULL, 0, &vlen, &done);
        if (s == CDB_E_BUFFER_TOO_SMALL)
            done = 0;
        else if (s != CDB_OK)
            return s;
        free_slot->held_any = !done;
    }
    free_slot->slot.in_use = 1;
    cdb_slots_touch(db, &db->ts_slots, free_slot);
    *out = free_slot;
    return CDB_OK;
}

int cdb_ts_is_open(cdb_db *db, uint64_t store)
{
    return cdb_slots_find(&db->ts_slots, store) != NULL;
}

/* A catalog change: the four indexes are created for the ID the store will
 * get, then the store record naming them, all in one commit. */
static cdb_status ts_create_in(cdb_db *db, const char *name, size_t len, unsigned late_mode,
                               int64_t lateness, uint64_t *store);

cdb_status cdb_ts_create(cdb_db *db, const char *name, size_t len, unsigned late_mode,
                         int64_t lateness, uint64_t *store)
{
    cdb_status r;
    cdb_db_lock(db);
    r = ts_create_in(db, name, len, late_mode, lateness, store);
    cdb_db_unlock(db);
    return r;
}

static cdb_status ts_create_in(cdb_db *db, const char *name, size_t len, unsigned late_mode,
                               int64_t lateness, uint64_t *store)
{
    uint8_t settings[CDB_CATALOG_SETTINGS_MAX];
    size_t slen;
    uint64_t existing, got;
    int found;
    ts_store t;
    cdb_status s;

    if (db->in_tx || db->failed)
        return CDB_E_STATE;
    if (!db->has_catalog || db->cfg.ts_buffers == NULL)
        return CDB_E_UNSUPPORTED;
    if (late_mode > CDB_TS_LATE_HOLD || lateness < 0)
        return CDB_E_INVALID_ARG;
    if ((s = cdb_db_catalog_begin(db)) != CDB_OK)
        return s;
    if ((s = cdb_catalog_find_store(&db->catalog, name, len, &existing, &found)) != CDB_OK)
        return cdb_db_catalog_end(db, s);
    if (found)
        return cdb_db_catalog_end(db, CDB_E_EXISTS);
    memset(&t, 0, sizeof t);
    t.late_mode = (uint8_t)late_mode;
    t.lateness = lateness;
    *store = cdb_catalog_next_store_id(&db->catalog);
    s = cdb_index_create(&t.keys, &db->pager, *store, CDB_INDEX_FLAG_UNIQUE | CDB_INDEX_FLAG_PREFIX,
                         &db->cfg.catalog_work);
    if (s == CDB_OK)
        s = cdb_index_create(&t.series, &db->pager, *store, CDB_INDEX_FLAG_UNIQUE,
                             &db->cfg.catalog_work);
    if (s == CDB_OK)
        s = cdb_index_create(&t.blocks, &db->pager, *store,
                             CDB_INDEX_FLAG_UNIQUE | CDB_INDEX_FLAG_PREFIX, &db->cfg.catalog_work);
    if (s == CDB_OK)
        s = cdb_index_create(&t.held, &db->pager, *store,
                             CDB_INDEX_FLAG_UNIQUE | CDB_INDEX_FLAG_PREFIX, &db->cfg.catalog_work);
    if (s == CDB_OK)
        s = encode_settings(db, &t, settings, sizeof settings, &slen);
    if (s == CDB_OK)
        s = cdb_catalog_create_store_ex(&db->catalog, name, len, CDB_MODEL_TIME_SERIES, settings,
                                        slen, &got);
    if (s == CDB_OK && got != *store)
        s = CDB_E_CORRUPT;
    return cdb_db_catalog_end(db, s);
}

cdb_status cdb_ts_flush(cdb_db *db);

/* -------------------------------------------------------- keys and records */

static size_t k_u64(uint8_t *k, uint64_t v)
{
    cdb_store_u64(k, v, CDB_ORDER_BIG);
    return 8;
}

/* (series, timestamp): the timestamp big-endian with its sign bit flipped,
 * so negative timestamps sort before positive ones under memcmp. Used by
 * the blocks and held indexes. */
static size_t k_series_ts(uint8_t *k, uint64_t series, int64_t ts)
{
    cdb_store_u64(k, series, CDB_ORDER_BIG);
    cdb_store_u64(k + 8, (uint64_t)ts ^ UINT64_C(0x8000000000000000), CDB_ORDER_BIG);
    return 16;
}

static int64_t key_ts(const uint8_t *k)
{
    return (int64_t)(cdb_load_u64(k + 8, CDB_ORDER_BIG) ^ UINT64_C(0x8000000000000000));
}

/* The series key: the name, then each tag's key and value, tags sorted by
 * key (a key may appear once). Sorting makes the key independent of the
 * order the caller lists the tags in. Each part is an order-preserving key
 * string. CDB_E_OVERFLOW when the key does not fit max bytes. */
static cdb_status series_key(const char *name, size_t len, const cdb_ts_tag *tags, size_t ntags,
                             size_t max, uint8_t *out, size_t *klen)
{
    size_t order[CDB_TS_MAX_TAGS], i, j;
    cdb_key_builder kb;
    if (name == NULL || len == 0 || ntags > CDB_TS_MAX_TAGS || (tags == NULL && ntags))
        return CDB_E_INVALID_ARG;
    for (i = 0; i < ntags; i++) {
        size_t at = i;
        if (tags[i].key == NULL || tags[i].value == NULL)
            return CDB_E_INVALID_ARG;
        while (at > 0) { /* insertion sort by key bytes */
            const cdb_ts_tag *a = &tags[order[at - 1]], *b = &tags[i];
            size_t m = a->key_len < b->key_len ? a->key_len : b->key_len;
            int c = memcmp(a->key, b->key, m);
            if (c == 0 && a->key_len == b->key_len)
                return CDB_E_INVALID_ARG; /* a tag key twice */
            if (c < 0 || (c == 0 && a->key_len < b->key_len))
                break;
            order[at] = order[at - 1];
            at--;
        }
        order[at] = i;
    }
    cdb_key_init(&kb, out, max);
    if (cdb_key_string(&kb, name, len) != CDB_OK)
        return CDB_E_OVERFLOW;
    for (j = 0; j < ntags; j++) {
        const cdb_ts_tag *t = &tags[order[j]];
        if (cdb_key_string(&kb, t->key, t->key_len) != CDB_OK
            || cdb_key_string(&kb, t->value, t->value_len) != CDB_OK)
            return CDB_E_OVERFLOW;
    }
    *klen = kb.len;
    return CDB_OK;
}

/* A series record: its definition, its last point and its latest block's
 * encoder state. */
typedef struct srec {
    cdb_ts_def def;
    int has_points;
    int64_t last_ts;      /* the newest timestamp ever stored */
    int64_t last_block;   /* the key timestamp of the newest block */
    cdb_tsblock_state st; /* after that block's last point */
} srec;

/* Bytes of encoder state a field of this type keeps in the series record
 * (spec 14.11.1): int previous value; float previous bits and a started
 * flag; string dictionary size; nothing for the others. */
static size_t state_bytes(uint8_t type)
{
    switch (type) {
    case CDB_TYPE_INT: return 8;
    case CDB_TYPE_F64:
    case CDB_TYPE_F32: return 9;
    case CDB_TYPE_STRING: return 4;
    default: return 0;
    }
}

/* Encodes and decodes the series record, big-endian (layout in spec
 * 14.11.1): a 48-byte header, then per field its ID, type and state.
 * rec_get checks every length and range and that the record ends exactly
 * after the last field. */
static cdb_status rec_put(ts_store *t, uint64_t series, const srec *r)
{
    uint8_t k[8], v[REC_MAX];
    size_t n = REC_HDR, i;
    memset(v, 0, REC_HDR);
    v[0] = r->def.precision;
    v[1] = (uint8_t)(r->def.change_of_value ? 1 : 0);
    v[2] = (uint8_t)r->def.nfields;
    v[3] = (uint8_t)(r->has_points ? 1 : 0);
    cdb_store_u64(v + 4, (uint64_t)r->def.window, CDB_ORDER_BIG);
    cdb_store_u64(v + 12, (uint64_t)r->last_ts, CDB_ORDER_BIG);
    cdb_store_u64(v + 20, (uint64_t)r->last_block, CDB_ORDER_BIG);
    cdb_store_u32(v + 28, r->st.count, CDB_ORDER_BIG);
    cdb_store_u64(v + 32, (uint64_t)r->st.t.prev_t, CDB_ORDER_BIG);
    cdb_store_u64(v + 40, (uint64_t)r->st.t.prev_delta, CDB_ORDER_BIG);
    for (i = 0; i < r->def.nfields; i++) {
        uint8_t type = r->def.fields[i].type;
        cdb_store_u64(v + n, r->def.fields[i].id, CDB_ORDER_BIG);
        v[n + 8] = type;
        n += 9;
        if (type == CDB_TYPE_INT) {
            cdb_store_u64(v + n, (uint64_t)r->st.ints[i].prev, CDB_ORDER_BIG);
        } else if (type == CDB_TYPE_F64 || type == CDB_TYPE_F32) {
            cdb_store_u64(v + n, r->st.floats[i].prev_bits, CDB_ORDER_BIG);
            v[n + 8] = (uint8_t)(r->st.floats[i].started ? 1 : 0);
        } else if (type == CDB_TYPE_STRING) {
            cdb_store_u32(v + n, r->st.dict_n[i], CDB_ORDER_BIG);
        }
        n += state_bytes(type);
    }
    return cdb_index_put(&t->series, k, k_u64(k, series), v, n);
}

static cdb_status rec_get(ts_store *t, uint64_t series, srec *r, int *found)
{
    uint8_t k[8], v[REC_MAX];
    size_t vlen, n = REC_HDR, i;
    cdb_status s = cdb_index_get(&t->series, k, k_u64(k, series), v, sizeof v, &vlen, found);
    if (s != CDB_OK || !*found)
        return s == CDB_E_BUFFER_TOO_SMALL ? CDB_E_CORRUPT : s;
    memset(r, 0, sizeof *r);
    if (vlen < REC_HDR || v[0] > CDB_TS_NANOS || v[1] > 1 || v[2] > CDB_TS_MAX_FIELDS || v[3] > 1)
        return CDB_E_CORRUPT;
    r->def.precision = v[0];
    r->def.change_of_value = v[1];
    r->def.nfields = v[2];
    r->has_points = v[3];
    r->def.window = (int64_t)cdb_load_u64(v + 4, CDB_ORDER_BIG);
    r->last_ts = (int64_t)cdb_load_u64(v + 12, CDB_ORDER_BIG);
    r->last_block = (int64_t)cdb_load_u64(v + 20, CDB_ORDER_BIG);
    r->st.count = cdb_load_u32(v + 28, CDB_ORDER_BIG);
    r->st.t.prev_t = (int64_t)cdb_load_u64(v + 32, CDB_ORDER_BIG);
    r->st.t.prev_delta = (int64_t)cdb_load_u64(v + 40, CDB_ORDER_BIG);
    for (i = 0; i < r->def.nfields; i++) {
        uint8_t type;
        if (vlen - n < 9)
            return CDB_E_CORRUPT;
        r->def.fields[i].id = cdb_load_u64(v + n, CDB_ORDER_BIG);
        type = r->def.fields[i].type = v[n + 8];
        n += 9;
        if (vlen - n < state_bytes(type))
            return CDB_E_CORRUPT;
        if (type == CDB_TYPE_INT) {
            r->st.ints[i].prev = (int64_t)cdb_load_u64(v + n, CDB_ORDER_BIG);
        } else if (type == CDB_TYPE_F64 || type == CDB_TYPE_F32) {
            r->st.floats[i].prev_bits = cdb_load_u64(v + n, CDB_ORDER_BIG);
            r->st.floats[i].started = v[n + 8];
        } else if (type == CDB_TYPE_STRING) {
            r->st.dict_n[i] = cdb_load_u32(v + n, CDB_ORDER_BIG);
        }
        n += state_bytes(type);
    }
    return n == vlen && r->def.window > 0 ? CDB_OK : CDB_E_CORRUPT;
}

/* The start of ts's window: the multiple of w at or below ts (clamped at
 * the bottom of the range). */
static int64_t window_of(int64_t ts, int64_t w)
{
    int64_t q = ts / w;
    if (ts % w < 0)
        q--;
    if (q < INT64_MIN / w)
        return INT64_MIN;
    return q * w;
}

/* start + w, clamped at INT64_MAX instead of overflowing. */
static int64_t window_end(int64_t start, int64_t w)
{
    return start > INT64_MAX - w ? INT64_MAX : start + w;
}

/* The block layout for the window holding ts. */
static void layout_of(const srec *r, uint64_t series, int64_t ts, cdb_ts_layout *L)
{
    memset(L, 0, sizeof *L);
    L->series = series;
    L->window_start = window_of(ts, r->def.window);
    L->window_end = window_end(L->window_start, r->def.window);
    L->precision = r->def.precision;
    L->flags = r->def.change_of_value ? (uint8_t)CDB_TS_BLOCK_COV : 0u;
    L->nfields = r->def.nfields;
    memcpy(L->fields, r->def.fields, sizeof L->fields);
}

/* A point's values: an object of field ID -> value, each of its field's type.
 * The point refers to bytes in obj. Both lists are in ascending field-ID
 * order, so one merge-style pass matches each value to its field. */
static cdb_status point_of(const cdb_ts_def *def, int64_t ts, const uint8_t *obj, size_t len,
                           cdb_byte_order o, cdb_ts_point *p)
{
    cdb_value v, fv;
    cdb_value_iter it;
    uint64_t fid;
    int done;
    unsigned i = 0;
    memset(p, 0, sizeof *p);
    p->ts = ts;
    if (cdb_value_validate(obj, len, o, CDB_DECIMAL_UNBOUNDED, 0) != CDB_OK
        || cdb_value_read(obj, len, o, &v) != CDB_OK || v.type != CDB_TYPE_OBJECT
        || cdb_value_object_iter(&v, o, &it) != CDB_OK)
        return CDB_E_INVALID_ARG;
    for (;;) {
        cdb_ts_val *x;
        if (cdb_value_object_next(&it, &fid, &fv, &done) != CDB_OK)
            return CDB_E_INVALID_ARG;
        if (done)
            return CDB_OK;
        while (i < def->nfields && def->fields[i].id < fid)
            i++;
        if (i == def->nfields || def->fields[i].id != fid
            || def->fields[i].type != (uint8_t)fv.type)
            return CDB_E_INVALID_ARG; /* an unknown field, or a value of the wrong type */
        x = &p->v[i];
        x->present = 1;
        switch (fv.type) {
        case CDB_TYPE_INT: x->bits = (uint64_t)fv.as.i64; break;
        case CDB_TYPE_F64: memcpy(&x->bits, &fv.as.f64, 8); break;
        case CDB_TYPE_F32: {
            uint32_t b;
            memcpy(&b, &fv.as.f32, 4);
            x->bits = b;
            break;
        }
        case CDB_TYPE_BOOL: x->bits = fv.as.boolean ? 1u : 0u; break;
        case CDB_TYPE_STRING:
            x->bytes = fv.payload;
            x->len = fv.payload_len;
            break;
        default:
            x->bytes = fv.start;
            x->len = fv.encoded_len;
            break;
        }
        i++;
    }
}

/* Whether two points carry the same fields with the same bits or bytes
 * (floats compare by bit pattern, so NaN equals the same NaN). */
static int same_values(const cdb_ts_def *def, const cdb_ts_point *a, const cdb_ts_point *b)
{
    unsigned i;
    for (i = 0; i < def->nfields; i++) {
        const cdb_ts_val *x = &a->v[i], *y = &b->v[i];
        if ((x->present != 0) != (y->present != 0))
            return 0;
        if (!x->present)
            continue;
        if (x->bits != y->bits || x->len != y->len
            || (x->len && memcmp(x->bytes, y->bytes, x->len) != 0))
            return 0;
    }
    return 1;
}

/* -------------------------------------------------------- payloads */

/* INSERT (create a series): precision, change-of-value, window (8),
 * nfields, then (field ID (8), type) each, then the key length (2) and key.
 * PATCH (append): a count (varint), then per point the timestamp (8) and the
 * object's length (varint) and bytes. DELETE (drop before): a timestamp (8).
 * Big-endian. */

/* Encodes and decodes the create payload. decode_create returns 0 for
 * anything malformed, including a length that does not end exactly after
 * the key. */
static size_t encode_create(const cdb_ts_def *def, const uint8_t *key, size_t klen, uint8_t *out)
{
    size_t n = 0, i;
    out[n++] = def->precision;
    out[n++] = (uint8_t)(def->change_of_value ? 1 : 0);
    cdb_store_u64(out + n, (uint64_t)def->window, CDB_ORDER_BIG);
    n += 8;
    out[n++] = (uint8_t)def->nfields;
    for (i = 0; i < def->nfields; i++) {
        cdb_store_u64(out + n, def->fields[i].id, CDB_ORDER_BIG);
        out[n + 8] = def->fields[i].type;
        n += 9;
    }
    cdb_store_u16(out + n, (uint16_t)klen, CDB_ORDER_BIG);
    memcpy(out + n + 2, key, klen);
    return n + 2 + klen;
}

static int decode_create(const uint8_t *p, size_t len, cdb_ts_def *def, const uint8_t **key,
                         size_t *klen)
{
    size_t n = 11, i;
    memset(def, 0, sizeof *def);
    if (len < 11 || p[0] > CDB_TS_NANOS || p[1] > 1 || p[10] > CDB_TS_MAX_FIELDS)
        return 0;
    def->precision = p[0];
    def->change_of_value = p[1];
    def->window = (int64_t)cdb_load_u64(p + 2, CDB_ORDER_BIG);
    def->nfields = p[10];
    if (len - n < (size_t)def->nfields * 9u + 2u || def->window <= 0)
        return 0;
    for (i = 0; i < def->nfields; i++) {
        def->fields[i].id = cdb_load_u64(p + n, CDB_ORDER_BIG);
        def->fields[i].type = p[n + 8];
        n += 9;
    }
    *klen = cdb_load_u16(p + n, CDB_ORDER_BIG);
    *key = p + n + 2;
    return len == n + 2 + *klen;
}

/* The next point of an append payload at *at; 0 when malformed. */
static int next_point(const uint8_t *p, size_t len, size_t *at, int64_t *ts, const uint8_t **obj,
                      size_t *olen)
{
    uint64_t l;
    size_t k;
    if (len - *at < 8)
        return 0;
    *ts = (int64_t)cdb_load_u64(p + *at, CDB_ORDER_BIG);
    *at += 8;
    if (cdb_varint_decode(p + *at, len - *at, &l, &k) != CDB_OK || l > len - *at - k)
        return 0;
    *obj = p + *at + k;
    *olen = (size_t)l;
    *at += k + (size_t)l;
    return 1;
}

/* -------------------------------------------------------- the open transaction
 *
 * Time series keep no staging cache: what the open transaction did is read
 * back from its journal records. touched_tx skips that read entirely when
 * this transaction has not changed the store. */

/* One of this transaction's records for the store: op, series, payload. */
typedef struct txrec {
    uint8_t op;
    uint64_t series;
    const uint8_t *data;
    size_t len;
} txrec;

/* This transaction's next record for the store, at or after *off. The
 * record is in record_buf until the next call. */
static cdb_status tx_next(cdb_db *db, ts_store *t, uint64_t *off, txrec *r, int *done)
{
    *done = 0;
    if (t->touched_tx != db->tx_id) {
        *done = 1;
        return CDB_OK;
    }
    while (*off < db->journal.end) {
        cdb_record rec;
        uint64_t next, at = *off;
        cdb_status s = cdb_db_read_record(db, *off, &rec, &next);
        if (s != CDB_OK)
            return s;
        *off = next;
        if (rec.kind == CDB_RECORD_DATA && rec.tx_id == db->tx_id && !cdb_tx_dropped(db, at)
            && rec.store_id == t->slot.store_id && rec.payload_len >= 1) {
            r->op = rec.payload[0];
            r->series = rec.entry_id;
            r->data = rec.payload + 1;
            r->len = rec.payload_len - 1u;
            return CDB_OK;
        }
    }
    *done = 1;
    return CDB_OK;
}

/* A series as the open transaction sees it: the committed record, or the
 * definition from this transaction's create; last_ts follows its appends. */
static cdb_status tx_series(cdb_db *db, ts_store *t, uint64_t series, srec *r, int *found)
{
    uint64_t off = db->tx_start;
    txrec x;
    int done;
    cdb_status s = rec_get(t, series, r, found);
    if (s != CDB_OK)
        return s;
    for (;;) {
        if ((s = tx_next(db, t, &off, &x, &done)) != CDB_OK || done)
            return s;
        if (x.series != series)
            continue;
        if (x.op == CDB_OP_INSERT && !*found) {
            const uint8_t *key;
            size_t klen;
            if (!decode_create(x.data, x.len, &r->def, &key, &klen))
                return CDB_E_CORRUPT;
            *found = 1;
        } else if (x.op == CDB_OP_PATCH && *found) {
            uint64_t count;
            size_t at, k;
            if (cdb_varint_decode(x.data, x.len, &count, &k) != CDB_OK)
                return CDB_E_CORRUPT;
            at = k;
            while (count-- > 0) {
                int64_t ts;
                const uint8_t *obj;
                size_t olen;
                if (!next_point(x.data, x.len, &at, &ts, &obj, &olen))
                    return CDB_E_CORRUPT;
                if (!r->has_points || ts > r->last_ts)
                    r->last_ts = ts;
                r->has_points = 1;
            }
        }
    }
}

/* Common checks for every change: an open, healthy transaction and the
 * built-in apply. */
static cdb_status tx_store(cdb_db *db, uint64_t store, ts_store **t)
{
    if (!db->in_tx || db->failed)
        return CDB_E_STATE;
    if (db->cfg.apply != cdb_doc_apply)
        return CDB_E_UNSUPPORTED; /* only the built-in apply knows time series */
    return ts_get(db, store, t);
}

/* A series ID by key: committed, or created by this transaction. */
static cdb_status find_series(cdb_db *db, ts_store *t, const uint8_t *key, size_t klen,
                              uint64_t *series, int *found)
{
    uint8_t v[8];
    size_t vlen;
    uint64_t off = db->tx_start;
    txrec x;
    int done;
    cdb_status s = cdb_index_get(&t->keys, key, klen, v, sizeof v, &vlen, found);
    if (s != CDB_OK)
        return s;
    if (*found) {
        if (vlen != 8)
            return CDB_E_CORRUPT;
        *series = cdb_load_u64(v, CDB_ORDER_BIG);
        return CDB_OK;
    }
    if (!db->in_tx)
        return CDB_OK;
    for (;;) {
        cdb_ts_def def;
        const uint8_t *k;
        size_t kl;
        if ((s = tx_next(db, t, &off, &x, &done)) != CDB_OK || done)
            return s;
        if (x.op == CDB_OP_INSERT && decode_create(x.data, x.len, &def, &k, &kl) && kl == klen
            && memcmp(k, key, klen) == 0) {
            *series = x.series;
            *found = 1;
            return CDB_OK;
        }
    }
}

/* -------------------------------------------------------- the API */

/* A valid definition: a known precision, a window that is not negative
 * (0 means the default), between one and CDB_TS_MAX_FIELDS fields of known
 * types with strictly increasing IDs. A zero-field series is rejected: spec
 * 10.1 requires each point carry one or more named values (FR4). */
static cdb_status check_def(const cdb_ts_def *def)
{
    unsigned i;
    if (def->precision > CDB_TS_NANOS || def->window < 0 || def->nfields == 0
        || def->nfields > CDB_TS_MAX_FIELDS)
        return CDB_E_INVALID_ARG;
    for (i = 0; i < def->nfields; i++)
        if (def->fields[i].type >= CDB_TYPE_UNKNOWN
            || (i > 0 && def->fields[i].id <= def->fields[i - 1].id))
            return CDB_E_INVALID_ARG;
    return CDB_OK;
}

/* One hour in the precision's ticks. */
static int64_t default_window(unsigned precision)
{
    int64_t w = DEFAULT_WINDOW_NS;
    unsigned p;
    for (p = precision; p < CDB_TS_NANOS; p++)
        w /= 1000;
    return w;
}

static cdb_status ts_series_in(cdb_db *db, uint64_t store, const char *name, size_t len,
                               const cdb_ts_tag *tags, size_t ntags, const cdb_ts_def *def,
                               uint64_t *series, int *created);

/* #63 Item 1 (FR1/FR2): creating a time-series series is a schema event, so
 * record a redacted CDB_AUDIT_SCHEMA carrying only the store and the new series
 * id (never tags/field values). Mirrors db_governance_audit and the
 * COLLISION emit (collided() above): fire whenever the audit log is persistable
 * (has_catalog), attributed to the active principal when one is registered and
 * to principal_id=0 (unattributed) otherwise. Gating the whole emission on
 * has_identity would silently drop the event when no identity is active,
 * reopening the exact audit-completeness gap #37/#54 F2 close (OWASP A09).
 * Best-effort: a failed audit append must never fail or undo the series create. */
static void ts_schema_audit(cdb_db *db, uint64_t store, uint64_t series)
{
    uint32_t principal;
    if (!db->has_catalog)
        return;
    principal = db->has_identity ? (uint32_t)db->active_identity.principal_id : 0u;
    (void)cdb_audit_log(db, CDB_AUDIT_SCHEMA, principal, store, series, NULL, 0);
}

cdb_status cdb_ts_series(cdb_db *db, uint64_t store, const char *name, size_t len,
                         const cdb_ts_tag *tags, size_t ntags, const cdb_ts_def *def,
                         uint64_t *series, int *created)
{
    cdb_status r;
    cdb_db_lock(db);
    r = ts_series_in(db, store, name, len, tags, ntags, def, series, created);
    cdb_db_unlock(db);
    return r;
}

static cdb_status ts_series_in(cdb_db *db, uint64_t store, const char *name, size_t len,
                               const cdb_ts_tag *tags, size_t ntags, const cdb_ts_def *def,
                               uint64_t *series, int *created)
{
    uint8_t key[KEY_MAX], payload[16 + CDB_TS_MAX_FIELDS * 9u + KEY_MAX];
    size_t klen;
    int found;
    ts_store *t;
    cdb_ts_def d;
    cdb_status s;

    *created = 0;
    if ((s = def ? tx_store(db, store, &t) : ts_get(db, store, &t)) != CDB_OK)
        return s;
    if ((s = series_key(name, len, tags, ntags,
                        t->keys.max_key < KEY_MAX ? t->keys.max_key : KEY_MAX, key, &klen))
        != CDB_OK)
        return s;
    if ((s = find_series(db, t, key, klen, series, &found)) != CDB_OK)
        return s;
    if (found)
        return CDB_OK;
    if (def == NULL)
        return CDB_E_NOT_FOUND;
    if ((s = check_def(def)) != CDB_OK)
        return s;
    /* A new series: journal its create record under the next series ID. */
    d = *def;
    if (d.window == 0)
        d.window = default_window(d.precision);
    if ((s = cdb_db_peek_entry(db, store, &t->next_entry, series)) != CDB_OK
        || (s = cdb_tx_put(db, store, *series, CDB_OP_INSERT, payload,
                           encode_create(&d, key, klen, payload)))
               != CDB_OK)
        return s;
    *series = cdb_db_take_entry(db, store, &t->next_entry, &t->dirty);
    t->touched_tx = db->tx_id;
    *created = 1;
    ts_schema_audit(db, store, *series); /* #63 Item 1: emit (unattributed if no identity) */
    return CDB_OK;
}

static cdb_status ts_describe_in(cdb_db *db, uint64_t store, uint64_t series, cdb_ts_def *def);

cdb_status cdb_ts_describe(cdb_db *db, uint64_t store, uint64_t series, cdb_ts_def *def)
{
    cdb_status r;
    cdb_db_lock(db);
    r = ts_describe_in(db, store, series, def);
    cdb_db_unlock(db);
    return r;
}

static cdb_status ts_describe_in(cdb_db *db, uint64_t store, uint64_t series, cdb_ts_def *def)
{
    ts_store *t;
    srec r;
    int found;
    cdb_status s;
    if ((s = ts_get(db, store, &t)) != CDB_OK)
        return s;
    if ((s = db->in_tx ? tx_series(db, t, series, &r, &found) : rec_get(t, series, &r, &found))
        != CDB_OK)
        return s;
    if (!found)
        return CDB_E_NOT_FOUND;
    *def = r.def;
    return CDB_OK;
}

static cdb_status ts_list_in(cdb_db *db, uint64_t store, uint8_t *cursor, size_t cursor_cap,
                             size_t *cursor_len, cdb_ts_entry *ents, size_t max, uint8_t *buf,
                             size_t cap, size_t *n);

cdb_status cdb_ts_list(cdb_db *db, uint64_t store, uint8_t *cursor, size_t cursor_cap,
                       size_t *cursor_len, cdb_ts_entry *ents, size_t max, uint8_t *buf, size_t cap,
                       size_t *n)
{
    cdb_status r;
    cdb_db_lock(db);
    r = ts_list_in(db, store, cursor, cursor_cap, cursor_len, ents, max, buf, cap, n);
    cdb_db_unlock(db);
    return r;
}

/* Enumerates the store's keys index (series key -> series ID) in key order.
 * The continuation token is the last key emitted: on resume the cursor seeks
 * to it and skips that one already-returned key, then continues. Caller buffers
 * bound the output; the store's own cursor page (B_CURSOR) backs the walk, so
 * no heap.
 *
 * The token lives in `cursor`; it is only read for the one skip at the start of
 * a resumed batch, and only overwritten once an entry has been emitted, so the
 * read never races the write. */
static cdb_status ts_list_in(cdb_db *db, uint64_t store, uint8_t *cursor, size_t cursor_cap,
                             size_t *cursor_len, cdb_ts_entry *ents, size_t max, uint8_t *buf,
                             size_t cap, size_t *n)
{
    ts_store *t;
    cdb_index_cursor c;
    uint8_t kbuf[KEY_MAX], v[8];
    size_t klen, vlen, used = 0, tok_len, last_len = 0;
    int done = 0, skipped;
    cdb_status s;

    if (cursor == NULL || cursor_len == NULL || ents == NULL || buf == NULL || n == NULL)
        return CDB_E_INVALID_ARG;
    *n = 0;
    tok_len = *cursor_len;
    if (tok_len > cursor_cap || tok_len > sizeof kbuf)
        return CDB_E_INVALID_ARG;
    skipped = tok_len == 0; /* nothing to skip when starting fresh */

    if ((s = ts_get(db, store, &t)) != CDB_OK)
        return s;

    s = cdb_index_seek(&c, &t->keys, tbuf(db, B_CURSOR), tok_len ? cursor : NULL, tok_len);
    if (s != CDB_OK)
        return s;

    for (;;) {
        s = cdb_index_next(&c, kbuf, sizeof kbuf, &klen, v, sizeof v, &vlen, &done);
        if (s != CDB_OK)
            return s;
        if (done) {
            *cursor_len = 0; /* enumeration finished */
            return CDB_OK;
        }
        if (vlen != 8)
            return CDB_E_CORRUPT;
        if (!skipped) {
            /* First entry of a resumed batch: drop the already-returned token
             * key. If it was deleted meanwhile, seek landed past it and this
             * key is genuinely new, so fall through to emit it. */
            skipped = 1;
            if (klen == tok_len && memcmp(kbuf, cursor, tok_len) == 0)
                continue;
        }
        if (*n == max) {
            /* More remain: resume after the last emitted key, held in cursor. */
            *cursor_len = last_len;
            return CDB_OK;
        }
        if (klen > cap - used)
            return CDB_E_BUFFER_TOO_SMALL;
        if (klen > cursor_cap)
            return CDB_E_BUFFER_TOO_SMALL;
        memcpy(buf + used, kbuf, klen);
        ents[*n].series = cdb_load_u64(v, CDB_ORDER_BIG);
        ents[*n].off = used;
        ents[*n].len = klen;
        used += klen;
        (*n)++;
        memcpy(cursor, kbuf, klen); /* continuation = last emitted key */
        last_len = klen;
    }
}

static cdb_status ts_get_late_in(cdb_db *db, uint64_t store, unsigned *late_mode, int64_t *lateness);

cdb_status cdb_ts_get_late(cdb_db *db, uint64_t store, unsigned *late_mode, int64_t *lateness)
{
    cdb_status r;
    cdb_db_lock(db);
    r = ts_get_late_in(db, store, late_mode, lateness);
    cdb_db_unlock(db);
    return r;
}

/* The store's late mode and lateness, from the open slot (both are the
 * cdb_ts_create inputs, kept in memory and in the store settings record). */
static cdb_status ts_get_late_in(cdb_db *db, uint64_t store, unsigned *late_mode, int64_t *lateness)
{
    ts_store *t;
    cdb_status s;
    if ((s = ts_get(db, store, &t)) != CDB_OK)
        return s;
    if (late_mode != NULL)
        *late_mode = t->late_mode;
    if (lateness != NULL)
        *lateness = t->lateness;
    return CDB_OK;
}

/* Clock nanoseconds in the precision's ticks. */
static int64_t ticks_of(int64_t ns, unsigned precision)
{
    unsigned p;
    for (p = precision; p < CDB_TS_NANOS; p++)
        ns /= 1000;
    return ns;
}

/* Ticks back to nanoseconds, saturating instead of overflowing. Used to
 * compare lateness, which the store gives in nanoseconds. */
static int64_t ticks_to_ns(int64_t ticks, unsigned precision)
{
    unsigned p;
    for (p = precision; p < CDB_TS_NANOS; p++) {
        if (ticks > INT64_MAX / 1000 || ticks < INT64_MIN / 1000)
            return ticks < 0 ? INT64_MIN : INT64_MAX;
        ticks *= 1000;
    }
    return ticks;
}

static cdb_status ts_append_in(cdb_db *db, uint64_t store, uint64_t series, const cdb_ts_in *points,
                               size_t n);

/* #63 Item 2: auto-enforce retention on the write path (forward decl; defined
 * with the explicit retention path below). */
static cdb_status ts_apply_retention_in(cdb_db *db, uint64_t store, uint64_t series, int64_t now_ts,
                                        int64_t *dropped_before);

cdb_status cdb_ts_append(cdb_db *db, uint64_t store, uint64_t series, const cdb_ts_in *points,
                         size_t n)
{
    cdb_status r;
    cdb_db_lock(db);
    r = ts_append_in(db, store, series, points, n);
    cdb_db_unlock(db);
    return r;
}

static cdb_status ts_append_in(cdb_db *db, uint64_t store, uint64_t series, const cdb_ts_in *points,
                               size_t n)
{
    uint8_t *p;
    size_t at = 0, i, room;
    ts_store *t;
    srec r;
    int found;
    cdb_status s;

    if ((s = tx_store(db, store, &t)) != CDB_OK)
        return s;
    if (n == 0)
        return CDB_OK;
    if (points == NULL)
        return CDB_E_INVALID_ARG;
    if ((s = tx_series(db, t, series, &r, &found)) != CDB_OK)
        return s;
    if (!found)
        return CDB_E_NOT_FOUND;
    /* The payload is built in the output page buffer... unless it is too big
     * for one record: then refuse, the caller sends fewer points at once. */
    p = tbuf(db, B_OUT);
    room = db->cfg.record_buf_size - CDB_RECORD_HEADER_SIZE - CDB_RECORD_TRAILER_SIZE - 1u;
    if (room > db->pager.page_size)
        room = db->pager.page_size;
    at = cdb_varint_encode(n, p);
    for (i = 0; i < n; i++) {
        cdb_ts_point pt;
        int64_t ts = points[i].ts;
        if (points[i].use_clock) {
            int64_t now;
            int have;
            if ((s = cdb_db_now(db, &now, &have)) != CDB_OK)
                return s;
            if (!have)
                return CDB_E_UNSUPPORTED; /* no timestamp and no clock (spec 10.2) */
            ts = ticks_of(now, r.def.precision);
        }
        if ((s = point_of(&r.def, ts, (const uint8_t *)points[i].values, points[i].len,
                          db->pager.order, &pt))
            != CDB_OK)
            return s;
        /* Late: older than the newest point so far, counting the points
         * earlier in this call and in this transaction. Hold and accept
         * modes take it; the apply decides what to do with it. */
        if (r.has_points && ts < r.last_ts) {
            int64_t late_ns =
                ticks_to_ns(r.last_ts, r.def.precision) - ticks_to_ns(ts, r.def.precision);
            if (t->late_mode == CDB_TS_LATE_REJECT
                || (t->late_mode == CDB_TS_LATE_WITHIN && late_ns > t->lateness))
                return CDB_E_STATE; /* a late point the store refuses (spec 10.5) */
        }
        if (room - at < 8u + CDB_VARINT_MAX_LEN + points[i].len)
            return CDB_E_OVERFLOW;
        cdb_store_u64(p + at, (uint64_t)ts, CDB_ORDER_BIG);
        at += 8;
        at += cdb_varint_encode(points[i].len, p + at);
        memcpy(p + at, points[i].values, points[i].len);
        at += points[i].len;
        if (!r.has_points || ts > r.last_ts)
            r.last_ts = ts;
        r.has_points = 1;
    }
    if ((s = cdb_tx_put(db, store, series, CDB_OP_PATCH, p, at)) != CDB_OK)
        return s;
    t->touched_tx = db->tx_id;

    /* #63 Item 2 (FR3/FR4, ADR-002): auto-enforce the configured retention on
     * the write path so an over-retention series is trimmed without an explicit
     * maintenance call. The cutoff is derived from the trusted server clock
     * (cdb_db_now), converted to this series' tick precision to match stored
     * timestamps -- never from a client-supplied point ts -- so a crafted point
     * cannot drive the trim past policy. Bounded: ts_apply_retention_in removes
     * only points older than now-retention and is a no-op when retention is
     * unset or nothing is stale, so it is safe to run on every append
     * (idempotent). Fail closed: a trim error aborts the append. Downsample-on-
     * write is deferred (FR6 / BACKLOG). When the environment has no clock the
     * cutoff is unknowable, so the trim is skipped (the explicit maintenance
     * path still applies retention with a caller-supplied now). */
    {
        int64_t now_ns;
        int have_clk;
        if ((s = cdb_db_now(db, &now_ns, &have_clk)) != CDB_OK)
            return s;
        if (have_clk) {
            int64_t now_ticks = ticks_of(now_ns, r.def.precision);
            if ((s = ts_apply_retention_in(db, store, series, now_ticks, NULL)) != CDB_OK)
                return s;
        }
    }
    return CDB_OK;
}

static size_t k_retention(uint8_t out[9], uint64_t series)
{
    cdb_store_u64(out, series, CDB_ORDER_BIG);
    out[8] = 0x01;
    return 9;
}

/* Only checks the series exists; the apply does the removal. */
static cdb_status ts_drop_before_in(cdb_db *db, uint64_t store, uint64_t series, int64_t ts);

cdb_status cdb_ts_drop_before(cdb_db *db, uint64_t store, uint64_t series, int64_t ts)
{
    cdb_status r;
    cdb_db_lock(db);
    r = ts_drop_before_in(db, store, series, ts);
    cdb_db_unlock(db);
    return r;
}

static cdb_status ts_drop_before_in(cdb_db *db, uint64_t store, uint64_t series, int64_t ts)
{
    uint8_t p[8];
    ts_store *t;
    srec r;
    int found;
    cdb_status s;
    if (store == CDB_AUDIT_STORE_ID || (db->audit_store_id && store == db->audit_store_id))
        return CDB_E_SECURITY;
    if ((s = tx_store(db, store, &t)) != CDB_OK)
        return s;
    if ((s = tx_series(db, t, series, &r, &found)) != CDB_OK)
        return s;
    if (!found)
        return CDB_E_NOT_FOUND;
    cdb_store_u64(p, (uint64_t)ts, CDB_ORDER_BIG);
    if ((s = cdb_tx_put(db, store, series, CDB_OP_DELETE, p, sizeof p)) != CDB_OK)
        return s;
    t->touched_tx = db->tx_id;
    return CDB_OK;
}

static cdb_status ts_set_retention_in(cdb_db *db, uint64_t store, uint64_t series,
                                      int64_t max_age_ticks);

cdb_status cdb_ts_set_retention(cdb_db *db, uint64_t store, uint64_t series, int64_t max_age_ticks)
{
    cdb_status r;
    cdb_db_lock(db);
    r = ts_set_retention_in(db, store, series, max_age_ticks);
    cdb_db_unlock(db);
    return r;
}

static cdb_status ts_set_retention_in(cdb_db *db, uint64_t store, uint64_t series,
                                      int64_t max_age_ticks)
{
    ts_store *t;
    srec r;
    int found;
    cdb_status s;
    uint8_t k[9], v[8];

    if (store == CDB_AUDIT_STORE_ID || (db->audit_store_id && store == db->audit_store_id))
        return CDB_E_SECURITY;
    if (max_age_ticks < 0)
        return CDB_E_INVALID_ARG;

    if ((s = ts_get(db, store, &t)) != CDB_OK)
        return s;
    if ((s = db->in_tx ? tx_series(db, t, series, &r, &found) : rec_get(t, series, &r, &found))
        != CDB_OK)
        return s;
    if (!found)
        return CDB_E_NOT_FOUND;

    k_retention(k, series);
    if (max_age_ticks > 0) {
        cdb_store_u64(v, (uint64_t)max_age_ticks, CDB_ORDER_BIG);
        if ((s = cdb_index_put(&t->series, k, sizeof k, v, sizeof v)) != CDB_OK)
            return s;
    } else {
        if ((s = cdb_index_delete(&t->series, k, sizeof k, &found)) != CDB_OK)
            return s;
    }
    t->dirty = 1;
    if (db->in_tx) {
        t->touched_tx = db->tx_id;
        /* #67: retention is written straight to the series index (non-journaled),
         * so a savepoint rollback cannot undo it. Record the crossing under
         * db_lock (held by cdb_ts_set_retention) so cdb_tx_rollback_to refuses a
         * rollback to a mark taken before this change rather than silently keeping
         * it applied. Monotonic within the tx; this is the successful mutating
         * path only. */
        db->tx_nonjournaled_count++;
    }
    return CDB_OK;
}

static cdb_status ts_get_retention_in(cdb_db *db, uint64_t store, uint64_t series,
                                      int64_t *max_age_ticks);

cdb_status cdb_ts_get_retention(cdb_db *db, uint64_t store, uint64_t series, int64_t *max_age_ticks)
{
    cdb_status r;
    cdb_db_lock(db);
    r = ts_get_retention_in(db, store, series, max_age_ticks);
    cdb_db_unlock(db);
    return r;
}

static cdb_status ts_get_retention_in(cdb_db *db, uint64_t store, uint64_t series,
                                      int64_t *max_age_ticks)
{
    ts_store *t;
    srec r;
    int found;
    cdb_status s;
    uint8_t k[9], v[8];
    size_t vlen;

    if (max_age_ticks == NULL)
        return CDB_E_INVALID_ARG;
    *max_age_ticks = 0;

    if ((s = ts_get(db, store, &t)) != CDB_OK)
        return s;
    if ((s = db->in_tx ? tx_series(db, t, series, &r, &found) : rec_get(t, series, &r, &found))
        != CDB_OK)
        return s;
    if (!found)
        return CDB_E_NOT_FOUND;

    k_retention(k, series);
    s = cdb_index_get(&t->series, k, sizeof k, v, sizeof v, &vlen, &found);
    if (s != CDB_OK && s != CDB_E_NOT_FOUND)
        return s;
    if (found && vlen == sizeof v)
        *max_age_ticks = (int64_t)cdb_load_u64(v, CDB_ORDER_BIG);
    else
        *max_age_ticks = 0;
    return CDB_OK;
}

static cdb_status ts_apply_retention_in(cdb_db *db, uint64_t store, uint64_t series, int64_t now_ts,
                                        int64_t *dropped_before);

cdb_status cdb_ts_apply_retention(cdb_db *db, uint64_t store, uint64_t series, int64_t now_ts,
                                  int64_t *dropped_before)
{
    cdb_status r;
    cdb_db_lock(db);
    r = ts_apply_retention_in(db, store, series, now_ts, dropped_before);
    cdb_db_unlock(db);
    return r;
}

static cdb_status ts_apply_retention_in(cdb_db *db, uint64_t store, uint64_t series, int64_t now_ts,
                                        int64_t *dropped_before)
{
    int64_t retention = 0;
    int64_t cutoff;
    cdb_status s;

    if (store == CDB_AUDIT_STORE_ID || (db->audit_store_id && store == db->audit_store_id))
        return CDB_E_SECURITY;

    /* #63 ADR-003: call the lock-free inner lookups/delete. ts_apply_retention_in
     * runs under cdb_db_lock on both reachable paths -- the explicit
     * cdb_ts_apply_retention wrapper and the write path (ts_append_in, which
     * already holds the lock) -- so a re-locking wrapper here would be a latent
     * re-lock. Explicit-path behaviour is unchanged (same cutoff, same deletes). */
    if ((s = ts_get_retention_in(db, store, series, &retention)) != CDB_OK)
        return s;

    if (retention <= 0) {
        if (dropped_before)
            *dropped_before = INT64_MIN;
        return CDB_OK;
    }

    cutoff = now_ts - retention;
    if (dropped_before)
        *dropped_before = cutoff;

    return ts_drop_before_in(db, store, series, cutoff);
}

/* -------------------------------------------------------- blocks */

/* A blocks-index row: the block's page, point count, and first and last
 * timestamps (first is the key). */
typedef struct blk {
    uint64_t lid;
    uint32_t count;
    int64_t first, last;
} blk;

/* The value: the block's address (8 bytes for a page, 10 for a nibblet:
 * spec 14.18.2), then the count (4) and last timestamp (8). */
static cdb_status blk_put(ts_store *t, uint64_t series, const blk *b)
{
    uint8_t k[16], v[BLOCK_VAL + 2u];
    size_t a = cdb_nib_addr_store(v, b->lid);
    cdb_store_u32(v + a, b->count, CDB_ORDER_BIG);
    cdb_store_u64(v + a + 4, (uint64_t)b->last, CDB_ORDER_BIG);
    return cdb_index_put(&t->blocks, k, k_series_ts(k, series, b->first), v, a + 12u);
}

static cdb_status blk_decode(const uint8_t *v, size_t vlen, blk *b)
{
    size_t a = vlen - 12u;
    cdb_status s;
    if (vlen != BLOCK_VAL && vlen != BLOCK_VAL + 2u)
        return CDB_E_CORRUPT;
    if ((s = cdb_nib_addr_load(v, a, &b->lid)) != CDB_OK)
        return s;
    b->count = cdb_load_u32(v + a, CDB_ORDER_BIG);
    b->last = (int64_t)cdb_load_u64(v + a + 4, CDB_ORDER_BIG);
    return CDB_OK;
}

/* A block nibblet moved (cdb_nib_merge): its row in the blocks index
 * points at the new address. CDB_E_NOT_FOUND: the store or block is gone. */
cdb_status cdb_ts_nib_moved(cdb_db *db, uint64_t store, const uint8_t *okey, size_t oklen,
                            uint64_t old_addr, uint64_t addr)
{
    uint8_t v[BLOCK_VAL + 2u];
    size_t vlen;
    ts_store *t;
    blk b = {0, 0, 0, 0};
    int found;
    cdb_status s;
    if (oklen != 16)
        return CDB_E_CORRUPT;
    s = ts_get(db, store, &t);
    if (s == CDB_E_NOT_FOUND || s == CDB_E_INVALID_ARG)
        return CDB_E_NOT_FOUND;
    if (s != CDB_OK)
        return s;
    if ((s = cdb_index_get(&t->blocks, okey, oklen, v, sizeof v, &vlen, &found)) != CDB_OK)
        return s;
    if (!found)
        return CDB_E_NOT_FOUND;
    if ((s = blk_decode(v, vlen, &b)) != CDB_OK)
        return s;
    if (b.lid != old_addr)
        return CDB_E_NOT_FOUND;
    b.lid = addr;
    b.first = key_ts(okey);
    return blk_put(t, cdb_load_u64(okey, CDB_ORDER_BIG), &b);
}

/* Frees a block's storage: its page, or its nibblet. */
static cdb_status blk_release(cdb_db *db, uint64_t addr)
{
    return cdb_nib_is(addr) ? cdb_nib_free(db, addr) : cdb_pager_free(&db->pager, addr);
}

static cdb_status blk_del(ts_store *t, uint64_t series, int64_t first)
{
    uint8_t k[16];
    int found;
    return cdb_index_delete(&t->blocks, k, k_series_ts(k, series, first), &found);
}

/* The series' first block whose key is at or after from; *found 0 when none. */
static cdb_status blk_at(cdb_db *db, ts_store *t, uint64_t series, int64_t from, blk *b, int *found)
{
    cdb_index_cursor c;
    uint8_t k[16], got[16], v[BLOCK_VAL + 2u];
    size_t klen, vlen;
    int done;
    cdb_status s;
    *found = 0;
    if ((s = cdb_index_seek(&c, &t->blocks, tbuf(db, B_CURSOR), k, k_series_ts(k, series, from)))
            != CDB_OK
        || (s = cdb_index_next(&c, got, sizeof got, &klen, v, sizeof v, &vlen, &done)) != CDB_OK)
        return s == CDB_E_BUFFER_TOO_SMALL ? CDB_E_CORRUPT : s;
    if (done || klen != 16 || cdb_load_u64(got, CDB_ORDER_BIG) != series)
        return CDB_OK;
    if ((s = blk_decode(v, vlen, b)) != CDB_OK)
        return s;
    b->first = key_ts(got);
    *found = 1;
    return CDB_OK;
}

/* Reads block b into the read buffer; *pl is its payload. */
static cdb_status blk_read(cdb_db *db, const ts_store *t, const blk *b, const uint8_t **pl,
                           size_t *len)
{
    cdb_page_header h;
    cdb_status s;
    if (cdb_nib_is(b->lid)) {
        /* A small block lives in a nibblet (spec 16.5). */
        *pl = tbuf(db, B_READ) + cdb_page_payload_offset(db->pager.fmt);
        return cdb_nib_get(db, b->lid, tbuf(db, B_READ) + cdb_page_payload_offset(db->pager.fmt),
                           capacity(db), len);
    }
    s = cdb_pager_read(&db->pager, b->lid, tbuf(db, B_READ), &h);
    if (s != CDB_OK)
        return s == CDB_E_NOT_FOUND ? CDB_E_CORRUPT : s;
    if (h.type != CDB_PAGE_TYPE_TS_BLOCK || h.store_id != t->slot.store_id)
        return CDB_E_CORRUPT;
    *pl = tbuf(db, B_READ) + cdb_page_payload_offset(db->pager.fmt);
    *len = h.payload_len;
    return CDB_OK;
}

/* Writes a block payload to logical page lid, tagged with the store. */
static cdb_status blk_write(cdb_db *db, const ts_store *t, uint64_t lid, const uint8_t *pl,
                            size_t len)
{
    cdb_page_header h;
    memset(&h, 0, sizeof h);
    h.type = CDB_PAGE_TYPE_TS_BLOCK;
    h.store_id = t->slot.store_id;
    return cdb_pager_write(&db->pager, lid, &h, pl, len);
}

/* Stores a block payload under the block's key (series, first): as a
 * nibblet when it is small (spec 16.5), otherwise on a page, reusing old's
 * page when old is one. old is the block's previous address (0: none) and
 * is released when not reused; *addr gets the new one. */
static cdb_status blk_store(cdb_db *db, const ts_store *t, uint64_t series, int64_t first,
                            uint64_t old, const uint8_t *pl, size_t len, uint64_t *addr)
{
    uint8_t k[16];
    cdb_status s;
    if (cdb_nib_fits(db, len)) {
        if (old && cdb_nib_is(old)) {
            int fits = 0;
            s = cdb_nib_rewrite(db, old, t->slot.store_id, CDB_NIB_KIND_TS_BLOCK, k,
                                k_series_ts(k, series, first), pl, len, &fits);
            if (s != CDB_OK)
                return s;
            if (fits) {
                *addr = old;
                return CDB_OK;
            }
        }
        if (old && (s = blk_release(db, old)) != CDB_OK)
            return s;
        return cdb_nib_put(db, t->slot.store_id, CDB_NIB_KIND_TS_BLOCK, k,
                           k_series_ts(k, series, first), pl, len, addr);
    }
    if (old && cdb_nib_is(old)) {
        if ((s = cdb_nib_free(db, old)) != CDB_OK)
            return s;
        old = 0; /* graduates to a page of its own */
    }
    if (old == 0 && (s = cdb_pager_alloc(&db->pager, &old)) != CDB_OK)
        return s;
    *addr = old;
    return blk_write(db, t, old, pl, len);
}

/* Writes points [0, n) of the work array (or the one point p) as new
 * blocks, splitting while they don't fit; *last gets the last block's key
 * and state when st is given. reuse: a page to write the first block to.
 * The points must all lie in one window (callers pass the points of one
 * block, or one point). Each block takes up to MAX_POINTS points; if they
 * don't fit a page, the count is halved until they do. late sets the block
 * flag that says late points were folded in. */
static cdb_status write_points(cdb_db *db, ts_store *t, const srec *r, uint64_t series,
                               const cdb_ts_point *pts, size_t n, int late, uint64_t reuse,
                               int64_t *last_key, cdb_tsblock_state *st)
{
    size_t done = 0;
    cdb_ts_layout L;
    cdb_status s;
    while (done < n) {
        size_t take = n - done, len = 0;
        blk b = {0, 0, 0, 0};
        if (take > CDB_TS_BLOCK_MAX_POINTS)
            take = CDB_TS_BLOCK_MAX_POINTS;
        layout_of(r, series, pts[done].ts, &L);
        if (late)
            L.flags |= CDB_TS_BLOCK_LATE;
        for (;;) {
            s = cdb_tsblock_build(&L, pts + done, take, db->pager.order, tbuf(db, B_OUT),
                                  capacity(db), &len, st);
            if (s != CDB_E_OVERFLOW || take == 1)
                break;
            take /= 2; /* split: halve until it fits */
        }
        if (s != CDB_OK)
            return s;
        if ((s = blk_store(db, t, series, pts[done].ts, reuse, tbuf(db, B_OUT), len, &b.lid))
            != CDB_OK)
            return s;
        reuse = 0;
        b.count = (uint32_t)take;
        b.first = pts[done].ts;
        b.last = pts[done + take - 1].ts;
        if ((s = blk_put(t, series, &b)) != CDB_OK)
            return s;
        if (last_key)
            *last_key = b.first;
        done += take;
    }
    return CDB_OK;
}

/* The block holding ts, or where it belongs: the last block of ts's window
 * starting at or before ts, else the window's first block. */
static cdb_status blk_for(cdb_db *db, ts_store *t, const srec *r, uint64_t series, int64_t ts,
                          blk *b, int *found)
{
    int64_t ws = window_of(ts, r->def.window), we = window_end(ws, r->def.window), from = ws;
    blk cur = {0, 0, 0, 0};
    int f;
    cdb_status s;
    *found = 0;
    for (;;) {
        if ((s = blk_at(db, t, series, from, &cur, &f)) != CDB_OK)
            return s;
        if (!f || cur.first >= we || (cur.first > ts && *found))
            return CDB_OK;
        *b = cur;
        *found = 1;
        if (cur.first > ts || cur.first == INT64_MAX)
            return CDB_OK;
        from = cur.first + 1;
    }
}

/* -------------------------------------------------------- applying points */

static cdb_status write_row(const srec *r, const cdb_ts_point *p, cdb_byte_order o, uint8_t *out,
                            size_t cap, size_t *len);

/* Tells the application and the audit log about a collision (spec 10.6, 10.7).
 * Called from the apply, so it is called again for the same point on recovery. */
static void collided(cdb_db *db, const ts_store *t, uint64_t series, int64_t ts,
                     const void *old_val, size_t old_len)
{
    (void)cdb_audit_log(db, CDB_AUDIT_COLLISION, 0, t->slot.store_id, series, old_val, old_len);
    if (db->cfg.ts_collision)
        db->cfg.ts_collision(db->cfg.ts_collision_ctx, t->slot.store_id, series, ts);
}

/* Merges point p into the block it belongs to: a new point, a duplicate (no
 * change) or a collision (its fields replace the stored ones).
 * The block is decoded into the work array, edited there, and rewritten
 * (to its own page first). If it was the series' newest block, the record's
 * newest-block key and encoder state follow the rewrite. */
static cdb_status merge_point(cdb_db *db, ts_store *t, srec *r, uint64_t series,
                              const cdb_ts_point *p)
{
    cdb_ts_point *pts = work(db);
    const uint8_t *pl;
    size_t len, n, i;
    cdb_ts_layout L;
    blk b = {0, 0, 0, 0};
    int found, latest;
    cdb_status s;

    if ((s = blk_for(db, t, r, series, p->ts, &b, &found)) != CDB_OK)
        return s;
    if (!found)
        return write_points(db, t, r, series, p, 1, 1, 0, NULL, NULL); /* an empty window */
    if ((s = blk_read(db, t, &b, &pl, &len)) != CDB_OK
        || (s = cdb_tsblock_decode(pl, len, db->pager.order, &L, pts, CDB_TS_BLOCK_MAX_POINTS, &n,
                                   NULL))
               != CDB_OK)
        return s;
    for (i = 0; i < n && pts[i].ts < p->ts; i++)
        ;
    if (i < n && pts[i].ts == p->ts) {
        unsigned f;
        cdb_ts_point merged = pts[i];
        if (same_values(&r->def, &pts[i], p))
            return CDB_OK; /* a true duplicate is stored once */
        for (f = 0; f < r->def.nfields; f++)
            if (p->v[f].present)
                merged.v[f] = p->v[f];
        if (same_values(&r->def, &pts[i], &merged))
            return CDB_OK; /* nothing changes */
        {
            /* The overwritten value must reach the audit log in full (spec
             * 10.6). It was decoded from one block (<= one page), so the page
             * buffer is its true upper bound; a fixed 512-byte buffer dropped
             * larger rows to an empty audit record. B_OUT is free here (the
             * block is rewritten by write_points below), and cdb_audit_log
             * copies the bytes before any reuse. Fail closed on a write_row
             * error rather than record an empty replaced value (FR1). */
            uint8_t *old_buf = tbuf(db, B_OUT);
            size_t old_len = 0;
            if ((s = write_row(r, &pts[i], db->pager.order, old_buf, capacity(db), &old_len))
                != CDB_OK)
                return s;
            collided(db, t, series, p->ts, old_buf, old_len);
        }
        pts[i] = merged;
    } else {
        memmove(&pts[i + 1], &pts[i], (n - i) * sizeof *pts);
        pts[i] = *p;
        n++;
    }
    /* The block is written again; its key may change, and it may split. */
    latest = b.first == r->last_block;
    if ((s = blk_del(t, series, b.first)) != CDB_OK)
        return s;
    if (latest)
        return write_points(db, t, r, series, pts, n, 1, b.lid, &r->last_block, &r->st);
    return write_points(db, t, r, series, pts, n, 1, b.lid, NULL, NULL);
}

/* The latest block's last point, decoded into the work array's first slot. */
static cdb_status last_point(cdb_db *db, ts_store *t, const srec *r, uint64_t series,
                             cdb_ts_point **last)
{
    cdb_ts_point *pts = work(db);
    const uint8_t *pl;
    size_t len, n;
    cdb_ts_layout L;
    blk b = {0, 0, 0, 0};
    int found;
    cdb_status s;
    if ((s = blk_at(db, t, series, r->last_block, &b, &found)) != CDB_OK)
        return s;
    if (!found || b.first != r->last_block)
        return CDB_E_CORRUPT;
    if ((s = blk_read(db, t, &b, &pl, &len)) != CDB_OK
        || (s = cdb_tsblock_decode(pl, len, db->pager.order, &L, pts, CDB_TS_BLOCK_MAX_POINTS, &n,
                                   NULL))
               != CDB_OK)
        return s;
    *last = &pts[n - 1];
    return CDB_OK;
}

/* Applies one point. Never fails for logical reasons.
 * Three cases: the series' first point (a new block); a point newer than
 * every stored one (append to the newest block if it is in the same window
 * and fits, else start a new block; with change-of-value, skip it when it
 * equals the last point); an older or equal point (merged, unless held). */
static cdb_status apply_point(cdb_db *db, ts_store *t, srec *r, uint64_t series,
                              const cdb_ts_point *p)
{
    cdb_status s;
    if (!r->has_points) {
        r->has_points = 1;
        r->last_ts = p->ts;
        return write_points(db, t, r, series, p, 1, 0, 0, &r->last_block, &r->st);
    }
    if (p->ts > r->last_ts) {
        blk b = {0, 0, 0, 0};
        int found;
        if (r->def.change_of_value) {
            cdb_ts_point *last;
            if ((s = last_point(db, t, r, series, &last)) != CDB_OK)
                return s;
            if (same_values(&r->def, last, p))
                return CDB_OK; /* the value has not changed (spec 10.6) */
        }
        r->last_ts = p->ts;
        if (window_of(p->ts, r->def.window) == window_of(r->last_block, r->def.window)) {
            const uint8_t *pl;
            size_t len, out;
            cdb_tsblock_state st = r->st;
            if ((s = blk_at(db, t, series, r->last_block, &b, &found)) != CDB_OK)
                return s;
            if (!found || b.first != r->last_block)
                return CDB_E_CORRUPT;
            if ((s = blk_read(db, t, &b, &pl, &len)) != CDB_OK)
                return s;
            s = cdb_tsblock_append(pl, len, db->pager.order, &st, p, tbuf(db, B_OUT), capacity(db),
                                   &out);
            if (s == CDB_OK) {
                r->st = st;
                b.count++;
                b.last = p->ts;
                if ((s = blk_store(db, t, series, b.first, b.lid, tbuf(db, B_OUT), out, &b.lid))
                    != CDB_OK)
                    return s;
                return blk_put(t, series, &b);
            }
            if (s != CDB_E_OVERFLOW)
                return s;
        }
        return write_points(db, t, r, series, p, 1, 0, 0, &r->last_block, &r->st); /* a new block */
    }
    if (t->late_mode == CDB_TS_LATE_HOLD && p->ts < r->last_ts)
        return CDB_OK; /* held: the caller parks it */
    return merge_point(db, t, r, series, p);
}

/* Parks a late point until reconciliation (hold and forward). */
static cdb_status hold(ts_store *t, uint64_t series, int64_t ts, const uint8_t *obj, size_t len)
{
    uint8_t k[16];
    t->held_any = 1;
    return cdb_index_put(&t->held, k, k_series_ts(k, series, ts), obj, len);
}

/* Removes every point older than ts. Blocks are taken oldest first: a
 * block wholly before ts is freed; the block that straddles ts is
 * rewritten with its remaining points, and the walk stops there. */
static cdb_status drop_before(cdb_db *db, ts_store *t, srec *r, uint64_t series, int64_t ts)
{
    for (;;) {
        blk b = {0, 0, 0, 0};
        int found;
        cdb_status s = blk_at(db, t, series, INT64_MIN, &b, &found);
        if (s != CDB_OK)
            return s;
        if (!found || b.first >= ts)
            break;
        if ((s = blk_del(t, series, b.first)) != CDB_OK)
            return s;
        if (b.last < ts) {
            if ((s = blk_release(db, b.lid)) != CDB_OK)
                return s;
            if (b.first == r->last_block)
                r->has_points = 0; /* the newest block went: nothing is left */
        } else {
            cdb_ts_point *pts = work(db);
            const uint8_t *pl;
            size_t len, n, i;
            cdb_ts_layout L;
            int latest = b.first == r->last_block;
            if ((s = blk_read(db, t, &b, &pl, &len)) != CDB_OK
                || (s = cdb_tsblock_decode(pl, len, db->pager.order, &L, pts,
                                           CDB_TS_BLOCK_MAX_POINTS, &n, NULL))
                       != CDB_OK)
                return s;
            for (i = 0; i < n && pts[i].ts < ts; i++)
                ;
            s = latest ? write_points(db, t, r, series, pts + i, n - i,
                                      (L.flags & CDB_TS_BLOCK_LATE) != 0, b.lid, &r->last_block,
                                      &r->st)
                       : write_points(db, t, r, series, pts + i, n - i,
                                      (L.flags & CDB_TS_BLOCK_LATE) != 0, b.lid, NULL, NULL);
            if (s != CDB_OK)
                return s;
            break; /* later blocks are newer than ts */
        }
    }
    /* Held points older than ts go too. Their values (at most a page) are
     * read into the output buffer and not used. */
    for (;;) {
        cdb_index_cursor c;
        uint8_t k[16], got[16];
        size_t klen, vlen;
        int done, found;
        cdb_status s =
            cdb_index_seek(&c, &t->held, tbuf(db, B_CURSOR), k, k_series_ts(k, series, INT64_MIN));
        if (s == CDB_OK)
            s = cdb_index_next(&c, got, sizeof got, &klen, tbuf(db, B_OUT), db->pager.page_size,
                               &vlen, &done);
        if (s != CDB_OK)
            return s;
        if (done || klen != 16 || cdb_load_u64(got, CDB_ORDER_BIG) != series || key_ts(got) >= ts)
            return CDB_OK;
        if ((s = cdb_index_delete(&t->held, got, 16, &found)) != CDB_OK)
            return s;
    }
}

/* -------------------------------------------------------- apply */

/* The time-series apply. *handled is 0 when the store is not a time-series
 * store. Records that no longer make sense (a create of an existing series,
 * an append to a missing one, a malformed payload) are skipped. The series
 * record is written back after every change, since it carries the encoder
 * state. */
cdb_status cdb_ts_apply(cdb_db *db, const cdb_delta *d, int *handled)
{
    ts_store *t;
    srec r;
    int found;
    cdb_status s = ts_get(db, d->store_id, &t);
    *handled = 0;
    if (s == CDB_E_INVALID_ARG || s == CDB_E_UNSUPPORTED)
        return CDB_OK; /* not a time-series store */
    *handled = 1;
    if (s == CDB_E_NOT_FOUND)
        return CDB_OK; /* dropped */
    if (s != CDB_OK)
        return s;
    if (d->entry_id >= t->next_entry) {
        t->next_entry = d->entry_id + 1; /* replay never hands an ID out again */
        t->dirty = 1;
    }
    if ((s = rec_get(t, d->entry_id, &r, &found)) != CDB_OK)
        return s;
    switch (d->op) {
    case CDB_OP_INSERT: {
        const uint8_t *key;
        size_t klen;
        uint8_t v[8];
        if (found || !decode_create(d->data, d->len, &r.def, &key, &klen))
            return CDB_OK;
        r.has_points = 0;
        r.last_ts = r.last_block = 0;
        memset(&r.st, 0, sizeof r.st);
        cdb_store_u64(v, d->entry_id, CDB_ORDER_BIG);
        if ((s = cdb_index_put(&t->keys, key, klen, v, sizeof v)) != CDB_OK)
            return s;
        return rec_put(t, d->entry_id, &r);
    }
    case CDB_OP_PATCH: {
        uint64_t count;
        size_t at, k;
        if (!found || cdb_varint_decode(d->data, d->len, &count, &k) != CDB_OK)
            return CDB_OK;
        at = k;
        while (count-- > 0) {
            cdb_ts_point p;
            int64_t ts;
            const uint8_t *obj;
            size_t olen;
            if (!next_point(d->data, d->len, &at, &ts, &obj, &olen))
                break;
            if (point_of(&r.def, ts, obj, olen, db->pager.order, &p) != CDB_OK)
                continue; /* checked when made: only a damaged record lands here */
            /* Hold mode: late points wait in the held index, unseen by
             * reads, until reconciliation folds them in. */
            if (r.has_points && ts < r.last_ts && t->late_mode == CDB_TS_LATE_HOLD) {
                if ((s = hold(t, d->entry_id, ts, obj, olen)) != CDB_OK)
                    return s;
                continue;
            }
            if ((s = apply_point(db, t, &r, d->entry_id, &p)) != CDB_OK)
                return s;
        }
        return rec_put(t, d->entry_id, &r);
    }
    case CDB_OP_DELETE:
        if (!found || d->len != 8)
            return CDB_OK;
        if ((s = drop_before(db, t, &r, d->entry_id, (int64_t)cdb_load_u64(d->data, CDB_ORDER_BIG)))
            != CDB_OK)
            return s;
        return rec_put(t, d->entry_id, &r);
    default: return CDB_OK;
    }
}

/* At reconciliation: held points are folded into their blocks, oldest
 * first; entry counters reach the catalog. */
cdb_status cdb_ts_flush(cdb_db *db)
{
    cdb_slot_iter it;
    ts_store *t;
    for (t = (ts_store *)cdb_slots_first(&db->ts_slots, &it); t != NULL;
         t = (ts_store *)cdb_slots_next(&it)) {
        cdb_status s;
        for (;;) {
            /* The held point's values go in record_buf: reconciliation is
             * not reading the journal while it flushes. */
            uint8_t *obj = db->cfg.record_buf;
            cdb_index_cursor c;
            uint8_t k[16];
            size_t klen, vlen;
            int done, found;
            uint64_t series;
            cdb_ts_point p;
            srec r;
            /* Take the first held row (in series, then time order), delete
             * it, and merge the point into its block. */
            if ((s = cdb_index_seek(&c, &t->held, tbuf(db, B_CURSOR), NULL, 0)) != CDB_OK
                || (s = cdb_index_next(&c, k, sizeof k, &klen, obj, db->cfg.record_buf_size, &vlen,
                                       &done))
                       != CDB_OK)
                return s;
            if (done)
                break;
            if (klen != 16)
                return CDB_E_CORRUPT;
            series = cdb_load_u64(k, CDB_ORDER_BIG);
            if ((s = cdb_index_delete(&t->held, k, 16, &found)) != CDB_OK
                || (s = rec_get(t, series, &r, &found)) != CDB_OK)
                return s;
            if (!found || point_of(&r.def, key_ts(k), obj, vlen, db->pager.order, &p) != CDB_OK)
                continue;
            if ((s = merge_point(db, t, &r, series, &p)) != CDB_OK
                || (s = rec_put(t, series, &r)) != CDB_OK)
                return s;
        }
        t->held_any = 0;
        if ((s = save_store(db, t)) != CDB_OK)
            return s;
    }
    return CDB_OK;
}

/* -------------------------------------------------------- reading */

/* Encodes a point's present fields as an object into out (the form
 * cdb_ts_range returns). */
static cdb_status write_row(const srec *r, const cdb_ts_point *p, cdb_byte_order o, uint8_t *out,
                            size_t cap, size_t *len)
{
    cdb_value_writer w;
    unsigned f;
    cdb_value_writer_init(&w, out, cap, o, CDB_DECIMAL_UNBOUNDED);
    cdb_value_begin_object(&w);
    for (f = 0; f < r->def.nfields; f++) {
        const cdb_ts_val *v = &p->v[f];
        if (!v->present)
            continue;
        cdb_value_field(&w, r->def.fields[f].id);
        switch (r->def.fields[f].type) {
        case CDB_TYPE_INT: cdb_value_write_int(&w, (int64_t)v->bits); break;
        case CDB_TYPE_F64: {
            double d;
            memcpy(&d, &v->bits, 8);
            cdb_value_write_f64(&w, d);
            break;
        }
        case CDB_TYPE_F32: {
            uint32_t b = (uint32_t)v->bits;
            float x;
            memcpy(&x, &b, 4);
            cdb_value_write_f32(&w, x);
            break;
        }
        case CDB_TYPE_BOOL: cdb_value_write_bool(&w, v->bits != 0); break;
        case CDB_TYPE_STRING: cdb_value_write_string(&w, (const char *)v->bytes, v->len); break;
        default: cdb_value_write_encoded(&w, v->bytes, v->len); break;
        }
    }
    cdb_value_end_object(&w);
    *len = cdb_value_writer_len(&w);
    return w.error;
}

static cdb_status ts_range_in(cdb_db *db, uint64_t store, uint64_t series, int64_t from, int64_t to,
                              uint8_t *buf, size_t cap, cdb_ts_row *rows, size_t max, size_t *n,
                              int64_t *next);

cdb_status cdb_ts_range(cdb_db *db, uint64_t store, uint64_t series, int64_t from, int64_t to,
                        uint8_t *buf, size_t cap, cdb_ts_row *rows, size_t max, size_t *n,
                        int64_t *next)
{
    cdb_status r;
    cdb_db_lock(db);
    r = ts_range_in(db, store, series, from, to, buf, cap, rows, max, n, next);
    cdb_db_unlock(db);
    return r;
}

static cdb_status ts_range_in(cdb_db *db, uint64_t store, uint64_t series, int64_t from, int64_t to,
                              uint8_t *buf, size_t cap, cdb_ts_row *rows, size_t max, size_t *n,
                              int64_t *next)
{
    ts_store *t;
    srec r;
    size_t used = 0;
    int64_t at;
    int found;
    cdb_status s;
    *n = 0;
    *next = to;
    if ((s = ts_get(db, store, &t)) != CDB_OK)
        return s;
    if ((s = rec_get(t, series, &r, &found)) != CDB_OK)
        return s;
    if (!found)
        return CDB_E_NOT_FOUND;
    if (!r.has_points || from >= to)
        return CDB_OK;
    /* Blocks never cross a window, so the first block that can hold `from`
     * starts at or after its window's start. Walk the blocks in key order,
     * decoding those that overlap [from, to). Held points are not seen.
     * When rows or buf run out, *next is the first point not returned (and
     * CDB_E_BUFFER_TOO_SMALL if not even one row fit). */
    at = window_of(from, r.def.window);
    for (;;) {
        cdb_ts_point *pts = work(db);
        const uint8_t *pl;
        size_t len, cnt, i;
        cdb_ts_layout L;
        blk b = {0, 0, 0, 0};
        if ((s = blk_at(db, t, series, at, &b, &found)) != CDB_OK)
            return s;
        if (!found || b.first >= to)
            return CDB_OK;
        if (b.last >= from) {
            if ((s = blk_read(db, t, &b, &pl, &len)) != CDB_OK
                || (s = cdb_tsblock_decode(pl, len, db->pager.order, &L, pts,
                                           CDB_TS_BLOCK_MAX_POINTS, &cnt, NULL))
                       != CDB_OK)
                return s;
            for (i = 0; i < cnt; i++) {
                size_t rl;
                if (pts[i].ts < from)
                    continue;
                if (pts[i].ts >= to)
                    return CDB_OK;
                if (*n == max
                    || write_row(&r, &pts[i], db->pager.order, buf + used, cap - used, &rl)
                           != CDB_OK) {
                    *next = pts[i].ts; /* full: continue from this point */
                    return *n ? CDB_OK : CDB_E_BUFFER_TOO_SMALL;
                }
                rows[*n].ts = pts[i].ts;
                rows[*n].off = used;
                rows[*n].len = rl;
                used += rl;
                (*n)++;
            }
        }
        if (b.first == INT64_MAX)
            return CDB_OK;
        at = b.first + 1;
    }
}

static cdb_status ts_live_in_tx_in(cdb_db *db, uint64_t store, uint64_t series, int *live);

cdb_status cdb_ts_live_in_tx(cdb_db *db, uint64_t store, uint64_t series, int *live)
{
    cdb_status r;
    cdb_db_lock(db);
    r = ts_live_in_tx_in(db, store, series, live);
    cdb_db_unlock(db);
    return r;
}

static cdb_status ts_live_in_tx_in(cdb_db *db, uint64_t store, uint64_t series, int *live)
{
    cdb_store_info info;
    ts_store *t;
    srec r;
    int found = 0;
    cdb_status s;
    *live = 0;
    if (!db->has_catalog)
        return CDB_E_UNSUPPORTED;
    if ((s = cdb_catalog_get_store(&db->catalog, store, &info)) != CDB_OK)
        return s;
    if (info.model != CDB_MODEL_TIME_SERIES)
        return CDB_E_INVALID_ARG;
    if (info.flags & CDB_STORE_DROPPED)
        return CDB_OK;
    if ((s = db->in_tx ? tx_store(db, store, &t) : ts_get(db, store, &t)) != CDB_OK)
        return s;
    if ((s = db->in_tx ? tx_series(db, t, series, &r, &found) : rec_get(t, series, &r, &found))
        != CDB_OK)
        return s;
    *live = found;
    return CDB_OK;
}

static cdb_status ts_point_live_in_tx_in(cdb_db *db, uint64_t store, uint64_t series, int64_t ts,
                                         int *live);

cdb_status cdb_ts_point_live_in_tx(cdb_db *db, uint64_t store, uint64_t series, int64_t ts,
                                   int *live)
{
    cdb_status r;
    cdb_db_lock(db);
    r = ts_point_live_in_tx_in(db, store, series, ts, live);
    cdb_db_unlock(db);
    return r;
}

static cdb_status ts_point_live_in_tx_in(cdb_db *db, uint64_t store, uint64_t series, int64_t ts,
                                         int *live)
{
    cdb_store_info info;
    ts_store *t;
    srec r;
    int found = 0, in_tx_appended = 0, in_tx_dropped = 0;
    int64_t at;
    blk b = {0, 0, 0, 0};
    int bfound = 0;
    cdb_status s;

    *live = 0;
    if (!db->has_catalog)
        return CDB_E_UNSUPPORTED;
    if ((s = cdb_catalog_get_store(&db->catalog, store, &info)) != CDB_OK)
        return s;
    if (info.model != CDB_MODEL_TIME_SERIES)
        return CDB_E_INVALID_ARG;
    if (info.flags & CDB_STORE_DROPPED)
        return CDB_OK;
    if ((s = db->in_tx ? tx_store(db, store, &t) : ts_get(db, store, &t)) != CDB_OK)
        return s;
    if ((s = db->in_tx ? tx_series(db, t, series, &r, &found) : rec_get(t, series, &r, &found))
        != CDB_OK)
        return s;
    if (!found)
        return CDB_OK;

    if (db->in_tx) {
        uint64_t off = db->tx_start;
        txrec x;
        int done;
        for (;;) {
            if ((s = tx_next(db, t, &off, &x, &done)) != CDB_OK || done)
                break;
            if (x.series != series)
                continue;
            if (x.op == CDB_OP_DELETE && x.len >= 8) {
                int64_t drop_ts = (int64_t)cdb_load_u64(x.data, CDB_ORDER_BIG);
                if (ts < drop_ts)
                    in_tx_dropped = 1;
            } else if (x.op == CDB_OP_PATCH) {
                uint64_t count;
                size_t at_idx, k;
                if (cdb_varint_decode(x.data, x.len, &count, &k) == CDB_OK) {
                    at_idx = k;
                    while (count-- > 0) {
                        int64_t pt_ts;
                        const uint8_t *obj;
                        size_t olen;
                        if (!next_point(x.data, x.len, &at_idx, &pt_ts, &obj, &olen))
                            break;
                        if (pt_ts == ts) {
                            in_tx_appended = 1;
                            in_tx_dropped = 0;
                        }
                    }
                }
            }
        }
    }

    if (in_tx_appended) {
        *live = 1;
        return CDB_OK;
    }
    if (in_tx_dropped) {
        *live = 0;
        return CDB_OK;
    }

    if (!r.has_points)
        return CDB_OK;

    at = window_of(ts, r.def.window);
    if ((s = blk_at(db, t, series, at, &b, &bfound)) != CDB_OK)
        return s;
    while (bfound && b.first <= ts) {
        if (b.last >= ts) {
            cdb_ts_point *pts = work(db);
            const uint8_t *pl;
            size_t len, cnt, i;
            cdb_ts_layout L;
            if ((s = blk_read(db, t, &b, &pl, &len)) != CDB_OK)
                return s;
            if ((s = cdb_tsblock_decode(pl, len, db->pager.order, &L, pts, CDB_TS_BLOCK_MAX_POINTS,
                                        &cnt, NULL))
                != CDB_OK)
                return s;
            for (i = 0; i < cnt; i++) {
                if (pts[i].ts == ts) {
                    *live = 1;
                    return CDB_OK;
                }
            }
        }
        if (b.first == INT64_MAX)
            break;
        if ((s = blk_at(db, t, series, b.first + 1, &b, &bfound)) != CDB_OK)
            return s;
    }

    {
        uint8_t hk[16], hv[1];
        size_t hvlen;
        int hfound;
        if ((s = cdb_index_get(&t->held, hk, k_series_ts(hk, series, ts), hv, 0, &hvlen, &hfound))
                == CDB_OK
            && hfound) {
            *live = 1;
            return CDB_OK;
        }
    }

    return CDB_OK;
}

/* -------------------------------------------------------- downsampling */

typedef struct agg_state {
    int count;
    double sum_f64;
    double min_f64;
    double max_f64;
    int64_t sum_i64;
    int64_t min_i64;
    int64_t max_i64;
    cdb_value first_val;
    uint8_t first_payload[CDB_TS_DS_PAYLOAD_MAX];
    int have_first;
    cdb_value last_val;
    uint8_t last_payload[CDB_TS_DS_PAYLOAD_MAX];
    int have_last;
    cdb_decimal_agg dec; /* exact DECIMAL SUM/MIN/MAX/AVG (spec 10.4, #40) */
} agg_state;

/* Whether an aggregation reduces values numerically (so a field type that
 * cannot be so reduced must fail closed rather than emit a silent 0). COUNT,
 * FIRST and LAST work on any type and are not numeric in this sense. */
static int agg_is_numeric(uint16_t agg)
{
    return agg == CDB_TS_AGG_SUM || agg == CDB_TS_AGG_AVG || agg == CDB_TS_AGG_MIN
           || agg == CDB_TS_AGG_MAX;
}

static void write_agg_val(cdb_value_writer *w, const cdb_value *v)
{
    switch (v->type) {
    case CDB_TYPE_INT: cdb_value_write_int(w, v->as.i64); break;
    case CDB_TYPE_F64: cdb_value_write_f64(w, v->as.f64); break;
    case CDB_TYPE_F32: cdb_value_write_f32(w, v->as.f32); break;
    case CDB_TYPE_BOOL: cdb_value_write_bool(w, v->as.boolean); break;
    case CDB_TYPE_STRING:
        cdb_value_write_string(w, (const char *)v->payload, v->payload_len);
        break;
    case CDB_TYPE_BINARY: cdb_value_write_binary(w, v->payload, v->payload_len); break;
    default: cdb_value_write_encoded(w, v->payload, v->payload_len); break;
    }
}

static cdb_status flush_downsample_bucket(cdb_db *db, const cdb_ts_downsample_spec *spec,
                                          const cdb_ts_def *dst_def, const cdb_ts_def *src_def,
                                          int64_t bucket_ts, const agg_state *aggs)
{
    uint8_t enc_buf[CDB_TS_DS_ENC_MAX];
    size_t enc_cap = capacity(db) < sizeof enc_buf ? capacity(db) : sizeof enc_buf;
    cdb_value_writer w;
    cdb_ts_in pin;
    size_t enc_len;
    unsigned df;
    uint8_t dbe[CDB_DEC_EMIT_MAX]; /* scratch for an emitted DECIMAL aggregate */
    size_t dlen;
    uint64_t dsc;
    cdb_status ds;

    cdb_value_writer_init(&w, enc_buf, enc_cap, db->pager.order, CDB_DECIMAL_UNBOUNDED);
    cdb_value_begin_object(&w);

    for (df = 0; df < dst_def->nfields; df++) {
        uint64_t fid = dst_def->fields[df].id;
        uint8_t ftype = dst_def->fields[df].type;
        int sf = -1;
        unsigned s_idx;

        for (s_idx = 0; s_idx < src_def->nfields; s_idx++) {
            if (src_def->fields[s_idx].id == fid) {
                sf = (int)s_idx;
                break;
            }
        }
        if (sf < 0 && df < src_def->nfields)
            sf = (int)df;
        if (sf < 0 || aggs[sf].count == 0)
            continue;

        cdb_value_field(&w, fid);
        switch (spec->field_aggs[sf]) {
        case CDB_TS_AGG_COUNT: cdb_value_write_int(&w, (int64_t)aggs[sf].count); break;
        case CDB_TS_AGG_SUM:
            if (ftype == CDB_TYPE_INT)
                cdb_value_write_int(&w, aggs[sf].sum_i64);
            else if (ftype == CDB_TYPE_F32)
                cdb_value_write_f32(&w, (float)aggs[sf].sum_f64);
            else if (ftype == CDB_TYPE_DECIMAL) {
                ds = cdb_decimal_agg_sum(&aggs[sf].dec, &dsc, dbe, sizeof dbe, &dlen);
                if (ds != CDB_OK)
                    return ds;
                if ((ds = cdb_value_write_decimal(&w, dsc, dbe, dlen)) != CDB_OK)
                    return ds;
            } else
                cdb_value_write_f64(&w, aggs[sf].sum_f64);
            break;
        case CDB_TS_AGG_MIN:
            if (ftype == CDB_TYPE_INT)
                cdb_value_write_int(&w, aggs[sf].min_i64);
            else if (ftype == CDB_TYPE_F32)
                cdb_value_write_f32(&w, (float)aggs[sf].min_f64);
            else if (ftype == CDB_TYPE_DECIMAL) {
                ds = cdb_decimal_agg_min(&aggs[sf].dec, &dsc, dbe, sizeof dbe, &dlen);
                if (ds != CDB_OK)
                    return ds;
                if ((ds = cdb_value_write_decimal(&w, dsc, dbe, dlen)) != CDB_OK)
                    return ds;
            } else
                cdb_value_write_f64(&w, aggs[sf].min_f64);
            break;
        case CDB_TS_AGG_MAX:
            if (ftype == CDB_TYPE_INT)
                cdb_value_write_int(&w, aggs[sf].max_i64);
            else if (ftype == CDB_TYPE_F32)
                cdb_value_write_f32(&w, (float)aggs[sf].max_f64);
            else if (ftype == CDB_TYPE_DECIMAL) {
                ds = cdb_decimal_agg_max(&aggs[sf].dec, &dsc, dbe, sizeof dbe, &dlen);
                if (ds != CDB_OK)
                    return ds;
                if ((ds = cdb_value_write_decimal(&w, dsc, dbe, dlen)) != CDB_OK)
                    return ds;
            } else
                cdb_value_write_f64(&w, aggs[sf].max_f64);
            break;
        case CDB_TS_AGG_FIRST:
            if (aggs[sf].have_first)
                write_agg_val(&w, &aggs[sf].first_val);
            break;
        case CDB_TS_AGG_LAST:
            if (aggs[sf].have_last)
                write_agg_val(&w, &aggs[sf].last_val);
            break;
        case CDB_TS_AGG_AVG:
        default:
            if (ftype == CDB_TYPE_INT)
                cdb_value_write_int(&w, aggs[sf].sum_i64 / (int64_t)aggs[sf].count);
            else if (ftype == CDB_TYPE_F32)
                cdb_value_write_f32(&w, (float)(aggs[sf].sum_f64 / (double)aggs[sf].count));
            else if (ftype == CDB_TYPE_DECIMAL) {
                ds = cdb_decimal_agg_avg(&aggs[sf].dec, &dsc, dbe, sizeof dbe, &dlen);
                if (ds != CDB_OK)
                    return ds;
                if ((ds = cdb_value_write_decimal(&w, dsc, dbe, dlen)) != CDB_OK)
                    return ds;
            } else
                cdb_value_write_f64(&w, aggs[sf].sum_f64 / (double)aggs[sf].count);
            break;
        }
    }
    cdb_value_end_object(&w);
    /* The bucket object is untrusted-size aggregated data. If it overflowed
     * the page-sized buffer, fail closed with a typed error instead of
     * appending the short, invalid object the unchecked writer would leave
     * behind (FR3). CDB_E_BUFFER_TOO_SMALL from the writer is reported as the
     * time-series layer's over-capacity code, CDB_E_OVERFLOW. */
    if (w.error != CDB_OK)
        return w.error == CDB_E_BUFFER_TOO_SMALL ? CDB_E_OVERFLOW : w.error;
    enc_len = cdb_value_writer_len(&w);

    pin.ts = bucket_ts;
    pin.use_clock = 0;
    pin.values = enc_buf;
    pin.len = enc_len;

    return cdb_ts_append(db, spec->dst_store, spec->dst_series, &pin, 1);
}

static cdb_status ts_downsample_run_in(cdb_db *db, const cdb_ts_downsample_spec *spec,
                                       int64_t from_ts, int64_t to_ts, size_t *points_generated);

cdb_status cdb_ts_downsample_run(cdb_db *db, const cdb_ts_downsample_spec *spec, int64_t from_ts,
                                 int64_t to_ts, size_t *points_generated)
{
    cdb_status r;
    cdb_db_lock(db);
    r = ts_downsample_run_in(db, spec, from_ts, to_ts, points_generated);
    cdb_db_unlock(db);
    return r;
}

static cdb_status ts_downsample_run_in(cdb_db *db, const cdb_ts_downsample_spec *spec,
                                       int64_t from_ts, int64_t to_ts, size_t *points_generated)
{
    cdb_ts_def src_def, dst_def;
    agg_state aggs[CDB_TS_MAX_FIELDS];
    cdb_ts_row rows[32];
    uint8_t row_buf[4096];
    int64_t cur_from, cur_bucket = 0;
    int in_bucket = 0, tx_opened = 0;
    size_t generated = 0;
    cdb_status s;

    if (db == NULL || spec == NULL || points_generated == NULL)
        return CDB_E_INVALID_ARG;
    if (spec->bucket_step <= 0 || from_ts >= to_ts)
        return CDB_E_INVALID_ARG;

    if (spec->src_store == CDB_AUDIT_STORE_ID || spec->dst_store == CDB_AUDIT_STORE_ID)
        return CDB_E_SECURITY;
    if (db->audit_store_id
        && (spec->src_store == db->audit_store_id || spec->dst_store == db->audit_store_id))
        return CDB_E_SECURITY;

    *points_generated = 0;

    if ((s = cdb_ts_describe(db, spec->src_store, spec->src_series, &src_def)) != CDB_OK)
        return s;
    if ((s = cdb_ts_describe(db, spec->dst_store, spec->dst_series, &dst_def)) != CDB_OK)
        return s;

    if (!db->in_tx) {
        if ((s = cdb_tx_begin(db, CDB_DURABILITY_DEFAULT)) != CDB_OK)
            return s;
        tx_opened = 1;
    }

    memset(aggs, 0, sizeof aggs);
    cur_from = from_ts;

    while (cur_from < to_ts) {
        size_t nrows = 0, i;
        int64_t next_ts = to_ts;

        s = cdb_ts_range(db, spec->src_store, spec->src_series, cur_from, to_ts, row_buf,
                         sizeof row_buf, rows, 32, &nrows, &next_ts);
        if (s != CDB_OK)
            goto fail;
        if (nrows == 0)
            break;

        for (i = 0; i < nrows; i++) {
            int64_t pt_ts = rows[i].ts;
            int64_t pt_bucket = window_of(pt_ts, spec->bucket_step);
            cdb_value obj;
            unsigned sf;

            if (in_bucket && pt_bucket != cur_bucket) {
                if ((s = flush_downsample_bucket(db, spec, &dst_def, &src_def, cur_bucket, aggs))
                    != CDB_OK)
                    goto fail;
                generated++;
                memset(aggs, 0, sizeof aggs);
                in_bucket = 0;
            }

            if (!in_bucket) {
                cur_bucket = pt_bucket;
                in_bucket = 1;
            }

            if ((s = cdb_value_read(row_buf + rows[i].off, rows[i].len, db->pager.order, &obj))
                != CDB_OK)
                goto fail;

            for (sf = 0; sf < src_def.nfields; sf++) {
                cdb_value v;
                int found = 0;
                if (cdb_value_object_get(&obj, db->pager.order, src_def.fields[sf].id, &v, &found)
                        == CDB_OK
                    && found) {
                    int64_t ival = 0;
                    double fval = 0.0;
                    /* Exact DECIMAL numeric aggregation, and fail closed on a
                     * type that cannot be numerically aggregated rather than
                     * emitting a silent 0 (spec 10.4, #40). COUNT/FIRST/LAST
                     * accept any type and skip this. */
                    if (agg_is_numeric(spec->field_aggs[sf])) {
                        if (v.type == CDB_TYPE_DECIMAL) {
                            if ((s = cdb_decimal_agg_add(&aggs[sf].dec, v.as.decimal.scale,
                                                         v.as.decimal.unscaled,
                                                         v.as.decimal.unscaled_len))
                                != CDB_OK)
                                goto fail;
                        } else if (v.type != CDB_TYPE_INT && v.type != CDB_TYPE_F64
                                   && v.type != CDB_TYPE_F32) {
                            s = CDB_E_UNSUPPORTED;
                            goto fail;
                        }
                    }
                    if (v.type == CDB_TYPE_INT) {
                        ival = v.as.i64;
                        fval = (double)ival;
                    } else if (v.type == CDB_TYPE_F64) {
                        fval = v.as.f64;
                        ival = (int64_t)fval;
                    } else if (v.type == CDB_TYPE_F32) {
                        fval = (double)v.as.f32;
                        ival = (int64_t)fval;
                    }
                    if (aggs[sf].count == 0) {
                        aggs[sf].min_i64 = ival;
                        aggs[sf].max_i64 = ival;
                        aggs[sf].sum_i64 = ival;
                        aggs[sf].min_f64 = fval;
                        aggs[sf].max_f64 = fval;
                        aggs[sf].sum_f64 = fval;
                        aggs[sf].first_val = v;
                        if (v.payload_len > 0 && v.payload != NULL) {
                            /* Keep the FIRST value in full: fail closed if it
                             * exceeds the bounded capture, never truncate it
                             * (FR2). */
                            if (v.payload_len > sizeof aggs[sf].first_payload) {
                                s = CDB_E_OVERFLOW;
                                goto fail;
                            }
                            memcpy(aggs[sf].first_payload, v.payload, v.payload_len);
                            aggs[sf].first_val.payload = aggs[sf].first_payload;
                        }
                        aggs[sf].have_first = 1;
                    } else {
                        if (ival < aggs[sf].min_i64)
                            aggs[sf].min_i64 = ival;
                        if (ival > aggs[sf].max_i64)
                            aggs[sf].max_i64 = ival;
                        aggs[sf].sum_i64 += ival;
                        if (fval < aggs[sf].min_f64)
                            aggs[sf].min_f64 = fval;
                        if (fval > aggs[sf].max_f64)
                            aggs[sf].max_f64 = fval;
                        aggs[sf].sum_f64 += fval;
                    }
                    aggs[sf].last_val = v;
                    if (v.payload_len > 0 && v.payload != NULL) {
                        /* Keep the LAST value in full: fail closed if it
                         * exceeds the bounded capture, never truncate it
                         * (FR2). */
                        if (v.payload_len > sizeof aggs[sf].last_payload) {
                            s = CDB_E_OVERFLOW;
                            goto fail;
                        }
                        memcpy(aggs[sf].last_payload, v.payload, v.payload_len);
                        aggs[sf].last_val.payload = aggs[sf].last_payload;
                    }
                    aggs[sf].have_last = 1;
                    aggs[sf].count++;
                }
            }
        }

        if (next_ts == to_ts || next_ts <= cur_from)
            break;
        cur_from = next_ts;
    }

    if (in_bucket) {
        if ((s = flush_downsample_bucket(db, spec, &dst_def, &src_def, cur_bucket, aggs)) != CDB_OK)
            goto fail;
        generated++;
    }

    if (tx_opened) {
        if ((s = cdb_tx_commit(db)) != CDB_OK) {
            cdb_tx_abort(db);
            return s;
        }
    }

    *points_generated = generated;
    return CDB_OK;

fail:
    if (tx_opened)
        cdb_tx_abort(db);
    return s;
}
