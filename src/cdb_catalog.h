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

#include "combolite/cdb_crypto.h" /* CDB_WRAPPED_KEY_SIZE (enclave wrapped key) */
#include "cdb_index.h"
#include "cdb_pager.h"

/* Object kinds (spec 14.3.3). */
#define CDB_OBJ_STORE 1u
#define CDB_OBJ_LINK_TYPE 2u
#define CDB_OBJ_ENCLAVE 3u /* enclave directory record (14.3.4) */
#define CDB_OBJ_JOINED 4u  /* joined store directory record (14.3.4); reserved */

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

/* The longest key reference URI held in a directory record (spec 12.3). */
#define CDB_ENCLAVE_KEYREF_MAX 256u

/* The most key versions a directory record (field 17) holds at once (spec 12.4).
 * Rotation appends one; a version is retired once nothing uses it. Bounded so the
 * record stays no-heap and fits a catalog record page (the encoder fails closed if
 * a rotation would overflow the page). */
#define CDB_ENCLAVE_KEY_VERSIONS_MAX 8u

/* Enclave flags (field 11, 14.3.4). */
#define CDB_ENCLAVE_DROPPED 0x1u

/* One key version inside field 17 (spec 14.3.4): a version number, its key
 * reference (sub-field 2, provenance only), and the enclave key for that version
 * wrapped under the KEK (sub-field 3, ADR-0022). */
typedef struct cdb_enclave_key_version {
    uint32_t version;
    char key_ref[CDB_ENCLAVE_KEYREF_MAX + 1];
    size_t key_ref_len; /* not zero-terminated: use this */
    uint8_t wrapped_key[CDB_WRAPPED_KEY_SIZE];
} cdb_enclave_key_version;

/* An enclave directory record, decoded (spec 14.3.4): the public half of an
 * enclave. It names the key reference and encrypted root pages but nothing that
 * describes the enclave's contents. M27 writes one key version; rotation
 * (12.4) appends more. root_primary / root_mirror are 0 until the enclave's
 * root pages exist (14.3.5). */
typedef struct cdb_enclave_info {
    uint64_t id;             /* object ID from the shared counter (field 2) */
    uint64_t created_commit; /* archive commit that created it (field 10) */
    uint32_t flags;          /* CDB_ENCLAVE_* (field 11) */
    uint32_t cur_version;    /* current key version (field 18) */
    char key_ref[CDB_ENCLAVE_KEYREF_MAX + 1]; /* current version's key reference (field 17) */
    size_t key_ref_len;                       /* not zero-terminated: use this */
    /* G4 (ADR-0022, Fork B): the current version's enclave key WRAPPED under the
     * database master key (AES-KW, ADR-0019), persisted in the record so open
     * unwraps under the master key -- no provider round-trip and the record alone
     * cannot yield the key. Deviates from spec 14.3.4's "in the external keystore";
     * the key_ref is kept for provenance (12.6) but is not consulted on open. */
    uint8_t wrapped_key[CDB_WRAPPED_KEY_SIZE]; /* field 17 version object, sub-field 3 */
    int has_wrapped;                           /* 1 iff wrapped_key is set/decoded */
    /* S3 (ADR-0028): the stable per-enclave blob content-hash key -- a random key
     * generated at creation and wrapped under the KEK (field 23), used directly as
     * the HMAC key for blob content hashing. Version-INDEPENDENT: it never changes
     * on an enclave-key rotation, so a blob's content hash (stored in every
     * referencing document's ref) stays valid forever and blobs never pin a key
     * version. Supersedes the per-version content-hash subkey. Required on decode. */
    uint8_t wrapped_blob_hash_key[CDB_WRAPPED_KEY_SIZE]; /* field 23 */
    /* S1 (enclave-key rotation persistence): every key version still in use (field
     * 17), in increasing version order. The single key_ref/wrapped_key above mirror
     * the entry whose version == cur_version. version_count >= 1 after decode. */
    cdb_enclave_key_version versions[CDB_ENCLAVE_KEY_VERSIONS_MAX];
    unsigned version_count;
    uint64_t root_primary;    /* field 19[0]: primary enclave root page; 0 = none yet */
    uint64_t root_mirror;     /* field 19[1]: mirror enclave root page; 0 = none yet */
    uint64_t rotate_last;     /* field 20.1: last rotated, ns since epoch */
    uint64_t rotate_interval; /* field 20.2: ns; 0 = the config default (12.4) */
    uint32_t rotate_overdue;  /* field 20.3: 0 default, 1 warn, 2 refuse writes, 3 refuse open */
    uint64_t held_log;        /* field 21: held-log head page (14.4.10); 0 = none */
    uint64_t link_store_id;   /* field 24: this enclave's private link store (M27 CR5
                               * option B, topology-hiding); 0 = none created yet.
                               * Optional/omitted-when-0 so link-less enclaves are
                               * unchanged; canonical: absent <=> 0. */
} cdb_enclave_info;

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
/* As create_store, but the store records domain_id (spec 1.4/4.4, M27 CR5): every
 * page it writes is encrypted at rest under that enclave domain's key. The caller
 * validates domain_id is a live, open enclave before calling. */
