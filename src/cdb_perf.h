/* Deterministic work-metric counters for the Speed-tenet performance-regression
 * gate (#107, slice 1).
 *
 * The gate's oracle is COUNTED WORK, not wall-clock: for a fixed, seeded bench
 * workload the counts are exact and machine-independent, so any increase beyond
 * the baseline band is a genuine regression (topic-deterministic-gates: no flaky
 * gates). Wall-clock is recorded as advisory only and never gates.
 *
 * Zero overhead in the shipped/embeddable build: the counters live behind
 * CDB_PERF_COUNTERS (OFF by default, see the root CMakeLists option). When the
 * flag is OFF, CDB_PERF_INC expands to a no-op that references none of its
 * arguments, so the hot paths compile to byte-identical code -- the Efficiency
 * tenet's "no added instructions in core" invariant. When the flag is ON, the
 * bench builds the library with the counters, reads them, and emits JSON.
 *
 * The counter struct is a plain POD of uint64 fields, caller-/TU-owned, with no
 * heap allocation anywhere -- it honours the no-heap-in-core rule even when the
 * flag is on. */
#ifndef CDB_PERF_H
#define CDB_PERF_H

#include <stdint.h>

/* Work counts for the budgeted critical paths. Slice 1 (#107) covered the key
 * build/compare and pager resolve paths; slice 2 (#113) adds the B+tree range
 * scan and the pager commit path -- eight deterministic work metrics over four
 * named paths. Every field is a flag-gated increment target; none exists in the
 * shipped (CDB_PERF_COUNTERS OFF) build's hot code. */
typedef struct cdb_perf_counters {
    uint64_t key_build_bytes;     /* bytes written building a key (cdb_key) */
    uint64_t key_cmp_bytes;       /* bytes compared in cdb_key_compare */
    uint64_t pager_node_loads;    /* anchor-map nodes loaded in resolve (load_node) */
    uint64_t pager_key_cmps;      /* node-cache comparisons in resolve (find_node) */
    uint64_t index_scan_nodes;    /* B+tree nodes descended/crossed in a scan */
    uint64_t index_scan_cmps;     /* key comparisons in a scan's seek + next */
    uint64_t commit_node_flushes; /* dirty anchor nodes flushed at commit (flush_node) */
    uint64_t commit_page_seals;   /* pages sealed on the write/commit path (pager_seal_page) */
} cdb_perf_counters;

#ifdef CDB_PERF_COUNTERS
/* Instrumented build: add n to a counter field. cptr is always the address of a
 * TU-local static (never NULL), so no null check is needed -- and a null check
 * on a literal address would trip -Waddress under -Werror. */
#define CDB_PERF_INC(cptr, field, n)                                                               \
    do {                                                                                           \
        (cptr)->field += (uint64_t)(n);                                                            \
    } while (0)
#else
/* Shipped build: expands to nothing and references no argument, so the hot path
 * is byte-identical to the pre-instrumentation code. */
#define CDB_PERF_INC(cptr, field, n) ((void)0)
#endif

#endif
