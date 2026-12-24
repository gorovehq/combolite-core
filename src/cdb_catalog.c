/* Catalog (spec 4, 14.3).
 *
 * Storage, in short (spec 14.3.3):
 * - The catalog body is a B+tree (cdb_index) kept twice, "body" and
 *   "mirror". Every write goes to both; reads use the body and fall back to
 *   the mirror when the body reports corruption.
 * - Object records (stores, link types) and schema texts are not stored in
 *   the tree itself. Each lives in its own page of type CATALOG_RECORD,
 *   written twice; the tree holds a 16-byte "record reference" naming the
 *   two logical pages (both IDs as 8 big-endian bytes).
 * - The two tree roots and the object-ID counter are kept in the catalog
 *   root slot at location 0 (cdb_catroot), which the pager writes as part of
 *   its commit.
 * - Every catalog change ends in finish(), which commits the pager at once.
 *   The "stage" functions are the exception: they change records but leave
 *   the commit to the caller's next reconciliation.
 *
 * All functions use cat->page as scratch (records are encoded and read
 * there), so a payload pointer obtained from it is valid only until the
 * next catalog call. */
#include <string.h>

#include "combolite/cdb_value.h"
#include "cdb_catalog.h"
#include "cdb_endian.h"
#include "cdb_key.h"

/* First byte of every key in the body, which keeps each kind of entry in
 * its own key range (spec 14.3.3). */
#define KEY_OBJECT 0x01u
#define KEY_NAME 0x02u
#define KEY_SCHEMA 0x03u
#define KEY_FIELD_BY_NAME 0x04u
#define KEY_FIELD_BY_ID 0x05u
#define KEY_NEXT_ID 0x06u /* the object-ID counter, also kept in the body */
#define KEY_WRAPPED_KEK 0x0Bu /* singleton: the KEK wrapped under the master key (G4, 14.3.3) */

#define KEY_MAX 128u /* longest key built here */
#define REF_SIZE 16u /* two record page IDs: primary and mirror */

/* Field IDs of a store record (the catalog's own field dictionary). */
enum {
    F_KIND = 1,
    F_ID,
    F_NAME,
    F_MODEL,
    F_DOMAIN,
    F_PAGE_LOG2,
    F_COMPRESSION,
    F_SCHEMA_VERSION,
    F_NEXT_FIELD,
    F_CREATED,
    F_FLAGS,
    F_HEAD_ROOT,
    F_REV_ROOT,
    F_NEXT_ENTRY, /* optional: document pools */
    F_FULL_TEXT,  /* optional: full-text index settings */
    F_VECTOR      /* optional: vector collection settings */
};

/* Enclave directory record fields (spec 14.3.4). Fields 1, 2, 10, 11 are
 * F_KIND, F_ID, F_CREATED, F_FLAGS above. */
enum {
    FE_KEY_VERSIONS = 17, /* array of {1: version, 2: key reference, 3: wrapped key} */
    FE_CUR_VERSION = 18,  /* current key version (an int) */
    FE_ROOT_PAGES = 19,   /* array of two ints: primary, mirror root page */
    FE_ROTATION = 20,     /* object {1: last rotated, 2: interval, 3: overdue} */
    FE_HELD_LOG = 21,     /* held-log head page (an int) */
    /* 22 is reserved for a store-move cursor (14.6); enclaves do not move. */
    FE_BLOB_HASH_KEY = 23, /* stable per-enclave blob content-hash key, wrapped (binary) */
    FE_LINK_STORE = 24     /* private link store id (M27 CR5 option B); omitted when 0 */
};
/* Sub-field IDs inside the nested objects of fields 17 and 20. */
enum { FKV_VERSION = 1, FKV_REF = 2, FKV_WRAPPED = 3 };
enum { FR_LAST = 1, FR_INTERVAL = 2, FR_OVERDUE = 3 };

/* -------------------------------------------------------- keys */

/* A body key: the kind byte, then order-preserving encoded parts (cdb_key).
 * The k_* builders return the key builder's sticky error, which is set if a
 * part does not fit in KEY_MAX bytes. */
typedef struct key {
    uint8_t b[KEY_MAX];
    size_t n;
} key;

static cdb_status key_begin(key *k, unsigned kind, cdb_key_builder *kb)
{
    k->b[0] = (uint8_t)kind;
    cdb_key_init(kb, k->b + 1, sizeof k->b - 1);
    return CDB_OK;
}

static void key_end(key *k, const cdb_key_builder *kb)
{
    k->n = 1 + kb->len;
}

/* 01 + object ID -> record reference. */
static cdb_status k_object(key *k, uint64_t id)
{
    cdb_key_builder kb;
    key_begin(k, KEY_OBJECT, &kb);
    cdb_key_u64(&kb, id);
    key_end(k, &kb);
    return kb.error;
}

/* 02 + object kind + name -> object ID. Including the kind lets a store and
 * a link type share a name. */
static cdb_status k_name(key *k, unsigned kind, const char *name, size_t len)
{
    cdb_key_builder kb;
    key_begin(k, KEY_NAME, &kb);
    cdb_key_int(&kb, (int64_t)kind);
    cdb_key_string(&kb, name, len);
    key_end(k, &kb);
    return kb.error;
}

/* kind + two numbers: 03 + store + schema version, or 05 + store + field ID. */
static cdb_status k_pair(key *k, unsigned kind, uint64_t a, uint64_t b)
{
    cdb_key_builder kb;
    key_begin(k, kind, &kb);
    cdb_key_u64(&kb, a);
    cdb_key_u64(&kb, b);
    key_end(k, &kb);
    return kb.error;
}

/* 04 + store + field name -> field ID. */
static cdb_status k_field_name(key *k, uint64_t store, const char *name, size_t len)
{
    cdb_key_builder kb;
    key_begin(k, KEY_FIELD_BY_NAME, &kb);
    cdb_key_u64(&kb, store);
    cdb_key_string(&kb, name, len);
    key_end(k, &kb);
    return kb.error;
}

/* -------------------------------------------------------- mirrored body */

/* A new file has no catalog until the first change: create both trees then.
 * Store ID 0 tags the tree pages as the catalog's own. */
static cdb_status ensure_created(cdb_catalog *cat)
{
    cdb_status s;
    unsigned flags = CDB_INDEX_FLAG_UNIQUE | CDB_INDEX_FLAG_PREFIX;
    if (cat->open)
        return CDB_OK;
    if ((s = cdb_index_create(&cat->body, cat->pager, 0, flags, &cat->work)) != CDB_OK)
        return s;
    if ((s = cdb_index_create(&cat->mirror, cat->pager, 0, flags, &cat->work)) != CDB_OK)
        return s;
    cat->open = 1;
    return CDB_OK;
}

/* Every body change is made to both trees, so they hold the same entries. */
static cdb_status put_both(cdb_catalog *cat, const key *k, const void *v, size_t vlen)
{
    cdb_status s = cdb_index_put(&cat->body, k->b, k->n, v, vlen);
    if (s != CDB_OK)
        return s;
    return cdb_index_put(&cat->mirror, k->b, k->n, v, vlen);
}

static cdb_status delete_both(cdb_catalog *cat, const key *k)
{
    int found;
    cdb_status s = cdb_index_delete(&cat->body, k->b, k->n, &found);
    if (s != CDB_OK)
        return s;
    return cdb_index_delete(&cat->mirror, k->b, k->n, &found);
}

/* Reads from the primary body, falling back to the mirror (spec 3.5).
 * With no catalog yet, every lookup simply finds nothing. */
static cdb_status get_either(cdb_catalog *cat, const key *k, void *v, size_t cap, size_t *vlen,
                             int *found)
{
    cdb_status s;
    *found = 0;
    if (!cat->open)
        return CDB_OK;
    s = cdb_index_get(&cat->body, k->b, k->n, v, cap, vlen, found);
    if (s == CDB_E_CORRUPT)
        s = cdb_index_get(&cat->mirror, k->b, k->n, v, cap, vlen, found);
    return s;
}

/* -------------------------------------------------------- record pages */

/* Writes a record's payload to both of its pages. A new record (is_new)
 * first gets two fresh logical pages, and ref is filled in; otherwise ref
 * names the existing pages, which the pager rewrites copy-on-write, so the
 * reference never changes. payload may be cat->page: the pager copies it
 * into its own scratch page and does not touch cat->page. */
static cdb_status write_record(cdb_catalog *cat, uint8_t ref[REF_SIZE], int is_new,
                               const void *payload, size_t len)
{
    uint64_t lids[2];
    cdb_page_header t;
    cdb_status s;
    int i;

    if (is_new) {
        for (i = 0; i < 2; i++)
            if ((s = cdb_pager_alloc(cat->pager, &lids[i])) != CDB_OK)
                return s;
        cdb_store_u64(ref, lids[0], CDB_ORDER_BIG);
        cdb_store_u64(ref + 8, lids[1], CDB_ORDER_BIG);
    } else {
        lids[0] = cdb_load_u64(ref, CDB_ORDER_BIG);
        lids[1] = cdb_load_u64(ref + 8, CDB_ORDER_BIG);
    }
    memset(&t, 0, sizeof t);
    t.type = CDB_PAGE_TYPE_CATALOG_RECORD;
    for (i = 0; i < 2; i++)
        if ((s = cdb_pager_write(cat->pager, lids[i], &t, payload, len)) != CDB_OK)
            return s;
    return CDB_OK;
}

/* Reads the record named by ref into cat->page; *payload points into it.
 * Tries the first copy, then the second if the first is missing, damaged or
 * of the wrong type. */
