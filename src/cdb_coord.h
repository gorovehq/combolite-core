/* Coordinator: the in-process stand-in for a database server (spec 5,
 * 5.9, 14.5).
 *
 * Every process that opens a database runs one coordinator. Coordinators
 * share nothing but files in the working directory's coord/ folder:
 *   coord/<slot>            a slot file, written only by its owner: two
 *                           512-byte halves, A and B, written in turn
 *   coord/lock              locked shared by joiners, exclusively by a
 *                           process removing the working directory
 *   coord/join.<session>    a lobby file, written only by the joiner whose
 *                           session identity names it, while it claims a slot
 *                           (fallback only)
 * Claims (the primary role, entry-ID blocks; a slot in the fallback) follow
 * append -> settle -> choose (spec 5.5): write the request, wait the settle
 * interval, and let the same rule pick the winner everywhere: earliest
 * request time, then the lower priority value, then the lower session
 * identity.
 *
 * With the environment's lock hook, a coordinator is alive exactly while it
 * holds the lock on its slot file (spec 5.8): others test the lock without
 * waiting, so a death is seen at once and a live process is never judged
 * dead, however long it stalls. Without the hook (the fallback), it is alive
 * while its heartbeat counter keeps changing. Each observer measures that on
 * its own monotonic clock, so no two processes' clocks have to agree; a
 * heartbeat already older than the dead timeout on the wall clock counts as
 * dead at once. cdb_coord_beat writes a heartbeat when one is due, and
 * callers call it from their own entry points (spec 5.9.6).
 *
 * Where the environment has thread hooks, the database also runs the
 * responder (spec 5.8): a thread that calls cdb_coord_respond every half
 * heartbeat interval, so heartbeats and status go on while an engine call
 * runs. It shares the coordinator through mx, set by the caller after the
 * join and cleared before the leave: every call that changes the record or
 * probes locks takes it, and gives it up while it sleeps. Fields read only
 * by the engine's thread (peers, live_others and the other scan results)
 * are written only by that thread; the responder never touches them. */
#ifndef CDB_COORD_H
#define CDB_COORD_H

#include "combolite/cdb_env.h"
#include "cdb_endian.h"

#define CDB_COORD_HALF 512u /* bytes per slot half (spec 14.5.2) */
/* Most coordinators any build tracks (ADR-0013 C2): the slot name is at most
 * five decimal digits with no leading zero, and the sentinel 65535 / 65534
 * are reserved, so a valid slot index is 0..65533 and the count is bounded by
 * this. The per-slot state (peers, held locks, scan bitmap, join scratch) is
 * allocated once from caller-owned or host env-alloc'd work memory, sized by
 * cdb_coord_work_size, so no build pays for the cap it does not use. */
#define CDB_COORD_SLOTS_MAX 65534u
/* cdb_coord_primary_slot's "no primary" sentinel (ADR-0013 C2): no election
 * runs until C3, so the published primary slot is always this. 65535 is above
 * every valid slot (0..65533) and never a real slot. */
#define CDB_COORD_NO_PRIMARY 0xFFFFu
#define CDB_COORD_MAX_RANGES                            \
    14u /* held entry-ID ranges per slot (ADR-0013 C1): \
         * 14 * 24 = 336 bytes fills [160,496) exactly */
#define CDB_COORD_ID_BLOCK                                     \
    1024u /* entry IDs a caller claims per block (spec 5.9.3): \
           * the db-side claim granularity, coalesced into     \
           * ranges on disk (ADR-0013 C1) */
#define CDB_COORD_MAX_BLOCKS                                                       \
    21u                         /* in-memory held-block slots a db process tracks  \
                                 * (cdb_db id_ranges cap, spec 5.9.3); the on-disk \
                                 * held-ID set is ranges (CDB_COORD_MAX_RANGES) */
#define CDB_COORD_MAX_LOBBY 16u /* lobby files looked at per scan */
#define CDB_COORD_DIR 172u      /* longest coord/ folder path, with its zero */
#define CDB_COORD_PATH 220u     /* the folder plus "/" and the longest name */
/* ADR-0013 C2: the slot count is dynamic (was compile-fixed at 64). It is sized
 * once at join to max(config max_coords-or-default, highest-slot-with-a-file + 1),
 * capped at CDB_COORD_SLOTS_MAX, and never changes while the coordinator is in
 * use (spec 5.2). The Step-6 primary election (coord/primary) remains future
 * work (C3); primary_lock below is a reserved field, unused until then. */

