/* Public consumer-API facade - implementation (ADR-0016, ADR-0017).
 *
 * The ONE translation unit that bridges the opaque public ABI
 * (include/combolite/cdb_db.h) to the internal engine (src/cdb_db.h). It is a
 * THIN, heap-backed wrapper: it allocates the opaque handle and the engine's
 * caller-owned buffers on the consumer's behalf, maps the minimal public
 * config to the internal one, and drives the existing cdb_db_ and cdb_tx_
 * entry points. It adds NO engine logic - no query/exec/compile/catalog/
 * enclave/blob surface (enforced by tools/check_no_engine_logic.sh). The
 * embeddable no-heap
 * core (ADR-0002) is unchanged; this layer is the separate heap-backed public
 * surface for consumers that can heap (ADR-0011/0016). */
#include "combolite/cdb_db.h" /* public: opaque cdb_conn, cdb_conn_config, cdb_query */

#include <stdlib.h>
#include <string.h>

#include "cdb_db.h"       /* internal: full struct cdb_db, cdb_db_config, cdb_db_open */
#include "cdb_catalog.h"  /* CDB_MODEL_DOCUMENT (enclave store placement, #203) */
#include "cdb_compiler.h" /* F1: cdb_compile_query, cdb_compile_error (mapped, not leaked) */
#include "cdb_doc.h"      /* cdb_doc_buffers_size */
#include "cdb_exec.h"     /* F1: cdb_exec_open/next/close, cdb_exec_cursor/row, cdb_eval_param */
#include "cdb_header.h"   /* cdb_header, CDB_LAYOUT_ADDR64 */
#include "cdb_index.h"    /* cdb_index_work_size, cdb_index_entries_needed */
#include "cdb_pager.h"    /* cdb_pager_node, cdb_free_extent, zone page-log2 bounds */
#include "cdb_proc.h"     /* F2 (ADR-0039): cdb_proc_vm + cdb_proc_vm_init/exec (write/DDL) */
#include "cdb_table.h"    /* cdb_table_buffers_size; F2: cdb_table_create / cdb_table_def */
#include "cdb_ts.h"       /* cdb_ts_work_size */
#include "cdb_vec.h"      /* F2 (ADR-0039): cdb_vec_create / cdb_vec_config (typed vector) */
#include "cdb_link.h"     /* ADR-0044 (#194): cdb_link_define_type / cdb_link_find_type */

/* ------------------------------------------------------------- bounds */

#define CDB_FACADE_DEFAULT_PAGE_LOG2 12u /* 4 KiB pages */
#define CDB_FACADE_NODE_CAP 16u          /* pager cache slots (>= the pager's 10 floor) */
#define CDB_FACADE_FREE_CAP 2048u        /* in-memory free-extent entries */
#define CDB_FACADE_DEFAULT_RECORD 4096u  /* default largest record payload */
#define CDB_FACADE_MAX_RECORD (1u << 20) /* cap on record payload (DoS bound) */
#define CDB_FACADE_DEFAULT_OPEN 16u      /* default open-store cap */
#define CDB_FACADE_MAX_OPEN 4096u        /* cap on open-store cap (DoS bound) */
#define CDB_FACADE_RECORD_OVERHEAD 64u   /* record header before the payload */
#define CDB_FACADE_IDX_STAGE 16384u      /* index/link write staging (read path unused) */

/* Owned heap buffers, freed as a set on close or on any partial-open failure.
 * Raised for the F1 query-capable buffers (doc_stage, idx_stage, table_buffers). */
#define CDB_FACADE_NBUF 24u

/* ------------------------------------------------------- F1 query bounds
 *
 * Every caller-influenced query size is bounded and fail-closed (DoS controls,
 * ADR-0018 STRIDE/D). The result set itself is NOT buffered: the caller drives
 * cdb_query_next one row at a time. */
#define CDB_FACADE_MAX_QUERY_TEXT (64u * 1024u)    /* reject larger CMBQL text */
#define CDB_FACADE_QUERY_WIRE_CAP (64u * 1024u)    /* compiled CMBQ wire plan */
#define CDB_FACADE_EXEC_SCRATCH_CAP (256u * 1024u) /* executor operator arena */
#define CDB_FACADE_MAX_PARAMS 32u                  /* bound on bound parameters */
#define CDB_FACADE_MAX_QUERIES 64u                 /* concurrent queries per conn */
#define CDB_FACADE_QUERY_MAGIC 0x5147ADE1u         /* "QG ADE1": a live cdb_query */
#define CDB_FACADE_COLENC_SLOT 32u                 /* per-column scratch for a computed scalar */

/* ----------------------------------------------------- F2 authoring bounds
 *
 * The write/DDL path (ADR-0039) is the second untrusted-input boundary. Every
 * caller-influenced size is bounded and fail-closed (DoS controls). */
#define CDB_FACADE_MAX_EXEC_TEXT (64u * 1024u) /* reject larger CMBQL write/DDL text */
/* Compiled CMBP bytecode buffer. A string literal needs room for itself twice
 * more while it is compiled, so this takes any text the limit above allows. */
#define CDB_FACADE_PROC_BC_CAP (3u * CDB_FACADE_MAX_EXEC_TEXT + 1024u)
#define CDB_FACADE_PROC_BUDGET 10000000u       /* proc-VM instruction budget (DoS bound) */
#define CDB_FACADE_MAX_COLUMNS 256u            /* bound on a typed table's column count */

/* Query lifecycle (ADR-0018). Reused in place across cdb_query_close/open on the
 * same slot so a closed handle's memory stays valid (guarded double-close, no
 * use-after-free). */
typedef enum cdb_query_state {
    CDB_QS_COMPILED = 0, /* compiled, cursor not yet opened; binds allowed */
    CDB_QS_OPEN,         /* cursor open, streaming rows */
    CDB_QS_EOF,          /* stream exhausted */
    CDB_QS_ERROR,        /* a fail-closed error; no more rows */
    CDB_QS_CLOSED        /* closed; buffers freed, struct retained by the conn */
} cdb_query_state;

/* The opaque query handle - defined ONLY here (ADR-0018). Heap-backed; owns its
 * compiled wire, executor scratch, bound parameters, embedded cursor, and one
 * current row (single-row => streaming, never a full-result buffer). */