static cdb_status read_record(cdb_catalog *cat, const uint8_t ref[REF_SIZE],
                              const uint8_t **payload, size_t *len)
{
    cdb_page_header h;
    cdb_status s = CDB_E_CORRUPT;
    int i;
    for (i = 0; i < 2 && s != CDB_OK; i++) {
        s = cdb_pager_read(cat->pager, cdb_load_u64(ref + 8u * (unsigned)i, CDB_ORDER_BIG),
                           cat->page, &h);
        if (s == CDB_OK && h.type != CDB_PAGE_TYPE_CATALOG_RECORD)
            s = CDB_E_CORRUPT;
    }
    if (s != CDB_OK)
        return s;
    *payload = cat->page + cdb_page_payload_offset(cat->pager->fmt);
    *len = h.payload_len;
    return CDB_OK;
}

/* -------------------------------------------------------- store records */

/* Encodes a store record into cat->page as one object in the shared value
 * encoding (spec 14.3.3 lists the fields). Fields 1 to 14 are always
 * written; full-text and vector settings only when present. The value
 * writer's error is sticky, so it is checked once at the end. */
static cdb_status encode_store(cdb_catalog *cat, const cdb_store_info *in, size_t *len)
{
    cdb_value_writer w;
    uint8_t *buf = cat->page;
    size_t cap = cdb_page_capacity(cat->pager->fmt, cat->pager->page_size);
    cdb_value_writer_init(&w, buf, cap, cat->pager->order, CDB_DECIMAL_COMPACT);
    cdb_value_begin_object(&w);
    cdb_value_field(&w, F_KIND);
    cdb_value_write_int(&w, CDB_OBJ_STORE);
    cdb_value_field(&w, F_ID);
    cdb_value_write_int(&w, (int64_t)in->id);
    cdb_value_field(&w, F_NAME);
    cdb_value_write_string(&w, in->name, in->name_len);
    cdb_value_field(&w, F_MODEL);
    cdb_value_write_int(&w, in->model);
    cdb_value_field(&w, F_DOMAIN);
    cdb_value_write_int(&w, (int64_t)in->domain_id);
    cdb_value_field(&w, F_PAGE_LOG2);
    cdb_value_write_int(&w, in->page_log2);
    cdb_value_field(&w, F_COMPRESSION);
    cdb_value_write_int(&w, in->compression);
    cdb_value_field(&w, F_SCHEMA_VERSION);
    cdb_value_write_int(&w, in->schema_version);
    cdb_value_field(&w, F_NEXT_FIELD);
    cdb_value_write_int(&w, (int64_t)in->next_field_id);
    cdb_value_field(&w, F_CREATED);
    cdb_value_write_int(&w, (int64_t)in->created_commit);
    cdb_value_field(&w, F_FLAGS);
    cdb_value_write_int(&w, in->flags);
    cdb_value_field(&w, F_HEAD_ROOT);
    cdb_value_write_int(&w, (int64_t)in->head_root);
    cdb_value_field(&w, F_REV_ROOT);
    cdb_value_write_int(&w, (int64_t)in->rev_root);
    cdb_value_field(&w, F_NEXT_ENTRY);
    cdb_value_write_int(&w, (int64_t)in->next_entry_id);
    if (in->full_text_len) {
        cdb_value_field(&w, F_FULL_TEXT);
        cdb_value_write_encoded(&w, in->full_text, in->full_text_len);
    }
    if (in->vector_len) {
        cdb_value_field(&w, F_VECTOR);
        cdb_value_write_encoded(&w, in->vector, in->vector_len);
    }
    cdb_value_end_object(&w);
    *len = cdb_value_writer_len(&w);
    return w.error;
}

/* Reads required integer field f of a record object. A missing field or one
 * of another type is CDB_E_CORRUPT. */
static cdb_status field_int(const cdb_value *obj, cdb_byte_order o, uint64_t f, int64_t *out)
{
    cdb_value v;
    int found;
    cdb_status s = cdb_value_object_get(obj, o, f, &v, &found);
    if (s != CDB_OK)
        return s;
    if (!found || v.type != CDB_TYPE_INT)
        return CDB_E_CORRUPT;
    *out = v.as.i64;
    return CDB_OK;
}

/* Decodes a store record. The whole record is validated first, so the
 * field reads below cannot run past it. CDB_E_NOT_FOUND when the object is
 * not a store (an ID can name a link type); CDB_E_CORRUPT for anything
 * malformed. */
static cdb_status decode_store(cdb_catalog *cat, const uint8_t *p, size_t len, cdb_store_info *out)
{
    cdb_byte_order o = cat->pager->order;
    cdb_value obj, name;
    int64_t v[11]; /* v[f - 1] holds required field f, 1..11 */
    int found, i;
    cdb_status s;

    if (cdb_value_validate(p, len, o, CDB_DECIMAL_COMPACT, 0) != CDB_OK
        || cdb_value_read(p, len, o, &obj) != CDB_OK || obj.type != CDB_TYPE_OBJECT)
        return CDB_E_CORRUPT;
    if ((s = field_int(&obj, o, F_KIND, &v[F_KIND - 1])) != CDB_OK)
        return s;
    if (v[F_KIND - 1] != CDB_OBJ_STORE)
        return CDB_E_NOT_FOUND; /* another kind of object: not a store */
    /* Required integer fields 1..11; the name (field 3) is a string and is
     * read separately. */
    for (i = 0; i < 11; i++) {
        if (i + 1 == F_NAME)
            continue;
        if ((s = field_int(&obj, o, (uint64_t)i + 1u, &v[i])) != CDB_OK)
            return s;
    }
    if ((s = cdb_value_object_get(&obj, o, F_NAME, &name, &found)) != CDB_OK)
        return s;
    if (!found || name.type != CDB_TYPE_STRING || name.payload_len > CDB_CATALOG_NAME_MAX)
        return CDB_E_CORRUPT;
    memset(out, 0, sizeof *out);
    out->id = (uint64_t)v[F_ID - 1];
    memcpy(out->name, name.payload, name.payload_len);
    out->name_len = name.payload_len;
    out->model = (uint32_t)v[F_MODEL - 1];
    out->domain_id = (uint64_t)v[F_DOMAIN - 1];
    out->page_log2 = (uint32_t)v[F_PAGE_LOG2 - 1];
    out->compression = (uint32_t)v[F_COMPRESSION - 1];
    out->schema_version = (uint32_t)v[F_SCHEMA_VERSION - 1];
    out->next_field_id = (uint64_t)v[F_NEXT_FIELD - 1];
    out->created_commit = (uint64_t)v[F_CREATED - 1];
    out->flags = (uint32_t)v[F_FLAGS - 1];
    {
        /* Optional fields: records written before they existed lack them. */
        uint64_t f;
        for (f = F_HEAD_ROOT; f <= F_NEXT_ENTRY; f++) {
            cdb_value fv;
            if ((s = cdb_value_object_get(&obj, o, f, &fv, &found)) != CDB_OK)
                return s;
            if (!found)
                continue;
            if (fv.type != CDB_TYPE_INT || fv.as.i64 < 0)
                return CDB_E_CORRUPT;
            if (f == F_HEAD_ROOT)
                out->head_root = (uint64_t)fv.as.i64;
            else if (f == F_REV_ROOT)
                out->rev_root = (uint64_t)fv.as.i64;
            else
                out->next_entry_id = (uint64_t)fv.as.i64;
        }
        /* Settings objects are kept in their encoded form, copied whole.
         * (`name` is reused here as a scratch value.) */
        if ((s = cdb_value_object_get(&obj, o, F_FULL_TEXT, &name, &found)) != CDB_OK)
            return s;
        if (found) {
            if (name.type != CDB_TYPE_OBJECT || name.encoded_len > CDB_CATALOG_FULL_TEXT_MAX)
                return CDB_E_CORRUPT;
            memcpy(out->full_text, name.start, name.encoded_len);
            out->full_text_len = name.encoded_len;
        }
        if ((s = cdb_value_object_get(&obj, o, F_VECTOR, &name, &found)) != CDB_OK)
            return s;
        if (found) {
            if (name.type != CDB_TYPE_OBJECT || name.encoded_len > CDB_CATALOG_SETTINGS_MAX)
                return CDB_E_CORRUPT;
            memcpy(out->vector, name.start, name.encoded_len);
            out->vector_len = name.encoded_len;
        }
    }
    return CDB_OK;
}

/* Finds store id: its record reference (returned in ref, for a later
 * save_store) and its decoded record. Dropped stores are returned too, with
 * CDB_STORE_DROPPED set; callers check. A record whose ID field differs from
 * the key it was found under is CDB_E_CORRUPT. */
static cdb_status load_store(cdb_catalog *cat, uint64_t id, cdb_store_info *info,
                             uint8_t ref[REF_SIZE])
{
    const uint8_t *p;
    size_t len, vlen;
    int found;
    key k;
    cdb_status s;

    if ((s = k_object(&k, id)) != CDB_OK)
        return s;
    if ((s = get_either(cat, &k, ref, REF_SIZE, &vlen, &found)) != CDB_OK)
        return s;
    if (!found)
        return CDB_E_NOT_FOUND;
    if (vlen != REF_SIZE)
        return CDB_E_CORRUPT;
    if ((s = read_record(cat, ref, &p, &len)) != CDB_OK)
        return s;
    if ((s = decode_store(cat, p, len, info)) != CDB_OK)
        return s;
    return info->id == id ? CDB_OK : CDB_E_CORRUPT;
}

/* Encodes and writes a store record (to new pages if is_new). */
static cdb_status save_store(cdb_catalog *cat, const cdb_store_info *info, uint8_t ref[REF_SIZE],
                             int is_new)
{
    size_t len;
    cdb_status s = encode_store(cat, info, &len);
    if (s != CDB_OK)
        return s;
    return write_record(cat, ref, is_new, cat->page, len);
}

/* Every change ends here: record the roots and commit (spec 3.2 step 3).
 * next_id is the object-ID counter after this change. */