/* Roles (offset 12). */
#define CDB_COORD_FREE 0u
#define CDB_COORD_SUB 1u
#define CDB_COORD_PRIMARY 2u

/* State flags (offset 13). */
#define CDB_COORD_ALIVE 0x01u
#define CDB_COORD_BATON_PENDING 0x02u
#define CDB_COORD_JOURNAL 0x04u
#define CDB_COORD_LOCKED 0x08u /* lock liveness: judge this slot by its lock (spec 5.8) */
#define CDB_COORD_CLOSED 0x10u /* closed, journal pending (spec 5.9.1) */

/* Request kinds (offset 88). */
#define CDB_COORD_REQ_NONE 0u
#define CDB_COORD_REQ_BATON 1u
#define CDB_COORD_REQ_PRIMARY 2u
#define CDB_COORD_REQ_PRIORITY 3u
#define CDB_COORD_REQ_JOIN 4u /* in a lobby file: the slot and priority wanted */
#define CDB_COORD_REQ_ID_BLOCK 5u
#define CDB_COORD_REQ_RECONCILE 6u

/* Status operations (offset 89, spec 5.8). */
#define CDB_COORD_OP_IDLE 0u
#define CDB_COORD_OP_COMMIT 1u
#define CDB_COORD_OP_RECONCILE 2u
#define CDB_COORD_OP_COMPACT 3u
#define CDB_COORD_OP_GRAPH 4u
#define CDB_COORD_OP_RECOVER 5u
#define CDB_COORD_OP_REBASE 6u
#define CDB_COORD_OP_OTHER 255u
#define CDB_COORD_ESTIMATE_UNKNOWN 0xFFFFFFFFu
/* #42 FR2: conservative completion estimate (ms) a busy operation publishes
 * when it has no x/x_total progress basis, so every live holder of a
 * non-baton op (RECONCILE/COMPACT/GRAPH/RECOVER/REBASE, spec 5.8) publishes a
 * finite estimate and a waiter's estimate-bounded wait (cdb_db.c
 * check_slot_collisions, spec 5.9.4/5.9.5) always has a value to read. One
 * shared constant rather than per-op windows: these ops have no measured
 * device-class basis yet (spec 5.9.6), so a single generous bound is the
 * honest floor until one exists. The waiter's own hard cap
 * (CDB_TX_WAIT_HARD_CAP_MS) bounds the wait regardless of this value, so it is
 * an optimisation for the common case, never a trusted limit. */
#define CDB_COORD_ESTIMATE_CONSERVATIVE_MS 30000u

/* One slot half, decoded (spec 14.5.2). Times are in microseconds of the
 * primary's clock. */
typedef struct cdb_coord_rec {
    uint16_t slot;
    uint8_t role;
    uint8_t flags;
    uint16_t priority; /* 1 is the highest */
    uint8_t db_id[16];
    uint8_t session[16];
    uint64_t principal;
    uint64_t beat; /* heartbeat counter */
    uint64_t beat_time;
    uint64_t seq_hwm; /* delta-sequence high-water mark */
    uint64_t tx_hwm;  /* transaction-counter high-water mark */
    uint8_t req_kind;
    uint8_t status_op; /* CDB_COORD_OP_* */
    uint16_t heat;
    uint32_t estimate_ms; /* how long the operation still expects to take */
    uint64_t req_time;
    uint64_t x_total;
    uint64_t cts;
    uint64_t x;
    uint64_t issued;
    uint64_t clock;  /* published by the primary */
    uint64_t pinned; /* archive committed sequence its readers use */
    uint8_t nranges; /* held entry-ID ranges in use (0..CDB_COORD_MAX_RANGES) */
    /* Held entry-ID ranges (ADR-0013 C1, spec 5.9.3): a bounded fixed array,
     * kept in canonical form at every persisted state -- ascending by
     * (store, start_id), non-overlapping, maximally coalesced, each count >= 1.
     * Entry i is on disk at [160 + 24*i, 160 + 24*(i+1)). */
    struct cdb_coord_range {
        uint64_t store;
        uint64_t start_id; /* first held entry ID of this run */
        uint64_t count;    /* consecutive IDs held; count >= 1 */
    } ranges[CDB_COORD_MAX_RANGES];
    uint64_t status_start; /* when the operation began; 0 when idle */
} cdb_coord_rec;