struct cdb_query {
    uint32_t magic; /* CDB_FACADE_QUERY_MAGIC when live */
    cdb_query_state state;
    cdb_conn *conn; /* owning connection (never freed by the query) */
    uint8_t *wire;  /* compiled CMBQ wire plan (heap) */
    size_t wire_cap;
    size_t wire_len;
    uint8_t *scratch; /* executor operator arena (heap) */
    size_t scratch_cap;
    cdb_eval_param *params; /* bound parameters (heap); internal type, never public */
    size_t n_params;
    cdb_exec_cursor cursor; /* internal; never crosses the public ABI */
    cdb_exec_row row;       /* the one current row; internal, never crosses */
    int has_current;        /* 1 when `row` holds a valid current row */
    /* Backs the encoded bytes of any computed scalar in the current row (a value
     * the evaluator produced with no stored encoding, e.g. $entry_id), so
     * cdb_query_column can present it like a stored scalar. One fixed slot per
     * field; valid until the next cdb_query_next / cdb_query_close. */
    uint8_t colenc[CDB_EXEC_MAX_FIELDS * CDB_FACADE_COLENC_SLOT];
};

/* The opaque connection handle - defined ONLY here (ADR-0017/0018). */
struct cdb_conn {
    cdb_db db;         /* the full internal engine struct */
    cdb_env env;       /* copied by value; env.ctx is consumer-owned */
    cdb_db_config cfg; /* points into the owned buffers below */
    void *owned[CDB_FACADE_NBUF];
    unsigned nowned;
    int alloc_failed; /* sticky: a tracked allocation failed during provisioning */
    long fault_at;    /* test-only: index of the facade_alloc call to fail; -1 = none */
    long fault_seen;  /* test-only: facade_alloc calls so far this open */
    int open;         /* 1 between a successful cdb_db_open and cdb_db_close */
    /* F1 query registry: bounds live queries and reclaims any left open at
     * cdb_conn_close; slots are reused in place so a closed handle stays safe to
     * re-close (no use-after-free). */
    cdb_query *queries[CDB_FACADE_MAX_QUERIES];
};

/* --------------------------------------------------------- ABI version */

#define CDB_FACADE_STR_(x) #x
#define CDB_FACADE_STR(x) CDB_FACADE_STR_(x)

static const char cdb_facade_abi_version[] =
    CDB_FACADE_STR(CDB_ABI_VERSION_MAJOR) "." CDB_FACADE_STR(
        CDB_ABI_VERSION_MINOR) "." CDB_FACADE_STR(CDB_ABI_VERSION_PATCH);

const char *cdb_abi_version(void)
{
    return cdb_facade_abi_version;
}

/* ------------------------------------------------------------- helpers */

/* Test-only allocation-fault lever (adversarial / coverage): when the env var
 * CDB_FACADE_ALLOC_FAIL names an index, the facade_alloc call at that index
 * returns NULL as if malloc had failed, so the fail-closed + free-all path is
 * exercised deterministically. Never fires in production (env unset). */
static int facade_fault(cdb_conn *c)
{
    long i = c->fault_seen++;
    return (c->fault_at >= 0 && i == c->fault_at);
}

/* Tracked allocation: malloc n bytes, record the pointer for free-all, and
 * zero it. Returns NULL on malloc failure, an injected fault, a full owned
 * table, or a zero size (all defensive, fail-closed), and sets the sticky
 * alloc_failed flag. Never leaks: a NULL return leaves the handle freeable as
 * a set. */
static void *facade_alloc(cdb_conn *c, size_t n)
{
    void *p;
    if (c->nowned >= CDB_FACADE_NBUF || n == 0) {
        c->alloc_failed = 1;
        return NULL;
    }
    p = facade_fault(c) ? NULL : malloc(n);
    if (p == NULL) {
        c->alloc_failed = 1;
        return NULL;
    }
    memset(p, 0, n);
    c->owned[c->nowned++] = p;
    return p;
}

/* F1: closes a query's cursor (if open) and frees its heap buffers, leaving the
 * handle struct in the CLOSED state (the struct itself is retained by the
 * connection). Forward-declared here; defined with the F1 surface below. */
static void facade_query_dispose(cdb_query *q);

/* Releases every tracked buffer. Idempotent (clears the table). */
static void facade_free_owned(cdb_conn *c)
{
    unsigned i;
    for (i = 0; i < c->nowned; i++) {
        free(c->owned[i]);
        c->owned[i] = NULL;
    }
    c->nowned = 0;
}

/* Maps the public durability mirror to the engine's enum. Returns 0 on success
 * and writes *out; returns -1 for an unknown value (fail-closed). */
static int facade_map_durability(cdb_conn_durability in, cdb_durability *out)
{
    switch (in) {
    case CDB_CONN_DURABILITY_DEFAULT: *out = CDB_DURABILITY_DEFAULT; return 0;
    case CDB_CONN_DURABILITY_FULL: *out = CDB_DURABILITY_FULL; return 0;
    case CDB_CONN_DURABILITY_NORMAL: *out = CDB_DURABILITY_NORMAL; return 0;
    case CDB_CONN_DURABILITY_OFF: *out = CDB_DURABILITY_OFF; return 0;
    default: return -1;
    }
}

/* Sizes and allocates every engine caller-owned buffer this F0 build needs for
 * open/close/txn, filling c->cfg. Returns CDB_OK or a typed error (every
 * allocated byte stays tracked in c->owned for the caller to free). */
