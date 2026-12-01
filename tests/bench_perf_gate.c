/* Deterministic work-metric bench for the Speed-tenet perf-regression gate
 * (#107 slice 1, #113 slice 2). Covers four budgeted critical paths:
 *   (1) cdb_key build + compare                       -> key_build_bytes, key_cmp_bytes
 *   (2) cdb_pager logical->physical resolve           -> pager_node_loads, pager_key_cmps
 *   (3) cdb_index B+tree cursor range scan (seek+next)-> index_scan_nodes, index_scan_cmps
 *   (4) cdb_pager commit (flush + seal)               -> commit_node_flushes, commit_page_seals
 *
 * The emitted WORK COUNTS are the gate oracle: they come from a fixed, seeded,
 * fully in-memory workload (faultdev devices, no real file or network), so they
 * are byte-identical run-to-run and machine-independent -- a valid fail-closed
 * deterministic gate (topic-deterministic-gates). The wall-clock ns/op numbers
 * are ADVISORY only (recorded, never gated): they are machine/CI-noisy.
 *
 * Built only with -DCDB_PERF_COUNTERS=ON (the gate's dedicated build). Without
 * the flag the hot-path counters do not exist, so this bench prints a diagnostic
 * and exits non-zero rather than emitting meaningless zeros -- the gate treats
 * that as FAIL (fail-closed). Benches are not part of ctest, so the flag-OFF
 * build simply compiles this file; it is never run there.
 *
 * Output (stdout), machine-readable JSON on one line:
 *   {"metrics":{"key_build_bytes":N,"key_cmp_bytes":N,
 *               "pager_node_loads":N,"pager_key_cmps":N,
 *               "index_scan_nodes":N,"index_scan_cmps":N,
 *               "commit_node_flushes":N,"commit_page_seals":N},
 *    "advisory_ns_per_op":{"key_ns":X,"pager_ns":Y,"index_ns":Z,"commit_ns":W}}
 */
#define _POSIX_C_SOURCE 200809L
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "cdb_key.h"

#ifndef CDB_PERF_COUNTERS

int main(void)
{
    fprintf(stderr, "bench_perf_gate: built without CDB_PERF_COUNTERS; counters unavailable\n");
    return 2; /* fail closed: the gate must not treat an uninstrumented build as a pass */
}

#else

#include <inttypes.h>
#include <time.h>

#include "cdb_faultdev.h"
#include "cdb_index.h"
#include "cdb_pager.h"

/* -------------------------------------------------------- fixed workload sizes */

#define KEY_COUNT 256u /* seeded key corpus size (fixed) */
#define KEY_MAX 48u    /* max raw key length before escaping */

#define PAGE_LOG2 9u /* 512-byte pages: small fan-out, so the anchor map grows a real tree */
#define PAGE (1u << PAGE_LOG2)
#define PAGER_LIDS 400u /* logical pages allocated: forces a multi-level anchor map */
#define PAGER_NODES 12u /* small node cache: forces deterministic reloads on the read sweep */
#define DEV_CAP (4u * 1024u * 1024u)

/* Index range-scan workload (fixed): build an index over the key corpus, then
 * seek to the first key and step a fixed number of times. */
#define IDX_DEV_CAP (2u * 1024u * 1024u)
#define IDX_NODES 64u         /* holds the index's dirty anchor nodes between commits */
#define IDX_WORK_BYTES 16384u /* >= cdb_index_work_size(PAGE) */
#define IDX_ENTRIES 512u      /* >= cdb_index_entries_needed(PAGE) */
#define IDX_COMMIT_EVERY 64u  /* bound dirty anchor nodes during the build (fixed cadence) */
#define INDEX_STEPS 200u      /* fixed cdb_index_next() steps (< KEY_COUNT) */

/* Commit workload (fixed): on the index's (committed) pager, stage a fixed set of
 * fresh dirty pages and commit, measuring flush + seal work. */
#define COMMIT_WRITES 32u

/* -------------------------------------------------------- deterministic RNG */

/* A fixed-seed splitmix64: no rand(), no clock -- so the corpus (and therefore
 * every gated work count) is reproducible on any machine. */
static uint64_t rng_state;

static void rng_seed(uint64_t seed)
{
    rng_state = seed;
}

static uint64_t rng_next(void)
{
    uint64_t z = (rng_state += UINT64_C(0x9E3779B97F4A7C15));
    z = (z ^ (z >> 30)) * UINT64_C(0xBF58476D1CE4E5B9);
    z = (z ^ (z >> 27)) * UINT64_C(0x94D049BB133111EB);
    return z ^ (z >> 31);
}