/* Encodes r into one 512-byte half. */
void cdb_coord_encode(const cdb_coord_rec *r, cdb_byte_order order, uint8_t *out);
/* Decodes and checks one half. CDB_E_CORRUPT for a wrong magic, byte order
 * or CRC; CDB_E_UNSUPPORTED for another epoch; CDB_E_MALFORMED for nonzero
 * reserved bytes, an unknown role, too many ranges, or a non-canonical range
 * array (out of order, overlapping, non-coalesced-adjacent, or count 0 --
 * ADR-0013 C1). Fuzz/torn input yields only CDB_E_CORRUPT / CDB_E_MALFORMED /
 * CDB_OK: never a hang, undefined behaviour, or a garbage range. */
cdb_status cdb_coord_decode(const uint8_t *in, cdb_byte_order order, cdb_coord_rec *r);

/* The coord/primary durable election record (ADR-0013 C3, spec 14.5.1). One
 * 512-byte record, written in place then synced; its epoch is always this. */
#define CDB_COORD_PRIMARY_EPOCH 1u
/* "\x89CDBPRI\n" magic length -- the record carries only these fields; the rest
 * of the 512 bytes is reserved and must be zero (fail-closed on decode). */
typedef struct cdb_coord_primary_rec {
    uint16_t slot;   /* the primary's slot */
    uint16_t nslots; /* the sized slot count, immutable while in use (spec 5.2) */
    uint8_t db_id[16];
    uint8_t session[16]; /* the primary's session at the time it was written */
} cdb_coord_primary_rec;

/* Encodes the coord/primary record into one 512-byte block (ADR-0013 C3). */
void cdb_coord_primary_encode(const cdb_coord_primary_rec *r, cdb_byte_order order, uint8_t *out);
/* Decodes and checks a coord/primary record. A wrong magic, byte order, epoch
 * or CRC -> CDB_E_CORRUPT (the reader treats it as torn/missing); nonzero
 * reserved bytes -> CDB_E_MALFORMED (spec 14.6.5). Fuzz/torn input yields only
 * CDB_E_CORRUPT / CDB_E_MALFORMED / CDB_OK: never a hang, undefined behaviour,
 * or a garbage field. The db_id is returned, not matched here -- the reader
 * matches it against its own and treats a mismatch as torn/missing. */
cdb_status cdb_coord_primary_decode(const uint8_t *in, cdb_byte_order order,
                                    cdb_coord_primary_rec *r);

/* Timing and capacity. Zero fields take the provisional defaults of spec
 * 5.9.6; they move to the device-class table once measured. */
typedef struct cdb_coord_config {
    unsigned max_coords;   /* 0: the profile default (host 64, mcu 2); capped at
                            * CDB_COORD_SLOTS_MAX. The actual slot count is at
                            * least this and grows to cover any higher slot that
                            * already has a file on disk (ADR-0013 C2). */
    int64_t beat_ns;       /* heartbeat interval; 0: 1 s */
    unsigned dead_after;   /* heartbeat intervals before a coordinator is dead; 0: 3 */
    int64_t settle_ns;     /* settle interval (spec 5.5); 0: 2 ms */
    int64_t baton_wait_ns; /* longest wait for the baton; 0: the holder's service
                              window plus the dead timeout (spec 5.9.8) */
} cdb_coord_config;

/* The parts of another coordinator's record that the choices here use. */
typedef struct cdb_coord_brief {
    uint16_t slot;
    uint8_t role;
    uint8_t req_kind;
    uint16_t priority;
    uint8_t session[16];
    uint64_t req_time;
    uint64_t clock;
    uint64_t pinned;
    uint64_t cts;
    uint64_t issued; /* nonzero while it holds the baton */
    uint64_t x, x_total;
    uint64_t beat_time;   /* when its record was written */
    uint8_t status_op;    /* CDB_COORD_OP_* */
    uint32_t estimate_ms; /* as of beat_time */
} cdb_coord_brief;

/* What one observer knows about another coordinator: when its counter last
 * changed, on the observer's monotonic clock. */
typedef struct cdb_coord_peer {
    int seen;
    int confirmed; /* its counter changed while watched, or its lock answered */
    int live;
    int by_lock; /* judged by its lock (spec 5.8), not its heartbeat */
    uint64_t beat;
    int64_t changed_at;
    int64_t moved_at; /* when its baton or progress last changed */
    cdb_coord_brief b;
} cdb_coord_peer;

