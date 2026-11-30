/* Pager: logical pages over append-only storage (spec 1.7, 2, 3.2, 12.1, 14.7).
 *
 * Every logical page ID resolves through the anchor map, a multi-level
 * table updated copy-on-write. Changed pages are appended at the append
 * point; nothing referenced by the committed state is ever overwritten.
 * A commit writes the new anchor map (and its mirror copy) and the free-space
 * list, then commits the file header.
 *
 * This milestone supports one page size per file. All memory comes from the
 * caller through cdb_pager_config. */
#ifndef CDB_PAGER_H
#define CDB_PAGER_H

#include <stddef.h>
#include <stdint.h>

#include "combolite/cdb_storage.h"
#include "cdb_catroot.h"
#include "cdb_header.h"
#include "cdb_page.h"

/* Anchor states (spec 14.7.2). */
#define CDB_ANCHOR_UNUSED 0u
#define CDB_ANCHOR_LIVE 1u
#define CDB_ANCHOR_RESERVED 2u
#define CDB_ANCHOR_RELEASED 3u
/* Only in memory, never written: the page is in the overlay (spec 5.9.1). */
#define CDB_ANCHOR_PRIVATE 4u

/* Most pages one free-space chain may use; a longer list needs compaction. */
#define CDB_PAGER_CHAIN_MAX 128u

/* Most pages one multi-page extent may span (ADR-0007 Slice B). A modest cap
 * bounds the span buffer and guards against an oversized or forged extent_len
 * driving an out-of-bounds read or an integer overflow of extent_len*page_size
 * (CWE-190); a larger value falls back to the single-page overflow chain. */
#define CDB_EXTENT_MAX_PAGES 16u

/* Page sequence numbers are reserved durably in blocks of this size (spec 12.1). */
#define CDB_SEQ_RESERVE_BLOCK 1024u

/* One anchor-map leaf entry, decoded: where logical page lid lives now
 * (spec 14.7.2). */
typedef struct cdb_anchor_entry {
    uint64_t phys;       /* physical page number; 0 = none */
    uint8_t size_log2;   /* page size as a power of two */
    uint8_t state;       /* one of CDB_ANCHOR_* */
    uint16_t extent_len; /* pages in the extent, or 0 for a single page. #42 FR4.4
                          * DEFER: multi-page extents are unimplemented, so this is
                          * hard 0 today (docs/BACKLOG.md). */
} cdb_anchor_entry;

/* One cached data page slot (spec 2, backlog). */
typedef struct cdb_page_cache_slot {
    uint64_t lid;        /* logical page ID; 0 = empty */
    uint64_t phys;       /* physical page number on storage */
    uint64_t lru;        /* LRU timestamp */
    uint8_t state;       /* CDB_ANCHOR_LIVE or CDB_ANCHOR_PRIVATE */
    cdb_page_header hdr; /* decoded header of verified page */
    uint8_t *page;       /* pointer to page_size buffer */
} cdb_page_cache_slot;

/* A run of free physical pages, as kept on the free-space list
 * (spec 14.7.4). A freed_seq of 0 means "reusable now". */
typedef struct cdb_free_extent {
    uint64_t start;     /* physical page number */
    uint64_t len;       /* in pages */
    uint64_t freed_seq; /* committed sequence of the commit that freed it */
} cdb_free_extent;

/* One cached anchor-map node. Each node has a primary copy and a mirror copy
 * (spec 3.5). Leaf copies hold the same entries; interior copies point into
 * their own tree. */
typedef struct cdb_pager_node {
    int in_use;            /* this cache slot holds a node */
    int dirty;             /* changed since the last commit; never evicted */
    unsigned level;        /* 0 = leaf; the root is at depth - 1 */
    uint64_t number;       /* position from the left within its level */
    uint8_t *primary;      /* page image, page_size bytes */
    uint8_t *mirror;       /* page image, page_size bytes */
    uint64_t phys_primary; /* where the primary copy is on disk; 0 = not yet written */
    uint64_t phys_mirror;  /* where the mirror copy is on disk; 0 = not yet written */
    uint64_t lru;          /* last-use stamp, for choosing which clean node to evict */
} cdb_pager_node;

/* Resolves the page subkey of domain_id for a page naming salt_index: an
 * index into the archive's salt table, or CDB_SALT_INDEX_FILE for the
 * overlay's own salt (spec 14.2.8). It must do no I/O: it runs inside page
 * reads and writes. */