/* -------------------------------------------------------- key corpus (static, not stack) */

static uint8_t key_raw[KEY_COUNT][KEY_MAX]; /* raw bytes fed to cdb_key_string */
static size_t key_raw_len[KEY_COUNT];
static uint8_t key_enc[KEY_COUNT][KEY_MAX * 2u + 4u]; /* the built (escaped) keys */
static size_t key_enc_len[KEY_COUNT];

/* -------------------------------------------------------- pager device + config (static) */

static uint8_t dev_current[DEV_CAP], dev_durable[DEV_CAP], dev_log_data[DEV_CAP];
static cdb_fault_record dev_log[8192];
static cdb_faultdev fdev;
static cdb_storage storage;

static uint8_t pager_arena[PAGER_NODES * 2u * PAGE + 2u * PAGE];
static cdb_pager_node pager_nodes[PAGER_NODES];
static cdb_free_extent pager_free_list[4096];
static cdb_pager_config pager_cfg;
static uint8_t read_page_buf[PAGE];

/* -------------------------------------------------------- index device + config (static) */

static uint8_t idx_current[IDX_DEV_CAP], idx_durable[IDX_DEV_CAP], idx_log_data[IDX_DEV_CAP];
static cdb_fault_record idx_log[8192];
static cdb_faultdev idx_fdev;
static cdb_storage idx_storage;

static uint8_t idx_arena[IDX_NODES * 2u * PAGE + 2u * PAGE];
static cdb_pager_node idx_nodes[IDX_NODES];
static cdb_free_extent idx_free_list[8192];
static cdb_pager_config idx_cfg;

static uint8_t idx_work_bytes[IDX_WORK_BYTES];
static cdb_index_entry idx_work_entries[IDX_ENTRIES];
static cdb_index_work idx_work;
static uint8_t idx_cursor_page[PAGE];
static uint8_t scan_key_buf[KEY_MAX * 2u + 64u]; /* key/val out buffers for the scan (static) */
static uint8_t scan_val_buf[64u];
static uint8_t seek_empty[1]; /* a valid, non-NULL pointer for a zero-length "first key" seek */

/* The index needs keys within max_item() (~55 bytes for 512-byte pages), so it
 * uses its own fixed, distinct 6-byte keys (a tag byte + 4-byte big-endian index
 * + a 0 pad) rather than the escaped corpus keys, which can be up to ~100 bytes.
 * Distinct and deterministic -> a reproducible multi-level tree and scan. */
#define IDX_KLEN 6u
static uint8_t idx_key[KEY_COUNT][IDX_KLEN];

/* -------------------------------------------------------- timing (advisory) */

static double now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e9 + (double)ts.tv_nsec;
}

/* -------------------------------------------------------- key path */

static void build_corpus(void)
{
    unsigned i;
    size_t j;
    rng_seed(UINT64_C(0x1070107010701070)); /* fixed seed -> fixed corpus */
    for (i = 0; i < KEY_COUNT; i++) {
        size_t len = (size_t)(rng_next() % KEY_MAX) + 1u; /* 1..KEY_MAX */
        for (j = 0; j < len; j++)
            key_raw[i][j] = (uint8_t)(rng_next() & 0xFFu);
        key_raw_len[i] = len;
    }
}

/* Builds every key and compares each with the next (wrapping), driving
 * put_rank/put_escaped and cdb_key_compare. Returns ns/op over the build+compare
 * operations (advisory). */
static double run_key_workload(void)
{
    unsigned i;
    double t0, t1;
    unsigned long ops = 0;

    cdb_key_perf_reset();
    t0 = now_ns();
    for (i = 0; i < KEY_COUNT; i++) {
        cdb_key_builder kb;
        cdb_key_init(&kb, key_enc[i], sizeof key_enc[i]);
        cdb_key_string(&kb, (const char *)key_raw[i], key_raw_len[i]);
        key_enc_len[i] = kb.len; /* kb.error stays CDB_OK: KEY_MAX*2+4 always fits */
        ops++;
    }
    for (i = 0; i < KEY_COUNT; i++) {
        unsigned nxt = (i + 1u) % KEY_COUNT;
        (void)cdb_key_compare(key_enc[i], key_enc_len[i], key_enc[nxt], key_enc_len[nxt]);
        ops++;
    }
    t1 = now_ns();
    return ops ? (t1 - t0) / (double)ops : 0.0;
}