typedef struct cdb_coord_lobby {
    char name[48];
    int live;
    cdb_coord_brief b;
} cdb_coord_lobby;

typedef struct cdb_coord {
    cdb_env env;
    cdb_coord_config cfg;
    cdb_byte_order order;
    char dir[CDB_COORD_DIR];   /* the coord/ folder */
    char path[CDB_COORD_PATH]; /* this coordinator's slot file */
    cdb_storage st;
    int joined;
    unsigned next_half; /* the half the next write goes to */
    cdb_coord_rec me;
    int have_mono;
    int64_t offset;    /* primary clock = monotonic clock + offset */
    int64_t last_beat; /* monotonic time of the last heartbeat written */
    int64_t joined_at;
    /* Dynamic slot state (ADR-0013 C2). nslots is the sized capacity, fixed
     * once at join (spec 5.2); hi is one past the highest slot that had a file
     * at the last listing (0 when none), so slot loops run to hi, never to the
     * cap. peers and held point into the once-allocated work block, as do the
     * scan bitmap and the fallback join scratch. */
    unsigned nslots;       /* sized slot count; 1..CDB_COORD_SLOTS_MAX */
    unsigned hi;           /* one past the highest listed slot */
    void *work;            /* the per-slot work block (cdb_coord_work_size bytes) */
    int work_owned;        /* the core env-alloc'd work and must free it at leave */
    cdb_coord_peer *peers; /* [nslots], in the work block */
    uint8_t *slot_bm;      /* [bits nslots]: slot s has a file, from the last scan */
    uint8_t *lost_bm;      /* [bits nslots]: fallback join -- slots already lost */
    uint8_t *lost_prio;    /* [2*nslots + 1]: fallback join -- priorities already lost */
    cdb_coord_lobby lobby[CDB_COORD_MAX_LOBBY];
    unsigned nlobby;
    unsigned live_others;     /* other live coordinators at the last scan */
    int primary;              /* slot of the live primary at the last scan; -1 none */
    uint64_t max_cts;         /* highest CTS any other slot file shows, live or not */
    unsigned journals_others; /* other slot files whose journal is in use, live or not */
    uint64_t min_pin;         /* lowest sequence a live other publishes (spec 5.9.7); 0 none */
    int64_t scanned_at;       /* monotonic time of the last scan */
    int64_t req_at;           /* monotonic time of this coordinator's baton request */
    int commit_ready;         /* nonzero once the post-join commit wait has passed */
    int use_locks;            /* the environment has the lock hook (spec 5.8) */
    cdb_lock *slot_lock;      /* this slot's lock, held for the session */
    cdb_lock *dir_lock; /* coord/lock: shared while joining, exclusive to remove the directory */
    cdb_lock *primary_lock;   /* coord/primary's lock (ADR-0013 C3): held by the
                               * primary for the session (lock mode); NULL for a
                               * subordinate, or in fallback mode */
    unsigned primary_slot;    /* the published primary slot (ADR-0013 C3): this
                               * coordinator's own slot when it is primary, the
                               * adopted record's slot when subordinate, else
                               * CDB_COORD_NO_PRIMARY */
    int64_t primary_next_try; /* earliest monotonic time to retry a rank>0
                               * re-election (reviewer change 2, non-blocking);
                               * 0 = try at the next beat */
    cdb_lock **held;          /* [nslots] other slots' locks, in the work block */
    int holding_all;          /* cdb_coord_hold_all succeeded and is not released */
    cdb_mutex *mx;            /* shared with the responder; NULL without one */
    int64_t wrote_at;         /* monotonic time of the last record written, by either thread */
    int lost;                 /* the responder found the slot taken over (fallback) */
} cdb_coord;

/* What cdb_coord_status_begin replaced, for cdb_coord_status_end. */
typedef struct cdb_coord_status_save {
    uint8_t op;
    uint64_t start;
} cdb_coord_status_save;

