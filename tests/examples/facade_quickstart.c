/* ADR-0019 F2: the canonical, tested consumer-facade quickstart.
 *
 * This is the open -> query -> iterate -> close example from the public API
 * reference (docs/api/consumer-facade.md). It is a BUILT + RUN program so the
 * reference cannot rot: tests/test_facade_example.c execs it and asserts exit 0
 * under ASan+UBSan.
 *
 * Two clearly separated regions:
 *   1. HARNESS (engine, TEST-ONLY) - seeds a tiny synthetic `books` table using
 *      the internal engine writer. This stands in for "your application's own
 *      write path"; it is NOT the embedding API and uses internal headers.
 *   2. EMBEDDING EXAMPLE (public header ONLY) - run_embedding() does the whole
 *      external-consumer read path through the opaque, versioned ABI. This is the
 *      region mirrored verbatim in the reference doc.
 *
 * Synthetic data only; no production data. Returns 0 on success, non-zero on any
 * failure (printed to stderr). Argv[1] is a writable working directory. */
#define _POSIX_C_SOURCE 200809L

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Public facade + public value surface (what an external consumer sees). */
#include "combolite/cdb_db.h"
#include "combolite/cdb_env.h"
#include "combolite/cdb_value.h"

/* ===== HARNESS (engine, TEST-ONLY): seeds synthetic data. Not the ABI. ===== */
#include "cdb_db.h"
#include "cdb_doc.h"
#include "cdb_header.h"
#include "cdb_index.h"
#include "cdb_pager.h"
#include "cdb_table.h"

#define QS_PAGE_LOG2 12u
#define QS_PAGE (1u << QS_PAGE_LOG2)
#define QS_NODES 16u
#define QS_FREE 4096u
#define QS_DOC_MAX 4096u

static void *g_bufs[16];
static unsigned g_nbufs;

static void *qb(size_t n)
{
    void *p = calloc(1, n);
    if (p == NULL || g_nbufs >= sizeof g_bufs / sizeof g_bufs[0]) {
        return NULL;
    }
    g_bufs[g_nbufs++] = p;
    return p;
}

static void qbufs_free(void)
{
    unsigned i;
    for (i = 0; i < g_nbufs; i++) {
        free(g_bufs[i]);
        g_bufs[i] = NULL;
    }
    g_nbufs = 0;
}

/* Writes a `books` table (id int PK, title string, year int) with three rows,
 * then closes the writer so the archive is at rest for the facade to reopen. */
