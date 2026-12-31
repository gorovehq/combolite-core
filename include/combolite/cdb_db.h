/* Public consumer-API facade for db-combolite (ADR-0016, ADR-0017).
 *
 * THE versioned, opaque C ABI external applications pin to embed combolite
 * without reaching into src/ internals. In-tree siblings keep direct-src
 * consumption (ADR-0012); this header is strictly for external consumers.
 *
 * Scope at F0 (ADR-0017): environment, open/close, transaction bracketing,
 * and the ABI version contract.
 * Scope at F1 (ADR-0018): CMBQL query submission (compiled, never string-built),
 * typed parameter binding, caller-driven streaming row iteration, and typed
 * public column access - all over the same opaque, versioned boundary. No
 * internal engine row, cursor, compile-diagnostic or parameter type crosses it;
 * only the opaque cdb_query handle, the public cdb_query_error, and the public
 * cdb_value column surface do.
 * Scope at F2 (ADR-0039): the authoring surface - CMBQL writes and DDL submitted
 * as compiled text (cdb_conn_exec), and the two typed-create shapes that have no
 * CMBQL grammar (cdb_conn_create_table, cdb_conn_create_vector) via PUBLIC mirror
 * config structs. The internal table/vector definition and the write/compile
 * machinery stay in the facade .c; only the public mirrors and typed parameters
 * cross the boundary. Any further engine surface is F3+ and NOT here.
 *
 * Boundary contract (fail-closed, enforced by tools/check_opaque_boundary.sh):
 *   - this header includes ONLY other public combolite/ headers, never a
 *     private engine header, and names no private engine type;
 *   - cdb_conn is an opaque, incomplete type here - its definition lives only
 *     in the facade translation unit (src/cdb_db_facade.c);
 *   - every function returns a typed cdb_status; output params are meaningful
 *     only on CDB_OK. */
#ifndef COMBOLITE_CDB_DB_H
#define COMBOLITE_CDB_DB_H

#include <stddef.h>
#include <stdint.h>

#include "combolite/cdb_common.h"
#include "combolite/cdb_env.h"
#include "combolite/cdb_value.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ----------------------------------------------------------- ABI version */

/* Semantic version of this ABI. Consumers pin it; within a major, changes are
 * additive-only. The combined CDB_ABI_VERSION is a single integer for compile-
 * time comparisons (e.g. #if CDB_ABI_VERSION >= 10100). Pair it with the
 * runtime cdb_abi_version() below to detect a compile-vs-link skew. */
#define CDB_ABI_VERSION_MAJOR 0
/* MINOR bumped 3 -> 4 for the additive link-type authoring surface (ADR-0044,
 * db-combolite#194): cdb_conn_create_link_type / cdb_conn_link_type_id plus their
 * public mirror enums are new symbols only; every prior symbol, signature and
 * struct is byte-for-byte unchanged, so the change is additive within major 0.
 * (2 -> 3 was the F2 authoring surface, ADR-0039; 1 -> 2 the F1 query surface,
 * ADR-0018.) */
#define CDB_ABI_VERSION_MINOR 4
#define CDB_ABI_VERSION_PATCH 0
#define CDB_ABI_VERSION \
    ((CDB_ABI_VERSION_MAJOR * 10000) + (CDB_ABI_VERSION_MINOR * 100) + CDB_ABI_VERSION_PATCH)

/* The ABI version of the LINKED library, as the string "MAJOR.MINOR.PATCH"
 * (e.g. "0.1.0"). Compare against the CDB_ABI_VERSION_* macros the consumer
 * compiled with to catch a header/library mismatch at startup. The returned
 * string is static storage: do not free or modify it. */
const char *cdb_abi_version(void);

/* ----------------------------------------------------------- open config */

/* Durability for a transaction or the connection default (public mirror of the
 * engine's levels; maps 1:1 without exposing the internal type). */
typedef enum cdb_conn_durability {
    CDB_CONN_DURABILITY_DEFAULT = 0, /* use the connection / database setting */
    CDB_CONN_DURABILITY_FULL,        /* acknowledged after the commit barrier */
    CDB_CONN_DURABILITY_NORMAL,      /* barriers every N commits */
    CDB_CONN_DURABILITY_OFF          /* barriers only at reconciliation */
} cdb_conn_durability;