/* Joins the coordinators of the database in dir (created if missing; its
 * parent must exist). With the lock hook, holds coord/lock shared while it
 * takes the lowest slot whose lock it gets (spec 5.9.5); without it, claims a
 * slot through the lobby. Then picks the lowest priority value no live
 * coordinator uses, and claims the primary role if no live coordinator holds
 * it (spec 5.2). May wait: the settle interval, a process removing the
 * working directory, and, for any other coordinator judged by its heartbeat
 * that has not been watched yet, until its heartbeat moves or the dead
 * timeout passes.
 * CDB_E_BUSY when every slot is held by a live coordinator. */
cdb_status cdb_coord_join(cdb_coord *c, const cdb_env *env, const char *dir,
                          const uint8_t db_id[16], cdb_byte_order order,
                          const cdb_coord_config *cfg);

/* Decides whether this process can adopt the journal of slot s, a dead or
 * closed slot whose record says its journal is in use (spec 5.9.5): nonzero
 * yes. NULL: every journal can be adopted. */
typedef int (*cdb_coord_adoptable_fn)(void *arg, unsigned s);

/* cdb_coord_join, but with the lock hook a slot whose journal this process
 * cannot adopt is passed over for the next one. The per-slot work block is
 * env-alloc'd (host) when the environment has the alloc hook. */
cdb_status cdb_coord_join_with(cdb_coord *c, const cdb_env *env, const char *dir,
                               const uint8_t db_id[16], cdb_byte_order order,
                               const cdb_coord_config *cfg, cdb_coord_adoptable_fn adoptable,
                               void *arg);

/* cdb_coord_join_with, but with a preferred work buffer for the per-slot state
 * (ADR-0013 C2 D1). work of work_size bytes is used as-is (never freed by the
 * core) when it is at least cdb_coord_work_size(nslots) for the slot count sized
 * at join. Otherwise -- NULL, or too small -- the host env-allocs the block
 * (freed at leave); with no env alloc hook (mcu) and no big-enough buffer, the
 * join returns CDB_E_OUT_OF_BUDGET before anything is created (fail-closed). */
cdb_status cdb_coord_join_work(cdb_coord *c, const cdb_env *env, const char *dir,
                               const uint8_t db_id[16], cdb_byte_order order,
                               const cdb_coord_config *cfg, cdb_coord_adoptable_fn adoptable,
                               void *arg, void *work, size_t work_size);

/* The bytes the per-slot work block needs for nslots slots (ADR-0013 C2): the
 * peer array, the held-lock array, the scan bitmap and the fallback join
 * scratch, laid out once. Monotonic in nslots and overflow-safe to the cap. */
size_t cdb_coord_work_size(unsigned nslots);

/* The peer record for slot s (tests), or NULL when s is at or above the sized
 * slot count. Read-only; the slot state is lock-free read-mostly. */
const cdb_coord_peer *cdb_coord_peer_at(const cdb_coord *c, unsigned s);

/* The published primary slot (ADR-0013 C3): this coordinator's slot when it is
 * primary, the slot adopted from coord/primary when subordinate, or
 * CDB_COORD_NO_PRIMARY when no primary is known (e.g. before a join, or a
 * fallback joiner that found no valid record). */
unsigned cdb_coord_primary_slot(const cdb_coord *c);

/* Refreshes which slots have a file (the scan bitmap) and hi, by listing the
 * coord/ folder without reading the slot files (ADR-0013 C2): cheap company to
 * a merge that must open only listed slots, never 0..cap. */
cdb_status cdb_coord_relist(cdb_coord *c);

/* Nonzero if slot s had a file at the last listing/scan; 0 when s is at or
 * above the sized slot count. */
int cdb_coord_slot_listed(const cdb_coord *c, unsigned s);

/* Writes a heartbeat if one is due (force: now), refreshes what is known
 * about the others, and elects a new primary if the old one died.
 * CDB_E_BUSY if another coordinator has taken this one's slot, which in the
 * fallback happens after this process was silent past the dead timeout. */
cdb_status cdb_coord_beat(cdb_coord *c, int force);

/* The responder's turn (spec 5.8): writes a heartbeat carrying the current
 * status, whatever the engine is doing. Never scans: what the engine knows
 * of the others is left alone. In the fallback, after a silence past the
 * dead timeout (the process was stopped), it first checks that the slot is
 * still this session's; if not, nothing more is written and every later
 * cdb_coord_beat returns CDB_E_BUSY. When handover is not NULL and this
 * coordinator holds the baton, *handover is set if another live coordinator
 * is asking for the baton or a reconciliation, read from the slot files
 * there and then. */
