/* Catalog: the database's description of itself (spec 4, 14.3).
 *
 * The body is one B+tree, kept twice (primary and mirror, spec 3.5), whose
 * keys start with a kind byte:
 *   01 + ID                      -> object record
 *   02 + kind + name             -> ID (lookup by name)
 *   03 + store ID + version      -> schema version record
 *   04 + store ID + field name   -> field ID (field dictionary, spec 14.6.3)
 *   05 + store ID + field ID     -> field name
 * Records live in their own pages, written twice; index values name both.
 *
 * Catalog changes commit immediately: each call that changes the catalog
 * ends with a pager commit, which writes a new root slot (spec 3.2 step 3). */
#ifndef CDB_CATALOG_H
#define CDB_CATALOG_H

#include "cdb_index.h"
#include "cdb_pager.h"

/* Object kinds. */
#define CDB_OBJ_STORE 1u
#define CDB_OBJ_LINK_TYPE 2u

/* Data models (spec 6-10). */
#define CDB_MODEL_RELATIONAL 1u
#define CDB_MODEL_DOCUMENT 2u
#define CDB_MODEL_VECTOR 3u
#define CDB_MODEL_TIME_SERIES 4u
#define CDB_MODEL_LINK                                                        \
    5u /* the one link store (cdb_link.h): a reserved name, starting with '$' \
        */

/* Store flags. */
#define CDB_STORE_DROPPED 0x1u

#define CDB_CATALOG_NAME_MAX 64u       /* longest object name, in bytes of UTF-8 */
#define CDB_CATALOG_FULL_TEXT_MAX 512u /* largest encoded full-text settings object */
#define CDB_CATALOG_SETTINGS_MAX 512u  /* largest encoded vector settings object */

/* A store's catalog record, decoded (spec 14.3.3). */
typedef struct cdb_store_info {
    uint64_t id;                         /* object ID; never reused */
    char name[CDB_CATALOG_NAME_MAX + 1]; /* not zero-terminated: use name_len */
    size_t name_len;
    uint32_t model;     /* CDB_MODEL_* */
    uint64_t domain_id; /* 0 = public, until enclaves exist */
    uint32_t page_log2; /* page size of the store's pages */
    uint32_t compression;
    uint32_t schema_version; /* current version; 0 = no schema */
    uint64_t next_field_id;  /* next ID the field dictionary hands out */
    uint64_t created_commit; /* archive commit sequence that created the store */
    uint32_t flags;          /* CDB_STORE_* */
    /* Document pools (spec 8, 14.9). Optional fields; 0 when absent. */
    uint64_t head_root;                           /* index: entry ID -> head revision */
    uint64_t rev_root;                            /* index: (entry ID, revision) -> revision page */
    uint64_t next_entry_id;                       /* entry IDs are never reused (spec 6.1) */
    uint8_t full_text[CDB_CATALOG_FULL_TEXT_MAX]; /* encoded settings (14.14); empty = none */
    size_t full_text_len;
    uint8_t
        vector[CDB_CATALOG_SETTINGS_MAX]; /* encoded collection settings (14.12.3); empty = none */
    size_t vector_len;
} cdb_store_info;

/* A link type (spec 6.7, 6.9, 14.13): a catalog object of its own kind. */
typedef struct cdb_link_type_info {
    uint64_t id;
    char name[CDB_CATALOG_NAME_MAX + 1];
    size_t name_len;
    uint8_t cardinality; /* CDB_CARD_* (cdb_link.h) */
    uint8_t enforced;    /* 1: checked on every write; 0: recorded only */
    uint8_t on_delete;   /* CDB_LINK_ON_DELETE_* (cdb_link.h) */
} cdb_link_type_info;

/* An open catalog. Borrows the pager, the work memory and the page buffer
 * from the caller for its whole life. */