/* Minimal open configuration. Every field zero-initialized takes a safe
 * default, so `cdb_conn_config cfg = {0};` is a valid, conservative config.
 * The facade sizes and owns every engine buffer internally; this struct does
 * NOT expose the internal engine configuration layout, so that layout stays
 * free to evolve without breaking the ABI (ADR-0017). */
typedef struct cdb_conn_config {
    unsigned create;                /* nonzero: create the database if absent */
    unsigned page_log2;             /* page-size class; 0 => default, else bounded 9..16 */
    cdb_conn_durability durability; /* default level; 0 => DEFAULT */
    unsigned max_open_stores;       /* cap on concurrently open stores; 0 => a default */
    size_t max_record_bytes;        /* largest record payload; 0 => a default */
    /* Enclave key provisioning (spec 12.3, db-combolite#203). When non-NULL, the
     * database's master key is resolved from this URI at open, enabling enclave
     * authoring (cdb_conn_create_enclave / _open_enclave). Use the built-in env
     * provider ("env://VAR", where VAR holds the hex key) for development; a
     * KMS/vault provider needs the C-API key_provider hook, which the facade does
     * not expose. The facade copies the string (the caller need not keep it), and
     * selects AES-256-GCM at rest. SECURITY: pass a URI that references a secret
     * -- never an inlined key; keep real keys out of argv, env dumps and logs.
     * Added last so bindings that mirror the earlier fields keep their offsets. */
    const char *master_key_uri;
} cdb_conn_config;

/* ------------------------------------------------------------- lifecycle */

/* An opaque connection to one database. Allocated by cdb_conn_open, released
 * by cdb_conn_close. The definition is private to the facade; consumers hold
 * only the pointer. */
typedef struct cdb_conn cdb_conn;

/* Opens (or, when cfg->create is set, creates then opens) the database at
 * `base` and allocates a connection into *out. On success *out is a live
 * handle and the return is CDB_OK. On ANY failure *out is left NULL, every
 * byte the facade allocated is released, and the typed cdb_status is returned
 * (fail-closed, owner-bound: no half-built handle ever escapes).
 *
 * env must be a valid environment whose ctx outlives the connection (it is
 * copied by value, but its ctx is consumer-owned). `base` is handed to the
 * engine, which enforces its own path-length bound.
 *
 * CDB_E_INVALID_ARG: out, env or base is NULL, or page_log2 is out of range.
 * CDB_E_OUT_OF_BUDGET: a required allocation failed, or the config asked for
 * more than the facade will provision. Other codes propagate from the engine
 * (e.g. CDB_E_NOT_FOUND when the database is absent and cfg->create is 0). */
cdb_status cdb_conn_open(cdb_conn **out, const cdb_env *env, const char *base,
                         const cdb_conn_config *cfg);

/* Closes the connection and frees it. Returns CDB_OK on a clean close, or the
 * engine's status if the final reconciliation reported one (the handle is
 * still freed). cdb_conn_close(NULL) is a safe no-op returning
 * CDB_E_INVALID_ARG. After a successful close the handle is invalid; null your
 * pointer and do not reuse it (double-close on a live pointer is a use-after-
 * free in the consumer, exactly as with fclose). */
cdb_status cdb_conn_close(cdb_conn *c);

/* --------------------------------------------------------- transactions */

/* Begin / commit / abort a transaction. Thin pass-throughs to the engine; the
 * engine's cdb_status is returned unchanged. One transaction at a time per
 * connection. A NULL connection, or an unknown durability, gives
 * CDB_E_INVALID_ARG. */
cdb_status cdb_conn_tx_begin(cdb_conn *c, cdb_conn_durability durability);
cdb_status cdb_conn_tx_commit(cdb_conn *c);
cdb_status cdb_conn_tx_abort(cdb_conn *c);

/* ----------------------------------------------------- CMBQL query (F1) */

/* An opaque, compiled-and-executing query. Allocated by cdb_conn_query, released
 * by cdb_query_close. It owns the compiled wire plan, the streaming cursor, the
 * bound parameters and exactly one row of result at a time (no full-result-set
 * materialization). The definition is private to the facade; consumers hold only
 * the pointer. A query does not outlive its connection: cdb_conn_close releases
 * any query still open on the connection. */
typedef struct cdb_query cdb_query;

/* Bytes (including the NUL) of a cdb_query_error diagnostic message. */
#define CDB_QUERY_ERR_MSG_CAP 128u

