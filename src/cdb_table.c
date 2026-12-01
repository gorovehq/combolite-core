/* Relational tables, row-oriented (cdb_table.h; spec 9, 14.10.1).
 *
 * Every call that reaches the document engine sets db->via_table for the
 * duration, so the engine accepts the table as a pool (cdb_doc.c doc_pool). */
#include <string.h>

#include "combolite/cdb_value.h"
#include "cdb_doc.h"
#include "cdb_endian.h"
#include "cdb_key.h"
#include "cdb_rowgroup.h"
#include "cdb_varint.h"
#include "cdb_table.h"

/* Store settings object (field 16; spec 14.10.1): 1 keep, 2 layout (0 =
 * row, 1 = column), 3 indexes, 4 next index number; column-oriented only
 * (spec 14.10.2): 5 groups index root, 6 pending index root, 7 rows per
 * group, 8 value bytes per column per group. An index: 1 number, 2 field
 * IDs, 3 unique, 4 root. */
#define SET_KEEP 1u
#define SET_LAYOUT 2u
#define SET_INDEXES 3u
#define SET_NEXT_INDEX 4u
#define SET_GROUPS 5u
#define SET_PENDING 6u
#define SET_GROUP_ROWS 7u
#define SET_CHUNK_CAP 8u
#define IX_NUMBER 1u
#define IX_FIELDS 2u
#define IX_UNIQUE 3u
#define IX_ROOT 4u

/* Table schema (a schema version, spec 9.8): 1 columns, 2 primary-key field
 * IDs. A column: 1 field ID, 2 type, 3 not-null, 4 default, 5 added. */
#define SCH_COLUMNS 1u
#define SCH_PK 2u
#define COL_ID 1u
#define COL_TYPE 2u
#define COL_NOT_NULL 3u
#define COL_DEFAULT 4u
#define COL_ADDED 5u

/* Buffers in cfg.table_buffers, each a document buffer: the row being
 * written, the current row of an update, another row (unique checks,
 * scans), and the row before an apply. */
enum { T_ROW = 0, T_CUR = 1, T_OTHER = 2, T_BEFORE = 3, T_COUNT = 4 };

typedef struct cdb_table_store table;
typedef struct cdb_table_col col;
typedef struct cdb_table_idx idx;

static cdb_status rowgroups(cdb_db *db, uint64_t store, cdb_rg *g);
static cdb_status fold_pending(cdb_db *db, table *t);
static cdb_status col_next_live(cdb_db *db, table *t, uint64_t after, uint64_t *out_entry,
                                int *done);

size_t cdb_table_buffers_size(size_t page_size, size_t doc_max)
{
    return (size_t)T_COUNT * cdb_doc_buffer_size(page_size, doc_max);
}

static size_t tbuf_size(const cdb_db *db)
{
    return cdb_doc_buffer_size(db->pager.page_size, db->cfg.doc_max);
}

static uint8_t *tbuf(cdb_db *db, unsigned i)
{
    return db->cfg.table_buffers + (size_t)i * tbuf_size(db);
}

/* -------------------------------------------------------- types */

static int type_ok(int type)
{
    return type > (int)CDB_TYPE_NULL && type < (int)CDB_TYPE_UNKNOWN;
}

/* Index keys exist for these (cdb_key.h). DECIMAL gained an order-preserving,
 * scale-normalised key in ADR-0009 slice S1 (cdb_key_decimal). ARRAY and
 * OBJECT gained order-preserving, canonical, escaped composite keys in slice S2
 * (cdb_key_array / cdb_key_object), so both are now indexable. VECTOR gained a
 * canonical-bytes EQUALITY key in slice S3 (cdb_key_vector): it supports exact
 * match / uniqueness / dedup only -- a vector has no meaningful total order, so
 * its key is NOT a range or similarity key (use the vector/ANN index for
 * nearest-neighbour). COLLATED STRING gained an order-preserving key over its
 * application sort key in slice S4 (cdb_key_collated), so it too is indexable
 * (locale order from the active key, not the display). BLOB_REF (an opaque
 * large-value reference) and any unknown tag remain the only non-indexable
 * types: the default:0 branch is
 * reached only by them. Attempting to index a non-indexable column returns
 * CDB_E_INVALID_ARG (add_index), not silent wrong ordering. */
static int indexable(int type)
{
    switch (type) {
    case CDB_TYPE_BOOL:
    case CDB_TYPE_INT:
    case CDB_TYPE_F64:
    case CDB_TYPE_F32:
    case CDB_TYPE_DECIMAL:
    case CDB_TYPE_TIMESTAMP:
    case CDB_TYPE_REF:
    case CDB_TYPE_STRING:
    case CDB_TYPE_BINARY:
    case CDB_TYPE_ARRAY:
    case CDB_TYPE_OBJECT:
    case CDB_TYPE_VECTOR:
    case CDB_TYPE_COLLATED_STRING: return 1;
    default: return 0;
    }
}

/* -------------------------------------------------------- slots */

static cdb_status save_table(cdb_db *db, void *slot)
{
    table *t = (table *)slot;
    if (t->layout == CDB_TABLE_LAYOUT_COLUMN && db->cfg.col_work != NULL)
        return fold_pending(db, t);
    return CDB_OK;
}

const cdb_slot_ops cdb_table_slot_ops = {NULL, save_table};

/* Forgets a table's open state, and its pool's, after a catalog change, so
 * both reload. Catalog changes reconcile first, so nothing unsaved is lost. */
static void forget(cdb_db *db, uint64_t store)
{
    cdb_slot *s;
    if ((s = (cdb_slot *)cdb_slots_find(&db->table_slots, store)) != NULL)
        s->in_use = 0;
    if ((s = (cdb_slot *)cdb_slots_find(&db->pool_slots, store)) != NULL)
        s->in_use = 0;
}

/* -------------------------------------------------------- decoding */

static cdb_status get_field(const cdb_value *obj, cdb_byte_order o, uint64_t id, cdb_value *v,
                            int *found)
{
    return cdb_value_object_get(obj, o, id, v, found);
}

static cdb_status get_uint(const cdb_value *obj, cdb_byte_order o, uint64_t id, uint64_t max,
                           uint64_t *out)
{
    cdb_value v;
    int found;
    cdb_status s = get_field(obj, o, id, &v, &found);
    if (s != CDB_OK)
        return s;
    if (!found) {
        *out = 0;
        return CDB_OK;
    }
    if (v.type != CDB_TYPE_INT || v.as.i64 < 0 || (uint64_t)v.as.i64 > max)
        return CDB_E_CORRUPT;
    *out = (uint64_t)v.as.i64;
    return CDB_OK;
}

static cdb_status get_bool(const cdb_value *obj, cdb_byte_order o, uint64_t id, int *out)
{
    cdb_value v;
    int found;
    cdb_status s = get_field(obj, o, id, &v, &found);
    *out = 0;
    if (s != CDB_OK || !found)
        return s;
    if (v.type != CDB_TYPE_BOOL)
        return CDB_E_CORRUPT;
    *out = v.as.boolean;
    return CDB_OK;
}

/* Reads an array of up to max field IDs. */
static cdb_status get_ids(const cdb_value *obj, cdb_byte_order o, uint64_t id, uint64_t *ids,
                          unsigned max, unsigned *n)
{
    cdb_value a, item;
    cdb_value_iter it;
    int found, done;
    cdb_status s = get_field(obj, o, id, &a, &found);
    *n = 0;
    if (s != CDB_OK || !found)
        return s;
    if (a.type != CDB_TYPE_ARRAY || cdb_value_array_iter(&a, o, &it) != CDB_OK)
        return CDB_E_CORRUPT;
    for (;;) {
        if (cdb_value_array_next(&it, &item, &done) != CDB_OK)
            return CDB_E_CORRUPT;
        if (done)
            return CDB_OK;
        if (*n == max || item.type != CDB_TYPE_INT || item.as.i64 <= 0)
            return CDB_E_CORRUPT;
        ids[(*n)++] = (uint64_t)item.as.i64;
    }
}

cdb_status cdb_table_keep_setting(const uint8_t *settings, size_t len, cdb_byte_order o,
                                  uint32_t *keep)
{
    cdb_value obj;
    uint64_t k;
    cdb_status s;
    *keep = 0;
    if (len == 0)
        return CDB_OK;
    if (cdb_value_read(settings, len, o, &obj) != CDB_OK || obj.type != CDB_TYPE_OBJECT)
        return CDB_E_CORRUPT;
    if ((s = get_uint(&obj, o, SET_KEEP, UINT32_MAX, &k)) != CDB_OK)
        return s;
    *keep = (uint32_t)k;
    return CDB_OK;
}

/* Parses the settings into t: keep and the indexes, which it opens. */
static cdb_status parse_settings(cdb_db *db, table *t, const uint8_t *settings, size_t len)
{
    cdb_byte_order o = db->pager.order;
    cdb_value obj, a, item;
    cdb_value_iter it;
    uint64_t v;
    int found, done;
    cdb_status s;
    t->keep = 0;
    t->nidx = 0;
    t->next_index = 1;
    t->layout = 0;
    if (len == 0)
        return CDB_OK;
    if (cdb_value_read(settings, len, o, &obj) != CDB_OK || obj.type != CDB_TYPE_OBJECT)
        return CDB_E_CORRUPT;
    if ((s = get_uint(&obj, o, SET_KEEP, UINT32_MAX, &v)) != CDB_OK)
        return s;
    t->keep = (uint32_t)v;
    if ((s = get_uint(&obj, o, SET_NEXT_INDEX, UINT32_MAX, &v)) != CDB_OK)
        return s;
    t->next_index = v ? (uint32_t)v : 1u;
    if ((s = get_uint(&obj, o, SET_LAYOUT, CDB_TABLE_LAYOUT_COLUMN, &v)) != CDB_OK)
        return s;
    t->layout = (uint8_t)v;
    if (t->layout == CDB_TABLE_LAYOUT_COLUMN) {
        uint64_t groups, pending, rows, cap;
        if ((s = get_uint(&obj, o, SET_GROUPS, UINT64_MAX, &groups)) != CDB_OK
            || (s = get_uint(&obj, o, SET_PENDING, UINT64_MAX, &pending)) != CDB_OK
            || (s = get_uint(&obj, o, SET_GROUP_ROWS, CDB_RG_ROWS_MAX, &rows)) != CDB_OK
            || (s = get_uint(&obj, o, SET_CHUNK_CAP, UINT32_MAX, &cap)) != CDB_OK)
            return s;
        if ((groups == 0) != (pending == 0) || rows == 0 || cap == 0)
            return CDB_E_CORRUPT;
        t->group_rows = (uint32_t)rows;
        t->chunk_cap = (uint32_t)cap;
        memset(&t->groups, 0, sizeof t->groups);
        memset(&t->pending, 0, sizeof t->pending);
        /* Roots of 0: creation stopped before the indexes were made; the
         * table has no columns either (cdb_table_create). */
        if (groups != 0
            && ((s = cdb_index_open(&t->groups, &db->pager, groups, &db->cfg.catalog_work))
                    != CDB_OK
                || (s = cdb_index_open(&t->pending, &db->pager, pending, &db->cfg.catalog_work))
                       != CDB_OK))
            return s;
    }
    if ((s = get_field(&obj, o, SET_INDEXES, &a, &found)) != CDB_OK || !found)
        return s;
    if (a.type != CDB_TYPE_ARRAY || cdb_value_array_iter(&a, o, &it) != CDB_OK)
        return CDB_E_CORRUPT;
    for (;;) {
        idx *x;
        uint64_t root;
        if (cdb_value_array_next(&it, &item, &done) != CDB_OK)
            return CDB_E_CORRUPT;
        if (done)
            return CDB_OK;
        if (t->nidx == CDB_TABLE_MAX_INDEXES || item.type != CDB_TYPE_OBJECT)
            return CDB_E_CORRUPT;
        x = &t->idx[t->nidx];
        if ((s = get_uint(&item, o, IX_NUMBER, UINT32_MAX, &v)) != CDB_OK
            || (s = get_ids(&item, o, IX_FIELDS, x->fields, CDB_TABLE_MAX_KEY_COLUMNS, &x->n))
                   != CDB_OK
            || (s = get_uint(&item, o, IX_ROOT, UINT64_MAX, &root)) != CDB_OK)
            return s;
        {
            int u;
            if ((s = get_bool(&item, o, IX_UNIQUE, &u)) != CDB_OK)
                return s;
            x->unique = (uint8_t)u;
        }
        x->number = (uint32_t)v;
        if (x->n == 0 || root == 0)
            return CDB_E_CORRUPT;
        if ((s = cdb_index_open(&x->ix, &db->pager, root, &db->cfg.catalog_work)) != CDB_OK)
            return s;
        t->nidx++;
    }
}

/* Parses a schema version into t's columns. */
static cdb_status parse_schema(cdb_db *db, table *t, const uint8_t *sch, size_t len)
{
    cdb_byte_order o = db->pager.order;
    cdb_value obj, a, item, d;
    cdb_value_iter it;
    size_t used = 0;
    int found, done;
    cdb_status s;
    t->ncols = 0;
    if (cdb_value_read(sch, len, o, &obj) != CDB_OK || obj.type != CDB_TYPE_OBJECT)
        return CDB_E_CORRUPT;
    if ((s = get_ids(&obj, o, SCH_PK, t->pk, CDB_TABLE_MAX_KEY_COLUMNS, &t->npk)) != CDB_OK)
        return s;
    if ((s = get_field(&obj, o, SCH_COLUMNS, &a, &found)) != CDB_OK)
        return s;
    if (!found || a.type != CDB_TYPE_ARRAY || cdb_value_array_iter(&a, o, &it) != CDB_OK)
        return CDB_E_CORRUPT;
    for (;;) {
        col *c;
        uint64_t v;
        int nn;
        if (cdb_value_array_next(&it, &item, &done) != CDB_OK)
            return CDB_E_CORRUPT;
        if (done)
            return CDB_OK;
        if (t->ncols == CDB_TABLE_MAX_COLUMNS || item.type != CDB_TYPE_OBJECT)
            return CDB_E_CORRUPT;
        c = &t->cols[t->ncols];
        memset(c, 0, sizeof *c);
        if ((s = get_uint(&item, o, COL_ID, UINT64_MAX, &c->id)) != CDB_OK
            || (s = get_uint(&item, o, COL_TYPE, (uint64_t)CDB_TYPE_UNKNOWN, &v)) != CDB_OK)
            return s;
        c->type = (uint8_t)v;
        if ((s = get_bool(&item, o, COL_NOT_NULL, &nn)) != CDB_OK
            || (s = get_uint(&item, o, COL_ADDED, UINT32_MAX, &v)) != CDB_OK)
            return s;
        c->not_null = (uint8_t)nn;
        c->added = (uint32_t)v;
        if (c->id == 0 || !type_ok(c->type) || (t->ncols > 0 && c->id <= t->cols[t->ncols - 1u].id))
            return CDB_E_CORRUPT;
        if ((s = get_field(&item, o, COL_DEFAULT, &d, &found)) != CDB_OK)
            return s;
        if (found) {
            if (d.type != c->type || used + d.encoded_len > CDB_TABLE_DEFAULTS_MAX)
                return CDB_E_CORRUPT;
            memcpy(t->defaults + used, d.start, d.encoded_len);
            c->def_off = (uint16_t)used;
            c->def_len = (uint16_t)d.encoded_len;
            used += d.encoded_len;
        }
        t->ncols++;
    }
}