typedef cdb_status (*cdb_pager_key_fn)(void *ctx, uint64_t domain_id, uint32_t key_version,
                                       uint16_t salt_index, uint8_t key_out[32]);

/* The writing session (spec 12.1, 14.2.5, 14.2.8). Open and create clear
 * it; reload keeps it. */
typedef struct cdb_pager_session {
    uint16_t slot;   /* coordinator slot: the overlay's nonce track is 0xFFFE << 16 | slot */
    uint64_t ov_seq; /* next overlay page sequence; starts at 1, never goes back */
    /* Gives the salt index for this session's encrypted archive pages, adding
     * the session's salt to the in-memory table if it is not there. No I/O.
     * Called at the first such page after an open, reload or commit. */
    cdb_status (*salt_assign)(void *ctx, uint16_t *index);
    /* Runs at the start of every archive commit, before anything is synced;
     * it may write pages. commit_seq is the sequence the commit will have;
     * salt_used says whether the commit holds a page under the assigned salt. */
    cdb_status (*precommit)(void *ctx, uint64_t commit_seq, int salt_used);
    void *ctx;
} cdb_pager_session;

/* Memory the caller lends the pager for its whole life. The pager keeps the
 * pointers and never frees them. The number of usable node slots is the
 * smaller of node_cap and what the arena holds; it must be at least 10. */
typedef struct cdb_pager_config {
    uint8_t *arena; /* 2 * page_size bytes per node, plus two scratch pages */
    size_t arena_size;
    cdb_pager_node *nodes; /* node_cap cache slots */
    size_t node_cap;
    cdb_free_extent *free_list; /* in-memory free-space list, free_cap entries */
    size_t free_cap;
    uint8_t *page_cache;    /* optional: data page cache memory; NULL = disabled */
    size_t page_cache_size; /* size of page_cache in bytes */
    /* Optional working buffer for multi-page extents (ADR-0007 Slice B). When
     * NULL (the default), extents are disabled and large overflow values store
     * as single-page chains exactly as before. When lent, it must hold at least
     * CDB_EXTENT_MAX_PAGES * page_size bytes; the pager seals/opens a whole
     * extent span in it as one unit. Caller-owned; never freed by the pager. */
    uint8_t *extent_scratch;
    size_t extent_scratch_size;
} cdb_pager_config;

/* An open pager. All fields are internal; other modules use the functions
 * below. Not safe to share between threads. */
typedef struct cdb_pager {
    cdb_storage st;
    cdb_header_state hs; /* file header; hs.record is the committed record */
    cdb_pager_config cfg;
    size_t node_count; /* usable node cache slots */
    uint8_t *scratch;  /* one page of working space, used by many internal steps */
    uint8_t *page2;    /* second scratch page, used by compaction */
    uint64_t
        chain_pages[2 * CDB_PAGER_CHAIN_MAX]; /* pages reserved for the two free-space chains */
    size_t page_size;
    cdb_page_format fmt;
    cdb_byte_order order;
    unsigned checksum_alg;
    unsigned addr_width;    /* 4 or 8 bytes */
    uint64_t data_start;    /* first physical page after the header and location 0 */
    uint64_t append_point;  /* first physical page past the end of the used file */
    uint64_t next_seq;      /* next page sequence number to hand out */
    uint64_t seq_hwm;       /* sequences below this are durably reserved (spec 12.1) */
    uint64_t seq_at_commit; /* next_seq after the last commit or open */
    uint64_t next_lid;      /* next logical page ID to hand out; IDs start at 1 */
    unsigned depth;         /* levels in the anchor map, 1 to 8 */
    uint64_t root_primary;  /* physical pages of the anchor-map root; 0 = not written yet */
    uint64_t root_mirror;
    uint64_t free_root; /* free-space chains as of the last commit */
    uint64_t free_mirror;
    size_t free_len;                                           /* extents in cfg.free_list */
    size_t leaf_fan, inner_fan, root_leaf_fan, root_inner_fan; /* entries per node kind */
    uint64_t lru_clock;
    int read_only; /* the file has a feature this build can only read */
    int dirty;     /* anything to commit */
    /* Catalog root slots at location 0 (spec 14.3). */
    uint64_t loc0;          /* byte offset of location 0 */
    cdb_catroot catroot;    /* the root in force; zero if no catalog yet */
    int cat_exists;         /* a catalog root has been committed */
    int cat_dirty;          /* catroot changed; the next commit writes a slot */
    unsigned cat_next_slot; /* catalog root slot (0 or 1) the next write goes to */
    /* Sharing the archive with other processes (spec 5.9). Kept by
     * cdb_pager_reload; cleared by open and create. */
    int private_mode;     /* writes go to the overlay; commits are refused */
    cdb_storage overlay;  /* the overlay file, while private_mode */
    uint64_t ov_next;     /* next overlay page number; 0 means "none" */
    uint64_t reuse_below; /* space freed at this sequence or later is not reused; 0: no limit */
    cdb_status (*guard)(void *ctx); /* checked before every archive write; NULL: none */
    void *guard_ctx;
    /* Cryptographic and security state (spec 12, 14.2.5). */
    uint8_t aead_alg;
    uint8_t master_key[32];
    uint8_t integrity_key[32];
    int has_master_key;
    int has_integrity_key;
    cdb_pager_key_fn domain_key_fn;
    void *domain_key_ctx;
    cdb_pager_session sess;
    uint16_t salt_index; /* from sess.salt_assign since the last commit; 0 = not yet */
    int salt_used;       /* an encrypted archive page was written since the last commit */
    /* Optional data page cache in caller memory. */
    cdb_page_cache_slot *cache_slots;
    size_t cache_count;
    size_t cache_sets;
    uint64_t cache_clock;
} cdb_pager;