cdb_status cdb_catalog_create_store_domained(cdb_catalog *cat, const char *name, size_t len,
                                             uint32_t model, uint64_t domain_id, uint64_t *id);
/* As create_store_ex (a store with settings), but also records domain_id (M27 CR5b):
 * for a relational table created in an enclave, whose settings carry the row-group /
 * index roots. The caller validates domain_id is a live, open enclave. */
cdb_status cdb_catalog_create_store_ex_domained(cdb_catalog *cat, const char *name, size_t len,
                                                uint32_t model, const void *vector,
                                                size_t vector_len, uint64_t domain_id,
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

/* Enclave directory (spec 14.3.4). create writes a kind-3 directory record into
 * the public catalog body, assigns the enclave's ID from the shared object
 * counter, and commits; *id receives the new ID. The record has no name and no
 * key 02 (an enclave is found by ID; names live only inside its own catalog).
 * key_ref is the current key version's reference (12.3), at most
 * CDB_ENCLAVE_KEYREF_MAX bytes; rotate_interval (ns, 0 = config default) and
 * rotate_overdue set the public rotation state; now_ns is the creation time,
 * recorded as "last rotated" until the first rotation. root_primary and
 * root_mirror name the enclave's two root pages (field 19, 14.3.5); the caller
 * writes those pages in the same archive commit (0 means none yet). get decodes
 * the record; CDB_E_NOT_FOUND for an ID that is not an enclave. */
cdb_status cdb_catalog_create_enclave(cdb_catalog *cat, const char *key_ref, size_t key_ref_len,
                                      const uint8_t wrapped_key[CDB_WRAPPED_KEY_SIZE],
                                      const uint8_t wrapped_blob_hash_key[CDB_WRAPPED_KEY_SIZE],
                                      uint64_t rotate_interval, uint32_t rotate_overdue,
                                      uint64_t now_ns, uint64_t root_primary, uint64_t root_mirror,
                                      uint64_t *id);
cdb_status cdb_catalog_get_enclave(cdb_catalog *cat, uint64_t id, cdb_enclave_info *out);
/* S1 (enclave-key rotation persistence): append a new key version to an enclave's
 * directory record (field 17) and make it current (field 18), then rewrite+commit
 * the record in place. new_version must be greater than the current one; key_ref is
 * the new version's reference (<= CDB_ENCLAVE_KEYREF_MAX) and wrapped_key its key
 * wrapped under the KEK (ADR-0022). CDB_E_NOT_FOUND for a non-enclave ID;
 * CDB_E_OVERFLOW once CDB_ENCLAVE_KEY_VERSIONS_MAX is reached or the record would
 * exceed a catalog page (fail-closed, nothing persisted); CDB_E_INVALID_ARG for a
 * non-increasing version or a bad argument. */
/* Appends a new current key version to an enclave's directory record (one commit)
 * and restamps rotate_last to now_ns, so a rotation clears an overdue state (G2,
 * 14.3.4). */
cdb_status cdb_catalog_add_enclave_key_version(cdb_catalog *cat, uint64_t id, uint32_t new_version,
                                               const char *key_ref, size_t key_ref_len,
                                               const uint8_t wrapped_key[CDB_WRAPPED_KEY_SIZE],
                                               uint64_t now_ns);
/* Retire a non-current key version (S3b): remove its field-17 entry in one commit.
 * The caller re-encrypts pages off the version to the current one first. Never the
 * current version (CDB_E_INVALID_ARG); CDB_E_NOT_FOUND if the version is already
 * gone; at least one entry always remains. */
cdb_status cdb_catalog_retire_enclave_key_version(cdb_catalog *cat, uint64_t id, uint32_t version);
/* M27 CR5 option B: record (or clear, with 0) an enclave's private link store id
 * in its directory record (field 24), one commit. Set once when the sealed
 * per-enclave link store is lazily created on the first intra-enclave edge, so a
 * later open can find and open it. CDB_E_NOT_FOUND if the id is not an enclave. */
cdb_status cdb_catalog_set_enclave_link_store(cdb_catalog *cat, uint64_t id, uint64_t store_id);
/* Mark an enclave dropped (sets CDB_ENCLAVE_DROPPED in its directory record, one
 * commit; record + ID retained, pages not reclaimed). Not-an-enclave or
 * already-dropped -> CDB_E_NOT_FOUND. */
cdb_status cdb_catalog_drop_enclave(cdb_catalog *cat, uint64_t id);
/* G4 (ADR-0022): the key-encryption key (KEK) envelope. The database's single KEK
 * wraps every enclave key; the KEK itself is stored once, wrapped under the master
 * key, as a catalog singleton (body key 0B). put replaces it and commits; get reads
 * it (found = 0 when the database has none yet). A master-key rotation re-wraps only
 * this one blob, so enclave records are never touched (spec 12.4). */
cdb_status cdb_catalog_put_wrapped_kek(cdb_catalog *cat,
                                       const uint8_t wrapped_kek[CDB_WRAPPED_KEY_SIZE]);
cdb_status cdb_catalog_get_wrapped_kek(cdb_catalog *cat, uint8_t wrapped_kek[CDB_WRAPPED_KEY_SIZE],
                                       int *found);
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