/* A public compile/submit diagnostic. It maps the engine's internal compile
 * error WITHOUT exposing that layout: a typed status, a 1-based line/column
 * position (0 when not applicable), and a bounded, NUL-terminated message. The
 * message carries ONLY the compiler's positional text - never row data, bound
 * parameter values, or any secret. A zeroed struct is a valid "no error" state. */
typedef struct cdb_query_error {
    cdb_status code;                     /* the typed compile/open status */
    uint32_t line;                       /* 1-based source line; 0 if unknown */
    uint32_t column;                     /* 1-based source column; 0 if unknown */
    char message[CDB_QUERY_ERR_MSG_CAP]; /* bounded, NUL-terminated diagnostic */
} cdb_query_error;

/* Submits a CMBQL query. The text is COMPILED against the connection's catalog
 * into a facade-owned wire plan (it is never string-built into an engine call);
 * a malformed query is rejected with a typed error and never executes. On
 * success *out is a live query handle in the COMPILED state and CDB_OK is
 * returned; bind parameters (cdb_query_bind) then iterate (cdb_query_next).
 *
 * Fail-closed and owner-bound: on ANY error *out is left NULL, every byte the
 * facade allocated is released, and the typed status is returned - no half-built
 * handle escapes. When err is non-NULL it is filled on a compile error (and
 * zeroed on success); pass NULL to ignore the diagnostic.
 *
 * CDB_E_INVALID_ARG: c, cmbql or out is NULL, len is 0, or len exceeds the
 * facade's query-text bound (a DoS control). CDB_E_OUT_OF_BUDGET: an allocation
 * failed or the connection's query table is full. Other codes (and *err)
 * propagate from the compiler on a malformed query. */
cdb_status cdb_conn_query(cdb_conn *c, const char *cmbql, size_t len, cdb_query **out,
                          cdb_query_error *err);

/* Binds one typed parameter to a query placeholder BEFORE iteration begins (the
 * query must be in the COMPILED state - calling after the first cdb_query_next
 * returns CDB_E_STATE). User data is bound as a TYPED parameter, never
 * interpolated into query text, so an external caller cannot inject CMBQL. index
 * is the 0-based placeholder ($0, $1, ...); name (with name_len) binds a named
 * placeholder, or pass NULL/0 for index-only. value is the public cdb_value to
 * bind (build it with the public cdb_value writer + cdb_value_read, or populate
 * a scalar directly); its bytes are copied into the query, but for variable-size
 * values (strings, blobs, ...) the referenced payload must outlive the query.
 *
 * CDB_E_INVALID_ARG: q or value is NULL, or name is NULL with a nonzero name_len.
 * CDB_E_STATE: the query already began iterating. CDB_E_OUT_OF_BUDGET: the
 * query's parameter table is full (a DoS bound). */
cdb_status cdb_query_bind(cdb_query *q, uint32_t index, const char *name, size_t name_len,
                          const cdb_value *value);

/* Advances the result stream by one row. On the first call the cursor is opened
 * lazily (so binds can precede it). On CDB_OK, *has_row is 1 when a row is now
 * current (read it with the column accessors below) or 0 at end-of-stream. One
 * row is held at a time - the facade never buffers the whole result set.
 *
 * CDB_E_INVALID_ARG: q or has_row is NULL. CDB_E_STATE: the query is closed.
 * Other codes propagate from the executor (and leave *has_row 0). */
cdb_status cdb_query_next(cdb_query *q, int *has_row);

/* Number of columns in the current row (valid only after cdb_query_next set
 * *has_row to 1). Returns 0 if q is NULL or no row is current. */
size_t cdb_query_column_count(const cdb_query *q);

/* Reads column i of the current row as a typed, borrowed value. On CDB_OK:
 *   *kind is the public value type (CDB_TYPE_*);
 *   *data / *len are a borrowed view of the value's bytes - for variable-size
 *     types (string, binary, ...) the decoded payload; for fixed scalars the
 *     whole encoded value, decodable with cdb_value_read. The borrow is valid
 *     only until the next cdb_query_next or cdb_query_close; copy it out before
 *     advancing or closing. No internal row/field struct crosses this boundary.
 * A NULL out-pointer among kind/data/len is simply not written.
 *
 * CDB_E_INVALID_ARG: q is NULL. CDB_E_STATE: no row is current (EOF or not yet
 * advanced). CDB_E_NOT_FOUND: i is past the last column. */
