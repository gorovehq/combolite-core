/* Coordinator (cdb_coord.h; spec 5, 5.9, 14.5).
 *
 * Joining, step by step:
 *  1. Scan coord/ and wait until every coordinator that looks alive has
 *     either moved its heartbeat (alive) or stayed still for the dead
 *     timeout (dead).
 *  2. Pick the lowest slot no live coordinator holds and the lowest priority
 *     value no live coordinator uses, and write them as a request to this
 *     session's own lobby file.
 *  3. Settle, scan again, and give up the pick if a live coordinator now
 *     holds the slot, or a live lobby request for the same slot or priority
 *     wins the choose rule. Losers try again with the lost slot or priority
 *     excluded.
 *  4. The winner writes both halves of its slot file (taking over the
 *     counters of a dead previous owner), removes its lobby file, syncs the
 *     directory, and claims the primary role if no live coordinator has it. */
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "cdb_coord.h"
#include "cdb_crc32c.h"
#include "cdb_profile.h"

/* "\x89CDBCRD\n" (spec 14.5.2). */
static const uint8_t coord_magic[8] = {0x89, 0x43, 0x44, 0x42, 0x43, 0x52, 0x44, 0x0A};

/* "\x89CDBPRI\n": the coord/primary election record (ADR-0013 C3, spec 14.5.1). */
static const uint8_t coord_primary_magic[8] = {0x89, 0x43, 0x44, 0x42, 0x50, 0x52, 0x49, 0x0A};

#define COORD_EPOCH 3u /* held-ID ranges (ADR-0013 C1; was 2: blocks) */

/* coord/primary on-disk offsets (ADR-0013 C3, spec 14.5.1). */
#define COORD_PRI_SLOT_OFF 10u
#define COORD_PRI_NSLOTS_OFF 12u
#define COORD_PRI_RESV1_OFF 14u /* [14,16): reserved, must be zero */
#define COORD_PRI_DBID_OFF 16u
#define COORD_PRI_SESSION_OFF 32u
#define COORD_PRI_RESV2_OFF 48u /* [48,508): reserved, must be zero */
#define COORD_PRI_CRC_OFF 508u  /* CRC32C over [0,508) */
#define COORD_PRIMARY_NAME "primary"

/* Held-ID range array on-disk layout (ADR-0013 C1, spec 14.5.2). nranges is one
 * byte at COORD_NRANGES_OFF; then nranges entries of COORD_RANGE_STRIDE bytes
 * each from COORD_RANGES_OFF, every entry three u64s at the field offsets below.
 * CDB_COORD_MAX_RANGES * COORD_RANGE_STRIDE == COORD_RANGES_END - COORD_RANGES_OFF
 * (14 * 24 == 336) fills [COORD_RANGES_OFF, COORD_RANGES_END) exactly, and
 * COORD_RANGES_END is also the status_start field -- named once so the two
 * meanings (end of ranges, start of status) stay in lockstep by construction. */
#define COORD_NRANGES_OFF 152u     /* the nranges byte */
#define COORD_RANGES_OFF 160u      /* first range entry */
#define COORD_RANGE_STRIDE 24u     /* bytes per range entry (three u64s) */
#define COORD_RANGE_STORE_OFF 0u   /* entry field: store id */
#define COORD_RANGE_START_OFF 8u   /* entry field: first held entry id */
#define COORD_RANGE_COUNT_OFF 16u  /* entry field: consecutive ids held */
#define COORD_RANGES_END 496u      /* just past the last range; also status_start */
#define DEFAULT_BEAT_NS 1000000000 /* spec 5.9.6, provisional */
#define DEFAULT_DEAD_AFTER 3u
#define DEFAULT_SETTLE_NS 2000000
#define WALL_STALE_FACTOR                                     \
    10 /* a heartbeat this many dead timeouts old on the wall \
          clock is dead without watching; generous, so a wall \
          clock jumping forward cannot kill a live process */
#define KNOWN_FLAGS                                                                   \
    (CDB_COORD_ALIVE | CDB_COORD_BATON_PENDING | CDB_COORD_JOURNAL | CDB_COORD_LOCKED \
     | CDB_COORD_CLOSED)
#define LOBBY_PREFIX "join."
#define DIR_LOCK "lock"
/* Priority values tried at join: two per slot, so there is always a free one
 * for the sized slot count (ADR-0013 C2; was a fixed 2 * 64). */
#define PRIORITY_LIMIT(c) (2u * (c)->nslots)
/* The slot count a config of 0 selects, by build profile (spec 17, ADR-0013). */
#ifdef CDB_PROFILE_MCU
#define COORD_DEFAULT_MAX 2u
#else
#define COORD_DEFAULT_MAX 64u
#endif
#define BATON_UNIT_NS                                                                           \
    1000u                             /* service window per declared unit of work (spec 5.9.8), \
                                         provisional */
#define MAX_SHARE_NS 3600000000000ull /* the window's work share is capped at an hour */

/* -------------------------------------------------------- work memory (ADR-0013 C2) */

/* The once-allocated per-slot work block holds, in order and each aligned:
 *   peers[nslots]   -- cdb_coord_peer, the live-view of every slot
 *   held[nslots]    -- cdb_lock*, other slots' locks while holding them all
 *   slot_bm         -- one bit per slot: a file exists, from the last listing
 *   lost_bm         -- one bit per slot: fallback join, this slot was lost
 *   lost_prio       -- 2*nslots + 1 bytes: fallback join, this priority was lost
 * Every section is bounded by the slot cap (CDB_COORD_SLOTS_MAX), so the total
 * cannot overflow size_t on any supported host. */
struct coord_layout {
    size_t peers;
    size_t held;
    size_t slot_bm;
    size_t lost_bm;
    size_t lost_prio;
    size_t total;
};

#define COORD_ALIGN 8u
static size_t coord_round_up(size_t n)
{
    return (n + (COORD_ALIGN - 1u)) & ~(size_t)(COORD_ALIGN - 1u);
}

static void coord_layout(unsigned nslots, struct coord_layout *L)
{
    size_t bm = coord_round_up(((size_t)nslots + 7u) / 8u);
    size_t off = 0;
    L->peers = off;
    off += coord_round_up((size_t)nslots * sizeof(cdb_coord_peer));
    L->held = off;
    off += coord_round_up((size_t)nslots * sizeof(cdb_lock *));
    L->slot_bm = off;
    off += bm;
    L->lost_bm = off;
    off += bm;
    L->lost_prio = off;
    off += coord_round_up(2u * (size_t)nslots + 1u);
    L->total = off;
}

size_t cdb_coord_work_size(unsigned nslots)
{
    struct coord_layout L;
    if (nslots == 0)
        nslots = 1;
    if (nslots > CDB_COORD_SLOTS_MAX)
        nslots = CDB_COORD_SLOTS_MAX;
    coord_layout(nslots, &L);
    return L.total;
}

/* Points the coordinator's slot state at the (already zeroed) work block for
 * its sized slot count. */
static void coord_bind_work(cdb_coord *c, void *work)
{
    struct coord_layout L;
    uint8_t *base = (uint8_t *)work;
    coord_layout(c->nslots, &L);
    c->work = work;
    c->peers = (cdb_coord_peer *)(void *)(base + L.peers);
    c->held = (cdb_lock **)(void *)(base + L.held);
    c->slot_bm = base + L.slot_bm;
    c->lost_bm = base + L.lost_bm;
    c->lost_prio = base + L.lost_prio;
}

/* Releases the work block only when the core env-alloc'd it. A caller-owned or
 * db-embedded block (work_owned 0) is left intact -- its memory is the caller's,
 * and its held-lock array must survive for a late cdb_coord_release_all to close
 * the locks. For an env-alloc'd block the still-held other-slot locks live in it,
 * so they are closed before the free (never orphaned). dir_lock and slot_lock
 * live outside the block and are the caller's to release. Idempotent. */
static void coord_free_work(cdb_coord *c)
{
    if (c->work == NULL || !c->work_owned)
        return;
    if (c->held != NULL && c->env.ops != NULL && c->env.ops->lock_close != NULL) {
        unsigned s;
        for (s = 0; s < c->nslots; s++)
            if (c->held[s] != NULL) {
                c->env.ops->lock_close(c->env.ctx, c->held[s]);
                c->held[s] = NULL;
            }
    }
    if (c->env.ops != NULL && c->env.ops->free != NULL)
        c->env.ops->free(c->env.ctx, c->work);
    c->work = NULL;
    c->work_owned = 0;
    c->peers = NULL;
    c->held = NULL;
    c->slot_bm = NULL;
    c->lost_bm = NULL;
    c->lost_prio = NULL;
}

static int bm_test(const uint8_t *bm, unsigned s)
{
    return (int)((unsigned)(bm[s >> 3] >> (s & 7u)) & 1u);
}
static void bm_set(uint8_t *bm, unsigned s)
{
    bm[s >> 3] |= (uint8_t)(1u << (s & 7u));
}

/* -------------------------------------------------------- encoding */

void cdb_coord_encode(const cdb_coord_rec *r, cdb_byte_order order, uint8_t *h)
{
    unsigned i;
    memset(h, 0, CDB_COORD_HALF);
    memcpy(h, coord_magic, sizeof coord_magic);
    h[8] = (uint8_t)order;
    h[9] = (uint8_t)COORD_EPOCH;
    cdb_store_u16(h + 10, r->slot, order);
    h[12] = r->role;
    h[13] = r->flags;
    cdb_store_u16(h + 14, r->priority, order);
    memcpy(h + 16, r->db_id, 16);
    memcpy(h + 32, r->session, 16);
    cdb_store_u64(h + 48, r->principal, order);
    cdb_store_u64(h + 56, r->beat, order);
    cdb_store_u64(h + 64, r->beat_time, order);
    cdb_store_u64(h + 72, r->seq_hwm, order);
    cdb_store_u64(h + 80, r->tx_hwm, order);
    h[88] = r->req_kind;
    h[89] = r->status_op;
    cdb_store_u16(h + 90, r->heat, order);
    cdb_store_u32(h + 92, r->estimate_ms, order);
    cdb_store_u64(h + 96, r->req_time, order);
    cdb_store_u64(h + 104, r->x_total, order);
    cdb_store_u64(h + 112, r->cts, order);
    cdb_store_u64(h + 120, r->x, order);
    cdb_store_u64(h + 128, r->issued, order);
    cdb_store_u64(h + 136, r->clock, order);
    cdb_store_u64(h + 144, r->pinned, order);
    h[COORD_NRANGES_OFF] = r->nranges;
    for (i = 0; i < r->nranges && i < CDB_COORD_MAX_RANGES; i++) {
        uint8_t *e = h + COORD_RANGES_OFF + COORD_RANGE_STRIDE * i;
        cdb_store_u64(e + COORD_RANGE_STORE_OFF, r->ranges[i].store, order);
        cdb_store_u64(e + COORD_RANGE_START_OFF, r->ranges[i].start_id, order);
        cdb_store_u64(e + COORD_RANGE_COUNT_OFF, r->ranges[i].count, order);
    }
    cdb_store_u64(h + COORD_RANGES_END, r->status_start, order);
    cdb_store_u32(h + 508, cdb_crc32c(h, 508), order);
}

/* Bytes [from, to) must be zero. */
static int zero(const uint8_t *h, unsigned from, unsigned to)
{
    for (; from < to; from++)
        if (h[from])
            return 0;
    return 1;
}

/* A held-ID range is id-valid when count >= 1 and its last ID start_id +
 * (count - 1) does not overflow u64 (overflow-safe). */
static int range_id_valid(const struct cdb_coord_range *r)
{
    return r->count >= 1u && r->count - 1u <= UINT64_MAX - r->start_id;
}

/* The canonical invariant (ADR-0013 C1, INV): nranges <= max, every count >= 1
 * and non-overflowing, entries strictly ascending by (store, start_id),
 * non-overlapping, and maximally coalesced (no same-store adjacent pair). A
 * non-canonical array is not a valid persisted state: decode rejects it so no
 * claim/release ever acts on untrusted/forged/torn input. */
static int ranges_canonical(const cdb_coord_rec *r)
{
    unsigned i;
    if (r->nranges > CDB_COORD_MAX_RANGES)
        return 0;
    for (i = 0; i < r->nranges; i++) {
        if (!range_id_valid(&r->ranges[i]))
            return 0;
        if (i > 0) {
            const struct cdb_coord_range *a = &r->ranges[i - 1];
            const struct cdb_coord_range *b = &r->ranges[i];
            if (a->store > b->store)
                return 0; /* not sorted by store */
            if (a->store == b->store) {
                uint64_t gap;
                if (a->start_id >= b->start_id)
                    return 0; /* not strictly ascending within a store */
                gap = b->start_id - a->start_id;
                if (a->count > gap)
                    return 0; /* overlap */
                if (a->count == gap)
                    return 0; /* adjacent, must be one coalesced range */
            }
        }
    }
    return 1;
}