/* Returns bytes needed for a data page cache of n_pages pages. */
size_t cdb_pager_cache_size(size_t page_size, size_t n_pages);

/* Wipes and invalidates cached data pages for domain_id (0 for all). */
void cdb_pager_cache_wipe_domain(cdb_pager *p, uint64_t domain_id);

/* Configures encryption, integrity keys, and enclave domain key resolver on the pager. */
void cdb_pager_set_crypto(cdb_pager *p, unsigned aead_alg, const uint8_t *master_key,
                          const uint8_t *integrity_key, cdb_pager_key_fn domain_key_fn,
                          void *domain_key_ctx);

/* Sets the writing session after open or create: slot, salt hooks and
 * context. The overlay counter is left as it is. Without a session, an
 * encrypted archive page can't be written (CDB_E_SECURITY). */
void cdb_pager_set_session(cdb_pager *p, uint16_t slot,
                           cdb_status (*salt_assign)(void *ctx, uint16_t *index),
                           cdb_status (*precommit)(void *ctx, uint64_t commit_seq, int salt_used),
                           void *ctx);

/* Creates a new database on empty storage. h supplies the file settings:
 * byte order, page size (default_page_log2, used for every page), address
 * width (CDB_LAYOUT_ADDR64), checksum algorithm and database ID.
 * The storage is copied by value; cfg's buffers must outlive the pager.
 * CDB_E_INVALID_ARG for a page size outside 512 B..64 KiB or buffers too
 * small. The new file is open on return, as after cdb_pager_open. */
cdb_status cdb_pager_create(cdb_pager *p, const cdb_storage *st, const cdb_pager_config *cfg,
                            const cdb_header *h);

/* Opens an existing database. Same ownership rules as cdb_pager_create.
 * CDB_E_CORRUPT when the anchor map root, the free-space list (both chains)
 * or both catalog root slots are damaged; CDB_E_UNSUPPORTED for files using
 * features this build does not handle. There is no close function: the
 * pager holds no resources of its own. */
cdb_status cdb_pager_open(cdb_pager *p, const cdb_storage *st, const cdb_pager_config *cfg);

/* Allocates a new logical page ID. IDs are never reused (spec 4.12).
 * CDB_E_OVERFLOW when the ID space of the file's format is exhausted. */
cdb_status cdb_pager_alloc(cdb_pager *p, uint64_t *lid);

/* Writes a new version of logical page lid: seals it with a fresh sequence
 * number and appends it. tmpl supplies type, store and domain.
 * The first write after a commit goes to a new physical page (copy-on-write);
 * later writes before the next commit overwrite that page in place.
 * The payload (len bytes, at most one page's capacity) is copied. */
cdb_status cdb_pager_write(cdb_pager *p, uint64_t lid, const cdb_page_header *tmpl,
                           const void *payload, size_t len);

