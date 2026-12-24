/* Ordered index: B+tree over pager pages (spec 14.8).
 *
 * How edits work: a node is never edited in its page bytes. Instead it is
 * "expanded" into the caller's work memory: a list of cdb_index_entry
 * descriptors (one per key, in key order) pointing into a byte "heap" that
 * holds each full key followed by its value. Inserts and deletes change that
 * list. The node is then encoded back into a fresh page image ("piece") and
 * written through the pager, split into several pieces if it no longer fits.
 * The heap only grows during one edit; replaced bytes are not reclaimed,
 * which is why it is sized at more than twice a page.
 *
 * Child pointers and overflow-chain pointers are logical page IDs. On disk
 * they take the file's address width (4 or 8 bytes); while expanded they are
 * always held as 8 big-endian bytes, so the code can treat them uniformly.
 *
 * Work memory layout (ix->w.bytes, see cdb_index_work_size):
 *   [node image: page_size][read page: page_size][heap][separators]
 * The node image is where pieces are built; the read page receives pages
 * read from the pager; separators hold the first keys of split pieces. */
#include <string.h>

#include "cdb_db.h" /* CR5: cdb_db_domain_stamp for enclave index-node encryption */
#include "cdb_endian.h"
#include "cdb_index.h"
#include "cdb_key.h"
#include "cdb_overflow.h"
#include "cdb_varint.h"
#include "cdb_perf.h"

#ifdef CDB_PERF_COUNTERS
#include <stdlib.h> /* getenv: index-path chaos lever (bench/gate only) */
/* TU-local work counters for the cdb_index range-scan path (#113 slice 2). The
 * scan-active flag gates the shared descend()/comparator counters so put/get/
 * delete leave them at zero (ADR-A). Present only under the bench/gate flag. */
static cdb_perf_counters g_index_pc;
static int g_index_scan;

const cdb_perf_counters *cdb_index_perf_read(void)
{
    return &g_index_pc;
}

void cdb_index_perf_reset(void)
{
    memset(&g_index_pc, 0, sizeof g_index_pc);
}
#endif

/* CR5 (spec 4.4): stamp a node page header with the index's enclave domain, so
 * cdb_pager_write encrypts the node at rest. No-op for a public index (domain 0).
 * The domain is an open enclave, so cdb_db_domain_stamp resolves it in memory;
 * this runs at the index layer (outside any pager operation), so it is safe. */
static cdb_status node_stamp_domain(const cdb_index *ix, cdb_page_header *t)
{
    if (ix->domain_id == 0)
        return CDB_OK;
    return cdb_db_domain_stamp((cdb_db *)ix->db, ix->domain_id, t);
}

void cdb_index_set_domain(cdb_index *ix, const struct cdb_db *db, uint64_t domain_id)
{
    ix->db = db;
    ix->domain_id = domain_id;
}

/* Node payload (spec 14.8.2): level, flags, key count, prefix length, offset
 * of the entry heap; then the shared prefix, the slot directory (2-byte entry
 * offsets in key order), free space, and the entries packed at the end. */
#define NODE_HDR 8u
#define CHILD_BYTES 8u /* children are held as 8 big-endian bytes while expanded */

/* -------------------------------------------------------- sizing */

/* Payload bytes in one page: the node payload must fit in this. */
static size_t capacity_of(const cdb_pager *p)
{
    return cdb_page_capacity(p->fmt, p->page_size);
}

/* Upper bound on the entries one node can hold (plus slack for an edit
 * that adds entries before the node is split). */
static size_t max_entries(size_t cap)
{
    return cap / 3u + 2u; /* the smallest entry is three bytes */
}

/* Heap bytes needed for one expanded node: room for the node's bytes twice
 * over (edits append without reclaiming), plus the shared prefix that
 * expansion copies back onto every key. */
static size_t heap_size(size_t cap)
{
    return 2u * cap + max_entries(cap) * CDB_INDEX_MAX_PREFIX;
}

/* Longest key, and longest inline value, allowed (spec 14.8.7). Keeping
 * items this small guarantees that any four entries fit in one node, so a
 * split always makes progress. */
static size_t max_item(size_t cap)
{
    return (cap - NODE_HDR) / 8u - 4u; /* any four entries fit in one node */
}

/* The two sizing functions are public so callers can size the work memory.
 * They use page_size in place of the (smaller) capacity, which can only
 * over-estimate. */
size_t cdb_index_entries_needed(size_t page_size)
{
    return max_entries(page_size);
}

size_t cdb_index_work_size(size_t page_size)
{
    /* node image, read page, heap, separators */
    return page_size + page_size + heap_size(page_size) + CDB_INDEX_MAX_SPLIT * max_item(page_size);
}

/* -------------------------------------------------------- work memory */

/* The node currently expanded into work memory. Its entries are
 * ix->w.entries[0 .. count). */
typedef struct node {
    unsigned level;   /* 0 = leaf */
    size_t count;     /* number of entries */
    size_t heap_used; /* bytes of the heap taken so far */
} node;

/* Accessors for the four regions of the work memory (see the top of the
 * file). */
static uint8_t *w_image(cdb_index *ix)
{
    return ix->w.bytes;
}
static uint8_t *w_page(cdb_index *ix)
{
    return ix->w.bytes + ix->pager->page_size;
}
static uint8_t *w_heap(cdb_index *ix)
{
    return ix->w.bytes + 2u * ix->pager->page_size;
}
static uint8_t *w_seps(cdb_index *ix)
{
    return w_heap(ix) + heap_size(capacity_of(ix->pager));
}

/* An expanded entry's full key, in the heap. */
static uint8_t *ent_key(cdb_index *ix, const cdb_index_entry *e)
{
    return w_heap(ix) + e->off;
}

/* Drops an entry's key but keeps its value: the value sits right after the key. */
static void clear_key(cdb_index_entry *e)
{
    e->off += e->klen;
    e->klen = 0;
}
/* An expanded entry's value bytes (or 8-byte big-endian child/chain ID). */
static uint8_t *ent_val(cdb_index *ix, const cdb_index_entry *e)
{
    return w_heap(ix) + e->off + e->klen;
}

/* Appends a new entry to the heap and fills in descriptor *e. The key is
 * the concatenation k1 + k2 (used to glue a node's shared prefix back onto
 * a stored suffix); either part may be empty. Sets tlen = vl; callers fix
 * tlen for leaf values held in an overflow chain. CDB_E_BUFFER_TOO_SMALL if
 * the heap is full. The value is copied with memmove, so it may already lie
 * in the heap. */