static cdb_status facade_provision(cdb_conn *c, const cdb_conn_config *cfg, unsigned page_log2)
{
    const size_t page = (size_t)1u << page_log2;
    size_t record_payload =
        (cfg->max_record_bytes != 0) ? cfg->max_record_bytes : CDB_FACADE_DEFAULT_RECORD;
    unsigned max_open =
        (cfg->max_open_stores != 0) ? cfg->max_open_stores : CDB_FACADE_DEFAULT_OPEN;
    size_t record_buf_size;
    size_t arena_size;
    size_t cat_bytes = cdb_index_work_size(page);
    size_t cat_entries = cdb_index_entries_needed(page);
    /* Document body cap: reuse the (bounded) record payload so doc and table
     * buffers are sized to the same ceiling as a record (F1 query path). */
    size_t doc_max = record_payload;
    size_t doc_bytes = cdb_doc_buffers_size(page, doc_max);
    size_t doc_stage_size = doc_max + 2u * page;
    size_t table_bytes = cdb_table_buffers_size(page, doc_max);
    size_t ts_work_size = cdb_ts_work_size();

    /* Bound caller-influenced sizes (fail-closed DoS control). */
    if (record_payload > CDB_FACADE_MAX_RECORD) {
        return CDB_E_INVALID_ARG;
    }
    if (max_open > CDB_FACADE_MAX_OPEN) {
        return CDB_E_INVALID_ARG;
    }
    record_buf_size = record_payload + CDB_FACADE_RECORD_OVERHEAD;
    /* arena: 2 pages per node + two scratch pages (cdb_pager.h). */
    arena_size = ((size_t)CDB_FACADE_NODE_CAP * 2u + 2u) * page;

    c->cfg.pager.arena = facade_alloc(c, arena_size);
    c->cfg.pager.arena_size = arena_size;
    c->cfg.pager.nodes = facade_alloc(c, (size_t)CDB_FACADE_NODE_CAP * sizeof(cdb_pager_node));
    c->cfg.pager.node_cap = CDB_FACADE_NODE_CAP;
    c->cfg.pager.free_list = facade_alloc(c, (size_t)CDB_FACADE_FREE_CAP * sizeof(cdb_free_extent));
    c->cfg.pager.free_cap = CDB_FACADE_FREE_CAP;

    c->cfg.record_buf = facade_alloc(c, record_buf_size);
    c->cfg.record_buf_size = record_buf_size;

    c->cfg.catalog_work.bytes = facade_alloc(c, cat_bytes);
    c->cfg.catalog_work.bytes_size = cat_bytes;
    c->cfg.catalog_work.entries = facade_alloc(c, cat_entries * sizeof(cdb_index_entry));
    c->cfg.catalog_work.entries_cap = cat_entries;
    c->cfg.catalog_page = facade_alloc(c, page);

    c->cfg.doc_buffers = facade_alloc(c, doc_bytes);
    c->cfg.doc_max = doc_max;

    /* F1 query-capable buffers: a table/document scan opens stores that need
     * per-transaction document staging, index/link staging, and the table
     * layer's working buffers. Provisioning them (caller-owned, still no engine
     * logic) lets cdb_exec run a SELECT; F0 (open/close/txn only) did not. */
    c->cfg.doc_stage = facade_alloc(c, doc_stage_size);
    c->cfg.doc_stage_size = doc_stage_size;
    c->cfg.idx_stage = facade_alloc(c, CDB_FACADE_IDX_STAGE);
    c->cfg.idx_stage_size = CDB_FACADE_IDX_STAGE;
    c->cfg.table_buffers = facade_alloc(c, table_bytes);

    c->cfg.ts_buffers = facade_alloc(c, 3u * page);
    c->cfg.ts_work = facade_alloc(c, ts_work_size);
    c->cfg.ts_work_size = ts_work_size;

    /* F2 (ADR-0039): the vector model needs three page-size buffers to create a
     * collection and insert/exact-search. vec_work (the neighbour-graph working
     * area, dims-dependent) is a later optimization; leaving it NULL still allows
     * create + insert + exact search. */
    c->cfg.vec_buffers = facade_alloc(c, 3u * page);

    c->cfg.max_open = max_open;

    /* A single sticky flag means any one tracked allocation failed; the owned
     * table still holds whatever succeeded, so the caller frees it as a set. */
    if (c->alloc_failed) {
        return CDB_E_OUT_OF_BUDGET;
    }
    return CDB_OK;
}

/* ------------------------------------------------------------- lifecycle */

cdb_status cdb_conn_open(cdb_conn **out, const cdb_env *env, const char *base,
                         const cdb_conn_config *cfg)
{
    cdb_conn_config local;
    cdb_conn *c;
    cdb_durability dur;
    unsigned page_log2;
    cdb_status st;
    cdb_header header;
    const cdb_header *create = NULL;

    if (out == NULL) {
        return CDB_E_INVALID_ARG;
    }
    *out = NULL;
    if (env == NULL || base == NULL) {
        return CDB_E_INVALID_ARG;
    }

    if (cfg != NULL) {
        local = *cfg;
    } else {
        memset(&local, 0, sizeof local);
    }

    page_log2 = (local.page_log2 != 0) ? local.page_log2 : CDB_FACADE_DEFAULT_PAGE_LOG2;
    if (page_log2 < CDB_PAGER_ZONE_PAGE_LOG2_MIN || page_log2 > CDB_PAGER_ZONE_PAGE_LOG2_MAX) {
        return CDB_E_INVALID_ARG;
    }
    if (facade_map_durability(local.durability, &dur) != 0) {
        return CDB_E_INVALID_ARG;
    }

    {
        /* Test-only: CDB_FACADE_HANDLE_FAIL forces the handle malloc to fail so
         * the fail-closed branch below is exercised; never set in production. */
        const char *hf = getenv("CDB_FACADE_HANDLE_FAIL");
        c = (hf != NULL) ? NULL : malloc(sizeof *c);
    }
    if (c == NULL) {
        return CDB_E_OUT_OF_BUDGET;
    }
    memset(c, 0, sizeof *c);
    c->env = *env;
    {
        /* Test-only allocation-fault index for facade_alloc (see facade_fault). */
        const char *af = getenv("CDB_FACADE_ALLOC_FAIL");
        c->fault_at = (af != NULL) ? strtol(af, NULL, 10) : -1;
    }

    st = facade_provision(c, &local, page_log2);
    if (st != CDB_OK) {
        facade_free_owned(c);
        free(c);
        return st;
    }
    c->cfg.durability = dur;

    /* Enclave key provisioning (db-combolite#203): copy the master-key URI into
     * owned memory (the caller's cfg is transient) and select AES-256-GCM at rest.
     * The engine resolves the URI at open (built-in env:// provider, or a C-API
     * key_provider the facade does not expose). Fail-closed on the owned copy. */
    if (local.master_key_uri != NULL) {
        size_t mk_len;
        char *mk;
        /* Allow-list env:// (ADR-0049): the facade resolves keys only through the
         * built-in env provider. The file:// dev provider is rejected fail-closed
         * here (rather than accepted with a warning as the engine would), and the
         * KMS key_provider hook is deliberately not exposed. */
        if (strncmp(local.master_key_uri, "env://", 6) != 0) {
            facade_free_owned(c);
            free(c);
            return CDB_E_SECURITY;
        }
        mk_len = strlen(local.master_key_uri) + 1u;
        mk = (char *)facade_alloc(c, mk_len);
        if (c->alloc_failed) {
            facade_free_owned(c);
            free(c);
            return CDB_E_OUT_OF_BUDGET;
        }
        memcpy(mk, local.master_key_uri, mk_len);
        c->cfg.master_key_uri = mk;
        c->cfg.aead_alg = CDB_AEAD_AES_256_GCM;
    }

    if (local.create != 0) {
        memset(&header, 0, sizeof header);
        header.order = CDB_ORDER_LITTLE;
        header.layout_flags = CDB_LAYOUT_ADDR64;
        header.default_page_log2 = (uint8_t)page_log2;
        memset(header.db_id, 0x5A, sizeof header.db_id);
        create = &header;
    }

    st = cdb_db_open(&c->db, &c->env, base, &c->cfg, create);
    if (st != CDB_OK) {
        /* Fail-closed: nothing half-built escapes; release every owned byte. */
        facade_free_owned(c);
        free(c);
        return st;
    }
    c->open = 1;

    /* Chaos lever (red->green): when CDB_FACADE_CHAOS is set, mis-map a clean
     * open to a typed error after a proper close, so the round-trip test goes
     * red with no leak. Build/test-only; never a production code path. */
    if (getenv("CDB_FACADE_CHAOS") != NULL) {
        (void)cdb_db_close(&c->db);
        facade_free_owned(c);
        free(c);
        return CDB_E_STATE;
    }

    *out = c;
    return CDB_OK;
}