static cdb_status finish(cdb_catalog *cat, uint64_t next_id)
{
    cdb_catroot r = cat->pager->catroot;
    if (next_id != r.next_object_id) {
        /* The counter is also kept in the body: if the newest root slot is
         * damaged and an older one is used, the body still has the counter,
         * so no ID is ever handed out twice (spec 4.12). */
        uint8_t v[8];
        key k;
        cdb_status s;
        k.b[0] = (uint8_t)KEY_NEXT_ID;
        k.n = 1;
        cdb_store_u64(v, next_id, CDB_ORDER_BIG);
        if ((s = put_both(cat, &k, v, sizeof v)) != CDB_OK)
            return s;
    }
    r.body_root = cat->body.root;
    r.mirror_root = cat->mirror.root;
    r.next_object_id = next_id;
    cdb_pager_set_catroot(cat->pager, &r);
    /* In a batch (#65), stage only: the catroot is dirty-marked (above) and the
     * record/index pages are dirty, so the single cdb_catalog_batch_commit at
     * the end writes them all in one commit. A crash before that commit leaves
     * nothing durable (no store id consumed, no version==0 remnant). */
    if (cat->batching)
        return CDB_OK;
    return cdb_pager_commit(cat->pager);
}

/* Names are 1..64 bytes of valid UTF-8 (spec 14.3.3). CDB_E_INVALID_ARG
 * otherwise, or when a key built from the name might not fit the index. */
static cdb_status check_name(const cdb_catalog *cat, const char *name, size_t len)
{
    uint8_t probe[8 + 2u * CDB_CATALOG_NAME_MAX + 16];
    cdb_value_writer w;
    if (name == NULL || len == 0 || len > CDB_CATALOG_NAME_MAX)
        return CDB_E_INVALID_ARG;
    /* Reuse the value writer's UTF-8 check. */
    cdb_value_writer_init(&w, probe, sizeof probe, CDB_ORDER_LITTLE, CDB_DECIMAL_COMPACT);
    if (cdb_value_write_string(&w, name, len) != CDB_OK)
        return CDB_E_INVALID_ARG;
    /* The longest key built from a name must fit in the index (spec 14.8.7).
     * 2 * len allows for the key encoding escaping every byte; 16 covers the
     * kind byte and the other key parts. */
    if (cat->open && 2u * len + 16u > cat->body.max_key)
        return CDB_E_INVALID_ARG;
    return CDB_OK;
}

/* -------------------------------------------------------- public */

cdb_status cdb_catalog_open(cdb_catalog *cat, cdb_pager *p, const cdb_index_work *work,
                            uint8_t *page)
{
    cdb_status s;
    if (cat == NULL || p == NULL || work == NULL || page == NULL)
        return CDB_E_INVALID_ARG;
    memset(cat, 0, sizeof *cat);
    cat->pager = p;
    cat->work = *work;
    cat->page = page;
    if (!p->cat_exists || p->catroot.body_root == 0)
        return CDB_OK; /* no catalog yet: created by the first change */
    /* One copy damaged: the other serves for both (spec 3.5). */
    s = cdb_index_open(&cat->body, p, p->catroot.body_root, work);
    if (s == CDB_E_CORRUPT) {
        /* The body root is damaged: open the mirror, and let both handles
         * point at the mirror tree. */
        if (cdb_index_open(&cat->body, p, p->catroot.mirror_root, work) != CDB_OK)
            return CDB_E_CORRUPT;
        cat->mirror = cat->body;
        s = CDB_OK;
    } else if (s == CDB_OK) {
        /* The body opened: open the mirror too; if the mirror root is the
         * damaged one, the body serves for both. */
        s = cdb_index_open(&cat->mirror, p, p->catroot.mirror_root, work);
        if (s == CDB_E_CORRUPT) {
            cat->mirror = cat->body;
            s = CDB_OK;
        }
    }
    if (s != CDB_OK)
        return s;
    cat->open = 1;
    /* The next object ID is the larger of the root slot's counter and the
     * body's copy, so falling back to an older root slot never reuses an ID
     * (spec 14.3.3). */
    {
        uint8_t v[8];
        size_t vlen;
        int found;
        key k;
        k.b[0] = (uint8_t)KEY_NEXT_ID;
        k.n = 1;
        if ((s = get_either(cat, &k, v, sizeof v, &vlen, &found)) != CDB_OK)
            return s;
        if (found && vlen == 8 && cdb_load_u64(v, CDB_ORDER_BIG) > p->catroot.next_object_id)
            p->catroot.next_object_id = cdb_load_u64(v, CDB_ORDER_BIG);
    }
    return CDB_OK;
}

cdb_status cdb_catalog_find_store(cdb_catalog *cat, const char *name, size_t len, uint64_t *id,
                                  int *found)
{
    uint8_t v[8];
    size_t vlen;
    key k;
    cdb_status s;
    if ((s = k_name(&k, CDB_OBJ_STORE, name, len)) != CDB_OK)
        return s;
    if ((s = get_either(cat, &k, v, sizeof v, &vlen, found)) != CDB_OK)
        return s;
    if (*found) {
        if (vlen != 8)
            return CDB_E_CORRUPT;
        *id = cdb_load_u64(v, CDB_ORDER_BIG);
    }
    return CDB_OK;
}

uint64_t cdb_catalog_next_store_id(const cdb_catalog *cat)
{
    return cat->pager->catroot.next_object_id ? cat->pager->catroot.next_object_id
                                              : 1; /* 0 is the catalog */
}

cdb_status cdb_catalog_create_store(cdb_catalog *cat, const char *name, size_t len, uint32_t model,
                                    uint64_t *id)
{
    return cdb_catalog_create_store_ex(cat, name, len, model, NULL, 0, id);
}

/* Shared body of every store-create entry point. page_log2 is the recorded page
 * size: when it differs from the file default (a C3 paged create) the matching
 * page-size zone is created and co-committed with this record through the pager's
 * C2 publish-after-sync machinery; the target is then reset to zone 0 so the
 * catalog's own record and index pages stay default-size. The caller validates
 * page_log2 before calling (a non-default size reaching here is already within
 * the page-size class bounds).
 *
 * Steps: validate; create the catalog trees if this is the first change; refuse a
 * duplicate name; ensure the size zone (non-default page size); write the new
 * record to two fresh pages; add the 01 (ID -> record) and 02 (name -> ID) keys;
 * commit with the counter raised by one -- one commit, so the zone (if any) and
 * the store record are durable together or not at all. */
static cdb_status create_store_impl(cdb_catalog *cat, const char *name, size_t len, uint32_t model,
                                    const void *vector, size_t vector_len, uint32_t page_log2,
                                    uint64_t domain_id, uint64_t *id)
{
    cdb_store_info info;
    uint8_t ref[REF_SIZE], idv[8];
    uint64_t existing, next;
    uint8_t def = cat->pager->hs.record.default_page_log2;
    int found;
    key k;
    cdb_status s;

    if (model < CDB_MODEL_RELATIONAL || model > CDB_MODEL_LINK || (vector == NULL && vector_len)
        || vector_len > CDB_CATALOG_SETTINGS_MAX)
        return CDB_E_INVALID_ARG;
    /* Names starting with '$' are the engine's own; only the link store has one. */
    if (name != NULL && len > 0 && (name[0] == '$') != (model == CDB_MODEL_LINK))
        return CDB_E_INVALID_ARG;
    if ((s = ensure_created(cat)) != CDB_OK)
        return s;
    if ((s = check_name(cat, name, len)) != CDB_OK)
        return s;
    if ((s = cdb_catalog_find_store(cat, name, len, &existing, &found)) != CDB_OK)
        return s;
    if (found)
        return CDB_E_EXISTS;

    /* A non-default page size creates/selects its size zone before the record is
     * written, so the zone's published table and the store record become durable
     * in this call's single commit (C3 co-commit). Fail-closed: a zone-create
     * failure aborts before any record is written and nothing commits. The target
     * is restored to zone 0 so the catalog's own record/index pages stay in the
     * default-size zone; only the store's data pages (doc model) use the zone. */
    if (page_log2 != def) {
        if ((s = cdb_pager_target_page_size(cat->pager, (uint8_t)page_log2)) != CDB_OK)
            return s;
        if ((s = cdb_pager_alloc_target(cat->pager, 0)) != CDB_OK)
            return s;
    }

    next = cdb_catalog_next_store_id(cat);
    memset(&info, 0, sizeof info);
    info.id = next;
    memcpy(info.name, name, len);
    info.name_len = len;
    info.model = model;
    info.domain_id = domain_id; /* 0 = public; nonzero = the store lives in that enclave domain */
    info.page_log2 = page_log2;
    info.next_field_id = 1;
    /* The archive commit sequence that finish() below will produce. */
    info.created_commit = cat->pager->hs.record.committed_seq + 1;
    if (vector_len) {
        memcpy(info.vector, vector, vector_len);
        info.vector_len = vector_len;
    }
    if ((s = save_store(cat, &info, ref, 1)) != CDB_OK)
        return s;
    if ((s = k_object(&k, info.id)) != CDB_OK || (s = put_both(cat, &k, ref, REF_SIZE)) != CDB_OK)
        return s;
    cdb_store_u64(idv, info.id, CDB_ORDER_BIG);
    if ((s = k_name(&k, CDB_OBJ_STORE, name, len)) != CDB_OK
        || (s = put_both(cat, &k, idv, sizeof idv)) != CDB_OK)
        return s;
    if ((s = finish(cat, next + 1)) != CDB_OK)
        return s;
    *id = info.id;
    return CDB_OK;
}

