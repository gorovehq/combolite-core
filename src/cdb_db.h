/* Database: archive, working directory, transactions and recovery
 * (spec 1.3, 1.12, 3, 11.3, 14.1.8, 14.4). Single process for now.
 *
 * At rest a database is <base>.cdbarch. While open it also has the working
 * directory <base>.cdbwork/ holding the main journal main.0.cdb. A
 * transaction's changes are appended to the journal; once its commit record
 * is written they are applied to the pager through the apply hook. Applied
 * changes reach the archive at reconciliation, which commits the pager with
 * the journal's watermark and starts a fresh journal. On open, committed
 * transactions above the watermark are replayed (spec 3.3). */
#ifndef CDB_DB_H
#define CDB_DB_H

#include "combolite/cdb_env.h"
#include "combolite/cdb_crypto.h"
#include "combolite/cdb_blob.h"
#include "combolite/cdb_crdt.h"
#include "cdb_audit.h"
#include "cdb_catalog.h"
#include "cdb_coord.h"
#include "cdb_journal.h"
#include "cdb_pager.h"
#include "cdb_profile.h"
#include "cdb_slots.h"
#include "cdb_worker.h"
#include "cdb_trigger.h"

/* Staging hash table for transactions (spec 14.9, 14.4). */
#define CDB_STAGE_BUCKETS 512u
#define CDB_STAGE_IDX_BUCKETS 512u
#define CDB_STAGE_NIL 0xFFFFFFFFu
#define CDB_CRDT_PEND_CAP 64u /* (import call, origin) pairs one transaction may apply */

/* #38: per-record deterministic-convergence state, bounded (no heap in core)
 * and session-scoped — mirrors the existing in-memory db->hlc / db->crdt_vector
 * model. Durable per-record/per-peer persistence is a stated residual (spec 19);
 * the on-disk format is unchanged, so old images open unaffected. */
#define CDB_CRDT_REC_CAP 32u   /* distinct (store,entry) convergence records tracked */
#define CDB_CRDT_CLASS_CAP 16u /* per-store merge-class registrations */

/* The convergence state of one (store,entry): its winning clock (LWW and the
 * metadata clock for every class), the AWORSet add/remove observation clocks,
 * and the PN-counter per-peer P/N sums with the peer_id at each slot. */
typedef struct cdb_crdt_rec {
    uint64_t store_id;
    uint64_t entry_id;
    cdb_hlc hlc;
    cdb_hlc add_hlc;
    cdb_hlc rem_hlc;
    cdb_pn_counter pn;
    uint32_t pn_peer[CDB_CRDT_MAX_PEERS];
    uint32_t pn_count;
    uint8_t klass;
    uint8_t in_use;
} cdb_crdt_rec;

/* A per-store merge-class registration (cdb_db_crdt_set_store_merge). */
typedef struct cdb_crdt_store_class {
    uint64_t store_id;
    uint8_t klass;
} cdb_crdt_store_class;

#define CDB_DB_PATH_MAX 200 /* longest path, including the terminating zero */

/* #42 FR1 (spec 5.9.4/5.9.5): bounding a prepared-transaction collision wait.
 * A waiter that collides with a live holder's later prepare waits at most
 * (holder's published estimate + CDB_TX_WAIT_MARGIN_MS) ms, never more than
 * CDB_TX_WAIT_HARD_CAP_MS ms, then returns CDB_E_BUSY rather than stalling on
 * an alive-but-slow (or malicious) holder. The holder's estimate is untrusted
 * cross-process input, so the hard cap bounds the wait independent of it. */
#define CDB_TX_WAIT_MARGIN_MS 2000u    /* slack added to a holder's estimate */
#define CDB_TX_WAIT_HARD_CAP_MS 60000u /* absolute cap; bounds an absent/huge estimate */

/* The longest a prepared-tx collision waiter will wait for one live holder, in
 * nanoseconds, given the holder's published completion estimate in ms (as read
 * from its coordinator slot; CDB_COORD_ESTIMATE_UNKNOWN when it published
 * none). Pure and total: min(estimate + margin, hard cap), with UNKNOWN or an
 * over-cap estimate clamped to the hard cap, so the derived bound is always
 * finite and positive. Exposed for the bound-invariant test (#42 AC1/AC3). */
uint64_t cdb_tx_collision_wait_bound_ns(uint32_t estimate_ms);

/* Durability levels (spec 3.1). */
typedef enum cdb_durability {
    CDB_DURABILITY_DEFAULT = 0, /* use the database setting */
    CDB_DURABILITY_FULL,        /* acknowledged after the commit record's barrier */
    CDB_DURABILITY_NORMAL,      /* barriers every normal_sync_every commits */
    CDB_DURABILITY_OFF          /* barriers only at reconciliation */
} cdb_durability;

/* Open the database even if a companion is missing or set aside and data may
 * have been lost (spec 1.12.5). The operator accepts the loss. */
#define CDB_DB_ACCEPT_LOSS 0x1u

/* Merging, drop each transaction holding a journal record this process
 * cannot decrypt, and merge the rest of that journal, instead of leaving it
 * pending for a process with the key (spec 5.9.1). For a key gone for good;
 * nothing else is accepted as lost. */
#define CDB_DB_DROP_UNREADABLE 0x2u

/* One committed change, as handed to the apply hook. data points into the
 * database's record buffer and is valid only during the call. */
typedef struct cdb_delta {
    uint64_t store_id;
    uint64_t entry_id;
    uint8_t op;          /* CDB_OP_* */
    const uint8_t *data; /* the model-specific payload after the op byte */
    size_t len;
    uint64_t commit_number; /* of the transaction this change belongs to */
    /* #65: the original writer's principal, captured in the journal record at
     * write time. has_principal is the explicit tri-state: when true, principal
     * is the stored writer (a legitimately-attributed 0 is distinct from
     * absent); when false the record predates the field, so the apply falls
     * back to the active identity (documented legacy behavior). */
    uint64_t principal;
    int has_principal;
    /* S1 (enclave-key rotation persistence): the enclave key version in force when
     * this change was journaled, from the record (0 for a public, domain-0 store).
     * The apply hook stamps it into the page header (h.key_version) so a page keeps
     * the version that encrypted it and still decrypts after a later rotation. */
    uint32_t key_version;
} cdb_delta;

/* Full-text search (spec 8.10, 14.14; cdb_fts.h). */
#define CDB_FTS_MAX_PATHS 8u
#define CDB_FTS_MAX_DEPTH 8u

/* Which field of a document to index, given as the chain of field IDs from
 * the top-level object down through nested objects. */
typedef struct cdb_fts_path {
    uint64_t ids[CDB_FTS_MAX_DEPTH]; /* field IDs through nested objects */
    unsigned depth;
} cdb_fts_path;

typedef struct cdb_fts_config {
    cdb_fts_path paths[CDB_FTS_MAX_PATHS];
    unsigned npaths;
    int summary; /* index the summary too */
} cdb_fts_config;

/* A word in caller memory; tf counts its occurrences once grouped. */
typedef struct cdb_fts_token {
    const uint8_t *p;
    uint32_t len;
    uint32_t tf;
} cdb_fts_token;

/* Applies one committed change to the pages. It must be deterministic:
 * recovery replays the same changes in the same order. It must also not
 * fail for logical reasons (a missing entry, a schema mismatch): those must
 * be caught before the change is journaled. A failure here marks the
 * database failed until it is reopened. */
typedef cdb_status (*cdb_apply_fn)(void *ctx, cdb_pager *pager, const cdb_delta *d);

/* Everything the database needs from the caller. All buffers are owned by
 * the caller and must stay valid, and unused by anything else, until
 * cdb_db_close returns. The struct itself is copied at open. */