/* Finds the open table, loading it from the catalog into a slot.
 * CDB_E_INVALID_ARG: not a table; CDB_E_NOT_FOUND: unknown or dropped. */
static cdb_status table_get(cdb_db *db, uint64_t store, table **out)
{
    table *t = (table *)cdb_slots_find(&db->table_slots, store);
    cdb_store_info info;
    void *v;
    cdb_status s;
    if (t != NULL) {
        cdb_slots_touch(db, &db->table_slots, t);
        *out = t;
        return CDB_OK;
    }
    if (!db->has_catalog || db->cfg.table_buffers == NULL || db->cfg.doc_buffers == NULL)
        return CDB_E_UNSUPPORTED;
    if ((s = cdb_catalog_get_store(&db->catalog, store, &info)) != CDB_OK)
        return s;
    if (info.model != CDB_MODEL_RELATIONAL)
        return CDB_E_INVALID_ARG;
    if (info.flags & CDB_STORE_DROPPED)
        return CDB_E_NOT_FOUND;
    if ((s = cdb_slots_claim(db, &db->table_slots, &v)) != CDB_OK)
        return s;
    t = (table *)v;
    t->slot.store_id = store;
    if ((s = parse_settings(db, t, info.vector, info.vector_len)) != CDB_OK)
        return s;
    t->version = info.schema_version;
    if (t->version != 0) {
        size_t len;
        if ((s = cdb_catalog_get_schema(&db->catalog, store, t->version, tbuf(db, T_OTHER),
                                        tbuf_size(db), &len))
                != CDB_OK
            || (s = parse_schema(db, t, tbuf(db, T_OTHER), len)) != CDB_OK)
            return s == CDB_E_NOT_FOUND ? CDB_E_CORRUPT : s;
    }
    t->slot.in_use = 1;
    cdb_slots_touch(db, &db->table_slots, t);
    *out = t;
    return CDB_OK;
}

static const col *col_of(const table *t, uint64_t id)
{
    unsigned i;
    for (i = 0; i < t->ncols; i++)
        if (t->cols[i].id == id)
            return &t->cols[i];
    return NULL;
}

/* -------------------------------------------------------- rows */

/* A column's value in a stored row read through the current columns
 * (cdb_table.h): *found 0 means null. The value keeps its stored type
 * (convert() widens it). */
static cdb_status row_value(cdb_db *db, const table *t, const cdb_value *row, uint32_t version,
                            const col *c, cdb_value *v, int *found)
{
    cdb_byte_order o = db->pager.order;
    cdb_status s = cdb_value_object_get(row, o, c->id, v, found);
    if (s != CDB_OK)
        return s;
    if (*found && v->type == CDB_TYPE_NULL)
        *found = 0;
    if (!*found && version < c->added && c->def_len) {
        *found = 1;
        return cdb_value_read(t->defaults + c->def_off, c->def_len, o, v);
    }
    return CDB_OK;
}

/* Writes value v as column c's type: int to decimal and f32 to f64 are
 * widened (spec 9.8); anything else is copied. */
static cdb_status write_as(cdb_value_writer *w, const col *c, const cdb_value *v)
{
    if (c->type == CDB_TYPE_DECIMAL && v->type == CDB_TYPE_INT)
        return cdb_value_write_decimal_i64(w, 0, v->as.i64);
    if (c->type == CDB_TYPE_F64 && v->type == CDB_TYPE_F32)
        return cdb_value_write_f64(w, (double)v->as.f32);
    return cdb_value_write_encoded(w, v->start, v->encoded_len);
}

/* Projects a stored row (written under schema `version`) through the
 * current columns into out. */
static cdb_status project(cdb_db *db, const table *t, const uint8_t *raw, size_t rlen,
                          uint32_t version, uint8_t *out, size_t cap, size_t *len)
{
    cdb_byte_order o = db->pager.order;
    cdb_value row;
    cdb_value_writer w;
    unsigned i;
    cdb_status s;
    if (cdb_value_read(raw, rlen, o, &row) != CDB_OK || row.type != CDB_TYPE_OBJECT)
        return CDB_E_CORRUPT;
    cdb_value_writer_init(&w, out, cap, o, CDB_DECIMAL_COMPACT);
    cdb_value_begin_object(&w);
    for (i = 0; i < t->ncols; i++) {
        cdb_value v;
        int found;
        if ((s = row_value(db, t, &row, version, &t->cols[i], &v, &found)) != CDB_OK)
            return s;
        if (!found)
            continue;
        cdb_value_field(&w, t->cols[i].id);
        write_as(&w, &t->cols[i], &v);
    }
    cdb_value_end_object(&w);
    if (w.error != CDB_OK)
        return w.error;
    *len = cdb_value_writer_len(&w);
    return CDB_OK;
}

/* Builds the row a change will store, in T_ROW, under the current schema:
 * every input field must be a current column with a value of its type (or
 * null); a column the input leaves out takes base's value (update), else
 * its default (insert), else null; a not-null column left null is
 * CDB_E_SCHEMA. base is a projected row or NULL. */
static cdb_status normalize(cdb_db *db, const table *t, const uint8_t *in, size_t in_len,
                            const uint8_t *base, size_t base_len, int defaults, size_t *len)
{
    cdb_byte_order o = db->pager.order;
    cdb_value obj, bobj, fv;
    cdb_value_iter it;
    cdb_value_writer w;
    uint64_t fid;
    unsigned i;
    int done;
    cdb_status s;
    if (in == NULL || cdb_value_validate(in, in_len, o, CDB_DECIMAL_COMPACT, 0) != CDB_OK
        || cdb_value_read(in, in_len, o, &obj) != CDB_OK || obj.type != CDB_TYPE_OBJECT)
        return CDB_E_INVALID_ARG;
    if (base != NULL && cdb_value_read(base, base_len, o, &bobj) != CDB_OK)
        return CDB_E_CORRUPT;
    /* Every input field is a column, of the column's type or null. */
    if (cdb_value_object_iter(&obj, o, &it) != CDB_OK)
        return CDB_E_INVALID_ARG;
    for (;;) {
        const col *c;
        if (cdb_value_object_next(&it, &fid, &fv, &done) != CDB_OK)
            return CDB_E_INVALID_ARG;
        if (done)
            break;
        if ((c = col_of(t, fid)) == NULL || (fv.type != CDB_TYPE_NULL && fv.type != c->type))
            return CDB_E_SCHEMA;
    }
    cdb_value_writer_init(&w, tbuf(db, T_ROW), tbuf_size(db), o, CDB_DECIMAL_COMPACT);
    cdb_value_begin_object(&w);
    for (i = 0; i < t->ncols; i++) {
        const col *c = &t->cols[i];
        cdb_value v;
        int found;
        if ((s = cdb_value_object_get(&obj, o, c->id, &v, &found)) != CDB_OK)
            return s;
        if (!found && base != NULL
            && (s = cdb_value_object_get(&bobj, o, c->id, &v, &found)) != CDB_OK)
            return s;
        if (!found && defaults && c->def_len) {
            if ((s = cdb_value_read(t->defaults + c->def_off, c->def_len, o, &v)) != CDB_OK)
                return s;
            found = 1;
        }
        if (found && v.type == CDB_TYPE_NULL)
            found = 0;
        if (!found) {
            if (c->not_null)
                return CDB_E_SCHEMA;
            continue;
        }
        cdb_value_field(&w, c->id);
        cdb_value_write_encoded(&w, v.start, v.encoded_len);
    }
    cdb_value_end_object(&w);
    if (w.error == CDB_E_BUFFER_TOO_SMALL)
        return CDB_E_OVERFLOW;
    if (w.error != CDB_OK)
        return w.error;
    *len = cdb_value_writer_len(&w);
    return CDB_OK;
}

/* -------------------------------------------------------- keys */

/* `order` is the file byte order, needed to iterate ARRAY/OBJECT values when
 * building a composite key (ADR-0009 slice S2). */
static cdb_status key_part(cdb_key_builder *kb, const cdb_value *v, int found, cdb_byte_order order)
{
    if (!found)
        return cdb_key_null(kb);
    switch (v->type) {
    case CDB_TYPE_BOOL: return cdb_key_bool(kb, v->as.boolean);
    case CDB_TYPE_INT: return cdb_key_int(kb, v->as.i64);
    case CDB_TYPE_F64: return cdb_key_f64(kb, v->as.f64);
    case CDB_TYPE_F32: return cdb_key_f64(kb, (double)v->as.f32);
    case CDB_TYPE_DECIMAL:
        return cdb_key_decimal(kb, v->as.decimal.scale, v->as.decimal.unscaled,
                               v->as.decimal.unscaled_len);
    case CDB_TYPE_TIMESTAMP: return cdb_key_timestamp(kb, v->as.ts.ticks);
    case CDB_TYPE_REF: return cdb_key_ref(kb, v->as.ref.store_id, v->as.ref.entry_id);
    case CDB_TYPE_STRING: return cdb_key_string(kb, (const char *)v->payload, v->payload_len);
    case CDB_TYPE_BINARY: return cdb_key_binary(kb, v->payload, v->payload_len);
    case CDB_TYPE_ARRAY: return cdb_key_array(kb, v, order);
    case CDB_TYPE_OBJECT: return cdb_key_object(kb, v, order);
    case CDB_TYPE_VECTOR: return cdb_key_vector(kb, v);
    case CDB_TYPE_COLLATED_STRING:
        /* Key the application SORT KEY (the active key), never the display, so
         * the index orders by the application's collation (ADR-0009 slice S4). */
        return cdb_key_collated(kb, v->as.collated.sortkey, v->as.collated.sortkey_len);
    default: return CDB_E_CORRUPT;
    }
}

/* Index x's key for a row (raw, under `version`). The entry is appended
 * for a non-unique index or when a column is null; *null says which. */
static cdb_status row_key(cdb_db *db, const table *t, const idx *x, const uint8_t *raw, size_t rlen,
                          uint32_t version, uint64_t entry, uint8_t *key, size_t *klen, int *null)
{
    cdb_value row;
    cdb_key_builder kb;
    unsigned i;
    cdb_status s;
    *null = 0;
    if (cdb_value_read(raw, rlen, db->pager.order, &row) != CDB_OK)
        return CDB_E_CORRUPT;
    cdb_key_init(&kb, key, CDB_TABLE_KEY_MAX + 8u);
    for (i = 0; i < x->n; i++) {
        const col *c = col_of(t, x->fields[i]);
        cdb_value v;
        int found = 0;
        memset(&v, 0, sizeof v);
        if (c != NULL && (s = row_value(db, t, &row, version, c, &v, &found)) != CDB_OK)
            return s;
        if (!found)
            *null = 1;
        if ((s = key_part(&kb, &v, found, db->pager.order)) != CDB_OK)
            return s == CDB_E_BUFFER_TOO_SMALL ? CDB_E_OVERFLOW : s;
    }
    if ((!x->unique || *null) && (s = cdb_key_u64(&kb, entry)) != CDB_OK)
        return s == CDB_E_BUFFER_TOO_SMALL ? CDB_E_OVERFLOW : s;
    *klen = kb.len;
    return *klen > x->ix.max_key ? CDB_E_OVERFLOW : CDB_OK;
}

/* A key from an encoded array of values for an index's leading columns
 * (find, scan bounds). */
static cdb_status array_key(cdb_db *db, const idx *x, const uint8_t *arr, size_t len, uint8_t *key,
                            size_t *klen)
{
    cdb_byte_order o = db->pager.order;
    cdb_value a, item;
    cdb_value_iter it;
    cdb_key_builder kb;
    unsigned n = 0;
    int done;
    cdb_status s;
    if (arr == NULL || cdb_value_read(arr, len, o, &a) != CDB_OK || a.type != CDB_TYPE_ARRAY
        || cdb_value_array_iter(&a, o, &it) != CDB_OK)
        return CDB_E_INVALID_ARG;
    cdb_key_init(&kb, key, CDB_TABLE_KEY_MAX);
    for (;;) {
        if (cdb_value_array_next(&it, &item, &done) != CDB_OK)
            return CDB_E_INVALID_ARG;
        if (done)
            break;
        if (n == x->n)
            return CDB_E_INVALID_ARG;
        if (item.type != CDB_TYPE_NULL && !indexable((int)item.type))
            return CDB_E_INVALID_ARG;
        if ((s = key_part(&kb, &item, item.type != CDB_TYPE_NULL, o)) != CDB_OK)
            return s == CDB_E_BUFFER_TOO_SMALL ? CDB_E_OVERFLOW : s;
        n++;
    }
    *klen = kb.len;
    return CDB_OK;
}

static const idx *index_of(const table *t, uint32_t number)
{
    unsigned i;
    for (i = 0; i < t->nidx; i++)
        if (t->idx[i].number == number)
            return &t->idx[i];
    return NULL;
}