cdb_status cdb_conn_close(cdb_conn *c)
{
    cdb_status st;
    unsigned i;
    if (c == NULL || !c->open) {
        return CDB_E_INVALID_ARG;
    }
    /* Reclaim any query left open on this connection: dispose its cursor/buffers
     * (fail-closed, no leak) then free the retained handle struct. A query never
     * outlives its connection. */
    for (i = 0; i < CDB_FACADE_MAX_QUERIES; i++) {
        if (c->queries[i] != NULL) {
            facade_query_dispose(c->queries[i]);
            free(c->queries[i]);
            c->queries[i] = NULL;
        }
    }
    c->open = 0;
    st = cdb_db_close(&c->db);
    facade_free_owned(c);
    free(c);
    return st;
}

/* --------------------------------------------------------- transactions */

cdb_status cdb_conn_tx_begin(cdb_conn *c, cdb_conn_durability durability)
{
    cdb_durability dur;
    if (c == NULL || !c->open) {
        return CDB_E_INVALID_ARG;
    }
    if (facade_map_durability(durability, &dur) != 0) {
        return CDB_E_INVALID_ARG;
    }
    return cdb_tx_begin(&c->db, dur);
}

cdb_status cdb_conn_tx_commit(cdb_conn *c)
{
    if (c == NULL || !c->open) {
        return CDB_E_INVALID_ARG;
    }
    return cdb_tx_commit(&c->db);
}

cdb_status cdb_conn_tx_abort(cdb_conn *c)
{
    if (c == NULL || !c->open) {
        return CDB_E_INVALID_ARG;
    }
    return cdb_tx_abort(&c->db);
}

/* ----------------------------------------------------- CMBQL query (F1)
 *
 * The query path is an untrusted-input boundary (ADR-0018 STRIDE): caller CMBQL
 * text and parameter values cross from a possibly hostile external consumer into
 * the engine. Mitigations enforced here:
 *   - the text is COMPILED, never string-built into an engine call, so a
 *     malformed query returns a typed error and never executes (T/injection);
 *   - user data is bound as TYPED parameters (cdb_query_bind), never
 *     interpolated into text (T/injection);
 *   - every caller-influenced size is bounded, fail-closed (D/DoS);
 *   - the result set is streamed one row at a time, never materialized (D/DoS);
 *   - the query runs on the connection's own cdb_db, inheriting its access and
 *     at-rest crypto - the facade opens no side channel (S/E).
 * This layer stays THIN: it drives cdb_compile_query + cdb_exec_open/next/close
 * and adds no engine logic (tools/check_no_engine_logic.sh). */

/* Disposes a query's cursor and heap buffers; leaves it CLOSED, struct retained
 * (so a double-close is a guarded no-op, never a use-after-free). Idempotent. */
static void facade_query_dispose(cdb_query *q)
{
    if (q == NULL || q->state == CDB_QS_CLOSED) {
        return;
    }
    if (q->state == CDB_QS_OPEN || q->state == CDB_QS_EOF) {
        (void)cdb_exec_close(&q->cursor);
    }
    free(q->wire);
    q->wire = NULL;
    q->wire_cap = 0;
    q->wire_len = 0;
    free(q->scratch);
    q->scratch = NULL;
    q->scratch_cap = 0;
    free(q->params);
    q->params = NULL;
    q->n_params = 0;
    q->has_current = 0;
    q->state = CDB_QS_CLOSED;
}

/* Maps the internal compile diagnostic to the PUBLIC cdb_query_error WITHOUT
 * exposing the internal layout: a typed status, 1-based position, and the
 * compiler's bounded positional text (never row or parameter data). */
static void facade_map_compile_error(cdb_query_error *err, cdb_status code,
                                     const cdb_compile_error *cerr)
{
    if (err == NULL) {
        return;
    }
    memset(err, 0, sizeof *err);
    err->code = code;
    if (cerr != NULL) {
        err->line = cerr->line;
        err->column = cerr->col;
        /* Bounded copy; message is always NUL-terminated. */
        {
            size_t n = sizeof err->message - 1u;
            size_t i;
            for (i = 0; i < n && cerr->msg[i] != '\0'; i++) {
                err->message[i] = cerr->msg[i];
            }
            err->message[i] = '\0';
        }
    }
}

/* Finds a free or reusable (closed) query slot; reuses the struct in place so a
 * stale pointer stays valid memory. Returns the handle (allocating on a fresh
 * slot) or NULL when the registry is full / allocation fails. */
static cdb_query *facade_query_acquire(cdb_conn *c)
{
    unsigned i;
    cdb_query *q;
    for (i = 0; i < CDB_FACADE_MAX_QUERIES; i++) {
        if (c->queries[i] == NULL) {
            q = malloc(sizeof *q);
            if (q == NULL) {
                return NULL;
            }
            c->queries[i] = q;
            break;
        }
        if (c->queries[i]->state == CDB_QS_CLOSED) {
            q = c->queries[i]; /* reuse in place */
            break;
        }
    }
    if (i == CDB_FACADE_MAX_QUERIES) {
        return NULL; /* registry full: bounded, fail-closed */
    }
    memset(q, 0, sizeof *q);
    q->conn = c;
    return q;
}

cdb_status cdb_conn_query(cdb_conn *c, const char *cmbql, size_t len, cdb_query **out,
                          cdb_query_error *err)
{
    cdb_query *q;
    cdb_compile_error cerr;
    cdb_status st;

    if (err != NULL) {
        memset(err, 0, sizeof *err);
    }
    if (out != NULL) {
        *out = NULL;
    }
    if (c == NULL || !c->open || cmbql == NULL || out == NULL || len == 0) {
        return CDB_E_INVALID_ARG;
    }
    /* Bound the untrusted query text (DoS control, fail-closed). */
    if (len > CDB_FACADE_MAX_QUERY_TEXT) {
        if (err != NULL) {
            err->code = CDB_E_INVALID_ARG;
        }
        return CDB_E_INVALID_ARG;
    }

    q = facade_query_acquire(c);
    if (q == NULL) {
        return CDB_E_OUT_OF_BUDGET;
    }
    q->wire = malloc(CDB_FACADE_QUERY_WIRE_CAP);
    q->scratch = malloc(CDB_FACADE_EXEC_SCRATCH_CAP);
    q->params = malloc(CDB_FACADE_MAX_PARAMS * sizeof *q->params);
    if (q->wire == NULL || q->scratch == NULL || q->params == NULL) {
        /* Fail-closed: free the partial handle's buffers; the struct is retained
         * (CLOSED) by the registry and reclaimed at cdb_conn_close. The cursor is
         * untouched (never opened), so dispose only frees buffers. */
        facade_query_dispose(q);
        return CDB_E_OUT_OF_BUDGET;
    }
    q->wire_cap = CDB_FACADE_QUERY_WIRE_CAP;
    q->scratch_cap = CDB_FACADE_EXEC_SCRATCH_CAP;
    q->n_params = 0;

    /* Compile CMBQL text -> CMBQ wire against this connection's catalog. A parse
     * error is typed and positional; it never executes garbage. */
    memset(&cerr, 0, sizeof cerr);
    st = cdb_compile_query(cmbql, len, cdb_db_catalog(&c->db), q->wire, q->wire_cap, &q->wire_len,
                           &cerr);
    if (st != CDB_OK) {
        facade_map_compile_error(err, st, &cerr);
        facade_query_dispose(q); /* fail-closed: nothing escapes, struct retained */
        return st;
    }

    q->magic = CDB_FACADE_QUERY_MAGIC;
    q->state = CDB_QS_COMPILED;
    q->has_current = 0;
    *out = q;
    return CDB_OK;
}