typedef struct cdb_db_config {
    cdb_pager_config pager;
    uint8_t *record_buf; /* largest record: 64 bytes + payload */
    size_t record_buf_size;
    cdb_apply_fn apply; /* NULL: the built-in document apply (spec 8) */
    void *apply_ctx;
    cdb_durability durability;   /* default level; DEFAULT means NORMAL (spec 3.1) */
    unsigned normal_sync_every;  /* 0 means 32 */
    unsigned flags;              /* CDB_DB_ACCEPT_LOSS */
    cdb_index_work catalog_work; /* the catalog, and the reconciliation marks (spec 14.4.8) */
    uint8_t *catalog_page;       /* page_size bytes, with catalog_work */
    uint8_t *doc_buffers;        /* documents: cdb_doc_buffers_size() bytes (cdb_doc.h) */
    size_t doc_max;              /* documents: largest body in bytes, kept in overflow pages
                                    past the revision page; 0 means a body fits one page */
    unsigned checkpoint_every;   /* documents: full revision every N; 0 means 16 */
    uint8_t *doc_stage;          /* documents: per-transaction staging (cdb_doc.h) */
    size_t doc_stage_size;
    uint8_t *idx_stage; /* index & link staging: table unique checks & links */
    size_t idx_stage_size;
    uint8_t *fts_buffers; /* full-text: cdb_fts_buffers_size() bytes (cdb_fts.h) */
    uint8_t *vec_buffers; /* vectors: 3 * page_size bytes (cdb_vec.h) */
    uint8_t *vec_work;    /* vectors with a neighbour graph: working memory (cdb_vec.h) */
    size_t vec_work_size;
    unsigned vec_refresh_budget; /* graph entries refreshed per reconciliation; 0 means 256 */
    unsigned vec_ef;             /* approximate search: candidates kept; 0 means 64 */
    uint64_t vec_exact_below;    /* automatic path: exact below this many vectors; 0 means 10000 */
    unsigned vec_mode;           /* operator's search path: CDB_VEC_AUTO, _EXACT or _APPROX */
    cdb_fts_token *fts_tokens;   /* full-text: words of two document versions */
    size_t fts_tokens_cap;       /* at least cdb_fts_tokens_needed() */
    uint8_t *ts_buffers;         /* time series: 3 * page_size bytes (cdb_ts.h) */
    uint8_t *ts_work; /* time series: cdb_ts_work_size() bytes, for late points and reads */
    size_t ts_work_size;
    /* Time series: called when a point replaces one with the same timestamp
     * (spec 10.6), at apply, so again on recovery. Optional. */
    void (*ts_collision)(void *ctx, uint64_t store, uint64_t series, int64_t ts);
    void *ts_collision_ctx;
    uint8_t *table_buffers; /* tables: cdb_table_buffers_size() bytes (cdb_table.h) */
    uint8_t *col_work;      /* column-oriented tables: cdb_rg_work_size() bytes for the
                               largest group size and cap in use (cdb_rowgroup.h) */
    size_t col_work_size;
    /* Open stores (cdb_slots.h): the most document pools, vector
     * collections and time-series stores, each, open at once; 0: no cap.
     * Slots grow with use, in chunks of 4, from slot_mem first and then
     * the environment's allocator; past the cap the store used longest ago
     * is closed. A slot of each kind together is about 1.9 KB on a 64-bit
     * host (cdb_db_slot_mem_size). Recommended caps (estimates until the
     * host benchmarking tool in the backlog measures them):
     *   micro-controller    4, all in slot_mem (no allocator)
     *   single-board (SBC)  8
     *   budget PC           16
     *   workstation         0 (no cap), or 32 to bound memory
     *   server              0 (no cap) */
    unsigned max_open;
    cdb_slot_align *slot_mem; /* optional caller memory for slots */
    size_t slot_mem_size;     /* in bytes */
    cdb_coord_config coord;   /* coordinators (spec 5.9): zeros take the defaults */
    unsigned worker_threads;  /* background worker pool threads; 0 means synchronous/disabled */
    /* Security & Encryption (spec 12). */
    const char *master_key_uri;
    int is_production;
    uint8_t aead_alg;
    cdb_key_provider_fn key_provider;
    void *key_provider_ctx;
    uint32_t rotation_interval_days;
    cdb_rotation_policy rotation_policy;
    cdb_signing_policy signing_policy;
    const cdb_identity *identity;
    /* Host profile: most memory one query may grow to through the
     * environment's allocator; 0 means CDB_QUERY_MEM_DEFAULT (spec 17.4).
     * The mcu profile never grows. Last, so bindings that mirror the
     * fields before it keep their offsets. */
    size_t query_mem;
    /* Host profile: most memory a neighbour-graph refresh may grow to past
     * vec_work; 0 means CDB_VEC_MEM_DEFAULT (spec 17.4). At the limit a
     * refresh is slower, never an error (spec 17.3). */
    size_t vec_mem;
    /* Host profile: most device memory the accelerator's mirrors may use
     * together, counted as their vectors' bytes; 0 leaves it to the
     * accelerator (spec 18.8). */
    uint64_t accel_mem;
    /* Host profile: the least vector bytes a request must read for the
     * accelerator to take it (queries x the collection's vectors' bytes);
     * smaller requests, and collections never searched with that much,
     * stay on the CPU, which answers them sooner than a device call.
     * 0 means CDB_ACCEL_MIN_BYTES_DEFAULT; 1 sends everything (spec 18.4). */
    uint64_t accel_min_bytes;
    /* Documents (#56 FR2, spec 15.3): when non-zero, compress doc bodies with
     * cdb_codec (LZMA2) on write, keeping the compressed form only when it
     * saves at least 1/8 and falling back to stored-raw otherwise; reads
     * transparently decompress. 0 (the default) stores bodies uncompressed, so
     * existing callers are unaffected. Appended last to preserve the offsets of
     * every field before it for bindings that mirror them. */
    uint32_t doc_compress;
    /* Coordinator per-slot work memory (ADR-0013 C2, spec 5.9, 17.4). When
     * coord_work is non-NULL and at least cdb_coord_work_size(nslots) bytes for
     * the slot count sized at open, it is used as-is for the coordinator's
     * dynamic slot state and the core never frees it. Otherwise (NULL, too
     * small, or unset -- the common case) the open uses the db's own embedded
     * default buffer when it fits, else, on the host profile, env-allocs the
     * block (freed at close); the mcu/no-alloc profile with no big-enough buffer
     * fails CDB_E_OUT_OF_BUDGET. Appended last, after doc_compress, so every
     * prior field keeps its offset for bindings that mirror them. */
    void *coord_work;
    size_t coord_work_size;
} cdb_db_config;

/* Mirrors of vector collections on the environment's accelerator (spec
 * 18.6-18.8), kept apart from the open-store slots so that closing a
 * collection's slot does not drop its mirror. */
#define CDB_ACCEL_MIRRORS 16u /* collections mirrored at once */
#define CDB_ACCEL_QUEUE 4096u /* changes held for a mirror between uses */

/* WANTED: to be filled (on the worker pool where there are threads, else at
 * reconciliation or tick); FILLING: being filled, a chunk at a time;
 * DECLINED: the accelerator would not mirror it, the CPU serves it. */
enum {
    CDB_ACCEL_FREE = 0,
    CDB_ACCEL_WANTED,
    CDB_ACCEL_READY,
    CDB_ACCEL_FILLING,
    CDB_ACCEL_DECLINED
};

/* One salt-table entry (spec 14.2.8), as held in memory. */
typedef struct cdb_salt_entry {
    uint16_t index;
    uint8_t salt[16];
    uint64_t last_commit;  /* the last archive commit with a page under it */
    uint64_t prune_before; /* nonzero: unused in a scrub pass that started at this commit */
    int seen;              /* a page under it was found in the scrub pass under way */
} cdb_salt_entry;

/* A fill queued on the worker pool, for entry `index` as it was at `token`. */
typedef struct cdb_accel_task {
    struct cdb_db *db;
    unsigned index;
    uint64_t token;
} cdb_accel_task;