cdb_status cdb_catalog_create_store_ex(cdb_catalog *cat, const char *name, size_t len,
                                       uint32_t model, const void *vector, size_t vector_len,
                                       uint64_t *id)
{
    /* The default page size: behaviour is byte-for-byte as before C3. */
    return create_store_impl(cat, name, len, model, vector, vector_len,
                             cat->pager->hs.record.default_page_log2, 0, id);
}

cdb_status cdb_catalog_create_store_domained(cdb_catalog *cat, const char *name, size_t len,
                                             uint32_t model, uint64_t domain_id, uint64_t *id)
{
    /* As create_store, but the store records domain_id so every page it writes is
     * encrypted at rest under that enclave domain's key (spec 1.4/4.4, M27 CR5).
     * Default page size; the caller (cdb_db_create_store_in_enclave) has already
     * validated the domain is a live, open enclave. */
    return create_store_impl(cat, name, len, model, NULL, 0,
                             cat->pager->hs.record.default_page_log2, domain_id, id);
}

cdb_status cdb_catalog_create_store_ex_domained(cdb_catalog *cat, const char *name, size_t len,
                                                uint32_t model, const void *vector,
                                                size_t vector_len, uint64_t domain_id,
                                                uint64_t *id)
{
    /* A store with both settings (its row-group / index roots) and an enclave domain
     * (M27 CR5b): every page it writes is encrypted at rest under the domain's key.
     * Default page size; the caller has validated the domain is a live, open enclave. */
    return create_store_impl(cat, name, len, model, vector, vector_len,
                             cat->pager->hs.record.default_page_log2, domain_id, id);
}

cdb_status cdb_catalog_create_store_paged(cdb_catalog *cat, const char *name, size_t len,
                                          uint32_t model, uint32_t page_log2, uint64_t *id)
{
    /* Fail-closed page-size validation (complete mediation, every create): the
     * requested size must be a supported page-size class (512 B .. 64 KiB). This
     * build pins the header's min/max page_log2 to the default (a widened on-disk
     * range would make the file unopenable here), so the effective per-store range
     * is the zone page-size class bounds [9, 16]; a non-default size lives in the
     * zone table, not the header. An out-of-range size is rejected before any
     * mutation -- no store, no zone. */
    if (page_log2 < CDB_PAGER_ZONE_PAGE_LOG2_MIN || page_log2 > CDB_PAGER_ZONE_PAGE_LOG2_MAX)
        return CDB_E_INVALID_ARG;
    return create_store_impl(cat, name, len, model, NULL, 0, page_log2, 0, id);
}

cdb_status cdb_catalog_get_store(cdb_catalog *cat, uint64_t id, cdb_store_info *info)
{
    uint8_t ref[REF_SIZE];
    return load_store(cat, id, info, ref);
}

/* -------------------------------------------------------- enclave records */

/* Encodes an enclave directory record into cat->page (spec 14.3.4). The value
 * writer's error is sticky, checked once at the end. */
static cdb_status encode_enclave(cdb_catalog *cat, const cdb_enclave_info *in, size_t *len)
{
    cdb_value_writer w;
    cdb_value_writer_init(&w, cat->page, cdb_page_capacity(cat->pager->fmt, cat->pager->page_size),
                          cat->pager->order, CDB_DECIMAL_COMPACT);
    cdb_value_begin_object(&w);
    cdb_value_field(&w, F_KIND);
    cdb_value_write_int(&w, CDB_OBJ_ENCLAVE);
    cdb_value_field(&w, F_ID);
    cdb_value_write_int(&w, (int64_t)in->id);
    cdb_value_field(&w, F_CREATED);
    cdb_value_write_int(&w, (int64_t)in->created_commit);
    cdb_value_field(&w, F_FLAGS);
    cdb_value_write_int(&w, (int64_t)in->flags);
    /* 17: key versions, an array of {1: version, 2: reference, 3: wrapped key}.
     * Every in-use version (S1 rotation persistence), in increasing version order;
     * the writer's sticky error is checked once at the end. */
    cdb_value_field(&w, FE_KEY_VERSIONS);
    cdb_value_begin_array(&w);
    {
        unsigned vi;
        for (vi = 0; vi < in->version_count; vi++) {
            const cdb_enclave_key_version *kv = &in->versions[vi];
            cdb_value_begin_object(&w);
            cdb_value_field(&w, FKV_VERSION);
            cdb_value_write_int(&w, (int64_t)kv->version);
            cdb_value_field(&w, FKV_REF);
            cdb_value_write_string(&w, kv->key_ref, kv->key_ref_len);
            /* 3: that version's enclave key wrapped under the KEK (G4, ADR-0022). */
            cdb_value_field(&w, FKV_WRAPPED);
            cdb_value_write_binary(&w, kv->wrapped_key, CDB_WRAPPED_KEY_SIZE);
            cdb_value_end_object(&w);
        }
    }
    cdb_value_end_array(&w);
    cdb_value_field(&w, FE_CUR_VERSION);
    cdb_value_write_int(&w, (int64_t)in->cur_version);
    /* 19: enclave root pages [primary, mirror]; 0 until they exist (14.3.5). */
    cdb_value_field(&w, FE_ROOT_PAGES);
    cdb_value_begin_array(&w);
    cdb_value_write_int(&w, (int64_t)in->root_primary);
    cdb_value_write_int(&w, (int64_t)in->root_mirror);
    cdb_value_end_array(&w);
    /* 20: rotation state (public, so checkable before any key is fetched). */
    cdb_value_field(&w, FE_ROTATION);
    cdb_value_begin_object(&w);
    cdb_value_field(&w, FR_LAST);
    cdb_value_write_int(&w, (int64_t)in->rotate_last);
    cdb_value_field(&w, FR_INTERVAL);
    cdb_value_write_int(&w, (int64_t)in->rotate_interval);
    cdb_value_field(&w, FR_OVERDUE);
    cdb_value_write_int(&w, (int64_t)in->rotate_overdue);
    cdb_value_end_object(&w);
    cdb_value_field(&w, FE_HELD_LOG);
    cdb_value_write_int(&w, (int64_t)in->held_log);
    /* 23 (ADR-0028): the stable per-enclave blob content-hash key, wrapped under
     * the KEK. Version-independent; survives every enclave-key rotation. */
    cdb_value_field(&w, FE_BLOB_HASH_KEY);
    cdb_value_write_binary(&w, in->wrapped_blob_hash_key, CDB_WRAPPED_KEY_SIZE);
    /* 24 (M27 CR5 option B): the private link store id, omitted when 0 so a
     * link-less enclave's record is byte-identical to before this field existed
     * (canonical: absent <=> 0). Fields stay in ascending order (24 after 23). */
    if (in->link_store_id != 0) {
        cdb_value_field(&w, FE_LINK_STORE);
        cdb_value_write_int(&w, (int64_t)in->link_store_id);
    }
    cdb_value_end_object(&w);
    *len = cdb_value_writer_len(&w);
    return w.error;
}

/* Reads one non-negative int array element. CDB_E_CORRUPT when the array ends
 * early or the element is not a non-negative int. */
static cdb_status next_u64(cdb_value_iter *it, uint64_t *out)
{
    cdb_value v;
    int done;
    cdb_status s = cdb_value_array_next(it, &v, &done);
    if (s != CDB_OK)
        return s;
    if (done || v.type != CDB_TYPE_INT || v.as.i64 < 0)
        return CDB_E_CORRUPT;
    *out = (uint64_t)v.as.i64;
    return CDB_OK;
}

/* Decodes an enclave directory record (spec 14.3.4). CDB_E_NOT_FOUND when the
 * object is not an enclave; CDB_E_CORRUPT for anything malformed. */