static int seed_books(const cdb_env *env, const char *base)
{
    static const struct {
        int64_t id;
        const char *title;
        int64_t year;
    } rows[] = {
        {1342, "Pride and Prejudice", 1813},
        {11, "Alice in Wonderland", 1865},
        {1661, "Sherlock Holmes", 1892},
    };
    cdb_db wdb;
    cdb_db_config cfg;
    cdb_header h;
    cdb_table_column cols[3];
    unsigned pk = 0;
    cdb_table_def def;
    uint64_t t_id, entry;
    size_t i;
    uint8_t b[256];
    cdb_value_writer w;

    memset(&cfg, 0, sizeof cfg);
    cfg.pager.arena = qb((size_t)(QS_NODES * 2u + 2u) * QS_PAGE);
    cfg.pager.arena_size = (size_t)(QS_NODES * 2u + 2u) * QS_PAGE;
    cfg.pager.nodes = qb(QS_NODES * sizeof(cdb_pager_node));
    cfg.pager.node_cap = QS_NODES;
    cfg.pager.free_list = qb(QS_FREE * sizeof(cdb_free_extent));
    cfg.pager.free_cap = QS_FREE;
    cfg.record_buf = qb(QS_DOC_MAX + 2u * QS_PAGE);
    cfg.record_buf_size = QS_DOC_MAX + 2u * QS_PAGE;
    cfg.catalog_work.bytes = qb(cdb_index_work_size(QS_PAGE));
    cfg.catalog_work.bytes_size = cdb_index_work_size(QS_PAGE);
    cfg.catalog_work.entries = qb(cdb_index_entries_needed(QS_PAGE) * sizeof(cdb_index_entry));
    cfg.catalog_work.entries_cap = cdb_index_entries_needed(QS_PAGE);
    cfg.catalog_page = qb(QS_PAGE);
    cfg.doc_buffers = qb(cdb_doc_buffers_size(QS_PAGE, QS_DOC_MAX));
    cfg.doc_max = QS_DOC_MAX;
    cfg.doc_stage = qb(QS_DOC_MAX + 2u * QS_PAGE);
    cfg.doc_stage_size = QS_DOC_MAX + 2u * QS_PAGE;
    cfg.idx_stage = qb(16384u);
    cfg.idx_stage_size = 16384u;
    cfg.table_buffers = qb(cdb_table_buffers_size(QS_PAGE, QS_DOC_MAX));
    cfg.durability = CDB_DURABILITY_FULL;
    if (g_nbufs != 11u) { /* every qb() above must have succeeded */
        return -1;
    }

    memset(&h, 0, sizeof h);
    h.order = CDB_ORDER_LITTLE;
    h.layout_flags = CDB_LAYOUT_ADDR64;
    h.default_page_log2 = (uint8_t)QS_PAGE_LOG2;
    memset(h.db_id, 0x5A, sizeof h.db_id);

    if (cdb_db_open(&wdb, env, base, &cfg, &h) != CDB_OK) {
        return -1;
    }

    memset(cols, 0, sizeof cols);
    cols[0].name = "id";
    cols[0].name_len = 2;
    cols[0].type = CDB_TYPE_INT;
    cols[1].name = "title";
    cols[1].name_len = 5;
    cols[1].type = CDB_TYPE_STRING;
    cols[2].name = "year";
    cols[2].name_len = 4;
    cols[2].type = CDB_TYPE_INT;
    memset(&def, 0, sizeof def);
    def.columns = cols;
    def.ncolumns = 3;
    def.primary_key = &pk;
    def.npk = 1;
    if (cdb_table_create(&wdb, "books", 5, &def, &t_id) != CDB_OK
        || cdb_tx_begin(&wdb, CDB_DURABILITY_FULL) != CDB_OK) {
        (void)cdb_db_close(&wdb);
        return -1;
    }
    for (i = 0; i < sizeof rows / sizeof rows[0]; i++) {
        uint64_t fid_id, fid_title, fid_year;
        if (cdb_table_column_id(&wdb, t_id, "id", 2, &fid_id) != CDB_OK
            || cdb_table_column_id(&wdb, t_id, "title", 5, &fid_title) != CDB_OK
            || cdb_table_column_id(&wdb, t_id, "year", 4, &fid_year) != CDB_OK) {
            (void)cdb_db_close(&wdb);
            return -1;
        }
        cdb_value_writer_init(&w, b, sizeof b, CDB_ORDER_LITTLE, CDB_DECIMAL_COMPACT);
        cdb_value_begin_object(&w);
        cdb_value_field(&w, fid_id);
        cdb_value_write_int(&w, rows[i].id);
        cdb_value_field(&w, fid_title);
        cdb_value_write_string(&w, rows[i].title, strlen(rows[i].title));
        cdb_value_field(&w, fid_year);
        cdb_value_write_int(&w, rows[i].year);
        cdb_value_end_object(&w);
        if (w.error != CDB_OK
            || cdb_table_insert(&wdb, t_id, b, cdb_value_writer_len(&w), &entry) != CDB_OK) {
            (void)cdb_db_close(&wdb);
            return -1;
        }
    }
    if (cdb_tx_commit(&wdb) != CDB_OK || cdb_db_close(&wdb) != CDB_OK) {
        return -1;
    }
    return 0;
}

/* ===== EMBEDDING EXAMPLE (public header ONLY): the external-consumer path ===== */
/* --8<-- consumer-facade.md: open -> query -> iterate -> close */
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
/* --8<-- end */

int main(int argc, char **argv)
{
    cdb_hostenv he;
    cdb_env env;
    char dir[192];
    char base[220];
    char arch[256];
    const char *root = (argc > 1) ? argv[1] : ".";
    int rc = 1;

    cdb_hostenv_init(&he, &env);
    snprintf(dir, sizeof dir, "%s/facade_qs_%ld", root, (long)getpid());
    if (env.ops->mkdir(env.ctx, dir) != CDB_OK) {
        fprintf(stderr, "mkdir failed: %s\n", dir);
        return 1;
    }
    snprintf(base, sizeof base, "%s/db", dir);

    if (seed_books(&env, base) != 0) {
        fprintf(stderr, "seed failed\n");
    } else if (run_embedding(&env, base) != 0) {
        fprintf(stderr, "embedding example failed\n");
    } else {
        rc = 0;
    }

    qbufs_free();
    snprintf(arch, sizeof arch, "%s.cdbarch", base);
    (void)env.ops->remove(env.ctx, arch);
    (void)env.ops->rmdir(env.ctx, dir);
    return rc;
}