/* -------------------------------------------------------- unique checks */

typedef struct uctx {
    cdb_db *db;
    const table *t;
    const idx *x;
    uint64_t self;
    const uint8_t *key;
    size_t klen;
    int clash;
} uctx;

/* Whether entry e, as the open transaction sees it, has key c->key. */
static cdb_status has_key(uctx *c, uint64_t e, size_t staged_off)
{
    uint8_t k[CDB_TABLE_KEY_MAX + 8u];
    size_t len, klen;
    uint32_t version;
    int live, null;
    cdb_status s;
    if (e == c->self)
        return CDB_OK;
    if ((s = cdb_doc_get_in_tx(c->db, c->t->slot.store_id, e, staged_off, tbuf(c->db, T_OTHER),
                               tbuf_size(c->db), &len, &live, &version))
            != CDB_OK
        || !live)
        return s;
    if ((s = row_key(c->db, c->t, c->x, tbuf(c->db, T_OTHER), len, version, e, k, &klen, &null))
        != CDB_OK)
        return s == CDB_E_OVERFLOW ? CDB_OK : s;
    if (!null && klen == c->klen && memcmp(k, c->key, klen) == 0)
        c->clash = 1;
    return CDB_OK;
}

static cdb_status tx_entry(void *ctx, uint64_t e, size_t staged_off)
{
    uctx *c = (uctx *)ctx;
    return c->clash ? CDB_OK : has_key(c, e, staged_off);
}

/* The row in T_ROW (for entry self) must not repeat a non-null key of a
 * unique index, as the open transaction sees the table; every key must also
 * fit its index. */
static cdb_status check_keys(cdb_db *db, const table *t, uint64_t self, size_t len)
{
    unsigned i;
    for (i = 0; i < t->nidx; i++) {
        const idx *x = &t->idx[i];
        uint8_t key[CDB_TABLE_KEY_MAX + 8u], v[8];
        size_t klen, vlen;
        int null, found;
        uctx c;
        cdb_status s = row_key(db, t, x, tbuf(db, T_ROW), len, t->version, self, key, &klen, &null);
        if (s != CDB_OK)
            return s;
        if (!x->unique || null)
            continue;
        memset(&c, 0, sizeof c);
        c.db = db;
        c.t = t;
        c.x = x;
        c.self = self;
        c.key = key;
        c.klen = klen;
        /* A committed row with the key, unless this transaction changed it. */
        if ((s = cdb_index_get((cdb_index *)&x->ix, key, klen, v, sizeof v, &vlen, &found))
            != CDB_OK)
            return s;
        if (found && vlen == 8) {
            uint64_t committed_entry = cdb_load_u64(v, CDB_ORDER_BIG);
            if (committed_entry != self) {
                uint64_t st_entry = 0;
                int st_live = 0, st_found = 0;
                if ((s = cdb_stage_idx_get(db, t->slot.store_id, (uint8_t)i, key, klen, &st_entry,
                                           &st_live, &st_found))
                    != CDB_OK)
                    return s;
                if (st_found) {
                    if (st_live)
                        return CDB_E_EXISTS;
                } else if (!db->stage_idx_overflow) {
                    return CDB_E_EXISTS;
                } else {
                    if ((s = has_key(&c, committed_entry, CDB_STAGE_OFF_NONE)) != CDB_OK)
                        return s;
                    if (c.clash)
                        return CDB_E_EXISTS;
                }
            }
        }
        /* Rows this transaction inserted or changed. The row in T_ROW is
         * untouched: has_key reads into T_OTHER. */
        if (!c.clash) {
            uint64_t st_entry = 0;
            int st_live = 0, st_found = 0;
            if ((s = cdb_stage_idx_get(db, t->slot.store_id, (uint8_t)i, key, klen, &st_entry,
                                       &st_live, &st_found))
                != CDB_OK)
                return s;
            if (st_found) {
                if (st_live && st_entry != self)
                    return CDB_E_EXISTS;
            } else if (db->stage_idx_overflow) {
                if ((s = cdb_doc_tx_entries(db, t->slot.store_id, tx_entry, &c)) != CDB_OK)
                    return s;
                if (c.clash)
                    return CDB_E_EXISTS;
            }
        }
    }
    return CDB_OK;
}

/* Journals a write-set key record for every non-null unique index key of
 * the row in T_ROW (spec 5.9.4, 14.4.7 rule 3). */
static cdb_status write_keys(cdb_db *db, const table *t, uint64_t self, size_t len)
{
    unsigned i;
    for (i = 0; i < t->nidx; i++) {
        const idx *x = &t->idx[i];
        uint8_t key[CDB_TABLE_KEY_MAX + 8u];
        size_t klen;
        int null;
        cdb_status s;
        if (!x->unique)
            continue;
        if ((s = row_key(db, t, x, tbuf(db, T_ROW), len, t->version, self, key, &klen, &null))
            != CDB_OK)
            return s;
        if (null)
            continue;
        if ((s = cdb_tx_put_key(db, t->slot.store_id, x->number, key, klen)) != CDB_OK)
            return s;
    }
    return CDB_OK;
}

/* -------------------------------------------------------- row changes */

/* The common start of a row change: an open transaction and a table with
 * columns. */
static cdb_status tx_table(cdb_db *db, uint64_t store, table **t)
{
    cdb_status s;
    if (!db->in_tx || db->failed)
        return CDB_E_STATE;
    if ((s = table_get(db, store, t)) != CDB_OK)
        return s;
    return (*t)->version == 0 ? CDB_E_STATE : CDB_OK;
}

static cdb_status insert_row(cdb_db *db, uint64_t store, const void *row, size_t len,
                             uint64_t *entry)
{
    table *t;
    size_t n;
    cdb_status s;
    if ((s = tx_table(db, store, &t)) != CDB_OK)
        return s;
    if (t->layout == CDB_TABLE_LAYOUT_COLUMN && (len > t->chunk_cap || len > tbuf_size(db)))
        return CDB_E_OVERFLOW;
    /* A new row has no entry ID yet; 0 stands in (it matches no row, and
     * the ID's length in a key is fixed, so key sizes are checked right). */
    if ((s = normalize(db, t, (const uint8_t *)row, len, NULL, 0, 1, &n)) != CDB_OK
        || (s = check_keys(db, t, 0, n)) != CDB_OK)
        return s;
    if (t->layout == CDB_TABLE_LAYOUT_COLUMN && n > t->chunk_cap)
        return CDB_E_OVERFLOW;
    if ((s = cdb_doc_insert(db, store, NULL, 0, tbuf(db, T_ROW), n, entry)) != CDB_OK)
        return s;
    {
        unsigned i;
        for (i = 0; i < t->nidx; i++) {
            const idx *x = &t->idx[i];
            if (x->unique) {
                uint8_t k[CDB_TABLE_KEY_MAX + 8u];
                size_t klen;
                int null;
                if (row_key(db, t, x, tbuf(db, T_ROW), n, t->version, *entry, k, &klen, &null)
                        == CDB_OK
                    && !null)
                    cdb_stage_idx_put(db, store, (uint8_t)i, k, klen, *entry, 1);
            }
        }
    }
    return write_keys(db, t, *entry, n);
}

static cdb_status replace_row(cdb_db *db, uint64_t store, uint64_t entry, const void *row,
                              size_t len, int update)
{
    table *t;
    size_t n, cur = 0, old_raw = 0;
    uint32_t version = 0;
    int live = 1;
    cdb_status s;
    if ((s = tx_table(db, store, &t)) != CDB_OK)
        return s;
    if (t->layout == CDB_TABLE_LAYOUT_COLUMN && (len > t->chunk_cap || len > tbuf_size(db)))
        return CDB_E_OVERFLOW;
    if (update) {
        /* The row as this transaction sees it, through the current columns. */
        if ((s = cdb_doc_get_in_tx(db, store, entry, CDB_STAGE_OFF_NONE, tbuf(db, T_OTHER),
                                   tbuf_size(db), &old_raw, &live, &version))
            != CDB_OK)
            return s;
        if (!live)
            return CDB_E_NOT_FOUND;
        if ((s = project(db, t, tbuf(db, T_OTHER), old_raw, version, tbuf(db, T_CUR), tbuf_size(db),
                         &cur))
            != CDB_OK)
            return s;
    } else {
        (void)cdb_doc_get_in_tx(db, store, entry, CDB_STAGE_OFF_NONE, tbuf(db, T_OTHER),
                                tbuf_size(db), &old_raw, &live, &version);
    }
    if ((s = normalize(db, t, (const uint8_t *)row, len, update ? tbuf(db, T_CUR) : NULL, cur, 0,
                       &n))
            != CDB_OK
        || (s = check_keys(db, t, entry, n)) != CDB_OK)
        return s;
    if (t->layout == CDB_TABLE_LAYOUT_COLUMN && n > t->chunk_cap)
        return CDB_E_OVERFLOW;
    if ((s = cdb_doc_replace(db, store, entry, NULL, 0, tbuf(db, T_ROW), n)) != CDB_OK)
        return s;
    if (live) {
        unsigned i;
        for (i = 0; i < t->nidx; i++) {
            if (t->idx[i].unique) {
                uint8_t ok[CDB_TABLE_KEY_MAX + 8u];
                size_t oklen;
                int onull;
                if (row_key(db, t, &t->idx[i], tbuf(db, T_OTHER), old_raw, version, entry, ok,
                            &oklen, &onull)
                        == CDB_OK
                    && !onull)
                    cdb_stage_idx_put(db, store, (uint8_t)i, ok, oklen, entry, 0);
            }
        }
    }
    {
        unsigned i;
        for (i = 0; i < t->nidx; i++) {
            const idx *x = &t->idx[i];
            if (x->unique) {
                uint8_t nk[CDB_TABLE_KEY_MAX + 8u];
                size_t nklen;
                int nnull;
                if (row_key(db, t, x, tbuf(db, T_ROW), n, t->version, entry, nk, &nklen, &nnull)
                        == CDB_OK
                    && !nnull)
                    cdb_stage_idx_put(db, store, (uint8_t)i, nk, nklen, entry, 1);
            }
        }
    }
    return write_keys(db, t, entry, n);
}

static cdb_status table_insert_in(cdb_db *db, uint64_t store, const void *row, size_t len,
                                  uint64_t *entry);

cdb_status cdb_table_insert(cdb_db *db, uint64_t store, const void *row, size_t len,
                            uint64_t *entry)
{
    cdb_status r;
    cdb_db_lock(db);
    r = table_insert_in(db, store, row, len, entry);
    cdb_db_unlock(db);
    return r;
}

static cdb_status table_insert_in(cdb_db *db, uint64_t store, const void *row, size_t len,
                                  uint64_t *entry)
{
    cdb_status s;
    db->via_table = 1;
    s = insert_row(db, store, row, len, entry);
    db->via_table = 0;
    return s;
}

static cdb_status table_replace_in(cdb_db *db, uint64_t store, uint64_t entry, const void *row,
                                   size_t len);

cdb_status cdb_table_replace(cdb_db *db, uint64_t store, uint64_t entry, const void *row,
                             size_t len)
{
    cdb_status r;
    cdb_db_lock(db);
    r = table_replace_in(db, store, entry, row, len);
    cdb_db_unlock(db);
    return r;
}

static cdb_status table_replace_in(cdb_db *db, uint64_t store, uint64_t entry, const void *row,
                                   size_t len)
{
    cdb_status s;
    db->via_table = 1;
    s = replace_row(db, store, entry, row, len, 0);
    db->via_table = 0;
    return s;
}

static cdb_status table_update_in(cdb_db *db, uint64_t store, uint64_t entry, const void *changes,
                                  size_t len);

cdb_status cdb_table_update(cdb_db *db, uint64_t store, uint64_t entry, const void *changes,
                            size_t len)
{
    cdb_status r;
    cdb_db_lock(db);
    r = table_update_in(db, store, entry, changes, len);
    cdb_db_unlock(db);
    return r;
}

static cdb_status table_update_in(cdb_db *db, uint64_t store, uint64_t entry, const void *changes,
                                  size_t len)
{
    cdb_status s;
    db->via_table = 1;
    s = replace_row(db, store, entry, changes, len, 1);
    db->via_table = 0;
    return s;
}

static cdb_status table_delete_in(cdb_db *db, uint64_t store, uint64_t entry);

cdb_status cdb_table_delete(cdb_db *db, uint64_t store, uint64_t entry)
{
    cdb_status r;
    cdb_db_lock(db);
    r = table_delete_in(db, store, entry);
    cdb_db_unlock(db);
    return r;
}

static cdb_status table_delete_in(cdb_db *db, uint64_t store, uint64_t entry)
{
    table *t;
    cdb_status s;
    db->via_table = 1;
    s = tx_table(db, store, &t);
    if (s == CDB_OK) {
        size_t raw;
        int live = 0;
        uint32_t version = 0;
        /* #40 FR2: the unique-index tombstones below are staged before
         * cdb_doc_delete, which may refuse the delete (e.g. a REFUSE-rule
         * graph link still references the row). Capture the index-stage
         * watermark first so a refusal fully rolls the staging back: no
         * tombstone must survive a refused delete, or it would shadow the
         * still-live row's index entries. */
        size_t saved_used = db->stage_idx_used;
        int saved_overflow = db->stage_idx_overflow;
        if (cdb_doc_get_in_tx(db, store, entry, CDB_STAGE_OFF_NONE, tbuf(db, T_OTHER),
                              tbuf_size(db), &raw, &live, &version)
                == CDB_OK
            && live) {
            unsigned i;
            for (i = 0; i < t->nidx; i++) {
                if (t->idx[i].unique) {
                    uint8_t k[CDB_TABLE_KEY_MAX + 8u];
                    size_t klen;
                    int null;
                    if (row_key(db, t, &t->idx[i], tbuf(db, T_OTHER), raw, version, entry, k, &klen,
                                &null)
                            == CDB_OK
                        && !null)
                        cdb_stage_idx_put(db, store, (uint8_t)i, k, klen, entry, 0);
                }
            }
        }
        s = cdb_doc_delete(db, store, entry);
        if (s != CDB_OK)
            cdb_stage_idx_rewind(db, saved_used, saved_overflow);
    }
    db->via_table = 0;
    return s;
}