static cdb_status decode_enclave(cdb_catalog *cat, const uint8_t *p, size_t len,
                                 cdb_enclave_info *out)
{
    cdb_byte_order o = cat->pager->order;
    cdb_value obj, arr, rot, kv;
    cdb_value_iter it;
    int64_t iv;
    int found, done;
    cdb_status s;

    if (cdb_value_validate(p, len, o, CDB_DECIMAL_COMPACT, 0) != CDB_OK
        || cdb_value_read(p, len, o, &obj) != CDB_OK || obj.type != CDB_TYPE_OBJECT)
        return CDB_E_CORRUPT;
    if ((s = field_int(&obj, o, F_KIND, &iv)) != CDB_OK)
        return s;
    if (iv != CDB_OBJ_ENCLAVE)
        return CDB_E_NOT_FOUND; /* another kind of object: not an enclave */

    memset(out, 0, sizeof *out);
    if ((s = field_int(&obj, o, F_ID, &iv)) != CDB_OK)
        return s;
    out->id = (uint64_t)iv;
    if ((s = field_int(&obj, o, F_CREATED, &iv)) != CDB_OK)
        return s;
    out->created_commit = (uint64_t)iv;
    if ((s = field_int(&obj, o, F_FLAGS, &iv)) != CDB_OK)
        return s;
    out->flags = (uint32_t)iv;
    if ((s = field_int(&obj, o, FE_CUR_VERSION, &iv)) != CDB_OK)
        return s;
    out->cur_version = (uint32_t)iv;
    if ((s = field_int(&obj, o, FE_HELD_LOG, &iv)) != CDB_OK)
        return s;
    out->held_log = (uint64_t)iv;

    /* 23 (ADR-0028): the stable blob content-hash key, wrapped under the KEK.
     * Required in the new enclave layout (clean break, no migration): a record
     * without it, or the wrong size, is corrupt. */
    {
        cdb_value bk;
        if ((s = cdb_value_object_get(&obj, o, FE_BLOB_HASH_KEY, &bk, &found)) != CDB_OK)
            return s;
        if (!found || bk.type != CDB_TYPE_BINARY || bk.payload_len != CDB_WRAPPED_KEY_SIZE)
            return CDB_E_CORRUPT;
        memcpy(out->wrapped_blob_hash_key, bk.payload, CDB_WRAPPED_KEY_SIZE);
    }

    /* 24 (M27 CR5 option B): the private link store id. Optional -- absent means
     * this enclave has no private link store yet (out->link_store_id stays 0 from
     * the memset). A present value must be a non-negative int. */
    {
        cdb_value lv;
        if ((s = cdb_value_object_get(&obj, o, FE_LINK_STORE, &lv, &found)) != CDB_OK)
            return s;
        if (found) {
            if (lv.type != CDB_TYPE_INT || lv.as.i64 < 0)
                return CDB_E_CORRUPT;
            out->link_store_id = (uint64_t)lv.as.i64;
        }
    }

    /* 19: root pages [primary, mirror]. */
    if ((s = cdb_value_object_get(&obj, o, FE_ROOT_PAGES, &arr, &found)) != CDB_OK)
        return s;
    if (!found || arr.type != CDB_TYPE_ARRAY)
        return CDB_E_CORRUPT;
    if ((s = cdb_value_array_iter(&arr, o, &it)) != CDB_OK)
        return s;
    if ((s = next_u64(&it, &out->root_primary)) != CDB_OK
        || (s = next_u64(&it, &out->root_mirror)) != CDB_OK)
        return s;

    /* 20: rotation object. */
    if ((s = cdb_value_object_get(&obj, o, FE_ROTATION, &rot, &found)) != CDB_OK)
        return s;
    if (!found || rot.type != CDB_TYPE_OBJECT)
        return CDB_E_CORRUPT;
    if ((s = field_int(&rot, o, FR_LAST, &iv)) != CDB_OK)
        return s;
    out->rotate_last = (uint64_t)iv;
    if ((s = field_int(&rot, o, FR_INTERVAL, &iv)) != CDB_OK)
        return s;
    out->rotate_interval = (uint64_t)iv;
    if ((s = field_int(&rot, o, FR_OVERDUE, &iv)) != CDB_OK)
        return s;
    out->rotate_overdue = (uint32_t)iv;

    /* 17: key versions. Read every in-use version (S1 rotation persistence) into
     * out->versions[], in order, and mirror the one whose version == cur_version
     * into the convenience key_ref/wrapped_key fields. */
    if ((s = cdb_value_object_get(&obj, o, FE_KEY_VERSIONS, &arr, &found)) != CDB_OK)
        return s;
    if (!found || arr.type != CDB_TYPE_ARRAY)
        return CDB_E_CORRUPT;
    if ((s = cdb_value_array_iter(&arr, o, &it)) != CDB_OK)
        return s;
    out->version_count = 0;
    for (;;) {
        cdb_value entry;
        cdb_enclave_key_version *kvslot;
        int64_t ver;
        if ((s = cdb_value_array_next(&it, &entry, &done)) != CDB_OK)
            return s;
        if (done)
            break;
        if (entry.type != CDB_TYPE_OBJECT)
            return CDB_E_CORRUPT;
        if (out->version_count >= CDB_ENCLAVE_KEY_VERSIONS_MAX)
            return CDB_E_CORRUPT; /* more versions than a record may hold */
        kvslot = &out->versions[out->version_count];
        if ((s = field_int(&entry, o, FKV_VERSION, &ver)) != CDB_OK)
            return s;
        if (ver < 0 || ver > 0xFFFFFFFF)
            return CDB_E_CORRUPT;
        /* Versions are written in increasing order (encode) and decoded in place;
         * reject out-of-order / duplicates so the current-version pick is sound. */
        if (out->version_count > 0 && (uint64_t)ver <= out->versions[out->version_count - 1].version)
            return CDB_E_CORRUPT;
        kvslot->version = (uint32_t)ver;
        if ((s = cdb_value_object_get(&entry, o, FKV_REF, &kv, &found)) != CDB_OK)
            return s;
        if (!found || kv.type != CDB_TYPE_STRING || kv.payload_len > CDB_ENCLAVE_KEYREF_MAX)
            return CDB_E_CORRUPT;
        memcpy(kvslot->key_ref, kv.payload, kv.payload_len);
        kvslot->key_ref_len = kv.payload_len;
        /* 3: that version's wrapped key (G4, ADR-0022). Required: open unwraps it
         * under the KEK, so a version without it is corrupt. */
        if ((s = cdb_value_object_get(&entry, o, FKV_WRAPPED, &kv, &found)) != CDB_OK)
            return s;
        if (!found || kv.type != CDB_TYPE_BINARY || kv.payload_len != CDB_WRAPPED_KEY_SIZE)
            return CDB_E_CORRUPT;
        memcpy(kvslot->wrapped_key, kv.payload, CDB_WRAPPED_KEY_SIZE);
        out->version_count++;
        if (kvslot->version == out->cur_version) {
            memcpy(out->key_ref, kvslot->key_ref, kvslot->key_ref_len);
            out->key_ref_len = kvslot->key_ref_len;
            memcpy(out->wrapped_key, kvslot->wrapped_key, CDB_WRAPPED_KEY_SIZE);
            out->has_wrapped = 1;
        }
    }
    if (out->version_count == 0 || out->key_ref_len == 0 || !out->has_wrapped)
        return CDB_E_CORRUPT; /* no versions, or the current version is absent */
    return CDB_OK;
}

cdb_status cdb_catalog_create_enclave(cdb_catalog *cat, const char *key_ref, size_t key_ref_len,
                                      const uint8_t wrapped_key[CDB_WRAPPED_KEY_SIZE],
                                      const uint8_t wrapped_blob_hash_key[CDB_WRAPPED_KEY_SIZE],
                                      uint64_t rotate_interval, uint32_t rotate_overdue,
                                      uint64_t now_ns, uint64_t root_primary, uint64_t root_mirror,
                                      uint64_t *id)
{
    cdb_enclave_info info;
    uint8_t ref[REF_SIZE];
    uint64_t next;
    size_t len;
    key k;
    cdb_status s;

    if (id == NULL || key_ref == NULL || key_ref_len == 0 || wrapped_key == NULL
        || wrapped_blob_hash_key == NULL
        || key_ref_len > CDB_ENCLAVE_KEYREF_MAX || rotate_overdue > 3u)
        return CDB_E_INVALID_ARG;
    if ((s = ensure_created(cat)) != CDB_OK)
        return s;

    next = cdb_catalog_next_store_id(cat);
    memset(&info, 0, sizeof info);
    info.id = next;
    info.created_commit = cat->pager->hs.record.committed_seq + 1;
    info.cur_version = 1;
    memcpy(info.key_ref, key_ref, key_ref_len);
    info.key_ref_len = key_ref_len;
    memcpy(info.wrapped_key, wrapped_key, CDB_WRAPPED_KEY_SIZE);
    info.has_wrapped = 1;
    memcpy(info.wrapped_blob_hash_key, wrapped_blob_hash_key, CDB_WRAPPED_KEY_SIZE); /* ADR-0028 */
    /* The one initial key version (S1): encode writes from versions[]. */
    info.versions[0].version = 1;
    memcpy(info.versions[0].key_ref, key_ref, key_ref_len);
    info.versions[0].key_ref_len = key_ref_len;
    memcpy(info.versions[0].wrapped_key, wrapped_key, CDB_WRAPPED_KEY_SIZE);
    info.version_count = 1;
    info.rotate_last = now_ns; /* creation time until the first rotation (14.3.4) */
    info.rotate_interval = rotate_interval;
    info.rotate_overdue = rotate_overdue;
    info.root_primary = root_primary; /* field 19: the caller wrote these in this commit */
    info.root_mirror = root_mirror;
    /* the held log (21) stays 0 until its first held record (14.4.10). */

    if ((s = encode_enclave(cat, &info, &len)) != CDB_OK)
        return s;
    if ((s = write_record(cat, ref, 1, cat->page, len)) != CDB_OK)
        return s;
    /* Key 01 + ID only: an enclave has no name and no key 02 (14.3.4). */
    if ((s = k_object(&k, info.id)) != CDB_OK || (s = put_both(cat, &k, ref, REF_SIZE)) != CDB_OK)
        return s;
    if ((s = finish(cat, next + 1)) != CDB_OK)
        return s;
    *id = info.id;
    return CDB_OK;
}

cdb_status cdb_catalog_get_enclave(cdb_catalog *cat, uint64_t id, cdb_enclave_info *out)
{
    const uint8_t *p;
    size_t len, vlen;
    int found;
    key k;
    uint8_t ref[REF_SIZE];
    cdb_status s;

    if (out == NULL)
        return CDB_E_INVALID_ARG;
    if ((s = k_object(&k, id)) != CDB_OK)
        return s;
    if ((s = get_either(cat, &k, ref, REF_SIZE, &vlen, &found)) != CDB_OK)
        return s;
    if (!found)
        return CDB_E_NOT_FOUND;
    if (vlen != REF_SIZE)
        return CDB_E_CORRUPT;
    if ((s = read_record(cat, ref, &p, &len)) != CDB_OK)
        return s;
    if ((s = decode_enclave(cat, p, len, out)) != CDB_OK)
        return s;
    return out->id == id ? CDB_OK : CDB_E_CORRUPT;
}