typedef struct cdb_catalog {
    cdb_pager *pager;
    cdb_index body;
    cdb_index mirror;
    cdb_index_work work;
    uint8_t *page; /* one page buffer */
    int open;      /* body and mirror exist */
    int batching;  /* while set, catalog ops stage (no per-op commit) -- #65 */
} cdb_catalog;

/* Binds the catalog to an open pager. page is a page_size buffer; work is
 * index working memory (shared by the body and its mirror).
 * A file without a catalog is fine: the trees are created by the first
 * change. CDB_E_CORRUPT when the catalog's trees cannot be opened. */
cdb_status cdb_catalog_open(cdb_catalog *cat, cdb_pager *p, const cdb_index_work *work,
                            uint8_t *page);

/* Creates a store and commits. CDB_E_EXISTS for a name already in use by a
 * live store; CDB_E_INVALID_ARG for a bad name or model. Names starting
 * with '$' are reserved for the link store (CDB_MODEL_LINK). */
cdb_status cdb_catalog_create_store(cdb_catalog *cat, const char *name, size_t len, uint32_t model,
                                    uint64_t *id);
/* As create_store, with a vector collection's settings (an encoded object)
 * in the same record and commit. */
cdb_status cdb_catalog_create_store_ex(cdb_catalog *cat, const char *name, size_t len,
                                       uint32_t model, const void *vector, size_t vector_len,
                                       uint64_t *id);
/* As create_store, but the store declares a PAGE SIZE (ADR-0008 C3): page_log2 is
 * recorded in the store's cdb_store_info.page_log2, and when it differs from the
 * file default the matching page-size zone is created (share-zone-by-size, at most
 * one zone per class) and CO-COMMITTED with the store record in this one commit --
 * reusing the pager's C2 publish-after-sync zone machinery
 * (cdb_pager_target_page_size). A crash before that commit leaves neither the store
 * nor the zone (atomic). FAIL-CLOSED: a page_log2 outside the 9..16 page-size class
 * bounds is rejected (CDB_E_INVALID_ARG) with no store and no zone created; the
 * default size behaves exactly as cdb_catalog_create_store (zone 0, uniform file
 * unchanged). Document and relational models only. */
cdb_status cdb_catalog_create_store_paged(cdb_catalog *cat, const char *name, size_t len,
                                          uint32_t model, uint32_t page_log2, uint64_t *id);
/* The ID the next created store will get, for pages written before it. */
uint64_t cdb_catalog_next_store_id(const cdb_catalog *cat);
/* Replaces a vector collection's settings and commits immediately. */
cdb_status cdb_catalog_set_vector(cdb_catalog *cat, uint64_t store_id, const void *settings,
                                  size_t len);
/* Records a store's next entry ID without committing (like stage_pool). */
cdb_status cdb_catalog_stage_next_entry(cdb_catalog *cat, uint64_t store_id,
                                        uint64_t next_entry_id);

/* Atomic catalog batch (#65). Between batch_begin and batch_commit, every
 * catalog op that would normally commit on its own instead only stages its
 * writes (records + index pages become dirty pager pages; the catalog root
 * slot is dirty-marked, exactly as cdb_catalog_stage_pool does) and defers the
 * pager commit. batch_commit clears the flag and issues the single on-disk
 * commit that makes the whole batch durable; batch_abort clears the flag
 * without committing (the caller's rebase then discards the staged pages).
 *
 * Scope: only the relational table-create path opens a batch. The flag
 * defaults to 0, so every other catalog caller (set_vector/set_domain/rename/
 * drop/field ops/create_store/...) keeps committing per op, unchanged. The
 * on-disk record format is identical -- only the number of commit points
 * (many -> one) changes, which is the whole crash-atomicity fix. */
void cdb_catalog_batch_begin(cdb_catalog *cat);
cdb_status cdb_catalog_batch_commit(cdb_catalog *cat);
void cdb_catalog_batch_abort(cdb_catalog *cat);