typedef struct cdb_accel_entry {
    uint64_t store;
    int state;           /* CDB_ACCEL_* */
    uint64_t token;      /* changes whenever the entry is dropped, so a queued fill can tell */
    int task_queued;     /* a fill task for it is on the worker pool */
    uint64_t fill_from;  /* FILLING: the next entry ID to read */
    cdb_accel_mirror *m; /* READY only */
    uint64_t
        seen; /* reflects the archive at this committed sequence, plus what was applied since */
    uint64_t vectors; /* in the mirror */
    uint64_t bytes;   /* its vectors' bytes, counted against accel_mem */
    uint64_t last_use;
    size_t vec_bytes;
    uint64_t *queue; /* changed entries not sent yet; top bit set: deleted */
    size_t queued;
} cdb_accel_entry;

/* What the accelerator path did, for tests and diagnostics. */
typedef struct cdb_accel_stats {
    uint64_t fills;     /* mirrors filled from the vector blocks */
    uint64_t certified; /* searches answered from a certified shortlist */
    uint64_t widened;   /* shortlists asked for again, twice as long */
    uint64_t cpu; /* searches that went to the CPU path: no mirror yet, declined, or too wide */
    uint64_t catchups; /* mirrors caught up from a change log at a rebase */
    uint64_t stale;    /* mirrors dropped to be filled again */
    uint64_t evicted;  /* mirrors dropped to make room */
    uint64_t small;    /* requests below accel_min_bytes, left to the CPU */
} cdb_accel_stats;

/* An open document pool (cdb_doc.h). */
struct cdb_doc_pool {
    cdb_slot slot; /* first: in_use, store_id, use (cdb_slots.h) */
    int dirty;
    cdb_index head;
    cdb_index revs;
    int have_indexes;
    uint64_t next_entry;
    uint32_t page_log2;      /* the store's page-size class (ADR-0008 C3); default = file default */
    uint32_t schema_version; /* current; 0 = no schema */
    int fts_on;              /* the pool has a full-text index */
    cdb_fts_config fts;
    cdb_index fts_terms;    /* term -> document frequency */
    cdb_index fts_postings; /* (term, entry) -> term frequency */
    cdb_index fts_lengths;  /* entry -> words indexed; 0 -> pool totals */
    int is_table;  /* a relational table (cdb_table.h): only the table layer may write it */
    uint32_t keep; /* tables without history: revisions kept per row (spec 9.11); 0 = all */
    uint64_t domain_id; /* CR5: the store's enclave domain (0 = public); cached from the catalog
                           record at open so the write path need not re-resolve it per revision */
};

/* An open vector collection (cdb_vec.h). */
struct cdb_vec_coll {
    cdb_slot slot;      /* first: in_use, store_id, use (cdb_slots.h) */
    uint64_t domain_id; /* CR5d (spec 12.8): enclave domain for at-rest encryption, 0 = public */
    int dirty;          /* next_entry changed since the catalog has it */
    uint8_t elem;    /* cdb_vector_elem */
    uint8_t measure; /* base measure, CDB_VEC_* */
    uint8_t norms;   /* blocks cache each vector's norm */
    uint32_t dims;
    size_t vec_bytes;  /* bytes per vector */
    uint32_t slots;    /* vectors per block */
    cdb_index entries; /* entry -> block, slot, source */
    cdb_index blocks;  /* block -> slots in use, slots */
    cdb_index sources; /* (source store, source entry, entry) -> nothing */
    uint64_t next_entry;
    uint64_t touched_tx; /* the open transaction changed this collection */
    uint64_t free_from;  /* blocks below this ID have no free slot: a hint, kept in memory */
    int graph_on;        /* it has a neighbour graph (spec 6.4, 7.4) */
    uint32_t k;          /* neighbours per entry */
    cdb_index graph;     /* entry -> neighbour record; 0 -> live count */
    cdb_index reverse;   /* (neighbour, entry): entry lists neighbour; (0, entry): an entry point */
    cdb_index pending;   /* entries whose list needs work */
    int changes_on;      /* it keeps a change log (spec 14.12.5, 18.12) */
    cdb_index changes;   /* (sequence, entry) -> kind; (0, 0) trimmed-through; (0, n) cursor n */
};

/* An open time-series store (cdb_ts.h). */
struct cdb_ts_store {
    cdb_slot slot;       /* first: in_use, store_id, use (cdb_slots.h) */
    uint64_t domain_id;  /* CR5e (spec 12.8): enclave domain for at-rest encryption, 0 = public */
    int dirty;           /* next_entry changed since the catalog has it */
    int held_any;        /* late points may be held, to fold in at reconciliation */
    uint64_t next_entry; /* the next series ID */
    uint8_t late_mode;   /* CDB_TS_LATE_* */
    int64_t lateness;    /* ns, for CDB_TS_LATE_WITHIN */
    cdb_index keys;      /* series key -> series ID */
    cdb_index series;    /* series ID -> series record */
    cdb_index blocks;    /* (series, first timestamp) -> block page, count, last timestamp */
    cdb_index held;      /* (series, timestamp) -> a late point held until reconciliation */
    uint64_t touched_tx; /* the open transaction changed this store */
};

/* An open table (cdb_table.h): its current columns and its indexes. The row
 * data is the document pool's; this is the table layer's own state, parsed
 * from the schema and settings. */
#define CDB_TABLE_MAX_COLUMNS 64u
#define CDB_TABLE_MAX_INDEXES 8u
#define CDB_TABLE_MAX_KEY_COLUMNS 8u
#define CDB_TABLE_DEFAULTS_MAX 1024u /* all encoded default values together */

struct cdb_table_store {
    cdb_slot slot;       /* first: in_use, store_id, use (cdb_slots.h) */
    uint32_t version;    /* schema version the columns come from; 0: no columns yet */
    uint32_t keep;       /* revisions kept per row; 0 = all */
    uint32_t next_index; /* the number the next created index gets */
    uint8_t layout;      /* 0 row-oriented, 1 column-oriented */
    uint32_t group_rows; /* column-oriented: most rows per group */
    uint32_t chunk_cap;  /* column-oriented: most value bytes per column per group */
    cdb_index groups;    /* column-oriented: row groups by last entry ID */
    cdb_index pending;   /* column-oriented: changes not yet in a group */
    unsigned ncols;
    struct cdb_table_col {
        uint64_t id;      /* field ID */
        uint32_t added;   /* schema version that added it */
        uint16_t def_off; /* default value in defaults[], if def_len */
        uint16_t def_len;
        uint8_t type; /* cdb_value_type */
        uint8_t not_null;
    } cols[CDB_TABLE_MAX_COLUMNS]; /* in field-ID order */
    uint8_t defaults[CDB_TABLE_DEFAULTS_MAX];
    unsigned npk;
    uint64_t pk[CDB_TABLE_MAX_KEY_COLUMNS];
    unsigned nidx;
    struct cdb_table_idx {
        uint32_t number; /* stable index number (0: the primary key) */
        uint8_t unique;
        unsigned n;
        uint64_t fields[CDB_TABLE_MAX_KEY_COLUMNS];
        cdb_index ix;
    } idx[CDB_TABLE_MAX_INDEXES];
    size_t before_len; /* the row before an apply (cdb_table_apply_before) */
    uint32_t before_schema;
    int before_live;
    uint64_t domain_id; /* M27 CR5b: enclave domain (0 = public); binds the table's
                         * own indexes so their pages encrypt at rest. */
};

/* Caller memory for n open stores of each kind, without an allocator. */
size_t cdb_db_slot_mem_size(unsigned n);
/* The sizes of cdb_db and cdb_db_config, for bindings that mirror them to
 * check their copies against this build */
size_t cdb_db_struct_size(void);
size_t cdb_db_config_size(void);