cdb_status cdb_coord_decode(const uint8_t *h, cdb_byte_order order, cdb_coord_rec *r)
{
    unsigned i;
    if (memcmp(h, coord_magic, sizeof coord_magic) != 0 || h[8] != (uint8_t)order)
        return CDB_E_CORRUPT;
    if (cdb_load_u32(h + 508, order) != cdb_crc32c(h, 508))
        return CDB_E_CORRUPT;
    if (h[9] != COORD_EPOCH)
        return CDB_E_UNSUPPORTED;
    memset(r, 0, sizeof *r);
    r->slot = cdb_load_u16(h + 10, order);
    r->role = h[12];
    r->flags = h[13];
    r->priority = cdb_load_u16(h + 14, order);
    memcpy(r->db_id, h + 16, 16);
    memcpy(r->session, h + 32, 16);
    r->principal = cdb_load_u64(h + 48, order);
    r->beat = cdb_load_u64(h + 56, order);
    r->beat_time = cdb_load_u64(h + 64, order);
    r->seq_hwm = cdb_load_u64(h + 72, order);
    r->tx_hwm = cdb_load_u64(h + 80, order);
    r->req_kind = h[88];
    r->status_op = h[89];
    r->heat = cdb_load_u16(h + 90, order);
    r->estimate_ms = cdb_load_u32(h + 92, order);
    r->req_time = cdb_load_u64(h + 96, order);
    r->x_total = cdb_load_u64(h + 104, order);
    r->cts = cdb_load_u64(h + 112, order);
    r->x = cdb_load_u64(h + 120, order);
    r->issued = cdb_load_u64(h + 128, order);
    r->clock = cdb_load_u64(h + 136, order);
    r->pinned = cdb_load_u64(h + 144, order);
    r->nranges = h[COORD_NRANGES_OFF];
    r->status_start = cdb_load_u64(h + COORD_RANGES_END, order);
    if (r->role > CDB_COORD_PRIMARY || (r->flags & ~KNOWN_FLAGS)
        || r->req_kind > CDB_COORD_REQ_RECONCILE || r->nranges > CDB_COORD_MAX_RANGES)
        return CDB_E_MALFORMED;
    if (!zero(h, COORD_NRANGES_OFF + 1u, COORD_RANGES_OFF)
        || !zero(h, COORD_RANGES_OFF + COORD_RANGE_STRIDE * r->nranges, COORD_RANGES_END)
        || !zero(h, 504, 508))
        return CDB_E_MALFORMED;
    for (i = 0; i < r->nranges; i++) {
        const uint8_t *e = h + COORD_RANGES_OFF + COORD_RANGE_STRIDE * i;
        r->ranges[i].store = cdb_load_u64(e + COORD_RANGE_STORE_OFF, order);
        r->ranges[i].start_id = cdb_load_u64(e + COORD_RANGE_START_OFF, order);
        r->ranges[i].count = cdb_load_u64(e + COORD_RANGE_COUNT_OFF, order);
    }
    if (!ranges_canonical(r))
        return CDB_E_MALFORMED;
    return CDB_OK;
}

void cdb_coord_primary_encode(const cdb_coord_primary_rec *r, cdb_byte_order order, uint8_t *h)
{
    memset(h, 0, CDB_COORD_HALF);
    memcpy(h, coord_primary_magic, sizeof coord_primary_magic);
    h[8] = (uint8_t)order;
    h[9] = (uint8_t)CDB_COORD_PRIMARY_EPOCH;
    cdb_store_u16(h + COORD_PRI_SLOT_OFF, r->slot, order);
    cdb_store_u16(h + COORD_PRI_NSLOTS_OFF, r->nslots, order);
    memcpy(h + COORD_PRI_DBID_OFF, r->db_id, 16);
    memcpy(h + COORD_PRI_SESSION_OFF, r->session, 16);
    cdb_store_u32(h + COORD_PRI_CRC_OFF, cdb_crc32c(h, COORD_PRI_CRC_OFF), order);
}

cdb_status cdb_coord_primary_decode(const uint8_t *h, cdb_byte_order order,
                                    cdb_coord_primary_rec *r)
{
    /* A wrong magic, byte order, epoch or CRC is torn/missing to the reader,
     * mapped to CDB_E_CORRUPT (ADR-0013 C3: the epoch is a fixed 1, so an
     * unexpected epoch is torn, not UNSUPPORTED). */
    if (memcmp(h, coord_primary_magic, sizeof coord_primary_magic) != 0 || h[8] != (uint8_t)order
        || h[9] != (uint8_t)CDB_COORD_PRIMARY_EPOCH)
        return CDB_E_CORRUPT;
    if (cdb_load_u32(h + COORD_PRI_CRC_OFF, order) != cdb_crc32c(h, COORD_PRI_CRC_OFF))
        return CDB_E_CORRUPT;
    /* Every reserved byte must be zero: a forged/garbage record with a valid CRC
     * is still rejected fail-closed (spec 14.6.5). */
    if (!zero(h, COORD_PRI_RESV1_OFF, COORD_PRI_DBID_OFF)
        || !zero(h, COORD_PRI_RESV2_OFF, COORD_PRI_CRC_OFF))
        return CDB_E_MALFORMED;
    memset(r, 0, sizeof *r);
    r->slot = cdb_load_u16(h + COORD_PRI_SLOT_OFF, order);
    r->nslots = cdb_load_u16(h + COORD_PRI_NSLOTS_OFF, order);
    memcpy(r->db_id, h + COORD_PRI_DBID_OFF, 16);
    memcpy(r->session, h + COORD_PRI_SESSION_OFF, 16);
    return CDB_OK;
}

int cdb_coord_beats(const cdb_coord_brief *a, const cdb_coord_brief *b)
{
    if (a->req_time != b->req_time)
        return a->req_time < b->req_time;
    if (a->priority != b->priority)
        return a->priority < b->priority;
    return memcmp(a->session, b->session, 16) < 0;
}

static void brief_of(const cdb_coord_rec *r, cdb_coord_brief *b)
{
    b->slot = r->slot;
    b->role = r->role;
    b->req_kind = r->req_kind;
    b->priority = r->priority;
    memcpy(b->session, r->session, 16);
    b->req_time = r->req_time;
    b->clock = r->clock;
    b->pinned = r->pinned;
    b->cts = r->cts;
    b->issued = r->issued;
    b->x = r->x;
    b->x_total = r->x_total;
    b->beat_time = r->beat_time;
    b->status_op = r->status_op;
    b->estimate_ms = r->estimate_ms;
}

/* -------------------------------------------------------- clocks */

/* The monotonic clock; without one, the wall clock; without either, 0. */
static int64_t mono_now(cdb_coord *c)
{
    int64_t ns;
    if (c->env.ops->mono != NULL && c->env.ops->mono(c->env.ctx, &ns) == CDB_OK)
        return ns;
    if (c->env.ops->now != NULL && c->env.ops->now(c->env.ctx, &ns) == CDB_OK)
        return ns;
    return 0;
}

static int wall_now(cdb_coord *c, int64_t *ns)
{
    return c->env.ops->now != NULL && c->env.ops->now(c->env.ctx, ns) == CDB_OK;
}

int64_t cdb_coord_clock(cdb_coord *c)
{
    return mono_now(c) + c->offset;
}

static uint64_t clock_us(cdb_coord *c)
{
    int64_t t = cdb_coord_clock(c);
    return t > 0 ? (uint64_t)(t / 1000) : 0u;
}

static int64_t dead_ns(const cdb_coord *c)
{
    return c->cfg.beat_ns * (int64_t)c->cfg.dead_after;
}

/* A heartbeat time far older than the dead timeout on the wall clock. */
static int wall_stale(cdb_coord *c, uint64_t beat_time_us)
{
    int64_t wall;
    uint64_t now_us;
    if (!wall_now(c, &wall) || wall <= 0)
        return 0;
    now_us = (uint64_t)(wall / 1000);
    return now_us > beat_time_us
           && now_us - beat_time_us > (uint64_t)(dead_ns(c) / 1000) * (uint64_t)WALL_STALE_FACTOR;
}

/* The lock shared with the responder (cdb_coord.h). Public calls take it
 * once and call each other only through their static bodies, so it is held
 * exactly once wherever pause_for runs. */
static void mx_lock(cdb_coord *c)
{
    if (c->mx != NULL)
        (void)c->env.ops->mutex_lock(c->env.ctx, c->mx);
}

static void mx_unlock(cdb_coord *c)
{
    if (c->mx != NULL)
        (void)c->env.ops->mutex_unlock(c->env.ctx, c->mx);
}

/* Sleeps without the shared lock, so a wait (for the baton, a settle) never
 * holds the responder up. */
static void pause_for(cdb_coord *c, int64_t ns)
{
    if (c->env.ops->sleep != NULL) {
        mx_unlock(c);
        c->env.ops->sleep(c->env.ctx, ns);
        mx_lock(c);
    }
}

/* -------------------------------------------------------- files */

/* Reads a slot or lobby file and keeps the valid half with the higher
 * heartbeat counter (spec 14.5.1). *valid is 0 for a missing file, a file of
 * another database, or one with no valid half. */
static cdb_status read_file(cdb_coord *c, const char *path, unsigned halves, cdb_coord_rec *out,
                            int *valid)
{
    uint8_t h[CDB_COORD_HALF];
    cdb_coord_rec r;
    cdb_storage st;
    unsigned i;
    cdb_status s;

    *valid = 0;
    s = c->env.ops->open(c->env.ctx, path, CDB_ENV_READONLY, &st);
    if (s == CDB_E_NOT_FOUND)
        return CDB_OK;
    if (s != CDB_OK)
        return s;
    for (i = 0; i < halves; i++) {
        if (cdb_storage_read(&st, (uint64_t)i * CDB_COORD_HALF, h, sizeof h) != CDB_OK)
            continue;
        if (cdb_coord_decode(h, c->order, &r) != CDB_OK || memcmp(r.db_id, c->me.db_id, 16) != 0)
            continue;
        if (!*valid || r.beat > out->beat) {
            *out = r;
            *valid = 1;
        }
    }
    cdb_storage_close(&st);
    return CDB_OK;
}

/* #42 FR2: a busy op with no measured progress basis still publishes a finite,
 * conservative estimate for the non-baton op kinds
 * (RECONCILE/COMPACT/GRAPH/RECOVER/REBASE, spec 5.8), so a waiter's bounded
 * wait (spec 5.9.5) has a value to read for any live holder. COMMIT's basis is
 * the baton's x/x_total, so without it COMMIT stays UNKNOWN here; an unknown op
 * is unknown too. Returning non-UNKNOWN for exactly the five non-baton kinds is
 * also how measured_estimate recognises them (measured basis applies to those
 * five without the baton; #67). */
static uint32_t conservative_estimate(uint8_t op)
{
    switch (op) {
    case CDB_COORD_OP_RECONCILE:
    case CDB_COORD_OP_COMPACT:
    case CDB_COORD_OP_GRAPH:
    case CDB_COORD_OP_RECOVER:
    case CDB_COORD_OP_REBASE: return CDB_COORD_ESTIMATE_CONSERVATIVE_MS;
    default: return CDB_COORD_ESTIMATE_UNKNOWN;
    }
}

/* A completion estimate (ms) measured from the operation's own progress, on the
 * same basis the baton uses: the time elapsed so far scaled by the work left
 * over the work done (x/x_total); else, for a non-baton op with no work
 * counters, the bare elapsed time since the operation began, bounded below the
 * conservative constant. Returns CDB_COORD_ESTIMATE_UNKNOWN when there is no
 * measured basis (no clock reading, no time elapsed yet, an op kind with no
 * measurable progress, or a baton op with no progress published), so estimate_of
 * can fall back.
 *
 * #67 (spec 5.9.6): the five non-baton busy op kinds take this measured basis
 * WITHOUT having to hold the baton (issued), so a waiter's bounded wait (#42)
 * reads a realistic bound instead of the flat conservative constant. COMMIT
 * keeps the baton's x/x_total basis (issued required), so a COMMIT without
 * progress still falls back to UNKNOWN as before. A measurement is kept distinct
 * from the conservative-constant fallback by construction: this never returns
 * exactly CDB_COORD_ESTIMATE_CONSERVATIVE_MS (a result landing there is nudged
 * down 1 ms), so holder_outlasts's value test still tells a genuine measurement
 * from a fallback without any stored flag (#67 FR5). Every path is finite and
 * clamped below the UNKNOWN sentinel for any record values, including hostile or
 * corrupt ones (x_total < x, now_us <= status_start): the waiter's hard cap
 * (CDB_TX_WAIT_HARD_CAP_MS) remains the absolute bound regardless. */
static uint32_t measured_estimate(const cdb_coord_rec *me, uint64_t now_us)
{
    int non_baton = conservative_estimate(me->status_op) != CDB_COORD_ESTIMATE_UNKNOWN;
    int baton = me->status_op == CDB_COORD_OP_COMMIT && me->issued != 0;
    uint64_t elapsed_us;
    uint32_t ms;

    if (!non_baton && !baton)
        return CDB_COORD_ESTIMATE_UNKNOWN; /* op kind with no measurable progress */
    if (me->status_start == 0 || now_us <= me->status_start)
        return CDB_COORD_ESTIMATE_UNKNOWN; /* no clock reading, or no time elapsed yet */
    elapsed_us = now_us - me->status_start;

    if (me->x > 0 && me->x_total >= me->x) {
        /* Basis A/B: the elapsed time scaled by work-left over work-done. */
        double v = (double)elapsed_us * (double)(me->x_total - me->x) / (double)me->x / 1000.0;
        if (v >= (double)(CDB_COORD_ESTIMATE_UNKNOWN - 1u))
            ms = CDB_COORD_ESTIMATE_UNKNOWN - 1u;
        else
            ms = (uint32_t)v;
    } else if (non_baton) {
        /* Basis C: no work counters — the elapsed time since the op began,
         * bounded below the conservative constant, so this measured path can
         * never read as more pessimistic than the flat fallback and a hostile
         * status_start cannot push a non-baton wait past the constant here. */
        uint64_t e = elapsed_us / 1000u;
        if (e >= CDB_COORD_ESTIMATE_CONSERVATIVE_MS)
            e = CDB_COORD_ESTIMATE_CONSERVATIVE_MS - 1u;
        ms = (uint32_t)e;
    } else {
        /* A COMMIT holding the baton but with no progress published yet. */
        return CDB_COORD_ESTIMATE_UNKNOWN;
    }

    /* Keep a measurement distinct from the conservative-constant fallback, so
     * measured vs. fallback stays decidable by value alone (#67 FR5). */
    if (ms == CDB_COORD_ESTIMATE_CONSERVATIVE_MS)
        ms = CDB_COORD_ESTIMATE_CONSERVATIVE_MS - 1u;
    return ms;
}

/* The status estimate (spec 5.8, offset 92): how long the current operation
 * still expects to take, in ms, as of now. A measured estimate from the op's
 * own progress is the sharpest basis (measured_estimate); without one a busy
 * non-baton op falls back to a conservative constant (#42 FR2), and a COMMIT
 * without baton progress or an unknown op kind stays UNKNOWN; idle is 0. */
static uint32_t estimate_of(const cdb_coord_rec *me, uint64_t now_us)
{
    uint32_t m;
    if (me->status_op == CDB_COORD_OP_IDLE)
        return 0;
    m = measured_estimate(me, now_us);
    if (m != CDB_COORD_ESTIMATE_UNKNOWN)
        return m;
    return conservative_estimate(me->status_op);
}