cdb_status cdb_query_bind(cdb_query *q, uint32_t index, const char *name, size_t name_len,
                          const cdb_value *value)
{
    cdb_eval_param *p;
    if (q == NULL || value == NULL || q->magic != CDB_FACADE_QUERY_MAGIC) {
        return CDB_E_INVALID_ARG;
    }
    if (name == NULL && name_len != 0) {
        return CDB_E_INVALID_ARG;
    }
    if (q->state != CDB_QS_COMPILED) {
        /* Binds only before iteration begins (fail-closed state machine). */
        return CDB_E_STATE;
    }
    if (q->n_params >= CDB_FACADE_MAX_PARAMS) {
        return CDB_E_OUT_OF_BUDGET; /* bounded, fail-closed */
    }
    p = &q->params[q->n_params];
    p->name = name;
    p->name_len = name_len;
    p->index = index;
    p->val = *value; /* typed param, never interpolated into text */
    q->n_params++;
    return CDB_OK;
}

/* Re-encodes a computed scalar value -- one the evaluator produced with no
 * stored encoding (start == NULL and payload == NULL), such as $entry_id or an
 * expression result -- into buf, so cdb_query_column presents it like a stored
 * scalar. Non-scalar values always carry a stored encoding and never reach here;
 * an unhandled type fails closed (the column stays NULL rather than wrong). */
static cdb_status facade_encode_scalar(const cdb_value *v, uint8_t *buf, size_t cap,
                                       cdb_byte_order order, size_t *out_len)
{
    cdb_value_writer w;
    cdb_status s;
    cdb_value_writer_init(&w, buf, cap, order, CDB_DECIMAL_COMPACT);
    switch (v->type) {
    case CDB_TYPE_BOOL:
        s = cdb_value_write_bool(&w, v->as.boolean);
        break;
    case CDB_TYPE_INT:
        s = cdb_value_write_int(&w, v->as.i64);
        break;
    case CDB_TYPE_F64:
        s = cdb_value_write_f64(&w, v->as.f64);
        break;
    case CDB_TYPE_F32:
        s = cdb_value_write_f32(&w, v->as.f32);
        break;
    case CDB_TYPE_TIMESTAMP:
        s = cdb_value_write_timestamp(&w, v->as.ts.precision, v->as.ts.ticks);
        break;
    case CDB_TYPE_REF:
        s = cdb_value_write_ref(&w, v->as.ref.store_id, v->as.ref.entry_id);
        break;
    case CDB_TYPE_DECIMAL:
        s = cdb_value_write_decimal(&w, v->as.decimal.scale, v->as.decimal.unscaled,
                                    v->as.decimal.unscaled_len);
        break;
    default:
        return CDB_E_UNSUPPORTED;
    }
    if (s != CDB_OK) {
        return s;
    }
    *out_len = cdb_value_writer_len(&w);
    return CDB_OK;
}

/* Gives every computed scalar in the current row a stored-style encoding in
 * q->colenc, so cdb_query_column can present it. A value with no payload and no
 * start is one the evaluator produced (e.g. $entry_id); a NULL value stays NULL.
 * The VM works in little-endian, so stored and re-encoded scalars match. */
static void facade_back_computed_scalars(cdb_query *q)
{
    size_t fi;
    for (fi = 0; fi < q->row.n_fields && fi < CDB_EXEC_MAX_FIELDS; fi++) {
        cdb_value *fv = &q->row.fields[fi].val;
        size_t enc_len = 0;
        if (fv->type == CDB_TYPE_NULL || fv->payload != NULL || fv->start != NULL) {
            continue;
        }
        if (facade_encode_scalar(fv, q->colenc + fi * CDB_FACADE_COLENC_SLOT,
                                 CDB_FACADE_COLENC_SLOT, CDB_ORDER_LITTLE, &enc_len)
            == CDB_OK) {
            fv->start = q->colenc + fi * CDB_FACADE_COLENC_SLOT;
            fv->encoded_len = enc_len;
        }
    }
}

cdb_status cdb_query_next(cdb_query *q, int *has_row)
{
    cdb_status st;
    int has = 0;

    if (q == NULL || has_row == NULL || q->magic != CDB_FACADE_QUERY_MAGIC) {
        return CDB_E_INVALID_ARG;
    }
    *has_row = 0;
    if (q->state == CDB_QS_CLOSED || q->state == CDB_QS_ERROR) {
        return CDB_E_STATE;
    }
    if (q->state == CDB_QS_EOF) {
        q->has_current = 0;
        return CDB_OK; /* stable EOF */
    }
    if (q->state == CDB_QS_COMPILED) {
        /* Test-only chaos lever: force an open failure to prove the fail-closed,
         * leak-free path (ADR-0018 AC9). Never set in production. */
        if (getenv("CDB_FACADE_QUERY_OPEN_FAIL") != NULL) {
            q->state = CDB_QS_ERROR;
            return CDB_E_IO;
        }
        st = cdb_exec_open(&q->cursor, &q->conn->db, q->wire, q->wire_len, q->params, q->n_params,
                           q->scratch, q->scratch_cap);
        if (st != CDB_OK) {
            q->state = CDB_QS_ERROR;
            return st;
        }
        q->state = CDB_QS_OPEN;
    }

    st = cdb_exec_next(&q->cursor, &q->row, &has);
    if (st != CDB_OK) {
        q->state = CDB_QS_ERROR;
        q->has_current = 0;
        return st;
    }
    if (!has) {
        q->state = CDB_QS_EOF;
        q->has_current = 0;
        *has_row = 0;
        return CDB_OK;
    }
    q->has_current = 1;
    facade_back_computed_scalars(q);
    *has_row = 1;
    return CDB_OK;
}