static cdb_status heap_add(cdb_index *ix, node *n, const uint8_t *k1, size_t l1, const uint8_t *k2,
                           size_t l2, const uint8_t *v, size_t vl, cdb_index_entry *e)
{
    size_t need = l1 + l2 + vl;
    if (need > heap_size(capacity_of(ix->pager)) - n->heap_used)
        return CDB_E_BUFFER_TOO_SMALL;
    e->off = (uint32_t)n->heap_used;
    e->klen = (uint32_t)(l1 + l2);
    e->vlen = (uint32_t)vl;
    e->tlen = (uint32_t)vl;
    if (l1)
        memcpy(w_heap(ix) + n->heap_used, k1, l1);
    if (l2)
        memcpy(w_heap(ix) + n->heap_used + l1, k2, l2);
    if (vl)
        memmove(w_heap(ix) + n->heap_used + l1 + l2, v, vl);
    n->heap_used += need;
    return CDB_OK;
}

/* -------------------------------------------------------- node pages */

/* A read-only look at a node page's payload, without expanding it. Used by
 * lookups and cursors, which do not need the work heap. */
typedef struct node_view {
    const uint8_t *pl; /* the payload (just past the page header) */
    size_t cap;        /* payload capacity */
    unsigned level;
    unsigned flags;
    size_t count;      /* number of entries */
    size_t prefix_len; /* shared prefix length; the prefix sits at pl + NODE_HDR */
} node_view;

/* Decodes and sanity-checks the node header at pl (spec 14.8.7): the level
 * must be below the depth limit, the prefix within its limit, and the
 * header, prefix and slot directory must all end before the entry heap,
 * which must lie inside the payload. CDB_E_CORRUPT otherwise. */
static cdb_status view_node(const cdb_index *ix, const uint8_t *pl, node_view *v)
{
    size_t heap;
    v->pl = pl;
    v->cap = capacity_of(ix->pager);
    v->level = pl[0];
    v->flags = pl[1];
    v->count = cdb_load_u16(pl + 2, ix->pager->order);
    v->prefix_len = cdb_load_u16(pl + 4, ix->pager->order);
    heap = cdb_load_u16(pl + 6, ix->pager->order);
    if (v->level >= CDB_INDEX_MAX_DEPTH || v->prefix_len > CDB_INDEX_MAX_PREFIX
        || NODE_HDR + v->prefix_len + 2u * v->count > heap || heap > v->cap)
        return CDB_E_CORRUPT;
    return CDB_OK;
}

/* Decodes entry i: its key suffix and its value (or child) bytes, and the
 * value's length (*tlen). A leaf value longer than the inline limit is
 * stored as its overflow chain's first page, at the address width.
 *
 * The returned pointers point into the page buffer behind v; *vlen is the
 * number of bytes at *val (for a chained value or an interior child, the
 * address width). Every length is checked against the end of the payload,
 * so a damaged page gives CDB_E_CORRUPT and never a read out of bounds.
 * The caller must keep i < v->count. */
static cdb_status view_entry(const cdb_index *ix, const node_view *v, size_t i,
                             const uint8_t **suffix, size_t *slen, const uint8_t **val,
                             size_t *vlen, size_t *tlen)
{
    /* Slot i of the directory gives the entry's offset from the payload start. */
    size_t off = cdb_load_u16(v->pl + NODE_HDR + v->prefix_len + 2u * i, ix->pager->order);
    const uint8_t *p;
    size_t avail, n;
    uint64_t len;

    if (off >= v->cap)
        return CDB_E_CORRUPT;
    p = v->pl + off;
    avail = v->cap - off;
    /* Key suffix: varint length, then the bytes. */
    if (cdb_varint_decode(p, avail, &len, &n) != CDB_OK || len > avail - n)
        return CDB_E_CORRUPT;
    p += n;
    avail -= n;
    *suffix = p;
    *slen = (size_t)len;
    p += len;
    avail -= (size_t)len;
    /* Leaf: varint value length, then either the value itself or (when the
     * length is above the inline limit) the chain's first logical ID.
     * Interior: just the child's logical ID. */
    if (v->level == 0) {
        if (cdb_varint_decode(p, avail, &len, &n) != CDB_OK || len > UINT32_MAX)
            return CDB_E_CORRUPT;
        *val = p + n;
        *tlen = (size_t)len;
        if (len > ix->max_value) {
            if (avail - n < ix->pager->addr_width)
                return CDB_E_CORRUPT;
            *vlen = ix->pager->addr_width;
        } else {
            if (len > avail - n)
                return CDB_E_CORRUPT;
            *vlen = (size_t)len;
        }
    } else {
        if (avail < ix->pager->addr_width)
            return CDB_E_CORRUPT;
        *val = p;
        *vlen = *tlen = ix->pager->addr_width;
    }
    return CDB_OK;
}

/* Reads an on-disk logical ID (child or chain start) at the address width. */
static uint64_t child_of(const cdb_index *ix, const uint8_t *val)
{
    return ix->pager->addr_width == 8 ? cdb_load_u64(val, ix->pager->order)
                                      : cdb_load_u32(val, ix->pager->order);
}

/* Reads node lid into page (page_size bytes) and views it. A missing page
 * or one of the wrong type is reported as CDB_E_CORRUPT: some node pointed
 * at it, so the tree is damaged. */
static cdb_status read_node(cdb_index *ix, uint64_t lid, uint8_t *page, node_view *v)
{
    cdb_page_header h;
    cdb_status s = cdb_pager_read(ix->pager, lid, page, &h);
    if (s != CDB_OK)
        return s == CDB_E_NOT_FOUND ? CDB_E_CORRUPT : s;
    if (h.type != CDB_PAGE_TYPE_INDEX_NODE)
        return CDB_E_CORRUPT;
    return view_node(ix, page + cdb_page_payload_offset(ix->pager->fmt), v);
}

/* Loads node lid into the work entries, with full keys. Interior children,
 * and the chains of overflow values, become 8 big-endian bytes.
 * Replaces whatever was in the work entries and heap before. Uses the read
 * page region. */