/* A range of the open transaction's dropped data records (spec 14.4.9): the
 * ordinals [from, to) and the journal offsets [from_off, to_off) they lie in. */
typedef struct cdb_tx_drop {
    uint32_t from, to;
    uint64_t from_off, to_off;
} cdb_tx_drop;

/* A point in the open transaction to roll back to (spec 11.12.3). */
typedef struct cdb_tx_mark {
    uint64_t tx_id;
    uint64_t off;    /* the journal's end */
    uint32_t data;   /* data records journaled so far: the next ordinal */
    uint32_t deltas; /* of which not dropped */
    size_t stage_used;
    int stage_overflow;
    uint32_t stage_removals;
    size_t stage_idx_used;
    int stage_idx_overflow;
    /* Audit #67: the open transaction's count of non-journaled straight-through
     * state changes (time-series retention, enclave/key/RBAC/trigger) applied
     * strictly before this mark was taken. A rollback to this mark is admitted
     * only when the live tx_nonjournaled_count still equals this snapshot; a
     * crossing (a non-journaled change after the mark) that a rollback cannot
     * faithfully undo makes cdb_tx_rollback_to refuse (CDB_E_STATE) rather than
     * silently leave the change applied. */
    uint32_t nonjournaled_count;
} cdb_tx_mark;

/* Maximum store mutations in one transaction that can hold a pending post-commit
 * trigger (#35). Captures only matching-store mutations; overflow fails closed. */
#define CDB_DB_MAX_PENDING_TRIGGERS 256u

/* Bytes of coordinator per-slot work memory embedded in cdb_db (ADR-0013 C2).
 * At least cdb_coord_work_size(64) -- the host profile default slot count -- so
 * the common case needs no heap; a larger sized slot count env-allocs instead.
 * cdb_db_open asserts this covers the default at open; raise it if the per-slot
 * record grows. */
#define CDB_DB_COORD_WORK_EMBED 16384u