/* Writes this coordinator's record to the next half. Every write counts as
 * a heartbeat, so the counter always rises and the newest half wins. */
static cdb_status write_half(cdb_coord *c)
{
    uint8_t h[CDB_COORD_HALF];
    cdb_status s;
    c->me.beat++;
    c->me.beat_time = clock_us(c);
    if (c->me.role == CDB_COORD_PRIMARY)
        c->me.clock = c->me.beat_time;
    c->me.estimate_ms = estimate_of(&c->me, c->me.beat_time);
    cdb_coord_encode(&c->me, c->order, h);
    if ((s = cdb_storage_program(&c->st, (uint64_t)c->next_half * CDB_COORD_HALF, h, sizeof h))
        != CDB_OK)
        return s;
    c->next_half ^= 1u;
    c->wrote_at = mono_now(c);
    return CDB_OK;
}

static void slot_path(const cdb_coord *c, unsigned slot, char *out)
{
    snprintf(out, CDB_COORD_PATH, "%s/%u", c->dir, slot);
}

static void lobby_path(const cdb_coord *c, const uint8_t *session, char *out)
{
    static const char hex[] = "0123456789abcdef";
    char name[2 * 16 + 1];
    unsigned i;
    for (i = 0; i < 16; i++) {
        name[2 * i] = hex[session[i] >> 4];
        name[2 * i + 1] = hex[session[i] & 15u];
    }
    name[32] = '\0';
    snprintf(out, CDB_COORD_PATH, "%s/" LOBBY_PREFIX "%s", c->dir, name);
}

/* -------------------------------------------------------- scanning */

struct names {
    uint8_t *bm;  /* bit s set: coord/<s> exists; NULL while only sizing */
    unsigned cap; /* bits in bm (the sized slot count) */
    unsigned hi;  /* one past the highest valid slot name seen */
    char lobby[CDB_COORD_MAX_LOBBY][48];
    unsigned nlobby;
};

/* A slot name is one to five decimal digits with no leading zero, naming a
 * slot 0..CDB_COORD_SLOTS_MAX-1 (ADR-0013 C2; was two digits, cap 64). A
 * six-digit, leading-zero, non-digit or out-of-range name is not a slot and is
 * ignored -- fail-closed: an untrusted on-disk listing never sizes past the cap
 * or sets a bit out of bounds. */
static int on_name(void *arg, const char *name)
{
    struct names *n = (struct names *)arg;
    size_t len = strlen(name), i;
    if (len >= 1 && len <= 5) {
        unsigned v = 0;
        if (len > 1 && name[0] == '0')
            return 0; /* no leading zero */
        for (i = 0; i < len; i++) {
            if (name[i] < '0' || name[i] > '9')
                return 0;
            v = v * 10u + (unsigned)(name[i] - '0');
        }
        if (v >= CDB_COORD_SLOTS_MAX)
            return 0; /* out of range */
        if (v + 1u > n->hi)
            n->hi = v + 1u;
        if (n->bm != NULL && v < n->cap)
            bm_set(n->bm, v);
    } else if (len == sizeof LOBBY_PREFIX - 1 + 32
               && strncmp(name, LOBBY_PREFIX, sizeof LOBBY_PREFIX - 1) == 0
               && n->nlobby < CDB_COORD_MAX_LOBBY) {
        memcpy(n->lobby[n->nlobby++], name, len + 1);
    }
    return 0;
}

/* Whether slot s's owner holds its lock (spec 5.8): an attempt that does
 * not wait, released at once when it succeeds. A slot this coordinator holds
 * itself (cdb_coord_hold_all) has no other owner. */
static cdb_status lock_held(cdb_coord *c, unsigned s, const char *path, int *held)
{
    cdb_lock *l;
    cdb_status st;
    if (c->held[s] != NULL) {
        *held = 0;
        return CDB_OK;
    }
    st = c->env.ops->lock_open(c->env.ctx, path, 1, &l);
    if (st == CDB_E_BUSY) {
        *held = 1;
        return CDB_OK;
    }
    if (st != CDB_OK)
        return st;
    c->env.ops->lock_close(c->env.ctx, l);
    *held = 0;
    return CDB_OK;
}

/* Reads every slot and lobby file and updates what is known about the
 * others: which are alive, which holds the primary role. A slot that says
 * it uses lock liveness is alive while its lock is held (spec 5.8). Any
 * other is alive while its counter has moved within the dead timeout, as
 * measured here; without a monotonic clock nothing can be measured and it
 * counts as dead. */
static cdb_status scan(cdb_coord *c)
{
    struct names n;
    cdb_coord_rec r;
    char path[CDB_COORD_PATH];
    int64_t now = mono_now(c);
    unsigned s, i;
    int valid;
    cdb_status st;

    unsigned prev_hi = c->hi, top;
    memset(&n, 0, sizeof n);
    n.bm = c->slot_bm;
    n.cap = c->nslots;
    memset(c->slot_bm, 0, ((size_t)c->nslots + 7u) / 8u);
    if (c->env.ops->list != NULL
        && (st = c->env.ops->list(c->env.ctx, c->dir, on_name, &n)) != CDB_OK)
        return st;
    c->hi = n.hi; /* one past the highest listed slot */
    c->live_others = 0;
    c->primary = -1;
    c->max_cts = 0;
    c->journals_others = 0;
    c->min_pin = 0;
    c->scanned_at = now;
    /* Visit every slot up to the higher of this listing's extent and the last
     * one, so a peer that just lost its file is cleared, never left stale. */
    top = n.hi > prev_hi ? n.hi : prev_hi;
    for (s = 0; s < top; s++) {
        cdb_coord_peer *p = &c->peers[s];
        if (!bm_test(c->slot_bm, s)) {
            p->seen = p->live = 0;
            continue;
        }
        slot_path(c, s, path);
        if ((st = read_file(c, path, 2, &r, &valid)) != CDB_OK)
            return st;
        /* Fencing counts every baton ever published, by the living or the
         * dead (spec 5.9.8). */
        if (valid && memcmp(r.session, c->me.session, 16) != 0) {
            if (r.cts > c->max_cts)
                c->max_cts = r.cts;
            if (r.flags & CDB_COORD_JOURNAL)
                c->journals_others++;
        }
        if (!valid || !(r.flags & CDB_COORD_ALIVE) || r.role == CDB_COORD_FREE
            || memcmp(r.session, c->me.session, 16) == 0) {
            p->seen = p->live = 0;
            continue;
        }
        if (c->use_locks && (r.flags & CDB_COORD_LOCKED)) {
            int held;
            if ((st = lock_held(c, s, path, &held)) != CDB_OK)
                return st;
            if (!p->seen || memcmp(p->b.session, r.session, 16) != 0 || p->b.cts != r.cts
                || p->b.issued != r.issued || p->b.x != r.x)
                p->moved_at = now;
            p->seen = p->confirmed = p->by_lock = 1;
            p->beat = r.beat;
            p->changed_at = now;
            brief_of(&r, &p->b);
            p->live = held;
        } else if (!p->seen || p->by_lock || memcmp(p->b.session, r.session, 16) != 0) {
            /* First sight: alive until watched for the dead timeout, unless
             * the wall clock already shows it long dead. */
            p->seen = 1;
            p->confirmed = 0;
            p->by_lock = 0;
            p->beat = r.beat;
            p->changed_at = wall_stale(c, r.beat_time) ? now - dead_ns(c) : now;
            p->moved_at = now;
        } else {
            if (p->beat != r.beat) {
                p->confirmed = 1;
                p->beat = r.beat;
                p->changed_at = now;
            }
            if (p->b.cts != r.cts || p->b.issued != r.issued || p->b.x != r.x)
                p->moved_at = now;
        }
        if (!p->by_lock) {
            brief_of(&r, &p->b);
            p->live = c->have_mono && now - p->changed_at < dead_ns(c);
        }
        if (p->live) {
            c->live_others++;
            if (r.pinned != 0 && (c->min_pin == 0 || r.pinned < c->min_pin))
                c->min_pin = r.pinned;
            if (r.role == CDB_COORD_PRIMARY && c->primary < 0) {
                c->primary = (int)s;
                c->primary_slot = s; /* a subordinate's view of the live primary (C3) */
            }
        }
    }
    /* Lobby files live for one settle interval; one that is long stale on
     * the wall clock was left by a crashed joiner and is removed. */
    lobby_path(c, c->me.session, path);
    c->nlobby = 0;
    for (i = 0; i < n.nlobby; i++) {
        char lp[CDB_COORD_PATH];
        cdb_coord_lobby *l;
        snprintf(lp, sizeof lp, "%s/%s", c->dir, n.lobby[i]);
        if (strcmp(lp, path) == 0)
            continue;
        if ((st = read_file(c, lp, 1, &r, &valid)) != CDB_OK)
            return st;
        if (!valid || r.req_kind != CDB_COORD_REQ_JOIN)
            continue;
        if (wall_stale(c, r.beat_time)) {
            (void)c->env.ops->remove(c->env.ctx, lp);
            continue;
        }
        l = &c->lobby[c->nlobby++];
        memcpy(l->name, n.lobby[i], sizeof l->name);
        l->live = 1;
        brief_of(&r, &l->b);
    }
    return CDB_OK;
}

/* Scans until every coordinator that looks alive has been watched long
 * enough to be sure: its counter moved, or the dead timeout passed. */
static cdb_status settle_liveness(cdb_coord *c)
{
    cdb_status s;
    for (;;) {
        unsigned i;
        int unsure = 0;
        if ((s = scan(c)) != CDB_OK)
            return s;
        for (i = 0; i < c->hi; i++)
            if (c->peers[i].live && !c->peers[i].confirmed)
                unsure = 1;
        if (!unsure || !c->have_mono)
            return CDB_OK;
        pause_for(c, c->cfg.beat_ns / 4 > c->cfg.settle_ns ? c->cfg.beat_ns / 4 : c->cfg.settle_ns);
    }
}

/* A subordinate keeps its clock at or ahead of the primary's published
 * clock, so its stamps never run behind it (spec 14.5.3). */
static void follow_clock(cdb_coord *c)
{
    uint64_t pclock;
    int64_t t, mine;
    if (c->primary < 0)
        return;
    pclock = c->peers[c->primary].b.clock;
    if (pclock > (uint64_t)(INT64_MAX / 1000))
        return;
    t = (int64_t)(pclock * 1000u);
    mine = cdb_coord_clock(c);
    if (t > mine)
        c->offset += t - mine;
}

/* -------------------------------------------------------- roles */

/* Claims the primary role through append -> settle -> choose (spec 5.2,
 * 5.5). A live primary already holding it makes this one a subordinate. */
static cdb_status elect(cdb_coord *c)
{
    cdb_coord_brief mine;
    uint8_t kind = c->me.req_kind; /* a baton request waiting meanwhile is kept */
    uint64_t at = c->me.req_time;
    unsigned i;
    int win = 1;
    cdb_status s;

    if ((s = scan(c)) != CDB_OK)
        return s;
    if (c->primary < 0) {
        c->me.req_kind = CDB_COORD_REQ_PRIMARY;
        c->me.req_time = clock_us(c);
        if ((s = write_half(c)) != CDB_OK)
            return s;
        pause_for(c, c->cfg.settle_ns);
        if ((s = scan(c)) != CDB_OK)
            return s;
        brief_of(&c->me, &mine);
        if (c->primary >= 0)
            win = 0;
        for (i = 0; i < c->hi && win; i++)
            if (c->peers[i].live && c->peers[i].b.req_kind == CDB_COORD_REQ_PRIMARY
                && cdb_coord_beats(&c->peers[i].b, &mine))
                win = 0;
    } else {
        win = 0;
    }
    c->me.role = (uint8_t)(win ? CDB_COORD_PRIMARY : CDB_COORD_SUB);
    c->me.req_kind = kind == CDB_COORD_REQ_BATON ? kind : (uint8_t)CDB_COORD_REQ_NONE;
    c->me.req_time = kind == CDB_COORD_REQ_BATON ? at : 0u;
    if (!win)
        follow_clock(c);
    return write_half(c);
}

/* Becomes the owner of slot s, carrying over the counters, held blocks and
 * journal flag of a dead previous owner (spec 5.9.2, 5.9.5): both halves are
 * rewritten so nothing of the old session can win the half comparison. With
 * the lock hook, the caller already holds the slot's lock; lobby is NULL. */
static cdb_status take_slot(cdb_coord *c, unsigned s, uint16_t priority, const char *lobby)
{
    cdb_coord_rec old;
    int valid;
    cdb_status st;

    slot_path(c, s, c->path);
    if ((st = read_file(c, c->path, 2, &old, &valid)) != CDB_OK)
        return st;
    c->me.slot = (uint16_t)s;
    c->me.priority = priority;
    c->me.role = CDB_COORD_SUB;
    c->me.flags = (uint8_t)(CDB_COORD_ALIVE | (c->use_locks ? CDB_COORD_LOCKED : 0u));
    c->me.req_kind = CDB_COORD_REQ_NONE;
    c->me.req_time = 0;
    if (valid) {
        c->me.beat = old.beat;
        c->me.seq_hwm = old.seq_hwm;
        c->me.tx_hwm = old.tx_hwm;
        c->me.cts = old.cts; /* its last baton; a dead session's baton is not held */
        c->me.flags = (uint8_t)(c->me.flags | (old.flags & CDB_COORD_JOURNAL));
        c->me.nranges = old.nranges;
        memcpy(c->me.ranges, old.ranges, sizeof old.ranges);
    }
    if ((st = c->env.ops->open(c->env.ctx, c->path, CDB_ENV_CREATE, &c->st)) != CDB_OK)
        return st;
    c->next_half = 0;
    if ((st = write_half(c)) != CDB_OK || (st = write_half(c)) != CDB_OK
        || (st = cdb_storage_sync(&c->st)) != CDB_OK) {
        cdb_storage_close(&c->st);
        return st;
    }
    c->joined = 1;
    /* The lobby file goes before the directory sync, so a crash never
     * leaves it durable behind a durable slot file. */
    if (lobby != NULL)
        (void)c->env.ops->remove(c->env.ctx, lobby);
    return c->env.ops->sync_dir(c->env.ctx, c->dir);
}