static cdb_status expand(cdb_index *ix, uint64_t lid, node *n)
{
    node_view v;
    size_t i;
    cdb_status s = read_node(ix, lid, w_page(ix), &v);
    if (s != CDB_OK)
        return s;
    if (v.count > ix->w.entries_cap)
        return CDB_E_CORRUPT;
    n->level = v.level;
    n->count = 0;
    n->heap_used = 0;
    for (i = 0; i < v.count; i++) {
        const uint8_t *suffix, *val;
        size_t slen, vlen, tlen;
        uint8_t child[CHILD_BYTES];
        int chained;
        if ((s = view_entry(ix, &v, i, &suffix, &slen, &val, &vlen, &tlen)) != CDB_OK)
            return s;
        /* Widen on-disk IDs to the 8-byte big-endian form used in memory. */
        chained = v.level > 0 || tlen > ix->max_value;
        if (chained) {
            cdb_store_u64(child, child_of(ix, val), CDB_ORDER_BIG);
            val = child;
            vlen = CHILD_BYTES;
        }
        /* Full key = the node's shared prefix + this entry's suffix. */
        if ((s = heap_add(ix, n, v.pl + NODE_HDR, v.prefix_len, suffix, slen, val, vlen,
                          &ix->w.entries[n->count]))
            != CDB_OK)
            return s;
        if (v.level == 0)
            ix->w.entries[n->count].tlen = (uint32_t)tlen;
        n->count++;
    }
    return CDB_OK;
}

/* Lexicographic comparison of key1 = (pfx, plen) ++ (sfx, slen) against key2 = (key, klen).
 * Exact drop-in equivalent of cdb_key_compare(concat(pfx, sfx), key), with no copies. */
static int key_compare_split(const uint8_t *pfx, size_t plen, const uint8_t *sfx, size_t slen,
                             const uint8_t *key, size_t klen)
{
    size_t alen = plen + slen;
    size_t blen = klen;
    size_t n = alen < blen ? alen : blen;
#ifdef CDB_PERF_COUNTERS
    if (g_index_scan)
        CDB_PERF_INC(&g_index_pc, index_scan_cmps, 1); /* #113: one scan-path comparison */
#endif
    size_t n_pfx = n < plen ? n : plen;

    if (n_pfx > 0) {
        int c = memcmp(pfx, key, n_pfx);
        if (c != 0)
            return c < 0 ? -1 : 1;
    }
    if (n > plen) {
        size_t n_sfx = n - plen;
        int c = memcmp(sfx, key + plen, n_sfx);
        if (c != 0)
            return c < 0 ? -1 : 1;
    }
    return alen < blen ? -1 : (alen > blen ? 1 : 0);
}

/* Index of the first entry in node_view v whose key is >= key in [0, v->count).
 * If corrupted page prevents reading an entry, returns v->count. */