/* -------------------------------------------------------- reads */

/* The committed row of entry, projected into out. */
/* Bytes the value writer stages per field while an object is open
 * (cdb_value.h) */
#define WRITER_FIELD_SCRATCH 16u

/* project for a caller's buffer: when the row does not fit, it is projected
 * once more into T_CUR (free outside an update) to learn its length, and
 * CDB_E_BUFFER_TOO_SMALL comes back with *len set to a buffer size that
 * will do (the row plus the writer's staging), so the call can be retried. */
static cdb_status project_out(cdb_db *db, const table *t, const uint8_t *raw, size_t rlen,
                              uint32_t version, uint8_t *out, size_t cap, size_t *len)
{
    cdb_status s = project(db, t, raw, rlen, version, out, cap, len);
    if (s == CDB_E_BUFFER_TOO_SMALL
        && (s = project(db, t, raw, rlen, version, tbuf(db, T_CUR), tbuf_size(db), len))
               == CDB_OK) {
        *len += (size_t)t->ncols * WRITER_FIELD_SCRATCH;
        s = CDB_E_BUFFER_TOO_SMALL;
    }
    return s;
}

static cdb_status read_row(cdb_db *db, table *t, uint64_t entry, void *out, size_t cap, size_t *len)
{
    cdb_doc_info info;
    size_t raw;
    cdb_status s = cdb_doc_get(db, t->slot.store_id, entry, 0, tbuf(db, T_OTHER), tbuf_size(db),
                               &raw, NULL, 0, NULL, &info);
    if (s != CDB_OK)
        return s;
    return project_out(db, t, tbuf(db, T_OTHER), raw, info.schema_version, (uint8_t *)out, cap,
                       len);
}

static cdb_status table_live_in_tx_in(cdb_db *db, uint64_t store, uint64_t entry, int *live);

cdb_status cdb_table_live_in_tx(cdb_db *db, uint64_t store, uint64_t entry, int *live)
{
    cdb_status r;
    cdb_db_lock(db);
    r = table_live_in_tx_in(db, store, entry, live);
    cdb_db_unlock(db);
    return r;
}

static cdb_status table_live_in_tx_in(cdb_db *db, uint64_t store, uint64_t entry, int *live)
{
    cdb_store_info info;
    cdb_status s;
    *live = 0;
    if (!db->has_catalog)
        return CDB_E_UNSUPPORTED;
    if ((s = cdb_catalog_get_store(&db->catalog, store, &info)) != CDB_OK)
        return s;
    if (info.model != CDB_MODEL_RELATIONAL)
        return CDB_E_INVALID_ARG;
    if (info.flags & CDB_STORE_DROPPED)
        return CDB_OK;
    return cdb_doc_live_in_tx(db, store, entry, live);
}

static cdb_status table_is_column_in(cdb_db *db, uint64_t store, int *is_col);

cdb_status cdb_table_is_column(cdb_db *db, uint64_t store, int *is_col)
{
    cdb_status r;
    cdb_db_lock(db);
    r = table_is_column_in(db, store, is_col);
    cdb_db_unlock(db);
    return r;
}

static cdb_status table_is_column_in(cdb_db *db, uint64_t store, int *is_col)
{
    table *t;
    cdb_status s;
    *is_col = 0;
    s = table_get(db, store, &t);
    if (s != CDB_OK)
        return s;
    *is_col = (t->layout == CDB_TABLE_LAYOUT_COLUMN);
    return CDB_OK;
}

cdb_status cdb_table_chunk_cap(cdb_db *db, uint64_t store, uint32_t *cap)
{
    table *t;
    cdb_status s;
    *cap = 0;
    s = table_get(db, store, &t);
    if (s != CDB_OK)
        return s;
    *cap = t->chunk_cap;
    return CDB_OK;
}

static cdb_status col_committed_row(cdb_db *db, table *t, uint64_t entry, void *body, size_t cap,
                                    size_t *len, int *live, uint32_t *schema)
{
    uint8_t k[8];
    cdb_key_builder kb;
    size_t vlen = 0;
    int found = 0;
    cdb_status s;

    *live = 0;
    *len = 0;
    *schema = t->version;

    /* 1. Check t->pending */
    cdb_key_init(&kb, k, sizeof k);
    if ((s = cdb_key_u64(&kb, entry)) != CDB_OK)
        return s;
    s = cdb_index_get(&t->pending, k, kb.len, body, cap, &vlen, &found);
    if (s != CDB_OK && s != CDB_E_BUFFER_TOO_SMALL)
        return s;
    if (found) {
        if (vlen == 0) {
            *live = 0;
            return CDB_OK;
        }
        if (s == CDB_E_BUFFER_TOO_SMALL) {
            *len = vlen;
            return CDB_E_BUFFER_TOO_SMALL;
        }
        *len = vlen;
        *live = 1;
        *schema = t->version;
        return CDB_OK;
    }

    /* 2. Check t->groups */
    if (t->groups.root != 0 && db->cfg.col_work != NULL) {
        cdb_rg g;
        if ((s = cdb_rg_init(&g, db, t->slot.store_id, &t->groups, t->group_rows, t->chunk_cap,
                             db->cfg.col_work, db->cfg.col_work_size))
            == CDB_OK) {
            if ((s = cdb_rg_get_row(&g, entry, body, cap, len, &found)) != CDB_OK)
                return s;
            if (found) {
                *live = 1;
                *schema = g.hdr->schema;
                return CDB_OK;
            }
        }
    }

    *live = 0;
    return CDB_OK;
}

cdb_status cdb_table_col_committed_row(cdb_db *db, uint64_t store, uint64_t entry, void *body,
                                       size_t cap, size_t *len, int *live, uint32_t *schema)
{
    table *t;
    cdb_status s;

    *live = 0;
    *len = 0;
    if ((s = table_get(db, store, &t)) != CDB_OK)
        return s;
    if (t->layout != CDB_TABLE_LAYOUT_COLUMN)
        return CDB_E_INVALID_ARG;

    return col_committed_row(db, t, entry, body, cap, len, live, schema);
}

cdb_status cdb_table_col_apply(cdb_db *db, uint64_t store, const cdb_delta *d)
{
    table *t;
    uint8_t k[8];
    cdb_key_builder kb;
    size_t before_len = 0, after_len = 0;
    uint32_t before_schema = 0, after_schema;
    int before_live = 0, after_live = 0;
    const uint8_t *after_body = NULL;
    cdb_status s;

    db->via_table = 1;
    s = table_get(db, store, &t);
    if (s != CDB_OK) {
        db->via_table = 0;
        return s == CDB_E_NOT_FOUND || s == CDB_E_INVALID_ARG ? CDB_OK : s;
    }
    if (t->layout != CDB_TABLE_LAYOUT_COLUMN) {
        db->via_table = 0;
        return CDB_E_INVALID_ARG;
    }
    after_schema = t->version;

    /* 1. Retrieve the row before this change for secondary index maintenance */
    if (t->nidx > 0) {
        s = cdb_table_col_committed_row(db, store, d->entry_id, tbuf(db, T_BEFORE), tbuf_size(db),
                                        &before_len, &before_live, &before_schema);
        if (s != CDB_OK && s != CDB_E_NOT_FOUND) {
            db->via_table = 0;
            return s;
        }
    }

    /* 2. Apply change to t->pending */
    cdb_key_init(&kb, k, sizeof k);
    if ((s = cdb_key_u64(&kb, d->entry_id)) != CDB_OK) {
        db->via_table = 0;
        return s;
    }

    if (d->op == CDB_OP_INSERT || d->op == CDB_OP_REPLACE) {
        const uint8_t *summary;
        size_t slen;
        if ((s = cdb_doc_split_payload(d, &summary, &slen, &after_body, &after_len)) != CDB_OK) {
            db->via_table = 0;
            return s;
        }
        if ((s = cdb_index_put(&t->pending, k, kb.len, after_body, after_len)) != CDB_OK) {
            db->via_table = 0;
            return s;
        }
        after_live = 1;
    } else if (d->op == CDB_OP_DELETE) {
        if ((s = cdb_index_put(&t->pending, k, kb.len, NULL, 0)) != CDB_OK) {
            db->via_table = 0;
            return s;
        }
        after_live = 0;
    }

    /* 3. Update secondary indexes from before to after */
    if (t->nidx > 0) {
        unsigned i;
        for (i = 0; i < t->nidx; i++) {
            idx *x = &t->idx[i];
            uint8_t ok[CDB_TABLE_KEY_MAX + 8u], nk[CDB_TABLE_KEY_MAX + 8u], v[8];
            size_t oklen = 0, nklen = 0;
            int null, found;
            if (before_live
                && (s = row_key(db, t, x, tbuf(db, T_BEFORE), before_len, before_schema,
                                d->entry_id, ok, &oklen, &null))
                       != CDB_OK) {
                db->via_table = 0;
                return s;
            }
            if (after_live
                && (s = row_key(db, t, x, after_body, after_len, after_schema, d->entry_id, nk,
                                &nklen, &null))
                       != CDB_OK) {
                db->via_table = 0;
                return s;
            }
            if (before_live && after_live && oklen == nklen && memcmp(ok, nk, oklen) == 0)
                continue;
            if (before_live && (s = cdb_index_delete(&x->ix, ok, oklen, &found)) != CDB_OK) {
                db->via_table = 0;
                return s;
            }
            cdb_store_u64(v, d->entry_id, CDB_ORDER_BIG);
            if (after_live && (s = cdb_index_put(&x->ix, nk, nklen, v, sizeof v)) != CDB_OK) {
                db->via_table = 0;
                return s;
            }
        }
    }

    db->via_table = 0;
    return CDB_OK;
}

static cdb_status table_get_in(cdb_db *db, uint64_t store, uint64_t entry, void *out, size_t cap,
                               size_t *len);

cdb_status cdb_table_get(cdb_db *db, uint64_t store, uint64_t entry, void *out, size_t cap,
                         size_t *len)
{
    cdb_status r;
    cdb_db_lock(db);
    r = table_get_in(db, store, entry, out, cap, len);
    cdb_db_unlock(db);
    return r;
}

static cdb_status table_get_in(cdb_db *db, uint64_t store, uint64_t entry, void *out, size_t cap,
                               size_t *len)
{
    table *t;
    cdb_status s;
    db->via_table = 1;
    s = table_get(db, store, &t);
    if (s == CDB_OK) {
        if (t->layout == CDB_TABLE_LAYOUT_COLUMN) {
            size_t raw = 0;
            int live = 0;
            uint32_t ver = 0;
            s = cdb_table_col_committed_row(db, store, entry, tbuf(db, T_OTHER), tbuf_size(db),
                                            &raw, &live, &ver);
            if (s == CDB_OK) {
                if (!live)
                    s = CDB_E_NOT_FOUND;
                else
                    s = project_out(db, t, tbuf(db, T_OTHER), raw, ver, (uint8_t *)out, cap, len);
            }
        } else {
            s = read_row(db, t, entry, out, cap, len);
        }
    }
    db->via_table = 0;
    return s;
}

static cdb_status find_row(cdb_db *db, uint64_t store, const void *key, size_t key_len,
                           uint64_t *entry, int *found)
{
    uint8_t k[CDB_TABLE_KEY_MAX], v[8];
    size_t klen, vlen;
    const idx *x;
    table *t;
    cdb_status s;
    *found = 0;
    if ((s = table_get(db, store, &t)) != CDB_OK)
        return s;
    if (t->npk == 0 || (x = index_of(t, 0)) == NULL)
        return CDB_E_STATE; /* no primary key */
    if ((s = array_key(db, x, (const uint8_t *)key, key_len, k, &klen)) != CDB_OK)
        return s;
    if ((s = cdb_index_get((cdb_index *)&x->ix, k, klen, v, sizeof v, &vlen, found)) != CDB_OK
        || !*found)
        return s;
    if (vlen != 8)
        return CDB_E_CORRUPT;
    *entry = cdb_load_u64(v, CDB_ORDER_BIG);
    return CDB_OK;
}

static cdb_status table_find_in(cdb_db *db, uint64_t store, const void *key, size_t key_len,
                                uint64_t *entry, int *found);

cdb_status cdb_table_find(cdb_db *db, uint64_t store, const void *key, size_t key_len,
                          uint64_t *entry, int *found)
{
    cdb_status r;
    cdb_db_lock(db);
    r = table_find_in(db, store, key, key_len, entry, found);
    cdb_db_unlock(db);
    return r;
}

static cdb_status table_find_in(cdb_db *db, uint64_t store, const void *key, size_t key_len,
                                uint64_t *entry, int *found)
{
    cdb_status s;
    db->via_table = 1;
    s = find_row(db, store, key, key_len, entry, found);
    db->via_table = 0;
    return s;
}