/* An open database. All fields are internal to the engine. */
typedef struct cdb_db {
    cdb_env env;
    cdb_db_config cfg;
    char parent[CDB_DB_PATH_MAX];       /* directory holding the archive */
    char archive[CDB_DB_PATH_MAX];      /* <base>.cdbarch */
    char workdir[CDB_DB_PATH_MAX];      /* <base>.cdbwork */
    char journal_path[CDB_DB_PATH_MAX]; /* <base>.cdbwork/main.0.cdb */
    char journal_tmp[CDB_DB_PATH_MAX];  /* the same with .new, used while rotating */
    char coorddir[CDB_DB_PATH_MAX];     /* <base>.cdbwork/coord */
    cdb_coord coord;                    /* this process's coordinator (spec 5) */
    /* Default per-slot coordinator work memory (ADR-0013 C2): caller memory
     * embedded in the db, used when the config gives no buffer and the sized
     * slot count fits (the common case: up to the profile default), so the
     * coordinator needs no heap. A larger slot count env-allocs instead. Sized
     * for CDB_COORD_SLOTS_MAX's host default (64) with margin. */
    uint8_t coord_work_buf[CDB_DB_COORD_WORK_EMBED];
    cdb_storage archive_st;
    cdb_storage journal_st;
    cdb_pager pager;
    cdb_journal journal;
    /* Sharing the archive with other processes (spec 5.9). */
    char overlay_path[CDB_DB_PATH_MAX]; /* <base>.cdbwork/pages.<slot>.cdb (spec 5.9.1) */
    cdb_storage overlay_st;
    int have_overlay;  /* overlay_st is open */
    cdb_storage rj_st; /* reads journals while recovering or merging */
    cdb_journal rj;
    int fresh;           /* the pager holds the archive's last commit plus only this
                            process's own transactions, so it may be committed as is */
    uint64_t pins_seq;   /* committed sequence at which the others' pins were last read */
    uint64_t applied;    /* highest commit number applied to the pager */
    uint64_t next_tx;    /* counter part of the next transaction ID */
    uint64_t last_tx;    /* counter of this slot's last committed transaction */
    uint64_t my_mark;    /* this slot's mark in the committed archive (spec 5.9.2) */
    uint64_t last_stamp; /* stamp of this journal's last commit */
    int in_tx;           /* a transaction is open */
    uint64_t tx_id;
    uint64_t tx_start; /* journal offset of the open transaction's first record */
    uint32_t
        tx_deltas;    /* data records the open transaction has written, not counting dropped ones */
    uint32_t tx_data; /* data records journaled, dropped ones included: the next ordinal (14.4.9) */
    uint32_t tx_ndrops; /* ranges in tx_drops, in ordinal order */
    /* Audit #67: count of non-journaled straight-through state changes the open
     * transaction has applied (time-series retention, enclave create/open,
     * master/enclave key rotation, RBAC register-principal/grant-role, trigger
     * register/unregister). Reset to 0 at tx begin/commit/abort (bound 1:1 to
     * in_tx); incremented by 1 only on a successful, in-tx, state-mutating op;
     * monotonic within a tx (never decremented). A savepoint captures it
     * (cdb_tx_mark.nonjournaled_count); cdb_tx_rollback_to refuses a rollback to
     * a mark it no longer equals (a non-journaled change crossed the mark). All
     * reads/writes occur under db_lock, single-writer. */
    uint32_t tx_nonjournaled_count;
    int tx_has_revision; /* F2 (#54): the open tx mutated a document/table store, so its
                          * commit emits one CDB_AUDIT_REVISION governance event */
    cdb_tx_drop tx_drops[CDB_TX_MAX_DROPS];
    cdb_durability tx_durability;
    unsigned unsynced; /* commits since the journal was last synced */
    int failed;        /* an apply failed: the database must be reopened */
    cdb_catalog catalog;
    int has_catalog; /* catalog_page was configured */
    /* Open stores, one set per model (cdb_slots.h): struct cdb_doc_pool,
     * struct cdb_vec_coll and struct cdb_ts_store. */
    cdb_slots pool_slots;
    cdb_slots vec_slots;
    cdb_slots ts_slots;
    cdb_slots table_slots; /* struct cdb_table_store */
    size_t slot_mem_used;  /* bytes of cfg.slot_mem carved into chunks */
    /* The one link store (cdb_link.h), looked up on first use. */
    struct cdb_link_store {
        int looked;        /* the catalog was asked for it */
        uint64_t store_id; /* 0: there is none yet */
        int open;          /* its indexes are open */
        cdb_index fwd;     /* (source, type, target) -> weight, time, flags */
        cdb_index rev;     /* (target, type, source) -> nothing */
    } links;
    /* The schema held in the schema buffer (cdb_doc.h). */
    uint64_t schema_store;
    uint32_t schema_version;
    size_t schema_len;
    int schema_trivial; /* it accepts every document */
    size_t stage_used;  /* bytes of doc_stage in use by the open transaction */
    int stage_overflow; /* a change could not be staged: consult the journal */
    uint32_t
        stage_removals; /* staged records replaced in place, for rollbacks (cdb_tx_rollback_to) */
    uint32_t stage_buckets[CDB_STAGE_BUCKETS]; /* head offset in doc_stage or CDB_STAGE_NIL */
    uint8_t *idx_stage;
    size_t idx_stage_size;
    size_t stage_idx_used;
    int stage_idx_overflow;
    uint32_t stage_idx_buckets[CDB_STAGE_IDX_BUCKETS];
    int set_aside;     /* recovery set a companion aside (spec 1.12.2) */
    int via_table;     /* the table layer is calling the document engine (cdb_table.h) */
    unsigned op_depth; /* operation scopes open (cdb_db_op_begin) */
    uint64_t op_id;    /* the outermost one's ID */
    uint64_t op_seq;   /* the last ID given out */
    /* Claimed entry-ID blocks still being handed out in memory (spec 5.9.3). */
    struct {
        uint64_t store;
        uint64_t next;
        uint64_t end;
    } id_ranges[CDB_COORD_MAX_BLOCKS];
    unsigned nid_ranges;
    /* The coordinator's responder thread (spec 5.8). */
    cdb_mutex *mutex;       /* the database's re-entrant lock (cdb_db_lock) */
    cdb_mutex *coord_mutex; /* the coordinator's own (coord.mx), never the database's */
    cdb_cond *hb_cond;      /* wakes the responder on shutdown; waited on with coord_mutex */
    cdb_thread *hb_thread;  /* the responder itself */
    int hb_stop;            /* set under coord_mutex to tell the responder to exit */
    int hb_running;         /* 1 if hb_thread is running and must be joined */
    int closing;            /* cdb_db_close has begun: the responder hands nothing over */
    /* Background worker threads (spec 5.9.6, M20). */
    cdb_worker_pool workers;
    /* Graph refreshes whose list of entries to check overflowed, so every
     * entry was checked (spec 14.12.4): a diagnostic for tests. */
    uint64_t vec_full_checks;
    /* The accelerator's mirrors (spec 18). */
    cdb_accel_entry accel[CDB_ACCEL_MIRRORS];
    cdb_accel_task accel_tasks[CDB_ACCEL_MIRRORS];
    uint64_t accel_bytes; /* the mirrors' bytes together */
    uint64_t accel_clock; /* counts mirror uses, for least recently used */
    cdb_accel_stats accel_stats;
    /* Security, encryption & RBAC (spec 12). */
    uint8_t master_key[32];
    uint8_t integrity_key[32];
    int has_master_key;
    int has_integrity_key;
    /* G4 (ADR-0022): the key-encryption key (KEK) envelope. Enclave keys are
     * wrapped under this random per-database KEK (persisted in each directory
     * record); the KEK itself is wrapped under the master key and persisted once
     * (catalog singleton 0B). Master-key rotation re-wraps only that one blob, so
     * it stays O(1) and never touches enclave records (spec 12.4). Loaded into
     * memory at first enclave use (unwrapped under the master key). */
    uint8_t kek[32];
    int has_kek;
    uint8_t aead_alg;
    int is_production;
    cdb_key_provider_fn key_provider;
    void *key_provider_ctx;
    uint32_t rotation_interval_days;
    cdb_rotation_policy rotation_policy;
    cdb_signing_policy signing_policy;
    int rotation_expired;
    cdb_identity active_identity;
    int has_identity;
    /* Session salts (spec 12.1, 14.2.8): this session's, drawn at open when
     * there is a master key, and the archive's salt table, in index order. */
    uint8_t session_salt[16];
    int has_salt;
    cdb_salt_entry salts[CDB_SALT_TABLE_MAX];
    unsigned salt_count;
    /* The scrub (cdb_db_scrub): the next lid to look at, 0 between passes,
     * the committed sequence when the pass started, and whether the pass
     * met a page version that hid the committed one. */
    uint64_t scrub_lid;
    uint64_t scrub_start;
    int scrub_hidden;
    struct {
        uint64_t enclave_id;
        uint32_t key_version;       /* the current version; new writes use it */
        uint8_t enclave_key[32];    /* the current version's raw key */
        uint8_t page_key[32];       /* current version, under this session's salt */
        uint8_t hash_key[32];
        uint8_t index_key[32];
        uint8_t seal_key[32]; /* HKDF "cdb seal" from enclave_key (audit #72) */
        uint8_t repl_key[32]; /* HKDF "cdb repl" from enclave_key; consumer = next slice */
        /* S1 (enclave-key rotation persistence): every in-use version's RAW key, so
         * a page written under an older version still decrypts after a rotation --
         * the page key is derived from the matching version's raw key + the page's
         * salt (spec 12.4). Includes the current version. Keyed content hashes /
         * index tags under old versions are deferred to the compaction slice (S3);
         * this holds the page-decryption keys only. */
        struct {
            uint32_t version;
            uint8_t enclave_key[32];
        } kver[CDB_ENCLAVE_KEY_VERSIONS_MAX];
        unsigned kver_count;
        /* G2 (14.3.4): the enclave's rotation policy, cached from the directory
         * record at open/create so the write-time overdue check needs no catalog
         * I/O. All 0 for a raw attached domain (no record, never overdue). */
        uint64_t rotate_last;
        uint64_t rotate_interval;
        uint32_t rotate_overdue;
        int in_use;
        /* M27 CR5 option B (topology-hiding): this enclave's own private link
         * store. Edges whose BOTH endpoints resolve to this enclave are kept here
         * in two domain-stamped indexes, so edge existence, type and graph shape
         * are encrypted at rest -- unlike the public $links, which holds only
         * cross-domain edges with opaque (pseudonymous) enclave ends (ADR-0032).
         * link_store_id is cached from the directory record (field 24; 0 = none
         * created yet); priv_links holds the open indexes, opened lazily on the
         * first intra-enclave edge and zeroed whenever this slot is (re)activated. */
        uint64_t link_store_id;
        struct cdb_link_store priv_links;
    } enclaves[16];
    struct {
        uint64_t principal_id;
        uint32_t tenant_id;
        uint8_t pubkey[33];
        uint64_t scope;
        uint8_t perms;
        int in_use;
    } rbac_grants[32];
    unsigned num_grants;
    /* System audit series (spec 10.7, 12.7). */
    uint8_t last_audit_hash[32];
    uint64_t audit_seq;
    int audit_initialized;
    uint64_t audit_store_id;
    /* CRDT & P2P Replication (backlog L19-42). */
    uint32_t peer_id;
    cdb_hlc hlc;
    cdb_crdt_vector crdt_vector;
    int in_crdt_import;
    /* Replicated changes the open transaction applied: per import call and
     * origin, the latest one, and the data ordinal of the call's first
     * record. The vector advances to them only at commit (spec 19.4); a
     * rollback to a savepoint drops those at or past its mark. */
    cdb_crdt_peer_entry crdt_pend[CDB_CRDT_PEND_CAP];
    uint32_t crdt_pend_ord[CDB_CRDT_PEND_CAP];
    uint32_t n_crdt_pend;
    /* #38 deterministic convergence state. crdt_recs is the committed table;
     * crdt_rec_pend holds an open transaction's staged records (flushed to
     * crdt_recs at commit, trimmed on a savepoint rollback, like crdt_pend);
     * crdt_call_recs holds the records of the import call in progress (discarded
     * on import failure). crdt_classes maps a store to its merge class. */
    cdb_crdt_rec crdt_recs[CDB_CRDT_REC_CAP];
    uint32_t n_crdt_recs;
    cdb_crdt_rec crdt_rec_pend[CDB_CRDT_REC_CAP];
    uint32_t crdt_rec_pend_ord[CDB_CRDT_REC_CAP];
    uint32_t n_crdt_rec_pend;
    cdb_crdt_rec crdt_call_recs[CDB_CRDT_REC_CAP];
    uint32_t n_crdt_call_recs;
    cdb_crdt_store_class crdt_classes[CDB_CRDT_CLASS_CAP];
    uint32_t n_crdt_classes;
    /* Event triggers (spec 11.6). */
    cdb_trigger_registry triggers;
    /* Post-commit trigger firing (#35, spec 11.9: triggers run after commit).
     * Matching store mutations captured during the open transaction are held
     * here and drained after the commit record is durable. Bounded, no heap;
     * overflow fails the put closed rather than silently dropping a trigger. */
    struct {
        uint64_t store_id;
        uint64_t entry_id;
        uint8_t event;
    } pending_triggers[CDB_DB_MAX_PENDING_TRIGGERS];
    size_t n_pending_triggers;
} cdb_db;

/* The catalog and pager inside a database, for bindings that call the
 * catalog and index functions directly (no fixed offsets to keep in step) */
cdb_catalog *cdb_db_catalog(cdb_db *db);
cdb_pager *cdb_db_pager(cdb_db *db);

