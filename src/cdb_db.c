/* Database: archive, working directory, transactions and recovery.
 *
 * The life of a change, start to finish:
 *  1. cdb_tx_put appends a data record to the journal (main.0.cdb). Nothing
 *     in the archive changes yet.
 *  2. cdb_tx_commit appends a commit record, syncs the journal according to
 *     the durability level, and then "applies" the transaction: each data
 *     record is handed to the apply hook, which changes pager pages. Those
 *     page changes are not yet committed in the archive.
 *  3. cdb_db_reconcile commits the pager. The header's companion slot 0
 *     records the highest commit number now in the archive (the
 *     "watermark"), and a fresh empty journal replaces the old one.
 * If the process dies between 2 and 3, the archive still holds its previous
 * commit and the journal still holds the transaction. Opening the database
 * replays every committed transaction above the watermark through the same
 * apply hook (spec 3.3). That is why the apply hook must be deterministic and
 * must never fail for logical reasons: recovery runs it again on the same
 * records and expects the same result. */
#include <stdio.h>
#include <string.h>

#include "combolite/cdb_crypto.h"
#include "cdb_crc32c.h"
#include "cdb_db.h"
#include "cdb_dedup.h"
#include "cdb_doc.h"
#include "cdb_key.h"
#include "cdb_link.h"
#include "cdb_nib.h"
#include "cdb_table.h"
#include "cdb_ts.h"
#include "cdb_vec.h"
#include "cdb_wsring.h"   /* #60 B1: reconciled-write-set ring (populate + consult) */
#include "cdb_compiler.h" /* #35: cdb_db_query compiles CMBQL text */
#include "cdb_exec.h"     /* #35: cdb_db_query opens a streaming cursor */

#define DEFAULT_SYNC_EVERY 32u /* NORMAL durability: a barrier every 32 commits (spec 14.4.6) */
#define TX_RESERVE_BLOCK 1024u /* transaction counters reserved per slot write (spec 14.4.3) */
#define TX_COUNTER_MASK 0xFFFFFFFFFFFFull /* the low 48 bits of a transaction ID */
#define MARKS_STORE 0u                    /* store ID recorded in the marks index's pages */
#define COMPANION_PROVISIONED 0x01u       /* companion slot state bits (spec 14.1.5) */
#define COMPANION_IN_USE 0x02u
#define CLASS_INCOMPATIBLE 2u /* the main journal's compatibility class (spec 14.4.6 rule 2) */

static void db_lock(cdb_db *db);
static void db_unlock(cdb_db *db);
static void start_heartbeat(cdb_db *db);
static void stop_heartbeat_thread(cdb_db *db);
static void cleanup_concurrency(cdb_db *db);
static cdb_status drain_pending_triggers(cdb_db *db); /* #35: post-commit triggers */

/*
 * #16: type-correct trampoline for the pager guard slot, which is typed
 * cdb_status (*)(void *) (cdb_pager_set_guard). Installing cdb_coord_guard
 * directly requires casting away its cdb_status (*)(cdb_coord *) type, and
 * calling through that cast is undefined behaviour ("call through incorrect
 * function type", UBSan -fsanitize=function). This file-local trampoline
 * matches the slot type exactly and recovers the concrete argument with no
 * behaviour change.
 */
static cdb_status pager_coord_guard(void *ctx)
{
    return cdb_coord_guard((cdb_coord *)ctx);
}

/* -------------------------------------------------------- environment */

/* Thin wrappers over the caller-supplied environment (files and
 * directories, see cdb_env.h). */
static cdb_status env_open(cdb_db *db, const char *path, unsigned flags, cdb_storage *st)
{
    return db->env.ops->open(db->env.ctx, path, flags, st);
}

static cdb_status env_exists(cdb_db *db, const char *path, int *exists)
{
    return db->env.ops->exists(db->env.ctx, path, exists);
}

static cdb_status env_remove(cdb_db *db, const char *path)
{
    return db->env.ops->remove(db->env.ctx, path);
}

static cdb_status env_sync_dir(cdb_db *db, const char *path)
{
    return db->env.ops->sync_dir(db->env.ctx, path);
}

/* Builds every path the database uses from base (for example "dir/name"):
 *   parent        "dir" (or "." if base has no slash): synced when entries
 *                 inside it are created or removed
 *   archive       "dir/name.cdbarch"
 *   workdir       "dir/name.cdbwork"
 *   coorddir      "dir/name.cdbwork/coord"
 * The journal's paths depend on the coordinator slot (journal_paths).
 * CDB_E_INVALID_ARG if any path would not fit in CDB_DB_PATH_MAX, or if
 * base's directory part is empty (as in "/name"). */
static cdb_status set_paths(cdb_db *db, const char *base)
{
    const char *slash = strrchr(base, '/');
    int n;

    if (slash) {
        size_t len = (size_t)(slash - base);
        if (len == 0 || len >= sizeof db->parent)
            return CDB_E_INVALID_ARG;
        memcpy(db->parent, base, len);
        db->parent[len] = '\0';
    } else {
        strcpy(db->parent, ".");
    }
    n = snprintf(db->archive, sizeof db->archive, "%s.cdbarch", base);
    if (n < 0 || (size_t)n >= sizeof db->archive)
        return CDB_E_INVALID_ARG;
    n = snprintf(db->workdir, sizeof db->workdir, "%s.cdbwork", base);
    if (n < 0 || (size_t)n >= sizeof db->workdir)
        return CDB_E_INVALID_ARG;
    n = snprintf(db->coorddir, sizeof db->coorddir, "%s/coord", db->workdir);
    if (n < 0 || (size_t)n >= sizeof db->coorddir)
        return CDB_E_INVALID_ARG;
    /* The longest journal name must fit too. */
    if (strlen(db->workdir) + sizeof "/main.65535.cdb.new" > CDB_DB_PATH_MAX)
        return CDB_E_INVALID_ARG;
    return CDB_OK;
}

/* The journal of a slot, and its temporary name while rotating
 * (spec 14.4.7 rule 1). set_paths has checked that both fit. */
static void journal_paths(const cdb_db *db, unsigned slot, char *path, char *tmp)
{
    int n = snprintf(path, CDB_DB_PATH_MAX, "%s/main.%u.cdb", db->workdir, slot);
    if (n < 0 || n >= (int)CDB_DB_PATH_MAX)
        path[0] = '\0'; /* not reached: set_paths checked the length */
    if (tmp != NULL) {
        n = snprintf(tmp, CDB_DB_PATH_MAX, "%s/main.%u.cdb.new", db->workdir, slot);
        if (n < 0 || n >= (int)CDB_DB_PATH_MAX)
            tmp[0] = '\0';
    }
}

/* The private page overlay of a slot (spec 5.9.1, 14.4.7 rule 8). */
static void overlay_path_of(const cdb_db *db, unsigned slot, char *path)
{
    int n = snprintf(path, CDB_DB_PATH_MAX, "%s/pages.%u.cdb", db->workdir, slot);
    if (n < 0 || n >= (int)CDB_DB_PATH_MAX)
        path[0] = '\0';
}

/* -------------------------------------------------------- companion slot */

/* Companion slot 0 in the file header describes the main journal
 * (spec 14.4.6 rule 2). It is edited in the pager's in-memory copy of the
 * committed header record, which the next pager commit writes out. */
static cdb_companion_slot *journal_slot(cdb_db *db)
{
    return &db->pager.hs.record.companions[0];
}

/* Records the journal's state in the header; durable at the next pager commit.
 * in_use: a journal exists that may hold changes the archive lacks.
 * watermark: the highest commit number whose changes are in the archive. */
static void set_journal_slot(cdb_db *db, int in_use, uint64_t watermark)
{
    cdb_companion_slot *c = journal_slot(db);
    c->type_id = (uint16_t)CDB_COMPANION_MAIN_JOURNAL;
    c->compat_class = (uint8_t)CLASS_INCOMPATIBLE;
    c->state = (uint8_t)(COMPANION_PROVISIONED | (in_use ? COMPANION_IN_USE : 0u));
    c->watermark = watermark;
    db->pager.dirty = 1;
}

/* The watermark from the committed header; 0 for a file that never had a
 * journal. */
static uint64_t watermark_of(cdb_db *db)
{
    const cdb_companion_slot *c = journal_slot(db);
    return (c->state & COMPANION_PROVISIONED) ? c->watermark : 0;
}

/* -------------------------------------------------------- marks */

/* The reconciliation-marks index (spec 14.4.8): for each coordinator slot,
 * the transaction counter through which its journal is in the archive. It
 * borrows the catalog's work memory, which is never in use at the same time
 * (marks are read and written only during recovery and reconciliation,
 * after the catalog's own changes). *have is 0 when the archive has none
 * and create is 0. */
static cdb_status marks_open(cdb_db *db, cdb_index *ix, int create, int *have)
{
    uint64_t root = db->pager.hs.record.marks_root;
    cdb_status s;
    *have = 0;
    if (root == 0) {
        if (!create)
            return CDB_OK;
        if ((s = cdb_index_create(ix, &db->pager, MARKS_STORE, CDB_INDEX_FLAG_UNIQUE,
                                  &db->cfg.catalog_work))
            != CDB_OK)
            return s;
        db->pager.hs.record.marks_root = ix->root; /* durable with the next commit */
        db->pager.dirty = 1;
    } else if ((s = cdb_index_open(ix, &db->pager, root, &db->cfg.catalog_work)) != CDB_OK) {
        return s;
    }
    *have = 1;
    return CDB_OK;
}

static size_t mark_key(unsigned slot, uint8_t *buf, size_t cap)
{
    cdb_key_builder k;
    cdb_key_init(&k, buf, cap);
    (void)cdb_key_u64(&k, slot);
    return k.len;
}

/* The slot's mark; 0 when it has none. */
static cdb_status mark_get(cdb_db *db, unsigned slot, uint64_t *mark)
{
    uint8_t key[16], val[8];
    size_t klen = mark_key(slot, key, sizeof key), vlen;
    cdb_index ix;
    int have, found;
    cdb_status s;
    *mark = 0;
    if ((s = marks_open(db, &ix, 0, &have)) != CDB_OK || !have)
        return s;
    if ((s = cdb_index_get(&ix, key, klen, val, sizeof val, &vlen, &found)) != CDB_OK)
        return s;
    if (found) {
        if (vlen != sizeof val)
            return CDB_E_CORRUPT;
        *mark = cdb_load_u64(val, db->pager.order);
    }
    return CDB_OK;
}

/* Records the slot's mark; part of the next pager commit. */
static cdb_status mark_set(cdb_db *db, unsigned slot, uint64_t mark)
{
    uint8_t key[16], val[8];
    size_t klen = mark_key(slot, key, sizeof key);
    cdb_index ix;
    int have;
    cdb_status s;
    if ((s = marks_open(db, &ix, 1, &have)) != CDB_OK)
        return s;
    cdb_store_u64(val, mark, db->pager.order);
    return cdb_index_put(&ix, key, klen, val, sizeof val);
}

/* Before any commit that folds this session's transactions into the
 * archive: its mark moves to the last one committed (spec 5.9.2). my_mark
 * follows only once that commit has succeeded (own_mark_committed). */
static cdb_status stage_own_mark(cdb_db *db)
{
    if (db->last_tx <= db->my_mark)
        return CDB_OK;
    return mark_set(db, db->coord.me.slot, db->last_tx);
}

static void own_mark_committed(cdb_db *db)
{
    db->my_mark = db->last_tx;
}

/* -------------------------------------------------------- journal */

/* #75: wires a journal's body-compression state after it is created or opened.
 * codec_env is the database env only when it supplies an allocator (as
 * doc_codec_mem requires); compression keys off the existing cfg.doc_compress
 * with no new config field; page_size gates worth-trying. With no allocator or
 * doc_compress off the journal falls open to raw, today's behaviour. */
static void journal_setup_codec(cdb_db *db, cdb_journal *j)
{
    j->codec_env = NULL;
    if (db->env.ops != NULL && db->env.ops->alloc != NULL && db->env.ops->free != NULL)
        j->codec_env = &db->env;
    j->compress = db->cfg.doc_compress != 0;
    j->page_size = db->pager.page_size;
}

/* Creates an empty journal file at path, writes its header and syncs it.
 * The new file becomes db->journal / db->journal_st. unsealed_seq is the
 * archive committed sequence this journal's records will apply on top of
 * (spec 14.4.6 rule 3). The caller syncs the directory. */
static cdb_status new_journal(cdb_db *db, const char *path, uint64_t unsealed_seq)
{
    cdb_journal_header jh;
    cdb_status s;

    memset(&jh, 0, sizeof jh);
    jh.type_id = (uint16_t)CDB_COMPANION_MAIN_JOURNAL;
    jh.slot = db->coord.me.slot;
    memcpy(jh.db_id, db->pager.hs.record.db_id, sizeof jh.db_id);
    jh.unsealed_seq = unsealed_seq;
    jh.first_seq = 1;
    memcpy(jh.salt, db->session_salt, sizeof jh.salt);
    if ((s = env_open(db, path, CDB_ENV_CREATE, &db->journal_st)) != CDB_OK)
        return s;
    if ((s = cdb_journal_create(&db->journal, &db->journal_st, db->pager.order, &jh)) != CDB_OK)
        return s;
    journal_setup_codec(db, &db->journal);
    return cdb_storage_sync(&db->journal_st);
}

/* The slot of the open enclave whose ID is domain, or -1. */
static int enclave_index(const cdb_db *db, uint64_t domain)
{
    unsigned i;
    for (i = 0; i < sizeof(db->enclaves) / sizeof(db->enclaves[0]); i++)
        if (db->enclaves[i].in_use && db->enclaves[i].enclave_id == domain)
            return (int)i;
    return -1;
}

/* The encryption domain of store_id: an open enclave's own ID, or the
 * domain its catalog record names; 0 for the public domain. */
static uint64_t store_domain(cdb_db *db, uint64_t store_id)
{
    cdb_store_info sinfo;
    if (enclave_index(db, store_id) >= 0)
        return store_id;
    if (db->has_catalog && cdb_catalog_get_store(&db->catalog, store_id, &sinfo) == CDB_OK)
        return sinfo.domain_id;
    return 0;
}

/* The page subkey of an open domain under this session's salt, and its key
 * version; NULL when the domain is not open. */
static const uint8_t *domain_page_key(cdb_db *db, uint64_t domain, uint32_t *version)
{
    int i = enclave_index(db, domain);
    if (i < 0)
        return NULL;
    if (version != NULL)
        *version = db->enclaves[i].key_version;
    return db->enclaves[i].page_key;
}

/* CR5 (spec 1.4/4.4): stamp a page header with the store's encryption domain and
 * the domain's current key version, so cdb_pager_write encrypts the page at rest
 * (the pager's encrypt-on-write hook is gated on h->domain_id). A public store
 * (domain 0) leaves the header unchanged. A store whose domain is an enclave that
 * is not open fails closed (CDB_E_SECURITY) -- never writing enclave content in
 * the clear. Called from every page-write site of a store that may live in an
 * enclave (document pool data pages, its nibblets and its indexes). */
/* CR5: the store's encryption domain (0 = public). Exposed so a store's index
 * modules (document pool head/rev + full-text) can bind their nodes to the
 * domain for at-rest encryption. Resolved from the catalog record / enclave slot;
 * call it at the model layer, never inside a pager operation. */
uint64_t cdb_db_store_domain(cdb_db *db, uint64_t store_id)
{
    return store_domain(db, store_id);
}

int cdb_db_enclave_is_open(cdb_db *db, uint64_t enclave_id)
{
    return enclave_id != 0 && enclave_index(db, enclave_id) >= 0;
}

cdb_status cdb_db_domain_stamp(cdb_db *db, uint64_t store_id, cdb_page_header *h)
{
    uint64_t domain = store_domain(db, store_id);
    if (domain != 0) {
        uint32_t version = 0;
        if (domain_page_key(db, domain, &version) == NULL)
            return CDB_E_SECURITY;
        h->domain_id = domain;
        h->key_version = version;
    }
    return CDB_OK;
}

/* The page subkey of an open domain under salt (spec 12.2, 14.2.8): this
 * session's is kept, any other is derived from the domain key.
 * CDB_E_SECURITY when the domain is not open. */
/* The page subkey for a page of this domain written under key version key_version
 * and this salt (S1 rotation persistence). A page records the version that
 * encrypted it (spec 12.4); the subkey is derived from THAT version's raw key, so a
 * page written before a rotation still decrypts. Fast path: the current version
 * under this session's salt uses the cached page_key. A page naming a version the
 * enclave no longer holds fails closed (CDB_E_SECURITY). */
static cdb_status domain_page_key_for(cdb_db *db, uint64_t domain, uint32_t key_version,
                                      const uint8_t salt[16], uint8_t key_out[32])
{
    int i = enclave_index(db, domain);
    unsigned v;
    if (i < 0)
        return CDB_E_SECURITY;
    if (key_version == db->enclaves[i].key_version && db->has_salt
        && memcmp(salt, db->session_salt, 16) == 0) {
        memcpy(key_out, db->enclaves[i].page_key, 32);
        return CDB_OK;
    }
    for (v = 0; v < db->enclaves[i].kver_count; v++)
        if (db->enclaves[i].kver[v].version == key_version)
            return cdb_crypto_derive_subkey(db->enclaves[i].kver[v].enclave_key, CDB_SUBKEY_PAGE,
                                            salt, key_out);
    return CDB_E_SECURITY; /* the page names a key version this enclave does not hold */
}

/* The in-memory salt-table entry with this index, or NULL. */
static cdb_salt_entry *salt_at(cdb_db *db, uint16_t index)
{
    unsigned i;
    for (i = 0; i < db->salt_count; i++)
        if (db->salts[i].index == index)
            return &db->salts[i];
    return NULL;
}

/* The pager's key callback: an overlay page uses this session's salt, an
 * archive page the salt its index names. A page naming a salt the table
 * lacks is corrupt. */
static cdb_status cdb_db_domain_key_cb(void *ctx, uint64_t domain_id, uint32_t key_version,
                                       uint16_t salt_index, uint8_t key_out[32])
{
    cdb_db *db = (cdb_db *)ctx;
    const uint8_t *salt;

    if (db == NULL || key_out == NULL)
        return CDB_E_INVALID_ARG;
    if (salt_index == CDB_SALT_INDEX_FILE) {
        if (!db->has_salt)
            return CDB_E_SECURITY;
        salt = db->session_salt;
    } else {
        const cdb_salt_entry *e = salt_at(db, salt_index);
        if (e == NULL)
            return CDB_E_CORRUPT;
        salt = e->salt;
    }
    return domain_page_key_for(db, domain_id, key_version, salt, key_out);
}

/* ------------------------------------------------- session salts (14.2.8) */

#define SALT_KEY_LEN 2u
#define SALT_VAL_LEN 24u /* the salt, then the last commit that used it */

/* Opens the salt table, creating it (and recording its root in the catalog
 * root slot) when create is set. *have 0: none yet. */