static void dir_lock_path(const cdb_coord *c, char *out)
{
    snprintf(out, CDB_COORD_PATH, "%s/" DIR_LOCK, c->dir);
}

static void unlock(cdb_coord *c, cdb_lock **l)
{
    if (*l != NULL) {
        c->env.ops->lock_close(c->env.ctx, *l);
        *l = NULL;
    }
}

/* -------------------------------------------------------- coord/primary (ADR-0013 C3) */

static void primary_path(const cdb_coord *c, char *out)
{
    snprintf(out, CDB_COORD_PATH, "%s/" COORD_PRIMARY_NAME, c->dir);
}

/* Takes coord/primary's lock exclusively without waiting (ADR-0013 C3): CDB_OK
 * and c->primary_lock set when this coordinator now holds it (so it is the
 * primary), CDB_E_BUSY when a live primary holds it. The primary keeps the lock
 * for the session; a subordinate test-locks it only to re-elect. */
static cdb_status take_primary(cdb_coord *c)
{
    char path[CDB_COORD_PATH];
    primary_path(c, path);
    return c->env.ops->lock_open(c->env.ctx, path, 1, &c->primary_lock);
}

/* Reads coord/primary once. *have is 1 only for a valid record of this database
 * (magic/order/epoch/CRC ok and db_id matches); a torn, missing, foreign or
 * malformed record is *have 0 -- torn/missing to the reader (fail-closed). A
 * decode that returns CDB_E_MALFORMED (valid CRC, nonzero reserved) is surfaced
 * so a forged record is not silently treated as merely absent. */
static cdb_status read_primary_once(cdb_coord *c, cdb_coord_primary_rec *r, int *have)
{
    uint8_t h[CDB_COORD_HALF];
    char path[CDB_COORD_PATH];
    cdb_storage st;
    cdb_status s, d;

    *have = 0;
    primary_path(c, path);
    s = c->env.ops->open(c->env.ctx, path, CDB_ENV_READONLY, &st);
    if (s == CDB_E_NOT_FOUND)
        return CDB_OK;
    if (s != CDB_OK)
        return s;
    if (cdb_storage_read(&st, 0, h, sizeof h) != CDB_OK) {
        cdb_storage_close(&st);
        return CDB_OK; /* short/torn read: treated as missing */
    }
    cdb_storage_close(&st);
    d = cdb_coord_primary_decode(h, c->order, r);
    if (d == CDB_E_MALFORMED)
        return CDB_E_MALFORMED;
    if (d != CDB_OK || memcmp(r->db_id, c->me.db_id, 16) != 0)
        return CDB_OK; /* torn/missing/foreign */
    *have = 1;
    return CDB_OK;
}

/* Reads coord/primary while the lock is held by a live primary (it may be
 * mid-rewrite): re-reads each settle interval up to the dead timeout, then
 * CDB_E_BUSY (D3). *have is 1 and r filled on a valid record. CDB_E_MALFORMED
 * if the record is forged (nonzero reserved). */
static cdb_status read_primary_wait(cdb_coord *c, cdb_coord_primary_rec *r, int *have)
{
    int64_t start = mono_now(c);
    cdb_status s;
    for (;;) {
        if ((s = read_primary_once(c, r, have)) != CDB_OK)
            return s; /* CDB_E_MALFORMED or an IO error */
        if (*have)
            return CDB_OK;
        if (!c->have_mono || mono_now(c) - start >= dead_ns(c))
            return CDB_E_BUSY;
        pause_for(c, c->cfg.settle_ns);
    }
}

/* Writes this coordinator's coord/primary record in place and syncs it, then
 * syncs the coord directory (ADR-0013 C3). Reviewer change 1: the record always
 * carries the in-memory nslots this coordinator adopted at join -- never a value
 * read back from the (possibly torn) record -- so the count never changes while
 * the store is in use (spec 5.2, invariant I1). In lock mode the primary holds
 * primary_lock while writing; in fallback it writes unlocked (D2). */
static cdb_status write_primary(cdb_coord *c)
{
    uint8_t h[CDB_COORD_HALF];
    cdb_coord_primary_rec r;
    char path[CDB_COORD_PATH];
    cdb_storage st;
    cdb_status s;

    memset(&r, 0, sizeof r);
    r.slot = c->me.slot;
    r.nslots = (uint16_t)c->nslots; /* in-memory nslots (reviewer change 1) */
    memcpy(r.db_id, c->me.db_id, 16);
    memcpy(r.session, c->me.session, 16);
    cdb_coord_primary_encode(&r, c->order, h);
    primary_path(c, path);
    if ((s = c->env.ops->open(c->env.ctx, path, CDB_ENV_CREATE, &st)) != CDB_OK)
        return s;
    s = cdb_storage_program(&st, 0, h, sizeof h);
    if (s == CDB_OK)
        s = cdb_storage_sync(&st);
    cdb_storage_close(&st);
    if (s != CDB_OK)
        return s;
    c->primary_slot = c->me.slot;
    return c->env.ops->sync_dir(c->env.ctx, c->dir);
}

/* Removes coord/primary (the last close under hold_all). Idempotent: a missing
 * file is not an error. */
static cdb_status remove_primary(cdb_coord *c)
{
    char path[CDB_COORD_PATH];
    cdb_status s;
    primary_path(c, path);
    s = c->env.ops->remove(c->env.ctx, path);
    return (s == CDB_E_NOT_FOUND) ? CDB_OK : s;
}

/* Whether any listed slot file's lock is currently held (its owner is alive,
 * spec 5.8): probes only the slots that have a file, never 0..cap (no open
 * storm). Lock mode only (the caller checks use_locks). Used at join to tell a
 * re-election (a dead primary but live subordinates -> keep the count) from a
 * fresh sizing (nobody alive). */
static cdb_status any_live_slot(cdb_coord *c, int *alive)
{
    struct names n;
    uint8_t lbm[(CDB_COORD_SLOTS_MAX + 7u)
                / 8u]; /* local file set; the engine's bitmap is left alone */
    char path[CDB_COORD_PATH];
    unsigned s;
    cdb_status st;

    *alive = 0;
    memset(&n, 0, sizeof n);
    n.bm = lbm;
    n.cap = CDB_COORD_SLOTS_MAX;
    memset(lbm, 0, sizeof lbm);
    if (c->env.ops->list != NULL
        && (st = c->env.ops->list(c->env.ctx, c->dir, on_name, &n)) != CDB_OK)
        return st;
    for (s = 0; s < n.hi && !*alive; s++) {
        cdb_lock *l;
        if (!bm_test(lbm, s))
            continue;
        slot_path(c, s, path);
        st = c->env.ops->lock_open(c->env.ctx, path, 1, &l);
        if (st == CDB_E_BUSY) {
            *alive = 1;
        } else if (st == CDB_OK) {
            c->env.ops->lock_close(c->env.ctx, l);
        } else {
            return st;
        }
    }
    return CDB_OK;
}

/* Takes coord/lock shared, so no process removes the working directory while
 * this one joins (spec 5.9.5). A process removing it holds the lock
 * exclusively for a moment, and may have removed the folder: this waits it
 * out, recreating the folder, for at most the dead timeout. */
static cdb_status lock_dir_shared(cdb_coord *c, const char *parent)
{
    char path[CDB_COORD_PATH];
    int64_t start = mono_now(c);
    cdb_status s;
    dir_lock_path(c, path);
    for (;;) {
        s = c->env.ops->lock_open(c->env.ctx, path, 0, &c->dir_lock);
        if (s == CDB_OK)
            return CDB_OK;
        if (s != CDB_E_BUSY && s != CDB_E_NOT_FOUND)
            return s;
        if (!c->have_mono || mono_now(c) - start >= dead_ns(c))
            return CDB_E_BUSY;
        pause_for(c, c->cfg.settle_ns);
        if (s == CDB_E_NOT_FOUND) {
            if ((s = c->env.ops->mkdir(c->env.ctx, parent)) != CDB_OK
                || (s = c->env.ops->mkdir(c->env.ctx, c->dir)) != CDB_OK)
                return s;
        }
    }
}

/* With the lock hook: the lowest slot whose lock this coordinator gets, and
 * whose journal it can adopt, is its own; the system settles any race
 * between joiners (spec 5.9.5). */
static cdb_status join_by_lock(cdb_coord *c, cdb_coord_adoptable_fn adoptable, void *arg)
{
    char path[CDB_COORD_PATH];
    unsigned slot, p, i;
    cdb_status s;

    for (slot = 0; slot < c->nslots; slot++) {
        cdb_coord_rec old;
        int valid;
        slot_path(c, slot, path);
        s = c->env.ops->lock_open(c->env.ctx, path, 1, &c->slot_lock);
        if (s == CDB_E_BUSY)
            continue;
        if (s != CDB_OK)
            return s;
        if (adoptable == NULL)
            break;
        if ((s = read_file(c, path, 2, &old, &valid)) != CDB_OK) {
            unlock(c, &c->slot_lock);
            return s;
        }
        if (!valid || !(old.flags & CDB_COORD_JOURNAL) || adoptable(arg, slot))
            break;
        unlock(c, &c->slot_lock); /* its journal waits for one that can */
    }
    if (slot == c->nslots)
        return CDB_E_BUSY;
    for (p = 1; p <= PRIORITY_LIMIT(c); p++) {
        int used = 0;
        for (i = 0; i < c->hi && !used; i++)
            used = i != slot && c->peers[i].live && c->peers[i].b.priority == p;
        if (!used)
            break;
    }
    if (p > PRIORITY_LIMIT(c) || (s = take_slot(c, slot, (uint16_t)p, NULL)) != CDB_OK) {
        unlock(c, &c->slot_lock);
        return p > PRIORITY_LIMIT(c) ? CDB_E_BUSY : s;
    }
    return CDB_OK;
}

/* Writes the lobby request for slot s and priority p, settles, and checks
 * whether it won. */
static cdb_status try_lobby(cdb_coord *c, const char *lobby, unsigned s, uint16_t p, int *won,
                            int *lost_slot)
{
    uint8_t h[CDB_COORD_HALF];
    cdb_coord_rec req = c->me;
    cdb_coord_brief mine;
    cdb_storage st;
    unsigned i;
    cdb_status r;

    req.slot = (uint16_t)s;
    req.priority = p;
    req.role = CDB_COORD_FREE;
    req.req_kind = CDB_COORD_REQ_JOIN;
    req.req_time = clock_us(c);
    req.beat = 1;
    req.beat_time = req.req_time;
    cdb_coord_encode(&req, c->order, h);
    if ((r = c->env.ops->open(c->env.ctx, lobby, CDB_ENV_CREATE, &st)) != CDB_OK)
        return r;
    r = cdb_storage_program(&st, 0, h, sizeof h);
    cdb_storage_close(&st);
    if (r != CDB_OK)
        return r;
    pause_for(c, c->cfg.settle_ns);
    if ((r = scan(c)) != CDB_OK)
        return r;
    brief_of(&req, &mine);
    *won = 1;
    *lost_slot = 0;
    if (c->peers[s].live) {
        *won = 0;
        *lost_slot = 1;
    }
    for (i = 0; i < c->hi; i++)
        if (c->peers[i].live && c->peers[i].b.priority == p)
            *won = 0;
    for (i = 0; i < c->nlobby; i++) {
        const cdb_coord_brief *o = &c->lobby[i].b;
        if ((o->slot == s || o->priority == p) && cdb_coord_beats(o, &mine)) {
            *won = 0;
            if (o->slot == s)
                *lost_slot = 1;
        }
    }
    return CDB_OK;
}

static void make_session(cdb_coord *c)
{
    int64_t a = mono_now(c), b = 0;
    unsigned i;
    if (c->env.ops->random != NULL && c->env.ops->random(c->env.ctx, c->me.session, 16) == CDB_OK)
        return;
    /* No random source: mix the clocks and this object's address. Unique
     * enough for one host; a micro-controller runs one process anyway. */
    (void)wall_now(c, &b);
    for (i = 0; i < 8; i++) {
        c->me.session[i] = (uint8_t)((uint64_t)a >> (8u * i));
        c->me.session[8 + i] = (uint8_t)(((uint64_t)b ^ (uint64_t)(size_t)c) >> (8u * i));
    }
}

/* Lists coord/ once (no slot files read) to learn the highest slot already on
 * disk, sizes the slot count to max(config, that + 1) capped at the cap, and
 * allocates (or validates the caller's) work block for it, binding the slot
 * state into it. Fail-closed on a missing/too-small caller buffer with no env
 * alloc hook: CDB_E_OUT_OF_BUDGET, nothing created (ADR-0013 C2 D1). */
/* Sizes the slot count from coord/primary and the listing (ADR-0013 C2/C3). hi
 * is one past the highest slot with a file (== highest-slot + 1). With the lock
 * hook: try coord/primary exclusive -- BUSY (a live primary holds it) adopts the
 * record's nslots, keeping primary_lock NULL (subordinate); got it (no live
 * primary) keeps primary_lock and, with a valid old record, keeps the count when
 * a slot is still live (re-election) or sizes fresh when nobody is (rewriting
 * later). Fallback adopts a valid record's count unlocked. Fail-closed: a record
 * whose nslots < hi is CDB_E_CORRUPT; a forged record (nonzero reserved, valid
 * CRC) is CDB_E_MALFORMED; a torn/missing record while the lock is held waits to
 * the dead timeout then CDB_E_BUSY. On any error the primary_lock, if taken, is
 * released (nothing is left half-held). */