/* Re-entrant synchronization locks across threads (spec 5.9.6, M20). */
void cdb_db_lock(cdb_db *db);
void cdb_db_unlock(cdb_db *db);

/* Opens <base>.cdbarch, recovering if needed, and starts a session. If the
 * archive does not exist and create is non-NULL, a new database is created
 * with those settings; otherwise CDB_E_NOT_FOUND.
 * CDB_E_EXISTS means another process created the archive at the same moment:
 * call it again to open that one. An archive still being created is waited for,
 * up to 3 s.
 * Other errors: CDB_E_INVALID_ARG for missing buffers or a path too long;
 * CDB_E_READ_ONLY for a file this build may only read (not supported yet);
 * CDB_E_CORRUPT when a journal marked in use is missing or had to be set
 * aside, unless cfg->flags has CDB_DB_ACCEPT_LOSS; CDB_E_BUSY when every
 * coordinator slot is held by a live process.
 *
 * Several processes may have one database open (spec 5.9). Only the one
 * holding the baton writes the archive; the others keep their changes in
 * an overlay file until they reconcile, and see the others' changes once
 * those are reconciled. Opening may wait: see cdb_coord_join. */
cdb_status cdb_db_open(cdb_db *db, const cdb_env *env, const char *base, const cdb_db_config *cfg,
                       const cdb_header *create);

/* Keeps this process's coordinator alive (spec 5.9.6). Every engine entry
 * point that starts work writes a heartbeat when one is due; an application
 * that may sit idle longer than the dead timeout (3 s by default) calls this
 * from its own loop. CDB_E_BUSY if another process took this coordinator's
 * slot while it was silent; the database is then failed and must be closed. */
cdb_status cdb_db_tick(cdb_db *db);

/* Reconciles everything and, if no other process has the database open,
 * leaves it as one file at rest. CDB_E_STATE if an apply failed earlier:
 * the journal is then kept so the next open can replay it. CDB_E_BUSY when
 * the baton could not be had (spec 5.9.8); the database stays open and the
 * call may be repeated. */
cdb_status cdb_db_close(cdb_db *db);

/* An operation scope: every store opened inside it stays open until the
 * outermost scope ends, as stores a transaction uses do (cdb_slots.h).
 * Code that holds one store while it opens another of the same model
 * outside a transaction, such as a join, must run inside one. Scopes nest;
 * each begin needs its end. */
void cdb_db_op_begin(cdb_db *db);
void cdb_db_op_end(cdb_db *db);

/* Transactions. One at a time; CDB_E_STATE when the call does not fit the
 * current state (begin while open, put/commit/abort while none is open) or
 * after a failed apply. durability: CDB_DURABILITY_DEFAULT uses the
 * database's level. */
cdb_status cdb_tx_begin(cdb_db *db, cdb_durability durability);
/* Journals one change for the open transaction. op is CDB_OP_*; data is
 * copied. CDB_E_INVALID_ARG when the record would not fit record_buf. */
cdb_status cdb_tx_put(cdb_db *db, uint64_t store_id, uint64_t entry_id, uint8_t op,
                      const void *data, size_t len);
/* Journals a write-set key record (kind 4, spec 5.9.4, 14.4.7 rule 3) for a
 * unique index key written by the open transaction. */
cdb_status cdb_tx_put_key(cdb_db *db, uint64_t store_id, uint32_t index_num, const void *key,
                          size_t key_len);
/* Entry-ID allocation from claimed blocks of CDB_COORD_ID_BLOCK (spec 5.9.3).
 * peek_entry ensures a block is claimed for store (at or above *next_entry)
 * and returns the next ID without consuming it; take_entry consumes it after
 * the insert record is journaled. */
cdb_status cdb_db_peek_entry(cdb_db *db, uint64_t store, const uint64_t *next_entry, uint64_t *id);
uint64_t cdb_db_take_entry(cdb_db *db, uint64_t store, uint64_t *next_entry, int *dirty);
/* Writes the commit record, syncs per the durability level, and applies
 * the changes to the pages. */
cdb_status cdb_tx_commit(cdb_db *db);
cdb_status cdb_tx_abort(cdb_db *db);
/* Savepoints (spec 11.12.3, 14.4.9). cdb_tx_savepoint fills *mark with the
 * open transaction's current point; CDB_E_STATE when none is open.
 * cdb_tx_rollback_to drops every change made since mark: it journals a
 * rollback record and rewinds the staging. The mark stays usable. CDB_E_STATE
 * when mark belongs to another transaction; CDB_E_OUT_OF_BUDGET, with
 * nothing changed, when the transaction would hold more than
 * CDB_TX_MAX_DROPS dropped ranges. */
cdb_status cdb_tx_savepoint(cdb_db *db, cdb_tx_mark *mark);
cdb_status cdb_tx_rollback_to(cdb_db *db, const cdb_tx_mark *mark);
/* Whether the open transaction's journal record at offset off was dropped by
 * a rollback. Readers of the transaction's own records skip those. */
int cdb_tx_dropped(const cdb_db *db, uint64_t off);
/* Reads the journal record at offset off into cfg.record_buf, decrypting it
 * with its enclave's key when it is encrypted (spec 12). Readers of the
 * transaction's own records use this, never cdb_journal_read. */
cdb_status cdb_db_read_record(cdb_db *db, uint64_t off, cdb_record *r, uint64_t *next);

/* Folds every applied change into the archive (spec 3.2) and starts a new
 * journal. With other processes open it takes the baton, waiting for it if
 * need be, and merges every process's committed transactions (spec 5.9.1);
 * CDB_E_BUSY when the wait passes its cap. */
cdb_status cdb_db_reconcile(cdb_db *db);

/* Asks for this process's committed changes to reach the archive without
 * waiting for the baton (spec 5.9.8): makes the journal durable and records
 * a reconciliation request, which the baton holder meets at its next
 * reconciliation, merging every slot's journal. When nobody holds the baton
 * and one attempt gets it, reconciles here and now. Returns at once. */
cdb_status cdb_db_reconcile_request(cdb_db *db);

/* The environment's clock, in nanoseconds since the Unix epoch. *have is 0
 * (and *ns 0) when the environment has none. Commit records carry it. */
cdb_status cdb_db_now(cdb_db *db, int64_t *ns, int *have);

/* Catalog changes (spec 4). Each reconciles first, then commits the change
 * immediately. Need catalog_work and catalog_page in the configuration. */
cdb_status cdb_db_create_store(cdb_db *db, const char *name, size_t len, uint32_t model,
                               uint64_t *id);
/* As cdb_db_create_store, but the store declares a PAGE SIZE (ADR-0008 C3,
 * share-zone-by-size): page_log2 is recorded for the store and, when it differs
 * from the file default, the store's data pages are drawn from the matching
 * page-size zone (created and co-committed with the store if absent). The default
 * size behaves exactly as cdb_db_create_store (zone 0; an all-default file stays
 * uniform and byte-for-byte unchanged). FAIL-CLOSED: a page_log2 outside the
 * 9..16 page-size class bounds is rejected (CDB_E_INVALID_ARG) with nothing
 * created. The page-size wiring is active for the document model this slice; other
 * models record the size but keep default-zone allocation for now. */
cdb_status cdb_db_create_store_paged(cdb_db *db, const char *name, size_t len, uint32_t model,
                                     uint32_t page_log2, uint64_t *id);
/* As cdb_db_create_store, but the store lives inside the enclave `enclave_id`
 * (spec 1.4/4.4, M27 CR5): every page it writes -- data pages, nibblets and
 * indexes -- is encrypted at rest under that enclave domain's key, and the store
 * record pins its domain so reads after reopen decrypt automatically.
 * FAIL-CLOSED: the enclave must already be open/attached in this session
 * (CDB_E_SECURITY otherwise -- its key is needed to encrypt the store's pages);
 * and, this slice, only the DOCUMENT model is wired for enclave membership --
 * any other model is refused (CDB_E_UNSUPPORTED) rather than written partly in
 * the clear. */