cdb_status cdb_query_column(const cdb_query *q, size_t i, cdb_value_type *kind, const void **data,
                            size_t *len);

/* Closes a query: the streaming cursor is closed and the wire/scratch/parameter
 * buffers and the handle are freed; the handle is unlinked from its connection.
 * A double close is guarded (returns CDB_E_INVALID_ARG, never a use-after-free).
 * cdb_query_close(NULL) is a safe no-op returning CDB_E_INVALID_ARG. */
cdb_status cdb_query_close(cdb_query *q);

/* ----------------------------------------------------- authoring (F2) */

/* F2 (ADR-0039) adds the authoring surface over the same opaque, fail-closed,
 * bounded boundary: CMBQL writes and DDL as compiled text (cdb_conn_exec), and
 * two typed-create shapes that have no CMBQL grammar (cdb_conn_create_table,
 * cdb_conn_create_vector) via the PUBLIC mirror config structs below. No internal
 * engine definition or write/compile type crosses this boundary. */

/* Submits a CMBQL statement that WRITES or performs DDL - INSERT / UPDATE /
 * DELETE / LINK / UNLINK / APPEND, and CREATE STORE / SERIES / ENCLAVE KEY /
 * LINK TYPE / GRANT. The text is COMPILED against the connection's catalog and
 * run on the connection's own database (it is never string-built into an engine
 * call), so a malformed statement is rejected with a typed, positional error and
 * never executes. This call is STATUS-ONLY: it returns no rows and no result
 * value - to read a generated id or a written row, run cdb_conn_query afterwards.
 *
 * params (with n_params) binds typed placeholders ($0, $1, ...): user data is
 * bound as TYPED cdb_value parameters, never interpolated into the text, so a
 * caller cannot inject CMBQL. Build each value with the public cdb_value writer
 * in LITTLE-endian (CDB_ORDER_LITTLE); for variable-size values the referenced
 * payload must outlive the call. Pass NULL/0 for no parameters.
 *
 * Atomicity is the caller's: wrap several statements in cdb_conn_tx_begin /
 * cdb_conn_tx_commit for all-or-nothing. Otherwise each data mutation autocommits.
 * A DDL statement (CREATE ...) commits immediately and MUST NOT be run inside an
 * open transaction.
 *
 * Fail-closed and owner-bound: on ANY error every byte the facade allocated is
 * released and the typed status is returned; no partial facade state escapes.
 * When err is non-NULL it is filled on a compile error (and zeroed on success);
 * pass NULL to ignore the diagnostic.
 *
 * CDB_E_INVALID_ARG: c or cmbql is NULL, len is 0, len exceeds the facade's
 * exec-text bound (a DoS control), n_params exceeds the facade's parameter bound,
 * or params is NULL with a nonzero n_params. CDB_E_OUT_OF_BUDGET: an allocation
 * failed or the instruction budget was exceeded. Other codes (and *err) propagate
 * from the compiler on a malformed statement, or from the executor at runtime. */
cdb_status cdb_conn_exec(cdb_conn *c, const char *cmbql, size_t len, const cdb_value *params,
                         size_t n_params, cdb_query_error *err);

/* Row vs. column physical layout for a typed table (public mirror; maps 1:1 to
 * the engine's layout without exposing its type). */
typedef enum cdb_conn_table_layout {
    CDB_CONN_TABLE_LAYOUT_ROW = 0,   /* row-oriented (default) */
    CDB_CONN_TABLE_LAYOUT_COLUMN = 1 /* column-oriented */
} cdb_conn_table_layout;

/* One typed column of a table (public mirror of the engine's column shape; every
 * field is public or primitive, so the ABI is stable while the engine layout is
 * free to evolve). */
typedef struct cdb_conn_column {
    const char *name;
    size_t name_len;
    cdb_value_type type;          /* a concrete CDB_TYPE_*, not NULL or UNKNOWN */
    int not_null;                 /* nonzero: reject a NULL in this column */
    const uint8_t *default_value; /* one encoded value of `type`, or NULL for none */
    size_t default_len;
} cdb_conn_column;

/* A typed table definition (public mirror). Primary-key columns become not-null.
 * A zeroed struct with columns/ncolumns set is a valid row-layout, history-on,
 * no-primary-key table. */
