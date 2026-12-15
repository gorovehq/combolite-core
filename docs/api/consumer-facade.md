# Consumer Facade — Public API Reference (`<combolite/cdb_db.h>`)

> **Audience:** external applications embedding combolite-core through its
> **stable, versioned, opaque C ABI** — e.g. the Rust consumer and the JEV
> memory service — rather than reaching into `src/` internals (in-tree siblings
> keep direct-`src/` consumption, ADR-0012). This is the authoritative reference
> for the surface declared in `include/combolite/cdb_db.h`.
>
> **Status / provenance:** ADR-0016 (public embedding API) → F0 skeleton
> (ADR-0017) → F1 query + iteration (ADR-0018) → **F2 stability + this reference
> (ADR-0019)**. Current ABI: **0.2.0**. F2 adds **no** public symbol; it hardens
> the existing surface into a pinnable contract (an ABI-stability gate, version
> tests, and these docs).

## Contents

- [The embedding contract](#the-embedding-contract)
- [ABI version](#abi-version)
- [Connection lifecycle](#connection-lifecycle)
- [Transactions](#transactions)
- [Queries (CMBQL)](#queries-cmbql)
- [Status & error surface](#status--error-surface)
- [Quickstart: open → query → iterate → close](#quickstart-open--query--iterate--close)
- [Pinning the ABI](#pinning-the-abi)

---

## The embedding contract

The facade is a thin, heap-backed pass-through to the verified engine. Embed
against these invariants — they are what the ABI promises and what the stability
gate enforces:

- **Opaque handles.** `cdb_conn` and `cdb_query` are incomplete types; you hold
  only a pointer. Their layout lives in the facade translation unit and may
  change freely without breaking the ABI. Never allocate them by value or inspect
  their fields.
- **Caller-owned, by-value config/diagnostics.** `cdb_conn_config` and
  `cdb_query_error` are the only public structs you allocate (on your stack). A
  zero-initialized `cdb_conn_config cfg = {0};` is a valid, conservative config;
  a zeroed `cdb_query_error` is the valid "no error" state. Their binary layout
  (field order and size) **is** part of the contract and is locked by a test.
- **Typed, fail-closed status.** Every fallible call returns a `cdb_status`
  (`CDB_OK == 0`). Output parameters are meaningful **only** on `CDB_OK`; on any
  error, output handles are left `NULL`, every byte the facade allocated is
  released, and no half-built handle escapes.
- **Borrowed column views.** Bytes returned by `cdb_query_column` are valid only
  until the next `cdb_query_next` or `cdb_query_close`; copy them out before
  advancing or closing.
- **No internal type crosses the boundary.** Only the opaque handles, the public
  `cdb_query_error`, and the public `cdb_value`/`cdb_value_type` surface cross.
- **Additive-only within a major.** Within major version 0, the surface changes
  only by **addition** (new symbols/enum values, with a MINOR bump). A removed or
  renamed symbol, a changed signature, a reordered/resized public struct, or a
  renumbered enum requires a **MAJOR** bump. This is mechanically enforced
  (see [Pinning the ABI](#pinning-the-abi)).

---

## ABI version

```c
#define CDB_ABI_VERSION_MAJOR 0
#define CDB_ABI_VERSION_MINOR 2
#define CDB_ABI_VERSION_PATCH 0
#define CDB_ABI_VERSION \
    ((CDB_ABI_VERSION_MAJOR * 10000) + (CDB_ABI_VERSION_MINOR * 100) + CDB_ABI_VERSION_PATCH)

const char *cdb_abi_version(void);
```

- `CDB_ABI_VERSION_MAJOR/MINOR/PATCH` — the semantic version your code compiles
  against. Within a major, changes are additive-only.
- `CDB_ABI_VERSION` — a single integer (`MAJOR*10000 + MINOR*100 + PATCH`, e.g.
  `200` for 0.2.0) for compile-time comparison, e.g. `#if CDB_ABI_VERSION >= 200`.
- `cdb_abi_version()` — the **linked library's** version as the static string
  `"MAJOR.MINOR.PATCH"` (do not free or modify). Compare it against the macros you
  compiled with to catch a header/library skew at startup.

---

## Connection lifecycle

```c
typedef enum cdb_conn_durability {
    CDB_CONN_DURABILITY_DEFAULT = 0, /* use the connection / database setting */
    CDB_CONN_DURABILITY_FULL,        /* acknowledged after the commit barrier */
    CDB_CONN_DURABILITY_NORMAL,      /* barriers every N commits */
    CDB_CONN_DURABILITY_OFF          /* barriers only at reconciliation */
} cdb_conn_durability;

typedef struct cdb_conn_config {
    unsigned create;                /* nonzero: create the database if absent */
    unsigned page_log2;             /* page-size class; 0 => default, else 9..16 */
    cdb_conn_durability durability; /* default level; 0 => DEFAULT */
    unsigned max_open_stores;       /* cap on concurrently open stores; 0 => a default */
    size_t max_record_bytes;        /* largest record payload; 0 => a default */
} cdb_conn_config;

typedef struct cdb_conn cdb_conn; /* opaque */

cdb_status cdb_conn_open(cdb_conn **out, const cdb_env *env, const char *base,
                         const cdb_conn_config *cfg);
cdb_status cdb_conn_close(cdb_conn *c);
```

- **`cdb_conn_open`** — opens (or, when `cfg->create` is set, creates then opens)
  the database at `base` and allocates a connection into `*out`. On success `*out`
  is a live handle and the return is `CDB_OK`. On **any** failure `*out` is left
  `NULL` and every allocated byte is released (fail-closed, owner-bound). `env`
  must be a valid environment whose `ctx` outlives the connection (copied by
  value; its `ctx` stays consumer-owned).
  - `CDB_E_INVALID_ARG`: `out`, `env`, or `base` is `NULL`, or `page_log2` is out
    of range. `CDB_E_OUT_OF_BUDGET`: a required allocation failed or the config
    asked for more than the facade provisions. Other codes propagate from the
    engine (e.g. `CDB_E_NOT_FOUND` when the database is absent and `create` is 0).
- **`cdb_conn_close`** — closes and frees the connection; returns `CDB_OK` on a
  clean close, or the engine's status if final reconciliation reported one (the
  handle is still freed). `cdb_conn_close(NULL)` is a safe no-op returning
  `CDB_E_INVALID_ARG`. After a successful close the handle is invalid — null your
  pointer; do not reuse or double-close it (that is a use-after-free in your code,
  exactly like `fclose`).

---

## Transactions

```c
cdb_status cdb_conn_tx_begin(cdb_conn *c, cdb_conn_durability durability);
cdb_status cdb_conn_tx_commit(cdb_conn *c);
cdb_status cdb_conn_tx_abort(cdb_conn *c);
```

Thin pass-throughs to the engine (the engine's `cdb_status` is returned
unchanged). One transaction at a time per connection. A `NULL` connection or an
unknown durability gives `CDB_E_INVALID_ARG`.

---

## Queries (CMBQL)

```c
typedef struct cdb_query cdb_query; /* opaque */

#define CDB_QUERY_ERR_MSG_CAP 128u

typedef struct cdb_query_error {
    cdb_status code;                     /* the typed compile/open status */
    uint32_t line;                       /* 1-based source line; 0 if unknown */
    uint32_t column;                     /* 1-based source column; 0 if unknown */
    char message[CDB_QUERY_ERR_MSG_CAP]; /* bounded, NUL-terminated diagnostic */
} cdb_query_error;

cdb_status cdb_conn_query(cdb_conn *c, const char *cmbql, size_t len,
                          cdb_query **out, cdb_query_error *err);
cdb_status cdb_query_bind(cdb_query *q, uint32_t index, const char *name,
                          size_t name_len, const cdb_value *value);
cdb_status cdb_query_next(cdb_query *q, int *has_row);
size_t     cdb_query_column_count(const cdb_query *q);
cdb_status cdb_query_column(const cdb_query *q, size_t i, cdb_value_type *kind,
                            const void **data, size_t *len);
cdb_status cdb_query_close(cdb_query *q);
```

- **`cdb_conn_query`** — compiles the CMBQL `cmbql` (`len` bytes) against the
  connection's catalog into a facade-owned wire plan — **compiled, never
  string-built into an engine call** — and returns a live query handle in the
  *compiled* state. A malformed query is rejected with a typed error and **never
  executes**. Fail-closed: on any error `*out` is `NULL` and all bytes are freed.
  When `err` is non-`NULL` it is filled on a compile error (and zeroed on
  success); pass `NULL` to ignore the diagnostic. The message carries only the
  compiler's positional text — never row data or bound values.
  - `CDB_E_INVALID_ARG`: `c`, `cmbql`, or `out` is `NULL`, `len` is 0, or `len`
    exceeds the facade's query-text bound (a DoS control). `CDB_E_OUT_OF_BUDGET`:
    allocation failed or the query table is full. Other codes (and `*err`)
    propagate from the compiler on a malformed query.
- **`cdb_query_bind`** — binds one typed parameter **before** iteration begins
  (the query must be in the compiled state; after the first `cdb_query_next` this
  returns `CDB_E_STATE`). User data is bound as a **typed** parameter, never
  interpolated into text, so a caller cannot inject CMBQL. `index` is the 0-based
  placeholder (`$0`, `$1`, …); `name`/`name_len` binds a named placeholder, or
  pass `NULL`/`0` for index-only. For variable-size values the referenced payload
  must outlive the query.
  - `CDB_E_INVALID_ARG`: `q` or `value` is `NULL`, or `name` is `NULL` with a
    nonzero `name_len`. `CDB_E_STATE`: iteration already began.
    `CDB_E_OUT_OF_BUDGET`: the parameter table is full.
- **`cdb_query_next`** — advances the stream by one row (the cursor opens lazily
  on the first call, so binds can precede it). On `CDB_OK`, `*has_row` is `1` when
  a row is current or `0` at end-of-stream. One row is held at a time — no
  full-result materialization. `CDB_E_INVALID_ARG`: `q`/`has_row` `NULL`.
  `CDB_E_STATE`: the query is closed. Other codes propagate from the executor
  (and leave `*has_row` 0).
- **`cdb_query_column_count`** — number of columns in the current row (valid only
  after `cdb_query_next` set `*has_row` to 1). Returns 0 if `q` is `NULL` or no
  row is current.
- **`cdb_query_column`** — reads column `i` of the current row as a typed,
  **borrowed** value. On `CDB_OK`, `*kind` is the public `cdb_value_type`
  (`CDB_TYPE_*`); `*data`/`*len` are a borrowed view valid only until the next
  advance/close — for variable-size types the decoded payload, for fixed scalars
  the whole encoded value (decode with `cdb_value_read`). A `NULL` out-pointer
  among `kind`/`data`/`len` is simply not written. `CDB_E_INVALID_ARG`: `q`
  `NULL`. `CDB_E_STATE`: no row current. `CDB_E_NOT_FOUND`: `i` past the last
  column.
- **`cdb_query_close`** — closes the cursor, frees the wire/scratch/parameter
  buffers and the handle, and unlinks it from its connection. A double close is
  guarded (`CDB_E_INVALID_ARG`, never a use-after-free); `cdb_query_close(NULL)`
  is a safe no-op. A query never outlives its connection — `cdb_conn_close`
  reclaims any still-open query.

---

## Status & error surface

Every fallible function returns a `cdb_status` (from `<combolite/cdb_common.h>`).
`CDB_OK` is `0`; errors are negative. The codes are part of the pinned contract
(a renumber is a breaking change). Use `cdb_status_str(status)` for a short name.

| Code | Meaning (consumer-relevant subset) |
|---|---|
| `CDB_OK` (0) | success; output parameters are meaningful |
| `CDB_E_INVALID_ARG` (-1) | a NULL/invalid argument, or an out-of-range config |
| `CDB_E_STATE` (-8) | the call is not valid in the current query/handle state |
| `CDB_E_NOT_FOUND` (-11) | the database (no `create`) or a column index is absent |
| `CDB_E_OUT_OF_BUDGET` (-19) | an allocation failed or a bounded table is full |
| `CDB_E_IO` (-10) | the storage device reported an error |

(The full set — `CDB_E_BUFFER_TOO_SMALL`, `CDB_E_TRUNCATED`, `CDB_E_MALFORMED`,
`CDB_E_CORRUPT`, `CDB_E_BUSY`, `CDB_E_SECURITY`, … — is declared in
`cdb_common.h`.) Column kinds are the public `cdb_value_type` enum
(`CDB_TYPE_NULL`, `CDB_TYPE_BOOL`, `CDB_TYPE_INT`, `CDB_TYPE_F64`,
`CDB_TYPE_STRING`, `CDB_TYPE_BINARY`, …) from `<combolite/cdb_value.h>`.

---

## Quickstart: open → query → iterate → close

The following is the embedding region of the **tested** example at
[`tests/examples/facade_quickstart.c`](../../tests/examples/facade_quickstart.c)
(run on every build by `tests/test_facade_example.c` under ASan+UBSan, so this
snippet cannot rot). It uses the public header only; `env`/`base` come from your
`<combolite/cdb_env.h>` host environment, and the database was written by your own
write path beforehand.

```c
#include <combolite/cdb_db.h>
#include <combolite/cdb_env.h>
#include <combolite/cdb_value.h>

static int run_embedding(const cdb_env *env, const char *base)
{
    cdb_conn_config cfg;
    cdb_conn *conn = NULL;
    cdb_query *q = NULL;
    cdb_query_error err;
    const char *cmbql = "SELECT title, year FROM Scan(\"books\") WHERE id == $0";
    cdb_value id;
    int has_row = 0;
    int rows = 0;

    /* 1. Open an existing database (opaque handle; caller holds only the pointer). */
    memset(&cfg, 0, sizeof cfg); /* zeroed config == safe, conservative defaults */
    if (cdb_conn_open(&conn, env, base, &cfg) != CDB_OK) {
        return -1;
    }

    /* 2. Compile + submit a CMBQL query. User data is BOUND as a typed parameter
     *    ($0), never interpolated into the text, so a caller cannot inject CMBQL. */
    memset(&err, 0, sizeof err);
    if (cdb_conn_query(conn, cmbql, strlen(cmbql), &q, &err) != CDB_OK) {
        fprintf(stderr, "compile failed [%d] at %u:%u: %s\n", (int)err.code, err.line, err.column,
                err.message);
        (void)cdb_conn_close(conn);
        return -1;
    }

    memset(&id, 0, sizeof id);
    id.type = CDB_TYPE_INT;
    id.tag = CDB_TAG_INT;
    id.as.i64 = 1342;
    if (cdb_query_bind(q, 0, NULL, 0, &id) != CDB_OK) {
        (void)cdb_query_close(q);
        (void)cdb_conn_close(conn);
        return -1;
    }

    /* 3. Stream rows one at a time (never materializing the whole result set). */
    while (cdb_query_next(q, &has_row) == CDB_OK && has_row) {
        size_t ncols = cdb_query_column_count(q);
        size_t i;
        for (i = 0; i < ncols; i++) {
            cdb_value_type kind = CDB_TYPE_NULL;
            const void *data = NULL;
            size_t len = 0;
            if (cdb_query_column(q, i, &kind, &data, &len) != CDB_OK) {
                continue;
            }
            if (kind == CDB_TYPE_STRING) {
                /* Borrowed view - valid only until the next next()/close(). */
                printf("  title = %.*s\n", (int)len, (const char *)data);
            } else if (kind == CDB_TYPE_INT) {
                cdb_value cv;
                if (cdb_value_read(data, len, CDB_ORDER_LITTLE, &cv) == CDB_OK) {
                    printf("  year  = %lld\n", (long long)cv.as.i64);
                }
            }
        }
        rows++;
    }

    /* 4. Close the query then the connection (each frees everything it owns). */
    (void)cdb_query_close(q);
    (void)cdb_conn_close(conn);
    return rows == 1 ? 0 : -1; /* exactly one book has id 1342 */
}
```

---

## Pinning the ABI

Consumers **pin** this surface; the project guarantees it does not break
unversioned. The guarantee is mechanical, not prose:

- **Committed inventory + baseline.** `docs/abi/abi_inventory.txt` is the exact
  textual inventory of the public surface (every function signature, public
  struct/field with ordinal, enum values, and the version macros), plus the two
  referenced contract enums `cdb_status` and `cdb_value_type`.
  `docs/abi/abi_baseline.txt` is the frozen baseline the inventory is classified
  against.
- **The stability gate** `tools/check_abi_inventory.sh` (wired into
  `scripts/check.sh`, mirrored by `tests/test_abi_inventory.c`) regenerates the
  inventory from the headers and (A) fails if it drifts from the committed file,
  and (B) classifies it against the baseline: an **additive** change requires a
  **MINOR** bump, a **breaking** change requires a **MAJOR** bump — otherwise the
  gate is RED and the change cannot merge.
- **Version lock.** `tests/test_abi_version.c` locks the current version to
  `0.2.0`, asserts macro↔`cdb_abi_version()` consistency, and locks the binary
  layout (`sizeof`/`offsetof`) of the two caller-allocated public structs.

**How to pin, as a consumer:**

1. At compile time, gate on the combined macro:
   `#if CDB_ABI_VERSION < 200 ... #error ...`.
2. At startup, check runtime vs compile-time:
   `strcmp(cdb_abi_version(), "0.2.0")` (or parse and compare majors) to catch a
   header/library skew.
3. Treat a **major** bump as a breaking change requiring code review; a **minor**
   bump is additive and backward-compatible for existing calls.

> `cdb_env` is referenced only by pointer and is a separate, pre-existing public
> contract owned by its own module; it is intentionally **out of scope** for this
> inventory (ADR-0019), which bounds the slice to the `cdb_db.h` surface plus the
> contract enums it exposes by value.