static cdb_status salts_index(cdb_db *db, cdb_index *ix, int create, int *have)
{
    cdb_status s;
    *have = 0;
    if (db->pager.catroot.salt_root != 0) {
        if ((s = cdb_index_open(ix, &db->pager, db->pager.catroot.salt_root, &db->cfg.catalog_work))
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
        r.salt_root = ix->root;
        cdb_pager_set_catroot(&db->pager, &r);
    }
    *have = 1;
    return CDB_OK;
}

/* Loads the salt table as the pager's committed state holds it. Scrub marks
 * stay with the salts they were made for. Called only where no page read is
 * under way: at open and after every reload. CDB_E_OUT_OF_BUDGET for a
 * table bigger than this profile holds. */
static cdb_status load_salts(cdb_db *db)
{
    cdb_salt_entry old[CDB_SALT_TABLE_MAX];
    unsigned old_count = db->salt_count, i;
    cdb_index ix;
    cdb_index_cursor cur;
    int have, done = 0;
    cdb_status s;

    memcpy(old, db->salts, old_count * sizeof old[0]);
    db->salt_count = 0;
    if ((s = salts_index(db, &ix, 0, &have)) != CDB_OK || !have)
        return s;
    if ((s = cdb_index_seek(&cur, &ix, db->cfg.catalog_page, NULL, 0)) != CDB_OK)
        return s;
    for (;;) {
        uint8_t k[SALT_KEY_LEN], v[SALT_VAL_LEN];
        size_t klen, vlen;
        cdb_salt_entry *e;
        if ((s = cdb_index_next(&cur, k, sizeof k, &klen, v, sizeof v, &vlen, &done)) != CDB_OK)
            return s;
        if (done)
            break;
        if (klen != SALT_KEY_LEN || vlen != SALT_VAL_LEN)
            return CDB_E_CORRUPT;
        if (db->salt_count == CDB_SALT_TABLE_MAX)
            return CDB_E_OUT_OF_BUDGET;
        e = &db->salts[db->salt_count++];
        memset(e, 0, sizeof *e);
        e->index = cdb_load_u16(k, CDB_ORDER_BIG);
        memcpy(e->salt, v, 16);
        e->last_commit = cdb_load_u64(v + 16, db->pager.order);
        if (e->index == 0 || e->index == CDB_SALT_INDEX_FILE)
            return CDB_E_CORRUPT;
        for (i = 0; i < old_count; i++)
            if (old[i].index == e->index && memcmp(old[i].salt, e->salt, 16) == 0) {
                e->seen = old[i].seen;
                e->prune_before = old[i].prune_before;
                break;
            }
    }
    return CDB_OK;
}

/* The pager's salt_assign hook: this session's salt's index, adding it at
 * the lowest free index when the table lacks it. The entry reaches the
 * archive in the next commit (salts_precommit). */
static cdb_status salts_assign(void *ctx, uint16_t *index)
{
    cdb_db *db = (cdb_db *)ctx;
    unsigned i;
    uint16_t want = 1;

    if (!db->has_salt)
        return CDB_E_SECURITY;
    for (i = 0; i < db->salt_count; i++)
        if (memcmp(db->salts[i].salt, db->session_salt, 16) == 0) {
            *index = db->salts[i].index;
            return CDB_OK;
        }
    /* Re-encrypting under a newer salt to free an index is in the backlog. */
    if (db->salt_count == CDB_SALT_TABLE_MAX)
        return CDB_E_OUT_OF_BUDGET;
    for (i = 0; i < db->salt_count && db->salts[i].index == want; i++)
        want++;
    if (want == CDB_SALT_INDEX_FILE)
        return CDB_E_OUT_OF_BUDGET;
    memmove(&db->salts[i + 1u], &db->salts[i], (db->salt_count - i) * sizeof db->salts[0]);
    db->salt_count++;
    memset(&db->salts[i], 0, sizeof db->salts[i]);
    db->salts[i].index = want;
    memcpy(db->salts[i].salt, db->session_salt, 16);
    *index = want;
    return CDB_OK;
}

/* The pager's precommit hook. In the commit that writes pages under this
 * session's salt, the salt's entry records that commit. Salts a scrub pass
 * found unused leave the table, unless a commit since has used them. */
static cdb_status salts_precommit(void *ctx, uint64_t commit_seq, int salt_used)
{
    cdb_db *db = (cdb_db *)ctx;
    cdb_index ix;
    int have, found;
    unsigned i, prune = 0;
    cdb_status s;

    for (i = 0; i < db->salt_count; i++)
        if (db->salts[i].prune_before != 0)
            prune++;
    if (!salt_used && prune == 0)
        return CDB_OK;
    if ((s = salts_index(db, &ix, salt_used, &have)) != CDB_OK)
        return s;
    for (i = db->salt_count; have && i-- > 0;) {
        cdb_salt_entry *e = &db->salts[i];
        uint8_t k[SALT_KEY_LEN], v[SALT_VAL_LEN];
        size_t vlen;
        if (e->prune_before == 0)
            continue;
        if (salt_used && e->index == db->pager.salt_index) {
            e->prune_before = 0;
            continue;
        }
        cdb_store_u16(k, e->index, CDB_ORDER_BIG);
        if ((s = cdb_index_get(&ix, k, sizeof k, v, sizeof v, &vlen, &found)) != CDB_OK)
            return s;
        if (found && (vlen != SALT_VAL_LEN || memcmp(v, e->salt, 16) != 0))
            return CDB_E_CORRUPT;
        if (found && cdb_load_u64(v + 16, db->pager.order) > e->prune_before) {
            e->prune_before = 0; /* used again since the pass began */
            continue;
        }
        if (found && (s = cdb_index_delete(&ix, k, sizeof k, &found)) != CDB_OK)
            return s;
        memmove(e, e + 1, (db->salt_count - i - 1u) * sizeof *e);
        db->salt_count--;
    }
    if (salt_used) {
        cdb_salt_entry *e = salt_at(db, db->pager.salt_index);
        uint8_t k[SALT_KEY_LEN], v[SALT_VAL_LEN];
        if (e == NULL)
            return CDB_E_STATE;
        cdb_store_u16(k, e->index, CDB_ORDER_BIG);
        memcpy(v, e->salt, 16);
        cdb_store_u64(v + 16, commit_seq, db->pager.order);
        if ((s = cdb_index_put(&ix, k, sizeof k, v, sizeof v)) != CDB_OK)
            return s;
        e->last_commit = commit_seq;
    }
    return CDB_OK;
}

/* Reloads the pager's committed state and the salt table with it. */
static cdb_status pager_reload(cdb_db *db)
{
    cdb_status s = cdb_pager_reload(&db->pager);
    return s != CDB_OK ? s : load_salts(db);
}

/* Reads one record, decrypting it under its domain's key when it is
 * encrypted: the header's store field names the domain (spec 14.4.2).
 * A record that cannot be decrypted is an error, never the journal's end:
 * CDB_E_SECURITY, with *next set past it, when its domain is not open; and
 * CDB_E_SECURITY when its tag fails although another record follows it, so
 * it cannot be a torn tail (the wrong key). A failing last record is the
 * torn tail, CDB_E_CORRUPT, as for plain records. */
static cdb_status read_record(cdb_db *db, cdb_journal *j, uint64_t offset, uint8_t *buf,
                              size_t buf_size, cdb_record *r, uint64_t *next)
{
    cdb_status s;
    if (buf_size < CDB_RECORD_HEADER_SIZE)
        return CDB_E_BUFFER_TOO_SMALL;
    if ((s = cdb_storage_read(&j->st, offset, buf, CDB_RECORD_HEADER_SIZE)) != CDB_OK)
        return s;
    if (buf[0] != 0xC0u || buf[1] != 0xDEu)
        return CDB_E_CORRUPT;
    if (buf[3] & CDB_RECORD_FLAG_ENCRYPTED) {
        uint64_t after = offset + CDB_RECORD_HEADER_SIZE + (uint64_t)cdb_load_u32(buf + 4, j->order)
                         + CDB_RECORD_TRAILER_SIZE;
        uint8_t key[32], mark[2];
        /* Under the salt of the session that wrote the journal (14.2.8) and the key
         * version the record recorded (offset 40, as cdb_journal decodes it) -- S1:
         * a record written under an older enclave key version still decrypts. */
        if ((s = domain_page_key_for(db, cdb_load_u64(buf + 24, j->order),
                                     cdb_load_u32(buf + 40, j->order), j->hdr.salt, key))
            != CDB_OK) {
            *next = after;
            return s;
        }
        s = cdb_journal_read_crypto(j, offset, buf, buf_size, r, next, db->aead_alg, key);
        cdb_crypto_wipe(key, sizeof key);
        if (s == CDB_E_CORRUPT && cdb_storage_read(&j->st, after, mark, sizeof mark) == CDB_OK
            && mark[0] == 0xC0u && mark[1] == 0xDEu) {
            *next = after;
            return CDB_E_SECURITY;
        }
        return s;
    }
    return cdb_journal_read(j, offset, buf, buf_size, r, next);
}

cdb_status cdb_db_read_record(cdb_db *db, uint64_t off, cdb_record *r, uint64_t *next)
{
    return read_record(db, &db->journal, off, db->cfg.record_buf, db->cfg.record_buf_size, r, next);
}

/* Adds the dropped ordinals [from, to), at journal offsets [from_off,
 * to_off), to a transaction's n ranges (spec 14.4.9 rule 3). Every range
 * already there ends at or before `to`, so one starting at or after `from`
 * is covered by the new range, and one reaching `from` is extended.
 * CDB_E_OUT_OF_BUDGET, with d and *n unchanged, past CDB_TX_MAX_DROPS. */
static cdb_status drops_add(cdb_tx_drop *d, uint32_t *n, uint32_t from, uint32_t to,
                            uint64_t from_off, uint64_t to_off)
{
    uint32_t k = *n;
    while (k > 0 && d[k - 1u].from >= from) {
        if (d[k - 1u].from_off < from_off)
            from_off = d[k - 1u].from_off;
        k--;
    }
    if (k > 0 && d[k - 1u].to >= from) {
        d[k - 1u].to = to;
        d[k - 1u].to_off = to_off;
    } else {
        if (k == CDB_TX_MAX_DROPS)
            return CDB_E_OUT_OF_BUDGET;
        d[k].from = from;
        d[k].to = to;
        d[k].from_off = from_off;
        d[k].to_off = to_off;
        k++;
    }
    *n = k;
    return CDB_OK;
}

static int drops_has(const cdb_tx_drop *d, uint32_t n, uint32_t ord)
{
    uint32_t i;
    for (i = 0; i < n; i++)
        if (ord >= d[i].from && ord < d[i].to)
            return 1;
    return 0;
}

/* #38 convergence helpers, defined with the CRDT section below. */
static void crdt_rec_commit_one(cdb_db *db, const cdb_crdt_rec *rec);
static cdb_status crdt_stamp_commit(cdb_db *db, uint64_t counter, uint64_t record_at);

/* Advances the version vector to the replicated changes the transaction
 * that just committed applied (spec 19.4). */
static void crdt_commit_pending(cdb_db *db)
{
    uint32_t i;
    for (i = 0; i < db->n_crdt_pend; i++) {
        cdb_crdt_peer_entry pe;
        cdb_hlc h = db->crdt_pend[i].hlc;
        if (cdb_crdt_vector_get(&db->crdt_vector, h.peer_id, &pe) != CDB_OK
            || cdb_hlc_compare(h, pe.hlc) > 0)
            cdb_crdt_vector_set(&db->crdt_vector, h.peer_id, h.physical, h);
    }
    db->n_crdt_pend = 0;
    /* #38: the transaction's staged convergence records become committed. */
    for (i = 0; i < db->n_crdt_rec_pend; i++)
        crdt_rec_commit_one(db, &db->crdt_rec_pend[i]);
    db->n_crdt_rec_pend = 0;
}

int cdb_tx_dropped(const cdb_db *db, uint64_t off)
{
    uint32_t i;
    if (db == NULL || !db->in_tx)
        return 0;
    for (i = 0; i < db->tx_ndrops; i++)
        if (off >= db->tx_drops[i].from_off && off < db->tx_drops[i].to_off)
            return 1;
    return 0;
}

/* Reads transaction tx_id's records between start and end once and
 * collects the data-record ordinals its rollback records drop (spec 14.4.9).
 * A rollback record that does not match the data records before it, or a
 * transaction with too many ranges, is CDB_E_MALFORMED. */
static cdb_status collect_drops(cdb_db *db, cdb_journal *j, uint64_t tx_id, uint64_t start,
                                uint64_t end, cdb_tx_drop *d, uint32_t *n)
{
    uint64_t off = start;
    uint32_t data = 0;
    *n = 0;
    while (off < end) {
        cdb_record r;
        uint64_t next;
        cdb_status s =
            read_record(db, j, off, db->cfg.record_buf, db->cfg.record_buf_size, &r, &next);
        if (s != CDB_OK)
            return s;
        if (r.tx_id == tx_id && r.kind == CDB_RECORD_DATA) {
            data++;
        } else if (r.tx_id == tx_id && r.kind == CDB_RECORD_ROLLBACK) {
            uint32_t p, before;
            if (r.payload_len != CDB_ROLLBACK_PAYLOAD_SIZE)
                return CDB_E_MALFORMED;
            p = cdb_load_u32(r.payload, j->order);
            before = cdb_load_u32(r.payload + 4, j->order);
            if (before != data || p >= before)
                return CDB_E_MALFORMED;
            if (drops_add(d, n, p, before, 0, 0) != CDB_OK)
                return CDB_E_MALFORMED;
        }
        off = next;
    }
    return CDB_OK;
}

/* #60 B1 populate: the bounded accumulator merge_journals uses to gather the
 * write-set keys of every transaction a reconcile folds into the archive, so
 * they can be appended to the reconciled-write-set ring tagged with the new
 * committed_seq (ADR-0004). Collection is reused from apply_range's existing
 * record walk (no second pass). Fail-closed overflow: a reconcile whose write
 * set exceeds the accumulator sets .overflow, and publish then raises the ring's
 * floor past the new seq so no straddle over it is ever proven covered (a missed
 * key could otherwise be a silent reconciled-overlap -- the #33 loss class). */
#define WS_RING_ACC_CAP 128u

struct ws_ring_acc {
    int active;   /* 0 disables collection (recovery/self-apply, or ring inactive) */
    int overflow; /* a single reconcile's write set exceeded the accumulator */
    size_t n;
    cdb_wsring_key keys[WS_RING_ACC_CAP];
};

/* Maps one folded data/write-key record to a ring key and adds it. Data records
 * carry a (store, entry) key; write-key records carry a (store, key_tag) hash
 * key (its 8-byte payload, little-endian, as in ws_from_record). Other records
 * contribute nothing. */
static void ws_ring_acc_add(struct ws_ring_acc *acc, const cdb_record *r)
{
    cdb_wsring_key k;
    if (acc == NULL || !acc->active || acc->overflow)
        return;
    if (r->kind == CDB_RECORD_DATA) {
        k.store = r->store_id;
        k.entry = r->entry_id;
        k.key_tag = 0;
        k.kind = CDB_WSRING_KIND_DATA;
    } else if (r->kind == CDB_RECORD_WRITE_KEY && r->payload_len == CDB_WRITE_KEY_PAYLOAD_SIZE) {
        k.store = r->store_id;
        k.entry = 0;
        k.key_tag = cdb_load_u64(r->payload, CDB_ORDER_LITTLE);
        k.kind = CDB_WSRING_KIND_KEYHASH;
    } else {
        return;
    }
    if (acc->n >= WS_RING_ACC_CAP) {
        acc->overflow = 1; /* fail-closed: handled by raising the ring floor */
        return;
    }
    acc->keys[acc->n++] = k;
}

/* Applies the data records of transaction tx_id found between start and end.
 * Used both by a live commit and by recovery, so both run exactly the same
 * code on exactly the same bytes. Each data record's payload is one op byte
 * (CDB_OP_*) followed by the model-specific data (spec 14.4.5). With
 * rollbacks (the commit record's flag), the records rollback records dropped
 * are skipped (spec 14.4.9). Reads into cfg.record_buf, so the delta's data
 * pointer is only valid during the apply call.
 *
 * #60 B1: when acc is non-NULL and active, each folded record's write-set key is
 * collected for the reconciled-write-set ring (dropped data records are excluded,
 * matching what is actually folded; write-key records are never dropped). */
static cdb_status apply_range(cdb_db *db, cdb_journal *j, uint64_t tx_id, uint64_t start,
                              uint64_t end, uint64_t commit_number, int rollbacks,
                              struct ws_ring_acc *acc)
{
    cdb_tx_drop drops[CDB_TX_MAX_DROPS];
    uint32_t ndrops = 0, ord = 0;
    uint64_t off = start;
    cdb_status s;
    if (rollbacks && (s = collect_drops(db, j, tx_id, start, end, drops, &ndrops)) != CDB_OK)
        return s;
    while (off < end) {
        cdb_record r;
        uint64_t next;
        if ((s = read_record(db, j, off, db->cfg.record_buf, db->cfg.record_buf_size, &r, &next))
            != CDB_OK)
            return s;
        if (r.kind == CDB_RECORD_DATA && r.tx_id == tx_id && drops_has(drops, ndrops, ord++)) {
            off = next;
            continue; /* dropped by a rollback: not folded, not collected */
        }
        if (r.kind == CDB_RECORD_DATA && r.tx_id == tx_id) {
            cdb_delta d;
            if (r.payload_len < 1)
                return CDB_E_MALFORMED;
            d.store_id = r.store_id;
            d.entry_id = r.entry_id;
            d.op = r.payload[0];
            d.data = r.payload + 1;
            d.len = r.payload_len - 1u;
            d.commit_number = commit_number;
            /* #65: thread the stored writer's principal through to the apply so
             * replay keeps the original attribution (apply_change). */
            d.principal = r.principal;
            d.has_principal = (r.flags & CDB_RECORD_FLAG_PRINCIPAL) != 0;
            d.key_version = r.key_version; /* S1: the version that encrypted this change */
            if ((s = db->cfg.apply(db->cfg.apply_ctx, &db->pager, &d)) != CDB_OK)
                return s;
            ws_ring_acc_add(acc, &r);
        } else if (r.kind == CDB_RECORD_WRITE_KEY && r.tx_id == tx_id) {
            ws_ring_acc_add(acc, &r); /* write-set hash key (never dropped, rule 7) */
        }
        off = next;
    }
    return CDB_OK;
}

/* -------------------------------------------------------- recovery */

/* Renames a journal to <name>.stray so it is kept for inspection but never
 * applied (spec 14.4.6 rule 3), and syncs the directory so the rename is
 * durable. Returns CDB_OK: the caller decides whether that is acceptable
 * (it is not, unless the operator passed CDB_DB_ACCEPT_LOSS). */
static cdb_status set_aside(cdb_db *db, const char *path)
{
    char stray[CDB_DB_PATH_MAX + 8];
    cdb_status s;
    snprintf(stray, sizeof stray, "%s.stray", path);
    if ((s = db->env.ops->rename(db->env.ctx, path, stray)) != CDB_OK)
        return s;
    db->set_aside = 1;
    return env_sync_dir(db, db->workdir);
}

/* Opens slot's journal as db->rj and checks its header. */
static cdb_status open_journal(cdb_db *db, unsigned slot)
{
    char path[CDB_DB_PATH_MAX];
    cdb_status s;
    journal_paths(db, slot, path, NULL);
    if ((s = env_open(db, path, 0, &db->rj_st)) != CDB_OK)
        return s;
    if ((s = cdb_journal_open(&db->rj, &db->rj_st, db->pager.order)) != CDB_OK)
        cdb_storage_close(&db->rj_st);
    else
        journal_setup_codec(db,
                            &db->rj); /* #75: enable body (de)compression on the recovery journal */
    return s;
}

/* Whether this process can adopt slot's journal (spec 5.9.5, 14.4.7 rule 9):
 * no record in it belongs to a domain this process has not opened, since
 * rotation must re-encrypt every record under this session's salt. At open
 * no enclave is open yet, so any encrypted record rules the slot out; its
 * journal waits for the baton holder or for a process that can. Records
 * already merged count too: the marks cannot be read before the catalog. */
static int journal_adoptable(void *arg, unsigned slot)
{
    cdb_db *db = (cdb_db *)arg;
    uint64_t off = CDB_JOURNAL_HEADER_SIZE;
    cdb_status s;
    if (open_journal(db, slot) != CDB_OK)
        return 1; /* none, or set aside as damaged at adoption */
    for (;;) {
        cdb_record r;
        uint64_t next;
        s = read_record(db, &db->rj, off, db->cfg.record_buf, db->cfg.record_buf_size, &r, &next);
        if (s != CDB_OK)
            break;
        off = next;
    }
    cdb_storage_close(&db->rj_st);
    return s != CDB_E_SECURITY;
}

/* One slot's journal while recovery or reconciliation merges them (spec
 * 5.9.1, 14.4.7 rule 5). */
struct jcursor {
    unsigned slot;
    int dead_slot;     /* a dead peer's slot file exists and should be removed */
    int has_journal;   /* main.<slot>.cdb exists */
    uint64_t dead_hwm; /* tx_hwm from a dead peer's slot file */
    uint64_t mark;     /* the slot's transactions through this counter are in the archive */
    uint64_t off;      /* where the scan resumes */
    uint64_t top;      /* highest counter of a committed transaction seen */
    uint64_t unsealed; /* the archive state the journal was started from */
    int have;          /* there is a next transaction to apply: */
    uint64_t stamp, counter, tx_id, start, commit_at;
    int rollbacks;       /* its commit record says it holds rollback records (14.4.9) */
    int deferred;        /* stopped at a record this process cannot decrypt: the rest
                            waits, pending, for a process that can (spec 5.9.5) */
    uint64_t dropped_tx; /* with CDB_DB_DROP_UNREADABLE: the transaction given up instead */
    cdb_journal *kept;   /* a live writer's journal, held open: it may replace the file at any
                            time, and the offsets above are only good in this one */
};

/* The merge order (spec 5.9.2): stamp, then slot, then counter. */
static int goes_first(const struct jcursor *a, const struct jcursor *b)
{
    if (a->stamp != b->stamp)
        return a->stamp < b->stamp;
    if (a->slot != b->slot)
        return a->slot < b->slot;
    return a->counter < b->counter;
}

/* Sub-operation markers for redacted governance audit payloads (spec 12.7).
 * Only this 1-byte marker (or, for SCHEMA, the new version number) is logged —
 * never key material, schema bodies, or PII. */
#define CDB_GOV_SUBOP_MASTER_KEY 1u
#define CDB_GOV_SUBOP_BATON_ACQUIRE 1u
#define CDB_GOV_SUBOP_REVISION 1u

/* Emits a redacted governance audit event (KEY_OP / BATON, spec 12.7).
 *
 * Emit scope (F1, #37 review): fires whenever the audit log is persistable
 * (has_catalog), attributed to the active principal when one is registered and
 * to principal_id=0 (unattributed) otherwise — mirroring the COLLISION emit
 * (cdb_ts.c), which logs unconditionally with principal 0. A governance-mode
 * database with a master key but no registered principal MUST still record
 * master-key rotation, schema change and baton handoff; gating the whole
 * emission on has_identity would fail open (silently unaudited), reopening the
 * exact gap #37 closes (OWASP A09). Signing already degrades gracefully when no
 * identity is present (cdb_audit.c signs only when has_identity). Best-effort: a
 * failed audit append must never fail or undo the primary governance operation. */
static void db_governance_audit(cdb_db *db, uint16_t event_type, uint64_t store_id,
                                uint64_t entity_id, uint8_t subop)
{
    uint8_t pay[1];
    uint32_t principal;
    if (!db->has_catalog)
        return;
    principal = db->has_identity ? (uint32_t)db->active_identity.principal_id : 0u;
    pay[0] = subop;
    (void)cdb_audit_log(db, event_type, principal, store_id, entity_id, pay, sizeof pay);
}

/* FR2 (spec 12.5): verify a commit record's signature before its transaction
 * is applied on any read path (recovery, replay, merge). When the signing
 * policy requires signed revisions and an identity is active, a commit MUST
 * carry a valid ECDSA signature over sha256 of its first 32 payload bytes; a
 * missing, stripped, or tampered signature fails closed with CDB_E_SECURITY.
 * Complete mediation: signatures are checked where they are consumed, not only
 * written. Under any other policy verification is not forced, so an unsigned
 * commit under an unsigned policy is never falsely rejected (AC4). */
static cdb_status verify_commit_sig(cdb_db *db, const cdb_record *r)
{
    uint16_t sig_len;
    uint8_t h[32];

    if (db->signing_policy != CDB_SIGN_EVERY_REVISION || !db->has_identity)
        return CDB_OK;
    if (r->payload_len < CDB_COMMIT_PAYLOAD_SIZE)
        return CDB_E_SECURITY;
    sig_len = cdb_load_u16(r->payload + 32, db->pager.order);
    if (sig_len < CDB_SIG_TAG_SIZE
        || r->payload_len < (uint32_t)CDB_COMMIT_PAYLOAD_SIZE + sig_len)
        return CDB_E_SECURITY; /* missing/stripped signature under an active policy */
    if (cdb_crypto_sha256(r->payload, 32, h) != CDB_OK)
        return CDB_E_SECURITY;
    if (cdb_identity_verify(db->active_identity.public_key, h, 32,
                            r->payload + CDB_COMMIT_PAYLOAD_SIZE, sig_len)
        != CDB_OK)
        return CDB_E_SECURITY;
    return CDB_OK;
}

static void cursor_close(struct jcursor *c)
{
    if (c->kept != NULL)
        cdb_storage_close(&c->kept->st);
    c->kept = NULL;
}

/* Moves the cursor to its journal's next committed transaction above the
 * slot's mark (c->have is 0 when there is none), noting the highest
 * committed counter on the way.
 *
 * The scan relies on one process running one transaction at a time, so a
 * transaction's data records are contiguous: a data record with a new
 * transaction ID starts a new run, and the commit record that follows ends
 * it. A run with no commit record (an abort, or a crash before commit) is
 * never applied. The first record that fails verification ends the journal
 * (spec 3.3). */
static cdb_status scan_next(cdb_db *db, struct jcursor *c)
{
    uint64_t off = c->off, start = 0, cur = 0;
    cdb_journal *j = c->kept != NULL ? c->kept : &db->rj;
    cdb_status s;

    c->have = 0;
    if (c->kept == NULL && (s = open_journal(db, c->slot)) != CDB_OK)
        return s;
    for (;;) {
        cdb_record r;
        uint64_t next;
        if ((s = read_record(db, j, off, db->cfg.record_buf, db->cfg.record_buf_size, &r, &next))
            != CDB_OK) {
            /* The operator gave such records up: only the transaction that
             * holds one is dropped, and the rest merges (spec 5.9.1). */
            if (s == CDB_E_SECURITY && (db->cfg.flags & CDB_DB_DROP_UNREADABLE)) {
                c->dropped_tx = cdb_load_u64(db->cfg.record_buf + 16, j->order);
                if (cur == c->dropped_tx)
                    cur = 0;
                off = next;
                continue;
            }
            /* Not the end: what follows waits for a process with the key,
             * from the start of the transaction it belongs to. */
            if (s == CDB_E_SECURITY) {
                c->deferred = 1;
                c->have = 0;
                c->off = cur != 0 ? start : off;
                if (c->kept == NULL)
                    cdb_storage_close(&db->rj_st);
                return CDB_OK;
            }
            break;
        }
        if (c->dropped_tx != 0 && r.tx_id == c->dropped_tx) {
            off = next;
            continue;
        }
        if ((r.kind == CDB_RECORD_DATA || r.kind == CDB_RECORD_WRITE_KEY) && r.tx_id != cur) {
            cur = r.tx_id;
            start = off;
        } else if (r.kind == CDB_RECORD_ABORT) {
            cur = 0;
        } else if (r.kind == CDB_RECORD_COMMIT) {
            cdb_commit_info ci;
            uint64_t counter = r.tx_id & TX_COUNTER_MASK;
            int ours = r.tx_id == cur && (r.tx_id >> 48) == c->slot;
            cur = 0;
            if (cdb_commit_decode(&r, &ci, db->pager.order) != CDB_OK)
                break;
            if (ours && counter > c->top)
                c->top = counter;
            if (ours && counter > c->mark) {
                if ((s = verify_commit_sig(db, &r)) != CDB_OK)
                    return s;
                c->have = 1;
                c->stamp = ci.timestamp;
                c->counter = counter;
                c->tx_id = r.tx_id;
                c->start = start;
                c->commit_at = off;
                c->rollbacks = (r.flags & CDB_RECORD_FLAG_ROLLBACKS) != 0;
                off = next;
                break;
            }
        }
        off = next;
    }
    c->off = off;
    if (c->kept == NULL)
        cdb_storage_close(&db->rj_st);
    return CDB_OK;
}

/* Finds slot's journal, if there is one, and readies a cursor on it: a
 * damaged or foreign journal, or one whose next transaction would need an
 * archive state newer than this one, is set aside instead. *usable is 1 when
 * the cursor is ready. */
/* gone: the slot has no live writer. keep: where to hold the journal open
 * while the cursor has a transaction to apply (c->kept), or NULL when no
 * other process can replace the file. */
static cdb_status cursor_open(cdb_db *db, unsigned slot, int gone, cdb_journal *keep,
                              struct jcursor *c, int *usable)
{
    char path[CDB_DB_PATH_MAX], tmp[CDB_DB_PATH_MAX];
    int exists, foreign;
    cdb_status s;

    *usable = 0;
    memset(c, 0, sizeof *c);
    c->slot = slot;
    journal_paths(db, slot, path, tmp);
    /* A .new journal on a slot with no live writer is left only by a crash
     * during rotation, before the rename; the old journal was still the real
     * one, so it is discarded. */
    if (gone) {
        if ((s = env_exists(db, tmp, &exists)) != CDB_OK)
            return s;
        if (exists && (s = env_remove(db, tmp)) != CDB_OK)
            return s;
    }
    if ((s = env_exists(db, path, &exists)) != CDB_OK || !exists)
        return s;
    s = open_journal(db, slot);
    if (s == CDB_E_CORRUPT || s == CDB_E_UNSUPPORTED || s == CDB_E_MALFORMED)
        return set_aside(db, path); /* unreadable (spec 1.12.2) */
    if (s != CDB_OK)
        return s;
    foreign =
        memcmp(db->rj.hdr.db_id, db->pager.hs.record.db_id, 16) != 0 || db->rj.hdr.slot != slot;
    c->unsealed = db->rj.hdr.unsealed_seq;
    c->off = CDB_JOURNAL_HEADER_SIZE;
    if (keep != NULL && !foreign) {
        *keep = db->rj;
        c->kept = keep;
        memset(&db->rj_st, 0, sizeof db->rj_st); /* closed through c->kept */
    } else {
        cdb_storage_close(&db->rj_st);
    }
    if (foreign)
        return set_aside(db, path); /* another database's, or another slot's */
    if ((s = mark_get(db, slot, &c->mark)) != CDB_OK || (s = scan_next(db, c)) != CDB_OK) {
        cursor_close(c);
        return s;
    }
    if (!c->have)
        cursor_close(c);
    /* Its transactions apply only onto the archive state it was started
     * from, or a later one that other slots' reconciliations made (spec
     * 14.4.6 rule 3, 14.4.7). Nothing to apply: no state is needed. */
    if (c->have && c->unsealed > db->pager.hs.record.committed_seq)
        return set_aside(db, path);
    c->has_journal = 1;
    *usable = 1;
    return CDB_OK;
}

/* Publishes the archive commit the pager is reading from (spec 5.9.7),
 * then re-reads the header to be sure no commit moved past it before the
 * pin was visible. */
/* Publishes the sequence this process's readers use (spec 5.9.7), held at
 * or below the oldest archive an accelerator mirror reflects, so the change
 * log it must catch up from is not trimmed meanwhile (spec 18.12). A lower
 * pin only keeps more pages from reuse. */
static cdb_status publish_pin(cdb_db *db, uint64_t seq)
{
    uint64_t floor = cdb_vec_accel_floor(db);
    return cdb_coord_publish_pin(&db->coord, floor < seq ? floor : seq);
}

static cdb_status pin_archive(cdb_db *db)
{
    for (;;) {
        cdb_header_state hs;
        uint64_t seq;
        cdb_status s;
        if ((s = cdb_header_open(&db->archive_st, &hs)) != CDB_OK)
            return s;
        if (hs.record.committed_seq != db->pager.hs.record.committed_seq
            && (s = pager_reload(db)) != CDB_OK)
            return s;
        seq = db->pager.hs.record.committed_seq;
        if ((s = publish_pin(db, seq)) != CDB_OK)
            return s;
        if ((s = cdb_header_open(&db->archive_st, &hs)) != CDB_OK)
            return s;
        if (hs.record.committed_seq == seq)
            return CDB_OK;
    }
}

/* Checks the baton fence and updates the pager's reuse floor from the
 * others' published reader pins (spec 5.9.7, 5.9.8). */
static cdb_status fence_and_pins(cdb_db *db)
{
    cdb_status s;
    if ((s = cdb_coord_baton_fence(&db->coord)) != CDB_OK)
        return s;
    cdb_pager_set_reuse_below(&db->pager, db->coord.min_pin);
    db->pins_seq = db->pager.hs.record.committed_seq;
    return CDB_OK;
}

/* Raises each store's catalog entry-ID counter past every block listed by
 * any slot (spec 5.9.3). */
static cdb_status raise_block_counters(cdb_db *db)
{
    unsigned sl, i;
    cdb_status s;
    if (!db->has_catalog)
        return CDB_OK;
    for (sl = 0; sl < db->coord.hi; sl++) {
        cdb_coord_rec r;
        int valid = 0;
        if (sl == db->coord.me.slot) {
            r = db->coord.me;
            valid = 1;
        } else if (!cdb_coord_slot_listed(&db->coord, sl)) {
            continue; /* only listed slots hold ranges -- no open storm (ADR-0013 C2) */
        } else if ((s = cdb_coord_read_slot(&db->coord, sl, &r, &valid)) != CDB_OK) {
            return s;
        }
        if (!valid)
            continue;
        for (i = 0; i < r.nranges; i++) {
            uint64_t store = r.ranges[i].store;
            uint64_t end = r.ranges[i].start_id + r.ranges[i].count;
            cdb_store_info info;
            s = cdb_catalog_get_store(&db->catalog, store, &info);
            if (s == CDB_E_NOT_FOUND || (s == CDB_OK && (info.flags & CDB_STORE_DROPPED)))
                continue;
            if (s != CDB_OK)
                return s;
            if (info.next_entry_id < end
                && (s = cdb_catalog_stage_next_entry(&db->catalog, store, end)) != CDB_OK)
                return s;
        }
    }
    return CDB_OK;
}

/* Drops any held range from this slot's table whose store was dropped or whose
 * catalog counter is now at or past the range's end (spec 5.9.3; ADR-0013 C1).
 * A range is only released whole here: the reconcile path raises every store's
 * counter to each held range's end (raise_block_counters) before this runs, so
 * a reconciled range is fully past its end. */
static cdb_status prune_held_blocks(cdb_db *db)
{
    unsigned i = 0;
    cdb_status s;
    if (!db->has_catalog)
        return CDB_OK;
    while (i < db->coord.me.nranges) {
        uint64_t store = db->coord.me.ranges[i].store;
        uint64_t start = db->coord.me.ranges[i].start_id;
        uint64_t count = db->coord.me.ranges[i].count;
        cdb_store_info info;
        s = cdb_catalog_get_store(&db->catalog, store, &info);
        if (s == CDB_E_NOT_FOUND || (s == CDB_OK && (info.flags & CDB_STORE_DROPPED))
            || (s == CDB_OK && info.next_entry_id >= start
                && info.next_entry_id - start >= count)) {
            if ((s = cdb_coord_release_range(&db->coord, store, start, count)) != CDB_OK)
                return s;
            continue;
        }
        if (s != CDB_OK)
            return s;
        i++;
    }
    return CDB_OK;
}

/* Gives back the unused rest of held blocks. After a reconciliation with no
 * transaction open, the catalog records every entry ID this process has
 * used, so a block whose used part the catalog already covers can be
 * dropped with its in-memory range: no one has used the IDs left in it, and
 * the store's next claim starts from the catalog counter (spec 5.9.3).
 * Without this, a process that writes a few entries into each of more than
 * CDB_COORD_MAX_BLOCKS stores could not continue until it closed. */
static cdb_status release_held_blocks(cdb_db *db)
{
    unsigned i = 0;
    cdb_status s;
    if (!db->has_catalog || db->in_tx)
        return CDB_OK;
    while (i < db->nid_ranges) {
        uint64_t store = db->id_ranges[i].store;
        uint64_t first = db->id_ranges[i].end - CDB_COORD_ID_BLOCK; /* block start */
        uint64_t used_to = db->id_ranges[i].next;                   /* IDs handed out */
        cdb_store_info info;
        if ((s = cdb_catalog_get_store(&db->catalog, store, &info)) != CDB_OK
            && s != CDB_E_NOT_FOUND)
            return s;
        if (s == CDB_OK && info.next_entry_id < used_to) {
            i++; /* used part not recorded yet: keep the block */
            continue;
        }
        /* The used part is recorded (or the store is gone): give back the whole
         * block's coord range, including the unused tail, and drop the in-memory
         * range. A distinct-store block is a whole range (no split). */
        if ((s = cdb_coord_release_range(&db->coord, store, first, CDB_COORD_ID_BLOCK)) != CDB_OK)
            return s;
        db->id_ranges[i] = db->id_ranges[--db->nid_ranges];
    }
    return CDB_OK;
}

/* #60 B1: the reconciled-write-set ring is populated and consulted only for the
 * plain archive layout. An encrypted (AEAD) or tamper-evident (governance)
 * archive would need the ring page sealed like every other page to stay
 * confidential and forgery-resistant; until then those layouts take the
 * conservative gate (absent ring -> reject), which is fail-closed and
 * no-worse-than-current. */
static int wsring_active(const cdb_db *db)
{
    return db->pager.aead_alg == CDB_AEAD_NONE
           && !(db->pager.hs.record.layout_flags & CDB_LAYOUT_GOVERNANCE);
}

/* #60 B1 populate: builds the ring image for the reconcile about to commit (new
 * committed_seq = current + 1, tagging seq) and publishes it as a pinned archive
 * page. Best-effort by contract: any failure leaves the previous anchor in
 * place, so the ring's top_seq merely lags the new committed_seq and a straddling
 * committer takes the conservative reject (fail-closed, never a false allow).
 *
 * Builds in the pager scratch page, which is free at the call site (after the
 * marks/journal-slot writes, before fence_and_pins). The write is made durable
 * by the subsequent cdb_pager_commit's step-1 barrier before committed_seq is
 * raised (publish-after-sync, FR4). Sentinels use an unrepresentable-as-user
 * (store, entry) key, so a primed-floor sentinel can never false-match a real
 * write-set key. */
static void wsring_publish_reconcile(cdb_db *db, const struct ws_ring_acc *acc)
{
    uint8_t *ring = db->pager.scratch;
    size_t rlen = db->pager.page_size;
    cdb_byte_order order = db->pager.order;
    uint64_t seq = db->pager.hs.record.committed_seq + 1u;
    cdb_wsring_key sentinel;
    uint32_t cap = 0, i;
    size_t got = 0;

    sentinel.store = UINT64_MAX;
    sentinel.entry = UINT64_MAX;
    sentinel.key_tag = UINT64_MAX;
    sentinel.kind = CDB_WSRING_KIND_DATA;

    if (acc->overflow) {
        /* Incomplete write set -> the ring must prove NOTHING about this seq: a
         * fresh ring plus (cap+1) sentinels at seq evicts everything and raises
         * floor_seq to seq, so covers((<seq), ...) fails and no straddle over
         * this uncertain reconcile is ever admitted (#33 no-silent-loss). */
        if (cdb_wsring_format(ring, rlen, order, &cap) != CDB_OK || cap == 0)
            return;
        for (i = 0; i <= cap; i++)
            if (cdb_wsring_append(ring, rlen, order, seq, &sentinel, 1) != CDB_OK)
                return;
        (void)cdb_pager_wsring_publish(&db->pager, ring, rlen);
        return;
    }

    if (cdb_pager_read_wsring_region(&db->pager, &db->archive_st, &db->pager.hs, ring, rlen, &got)
            == CDB_OK
        && got == rlen) {
        /* Continue the committed ring (its floor was set honestly at creation):
         * append this reconcile's keys, or just advance the frontier to seq. */
        cdb_status s = acc->n > 0 ? cdb_wsring_append(ring, rlen, order, seq, acc->keys, acc->n)
                                  : cdb_wsring_append(ring, rlen, order, seq, NULL, 0);
        if (s != CDB_OK)
            return; /* old ring unusable -> leave anchor: top lags -> reject */
        (void)cdb_pager_wsring_publish(&db->pager, ring, rlen);
        return;
    }

    /* Fresh ring. Prime floor_seq to seq-1 so it honestly covers only from its
     * own inception, never reconciles that predate it (retrofit / lost ring):
     * fill with (seq-1)-tagged sentinels, then append this reconcile's keys at
     * seq, which evict the sentinels and raise floor_seq to seq-1 -- the ring
     * then covers exactly (seq-1, seq] with this reconcile's write set. */
    if (cdb_wsring_format(ring, rlen, order, &cap) != CDB_OK || cap == 0)
        return;
    for (i = 0; i < cap; i++)
        if (cdb_wsring_append(ring, rlen, order, seq - 1u, &sentinel, 1) != CDB_OK)
            return;
    if (acc->n > 0) {
        if (cdb_wsring_append(ring, rlen, order, seq, acc->keys, acc->n) != CDB_OK)
            return;
    } else if (cdb_wsring_append(ring, rlen, order, seq, &sentinel, 1) != CDB_OK) {
        return; /* no keys this reconcile: one sentinel at seq advances top, floor=seq-1 */
    }
    (void)cdb_pager_wsring_publish(&db->pager, ring, rlen);
}

/* Merges every slot's committed transactions above its mark onto the
 * archive in (stamp, slot, counter) order and commits them with the new
 * marks (spec 5.9.1, 5.9.2, 14.4.7 rules 5 and 7). Other slots' files stay:
 * only a coordinator that holds every slot (cdb_coord_hold_all), at
 * recovery or as the last to close, removes them once they are folded in
 * (5.9.5). keep_in_use is 0 at recovery and when the last live process
 * closes, 1 otherwise. */
/* The most journal-bearing slots one merge folds in at once (ADR-0013 C2).
 * The slot count is now dynamic, but a single reconcile only ever has a handful
 * of live/dead journal slots; this bounds the fixed cursor array so no VLA or
 * heap is needed on the merge path, and more than this fails closed. */
#define CDB_DB_MERGE_CURSORS 64u

/* Which slots have a journal file (main.<s>.cdb) in the working directory
 * (ADR-0013 C2): a crashed or pending session's journal can outlive its coord
 * slot file, so the merge enumerates journals directly, not just coord slots,
 * and still opens only the files that exist (no 0..cap storm). */
struct journal_scan {
    uint8_t *bm;  /* bit s: main.<s>.cdb exists */
    unsigned cap; /* bits in bm (the sized slot count) */
    unsigned hi;  /* one past the highest journal slot seen */
};

static int on_journal_name(void *arg, const char *name)
{
    struct journal_scan *j = (struct journal_scan *)arg;
    static const char pre[] = "main.", suf[] = ".cdb";
    size_t len = strlen(name), plen = sizeof pre - 1, slen = sizeof suf - 1, dn, i;
    unsigned v = 0;
    if (len <= plen + slen || memcmp(name, pre, plen) != 0
        || memcmp(name + len - slen, suf, slen) != 0)
        return 0; /* not main.<n>.cdb (rotation .new is .cdb.new -> rejected) */
    dn = len - plen - slen;
    if (dn < 1 || dn > 5 || (dn > 1 && name[plen] == '0'))
        return 0;
    for (i = 0; i < dn; i++) {
        char ch = name[plen + i];
        if (ch < '0' || ch > '9')
            return 0;
        v = v * 10u + (unsigned)(ch - '0');
    }
    if (v >= j->cap)
        return 0; /* outside the sized slot range */
    if (v + 1u > j->hi)
        j->hi = v + 1u;
    j->bm[v >> 3] |= (uint8_t)(1u << (v & 7u));
    return 0;
}

/* Live writers' journals one merge takes: each stays open until the merge is
 * done, and the environment allows few open files. The rest wait for the next
 * merge. One more is opened to see whether it holds anything. */
#define CDB_DB_MERGE_LIVE 6u

/* What a merge holds, given back however it ends. */
struct merge_holds {
    uint8_t slots[(CDB_COORD_SLOTS_MAX + 7u) / 8u]; /* bit s: slot s's lock */
    uint8_t made[(CDB_COORD_SLOTS_MAX + 7u) / 8u];  /* bit s: and the lock made its file */
    cdb_journal live[CDB_DB_MERGE_LIVE + 1u];
};

static cdb_status merge_held(cdb_db *db, int keep_in_use, struct jcursor *cur,
                             struct merge_holds *h);

static cdb_status merge_journals(cdb_db *db, int keep_in_use)
{
    struct jcursor cur[CDB_DB_MERGE_CURSORS];
    struct merge_holds h;
    cdb_status s;
    unsigned i;
    memset(cur, 0, sizeof cur);
    memset(&h, 0, sizeof h);
    s = merge_held(db, keep_in_use, cur, &h);
    for (i = 0; i < CDB_DB_MERGE_CURSORS; i++)
        cursor_close(&cur[i]);
    for (i = 0; i < db->coord.nslots; i++)
        if (((unsigned)h.slots[i >> 3] >> (i & 7u)) & 1u)
            cdb_coord_release_slot(&db->coord, i,
                                   (int)(((unsigned)h.made[i >> 3] >> (i & 7u)) & 1u));
    return s;
}

static cdb_status merge_held(cdb_db *db, int keep_in_use, struct jcursor *cur,
                             struct merge_holds *h)
{
    uint8_t jbm[(CDB_COORD_SLOTS_MAX + 7u) / 8u]; /* bounded, stack: journal slots */
    struct journal_scan js;
    int in_use = (journal_slot(db)->state & COMPANION_IN_USE) != 0;
    int recovering = !keep_in_use && db->journal_st.ops == NULL;
    int exists, usable, marks_moved = 0, has_blocks = 0, removed = 0;
    uint64_t base_wm = watermark_of(db);
    unsigned n = 0, nlive = 0, k, slot, i, merge_hi;
    struct ws_ring_acc ws_acc; /* #60 B1: folded write-set keys for the ring */
    cdb_status s;

    ws_acc.active = wsring_active(db);
    ws_acc.overflow = 0;
    ws_acc.n = 0;
    /* Refresh which slots have a coord file, and which have a journal file, so
     * the loop reads only slots that exist and runs to hi, never 0..cap
     * (ADR-0013 C2: no open storm) -- without dropping a journal whose coord
     * slot file is already gone. */
    if ((s = cdb_coord_relist(&db->coord)) != CDB_OK)
        return s;
    js.bm = jbm;
    js.cap = db->coord.nslots;
    js.hi = 0;
    memset(jbm, 0, ((size_t)db->coord.nslots + 7u) / 8u);
    if (db->env.ops->list != NULL
        && (s = db->env.ops->list(db->env.ctx, db->workdir, on_journal_name, &js)) != CDB_OK)
        return s;
    merge_hi = db->coord.hi > js.hi ? db->coord.hi : js.hi;
    db->applied = base_wm;
    for (k = 0; k < merge_hi; k++) {
        cdb_coord_rec srec;
        int svalid = 0, slot_in_use = 0;
        int dead, has_journal;
        /* Each merge starts at another slot, so none always waits when there
         * are more live writers than one merge takes. */
        slot = (unsigned)((k + base_wm) % merge_hi);
        has_journal = (int)((unsigned)(jbm[slot >> 3] >> (slot & 7u)) & 1u);
        if (slot != db->coord.me.slot && !cdb_coord_slot_listed(&db->coord, slot) && !has_journal)
            continue; /* no coord file and no journal: nothing to merge, and no open for it */
        if (n == CDB_DB_MERGE_CURSORS)
            return CDB_E_OUT_OF_BUDGET; /* more journal slots than one merge folds */
        dead = slot != db->coord.me.slot && !db->coord.peers[slot].live;
        /* A dead slot is merged under its lock, taken before anything of it is
         * read, so no process takes it over meanwhile (spec 5.9.5). */
        if (slot != db->coord.me.slot && db->coord.use_locks && db->coord.held[slot] == NULL) {
            int listed = cdb_coord_slot_listed(&db->coord, slot);
            if ((s = cdb_coord_hold_slot(&db->coord, slot, &dead)) != CDB_OK)
                return s;
            if (dead) {
                h->slots[slot >> 3] |= (uint8_t)(1u << (slot & 7u));
                if (!listed)
                    h->made[slot >> 3] |= (uint8_t)(1u << (slot & 7u));
            }
        }
        if (slot == db->coord.me.slot) {
            srec = db->coord.me;
            svalid = 1;
            slot_in_use = db->journal_st.ops != NULL
                          || (!recovering && (srec.flags & CDB_COORD_JOURNAL) != 0);
        } else {
            if ((s = cdb_coord_read_slot(&db->coord, slot, &srec, &svalid)) != CDB_OK)
                return s;
            slot_in_use = svalid && (srec.flags & CDB_COORD_JOURNAL) != 0;
        }
        if (svalid && srec.nranges > 0)
            has_blocks = 1;
        if (slot == db->coord.me.slot)
            s = cursor_open(db, slot, db->journal_st.ops == NULL, NULL, &cur[n], &usable);
        else
            s = cursor_open(db, slot, dead, dead ? NULL : &h->live[nlive], &cur[n], &usable);
        if (s != CDB_OK)
            return s;
        if (cur[n].kept != NULL && nlive++ == CDB_DB_MERGE_LIVE) {
            nlive--;
            cursor_close(&cur[n]);
            cur[n].have = 0;
            cur[n].top = 0; /* nothing of it is merged: its mark stays */
            cur[n].deferred = 1;
        }
        if (slot_in_use && (!usable || db->set_aside) && !(db->cfg.flags & CDB_DB_ACCEPT_LOSS))
            return CDB_E_CORRUPT; /* changes may have been lost (spec 1.12.5, 14.4.7 rule 7) */
        if (!usable && dead && svalid) {
            memset(&cur[n], 0, sizeof cur[n]);
            cur[n].slot = slot;
            if ((s = mark_get(db, slot, &cur[n].mark)) != CDB_OK)
                return s;
        }
        if (usable || (dead && svalid)) {
            cur[n].dead_slot = dead && svalid;
            /* The first counter not reserved: the next owner may start there. */
            cur[n].dead_hwm = dead && svalid && srec.tx_hwm > 0 ? srec.tx_hwm - 1u : 0;
            n++;
        }
    }
    if (in_use && (n == 0 || db->set_aside) && !(db->cfg.flags & CDB_DB_ACCEPT_LOSS))
        return CDB_E_CORRUPT; /* changes may have been lost (spec 1.12.5) */

    for (;;) {
        struct jcursor *best = NULL;
        for (i = 0; i < n; i++)
            if (cur[i].have && (best == NULL || goes_first(&cur[i], best)))
                best = &cur[i];
        if (best == NULL)
            break;
        if (best->kept == NULL && (s = open_journal(db, best->slot)) != CDB_OK)
            return s;
        s = apply_range(db, best->kept != NULL ? best->kept : &db->rj, best->tx_id, best->start,
                        best->commit_at, db->applied + 1u, best->rollbacks, &ws_acc);
        if (best->kept == NULL)
            cdb_storage_close(&db->rj_st);
        if (s != CDB_OK)
            return s;
        db->applied++;
        cdb_coord_baton_progress(&db->coord, db->applied - base_wm);
        if ((s = scan_next(db, best)) != CDB_OK)
            return s;
    }

    /* Fold whatever was replayed into the archive, with the marks that
     * say so, before discarding dead slots' journals. */
    for (i = 0; i < n; i++) {
        if (cur[i].deferred) {
            keep_in_use = 1; /* a journal still holds changes (14.4.7 rule 7) */
        } else if (cur[i].dead_hwm > cur[i].top) {
            cur[i].top = cur[i].dead_hwm;
        }
        marks_moved |= cur[i].top > cur[i].mark;
    }
    if (db->last_tx > db->my_mark)
        marks_moved = 1;
    if (db->applied != base_wm || in_use != keep_in_use || marks_moved || has_blocks
        || db->pager.dirty) {
        if ((s = cdb_doc_flush_pools(db)) != CDB_OK || (s = raise_block_counters(db)) != CDB_OK)
            return s;
        for (i = 0; i < n; i++)
            if (cur[i].top > cur[i].mark && (s = mark_set(db, cur[i].slot, cur[i].top)) != CDB_OK)
                return s;
        if ((s = stage_own_mark(db)) != CDB_OK)
            return s;
        set_journal_slot(db, keep_in_use, db->applied);
        /* #60 B1 populate: publish this reconcile's write-set keys into the
         * header-anchored ring, tagged with the committed_seq this commit will
         * raise, before cdb_pager_commit makes that seq durable and visible
         * (publish-after-sync). Only on the plain layout; best-effort (any
         * failure leaves the ring lagging -> conservative reject). The pager
         * scratch is free here, before fence_and_pins/cdb_pager_commit use it. */
        if (ws_acc.active && db->pager.dirty)
            wsring_publish_reconcile(db, &ws_acc);
        if ((s = fence_and_pins(db)) != CDB_OK || (s = cdb_pager_commit(&db->pager)) != CDB_OK)
            return s;
        cdb_vec_accel_committed(db); /* the mirrors had all of it (spec 18.6) */
        for (i = 0; i < n; i++)
            if (cur[i].slot == db->coord.me.slot && cur[i].top > db->my_mark)
                db->my_mark = cur[i].top;
        if (db->last_tx > db->my_mark)
            own_mark_committed(db);
        if (!recovering && (s = prune_held_blocks(db)) != CDB_OK)
            return s;
    }

    if (recovering && (db->coord.me.flags & CDB_COORD_JOURNAL)
        && (s = cdb_coord_set_journal(&db->coord, 0)) != CDB_OK)
        return s;
    if (recovering) {
        if ((s = env_exists(db, db->overlay_path, &exists)) != CDB_OK)
            return s;
        if (exists && (s = env_remove(db, db->overlay_path)) != CDB_OK)
            return s;
        removed |= exists;
    }
    for (i = 0; i < n; i++) {
        char path[CDB_DB_PATH_MAX], opath[CDB_DB_PATH_MAX];
        unsigned sl = cur[i].slot;
        if (cur[i].deferred)
            continue; /* still pending: its files stay */
        if (sl == db->coord.me.slot) {
            if (recovering && cur[i].has_journal) {
                journal_paths(db, sl, path, NULL);
                if ((s = env_remove(db, path)) != CDB_OK)
                    return s;
                removed = 1;
            }
        } else if (db->coord.holding_all) {
            if (cur[i].dead_slot && (s = cdb_coord_remove_slot(&db->coord, sl)) != CDB_OK)
                return s;
            overlay_path_of(db, sl, opath);
            if ((s = env_exists(db, opath, &exists)) != CDB_OK)
                return s;
            if (exists && (s = env_remove(db, opath)) != CDB_OK)
                return s;
            removed |= exists;
            if (cur[i].has_journal) {
                journal_paths(db, sl, path, NULL);
                if ((s = env_remove(db, path)) != CDB_OK)
                    return s;
                removed = 1;
            }
        }
    }
    if (!removed)
        return CDB_OK;
    if ((s = env_exists(db, db->workdir, &exists)) != CDB_OK)
        return s;
    return exists ? env_sync_dir(db, db->workdir) : CDB_OK;
}

static cdb_status recover(cdb_db *db)
{
    cdb_coord_status_save sv;
    cdb_status s;
    cdb_coord_status_begin(&db->coord, CDB_COORD_OP_RECOVER, &sv);
    s = merge_journals(db, 0);
    cdb_coord_status_end(&db->coord, &sv);
    return s;
}

/* -------------------------------------------------------- session */

/* Creates the working directory and a fresh journal, then records the
 * journal as in use in the slot and the header. The order matters for crash
 * safety (spec 14.4.6 rule 2, 14.4.7 rule 7): "in use" is set only once the
 * journal and its directory entry are durable, so a missing journal marked
 * in use can only mean real loss. */
static cdb_status start_session(cdb_db *db)
{
    cdb_status s;

    if ((s = db->env.ops->mkdir(db->env.ctx, db->workdir)) != CDB_OK)
        return s;
    if ((s = env_sync_dir(db, db->parent)) != CDB_OK)
        return s;
    /* The journal is unsealed from the archive state the next commit creates. */
    if ((s = new_journal(db, db->journal_path, db->pager.hs.record.committed_seq + 1)) != CDB_OK)
        return s;
    if ((s = env_sync_dir(db, db->workdir)) != CDB_OK)
        return s;
    if ((s = cdb_coord_set_journal(&db->coord, 1)) != CDB_OK)
        return s;
    /* Only now, with the journal durable, record it as in use. */
    set_journal_slot(db, 1, db->applied);
    if ((s = fence_and_pins(db)) != CDB_OK || (s = cdb_pager_commit(&db->pager)) != CDB_OK)
        return s;
    return pin_archive(db);
}

/* Caller memory for n slots of each kind, laid out the way the slot code
 * carves it: full chunks of CDB_SLOTS_CHUNK, then one smaller chunk for the
 * remainder. */
size_t cdb_db_struct_size(void)
{
    return sizeof(cdb_db);
}

size_t cdb_db_config_size(void)
{
    return sizeof(cdb_db_config);
}

cdb_catalog *cdb_db_catalog(cdb_db *db)
{
    return &db->catalog;
}

cdb_pager *cdb_db_pager(cdb_db *db)
{
    return &db->pager;
}

size_t cdb_db_slot_mem_size(unsigned n)
{
    unsigned chunks = (n + CDB_SLOTS_CHUNK - 1u) / CDB_SLOTS_CHUNK,
             last = n - (chunks - 1u) * CDB_SLOTS_CHUNK;
    size_t total = 0;
    if (n == 0)
        return 0;
    total += (chunks - 1u) * cdb_slots_chunk_bytes(sizeof(struct cdb_doc_pool), CDB_SLOTS_CHUNK)
             + cdb_slots_chunk_bytes(sizeof(struct cdb_doc_pool), last);
    total += (chunks - 1u) * cdb_slots_chunk_bytes(sizeof(struct cdb_vec_coll), CDB_SLOTS_CHUNK)
             + cdb_slots_chunk_bytes(sizeof(struct cdb_vec_coll), last);
    total += (chunks - 1u) * cdb_slots_chunk_bytes(sizeof(struct cdb_ts_store), CDB_SLOTS_CHUNK)
             + cdb_slots_chunk_bytes(sizeof(struct cdb_ts_store), last);
    total += (chunks - 1u) * cdb_slots_chunk_bytes(sizeof(struct cdb_table_store), CDB_SLOTS_CHUNK)
             + cdb_slots_chunk_bytes(sizeof(struct cdb_table_store), last);
    return total;
}

/* Gives every slot chunk of all four sets back (allocator memory is freed)
 * and forgets cached link and schema state. Used at close, on rebase or
 * reload, and when an open fails partway. */
static void release_slots(cdb_db *db)
{
    cdb_slots_release(db, &db->pool_slots);
    cdb_slots_release(db, &db->vec_slots);
    cdb_slots_release(db, &db->ts_slots);
    cdb_slots_release(db, &db->table_slots);
    db->slot_mem_used = 0;
    memset(&db->links, 0, sizeof db->links);
    db->schema_store = 0;
}

/* Empties this slot's overlay file and directs the pager's private writes to
 * it (spec 5.9.1). The pager must be clean. */
static cdb_status enter_overlay(cdb_db *db)
{
    cdb_status s;
    if (!db->have_overlay) {
        if ((s = env_open(db, db->overlay_path, CDB_ENV_CREATE, &db->overlay_st)) != CDB_OK)
            return s;
        db->have_overlay = 1;
    }
    if ((s = cdb_storage_truncate(&db->overlay_st, 0)) != CDB_OK)
        return s;
    {
        /* Its companion header names the salt its pages use (14.2.8), in the
         * room before the first overlay page. */
        cdb_journal_header oh;
        memset(&oh, 0, sizeof oh);
        oh.type_id = (uint16_t)CDB_COMPANION_OVERLAY;
        oh.slot = db->coord.me.slot;
        memcpy(oh.db_id, db->pager.hs.record.db_id, sizeof oh.db_id);
        oh.unsealed_seq = db->pager.hs.record.committed_seq;
        memcpy(oh.salt, db->session_salt, sizeof oh.salt);
        if ((s = cdb_companion_write_header(&db->overlay_st, db->pager.order, &oh)) != CDB_OK)
            return s;
    }
    cdb_pager_set_guard(&db->pager, NULL, NULL);
    db->fresh = 0;
    return cdb_pager_set_private(&db->pager, &db->overlay_st);
}

static cdb_status rotate_journal(cdb_db *db);

/* Drops this process's private pages, reloads the latest archive state, and
 * re-applies its own committed transactions above its mark onto a fresh
 * overlay while rotating its journal to the new committed sequence (spec
 * 5.9.1, 14.4.7 rule 2). */
static cdb_status rebase_pages(cdb_db *db)
{
    cdb_header_state hs;
    cdb_status s;

    if ((s = cdb_header_open(&db->archive_st, &hs)) != CDB_OK)
        return s;
    if (db->pager.dirty || hs.record.committed_seq != db->pager.hs.record.committed_seq) {
        if ((s = pager_reload(db)) != CDB_OK)
            return s;
    }
    if ((s = pin_archive(db)) != CDB_OK || (s = enter_overlay(db)) != CDB_OK)
        return s;
    release_slots(db);
    if ((s = cdb_catalog_open(&db->catalog, &db->pager, &db->cfg.catalog_work,
                              db->cfg.catalog_page))
        != CDB_OK)
        return s;
    if ((s = prune_held_blocks(db)) != CDB_OK)
        return s;
    db->applied = watermark_of(db);
    if ((s = mark_get(db, db->coord.me.slot, &db->my_mark)) != CDB_OK)
        return s;

    if (db->last_tx <= db->my_mark) {
        /* Everything this process committed is in the archive: a
         * reconciliation request is met (spec 5.9.8). */
        if ((s = cdb_coord_request_reconcile(&db->coord, 0)) != CDB_OK)
            return s;
        if (db->journal_st.ops != NULL)
            return rotate_journal(db);
        /* A journal adopted with a dead or closed slot, fully merged: an
         * empty one under this session's salt replaces it whole, so none of
         * its old records can follow the new header (14.4.7 rule 9). */
        if ((s = new_journal(db, db->journal_tmp, db->pager.hs.record.committed_seq)) != CDB_OK)
            return s;
        if ((s = db->env.ops->rename(db->env.ctx, db->journal_tmp, db->journal_path)) != CDB_OK)
            return s;
        db->unsynced = 0;
        return env_sync_dir(db, db->workdir);
    }

    if (db->journal_st.ops != NULL) {
        cdb_storage_close(&db->journal_st);
        memset(&db->journal_st, 0, sizeof db->journal_st);
    }
    if ((s = new_journal(db, db->journal_tmp, db->pager.hs.record.committed_seq)) != CDB_OK)
        return s;
    {
        struct jcursor c;
        memset(&c, 0, sizeof c);
        c.slot = db->coord.me.slot;
        c.mark = db->my_mark;
        c.off = CDB_JOURNAL_HEADER_SIZE;
        while ((s = scan_next(db, &c)) == CDB_OK && c.have) {
            uint64_t off = c.start;
            cdb_tx_drop drops[CDB_TX_MAX_DROPS];
            uint32_t ndrops = 0, ord = 0;
            if ((s = open_journal(db, c.slot)) != CDB_OK)
                return s;
            /* The copy leaves out rollback records and what they dropped,
             * and its commit record loses the flag (14.4.7 rule 2). */
            if (c.rollbacks
                && (s = collect_drops(db, &db->rj, c.tx_id, c.start, c.commit_at, drops, &ndrops))
                       != CDB_OK) {
                cdb_storage_close(&db->rj_st);
                return s;
            }
            while (off < c.off) {
                cdb_record r;
                uint64_t next;
                if ((s = read_record(db, &db->rj, off, db->cfg.record_buf, db->cfg.record_buf_size,
                                     &r, &next))
                    != CDB_OK)
                    break;
                if (r.kind == CDB_RECORD_DATA && r.tx_id == c.tx_id
                    && drops_has(drops, ndrops, ord++)) {
                    off = next;
                    continue;
                }
                if (r.kind == CDB_RECORD_COMMIT)
                    r.flags = (uint8_t)(r.flags & ~CDB_RECORD_FLAG_ROLLBACKS);
                if ((r.kind == CDB_RECORD_DATA || r.kind == CDB_RECORD_WRITE_KEY
                     || r.kind == CDB_RECORD_COMMIT)
                    && r.tx_id == c.tx_id) {
                    if (r.flags & CDB_RECORD_FLAG_ENCRYPTED) {
                        const uint8_t *enc_key = domain_page_key(db, r.domain_id, NULL);
                        if (enc_key != NULL && db->aead_alg != CDB_AEAD_NONE) {
                            s = cdb_journal_append_crypto(&db->journal, &r, db->cfg.record_buf,
                                                          db->cfg.record_buf_size, db->aead_alg,
                                                          enc_key);
                        } else {
                            s = cdb_journal_append(&db->journal, &r, db->cfg.record_buf,
                                                   db->cfg.record_buf_size);
                        }
                    } else {
                        s = cdb_journal_append(&db->journal, &r, db->cfg.record_buf,
                                               db->cfg.record_buf_size);
                    }
                    if (s != CDB_OK)
                        break;
                    if (r.kind == CDB_RECORD_DATA) {
                        cdb_delta d;
                        if (r.payload_len < 1) {
                            s = CDB_E_MALFORMED;
                            break;
                        }
                        d.store_id = r.store_id;
                        d.entry_id = r.entry_id;
                        d.op = r.payload[0];
                        d.data = r.payload + 1;
                        d.len = r.payload_len - 1u;
                        d.commit_number = 0; /* assigned at reconciliation (spec 5.9.2) */
                        /* #65: carry the stored writer's principal through the
                         * reconciliation apply as well (apply_change). */
                        d.principal = r.principal;
                        d.has_principal = (r.flags & CDB_RECORD_FLAG_PRINCIPAL) != 0;
                        if ((s = db->cfg.apply(db->cfg.apply_ctx, &db->pager, &d)) != CDB_OK) {
                            db->failed = 1;
                            break;
                        }
                    }
                }
                off = next;
            }
            cdb_storage_close(&db->rj_st);
            if (s != CDB_OK)
                return s;
        }
        if (s != CDB_OK)
            return s;
        if (c.deferred)
            return CDB_E_SECURITY; /* the copy would leave records out: the old journal stays */
    }
    if ((s = cdb_storage_sync(&db->journal_st)) != CDB_OK)
        return s;
    if ((s = db->env.ops->rename(db->env.ctx, db->journal_tmp, db->journal_path)) != CDB_OK)
        return s;
    db->unsynced = 0;
    return env_sync_dir(db, db->workdir);
}

/* rebase_pages, then each accelerator mirror catches up from its change
 * log to the archive now (spec 18.12). Until it has, the published pin
 * stays at the oldest archive a mirror reflects (publish_pin), so no baton
 * holder trims what the catch-up reads; then the pin moves up. */
static cdb_status rebase(cdb_db *db)
{
    cdb_coord_status_save sv;
    cdb_status s;
    cdb_coord_status_begin(&db->coord, CDB_COORD_OP_REBASE, &sv);
    s = rebase_pages(db);
    if (s == CDB_OK && (s = cdb_vec_accel_rebase(db)) == CDB_OK)
        s = publish_pin(db, db->pager.hs.record.committed_seq);
    cdb_coord_status_end(&db->coord, &sv);
    return s;
}

static cdb_status maybe_rebase(cdb_db *db)
{
    cdb_header_state hs;
    cdb_status s;
    if (db->in_tx || cdb_coord_baton_held(&db->coord))
        return CDB_OK;
    if ((s = cdb_header_open(&db->archive_st, &hs)) != CDB_OK)
        return s;
    if (hs.record.committed_seq == db->pager.hs.record.committed_seq)
        return CDB_OK;
    return rebase(db);
}

/* After a baton operation (reconciliation, catalog change, compaction):
 * keep a standing baton while alone and uncontested, otherwise release
 * it and switch back to the overlay (spec 5.9.8). */
static cdb_status finish_baton(cdb_db *db)
{
    cdb_status s;
    if (db->coord.live_others == 0 && !cdb_coord_baton_wanted(&db->coord)) {
        db->fresh = 1;
        if (db->have_overlay && (s = cdb_storage_truncate(&db->overlay_st, 0)) != CDB_OK)
            return s;
        return CDB_OK;
    }
    if ((s = cdb_coord_baton_release(&db->coord)) != CDB_OK)
        return s;
    return enter_overlay(db);
}

static cdb_status open_db(cdb_db *db, const char *base, const cdb_db_config *cfg,
                          const cdb_header *create);

cdb_status cdb_db_open(cdb_db *db, const cdb_env *env, const char *base, const cdb_db_config *cfg,
                       const cdb_header *create)
{
    cdb_status s;

    if (db == NULL || env == NULL || base == NULL || cfg == NULL
        || (cfg->apply == NULL && cfg->doc_buffers == NULL) || cfg->catalog_page == NULL
        || cfg->catalog_work.bytes == NULL /* the marks index needs it too */
        || cfg->record_buf == NULL
        || cfg->record_buf_size < CDB_JOURNAL_HEADER_SIZE + CDB_COMMIT_PAYLOAD_SIZE)
        return CDB_E_INVALID_ARG;
    memset(db, 0, sizeof *db);
    memset(db->stage_buckets, 0xFF, sizeof db->stage_buckets);
    memset(db->stage_idx_buckets, 0xFF, sizeof db->stage_idx_buckets);
    db->env = *env;
    db->cfg = *cfg;
    db->idx_stage = cfg->idx_stage;
    db->idx_stage_size = cfg->idx_stage_size;
    db->stage_idx_overflow = (db->idx_stage == NULL || db->idx_stage_size == 0) ? 1 : 0;
    db->aead_alg = cfg->aead_alg;
    db->is_production = cfg->is_production;
    db->key_provider = cfg->key_provider;
    db->key_provider_ctx = cfg->key_provider_ctx;
    db->rotation_interval_days = cfg->rotation_interval_days;
    db->rotation_policy = cfg->rotation_policy;
    db->signing_policy = cfg->signing_policy;
    if (cfg->identity != NULL) {
        db->active_identity = *cfg->identity;
        db->has_identity = 1;
    }
    if (db->cfg.durability == CDB_DURABILITY_DEFAULT)
        db->cfg.durability = CDB_DURABILITY_NORMAL;
    if (db->cfg.normal_sync_every == 0)
        db->cfg.normal_sync_every = DEFAULT_SYNC_EVERY;
    if (db->cfg.apply == NULL) {
        db->cfg.apply = cdb_doc_apply; /* documents (spec 8) */
        db->cfg.apply_ctx = db;
    }
    if (db->cfg.slot_mem == NULL)
        db->cfg.slot_mem_size = 0;
    cdb_slots_init(&db->pool_slots, sizeof(struct cdb_doc_pool), &cdb_doc_slot_ops);
    cdb_slots_init(&db->vec_slots, sizeof(struct cdb_vec_coll), &cdb_vec_slot_ops);
    cdb_slots_init(&db->ts_slots, sizeof(struct cdb_ts_store), &cdb_ts_slot_ops);
    cdb_slots_init(&db->table_slots, sizeof(struct cdb_table_store), &cdb_table_slot_ops);
    cdb_trigger_registry_init(&db->triggers, &db->workers, 50);
    if ((s = open_db(db, base, cfg, create)) != CDB_OK) {
        if (db->have_overlay) {
            cdb_storage_close(&db->overlay_st);
            (void)env_remove(db, db->overlay_path);
        }
        if (db->journal_st.ops != NULL)
            cdb_storage_close(&db->journal_st);
        if (db->archive_st.ops != NULL)
            cdb_storage_close(&db->archive_st);
        release_slots(db); /* recovery may have opened stores */
        cdb_coord_release_all(&db->coord);
        (void)cdb_coord_leave(&db->coord); /* so the next opener need not wait it out */
        return s;
    }
    start_heartbeat(db);
    if ((s = cdb_worker_pool_init(&db->workers, &db->env, db->cfg.worker_threads)) != CDB_OK) {
        (void)cdb_db_close(db);
        return s;
    }
    return CDB_OK;
}

/* How long an open waits for another process to finish creating the archive, and
 * the pause between looks: two small synced writes, so this is ample. */
#define CREATE_WAIT_NS 3000000000
#define CREATE_WAIT_STEP_NS 2000000

/* Waits until the archive just opened has all its header slots. A new archive
 * gets them one after another (cdb_header_create), and from its first commit on
 * it never lacks one, so a file that ends sooner is being created right now or
 * was left by a creator that crashed (#183). Going on too early would report a
 * database that is about to exist as missing, or put this session's first commit
 * in a slot the creator has yet to write.
 *
 * When the wait runs out the creator is taken to have crashed, and the caller
 * opens what is there, as it always has: nothing (CDB_E_NOT_FOUND), or an empty
 * database with one good slot. */
static cdb_status await_created(cdb_db *db)
{
    const uint64_t last = (uint64_t)CDB_HEADER_SLOTS * CDB_HEADER_SLOT_SIZE - 1u;
    int64_t waited;
    uint8_t b;
    cdb_status s;

    for (waited = 0;; waited += CREATE_WAIT_STEP_NS) {
        s = cdb_storage_read(&db->archive_st, last, &b, 1);
        if (s != CDB_E_TRUNCATED)
            return s;
        if (db->env.ops->sleep == NULL || waited >= CREATE_WAIT_NS)
            return CDB_OK;
        db->env.ops->sleep(db->env.ctx, CREATE_WAIT_STEP_NS);
    }
}

/* The body of cdb_db_open, after the configuration is copied and the slot
 * sets are set up: open or create the archive, join the coordinators, and
 * either recover and take a standing baton (when alone) or start in private
 * overlay mode (when other processes are already live). */
#define JOIN_TRIES 20u /* times an open meets another process removing the folder */
static cdb_status open_db(cdb_db *db, const char *base, const cdb_db_config *cfg,
                          const cdb_header *create)
{
    int exists, alone;
    cdb_status s;

    if ((s = set_paths(db, base)) != CDB_OK)
        return s;

    if (cfg->master_key_uri != NULL || cfg->key_provider != NULL) {
        s = cdb_crypto_resolve_key(cfg->master_key_uri, cfg->is_production, cfg->key_provider,
                                   cfg->key_provider_ctx, db->master_key);
        if (s != CDB_OK)
            return s;
        db->has_master_key = 1;
        s = cdb_crypto_derive_subkey(db->master_key, CDB_SUBKEY_INTEGRITY, NULL, db->integrity_key);
        if (s != CDB_OK)
            return s;
        db->has_integrity_key = 1;
        /* Once per session, before the journal (spec 12.1, 14.2.8). Without
         * entropy the database could only open read-only, which this
         * build can't do yet. */
        if (db->env.ops->random == NULL)
            return CDB_E_READ_ONLY;
        if ((s = db->env.ops->random(db->env.ctx, db->session_salt, sizeof db->session_salt))
            != CDB_OK)
            return s;
        db->has_salt = 1;
    }

    if (create != NULL && (create->layout_flags & CDB_LAYOUT_GOVERNANCE) && !db->has_master_key)
        return CDB_E_SECURITY;

    if (db->rotation_interval_days > 0 && db->rotation_expired
        && db->rotation_policy == CDB_ROTATION_REFUSE_OPEN)
        return CDB_E_SECURITY;

    /* Strongest-by-default at-rest encryption (spec 12.1, ADR-0020): when a
     * master key is present but no AEAD was selected, default to AES-256-GCM
     * rather than persisting plaintext under a key the caller bothered to
     * supply. AES-256-GCM and ChaCha20-Poly1305 are already post-quantum-safe
     * (Grover leaves 128-bit security); no new primitive is needed. An explicit
     * AEAD choice is never overridden, and a keyless open stays plaintext. */
    if (db->aead_alg == CDB_AEAD_NONE && db->has_master_key)
        db->aead_alg = CDB_AEAD_AES_256_GCM;

    cdb_pager_set_crypto(&db->pager, db->aead_alg, db->has_master_key ? db->master_key : NULL,
                         db->has_integrity_key ? db->integrity_key : NULL, cdb_db_domain_key_cb,
                         db);

    /* Open the archive, or create it (syncing the parent directory so the
     * new file's name is durable). The check above is advisory only: creation
     * claims the file atomically with CDB_ENV_EXCL, so when two processes race
     * to create the same new archive exactly one wins and every loser gets
     * CDB_E_EXISTS here. We fail closed on that (return, never fall through to
     * open-existing) so no creator ever proceeds into an archive another is
     * still formatting (TOCTOU, CWE-367; issue #46). A process that finds the
     * file already there waits for the creator to finish (await_created). */
    if ((s = env_exists(db, db->archive, &exists)) != CDB_OK)
        return s;
    if (!exists) {
        if (create == NULL)
            return CDB_E_NOT_FOUND;
        if ((s = env_open(db, db->archive, CDB_ENV_CREATE | CDB_ENV_EXCL, &db->archive_st))
            != CDB_OK)
            return s;
        if ((s = cdb_pager_create(&db->pager, &db->archive_st, &cfg->pager, create)) != CDB_OK)
            return s;
        if ((s = env_sync_dir(db, db->parent)) != CDB_OK)
            return s;
    } else {
        if ((s = env_open(db, db->archive, 0, &db->archive_st)) != CDB_OK)
            return s;
        if ((s = await_created(db)) != CDB_OK)
            return s;
        if ((s = cdb_pager_open(&db->pager, &db->archive_st, &cfg->pager)) != CDB_OK)
            return s;
        if ((db->pager.hs.record.layout_flags & CDB_LAYOUT_GOVERNANCE) && !db->has_master_key)
            return CDB_E_SECURITY;
    }
    if (db->pager.read_only)
        return CDB_E_READ_ONLY; /* read-only sessions come with the coordinator milestone */

    /* Join the coordinators before deciding whether the working directory
     * is a crashed session's (spec 1.12.1, 14.4.7 rule 9): only with no
     * other live coordinator may recovery replay and remove journals. */
    if ((s = db->env.ops->mkdir(db->env.ctx, db->workdir)) != CDB_OK)
        return s;
    if ((s = env_sync_dir(db, db->parent)) != CDB_OK)
        return s;
    {
        /* Prefer a caller-set coord_work buffer; otherwise hand the coordinator
         * the db's own embedded default buffer, which covers the common slot
         * count with no heap (ADR-0013 C2). A larger slot count env-allocs. */
        void *cwork = cfg->coord_work;
        size_t cwork_size = cfg->coord_work_size;
        unsigned tries;
        if (cwork == NULL) {
            cwork = db->coord_work_buf;
            cwork_size = sizeof db->coord_work_buf;
        }
        for (tries = 0;; tries++) {
            s = cdb_coord_join_work(&db->coord, &db->env, db->coorddir, db->pager.hs.record.db_id,
                                    db->pager.order, &cfg->coord, journal_adoptable, db, cwork,
                                    cwork_size);
            if (s != CDB_E_NOT_FOUND || tries == JOIN_TRIES)
                break;
            /* The last process to close removed the folder after it was made
             * above: make it again. */
            if ((s = db->env.ops->mkdir(db->env.ctx, db->workdir)) != CDB_OK
                || (s = env_sync_dir(db, db->parent)) != CDB_OK)
                return s;
        }
        if (s != CDB_OK)
            return s;
    }
    journal_paths(db, db->coord.me.slot, db->journal_path, db->journal_tmp);
    overlay_path_of(db, db->coord.me.slot, db->overlay_path);
    cdb_pager_set_session(&db->pager, (uint16_t)db->coord.me.slot, salts_assign, salts_precommit,
                          db);
    if ((s = pin_archive(db)) != CDB_OK || (s = load_salts(db)) != CDB_OK)
        return s;
    if ((s = cdb_catalog_open(&db->catalog, &db->pager, &cfg->catalog_work, cfg->catalog_page))
        != CDB_OK)
        return s;
    db->has_catalog = 1;

    /* Recovery only when alone, holding every other slot, so no newcomer
     * adopts a journal that recovery removes, and coord/lock, so none starts
     * one in a new slot (spec 5.9.5, 14.4.7 rule 9). */
    if ((s = cdb_coord_hold_all(&db->coord, 1, &alone)) != CDB_OK)
        return s;
    if (alone) {
        int granted = 0;
        uint64_t seen = db->pager.hs.record.committed_seq;
        /* Whoever was there until now may have committed since the archive was
         * read. From here on nobody else can. */
        if ((s = pin_archive(db)) != CDB_OK)
            return s;
        if (db->pager.hs.record.committed_seq != seen
            && (s = cdb_catalog_open(&db->catalog, &db->pager, &cfg->catalog_work,
                                     cfg->catalog_page))
                   != CDB_OK)
            return s;
        if ((s = cdb_coord_baton_take(&db->coord, 0, &granted)) != CDB_OK)
            return s;
        if (!granted)
            return CDB_E_BUSY;
        cdb_pager_set_guard(&db->pager, pager_coord_guard, &db->coord);
        if ((s = recover(db)) != CDB_OK)
            return s;
        cdb_coord_release_all(&db->coord);
        /* This slot's counters go on above everything it may have used before:
         * its mark in the archive, and the high-water mark a previous owner of
         * the slot reserved (spec 5.9.2). */
        if ((s = mark_get(db, db->coord.me.slot, &db->my_mark)) != CDB_OK)
            return s;
        db->last_tx = db->my_mark;
        db->next_tx = db->coord.me.tx_hwm > db->my_mark ? db->coord.me.tx_hwm : db->my_mark + 1u;
        if ((s = start_session(db)) != CDB_OK)
            return s;
        return finish_baton(db);
    }

    {
        struct jcursor c;
        int usable = 0;
        db->applied = watermark_of(db);
        if ((s = mark_get(db, db->coord.me.slot, &db->my_mark)) != CDB_OK)
            return s;
        db->last_tx = db->my_mark;
        /* A dead slot taken over while others are live adopts its journal
         * (spec 5.9.1, 14.4.7 rule 9). */
        if ((s = cursor_open(db, db->coord.me.slot, 1, NULL, &c, &usable)) != CDB_OK)
            return s;
        if ((db->coord.me.flags & CDB_COORD_JOURNAL) && (!usable || db->set_aside)
            && !(db->cfg.flags & CDB_DB_ACCEPT_LOSS))
            return CDB_E_CORRUPT;
        if (usable) {
            while (c.have)
                if ((s = scan_next(db, &c)) != CDB_OK)
                    return s;
            if (c.deferred)
                return CDB_E_SECURITY; /* journal_adoptable passed it over: it changed since */
            if (c.top > db->last_tx)
                db->last_tx = c.top;
        }
        db->next_tx = db->coord.me.tx_hwm > db->last_tx ? db->coord.me.tx_hwm : db->last_tx + 1u;
        if ((s = rebase(db)) != CDB_OK)
            return s;
        return cdb_coord_set_journal(&db->coord, 1);
    }
}

/* -------------------------------------------------------- transactions */

/* After a failed apply, the pages no longer match the journal, so every
 * further operation is refused until the database is reopened. */
static cdb_status usable(const cdb_db *db)
{
    return db->failed ? CDB_E_STATE : CDB_OK;
}

/* Writes a heartbeat if one is due (spec 5.9.6), updates the reuse floor,
 * and drops a baton that another coordinator has overridden. Losing the
 * slot to another process means this session's journal may already have
 * been taken over: nothing more may be written. */
static cdb_status beat_only(cdb_db *db)
{
    cdb_status s = cdb_coord_beat(&db->coord, 0);
    if (s == CDB_E_BUSY) {
        db->failed = 1;
        return s;
    }
    if (s != CDB_OK)
        return s;
    cdb_pager_set_reuse_below(&db->pager, db->coord.min_pin);
    if (cdb_coord_baton_held(&db->coord) && db->coord.max_cts > db->coord.me.cts) {
        if ((s = cdb_coord_baton_release(&db->coord)) != CDB_OK)
            return s;
        if (!db->in_tx && db->op_depth <= 1)
            return rebase(db);
    }
    return CDB_OK;
}

void cdb_db_lock(cdb_db *db)
{
    if (db != NULL && db->mutex != NULL && db->env.ops != NULL && db->env.ops->mutex_lock != NULL)
        (void)db->env.ops->mutex_lock(db->env.ctx, db->mutex);
}

void cdb_db_unlock(cdb_db *db)
{
    if (db != NULL && db->mutex != NULL && db->env.ops != NULL && db->env.ops->mutex_unlock != NULL)
        (void)db->env.ops->mutex_unlock(db->env.ctx, db->mutex);
}

static void db_lock(cdb_db *db)
{
    cdb_db_lock(db);
}

static void db_unlock(cdb_db *db)
{
    cdb_db_unlock(db);
}

/* A standing baton another process asks for, seen by the responder: handed
 * over if the database's lock is free right now and no transaction or
 * operation scope is open, so the application's own thread never waits on
 * the responder for long (spec 5.9.8). The responder holds no coordinator
 * lock here. */
static void respond_handover(cdb_db *db)
{
    if (db->env.ops->mutex_trylock == NULL
        || db->env.ops->mutex_trylock(db->env.ctx, db->mutex) != CDB_OK)
        return;
    if (!db->failed && !db->closing && !db->in_tx && db->op_depth == 0
        && cdb_coord_baton_held(&db->coord))
        (void)cdb_db_reconcile(db);
    db_unlock(db);
}

/* The responder (spec 5.8): writes this coordinator's heartbeat and status
 * every half heartbeat interval, taking only the coordinator's lock, so no
 * engine call, however long, can hold it up. */
static void heartbeat_worker(void *arg)
{
    cdb_db *db = (cdb_db *)arg;
    int64_t interval_ns = db->coord.cfg.beat_ns / 2;

    if (interval_ns < 1000000) /* floor at 1 ms */
        interval_ns = 1000000;

    (void)db->env.ops->mutex_lock(db->env.ctx, db->coord_mutex);
    while (!db->hb_stop) {
        int handover = 0;
        (void)db->env.ops->cond_wait(db->env.ctx, db->hb_cond, db->coord_mutex, interval_ns);
        if (db->hb_stop)
            break;
        if (cdb_coord_respond(&db->coord, &handover) != CDB_OK || !handover)
            continue;
        (void)db->env.ops->mutex_unlock(db->env.ctx, db->coord_mutex);
        respond_handover(db);
        (void)db->env.ops->mutex_lock(db->env.ctx, db->coord_mutex);
    }
    (void)db->env.ops->mutex_unlock(db->env.ctx, db->coord_mutex);
}

static void destroy_mutex(cdb_db *db, cdb_mutex **m)
{
    if (*m != NULL) {
        if (db->env.ops != NULL && db->env.ops->mutex_destroy != NULL)
            db->env.ops->mutex_destroy(db->env.ctx, *m);
        *m = NULL;
    }
}

/* Starts the responder once the coordinator has joined. Without every
 * thread hook there is none, and heartbeats stay cooperative (5.9.6). */
static void start_heartbeat(cdb_db *db)
{
    if (db->env.ops == NULL || db->env.ops->mutex_create == NULL || db->env.ops->cond_create == NULL
        || db->env.ops->thread_create == NULL)
        return;
    if (db->env.ops->mutex_create(db->env.ctx, &db->mutex) != CDB_OK)
        return;
    if (db->env.ops->mutex_create(db->env.ctx, &db->coord_mutex) != CDB_OK) {
        destroy_mutex(db, &db->mutex);
        return;
    }
    if (db->env.ops->cond_create(db->env.ctx, &db->hb_cond) != CDB_OK) {
        destroy_mutex(db, &db->coord_mutex);
        destroy_mutex(db, &db->mutex);
        return;
    }
    db->coord.mx = db->coord_mutex;
    db->hb_stop = 0;
    if (db->env.ops->thread_create(db->env.ctx, &db->hb_thread, heartbeat_worker, db) != CDB_OK) {
        if (db->env.ops->cond_destroy != NULL)
            db->env.ops->cond_destroy(db->env.ctx, db->hb_cond);
        db->hb_cond = NULL;
        /* The database's lock stays: it needs no responder. */
        return;
    }
    db->hb_running = 1;
}

static void stop_heartbeat_thread(cdb_db *db)
{
    if (db->hb_running) {
        (void)db->env.ops->mutex_lock(db->env.ctx, db->coord_mutex);
        db->hb_stop = 1;
        if (db->env.ops != NULL && db->env.ops->cond_signal != NULL)
            (void)db->env.ops->cond_signal(db->env.ctx, db->hb_cond);
        (void)db->env.ops->mutex_unlock(db->env.ctx, db->coord_mutex);

        if (db->env.ops != NULL && db->env.ops->thread_join != NULL)
            (void)db->env.ops->thread_join(db->env.ctx, db->hb_thread);
        db->hb_running = 0;
        db->hb_thread = NULL;
    }
}

static void cleanup_concurrency(cdb_db *db)
{
    cdb_worker_pool_destroy(&db->workers);
    stop_heartbeat_thread(db);
    if (db->hb_cond != NULL) {
        if (db->env.ops != NULL && db->env.ops->cond_destroy != NULL)
            db->env.ops->cond_destroy(db->env.ctx, db->hb_cond);
        db->hb_cond = NULL;
    }
    db->coord.mx = NULL;
    destroy_mutex(db, &db->coord_mutex);
    destroy_mutex(db, &db->mutex);
}

static cdb_status heartbeat(cdb_db *db)
{
    cdb_status s = beat_only(db);
    if (s != CDB_OK)
        return s;
    if (!db->in_tx && db->op_depth <= 1) {
        /* A standing baton is reconciled and released as soon as another
         * live process asks for it (spec 5.9.8). */
        if (cdb_coord_baton_held(&db->coord) && cdb_coord_baton_wanted(&db->coord))
            return cdb_db_reconcile(db);
        return maybe_rebase(db);
    }
    return CDB_OK;
}

cdb_status cdb_db_tick(cdb_db *db)
{
    cdb_status s;
    db_lock(db);
    s = usable(db);
    if (s == CDB_OK)
        s = heartbeat(db);
    if (s == CDB_OK && !db->in_tx)
        s = cdb_vec_accel_maintain(db); /* fills wanted mirrors (spec 18.6) */
    db_unlock(db);
    return s;
}

/* Operation scopes (see cdb_db.h). Only the outermost begin takes a new ID;
 * nested scopes share it, so the whole outer scope counts as one operation
 * when the slot code decides which stores it may evict. An unmatched end is
 * ignored. The outermost begin is also a heartbeat and rebase point; a
 * failed beat shows up at the next call that can report it. */
void cdb_db_op_begin(cdb_db *db)
{
    db_lock(db);
    if (db->op_depth++ == 0) {
        db->op_id = ++db->op_seq;
        if (!db->failed)
            (void)heartbeat(db);
    }
    db_unlock(db);
}

void cdb_db_op_end(cdb_db *db)
{
    db_lock(db);
    if (db->op_depth > 0)
        db->op_depth--;
    db_unlock(db);
}

/* Starts a transaction. Only one may be open at a time. The transaction ID
 * is the coordinator slot in the top 16 bits and the slot's counter in the
 * low 48 (spec 14.4.3). Counters are reserved durably in the slot, a block
 * at a time, before any of the block is used. */
static cdb_status tx_begin_locked(cdb_db *db, cdb_durability durability)
{
    cdb_status s;
    if (usable(db) != CDB_OK || db->in_tx)
        return CDB_E_STATE;
    if (db->rotation_interval_days > 0 && db->rotation_expired
        && db->rotation_policy == CDB_ROTATION_REFUSE_WRITES)
        return CDB_E_SECURITY;
    if ((s = heartbeat(db)) != CDB_OK)
        return s;
    if (cdb_coord_baton_held(&db->coord)
        && (db->pins_seq != db->pager.hs.record.committed_seq || db->pager.reuse_below != 0)) {
        s = fence_and_pins(db);
        if (s == CDB_E_BUSY) {
            if ((s = cdb_coord_baton_release(&db->coord)) != CDB_OK || (s = rebase(db)) != CDB_OK)
                return s;
        } else if (s != CDB_OK) {
            return s;
        }
    }
    if (db->next_tx >= db->coord.me.tx_hwm
        && (s = cdb_coord_reserve_tx(&db->coord, db->next_tx + TX_RESERVE_BLOCK)) != CDB_OK)
        return s;
    db->in_tx = 1;
    db->n_pending_triggers = 0; /* #35: fresh post-commit trigger capture per tx */
    db->tx_id = ((uint64_t)db->coord.me.slot << 48) | db->next_tx++;
    /* Remember where this transaction's records start in the journal; the
     * commit applies records from here. */
    db->tx_start = db->journal.end;
    db->tx_deltas = 0;
    db->tx_data = 0;
    db->tx_ndrops = 0;
    db->tx_nonjournaled_count = 0; /* #67: fresh non-journaled-crossing count per tx */
    db->tx_has_revision = 0;       /* F2 (#54): reset per transaction */
    db->n_crdt_pend = 0;
    db->n_crdt_rec_pend = 0; /* #38: staged convergence records are per transaction */
    db->stage_used = 0;
    db->stage_overflow = 0;
    db->stage_removals = 0;
    memset(db->stage_buckets, 0xFF, sizeof db->stage_buckets);
    db->stage_idx_used = 0;
    db->stage_idx_overflow = (db->idx_stage == NULL || db->idx_stage_size == 0) ? 1 : 0;
    memset(db->stage_idx_buckets, 0xFF, sizeof db->stage_idx_buckets);
    db->tx_durability = durability == CDB_DURABILITY_DEFAULT ? db->cfg.durability : durability;
    return CDB_OK;
}

cdb_status cdb_tx_begin(cdb_db *db, cdb_durability durability)
{
    cdb_status s;
    db_lock(db);
    s = tx_begin_locked(db, durability);
    db_unlock(db);
    return s;
}

#define STAGE_IDX_HDR 24u

static inline unsigned stage_idx_bucket(uint64_t store, uint8_t idx_no, const uint8_t *key,
                                        size_t klen)
{
    uint64_t h = (store * 0x517cc1b727220a95ULL) ^ ((uint64_t)idx_no * 0x9e3779b97f4a7c15ULL);
    size_t i;
    for (i = 0; i < klen; i++) {
        h ^= (uint64_t)key[i];
        h *= 0x100000001b3ULL;
    }
    return (unsigned)(((h ^ (h >> 32)) & (uint64_t)(CDB_STAGE_IDX_BUCKETS - 1u)));
}

cdb_status cdb_stage_idx_put(cdb_db *db, uint64_t store, uint8_t idx_no, const uint8_t *key,
                             size_t klen, uint64_t entry, int live)
{
    unsigned b;
    size_t need, rec_off;
    uint8_t *r;

    if (db == NULL || db->stage_idx_overflow)
        return CDB_OK;
    if (db->idx_stage == NULL || db->idx_stage_size == 0 || klen > 0xFFFFu) {
        db->stage_idx_overflow = 1;
        return CDB_OK;
    }
    need = STAGE_IDX_HDR + klen;
    if (need > db->idx_stage_size || db->stage_idx_used > db->idx_stage_size - need) {
        db->stage_idx_overflow = 1;
        return CDB_OK;
    }

    b = stage_idx_bucket(store, idx_no, key, klen);
    rec_off = db->stage_idx_used;
    r = db->idx_stage + rec_off;

    cdb_store_u64(r, store, CDB_ORDER_BIG);
    cdb_store_u64(r + 8, entry, CDB_ORDER_BIG);
    cdb_store_u32(r + 16, db->stage_idx_buckets[b], CDB_ORDER_BIG);
    cdb_store_u16(r + 20, (uint16_t)klen, CDB_ORDER_BIG);
    r[22] = idx_no;
    r[23] = (uint8_t)(live ? 1u : 0u);
    if (klen)
        memcpy(r + STAGE_IDX_HDR, key, klen);

    db->stage_idx_buckets[b] = (uint32_t)rec_off;
    db->stage_idx_used += need;
    return CDB_OK;
}

cdb_status cdb_stage_idx_get(const cdb_db *db, uint64_t store, uint8_t idx_no, const uint8_t *key,
                             size_t klen, uint64_t *entry, int *live, int *found)
{
    unsigned b;
    uint32_t off;

    if (found == NULL)
        return CDB_E_INVALID_ARG;
    *found = 0;
    if (db == NULL || db->idx_stage == NULL || db->stage_idx_used == 0 || klen > 0xFFFFu)
        return CDB_OK;

    b = stage_idx_bucket(store, idx_no, key, klen);
    off = db->stage_idx_buckets[b];

    while (off != CDB_STAGE_NIL) {
        const uint8_t *r;
        uint16_t r_klen;
        if (off > db->stage_idx_used || db->stage_idx_used - off < STAGE_IDX_HDR)
            return CDB_E_CORRUPT;
        r = db->idx_stage + off;
        r_klen = cdb_load_u16(r + 20, CDB_ORDER_BIG);
        if (db->stage_idx_used - off < STAGE_IDX_HDR + (size_t)r_klen)
            return CDB_E_CORRUPT;
        if (cdb_load_u64(r, CDB_ORDER_BIG) == store && r[22] == idx_no && (size_t)r_klen == klen
            && (klen == 0 || memcmp(r + STAGE_IDX_HDR, key, klen) == 0)) {
            if (entry != NULL)
                *entry = cdb_load_u64(r + 8, CDB_ORDER_BIG);
            if (live != NULL)
                *live = r[23] ? 1 : 0;
            *found = 1;
            return CDB_OK;
        }
        off = cdb_load_u32(r + 16, CDB_ORDER_BIG);
    }
    return CDB_OK;
}

/* Journals one change. The payload (op byte + data) is assembled directly
 * at its final place inside record_buf, after the record header, so the
 * append does not copy it again. data may itself already lie inside
 * record_buf, hence memmove. The change is not applied until commit. */
static cdb_status tx_put_in(cdb_db *db, uint64_t store_id, uint64_t entry_id, uint8_t op,
                            const void *data, size_t len);

cdb_status cdb_tx_put(cdb_db *db, uint64_t store_id, uint64_t entry_id, uint8_t op,
                      const void *data, size_t len)
{
    cdb_status r;
    cdb_db_lock(db);
    r = tx_put_in(db, store_id, entry_id, op, data, len);
    cdb_db_unlock(db);
    return r;
}

static cdb_status tx_put_in(cdb_db *db, uint64_t store_id, uint64_t entry_id, uint8_t op,
                            const void *data, size_t len)
{
    uint8_t *payload = db->cfg.record_buf + CDB_RECORD_HEADER_SIZE;
    cdb_record r;
    const uint8_t *enc_key = NULL;
    /* #65: an attributed write reserves 8 body bytes for the stored principal. */
    size_t princ = db->has_identity ? sizeof(uint64_t) : 0u;
    /* The op byte plus the largest data the record (header + trailer + optional
     * principal suffix) leaves room for in record_buf. */
    size_t avail = db->cfg.record_buf_size - CDB_RECORD_HEADER_SIZE - CDB_RECORD_TRAILER_SIZE - 1u;
    cdb_status s;

    if (usable(db) != CDB_OK || !db->in_tx)
        return CDB_E_STATE;
    if (db->rotation_interval_days > 0 && db->rotation_expired
        && db->rotation_policy == CDB_ROTATION_REFUSE_WRITES)
        return CDB_E_SECURITY;
    /* The whole record (header, op byte, data, principal suffix, trailer) must
     * fit record_buf. */
    if (len > avail - princ || (data == NULL && len != 0))
        return CDB_E_INVALID_ARG;
    payload[0] = op;
    if (len)
        memmove(payload + 1, data, len);
    memset(&r, 0, sizeof r);
    r.kind = (uint8_t)CDB_RECORD_DATA;
    r.tx_id = db->tx_id;
    r.store_id = store_id;
    r.entry_id = entry_id;
    r.payload = payload;
    r.payload_len = (uint32_t)(len + 1u);
    if (db->in_crdt_import)
        r.flags |= (uint8_t)CDB_RECORD_FLAG_REPLICATED;
    /* #65: capture the writer's principal in the record so recovery replay
     * attributes the revision to the original writer, not the recovering
     * session. Only when an identity is active; without one the flag stays
     * clear and replay falls back to today's behavior (apply_change). */
    if (db->has_identity) {
        r.principal = db->active_identity.principal_id;
        r.flags |= CDB_RECORD_FLAG_PRINCIPAL;
    }

    r.domain_id = store_domain(db, store_id);
    if (r.domain_id != 0 && (enc_key = domain_page_key(db, r.domain_id, &r.key_version)) == NULL)
        return CDB_E_SECURITY;

    if (enc_key != NULL && db->aead_alg != CDB_AEAD_NONE) {
        r.flags |= CDB_RECORD_FLAG_ENCRYPTED;
        s = cdb_journal_append_crypto(&db->journal, &r, db->cfg.record_buf, db->cfg.record_buf_size,
                                      db->aead_alg, enc_key);
    } else {
        s = cdb_journal_append(&db->journal, &r, db->cfg.record_buf, db->cfg.record_buf_size);
    }
    /* Counted only once journaled: tx_data is the next record's ordinal. */
    if (s == CDB_OK) {
        db->tx_deltas++;
        db->tx_data++;
        /* F2 (#54): mark the transaction as carrying a document/table revision so
         * its commit emits exactly one CDB_AUDIT_REVISION governance event. The
         * catalog lookup runs at most once per tx (gated on !tx_has_revision) and
         * only for catalog-backed stores; a store with no catalog record, or a
         * non-revision model (time-series, vector, link), does not mark it. */
        if (!db->tx_has_revision && db->has_catalog) {
            cdb_store_info rinfo;
            if (cdb_catalog_get_store(&db->catalog, store_id, &rinfo) == CDB_OK
                && (rinfo.model == CDB_MODEL_DOCUMENT || rinfo.model == CDB_MODEL_RELATIONAL))
                db->tx_has_revision = 1;
        }
        /* Capture a post-commit trigger event for a matching store mutation
         * (#35, spec 11.9: triggers run after commit). Only data mutations with
         * a matching registered trigger are captured; the ring is drained after
         * the commit is durable. Overflow fails closed (ADR-3). */
        if (db->triggers.n_triggers > 0) {
            uint8_t ev = 0;
            if (op == CDB_OP_INSERT)
                ev = CDB_TRIGGER_AFTER_INSERT;
            else if (op == CDB_OP_REPLACE || op == CDB_OP_PATCH)
                ev = CDB_TRIGGER_AFTER_UPDATE;
            else if (op == CDB_OP_DELETE)
                ev = CDB_TRIGGER_AFTER_DELETE;
            if (ev != 0) {
                int matched = 0;
                for (size_t ti = 0; ti < db->triggers.n_triggers; ti++) {
                    const cdb_trigger_def *t = &db->triggers.triggers[ti];
                    if (t->store_id == store_id && (t->events & ev) != 0) {
                        matched = 1;
                        break;
                    }
                }
                if (matched) {
                    if (db->n_pending_triggers >= CDB_DB_MAX_PENDING_TRIGGERS)
                        return CDB_E_OUT_OF_BUDGET; /* never silently drop a trigger */
                    size_t pi = db->n_pending_triggers++;
                    db->pending_triggers[pi].store_id = store_id;
                    db->pending_triggers[pi].entry_id = entry_id;
                    db->pending_triggers[pi].event = ev;
                }
            }
        }
    }
    return s;
}

/* Journals a write-set key record (kind 4, spec 5.9.4, 14.4.7 rule 3):
 * target store = table, target entry = 0, payload = 4-byte index number +
 * 4-byte CRC32C of the encoded key. Counts only for collision detection. */
static cdb_status tx_put_key_in(cdb_db *db, uint64_t store_id, uint32_t index_num, const void *key,
                                size_t key_len);

cdb_status cdb_tx_put_key(cdb_db *db, uint64_t store_id, uint32_t index_num, const void *key,
                          size_t key_len)
{
    cdb_status r;
    cdb_db_lock(db);
    r = tx_put_key_in(db, store_id, index_num, key, key_len);
    cdb_db_unlock(db);
    return r;
}

static cdb_status tx_put_key_in(cdb_db *db, uint64_t store_id, uint32_t index_num, const void *key,
                                size_t key_len)
{
    uint8_t payload[CDB_WRITE_KEY_PAYLOAD_SIZE];
    cdb_record r;

    if (usable(db) != CDB_OK || !db->in_tx)
        return CDB_E_STATE;
    cdb_store_u32(payload + 0, index_num, db->pager.order);
    cdb_store_u32(payload + 4, cdb_crc32c(key, key_len), db->pager.order);
    memset(&r, 0, sizeof r);
    r.kind = (uint8_t)CDB_RECORD_WRITE_KEY;
    r.tx_id = db->tx_id;
    r.store_id = store_id;
    r.entry_id = 0;
    r.payload = payload;
    r.payload_len = CDB_WRITE_KEY_PAYLOAD_SIZE;
    return cdb_journal_append(&db->journal, &r, db->cfg.record_buf, db->cfg.record_buf_size);
}

/* Ensures a 1024-ID block is claimed for store and returns its next ID
 * without consuming it yet (spec 5.9.3). */
static cdb_status db_peek_entry_in(cdb_db *db, uint64_t store, const uint64_t *next_entry,
                                   uint64_t *id);

cdb_status cdb_db_peek_entry(cdb_db *db, uint64_t store, const uint64_t *next_entry, uint64_t *id)
{
    cdb_status r;
    cdb_db_lock(db);
    r = db_peek_entry_in(db, store, next_entry, id);
    cdb_db_unlock(db);
    return r;
}

static cdb_status db_peek_entry_in(cdb_db *db, uint64_t store, const uint64_t *next_entry,
                                   uint64_t *id)
{
    uint64_t floor, first;
    unsigned i;
    cdb_status s;

    for (i = 0; i < db->nid_ranges; i++) {
        if (db->id_ranges[i].store == store) {
            if (db->id_ranges[i].next < db->id_ranges[i].end) {
                *id = db->id_ranges[i].next;
                return CDB_OK;
            }
            db->id_ranges[i] = db->id_ranges[--db->nid_ranges];
            break;
        }
    }
    if ((s = prune_held_blocks(db)) != CDB_OK)
        return s;
    if (db->nid_ranges == CDB_COORD_MAX_BLOCKS) {
        /* Evict an in-memory range whose block was already folded into the
         * catalog and dropped from coord/<slot>. */
        for (i = 0; i < db->nid_ranges; i++) {
            unsigned j;
            int held = 0;
            for (j = 0; j < db->coord.me.nranges; j++)
                if (db->coord.me.ranges[j].store == db->id_ranges[i].store)
                    held = 1;
            if (!held) {
                db->id_ranges[i] = db->id_ranges[--db->nid_ranges];
                break;
            }
        }
        if (db->nid_ranges == CDB_COORD_MAX_BLOCKS)
            return CDB_E_OUT_OF_BUDGET;
    }
    floor = *next_entry ? *next_entry : 1u;
    if (db->has_catalog) {
        cdb_store_info info;
        s = cdb_catalog_get_store(&db->catalog, store, &info);
        if (s == CDB_OK && info.next_entry_id > floor)
            floor = info.next_entry_id;
        else if (s != CDB_OK && s != CDB_E_NOT_FOUND)
            return s;
    }
    /* The slot holds CDB_COORD_MAX_BLOCKS: this transaction has claimed more
     * new entry IDs than one process may hold before it reconciles. It is a
     * limit on the transaction, not on a value, so not CDB_E_OVERFLOW. #42
     * FR4.1 DEFER: lifting the per-tx 21-block (21,504-ID) ceiling needs
     * held-IDs-as-ranges, which changes the coordinator slot format (spec
     * 14.5); documented, not changed (README Known Issue 2, docs/BACKLOG.md). */
    if ((s = cdb_coord_claim_block(&db->coord, store, floor, &first)) != CDB_OK)
        return s == CDB_E_OVERFLOW ? CDB_E_OUT_OF_BUDGET : s;
    db->id_ranges[db->nid_ranges].store = store;
    db->id_ranges[db->nid_ranges].next = first;
    db->id_ranges[db->nid_ranges].end = first + CDB_COORD_ID_BLOCK;
    db->nid_ranges++;
    *id = first;
    return CDB_OK;
}

static uint64_t db_take_entry_in(cdb_db *db, uint64_t store, uint64_t *next_entry, int *dirty);

uint64_t cdb_db_take_entry(cdb_db *db, uint64_t store, uint64_t *next_entry, int *dirty)
{
    uint64_t r;
    cdb_db_lock(db);
    r = db_take_entry_in(db, store, next_entry, dirty);
    cdb_db_unlock(db);
    return r;
}

static uint64_t db_take_entry_in(cdb_db *db, uint64_t store, uint64_t *next_entry, int *dirty)
{
    uint64_t id = *next_entry ? *next_entry : 1u;
    unsigned i;
    for (i = 0; i < db->nid_ranges; i++) {
        if (db->id_ranges[i].store == store) {
            id = db->id_ranges[i].next++;
            if (db->id_ranges[i].next >= db->id_ranges[i].end)
                db->id_ranges[i] = db->id_ranges[--db->nid_ranges];
            break;
        }
    }
    if (id >= *next_entry)
        *next_entry = id + 1u;
    if (dirty != NULL)
        *dirty = 1;
    return id;
}

/* The commit stamp (spec 5.9.2, 14.4.4): the primary's clock in ns, kept
 * rising within this journal so the merge never reorders one process's own
 * transactions. */
static uint64_t next_stamp(cdb_db *db)
{
    int64_t t = cdb_coord_clock(&db->coord);
    uint64_t stamp = t > 0 ? (uint64_t)t : 0u;
    if (stamp <= db->last_stamp)
        stamp = db->last_stamp + 1u;
    db->last_stamp = stamp;
    return stamp;
}

/* An environment without a clock (no now function, or one that returns
 * CDB_E_UNSUPPORTED) is not an error: *have is 0. Other clock errors are
 * passed on. */
cdb_status cdb_db_now(cdb_db *db, int64_t *ns, int *have)
{
    cdb_status s;
    *ns = 0;
    *have = 0;
    if (db->env.ops->now == NULL)
        return CDB_OK;
    s = db->env.ops->now(db->env.ctx, ns);
    if (s == CDB_E_UNSUPPORTED) {
        *ns = 0;
        return CDB_OK;
    }
    if (s == CDB_OK)
        *have = 1;
    return s;
}

/* A transaction that journaled nothing needs no abort record. One whose
 * data records were all dropped still has records to close (14.4.9). */
static cdb_status append_abort(cdb_db *db)
{
    cdb_record r;
    if (db->journal.end == db->tx_start)
        return CDB_OK;
    memset(&r, 0, sizeof r);
    r.kind = (uint8_t)CDB_RECORD_ABORT;
    r.tx_id = db->tx_id;
    return cdb_journal_append(&db->journal, &r, db->cfg.record_buf, db->cfg.record_buf_size);
}

#define WS_CACHE_CAP 64u

struct ws_item {
    uint64_t store;
    uint64_t entry;   /* 0 for CDB_RECORD_WRITE_KEY */
    uint64_t key_tag; /* 8-byte payload of CDB_RECORD_WRITE_KEY */
};

static int ws_from_record(const cdb_record *r, struct ws_item *out)
{
    if (r->kind == CDB_RECORD_DATA) {
        out->store = r->store_id;
        out->entry = r->entry_id;
        out->key_tag = 0;
        return 1;
    }
    if (r->kind == CDB_RECORD_WRITE_KEY && r->payload_len == CDB_WRITE_KEY_PAYLOAD_SIZE) {
        out->store = r->store_id;
        out->entry = 0;
        out->key_tag = cdb_load_u64(r->payload, CDB_ORDER_LITTLE);
        return 1;
    }
    return 0;
}

static cdb_status own_has_item(cdb_db *db, const struct ws_item *own, unsigned nown,
                               uint64_t more_at, uint64_t own_end, const struct ws_item *needle,
                               int *match)
{
    uint64_t off;
    unsigned i;
    *match = 0;
    for (i = 0; i < nown; i++) {
        if (own[i].store == needle->store && own[i].entry == needle->entry
            && own[i].key_tag == needle->key_tag) {
            *match = 1;
            return CDB_OK;
        }
    }
    for (off = more_at; off < own_end;) {
        cdb_record r;
        struct ws_item it;
        uint64_t next;
        uint64_t at = off;
        cdb_status s = read_record(db, &db->journal, off, db->cfg.record_buf,
                                   db->cfg.record_buf_size, &r, &next);
        if (s != CDB_OK)
            return s;
        off = next;
        if (r.tx_id == db->tx_id && !cdb_tx_dropped(db, at) && ws_from_record(&r, &it)
            && it.store == needle->store && it.entry == needle->entry
            && it.key_tag == needle->key_tag) {
            *match = 1;
            return CDB_OK;
        }
    }
    return CDB_OK;
}

/* #42 FR1: the longest a prepared-tx collision waiter waits for one live
 * holder, in ns, from the holder's published estimate (ms). See the header. */
uint64_t cdb_tx_collision_wait_bound_ns(uint32_t estimate_ms)
{
    uint64_t ms;
    if (estimate_ms == CDB_COORD_ESTIMATE_UNKNOWN) {
        ms = CDB_TX_WAIT_HARD_CAP_MS;
    } else {
        ms = (uint64_t)estimate_ms + CDB_TX_WAIT_MARGIN_MS;
        if (ms > CDB_TX_WAIT_HARD_CAP_MS)
            ms = CDB_TX_WAIT_HARD_CAP_MS;
    }
    return ms * 1000000u; /* ms -> ns */
}

/* The monotonic clock in ns, or 0 without one. Used only on the collision-wait
 * path, which runs only when db->coord.have_mono (so mono is present). */
static int64_t db_mono_now(const cdb_db *db)
{
    int64_t ns;
    if (db->env.ops->mono != NULL && db->env.ops->mono(db->env.ctx, &ns) == CDB_OK)
        return ns;
    return 0;
}

/* Scans peer slot's journal above its archive mark for any transaction whose
 * write set overlaps this transaction's (spec 5.9.4). An overlapping
 * committed transaction or an overlapping earlier prepare rejects this
 * transaction with CDB_E_COLLISION; an overlapping later prepare is waited
 * out until it commits, aborts, or its coordinator dies, but only within the
 * estimate-derived bound (#42 FR1): past it the waiter returns CDB_E_BUSY
 * rather than stalling on an alive-but-slow holder. */
static cdb_status check_slot_collisions(cdb_db *db, unsigned slot, uint64_t my_stamp,
                                        const struct ws_item *own, unsigned nown, uint64_t more_at,
                                        uint64_t own_end)
{
    char path[CDB_DB_PATH_MAX];
    uint64_t mark = 0;
    int exists, waiting = 0, looked = 0, dead = 0;
    int64_t wait_start = 0;
    cdb_status s;

    if ((s = mark_get(db, slot, &mark)) != CDB_OK)
        return s;
    journal_paths(db, slot, path, NULL);

    for (;;) {
        uint64_t off, cur_tx = 0, prep_stamp = 0;
        int cur_overlap = 0, cur_prepared = 0, key_overlap = 0;
        /* A rollback drops the data records from ordinal p on (spec 14.4.9
         * rule 2), so the transaction overlaps while its first overlapping
         * data record is below every later rollback's p. */
        uint32_t cur_ord = 0, first_ov = UINT32_MAX;

        if ((s = env_exists(db, path, &exists)) != CDB_OK || !exists)
            return s;
        s = open_journal(db, slot);
        if (s == CDB_E_NOT_FOUND || s == CDB_E_CORRUPT || s == CDB_E_MALFORMED
            || s == CDB_E_UNSUPPORTED)
            return CDB_OK;
        if (s != CDB_OK)
            return s;
        if (memcmp(db->rj.hdr.db_id, db->pager.hs.record.db_id, 16) != 0
            || db->rj.hdr.slot != slot) {
            cdb_storage_close(&db->rj_st);
            return CDB_OK;
        }

        off = CDB_JOURNAL_HEADER_SIZE;
        for (;;) {
            cdb_record r;
            struct ws_item it;
            uint64_t next, counter;
            cdb_status rs = read_record(db, &db->rj, off, db->cfg.record_buf,
                                        db->cfg.record_buf_size, &r, &next);
            if (rs == CDB_E_SECURITY
                && enclave_index(db, cdb_load_u64(db->cfg.record_buf + 24, db->rj.order)) < 0) {
                off = next; /* a domain this process cannot write: no collision with it */
                continue;
            }
            if (rs == CDB_E_SECURITY) {
                cdb_storage_close(&db->rj_st);
                return rs;
            }
            if (rs != CDB_OK)
                break;
            off = next;
            if ((r.tx_id >> 48) != slot)
                continue;
            counter = r.tx_id & TX_COUNTER_MASK;
            if (r.kind == CDB_RECORD_DATA || r.kind == CDB_RECORD_WRITE_KEY) {
                int hit = 0;
                if (r.tx_id != cur_tx) {
                    cur_tx = r.tx_id;
                    cur_overlap = 0;
                    cur_prepared = 0;
                    prep_stamp = 0;
                    key_overlap = 0;
                    cur_ord = 0;
                    first_ov = UINT32_MAX;
                }
                /* Write-set keys are never dropped (rule 7), so one is
                 * still looked at after a data record overlapped. */
                if (counter > mark && !key_overlap
                    && (r.kind == CDB_RECORD_WRITE_KEY || first_ov == UINT32_MAX)
                    && ws_from_record(&r, &it)) {
                    if ((s = own_has_item(db, own, nown, more_at, own_end, &it, &hit)) != CDB_OK) {
                        cdb_storage_close(&db->rj_st);
                        return s;
                    }
                    if (hit && r.kind == CDB_RECORD_DATA)
                        first_ov = cur_ord;
                    else if (hit)
                        key_overlap = 1;
                    cur_overlap = key_overlap || first_ov != UINT32_MAX;
                }
                if (r.kind == CDB_RECORD_DATA)
                    cur_ord++;
            } else if (r.kind == CDB_RECORD_ROLLBACK && r.tx_id == cur_tx
                       && r.payload_len == CDB_ROLLBACK_PAYLOAD_SIZE) {
                uint32_t p = cdb_load_u32(r.payload, db->pager.order);
                if (first_ov != UINT32_MAX && first_ov >= p)
                    first_ov = UINT32_MAX;
                cur_overlap = key_overlap || first_ov != UINT32_MAX;
            } else if (r.kind == CDB_RECORD_PREPARE && r.tx_id == cur_tx
                       && r.payload_len == CDB_PREPARE_PAYLOAD_SIZE) {
                if (counter > mark) {
                    cur_prepared = 1;
                    prep_stamp = cdb_load_u64(r.payload, db->pager.order);
                }
            } else if (r.kind == CDB_RECORD_ABORT && r.tx_id == cur_tx) {
                cur_tx = 0;
                cur_overlap = 0;
                cur_prepared = 0;
            } else if (r.kind == CDB_RECORD_COMMIT && r.tx_id == cur_tx) {
                cdb_commit_info ci;
                if (cdb_commit_decode(&r, &ci, db->pager.order) == CDB_OK && counter > mark
                    && cur_overlap) {
                    cdb_storage_close(&db->rj_st);
                    return CDB_E_COLLISION;
                }
                cur_tx = 0;
                cur_overlap = 0;
                cur_prepared = 0;
            }
        }
        cdb_storage_close(&db->rj_st);

        if (cur_tx != 0 && cur_prepared && cur_overlap) {
            int64_t step, now;
            uint64_t bound;
            if (dead)
                return CDB_OK; /* read since its writer died: it can never commit (spec 5.9.4) */
            if (db->coord.have_mono) {
                /* Is its writer alive? The first look is a fresh one. If it is
                 * not, read the journal once more: it may have committed
                 * between that read and its end. */
                if (!looked && (s = cdb_coord_beat(&db->coord, 1)) != CDB_OK) {
                    if (s == CDB_E_BUSY)
                        db->failed = 1; /* the slot was lost (as in beat_only) */
                    return s;
                }
                looked = 1;
                if (!db->coord.peers[slot].live) {
                    dead = 1;
                    continue;
                }
            }
            if (prep_stamp < my_stamp || (prep_stamp == my_stamp && slot < db->coord.me.slot))
                return CDB_E_COLLISION;
            if (!db->coord.have_mono || db->env.ops->sleep == NULL)
                return CDB_OK;
            /* #42 FR1 (spec 5.9.4/5.9.5): bound the wait by the holder's
             * published completion estimate plus a margin, under a hard cap, so
             * an alive-but-slow (or malicious) holder cannot stall this waiter
             * forever. The estimate is untrusted cross-process input; the hard
             * cap inside cdb_tx_collision_wait_bound_ns bounds the wait
             * regardless of it. Fail closed: past the bound return CDB_E_BUSY
             * rather than looping without end. Elapsed is measured on the
             * monotonic clock, which never runs backwards. */
            now = db_mono_now(db);
            if (!waiting) {
                wait_start = now;
                waiting = 1;
            }
            bound = cdb_tx_collision_wait_bound_ns(db->coord.peers[slot].b.estimate_ms);
            if (now >= wait_start && (uint64_t)(now - wait_start) >= bound)
                return CDB_E_BUSY;
            step = db->coord.cfg.settle_ns > 0 ? db->coord.cfg.settle_ns : 100000;
            (void)db->env.ops->sleep(db->env.ctx, step);
            if ((s = beat_only(db)) != CDB_OK)
                return s;
            continue;
        }
        return CDB_OK;
    }
}

static cdb_status check_collisions(cdb_db *db, uint64_t own_end, uint64_t my_stamp)
{
    struct ws_item own[WS_CACHE_CAP];
    unsigned nown = 0, slot;
    uint64_t off = db->tx_start, more_at = own_end;
    cdb_status s;

    while (off < own_end) {
        cdb_record r;
        struct ws_item it;
        uint64_t next;
        if ((s = read_record(db, &db->journal, off, db->cfg.record_buf, db->cfg.record_buf_size, &r,
                             &next))
            != CDB_OK)
            return s;
        if (r.tx_id == db->tx_id && !cdb_tx_dropped(db, off) && ws_from_record(&r, &it)) {
            if (nown < WS_CACHE_CAP) {
                own[nown++] = it;
            } else {
                more_at = off;
                break;
            }
        }
        off = next;
    }
    for (slot = 0; slot < db->coord.hi; slot++) {
        if (slot == db->coord.me.slot)
            continue;
        if ((s = check_slot_collisions(db, slot, my_stamp, own, nown, more_at, own_end)) != CDB_OK)
            return s;
    }
    return CDB_OK;
}

/* #60 B1 consult: gathers this transaction's own write-set keys (data keys and
 * unique-index key-hash keys, dropped data records excluded) into out[0, cap),
 * mirroring check_collisions' own-key scan. On more than cap keys *overflow is
 * set and the caller rejects fail-closed (an uncounted key could be a missed
 * overlap -- the #33 loss class). Returns CDB_OK unless a journal read fails. */
static cdb_status gather_own_wsring_keys(cdb_db *db, cdb_wsring_key *out, size_t cap, size_t *nout,
                                         int *overflow)
{
    uint64_t off = db->tx_start, end = db->journal.end;
    cdb_status s;
    *nout = 0;
    *overflow = 0;
    while (off < end) {
        cdb_record r;
        uint64_t next, at = off;
        if ((s = read_record(db, &db->journal, off, db->cfg.record_buf, db->cfg.record_buf_size, &r,
                             &next))
            != CDB_OK)
            return s;
        off = next;
        if (r.tx_id != db->tx_id || cdb_tx_dropped(db, at))
            continue;
        if (r.kind == CDB_RECORD_DATA) {
            if (*nout >= cap) {
                *overflow = 1;
                return CDB_OK;
            }
            out[*nout].store = r.store_id;
            out[*nout].entry = r.entry_id;
            out[*nout].key_tag = 0;
            out[*nout].kind = CDB_WSRING_KIND_DATA;
            (*nout)++;
        } else if (r.kind == CDB_RECORD_WRITE_KEY && r.payload_len == CDB_WRITE_KEY_PAYLOAD_SIZE) {
            if (*nout >= cap) {
                *overflow = 1;
                return CDB_OK;
            }
            out[*nout].store = r.store_id;
            out[*nout].entry = 0;
            out[*nout].key_tag = cdb_load_u64(r.payload, CDB_ORDER_LITTLE);
            out[*nout].kind = CDB_WSRING_KIND_KEYHASH;
            (*nout)++;
        }
    }
    return CDB_OK;
}

/* #60 B1 consult: narrows the blanket "committed_seq moved -> COLLISION" gate.
 * When the archive sequence advanced from this transaction's base to the current
 * snapshot, read the reconciled-write-set ring from that snapshot and allow only
 * when it provably covers (base, current] AND none of this transaction's own
 * write-set keys intersect a reconciled key in that range; otherwise reject.
 * FAIL-CLOSED: the decision is carried solely in *allow, which the ring leaves 0
 * on any error/ambiguity (absent/torn/old ring, incomplete coverage, overflow),
 * so any path that cannot prove disjointness takes today's conservative reject
 * -- provably no-worse-than-current. */
static int wsring_allows_straddle(cdb_db *db, const cdb_header_state *hs)
{
    cdb_wsring_key own[WS_CACHE_CAP];
    uint8_t *region = db->pager.scratch; /* free during coordinate_commit */
    size_t nown = 0, rlen = 0;
    int overflow = 0, allow = 0;

    if (!wsring_active(db))
        return 0;
    if (gather_own_wsring_keys(db, own, WS_CACHE_CAP, &nown, &overflow) != CDB_OK || overflow)
        return 0; /* read error or too many own keys -> conservative reject */
    if (cdb_pager_read_wsring_region(&db->pager, &db->archive_st, hs, region, db->pager.page_size,
                                     &rlen)
        != CDB_OK)
        return 0; /* absent/unreadable ring -> conservative reject */
    (void)cdb_wsring_straddle_disjoint(region, rlen, db->pager.order, own, nown,
                                       db->pager.hs.record.committed_seq, hs->record.committed_seq,
                                       &allow);
    return allow;
}

/* CDB_E_COLLISION if another process reconciled into the archive since this
 * transaction's view and may have changed what it writes (spec 5.9.4). */
static cdb_status check_straddle(cdb_db *db)
{
    cdb_header_state hs;
    cdb_status s;
    if (cdb_coord_baton_held(&db->coord) && db->coord.live_others == 0)
        return CDB_OK;
    if ((s = cdb_header_open(&db->archive_st, &hs)) != CDB_OK)
        return s;
    if (hs.record.committed_seq != db->pager.hs.record.committed_seq
        && !wsring_allows_straddle(db, &hs))
        return CDB_E_COLLISION;
    return CDB_OK;
}

/* The coordination half of a commit (spec 5.9.4), run while the transaction
 * is still marked open so that heartbeats taken while it waits (the settle
 * interval, a joiner's first-commit wait, waiting out a later prepare) never
 * rebase and rotate the journal under it. Returns the stamp the commit
 * record carries; CDB_E_COLLISION when this transaction is the later
 * writer. */
static cdb_status coordinate_commit(cdb_db *db, uint64_t *stamp)
{
    cdb_record r;
    uint64_t prep_at;
    cdb_status s;

    s = cdb_coord_commit_ready(&db->coord);
    if (s == CDB_E_BUSY) {
        db->failed = 1; /* the slot was lost while silent (spec 5.9.6) */
        return s;
    }
    if (s != CDB_OK)
        return s;
    cdb_pager_set_reuse_below(&db->pager, db->coord.min_pin);
    if (cdb_coord_baton_held(&db->coord) && db->coord.max_cts > db->coord.me.cts
        && (s = cdb_coord_baton_release(&db->coord)) != CDB_OK)
        return s;

    /* If another process reconciled into the archive while this transaction
     * was open, its view was older than the archive and the reconciled write
     * sets are no longer in any journal (spec 5.9.4). #60 B1: rather than
     * reject every such straddle, consult the reconciled-write-set ring: allow
     * only a proven covered-and-disjoint straddle, otherwise reject. The ring
     * consult is fail-closed, so a disjoint writer proceeds while a
     * reconciled-away overlap -- and anything the ring cannot prove -- is still
     * rejected, exactly as before (ADR-0004). */
    if ((s = check_straddle(db)) != CDB_OK)
        return s;

    *stamp = next_stamp(db);
    if (db->coord.live_others == 0) {
        /* Only coordinator: nobody to prepare for or settle with. But a peer that
         * closed, or died, without the baton leaves its committed transactions
         * in its journal until someone reconciles them (spec 5.9.1). This
         * session's view may lack them, so they still count as earlier writers. */
        if (db->coord.journals_others == 0)
            return CDB_OK;
        if ((s = check_collisions(db, db->journal.end, *stamp)) != CDB_OK)
            return s;
        return check_straddle(db);
    }

    /* Prepare, settle, scan (spec 5.9.4, 14.4.7 rule 4). */
    {
        uint8_t prep[CDB_PREPARE_PAYLOAD_SIZE];
        cdb_store_u64(prep, *stamp, db->pager.order);
        memset(&r, 0, sizeof r);
        r.kind = (uint8_t)CDB_RECORD_PREPARE;
        r.tx_id = db->tx_id;
        r.payload = prep;
        r.payload_len = CDB_PREPARE_PAYLOAD_SIZE;
        prep_at = db->journal.end;
        if ((s = cdb_journal_append(&db->journal, &r, db->cfg.record_buf, db->cfg.record_buf_size))
            != CDB_OK)
            return s;
    }
    /* Other processes read this journal while it is unsynced: the page
     * cache shares it, so no sync is needed for them to see it. */
    if (db->coord.have_mono && db->env.ops->sleep != NULL && db->coord.cfg.settle_ns > 0)
        (void)db->env.ops->sleep(db->env.ctx, db->coord.cfg.settle_ns);
    if ((s = check_collisions(db, prep_at, *stamp)) != CDB_OK)
        return s;
    /* Again: a peer may have reconciled since the first look, and removed or
     * rotated its journal before the scan reached it. What the scan could no
     * longer find is then in the archive. */
    return check_straddle(db);
}

static cdb_status tx_commit_locked(cdb_db *db)
{
    uint8_t info[CDB_COMMIT_PAYLOAD_SIZE + 72];
    cdb_commit_info ci;
    cdb_record r;
    uint64_t stamp = 0, record_at, counter;
    cdb_status s;
    size_t sig_len = 0;

    if (usable(db) != CDB_OK || !db->in_tx)
        return CDB_E_STATE;
    /* An empty transaction leaves no trace and uses no commit number. One
     * whose changes were all rolled back ends with an abort record, which
     * closes its run of records (14.4.9 rule 5). */
    if (db->tx_deltas == 0) {
        s = db->failed ? CDB_OK : append_abort(db);
        db->in_tx = 0;
        db->tx_nonjournaled_count = 0; /* #67: clear crossing count with in_tx */
        return s;
    }

    s = coordinate_commit(db, &stamp);
    if (s != CDB_OK) {
        /* The transaction ends here: an abort record closes its run of
         * records, so neither replay nor another process's scan counts it. */
        cdb_status as = db->failed ? CDB_OK : append_abort(db);
        db->in_tx = 0;
        db->tx_nonjournaled_count = 0; /* #67: clear crossing count with in_tx */
        if (as != CDB_OK)
            return as;
        /* Alone, what it collided with is in the journal of a process that is
         * gone: nobody else will merge it, so without this every retry would
         * collide again. */
        if (s == CDB_E_COLLISION && db->op_depth <= 1 && db->coord.live_others == 0
            && db->coord.journals_others > 0 && (as = cdb_db_reconcile(db)) != CDB_E_BUSY)
            return as != CDB_OK ? as : s;
        /* A rejected writer moves to the current archive at once, so its
         * retry sees what it collided with (spec 5.9.4). */
        if (s == CDB_E_COLLISION && db->op_depth <= 1 && !cdb_coord_baton_held(&db->coord)
            && (as = rebase(db)) != CDB_OK)
            return as;
        return s;
    }
    db->in_tx = 0;
    db->tx_nonjournaled_count = 0; /* #67: clear crossing count with in_tx */

    /* Build and append the commit record (spec 14.4.4). Its presence in
     * the journal is what makes the transaction count at replay. The commit
     * number is left 0: reconciliation assigns it (spec 5.9.2). When a
     * prepare record was written, it carries the same stamp. */
    memset(&ci, 0, sizeof ci);
    ci.timestamp = stamp;
    ci.delta_count = db->tx_deltas;
    ci.track_mask = 1u << CDB_COMPANION_MAIN_JOURNAL;
    cdb_commit_encode(&ci, info, db->pager.order);
    /* Spec 12.5: only CDB_SIGN_EVERY_REVISION signs commit records (the default
     * CDB_SIGN_AUDIT_ONLY signs audit-series events, not commits). The
     * signature covers sha256 of the first 32 payload bytes and is verified on
     * every read path (see verify_commit_sig). Randomness routes through the
     * environment RNG (FR1); fail closed when a required signature cannot be
     * produced rather than writing an unsigned commit (FR2). */
    if (db->has_identity && db->signing_policy == CDB_SIGN_EVERY_REVISION) {
        uint8_t h[32];
        size_t slen = 0;
        cdb_crypto_sha256(info, 32, h);
        s = cdb_identity_sign_env(&db->env, &db->active_identity, h, 32,
                                  info + CDB_COMMIT_PAYLOAD_SIZE, &slen);
        if (s != CDB_OK)
            return s;
        sig_len = (uint16_t)slen; /* tagged blob [sig_alg:1][body] (spec 12.5) */
        cdb_store_u16(info + 32, (uint16_t)sig_len, db->pager.order);
    }
    memset(&r, 0, sizeof r);
    r.kind = (uint8_t)CDB_RECORD_COMMIT;
    if (db->tx_ndrops > 0)
        r.flags = (uint8_t)CDB_RECORD_FLAG_ROLLBACKS;
    r.tx_id = db->tx_id;
    r.payload = info;
    r.payload_len = (uint32_t)(CDB_COMMIT_PAYLOAD_SIZE + sig_len);
    record_at = db->journal.end;
    if ((s = cdb_journal_append(&db->journal, &r, db->cfg.record_buf, db->cfg.record_buf_size))
        != CDB_OK)
        return s;

    /* Durability (spec 3.1): FULL syncs the journal now, so the commit
     * survives a power loss once this returns. NORMAL syncs every Nth
     * commit, so up to N-1 recent commits can be lost. OFF never syncs
     * here; reconciliation and close make the changes durable. */
    switch (db->tx_durability) {
    case CDB_DURABILITY_FULL:
        if ((s = cdb_storage_sync(&db->journal_st)) != CDB_OK)
            return s;
        db->unsynced = 0;
        break;
    case CDB_DURABILITY_NORMAL:
        if (++db->unsynced >= db->cfg.normal_sync_every) {
            if ((s = cdb_storage_sync(&db->journal_st)) != CDB_OK)
                return s;
            db->unsynced = 0;
        }
        break;
    default: db->unsynced++; break;
    }

    counter = db->tx_id & TX_COUNTER_MASK;
    /* The transaction is committed; make it visible through the pager. Its
     * commit number is the one reconciliation will give it while this
     * session is the only one contributing, and 0 on an overlay (spec 5.9.2). */
    s = apply_range(db, &db->journal, db->tx_id, db->tx_start, record_at,
                    db->fresh ? db->applied + 1u : 0u, db->tx_ndrops > 0, NULL);
    if (s == CDB_E_BUSY && cdb_coord_baton_held(&db->coord)) {
        /* A standing baton expired while applying: give it up and replay
         * onto the overlay instead (spec 5.9.8). */
        db->last_tx = counter;
        /* #38 F2: stamp distinct per-record clocks here too, exactly as the
         * normal commit path does, before flushing — otherwise a multi-record
         * replicated transaction committed via this branch would export equal
         * clocks and import would drop all but one record. */
        if (db->peer_id != 0 && !db->in_crdt_import
            && (s = crdt_stamp_commit(db, counter, record_at)) != CDB_OK) {
            db->failed = 1;
            return s;
        }
        crdt_commit_pending(db);
        if ((s = cdb_coord_baton_release(&db->coord)) == CDB_OK)
            s = rebase(db);
        if (s != CDB_OK)
            db->failed = 1;
        return s;
    }
    if (s != CDB_OK) {
        db->failed = 1; /* the journal holds it; reopening replays it */
        return s;
    }
    if (db->fresh)
        db->applied++;
    db->last_tx = counter;
    crdt_commit_pending(db);
    if (db->peer_id != 0 && !db->in_crdt_import
        && (s = crdt_stamp_commit(db, counter, record_at)) != CDB_OK) {
        db->failed = 1;
        return s;
    }
    /* F2 (#54): a committed transaction that mutated a document/table store emits
     * exactly one CDB_AUDIT_REVISION governance event, attributed to the active
     * principal or to 0 when none is registered (db_governance_audit guard shape,
     * mirroring KEY_OP/SCHEMA/BATON). Emit after the commit is applied and visible
     * and the tx is closed, so the audit append (which continues the chain) cannot
     * be discarded. Best-effort: a failed append never fails or undoes the
     * already-committed revision. */
    if (db->tx_has_revision) {
        db->tx_has_revision = 0;
        db_governance_audit(db, CDB_AUDIT_REVISION, 0, 0, CDB_GOV_SUBOP_REVISION);
    }
    return CDB_OK;
}

cdb_status cdb_tx_commit(cdb_db *db)
{
    cdb_coord_status_save sv;
    cdb_status s;
    db_lock(db);
    cdb_coord_status_begin(&db->coord, CDB_COORD_OP_COMMIT, &sv);
    s = tx_commit_locked(db);
    cdb_coord_status_end(&db->coord, &sv);
    db_unlock(db);
    /* Fire post-commit triggers (#35, spec 11.6/11.9) now that the commit record
     * is durable and the lock is released (a trigger proc may open a sub-tx).
     * ADR-4: a trigger error surfaces as the commit status but does not undo the
     * already-committed base mutation. On a failed commit, drop captured events.*/
    if (s == CDB_OK && !db->in_tx && db->n_pending_triggers > 0) {
        cdb_status ts = drain_pending_triggers(db);
        if (ts != CDB_OK)
            s = ts;
    } else if (s != CDB_OK) {
        db->n_pending_triggers = 0;
    }
    /* A used-up entry-ID block is released only once reconciliation has
     * recorded its store's next entry ID (prune_held_blocks), and the slot
     * holds at most CDB_COORD_MAX_BLOCKS (spec 5.9.3). Reconcile when half
     * are held, so a long run of commits never runs out; not inside an
     * operation scope, whose slot pointers reconciliation may free.
     *
     * The transaction is durable by now, so its status is the commit's:
     * reporting a failed reconcile here would read as a failed commit, and a
     * caller retrying it would write the same changes twice. A reconcile
     * that fails (or finds another process holding the baton) leaves the
     * blocks held; a later commit tries again, a claim past the limit is
     * CDB_E_OUT_OF_BUDGET, and a failure that breaks the database marks it
     * failed, which the next call reports. */
    if (s == CDB_OK && !db->in_tx && db->op_depth == 0
        && db->coord.me.nranges > CDB_COORD_MAX_RANGES / 2 && cdb_db_reconcile(db) == CDB_OK) {
        db_lock(db);
        (void)release_held_blocks(db);
        db_unlock(db);
    }
    return s;
}

/* Nothing was applied, so aborting only needs an abort record, which ends
 * the transaction's run of records for the replay scan. Records without a
 * commit record are never applied. */
cdb_status cdb_tx_abort(cdb_db *db)
{
    cdb_status s;
    db_lock(db);
    if (usable(db) != CDB_OK || !db->in_tx) {
        db_unlock(db);
        return CDB_E_STATE;
    }
    s = append_abort(db);
    db->in_tx = 0;
    db->tx_nonjournaled_count = 0; /* #67: clear crossing count with in_tx */
    db->n_pending_triggers = 0;    /* #35: aborted mutations fire no triggers */
    db_unlock(db);
    return s;
}

/* -------------------------------------------------------- savepoints */

cdb_status cdb_tx_savepoint(cdb_db *db, cdb_tx_mark *mark)
{
    cdb_status s = CDB_OK;
    if (mark == NULL)
        return CDB_E_INVALID_ARG;
    db_lock(db);
    if (usable(db) != CDB_OK || !db->in_tx) {
        s = CDB_E_STATE;
    } else {
        memset(mark, 0, sizeof *mark);
        mark->tx_id = db->tx_id;
        mark->off = db->journal.end;
        mark->data = db->tx_data;
        mark->deltas = db->tx_deltas;
        mark->stage_used = db->stage_used;
        mark->stage_overflow = db->stage_overflow;
        mark->stage_removals = db->stage_removals;
        mark->stage_idx_used = db->stage_idx_used;
        mark->stage_idx_overflow = db->stage_idx_overflow;
        /* #67: snapshot the non-journaled-change count (pure read under db_lock).
         * cdb_tx_rollback_to admits a rollback to this mark only while the live
         * count still equals this snapshot. */
        mark->nonjournaled_count = db->tx_nonjournaled_count;
    }
    db_unlock(db);
    return s;
}

/* The index stage only ever appends (cdb_stage_idx_put), so cutting it
 * back to an earlier length and relinking its chains gives exactly the
 * stage it was then. */
static void stage_idx_rewind(cdb_db *db, size_t used, int overflow)
{
    size_t off = 0;
    db->stage_idx_used = used;
    db->stage_idx_overflow = overflow;
    memset(db->stage_idx_buckets, 0xFF, sizeof db->stage_idx_buckets);
    while (off + STAGE_IDX_HDR <= used) {
        uint8_t *r = db->idx_stage + off;
        size_t klen = cdb_load_u16(r + 20, CDB_ORDER_BIG);
        unsigned b =
            stage_idx_bucket(cdb_load_u64(r, CDB_ORDER_BIG), r[22], r + STAGE_IDX_HDR, klen);
        cdb_store_u32(r + 16, db->stage_idx_buckets[b], CDB_ORDER_BIG);
        db->stage_idx_buckets[b] = (uint32_t)off;
        off += STAGE_IDX_HDR + klen;
    }
}

/* Public wrapper so stores (e.g. cdb_table's refused-delete rollback, #40
 * FR2) can undo index staging without reaching into the internals. A no-op
 * when the stage is not configured. */
void cdb_stage_idx_rewind(cdb_db *db, size_t used, int overflow)
{
    if (db == NULL || db->idx_stage == NULL)
        return;
    stage_idx_rewind(db, used, overflow);
}

/* Drops every change the open transaction made after mark (spec 11.12.3,
 * 14.4.9): a rollback record names the dropped ordinals for replay, the
 * in-memory ranges let the transaction's own reads skip them, and the
 * staging goes back to what it was at the mark. */
/* #42 FR4.2 / #67: a rollback to a savepoint undoes only journaled data records
 * (dropped as ranges below). It still does NOT *undo* non-journaled state written
 * straight through after the mark — time-series retention settings, enclave create
 * /open, master/enclave key rotation, RBAC register-principal/grant-role and
 * trigger register/unregister. Previously such a rollback SUCCEEDED yet silently
 * left that change applied (a silent, incorrect rollback). As of #67 it now FAILS
 * CLOSED: a rollback to a mark crossed by a non-journaled change is REFUSED with
 * CDB_E_STATE and changes nothing (see the tx_nonjournaled_count check below), so
 * no rollback ever reports success while leaving post-mark state applied. The op
 * itself stays allowed; only the un-undoable rollback is refused. TRUE REVERSAL
 * of those non-journaled changes remains future work (documented, not implemented;
 * docs/BACKLOG.md). A rollback NOT crossed by a non-journaled change behaves exactly
 * as before. */
cdb_status cdb_tx_rollback_to(cdb_db *db, const cdb_tx_mark *mark)
{
    cdb_tx_drop drops[CDB_TX_MAX_DROPS];
    uint32_t ndrops;
    cdb_status s = CDB_OK;
    if (mark == NULL)
        return CDB_E_INVALID_ARG;
    db_lock(db);
    if (usable(db) != CDB_OK || !db->in_tx || mark->tx_id != db->tx_id
        || mark->off > db->journal.end || mark->data > db->tx_data) {
        db_unlock(db);
        return CDB_E_STATE;
    }
    /* #67 fail-closed: if a non-journaled straight-through change happened in the
     * interval (mark, now], the live count no longer equals the mark's snapshot.
     * Such a rollback cannot faithfully undo everything after the mark, so refuse
     * it (CDB_E_STATE) BEFORE dropping any record — change nothing, leave the
     * transaction open and consistent. This is a pure compare with no side effect:
     * repeating it yields CDB_E_STATE every time. A rollback not so crossed
     * (counts equal) proceeds exactly as before. The read is under db_lock. */
    if (db->tx_nonjournaled_count != mark->nonjournaled_count) {
        db_unlock(db);
        return CDB_E_STATE;
    }
    /* Only data records are ever dropped; a rollback that drops none
     * writes nothing (14.4.9 rule 2). */
    if (mark->data < db->tx_data) {
        uint8_t payload[CDB_ROLLBACK_PAYLOAD_SIZE];
        cdb_record r;
        memcpy(drops, db->tx_drops, sizeof drops);
        ndrops = db->tx_ndrops;
        if ((s = drops_add(drops, &ndrops, mark->data, db->tx_data, mark->off, db->journal.end))
            != CDB_OK) {
            db_unlock(db);
            return s;
        }
        cdb_store_u32(payload, mark->data, db->pager.order);
        cdb_store_u32(payload + 4, db->tx_data, db->pager.order);
        memset(&r, 0, sizeof r);
        r.kind = (uint8_t)CDB_RECORD_ROLLBACK;
        r.tx_id = db->tx_id;
        r.payload = payload;
        r.payload_len = CDB_ROLLBACK_PAYLOAD_SIZE;
        if ((s = cdb_journal_append(&db->journal, &r, db->cfg.record_buf, db->cfg.record_buf_size))
            != CDB_OK) {
            db_unlock(db);
            return s;
        }
        memcpy(db->tx_drops, drops, sizeof drops);
        db->tx_ndrops = ndrops;
        db->tx_deltas = mark->deltas;
    }
    cdb_doc_stage_rewind(db, mark->stage_used, mark->stage_overflow, mark->stage_removals);
    if (db->idx_stage != NULL)
        stage_idx_rewind(db, mark->stage_idx_used, mark->stage_idx_overflow);
    while (db->n_crdt_pend > 0 && db->crdt_pend_ord[db->n_crdt_pend - 1u] >= mark->data)
        db->n_crdt_pend--;
    /* #38: drop staged convergence records at or past the savepoint too. */
    while (db->n_crdt_rec_pend > 0 && db->crdt_rec_pend_ord[db->n_crdt_rec_pend - 1u] >= mark->data)
        db->n_crdt_rec_pend--;
    db_unlock(db);
    return CDB_OK;
}

/* -------------------------------------------------------- reconcile/close */

/* Replaces the journal with an empty one unsealed from the current archive
 * state. Called after every archive commit made while nothing in the journal
 * is above the watermark: reconciliation, catalog changes and compaction.
 * The new journal is written under a temporary name and renamed over the
 * old one, so a crash always leaves exactly one journal (spec 14.4.6). */
static cdb_status rotate_journal(cdb_db *db)
{
    cdb_storage old = db->journal_st;
    cdb_status s;
    /* The archive commit has already happened, so the current committed
     * sequence is the state the new journal applies on top of. */
    if ((s = new_journal(db, db->journal_tmp, db->pager.hs.record.committed_seq)) != CDB_OK)
        return s;
    cdb_storage_close(&old);
    if ((s = db->env.ops->rename(db->env.ctx, db->journal_tmp, db->journal_path)) != CDB_OK)
        return s;
    db->unsynced = 0;
    return env_sync_dir(db, db->workdir);
}

/* Releases the baton and rebases when an archive write or fence check fails
 * because the baton was lost (spec 5.9.8). */
static cdb_status on_baton_err(cdb_db *db, cdb_status s)
{
    if (s == CDB_E_BUSY) {
        (void)cdb_coord_baton_release(&db->coord);
        (void)rebase(db);
    }
    return s;
}

/* Takes the baton if needed, commits every slot's applied changes to the
 * archive, and leaves the baton held so a caller (catalog change,
 * compaction, close) can continue under the same baton session (spec 5.9.8).
 * When closing is 0, the journal is rotated and the reader pin updated. */
static cdb_status reconcile_hold_body(cdb_db *db, int closing);

static cdb_status reconcile_hold(cdb_db *db, int closing)
{
    cdb_coord_status_save sv;
    cdb_status s;
    cdb_coord_status_begin(&db->coord, CDB_COORD_OP_RECONCILE, &sv);
    s = reconcile_hold_body(db, closing);
    cdb_coord_status_end(&db->coord, &sv);
    return s;
}

static cdb_status reconcile_hold_body(cdb_db *db, int closing)
{
    int keep_in_use;
    cdb_status s;

    if (usable(db) != CDB_OK || db->in_tx)
        return CDB_E_STATE;
    if ((s = beat_only(db)) != CDB_OK)
        return s;
    if (!cdb_coord_baton_held(&db->coord)) {
        int granted = 0;
        if ((s = cdb_coord_baton_take(&db->coord, 0, &granted)) != CDB_OK)
            return s;
        if (!granted)
            return CDB_E_BUSY;
    }
    if ((s = fence_and_pins(db)) != CDB_OK)
        return on_baton_err(db, s);
    if (db->unsynced > 0) {
        if ((s = cdb_storage_sync(&db->journal_st)) != CDB_OK)
            return s;
        db->unsynced = 0;
    }
    keep_in_use = !closing || !db->coord.holding_all;

    /* Fast path: this process held the baton from the last archive commit
     * and no other slot has a journal, so its pager already holds the exact
     * state to commit. */
    if (db->fresh && db->coord.journals_others == 0) {
        int in_use = (journal_slot(db)->state & COMPANION_IN_USE) != 0;
        cdb_pager_set_guard(&db->pager, pager_coord_guard, &db->coord);
        if (db->applied != watermark_of(db) || db->pager.dirty || in_use != keep_in_use
            || db->last_tx > db->my_mark || db->coord.me.nranges > 0) {
            if ((s = cdb_doc_flush_pools(db)) != CDB_OK || (s = raise_block_counters(db)) != CDB_OK
                || (s = stage_own_mark(db)) != CDB_OK)
                return on_baton_err(db, s);
            set_journal_slot(db, keep_in_use, db->applied);
            if ((s = fence_and_pins(db)) != CDB_OK || (s = cdb_pager_commit(&db->pager)) != CDB_OK)
                return on_baton_err(db, s);
            cdb_vec_accel_committed(db); /* the mirrors had all of it (spec 18.6) */
            own_mark_committed(db);
            if (!closing && (s = prune_held_blocks(db)) != CDB_OK)
                return s;
        }
        if (!closing) {
            cdb_slots_shrink(db, &db->pool_slots);
            cdb_slots_shrink(db, &db->vec_slots);
            cdb_slots_shrink(db, &db->ts_slots);
            cdb_slots_shrink(db, &db->table_slots);
            if (db->last_tx <= db->my_mark && db->journal.end > CDB_JOURNAL_HEADER_SIZE) {
                if ((s = rotate_journal(db)) != CDB_OK)
                    return s;
            }
            if ((s = pin_archive(db)) != CDB_OK)
                return s;
        }
        return CDB_OK;
    }

    if ((s = pager_reload(db)) != CDB_OK || (s = cdb_pager_set_private(&db->pager, NULL)) != CDB_OK)
        return s;
    cdb_pager_set_guard(&db->pager, pager_coord_guard, &db->coord);
    cdb_pager_set_reuse_below(&db->pager, db->coord.min_pin);
    release_slots(db);
    if ((s = cdb_catalog_open(&db->catalog, &db->pager, &db->cfg.catalog_work,
                              db->cfg.catalog_page))
        != CDB_OK)
        return s;
    if ((s = merge_journals(db, keep_in_use)) != CDB_OK)
        return on_baton_err(db, s);
    db->fresh = 1;
    if (!closing) {
        if ((s = rotate_journal(db)) != CDB_OK || (s = pin_archive(db)) != CDB_OK)
            return s;
    }
    return CDB_OK;
}

/* Commits every applied change to the archive (spec 3.2, 5.9.1). Not allowed
 * with a transaction open. The new watermark is stored in the same header
 * commit as the pages, so the archive and the watermark always agree. */
cdb_status cdb_db_reconcile(cdb_db *db)
{
    cdb_status s;
    int acquired;
    db_lock(db);
    /* FR3/AC6 (spec 12.7): acquiring the baton here is a coordinator handoff to
     * this process. Detect the not-held -> held transition so a BATON audit
     * event is recorded for the genuine handoff only, not for a reconcile that
     * already held a standing baton. */
    acquired = !cdb_coord_baton_held(&db->coord);
    s = reconcile_hold(db, 0);
    if (s == CDB_OK)
        s = finish_baton(db);
    /* Emit after the reconcile has committed so the audit append cannot be
     * discarded by the reconcile's pager reload. Attributed-governance scope
     * (see db_governance_audit); best-effort. */
    if (s == CDB_OK && acquired)
        db_governance_audit(db, CDB_AUDIT_BATON, 0, 0, CDB_GOV_SUBOP_BATON_ACQUIRE);
    db_unlock(db);
    return s;
}

cdb_status cdb_db_reconcile_request(cdb_db *db)
{
    int granted = 0;
    cdb_status s;
    db_lock(db);
    s = usable(db);
    if (s == CDB_OK && db->in_tx)
        s = CDB_E_STATE;
    if (s == CDB_OK && db->unsynced > 0 && (s = cdb_storage_sync(&db->journal_st)) == CDB_OK)
        db->unsynced = 0;
    if (s == CDB_OK && !cdb_coord_baton_held(&db->coord)) {
        s = cdb_coord_baton_try(&db->coord, 0, &granted);
        if (s == CDB_OK && !granted && (s = cdb_coord_baton_release(&db->coord)) == CDB_OK)
            s = cdb_coord_request_reconcile(&db->coord, 1); /* the holder will */
    }
    if (s == CDB_OK && cdb_coord_baton_held(&db->coord) && (s = reconcile_hold(db, 0)) == CDB_OK)
        s = finish_baton(db);
    db_unlock(db);
    return s;
}

/* Common start of every catalog change: no transaction may be open, a
 * catalog must be configured (CDB_E_UNSUPPORTED otherwise), and everything
 * applied so far is reconciled first under the baton. The catalog change
 * then commits on its own, after which finish_archive_op rotates the journal
 * and finishes the baton session (spec 4, 5.9.8). */
static cdb_status catalog_ready(cdb_db *db)
{
    if (usable(db) != CDB_OK || db->in_tx)
        return CDB_E_STATE;
    if (!db->has_catalog)
        return CDB_E_UNSUPPORTED;
    return reconcile_hold(db, 0);
}

static cdb_status finish_archive_op(cdb_db *db, cdb_status op_status)
{
    cdb_status s;
    if (op_status != CDB_OK) {
        if (cdb_coord_baton_held(&db->coord)
            && (op_status == CDB_E_BUSY || db->coord.live_others > 0
                || cdb_coord_baton_wanted(&db->coord)))
            (void)cdb_coord_baton_release(&db->coord);
        if (db->pager.dirty || !cdb_coord_baton_held(&db->coord))
            (void)rebase(db);
        return op_status;
    }
    if ((s = rotate_journal(db)) != CDB_OK || (s = pin_archive(db)) != CDB_OK)
        return s;
    return finish_baton(db);
}

static cdb_status db_create_store_in(cdb_db *db, const char *name, size_t len, uint32_t model,
                                     uint64_t *id);

cdb_status cdb_db_create_store(cdb_db *db, const char *name, size_t len, uint32_t model,
                               uint64_t *id)
{
    cdb_status r;
    cdb_db_lock(db);
    r = db_create_store_in(db, name, len, model, id);
    cdb_db_unlock(db);
    return r;
}

static cdb_status db_create_store_in(cdb_db *db, const char *name, size_t len, uint32_t model,
                                     uint64_t *id)
{
    cdb_status s = catalog_ready(db);
    if (s != CDB_OK)
        return s;
    return finish_archive_op(db, cdb_catalog_create_store(&db->catalog, name, len, model, id));
}

static cdb_status db_create_store_paged_in(cdb_db *db, const char *name, size_t len, uint32_t model,
                                           uint32_t page_log2, uint64_t *id)
{
    cdb_status s = catalog_ready(db);
    if (s != CDB_OK)
        return s;
    /* The catalog validates page_log2 fail-closed and, for a non-default size,
     * creates + co-commits the matching page-size zone with the store record; a
     * failure path leaves the uncommitted zone, which finish_archive_op rebases
     * away (atomic -- no store, no zone). */
    return finish_archive_op(
        db, cdb_catalog_create_store_paged(&db->catalog, name, len, model, page_log2, id));
}

cdb_status cdb_db_create_store_paged(cdb_db *db, const char *name, size_t len, uint32_t model,
                                     uint32_t page_log2, uint64_t *id)
{
    cdb_status r;
    cdb_db_lock(db);
    r = db_create_store_paged_in(db, name, len, model, page_log2, id);
    cdb_db_unlock(db);
    return r;
}

static cdb_status db_create_store_in_enclave_in(cdb_db *db, const char *name, size_t len,
                                                uint32_t model, uint64_t enclave_id, uint64_t *id)
{
    cdb_status s;
    /* CR5 scope guard (fail-closed): only the document model is wired for enclave
     * membership this slice -- its data pages, nibblets and indexes all stamp the
     * domain. Any other model is refused rather than created with pages that would
     * be written in the clear. */
    if (model != CDB_MODEL_DOCUMENT)
        return CDB_E_UNSUPPORTED;
    if (enclave_id == 0)
        return CDB_E_INVALID_ARG;
    /* The enclave must be open/attached so its page key is in the slot; otherwise
     * the store's pages could not be encrypted. Fail closed rather than create a
     * store whose domain key is absent. */
    if (enclave_index(db, enclave_id) < 0)
        return CDB_E_SECURITY;
    if ((s = catalog_ready(db)) != CDB_OK)
        return s;
    return finish_archive_op(
        db, cdb_catalog_create_store_domained(&db->catalog, name, len, model, enclave_id, id));
}

cdb_status cdb_db_create_store_in_enclave(cdb_db *db, const char *name, size_t len, uint32_t model,
                                          uint64_t enclave_id, uint64_t *id)
{
    cdb_status r;
    cdb_db_lock(db);
    r = db_create_store_in_enclave_in(db, name, len, model, enclave_id, id);
    cdb_db_unlock(db);
    return r;
}

/* A read: no reconcile and no rotation needed, but rebases if the archive
 * has moved. */
static cdb_status db_find_store_in(cdb_db *db, const char *name, size_t len, uint64_t *id,
                                   int *found);

cdb_status cdb_db_find_store(cdb_db *db, const char *name, size_t len, uint64_t *id, int *found)
{
    cdb_status r;
    cdb_db_lock(db);
    r = db_find_store_in(db, name, len, id, found);
    cdb_db_unlock(db);
    return r;
}

static cdb_status db_find_store_in(cdb_db *db, const char *name, size_t len, uint64_t *id,
                                   int *found)
{
    cdb_status s;
    if (usable(db) != CDB_OK)
        return CDB_E_STATE;
    if (!db->has_catalog)
        return CDB_E_UNSUPPORTED;
    if ((s = heartbeat(db)) != CDB_OK)
        return s;
    return cdb_catalog_find_store(&db->catalog, name, len, id, found);
}

static cdb_status db_drop_store_in(cdb_db *db, uint64_t id);

cdb_status cdb_db_drop_store(cdb_db *db, uint64_t id)
{
    cdb_status r;
    cdb_db_lock(db);
    r = db_drop_store_in(db, id);
    cdb_db_unlock(db);
    return r;
}

static cdb_status db_drop_store_in(cdb_db *db, uint64_t id)
{
    cdb_status s = catalog_ready(db);
    cdb_slot *slot;
    if (s != CDB_OK)
        return s;
    if (cdb_link_is_store(db, id))
        return finish_archive_op(db, CDB_E_INVALID_ARG); /* the link store is the engine's own */
    /* Its entries' links are tombstoned; the drop's commit carries that. */
    if ((s = cdb_link_on_drop(db, id)) == CDB_OK)
        s = cdb_catalog_drop_store(&db->catalog, id);
    if (s != CDB_OK)
        return finish_archive_op(db, s);
    /* Forget the store's open state, so it reads as dropped from now on. */
    if ((slot = cdb_slots_find(&db->pool_slots, id)) != NULL
        || (slot = cdb_slots_find(&db->vec_slots, id)) != NULL
        || (slot = cdb_slots_find(&db->ts_slots, id)) != NULL)
        slot->in_use = 0;
    if ((slot = cdb_slots_find(&db->table_slots, id)) != NULL)
        slot->in_use = 0;
    cdb_vec_accel_forget(db, id); /* its mirror, if any (spec 18) */
    {
        unsigned i = 0;
        while (i < db->nid_ranges) {
            if (db->id_ranges[i].store == id)
                db->id_ranges[i] = db->id_ranges[--db->nid_ranges];
            else
                i++;
        }
    }
    return finish_archive_op(db, prune_held_blocks(db));
}

cdb_status cdb_db_catalog_begin(cdb_db *db)
{
    return catalog_ready(db);
}

cdb_status cdb_db_catalog_end(cdb_db *db, cdb_status s)
{
    return finish_archive_op(db, s);
}

static cdb_status db_add_schema_in(cdb_db *db, uint64_t store_id, const void *schema, size_t len,
                                   uint32_t *version);

cdb_status cdb_db_add_schema(cdb_db *db, uint64_t store_id, const void *schema, size_t len,
                             uint32_t *version)
{
    cdb_status r;
    cdb_db_lock(db);
    r = db_add_schema_in(db, store_id, schema, len, version);
    cdb_db_unlock(db);
    return r;
}

static cdb_status db_add_schema_in(cdb_db *db, uint64_t store_id, const void *schema, size_t len,
                                   uint32_t *version)
{
    cdb_status s = catalog_ready(db);
    if (s != CDB_OK)
        return s;
    s = finish_archive_op(db, cdb_catalog_add_schema(&db->catalog, store_id, schema, len, version));
    /* FR3/AC7 (spec 12.7): a schema change is a governance event. Record a
     * redacted SCHEMA event carrying only the store and the new version number
     * (never the schema body), attributed to the governing principal
     * when one is registered and to principal_id=0 otherwise (F1, #37 review:
     * emit unconditionally when persistable, never gate on has_identity).
     * Best-effort, after the change has committed. */
    if (s == CDB_OK && db->has_catalog) {
        uint8_t pay[4];
        uint32_t principal = db->has_identity ? (uint32_t)db->active_identity.principal_id : 0u;
        cdb_store_u32(pay, version != NULL ? *version : 0u, db->pager.order);
        (void)cdb_audit_log(db, CDB_AUDIT_SCHEMA, principal, store_id, 0, pay, sizeof pay);
    }
    return s;
}

static cdb_status reclaim_dropped_under_baton(cdb_db *db, uint64_t *pages_freed,
                                              uint64_t *nibblets_freed)
{
    uint64_t p_freed = 0, n_freed = 0;
    uint64_t lid;
    cdb_status s;

    if (!db->has_catalog)
        return CDB_OK;

    for (lid = 1; lid < db->pager.next_lid; lid++) {
        cdb_anchor_entry e;
        cdb_page_header h;
        if (cdb_pager_lookup(&db->pager, lid, &e) != CDB_OK || e.state != CDB_ANCHOR_LIVE)
            continue;

        s = cdb_pager_read(&db->pager, lid, db->pager.page2, &h);
        if (s != CDB_OK)
            continue;

        if (h.type == CDB_PAGE_TYPE_NIBBLET) {
            int page_freed = 0;
            s = cdb_nib_sweep_page(db, lid, &n_freed, &page_freed);
            if (s == CDB_OK && page_freed)
                p_freed++;
            continue;
        }

        if (h.store_id == 0 || (db->links.store_id && h.store_id == db->links.store_id))
            continue;

        cdb_store_info sinfo;
        if (cdb_catalog_get_store(&db->catalog, h.store_id, &sinfo) == CDB_OK
            && (sinfo.flags & CDB_STORE_DROPPED)) {
            if (cdb_pager_free(&db->pager, lid) == CDB_OK)
                p_freed++;
        }
    }

    if (pages_freed != NULL)
        *pages_freed = p_freed;
    if (nibblets_freed != NULL)
        *nibblets_freed = n_freed;

    if (p_freed > 0 || n_freed > 0) {
        db->pager.dirty = 1;
        if ((s = cdb_pager_commit(&db->pager)) != CDB_OK)
            return s;
    }

    return CDB_OK;
}

static cdb_status db_reclaim_in(cdb_db *db, uint64_t *pages_freed, uint64_t *nibblets_freed);

cdb_status cdb_db_reclaim(cdb_db *db, uint64_t *pages_freed, uint64_t *nibblets_freed)
{
    cdb_status r;
    cdb_db_lock(db);
    r = db_reclaim_in(db, pages_freed, nibblets_freed);
    cdb_db_unlock(db);
    return r;
}

static cdb_status db_reclaim_in(cdb_db *db, uint64_t *pages_freed, uint64_t *nibblets_freed)
{
    uint64_t p_freed = 0, n_freed = 0;
    int acquired;
    cdb_status s;

    if (pages_freed != NULL)
        *pages_freed = 0;
    if (nibblets_freed != NULL)
        *nibblets_freed = 0;

    if (usable(db) != CDB_OK || db->in_tx)
        return CDB_E_STATE;
    if (!db->has_catalog)
        return CDB_OK;

    /* F3/AC6 (#54): reconcile_hold acquires the baton when this process does not
     * already hold it -- a genuine coordinator handoff. Detect the not-held ->
     * held transition so the BATON audit event is recorded for the handoff only,
     * not for a reclaim that ran under a standing baton. */
    acquired = !cdb_coord_baton_held(&db->coord);
    if ((s = reconcile_hold(db, 0)) != CDB_OK)
        return s;

    s = reclaim_dropped_under_baton(db, &p_freed, &n_freed);
    if (pages_freed != NULL)
        *pages_freed = p_freed;
    if (nibblets_freed != NULL)
        *nibblets_freed = n_freed;

    s = finish_archive_op(db, s);
    /* Emit after the op has committed (mirrors cdb_db_reconcile); best-effort. */
    if (s == CDB_OK && acquired)
        db_governance_audit(db, CDB_AUDIT_BATON, 0, 0, CDB_GOV_SUBOP_BATON_ACQUIRE);
    return s;
}

static cdb_status db_scrub_in(cdb_db *db, uint64_t budget, int *pass_done);

cdb_status cdb_db_scrub(cdb_db *db, uint64_t budget, int *pass_done)
{
    cdb_status r;
    cdb_db_lock(db);
    r = db_scrub_in(db, budget, pass_done);
    cdb_db_unlock(db);
    return r;
}

/* Walks the live logical pages in ID order, budget at a time, as the pager
 * sees them now. A public page is verified from its bytes on disk. An
 * encrypted page is only peeked: its salt is in use (spec 14.2.8). A salt
 * with a committed page anywhere at the end of a pass that started after
 * its last commit was seen at that page's ID, since no page moves to
 * another ID and any page written under it since would have moved its last
 * commit on; unless a newer version hid that page from the pass, which
 * then marks nothing. */
static cdb_status db_scrub_in(cdb_db *db, uint64_t budget, int *pass_done)
{
    cdb_pager *p;
    uint8_t *page;
    unsigned i;
    cdb_status s;

    if (db == NULL || pass_done == NULL)
        return CDB_E_INVALID_ARG;
    p = &db->pager;
    page = db->cfg.catalog_page;
    *pass_done = 0;
    if ((s = usable(db)) != CDB_OK)
        return s;
    if (db->scrub_lid == 0) {
        db->scrub_lid = 1;
        db->scrub_start = p->hs.record.committed_seq;
        db->scrub_hidden = 0;
        for (i = 0; i < db->salt_count; i++)
            db->salts[i].seen = 0;
    }
    for (; budget > 0 && db->scrub_lid < p->next_lid; budget--, db->scrub_lid++) {
        cdb_page_header h;
        int committed;
        if ((s = cdb_pager_peek(p, db->scrub_lid, page, &h, &committed)) == CDB_E_NOT_FOUND)
            continue;
        if (s != CDB_OK)
            return s;
        if (!committed)
            db->scrub_hidden = 1;
        if (h.domain_id != 0 && h.salt_index != 0) {
            cdb_salt_entry *e;
            if (h.salt_index == CDB_SALT_INDEX_FILE) /* an overlay page: this session's salt */
                continue;
            if ((e = salt_at(db, h.salt_index)) == NULL)
                return CDB_E_CORRUPT;
            e->seen = 1;
            continue;
        }
        if ((h.flags & CDB_PAGE_FLAG_TAMPER_EVIDENT) && !db->has_integrity_key)
            return CDB_E_SECURITY;
        if ((s = cdb_page_open_crypto(page, p->page_size, p->fmt, p->order, p->checksum_alg,
                                      CDB_AEAD_NONE,
                                      db->has_integrity_key ? db->integrity_key : NULL, 0, &h))
            != CDB_OK)
            return s;
        if (h.logical_id != db->scrub_lid)
            return CDB_E_CORRUPT;
    }
    if (db->scrub_lid < p->next_lid)
        return CDB_OK;
    for (i = 0; i < db->salt_count; i++) {
        cdb_salt_entry *e = &db->salts[i];
        if (!db->scrub_hidden && !e->seen && e->last_commit != 0
            && e->last_commit <= db->scrub_start)
            e->prune_before = db->scrub_start;
        e->seen = 0;
    }
    db->scrub_lid = 0;
    *pass_done = 1;
    return CDB_OK;
}

/* Compaction requires a clean pager, hence the reconcile first. It makes
 * its own archive commits under the same baton, so the journal is rotated
 * afterwards to match the new committed sequence. */
static cdb_status db_compact_in(cdb_db *db, uint64_t max_moves, uint64_t *moved,
                                uint64_t *reclaimed);

cdb_status cdb_db_compact(cdb_db *db, uint64_t max_moves, uint64_t *moved, uint64_t *reclaimed)
{
    cdb_coord_status_save sv;
    cdb_status r;
    cdb_db_lock(db);
    cdb_coord_status_begin(&db->coord, CDB_COORD_OP_COMPACT, &sv);
    r = db_compact_in(db, max_moves, moved, reclaimed);
    cdb_coord_status_end(&db->coord, &sv);
    cdb_db_unlock(db);
    return r;
}

static cdb_status db_compact_in(cdb_db *db, uint64_t max_moves, uint64_t *moved,
                                uint64_t *reclaimed)
{
    cdb_status s;
    uint64_t dp = 0, dn = 0;
    int acquired;
    if (usable(db) != CDB_OK || db->in_tx)
        return CDB_E_STATE;
    /* F3/AC6 (#54): like reclaim, compaction acquires the baton via reconcile_hold
     * when not already held; audit the genuine not-held -> held handoff. */
    acquired = !cdb_coord_baton_held(&db->coord);
    if ((s = reconcile_hold(db, 0)) != CDB_OK)
        return s;
    if (db->has_catalog) {
        if ((s = reclaim_dropped_under_baton(db, &dp, &dn)) != CDB_OK)
            return finish_archive_op(db, s);
        if ((s = cdb_dedup_sweep_held(db, NULL)) != CDB_OK)
            return finish_archive_op(db, s);
    }
    s = finish_archive_op(db, cdb_pager_compact(&db->pager, max_moves, moved, reclaimed));
    if (s == CDB_OK && acquired)
        db_governance_audit(db, CDB_AUDIT_BATON, 0, 0, CDB_GOV_SUBOP_BATON_ACQUIRE);
    return s;
}

static void db_wipe_crypto(cdb_db *db)
{
    unsigned i;
    cdb_crypto_wipe(db->master_key, sizeof db->master_key);
    cdb_crypto_wipe(db->integrity_key, sizeof db->integrity_key);
    cdb_crypto_wipe(db->active_identity.secret_key, sizeof db->active_identity.secret_key);
    for (i = 0; i < sizeof(db->enclaves) / sizeof(db->enclaves[0]); i++) {
        if (db->enclaves[i].in_use) {
            cdb_crypto_wipe(db->enclaves[i].enclave_key, 32);
            cdb_crypto_wipe(db->enclaves[i].page_key, 32);
            cdb_crypto_wipe(db->enclaves[i].hash_key, 32);
            cdb_crypto_wipe(db->enclaves[i].index_key, 32);
            cdb_crypto_wipe(db->enclaves[i].seal_key, 32); /* audit #72 (CR2) */
            cdb_crypto_wipe(db->enclaves[i].repl_key, 32); /* audit #72 (CR2) */
            db->enclaves[i].in_use = 0;
        }
    }
    cdb_pager_cache_wipe_domain(&db->pager, 0);
}

/* Close is a final reconciliation under the baton, followed by removing
 * this slot's journal and overlay, and, when no other process is live,
 * marking the header's companion slot "not in use" and removing the working
 * directory (spec 14.4.6 rule 2, 14.4.7 rule 7). A failed database is
 * refused: its journal must stay so the next open can replay it. An open
 * transaction is aborted. */
/* Closing alongside a live process without the baton (spec 5.9.1). The
 * private pages go with the overlay; the journal is durable already, or is
 * made so here. The journal stays even with nothing left to merge, and the
 * slot is recorded as closed with its journal pending: the header still says
 * a session may hold changes, so a process that is just joining, and may be
 * alone by the time it looks, must find it (spec 5.9.5). The last process to
 * close removes the files. */
static cdb_status close_pending(cdb_db *db)
{
    cdb_status s;

    if (db->unsynced > 0) {
        if ((s = cdb_storage_sync(&db->journal_st)) != CDB_OK)
            return s;
        db->unsynced = 0;
    }
    release_slots(db);
    if (db->have_overlay) {
        cdb_storage_close(&db->overlay_st);
        db->have_overlay = 0;
        if ((s = env_remove(db, db->overlay_path)) != CDB_OK && s != CDB_E_NOT_FOUND)
            return s;
    }
    /* With everything in the archive, an empty journal is left. */
    if (db->last_tx <= db->my_mark && db->journal.end > CDB_JOURNAL_HEADER_SIZE
        && (s = rotate_journal(db)) != CDB_OK)
        return s;
    cdb_storage_close(&db->journal_st);
    if ((s = env_sync_dir(db, db->workdir)) != CDB_OK)
        return s;
    return cdb_coord_close_pending(&db->coord);
}

cdb_status cdb_db_close(cdb_db *db)
{
    int alone, pending;
    cdb_status s;

    db_lock(db);
    db->closing = 1; /* the responder hands no baton over from here on */
    /* First, so the closing reconciliation fills no mirror (spec 18). */
    cdb_vec_accel_close(db);
    if (db->failed) {
        db_unlock(db);
        cleanup_concurrency(db);
        if (db->have_overlay) {
            cdb_storage_close(&db->overlay_st);
            (void)env_remove(db, db->overlay_path);
        }
        if (db->journal_st.ops != NULL)
            cdb_storage_close(&db->journal_st);
        if (db->archive_st.ops != NULL)
            cdb_storage_close(&db->archive_st);
        release_slots(db);                 /* their state is lost with the session anyway */
        (void)cdb_coord_leave(&db->coord); /* the journal stays for the next open */
        db_wipe_crypto(db);
        return CDB_E_STATE;
    }
    if (db->in_tx && (s = cdb_tx_abort(db)) != CDB_OK) {
        db_unlock(db);
        return s;
    }
    /* The last to close holds coord/lock and every slot, so no process joins
     * or takes a slot over while it folds every journal in and removes the
     * working directory (spec 5.9.5, 14.4.7 rule 7). */
    if ((s = cdb_coord_hold_all(&db->coord, 1, &alone)) != CDB_OK) {
        db_unlock(db);
        return s;
    }
    if (alone && db->coord.journals_others == 0 && db->fresh)
        cdb_coord_forget_blocks(&db->coord);
    /* Closing never waits for the baton (spec 5.9.1): only the holder or a
     * process alone reconciles; any other leaves its journal pending. */
    pending = !alone && !cdb_coord_baton_held(&db->coord);
    if (!pending) {
        s = reconcile_hold(db, 1);
        /* #60 B2: a closer that held the baton under live peers can have it
         * fenced mid-close (CDB_E_BUSY) when a peer took over — in the lock-free
         * fallback a peer may override a holder judged dead (spec 5.9.6/5.9.8).
         * on_baton_err has already released the baton and rebased, so nothing is
         * half-written. Failing the close here would leak this coordinator's
         * slot and report a false "close busy". Instead fall through to the
         * pending path: leave the journal pending (spec 5.9.1) for the new baton
         * holder to merge and always release the slot. No safety is lost — the
         * journal stays, so no committed transaction is dropped (FR5). */
        if (s == CDB_E_BUSY && !alone && !cdb_coord_baton_held(&db->coord)
            && db->coord.live_others > 0) {
            pending = 1;
        } else if (s != CDB_OK) {
            cdb_coord_release_all(&db->coord);
            db_unlock(db);
            return s;
        }
    }

    db_unlock(db);
    cdb_worker_pool_destroy(&db->workers);
    stop_heartbeat_thread(db);
    db_lock(db);

    if (!alone) {
        s = close_pending(db);
        if (s != CDB_OK) {
            db_unlock(db);
            return s;
        }
        cdb_storage_close(&db->archive_st);
        db_wipe_crypto(db);
        release_slots(db); /* F-T1 (#11): free slot chunks on the pending-journal path too */
        db_unlock(db);
        cleanup_concurrency(db);
        return CDB_OK;
    }
    release_slots(db); /* everything they held is in the archive */
    if ((s = cdb_coord_set_journal(&db->coord, 0)) != CDB_OK) {
        db_unlock(db);
        return s;
    }
    if (db->have_overlay) {
        cdb_storage_close(&db->overlay_st);
        db->have_overlay = 0;
        if ((s = env_remove(db, db->overlay_path)) != CDB_OK && s != CDB_E_NOT_FOUND) {
            db_unlock(db);
            return s;
        }
    }
    cdb_storage_close(&db->journal_st);
    if ((s = env_remove(db, db->journal_path)) != CDB_OK) {
        db_unlock(db);
        return s;
    }
    if ((s = env_sync_dir(db, db->workdir)) != CDB_OK) {
        db_unlock(db);
        return s;
    }
    if ((s = cdb_coord_leave(&db->coord)) != CDB_OK) {
        db_unlock(db);
        return s;
    }
    if (alone) {
        if (db->coord.use_locks && (s = cdb_coord_remove_dir_lock(&db->coord)) != CDB_OK) {
            cdb_coord_release_all(&db->coord);
            db_unlock(db);
            return s;
        }
        s = db->env.ops->rmdir(db->env.ctx, db->coorddir);
        if (s == CDB_OK || s == CDB_E_STATE || s == CDB_E_NOT_FOUND) {
            s = db->env.ops->rmdir(db->env.ctx, db->workdir);
            if (s == CDB_OK || s == CDB_E_STATE)
                s = env_sync_dir(db, db->parent);
        }
        cdb_coord_release_all(
            &db->coord); /* only now, so a joiner never meets half-removed folders */
        if (s != CDB_OK) {
            db_unlock(db);
            return s;
        }
    }
    cdb_coord_release_all(&db->coord);
    cdb_storage_close(&db->archive_st);
    db_wipe_crypto(db);
    db_unlock(db);
    cleanup_concurrency(db);
    return CDB_OK;
}

/* -------------------------------------------------------- security & RBAC */

/* Constant-time byte equality for key material: no early exit, so comparing a
 * recovered key against the expected one leaks no timing oracle. Returns 1 iff
 * the two buffers are equal over len bytes. */
static int ct_bytes_equal(const uint8_t *a, const uint8_t *b, size_t len)
{
    volatile uint8_t diff = 0;
    size_t i;
    for (i = 0; i < len; i++)
        diff = (uint8_t)(diff | (uint8_t)(a[i] ^ b[i]));
    return diff == 0;
}

/* CR3 (audit #72): the in-core keystore read counterpart to
 * cdb_crypto_wrap_key. Unwraps a persisted AES Key Wrap blob (wrapped material
 * || ICV, SP 800-38F) under master_key into a transient buffer. Fails closed:
 * any ICV/auth failure -> CDB_E_SECURITY with NO key bytes written to
 * enclave_key_out (no partial/garbage key), and the transient is zeroized on
 * every path. */
cdb_status db_enclave_unwrap_stored_key(const uint8_t master_key[CDB_CRYPTO_KEY_SIZE],
                                        const uint8_t wrapped_in[CDB_WRAPPED_KEY_SIZE],
                                        uint8_t enclave_key_out[CDB_CRYPTO_KEY_SIZE])
{
    uint8_t tmp[CDB_CRYPTO_KEY_SIZE];
    cdb_status s;

    /* #15/#23 discipline: validate pointers before any use; fail closed. */
    if (master_key == NULL || wrapped_in == NULL || enclave_key_out == NULL)
        return CDB_E_INVALID_ARG;

    s = cdb_crypto_unwrap_key(master_key, wrapped_in, tmp);
    if (s != CDB_OK) {
        /* On a bad tag the crypto layer returns CDB_E_CORRUPT and tmp may hold
         * unauthenticated bytes; wipe and emit NO key to the caller. */
        cdb_crypto_wipe(tmp, sizeof tmp);
        return CDB_E_SECURITY;
    }
    memcpy(enclave_key_out, tmp, sizeof tmp);
    cdb_crypto_wipe(tmp, sizeof tmp);
    return CDB_OK;
}

/* G4 (ADR-0022): load the database key-encryption key (KEK) into db->kek by
 * unwrapping the catalog's wrapped-KEK singleton (14.3.3 key 0B) under the master
 * key. With create != 0 a fresh KEK is provisioned (random, wrapped under the
 * master key, persisted as its own catalog commit) when none exists yet; with
 * create == 0 a missing KEK is a fail-closed inconsistency. Fails closed
 * (CDB_E_SECURITY) on a bad tag / wrong master key, emitting no key bytes.
 * Idempotent: a KEK already in memory is reused. The provisioning commit is
 * independent -- an orphan KEK (if a later enclave create fails) is harmless, as
 * the next enclave reuses it. */
static cdb_status db_kek_load(cdb_db *db, int create)
{
    uint8_t wrapped[CDB_WRAPPED_KEY_SIZE];
    uint8_t raw[CDB_CRYPTO_KEY_SIZE];
    int found = 0;
    cdb_status s;

    if (db->has_kek)
        return CDB_OK;
    if (!db->has_master_key)
        return CDB_E_SECURITY;

    s = cdb_catalog_get_wrapped_kek(&db->catalog, wrapped, &found);
    if (s != CDB_OK)
        return s;

    if (!found) {
        if (!create)
            return CDB_E_SECURITY; /* an enclave exists but its KEK does not */
        s = cdb_crypto_random_bytes_env(&db->env, raw, sizeof raw);
        if (s == CDB_OK)
            s = cdb_crypto_wrap_key(db->master_key, raw, wrapped);
        /* CR3 discipline: verify the wrapped KEK unwraps back to the same bytes
         * under the master key BEFORE persisting, so a KEK can never be stored in
         * a form that will not open. Fails closed (CDB_E_SECURITY) on mismatch. */
        if (s == CDB_OK) {
            uint8_t back[CDB_CRYPTO_KEY_SIZE];
            s = db_enclave_unwrap_stored_key(db->master_key, wrapped, back);
            if (s == CDB_OK && !ct_bytes_equal(back, raw, sizeof raw))
                s = CDB_E_SECURITY;
            cdb_crypto_wipe(back, sizeof back);
        }
        if (s == CDB_OK)
            s = cdb_catalog_put_wrapped_kek(&db->catalog, wrapped);
        if (s == CDB_OK) {
            memcpy(db->kek, raw, sizeof raw);
            db->has_kek = 1;
        }
        cdb_crypto_wipe(raw, sizeof raw);
        cdb_crypto_wipe(wrapped, sizeof wrapped);
        return s;
    }

    s = db_enclave_unwrap_stored_key(db->master_key, wrapped, db->kek);
    cdb_crypto_wipe(wrapped, sizeof wrapped);
    if (s != CDB_OK)
        return CDB_E_SECURITY;
    db->has_kek = 1;
    return CDB_OK;
}

/* G4 (ADR-0022): re-wrap the KEK under new_mk and persist the singleton, the only
 * write a master-key rotation makes against enclave key material (spec 12.4: cheap
 * and immediate, enclave records untouched). The KEK is loaded under the current
 * (old) master key first when not already in memory; a database with no KEK yet
 * (no enclaves) is a no-op. Fails closed without persisting on any error. */
static cdb_status db_kek_rewrap(cdb_db *db, const uint8_t new_mk[CDB_CRYPTO_KEY_SIZE])
{
    uint8_t wrapped[CDB_WRAPPED_KEY_SIZE];
    int found = 0;
    cdb_status s;

    if (!db->has_kek) {
        s = cdb_catalog_get_wrapped_kek(&db->catalog, wrapped, &found);
        if (s != CDB_OK)
            return s;
        if (!found)
            return CDB_OK; /* no KEK (no enclaves): nothing to re-wrap */
        s = db_enclave_unwrap_stored_key(db->master_key, wrapped, db->kek);
        cdb_crypto_wipe(wrapped, sizeof wrapped);
        if (s != CDB_OK)
            return CDB_E_SECURITY;
        db->has_kek = 1;
    }

    s = cdb_crypto_wrap_key(new_mk, db->kek, wrapped);
    if (s == CDB_OK)
        s = cdb_catalog_put_wrapped_kek(&db->catalog, wrapped);
    cdb_crypto_wipe(wrapped, sizeof wrapped);
    return s;
}

/* Keeps an enclave's key and derives its subkeys: the page subkey under
 * this session's salt, the others without one (spec 12.2, 14.2.8). */
static cdb_status enclave_set_key(cdb_db *db, int idx, const uint8_t raw_key[32])
{
    cdb_status s;
    memcpy(db->enclaves[idx].enclave_key, raw_key, 32);
    s = cdb_crypto_derive_subkey(raw_key, CDB_SUBKEY_PAGE, db->session_salt,
                                 db->enclaves[idx].page_key);
    /* ADR-0028: hash_key is NOT derived from the (version) key here -- the blob
     * content-hash key is the stable per-enclave key, set once from the record's
     * wrapped field 23 (catalog open/create) or from the attach key (raw attach),
     * so an enclave-key rotation leaves it unchanged. */
    if (s == CDB_OK)
        s = cdb_crypto_derive_subkey(raw_key, CDB_SUBKEY_INDEX, NULL, db->enclaves[idx].index_key);
    /* CR2 (audit #72 slice 1): derive the SEAL and REPL subkeys from the
     * enclave key so later slices can consume them. Unsalted (domain-separated
     * by the HKDF info label only), mirroring the hash/index subkeys.
     *
     * DEFERRED to audit #72 slice 2 (do NOT implement here): CR5 cross-model
     * at-rest page encryption / domain_id page-write plumbing, and the CRDT
     * replication-slice encryption that CONSUMES repl_key. This slice only
     * DERIVES and HOLDS the subkeys; wiping is handled in db_wipe_crypto. */
    if (s == CDB_OK)
        s = cdb_crypto_derive_subkey(raw_key, CDB_SUBKEY_SEAL, NULL, db->enclaves[idx].seal_key);
    if (s == CDB_OK)
        s = cdb_crypto_derive_subkey(raw_key, CDB_SUBKEY_REPL, NULL, db->enclaves[idx].repl_key);
    return s;
}

/* S1 (enclave-key rotation persistence): remember an in-use version's RAW key in
 * the slot's kver[] so a page written under it still decrypts after a rotation
 * (domain_page_key_for selects the key by the page's recorded version). Replaces an
 * existing same-version entry, else appends. CDB_E_OVERFLOW past the bound -- the
 * catalog's field-17 append is bounded identically, so this is a defensive
 * fail-closed, not reachable in normal use. */
static cdb_status enclave_record_version(cdb_db *db, int idx, uint32_t version,
                                         const uint8_t raw[32])
{
    unsigned n = db->enclaves[idx].kver_count, i;
    for (i = 0; i < n; i++)
        if (db->enclaves[idx].kver[i].version == version) {
            memcpy(db->enclaves[idx].kver[i].enclave_key, raw, 32);
            return CDB_OK;
        }
    if (n >= CDB_ENCLAVE_KEY_VERSIONS_MAX)
        return CDB_E_OVERFLOW;
    db->enclaves[idx].kver[n].version = version;
    memcpy(db->enclaves[idx].kver[n].enclave_key, raw, 32);
    db->enclaves[idx].kver_count = n + 1;
    return CDB_OK;
}

static cdb_status db_create_enclave_in(cdb_db *db, const char *key_ref, uint64_t rotate_interval,
                                       uint32_t rotate_overdue, uint64_t *out_enclave_id);

/* ----------------------------------------- enclave root pages (spec 14.3.5) */

#define CDB_ENCLAVE_ROOT_SIZE 128u
#define CDB_ENCLAVE_ROOT_VERSION 1u
static const uint8_t CDB_ENCLAVE_ROOT_MAGIC[8] = { 0x89, 0x43, 0x44, 0x42,
                                                   0x45, 0x4E, 0x43, 0x0A }; /* \x89CDBENC\n */

/* Writes the 128-byte root payload in the file's byte order (14.3.5). */
static void enclave_root_encode(uint8_t buf[CDB_ENCLAVE_ROOT_SIZE], cdb_byte_order o,
                                const cdb_enclave_root *r)
{
    memset(buf, 0, CDB_ENCLAVE_ROOT_SIZE); /* reserved words (12, 88) stay zero */
    memcpy(buf, CDB_ENCLAVE_ROOT_MAGIC, 8);
    cdb_store_u32(buf + 8, CDB_ENCLAVE_ROOT_VERSION, o);
    cdb_store_u64(buf + 16, r->domain_id, o);
    cdb_store_u64(buf + 24, r->commit_seq, o);
    cdb_store_u64(buf + 32, r->body_root, o);
    cdb_store_u64(buf + 40, r->mirror_root, o);
    cdb_store_u64(buf + 48, r->schema_root, o);
    cdb_store_u64(buf + 56, r->quick_root, o);
    cdb_store_u64(buf + 64, r->dedup_root, o);
    cdb_store_u64(buf + 72, r->audit_root, o);
    cdb_store_u64(buf + 80, r->nib_root, o);
}

/* Decodes and validates a root payload. CDB_E_CORRUPT on a bad magic, format
 * version or domain ID (14.3.5). */
static cdb_status enclave_root_decode(const uint8_t *buf, size_t len, cdb_byte_order o,
                                      uint64_t expect_domain, cdb_enclave_root *out)
{
    if (len < CDB_ENCLAVE_ROOT_SIZE || memcmp(buf, CDB_ENCLAVE_ROOT_MAGIC, 8) != 0
        || cdb_load_u32(buf + 8, o) != CDB_ENCLAVE_ROOT_VERSION)
        return CDB_E_CORRUPT;
    out->domain_id = cdb_load_u64(buf + 16, o);
    if (out->domain_id != expect_domain)
        return CDB_E_CORRUPT;
    out->commit_seq = cdb_load_u64(buf + 24, o);
    out->body_root = cdb_load_u64(buf + 32, o);
    out->mirror_root = cdb_load_u64(buf + 40, o);
    out->schema_root = cdb_load_u64(buf + 48, o);
    out->quick_root = cdb_load_u64(buf + 56, o);
    out->dedup_root = cdb_load_u64(buf + 64, o);
    out->audit_root = cdb_load_u64(buf + 72, o);
    out->nib_root = cdb_load_u64(buf + 80, o);
    return CDB_OK;
}

/* Allocates the two root pages and writes the (empty, M27) root payload to both
 * in the enclave's domain, so the pager encrypts them under the enclave's page
 * subkey. The enclave slot must already be open. The pages are dirty until the
 * caller's commit; both are written alike (14.3.5). */
static cdb_status enclave_write_roots(cdb_db *db, uint64_t enclave_id, uint64_t commit_seq,
                                      uint64_t *primary, uint64_t *mirror)
{
    uint8_t payload[CDB_ENCLAVE_ROOT_SIZE];
    cdb_enclave_root r;
    cdb_page_header t;
    uint64_t lids[2];
    cdb_status s;
    int i;

    memset(&r, 0, sizeof r); /* every catalog root is 0: a new enclave's catalog is empty */
    r.domain_id = enclave_id;
    r.commit_seq = commit_seq;
    enclave_root_encode(payload, db->pager.order, &r);

    for (i = 0; i < 2; i++)
        if ((s = cdb_pager_alloc(&db->pager, &lids[i])) != CDB_OK)
            return s;
    memset(&t, 0, sizeof t);
    t.type = CDB_PAGE_TYPE_ENCLAVE_ROOT;
    t.store_id = 0; /* every encrypted page's store id is 0 (12.8) */
    t.domain_id = enclave_id;
    {
        int ei = enclave_index(db, enclave_id); /* S1: stamp the current key version */
        t.key_version = ei >= 0 ? db->enclaves[ei].key_version : 1u;
    }
    for (i = 0; i < 2; i++)
        if ((s = cdb_pager_write(&db->pager, lids[i], &t, payload, CDB_ENCLAVE_ROOT_SIZE)) != CDB_OK)
            return s;
    *primary = lids[0];
    *mirror = lids[1];
    return CDB_OK;
}

static cdb_status db_enclave_root_read_in(cdb_db *db, uint64_t enclave_id, cdb_enclave_root *out)
{
    cdb_enclave_info rec;
    cdb_page_header h;
    uint8_t *page = db->cfg.catalog_page;
    uint64_t lids[2];
    cdb_status s;
    int i;

    if (db == NULL || out == NULL || page == NULL)
        return CDB_E_INVALID_ARG;
    if ((s = cdb_catalog_get_enclave(&db->catalog, enclave_id, &rec)) != CDB_OK)
        return s;
    if (rec.root_primary == 0 && rec.root_mirror == 0)
        return CDB_E_NOT_FOUND; /* the enclave has no root pages yet */
    lids[0] = rec.root_primary;
    lids[1] = rec.root_mirror;
    /* Primary first, then the mirror; both bad is CDB_E_CORRUPT (14.3.5). */
    for (i = 0; i < 2; i++) {
        if (lids[i] == 0)
            continue;
        s = cdb_pager_read(&db->pager, lids[i], page, &h);
        if (s == CDB_OK && h.type == CDB_PAGE_TYPE_ENCLAVE_ROOT
            && enclave_root_decode(page + cdb_page_payload_offset(db->pager.fmt), h.payload_len,
                                   db->pager.order, enclave_id, out)
                   == CDB_OK)
            return CDB_OK;
    }
    return CDB_E_CORRUPT;
}

cdb_status cdb_db_enclave_root_read(cdb_db *db, uint64_t enclave_id, cdb_enclave_root *out)
{
    cdb_status r;
    cdb_db_lock(db);
    r = db_enclave_root_read_in(db, enclave_id, out);
    cdb_db_unlock(db);
    return r;
}

/* Audit #67: record one non-journaled straight-through state change on an op's
 * successful, state-mutating path. Counts only inside an open transaction
 * (outside one there is no savepoint to protect, so the count is irrelevant) and
 * is monotonic within the tx (never decremented). The caller holds db_lock, so
 * the read-and-increment is single-writer. A later cdb_tx_rollback_to to a mark
 * taken before this call then refuses (CDB_E_STATE) rather than report success
 * while leaving the change applied. Never called on a read-only or failed path. */
static inline void tx_note_nonjournaled(cdb_db *db)
{
    if (db != NULL && db->in_tx)
        db->tx_nonjournaled_count++;
}

cdb_status cdb_db_create_enclave(cdb_db *db, const char *key_ref, uint64_t rotate_interval,
                                 uint32_t rotate_overdue, uint64_t *out_enclave_id)
{
    cdb_status r;
    cdb_db_lock(db);
    r = db_create_enclave_in(db, key_ref, rotate_interval, rotate_overdue, out_enclave_id);
    cdb_db_unlock(db);
    return r;
}

/* Drop an enclave: mark its directory record CDB_ENCLAVE_DROPPED (one commit)
 * so open refuses it (CDB_E_NOT_FOUND, logically absent). The record and ID
 * stay; data/root pages are not reclaimed yet (deferred with S3b compaction).
 * Updates only the public record -- no key material is touched -- so it needs no
 * master key. On success any open in-memory slot is wiped so later writes to the
 * domain fail closed. CDB_E_NOT_FOUND if the ID is not an enclave or already
 * dropped. */
static cdb_status db_drop_enclave_in(cdb_db *db, uint64_t enclave_id)
{
    int idx;
    cdb_status s;

    if (db == NULL || enclave_id == 0)
        return CDB_E_INVALID_ARG;
    if ((s = catalog_ready(db)) != CDB_OK)
        return s;
    s = finish_archive_op(db, cdb_catalog_drop_enclave(&db->catalog, enclave_id));
    if (s != CDB_OK)
        return s;
    idx = enclave_index(db, enclave_id);
    if (idx >= 0)
        cdb_crypto_wipe((uint8_t *)&db->enclaves[idx], sizeof db->enclaves[idx]);
    return CDB_OK;
}

cdb_status cdb_db_drop_enclave(cdb_db *db, uint64_t enclave_id)
{
    cdb_status r;
    cdb_db_lock(db);
    r = db_drop_enclave_in(db, enclave_id);
    cdb_db_unlock(db);
    return r;
}

/* S3b compaction. The number of pages re-encrypted per archive commit: bounds the
 * dirty set a single commit flushes (Efficiency) while keeping the walk resumable. */
#define CDB_COMPACT_BATCH 64u

/* Re-encrypt every committed page of enclave `enclave_id` written under a key
 * version other than `current` so it is sealed under `current` instead, in bounded
 * archive commits (spec 12.4). page_buf holds one page (p->page_size). A page's AEAD
 * is version-keyed, so a read decrypts it under its recorded version (retained in
 * kver[], ADR-0023) and it is rewritten under the current version; the logical
 * content is unchanged -- including any blob content hash, which ADR-0028 made
 * version-independent, so re-encrypting a blob page keeps its ref valid.
 *
 * Crash safety: each batch commit is all-or-nothing, and every version is still held
 * (retirement happens only after the whole walk), so a crash leaves every page
 * decryptable and a re-run converts the remainder -- idempotent. The scan peeks
 * headers (authenticated-not-encrypted, no key) before taking the baton; the commit
 * phase re-reads under the baton and tolerates a page freed or already-current in
 * between (a concurrent writer only ever writes the current version). */
static cdb_status db_reencrypt_to_current(cdb_db *db, uint64_t enclave_id, uint32_t current,
                                          uint8_t *page_buf)
{
    cdb_pager *p = &db->pager;
    size_t off = cdb_page_payload_offset(p->fmt);
    uint64_t lid = 1;
    cdb_status s;

    while (lid < p->next_lid) {
        uint64_t hits[CDB_COMPACT_BATCH];
        unsigned n = 0, i;
        for (; lid < p->next_lid && n < CDB_COMPACT_BATCH; lid++) {
            cdb_page_header h;
            int committed;
            s = cdb_pager_peek(p, lid, page_buf, &h, &committed);
            if (s == CDB_E_NOT_FOUND)
                continue;
            if (s != CDB_OK)
                return s;
            if (committed && h.domain_id == enclave_id && h.key_version != current)
                hits[n++] = lid;
        }
        if (n == 0)
            continue;
        if ((s = catalog_ready(db)) != CDB_OK)
            return s;
        for (i = 0; i < n; i++) {
            cdb_page_header h;
            s = cdb_pager_read(p, hits[i], page_buf, &h); /* decrypt under the old version */
            if (s == CDB_E_NOT_FOUND)
                continue; /* freed between scan and now */
            if (s == CDB_OK && h.domain_id == enclave_id && h.key_version != current) {
                h.key_version = current; /* re-seal under the current version */
                s = cdb_pager_write(p, hits[i], &h, page_buf + off, h.payload_len);
            }
            if (s != CDB_OK)
                return finish_archive_op(db, s);
        }
        if ((s = finish_archive_op(db, CDB_OK)) != CDB_OK)
            return s;
    }
    return CDB_OK;
}

/* Compact an open enclave (S3b, spec 12.4): re-encrypt every page still written
 * under a non-current key version to the current one, then retire every non-current
 * version from the directory record and the in-memory slot, freeing room in the
 * bounded version table (`CDB_ENCLAVE_KEY_VERSIONS_MAX`). page_buf must hold at
 * least p->page_size bytes (caller-owned, as for the blob API). The enclave must be
 * open. A raw attached domain (no directory record) prunes its slot only.
 *
 * Ordering is the crash-safety invariant: all pages move off a version BEFORE it is
 * retired, so no live page is ever left under a retired (dropped) key. */
static cdb_status db_compact_enclave_in(cdb_db *db, uint64_t enclave_id, uint8_t *page_buf,
                                        size_t page_buf_len)
{
    int idx;
    uint32_t current;
    uint32_t stale[CDB_ENCLAVE_KEY_VERSIONS_MAX];
    unsigned nstale = 0, vi, j;
    int has_record;
    cdb_enclave_info tmp;
    cdb_status s;

    if (db == NULL || enclave_id == 0 || page_buf == NULL)
        return CDB_E_INVALID_ARG;
    if (page_buf_len < db->pager.page_size)
        return CDB_E_BUFFER_TOO_SMALL;
    idx = enclave_index(db, enclave_id);
    if (idx < 0)
        return CDB_E_NOT_FOUND; /* not open */
    current = db->enclaves[idx].key_version;
    if (db->enclaves[idx].kver_count <= 1u)
        return CDB_OK; /* only the current version is held: nothing to compact */

    /* 1. Re-encrypt every non-current enclave page to the current version. */
    if ((s = db_reencrypt_to_current(db, enclave_id, current, page_buf)) != CDB_OK)
        return s;

    /* 2. Retire every non-current version. Collect them first (the slot is mutated
     * below), then prune each from the record (a catalog-backed enclave) in its own
     * commit. Pages are all current now, so no retired version is still referenced. */
    for (vi = 0; vi < db->enclaves[idx].kver_count; vi++)
        if (db->enclaves[idx].kver[vi].version != current)
            stale[nstale++] = db->enclaves[idx].kver[vi].version;
    has_record = (cdb_catalog_get_enclave(&db->catalog, enclave_id, &tmp) == CDB_OK);
    for (j = 0; j < nstale; j++) {
        if (has_record) {
            s = finish_archive_op(db,
                                  cdb_catalog_retire_enclave_key_version(&db->catalog, enclave_id,
                                                                         stale[j]));
            if (s != CDB_OK)
                return s;
        }
    }

    /* 3. Shrink the in-memory slot's kver[] to hold only the current version, wiping
     * the retired versions' retained raw keys. */
    for (vi = 0; vi < db->enclaves[idx].kver_count; vi++)
        if (db->enclaves[idx].kver[vi].version == current) {
            if (vi != 0)
                db->enclaves[idx].kver[0] = db->enclaves[idx].kver[vi];
            break;
        }
    for (vi = 1; vi < db->enclaves[idx].kver_count; vi++)
        cdb_crypto_wipe(db->enclaves[idx].kver[vi].enclave_key, 32);
    db->enclaves[idx].kver_count = 1u;
    tx_note_nonjournaled(db); /* #67: non-journaled in-memory enclave state change */
    return CDB_OK;
}

cdb_status cdb_db_compact_enclave(cdb_db *db, uint64_t enclave_id, uint8_t *page_buf,
                                  size_t page_buf_len)
{
    cdb_status r;
    cdb_db_lock(db);
    r = db_compact_enclave_in(db, enclave_id, page_buf, page_buf_len);
    cdb_db_unlock(db);
    return r;
}

/* M27 (spec 12.8, 14.3.4): an enclave is now a persistent catalog object. Its
 * ID is assigned from the shared object counter, not by the caller; a public
 * directory record (the key reference, rotation state, and -- from a later
 * slice -- the encrypted root pages) is written and committed, then the enclave
 * is opened in this session. The enclave's own catalog (its root pages, 14.3.5)
 * is created by a later slice; this slice writes the directory half. */
static cdb_status db_create_enclave_in(cdb_db *db, const char *key_ref, uint64_t rotate_interval,
                                       uint32_t rotate_overdue, uint64_t *out_enclave_id)
{
    unsigned i;
    int free_idx = -1;
    uint8_t raw_key[32];
    uint8_t wrapped[CDB_WRAPPED_KEY_SIZE];
    uint8_t blob_hash_key[32];                 /* ADR-0028: stable per-enclave blob-hash key */
    uint8_t blob_hash_wrapped[CDB_WRAPPED_KEY_SIZE];
    uint64_t now_ns, new_id = 0, commit_seq, rp = 0, rm = 0;
    size_t ref_len;
    cdb_status s;

    if (db == NULL || key_ref == NULL || out_enclave_id == NULL || rotate_overdue > 3u)
        return CDB_E_INVALID_ARG;
    ref_len = strlen(key_ref);
    if (ref_len == 0 || ref_len > CDB_ENCLAVE_KEYREF_MAX)
        return CDB_E_INVALID_ARG;
    /* Encryption needs the master key and its session salt (12.1); G4 (ADR-0022)
     * wraps the enclave key under the KEK, which is itself under the master key,
     * so the master key must be present, not merely the salt. */
    if (!db->has_salt || !db->has_master_key)
        return CDB_E_SECURITY;
    /* Provision/load the KEK before anything persists (its own commit); the
     * enclave key is then wrapped under it (ADR-0022 envelope). */
    if ((s = db_kek_load(db, 1)) != CDB_OK)
        return s;

    /* A free in-memory slot and a resolvable key are both required before the
     * directory record is committed, so a failure persists nothing. The key
     * must come from the keystore (12.3): a random, reference-less key could
     * not be resolved again on reopen, so it is no longer accepted. */
    for (i = 0; i < sizeof(db->enclaves) / sizeof(db->enclaves[0]); i++)
        if (!db->enclaves[i].in_use) {
            free_idx = (int)i;
            break;
        }
    if (free_idx == -1)
        return CDB_E_OVERFLOW;

    s = cdb_crypto_resolve_key(key_ref, db->is_production, db->key_provider, db->key_provider_ctx,
                               raw_key);
    if (s != CDB_OK)
        return s;

    now_ns = (uint64_t)cdb_coord_clock(&db->coord);
    if ((s = catalog_ready(db)) != CDB_OK) {
        cdb_crypto_wipe(raw_key, sizeof raw_key);
        return s;
    }

    /* The ID the record and root pages share, and the commit that writes them,
     * are both known before the write because the baton is held (single-writer):
     * no other object can be created in between (14.3.2, 14.3.5). */
    new_id = cdb_catalog_next_store_id(&db->catalog);
    commit_seq = db->pager.hs.record.committed_seq + 1;

    /* G4 (ADR-0022): wrap the enclave key under the KEK (AES-KW, ADR-0019) for
     * persistence in the directory record. Done before the key is wiped; the
     * wrapped blob carries no secret the KEK (itself master-wrapped) does not
     * already protect, and a master-key rotation never has to rewrite it. */
    s = cdb_crypto_wrap_key(db->kek, raw_key, wrapped);
    if (s != CDB_OK) {
        cdb_crypto_wipe(raw_key, sizeof raw_key);
        return s;
    }

    /* ADR-0028: generate the stable per-enclave blob content-hash key (random, from
     * the env CSPRNG) and wrap it under the KEK as well. It is independent of the
     * enclave key and its version chain, so a later key rotation leaves blob content
     * hashes -- and the refs that embed them -- valid, and blobs never pin a version. */
    s = cdb_crypto_random_bytes_env(&db->env, blob_hash_key, sizeof blob_hash_key);
    if (s == CDB_OK)
        s = cdb_crypto_wrap_key(db->kek, blob_hash_key, blob_hash_wrapped);
    if (s != CDB_OK) {
        cdb_crypto_wipe(raw_key, sizeof raw_key);
        cdb_crypto_wipe(wrapped, sizeof wrapped);
        cdb_crypto_wipe(blob_hash_key, sizeof blob_hash_key);
        return s;
    }

    /* Open the domain in memory first, so the root pages encrypt under its page
     * subkey (the pager's key callback reads the live slot). */
    db->enclaves[free_idx].enclave_id = new_id;
    db->enclaves[free_idx].key_version = 1;
    db->enclaves[free_idx].kver_count = 0; /* fresh slot: version 1 recorded next (S1) */
    /* G2: cache the rotation policy so the write-time overdue check needs no I/O.
     * rotate_last starts at creation time (14.3.4), reset on each key rotation. */
    db->enclaves[free_idx].rotate_last = now_ns;
    db->enclaves[free_idx].rotate_interval = rotate_interval;
    db->enclaves[free_idx].rotate_overdue = rotate_overdue;
    s = enclave_set_key(db, free_idx, raw_key);
    if (s == CDB_OK)
        s = enclave_record_version(db, free_idx, 1u, raw_key);
    cdb_crypto_wipe(raw_key, sizeof raw_key);
    if (s != CDB_OK) {
        cdb_crypto_wipe(wrapped, sizeof wrapped);
        cdb_crypto_wipe(blob_hash_key, sizeof blob_hash_key);
        cdb_crypto_wipe(blob_hash_wrapped, sizeof blob_hash_wrapped);
        cdb_crypto_wipe((uint8_t *)&db->enclaves[free_idx], sizeof db->enclaves[free_idx]);
        return s;
    }
    /* ADR-0028: the stable blob-hash key is the slot's content-hash key (used
     * directly as the blob HMAC key), set once and never rotated. */
    memcpy(db->enclaves[free_idx].hash_key, blob_hash_key, 32);
    cdb_crypto_wipe(blob_hash_key, sizeof blob_hash_key);
    db->enclaves[free_idx].in_use = 1;

    /* Write the two enclave root pages (14.3.5), then the directory record that
     * names them in field 19 (14.3.4) and persists the wrapped key, as one
     * archive commit. The catalog's commit flushes the dirty root pages with the
     * record. */
    s = enclave_write_roots(db, new_id, commit_seq, &rp, &rm);
    if (s == CDB_OK)
        s = cdb_catalog_create_enclave(&db->catalog, key_ref, ref_len, wrapped, blob_hash_wrapped,
                                       rotate_interval, rotate_overdue, now_ns, rp, rm, &new_id);
    cdb_crypto_wipe(wrapped, sizeof wrapped);
    cdb_crypto_wipe(blob_hash_wrapped, sizeof blob_hash_wrapped);
    s = finish_archive_op(db, s);
    if (s != CDB_OK) {
        /* Nothing committed: discard the opened domain so a retry is clean. */
        cdb_crypto_wipe((uint8_t *)&db->enclaves[free_idx], sizeof db->enclaves[free_idx]);
        return s;
    }

    *out_enclave_id = new_id;
    return CDB_OK;
}

static cdb_status db_open_enclave_in(cdb_db *db, uint64_t enclave_id, const char *key_ref);
static cdb_status db_open_enclave_catalog_in(cdb_db *db, uint64_t enclave_id);

/* The enclave's effective rotation interval in ns: its own (field 20), or -- when
 * 0 -- the database configuration's default (rotation_interval_days, 12.4), with
 * the days->ns conversion overflow-guarded. 0 means no timer (never overdue). */
/* Effective rotation interval in ns from an enclave's own field (0 = fall back to
 * the database default rotation_interval_days, 12.4), with the days->ns conversion
 * overflow-guarded. 0 means no timer (never overdue). */
static uint64_t effective_rotation_interval_ns(const cdb_db *db, uint64_t own_interval)
{
    const uint64_t NS_PER_DAY = 86400000000000ULL;
    uint64_t days;
    if (own_interval != 0)
        return own_interval;
    days = db->rotation_interval_days;
    if (days == 0)
        return 0;
    return days > UINT64_MAX / NS_PER_DAY ? UINT64_MAX : days * NS_PER_DAY;
}

/* Effective overdue response (14.3.4) from an enclave's own field (0 = fall back to
 * the database policy), on the 1 warn / 2 refuse-writes / 3 refuse-open scale. */
static uint32_t effective_overdue_response(const cdb_db *db, uint32_t own_resp)
{
    if (own_resp != 0)
        return own_resp;
    switch (db->rotation_policy) {
    case CDB_ROTATION_REFUSE_OPEN:
        return 3u;
    case CDB_ROTATION_REFUSE_WRITES:
        return 2u;
    case CDB_ROTATION_WARN:
    default:
        return 1u;
    }
}

/* Whether a key rotation is overdue: the environment's clock is past rotate_last
 * by more than the effective interval (12.4). The coord clock is monotonic-backed,
 * so a backward wall-clock jump cannot make this flap (14.4.4). */
static int rotation_is_overdue(cdb_db *db, uint64_t rotate_last, uint64_t own_interval)
{
    uint64_t iv = effective_rotation_interval_ns(db, own_interval);
    int64_t now = cdb_coord_clock(&db->coord);
    uint64_t un = now > 0 ? (uint64_t)now : 0u;
    if (iv == 0)
        return 0;
    return un > rotate_last && (un - rotate_last) > iv;
}

static uint32_t enclave_overdue_response(const cdb_db *db, const cdb_enclave_info *rec)
{
    return effective_overdue_response(db, rec->rotate_overdue);
}

static int enclave_rotation_overdue(cdb_db *db, const cdb_enclave_info *rec)
{
    return rotation_is_overdue(db, rec->rotate_last, rec->rotate_interval);
}

/* G2 (14.3.4): writes are refused to an open enclave whose key rotation is overdue
 * and whose effective overdue response is >= 2 (refuse-writes, or the stricter
 * refuse-open). Resolved entirely from the slot's cached rotation policy + the
 * monotonic clock -- no catalog I/O, so it is cheap per write op. An unopened
 * domain, a public store (domain 0), or a raw attached domain (no policy,
 * interval 0) is never refused. */
int cdb_db_enclave_writes_refused(cdb_db *db, uint64_t domain)
{
    int i = enclave_index(db, domain);
    if (i < 0)
        return 0;
    if (!rotation_is_overdue(db, db->enclaves[i].rotate_last, db->enclaves[i].rotate_interval))
        return 0;
    return effective_overdue_response(db, db->enclaves[i].rotate_overdue) >= 2u;
}

cdb_status cdb_db_open_enclave(cdb_db *db, uint64_t enclave_id)
{
    cdb_status r;
    cdb_db_lock(db);
    r = db_open_enclave_catalog_in(db, enclave_id);
    cdb_db_unlock(db);
    return r;
}

/* Catalog-backed open (spec 14.3.4, 14.3.5): the directory record names the
 * enclave and holds the current-version key reference, so the caller supplies
 * only the ID. The record's reference is resolved (never a caller's), the domain
 * is opened, and the key is authenticated against a root page; a key that does
 * not authenticate it is the wrong key -- the open fails CDB_E_SECURITY and
 * caches nothing (14.3.5). Shares the raw in-memory activation with
 * cdb_db_enclave_attach but, unlike it, consults the catalog. */
static cdb_status db_open_enclave_catalog_in(cdb_db *db, uint64_t enclave_id)
{
    cdb_enclave_info rec;
    cdb_enclave_root root;
    unsigned i;
    int idx = -1;
    uint8_t raw_key[32];
    cdb_status s;

    if (db == NULL || enclave_id == 0)
        return CDB_E_INVALID_ARG;
    /* Encryption needs the master key and its session salt (12.1); G4 (ADR-0022)
     * unwraps the stored enclave key under the master key, so the master key must
     * be present. */
    if (!db->has_salt || !db->has_master_key)
        return CDB_E_SECURITY;
    if (!db->has_catalog)
        return CDB_E_STATE;

    s = cdb_catalog_get_enclave(&db->catalog, enclave_id, &rec);
    if (s != CDB_OK)
        return s; /* CDB_E_NOT_FOUND: the ID is not an enclave */
    if (rec.flags & CDB_ENCLAVE_DROPPED)
        return CDB_E_NOT_FOUND; /* a dropped enclave is logically absent */

    /* Rotation state is public and checked before any key is fetched (14.3.4):
     * an overdue enclave whose response is "refuse to open" is not opened. */
    if (enclave_overdue_response(db, &rec) == 3u && enclave_rotation_overdue(db, &rec))
        return CDB_E_SECURITY;

    for (i = 0; i < sizeof(db->enclaves) / sizeof(db->enclaves[0]); i++) {
        if (db->enclaves[i].in_use && db->enclaves[i].enclave_id == enclave_id)
            return CDB_OK; /* already open (and already authenticated) */
        if (!db->enclaves[i].in_use && idx == -1)
            idx = (int)i;
    }
    if (idx == -1)
        return CDB_E_OVERFLOW;

    /* G4 (ADR-0022): the record persists the enclave key wrapped under the KEK
     * (14.3.4 field 17 sub-field 3). Load the KEK (unwrapped under the master key;
     * must already exist for an enclave to exist), then unwrap the enclave key
     * under it (ADR-0019 KW primitive) -- no provider round-trip. A bad ICV /
     * wrong master key or missing KEK fails closed (CDB_E_SECURITY) emitting no
     * key bytes. decode_enclave already requires the wrapped key. */
    s = db_kek_load(db, 0);
    if (s != CDB_OK)
        return s;
    db->enclaves[idx].enclave_id = enclave_id;
    db->enclaves[idx].key_version = rec.cur_version;
    db->enclaves[idx].kver_count = 0;
    /* M27 CR5 option B: cache the private link store id from the record, and start
     * its in-memory handles fresh -- the sealed per-enclave link store opens lazily
     * on first use, and a reused slot must not keep a prior enclave's open indexes. */
    db->enclaves[idx].link_store_id = rec.link_store_id;
    memset(&db->enclaves[idx].priv_links, 0, sizeof db->enclaves[idx].priv_links);
    /* G2: cache the rotation policy from the record for the write-time check. */
    db->enclaves[idx].rotate_last = rec.rotate_last;
    db->enclaves[idx].rotate_interval = rec.rotate_interval;
    db->enclaves[idx].rotate_overdue = rec.rotate_overdue;
    /* S1: unwrap EVERY in-use version's key under the KEK into kver[], so a page
     * written under an older version still decrypts after a rotation; set the
     * current version's active subkeys. A bad ICV / wrong master key fails closed
     * (CDB_E_SECURITY), caching nothing. */
    {
        unsigned vi;
        for (vi = 0; vi < rec.version_count; vi++) {
            s = db_enclave_unwrap_stored_key(db->kek, rec.versions[vi].wrapped_key, raw_key);
            if (s == CDB_OK)
                s = enclave_record_version(db, idx, rec.versions[vi].version, raw_key);
            if (s == CDB_OK && rec.versions[vi].version == rec.cur_version)
                s = enclave_set_key(db, idx, raw_key);
            cdb_crypto_wipe(raw_key, sizeof raw_key);
            if (s != CDB_OK) {
                cdb_crypto_wipe((uint8_t *)&db->enclaves[idx], sizeof db->enclaves[idx]);
                return CDB_E_SECURITY;
            }
        }
    }
    /* ADR-0028: unwrap the stable blob content-hash key (field 23) under the KEK
     * into the slot. Version-independent -- set once here, never re-derived on a
     * rotation. A bad ICV / wrong KEK fails closed, caching nothing. */
    s = db_enclave_unwrap_stored_key(db->kek, rec.wrapped_blob_hash_key,
                                     db->enclaves[idx].hash_key);
    if (s != CDB_OK) {
        cdb_crypto_wipe((uint8_t *)&db->enclaves[idx], sizeof db->enclaves[idx]);
        return CDB_E_SECURITY;
    }
    db->enclaves[idx].in_use = 1;

    /* Authenticate: a correct key decrypts and verifies a root page. A wrong key
     * fails the page's AEAD tag, so discard the slot and fail closed (14.3.5). */
    s = db_enclave_root_read_in(db, enclave_id, &root);
    if (s != CDB_OK) {
        cdb_crypto_wipe((uint8_t *)&db->enclaves[idx], sizeof db->enclaves[idx]);
        return CDB_E_SECURITY;
    }
    /* #67: opening mutates non-journaled in-memory enclave state a savepoint
     * rollback cannot undo, so it is a counted site (as the raw path is). */
    tx_note_nonjournaled(db);
    return CDB_OK;
}

/* Low-level raw-domain activation: resolves key_ref and opens domain_id in
 * memory, with NO catalog directory record and NO page allocation (unlike
 * cdb_db_create_enclave). The caller chooses the ID. Used by the pager/salt
 * layer, which addresses encryption domains directly, below the enclave
 * catalog (spec 12.1, 14.2.8). Shares the in-memory open path with
 * cdb_db_open_enclave; the distinction is that this one never consults the
 * catalog, so it stays stable as open_enclave becomes catalog-aware. */
cdb_status cdb_db_enclave_attach(cdb_db *db, uint64_t domain_id, const char *key_ref)
{
    cdb_status r;
    cdb_db_lock(db);
    r = db_open_enclave_in(db, domain_id, key_ref);
    cdb_db_unlock(db);
    return r;
}

static cdb_status db_open_enclave_in(cdb_db *db, uint64_t enclave_id, const char *key_ref)
{
    unsigned i;
    int idx = -1;
    uint8_t raw_key[32];
    cdb_status s;

    if (db == NULL || enclave_id == 0 || key_ref == NULL)
        return CDB_E_INVALID_ARG;
    if (!db->has_salt)
        return CDB_E_SECURITY;

    for (i = 0; i < sizeof(db->enclaves) / sizeof(db->enclaves[0]); i++) {
        if (db->enclaves[i].in_use && db->enclaves[i].enclave_id == enclave_id) {
            idx = (int)i;
            break;
        } else if (!db->enclaves[i].in_use && idx == -1) {
            idx = (int)i;
        }
    }

    if (idx == -1)
        return CDB_E_OVERFLOW;

    s = cdb_crypto_resolve_key(key_ref, db->is_production, db->key_provider, db->key_provider_ctx,
                               raw_key);
    if (s != CDB_OK)
        return s;

    db->enclaves[idx].enclave_id = enclave_id;
    if (db->enclaves[idx].key_version == 0)
        db->enclaves[idx].key_version = 1;
    db->enclaves[idx].kver_count = 0;
    /* G2: a raw attached domain has no directory record and no rotation policy,
     * so it is never overdue -- clear the cached fields on this (possibly reused)
     * slot so stale policy can never refuse its writes. */
    db->enclaves[idx].rotate_last = 0;
    db->enclaves[idx].rotate_interval = 0;
    db->enclaves[idx].rotate_overdue = 0;
    s = enclave_set_key(db, idx, raw_key);
    if (s == CDB_OK) /* S1: the raw path holds the single current version */
        s = enclave_record_version(db, idx, db->enclaves[idx].key_version, raw_key);
    /* ADR-0028: a raw attached domain has no directory record and thus no stable
     * blob-hash key, so derive its content-hash key from the attach key directly
     * (as before). Raw domains are in-memory only and do not rotate-persist. */
    if (s == CDB_OK)
        s = cdb_crypto_derive_subkey(raw_key, CDB_SUBKEY_CONTENT_HASH, NULL,
                                     db->enclaves[idx].hash_key);

    cdb_crypto_wipe(raw_key, sizeof raw_key);

    if (s != CDB_OK)
        return s;

    db->enclaves[idx].in_use = 1;
    /* #67: open_enclave mutates non-journaled in-memory enclave state (enclave_id,
     * key_version, key material, in_use) that a savepoint rollback cannot undo —
     * unlike the read-only cdb_db_check_key_rotation — so it is a counted site. */
    tx_note_nonjournaled(db);
    return CDB_OK;
}

static cdb_status db_rotate_master_key_in(cdb_db *db, const char *new_master_key_uri);

cdb_status cdb_db_rotate_master_key(cdb_db *db, const char *new_master_key_uri)
{
    cdb_status r;
    cdb_db_lock(db);
    r = db_rotate_master_key_in(db, new_master_key_uri);
    cdb_db_unlock(db);
    return r;
}

static cdb_status db_rotate_master_key_in(cdb_db *db, const char *new_master_key_uri)
{
    uint8_t new_mk[32];
    uint8_t new_integrity[32];
    cdb_status s;

    if (db == NULL || new_master_key_uri == NULL)
        return CDB_E_INVALID_ARG;

    s = cdb_crypto_resolve_key(new_master_key_uri, db->is_production, db->key_provider,
                               db->key_provider_ctx, new_mk);
    if (s != CDB_OK)
        return s;

    /* Derive the new integrity key into a temp first (pure HKDF), so the only
     * step after the durable KEK re-wrap below is an in-memory swap that cannot
     * fail -- no window where the KEK is persisted under the new master but the
     * session still runs on the old one. */
    s = cdb_crypto_derive_subkey(new_mk, CDB_SUBKEY_INTEGRITY, NULL, new_integrity);
    if (s != CDB_OK) {
        cdb_crypto_wipe(new_mk, sizeof new_mk);
        return s;
    }

    /* G4 (ADR-0022) KEK envelope: re-wrap the single KEK under the new master key
     * and persist it (14.3.3 key 0B) -- the ONLY durable write a master-key
     * rotation makes against key material, O(1), enclave records untouched (spec
     * 12.4: cheap and immediate). Done while db->master_key is still the old key
     * (db_kek_rewrap loads the KEK under it), and it fails closed BEFORE the new
     * key is adopted, so a persisted enclave key can never become unreadable. */
    s = db_kek_rewrap(db, new_mk);
    if (s != CDB_OK) {
        cdb_crypto_wipe(new_mk, sizeof new_mk);
        cdb_crypto_wipe(new_integrity, sizeof new_integrity);
        return s;
    }

    memcpy(db->master_key, new_mk, 32);
    memcpy(db->integrity_key, new_integrity, 32);
    db->has_master_key = 1;
    db->has_integrity_key = 1;
    cdb_crypto_wipe(new_mk, sizeof new_mk);
    cdb_crypto_wipe(new_integrity, sizeof new_integrity);

    /* Update pager */
    cdb_pager_set_crypto(&db->pager, db->aead_alg, db->master_key, db->integrity_key,
                         cdb_db_domain_key_cb, db);

    /* FR3/AC5 (spec 12.7): a master-key rotation is a governance event. Record
     * a redacted KEY_OP in the audit series — NO key material, only a sub-op
     * marker. Attributed-governance scope: emitted when a principal
     * identity governs the database (the audit event is attributed to it);
     * best-effort so a failed audit append cannot undo a completed rotation. */
    db_governance_audit(db, CDB_AUDIT_KEY_OP, 0, 0, CDB_GOV_SUBOP_MASTER_KEY);

    tx_note_nonjournaled(db); /* #67: non-journaled master-key rotation state change */
    return CDB_OK;
}

static cdb_status db_rotate_enclave_key_in(cdb_db *db, uint64_t enclave_id,
                                           const char *new_enclave_key_uri);

cdb_status cdb_db_rotate_enclave_key(cdb_db *db, uint64_t enclave_id,
                                     const char *new_enclave_key_uri)
{
    cdb_status r;
    cdb_db_lock(db);
    r = db_rotate_enclave_key_in(db, enclave_id, new_enclave_key_uri);
    cdb_db_unlock(db);
    return r;
}

static cdb_status db_rotate_enclave_key_in(cdb_db *db, uint64_t enclave_id,
                                           const char *new_enclave_key_uri)
{
    unsigned i;
    int idx = -1;
    uint8_t raw_key[32], wrapped[CDB_WRAPPED_KEY_SIZE];
    cdb_enclave_info info;
    const char *ref;
    size_t ref_len;
    uint32_t new_version;
    uint64_t now_ns;
    cdb_status s;

    if (db == NULL || enclave_id == 0)
        return CDB_E_INVALID_ARG;

    for (i = 0; i < sizeof(db->enclaves) / sizeof(db->enclaves[0]); i++) {
        if (db->enclaves[i].in_use && db->enclaves[i].enclave_id == enclave_id) {
            idx = (int)i;
            break;
        }
    }
    if (idx == -1)
        return CDB_E_NOT_FOUND;
    /* Bound the version table up front (S1): a rotation the catalog would reject for
     * overflow must not derive a key it cannot persist. S3b auto-compaction makes
     * room by re-encrypting every non-current page to the current version and
     * retiring the old versions, dropping the slot to a single version. It needs one
     * page of scratch; the env allocator backs it (host) -- with no allocator (pure
     * MCU) the caller must compact explicitly first with its own buffer, so the cap
     * is still reported as CDB_E_OUT_OF_BUDGET. */
    if (db->enclaves[idx].kver_count >= CDB_ENCLAVE_KEY_VERSIONS_MAX) {
        uint8_t *pb;
        if (db->env.ops == NULL || db->env.ops->alloc == NULL || db->env.ops->free == NULL)
            return CDB_E_OUT_OF_BUDGET;
        pb = db->env.ops->alloc(db->env.ctx, db->pager.page_size);
        if (pb == NULL)
            return CDB_E_OUT_OF_BUDGET;
        s = db_compact_enclave_in(db, enclave_id, pb, db->pager.page_size);
        db->env.ops->free(db->env.ctx, pb);
        if (s != CDB_OK)
            return s;
        if (db->enclaves[idx].kver_count >= CDB_ENCLAVE_KEY_VERSIONS_MAX)
            return CDB_E_OUT_OF_BUDGET; /* compaction freed nothing: fail closed */
    }

    if (new_enclave_key_uri != NULL) {
        s = cdb_crypto_resolve_key(new_enclave_key_uri, db->is_production, db->key_provider,
                                   db->key_provider_ctx, raw_key);
        if (s != CDB_OK)
            return s;
    } else {
        s = cdb_crypto_random_bytes_env(&db->env, raw_key, 32);
        if (s != CDB_OK)
            return s;
    }

    new_version = (uint32_t)(db->enclaves[idx].key_version + 1u);
    /* G2: a rotation is the remediation for an overdue enclave, so it restamps the
     * rotation timer (14.3.4). The monotonic-backed coord clock is the same source
     * the overdue check reads, so the enclave is no longer overdue after this. */
    now_ns = (uint64_t)cdb_coord_clock(&db->coord);

    /* A catalog-backed enclave (cdb_db_create_enclave) persists the rotation; a raw
     * attached domain (cdb_db_enclave_attach) has no directory record, so it rotates
     * in memory only (not durable by design). */
    s = cdb_catalog_get_enclave(&db->catalog, enclave_id, &info);
    if (s == CDB_OK) {
        /* The new version's reference: the supplied URI, else reuse the enclave's
         * current reference (informational under the KEK envelope -- the wrapped blob
         * is authoritative, G4/ADR-0022). */
        if (new_enclave_key_uri != NULL) {
            ref = new_enclave_key_uri;
            ref_len = strlen(new_enclave_key_uri);
            if (ref_len == 0 || ref_len > CDB_ENCLAVE_KEYREF_MAX) {
                cdb_crypto_wipe(raw_key, sizeof raw_key);
                return CDB_E_INVALID_ARG;
            }
        } else {
            ref = info.key_ref;
            ref_len = info.key_ref_len;
        }
        /* KEK-wrap the new key and PERSIST it as a new field-17 version (durable)
         * BEFORE any in-memory change (S1): a crash before the catalog commit leaves
         * the old current version intact; after it, reopen sees the new version as
         * current and still holds every older one, so old pages keep decrypting. */
        s = db_kek_load(db, 0);
        if (s == CDB_OK)
            s = cdb_crypto_wrap_key(db->kek, raw_key, wrapped);
        if (s == CDB_OK)
            s = cdb_catalog_add_enclave_key_version(&db->catalog, enclave_id, new_version, ref,
                                                    ref_len, wrapped, now_ns);
        cdb_crypto_wipe(wrapped, sizeof wrapped);
    } else if (s == CDB_E_NOT_FOUND) {
        s = CDB_OK; /* raw attached domain: in-memory rotation only */
    }
    if (s != CDB_OK) {
        cdb_crypto_wipe(raw_key, sizeof raw_key);
        return s;
    }

    /* Durable now: the in-memory swap is logically infallible. Keep the new
     * version's raw key for multi-version page decryption, make it current, and bump
     * the live version. */
    db->enclaves[idx].key_version = new_version;
    db->enclaves[idx].rotate_last = now_ns; /* G2: overdue cleared in memory too */
    s = enclave_record_version(db, idx, new_version, raw_key);
    if (s == CDB_OK)
        s = enclave_set_key(db, idx, raw_key);
    cdb_crypto_wipe(raw_key, sizeof raw_key);
    if (s != CDB_OK)
        return s; /* unreachable: bounded above, subkey derivation cannot fail here */

    cdb_pager_cache_wipe_domain(&db->pager, enclave_id);
    tx_note_nonjournaled(db); /* #67: non-journaled enclave-key rotation state change */
    return CDB_OK;
}

static cdb_status db_check_key_rotation_in(cdb_db *db);

cdb_status cdb_db_check_key_rotation(cdb_db *db)
{
    cdb_status r;
    cdb_db_lock(db);
    r = db_check_key_rotation_in(db);
    cdb_db_unlock(db);
    return r;
}

static cdb_status db_check_key_rotation_in(cdb_db *db)
{
    if (db == NULL)
        return CDB_E_INVALID_ARG;
    if (db->rotation_interval_days == 0)
        return CDB_OK;

    if (db->rotation_policy == CDB_ROTATION_REFUSE_OPEN
        || db->rotation_policy == CDB_ROTATION_REFUSE_WRITES) {
        if (db->rotation_expired)
            return CDB_E_SECURITY;
    }
    return CDB_OK;
}

static cdb_status db_register_principal_in(cdb_db *db, uint64_t principal_id, uint32_t tenant_id,
                                           const uint8_t pubkey[33]);

cdb_status cdb_db_register_principal(cdb_db *db, uint64_t principal_id, uint32_t tenant_id,
                                     const uint8_t pubkey[33])
{
    cdb_status s;
    cdb_db_lock(db);
    s = db_register_principal_in(db, principal_id, tenant_id, pubkey);
    cdb_db_unlock(db);
    return s;
}

static cdb_status db_register_principal_in(cdb_db *db, uint64_t principal_id, uint32_t tenant_id,
                                           const uint8_t pubkey[33])
{
    unsigned i;
    int free_idx = -1;

    if (db == NULL || principal_id == 0)
        return CDB_E_INVALID_ARG;

    for (i = 0; i < sizeof(db->rbac_grants) / sizeof(db->rbac_grants[0]); i++) {
        if (db->rbac_grants[i].in_use) {
            if (db->rbac_grants[i].principal_id == principal_id) {
                db->rbac_grants[i].tenant_id = tenant_id;
                if (pubkey != NULL)
                    memcpy(db->rbac_grants[i].pubkey, pubkey, 33);
                tx_note_nonjournaled(db); /* #67: non-journaled RBAC principal update */
                return CDB_OK;
            }
        } else if (free_idx == -1) {
            free_idx = (int)i;
        }
    }

    if (free_idx == -1)
        return CDB_E_OVERFLOW;

    db->rbac_grants[free_idx].principal_id = principal_id;
    db->rbac_grants[free_idx].tenant_id = tenant_id;
    if (pubkey != NULL)
        memcpy(db->rbac_grants[free_idx].pubkey, pubkey, 33);
    else
        memset(db->rbac_grants[free_idx].pubkey, 0, 33);
    db->rbac_grants[free_idx].scope = 0;
    db->rbac_grants[free_idx].perms = 0;
    db->rbac_grants[free_idx].in_use = 1;
    db->num_grants++;
    tx_note_nonjournaled(db); /* #67: non-journaled RBAC principal registration */
    return CDB_OK;
}

static cdb_status db_grant_role_in(cdb_db *db, uint64_t principal_id, uint32_t role_id,
                                   uint64_t scope_store_or_enclave, uint8_t perm_mask);

cdb_status cdb_db_grant_role(cdb_db *db, uint64_t principal_id, uint32_t role_id,
                             uint64_t scope_store_or_enclave, uint8_t perm_mask)
{
    cdb_status r;
    cdb_db_lock(db);
    r = db_grant_role_in(db, principal_id, role_id, scope_store_or_enclave, perm_mask);
    cdb_db_unlock(db);
    return r;
}

static cdb_status db_grant_role_in(cdb_db *db, uint64_t principal_id, uint32_t role_id,
                                   uint64_t scope_store_or_enclave, uint8_t perm_mask)
{
    unsigned i;
    int free_idx = -1;
    (void)role_id;

    if (db == NULL || principal_id == 0)
        return CDB_E_INVALID_ARG;

    for (i = 0; i < sizeof(db->rbac_grants) / sizeof(db->rbac_grants[0]); i++) {
        if (db->rbac_grants[i].in_use) {
            if (db->rbac_grants[i].principal_id == principal_id
                && db->rbac_grants[i].scope == scope_store_or_enclave) {
                db->rbac_grants[i].perms |= perm_mask;
                tx_note_nonjournaled(db); /* #67: non-journaled RBAC role grant update */
                return CDB_OK;
            }
        } else if (free_idx == -1) {
            free_idx = (int)i;
        }
    }

    if (free_idx == -1)
        return CDB_E_OVERFLOW;

    db->rbac_grants[free_idx].principal_id = principal_id;
    db->rbac_grants[free_idx].scope = scope_store_or_enclave;
    db->rbac_grants[free_idx].perms = perm_mask;
    db->rbac_grants[free_idx].in_use = 1;
    db->num_grants++;
    tx_note_nonjournaled(db); /* #67: non-journaled RBAC role grant */
    return CDB_OK;
}

static cdb_status db_check_perm_in(cdb_db *db, uint64_t principal_id,
                                   uint64_t scope_store_or_enclave, uint8_t required_perm);

cdb_status cdb_db_check_perm(cdb_db *db, uint64_t principal_id, uint64_t scope_store_or_enclave,
                             uint8_t required_perm)
{
    cdb_status r;
    cdb_db_lock(db);
    r = db_check_perm_in(db, principal_id, scope_store_or_enclave, required_perm);
    cdb_db_unlock(db);
    return r;
}

static cdb_status db_check_perm_in(cdb_db *db, uint64_t principal_id,
                                   uint64_t scope_store_or_enclave, uint8_t required_perm)
{
    unsigned i;

    if (db == NULL)
        return CDB_E_INVALID_ARG;

    if (db->num_grants == 0)
        return CDB_OK;

    if (principal_id == 0)
        return CDB_E_SECURITY;

    for (i = 0; i < sizeof(db->rbac_grants) / sizeof(db->rbac_grants[0]); i++) {
        if (!db->rbac_grants[i].in_use)
            continue;
        if (db->rbac_grants[i].principal_id == principal_id) {
            if (db->rbac_grants[i].perms & CDB_PERM_ADMIN)
                return CDB_OK;
            if (db->rbac_grants[i].scope == 0
                || db->rbac_grants[i].scope == scope_store_or_enclave) {
                if ((db->rbac_grants[i].perms & required_perm) == required_perm)
                    return CDB_OK;
            }
        }
    }

    return CDB_E_SECURITY;
}

static cdb_status db_trigger_register_in(cdb_db *db, const char *name, size_t name_len,
                                         uint64_t store_id, uint8_t events, const char *proc_name,
                                         size_t proc_len, uint8_t max_depth);

cdb_status cdb_db_trigger_register(cdb_db *db, const char *name, size_t name_len, uint64_t store_id,
                                   uint8_t events, const char *proc_name, size_t proc_len,
                                   uint8_t max_depth)
{
    cdb_status r;
    cdb_db_lock(db);
    r = db_trigger_register_in(db, name, name_len, store_id, events, proc_name, proc_len,
                               max_depth);
    cdb_db_unlock(db);
    return r;
}

static cdb_status db_trigger_register_in(cdb_db *db, const char *name, size_t name_len,
                                         uint64_t store_id, uint8_t events, const char *proc_name,
                                         size_t proc_len, uint8_t max_depth)
{
    cdb_status s;
    if (db == NULL)
        return CDB_E_INVALID_ARG;
    s = cdb_trigger_register(&db->triggers, name, name_len, store_id, events, proc_name, proc_len,
                             max_depth);
    if (s == CDB_OK)
        tx_note_nonjournaled(db); /* #67: non-journaled trigger registration */
    return s;
}

static cdb_status db_trigger_unregister_in(cdb_db *db, const char *name, size_t name_len);

cdb_status cdb_db_trigger_unregister(cdb_db *db, const char *name, size_t name_len)
{
    cdb_status r;
    cdb_db_lock(db);
    r = db_trigger_unregister_in(db, name, name_len);
    cdb_db_unlock(db);
    return r;
}

static cdb_status db_trigger_unregister_in(cdb_db *db, const char *name, size_t name_len)
{
    cdb_status s;
    if (db == NULL)
        return CDB_E_INVALID_ARG;
    s = cdb_trigger_unregister(&db->triggers, name, name_len);
    if (s == CDB_OK)
        tx_note_nonjournaled(db); /* #67: non-journaled trigger unregistration */
    return s;
}

cdb_status cdb_db_register_proc(cdb_db *db, const char *name, size_t name_len,
                                const uint8_t *bytecode, size_t bytecode_len)
{
    cdb_status r;
    if (db == NULL)
        return CDB_E_INVALID_ARG;
    cdb_db_lock(db);
    r = cdb_trigger_register_proc(&db->triggers, name, name_len, bytecode, bytecode_len);
    cdb_db_unlock(db);
    return r;
}

/* Fires any post-commit triggers captured during the just-committed transaction
 * (#35, spec 11.6/11.9). Called after the commit record is durable and the lock
 * is released, so a trigger procedure may itself open a sub-transaction. The
 * base mutation is already committed (ADR-4): a trigger-procedure error is
 * surfaced to the caller but does not roll the committed data back. The ring is
 * always cleared, so a failing trigger does not re-fire on the next commit. */
static cdb_status drain_pending_triggers(cdb_db *db)
{
    cdb_status first_err = CDB_OK;
    size_t n = db->n_pending_triggers;
    size_t i;

    for (i = 0; i < n; i++) {
        cdb_value new_val;
        cdb_status s;
        /* Row-identity marshalling: the mutated entry ID is passed as the new
         * value (old is NULL). Full row-content marshalling is a later
         * refinement; the identity is enough to drive and prove dispatch. */
        cdb_eval_make_int(&new_val, (int64_t)db->pending_triggers[i].entry_id);
        s = cdb_trigger_dispatch(&db->triggers, db, db->pending_triggers[i].store_id,
                                 db->pending_triggers[i].event, NULL, &new_val, 0u);
        if (s != CDB_OK && first_err == CDB_OK)
            first_err = s;
    }
    db->n_pending_triggers = 0;
    return first_err;
}

/* -------------------------------------------------- public CMBQL text query */

cdb_status cdb_db_query(cdb_db *db, const char *text, size_t text_len,
                        const struct cdb_eval_param *params, size_t n_params, uint8_t *wire_scratch,
                        size_t wire_cap, struct cdb_exec_cursor *out_cursor, uint8_t *exec_scratch,
                        size_t exec_cap, struct cdb_compile_error *err)
{
    size_t wire_len = 0;
    cdb_status s;

    /* Fail closed on any missing buffer; buffers are caller-owned (no-heap). */
    if (db == NULL || text == NULL || wire_scratch == NULL || wire_cap == 0 || out_cursor == NULL
        || exec_scratch == NULL || exec_cap == 0)
        return CDB_E_INVALID_ARG;

    /* Compile CMBQL text -> CMBQ wire against this database's catalog. A parse
     * error surfaces here (typed) with position/message in *err. */
    s = cdb_compile_query(text, text_len, cdb_db_catalog(db), wire_scratch, wire_cap, &wire_len,
                          err);
    if (s != CDB_OK)
        return s;

    /* Open a streaming cursor over the validated plan (mirrors the proc-VM
     * OPEN_CURSOR path). The caller drives cdb_exec_next / cdb_exec_close. */
    return cdb_exec_open((cdb_exec_cursor *)out_cursor, db, wire_scratch, wire_len,
                         (const cdb_eval_param *)params, n_params, exec_scratch, exec_cap);
}

/* -------------------------------------------------------- streaming blobs */

static const uint8_t *get_enclave_hash_key(cdb_db *db, uint64_t store_id)
{
    int i = enclave_index(db, store_domain(db, store_id));
    return i < 0 ? NULL : db->enclaves[i].hash_key;
}

/* ADR-0028 supersedes the former per-version content-hash recovery: the blob
 * content hash is keyed by the enclave's stable blob-hash key (get_enclave_hash_key),
 * so no version-specific subkey derivation is needed on read. */

static cdb_status db_blob_write_begin_in(cdb_db *db, uint64_t store_id, uint8_t *scratch,
                                         cdb_blob_writer *w);

cdb_status cdb_db_blob_write_begin(cdb_db *db, uint64_t store_id, uint8_t *scratch,
                                   cdb_blob_writer *w)
{
    cdb_status r;
    cdb_db_lock(db);
    r = db_blob_write_begin_in(db, store_id, scratch, w);
    if (r == CDB_OK)
        w->db = db; /* the stream's later calls take this database's lock */
    cdb_db_unlock(db);
    return r;
}

static cdb_status db_blob_write_begin_in(cdb_db *db, uint64_t store_id, uint8_t *scratch,
                                         cdb_blob_writer *w)
{
    const uint8_t *hkey;
    int ei;
    cdb_status s;
    if (db == NULL)
        return CDB_E_INVALID_ARG;
    /* ADR-0028: the content HMAC is keyed by the enclave's stable blob-hash key. */
    hkey = get_enclave_hash_key(db, store_id);
    s = cdb_blob_write_begin(&db->pager, store_id, scratch, hkey, w);
    /* Stamp the blob's pages with the enclave's current key version so each page
     * DECRYPTS under the matching version page key after a rotation (page AEAD is
     * still version-keyed; only the content hash is now version-independent).
     * Public store (no enclave) stays version 0. */
    if (s == CDB_OK) {
        ei = enclave_index(db, store_domain(db, store_id));
        w->key_version = ei < 0 ? 0u : db->enclaves[ei].key_version;
    }
    return s;
}

/* The stream calls take the lock of the database the stream began in. */
cdb_status cdb_db_blob_write_chunk(cdb_blob_writer *w, const void *chunk, size_t len)
{
    cdb_db *db = w != NULL ? (cdb_db *)w->db : NULL;
    cdb_status s;
    cdb_db_lock(db);
    s = cdb_blob_write_chunk(w, chunk, len);
    cdb_db_unlock(db);
    return s;
}

cdb_status cdb_db_blob_write_end(cdb_blob_writer *w, cdb_blob_ref *out_ref)
{
    cdb_db *db = w != NULL ? (cdb_db *)w->db : NULL;
    cdb_status s;
    cdb_db_lock(db);
    if (db != NULL)
        s = cdb_blob_write_end_db(db, w, store_domain(db, w->store_id), out_ref);
    else
        s = cdb_blob_write_end(w, out_ref);
    cdb_db_unlock(db);
    return s;
}

cdb_status cdb_db_blob_write_abort(cdb_blob_writer *w)
{
    cdb_db *db = w != NULL ? (cdb_db *)w->db : NULL;
    cdb_status s;
    cdb_db_lock(db);
    s = cdb_blob_write_abort(w);
    cdb_db_unlock(db);
    return s;
}

static cdb_status db_blob_read_begin_in(cdb_db *db, uint64_t store_id, const cdb_blob_ref *ref,
                                        uint8_t *page_buf, int verify_hash, cdb_blob_reader *r);

cdb_status cdb_db_blob_read_begin(cdb_db *db, uint64_t store_id, const cdb_blob_ref *ref,
                                  uint8_t *page_buf, int verify_hash, cdb_blob_reader *r)
{
    cdb_status s;
    cdb_db_lock(db);
    s = db_blob_read_begin_in(db, store_id, ref, page_buf, verify_hash, r);
    if (s == CDB_OK)
        r->db = db; /* the stream's later calls take this database's lock */
    cdb_db_unlock(db);
    return s;
}

static cdb_status db_blob_read_begin_in(cdb_db *db, uint64_t store_id, const cdb_blob_ref *ref,
                                        uint8_t *page_buf, int verify_hash, cdb_blob_reader *r)
{
    const uint8_t *hkey;
    if (db == NULL)
        return CDB_E_INVALID_ARG;
    /* ADR-0028: a blob's content HMAC is keyed by the enclave's STABLE blob-hash
     * key (version-independent), so the slot's hash_key verifies the blob whatever
     * key version wrote it -- no first-page peek, no per-version subkey recovery.
     * A public store has no key (hkey NULL): the content hash is a plain SHA-256. */
    hkey = get_enclave_hash_key(db, store_id);
    return cdb_blob_read_begin(&db->pager, store_id, ref, page_buf, verify_hash, hkey, r);
}

cdb_status cdb_db_blob_read_chunk(cdb_blob_reader *r, void *dest, size_t cap, size_t *out_len)
{
    cdb_db *db = r != NULL ? (cdb_db *)r->db : NULL;
    cdb_status s;
    cdb_db_lock(db);
    s = cdb_blob_read_chunk(r, dest, cap, out_len);
    cdb_db_unlock(db);
    return s;
}

cdb_status cdb_db_blob_read_end(cdb_blob_reader *r)
{
    cdb_db *db = r != NULL ? (cdb_db *)r->db : NULL;
    cdb_status s;
    cdb_db_lock(db);
    s = cdb_blob_read_end(r);
    cdb_db_unlock(db);
    return s;
}

static cdb_status db_blob_free_in(cdb_db *db, uint64_t store_id, const cdb_blob_ref *ref,
                                  uint8_t *page_buf);

cdb_status cdb_db_blob_free(cdb_db *db, uint64_t store_id, const cdb_blob_ref *ref,
                            uint8_t *page_buf)
{
    cdb_status r;
    cdb_db_lock(db);
    r = db_blob_free_in(db, store_id, ref, page_buf);
    cdb_db_unlock(db);
    return r;
}

static cdb_status db_blob_free_in(cdb_db *db, uint64_t store_id, const cdb_blob_ref *ref,
                                  uint8_t *page_buf)
{
    if (db == NULL)
        return CDB_E_INVALID_ARG;
    return cdb_blob_free_db(db, store_id, store_domain(db, store_id), ref, page_buf);
}

/* ------------------------------------------------------------ CRDT & P2P Replication */

cdb_status cdb_db_set_peer_id(cdb_db *db, uint32_t peer_id)
{
    if (db == NULL)
        return CDB_E_INVALID_ARG;
    db_lock(db);
    db->peer_id = peer_id;
    db->hlc.peer_id = peer_id;
    cdb_crdt_vector_set(&db->crdt_vector, peer_id, db->last_tx, db->hlc);
    db_unlock(db);
    return CDB_OK;
}

static cdb_status db_get_peer_id_in(const cdb_db *db, uint32_t *peer_id);

cdb_status cdb_db_get_peer_id(const cdb_db *db, uint32_t *peer_id)
{
    cdb_status r;
    cdb_db_lock((cdb_db *)db);
    r = db_get_peer_id_in(db, peer_id);
    cdb_db_unlock((cdb_db *)db);
    return r;
}

static cdb_status db_get_peer_id_in(const cdb_db *db, uint32_t *peer_id)
{
    if (db == NULL || peer_id == NULL)
        return CDB_E_INVALID_ARG;
    *peer_id = db->peer_id;
    return CDB_OK;
}

static cdb_status db_get_hlc_in(const cdb_db *db, cdb_hlc *hlc);

cdb_status cdb_db_get_hlc(const cdb_db *db, cdb_hlc *hlc)
{
    cdb_status r;
    cdb_db_lock((cdb_db *)db);
    r = db_get_hlc_in(db, hlc);
    cdb_db_unlock((cdb_db *)db);
    return r;
}

static cdb_status db_get_hlc_in(const cdb_db *db, cdb_hlc *hlc)
{
    if (db == NULL || hlc == NULL)
        return CDB_E_INVALID_ARG;
    *hlc = db->hlc;
    return CDB_OK;
}

static cdb_status db_get_crdt_vector_in(const cdb_db *db, cdb_crdt_vector *vector);

cdb_status cdb_db_get_crdt_vector(const cdb_db *db, cdb_crdt_vector *vector)
{
    cdb_status r;
    cdb_db_lock((cdb_db *)db);
    r = db_get_crdt_vector_in(db, vector);
    cdb_db_unlock((cdb_db *)db);
    return r;
}

static cdb_status db_get_crdt_vector_in(const cdb_db *db, cdb_crdt_vector *vector)
{
    if (db == NULL || vector == NULL)
        return CDB_E_INVALID_ARG;
    *vector = db->crdt_vector;
    return CDB_OK;
}

/* ---------------------------------------------- #38 convergence state helpers */

/* The merge class registered for a store, or CDB_CRDT_MERGE_LWW by default. */
static uint8_t crdt_class_of_store(const cdb_db *db, uint64_t store_id)
{
    uint32_t i;
    for (i = 0; i < db->n_crdt_classes; i++)
        if (db->crdt_classes[i].store_id == store_id)
            return db->crdt_classes[i].klass;
    return (uint8_t)CDB_CRDT_MERGE_LWW;
}

/* The committed convergence record for (store,entry), or NULL. */
static const cdb_crdt_rec *crdt_rec_find_committed(const cdb_db *db, uint64_t store_id,
                                                   uint64_t entry_id)
{
    uint32_t i;
    for (i = 0; i < db->n_crdt_recs; i++)
        if (db->crdt_recs[i].in_use && db->crdt_recs[i].store_id == store_id
            && db->crdt_recs[i].entry_id == entry_id)
            return &db->crdt_recs[i];
    return NULL;
}

/* Upserts a committed convergence record. Bounded: when the table is full a new
 * key overwrites the oldest slot (a stated residual — bounded session state). */
static void crdt_rec_commit_one(cdb_db *db, const cdb_crdt_rec *rec)
{
    uint32_t i;
    for (i = 0; i < db->n_crdt_recs; i++) {
        if (db->crdt_recs[i].in_use && db->crdt_recs[i].store_id == rec->store_id
            && db->crdt_recs[i].entry_id == rec->entry_id) {
            db->crdt_recs[i] = *rec;
            db->crdt_recs[i].in_use = 1u;
            return;
        }
    }
    if (db->n_crdt_recs < CDB_CRDT_REC_CAP) {
        db->crdt_recs[db->n_crdt_recs] = *rec;
        db->crdt_recs[db->n_crdt_recs].in_use = 1u;
        db->n_crdt_recs++;
        return;
    }
    db->crdt_recs[0] = *rec;
    db->crdt_recs[0].in_use = 1u;
}

/* The effective current convergence record for (store,entry): the record staged
 * by the import call in progress, else an open transaction's staged record, else
 * the committed one, else a zeroed record seeded for class. Returns 1 on a hit. */
static int crdt_rec_effective(const cdb_db *db, uint64_t store_id, uint64_t entry_id, uint8_t klass,
                              cdb_crdt_rec *out)
{
    uint32_t i;
    const cdb_crdt_rec *src = NULL;
    for (i = db->n_crdt_call_recs; i > 0; i--)
        if (db->crdt_call_recs[i - 1u].store_id == store_id
            && db->crdt_call_recs[i - 1u].entry_id == entry_id) {
            src = &db->crdt_call_recs[i - 1u];
            break;
        }
    if (src == NULL)
        for (i = db->n_crdt_rec_pend; i > 0; i--)
            if (db->crdt_rec_pend[i - 1u].store_id == store_id
                && db->crdt_rec_pend[i - 1u].entry_id == entry_id) {
                src = &db->crdt_rec_pend[i - 1u];
                break;
            }
    if (src == NULL)
        src = crdt_rec_find_committed(db, store_id, entry_id);
    if (src != NULL) {
        *out = *src;
        return 1;
    }
    memset(out, 0, sizeof *out);
    out->store_id = store_id;
    out->entry_id = entry_id;
    out->klass = klass;
    return 0;
}

/* Stages a convergence record for the import call in progress (crdt_call_recs).
 * Fails closed when the bounded per-call table is full. */
static cdb_status crdt_rec_stage_call(cdb_db *db, const cdb_crdt_rec *rec)
{
    uint32_t i;
    for (i = 0; i < db->n_crdt_call_recs; i++)
        if (db->crdt_call_recs[i].store_id == rec->store_id
            && db->crdt_call_recs[i].entry_id == rec->entry_id) {
            db->crdt_call_recs[i] = *rec;
            db->crdt_call_recs[i].in_use = 1u;
            return CDB_OK;
        }
    if (db->n_crdt_call_recs >= CDB_CRDT_REC_CAP)
        return CDB_E_OUT_OF_BUDGET;
    db->crdt_call_recs[db->n_crdt_call_recs] = *rec;
    db->crdt_call_recs[db->n_crdt_call_recs].in_use = 1u;
    db->n_crdt_call_recs++;
    return CDB_OK;
}

/* The PN-counter slot for a peer within a record, assigning a fresh slot on
 * first sight. Returns CDB_CRDT_MAX_PEERS when the record's slots are exhausted. */
static uint32_t crdt_pn_slot(cdb_crdt_rec *rec, uint32_t peer_id)
{
    uint32_t i;
    for (i = 0; i < rec->pn_count; i++)
        if (rec->pn_peer[i] == peer_id)
            return i;
    if (rec->pn_count >= CDB_CRDT_MAX_PEERS)
        return CDB_CRDT_MAX_PEERS;
    rec->pn_peer[rec->pn_count] = peer_id;
    return rec->pn_count++;
}

cdb_status cdb_db_crdt_set_store_merge(cdb_db *db, uint64_t store_id, uint8_t merge_class)
{
    uint32_t i;
    cdb_status s = CDB_OK;
    if (db == NULL || merge_class > CDB_CRDT_MERGE_TS)
        return CDB_E_INVALID_ARG;
    db_lock(db);
    for (i = 0; i < db->n_crdt_classes; i++)
        if (db->crdt_classes[i].store_id == store_id) {
            db->crdt_classes[i].klass = merge_class;
            db_unlock(db);
            return CDB_OK;
        }
    if (db->n_crdt_classes >= CDB_CRDT_CLASS_CAP) {
        s = CDB_E_OUT_OF_BUDGET;
    } else {
        db->crdt_classes[db->n_crdt_classes].store_id = store_id;
        db->crdt_classes[db->n_crdt_classes].klass = merge_class;
        db->n_crdt_classes++;
    }
    db_unlock(db);
    return s;
}

/* Stamps each data record of the just-committed local transaction (in the
 * journal between tx_start and record_at) with a distinct, sub-ticked HLC drawn
 * from the real db->hlc, recording the per-record convergence clock so export
 * carries the real clock and later imports compare against it. Replicated-in
 * records are skipped (they keep their origin clock). Both commit branches call
 * this so a multi-record transaction never collapses equal clocks (#38 F2). */
static cdb_status crdt_stamp_commit(cdb_db *db, uint64_t counter, uint64_t record_at)
{
    cdb_tx_drop drops[CDB_TX_MAX_DROPS];
    uint32_t ndrops = 0, ord = 0;
    uint64_t off = db->tx_start;
    cdb_status s;

    if (db->tx_ndrops > 0
        && (s = collect_drops(db, &db->journal, db->tx_id, db->tx_start, record_at, drops, &ndrops))
               != CDB_OK)
        return s;

    while (off < record_at) {
        cdb_record d;
        uint64_t dnext;
        if ((s = read_record(db, &db->journal, off, db->cfg.record_buf, db->cfg.record_buf_size, &d,
                             &dnext))
            != CDB_OK)
            return s;
        if (d.kind == CDB_RECORD_DATA && d.tx_id == db->tx_id) {
            if (!drops_has(drops, ndrops, ord++) && !(d.flags & CDB_RECORD_FLAG_REPLICATED)) {
                cdb_crdt_rec rec;
                int64_t now_ns = 0;
                int have_ns = 0;
                cdb_db_now(db, &now_ns, &have_ns);
                cdb_hlc_tick(&db->hlc, have_ns ? (uint64_t)now_ns : (db->hlc.physical + 1u));
                (void)crdt_rec_effective(db, d.store_id, d.entry_id,
                                         crdt_class_of_store(db, d.store_id), &rec);
                rec.klass = crdt_class_of_store(db, d.store_id);
                rec.hlc = db->hlc;
                crdt_rec_commit_one(db, &rec);
            }
        }
        off = dnext;
    }
    cdb_crdt_vector_set(&db->crdt_vector, db->peer_id, counter, db->hlc);
    return CDB_OK;
}

/* One exported delta: measured into *off when out is NULL, written at
 * out + *off otherwise. */
static void crdt_emit(const cdb_db *db, const cdb_record *r, uint8_t *out, size_t *off,
                      uint32_t *count)
{
    size_t dlen = r->payload_len > 0 ? (size_t)(r->payload_len - 1u) : 0u;
    if (out != NULL) {
        /* #38 FR1: carry the real per-record HLC and the merge nibble. The clock
         * is the one stamped at commit (crdt_stamp_commit); a record older than
         * the bounded table falls back to a distinct (counter, seq) clock. */
        uint8_t base = r->payload_len > 0 ? r->payload[0] : 0u;
        const cdb_crdt_rec *rec = crdt_rec_find_committed(db, r->store_id, r->entry_id);
        uint8_t klass = rec != NULL ? rec->klass : crdt_class_of_store(db, r->store_id);
        cdb_hlc h;
        if (rec != NULL) {
            h = rec->hlc;
        } else {
            h.physical = r->tx_id & TX_COUNTER_MASK;
            h.logical = (uint32_t)r->seq;
            h.peer_id = db->peer_id;
        }
        cdb_store_u64(out + *off, r->store_id, CDB_ORDER_BIG);
        cdb_store_u64(out + *off + 8, r->entry_id, CDB_ORDER_BIG);
        out[*off + 16] = CDB_CRDT_OP_PACK(base, klass);
        cdb_store_u64(out + *off + 17, h.physical, CDB_ORDER_BIG);
        cdb_store_u32(out + *off + 25, h.logical, CDB_ORDER_BIG);
        cdb_store_u32(out + *off + 29, h.peer_id, CDB_ORDER_BIG);
        cdb_store_u32(out + *off + 33, (uint32_t)dlen, CDB_ORDER_BIG);
        if (dlen > 0)
            memcpy(out + *off + 37, r->payload + 1, dlen);
    }
    *off += 37u + dlen;
    (*count)++;
}

/* Emits the data records of this journal's committed transactions with
 * counters in (since, last_tx], as the replay scan finds them (scan_next):
 * aborted transactions and records a rollback dropped are left out (spec
 * 14.4.9 rule 6), and so are records that were themselves replicated in. */
static cdb_status crdt_walk(cdb_db *db, uint64_t since, uint8_t *out, size_t *out_off,
                            uint32_t *count)
{
    uint64_t off = CDB_JOURNAL_HEADER_SIZE, start = 0, cur = 0;
    cdb_status s;
    while (off < db->journal.end) {
        cdb_record r;
        uint64_t next, counter;
        if ((s = read_record(db, &db->journal, off, db->cfg.record_buf, db->cfg.record_buf_size, &r,
                             &next))
            != CDB_OK) {
            if (s == CDB_E_SECURITY)
                return s;
            break;
        }
        counter = r.tx_id & TX_COUNTER_MASK;
        if ((r.kind == CDB_RECORD_DATA || r.kind == CDB_RECORD_WRITE_KEY) && r.tx_id != cur) {
            cur = r.tx_id;
            start = off;
        } else if (r.kind == CDB_RECORD_ABORT) {
            cur = 0;
        } else if (r.kind == CDB_RECORD_COMMIT && r.tx_id == cur && counter > since
                   && counter <= db->last_tx) {
            cdb_tx_drop drops[CDB_TX_MAX_DROPS];
            uint32_t ndrops = 0, ord = 0;
            uint64_t tx = cur, at = start;
            if ((r.flags & CDB_RECORD_FLAG_ROLLBACKS)
                && (s = collect_drops(db, &db->journal, tx, start, off, drops, &ndrops)) != CDB_OK)
                return s;
            while (at < off) {
                cdb_record d;
                uint64_t dnext;
                if ((s = read_record(db, &db->journal, at, db->cfg.record_buf,
                                     db->cfg.record_buf_size, &d, &dnext))
                    != CDB_OK)
                    return s;
                if (d.kind == CDB_RECORD_DATA && d.tx_id == tx && !drops_has(drops, ndrops, ord++)
                    && !(d.flags & CDB_RECORD_FLAG_REPLICATED))
                    crdt_emit(db, &d, out, out_off, count);
                at = dnext;
            }
            cur = 0;
        } else if (r.kind == CDB_RECORD_COMMIT) {
            cur = 0;
        }
        off = next;
    }
    return CDB_OK;
}

cdb_status cdb_db_crdt_export_slice(cdb_db *db, const cdb_crdt_vector *since_vector,
                                    uint8_t *out_buf, size_t cap, size_t *out_len)
{
    cdb_status s;
    uint64_t since_counter = 0;
    size_t needed = 12u, out_off = 12u;
    uint32_t count = 0;
    cdb_crdt_peer_entry pe;

    if (db == NULL || out_len == NULL)
        return CDB_E_INVALID_ARG;

    db_lock(db);
    if ((s = usable(db)) != CDB_OK) {
        db_unlock(db);
        return s;
    }

    if (since_vector != NULL && db->peer_id != 0) {
        if (cdb_crdt_vector_get(since_vector, db->peer_id, &pe) == CDB_OK)
            since_counter = pe.counter;
    }

    /* First pass: measure needed size and count of committed records since since_counter */
    if ((s = crdt_walk(db, since_counter, NULL, &needed, &count)) != CDB_OK) {
        db_unlock(db);
        return s;
    }

    *out_len = needed;
    if (out_buf == NULL || cap < needed) {
        db_unlock(db);
        return CDB_E_BUFFER_TOO_SMALL;
    }

    cdb_store_u32(out_buf, CDB_CRDT_WIRE_MAGIC, CDB_ORDER_BIG);
    cdb_store_u32(out_buf + 4, db->peer_id, CDB_ORDER_BIG);
    cdb_store_u32(out_buf + 8, count, CDB_ORDER_BIG);

    /* Second pass: write delta records */
    count = 0;
    s = crdt_walk(db, since_counter, out_buf, &out_off, &count);
    db_unlock(db);
    return s;
}

/* One import call (spec 19.4): atomic, and the version vector advances to
 * what it applied only when the transaction commits. Inside the caller's
 * transaction the call takes a savepoint, so a failure leaves nothing. */
typedef struct crdt_import {
    int own_tx;
    cdb_tx_mark mark;
    uint32_t ord0;                               /* data ordinal of the call's first record */
    cdb_crdt_peer_entry adv[CDB_CRDT_MAX_PEERS]; /* per origin, the latest change applied */
    uint32_t nadv;
    size_t applied;
} crdt_import;

static cdb_status crdt_import_begin(cdb_db *db, crdt_import *im)
{
    cdb_status s;
    memset(im, 0, sizeof *im);
    if (!db->in_tx) {
        if ((s = cdb_tx_begin(db, CDB_DURABILITY_NORMAL)) != CDB_OK)
            return s;
        im->own_tx = 1;
    } else if ((s = cdb_tx_savepoint(db, &im->mark)) != CDB_OK) {
        return s;
    }
    im->ord0 = db->tx_data;
    db->in_crdt_import = 1;
    db->n_crdt_call_recs = 0; /* #38: fresh convergence staging for this import call */
    return CDB_OK;
}

/* Whether a change from h's origin at h or before was applied already:
 * committed, earlier in this transaction, or earlier in this call. */
static int crdt_seen(const cdb_db *db, const crdt_import *im, cdb_hlc h)
{
    cdb_crdt_peer_entry pe;
    uint32_t i;
    if (cdb_crdt_vector_get(&db->crdt_vector, h.peer_id, &pe) == CDB_OK
        && cdb_hlc_compare(h, pe.hlc) <= 0)
        return 1;
    for (i = 0; i < db->n_crdt_pend; i++)
        if (db->crdt_pend[i].peer_id == h.peer_id && cdb_hlc_compare(h, db->crdt_pend[i].hlc) <= 0)
            return 1;
    for (i = 0; i < im->nadv; i++)
        if (im->adv[i].peer_id == h.peer_id && cdb_hlc_compare(h, im->adv[i].hlc) <= 0)
            return 1;
    return 0;
}

/* Resolves one validated delta against the current convergence state of its
 * (store,entry), deterministically and independent of import order (#38): the
 * outcome depends only on the delta's clock/class, never on arrival order. The
 * resulting page write (if any) and the updated convergence record are staged
 * for the import call. op carries the base operation (merge nibble stripped). */
static cdb_status crdt_resolve(cdb_db *db, crdt_import *im, const cdb_crdt_delta_rec *r,
                               uint8_t klass)
{
    cdb_crdt_rec cur;
    cdb_status s;

    (void)crdt_rec_effective(db, r->store_id, r->entry_id, klass, &cur);
    cur.klass = klass;

    switch (klass) {
    case CDB_CRDT_MERGE_COUNTER: {
        int64_t delta, net;
        uint8_t nv[8];
        uint32_t slot;
        /* A PN-counter delta is a signed 8-byte big-endian increment. Concurrent
         * increments from different peers NET via per-peer P/N sums (F1): never a
         * last-write-wins fall-through that would silently drop one. */
        if (r->len != 8u)
            return CDB_E_MALFORMED;
        delta = (int64_t)cdb_load_u64(r->data, CDB_ORDER_BIG);
        slot = crdt_pn_slot(&cur, r->hlc.peer_id);
        if (slot >= CDB_CRDT_MAX_PEERS)
            return CDB_E_OUT_OF_BUDGET;
        if (delta >= 0)
            cdb_pn_counter_inc(&cur.pn, slot, (uint64_t)delta);
        else
            cdb_pn_counter_dec(&cur.pn, slot, (uint64_t)(-(delta + 1)) + 1u);
        net = cdb_pn_counter_val(&cur.pn);
        cdb_store_u64(nv, (uint64_t)net, CDB_ORDER_BIG);
        if ((s = cdb_tx_put(db, r->store_id, r->entry_id, r->op, nv, sizeof nv)) != CDB_OK)
            return s;
        if (cdb_hlc_compare(r->hlc, cur.hlc) > 0)
            cur.hlc = r->hlc;
        im->applied++;
        break;
    }
    case CDB_CRDT_MERGE_AWORSET: {
        int is_add = (r->op == CDB_OP_INSERT || r->op == CDB_OP_REPLACE || r->op == CDB_OP_LINK);
        int add_seen, rem_seen, alive;
        if (is_add) {
            if (cdb_hlc_compare(r->hlc, cur.add_hlc) > 0)
                cur.add_hlc = r->hlc;
        } else if (cdb_hlc_compare(r->hlc, cur.rem_hlc) > 0) {
            cur.rem_hlc = r->hlc;
        }
        add_seen =
            cur.add_hlc.physical != 0 || cur.add_hlc.logical != 0 || cur.add_hlc.peer_id != 0;
        rem_seen =
            cur.rem_hlc.physical != 0 || cur.rem_hlc.logical != 0 || cur.rem_hlc.peer_id != 0;
        if (!add_seen)
            alive = 0;
        else if (!rem_seen)
            alive = 1;
        else {
            cdb_crdt_link_token a, b;
            memset(&a, 0, sizeof a);
            memset(&b, 0, sizeof b);
            a.hlc = cur.add_hlc;
            a.tombstoned = 0;
            b.hlc = cur.rem_hlc;
            b.tombstoned = 1;
            alive = cdb_crdt_link_resolve(a, b);
        }
        /* Add-wins: writing the add's data only on an add delta or when a remove
         * finally kills the link; a remove that loses to a newer add is a no-op
         * (the add's value already stands on the page). */
        if (is_add) {
            if (alive)
                s = cdb_tx_put(db, r->store_id, r->entry_id, CDB_OP_INSERT, r->data, r->len);
            else
                s = cdb_tx_put(db, r->store_id, r->entry_id, CDB_OP_DELETE, NULL, 0);
            if (s != CDB_OK)
                return s;
            im->applied++;
        } else if (!alive) {
            if ((s = cdb_tx_put(db, r->store_id, r->entry_id, CDB_OP_DELETE, NULL, 0)) != CDB_OK)
                return s;
            im->applied++;
        }
        if (cdb_hlc_compare(r->hlc, cur.hlc) > 0)
            cur.hlc = r->hlc;
        break;
    }
    case CDB_CRDT_MERGE_TS: {
        /* Commutative append: duplicate (origin, clock) points are already
         * screened by the causal dedup above, so each distinct point applies
         * once, order-independently. */
        if ((s = cdb_tx_put(db, r->store_id, r->entry_id, r->op, r->data, r->len)) != CDB_OK)
            return s;
        if (cdb_hlc_compare(r->hlc, cur.hlc) > 0)
            cur.hlc = r->hlc;
        im->applied++;
        break;
    }
    default: {
        /* LWW: the higher HLC wins, with a stable peer-id tiebreak baked into
         * cdb_hlc_compare. A losing write leaves the page untouched, so both
         * import orders converge to the same (highest-clock) value. A delta with
         * no origin (peer_id 0) carries no causality to converge on, so it keeps
         * the existing contract of always re-applying. */
        int wins = cdb_hlc_compare(r->hlc, cur.hlc) > 0;
        if (wins || r->hlc.peer_id == 0) {
            if ((s = cdb_tx_put(db, r->store_id, r->entry_id, r->op, r->data, r->len)) != CDB_OK)
                return s;
            if (wins)
                cur.hlc = r->hlc;
            im->applied++;
        }
        break;
    }
    }
    return crdt_rec_stage_call(db, &cur);
}

static cdb_status crdt_import_one(cdb_db *db, crdt_import *im, const cdb_crdt_delta_rec *wire)
{
    cdb_crdt_delta_rec r = *wire;
    uint8_t klass;
    int64_t now_ns = 0;
    int have_ns = 0;
    uint32_t i;
    cdb_status s;

    /* #38 FR8/AC12: an imported delta is untrusted — validate before use. */
    if ((s = cdb_crdt_delta_validate(&r)) != CDB_OK)
        return s;
    klass = CDB_CRDT_OP_MERGE(r.op);
    r.op = CDB_CRDT_OP_BASE(r.op); /* strip the merge nibble for the apply layer */
    if (klass == CDB_CRDT_MERGE_LWW)
        klass = crdt_class_of_store(db, r.store_id);

    if (r.hlc.peer_id == db->peer_id && db->peer_id != 0)
        return CDB_OK;
    if (r.hlc.peer_id != 0 && crdt_seen(db, im, r.hlc))
        return CDB_OK;
    if (r.hlc.peer_id != 0) {
        for (i = 0; i < im->nadv && im->adv[i].peer_id != r.hlc.peer_id; i++)
            ;
        if (i == im->nadv && im->nadv == CDB_CRDT_MAX_PEERS)
            return CDB_E_OUT_OF_BUDGET;
    }

    cdb_db_now(db, &now_ns, &have_ns);
    cdb_hlc_update(&db->hlc, r.hlc, have_ns ? (uint64_t)now_ns : (db->hlc.physical + 1u));
    if ((s = crdt_resolve(db, im, &r, klass)) != CDB_OK)
        return s;
    if (r.hlc.peer_id != 0) {
        if (i == im->nadv)
            im->nadv++;
        im->adv[i].peer_id = r.hlc.peer_id;
        im->adv[i].counter = r.hlc.physical;
        im->adv[i].hlc = r.hlc;
    }
    return CDB_OK;
}

/* Undoes the call: the transaction it opened, or back to its savepoint. */
static void crdt_import_fail(cdb_db *db, crdt_import *im)
{
    db->in_crdt_import = 0;
    db->n_crdt_call_recs = 0; /* #38: discard the failed call's staged records */
    if (im->own_tx)
        (void)cdb_tx_abort(db);
    else if (cdb_tx_rollback_to(db, &im->mark) != CDB_OK)
        db->failed = 1;
}

static cdb_status crdt_import_end(cdb_db *db, crdt_import *im, uint32_t remote_peer_id)
{
    cdb_status s;
    uint32_t i;
    if (db->n_crdt_pend + im->nadv > CDB_CRDT_PEND_CAP
        || db->n_crdt_rec_pend + db->n_crdt_call_recs > CDB_CRDT_REC_CAP) {
        crdt_import_fail(db, im);
        return CDB_E_OUT_OF_BUDGET;
    }
    for (i = 0; i < im->nadv; i++) {
        db->crdt_pend[db->n_crdt_pend] = im->adv[i];
        db->crdt_pend_ord[db->n_crdt_pend] = im->ord0;
        db->n_crdt_pend++;
    }
    /* #38: the call's convergence records move to the transaction's staged set,
     * tagged with the call's first ordinal so a savepoint rollback drops them. */
    for (i = 0; i < db->n_crdt_call_recs; i++) {
        db->crdt_rec_pend[db->n_crdt_rec_pend] = db->crdt_call_recs[i];
        db->crdt_rec_pend_ord[db->n_crdt_rec_pend] = im->ord0;
        db->n_crdt_rec_pend++;
    }
    db->n_crdt_call_recs = 0;
    if (im->own_tx) {
        s = im->applied > 0 ? cdb_tx_commit(db) : cdb_tx_abort(db);
        db->in_crdt_import = 0;
        if (s != CDB_OK)
            return s;
    } else {
        db->in_crdt_import = 0;
    }
    /* The sender becomes known, at the zero time: nothing of it is taken
     * as seen until a change of its own commits. */
    if (remote_peer_id != 0) {
        cdb_crdt_peer_entry rpe;
        if (cdb_crdt_vector_get(&db->crdt_vector, remote_peer_id, &rpe) != CDB_OK) {
            cdb_hlc zero;
            memset(&zero, 0, sizeof zero);
            zero.peer_id = remote_peer_id;
            cdb_crdt_vector_set(&db->crdt_vector, remote_peer_id, 0, zero);
        }
    }
    return CDB_OK;
}

cdb_status cdb_db_crdt_import_deltas(cdb_db *db, uint32_t remote_peer_id,
                                     const cdb_crdt_delta_rec *recs, size_t count,
                                     size_t *applied_count)
{
    crdt_import im;
    cdb_status s;
    size_t i;

    if (db == NULL || applied_count == NULL || (recs == NULL && count > 0))
        return CDB_E_INVALID_ARG;
    *applied_count = 0;
    if (count == 0)
        return CDB_OK;

    db_lock(db);
    if ((s = usable(db)) != CDB_OK || (s = crdt_import_begin(db, &im)) != CDB_OK) {
        db_unlock(db);
        return s;
    }
    for (i = 0; i < count; i++) {
        if ((s = crdt_import_one(db, &im, &recs[i])) != CDB_OK) {
            crdt_import_fail(db, &im);
            db_unlock(db);
            return s;
        }
    }
    if ((s = crdt_import_end(db, &im, remote_peer_id)) == CDB_OK)
        *applied_count = im.applied;
    db_unlock(db);
    return s;
}

cdb_status cdb_db_crdt_import_slice(cdb_db *db, const uint8_t *in_buf, size_t in_len,
                                    size_t *applied_count)
{
    uint32_t magic, remote_peer_id, nrecs, i;
    size_t off;
    crdt_import im;
    cdb_status s;

    if (db == NULL || in_buf == NULL || applied_count == NULL)
        return CDB_E_INVALID_ARG;
    if (in_len < 12u)
        return CDB_E_TRUNCATED;

    magic = cdb_load_u32(in_buf, CDB_ORDER_BIG);
    if (magic != CDB_CRDT_WIRE_MAGIC)
        return CDB_E_MALFORMED;

    remote_peer_id = cdb_load_u32(in_buf + 4, CDB_ORDER_BIG);
    nrecs = cdb_load_u32(in_buf + 8, CDB_ORDER_BIG);
    *applied_count = 0;

    if (nrecs == 0)
        return CDB_OK;

    db_lock(db);
    if ((s = usable(db)) != CDB_OK || (s = crdt_import_begin(db, &im)) != CDB_OK) {
        db_unlock(db);
        return s;
    }

    off = 12u;
    for (i = 0; i < nrecs; i++) {
        cdb_crdt_delta_rec r;
        uint32_t dlen;

        if (off + 37u > in_len) {
            s = CDB_E_TRUNCATED;
            goto fail;
        }
        dlen = cdb_load_u32(in_buf + off + 33, CDB_ORDER_BIG);
        if (off + 37u + dlen > in_len) {
            s = CDB_E_TRUNCATED;
            goto fail;
        }
        r.store_id = cdb_load_u64(in_buf + off, CDB_ORDER_BIG);
        r.entry_id = cdb_load_u64(in_buf + off + 8, CDB_ORDER_BIG);
        r.op = in_buf[off + 16];
        r.hlc.physical = cdb_load_u64(in_buf + off + 17, CDB_ORDER_BIG);
        r.hlc.logical = cdb_load_u32(in_buf + off + 25, CDB_ORDER_BIG);
        r.hlc.peer_id = cdb_load_u32(in_buf + off + 29, CDB_ORDER_BIG);
        r.data = in_buf + off + 37u;
        r.len = dlen;
        off += 37u + dlen;
        if ((s = crdt_import_one(db, &im, &r)) != CDB_OK)
            goto fail;
    }

    if ((s = crdt_import_end(db, &im, remote_peer_id)) == CDB_OK)
        *applied_count = im.applied;
    db_unlock(db);
    return s;

fail:
    crdt_import_fail(db, &im);
    db_unlock(db);
    return s;
}