typedef struct cdb_conn_table_def {
    const cdb_conn_column *columns;
    unsigned ncolumns;
    const unsigned *primary_key; /* positions in columns[]; NULL/0 for none */
    unsigned npk;
    uint32_t keep;               /* 0: keep every revision; N: keep the last N */
    cdb_conn_table_layout layout;
    uint32_t group_rows;         /* column-layout tuning; 0: a default */
    uint32_t chunk_cap;          /* 0: a default; also the largest row the table takes */
} cdb_conn_table_def;

/* Creates a typed table (a relational store with columns, an optional primary
 * key, the given revision policy and layout) and writes its store id to *store.
 * Commits immediately, so it MUST NOT be called inside a transaction. A typed
 * table is the one relational shape with no CMBQL grammar; untyped stores of any
 * model are created with cdb_conn_exec("CREATE STORE ... MODEL ...").
 *
 * CDB_E_INVALID_ARG: c, name, def, def->columns or store is NULL, len or
 * ncolumns is 0, ncolumns exceeds the facade's column bound (a DoS control), or a
 * primary-key position is out of range. CDB_E_EXISTS: the name is taken. Other
 * codes propagate from the engine (e.g. a bad default or a non-indexable primary
 * key). On any error *store is left 0. */
cdb_status cdb_conn_create_table(cdb_conn *c, const char *name, size_t len,
                                 const cdb_conn_table_def *def, uint64_t *store);

/* Distance measure for a vector collection (public mirror; maps 1:1 without
 * exposing the engine's measure constants). */
typedef enum cdb_conn_vec_measure {
    CDB_CONN_VEC_BASE = 0,      /* the collection's base measure (in a query) */
    CDB_CONN_VEC_COSINE = 1,    /* 1 - cosine similarity */
    CDB_CONN_VEC_DOT = 2,       /* -dot product */
    CDB_CONN_VEC_EUCLIDEAN = 3, /* L2 distance */
    CDB_CONN_VEC_HAMMING = 4    /* differing bits; binary vectors only */
} cdb_conn_vec_measure;

/* A vector collection's fixed settings (public mirror). The model strings are
 * the caller's and are copied at create; the referenced bytes need only outlive
 * this call. elem is the public element type (cdb_value.h: CDB_VEC_F32, ...). */
typedef struct cdb_conn_vec_config {
    cdb_vector_elem elem;
    uint32_t dims; /* 1 .. 65535 */
    cdb_conn_vec_measure measure;
    const char *model;
    size_t model_len;
    const char *model_version;
    size_t model_version_len;
} cdb_conn_vec_config;

/* Creates a vector collection with the given fixed config and writes its id to
 * *id. Commits immediately, so it MUST NOT be called inside a transaction. This
 * is the one vector shape with no CMBQL grammar; vectors are inserted afterward
 * with cdb_conn_exec("INSERT INTO VECTORS ...").
 *
 * CDB_E_INVALID_ARG: c, name, cfg or id is NULL, len is 0, dims is 0 or exceeds
 * 65535, measure is unknown, or a model string is over the engine's bound.
 * CDB_E_EXISTS: the name is taken. Other codes propagate from the engine. On any
 * error *id is left 0. */
cdb_status cdb_conn_create_vector(cdb_conn *c, const char *name, size_t len,
                                  const cdb_conn_vec_config *cfg, uint64_t *id);

/* Cardinality of a link type (public mirror; maps 1:1 without exposing the
 * engine's constants). */
typedef enum cdb_conn_link_cardinality {
    CDB_CONN_LINK_CARD_1_1 = 1, /* at most one target per source and vice versa */
    CDB_CONN_LINK_CARD_1_N = 2, /* one source to many targets */
    CDB_CONN_LINK_CARD_N_M = 3  /* many to many */
} cdb_conn_link_cardinality;

/* What happens to an edge of this type when an endpoint entry is deleted (public
 * mirror). */
typedef enum cdb_conn_link_on_delete {
    CDB_CONN_LINK_ON_DELETE_TOMBSTONE = 0, /* mark the edge tombstoned (default) */
    CDB_CONN_LINK_ON_DELETE_CASCADE = 1,   /* delete the edge */
    CDB_CONN_LINK_ON_DELETE_REFUSE = 2     /* refuse to delete while edges exist */
} cdb_conn_link_on_delete;