static cdb_status scan(cdb_db *db, uint64_t store, uint32_t index, const void *from,
                       size_t from_len, const void *to, size_t to_len, cdb_table_cursor *cur,
                       uint64_t *entries, size_t max, size_t *n)
{
    uint8_t lo[CDB_TABLE_KEY_MAX], hi[CDB_TABLE_KEY_MAX], k[CDB_TABLE_KEY_MAX + 8u], v[8];
    size_t lolen = 0, hilen = 0, klen, vlen;
    cdb_index_cursor c;
    const idx *x;
    table *t;
    int done;
    cdb_status s;
    *n = 0;
    if ((s = table_get(db, store, &t)) != CDB_OK)
        return s;
    if (index == CDB_TABLE_NO_INDEX) {
        if (t->layout == CDB_TABLE_LAYOUT_COLUMN) {
            while (*n < max) {
                uint64_t e;
                if ((s = col_next_live(db, t, cur->started ? cur->entry : 0, &e, &done)) != CDB_OK
                    || done)
                    return s;
                cur->started = 1;
                cur->entry = e;
                entries[(*n)++] = e;
            }
            return CDB_OK;
        }
        /* Entry order: the committed live rows. */
        while (*n < max) {
            uint64_t e;
            if ((s = cdb_doc_next_live(db, store, cur->started ? cur->entry : 0, &e, &done))
                    != CDB_OK
                || done)
                return s;
            cur->started = 1;
            cur->entry = e;
            entries[(*n)++] = e;
        }
        return CDB_OK;
    }
    if ((x = index_of(t, index)) == NULL)
        return CDB_E_NOT_FOUND;
    if (from != NULL
        && (s = array_key(db, x, (const uint8_t *)from, from_len, lo, &lolen)) != CDB_OK)
        return s;
    if (to != NULL && (s = array_key(db, x, (const uint8_t *)to, to_len, hi, &hilen)) != CDB_OK)
        return s;
    /* Resume after the last key returned, or start at the lower bound. */
    if (cur->started)
        s = cdb_index_seek(&c, (cdb_index *)&x->ix, tbuf(db, T_OTHER), cur->key, cur->len);
    else
        s = cdb_index_seek(&c, (cdb_index *)&x->ix, tbuf(db, T_OTHER), lo, lolen);
    if (s != CDB_OK)
        return s;
    while (*n < max) {
        if ((s = cdb_index_next(&c, k, sizeof k, &klen, v, sizeof v, &vlen, &done)) != CDB_OK
            || done)
            return s;
        if (cur->started && klen == cur->len && memcmp(k, cur->key, klen) == 0)
            continue; /* returned by the last call */
        /* Past the upper bound: compared on the columns `to` gives. */
        if (to != NULL && memcmp(k, hi, klen < hilen ? klen : hilen) > 0)
            return CDB_OK;
        if (vlen != 8)
            return CDB_E_CORRUPT;
        memcpy(cur->key, k, klen);
        cur->len = klen;
        cur->started = 1;
        entries[(*n)++] = cdb_load_u64(v, CDB_ORDER_BIG);
    }
    return CDB_OK;
}

static cdb_status table_scan_in(cdb_db *db, uint64_t store, uint32_t index, const void *from,
                                size_t from_len, const void *to, size_t to_len,
                                cdb_table_cursor *cur, uint64_t *entries, size_t max, size_t *n);

cdb_status cdb_table_scan(cdb_db *db, uint64_t store, uint32_t index, const void *from,
                          size_t from_len, const void *to, size_t to_len, cdb_table_cursor *cur,
                          uint64_t *entries, size_t max, size_t *n)
{
    cdb_status r;
    cdb_db_lock(db);
    r = table_scan_in(db, store, index, from, from_len, to, to_len, cur, entries, max, n);
    cdb_db_unlock(db);
    return r;
}

static cdb_status table_scan_in(cdb_db *db, uint64_t store, uint32_t index, const void *from,
                                size_t from_len, const void *to, size_t to_len,
                                cdb_table_cursor *cur, uint64_t *entries, size_t max, size_t *n)
{
    cdb_status s;
    db->via_table = 1;
    s = scan(db, store, index, from, from_len, to, to_len, cur, entries, max, n);
    db->via_table = 0;
    return s;
}

/* -------------------------------------------------------- apply hooks */

cdb_status cdb_table_apply_before(cdb_db *db, uint64_t store, uint64_t entry)
{
    cdb_doc_info info;
    table *t;
    cdb_status s;
    db->via_table = 1;
    s = table_get(db, store, &t);
    if (s == CDB_OK) {
        t->before_live = 0;
        if (t->nidx > 0) {
            s = cdb_doc_get(db, store, entry, 0, tbuf(db, T_BEFORE), tbuf_size(db), &t->before_len,
                            NULL, 0, NULL, &info);
            if (s == CDB_OK) {
                t->before_live = 1;
                t->before_schema = info.schema_version;
            } else if (s == CDB_E_NOT_FOUND) {
                s = CDB_OK;
            }
        }
    }
    db->via_table = 0;
    /* A table that cannot be read is skipped, as the apply never fails for
     * logical reasons; its indexes are rebuilt with it. */
    return s == CDB_E_NOT_FOUND || s == CDB_E_INVALID_ARG ? CDB_OK : s;
}

static cdb_status update_indexes(cdb_db *db, table *t, uint64_t entry)
{
    cdb_doc_info info;
    size_t len = 0;
    int live;
    unsigned i;
    cdb_status s = cdb_doc_get(db, t->slot.store_id, entry, 0, tbuf(db, T_OTHER), tbuf_size(db),
                               &len, NULL, 0, NULL, &info);
    if (s != CDB_OK && s != CDB_E_NOT_FOUND)
        return s;
    live = s == CDB_OK;
    for (i = 0; i < t->nidx; i++) {
        idx *x = &t->idx[i];
        uint8_t ok[CDB_TABLE_KEY_MAX + 8u], nk[CDB_TABLE_KEY_MAX + 8u], v[8];
        size_t oklen = 0, nklen = 0;
        int null, found;
        if (t->before_live
            && (s = row_key(db, t, x, tbuf(db, T_BEFORE), t->before_len, t->before_schema, entry,
                            ok, &oklen, &null))
                   != CDB_OK)
            return s;
        if (live
            && (s = row_key(db, t, x, tbuf(db, T_OTHER), len, info.schema_version, entry, nk,
                            &nklen, &null))
                   != CDB_OK)
            return s;
        if (t->before_live && live && oklen == nklen && memcmp(ok, nk, oklen) == 0)
            continue;
        if (t->before_live && (s = cdb_index_delete(&x->ix, ok, oklen, &found)) != CDB_OK)
            return s;
        cdb_store_u64(v, entry, CDB_ORDER_BIG);
        if (live && (s = cdb_index_put(&x->ix, nk, nklen, v, sizeof v)) != CDB_OK)
            return s;
    }
    return CDB_OK;
}

cdb_status cdb_table_apply_after(cdb_db *db, uint64_t store, uint64_t entry)
{
    table *t;
    cdb_status s;
    db->via_table = 1;
    s = table_get(db, store, &t);
    if (s == CDB_OK && t->nidx > 0)
        s = update_indexes(db, t, entry);
    db->via_table = 0;
    return s == CDB_E_NOT_FOUND || s == CDB_E_INVALID_ARG ? CDB_OK : s;
}

/* -------------------------------------------------------- catalog changes */

/* Encodes t's indexes and keep as the settings object. */
static cdb_status encode_settings(cdb_db *db, const table *t, uint64_t next_index, uint8_t *out,
                                  size_t cap, size_t *len)
{
    cdb_value_writer w;
    unsigned i, j;
    cdb_value_writer_init(&w, out, cap, db->pager.order, CDB_DECIMAL_COMPACT);
    cdb_value_begin_object(&w);
    cdb_value_field(&w, SET_KEEP);
    cdb_value_write_int(&w, (int64_t)t->keep);
    cdb_value_field(&w, SET_LAYOUT);
    cdb_value_write_int(&w, (int64_t)t->layout);
    cdb_value_field(&w, SET_INDEXES);
    cdb_value_begin_array(&w);
    for (i = 0; i < t->nidx; i++) {
        const idx *x = &t->idx[i];
        cdb_value_begin_object(&w);
        cdb_value_field(&w, IX_NUMBER);
        cdb_value_write_int(&w, (int64_t)x->number);
        cdb_value_field(&w, IX_FIELDS);
        cdb_value_begin_array(&w);
        for (j = 0; j < x->n; j++)
            cdb_value_write_int(&w, (int64_t)x->fields[j]);
        cdb_value_end_array(&w);
        cdb_value_field(&w, IX_UNIQUE);
        cdb_value_write_bool(&w, x->unique);
        cdb_value_field(&w, IX_ROOT);
        cdb_value_write_int(&w, (int64_t)x->ix.root);
        cdb_value_end_object(&w);
    }
    cdb_value_end_array(&w);
    cdb_value_field(&w, SET_NEXT_INDEX);
    cdb_value_write_int(&w, (int64_t)next_index);
    if (t->layout == CDB_TABLE_LAYOUT_COLUMN) {
        cdb_value_field(&w, SET_GROUPS);
        cdb_value_write_int(&w, (int64_t)t->groups.root);
        cdb_value_field(&w, SET_PENDING);
        cdb_value_write_int(&w, (int64_t)t->pending.root);
        cdb_value_field(&w, SET_GROUP_ROWS);
        cdb_value_write_int(&w, (int64_t)t->group_rows);
        cdb_value_field(&w, SET_CHUNK_CAP);
        cdb_value_write_int(&w, (int64_t)t->chunk_cap);
    }
    cdb_value_end_object(&w);
    if (w.error != CDB_OK)
        return w.error == CDB_E_BUFFER_TOO_SMALL ? CDB_E_OVERFLOW : w.error;
    *len = cdb_value_writer_len(&w);
    return CDB_OK;
}

/* Encodes t's columns and primary key as a schema version. */
static cdb_status encode_schema(cdb_db *db, const table *t, uint8_t *out, size_t cap, size_t *len)
{
    cdb_value_writer w;
    unsigned i;
    cdb_value_writer_init(&w, out, cap, db->pager.order, CDB_DECIMAL_COMPACT);
    cdb_value_begin_object(&w);
    cdb_value_field(&w, SCH_COLUMNS);
    cdb_value_begin_array(&w);
    for (i = 0; i < t->ncols; i++) {
        const col *c = &t->cols[i];
        cdb_value_begin_object(&w);
        cdb_value_field(&w, COL_ID);
        cdb_value_write_int(&w, (int64_t)c->id);
        cdb_value_field(&w, COL_TYPE);
        cdb_value_write_int(&w, (int64_t)c->type);
        cdb_value_field(&w, COL_NOT_NULL);
        cdb_value_write_bool(&w, c->not_null);
        if (c->def_len) {
            cdb_value_field(&w, COL_DEFAULT);
            cdb_value_write_encoded(&w, t->defaults + c->def_off, c->def_len);
        }
        cdb_value_field(&w, COL_ADDED);
        cdb_value_write_int(&w, (int64_t)c->added);
        cdb_value_end_object(&w);
    }
    cdb_value_end_array(&w);
    if (t->npk > 0) {
        cdb_value_field(&w, SCH_PK);
        cdb_value_begin_array(&w);
        for (i = 0; i < t->npk; i++)
            cdb_value_write_int(&w, (int64_t)t->pk[i]);
        cdb_value_end_array(&w);
    }
    cdb_value_end_object(&w);
    if (w.error != CDB_OK)
        return w.error == CDB_E_BUFFER_TOO_SMALL ? CDB_E_OVERFLOW : w.error;
    *len = cdb_value_writer_len(&w);
    return CDB_OK;
}

/* Checks one column as given and adds its default to t (at used). */
static cdb_status check_column(cdb_db *db, table *t, const cdb_table_column *in, col *c,
                               size_t *used)
{
    cdb_byte_order o = db->pager.order;
    memset(c, 0, sizeof *c);
    if (in->name == NULL || in->name_len == 0 || !type_ok((int)in->type))
        return CDB_E_INVALID_ARG;
    c->type = (uint8_t)in->type;
    c->not_null = (uint8_t)(in->not_null != 0);
    if (in->default_value != NULL) {
        cdb_value d;
        if (cdb_value_validate(in->default_value, in->default_len, o, CDB_DECIMAL_COMPACT, 0)
                != CDB_OK
            || cdb_value_read(in->default_value, in->default_len, o, &d) != CDB_OK
            || d.type != in->type || *used + in->default_len > CDB_TABLE_DEFAULTS_MAX)
            return CDB_E_INVALID_ARG;
        memcpy(t->defaults + *used, in->default_value, in->default_len);
        c->def_off = (uint16_t)*used;
        c->def_len = (uint16_t)in->default_len;
        *used += in->default_len;
    }
    return CDB_OK;
}

/* Writes t's settings and, with schema, a new schema version (which t's
 * columns record as `added` where they are new). */
static cdb_status save(cdb_db *db, uint64_t store, table *t, uint64_t next_index, int schema)
{
    uint8_t settings[CDB_CATALOG_SETTINGS_MAX];
    size_t len;
    cdb_status s;
    if ((s = encode_settings(db, t, next_index, settings, sizeof settings, &len)) != CDB_OK
        || (s = cdb_catalog_set_vector(&db->catalog, store, settings, len)) != CDB_OK)
        return s;
    if (!schema)
        return CDB_OK;
    if ((s = encode_schema(db, t, tbuf(db, T_OTHER), tbuf_size(db), &len)) != CDB_OK)
        return s;
    return cdb_catalog_add_schema(&db->catalog, store, tbuf(db, T_OTHER), len, &t->version);
}

/* Adds an index over fields to t: creates it and, if the table has rows,
 * fills it from them. CDB_E_EXISTS if a unique index meets a duplicate. */