size_t cdb_query_column_count(const cdb_query *q)
{
    if (q == NULL || q->magic != CDB_FACADE_QUERY_MAGIC || !q->has_current) {
        return 0;
    }
    return q->row.n_fields;
}

cdb_status cdb_query_column(const cdb_query *q, size_t i, cdb_value_type *kind, const void **data,
                            size_t *len)
{
    const cdb_value *v;
    const void *bytes;
    size_t nbytes;

    if (q == NULL || q->magic != CDB_FACADE_QUERY_MAGIC) {
        return CDB_E_INVALID_ARG;
    }
    if (!q->has_current) {
        return CDB_E_STATE;
    }
    if (i >= q->row.n_fields) {
        return CDB_E_NOT_FOUND;
    }
    v = &q->row.fields[i].val;

    /* Typed, borrowed view - no internal row/field struct crosses the boundary.
     * Variable-size types expose their decoded payload; fixed scalars expose the
     * whole encoded value (decodable with cdb_value_read). Borrow valid until the
     * next cdb_query_next / cdb_query_close. */
    if (v->payload != NULL) {
        bytes = v->payload;
        nbytes = v->payload_len;
    } else {
        bytes = v->start;
        nbytes = v->encoded_len;
    }
    /* Test-only chaos lever: mis-map the column view (drop its last byte) so the
     * round-trip value/length asserts go red (ADR-0018 red->green). Truncation
     * only, never an over-read. Never set in production. */
    if (nbytes > 0 && getenv("CDB_FACADE_QUERY_CHAOS") != NULL) {
        nbytes -= 1u;
    }
    if (kind != NULL) {
        *kind = v->type;
    }
    if (data != NULL) {
        *data = bytes;
    }
    if (len != NULL) {
        *len = nbytes;
    }
    return CDB_OK;
}

cdb_status cdb_query_close(cdb_query *q)
{
    if (q == NULL || q->magic != CDB_FACADE_QUERY_MAGIC || q->state == CDB_QS_CLOSED) {
        return CDB_E_INVALID_ARG; /* guarded double-close: no use-after-free */
    }
    facade_query_dispose(q); /* struct retained by the conn registry */
    return CDB_OK;
}

/* ----------------------------------------------------- authoring (F2)
 *
 * The write/DDL path (ADR-0039) is the second untrusted-input boundary - the same
 * STRIDE profile as the F1 query path. Caller CMBQL text and parameter values
 * cross from a possibly hostile external consumer into the engine. Mitigations
 * enforced here:
 *   - the statement is COMPILED (cdb_compile_proc), never string-built into an
 *     engine call, so a malformed statement returns a typed, positional error and
 *     never executes (T/injection);
 *   - user data is bound as TYPED parameters, never interpolated into text
 *     (T/injection);
 *   - every caller-influenced size is bounded, fail-closed - text length, the
 *     bytecode buffer, the parameter count, and a proc-VM instruction budget
 *     (D/DoS);
 *   - the write runs on the connection's own cdb_db, inheriting its access and
 *     at-rest crypto - the facade opens no side channel (S/E);
 *   - on ANY error every byte the facade allocated is freed and the typed status
 *     is returned; no partial facade state escapes (fail-closed, owner-bound).
 * This layer stays THIN: it drives cdb_compile_proc + cdb_proc_vm_init/exec and
 * the typed-create engine entry points, and adds no engine logic
 * (tools/check_no_engine_logic.sh). */

cdb_status cdb_conn_exec(cdb_conn *c, const char *cmbql, size_t len, const cdb_value *params,
                         size_t n_params, cdb_query_error *err)
{
    cdb_compile_error cerr;
    cdb_proc_vm *vm;
    uint8_t *bc;
    size_t bc_len = 0;
    cdb_value ret;
    cdb_status st;

    if (err != NULL) {
        memset(err, 0, sizeof *err);
    }
    if (c == NULL || !c->open || cmbql == NULL || len == 0) {
        return CDB_E_INVALID_ARG;
    }
    /* Bound the untrusted statement text (DoS control, fail-closed). */
    if (len > CDB_FACADE_MAX_EXEC_TEXT) {
        if (err != NULL) {
            err->code = CDB_E_INVALID_ARG;
        }
        return CDB_E_INVALID_ARG;
    }
    if (n_params > CDB_FACADE_MAX_PARAMS || (params == NULL && n_params != 0)) {
        return CDB_E_INVALID_ARG; /* bounded, fail-closed */
    }

    bc = malloc(CDB_FACADE_PROC_BC_CAP);
    vm = malloc(sizeof *vm); /* the proc VM is large; heap it, never the core stack */
    if (bc == NULL || vm == NULL) {
        free(bc);
        free(vm);
        return CDB_E_OUT_OF_BUDGET;
    }

    /* Compile CMBQL text -> CMBP bytecode against this connection's catalog. A
     * parse error is typed and positional; it never executes garbage. */
    memset(&cerr, 0, sizeof cerr);
    st = cdb_compile_proc(cmbql, len, cdb_db_catalog(&c->db), bc, CDB_FACADE_PROC_BC_CAP, &bc_len,
                          &cerr);
    if (st != CDB_OK) {
        facade_map_compile_error(err, st, &cerr);
        free(bc);
        free(vm);
        return st;
    }

    /* Test-only chaos lever: a VALID statement compiles, but the mutation is
     * skipped - so a later read-back assert goes red, proving test_facade_exec
     * actually exercises the write (ADR-0039 red->green). Surgical: it does not
     * make a malformed statement falsely succeed (compile already ran). Never set
     * in production. */
    if (getenv("CDB_FACADE_EXEC_CHAOS") != NULL) {
        free(bc);
        free(vm);
        return CDB_OK;
    }

    /* Run on the connection's own database, little-endian (the VM working order;
     * on-disk byte order is handled at the pager, not the VM), under a bounded
     * instruction budget. Status-only: the RETURN value is not exposed - a caller
     * reads back a generated id or row with cdb_conn_query. */
    memset(&ret, 0, sizeof ret);
    cdb_proc_vm_init(vm, &c->db, CDB_ORDER_LITTLE, params, (uint8_t)n_params,
                     CDB_FACADE_PROC_BUDGET);
    st = cdb_proc_exec(vm, bc, bc_len, &ret);
    /* A mutation's logical failure (an unknown column, a duplicate, a schema
     * violation) is surfaced in-band: the VM rolls it back, leaves the status in
     * the mutation's register and continues, so proc_exec returns CDB_OK (see
     * proc_mutation). A bare statement never RETURNs that register, so fail
     * closed off the VM's recorded last-mutation error instead. */
    if (st == CDB_OK && vm->last_mut_err != CDB_OK) {
        st = vm->last_mut_err;
    }
    (void)ret;

    free(vm);
    free(bc);
    return st;
}