cdb_status cdb_db_create_store_in_enclave(cdb_db *db, const char *name, size_t len, uint32_t model,
                                          uint64_t enclave_id, uint64_t *id);
/* CR5 page-write helper (internal): stamp a page header with the store's
 * encryption domain + current key version so cdb_pager_write encrypts it at rest.
 * Public store (domain 0) -> unchanged; enclave store whose key is not open ->
 * CDB_E_SECURITY. */
cdb_status cdb_db_domain_stamp(cdb_db *db, uint64_t store_id, cdb_page_header *h);
/* G2 (14.3.4): non-zero if the open enclave `domain` currently refuses writes --
 * its key rotation is overdue and its effective overdue response is >= 2
 * (refuse-writes, or the stricter refuse-open). A document write staged against
 * such an enclave is rejected (CDB_E_SECURITY) before any page is written;
 * reads are unaffected. The caller holds cdb_db_lock. Public store (domain 0) or
 * raw attached domain -> 0 (never refused). */
int cdb_db_enclave_writes_refused(cdb_db *db, uint64_t domain);
/* CR5: the store's encryption domain (0 = public), for binding a store's indexes
 * to the domain (cdb_index_set_domain). Model-layer only, never inside the pager. */
uint64_t cdb_db_store_domain(cdb_db *db, uint64_t store_id);
/* M27 CR5b: 1 if enclave_id names a currently open/attached enclave slot (its page
 * key is resident), else 0. Used to fail-closed before creating a table in an
 * enclave whose key is absent. */
int cdb_db_enclave_is_open(cdb_db *db, uint64_t enclave_id);
cdb_status cdb_db_find_store(cdb_db *db, const char *name, size_t len, uint64_t *id, int *found);
cdb_status cdb_db_drop_store(cdb_db *db, uint64_t id);
cdb_status cdb_db_add_schema(cdb_db *db, uint64_t store_id, const void *schema, size_t len,
                             uint32_t *version);

/* For catalog changes made by the data models: begin reconciles; the caller
 * then changes pages and commits through the catalog; end starts the new
 * journal if s is CDB_OK and returns s otherwise. */
cdb_status cdb_db_catalog_begin(cdb_db *db);
cdb_status cdb_db_catalog_end(cdb_db *db, cdb_status s);

/* Maintenance (spec 3.4, 3.7): reconciles, moves up to max_moves live pages
 * down into reusable space, and releases the free tail of the archive. */
cdb_status cdb_db_compact(cdb_db *db, uint64_t max_moves, uint64_t *moved, uint64_t *reclaimed);

/* Space reclamation (spec 3.7, 16.2): sweeps the archive for pages and
 * nibblet records belonging to dropped stores, freeing them for reuse. */
cdb_status cdb_db_reclaim(cdb_db *db, uint64_t *pages_freed, uint64_t *nibblets_freed);

/* Checks the archive a budget of pages at a time (spec 3.5, 14.2.8): public
 * pages are verified, encrypted ones only show which salt they use. After
 * a whole pass, *pass_done is 1, and a salt no page used and last used by a
 * commit before the pass began is removed from the salt table by the next
 * archive commit. A pass that met a page not yet committed (in the overlay,
 * or written since the last commit) can't see the committed page beneath
 * it, so it removes nothing. CDB_E_CORRUPT for a public page that fails
 * verification. */
cdb_status cdb_db_scrub(cdb_db *db, uint64_t budget, int *pass_done);

/* Security, enclaves, and key rotation (spec 12). */
/* Creates an enclave (an encryption domain, spec 12.8): writes a public
 * directory record whose ID is assigned from the shared object counter
 * (14.3.4) and committed, resolves key_ref to the enclave key, and opens it in
 * this session. *out_enclave_id receives the new ID. key_ref is required (the
 * key lives in the keystore, 12.3, so it is resolvable on reopen) and at most
 * CDB_ENCLAVE_KEYREF_MAX bytes. rotate_interval (nanoseconds; 0 = the database
 * configuration's default) and rotate_overdue (0 = the configuration's default,
 * 1 warn, 2 refuse writes to the domain, 3 refuse to open it; spec 12.4/14.3.4)
 * set the enclave's rotation policy, recorded in the directory record.
 * CDB_E_INVALID_ARG for rotate_overdue > 3; CDB_E_SECURITY without a master key +
 * salt; CDB_E_STATE inside a transaction (a directory record is a catalog
 * change). */
cdb_status cdb_db_create_enclave(cdb_db *db, const char *key_ref, uint64_t rotate_interval,
                                 uint32_t rotate_overdue, uint64_t *out_enclave_id);
/* Drops an enclave: marks its directory record dropped in one commit so a later
 * open refuses it (CDB_E_NOT_FOUND). The record and ID are retained (IDs never
 * reuse); the enclave's data and root pages are NOT reclaimed yet. Any open
 * in-memory slot for it is wiped. Updates only the public record, so no master
 * key is needed. CDB_E_NOT_FOUND if the ID is not an enclave or already dropped. */
cdb_status cdb_db_drop_enclave(cdb_db *db, uint64_t enclave_id);
/* Compacts an open enclave (S3b, spec 12.4): re-encrypts every page still written
 * under a non-current key version to the current one, then retires every non-current
 * version from the directory record and the in-memory slot, freeing room in the
 * bounded version table. `page_buf` is caller-owned scratch of at least the
 * database's page size (as for the blob API). The enclave must be open. Idempotent
 * and crash-safe (all pages move off a version before it is retired); a key rotation
 * at the version cap runs this automatically when an allocator is available.
 * CDB_E_NOT_FOUND if the enclave is not open; CDB_E_BUFFER_TOO_SMALL if page_buf is
 * too small; CDB_OK with nothing to do when only the current version is held. */
cdb_status cdb_db_compact_enclave(cdb_db *db, uint64_t enclave_id, uint8_t *page_buf,
                                  size_t page_buf_len);
/* Opens an existing enclave from its directory record (spec 14.3.4, 14.3.5): the
 * record is the source of truth, so the caller supplies only the ID. The record's
 * current-version key reference is resolved (never a caller-supplied one), the
 * domain is opened, and the key is authenticated by reading a root page. A key
 * that does not authenticate the root page is the wrong key: the open fails
 * CDB_E_SECURITY and nothing is cached. CDB_E_NOT_FOUND for an ID that is not an
 * enclave or that names a dropped one; CDB_E_SECURITY without a master key + salt.
 * The raw, catalog-free domain path is cdb_db_enclave_attach. */
cdb_status cdb_db_open_enclave(cdb_db *db, uint64_t enclave_id);
/* Low-level raw encryption-domain activation (spec 12.1, 14.2.8): resolves
 * key_ref and opens domain_id in memory, with NO catalog directory record and
 * NO page allocation. The caller chooses the ID. For the pager/salt layer and
 * internal callers that address domains directly, below the enclave catalog;
 * a persistent enclave is made with cdb_db_create_enclave. */
cdb_status cdb_db_enclave_attach(cdb_db *db, uint64_t domain_id, const char *key_ref);

/* The decoded payload of an enclave root page (spec 14.3.5). A root that is 0
 * does not exist yet; at M27 an enclave's catalog is empty, so all are 0. */
typedef struct cdb_enclave_root {
    uint64_t domain_id;   /* must equal the enclave's ID */
    uint64_t commit_seq;  /* the archive commit that wrote this version */
    uint64_t body_root;   /* the domain catalog's primary B+tree root */
    uint64_t mirror_root; /* its mirror (spec 3.5) */
    uint64_t schema_root; /* schema history */
    uint64_t quick_root;  /* quick-query index (derived, 4.8) */
    uint64_t dedup_root;  /* the domain's own dedup index (1.6) */
    uint64_t audit_root;  /* the domain's own hash-chained audit series (12.7) */
    uint64_t nib_root;    /* the domain's own nibblet free-space (14.18.3) */
} cdb_enclave_root;