static cdb_status add_index(cdb_db *db, uint64_t store, table *t, const uint64_t *fields,
                            unsigned n, int unique, uint32_t number)
{
    idx *x;
    unsigned i;
    uint64_t e = 0;
    int done;
    cdb_status s;
    if (n == 0 || n > CDB_TABLE_MAX_KEY_COLUMNS || t->nidx == CDB_TABLE_MAX_INDEXES)
        return CDB_E_INVALID_ARG;
    for (i = 0; i < n; i++) {
        const col *c = col_of(t, fields[i]);
        if (c == NULL || !indexable(c->type))
            return CDB_E_INVALID_ARG;
    }
    x = &t->idx[t->nidx];
    memset(x, 0, sizeof *x);
    x->number = number;
    x->unique = (uint8_t)(unique != 0);
    x->n = n;
    memcpy(x->fields, fields, (size_t)n * sizeof fields[0]);
    if ((s = cdb_index_create(&x->ix, &db->pager, store, CDB_INDEX_FLAG_UNIQUE,
                              &db->cfg.catalog_work))
        != CDB_OK)
        return s;
    /* #40 FR1: once cdb_index_create has allocated the index's pages, every
     * failure path (a duplicate on a unique index, or any mid-fill error)
     * must reclaim them with cdb_index_drop. Without this the half-built
     * index is never tracked (t->nidx stays put), so its pages leak. The
     * reclaim is best-effort: it never masks the original cause. */
    for (;;) {
        uint8_t key[CDB_TABLE_KEY_MAX + 8u], v[8];
        size_t len, klen;
        int null, found;
        uint32_t schema_ver = 0;
        if (t->layout == CDB_TABLE_LAYOUT_COLUMN) {
            int live = 0;
            if ((s = col_next_live(db, t, e, &e, &done)) != CDB_OK || done)
                break;
            if ((s = col_committed_row(db, t, e, tbuf(db, T_OTHER), tbuf_size(db), &len, &live,
                                       &schema_ver))
                != CDB_OK)
                goto fail;
            if (!live)
                continue;
        } else {
            cdb_doc_info info;
            if ((s = cdb_doc_next_live(db, store, e, &e, &done)) != CDB_OK || done)
                break;
            if ((s = cdb_doc_get(db, store, e, 0, tbuf(db, T_OTHER), tbuf_size(db), &len, NULL, 0,
                                 NULL, &info))
                != CDB_OK)
                goto fail;
            schema_ver = info.schema_version;
        }
        if ((s = row_key(db, t, x, tbuf(db, T_OTHER), len, schema_ver, e, key, &klen, &null))
            != CDB_OK)
            goto fail;
        if (x->unique && !null) {
            if ((s = cdb_index_get(&x->ix, key, klen, v, sizeof v, &len, &found)) != CDB_OK)
                goto fail;
            if (found) {
                s = CDB_E_EXISTS;
                goto fail;
            }
        }
        cdb_store_u64(v, e, CDB_ORDER_BIG);
        if ((s = cdb_index_put(&x->ix, key, klen, v, sizeof v)) != CDB_OK)
            goto fail;
    }
    if (s != CDB_OK)
        goto fail;
    t->nidx++;
    return CDB_OK;
fail:
    /* Best-effort reclaim; keep the original status as the return value and
     * leave no dangling handle (t->nidx is left unincremented). */
    (void)cdb_index_drop(&x->ix);
    memset(x, 0, sizeof *x);
    return s;
}

/* Runs a catalog change on the table: loads it fresh, calls fn, and makes
 * every open state reload afterwards. */
typedef cdb_status (*change_fn)(cdb_db *db, uint64_t store, table *t, uint64_t next_index,
                                const void *arg);

static cdb_status change(cdb_db *db, uint64_t store, change_fn fn, const void *arg)
{
    table *t;
    cdb_status s;
    if ((s = cdb_db_catalog_begin(db)) != CDB_OK)
        return s;
    db->via_table = 1;
    forget(db, store);
    if ((s = table_get(db, store, &t)) == CDB_OK && t->version == 0)
        s = CDB_E_STATE;
    if (s == CDB_OK)
        s = fn(db, store, t, t->next_index, arg);
    forget(db, store);
    db->via_table = 0;
    return cdb_db_catalog_end(db, s);
}

static cdb_status table_create_in(cdb_db *db, const char *name, size_t len,
                                  const cdb_table_def *def, uint64_t *store);

cdb_status cdb_table_create(cdb_db *db, const char *name, size_t len, const cdb_table_def *def,
                            uint64_t *store)
{
    cdb_status r;
    cdb_db_lock(db);
    r = table_create_in(db, name, len, def, store);
    cdb_db_unlock(db);
    return r;
}

/* #40 FR5 / Audit #65 (closed): creating a table is now a single atomic
 * catalog commit. table_create_in opens a catalog batch
 * (cdb_catalog_batch_begin) around all of the create's catalog mutations --
 * the store record, its column (field) IDs, the column-layout index stores,
 * the primary-key index and the settings, then the first schema version --
 * which stage without per-op commits, and commits them ALL at once
 * (cdb_catalog_batch_commit). A crash before that single commit leaves the
 * archive exactly as before the create began: no store id consumed, no
 * version == 0 remnant, nothing for reclaim to free. A crash after it leaves a
 * fully usable table (version >= 1). On any staging error the batch is aborted
 * and cdb_db_catalog_end's rebase discards the staged pages (fail-closed).
 *
 * The version == 0 guards in table_get and the change()/forget path are kept
 * as defense-in-depth: a crash-interrupted create no longer produces such a
 * store, but a bare relational store (cdb_db_create_store with no schema) still
 * reads back version == 0 and must be rejected by catalog ops. */
static cdb_status table_create_staged(cdb_db *db, const char *name, size_t len,
                                      const cdb_table_def *def, uint64_t *store, table *t)
{
    uint8_t settings[CDB_CATALOG_SETTINGS_MAX];
    size_t slen;
    uint64_t existing, pk[CDB_TABLE_MAX_KEY_COLUMNS];
    int found;
    unsigned i, j;
    cdb_status s;

    if ((s = cdb_catalog_find_store(&db->catalog, name, len, &existing, &found)) != CDB_OK)
        return s;
    if (found)
        return CDB_E_EXISTS;
    /* The store, then its column IDs, then the primary key index and the
     * settings, then the first schema version -- all staged into one commit. */
    if ((s = encode_settings(db, t, 1, settings, sizeof settings, &slen)) != CDB_OK
        || (s = cdb_catalog_create_store_ex(&db->catalog, name, len, CDB_MODEL_RELATIONAL, settings,
                                            slen, store))
               != CDB_OK)
        return s;
    for (i = 0; i < def->ncolumns; i++) {
        if ((s = cdb_catalog_field_id(&db->catalog, *store, def->columns[i].name,
                                      def->columns[i].name_len, &t->cols[i].id))
            != CDB_OK)
            return s;
        t->cols[i].added = 1;
        if (def->columns[i].not_null)
            t->cols[i].not_null = 1;
    }
    for (i = 0; i < def->npk; i++) {
        pk[i] = t->cols[def->primary_key[i]].id;
        t->cols[def->primary_key[i]].not_null = 1; /* primary-key columns are not-null (spec 9.9) */
    }
    t->ncols = def->ncolumns;
    t->npk = def->npk;
    memcpy(t->pk, pk, (size_t)def->npk * sizeof pk[0]);
    /* Columns in field-ID order (IDs were handed out in order, but sort to
     * be sure). */
    for (i = 1; i < t->ncols; i++)
        for (j = i; j > 0 && t->cols[j - 1u].id > t->cols[j].id; j--) {
            col c = t->cols[j];
            t->cols[j] = t->cols[j - 1u];
            t->cols[j - 1u] = c;
        }
    t->slot.store_id = *store;
    db->via_table = 1;
    s = CDB_OK;
    if (t->layout == CDB_TABLE_LAYOUT_COLUMN
        && ((s = cdb_index_create(&t->groups, &db->pager, *store, CDB_INDEX_FLAG_UNIQUE,
                                  &db->cfg.catalog_work))
                != CDB_OK
            || (s = cdb_index_create(&t->pending, &db->pager, *store, CDB_INDEX_FLAG_UNIQUE,
                                     &db->cfg.catalog_work))
                   != CDB_OK)) {
        db->via_table = 0;
        return s;
    }
    if (def->npk > 0)
        s = add_index(db, *store, t, pk, def->npk, 1, 0);
    if (s == CDB_OK)
        s = save(db, *store, t, 1, 1);
    db->via_table = 0;
    forget(db, *store);
    return s;
}

static cdb_status table_create_in(cdb_db *db, const char *name, size_t len,
                                  const cdb_table_def *def, uint64_t *store)
{
    size_t used = 0;
    unsigned i, j;
    table tt; /* about 3.5 KB */
    table *t = &tt;
    cdb_status s;

    if (db->in_tx || db->failed)
        return CDB_E_STATE;
    if (!db->has_catalog || db->cfg.table_buffers == NULL || db->cfg.doc_buffers == NULL)
        return CDB_E_UNSUPPORTED;
    if (def == NULL || def->columns == NULL || def->ncolumns == 0
        || def->ncolumns > CDB_TABLE_MAX_COLUMNS || def->npk > CDB_TABLE_MAX_KEY_COLUMNS
        || (def->npk > 0 && def->primary_key == NULL))
        return CDB_E_INVALID_ARG;
    for (i = 0; i < def->ncolumns; i++)
        for (j = 0; j < i; j++)
            if (def->columns[i].name_len == def->columns[j].name_len && def->columns[i].name != NULL
                && def->columns[j].name != NULL
                && memcmp(def->columns[i].name, def->columns[j].name, def->columns[i].name_len)
                       == 0)
                return CDB_E_INVALID_ARG;
    for (i = 0; i < def->npk; i++) {
        if (def->primary_key[i] >= def->ncolumns
            || !indexable((int)def->columns[def->primary_key[i]].type))
            return CDB_E_INVALID_ARG;
        for (j = 0; j < i; j++)
            if (def->primary_key[i] == def->primary_key[j])
                return CDB_E_INVALID_ARG;
    }
    /* The table state is built here, checked before any catalog change;
     * the next use of the table loads its own copy from the catalog. */
    memset(t, 0, sizeof *t);
    t->keep = def->keep;
    if (def->layout > CDB_TABLE_LAYOUT_COLUMN)
        return CDB_E_INVALID_ARG;
    t->layout = (uint8_t)def->layout;
    if (t->layout == CDB_TABLE_LAYOUT_COLUMN) {
        int alloc = db->env.ops->alloc != NULL && db->env.ops->free != NULL;
        t->group_rows = def->group_rows ? def->group_rows : CDB_RG_ROWS_DEFAULT;
        t->chunk_cap = def->chunk_cap ? def->chunk_cap : CDB_RG_CAP_DEFAULT;
        /* The entry-ID chunk must fit (cdb_rg_init). A row is never larger
         * than the cap (checked when it is written), so a group of one row
         * always fits too; the cap does not depend on doc_max. */
        if (t->group_rows > CDB_RG_ROWS_MAX
            || t->chunk_cap < (size_t)t->group_rows * (1u + CDB_VARINT_MAX_LEN))
            return CDB_E_INVALID_ARG;
        if (db->cfg.col_work == NULL)
            return CDB_E_UNSUPPORTED;
        if (db->cfg.col_work_size
            < cdb_rg_work_size(db->pager.page_size, t->group_rows, t->chunk_cap, !alloc))
            return CDB_E_BUFFER_TOO_SMALL;
    }
    for (i = 0; i < def->ncolumns; i++)
        if ((s = check_column(db, t, &def->columns[i], &t->cols[i], &used)) != CDB_OK)
            return s;
    if ((s = cdb_db_catalog_begin(db)) != CDB_OK)
        return s;
    /* #65: stage every catalog mutation of the create, then commit once.
     * On success the single cdb_catalog_batch_commit is the sole on-disk
     * commit; on error the batch is aborted and cdb_db_catalog_end's rebase
     * discards the staged pages, leaving the archive as before the create. */
    cdb_catalog_batch_begin(&db->catalog);
    s = table_create_staged(db, name, len, def, store, t);
    if (s == CDB_OK)
        s = cdb_catalog_batch_commit(&db->catalog);
    else
        cdb_catalog_batch_abort(&db->catalog);
    return cdb_db_catalog_end(db, s);
}

static cdb_status table_describe_in(cdb_db *db, uint64_t store, cdb_table_column_info *cols,
                                    unsigned cap, unsigned *n, uint32_t *version, uint32_t *keep);

cdb_status cdb_table_describe(cdb_db *db, uint64_t store, cdb_table_column_info *cols, unsigned cap,
                              unsigned *n, uint32_t *version, uint32_t *keep)
{
    cdb_status r;
    cdb_db_lock(db);
    r = table_describe_in(db, store, cols, cap, n, version, keep);
    cdb_db_unlock(db);
    return r;
}

static cdb_status table_describe_in(cdb_db *db, uint64_t store, cdb_table_column_info *cols,
                                    unsigned cap, unsigned *n, uint32_t *version, uint32_t *keep)
{
    table *t;
    unsigned i, j;
    cdb_status s = table_get(db, store, &t);
    if (s != CDB_OK)
        return s;
    *n = t->ncols;
    if (version)
        *version = t->version;
    if (keep)
        *keep = t->keep;
    for (i = 0; i < t->ncols && i < cap; i++) {
        cols[i].field_id = t->cols[i].id;
        cols[i].type = (cdb_value_type)t->cols[i].type;
        cols[i].not_null = t->cols[i].not_null;
        cols[i].has_default = t->cols[i].def_len != 0;
        cols[i].added = t->cols[i].added;
        cols[i].primary = 0;
        for (j = 0; j < t->npk; j++)
            if (t->pk[j] == t->cols[i].id)
                cols[i].primary = 1;
    }
    return CDB_OK;
}

static cdb_status table_column_id_in(cdb_db *db, uint64_t store, const char *name, size_t len,
                                     uint64_t *field_id);

cdb_status cdb_table_column_id(cdb_db *db, uint64_t store, const char *name, size_t len,
                               uint64_t *field_id)
{
    cdb_status r;
    cdb_db_lock(db);
    r = table_column_id_in(db, store, name, len, field_id);
    cdb_db_unlock(db);
    return r;
}

static cdb_status table_column_id_in(cdb_db *db, uint64_t store, const char *name, size_t len,
                                     uint64_t *field_id)
{
    char got[CDB_CATALOG_NAME_MAX];
    size_t glen;
    unsigned i;
    table *t;
    cdb_status s = table_get(db, store, &t);
    if (s != CDB_OK)
        return s;
    for (i = 0; i < t->ncols; i++) {
        if ((s = cdb_catalog_field_name(&db->catalog, store, t->cols[i].id, got, sizeof got, &glen))
            != CDB_OK)
            return s;
        if (glen == len && memcmp(got, name, len) == 0) {
            *field_id = t->cols[i].id;
            return CDB_OK;
        }
    }
    return CDB_E_NOT_FOUND;
}