cdb_status cdb_catalog_add_enclave_key_version(cdb_catalog *cat, uint64_t id, uint32_t new_version,
                                               const char *key_ref, size_t key_ref_len,
                                               const uint8_t wrapped_key[CDB_WRAPPED_KEY_SIZE],
                                               uint64_t now_ns)
{
    cdb_enclave_info info;
    cdb_enclave_key_version *kv;
    const uint8_t *p;
    uint8_t ref[REF_SIZE];
    size_t len, vlen;
    int found;
    key k;
    cdb_status s;

    if (key_ref == NULL || key_ref_len == 0 || key_ref_len > CDB_ENCLAVE_KEYREF_MAX
        || wrapped_key == NULL)
        return CDB_E_INVALID_ARG;
    if ((s = k_object(&k, id)) != CDB_OK)
        return s;
    if ((s = get_either(cat, &k, ref, REF_SIZE, &vlen, &found)) != CDB_OK)
        return s;
    if (!found)
        return CDB_E_NOT_FOUND;
    if (vlen != REF_SIZE)
        return CDB_E_CORRUPT;
    if ((s = read_record(cat, ref, &p, &len)) != CDB_OK)
        return s;
    if ((s = decode_enclave(cat, p, len, &info)) != CDB_OK)
        return s;
    if (info.id != id)
        return CDB_E_CORRUPT;
    if (new_version <= info.cur_version)
        return CDB_E_INVALID_ARG; /* versions only increase (12.4) */
    if (info.version_count >= CDB_ENCLAVE_KEY_VERSIONS_MAX)
        return CDB_E_OVERFLOW; /* no room for another version; retire one first */

    /* Append the new version and make it current; encode may still fail closed with
     * the writer's OVERFLOW if the larger record cannot fit a catalog page, in which
     * case nothing is written. Every other field is preserved from the decode. */
    kv = &info.versions[info.version_count];
    kv->version = new_version;
    memcpy(kv->key_ref, key_ref, key_ref_len);
    kv->key_ref_len = key_ref_len;
    memcpy(kv->wrapped_key, wrapped_key, CDB_WRAPPED_KEY_SIZE);
    info.version_count++;
    info.cur_version = new_version;
    info.rotate_last = now_ns; /* G2 (14.3.4): rotation restamps the overdue timer */

    if ((s = encode_enclave(cat, &info, &len)) != CDB_OK)
        return s;
    if ((s = write_record(cat, ref, 0, cat->page, len)) != CDB_OK)
        return s;
    return finish(cat, cat->pager->catroot.next_object_id);
}

/* M27 CR5 option B: record this enclave's private link store id (field 24) in its
 * directory record, in one commit, so a later open finds the sealed link store.
 * Called once, when the store is lazily created on the first intra-enclave edge.
 * Every other field is preserved from the decode; setting 0 clears it. */
cdb_status cdb_catalog_set_enclave_link_store(cdb_catalog *cat, uint64_t id, uint64_t store_id)
{
    cdb_enclave_info info;
    const uint8_t *p;
    uint8_t ref[REF_SIZE];
    size_t len, vlen;
    int found;
    key k;
    cdb_status s;

    if ((s = k_object(&k, id)) != CDB_OK)
        return s;
    if ((s = get_either(cat, &k, ref, REF_SIZE, &vlen, &found)) != CDB_OK)
        return s;
    if (!found)
        return CDB_E_NOT_FOUND;
    if (vlen != REF_SIZE)
        return CDB_E_CORRUPT;
    if ((s = read_record(cat, ref, &p, &len)) != CDB_OK)
        return s;
    if ((s = decode_enclave(cat, p, len, &info)) != CDB_OK)
        return s;
    if (info.id != id)
        return CDB_E_CORRUPT;
    info.link_store_id = store_id;
    if ((s = encode_enclave(cat, &info, &len)) != CDB_OK)
        return s;
    if ((s = write_record(cat, ref, 0, cat->page, len)) != CDB_OK)
        return s;
    return finish(cat, cat->pager->catroot.next_object_id);
}

/* Retire a non-current key version (S3b compaction): remove the field-17 entry
 * whose version == version from the directory record in one commit, so the
 * version table shrinks and the version is never handed back to decode/open.
 * The caller re-encrypts every page that still uses the version to the current
 * one FIRST (so no live page is left undecryptable); this call only prunes the
 * record. Never retires the current version (CDB_E_INVALID_ARG) and always keeps
 * at least one entry. CDB_E_NOT_FOUND if the ID is not an enclave or the version
 * is already gone. */
cdb_status cdb_catalog_retire_enclave_key_version(cdb_catalog *cat, uint64_t id, uint32_t version)
{
    cdb_enclave_info info;
    const uint8_t *p;
    uint8_t ref[REF_SIZE];
    size_t len, vlen;
    unsigned vi;
    int found;
    key k;
    cdb_status s;

    if ((s = k_object(&k, id)) != CDB_OK)
        return s;
    if ((s = get_either(cat, &k, ref, REF_SIZE, &vlen, &found)) != CDB_OK)
        return s;
    if (!found)
        return CDB_E_NOT_FOUND;
    if (vlen != REF_SIZE)
        return CDB_E_CORRUPT;
    if ((s = read_record(cat, ref, &p, &len)) != CDB_OK)
        return s;
    if ((s = decode_enclave(cat, p, len, &info)) != CDB_OK)
        return s;
    if (info.id != id)
        return CDB_E_CORRUPT;
    if (version == info.cur_version)
        return CDB_E_INVALID_ARG; /* the current version is never retired */
    for (vi = 0; vi < info.version_count; vi++)
        if (info.versions[vi].version == version)
            break;
    if (vi == info.version_count)
        return CDB_E_NOT_FOUND; /* already retired, or never existed */
    if (info.version_count <= 1)
        return CDB_E_INVALID_ARG; /* at least the current version must remain */

    /* Drop the entry (the remaining versions keep increasing order after the
     * shift) and re-emit. encode may still fail closed with OVERFLOW if the record
     * cannot fit a catalog page; the record only shrinks here, so that is not
     * expected and nothing is written in that case. */
    memmove(&info.versions[vi], &info.versions[vi + 1],
            (info.version_count - vi - 1u) * sizeof info.versions[0]);
    info.version_count--;

    if ((s = encode_enclave(cat, &info, &len)) != CDB_OK)
        return s;
    if ((s = write_record(cat, ref, 0, cat->page, len)) != CDB_OK)
        return s;
    return finish(cat, cat->pager->catroot.next_object_id);
}

/* Drop an enclave: set CDB_ENCLAVE_DROPPED on its directory record in one
 * commit. The record and its ID stay (IDs are never reused); its data/root
 * pages are NOT reclaimed here (deferred, same block as S3b compaction). A
 * dropped enclave is logically absent: open refuses it with CDB_E_NOT_FOUND.
 * Enclaves are keyed by ID only (no name), so there is no name key to remove.
 * CDB_E_NOT_FOUND if the ID is not an enclave or is already dropped. */
cdb_status cdb_catalog_drop_enclave(cdb_catalog *cat, uint64_t id)
{
    cdb_enclave_info info;
    const uint8_t *p;
    uint8_t ref[REF_SIZE];
    size_t len, vlen;
    int found;
    key k;
    cdb_status s;

    if ((s = k_object(&k, id)) != CDB_OK)
        return s;
    if ((s = get_either(cat, &k, ref, REF_SIZE, &vlen, &found)) != CDB_OK)
        return s;
    if (!found)
        return CDB_E_NOT_FOUND;
    if (vlen != REF_SIZE)
        return CDB_E_CORRUPT;
    if ((s = read_record(cat, ref, &p, &len)) != CDB_OK)
        return s;
    if ((s = decode_enclave(cat, p, len, &info)) != CDB_OK)
        return s;
    if (info.id != id)
        return CDB_E_CORRUPT;
    if (info.flags & CDB_ENCLAVE_DROPPED)
        return CDB_E_NOT_FOUND; /* already dropped: logically absent */

    info.flags |= CDB_ENCLAVE_DROPPED;
    if ((s = encode_enclave(cat, &info, &len)) != CDB_OK)
        return s;
    if ((s = write_record(cat, ref, 0, cat->page, len)) != CDB_OK)
        return s;
    return finish(cat, cat->pager->catroot.next_object_id);
}

cdb_status cdb_catalog_put_wrapped_kek(cdb_catalog *cat,
                                       const uint8_t wrapped_kek[CDB_WRAPPED_KEY_SIZE])
{
    key k;
    cdb_status s;
    if (wrapped_kek == NULL)
        return CDB_E_INVALID_ARG;
    if ((s = ensure_created(cat)) != CDB_OK)
        return s;
    k.b[0] = (uint8_t)KEY_WRAPPED_KEK;
    k.n = 1;
    if ((s = put_both(cat, &k, wrapped_kek, CDB_WRAPPED_KEY_SIZE)) != CDB_OK)
        return s;
    return finish(cat, cat->pager->catroot.next_object_id);
}

cdb_status cdb_catalog_get_wrapped_kek(cdb_catalog *cat, uint8_t wrapped_kek[CDB_WRAPPED_KEY_SIZE],
                                       int *found)
{
    key k;
    size_t vlen;
    cdb_status s;
    if (wrapped_kek == NULL || found == NULL)
        return CDB_E_INVALID_ARG;
    *found = 0;
    k.b[0] = (uint8_t)KEY_WRAPPED_KEK;
    k.n = 1;
    if ((s = get_either(cat, &k, wrapped_kek, CDB_WRAPPED_KEY_SIZE, &vlen, found)) != CDB_OK)
        return s;
    if (*found && vlen != CDB_WRAPPED_KEY_SIZE)
        return CDB_E_CORRUPT; /* a KEK singleton of the wrong size is corruption */
    return CDB_OK;
}

/* Renaming to the current name is a no-op; to another store's name is
 * CDB_E_EXISTS; to a reserved '$' name, or renaming the link store, is
 * CDB_E_INVALID_ARG. The old 02 key is removed and the new one added. */