static cdb_status size_primary(cdb_coord *c, unsigned hi, unsigned base, unsigned *out)
{
    cdb_coord_primary_rec pr;
    cdb_status st;
    int have;

    *out = base;
    c->primary_slot = CDB_COORD_NO_PRIMARY;
    if (!c->use_locks) {
        if ((st = read_primary_once(c, &pr, &have)) != CDB_OK)
            return st; /* CDB_E_MALFORMED on a forged record */
        if (have) {
            if (pr.nslots < hi)
                return CDB_E_CORRUPT;
            *out = pr.nslots; /* adopt; trusted while its slot heartbeats (D2) */
            c->primary_slot = pr.slot;
        }
        return CDB_OK;
    }
    st = take_primary(c);
    if (st == CDB_E_BUSY) {
        /* a live primary holds the lock: adopt its count (wait out a mid-rewrite) */
        if ((st = read_primary_wait(c, &pr, &have)) != CDB_OK)
            return st;
        if (pr.nslots < hi)
            return CDB_E_CORRUPT;
        *out = pr.nslots;
        c->primary_slot = pr.slot;
        return CDB_OK;
    }
    if (st != CDB_OK)
        return st;
    /* We hold coord/primary exclusively: no live primary holds it. */
    if ((st = read_primary_once(c, &pr, &have)) != CDB_OK) {
        unlock(c, &c->primary_lock);
        return st; /* a forged record fails closed even though we could overwrite it */
    }
    if (have) {
        int alive;
        if (pr.nslots < hi) {
            unlock(c, &c->primary_lock);
            return CDB_E_CORRUPT;
        }
        if ((st = any_live_slot(c, &alive)) != CDB_OK) {
            unlock(c, &c->primary_lock);
            return st;
        }
        *out = alive ? pr.nslots : base; /* keep the count iff a slot is still live */
    }
    return CDB_OK; /* primary_lock kept: the join tail makes this coordinator primary */
}

static cdb_status coord_size_and_alloc(cdb_coord *c, void *work, size_t work_size)
{
    struct names n;
    unsigned hi, base, nslots;
    size_t need;
    cdb_status st;

    memset(&n, 0, sizeof n);
    n.bm = NULL; /* sizing only: track hi, set no bits */
    if (c->env.ops->list != NULL
        && (st = c->env.ops->list(c->env.ctx, c->dir, on_name, &n)) != CDB_OK)
        return st;
    hi = n.hi;
    base = c->cfg.max_coords > hi ? c->cfg.max_coords : hi;
    if (base == 0)
        base = 1;
    if (base > CDB_COORD_SLOTS_MAX)
        base = CDB_COORD_SLOTS_MAX;
    if ((st = size_primary(c, hi, base, &nslots)) != CDB_OK)
        return st;
    if (nslots == 0)
        nslots = 1;
    if (nslots > CDB_COORD_SLOTS_MAX)
        nslots = CDB_COORD_SLOTS_MAX;
    c->nslots = nslots;
    need = cdb_coord_work_size(nslots);
    if (work != NULL && work_size >= need) {
        c->work_owned = 0; /* caller-owned (or db-embedded): never freed by the core */
    } else if (c->env.ops->alloc != NULL && c->env.ops->free != NULL) {
        work = c->env.ops->alloc(c->env.ctx, need); /* host fallback / buffer too small */
        if (work == NULL) {
            unlock(c, &c->primary_lock);
            return CDB_E_OUT_OF_BUDGET;
        }
        c->work_owned = 1;
    } else {
        unlock(c, &c->primary_lock);
        return CDB_E_OUT_OF_BUDGET; /* mcu / no alloc hook: a big-enough buffer is required */
    }
    memset(work, 0, need);
    coord_bind_work(c, work);
    return CDB_OK;
}

/* Settles this coordinator's role after it has taken a slot, lock mode
 * (ADR-0013 C3). When size_primary left coord/primary held exclusively, no live
 * primary exists and this coordinator becomes it: publish role 2 and write
 * coord/primary with the in-memory nslots (reviewer change 1). Otherwise it is a
 * subordinate: follow the primary's clock and publish role 1. The authority to
 * be primary is holding primary_lock (I4) -- never a scan guess -- so two live
 * coordinators can never both become primary. */
static cdb_status become_role_lock(cdb_coord *c)
{
    cdb_status s;
    if ((s = scan(c)) != CDB_OK)
        return s;
    if (c->primary_lock != NULL) {
        c->me.role = CDB_COORD_PRIMARY;
        c->me.req_kind = CDB_COORD_REQ_NONE;
        c->me.req_time = 0;
        if ((s = write_half(c)) != CDB_OK)
            return s;
        return write_primary(c);
    }
    c->me.role = CDB_COORD_SUB;
    follow_clock(c); /* keep this stamp at or ahead of the primary's (spec 14.5.3) */
    return write_half(c);
}

cdb_status cdb_coord_join(cdb_coord *c, const cdb_env *env, const char *dir,
                          const uint8_t db_id[16], cdb_byte_order order,
                          const cdb_coord_config *cfg)
{
    return cdb_coord_join_work(c, env, dir, db_id, order, cfg, NULL, NULL, NULL, 0);
}

cdb_status cdb_coord_join_with(cdb_coord *c, const cdb_env *env, const char *dir,
                               const uint8_t db_id[16], cdb_byte_order order,
                               const cdb_coord_config *cfg, cdb_coord_adoptable_fn adoptable,
                               void *arg)
{
    return cdb_coord_join_work(c, env, dir, db_id, order, cfg, adoptable, arg, NULL, 0);
}

cdb_status cdb_coord_join_work(cdb_coord *c, const cdb_env *env, const char *dir,
                               const uint8_t db_id[16], cdb_byte_order order,
                               const cdb_coord_config *cfg, cdb_coord_adoptable_fn adoptable,
                               void *arg, void *work, size_t work_size)
{
    char lobby[CDB_COORD_PATH], parent[CDB_COORD_PATH];
    int64_t probe, wall;
    unsigned attempt;
    const char *slash;
    cdb_status s;
    int n;

    memset(c, 0, sizeof *c);
    c->env = *env;
    if (cfg != NULL)
        c->cfg = *cfg;
    if (c->cfg.max_coords == 0)
        c->cfg.max_coords = COORD_DEFAULT_MAX;
    if (c->cfg.max_coords > CDB_COORD_SLOTS_MAX)
        c->cfg.max_coords = CDB_COORD_SLOTS_MAX;
    if (c->cfg.beat_ns <= 0)
        c->cfg.beat_ns = DEFAULT_BEAT_NS;
    if (c->cfg.dead_after == 0)
        c->cfg.dead_after = DEFAULT_DEAD_AFTER;
    if (c->cfg.settle_ns <= 0)
        c->cfg.settle_ns = DEFAULT_SETTLE_NS;
    c->order = order;
    c->primary = -1;
    c->primary_slot = CDB_COORD_NO_PRIMARY; /* until a record is read/written (C3) */
    c->primary_next_try = 0;
    memcpy(c->me.db_id, db_id, 16);
    n = snprintf(c->dir, sizeof c->dir, "%s", dir);
    if (n < 0 || (size_t)n >= sizeof c->dir)
        return CDB_E_INVALID_ARG;
    c->have_mono = env->ops->mono != NULL && env->ops->mono(env->ctx, &probe) == CDB_OK;
    c->use_locks = env->ops->lock_open != NULL && env->ops->lock_close != NULL;
    /* Stamps start on the wall clock where there is one (spec 14.4.4). */
    if (wall_now(c, &wall))
        c->offset = wall - mono_now(c);
    make_session(c);
    lobby_path(c, c->me.session, lobby);

    if ((s = env->ops->mkdir(env->ctx, c->dir)) != CDB_OK)
        return s;
    strcpy(parent, c->dir);
    if ((slash = strrchr(parent, '/')) != NULL) {
        parent[slash - parent] = '\0';
        if ((s = env->ops->sync_dir(env->ctx, parent)) != CDB_OK)
            return s;
    } else {
        strcpy(parent, ".");
    }
    if (c->use_locks && (s = lock_dir_shared(c, parent)) != CDB_OK)
        return s;
    /* Size the slot count and allocate/validate the once-only work block before
     * any scan touches the per-slot state (ADR-0013 C2). */
    if ((s = coord_size_and_alloc(c, work, work_size)) != CDB_OK) {
        unlock(c, &c->dir_lock);
        return s;
    }
    if ((s = settle_liveness(c)) != CDB_OK) {
        unlock(c, &c->dir_lock);
        coord_free_work(c);
        return s;
    }
    if (c->use_locks) {
        s = join_by_lock(c, adoptable, arg);
        unlock(c, &c->dir_lock); /* the slot's lock now keeps the directory */
        if (s != CDB_OK) {
            unlock(c, &c->primary_lock); /* release coord/primary if size_primary held it */
            coord_free_work(c);
            return s;
        }
        c->joined_at = c->last_beat = mono_now(c);
        s = become_role_lock(c);
        c->commit_ready = (c->live_others == 0);
        return s;
    }

    memset(c->lost_bm, 0, ((size_t)c->nslots + 7u) / 8u);
    memset(c->lost_prio, 0, 2u * (size_t)c->nslots + 1u);
    for (attempt = 0; attempt < 2u * c->nslots + 4u; attempt++) {
        unsigned slot, p;
        int won, lost_slot;
        for (slot = 0; slot < c->nslots; slot++)
            if (!c->peers[slot].live && !bm_test(c->lost_bm, slot))
                break;
        if (slot == c->nslots) {
            coord_free_work(c);
            return CDB_E_BUSY;
        }
        for (p = 1; p <= PRIORITY_LIMIT(c); p++) {
            unsigned i;
            int used = c->lost_prio[p];
            for (i = 0; i < c->hi && !used; i++)
                used = c->peers[i].live && c->peers[i].b.priority == p;
            if (!used)
                break;
        }
        if (p > PRIORITY_LIMIT(c)) {
            coord_free_work(c);
            return CDB_E_BUSY;
        }
        if ((s = try_lobby(c, lobby, slot, (uint16_t)p, &won, &lost_slot)) != CDB_OK) {
            (void)env->ops->remove(env->ctx, lobby);
            coord_free_work(c);
            return s;
        }
        if (won) {
            if ((s = take_slot(c, slot, (uint16_t)p, lobby)) != CDB_OK) {
                (void)env->ops->remove(env->ctx, lobby);
                coord_free_work(c);
                return s;
            }
            c->joined_at = c->last_beat = mono_now(c);
            s = elect(c);
            /* Fallback: the elected primary also writes coord/primary unlocked
             * (D2); a subordinate adopted its count at size_primary. */
            if (s == CDB_OK && c->me.role == CDB_COORD_PRIMARY)
                s = write_primary(c);
            c->commit_ready = (c->live_others == 0);
            return s;
        }
        (void)env->ops->remove(env->ctx, lobby);
        if (lost_slot)
            bm_set(c->lost_bm, slot);
        else
            c->lost_prio[p] = 1;
    }
    coord_free_work(c);
    return CDB_E_BUSY;
}

/* Silent past the dead timeout (counting the responder's writes too): in the
 * fallback, another coordinator may have taken this slot over (spec 5.9.6),
 * and then nothing more may be written. Its lock keeps it otherwise. */
static cdb_status check_still_mine(cdb_coord *c, int64_t now)
{
    cdb_coord_rec r;
    int valid;
    cdb_status s;
    if (c->use_locks || now - c->wrote_at < dead_ns(c))
        return CDB_OK;
    if ((s = read_file(c, c->path, 2, &r, &valid)) != CDB_OK)
        return s;
    if (!valid || memcmp(r.session, c->me.session, 16) != 0) {
        cdb_storage_close(&c->st);
        c->joined = 0;
        c->lost = 1;
        coord_free_work(c); /* the slot is gone; release the per-slot block */
        return CDB_E_BUSY;
    }
    return CDB_OK;
}

/* The non-blocking rank re-election (ADR-0013 C3 §4), lock mode, on the engine's
 * thread: a subordinate whose last scan saw no live primary test-locks
 * coord/primary. BUSY means the old primary still holds it (it lives) -- done.
 * With the lock, rank = live others with a lower priority value; rank 0 becomes
 * primary at once, keeping its clock and publishing the in-memory nslots
 * (reviewer change 1). Rank > 0 releases the lock and records the earliest
 * next-try time -- it never sleeps here (reviewer change 2), so an application
 * call is never stalled. */
static cdb_status reelect_lock(cdb_coord *c, int64_t now)
{
    unsigned i, rank = 0;
    cdb_status s;

    if (c->primary_next_try != 0 && c->have_mono && now < c->primary_next_try)
        return CDB_OK; /* not yet: checked per beat, never slept */
    s = take_primary(c);
    if (s == CDB_E_BUSY) {
        c->primary_next_try = 0; /* the old primary still holds the lock: it lives */
        return CDB_OK;
    }
    if (s != CDB_OK)
        return s;
    for (i = 0; i < c->hi; i++)
        if (c->peers[i].live && c->peers[i].b.priority < c->me.priority)
            rank++;
    if (rank == 0) {
        c->me.role = CDB_COORD_PRIMARY;
        c->me.req_kind = CDB_COORD_REQ_NONE;
        c->me.req_time = 0;
        c->primary_next_try = 0;
        if ((s = write_half(c)) != CDB_OK) /* publish role 2; keeps the clock forward */
            return s;
        return write_primary(c); /* in-memory nslots, same slot (reviewer change 1) */
    }
    unlock(c, &c->primary_lock);
    c->primary_next_try = now + c->cfg.settle_ns * (int64_t)rank; /* retry later, non-blocking */
    return CDB_OK;
}

static cdb_status beat_body(cdb_coord *c, int force)
{
    int64_t now = mono_now(c);
    cdb_status s;

    if (c->lost)
        return CDB_E_BUSY;
    if (!c->joined)
        return CDB_E_STATE;
    if (!force && c->have_mono && now - c->last_beat < c->cfg.beat_ns)
        return CDB_OK;
    if ((s = check_still_mine(c, now)) != CDB_OK)
        return s;
    if ((s = write_half(c)) != CDB_OK)
        return s;
    c->last_beat = now;
    if ((s = scan(c)) != CDB_OK)
        return s;
    /* Two live primaries, after this one was silent and another was
     * elected: step down; the next election settles it. */
    if (c->me.role == CDB_COORD_PRIMARY && c->primary >= 0) {
        c->me.role = CDB_COORD_SUB;
        unlock(c, &c->primary_lock); /* no longer primary: give up coord/primary (C3) */
        c->primary_next_try = 0;
        return write_half(c);
    }
    if (c->me.role != CDB_COORD_PRIMARY && c->primary < 0) {
        if (c->use_locks)
            return reelect_lock(c, now);
        s = elect(c); /* fallback: append -> settle -> choose */
        if (s == CDB_OK && c->me.role == CDB_COORD_PRIMARY)
            s = write_primary(c); /* the elected primary writes coord/primary unlocked (D2) */
        return s;
    }
    c->primary_next_try = 0; /* a live primary is known again: clear the retry timer */
    follow_clock(c);
    return CDB_OK;
}