static cdb_status do_add_column(cdb_db *db, uint64_t store, table *t, uint64_t next,
                                const void *arg)
{
    const cdb_table_column *in = (const cdb_table_column *)arg;
    size_t used = 0;
    uint64_t id;
    unsigned i;
    col c;
    cdb_status s;
    for (i = 0; i < t->ncols; i++)
        if (t->cols[i].def_len && (size_t)t->cols[i].def_off + t->cols[i].def_len > used)
            used = (size_t)t->cols[i].def_off + t->cols[i].def_len;
    if (t->ncols == CDB_TABLE_MAX_COLUMNS)
        return CDB_E_OVERFLOW;
    if ((s = check_column(db, t, in, &c, &used)) != CDB_OK)
        return s;
    if (c.not_null && c.def_len == 0)
        return CDB_E_INVALID_ARG; /* existing rows would break it (spec 9.8) */
    {
        uint64_t have;
        if (cdb_table_column_id(db, store, in->name, in->name_len, &have) == CDB_OK)
            return CDB_E_EXISTS;
    }
    if ((s = cdb_catalog_field_id(&db->catalog, store, in->name, in->name_len, &id)) != CDB_OK)
        return s;
    c.id = id;
    c.added = t->version + 1u;
    t->cols[t->ncols++] = c; /* a new ID is the largest, so order holds */
    return save(db, store, t, next, 1);
}

static cdb_status table_add_column_in(cdb_db *db, uint64_t store, const cdb_table_column *col_in,
                                      uint64_t *field_id);

cdb_status cdb_table_add_column(cdb_db *db, uint64_t store, const cdb_table_column *col_in,
                                uint64_t *field_id)
{
    cdb_status r;
    cdb_db_lock(db);
    r = table_add_column_in(db, store, col_in, field_id);
    cdb_db_unlock(db);
    return r;
}

static cdb_status table_add_column_in(cdb_db *db, uint64_t store, const cdb_table_column *col_in,
                                      uint64_t *field_id)
{
    cdb_status s;
    if (col_in == NULL)
        return CDB_E_INVALID_ARG;
    s = change(db, store, do_add_column, col_in);
    if (s == CDB_OK) {
        db->via_table = 1;
        s = cdb_table_column_id(db, store, col_in->name, col_in->name_len, field_id);
        db->via_table = 0;
    }
    return s;
}

static cdb_status do_drop_column(cdb_db *db, uint64_t store, table *t, uint64_t next,
                                 const void *arg)
{
    uint64_t id = *(const uint64_t *)arg;
    unsigned i, j;
    cdb_status s;
    if (col_of(t, id) == NULL)
        return CDB_E_NOT_FOUND;
    for (i = 0; i < t->nidx; i++)
        for (j = 0; j < t->idx[i].n; j++)
            if (t->idx[i].fields[j] == id)
                return CDB_E_STATE; /* drop the index first (spec 9.8) */
    for (i = 0; i < t->ncols; i++)
        if (t->cols[i].id == id) {
            memmove(&t->cols[i], &t->cols[i + 1u], (size_t)(t->ncols - i - 1u) * sizeof t->cols[0]);
            t->ncols--;
            break;
        }
    if ((s = save(db, store, t, next, 1)) != CDB_OK)
        return s;
    return cdb_catalog_field_rename(&db->catalog, store, id, NULL, 0); /* the name is free again */
}

static cdb_status table_drop_column_in(cdb_db *db, uint64_t store, uint64_t field_id);

cdb_status cdb_table_drop_column(cdb_db *db, uint64_t store, uint64_t field_id)
{
    cdb_status r;
    cdb_db_lock(db);
    r = table_drop_column_in(db, store, field_id);
    cdb_db_unlock(db);
    return r;
}

static cdb_status table_drop_column_in(cdb_db *db, uint64_t store, uint64_t field_id)
{
    return change(db, store, do_drop_column, &field_id);
}

typedef struct rename_arg {
    uint64_t id;
    const char *name;
    size_t len;
} rename_arg;

static cdb_status do_rename(cdb_db *db, uint64_t store, table *t, uint64_t next, const void *arg)
{
    const rename_arg *r = (const rename_arg *)arg;
    (void)next;
    if (col_of(t, r->id) == NULL)
        return CDB_E_NOT_FOUND;
    return cdb_catalog_field_rename(&db->catalog, store, r->id, r->name, r->len);
}

static cdb_status table_rename_column_in(cdb_db *db, uint64_t store, uint64_t field_id,
                                         const char *name, size_t len);

cdb_status cdb_table_rename_column(cdb_db *db, uint64_t store, uint64_t field_id, const char *name,
                                   size_t len)
{
    cdb_status r;
    cdb_db_lock(db);
    r = table_rename_column_in(db, store, field_id, name, len);
    cdb_db_unlock(db);
    return r;
}

static cdb_status table_rename_column_in(cdb_db *db, uint64_t store, uint64_t field_id,
                                         const char *name, size_t len)
{
    rename_arg r;
    if (name == NULL || len == 0)
        return CDB_E_INVALID_ARG;
    r.id = field_id;
    r.name = name;
    r.len = len;
    return change(db, store, do_rename, &r);
}

typedef struct widen_arg {
    uint64_t id;
    cdb_value_type type;
} widen_arg;

static cdb_status do_widen(cdb_db *db, uint64_t store, table *t, uint64_t next, const void *arg)
{
    const widen_arg *a = (const widen_arg *)arg;
    unsigned i, j;
    col *c = (col *)col_of(t, a->id);
    if (c == NULL)
        return CDB_E_NOT_FOUND;
    if (!((c->type == CDB_TYPE_INT && a->type == CDB_TYPE_DECIMAL)
          || (c->type == CDB_TYPE_F32 && a->type == CDB_TYPE_F64)))
        return CDB_E_INVALID_ARG;
    if (c->def_len)
        return CDB_E_INVALID_ARG; /* its default would have the old type */
    /* An indexed column can only be widened when the new type's index key is
     * ENCODED THE SAME as the old one. INT->DECIMAL changes the key form
     * (CDB_KEY_RANK_INT 0x30 vs CDB_KEY_RANK_DECIMAL 0x34 -- ADR-0009 S1), so the
     * existing INT-keyed index entries would no longer order against new
     * DECIMAL-keyed values: a mixed-encoding, mis-ordered index. Refuse it
     * (CDB_E_STATE) rather than silently corrupt the index -- an index rebuild on
     * widen is future work. F32->F64 is safe: both encode through cdb_key_f64, so
     * the key bytes are identical and the index stays consistent. */
    for (i = 0; i < t->nidx; i++)
        for (j = 0; j < t->idx[i].n; j++)
            if (t->idx[i].fields[j] == a->id && a->type == CDB_TYPE_DECIMAL)
                return CDB_E_STATE;
    c->type = (uint8_t)a->type;
    return save(db, store, t, next, 1);
}

static cdb_status table_widen_column_in(cdb_db *db, uint64_t store, uint64_t field_id,
                                        cdb_value_type type);

cdb_status cdb_table_widen_column(cdb_db *db, uint64_t store, uint64_t field_id,
                                  cdb_value_type type)
{
    cdb_status r;
    cdb_db_lock(db);
    r = table_widen_column_in(db, store, field_id, type);
    cdb_db_unlock(db);
    return r;
}

static cdb_status table_widen_column_in(cdb_db *db, uint64_t store, uint64_t field_id,
                                        cdb_value_type type)
{
    widen_arg a;
    a.id = field_id;
    a.type = type;
    return change(db, store, do_widen, &a);
}

static cdb_status do_keep(cdb_db *db, uint64_t store, table *t, uint64_t next, const void *arg)
{
    t->keep = *(const uint32_t *)arg;
    return save(db, store, t, next, 0);
}

static cdb_status table_set_keep_in(cdb_db *db, uint64_t store, uint32_t keep);

cdb_status cdb_table_set_keep(cdb_db *db, uint64_t store, uint32_t keep)
{
    cdb_status r;
    cdb_db_lock(db);
    r = table_set_keep_in(db, store, keep);
    cdb_db_unlock(db);
    return r;
}

static cdb_status table_set_keep_in(cdb_db *db, uint64_t store, uint32_t keep)
{
    return change(db, store, do_keep, &keep);
}

typedef struct index_arg {
    const uint64_t *fields;
    unsigned n;
    int unique;
    uint32_t *number;
} index_arg;

static cdb_status do_create_index(cdb_db *db, uint64_t store, table *t, uint64_t next,
                                  const void *arg)
{
    const index_arg *a = (const index_arg *)arg;
    cdb_status s;
    if (next == 0 || next >= UINT32_MAX)
        return CDB_E_OVERFLOW;
    if ((s = add_index(db, store, t, a->fields, a->n, a->unique, (uint32_t)next)) != CDB_OK)
        return s;
    *a->number = (uint32_t)next;
    return save(db, store, t, next + 1u, 0);
}

static cdb_status table_create_index_in(cdb_db *db, uint64_t store, const uint64_t *fields,
                                        unsigned n, int unique, uint32_t *index);

cdb_status cdb_table_create_index(cdb_db *db, uint64_t store, const uint64_t *fields, unsigned n,
                                  int unique, uint32_t *index)
{
    cdb_status r;
    cdb_db_lock(db);
    r = table_create_index_in(db, store, fields, n, unique, index);
    cdb_db_unlock(db);
    return r;
}

static cdb_status table_create_index_in(cdb_db *db, uint64_t store, const uint64_t *fields,
                                        unsigned n, int unique, uint32_t *index)
{
    index_arg a;
    if (fields == NULL || index == NULL)
        return CDB_E_INVALID_ARG;
    a.fields = fields;
    a.n = n;
    a.unique = unique;
    a.number = index;
    return change(db, store, do_create_index, &a);
}

static cdb_status do_drop_index(cdb_db *db, uint64_t store, table *t, uint64_t next,
                                const void *arg)
{
    uint32_t number = *(const uint32_t *)arg;
    unsigned i;
    if (number == 0)
        return CDB_E_STATE; /* the primary key's index stays */
    for (i = 0; i < t->nidx; i++)
        if (t->idx[i].number == number) {
            cdb_status s = cdb_index_drop(&t->idx[i].ix);
            if (s != CDB_OK)
                return s;
            memmove(&t->idx[i], &t->idx[i + 1u], (size_t)(t->nidx - i - 1u) * sizeof t->idx[0]);
            t->nidx--;
            return save(db, store, t, next, 0);
        }
    return CDB_E_NOT_FOUND;
}

static cdb_status table_drop_index_in(cdb_db *db, uint64_t store, uint32_t index);

cdb_status cdb_table_drop_index(cdb_db *db, uint64_t store, uint32_t index)
{
    cdb_status r;
    cdb_db_lock(db);
    r = table_drop_index_in(db, store, index);
    cdb_db_unlock(db);
    return r;
}

static cdb_status table_drop_index_in(cdb_db *db, uint64_t store, uint32_t index)
{
    return change(db, store, do_drop_index, &index);
}

/* -------------------------------------------------------- column-oriented */

static cdb_status rowgroups(cdb_db *db, uint64_t store, cdb_rg *g)
{
    table *t;
    cdb_status s;
    if ((s = table_get(db, store, &t)) != CDB_OK)
        return s;
    if (t->layout != CDB_TABLE_LAYOUT_COLUMN)
        return CDB_E_INVALID_ARG;
    if (t->groups.root == 0)
        return CDB_E_STATE; /* creation did not finish */
    if (db->cfg.col_work == NULL)
        return CDB_E_UNSUPPORTED;
    return cdb_rg_init(g, db, store, &t->groups, t->group_rows, t->chunk_cap, db->cfg.col_work,
                       db->cfg.col_work_size);
}

static cdb_status table_rowgroups_in(cdb_db *db, uint64_t store, struct cdb_rg *g);

cdb_status cdb_table_rowgroups(cdb_db *db, uint64_t store, struct cdb_rg *g)
{
    cdb_status r;
    cdb_db_lock(db);
    r = table_rowgroups_in(db, store, g);
    cdb_db_unlock(db);
    return r;
}

static cdb_status table_rowgroups_in(cdb_db *db, uint64_t store, struct cdb_rg *g)
{
    cdb_status s;
    db->via_table = 1;
    s = rowgroups(db, store, g);
    db->via_table = 0;
    return s;
}

cdb_status cdb_table_nib_moved(cdb_db *db, uint64_t store, const uint8_t *okey, size_t oklen,
                               uint64_t old_addr, uint64_t addr)
{
    cdb_rg g;
    cdb_status s = cdb_table_rowgroups(db, store, &g);
    /* A dropped or unknown store, or one that is not a column-oriented
     * table, does not own the chunk: the merge drops it. */
    if (s == CDB_E_NOT_FOUND || s == CDB_E_INVALID_ARG)
        return CDB_E_NOT_FOUND;
    if (s != CDB_OK)
        return s;
    return cdb_rg_nib_moved(&g, okey, oklen, old_addr, addr);
}

/* -------------------------------------------------------- fold and scan */

static uint8_t type_tag(uint8_t type)
{
    switch ((cdb_value_type)type) {
    case CDB_TYPE_BOOL: return (uint8_t)CDB_TAG_FALSE;
    case CDB_TYPE_INT: return (uint8_t)CDB_TAG_INT;
    case CDB_TYPE_F64: return (uint8_t)CDB_TAG_F64;
    case CDB_TYPE_F32: return (uint8_t)CDB_TAG_F32;
    case CDB_TYPE_TIMESTAMP: return (uint8_t)CDB_TAG_TIMESTAMP;
    case CDB_TYPE_REF: return (uint8_t)CDB_TAG_REF;
    case CDB_TYPE_STRING: return (uint8_t)CDB_TAG_STRING;
    case CDB_TYPE_BINARY: return (uint8_t)CDB_TAG_BINARY;
    case CDB_TYPE_DECIMAL: return (uint8_t)CDB_TAG_DECIMAL;
    case CDB_TYPE_ARRAY: return (uint8_t)CDB_TAG_ARRAY;
    case CDB_TYPE_OBJECT: return (uint8_t)CDB_TAG_OBJECT;
    case CDB_TYPE_VECTOR: return (uint8_t)CDB_TAG_VECTOR;
    case CDB_TYPE_NULL:
    case CDB_TYPE_UNKNOWN:
    default: return (uint8_t)CDB_TAG_NULL;
    }
}

static size_t gkey(uint8_t *k, uint64_t last)
{
    cdb_key_builder kb;
    cdb_key_init(&kb, k, 8);
    (void)cdb_key_u64(&kb, last);
    return kb.len;
}

typedef struct fold_source_ctx {
    cdb_db *db;
    table *t;
    uint64_t start_entry;
    uint32_t count;
    uint32_t current_idx;
    cdb_index_cursor cur;
} fold_source_ctx;