/* -------------------------------------------------------- pager path */

static cdb_status pager_setup(cdb_pager *p)
{
    cdb_faultdev_config fc;
    cdb_header h;
    cdb_page_header tmpl;
    unsigned i;
    cdb_status s;

    memset(&fc, 0, sizeof fc);
    fc.current = dev_current;
    fc.durable = dev_durable;
    fc.capacity = DEV_CAP;
    fc.log = dev_log;
    fc.log_cap = sizeof dev_log / sizeof dev_log[0];
    fc.log_data = dev_log_data;
    fc.log_data_cap = DEV_CAP;
    fc.geometry.program_unit = 1;
    if ((s = cdb_faultdev_init(&fdev, &fc, &storage)) != CDB_OK)
        return s;

    memset(&pager_cfg, 0, sizeof pager_cfg);
    pager_cfg.arena = pager_arena;
    pager_cfg.arena_size = sizeof pager_arena;
    pager_cfg.nodes = pager_nodes;
    pager_cfg.node_cap = PAGER_NODES;
    pager_cfg.free_list = pager_free_list;
    pager_cfg.free_cap = sizeof pager_free_list / sizeof pager_free_list[0];

    memset(&h, 0, sizeof h);
    h.order = CDB_ORDER_LITTLE;
    h.layout_flags = CDB_LAYOUT_ADDR64;
    h.default_page_log2 = (uint8_t)PAGE_LOG2;
    for (i = 0; i < 16; i++)
        h.db_id[i] = (uint8_t)(i * 17);
    if ((s = cdb_pager_create(p, &storage, &pager_cfg, &h)) != CDB_OK)
        return s;

    memset(&tmpl, 0, sizeof tmpl);
    tmpl.type = CDB_PAGE_TYPE_DATA_TEST;
    tmpl.store_id = 1;
    for (i = 0; i < PAGER_LIDS; i++) {
        uint64_t lid;
        uint8_t body[16];
        if ((s = cdb_pager_alloc(p, &lid)) != CDB_OK)
            return s;
        memset(body, 0, sizeof body);
        body[0] = (uint8_t)(i & 0xFFu);
        body[1] = (uint8_t)((i >> 8) & 0xFFu);
        if ((s = cdb_pager_write(p, lid, &tmpl, body, sizeof body)) != CDB_OK)
            return s;
        /* Commit in fixed batches so dirty anchor nodes (never evicted) do not
         * exhaust the small node cache. The batch size is fixed, so the resulting
         * on-disk tree -- and therefore the measured resolve counts -- stay
         * deterministic. */
        if ((i % 32u) == 31u && (s = cdb_pager_commit(p)) != CDB_OK)
            return s;
    }
    if ((s = cdb_pager_commit(p)) != CDB_OK)
        return s;
    /* Reopen to drop the node cache: the measured read sweep then reloads nodes
     * from storage, giving deterministic, non-zero node-load + compare counts. */
    return cdb_pager_open(p, &storage, &pager_cfg);
}

/* Reads every lid in a fixed order, driving leaf_for -> entry_locate ->
 * get_node -> find_node (comparisons) and load_node (node loads). Returns ns/op
 * over the reads (advisory). */
static cdb_status run_pager_workload(cdb_pager *p, double *ns_per_op)
{
    unsigned i;
    double t0, t1;
    unsigned long ops = 0;
    cdb_status s;

    cdb_pager_perf_reset();
    t0 = now_ns();
    for (i = 0; i < PAGER_LIDS; i++) {
        cdb_page_header h;
        uint64_t lid = (uint64_t)i + 1u; /* lids are 1-based */
        if ((s = cdb_pager_read(p, lid, read_page_buf, &h)) != CDB_OK)
            return s;
        ops++;
    }
    t1 = now_ns();
    *ns_per_op = ops ? (t1 - t0) / (double)ops : 0.0;
    return CDB_OK;
}

/* -------------------------------------------------------- index scan path */

/* Creates the index pager and builds a fixed unique index over the key corpus.
 * Commits on a fixed cadence (bounding dirty anchor nodes) and once at the end,
 * so the scan then runs over a clean, committed tree -- deterministic. */