/* Reads and verifies logical page lid into page (page_size bytes). The
 * payload starts at page + cdb_page_payload_offset(p->fmt).
 * CDB_E_NOT_FOUND when lid has no live page, CDB_E_CORRUPT when the page
 * fails its checksum. */
cdb_status cdb_pager_read(cdb_pager *p, uint64_t lid, uint8_t *page, cdb_page_header *h);

/* Reads the current version of lid into page and decodes its header
 * without verifying or decrypting it: enough to see a page's domain and
 * salt index (the scrub, 14.2.8). *committed is 0 for a version in the
 * overlay or written since the last commit, which hides the committed one.
 * CDB_E_NOT_FOUND when lid has no live page. */
cdb_status cdb_pager_peek(cdb_pager *p, uint64_t lid, uint8_t *page, cdb_page_header *h,
                          int *committed);

/* Releases logical page lid. Its ID is not reused. */
cdb_status cdb_pager_free(cdb_pager *p, uint64_t lid);

/* Returns lid's anchor entry as it stands now (committed or not). */
cdb_status cdb_pager_lookup(cdb_pager *p, uint64_t lid, cdb_anchor_entry *e);

/* Multi-page extents (ADR-0007 Slice B, spec 14.7.2 extent_len). An extent is a
 * run of npages physically-contiguous pages allocated and freed as one unit,
 * addressed by its base logical page id, and sealed/verified as ONE frame of
 * npages * page_size bytes with a single header and trailer. Overflow/large
 * values are the only user; single-page allocation is unchanged. All four fail
 * closed and never leave a partial allocation or return a partial value. */

/* Grants npages (2..CDB_EXTENT_MAX_PAGES) physically-contiguous pages: a logical
 * id for the base, a contiguous physical run (the first reusable free run large
 * enough, split at the front, else grown contiguously from the append point),
 * the base anchor entry recording phys and extent_len = npages, and the
 * CDB_FEATURE_MULTIPAGE_EXTENT flag set on the file for the next commit.
 * CDB_E_OUT_OF_BUDGET when npages is 0, 1 or above the cap. */
cdb_status cdb_pager_alloc_extent(cdb_pager *p, uint32_t npages, uint64_t *base_lid);

/* Returns the whole [base, base+extent_len) run to the free-space list as one
 * coalesced range and marks the base entry released. CDB_E_NOT_FOUND if the id
 * has no live extent; CDB_E_INVALID_ARG if it is a single page, not an extent. */
cdb_status cdb_pager_free_extent(cdb_pager *p, uint64_t base_lid);

/* Seals payload (len bytes, at most the span's capacity) into the extent's span
 * and programs it as one frame, reusing the page seal at the span size. The base
 * must be a live extent of exactly npages (as allocated). The caller keeps its
 * buffer. Needs the pager's extent_scratch (CDB_E_STATE when absent). */
cdb_status cdb_pager_write_extent(cdb_pager *p, uint64_t base_lid, uint32_t npages,
                                  const cdb_page_header *tmpl, const void *payload, size_t len);

/* Reads and verifies the whole extent span as one unit into the pager's
 * extent_scratch; *h gets the decoded header, *body points at the verified value
 * bytes inside the scratch and *vlen their length. FAIL-CLOSED: a short/torn read
 * or a tag/CRC mismatch yields CDB_E_CORRUPT (CDB_E_SECURITY for an enclave span)
 * and never a partial value; a forged extent_len out of range is rejected before
 * sizing the read. */
cdb_status cdb_pager_read_extent(cdb_pager *p, uint64_t base_lid, uint32_t npages,
                                 cdb_page_header *h, const uint8_t **body, size_t *vlen);

/* Replaces the catalog root; written by the next commit (spec 3.2 step 3). */
void cdb_pager_set_catroot(cdb_pager *p, const cdb_catroot *r);

/* Commits every change since the last commit (spec 3.2 steps 1 to 4).
 * Does nothing when there is nothing to commit. If it fails before the
 * header write, the file still holds the previous commit.
 * CDB_E_BUFFER_TOO_SMALL when the free-space list needs more than
 * CDB_PAGER_CHAIN_MAX pages per chain, or the caller's free_list is full. */
cdb_status cdb_pager_commit(cdb_pager *p);