cdb_status cdb_conn_create_table(cdb_conn *c, const char *name, size_t len,
                                 const cdb_conn_table_def *def, uint64_t *store)
{
    cdb_table_column cols[CDB_FACADE_MAX_COLUMNS];
    cdb_table_def idef;
    unsigned i;

    if (store != NULL) {
        *store = 0;
    }
    if (c == NULL || !c->open || name == NULL || len == 0 || def == NULL ||
        def->columns == NULL || store == NULL || def->ncolumns == 0) {
        return CDB_E_INVALID_ARG;
    }
    if (def->ncolumns > CDB_FACADE_MAX_COLUMNS) {
        return CDB_E_INVALID_ARG; /* bounded, fail-closed */
    }
    if (def->npk != 0 && def->primary_key == NULL) {
        return CDB_E_INVALID_ARG;
    }
    for (i = 0; i < def->npk; i++) {
        if (def->primary_key[i] >= def->ncolumns) {
            return CDB_E_INVALID_ARG; /* a primary-key position out of range */
        }
    }

    /* Map the public mirror columns to the internal shape (bounded copy). */
    for (i = 0; i < def->ncolumns; i++) {
        cols[i].name = def->columns[i].name;
        cols[i].name_len = def->columns[i].name_len;
        cols[i].type = def->columns[i].type;
        cols[i].not_null = def->columns[i].not_null;
        cols[i].default_value = def->columns[i].default_value;
        cols[i].default_len = def->columns[i].default_len;
    }

    memset(&idef, 0, sizeof idef);
    idef.columns = cols;
    idef.ncolumns = def->ncolumns;
    idef.primary_key = def->primary_key;
    idef.npk = def->npk;
    idef.keep = def->keep;
    if (def->layout == CDB_CONN_TABLE_LAYOUT_ROW) {
        idef.layout = CDB_TABLE_LAYOUT_ROW;
    } else if (def->layout == CDB_CONN_TABLE_LAYOUT_COLUMN) {
        idef.layout = CDB_TABLE_LAYOUT_COLUMN;
    } else {
        return CDB_E_INVALID_ARG; /* unknown layout: fail-closed */
    }
    idef.group_rows = def->group_rows;
    idef.chunk_cap = def->chunk_cap;

    /* Commits immediately; the engine rejects being inside a transaction. */
    return cdb_table_create(&c->db, name, len, &idef, store);
}

cdb_status cdb_conn_create_vector(cdb_conn *c, const char *name, size_t len,
                                  const cdb_conn_vec_config *cfg, uint64_t *id)
{
    cdb_vec_config icfg;
    unsigned measure;

    if (id != NULL) {
        *id = 0;
    }
    if (c == NULL || !c->open || name == NULL || len == 0 || cfg == NULL || id == NULL) {
        return CDB_E_INVALID_ARG;
    }
    if (cfg->dims == 0u || cfg->dims > CDB_VEC_MAX_DIMS) {
        return CDB_E_INVALID_ARG; /* bounded, fail-closed */
    }
    switch (cfg->measure) {
    case CDB_CONN_VEC_BASE:
        measure = CDB_VEC_BASE;
        break;
    case CDB_CONN_VEC_COSINE:
        measure = CDB_VEC_COSINE;
        break;
    case CDB_CONN_VEC_DOT:
        measure = CDB_VEC_DOT;
        break;
    case CDB_CONN_VEC_EUCLIDEAN:
        measure = CDB_VEC_EUCLIDEAN;
        break;
    case CDB_CONN_VEC_HAMMING:
        measure = CDB_VEC_HAMMING;
        break;
    default:
        return CDB_E_INVALID_ARG; /* unknown measure: fail-closed */
    }

    memset(&icfg, 0, sizeof icfg);
    icfg.elem = cfg->elem;
    icfg.dims = cfg->dims;
    icfg.measure = measure;
    icfg.model = cfg->model;
    icfg.model_len = cfg->model_len;
    icfg.model_version = cfg->model_version;
    icfg.model_version_len = cfg->model_version_len;

    /* Commits immediately; the engine rejects being inside a transaction. */
    return cdb_vec_create(&c->db, name, len, &icfg, id);
}

cdb_status cdb_conn_create_link_type(cdb_conn *c, const char *name, size_t len,
                                     cdb_conn_link_cardinality card, int enforced,
                                     cdb_conn_link_on_delete on_delete, uint64_t *type)
{
    unsigned icard;
    unsigned iondelete;

    if (type != NULL) {
        *type = 0;
    }
    if (c == NULL || !c->open || name == NULL || len == 0 || type == NULL) {
        return CDB_E_INVALID_ARG;
    }
    if (enforced != 0 && enforced != 1) {
        return CDB_E_INVALID_ARG; /* bounded, fail-closed */
    }
    switch (card) {
    case CDB_CONN_LINK_CARD_1_1:
        icard = CDB_CARD_1_1;
        break;
    case CDB_CONN_LINK_CARD_1_N:
        icard = CDB_CARD_1_N;
        break;
    case CDB_CONN_LINK_CARD_N_M:
        icard = CDB_CARD_N_M;
        break;
    default:
        return CDB_E_INVALID_ARG; /* unknown cardinality: fail-closed */
    }
    switch (on_delete) {
    case CDB_CONN_LINK_ON_DELETE_TOMBSTONE:
        iondelete = CDB_LINK_ON_DELETE_TOMBSTONE;
        break;
    case CDB_CONN_LINK_ON_DELETE_CASCADE:
        iondelete = CDB_LINK_ON_DELETE_CASCADE;
        break;
    case CDB_CONN_LINK_ON_DELETE_REFUSE:
        iondelete = CDB_LINK_ON_DELETE_REFUSE;
        break;
    default:
        return CDB_E_INVALID_ARG; /* unknown on-delete policy: fail-closed */
    }

    /* Takes the db lock and commits immediately (catalog write); the engine
     * rejects being inside a transaction. */
    return cdb_link_define_type(&c->db, name, len, icard, enforced, iondelete, type);
}

cdb_status cdb_conn_link_type_id(cdb_conn *c, const char *name, size_t len, uint64_t *type)
{
    cdb_status st;
    int found = 0;

    if (type != NULL) {
        *type = 0;
    }
    if (c == NULL || !c->open || name == NULL || len == 0 || type == NULL) {
        return CDB_E_INVALID_ARG;
    }

    st = cdb_link_find_type(&c->db, name, len, type, &found);
    if (st != CDB_OK) {
        *type = 0;
        return st;
    }
    if (!found) {
        *type = 0;
        return CDB_E_NOT_FOUND; /* fail-closed: no such type */
    }
    return CDB_OK;
}