cdb_status cdb_coord_respond(cdb_coord *c, int *handover);

/* Publishes the operation this process is busy with (spec 5.8, offset 89),
 * from now; written with the next heartbeat, with an estimate the
 * coordinator keeps from the baton's progress where it can. Nested
 * operations save the outer one and restore it with cdb_coord_status_end. */
void cdb_coord_status_begin(cdb_coord *c, uint8_t op, cdb_coord_status_save *save);
void cdb_coord_status_end(cdb_coord *c, const cdb_coord_status_save *save);

/* Lets go of every held entry-ID range (a fresh database closing alone). */
void cdb_coord_forget_blocks(cdb_coord *c);

/* Raises the slot's transaction-counter high-water mark to hwm and makes it
 * durable (spec 14.4.3): counters below it may then be used. */
cdb_status cdb_coord_reserve_tx(cdb_coord *c, uint64_t hwm);

/* The baton (spec 5.3, 5.4, 5.9.8): the right to write the archive. A slot
 * holds it while its issue time is nonzero.
 *
 * cdb_coord_baton_take requests it, declaring x_total units of work, and
 * waits: it sleeps through the environment and heartbeats, until the baton
 * is granted or the holder times out. *granted is 0 when the wait cap
 * passed, or at once when the holder's published estimate shows it busy
 * past the cap (spec 5.8); the request is then withdrawn. With no other live coordinator it
 * is granted at once, with no settle. Holding it already is a grant. */
cdb_status cdb_coord_baton_take(cdb_coord *c, uint64_t x_total, int *granted);

/* One attempt, without waiting; leaves the request in place on a miss. */
cdb_status cdb_coord_baton_try(cdb_coord *c, uint64_t x_total, int *granted);

/* Publishes progress x of the work declared; written with the next
 * heartbeat. */
void cdb_coord_baton_progress(cdb_coord *c, uint64_t x);

/* Gives the baton up and withdraws any request. */
cdb_status cdb_coord_baton_release(cdb_coord *c);

/* Nonzero while this coordinator holds the baton. */
int cdb_coord_baton_held(const cdb_coord *c);

/* Nonzero if another live coordinator was requesting the baton, or a
 * reconciliation, at the last scan. */
int cdb_coord_baton_wanted(const cdb_coord *c);

/* Records (on) or withdraws a reconciliation request in this slot (spec
 * 5.9.8): the baton holder reconciles at its next chance, merging every
 * slot's journal. A baton request or a held baton already covers it, and is
 * left as it is. */
cdb_status cdb_coord_request_reconcile(cdb_coord *c, int on);

/* Before an archive commit: scans, and CDB_E_BUSY if this coordinator no
 * longer holds the highest CTS (spec 5.9.8, fencing). */
cdb_status cdb_coord_baton_fence(cdb_coord *c);

/* Before every archive write: writes a heartbeat if one is due, and
 * CDB_E_BUSY if another slot has published a higher CTS. In the fallback,
 * also CDB_E_BUSY once this coordinator has gone half the dead timeout
 * without a heartbeat (the lease margin, spec 5.9.8). */
cdb_status cdb_coord_guard(cdb_coord *c);

/* Sets or clears the slot's "journal in use" flag and makes it durable
 * (spec 14.4.7 rule 7). */
cdb_status cdb_coord_set_journal(cdb_coord *c, int in_use);

/* Publishes the archive committed sequence this process reads (spec 5.9.7). */
cdb_status cdb_coord_publish_pin(cdb_coord *c, uint64_t seq);

/* Claims count consecutive entry IDs for store, starting at or above floor,
 * through append -> settle -> choose (spec 5.9.3, 14.5.2; ADR-0013 C1). The
 * claimed run coalesces with an adjacent same-store held range, so a
 * sequential claim stays one range. CDB_E_OVERFLOW when the slot already holds
 * CDB_COORD_MAX_RANGES non-adjacent runs and the new one cannot coalesce (the
 * tx must split or back off -- fail-closed, no partial claim). With no other
 * live coordinator, no settle wait is needed. count must be >= 1. */
cdb_status cdb_coord_claim_range(cdb_coord *c, uint64_t store, uint64_t floor, uint64_t count,
                                 uint64_t *start_id);