/* Space reuse and compaction (spec 1.3, 3.4, 3.7).
 *
 * A freed page is reused only once its freeing commit is older than the
 * latest commit: the other header slot may still hold the previous state,
 * which can reference pages the latest commit freed. New writes always take
 * the lowest reusable page before growing the file. */

/* Releases the free tail of the file: lowers the append point past every
 * reusable extent that reaches it, commits, then truncates the storage. Also
 * trims pages a crash left past the append point. Requires no uncommitted
 * changes. *reclaimed is the number of pages released. */
cdb_status cdb_pager_reclaim_tail(cdb_pager *p, uint64_t *reclaimed);

/* Makes all freed space reusable (with a fence commit if needed), moves up to
 * max_moves live pages down into reusable holes, commits twice (so the
 * vacated pages become reusable), then reclaims the tail. */
cdb_status cdb_pager_compact(cdb_pager *p, uint64_t max_moves, uint64_t *moved,
                             uint64_t *reclaimed);

/* Sharing the archive (spec 5.9). Only the baton holder writes the archive
 * file; any other process keeps its changes private. */

/* With overlay non-NULL, later writes go to that file as pages in state
 * CDB_ANCHOR_PRIVATE, freed pages are not tracked, and commit, compaction
 * and tail reclaim return CDB_E_STATE. NULL writes to the archive again.
 * CDB_E_STATE with uncommitted changes: switch after a commit or a reload. */
cdb_status cdb_pager_set_private(cdb_pager *p, const cdb_storage *overlay);

/* Drops every uncommitted change, private or not, and loads the committed
 * state the archive holds now, which another process may have moved on.
 * Keeps the private mode, overlay, reuse limit, guard and session; the
 * overlay starts over from its first page, its sequence numbers do not. */
cdb_status cdb_pager_reload(cdb_pager *p);

/* Space freed by the commit with sequence f is reused only when f is below
 * seq as well as below the committed sequence: seq is the lowest committed
 * sequence another process is reading (spec 5.9.7). 0 lifts the limit. */
void cdb_pager_set_reuse_below(cdb_pager *p, uint64_t seq);

/* guard(ctx) runs before every write to the archive file, the header
 * included; an error from it stops the write and is returned (the lease
 * margin of spec 5.9.8). NULL removes it. */
void cdb_pager_set_guard(cdb_pager *p, cdb_status (*guard)(void *ctx), void *ctx);


/* Reconciled-write-set ring region, rooted by the header region anchor for
 * feature CDB_REGION_FEATURE_WRITESET_RING (#60 B1, spec 14.22). The region is
 * one pinned archive page holding the ring's own self-describing, CRC-protected
 * bytes (not wrapped in a page frame), so a committer can read it directly from
 * an archive snapshot without resolving the anchor map, and a torn or
 * half-published region is caught by the ring's own CRC (fail-closed). */

/* Reads the ring region bytes consistent with the committed header snapshot hs
 * into buf[0, cap). The anchor is located by cdb_header_region_find on
 * hs->record; its physical page is read verbatim from archive_st (the same file
 * p maps), so the read reflects exactly the state hs committed. *len is set to
 * the bytes delivered.
 *
 * FAIL-CLOSED: an absent anchor, an out-of-range physical page, a size that
 * does not fit buf, or a short read yields a non-OK status and *len = 0, so the
 * caller takes the conservative reject (exactly today's behaviour). Integrity of
 * the bytes themselves is the ring's own per-header/per-entry CRC, validated by
 * the ring decode on use. */
cdb_status cdb_pager_read_wsring_region(const cdb_pager *p, const cdb_storage *archive_st,
                                        const cdb_header_state *hs, uint8_t *buf, size_t cap,
                                        size_t *len);

/* Publishes region[0, len) (a formatted ring image) as the archive's ring:
 * allocates a fresh pinned page (copy-on-write), writes the bytes there, frees
 * the previous ring page, and roots the region anchor at the new page in the
 * pager's in-memory committed header. The write is made durable by the next
 * cdb_pager_commit's step-1 barrier, before that commit raises committed_seq
 * (publish-after-sync), so a peer never sees a committed_seq whose covering ring
 * is not yet durable. Single-writer (baton holder) only; call inside a pending
 * pager commit (p->dirty already set). len must be one page. */
cdb_status cdb_pager_wsring_publish(cdb_pager *p, const uint8_t *region, size_t len);

#endif