static size_t lower_bound_inplace(const cdb_index *ix, const node_view *v, const uint8_t *key,
                                  size_t klen)
{
    size_t lo = 0, hi = v->count;
    const uint8_t *pfx = v->pl + NODE_HDR;
    size_t plen = v->prefix_len;

    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        const uint8_t *suffix, *val;
        size_t slen, vlen, tlen;
        int cmp;

        if (view_entry(ix, v, mid, &suffix, &slen, &val, &vlen, &tlen) != CDB_OK)
            return v->count;
        cmp = key_compare_split(pfx, plen, suffix, slen, key, klen);
        if (cmp < 0)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

/* For interior nodes (level > 0): the child whose range holds key (last entry with key <= key).
 * Entry 0 has an empty key, which sorts before every key, so a key smaller than every
 * separator still lands in child 0. */
static size_t child_slot_inplace(const cdb_index *ix, const node_view *v, const uint8_t *key,
                                 size_t klen)
{
    size_t lb = lower_bound_inplace(ix, v, key, klen);
    if (lb < v->count) {
        const uint8_t *suffix, *val;
        size_t slen, vlen, tlen;
        if (view_entry(ix, v, lb, &suffix, &slen, &val, &vlen, &tlen) == CDB_OK) {
            if (key_compare_split(v->pl + NODE_HDR, v->prefix_len, suffix, slen, key, klen) == 0)
                return lb;
        }
    }
    return lb == 0 ? 0 : lb - 1;
}

/* Index of the first entry >= key in [0, count). */
static size_t lower_bound(cdb_index *ix, const node *n, const uint8_t *key, size_t klen)
{
    size_t lo = 0, hi = n->count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        const cdb_index_entry *e = &ix->w.entries[mid];
#ifdef CDB_PERF_COUNTERS
        if (g_index_scan)
            CDB_PERF_INC(&g_index_pc, index_scan_cmps, 1); /* #113: one scan-path leaf comparison */
#endif
        if (cdb_key_compare(ent_key(ix, e), e->klen, key, klen) < 0)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

/* Length of the prefix that all keys in entries [a, b) share, capped at
 * CDB_INDEX_MAX_PREFIX. 0 unless this is a leaf of an index with prefix
 * compression on (spec 14.8.7). Since the keys are sorted, the prefix shared
 * by the first and last key is shared by every key between them. */
static size_t common_prefix(cdb_index *ix, unsigned level, size_t a, size_t b)
{
    /*
     * #17: apply the early-return guard BEFORE forming the first/last entry
     * pointers. &entries[b - 1] with b == 0 underflows (b - 1 is SIZE_MAX),
     * producing an out-of-bounds pointer even though it is never dereferenced
     * (UB, UBSan pointer-overflow). Past the guard b - a >= 2, so both a and
     * b - 1 are valid indices.
     */
    size_t n = 0, max;
    if (level != 0 || !(ix->flags & CDB_INDEX_FLAG_PREFIX) || b - a < 2)
        return 0;
    const cdb_index_entry *first = &ix->w.entries[a];
    const cdb_index_entry *last = &ix->w.entries[b - 1];
    max = first->klen < last->klen ? first->klen : last->klen;
    if (max > CDB_INDEX_MAX_PREFIX)
        max = CDB_INDEX_MAX_PREFIX;
    while (n < max && ent_key(ix, first)[n] == ent_key(ix, last)[n])
        n++;
    return n;
}

/* Internal test hook (#17): see cdb_index.h. */
size_t cdb_index_common_prefix_for_test(cdb_index *ix, unsigned level, size_t a, size_t b)
{
    return common_prefix(ix, level, a, b);
}

/* A leaf value kept in an overflow chain. */
static int in_chain(const cdb_index *ix, const cdb_index_entry *e)
{
    return e->tlen > ix->max_value;
}

/* Bytes entry e takes in a node's entry heap on disk, given the node's
 * shared prefix length (the slot-directory slot is not included). */
static size_t entry_bytes(cdb_index *ix, unsigned level, const cdb_index_entry *e, size_t prefix)
{
    size_t slen = e->klen - prefix;
    size_t size = cdb_varint_size(slen) + slen;
    if (level == 0)
        size += cdb_varint_size(e->tlen) + (in_chain(ix, e) ? ix->pager->addr_width : e->vlen);
    else
        size += ix->pager->addr_width;
    return size;
}

/* Payload bytes a node made of entries [a, b) would need: header, prefix,
 * and per entry a 2-byte slot plus the entry itself. */
static size_t piece_size(cdb_index *ix, unsigned level, size_t a, size_t b)
{
    size_t prefix = common_prefix(ix, level, a, b), size = NODE_HDR + prefix, i;
    for (i = a; i < b; i++)
        size += 2u + entry_bytes(ix, level, &ix->w.entries[i], prefix);
    return size;
}

/* Builds the node image for entries [a, b) and writes it to lid.
 * Layout (spec 14.8.7): the header and prefix at the front, then the slot
 * directory growing upward, and the entries packed downward from the end
 * of the payload, so the free space is in the middle. CDB_E_OVERFLOW if the
 * entries do not fit in one page. Uses the node image region. */
static cdb_status write_piece(cdb_index *ix, uint64_t lid, unsigned level, size_t a, size_t b)
{
    size_t cap = capacity_of(ix->pager);
    size_t prefix = common_prefix(ix, level, a, b);
    uint8_t *pl = w_image(ix);
    size_t top = cap, i; /* top = start of the entries written so far */
    cdb_page_header t;
    cdb_byte_order o = ix->pager->order;

    if (piece_size(ix, level, a, b) > cap)
        return CDB_E_OVERFLOW;
    /* Node header and shared prefix. */
    memset(pl, 0, cap);
    pl[0] = (uint8_t)level;
    pl[1] = ix->flags;
    cdb_store_u16(pl + 2, (uint16_t)(b - a), o);
    cdb_store_u16(pl + 4, (uint16_t)prefix, o);
    if (prefix)
        memcpy(pl + NODE_HDR, ent_key(ix, &ix->w.entries[a]), prefix);
    /* Each entry: place it just below the previous one, encode it, and
     * record its offset in the slot directory. */
    for (i = a; i < b; i++) {
        const cdb_index_entry *e = &ix->w.entries[i];
        size_t size = entry_bytes(ix, level, e, prefix), slen = e->klen - prefix;
        uint8_t *p;
        top -= size;
        p = pl + top;
        p += cdb_varint_encode(slen, p);
        memcpy(p, ent_key(ix, e) + prefix, slen);
        p += slen;
        if (level == 0 && !in_chain(ix, e)) {
            /* Inline leaf value: its length, then its bytes. */
            p += cdb_varint_encode(e->vlen, p);
            if (e->vlen)
                memcpy(p, ent_val(ix, e), e->vlen);
        } else {
            /* A child ID, or a chained leaf value (the full length, then the
             * chain's first ID). Narrow the in-memory 8-byte form back to
             * the file's address width. */
            if (level == 0)
                p += cdb_varint_encode(e->tlen, p);
            uint64_t child = cdb_load_u64(ent_val(ix, e), CDB_ORDER_BIG);
            if (ix->pager->addr_width == 8)
                cdb_store_u64(p, child, o);
            else
                cdb_store_u32(p, (uint32_t)child, o);
        }
        cdb_store_u16(pl + NODE_HDR + prefix + 2u * (i - a), (uint16_t)top, o);
    }
    cdb_store_u16(pl + 6, (uint16_t)top, o);

    /* Write through the pager, which does the copy-on-write. The node is
     * tagged with the owning store's ID. */
    memset(&t, 0, sizeof t);
    t.type = CDB_PAGE_TYPE_INDEX_NODE;
    t.store_id = ix->store_id;
    {
        cdb_status ds = node_stamp_domain(ix, &t); /* CR5: encrypt in an enclave */
        if (ds != CDB_OK)
            return ds;
    }
    return cdb_pager_write(ix->pager, lid, &t, pl, cap);
}

/* -------------------------------------------------------- writes */

/* Result of writing a node that split: the logical IDs of the new nodes to
 * its right, and the key that separates each from the one before. */
typedef struct split_out {
    size_t count; /* new right-hand nodes */
    uint64_t lid[CDB_INDEX_MAX_SPLIT];
    size_t sep_len[CDB_INDEX_MAX_SPLIT]; /* separators live in the seps area */
} split_out;

/* Separator i's bytes in the separators region (max_key bytes per slot). */
static uint8_t *sep_at(cdb_index *ix, size_t i)
{
    return w_seps(ix) + i * ix->max_key;
}

/* Writes the expanded node to lid, splitting it into several nodes if it no
 * longer fits. The new right-hand nodes and their first keys come back in
 * out, for the parent to record. The first piece stays at lid, so the
 * parent's existing pointer remains correct. CDB_E_OVERFLOW if more than
 * CDB_INDEX_MAX_SPLIT pieces would be needed. */
static cdb_status write_node(cdb_index *ix, uint64_t lid, const node *n, split_out *out)
{
    size_t cap = capacity_of(ix->pager), target = cap * 3u / 4u;
    size_t starts[CDB_INDEX_MAX_SPLIT + 1], pieces = 0, i, acc = NODE_HDR;
    cdb_status s;

    out->count = 0;
    /* Common case: it still fits in one page. */
    if (n->count == 0 || piece_size(ix, n->level, 0, n->count) <= cap)
        return write_piece(ix, lid, n->level, 0, n->count);

    /* Greedy cut into pieces of about three quarters of a node. Sizes are
     * counted without a prefix, so every piece is sure to fit. */
    starts[pieces++] = 0;
    for (i = 0; i < n->count; i++) {
        size_t e = 2u + entry_bytes(ix, n->level, &ix->w.entries[i], 0);
        if (acc + e > target && i > starts[pieces - 1]) {
            if (pieces == CDB_INDEX_MAX_SPLIT)
                return CDB_E_OVERFLOW;
            starts[pieces++] = i;
            acc = NODE_HDR;
        }
        acc += e;
    }
    starts[pieces] = n->count;

    /* Separators: the first key of every piece after the first. In an
     * interior node, that entry then covers everything from its key up. */
    for (i = 1; i < pieces; i++) {
        cdb_index_entry *first = &ix->w.entries[starts[i]];
        memcpy(sep_at(ix, i - 1), ent_key(ix, first), first->klen);
        out->sep_len[i - 1] = first->klen;
        if (n->level > 0)
            clear_key(first); /* the lowest child of a node has no lower bound */
    }
    /* Piece 0 overwrites the original node; the others get new IDs. */
    if ((s = write_piece(ix, lid, n->level, starts[0], starts[1])) != CDB_OK)
        return s;
    for (i = 1; i < pieces; i++) {
        if ((s = cdb_pager_alloc(ix->pager, &out->lid[i - 1])) != CDB_OK)
            return s;
        if ((s = write_piece(ix, out->lid[i - 1], n->level, starts[i], starts[i + 1])) != CDB_OK)
            return s;
    }
    out->count = pieces - 1;
    return CDB_OK;
}

/* The root keeps its logical ID: when it splits, its pieces move to new
 * nodes and the root becomes their parent, one level up.
 *
 * Called after write_node has already written the root's first piece at
 * the root's ID; level is that piece's level. That page is copied as is to
 * a new ID, and the root is rewritten as an interior node whose children
 * are the copy plus the pieces in out. This adds one level to the tree. */
static cdb_status split_root(cdb_index *ix, unsigned level, const split_out *out)
{
    uint64_t first;
    uint8_t child[CHILD_BYTES];
    node n;
    node_view v;
    size_t i;
    cdb_status s;

    /* The root's own (first) piece moves to a new node. */
    if ((s = cdb_pager_alloc(ix->pager, &first)) != CDB_OK)
        return s;
    if ((s = read_node(ix, ix->root, w_page(ix), &v)) != CDB_OK)
        return s;
    {
        cdb_page_header t;
        memset(&t, 0, sizeof t);
        t.type = CDB_PAGE_TYPE_INDEX_NODE;
        t.store_id = ix->store_id;
        if ((s = node_stamp_domain(ix, &t)) != CDB_OK) /* CR5: encrypt in an enclave */
            return s;
        memcpy(w_image(ix), v.pl, v.cap);
        if ((s = cdb_pager_write(ix->pager, first, &t, w_image(ix), v.cap)) != CDB_OK)
            return s;
    }
    /* Build the new root in the work memory: an empty-key entry for the
     * moved first piece, then one entry per separator. */
    n.level = level + 1;
    n.count = 0;
    n.heap_used = 0;
    cdb_store_u64(child, first, CDB_ORDER_BIG);
    if ((s = heap_add(ix, &n, NULL, 0, NULL, 0, child, CHILD_BYTES, &ix->w.entries[n.count++]))
        != CDB_OK)
        return s;
    for (i = 0; i < out->count; i++) {
        cdb_store_u64(child, out->lid[i], CDB_ORDER_BIG);
        if ((s = heap_add(ix, &n, sep_at(ix, i), out->sep_len[i], NULL, 0, child, CHILD_BYTES,
                          &ix->w.entries[n.count++]))
            != CDB_OK)
            return s;
    }
    return write_piece(ix, ix->root, n.level, 0, n.count);
}

/* The route from the root down to a leaf: lid[0] is the root, lid[depth-1]
 * the leaf, and slot[i] the entry followed out of interior node lid[i].
 * Needed because nodes have no parent pointers. */
typedef struct path {
    unsigned depth;
    uint64_t lid[CDB_INDEX_MAX_DEPTH];
    size_t slot[CDB_INDEX_MAX_DEPTH]; /* child taken at each interior level */
} path;

/* Descends to the leaf for key; on return the leaf is expanded in work.
 * Interior nodes are binary-searched in place without expansion; only the
 * leaf is left expanded in work memory. The path records how to get back up.
 * An empty interior node or a tree deeper than CDB_INDEX_MAX_DEPTH (a cycle,
 * for instance) is CDB_E_CORRUPT. */
static cdb_status descend(cdb_index *ix, const uint8_t *key, size_t klen, path *pt, node *leaf)
{
    uint64_t lid = ix->root;
    cdb_status s;

    pt->depth = 0;
    for (;;) {
        node_view v;
        const uint8_t *suffix, *val;
        size_t slen, vlen, tlen;

        if (pt->depth >= CDB_INDEX_MAX_DEPTH)
            return CDB_E_CORRUPT;
        if ((s = read_node(ix, lid, w_page(ix), &v)) != CDB_OK)
            return s;
        pt->lid[pt->depth] = lid;
#ifdef CDB_PERF_COUNTERS
        if (g_index_scan)
            CDB_PERF_INC(&g_index_pc, index_scan_nodes, 1); /* #113: one node visited in descend */
#endif
        if (v.level == 0) {
            pt->depth++;
            return expand(ix, lid, leaf);
        }
        if (v.count == 0)
            return CDB_E_CORRUPT;
        pt->slot[pt->depth] = child_slot_inplace(ix, &v, key, klen);
        if ((s = view_entry(ix, &v, pt->slot[pt->depth], &suffix, &slen, &val, &vlen, &tlen))
            != CDB_OK)
            return s;
        lid = child_of(ix, val);
        pt->depth++;
    }
}

/* Records a child's split in its ancestors, splitting them in turn.
 * at is the path index of the node that split. Each round inserts the new
 * children into the parent right after the slot the descent took, then
 * rewrites the parent, which may split and pass new pieces further up. */
static cdb_status propagate(cdb_index *ix, const path *pt, unsigned at, split_out *out)
{
    while (out->count > 0) {
        node n;
        size_t i, pos;
        uint8_t child[CHILD_BYTES];
        cdb_status s;
        split_out up;

        if (at == 0) /* the root split */
            return split_root(ix, (unsigned)(pt->depth - 1u), out);
        at--;
        if ((s = expand(ix, pt->lid[at], &n)) != CDB_OK)
            return s;
        pos = pt->slot[at] + 1;
        if (n.count + out->count > ix->w.entries_cap)
            return CDB_E_BUFFER_TOO_SMALL;
        memmove(&ix->w.entries[pos + out->count], &ix->w.entries[pos],
                (n.count - pos) * sizeof(cdb_index_entry));
        for (i = 0; i < out->count; i++) {
            cdb_store_u64(child, out->lid[i], CDB_ORDER_BIG);
            if ((s = heap_add(ix, &n, sep_at(ix, i), out->sep_len[i], NULL, 0, child, CHILD_BYTES,
                              &ix->w.entries[pos + i]))
                != CDB_OK)
                return s;
        }
        n.count += out->count;
        if ((s = write_node(ix, pt->lid[at], &n, &up)) != CDB_OK)
            return s;
        if (at == 0 && up.count > 0)
            return split_root(ix, n.level, &up);
        *out = up;
    }
    return CDB_OK;
}

/* Insert or replace. Steps: find the leaf, store a long value in an
 * overflow chain first, insert or overwrite the entry in the expanded leaf,
 * release a replaced value's chain, then write the leaf back, splitting it
 * and its ancestors as needed. */
cdb_status cdb_index_put(cdb_index *ix, const uint8_t *key, size_t klen, const void *val,
                         size_t vlen)
{
    path pt;
    node leaf;
    split_out out;
    size_t pos;
    uint64_t old_chain = 0, old_len = 0;
    const uint8_t *stored = (const uint8_t *)val;
    size_t slen = vlen;
    uint8_t chain[CHILD_BYTES];
    cdb_status s;

    if (klen > ix->max_key || vlen > UINT32_MAX || (key == NULL && klen) || (val == NULL && vlen))
        return CDB_E_INVALID_ARG;
    if ((s = descend(ix, key, klen, &pt, &leaf)) != CDB_OK)
        return s;
    pos = lower_bound(ix, &leaf, key, klen);
    if (vlen > ix->max_value) {
        /* The value goes to a chain of its own; the leaf keeps the first page. */
        uint64_t first;
        /* CR5f (spec 12.8): seal an enclave index's overflowed values at rest.
         * A public index has db == NULL and domain 0, so this is the unchanged
         * pager-only write; an enclave index (bound via cdb_index_set_domain)
         * carries both and stamps every spilled page. okey stays NULL -- the
         * index never tail-nibblets -- so no behaviour change for public. */
        if ((s = cdb_overflow_write_db((cdb_db *)ix->db, ix->pager, ix->store_id, val, vlen,
                                       w_image(ix), NULL, 0, ix->domain_id, &first))
            != CDB_OK)
            return s;
        cdb_store_u64(chain, first, CDB_ORDER_BIG);
        stored = chain;
        slen = CHILD_BYTES;
    }
    /* Key already present: overwrite the descriptor in place (the old key
     * and value bytes stay unused in the heap). Remember the old chain, if
     * any, so it can be released. */
    if (pos < leaf.count
        && cdb_key_compare(ent_key(ix, &ix->w.entries[pos]), ix->w.entries[pos].klen, key, klen)
               == 0) {
        if (in_chain(ix, &ix->w.entries[pos])) {
            old_chain = cdb_load_u64(ent_val(ix, &ix->w.entries[pos]), CDB_ORDER_BIG);
            old_len = ix->w.entries[pos].tlen;
        }
        if ((s = heap_add(ix, &leaf, key, klen, NULL, 0, stored, slen, &ix->w.entries[pos]))
            != CDB_OK)
            return s;
    } else {
        /* New key: open a gap at pos to keep the entries sorted. */
        if (leaf.count >= ix->w.entries_cap)
            return CDB_E_BUFFER_TOO_SMALL;
        memmove(&ix->w.entries[pos + 1], &ix->w.entries[pos],
                (leaf.count - pos) * sizeof(cdb_index_entry));
        if ((s = heap_add(ix, &leaf, key, klen, NULL, 0, stored, slen, &ix->w.entries[pos]))
            != CDB_OK)
            return s;
        leaf.count++;
    }
    /* tlen is always the real value length; it is what marks a chained value. */
    ix->w.entries[pos].tlen = (uint32_t)vlen;
    /* The replaced value's chain is released (its pages stay until commit). */
    if (old_chain
        && (s = cdb_overflow_free(ix->pager, old_chain, ix->store_id, (size_t)old_len, w_page(ix)))
               != CDB_OK)
        return s;
    if ((s = write_node(ix, pt.lid[pt.depth - 1], &leaf, &out)) != CDB_OK)
        return s;
    /* The leaf split: if it is also the root, grow the tree; otherwise tell
     * the parents. */
    if (out.count == 0)
        return CDB_OK;
    if (pt.depth == 1)
        return split_root(ix, 0, &out);
    return propagate(ix, &pt, (unsigned)(pt.depth - 1u), &out);
}

/* Exact-match lookup. Note that *found is set to 1 even when the value then
 * turns out too long for vcap (CDB_E_BUFFER_TOO_SMALL); *vlen tells the
 * caller how much room is needed.
 * Runs completely in place without expanding any node into the work heap. */
cdb_status cdb_index_get(cdb_index *ix, const uint8_t *key, size_t klen, void *val, size_t vcap,
                         size_t *vlen, int *found)
{
    uint64_t lid = ix->root;
    unsigned depth = 0;
    node_view v;
    size_t pos;
    cdb_status s;

    *found = 0;
    for (;;) {
        const uint8_t *suffix, *vptr;
        size_t slen, vl, tl;

        if (depth >= CDB_INDEX_MAX_DEPTH)
            return CDB_E_CORRUPT;
        if ((s = read_node(ix, lid, w_page(ix), &v)) != CDB_OK)
            return s;
        if (v.level == 0)
            break;
        if (v.count == 0)
            return CDB_E_CORRUPT;
        size_t slot = child_slot_inplace(ix, &v, key, klen);
        if ((s = view_entry(ix, &v, slot, &suffix, &slen, &vptr, &vl, &tl)) != CDB_OK)
            return s;
        lid = child_of(ix, vptr);
        depth++;
    }

    pos = lower_bound_inplace(ix, &v, key, klen);
    if (pos < v.count) {
        const uint8_t *suffix, *vptr;
        size_t slen, vl, tl;
        if ((s = view_entry(ix, &v, pos, &suffix, &slen, &vptr, &vl, &tl)) != CDB_OK)
            return s;
        if (key_compare_split(v.pl + NODE_HDR, v.prefix_len, suffix, slen, key, klen) == 0) {
            *found = 1;
            *vlen = tl;
            if (tl > vcap)
                return CDB_E_BUFFER_TOO_SMALL;
            if (tl > ix->max_value)
                return cdb_overflow_read(ix->pager, child_of(ix, vptr), ix->store_id, val, tl,
                                         w_page(ix));
            if (vl)
                memcpy(val, vptr, vl);
        }
    }
    return CDB_OK;
}

/* While the root is an interior node with one child, pull that child up
 * into the root, so the tree never keeps a chain of single children. */
static cdb_status collapse_root(cdb_index *ix)
{
    for (;;) {
        node n;
        uint64_t only;
        cdb_status s;
        if ((s = expand(ix, ix->root, &n)) != CDB_OK)
            return s;
        if (n.level == 0 || n.count != 1)
            return CDB_OK;
        only = cdb_load_u64(ent_val(ix, &ix->w.entries[0]), CDB_ORDER_BIG);
        /* Copy the only child's contents into the root's page (the root's ID
         * never changes), then release the child. */
        if ((s = expand(ix, only, &n)) != CDB_OK)
            return s;
        if ((s = write_piece(ix, ix->root, n.level, 0, n.count)) != CDB_OK)
            return s;
        if ((s = cdb_pager_free(ix->pager, only)) != CDB_OK)
            return s;
    }
}

/* Removes key. Underfull nodes are not merged (spec 14.8.7); only nodes
 * that become empty are removed, which may cascade up the path. A missing
 * key is not an error: *found is 0 and nothing changes. */
cdb_status cdb_index_delete(cdb_index *ix, const uint8_t *key, size_t klen, int *found)
{
    path pt;
    node n;
    size_t pos;
    unsigned at;
    cdb_status s;

    *found = 0;
    if ((s = descend(ix, key, klen, &pt, &n)) != CDB_OK)
        return s;
    pos = lower_bound(ix, &n, key, klen);
    if (pos >= n.count
        || cdb_key_compare(ent_key(ix, &ix->w.entries[pos]), ix->w.entries[pos].klen, key, klen)
               != 0)
        return CDB_OK;
    *found = 1;
    /* A chained value's pages are released along with the entry. */
    if (in_chain(ix, &ix->w.entries[pos])
        && (s = cdb_overflow_free(ix->pager,
                                  cdb_load_u64(ent_val(ix, &ix->w.entries[pos]), CDB_ORDER_BIG),
                                  ix->store_id, ix->w.entries[pos].tlen, w_page(ix)))
               != CDB_OK)
        return s;

    /* Remove entry pos from the node at path index `at`, starting at the
     * leaf. If that leaves a non-root node empty, free it and repeat one
     * level up, removing the parent's entry for it. */
    at = (unsigned)(pt.depth - 1u);
    for (;;) {
        split_out none; /* removing never splits, so this stays empty */
        memmove(&ix->w.entries[pos], &ix->w.entries[pos + 1],
                (n.count - pos - 1) * sizeof(cdb_index_entry));
        n.count--;
        if (n.level > 0 && pos == 0 && n.count > 0)
            clear_key(&ix->w.entries[0]); /* the new lowest child has no lower bound */
        if (n.count > 0 || at == 0) {
            if (n.count == 0)
                n.level = 0; /* the whole index is empty again */
            if ((s = write_node(ix, pt.lid[at], &n, &none)) != CDB_OK)
                return s;
            break;
        }
        /* An empty non-root node goes away, along with its parent's entry. */
        if ((s = cdb_pager_free(ix->pager, pt.lid[at])) != CDB_OK)
            return s;
        at--;
        if ((s = expand(ix, pt.lid[at], &n)) != CDB_OK)
            return s;
        pos = pt.slot[at];
    }
    /* Removing children may have left the root with a single child. */
    return collapse_root(ix);
}

/* -------------------------------------------------------- open/create */

/* Checks the caller's work memory against the page size and fixes the size
 * limits. CDB_E_INVALID_ARG when work memory is missing or too small, or
 * when pages are too small to hold an index node (under 64 payload bytes). */
static cdb_status setup(cdb_index *ix, cdb_pager *p, const cdb_index_work *w)
{
    size_t cap = capacity_of(p);
    if (w == NULL || w->bytes == NULL || w->entries == NULL || cap < 64u
        || w->bytes_size < cdb_index_work_size(p->page_size) || w->entries_cap < max_entries(cap))
        return CDB_E_INVALID_ARG;
    ix->pager = p;
    ix->w = *w;
    ix->max_key = max_item(cap);
    ix->max_value = max_item(cap);
    return CDB_OK;
}

size_t cdb_index_max_value(const cdb_pager *p)
{
    return max_item(capacity_of(p));
}

cdb_status cdb_index_create(cdb_index *ix, cdb_pager *p, uint64_t store_id, unsigned flags,
                            const cdb_index_work *w)
{
    cdb_status s;
    memset(ix, 0, sizeof *ix);
    if ((s = setup(ix, p, w)) != CDB_OK)
        return s;
    ix->flags = (uint8_t)flags;
    ix->store_id = store_id;
    /* An empty index is a single empty leaf, which is also the root. */
    if ((s = cdb_pager_alloc(p, &ix->root)) != CDB_OK)
        return s;
    return write_piece(ix, ix->root, 0, 0, 0);
}

/* The flags and store ID are read back from the root page, so the caller
 * only needs to remember the root's logical ID. */
cdb_status cdb_index_open(cdb_index *ix, cdb_pager *p, uint64_t root, const cdb_index_work *w)
{
    node_view v;
    cdb_page_header h;
    cdb_status s;
    memset(ix, 0, sizeof *ix);
    if ((s = setup(ix, p, w)) != CDB_OK)
        return s;
    ix->root = root;
    if ((s = cdb_pager_read(p, root, w_page(ix), &h)) != CDB_OK)
        return s;
    if (h.type != CDB_PAGE_TYPE_INDEX_NODE)
        return CDB_E_CORRUPT;
    if ((s = view_node(ix, w_page(ix) + cdb_page_payload_offset(p->fmt), &v)) != CDB_OK)
        return s;
    ix->flags = (uint8_t)v.flags;
    ix->store_id = h.store_id;
    return CDB_OK;
}

/* -------------------------------------------------------- cursors */

/* Descends from the node at the cursor's current depth to a leaf, taking
 * the leftmost child each time. (At the starting node it follows the child
 * at the slot already set there; below that, always slot 0.) Cursors read
 * nodes straight from pages into c->page and never use the work memory. */
static cdb_status leftmost(cdb_index_cursor *c)
{
    for (;;) {
        node_view v;
        const uint8_t *suffix, *val;
        size_t slen, vlen, tlen;
        cdb_status s = read_node(c->ix, c->lid[c->depth - 1], c->page, &v);
        if (s != CDB_OK)
            return s;
        if (v.level == 0)
            return CDB_OK;
        if (v.count == 0 || c->depth >= CDB_INDEX_MAX_DEPTH)
            return CDB_E_CORRUPT;
        if ((s = view_entry(c->ix, &v, c->slot[c->depth - 1], &suffix, &slen, &val, &vlen, &tlen))
            != CDB_OK)
            return s;
        c->lid[c->depth] = child_of(c->ix, val);
        c->slot[c->depth] = 0;
        c->depth++;
    }
}

cdb_status cdb_index_seek(cdb_index_cursor *c, cdb_index *ix, uint8_t *page, const uint8_t *key,
                          size_t klen)
{
    path pt;
    node leaf;
    unsigned i;
    cdb_status s;

    memset(c, 0, sizeof *c);
    c->ix = ix;
    c->page = page;
#ifdef CDB_PERF_COUNTERS
    g_index_scan = 1; /* #113: count descend()+comparator work as scan work (ADR-A) */
#endif
    if ((s = descend(ix, key, klen, &pt, &leaf)) != CDB_OK) {
#ifdef CDB_PERF_COUNTERS
        g_index_scan = 0;
#endif
        return s;
    }
    c->depth = pt.depth;
    for (i = 0; i < pt.depth; i++) {
        c->lid[i] = pt.lid[i];
        c->slot[i] = (uint32_t)pt.slot[i];
    }
    /* In the leaf, start at the first key >= key. This may be one past the
     * last entry, in which case the first next() moves on to the next leaf. */
    c->slot[pt.depth - 1] = (uint32_t)lower_bound(ix, &leaf, key, klen);
#ifdef CDB_PERF_COUNTERS
    if (getenv("CDB_PERF_CHAOS") != NULL)
        CDB_PERF_INC(&g_index_pc, index_scan_cmps, 1); /* chaos: inflate scan work -> gate RED */
    g_index_scan = 0;
#endif
    return CDB_OK;
}

/* Each call re-reads the current leaf from the pager (the cursor holds only
 * IDs and slot numbers, not page contents). If the key or value does not
 * fit the caller's buffer, CDB_E_BUFFER_TOO_SMALL is returned with *klen and
 * *vlen set, and the cursor does not advance, so the call can be retried
 * with bigger buffers. */
cdb_status cdb_index_next(cdb_index_cursor *c, uint8_t *key, size_t kcap, size_t *klen, void *val,
                          size_t vcap, size_t *vlen, int *done)
{
    for (;;) {
        node_view v;
        const uint8_t *suffix, *value;
        size_t slen, vl, tl;
        cdb_status s;

        *done = 0;
        if (c->done || c->depth == 0) {
            *done = 1;
            return CDB_OK;
        }
        if ((s = read_node(c->ix, c->lid[c->depth - 1], c->page, &v)) != CDB_OK)
            return s;
        /* An entry left in this leaf: copy out prefix + suffix and the value. */
        if (c->slot[c->depth - 1] < v.count) {
            if ((s = view_entry(c->ix, &v, c->slot[c->depth - 1], &suffix, &slen, &value, &vl, &tl))
                != CDB_OK)
                return s;
            *klen = v.prefix_len + slen;
            *vlen = tl;
            if (*klen > kcap || tl > vcap)
                return CDB_E_BUFFER_TOO_SMALL;
            memcpy(key, v.pl + NODE_HDR, v.prefix_len);
            memcpy(key + v.prefix_len, suffix, slen);
            if (tl > c->ix->max_value) {
                /* The chain is read through the cursor's page, which the
                 * next call reads again. */
                if ((s = cdb_overflow_read(c->ix->pager, child_of(c->ix, value), c->ix->store_id,
                                           val, tl, c->page))
                    != CDB_OK)
                    return s;
            } else if (vl) {
                memcpy(val, value, vl);
            }
            c->slot[c->depth - 1]++;
            return CDB_OK;
        }
        /* This leaf is done: climb to the first ancestor with another child. */
        for (;;) {
            c->depth--;
            if (c->depth == 0) {
                c->done = 1;
                break;
            }
            if ((s = read_node(c->ix, c->lid[c->depth - 1], c->page, &v)) != CDB_OK)
                return s;
            if (++c->slot[c->depth - 1] < v.count) {
#ifdef CDB_PERF_COUNTERS
                CDB_PERF_INC(&g_index_pc, index_scan_nodes, 1); /* #113: leaf-cross node step */
#endif
                if ((s = leftmost(c)) != CDB_OK)
                    return s;
                break;
            }
        }
    }
}

static cdb_status drop_subtree(cdb_index *ix, uint64_t lid, unsigned depth)
{
    node_view v;
    size_t i, count;
    cdb_status s;

    if (lid == 0)
        return CDB_OK;
    if (depth >= CDB_INDEX_MAX_DEPTH)
        return CDB_E_CORRUPT;

    if ((s = read_node(ix, lid, w_page(ix), &v)) != CDB_OK)
        return s;

    if (v.level == 0) {
        for (i = 0; i < v.count; i++) {
            const uint8_t *suffix, *val;
            size_t slen, vlen, tlen;
            if ((s = view_entry(ix, &v, i, &suffix, &slen, &val, &vlen, &tlen)) != CDB_OK)
                return s;
            if (tlen > ix->max_value) {
                uint64_t chain = child_of(ix, val);
                if ((s = cdb_overflow_free(ix->pager, chain, ix->store_id, tlen, w_image(ix)))
                    != CDB_OK)
                    return s;
            }
        }
        return cdb_pager_free(ix->pager, lid);
    }

    /* Interior node */
    count = v.count;
    for (i = 0; i < count; i++) {
        const uint8_t *suffix, *val;
        size_t slen, vlen, tlen;
        uint64_t child_lid;
        if ((s = read_node(ix, lid, w_page(ix), &v)) != CDB_OK)
            return s;
        if (i >= v.count)
            return CDB_E_CORRUPT;
        if ((s = view_entry(ix, &v, i, &suffix, &slen, &val, &vlen, &tlen)) != CDB_OK)
            return s;
        child_lid = child_of(ix, val);
        if ((s = drop_subtree(ix, child_lid, depth + 1)) != CDB_OK)
            return s;
    }

    return cdb_pager_free(ix->pager, lid);
}

cdb_status cdb_index_drop(cdb_index *ix)
{
    cdb_status s;
    if (ix == NULL || ix->pager == NULL)
        return CDB_E_INVALID_ARG;
    if (ix->root == 0)
        return CDB_OK;
    s = drop_subtree(ix, ix->root, 0);
    if (s == CDB_OK)
        ix->root = 0;
    return s;
}