cdb_status cdb_coord_beat(cdb_coord *c, int force)
{
    cdb_status s;
    mx_lock(c);
    s = beat_body(c, force);
    mx_unlock(c);
    return s;
}

/* Whether another live coordinator asks for the baton or a reconciliation,
 * read from the slot files now, into nothing the engine reads. A slot with
 * lock liveness answers by its lock; any other by what the engine's last
 * scan knew of it. */
static cdb_status others_want(cdb_coord *c, int *want)
{
    char path[CDB_COORD_PATH];
    cdb_coord_rec r;
    struct names n;
    uint8_t lbm[(CDB_COORD_SLOTS_MAX + 7u) / 8u]; /* local file set; the engine's is left alone */
    unsigned s;
    int valid, held;
    cdb_status st;

    /* The responder never scans, so it lists the slots for itself into a local
     * bitmap -- it must see a slot that joined since the engine's last scan
     * (handover), without the 0..cap open storm (ADR-0013 C2). */
    *want = 0;
    memset(&n, 0, sizeof n);
    n.bm = lbm;
    n.cap = c->nslots;
    memset(lbm, 0, ((size_t)c->nslots + 7u) / 8u);
    if (c->env.ops->list != NULL
        && (st = c->env.ops->list(c->env.ctx, c->dir, on_name, &n)) != CDB_OK)
        return st;
    for (s = 0; s < n.hi && !*want; s++) {
        if (s == c->me.slot || !bm_test(lbm, s))
            continue; /* read only slots that have a file -- no open storm */
        slot_path(c, s, path);
        if ((st = read_file(c, path, 2, &r, &valid)) != CDB_OK)
            return st;
        if (!valid || !(r.flags & CDB_COORD_ALIVE) || r.issued != 0
            || memcmp(r.session, c->me.session, 16) == 0
            || (r.req_kind != CDB_COORD_REQ_BATON && r.req_kind != CDB_COORD_REQ_RECONCILE))
            continue;
        if (c->use_locks && (r.flags & CDB_COORD_LOCKED)) {
            if ((st = lock_held(c, s, path, &held)) != CDB_OK)
                return st;
            *want = held;
        } else {
            *want = c->peers[s].live;
        }
    }
    return CDB_OK;
}

cdb_status cdb_coord_respond(cdb_coord *c, int *handover)
{
    cdb_status s = CDB_OK;
    if (handover != NULL)
        *handover = 0;
    mx_lock(c);
    if (c->joined && !c->lost) {
        if ((s = check_still_mine(c, mono_now(c))) == CDB_OK)
            s = write_half(c);
        if (s == CDB_OK && handover != NULL && c->me.issued != 0)
            s = others_want(c, handover);
    }
    mx_unlock(c);
    return s;
}

void cdb_coord_status_begin(cdb_coord *c, uint8_t op, cdb_coord_status_save *save)
{
    save->op = c->me.status_op;
    save->start = c->me.status_start;
    if (c->env.ops == NULL)
        return; /* never joined */
    mx_lock(c);
    if (op != c->me.status_op) {
        c->me.status_op = op;
        c->me.status_start = clock_us(c);
        if (c->me.status_start == 0)
            c->me.status_start = 1; /* no clock: still nonzero */
    }
    mx_unlock(c);
}

void cdb_coord_status_end(cdb_coord *c, const cdb_coord_status_save *save)
{
    mx_lock(c);
    c->me.status_op = save->op;
    c->me.status_start = save->op == CDB_COORD_OP_IDLE ? 0u : save->start;
    mx_unlock(c);
}

void cdb_coord_forget_blocks(cdb_coord *c)
{
    mx_lock(c);
    c->me.nranges = 0;
    mx_unlock(c);
}

cdb_status cdb_coord_reserve_tx(cdb_coord *c, uint64_t hwm)
{
    cdb_status s = CDB_OK;
    mx_lock(c);
    if (!c->joined)
        s = CDB_E_STATE;
    else if (hwm > c->me.tx_hwm) {
        c->me.tx_hwm = hwm;
        if ((s = write_half(c)) == CDB_OK)
            s = cdb_storage_sync(&c->st);
    }
    mx_unlock(c);
    return s;
}

/* -------------------------------------------------------- baton */

/* The service window of a baton whose holder declared x_total units: the
 * dead timeout plus a share for the work (spec 5.9.8). */
static int64_t window_ns(const cdb_coord *c, uint64_t x_total)
{
    uint64_t share =
        x_total < MAX_SHARE_NS / BATON_UNIT_NS ? x_total * BATON_UNIT_NS : MAX_SHARE_NS;
    return dead_ns(c) + (int64_t)share;
}

/* Whether peer p holds the baton and has not timed out. A holder judged by
 * its lock never times out: it keeps the baton until it releases it or dies
 * (spec 5.9.8). Otherwise the window runs from its last change or from this
 * coordinator's request, whichever is later: a standing holder idle for an
 * hour has not timed out until someone has asked and waited. */
static int holds(const cdb_coord *c, const cdb_coord_peer *p, int64_t now)
{
    int64_t since;
    if (!p->live || p->b.issued == 0)
        return 0;
    if (p->by_lock)
        return 1;
    since = p->moved_at > c->req_at ? p->moved_at : c->req_at;
    return now - since < window_ns(c, p->b.x_total);
}

/* Withdraws a request that has not been granted. */
static cdb_status withdraw(cdb_coord *c)
{
    c->me.req_kind = CDB_COORD_REQ_NONE;
    c->me.req_time = 0;
    c->me.x_total = 0;
    return write_half(c);
}

/* Request, then grant (spec 5.9.8): granted when no live slot holds the
 * baton within its window and no live request is earlier by the rule of
 * spec 5.5. The winner publishes the next CTS, settles and checks again: a
 * higher CTS elsewhere, or the same CTS with an earlier request, means
 * another took it at the same moment, and this one backs off. Taking it from
 * a holder that is still alive but timed out waits one heartbeat interval
 * more, so that holder's guard sees the new CTS before anything is written
 * (cdb_coord_guard). */
static cdb_status baton_try_body(cdb_coord *c, uint64_t x_total, int *granted)
{
    cdb_coord_brief mine;
    uint64_t old_cts;
    int64_t now;
    int overrode = 0;
    unsigned i;
    cdb_status s;

    *granted = 0;
    if (!c->joined)
        return CDB_E_STATE;
    if (c->me.issued != 0) {
        *granted = 1;
        return CDB_OK;
    }
    if (c->me.req_kind != CDB_COORD_REQ_BATON) {
        c->me.req_kind = CDB_COORD_REQ_BATON;
        c->me.req_time = clock_us(c);
        c->me.x_total = x_total;
        c->me.x = 0;
        c->req_at = mono_now(c);
        if ((s = write_half(c)) != CDB_OK)
            return s;
    }
    if ((s = scan(c)) != CDB_OK)
        return s;
    now = mono_now(c);
    brief_of(&c->me, &mine);
    for (i = 0; i < c->hi; i++) {
        const cdb_coord_peer *p = &c->peers[i];
        if (holds(c, p, now))
            return CDB_OK;
        if (p->live && p->b.issued != 0)
            overrode = 1;
        if (p->live && p->b.req_kind == CDB_COORD_REQ_BATON && p->b.issued == 0
            && cdb_coord_beats(&p->b, &mine))
            return CDB_OK;
    }
    old_cts = c->me.cts;
    c->me.cts = (c->max_cts > c->me.cts ? c->max_cts : c->me.cts) + 1u;
    c->me.issued = clock_us(c);
    if (c->me.issued == 0)
        c->me.issued = 1; /* no clock: still nonzero */
    c->me.x = 0;
    c->me.x_total = x_total;
    if ((s = write_half(c)) != CDB_OK)
        return s;
    if (c->live_others > 0) {
        int lost;
        pause_for(c, c->cfg.settle_ns);
        if ((s = scan(c)) != CDB_OK)
            return s;
        lost = c->max_cts > c->me.cts;
        for (i = 0; i < c->hi && !lost; i++) {
            const cdb_coord_peer *p = &c->peers[i];
            lost = p->live && p->b.issued != 0 && p->b.cts == c->me.cts
                   && cdb_coord_beats(&p->b, &mine);
        }
        if (lost) {
            c->me.cts = old_cts;
            c->me.issued = 0;
            return write_half(c);
        }
        if (overrode)
            pause_for(c, c->cfg.beat_ns + c->cfg.settle_ns);
    }
    *granted = 1;
    return CDB_OK;
}

cdb_status cdb_coord_baton_try(cdb_coord *c, uint64_t x_total, int *granted)
{
    cdb_status s;
    mx_lock(c);
    s = baton_try_body(c, x_total, granted);
    mx_unlock(c);
    return s;
}

/* Whether the live baton holder's published estimate (spec 5.8) shows it
 * busy past deadline_us, on the primary's clock. An unknown estimate says
 * nothing: the waiter waits for its cap. #42 FR2: a conservative fallback
 * estimate (CDB_COORD_ESTIMATE_CONSERVATIVE_MS) is not a measurement either —
 * it is published only so the collision-wait (cdb_db.c) has a finite bound to
 * read — so it too says nothing here; only a measured (progress-based) estimate
 * shortens the baton wait, keeping baton-handover behaviour as before FR2. */
static int holder_outlasts(const cdb_coord *c, uint64_t deadline_us)
{
    unsigned i;
    for (i = 0; i < c->hi; i++) {
        const cdb_coord_brief *b = &c->peers[i].b;
        if (!c->peers[i].live || b->issued == 0 || b->status_op == CDB_COORD_OP_IDLE
            || b->estimate_ms == CDB_COORD_ESTIMATE_UNKNOWN
            || b->estimate_ms == CDB_COORD_ESTIMATE_CONSERVATIVE_MS)
            continue;
        if (b->beat_time + (uint64_t)b->estimate_ms * 1000u > deadline_us)
            return 1;
    }
    return 0;
}

/* Waits for the baton (spec 5.9.8). The pauses between tries start at one settle
 * interval and double up to a quarter heartbeat. Most holds last milliseconds
 * (one commit's audit record, one reconciliation), so a fixed quarter heartbeat
 * would leave the baton idle for far longer than it was held (#182). Doubling
 * keeps the wait in proportion to the hold, and a long hold costs only a few
 * more tries than before. */
static cdb_status baton_take_body(cdb_coord *c, uint64_t x_total, int *granted)
{
    const int64_t longest =
        c->cfg.beat_ns / 4 > c->cfg.settle_ns ? c->cfg.beat_ns / 4 : c->cfg.settle_ns;
    int64_t pause = c->cfg.settle_ns;
    int64_t start = mono_now(c);
    uint64_t start_us = clock_us(c);
    cdb_status s;

    for (;;) {
        int64_t cap = c->cfg.baton_wait_ns;
        unsigned i;
        if ((s = baton_try_body(c, x_total, granted)) != CDB_OK || *granted)
            return s;
        if (cap <= 0) {
            cap = window_ns(c, 0);
            for (i = 0; i < c->hi; i++)
                if (c->peers[i].live && c->peers[i].b.issued != 0
                    && window_ns(c, c->peers[i].b.x_total) > cap)
                    cap = window_ns(c, c->peers[i].b.x_total);
            cap += dead_ns(c);
        }
        if (!c->have_mono || mono_now(c) - start >= cap
            || holder_outlasts(c, start_us + (uint64_t)(cap / 1000)))
            return withdraw(c);
        pause_for(c, pause);
        pause = pause < longest / 2 ? pause * 2 : longest;
        if ((s = beat_body(c, 0)) != CDB_OK)
            return s;
    }
}

cdb_status cdb_coord_baton_take(cdb_coord *c, uint64_t x_total, int *granted)
{
    cdb_status s;
    mx_lock(c);
    s = baton_take_body(c, x_total, granted);
    mx_unlock(c);
    return s;
}

void cdb_coord_baton_progress(cdb_coord *c, uint64_t x)
{
    mx_lock(c);
    c->me.x = x;
    mx_unlock(c);
}

static cdb_status baton_release_body(cdb_coord *c)
{
    if (!c->joined)
        return CDB_OK;
    if (c->me.issued == 0 && c->me.req_kind != CDB_COORD_REQ_BATON)
        return CDB_OK;
    c->me.issued = 0;
    c->me.x = 0;
    return withdraw(c);
}

cdb_status cdb_coord_baton_release(cdb_coord *c)
{
    cdb_status s;
    mx_lock(c);
    s = baton_release_body(c);
    mx_unlock(c);
    return s;
}

int cdb_coord_baton_held(const cdb_coord *c)
{
    return c->joined && c->me.issued != 0;
}

int cdb_coord_baton_wanted(const cdb_coord *c)
{
    unsigned i;
    for (i = 0; i < c->hi; i++)
        if (c->peers[i].live && c->peers[i].b.issued == 0
            && (c->peers[i].b.req_kind == CDB_COORD_REQ_BATON
                || c->peers[i].b.req_kind == CDB_COORD_REQ_RECONCILE))
            return 1;
    return 0;
}

static cdb_status request_reconcile_body(cdb_coord *c, int on)
{
    if (!c->joined)
        return CDB_E_STATE;
    if (on) {
        if (c->me.issued != 0 || c->me.req_kind == CDB_COORD_REQ_BATON
            || c->me.req_kind == CDB_COORD_REQ_RECONCILE)
            return CDB_OK;
        c->me.req_kind = CDB_COORD_REQ_RECONCILE;
        c->me.req_time = clock_us(c);
    } else {
        if (c->me.req_kind != CDB_COORD_REQ_RECONCILE)
            return CDB_OK;
        c->me.req_kind = CDB_COORD_REQ_NONE;
        c->me.req_time = 0;
    }
    return write_half(c);
}

static cdb_status baton_fence_body(cdb_coord *c)
{
    cdb_status s;
    if (!cdb_coord_baton_held(c))
        return CDB_E_BUSY;
    if ((s = scan(c)) != CDB_OK)
        return s;
    return c->max_cts > c->me.cts ? CDB_E_BUSY : CDB_OK;
}