static cdb_status index_setup(cdb_pager *p, cdb_index *ix)
{
    cdb_faultdev_config fc;
    cdb_header h;
    unsigned i;
    cdb_status s;

    memset(&fc, 0, sizeof fc);
    fc.current = idx_current;
    fc.durable = idx_durable;
    fc.capacity = IDX_DEV_CAP;
    fc.log = idx_log;
    fc.log_cap = sizeof idx_log / sizeof idx_log[0];
    fc.log_data = idx_log_data;
    fc.log_data_cap = IDX_DEV_CAP;
    fc.geometry.program_unit = 1;
    if ((s = cdb_faultdev_init(&idx_fdev, &fc, &idx_storage)) != CDB_OK)
        return s;

    memset(&idx_cfg, 0, sizeof idx_cfg);
    idx_cfg.arena = idx_arena;
    idx_cfg.arena_size = sizeof idx_arena;
    idx_cfg.nodes = idx_nodes;
    idx_cfg.node_cap = IDX_NODES;
    idx_cfg.free_list = idx_free_list;
    idx_cfg.free_cap = sizeof idx_free_list / sizeof idx_free_list[0];

    memset(&h, 0, sizeof h);
    h.order = CDB_ORDER_LITTLE;
    h.layout_flags = CDB_LAYOUT_ADDR64;
    h.default_page_log2 = (uint8_t)PAGE_LOG2;
    for (i = 0; i < 16; i++)
        h.db_id[i] = (uint8_t)(i * 29);
    if ((s = cdb_pager_create(p, &idx_storage, &idx_cfg, &h)) != CDB_OK)
        return s;

    idx_work.bytes = idx_work_bytes;
    idx_work.bytes_size = sizeof idx_work_bytes;
    idx_work.entries = idx_work_entries;
    idx_work.entries_cap = IDX_ENTRIES;
    if ((s = cdb_index_create(ix, p, 1u, CDB_INDEX_FLAG_UNIQUE, &idx_work)) != CDB_OK)
        return s;

    for (i = 0; i < KEY_COUNT; i++) {
        uint8_t val[4];
        idx_key[i][0] = 0xA0u;
        idx_key[i][1] = (uint8_t)((i >> 24) & 0xFFu);
        idx_key[i][2] = (uint8_t)((i >> 16) & 0xFFu);
        idx_key[i][3] = (uint8_t)((i >> 8) & 0xFFu);
        idx_key[i][4] = (uint8_t)(i & 0xFFu);
        idx_key[i][5] = 0u;
        val[0] = (uint8_t)(i & 0xFFu);
        val[1] = (uint8_t)((i >> 8) & 0xFFu);
        val[2] = 0;
        val[3] = 0;
        if ((s = cdb_index_put(ix, idx_key[i], IDX_KLEN, val, sizeof val)) != CDB_OK)
            return s;
        if ((i % IDX_COMMIT_EVERY) == IDX_COMMIT_EVERY - 1u && (s = cdb_pager_commit(p)) != CDB_OK)
            return s;
    }
    return cdb_pager_commit(p);
}

/* Seeks to the first key, then steps a FIXED number of times. Drives descend()
 * (nodes + comparisons) via seek and leaf-crosses via next. Returns ns/op
 * (advisory). */
static cdb_status run_index_workload(cdb_index *ix, double *ns_per_op)
{
    cdb_index_cursor cur;
    unsigned steps;
    double t0, t1;
    unsigned long ops = 0;
    cdb_status s;

    cdb_index_perf_reset();
    t0 = now_ns();
    if ((s = cdb_index_seek(&cur, ix, idx_cursor_page, seek_empty, 0)) != CDB_OK)
        return s;
    for (steps = 0; steps < INDEX_STEPS; steps++) {
        size_t kl, vl;
        int done = 0;
        if ((s = cdb_index_next(&cur, scan_key_buf, sizeof scan_key_buf, &kl, scan_val_buf,
                                sizeof scan_val_buf, &vl, &done))
            != CDB_OK)
            return s;
        if (done)
            break;
        ops++;
    }
    t1 = now_ns();
    *ns_per_op = ops ? (t1 - t0) / (double)ops : 0.0;
    return CDB_OK;
}

/* -------------------------------------------------------- commit path */

/* On the index's committed pager, stage a FIXED set of fresh dirty pages and
 * commit. The reset isolates this snapshot from the index build's commits, so
 * commit_node_flushes/commit_page_seals count only this fixed workload. Returns
 * ns/op (advisory). */