/* Defines a link type (a catalog object naming a relation for the graph/$links
 * model) and writes its engine-assigned id to *type. Commits immediately, so it
 * MUST NOT be called inside a transaction. A link type has no id-returning CMBQL
 * form -- cdb_conn_exec("CREATE LINK TYPE ...") creates one but cannot return its
 * id -- so this is the facade authoring shape, mirroring cdb_conn_create_table.
 * With the id in hand, author edges via cdb_conn_exec("LINK <type> FROM ...").
 *
 * card is the cardinality; enforced must be 0 or 1 (1 makes the engine enforce
 * the cardinality); on_delete selects the endpoint-deletion behavior.
 *
 * CDB_E_INVALID_ARG: c, name or type is NULL, len is 0, or card / on_delete /
 * enforced is out of range. CDB_E_EXISTS: the name is already a link type (use
 * cdb_conn_link_type_id to recover an existing type's id). Other codes propagate
 * from the engine. On any error *type is left 0. */
cdb_status cdb_conn_create_link_type(cdb_conn *c, const char *name, size_t len,
                                     cdb_conn_link_cardinality card, int enforced,
                                     cdb_conn_link_on_delete on_delete, uint64_t *type);

/* Recovers an existing link type's id by name, writing it to *type. The
 * idempotent companion to cdb_conn_create_link_type: a consumer can ensure a type
 * (create; on CDB_E_EXISTS, look up). Read-only; valid inside or outside a
 * transaction.
 *
 * CDB_E_INVALID_ARG: c, name or type is NULL, or len is 0. CDB_E_NOT_FOUND: no
 * link type has this name. On any error (including not-found) *type is left 0. */
cdb_status cdb_conn_link_type_id(cdb_conn *c, const char *name, size_t len, uint64_t *type);

/* How a time-series store treats a point older than its newest (public mirror
 * of the engine's CDB_TS_LATE_*; kept in step by compile-time assertions). */
typedef enum cdb_conn_ts_late_mode {
    CDB_CONN_TS_LATE_ACCEPT = 0, /* accept late points */
    CDB_CONN_TS_LATE_WITHIN = 1, /* accept within a lateness bound, else refuse */
    CDB_CONN_TS_LATE_REJECT = 2, /* refuse any late point */
    CDB_CONN_TS_LATE_HOLD = 3    /* hold late points in a side buffer */
} cdb_conn_ts_late_mode;

/* Creates an (empty) time-series store and writes its id to *store. This is the
 * TS store authoring shape: CMBQL's "CREATE STORE ... MODEL timeseries" makes a
 * generic store that is not a usable time-series store (db-combolite#202), so a
 * TS store is created here, as vector/table stores are by cdb_conn_create_vector
 * / cdb_conn_create_table. Add series afterward with cdb_conn_create_ts_series.
 *
 * late_mode selects late-point handling; lateness is in nanoseconds and used only
 * by CDB_CONN_TS_LATE_WITHIN. Commits immediately, so it MUST NOT be called
 * inside a transaction.
 *
 * CDB_E_INVALID_ARG: c, name or store is NULL, len is 0, or late_mode is out of
 * range. CDB_E_EXISTS: the name is taken. Other codes propagate from the engine.
 * On any error *store is left 0. */
cdb_status cdb_conn_create_ts_store(cdb_conn *c, const char *name, size_t len,
                                    cdb_conn_ts_late_mode late_mode, int64_t lateness,
                                    uint64_t *store);

/* The most fields a time-series series may have (public mirror of the engine's
 * CDB_TS_MAX_FIELDS; the two are kept in step by a compile-time assertion). */
#define CDB_CONN_TS_MAX_FIELDS 16u

/* One field of a time-series series (public mirror): a strictly-increasing id
 * and a cdb_value.h value type (CDB_TYPE_INT / CDB_TYPE_F64 / CDB_TYPE_F32 /
 * CDB_TYPE_BOOL / CDB_TYPE_STRING). */
typedef struct cdb_conn_ts_field {
    uint64_t id;
    uint8_t type;
} cdb_conn_ts_field;

/* A time-series series' schema (public mirror). precision is a cdb_ts_precision
 * (cdb_value.h: CDB_TS_SECONDS .. CDB_TS_NANOS); window is in ticks of that
 * precision (0 => the engine default); change_of_value folds a point equal to
 * the previous one. fields[0..nfields) carry strictly-increasing ids. */
typedef struct cdb_conn_ts_config {
    uint8_t precision;
    int64_t window;
    int change_of_value;
    uint16_t nfields;
    cdb_conn_ts_field fields[CDB_CONN_TS_MAX_FIELDS];
} cdb_conn_ts_config;