/* The lease margin (spec 5.9.8, fallback). Silent for half the dead timeout,
 * this holder may already look dead to others: it writes a heartbeat and
 * goes on only if no other coordinator is alive to have taken over.
 * Otherwise it heartbeats when one is due, and a higher CTS seen by that
 * scan means the baton has passed on. With the lock hook nobody takes the
 * baton from a live holder, so there is no margin; without a monotonic clock
 * there are no timeouts, for this coordinator or anyone. */
static cdb_status guard_body(cdb_coord *c)
{
    int64_t now = mono_now(c);
    cdb_status s;
    if (!cdb_coord_baton_held(c))
        return CDB_E_BUSY;
    if (!c->have_mono)
        return CDB_OK;
    if (!c->use_locks && now - c->wrote_at >= dead_ns(c) / 2) {
        if ((s = beat_body(c, 1)) != CDB_OK)
            return s;
        if (c->live_others > 0)
            return CDB_E_BUSY;
    } else if (now - c->last_beat >= c->cfg.beat_ns && (s = beat_body(c, 0)) != CDB_OK) {
        return s;
    }
    return c->max_cts > c->me.cts ? CDB_E_BUSY : CDB_OK;
}

static cdb_status set_journal_body(cdb_coord *c, int in_use)
{
    cdb_status s;
    if (!c->joined)
        return CDB_E_STATE;
    c->me.flags =
        (uint8_t)(in_use ? (c->me.flags | CDB_COORD_JOURNAL) : (c->me.flags & ~CDB_COORD_JOURNAL));
    if ((s = write_half(c)) != CDB_OK)
        return s;
    return cdb_storage_sync(&c->st);
}

static cdb_status publish_pin_body(cdb_coord *c, uint64_t seq)
{
    if (!c->joined)
        return CDB_E_STATE;
    if (c->me.pinned == seq)
        return CDB_OK;
    c->me.pinned = seq;
    return write_half(c);
}

/* ---------------------------------------- held-ID ranges (ADR-0013 C1, FSM-2) */

/* Last ID of the run [start, start+count); caller guarantees range_id_valid. */
static uint64_t range_last(uint64_t start, uint64_t count)
{
    return start + (count - 1u);
}

/* Whether two same-store runs overlap. Both counts >= 1 and non-overflowing. */
static int runs_overlap(uint64_t a_start, uint64_t a_count, uint64_t b_start, uint64_t b_count)
{
    return a_start <= range_last(b_start, b_count) && b_start <= range_last(a_start, a_count);
}

/* Re-establishes the canonical invariant (INV) on r->ranges in place:
 * insertion-sort by (store, start_id), drop count-0 entries, coalesce
 * same-store adjacents. Output count <= input count, so it never overflows. */
static void canonicalize(cdb_coord_rec *r)
{
    unsigned i, j;
    unsigned n = r->nranges;
    for (i = 1; i < n; i++) {
        struct cdb_coord_range key = r->ranges[i];
        j = i;
        while (j > 0
               && (r->ranges[j - 1].store > key.store
                   || (r->ranges[j - 1].store == key.store
                       && r->ranges[j - 1].start_id > key.start_id))) {
            r->ranges[j] = r->ranges[j - 1];
            j--;
        }
        r->ranges[j] = key;
    }
    j = 0;
    for (i = 0; i < n; i++) {
        if (r->ranges[i].count == 0u)
            continue;
        if (j > 0 && r->ranges[j - 1].store == r->ranges[i].store
            && r->ranges[j - 1].count <= UINT64_MAX - r->ranges[j - 1].start_id
            && r->ranges[j - 1].start_id + r->ranges[j - 1].count == r->ranges[i].start_id) {
            r->ranges[j - 1].count += r->ranges[i].count;
        } else {
            r->ranges[j++] = r->ranges[i];
        }
    }
    r->nranges = (uint8_t)j;
    memset(&r->ranges[j], 0, (CDB_COORD_MAX_RANGES - j) * sizeof r->ranges[0]);
}

/* Inserts the run [start, start+count) for store (count >= 1, disjoint from
 * every same-store held run). Coalesces with an adjacent same-store run;
 * CDB_E_OVERFLOW if a new entry is needed and the array is full (fail-closed:
 * r is left unchanged). */
static cdb_status insert_run(cdb_coord_rec *r, uint64_t store, uint64_t start, uint64_t count)
{
    int li = -1, ri = -1;
    unsigned i, pos;
    for (i = 0; i < r->nranges; i++) {
        if (r->ranges[i].store != store)
            continue;
        if (r->ranges[i].count <= UINT64_MAX - r->ranges[i].start_id
            && r->ranges[i].start_id + r->ranges[i].count == start)
            li = (int)i;
        if (count <= UINT64_MAX - start && start + count == r->ranges[i].start_id)
            ri = (int)i;
    }
    if (li >= 0 && ri >= 0) {
        r->ranges[li].count += count + r->ranges[ri].count;
        for (i = (unsigned)ri; i + 1u < r->nranges; i++)
            r->ranges[i] = r->ranges[i + 1];
        r->nranges--;
        memset(&r->ranges[r->nranges], 0, sizeof r->ranges[0]);
        canonicalize(r);
        return CDB_OK;
    }
    if (li >= 0) {
        r->ranges[li].count += count;
        canonicalize(r);
        return CDB_OK;
    }
    if (ri >= 0) {
        r->ranges[ri].start_id = start;
        r->ranges[ri].count += count;
        canonicalize(r);
        return CDB_OK;
    }
    if (r->nranges >= CDB_COORD_MAX_RANGES)
        return CDB_E_OVERFLOW;
    pos = r->nranges;
    for (i = 0; i < r->nranges; i++)
        if (r->ranges[i].store > store
            || (r->ranges[i].store == store && r->ranges[i].start_id > start)) {
            pos = i;
            break;
        }
    for (i = r->nranges; i > pos; i--)
        r->ranges[i] = r->ranges[i - 1];
    r->ranges[pos].store = store;
    r->ranges[pos].start_id = start;
    r->ranges[pos].count = count;
    r->nranges++;
    return CDB_OK;
}

/* Removes the held sub-span [start, start+count) for store. Each overlapping
 * range yields a left and/or right remainder (drop, trim, or <=2 split).
 * CDB_E_OVERFLOW if a split would exceed CDB_COORD_MAX_RANGES (r unchanged, no
 * loss); CDB_E_MALFORMED for an ill-formed request span. A span not held is a
 * no-op that leaves r identical. */
static cdb_status release_run(cdb_coord_rec *r, uint64_t store, uint64_t start, uint64_t count)
{
    struct cdb_coord_range tmp[2u * CDB_COORD_MAX_RANGES];
    unsigned i, n = 0;
    uint64_t qe_last;

    if (count == 0u)
        return CDB_OK;
    if (count - 1u > UINT64_MAX - start)
        return CDB_E_MALFORMED;
    qe_last = start + (count - 1u);
    for (i = 0; i < r->nranges; i++) {
        struct cdb_coord_range cur = r->ranges[i];
        uint64_t cl = range_last(cur.start_id, cur.count);
        if (cur.store != store || start > cl || cur.start_id > qe_last) {
            tmp[n++] = cur;
            continue;
        }
        if (cur.start_id < start) {
            tmp[n].store = store;
            tmp[n].start_id = cur.start_id;
            tmp[n].count = start - cur.start_id;
            n++;
        }
        if (cl > qe_last) {
            tmp[n].store = store;
            tmp[n].start_id = qe_last + 1u;
            tmp[n].count = cl - qe_last;
            n++;
        }
    }
    if (n > CDB_COORD_MAX_RANGES)
        return CDB_E_OVERFLOW;
    for (i = 0; i < n; i++)
        r->ranges[i] = tmp[i];
    r->nranges = (uint8_t)n;
    memset(&r->ranges[n], 0, (CDB_COORD_MAX_RANGES - n) * sizeof r->ranges[0]);
    canonicalize(r);
    return CDB_OK;
}

/* Claims count consecutive IDs for store at/above floor (ADR-0013 C1):
 * append -> settle -> choose to a free run, inserted with coalescing. */
static cdb_status claim_range_body(cdb_coord *c, uint64_t store, uint64_t floor, uint64_t count,
                                   uint64_t *start_id)
{
    struct cdb_coord_range saved[CDB_COORD_MAX_RANGES];
    uint8_t saved_n, old_kind;
    uint64_t old_time, cand;
    unsigned sl, i;
    cdb_status st;

    if (!c->joined)
        return CDB_E_STATE;
    if (count == 0u)
        return CDB_E_MALFORMED;
    if (floor == 0u)
        floor = 1u;
    old_kind = c->me.req_kind;
    old_time = c->me.req_time;

    for (;;) {
        cdb_coord_rec r;
        int valid, lost;

        if ((st = scan(c)) != CDB_OK)
            return st;
        cand = floor;
        for (;;) {
            int moved = 0;
            if (count - 1u > UINT64_MAX - cand)
                return CDB_E_OVERFLOW; /* no room for the run: refuse (fail-closed) */
            for (i = 0; i < c->me.nranges; i++)
                if (c->me.ranges[i].store == store
                    && runs_overlap(cand, count, c->me.ranges[i].start_id, c->me.ranges[i].count)) {
                    cand = c->me.ranges[i].start_id + c->me.ranges[i].count;
                    moved = 1;
                }
            for (sl = 0; sl < c->hi; sl++) {
                if (sl == c->me.slot || !bm_test(c->slot_bm, sl))
                    continue; /* only listed slots hold ranges -- no open storm */
                if ((st = cdb_coord_read_slot(c, sl, &r, &valid)) != CDB_OK)
                    return st;
                if (!valid)
                    continue;
                for (i = 0; i < r.nranges; i++)
                    if (r.ranges[i].store == store
                        && runs_overlap(cand, count, r.ranges[i].start_id, r.ranges[i].count)) {
                        cand = r.ranges[i].start_id + r.ranges[i].count;
                        moved = 1;
                    }
            }
            if (!moved)
                break;
        }

        memcpy(saved, c->me.ranges, sizeof saved);
        saved_n = c->me.nranges;
        if ((st = insert_run(&c->me, store, cand, count)) != CDB_OK)
            return st; /* full and no coalesce: refuse, tx splits or backs off */

        if (c->live_others == 0) {
            if ((st = write_half(c)) != CDB_OK) {
                memcpy(c->me.ranges, saved, sizeof saved);
                c->me.nranges = saved_n;
                return st;
            }
            *start_id = cand;
            return CDB_OK;
        }

        c->me.req_kind = CDB_COORD_REQ_ID_BLOCK;
        c->me.req_time = clock_us(c);
        if ((st = write_half(c)) != CDB_OK) {
            memcpy(c->me.ranges, saved, sizeof saved);
            c->me.nranges = saved_n;
            c->me.req_kind =
                old_kind == CDB_COORD_REQ_BATON ? old_kind : (uint8_t)CDB_COORD_REQ_NONE;
            c->me.req_time = old_kind == CDB_COORD_REQ_BATON ? old_time : 0u;
            return st;
        }
        pause_for(c, c->cfg.settle_ns);
        if ((st = scan(c)) != CDB_OK) {
            memcpy(c->me.ranges, saved, sizeof saved);
            c->me.nranges = saved_n;
            c->me.req_kind =
                old_kind == CDB_COORD_REQ_BATON ? old_kind : (uint8_t)CDB_COORD_REQ_NONE;
            c->me.req_time = old_kind == CDB_COORD_REQ_BATON ? old_time : 0u;
            return st;
        }

        lost = 0;
        for (sl = 0; sl < c->hi; sl++) {
            if (sl == c->me.slot || !bm_test(c->slot_bm, sl))
                continue; /* only listed slots hold ranges -- no open storm */
            if ((st = cdb_coord_read_slot(c, sl, &r, &valid)) != CDB_OK) {
                memcpy(c->me.ranges, saved, sizeof saved);
                c->me.nranges = saved_n;
                c->me.req_kind =
                    old_kind == CDB_COORD_REQ_BATON ? old_kind : (uint8_t)CDB_COORD_REQ_NONE;
                c->me.req_time = old_kind == CDB_COORD_REQ_BATON ? old_time : 0u;
                return st;
            }
            if (!valid)
                continue;
            for (i = 0; i < r.nranges; i++) {
                if (r.ranges[i].store != store
                    || !runs_overlap(cand, count, r.ranges[i].start_id, r.ranges[i].count))
                    continue;
                if (c->peers[sl].live && r.req_kind == CDB_COORD_REQ_ID_BLOCK) {
                    cdb_coord_brief pb, mine;
                    brief_of(&r, &pb);
                    brief_of(&c->me, &mine);
                    if (!cdb_coord_beats(&pb, &mine))
                        continue; /* I win this contested run */
                }
                lost = 1;
                if (r.ranges[i].start_id + r.ranges[i].count > floor)
                    floor = r.ranges[i].start_id + r.ranges[i].count;
            }
        }

        c->me.req_kind = old_kind == CDB_COORD_REQ_BATON ? old_kind : (uint8_t)CDB_COORD_REQ_NONE;
        c->me.req_time = old_kind == CDB_COORD_REQ_BATON ? old_time : 0u;
        if (!lost) {
            if ((st = write_half(c)) != CDB_OK)
                return st;
            *start_id = cand;
            return CDB_OK;
        }
        memcpy(c->me.ranges, saved, sizeof saved);
        c->me.nranges = saved_n;
        if ((st = write_half(c)) != CDB_OK)
            return st;
    }
}

static cdb_status release_range_body(cdb_coord *c, uint64_t store, uint64_t start, uint64_t count)
{
    struct cdb_coord_range before[CDB_COORD_MAX_RANGES];
    uint8_t before_n;
    cdb_status st;

    if (!c->joined)
        return CDB_E_STATE;
    memcpy(before, c->me.ranges, sizeof before);
    before_n = c->me.nranges;
    if ((st = release_run(&c->me, store, start, count)) != CDB_OK)
        return st; /* r left unchanged on OVERFLOW/MALFORMED (no loss) */
    if (c->me.nranges == before_n && memcmp(before, c->me.ranges, sizeof before) == 0)
        return CDB_OK; /* nothing held: idempotent no-op, no write */
    return write_half(c);
}