/* *found is 0 when no live store has that name. */
cdb_status cdb_catalog_find_store(cdb_catalog *cat, const char *name, size_t len, uint64_t *id,
                                  int *found);
/* Dropped stores are still found by ID (their IDs are never reused).
 * CDB_E_NOT_FOUND for an unknown ID or an ID that names a link type. */
cdb_status cdb_catalog_get_store(cdb_catalog *cat, uint64_t id, cdb_store_info *info);
/* Rename and drop commit immediately. Both give CDB_E_NOT_FOUND for a
 * dropped store. Rename gives CDB_E_INVALID_ARG for a new name starting
 * with '$' or when the store is the link store. */
cdb_status cdb_catalog_rename_store(cdb_catalog *cat, uint64_t id, const char *name, size_t len);
cdb_status cdb_catalog_drop_store(cdb_catalog *cat, uint64_t id);

/* Link types. create assigns the next object ID and commits; the name is
 * unique among link types. get gives CDB_E_NOT_FOUND for an ID that is not
 * a link type. */
cdb_status cdb_catalog_create_link_type(cdb_catalog *cat, const cdb_link_type_info *in,
                                        uint64_t *id);
cdb_status cdb_catalog_find_link_type(cdb_catalog *cat, const char *name, size_t len, uint64_t *id,
                                      int *found);
cdb_status cdb_catalog_get_link_type(cdb_catalog *cat, uint64_t id, cdb_link_type_info *out);

/* Records a pool's index roots and entry counter without committing: the
 * caller's next pager commit (reconciliation) makes it durable. */
cdb_status cdb_catalog_stage_pool(cdb_catalog *cat, uint64_t store_id, uint64_t head_root,
                                  uint64_t rev_root, uint64_t next_entry_id);

/* Records a store's full-text settings (an encoded object, spec 14.14) and
 * commits immediately. */
cdb_status cdb_catalog_set_full_text(cdb_catalog *cat, uint64_t store_id, const void *settings,
                                     size_t len);

/* Schema history (spec 4.3, 4.11): adds a version and makes it current.
 * The schema is stored as given (it is checked by cdb_schema, not here) and
 * must fit in one page. Versions count up from 1. */
cdb_status cdb_catalog_add_schema(cdb_catalog *cat, uint64_t store_id, const void *schema,
                                  size_t len, uint32_t *version);
/* Copies schema version `version` into buf. CDB_E_NOT_FOUND if there is no
 * such version; CDB_E_BUFFER_TOO_SMALL (with *len set) if cap is too small. */
cdb_status cdb_catalog_get_schema(cdb_catalog *cat, uint64_t store_id, uint32_t version, void *buf,
                                  size_t cap, size_t *len);

/* Looks up a field's ID without adding it. *found is 0 if absent. */
cdb_status cdb_catalog_field_lookup(cdb_catalog *cat, uint64_t store_id, const char *name,
                                    size_t len, uint64_t *field_id, int *found);

/* Field dictionary (spec 14.6.3): returns the field's ID, adding the name if new.
 * Adding a name commits immediately. */
cdb_status cdb_catalog_field_id(cdb_catalog *cat, uint64_t store_id, const char *name, size_t len,
                                uint64_t *field_id);
/* The reverse lookup. The name is copied into name (not zero-terminated).
 * CDB_E_NOT_FOUND for an unknown ID. */
cdb_status cdb_catalog_field_name(cdb_catalog *cat, uint64_t store_id, uint64_t field_id,
                                  char *name, size_t cap, size_t *len);
/* Renames a field; its ID stays. With name NULL the field's name is freed
 * instead: looking the name up no longer finds it (so cdb_catalog_field_id
 * hands out a new ID for it), while the reverse lookup still gives the old
 * name. Commits immediately. CDB_E_EXISTS: the new name is another field's. */
cdb_status cdb_catalog_field_rename(cdb_catalog *cat, uint64_t store_id, uint64_t field_id,
                                    const char *name, size_t len);

#endif