/* Reads and validates an open enclave's root page (spec 14.3.5): follows the
 * directory record's field 19 to the primary root page, falling back to the
 * mirror, and checks the magic, format version and domain ID. The enclave must
 * be open (its page subkey decrypts the page). CDB_E_NOT_FOUND when the enclave
 * or its root pages do not exist; CDB_E_CORRUPT when both copies are bad. */
cdb_status cdb_db_enclave_root_read(cdb_db *db, uint64_t enclave_id, cdb_enclave_root *out);
cdb_status cdb_db_rotate_master_key(cdb_db *db, const char *new_master_key_uri);
cdb_status cdb_db_rotate_enclave_key(cdb_db *db, uint64_t enclave_id,
                                     const char *new_enclave_key_uri);
cdb_status cdb_db_check_key_rotation(cdb_db *db);

/* Read counterpart to cdb_crypto_wrap_key (audit #72, CR3): unwraps a stored
 * AES Key Wrap blob (wrapped material || ICV, SP 800-38F) under master_key.
 * Fails closed (CDB_E_SECURITY) on any ICV/auth failure and writes no key bytes
 * to enclave_key_out on failure. Internal (not part of the public ABI); exposed
 * here so the keystore read path and its red->green tests can reach it. */
cdb_status db_enclave_unwrap_stored_key(const uint8_t master_key[CDB_CRYPTO_KEY_SIZE],
                                        const uint8_t wrapped_in[CDB_WRAPPED_KEY_SIZE],
                                        uint8_t enclave_key_out[CDB_CRYPTO_KEY_SIZE]);

/* RBAC and principal identities (spec 12.5). */
cdb_status cdb_db_register_principal(cdb_db *db, uint64_t principal_id, uint32_t tenant_id,
                                     const uint8_t pubkey[33]);
cdb_status cdb_db_grant_role(cdb_db *db, uint64_t principal_id, uint32_t role_id,
                             uint64_t scope_store_or_enclave, uint8_t perm_mask);
cdb_status cdb_db_check_perm(cdb_db *db, uint64_t principal_id, uint64_t scope_store_or_enclave,
                             uint8_t required_perm);

/* Triggers (spec 11.6). */
cdb_status cdb_db_trigger_register(cdb_db *db, const char *name, size_t name_len, uint64_t store_id,
                                   uint8_t events, const char *proc_name, size_t proc_len,
                                   uint8_t max_depth);
cdb_status cdb_db_trigger_unregister(cdb_db *db, const char *name, size_t name_len);

/* Registers a compiled trigger procedure's bytecode under a name (#35, spec
 * 11.2/11.6) so a trigger (cdb_db_trigger_register) resolving that proc_name
 * actually runs it when it fires. Bytecode is copied (no-heap). */
cdb_status cdb_db_register_proc(cdb_db *db, const char *name, size_t name_len,
                                const uint8_t *bytecode, size_t bytecode_len);

/* Public CMBQL text-query entry (#35, spec 11.1/11.5). Compiles the CMBQL text
 * against this database's catalog and opens a streaming execution cursor over
 * the compiled plan — the text-driven pairing of the proc-VM OPEN_CURSOR path.
 *
 * Fail-closed and no-heap-in-core: all working memory is caller-owned.
 * wire_scratch/wire_cap hold the compiled CMBQ wire; exec_scratch/exec_cap back
 * the cursor's operator arena. On a parse error the typed status is returned and
 * *err carries the position/message (never any row/secret data). On an exec-open
 * error the typed status is returned. On success CDB_OK is returned and the
 * caller drives cdb_exec_next / cdb_exec_close on out_cursor.
 *
 * Forward-declared struct tags avoid an include cycle (cdb_exec.h includes this
 * header); callers include cdb_exec.h / cdb_eval.h / cdb_compiler.h for the
 * concrete types. */
struct cdb_exec_cursor;
struct cdb_eval_param;
struct cdb_compile_error;
cdb_status cdb_db_query(cdb_db *db, const char *text, size_t text_len,
                        const struct cdb_eval_param *params, size_t n_params, uint8_t *wire_scratch,
                        size_t wire_cap, struct cdb_exec_cursor *out_cursor, uint8_t *exec_scratch,
                        size_t exec_cap, struct cdb_compile_error *err);

/* Streaming blobs (spec 8.4, 14.15). */
cdb_status cdb_db_blob_write_begin(cdb_db *db, uint64_t store_id, uint8_t *scratch,
                                   cdb_blob_writer *w);
cdb_status cdb_db_blob_write_chunk(cdb_blob_writer *w, const void *chunk, size_t len);
cdb_status cdb_db_blob_write_end(cdb_blob_writer *w, cdb_blob_ref *out_ref);
cdb_status cdb_db_blob_write_abort(cdb_blob_writer *w);
cdb_status cdb_db_blob_read_begin(cdb_db *db, uint64_t store_id, const cdb_blob_ref *ref,
                                  uint8_t *page_buf, int verify_hash, cdb_blob_reader *r);
cdb_status cdb_db_blob_read_chunk(cdb_blob_reader *r, void *dest, size_t cap, size_t *out_len);
cdb_status cdb_db_blob_read_end(cdb_blob_reader *r);
cdb_status cdb_db_blob_free(cdb_db *db, uint64_t store_id, const cdb_blob_ref *ref,
                            uint8_t *page_buf);

/* Staging cache for index keys and links (spec 14.4, backlog L69/L74). */
cdb_status cdb_stage_idx_put(cdb_db *db, uint64_t store, uint8_t idx_no, const uint8_t *key,
                             size_t klen, uint64_t entry, int live);
cdb_status cdb_stage_idx_get(const cdb_db *db, uint64_t store, uint8_t idx_no, const uint8_t *key,
                             size_t klen, uint64_t *entry, int *live, int *found);
/* Truncates the index stage back to an earlier length and relinks its hash
 * chains, giving exactly the stage it was at that watermark (the stage only
 * ever appends). Used to undo index staging a refused/failed operation wrote
 * (#40 FR2): capture stage_idx_used/stage_idx_overflow before staging, and
 * restore them here if the operation is rejected. A no-op when no index
 * stage is configured. */
void cdb_stage_idx_rewind(cdb_db *db, size_t used, int overflow);

/* CRDT & P2P Replication (spec backlog L19-42). */
cdb_status cdb_db_set_peer_id(cdb_db *db, uint32_t peer_id);
cdb_status cdb_db_get_peer_id(const cdb_db *db, uint32_t *peer_id);
cdb_status cdb_db_get_hlc(const cdb_db *db, cdb_hlc *hlc);
cdb_status cdb_db_get_crdt_vector(const cdb_db *db, cdb_crdt_vector *vector);
/* Registers the CRDT merge class (CDB_CRDT_MERGE_*) for a store, so import
 * resolves its records with the right convergence semantics (#38). Default is
 * LWW. Fails closed (CDB_E_OUT_OF_BUDGET) when the bounded registry is full. */
cdb_status cdb_db_crdt_set_store_merge(cdb_db *db, uint64_t store_id, uint8_t merge_class);

cdb_status cdb_db_crdt_export_slice(cdb_db *db, const cdb_crdt_vector *since_vector,
                                    uint8_t *out_buf, size_t cap, size_t *out_len);
cdb_status cdb_db_crdt_import_slice(cdb_db *db, const uint8_t *in_buf, size_t in_len,
                                    size_t *applied_count);
cdb_status cdb_db_crdt_import_deltas(cdb_db *db, uint32_t remote_peer_id,
                                     const cdb_crdt_delta_rec *recs, size_t count,
                                     size_t *applied_count);

#endif