cdb_status cdb_catalog_rename_store(cdb_catalog *cat, uint64_t id, const char *name, size_t len)
{
    cdb_store_info info;
    uint8_t ref[REF_SIZE], idv[8];
    uint64_t other;
    int found;
    key k;
    cdb_status s;

    if ((s = check_name(cat, name, len)) != CDB_OK)
        return s;
    if ((s = load_store(cat, id, &info, ref)) != CDB_OK)
        return s;
    if (info.flags & CDB_STORE_DROPPED)
        return CDB_E_NOT_FOUND;
    /* Names starting with '$' are the engine's own, as is the link store
     * (found by its name), so neither can be renamed into or out of. */
    if (info.model == CDB_MODEL_LINK || (len > 0 && name[0] == '$'))
        return CDB_E_INVALID_ARG;
    if ((s = cdb_catalog_find_store(cat, name, len, &other, &found)) != CDB_OK)
        return s;
    if (found)
        return other == id ? CDB_OK : CDB_E_EXISTS;
    if ((s = k_name(&k, CDB_OBJ_STORE, info.name, info.name_len)) != CDB_OK
        || (s = delete_both(cat, &k)) != CDB_OK)
        return s;
    cdb_store_u64(idv, id, CDB_ORDER_BIG);
    if ((s = k_name(&k, CDB_OBJ_STORE, name, len)) != CDB_OK
        || (s = put_both(cat, &k, idv, sizeof idv)) != CDB_OK)
        return s;
    memcpy(info.name, name, len);
    info.name_len = len;
    if ((s = save_store(cat, &info, ref, 0)) != CDB_OK)
        return s;
    return finish(cat, cat->pager->catroot.next_object_id);
}

/* Dropping removes the name (so it can be reused) and sets the dropped
 * flag; the record and its ID stay. The store's data pages are not touched
 * here. */
cdb_status cdb_catalog_drop_store(cdb_catalog *cat, uint64_t id)
{
    cdb_store_info info;
    uint8_t ref[REF_SIZE];
    key k;
    cdb_status s;

    if ((s = load_store(cat, id, &info, ref)) != CDB_OK)
        return s;
    if (info.flags & CDB_STORE_DROPPED)
        return CDB_E_NOT_FOUND;
    if ((s = k_name(&k, CDB_OBJ_STORE, info.name, info.name_len)) != CDB_OK
        || (s = delete_both(cat, &k)) != CDB_OK)
        return s;
    info.flags |= CDB_STORE_DROPPED; /* the record stays: IDs are never reused */
    if ((s = save_store(cat, &info, ref, 0)) != CDB_OK)
        return s;
    return finish(cat, cat->pager->catroot.next_object_id);
}

cdb_status cdb_catalog_stage_pool(cdb_catalog *cat, uint64_t store_id, uint64_t head_root,
                                  uint64_t rev_root, uint64_t next_entry_id)
{
    cdb_store_info info;
    uint8_t ref[REF_SIZE];
    cdb_status s;
    if ((s = load_store(cat, store_id, &info, ref)) != CDB_OK)
        return s;
    if (next_entry_id < info.next_entry_id)
        next_entry_id = info.next_entry_id;
    if (info.head_root == head_root && info.rev_root == rev_root
        && info.next_entry_id == next_entry_id)
        return CDB_OK;
    info.head_root = head_root;
    info.rev_root = rev_root;
    info.next_entry_id = next_entry_id;
    if ((s = save_store(cat, &info, ref, 0)) != CDB_OK)
        return s;
    /* No commit here. Re-setting the unchanged root marks it dirty, so the
     * caller's next pager commit also writes a catalog root slot. */
    cdb_pager_set_catroot(cat->pager, &cat->pager->catroot);
    return CDB_OK;
}

cdb_status cdb_catalog_stage_next_entry(cdb_catalog *cat, uint64_t store_id, uint64_t next_entry_id)
{
    cdb_store_info info;
    uint8_t ref[REF_SIZE];
    cdb_status s;
    if ((s = load_store(cat, store_id, &info, ref)) != CDB_OK)
        return s;
    if (next_entry_id < info.next_entry_id)
        next_entry_id = info.next_entry_id;
    if (info.next_entry_id == next_entry_id)
        return CDB_OK;
    info.next_entry_id = next_entry_id;
    if ((s = save_store(cat, &info, ref, 0)) != CDB_OK)
        return s;
    cdb_pager_set_catroot(cat->pager, &cat->pager->catroot);
    return CDB_OK;
}

void cdb_catalog_batch_begin(cdb_catalog *cat)
{
    cat->batching = 1;
}

cdb_status cdb_catalog_batch_commit(cdb_catalog *cat)
{
    cat->batching = 0;
    /* The one durable commit that makes the whole staged batch atomic. */
    return cdb_pager_commit(cat->pager);
}

void cdb_catalog_batch_abort(cdb_catalog *cat)
{
    /* No commit: the staged (dirty, uncommitted) pages are discarded by the
     * caller's rebase on the error path, leaving the archive as before. */
    cat->batching = 0;
}

cdb_status cdb_catalog_set_vector(cdb_catalog *cat, uint64_t store_id, const void *settings,
                                  size_t len)
{
    cdb_store_info info;
    uint8_t ref[REF_SIZE];
    cdb_status s;
    if (settings == NULL || len == 0 || len > CDB_CATALOG_SETTINGS_MAX)
        return CDB_E_INVALID_ARG;
    if ((s = load_store(cat, store_id, &info, ref)) != CDB_OK)
        return s;
    if (info.flags & CDB_STORE_DROPPED)
        return CDB_E_NOT_FOUND;
    memcpy(info.vector, settings, len);
    info.vector_len = len;
    if ((s = save_store(cat, &info, ref, 0)) != CDB_OK)
        return s;
    return finish(cat, cat->pager->catroot.next_object_id);
}

cdb_status cdb_catalog_set_full_text(cdb_catalog *cat, uint64_t store_id, const void *settings,
                                     size_t len)
{
    cdb_store_info info;
    uint8_t ref[REF_SIZE];
    cdb_status s;
    if ((settings == NULL && len) || len > CDB_CATALOG_FULL_TEXT_MAX)
        return CDB_E_INVALID_ARG;
    if ((s = load_store(cat, store_id, &info, ref)) != CDB_OK)
        return s;
    if (info.flags & CDB_STORE_DROPPED)
        return CDB_E_NOT_FOUND;
    if (len)
        memcpy(info.full_text, settings, len);
    info.full_text_len = len;
    if ((s = save_store(cat, &info, ref, 0)) != CDB_OK)
        return s;
    return finish(cat, cat->pager->catroot.next_object_id);
}

/* The schema text goes in a new record of its own (so it must fit in one
 * page), keyed 03 + store + version; the store record's current version is
 * raised. Old versions are kept: each document revision records the schema
 * version it was written under (spec 14.9.1). */
cdb_status cdb_catalog_add_schema(cdb_catalog *cat, uint64_t store_id, const void *schema,
                                  size_t len, uint32_t *version)
{
    cdb_store_info info;
    uint8_t ref[REF_SIZE], sref[REF_SIZE];
    key k;
    cdb_status s;

    if ((schema == NULL && len) || len > cdb_page_capacity(cat->pager->fmt, cat->pager->page_size))
        return CDB_E_INVALID_ARG;
    if ((s = load_store(cat, store_id, &info, ref)) != CDB_OK)
        return s;
    if (info.flags & CDB_STORE_DROPPED)
        return CDB_E_NOT_FOUND;
    info.schema_version++;
    if ((s = write_record(cat, sref, 1, schema, len)) != CDB_OK)
        return s;
    if ((s = k_pair(&k, KEY_SCHEMA, store_id, info.schema_version)) != CDB_OK
        || (s = put_both(cat, &k, sref, REF_SIZE)) != CDB_OK)
        return s;
    if ((s = save_store(cat, &info, ref, 0)) != CDB_OK)
        return s;
    if ((s = finish(cat, cat->pager->catroot.next_object_id)) != CDB_OK)
        return s;
    *version = info.schema_version;
    return CDB_OK;
}

cdb_status cdb_catalog_get_schema(cdb_catalog *cat, uint64_t store_id, uint32_t version, void *buf,
                                  size_t cap, size_t *len)
{
    uint8_t sref[REF_SIZE];
    const uint8_t *p;
    size_t vlen;
    int found;
    key k;
    cdb_status s;

    if ((s = k_pair(&k, KEY_SCHEMA, store_id, version)) != CDB_OK)
        return s;
    if ((s = get_either(cat, &k, sref, sizeof sref, &vlen, &found)) != CDB_OK)
        return s;
    if (!found)
        return CDB_E_NOT_FOUND;
    if (vlen != REF_SIZE)
        return CDB_E_CORRUPT;
    if ((s = read_record(cat, sref, &p, len)) != CDB_OK)
        return s;
    if (*len > cap)
        return CDB_E_BUFFER_TOO_SMALL;
    memcpy(buf, p, *len);
    return CDB_OK;
}

/* Looks up a field's ID without adding it. *found is 0 if absent. */
cdb_status cdb_catalog_field_lookup(cdb_catalog *cat, uint64_t store_id, const char *name,
                                    size_t len, uint64_t *field_id, int *found)
{
    uint8_t v[8];
    size_t vlen;
    key k;
    cdb_status s;

    if (cat == NULL || name == NULL || field_id == NULL || found == NULL)
        return CDB_E_INVALID_ARG;
    *found = 0;
    if ((s = check_name(cat, name, len)) != CDB_OK)
        return s;
    if (cat->open && len > cat->body.max_value)
        return CDB_E_INVALID_ARG;
    if ((s = k_field_name(&k, store_id, name, len)) != CDB_OK)
        return s;
    if ((s = get_either(cat, &k, v, sizeof v, &vlen, found)) != CDB_OK)
        return s;
    if (*found) {
        if (vlen != 8)
            return CDB_E_CORRUPT;
        *field_id = cdb_load_u64(v, CDB_ORDER_BIG);
    }
    return CDB_OK;
}