/* Releases the held sub-span [start_id, start_id + count) for store once
 * reconciliation has recorded it (spec 5.9.3; ADR-0013 C1). A sub-span equal
 * to a whole range drops it; an edge sub-span trims it; an interior sub-span
 * splits it into <= 2 ranges (CDB_E_OVERFLOW if that would exceed
 * CDB_COORD_MAX_RANGES -- the span is kept, never lost). Releasing a span that
 * is not held is an idempotent no-op (CDB_OK). */
cdb_status cdb_coord_release_range(cdb_coord *c, uint64_t store, uint64_t start_id, uint64_t count);

/* Claims a block of CDB_COORD_ID_BLOCK consecutive entry IDs for store,
 * starting at or above floor (cdb_coord_claim_range with that count). */
cdb_status cdb_coord_claim_block(cdb_coord *c, uint64_t store, uint64_t floor, uint64_t *first);

/* Releases the held block [first, first + CDB_COORD_ID_BLOCK)
 * (cdb_coord_release_range with that count). */
cdb_status cdb_coord_drop_block(cdb_coord *c, uint64_t store, uint64_t first);

/* Refreshes the live coordinator list if older than half a heartbeat
 * interval, and on the first commit after joining alongside another live
 * coordinator, waits one heartbeat interval plus the settle interval
 * (spec 5.9.4). */
cdb_status cdb_coord_commit_ready(cdb_coord *c);

/* Reads slot s's file: *valid is 0 when there is none, or none of this
 * database. */
cdb_status cdb_coord_read_slot(cdb_coord *c, unsigned s, cdb_coord_rec *r, int *valid);

/* Takes every other slot's lock, so this coordinator owns every slot and may
 * remove their files (spec 5.9.5); with dir, first coord/lock exclusively,
 * as removing the working directory needs. None of it waits. *all is 1 when
 * everything was taken, and holding_all is then set until
 * cdb_coord_release_all; when anything is held by another process, nothing
 * stays held and *all is 0. Without the lock hook, *all is whether no other
 * coordinator is alive by the heartbeat rules. */
cdb_status cdb_coord_hold_all(cdb_coord *c, int dir, int *all);

/* Releases what cdb_coord_hold_all took. */
void cdb_coord_release_all(cdb_coord *c);

/* Removes slot s's file, once a merge has taken in everything it stood for.
 * Only while holding every slot (cdb_coord_hold_all): CDB_E_STATE otherwise,
 * and for this coordinator's own slot. */
cdb_status cdb_coord_remove_slot(cdb_coord *c, unsigned s);

/* Leaves cleanly: removes the slot file and releases its lock. */
cdb_status cdb_coord_leave(cdb_coord *c);

/* Leaves with the journal pending (spec 5.9.1): records the slot as closed,
 * no longer alive, with its journal flag, held blocks and counters kept,
 * makes that durable, and releases the slot's lock without removing its
 * file. Whoever merges, adopts or cleans up after it reads the record. */
cdb_status cdb_coord_close_pending(cdb_coord *c);

/* Removes coord/lock while holding it exclusively (cdb_coord_hold_all with
 * dir), so the folders can go; the lock stays held until
 * cdb_coord_release_all, after the folders are removed. A joiner that comes
 * meanwhile creates a new coord/lock, and the folders stay. */
cdb_status cdb_coord_remove_dir_lock(cdb_coord *c);

/* Takes the lock of another process's slot, without waiting, so that nobody
 * takes the slot over while its journal is merged (spec 5.9.5). *held is 0
 * when a live process has it, and 1 when it is now held, until
 * cdb_coord_release_slot. Only with the lock hook, and for a slot not held
 * already (cdb_coord_hold_all). The lock hook creates a missing slot file. */
cdb_status cdb_coord_hold_slot(cdb_coord *c, unsigned s, int *held);

/* Releases a slot taken with cdb_coord_hold_slot. created: the slot had no
 * file before, so the empty one the lock made is removed first. */
void cdb_coord_release_slot(cdb_coord *c, unsigned s, int created);

/* Gives up the slot without touching its files, as a crash would: closes
 * the slot file and releases every lock. */
void cdb_coord_abandon(cdb_coord *c);

/* The primary's clock now, in nanoseconds (spec 14.5.3). */
int64_t cdb_coord_clock(cdb_coord *c);

/* The choose rule of spec 5.5: nonzero if a's request beats b's. */
int cdb_coord_beats(const cdb_coord_brief *a, const cdb_coord_brief *b);

#endif