/* Creates (or, when it already exists, returns) a time-series series named name
 * in an existing time-series store, writing its engine-assigned id to *series.
 * The store is created first with cdb_conn_exec("CREATE STORE ... MODEL
 * timeseries"); this is the series authoring shape, because a series needs a
 * field schema (cfg) that CMBQL's CREATE SERIES cannot express (db-combolite#202,
 * mirroring cdb_conn_create_table / cdb_conn_create_vector). With the id in hand,
 * append points via cdb_conn_exec("APPEND INTO TIMESERIES ... SERIES <id> ...").
 *
 * Runs in its own transaction, so it MUST NOT be called inside one. An existing
 * series is returned as is, whatever cfg says (idempotent).
 *
 * CDB_E_INVALID_ARG: c, store, name, cfg or series is NULL, a length is 0,
 * nfields is 0 or exceeds CDB_CONN_TS_MAX_FIELDS, or precision is out of range.
 * CDB_E_NOT_FOUND: no store of that name. Other codes propagate from the engine.
 * On any error *series is left 0. */
cdb_status cdb_conn_create_ts_series(cdb_conn *c, const char *store, size_t store_len,
                                     const char *name, size_t name_len,
                                     const cdb_conn_ts_config *cfg, uint64_t *series);

/* ------------------------------------------------------------- enclaves (spec 12)
 *
 * Encrypted stores at rest (db-combolite#203). The database must have been opened
 * with cdb_conn_config.master_key_uri set, or every call here fails closed
 * (CDB_E_SECURITY). An enclave is an encryption domain with its own key; a store
 * placed inside one has its pages encrypted at rest, readable only while the
 * enclave is open in the session. Authoring a store's rows and reading them back
 * use the ordinary cdb_conn_exec / cdb_conn_query paths once the store exists and
 * the enclave is open. */

/* Creates an enclave and opens it in this session, returning its id in *out.
 *
 * key_ref resolves the enclave's own key (e.g. "env://VAR"); it is recorded so the
 * enclave reopens on a later connection (via cdb_conn_open_enclave). rotate_interval
 * (nanoseconds; 0 => the database default) and rotate_overdue (0 => default, 1 warn,
 * 2 refuse writes, 3 refuse open; spec 12.4) set the rotation policy.
 *
 * CDB_E_INVALID_ARG: c not open, key_ref/out NULL, key_ref_len 0, or rotate_overdue
 * > 3. CDB_E_SECURITY: no master key provisioned (master_key_uri unset). CDB_E_STATE:
 * called inside a transaction (the directory record is a catalog change). On any
 * failure *out is 0 (fail-closed). */
cdb_status cdb_conn_create_enclave(cdb_conn *c, const char *key_ref, size_t key_ref_len,
                                   uint64_t rotate_interval, uint32_t rotate_overdue,
                                   uint64_t *out);

/* Opens an existing enclave (by id) in this session so its stores decrypt. The
 * directory record is the source of truth; the caller supplies only the id, and the
 * recorded key reference is resolved and authenticated against a root page -- a key
 * that does not authenticate fails closed and caches nothing.
 *
 * CDB_E_INVALID_ARG: c not open. CDB_E_SECURITY: no master key, or the key does not
 * authenticate. CDB_E_NOT_FOUND: id is not an enclave, or names a dropped one. */
cdb_status cdb_conn_open_enclave(cdb_conn *c, uint64_t enclave_id);

/* Creates a DOCUMENT store inside an open enclave, returning its id in *id. The
 * enclave must already be open in this session (its key encrypts the store's pages);
 * only the document model may join an enclave this slice -- any other model would be
 * refused by the engine (CDB_E_UNSUPPORTED). Author bodies with cdb_conn_exec
 * (INSERT INTO POOL ...) and read them with cdb_conn_query once the enclave is open.
 *
 * CDB_E_INVALID_ARG: c not open, name/id NULL, or len 0. CDB_E_SECURITY: the enclave
 * is not open (its key is absent). On any failure *id is 0 (fail-closed). */
cdb_status cdb_conn_create_enclave_store(cdb_conn *c, const char *name, size_t len,
                                         uint64_t enclave_id, uint64_t *id);

#ifdef __cplusplus
}
#endif

#endif /* COMBOLITE_CDB_DB_H */