/* Looks the name up in the store's field dictionary; if absent, assigns the
 * store's next field ID, records both directions (04 name -> ID and
 * 05 ID -> name) and commits. Field IDs are per store. The name is stored
 * as an index value, so it must also fit the inline value limit. */
cdb_status cdb_catalog_field_id(cdb_catalog *cat, uint64_t store_id, const char *name, size_t len,
                                uint64_t *field_id)
{
    cdb_store_info info;
    uint8_t ref[REF_SIZE], v[8];
    int found;
    key k;
    cdb_status s;

    if ((s = cdb_catalog_field_lookup(cat, store_id, name, len, field_id, &found)) != CDB_OK)
        return s;
    if (found)
        return CDB_OK;
    if ((s = load_store(cat, store_id, &info, ref)) != CDB_OK)
        return s;
    if (info.flags & CDB_STORE_DROPPED)
        return CDB_E_NOT_FOUND;
    *field_id = info.next_field_id++;
    cdb_store_u64(v, *field_id, CDB_ORDER_BIG);
    if ((s = k_field_name(&k, store_id, name, len)) != CDB_OK)
        return s;
    if ((s = put_both(cat, &k, v, sizeof v)) != CDB_OK)
        return s;
    if ((s = k_pair(&k, KEY_FIELD_BY_ID, store_id, *field_id)) != CDB_OK
        || (s = put_both(cat, &k, name, len)) != CDB_OK)
        return s;
    if ((s = save_store(cat, &info, ref, 0)) != CDB_OK)
        return s;
    return finish(cat, cat->pager->catroot.next_object_id);
}

cdb_status cdb_catalog_field_name(cdb_catalog *cat, uint64_t store_id, uint64_t field_id,
                                  char *name, size_t cap, size_t *len)
{
    int found;
    key k;
    cdb_status s;
    if ((s = k_pair(&k, KEY_FIELD_BY_ID, store_id, field_id)) != CDB_OK)
        return s;
    if ((s = get_either(cat, &k, name, cap, len, &found)) != CDB_OK)
        return s;
    return found ? CDB_OK : CDB_E_NOT_FOUND;
}

/* Two dictionary changes for table columns (spec 9.8). The ID never
 * changes, so stored values keep their meaning. */
cdb_status cdb_catalog_field_rename(cdb_catalog *cat, uint64_t store_id, uint64_t field_id,
                                    const char *name, size_t len)
{
    char old[CDB_CATALOG_NAME_MAX];
    uint8_t v[8];
    size_t olen, vlen;
    int found;
    key k;
    cdb_status s;

    if (name != NULL && (s = check_name(cat, name, len)) != CDB_OK)
        return s;
    if ((s = cdb_catalog_field_name(cat, store_id, field_id, old, sizeof old, &olen)) != CDB_OK)
        return s;
    if (name != NULL) {
        /* The new name must be free, or already this field's. */
        if ((s = k_field_name(&k, store_id, name, len)) != CDB_OK
            || (s = get_either(cat, &k, v, sizeof v, &vlen, &found)) != CDB_OK)
            return s;
        if (found)
            return vlen == 8 && cdb_load_u64(v, CDB_ORDER_BIG) == field_id ? CDB_OK : CDB_E_EXISTS;
    }
    /* The old name stops pointing at the field... */
    if ((s = k_field_name(&k, store_id, old, olen)) != CDB_OK
        || (s = delete_both(cat, &k)) != CDB_OK)
        return s;
    if (name != NULL) {
        /* ...and the new one points at it, in both directions. */
        cdb_store_u64(v, field_id, CDB_ORDER_BIG);
        if ((s = k_field_name(&k, store_id, name, len)) != CDB_OK
            || (s = put_both(cat, &k, v, sizeof v)) != CDB_OK
            || (s = k_pair(&k, KEY_FIELD_BY_ID, store_id, field_id)) != CDB_OK
            || (s = put_both(cat, &k, name, len)) != CDB_OK)
            return s;
    }
    return finish(cat, cat->pager->catroot.next_object_id);
}

/* -------------------------------------------------------- link types */

/* Link-type record (spec 14.13): kind, ID, name, then these fields. Link
 * types share the object-ID counter and the 01/02 keys with stores. */
enum { LT_CARDINALITY = 4, LT_ENFORCED, LT_ON_DELETE };

cdb_status cdb_catalog_find_link_type(cdb_catalog *cat, const char *name, size_t len, uint64_t *id,
                                      int *found)
{
    uint8_t v[8];
    size_t vlen;
    key k;
    cdb_status s;
    if ((s = k_name(&k, CDB_OBJ_LINK_TYPE, name, len)) != CDB_OK)
        return s;
    if ((s = get_either(cat, &k, v, sizeof v, &vlen, found)) != CDB_OK)
        return s;
    if (*found) {
        if (vlen != 8)
            return CDB_E_CORRUPT;
        *id = cdb_load_u64(v, CDB_ORDER_BIG);
    }
    return CDB_OK;
}

cdb_status cdb_catalog_create_link_type(cdb_catalog *cat, const cdb_link_type_info *in,
                                        uint64_t *id)
{
    uint8_t ref[REF_SIZE], idv[8];
    uint64_t existing, next;
    size_t len;
    int found;
    cdb_value_writer w;
    key k;
    cdb_status s;

    if ((s = ensure_created(cat)) != CDB_OK)
        return s;
    if ((s = check_name(cat, in->name, in->name_len)) != CDB_OK)
        return s;
    if ((s = cdb_catalog_find_link_type(cat, in->name, in->name_len, &existing, &found)) != CDB_OK)
        return s;
    if (found)
        return CDB_E_EXISTS;
    next = cdb_catalog_next_store_id(cat);
    cdb_value_writer_init(&w, cat->page, cdb_page_capacity(cat->pager->fmt, cat->pager->page_size),
                          cat->pager->order, CDB_DECIMAL_COMPACT);
    cdb_value_begin_object(&w);
    cdb_value_field(&w, F_KIND);
    cdb_value_write_int(&w, CDB_OBJ_LINK_TYPE);
    cdb_value_field(&w, F_ID);
    cdb_value_write_int(&w, (int64_t)next);
    cdb_value_field(&w, F_NAME);
    cdb_value_write_string(&w, in->name, in->name_len);
    cdb_value_field(&w, LT_CARDINALITY);
    cdb_value_write_int(&w, in->cardinality);
    cdb_value_field(&w, LT_ENFORCED);
    cdb_value_write_int(&w, in->enforced);
    cdb_value_field(&w, LT_ON_DELETE);
    cdb_value_write_int(&w, in->on_delete);
    cdb_value_end_object(&w);
    if (w.error != CDB_OK)
        return w.error;
    len = cdb_value_writer_len(&w);
    if ((s = write_record(cat, ref, 1, cat->page, len)) != CDB_OK)
        return s;
    if ((s = k_object(&k, next)) != CDB_OK || (s = put_both(cat, &k, ref, REF_SIZE)) != CDB_OK)
        return s;
    cdb_store_u64(idv, next, CDB_ORDER_BIG);
    if ((s = k_name(&k, CDB_OBJ_LINK_TYPE, in->name, in->name_len)) != CDB_OK
        || (s = put_both(cat, &k, idv, sizeof idv)) != CDB_OK)
        return s;
    if ((s = finish(cat, next + 1)) != CDB_OK)
        return s;
    *id = next;
    return CDB_OK;
}

cdb_status cdb_catalog_get_link_type(cdb_catalog *cat, uint64_t id, cdb_link_type_info *out)
{
    uint8_t ref[REF_SIZE];
    const uint8_t *p;
    size_t len, vlen;
    int found;
    cdb_byte_order o = cat->pager->order;
    cdb_value obj, name;
    int64_t v[6]; /* v[f - 1] holds integer field f; v[2] (the name) is unused */
    unsigned f;
    key k;
    cdb_status s;

    if ((s = k_object(&k, id)) != CDB_OK
        || (s = get_either(cat, &k, ref, REF_SIZE, &vlen, &found)) != CDB_OK)
        return s;
    if (!found)
        return CDB_E_NOT_FOUND;
    if (vlen != REF_SIZE)
        return CDB_E_CORRUPT;
    if ((s = read_record(cat, ref, &p, &len)) != CDB_OK)
        return s;
    if (cdb_value_validate(p, len, o, CDB_DECIMAL_COMPACT, 0) != CDB_OK
        || cdb_value_read(p, len, o, &obj) != CDB_OK || obj.type != CDB_TYPE_OBJECT)
        return CDB_E_CORRUPT;
    if ((s = field_int(&obj, o, F_KIND, &v[0])) != CDB_OK)
        return s;
    if (v[0] != CDB_OBJ_LINK_TYPE)
        return CDB_E_NOT_FOUND;
    for (f = F_ID; f <= LT_ON_DELETE; f++)
        if (f != F_NAME && (s = field_int(&obj, o, f, &v[f - 1u])) != CDB_OK)
            return s;
    if ((s = cdb_value_object_get(&obj, o, F_NAME, &name, &found)) != CDB_OK)
        return s;
    /* Range checks keep the narrowing casts below safe. */
    if (!found || name.type != CDB_TYPE_STRING || name.payload_len > CDB_CATALOG_NAME_MAX
        || (uint64_t)v[1] != id || v[3] < 0 || v[3] > 255 || v[4] < 0 || v[4] > 1 || v[5] < 0
        || v[5] > 255)
        return CDB_E_CORRUPT;
    memset(out, 0, sizeof *out);
    out->id = id;
    memcpy(out->name, name.payload, name.payload_len);
    out->name_len = name.payload_len;
    out->cardinality = (uint8_t)v[3];
    out->enforced = (uint8_t)v[4];
    out->on_delete = (uint8_t)v[5];
    return CDB_OK;
}