/* Compile-time mirror checks: the public field bound and late-mode values must
 * track the engine's. */
typedef char cdb_conn_ts_maxfields_mirror[(CDB_CONN_TS_MAX_FIELDS == CDB_TS_MAX_FIELDS) ? 1 : -1];
typedef char cdb_conn_ts_late_mirror[((int)CDB_CONN_TS_LATE_ACCEPT == (int)CDB_TS_LATE_ACCEPT
                                       && (int)CDB_CONN_TS_LATE_WITHIN == (int)CDB_TS_LATE_WITHIN
                                       && (int)CDB_CONN_TS_LATE_REJECT == (int)CDB_TS_LATE_REJECT
                                       && (int)CDB_CONN_TS_LATE_HOLD == (int)CDB_TS_LATE_HOLD)
                                          ? 1
                                          : -1];

cdb_status cdb_conn_create_ts_store(cdb_conn *c, const char *name, size_t len,
                                    cdb_conn_ts_late_mode late_mode, int64_t lateness,
                                    uint64_t *store)
{
    if (store != NULL) {
        *store = 0;
    }
    if (c == NULL || !c->open || name == NULL || len == 0 || store == NULL) {
        return CDB_E_INVALID_ARG;
    }
    switch (late_mode) {
    case CDB_CONN_TS_LATE_ACCEPT:
    case CDB_CONN_TS_LATE_WITHIN:
    case CDB_CONN_TS_LATE_REJECT:
    case CDB_CONN_TS_LATE_HOLD:
        break;
    default:
        return CDB_E_INVALID_ARG; /* unknown late mode: fail-closed */
    }

    /* Takes the db lock and commits immediately; the engine rejects being inside
     * a transaction. The mirror assert above lets the enum map 1:1. */
    return cdb_ts_create(&c->db, name, len, (unsigned)late_mode, lateness, store);
}

cdb_status cdb_conn_create_ts_series(cdb_conn *c, const char *store, size_t store_len,
                                     const char *name, size_t name_len,
                                     const cdb_conn_ts_config *cfg, uint64_t *series)
{
    cdb_ts_def def;
    uint64_t store_id = 0;
    int found = 0, created = 0;
    cdb_status st;
    uint16_t i;

    if (series != NULL) {
        *series = 0;
    }
    if (c == NULL || !c->open || store == NULL || store_len == 0 || name == NULL
        || name_len == 0 || cfg == NULL || series == NULL) {
        return CDB_E_INVALID_ARG;
    }
    if (cfg->nfields == 0u || cfg->nfields > CDB_TS_MAX_FIELDS) {
        return CDB_E_INVALID_ARG; /* bounded, fail-closed */
    }
    if (cfg->precision > CDB_TS_NANOS) {
        return CDB_E_INVALID_ARG; /* unknown precision: fail-closed */
    }

    st = cdb_db_find_store(&c->db, store, store_len, &store_id, &found);
    if (st != CDB_OK) {
        return st;
    }
    if (!found) {
        return CDB_E_NOT_FOUND; /* fail-closed: no such store */
    }

    memset(&def, 0, sizeof def);
    def.precision = cfg->precision;
    def.window = cfg->window;
    def.change_of_value = cfg->change_of_value;
    def.nfields = cfg->nfields;
    for (i = 0; i < cfg->nfields; i++) {
        def.fields[i].id = cfg->fields[i].id;
        def.fields[i].type = cfg->fields[i].type;
    }

    /* cdb_ts_series creates the series inside a transaction (and takes the db
     * lock itself). Hold the lock across begin+series+commit so the whole run is
     * atomic against other sessions; the re-entrant lock makes the inner takes
     * no-ops, honoring the whole-call-under-lock rule. */
    cdb_db_lock(&c->db);
    st = cdb_tx_begin(&c->db, CDB_DURABILITY_DEFAULT);
    if (st == CDB_OK) {
        st = cdb_ts_series(&c->db, store_id, name, name_len, NULL, 0, &def, series, &created);
        if (st == CDB_OK) {
            st = cdb_tx_commit(&c->db);
        } else {
            cdb_tx_abort(&c->db);
        }
    }
    cdb_db_unlock(&c->db);
    (void)created;
    if (st != CDB_OK) {
        *series = 0;
    }
    return st;
}

/* ------------------------------------------------------------- enclaves (#203)
 *
 * Thin pass-throughs to the engine's enclave API (cdb_db_create_enclave /
 * _open_enclave / _create_store_in_enclave), which each take the database's
 * re-entrant lock internally -- so, like cdb_conn_create_vector, no extra lock or
 * transaction here. All require a master key provisioned at open; without it the
 * engine fails closed (CDB_E_SECURITY). */

cdb_status cdb_conn_create_enclave(cdb_conn *c, const char *key_ref, size_t key_ref_len,
                                   uint64_t rotate_interval, uint32_t rotate_overdue,
                                   uint64_t *out)
{
    if (out != NULL) {
        *out = 0;
    }
    if (c == NULL || !c->open || key_ref == NULL || key_ref_len == 0u || out == NULL) {
        return CDB_E_INVALID_ARG;
    }
    /* key_ref is a C string in the engine API; an embedded NUL inside the stated
     * length is a malformed argument (fail-closed). The engine bounds the length
     * (CDB_ENCLAVE_KEYREF_MAX). */
    if (memchr(key_ref, '\0', key_ref_len) != NULL) {
        return CDB_E_INVALID_ARG;
    }
    /* Allow-list env:// (ADR-0049), as for the master key: the file:// dev provider
     * and any other scheme are rejected fail-closed. key_ref_len >= 6 makes the
     * 6-byte compare in-bounds without relying on the caller's NUL. */
    if (key_ref_len < 6u || memcmp(key_ref, "env://", 6u) != 0) {
        return CDB_E_SECURITY;
    }
    return cdb_db_create_enclave(&c->db, key_ref, rotate_interval, rotate_overdue, out);
}

cdb_status cdb_conn_open_enclave(cdb_conn *c, uint64_t enclave_id)
{
    if (c == NULL || !c->open) {
        return CDB_E_INVALID_ARG;
    }
    return cdb_db_open_enclave(&c->db, enclave_id);
}

cdb_status cdb_conn_create_enclave_store(cdb_conn *c, const char *name, size_t len,
                                         uint64_t enclave_id, uint64_t *id)
{
    if (id != NULL) {
        *id = 0;
    }
    if (c == NULL || !c->open || name == NULL || len == 0u || id == NULL) {
        return CDB_E_INVALID_ARG;
    }
    /* Document model only this slice; the engine refuses any other (CDB_E_UNSUPPORTED)
     * rather than write it partly in the clear. */
    return cdb_db_create_store_in_enclave(&c->db, name, len, CDB_MODEL_DOCUMENT, enclave_id, id);
}