static cdb_status fold_rewind(void *ctx)
{
    fold_source_ctx *f = (fold_source_ctx *)ctx;
    uint8_t k[8];
    size_t klen = gkey(k, f->start_entry);
    f->current_idx = 0;
    return cdb_index_seek(&f->cur, &f->t->pending, tbuf(f->db, T_OTHER), k, klen);
}

static cdb_status fold_next(void *ctx, uint64_t field_id, uint64_t *entry, const uint8_t **val,
                            size_t *vlen)
{
    fold_source_ctx *f = (fold_source_ctx *)ctx;
    uint8_t k[16];
    size_t klen, rlen;
    int done;
    cdb_status s;

    if (f->current_idx >= f->count)
        return CDB_E_CORRUPT;

    s = cdb_index_next(&f->cur, k, sizeof k, &klen, tbuf(f->db, T_ROW), tbuf_size(f->db), &rlen,
                       &done);
    if (s != CDB_OK)
        return s;
    if (done || klen != 8)
        return CDB_E_CORRUPT;

    *entry = cdb_load_u64(k, CDB_ORDER_BIG);
    f->current_idx++;

    if (field_id == 0) {
        *val = NULL;
        *vlen = 0;
        return CDB_OK;
    }

    {
        cdb_value obj, col_val;
        int found = 0;
        s = cdb_value_read(tbuf(f->db, T_ROW), rlen, f->db->pager.order, &obj);
        if (s != CDB_OK || obj.type != CDB_TYPE_OBJECT)
            return CDB_E_CORRUPT;
        s = cdb_value_object_get(&obj, f->db->pager.order, field_id, &col_val, &found);
        if (s != CDB_OK)
            return s;
        if (!found || col_val.type == CDB_TYPE_NULL) {
            *val = NULL;
            *vlen = 0;
        } else {
            *val = col_val.start;
            *vlen = col_val.encoded_len;
        }
        return CDB_OK;
    }
}

static cdb_status fold_pending(cdb_db *db, table *t)
{
    cdb_rg g;
    cdb_rg_col cols[CDB_TABLE_MAX_COLUMNS];
    uint64_t next_scan_entry = 0;
    unsigned i;
    cdb_status s;

    if (db->cfg.col_work == NULL)
        return CDB_E_UNSUPPORTED;
    if (t->groups.root == 0 || t->pending.root == 0)
        return CDB_E_STATE;

    if ((s = cdb_rg_init(&g, db, t->slot.store_id, &t->groups, t->group_rows, t->chunk_cap,
                         db->cfg.col_work, db->cfg.col_work_size))
        != CDB_OK)
        return s;

    /* Check if t->pending is empty */
    {
        cdb_index_cursor cur;
        uint8_t k[16];
        size_t klen, vlen;
        int done;
        if ((s = cdb_index_seek(&cur, &t->pending, tbuf(db, T_OTHER), NULL, 0)) != CDB_OK)
            return s;
        if ((s = cdb_index_next(&cur, k, sizeof k, &klen, tbuf(db, T_ROW), tbuf_size(db), &vlen,
                                &done))
            != CDB_OK)
            return s;
        if (done)
            return CDB_OK;
    }

    for (i = 0; i < t->ncols; i++) {
        cols[i].field_id = t->cols[i].id;
        cols[i].tag = type_tag(t->cols[i].type);
    }

    /* 1. Unpack affected groups into t->pending and drop them */
    for (;;) {
        cdb_index_cursor cur;
        uint8_t k[16];
        size_t klen, vlen;
        uint64_t pe;
        int done, found;
        uint8_t sk[8];
        size_t sklen = gkey(sk, next_scan_entry);

        if ((s = cdb_index_seek(&cur, &t->pending, tbuf(db, T_OTHER), sk, sklen)) != CDB_OK)
            return s;
        if ((s = cdb_index_next(&cur, k, sizeof k, &klen, tbuf(db, T_ROW), tbuf_size(db), &vlen,
                                &done))
            != CDB_OK)
            return s;
        if (done)
            break;
        if (klen != 8)
            return CDB_E_CORRUPT;
        pe = cdb_load_u64(k, CDB_ORDER_BIG);

        if ((s = cdb_rg_find(&g, pe, &found)) != CDB_OK)
            return s;
        if (found && g.hdr->first <= pe) {
            uint64_t last = g.hdr->last;
            uint32_t rows = g.hdr->rows;
            uint32_t r;

            if ((s = cdb_rg_load_entries(&g)) != CDB_OK)
                return s;

            for (r = 0; r < rows; r++) {
                uint64_t eid = g.entries[r];
                uint8_t ek[8];
                size_t eklen = gkey(ek, eid);
                int pfound = 0;
                size_t rlen = 0;

                if ((s = cdb_index_get(&t->pending, ek, eklen, tbuf(db, T_ROW), tbuf_size(db),
                                       &rlen, &pfound))
                    != CDB_OK)
                    return s;
                if (!pfound) {
                    if ((s = cdb_rg_get_row(&g, eid, g.enc, g.enc_cap, &rlen, &pfound)) != CDB_OK
                        || !pfound)
                        return s == CDB_OK ? CDB_E_CORRUPT : s;
                    if ((s = cdb_index_put(&t->pending, ek, eklen, g.enc, rlen)) != CDB_OK)
                        return s;
                }
            }

            if ((s = cdb_rg_drop(&g, last)) != CDB_OK)
                return s;

            if (last == UINT64_MAX)
                break;
            next_scan_entry = last + 1u;
        } else {
            if (pe == UINT64_MAX)
                break;
            next_scan_entry = pe + 1u;
        }
    }

    /* 2. Delete tombstones in t->pending */
    {
        cdb_index_cursor tc;
        uint8_t tk[16];
        size_t tklen, tvlen;
        int tdone;
        uint64_t resume_e = 0;
        int need_seek = 1;

        for (;;) {
            if (need_seek) {
                uint8_t seek_k[8];
                size_t seek_klen = gkey(seek_k, resume_e);
                if ((s = cdb_index_seek(&tc, &t->pending, tbuf(db, T_OTHER), seek_k, seek_klen))
                    != CDB_OK)
                    return s;
                need_seek = 0;
            }
            if ((s = cdb_index_next(&tc, tk, sizeof tk, &tklen, tbuf(db, T_ROW), tbuf_size(db),
                                    &tvlen, &tdone))
                != CDB_OK)
                return s;
            if (tdone)
                break;
            if (tklen != 8)
                return CDB_E_CORRUPT;
            resume_e = cdb_load_u64(tk, CDB_ORDER_BIG);
            if (tvlen == 0) {
                int dfound;
                if ((s = cdb_index_delete(&t->pending, tk, tklen, &dfound)) != CDB_OK)
                    return s;
                if (resume_e == UINT64_MAX)
                    break;
                resume_e++;
                need_seek = 1;
            }
        }
    }

    /* 3. Form row groups from pending live rows */
    for (;;) {
        uint8_t fk[16];
        size_t fklen, fvlen;
        int fdone, found;
        uint64_t first_entry;
        uint64_t limit_entry = UINT64_MAX;
        uint32_t count = 0;
        cdb_index_cursor cc;
        uint8_t ck[16];
        size_t cklen, cvlen;
        int cdone;
        uint8_t sk[8];
        size_t sklen;

        if ((s = cdb_index_seek(&cc, &t->pending, tbuf(db, T_OTHER), NULL, 0)) != CDB_OK)
            return s;
        if ((s = cdb_index_next(&cc, fk, sizeof fk, &fklen, tbuf(db, T_ROW), tbuf_size(db), &fvlen,
                                &fdone))
            != CDB_OK)
            return s;
        if (fdone)
            break; /* All pending rows folded! */
        if (fklen != 8)
            return CDB_E_CORRUPT;
        first_entry = cdb_load_u64(fk, CDB_ORDER_BIG);

        if ((s = cdb_rg_find(&g, first_entry, &found)) != CDB_OK)
            return s;
        if (found)
            limit_entry = g.hdr->first;

        /* Count rows up to t->group_rows and < limit_entry */
        sklen = gkey(sk, first_entry);
        if ((s = cdb_index_seek(&cc, &t->pending, tbuf(db, T_OTHER), sk, sklen)) != CDB_OK)
            return s;

        while (count < t->group_rows) {
            if ((s = cdb_index_next(&cc, ck, sizeof ck, &cklen, tbuf(db, T_ROW), tbuf_size(db),
                                    &cvlen, &cdone))
                != CDB_OK)
                return s;
            if (cdone)
                break;
            if (cklen != 8)
                return CDB_E_CORRUPT;
            if (cdb_load_u64(ck, CDB_ORDER_BIG) >= limit_entry)
                break;
            count++;
        }
        if (count == 0)
            return CDB_E_CORRUPT;

        /* Write group of up to count rows, splitting on overflow */
        while (count > 0) {
            fold_source_ctx fctx;
            cdb_rg_source src;
            fctx.db = db;
            fctx.t = t;
            fctx.start_entry = first_entry;
            fctx.count = count;
            fctx.current_idx = 0;

            src.ctx = &fctx;
            src.rewind = fold_rewind;
            src.next = fold_next;

            s = cdb_rg_write(&g, &src, count, t->version, cols, (unsigned)t->ncols);
            if (s == CDB_OK)
                break;
            if (s == CDB_E_OVERFLOW && count > 1u) {
                count /= 2u;
                continue;
            }
            return s;
        }

        /* Delete the folded rows from t->pending */
        for (i = 0; i < count; i++) {
            uint8_t dk[8];
            size_t dklen = gkey(dk, g.entries[i]);
            int dfound;
            if ((s = cdb_index_delete(&t->pending, dk, dklen, &dfound)) != CDB_OK)
                return s;
        }
    }

    return CDB_OK;
}

static cdb_status col_next_live(cdb_db *db, table *t, uint64_t after, uint64_t *out_entry,
                                int *done)
{
    cdb_rg g;
    cdb_status s;

    *done = 0;
    *out_entry = 0;

    if (db->cfg.col_work == NULL)
        return CDB_E_UNSUPPORTED;
    if (t->groups.root == 0 || t->pending.root == 0) {
        *done = 1;
        return CDB_OK;
    }
    if ((s = cdb_rg_init(&g, db, t->slot.store_id, &t->groups, t->group_rows, t->chunk_cap,
                         db->cfg.col_work, db->cfg.col_work_size))
        != CDB_OK)
        return s;

    for (;;) {
        uint64_t cand_grp = UINT64_MAX;
        int have_grp = 0;
        uint64_t cand_pend = UINT64_MAX;
        int have_pend = 0;
        int gfound = 0;

        /* 1. Candidate from t->groups */
        if (after < UINT64_MAX) {
            if ((s = cdb_rg_find(&g, after + 1u, &gfound)) != CDB_OK)
                return s;
            if (gfound) {
                uint32_t lo = 0, hi;
                if ((s = cdb_rg_load_entries(&g)) != CDB_OK)
                    return s;
                hi = g.hdr->rows;
                while (lo < hi) {
                    uint32_t mid = lo + (hi - lo) / 2u;
                    if (g.entries[mid] <= after)
                        lo = mid + 1u;
                    else
                        hi = mid;
                }
                if (lo < g.hdr->rows) {
                    cand_grp = g.entries[lo];
                    have_grp = 1;
                }
            }
        }

        /* 2. Candidate from t->pending */
        if (after < UINT64_MAX) {
            cdb_index_cursor pc;
            uint8_t pk[16], pseek[8];
            size_t pklen, pvlen;
            int pdone;
            uint64_t pe;
            size_t pseek_len = gkey(pseek, after + 1u);
            if ((s = cdb_index_seek(&pc, &t->pending, tbuf(db, T_OTHER), pseek, pseek_len))
                != CDB_OK)
                return s;
            while (!have_pend) {
                if ((s = cdb_index_next(&pc, pk, sizeof pk, &pklen, tbuf(db, T_ROW), tbuf_size(db),
                                        &pvlen, &pdone))
                    != CDB_OK)
                    return s;
                if (pdone)
                    break;
                if (pklen != 8)
                    return CDB_E_CORRUPT;
                pe = cdb_load_u64(pk, CDB_ORDER_BIG);
                if (pvlen > 0) {
                    cand_pend = pe;
                    have_pend = 1;
                }
            }
        }

        /* 3. Merge candidates */
        if (!have_grp && !have_pend) {
            *done = 1;
            return CDB_OK;
        }

        if (have_grp && (!have_pend || cand_grp < cand_pend)) {
            /* Check if cand_grp is tombstoned in t->pending */
            uint8_t chk[8];
            size_t chk_len = gkey(chk, cand_grp);
            int pfound = 0;
            size_t chk_vlen = 0;
            if ((s = cdb_index_get(&t->pending, chk, chk_len, NULL, 0, &chk_vlen, &pfound))
                != CDB_OK)
                return s;
            if (pfound && chk_vlen == 0) {
                /* Tombstoned in pending; skip it */
                after = cand_grp;
                continue;
            }
            *out_entry = cand_grp;
            return CDB_OK;
        }

        /* have_pend is smaller or equal (or have_grp not present) */
        *out_entry = cand_pend;
        return CDB_OK;
    }
}

cdb_status cdb_table_col_fold_pending(cdb_db *db, uint64_t store)
{
    table *t;
    cdb_status s;
    db->via_table = 1;
    s = table_get(db, store, &t);
    if (s == CDB_OK) {
        if (t->layout == CDB_TABLE_LAYOUT_COLUMN)
            s = fold_pending(db, t);
        else
            s = CDB_E_INVALID_ARG;
    }
    db->via_table = 0;
    return s;
}

cdb_status cdb_table_flush(cdb_db *db)
{
    cdb_slot_iter it;
    table *t;
    cdb_status s = CDB_OK;
    db->via_table = 1;
    for (t = (table *)cdb_slots_first(&db->table_slots, &it); t != NULL;
         t = (table *)cdb_slots_next(&it)) {
        if (t->layout == CDB_TABLE_LAYOUT_COLUMN) {
            if ((s = fold_pending(db, t)) != CDB_OK)
                break;
        }
    }
    db->via_table = 0;
    return s;
}