static cdb_status run_commit_workload(cdb_pager *p, double *ns_per_op)
{
    cdb_page_header tmpl;
    unsigned i;
    double t0, t1;
    unsigned long ops = 0;
    cdb_status s;

    cdb_pager_perf_reset();
    memset(&tmpl, 0, sizeof tmpl);
    tmpl.type = CDB_PAGE_TYPE_DATA_TEST;
    tmpl.store_id = 1;

    t0 = now_ns();
    for (i = 0; i < COMMIT_WRITES; i++) {
        uint64_t lid;
        uint8_t body[16];
        if ((s = cdb_pager_alloc(p, &lid)) != CDB_OK)
            return s;
        memset(body, 0, sizeof body);
        body[0] = (uint8_t)(i & 0xFFu);
        body[1] = (uint8_t)((i >> 8) & 0xFFu);
        if ((s = cdb_pager_write(p, lid, &tmpl, body, sizeof body)) != CDB_OK)
            return s;
        ops++;
    }
    if ((s = cdb_pager_commit(p)) != CDB_OK)
        return s;
    t1 = now_ns();
    *ns_per_op = ops ? (t1 - t0) / (double)ops : 0.0;
    return CDB_OK;
}

/* -------------------------------------------------------- main */

int main(void)
{
    cdb_pager pager, idx_pager;
    cdb_index ix;
    cdb_perf_counters key_c, pager_c, index_c, commit_c;
    double key_ns, pager_ns = 0.0, index_ns = 0.0, commit_ns = 0.0;
    cdb_status s;

    build_corpus();
    key_ns = run_key_workload();
    key_c = *cdb_key_perf_read();

    if ((s = pager_setup(&pager)) != CDB_OK) {
        fprintf(stderr, "bench_perf_gate: pager setup failed (status %d)\n", (int)s);
        return 3; /* fail closed */
    }
    if ((s = run_pager_workload(&pager, &pager_ns)) != CDB_OK) {
        fprintf(stderr, "bench_perf_gate: pager workload failed (status %d)\n", (int)s);
        return 3;
    }
    /* Resolve snapshot: captured before the commit workload resets g_pager_pc. */
    pager_c = *cdb_pager_perf_read();

    if ((s = index_setup(&idx_pager, &ix)) != CDB_OK) {
        fprintf(stderr, "bench_perf_gate: index setup failed (status %d)\n", (int)s);
        return 3;
    }
    if ((s = run_index_workload(&ix, &index_ns)) != CDB_OK) {
        fprintf(stderr, "bench_perf_gate: index workload failed (status %d)\n", (int)s);
        return 3;
    }
    index_c = *cdb_index_perf_read();

    /* Commit workload runs on the index's pager and resets g_pager_pc first, so
     * the commit_* fields are isolated from the resolve snapshot above. */
    if ((s = run_commit_workload(&idx_pager, &commit_ns)) != CDB_OK) {
        fprintf(stderr, "bench_perf_gate: commit workload failed (status %d)\n", (int)s);
        return 3;
    }
    commit_c = *cdb_pager_perf_read();

    if (key_c.key_build_bytes == 0 || key_c.key_cmp_bytes == 0 || pager_c.pager_node_loads == 0
        || pager_c.pager_key_cmps == 0 || index_c.index_scan_nodes == 0
        || index_c.index_scan_cmps == 0 || commit_c.commit_node_flushes == 0
        || commit_c.commit_page_seals == 0) {
        fprintf(stderr, "bench_perf_gate: a metric came back zero; workload degenerate\n");
        return 4; /* fail closed: a zero count would make the gate meaningless */
    }

    printf("{\"metrics\":{\"key_build_bytes\":%" PRIu64 ",\"key_cmp_bytes\":%" PRIu64
           ",\"pager_node_loads\":%" PRIu64 ",\"pager_key_cmps\":%" PRIu64
           ",\"index_scan_nodes\":%" PRIu64 ",\"index_scan_cmps\":%" PRIu64
           ",\"commit_node_flushes\":%" PRIu64 ",\"commit_page_seals\":%" PRIu64 "},"
           "\"advisory_ns_per_op\":{\"key_ns\":%.3f,\"pager_ns\":%.3f,"
           "\"index_ns\":%.3f,\"commit_ns\":%.3f}}\n",
           key_c.key_build_bytes, key_c.key_cmp_bytes, pager_c.pager_node_loads,
           pager_c.pager_key_cmps, index_c.index_scan_nodes, index_c.index_scan_cmps,
           commit_c.commit_node_flushes, commit_c.commit_page_seals, key_ns, pager_ns, index_ns,
           commit_ns);
    return 0;
}

#endif /* CDB_PERF_COUNTERS */