static cdb_status claim_block_body(cdb_coord *c, uint64_t store, uint64_t floor, uint64_t *first)
{
    return claim_range_body(c, store, floor, CDB_COORD_ID_BLOCK, first);
}

static cdb_status drop_block_body(cdb_coord *c, uint64_t store, uint64_t first)
{
    return release_range_body(c, store, first, CDB_COORD_ID_BLOCK);
}

static cdb_status commit_ready_body(cdb_coord *c)
{
    cdb_status s;
    if (!c->joined)
        return CDB_E_STATE;
    if (!c->have_mono)
        return CDB_OK;
    if (mono_now(c) - c->scanned_at >= c->cfg.beat_ns / 2) {
        if ((s = beat_body(c, 1)) != CDB_OK)
            return s;
    }
    if (!c->commit_ready) {
        int64_t wait = c->cfg.beat_ns + c->cfg.settle_ns;
        while (mono_now(c) - c->joined_at < wait) {
            int64_t rem = wait - (mono_now(c) - c->joined_at);
            int64_t step =
                c->cfg.beat_ns / 2 > 0 && c->cfg.beat_ns / 2 < rem ? c->cfg.beat_ns / 2 : rem;
            pause_for(c, step);
            if ((s = beat_body(c, 0)) != CDB_OK)
                return s;
        }
        if ((s = beat_body(c, 1)) != CDB_OK)
            return s;
        c->commit_ready = 1;
    }
    return CDB_OK;
}

cdb_status cdb_coord_read_slot(cdb_coord *c, unsigned s, cdb_coord_rec *r, int *valid)
{
    char path[CDB_COORD_PATH];
    slot_path(c, s, path);
    return read_file(c, path, 2, r, valid);
}

const cdb_coord_peer *cdb_coord_peer_at(const cdb_coord *c, unsigned s)
{
    if (c->peers == NULL || s >= c->nslots)
        return NULL;
    return &c->peers[s];
}

unsigned cdb_coord_primary_slot(const cdb_coord *c)
{
    return c->primary_slot;
}

int cdb_coord_slot_listed(const cdb_coord *c, unsigned s)
{
    if (c->slot_bm == NULL || s >= c->nslots)
        return 0;
    return bm_test(c->slot_bm, s);
}

cdb_status cdb_coord_relist(cdb_coord *c)
{
    struct names n;
    cdb_status st;
    if (c->slot_bm == NULL)
        return CDB_E_STATE;
    memset(&n, 0, sizeof n);
    n.bm = c->slot_bm;
    n.cap = c->nslots;
    memset(c->slot_bm, 0, ((size_t)c->nslots + 7u) / 8u);
    if (c->env.ops->list != NULL
        && (st = c->env.ops->list(c->env.ctx, c->dir, on_name, &n)) != CDB_OK)
        return st;
    c->hi = n.hi;
    return CDB_OK;
}

static void release_all_body(cdb_coord *c)
{
    unsigned s;
    if (c->held != NULL)
        for (s = 0; s < c->nslots; s++)
            unlock(c, &c->held[s]);
    unlock(c, &c->dir_lock);
    /* A primary keeps coord/primary's lock for its session (I4); only a
     * subordinate that took it for cleanup (hold_all) gives it up here (C3). */
    if (c->me.role != CDB_COORD_PRIMARY)
        unlock(c, &c->primary_lock);
    c->holding_all = 0;
}

static cdb_status hold_all_body(cdb_coord *c, int dir, int *all)
{
    char path[CDB_COORD_PATH];
    struct names n;
    unsigned s;
    cdb_status st;

    *all = 0;
    if (!c->joined)
        return CDB_E_STATE;
    if (c->holding_all) {
        *all = 1;
        return CDB_OK;
    }
    if (!c->use_locks) {
        if ((st = scan(c)) != CDB_OK)
            return st;
        *all = c->holding_all = c->live_others == 0;
        return CDB_OK;
    }
    if (dir) {
        dir_lock_path(c, path);
        st = c->env.ops->lock_open(c->env.ctx, path, 1, &c->dir_lock);
        if (st == CDB_E_BUSY)
            return CDB_OK; /* a process is joining */
        if (st != CDB_OK)
            return st;
    }
    memset(&n, 0, sizeof n);
    n.bm = c->slot_bm;
    n.cap = c->nslots;
    memset(c->slot_bm, 0, ((size_t)c->nslots + 7u) / 8u);
    if (c->env.ops->list != NULL
        && (st = c->env.ops->list(c->env.ctx, c->dir, on_name, &n)) != CDB_OK) {
        release_all_body(c);
        return st;
    }
    c->hi = n.hi;
    for (s = 0; s < c->hi; s++) {
        if (s == c->me.slot || !bm_test(c->slot_bm, s) || c->held[s] != NULL)
            continue; /* lock only slots that have a file -- no open storm */
        slot_path(c, s, path);
        st = c->env.ops->lock_open(c->env.ctx, path, 1, &c->held[s]);
        if (st != CDB_OK) {
            release_all_body(c);
            return st == CDB_E_BUSY ? CDB_OK : st;
        }
    }
    /* Own coord/primary too (ADR-0013 C3): a primary already holds it; a
     * non-primary last-closer takes it now so the last close can remove it.
     * BUSY means another process is primary/joining -- cannot hold all. */
    if (c->primary_lock == NULL) {
        primary_path(c, path);
        st = c->env.ops->lock_open(c->env.ctx, path, 1, &c->primary_lock);
        if (st == CDB_E_BUSY) {
            release_all_body(c);
            return CDB_OK; /* *all stays 0 */
        }
        if (st != CDB_OK) {
            release_all_body(c);
            return st;
        }
    }
    c->holding_all = 1;
    *all = 1;
    return scan(c); /* every other slot is now known dead */
}

static cdb_status hold_slot_body(cdb_coord *c, unsigned s, int *held)
{
    char path[CDB_COORD_PATH];
    cdb_status st;
    *held = 0;
    if (!c->joined || !c->use_locks || s >= c->nslots || s == c->me.slot || c->held[s] != NULL)
        return CDB_E_STATE;
    slot_path(c, s, path);
    st = c->env.ops->lock_open(c->env.ctx, path, 1, &c->held[s]);
    if (st == CDB_E_BUSY)
        return CDB_OK;
    *held = st == CDB_OK;
    return st;
}

static void release_slot_body(cdb_coord *c, unsigned s, int created)
{
    char path[CDB_COORD_PATH];
    if (c->held == NULL || s >= c->nslots || c->held[s] == NULL)
        return;
    if (created) {
        slot_path(c, s, path);
        (void)c->env.ops->remove(c->env.ctx, path); /* an empty one left behind is harmless */
    }
    unlock(c, &c->held[s]);
}

static cdb_status remove_slot_body(cdb_coord *c, unsigned s)
{
    char path[CDB_COORD_PATH];
    cdb_status st;
    if (s >= c->nslots || (c->joined && s == c->me.slot) || !c->holding_all
        || (c->use_locks && c->held[s] == NULL))
        return CDB_E_STATE;
    slot_path(c, s, path);
    if ((st = c->env.ops->remove(c->env.ctx, path)) != CDB_OK && st != CDB_E_NOT_FOUND)
        return st;
    return c->env.ops->sync_dir(c->env.ctx, c->dir);
}

/* The slot file goes while its lock is still held, so no joiner takes the
 * slot and then sees its file vanish. */
static cdb_status leave_body(cdb_coord *c)
{
    cdb_status s;
    if (!c->joined)
        return CDB_OK;
    c->joined = 0;
    cdb_storage_close(&c->st);
    /* Remove coord/primary at the true last close (ADR-0013 C3): under hold_all
     * (the db close path; remove_dir_lock also removes it), or for a lone primary
     * leaving directly when no other coordinator is alive. A surviving
     * subordinate re-elects and rewrites it with its in-memory nslots (reviewer
     * change 1), so the count is never lost; removing it while a subordinate is
     * alive would let a new joiner under-size, so it is kept in that case. */
    if (c->holding_all) {
        (void)remove_primary(c);
    } else if (c->primary_lock != NULL) {
        if (scan(c) == CDB_OK && c->live_others == 0)
            (void)remove_primary(c);
    }
    s = c->env.ops->remove(c->env.ctx, c->path);
    if (s == CDB_E_NOT_FOUND)
        s = CDB_OK;
    if (s == CDB_OK)
        s = c->env.ops->sync_dir(c->env.ctx, c->dir);
    unlock(c, &c->slot_lock);
    unlock(c, &c->primary_lock); /* give up coord/primary (C3) */
    c->primary_slot = CDB_COORD_NO_PRIMARY;
    coord_free_work(c); /* release the per-slot block (freed only if env-owned) */
    return s;
}

static cdb_status close_pending_body(cdb_coord *c)
{
    cdb_status s;
    if (!c->joined)
        return CDB_E_STATE;
    c->me.flags = (uint8_t)((c->me.flags & ~CDB_COORD_ALIVE) | CDB_COORD_CLOSED);
    c->me.role = CDB_COORD_SUB;
    c->me.req_kind = CDB_COORD_REQ_NONE;
    c->me.req_time = 0;
    c->me.issued = 0;
    c->me.status_op = CDB_COORD_OP_IDLE;
    c->me.estimate_ms = 0;
    c->me.status_start = 0;
    if ((s = write_half(c)) != CDB_OK || (s = cdb_storage_sync(&c->st)) != CDB_OK)
        return s;
    c->joined = 0;
    cdb_storage_close(&c->st);
    unlock(c, &c->slot_lock);
    unlock(c, &c->primary_lock); /* a closing primary gives up coord/primary (C3) */
    c->primary_slot = CDB_COORD_NO_PRIMARY;
    coord_free_work(c); /* release the per-slot block (freed only if env-owned) */
    return CDB_OK;
}

static cdb_status remove_dir_lock_body(cdb_coord *c)
{
    char path[CDB_COORD_PATH];
    cdb_status s;
    if (c->dir_lock == NULL || !c->holding_all)
        return CDB_E_STATE;
    /* Remove coord/primary before coord/lock so the folders can go (ADR-0013
     * C3); held exclusively through hold_all, so no joiner is mid-read. */
    if ((s = remove_primary(c)) != CDB_OK)
        return s;
    dir_lock_path(c, path);
    if ((s = c->env.ops->remove(c->env.ctx, path)) != CDB_OK && s != CDB_E_NOT_FOUND)
        return s;
    return CDB_OK;
}

static void abandon_body(cdb_coord *c)
{
    if (c->joined)
        cdb_storage_close(&c->st);
    c->joined = 0;
    if (c->use_locks) {
        unlock(c, &c->slot_lock);
        c->me.role = CDB_COORD_SUB; /* so release_all_body frees coord/primary too */
        release_all_body(c);
        unlock(c, &c->primary_lock); /* in case not holding_all (a primary abandoning) */
    }
    c->primary_slot = CDB_COORD_NO_PRIMARY;
    coord_free_work(c); /* release the per-slot block (freed only if env-owned) */
}

/* -------------------------------------------------------- locked entry points */

#define LOCKED(call)   \
    do {               \
        cdb_status s_; \
        mx_lock(c);    \
        s_ = (call);   \
        mx_unlock(c);  \
        return s_;     \
    } while (0)

cdb_status cdb_coord_request_reconcile(cdb_coord *c, int on)
{
    LOCKED(request_reconcile_body(c, on));
}
cdb_status cdb_coord_baton_fence(cdb_coord *c)
{
    LOCKED(baton_fence_body(c));
}
cdb_status cdb_coord_guard(cdb_coord *c)
{
    LOCKED(guard_body(c));
}
cdb_status cdb_coord_set_journal(cdb_coord *c, int in_use)
{
    LOCKED(set_journal_body(c, in_use));
}
cdb_status cdb_coord_publish_pin(cdb_coord *c, uint64_t seq)
{
    LOCKED(publish_pin_body(c, seq));
}
cdb_status cdb_coord_claim_range(cdb_coord *c, uint64_t store, uint64_t floor, uint64_t count,
                                 uint64_t *start_id)
{
    LOCKED(claim_range_body(c, store, floor, count, start_id));
}
cdb_status cdb_coord_release_range(cdb_coord *c, uint64_t store, uint64_t start_id, uint64_t count)
{
    LOCKED(release_range_body(c, store, start_id, count));
}
cdb_status cdb_coord_claim_block(cdb_coord *c, uint64_t store, uint64_t floor, uint64_t *first)
{
    LOCKED(claim_block_body(c, store, floor, first));
}
cdb_status cdb_coord_drop_block(cdb_coord *c, uint64_t store, uint64_t first)
{
    LOCKED(drop_block_body(c, store, first));
}
cdb_status cdb_coord_commit_ready(cdb_coord *c)
{
    LOCKED(commit_ready_body(c));
}
cdb_status cdb_coord_hold_all(cdb_coord *c, int dir, int *all)
{
    LOCKED(hold_all_body(c, dir, all));
}
cdb_status cdb_coord_hold_slot(cdb_coord *c, unsigned s, int *held)
{
    LOCKED(hold_slot_body(c, s, held));
}
cdb_status cdb_coord_remove_slot(cdb_coord *c, unsigned s)
{
    LOCKED(remove_slot_body(c, s));
}
cdb_status cdb_coord_leave(cdb_coord *c)
{
    LOCKED(leave_body(c));
}
cdb_status cdb_coord_close_pending(cdb_coord *c)
{
    LOCKED(close_pending_body(c));
}
cdb_status cdb_coord_remove_dir_lock(cdb_coord *c)
{
    LOCKED(remove_dir_lock_body(c));
}

void cdb_coord_release_slot(cdb_coord *c, unsigned s, int created)
{
    mx_lock(c);
    release_slot_body(c, s, created);
    mx_unlock(c);
}

void cdb_coord_release_all(cdb_coord *c)
{
    mx_lock(c);
    release_all_body(c);
    mx_unlock(c);
}

void cdb_coord_abandon(cdb_coord *c)
{
    mx_lock(c);
    abandon_body(c);
    mx_unlock(c);
}
