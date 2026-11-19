/*
 * The layout cache: within one layout run, a box laid out again with the constraints of one of its earlier layouts in the
 * run gives back that layout's fragment, as that layout left it, instead of being laid out again.
 *
 * Why. Flex and grid containers lay their items out several times (a measure of the content height, the hypothetical
 * cross size, the final size; the track sizing of a grid), and a container that is itself an item is laid out several times
 * by its own parent, so the work at depth d grows like k^d. A page shell of nested flex and grid containers (an editor:
 * panels, toolbars, lists) laid out its 800 fragments with 60,000 fragment allocations per layout. Most of these layouts
 * repeat one that was done before in the same run: the inner boxes see the same few constraints each time.
 *
 * What the layout of a box b reads (its key). It is a function of b's box subtree, which a run does not change, and of:
 *   - the constraint space cs: the available width, the percentage bases, the fit mode, the margin overrides, and the
 *     exclusion space of the formatting context it lies in (the float rectangles and b's position in that context);
 *   - the forced sizes, when b is the forced box (c->force_box == b: the sizes of a flex or grid item); no layout reads them
 *     for another box;
 *   - the scrollbar gutters the scroll containers of its subtree start from (EMBI_BF2_VGUT, HGUT: block.c starts a box with
 *     the gutters its last layout needed, and a box that fits without a scrollbar but not with one keeps the one it started
 *     with). These are not in the key: a hit requires the current gutters of the subtree to be the ones the cached layout
 *     started from.
 * Everything else a layout reads is fixed for the run (the styles, the viewport, the fonts, the image sizes) or reset by
 * embi_lay_box (the percentage basis of intrinsic sizing). Boxes whose layout reads more are not cached: the boxes of a
 * table (a table also moves the content of its cells after their layout), the boxes laid out under a container query
 * container, for a subgrid or in a collapsed-border cell, under a line clamp (the clamp's count of lines left is read and
 * written by the layout of each line, linecl.c), the boxes of the one-column flow of a multi-column container (multicol.c
 * cuts that flow into columns after their layouts, moving and relinking their fragments: c->mcflow), and the boxes on the
 * chain of the partial relayout (incr.c records them, and the boxes below them). The cache is off while the final pass changes the fragments of the flow in place (position.c
 * applies the relative offsets) and in partial relayouts; the layouts of the out-of-flow boxes that pass places use it.
 *
 * What the layout of b writes, and what a hit restores:
 *   - b's fragment tree. A fragment made by a layout is changed afterwards only by the parent's layout, which places and links
 *     it (position, parent, next sibling, margins, flags): the fragments a layout makes for its own content (lines, text runs,
 *     the boxes of children that are not cached) are never touched again in the run, while the fragment of a cached child
 *     can be given back to another layout of the parent and placed there. So an entry keeps b's fragment record as b's layout
 *     left it, and, for each fragment in its tree that another entry made (a reference, found in lcf), that entry, its
 *     serial and the fragment's record as b's layout placed it. An entry that holds a serial can always write its tree back:
 *     when an entry ends (its slot is written again, its box changes, it is removed), the entries that reference it end too
 *     (ent_stop). A hit writes back only what may have changed: a reference is clean while the record of its fragment and
 *     every record below it are as the referencing layout left them, and becomes dirty when one of them is written (by a
 *     hit or a write-back that places that fragment for another layout, wrote_top, or outside the run, embi_lay_lc_wrote).
 *     The write-back follows the dirty references only, depth first, and writes a record only when it differs (tree_put).
 *     So a hit costs the references that changed since the entry was last written back, not the size of its tree, and the
 *     tree is then exactly as b's layout left it (EMBER_VERIFY_INCREMENTAL checks that after each hit, tree_holds).
 *   - the fragment pointers of the boxes of b's subtree (each box points to its first fragment, a measure fragment
 *     included), kept for every box of the subtree and written back with whether the layout left the box cut into columns
 *     (EMBI_TF_SPLIT, which client rects and embi_lay_restack read), and the gutter flags of its overflow: auto scroll
 *     containers (the only boxes whose layout sets them, gutter_box).
 *   - the out-of-flow records it made (position.c), made again in order, so the last record of each box is the same (an
 *     entry of an earlier run reads them from the records that run kept, lcseg: each run keeps its distinct records once and
 *     the order as indices, since a box given back several times in a run makes the same records each time).
 *   - the percentage-basis counter of intrinsic sizing (ih_need): its increase is added again.
 *   - floats added to the exclusion space: a layout that adds any is not cached.
 * Fragments are not recycled while the cache is on (block.c): a fragment the cache can give back stays where it is until
 * no entry holds it (see the reclaim below). The code that lays boxes out never uses a box's earlier fragment once it has laid
 * the box out again (without the cache that fragment may already be on the free list), so writing back records of fragments
 * that are also in such an earlier tree changes nothing that is still in use.
 *
 * Each box has up to LC_SLOTS entries (the measure, the hypothetical and the final layout of an item, at each of the
 * constraints the last runs gave it); the least recently used one is written over.
 *
 * Across runs. While the box tree is kept (a surgery, a size change in place: incr.c) the entries outlive the run
 * (ld->lc_keep) and a later run reuses them; the entries of the boxes whose style or children changed, and of the boxes
 * above them, are removed by the update (embi_lay_lc_dirty). What a later run finds must be what the layout left, but the
 * final pass of each run changes fragments in place: it moves the relatively positioned ones, appends the out-of-flow boxes
 * to their containing blocks and grows the overflow of the fragments above them. That pass logs the record of each fragment
 * before it first changes it (embi_lay_lc_touch, ld->ulog), and the next run of the kept tree puts the records back before
 * it reads an entry (undo_final_pass). The out-of-flow records of a run are kept (lcseg, the newest within LC_SEG_BYTES_MAX),
 * so an entry that made some gives them again in a later run; one whose records are gone is not reused. An entry of an
 * earlier run that gives its records again copies them into the current run's and becomes the current run's, so an entry
 * in use keeps its records while the older runs' go. The sticky data the
 * pass leaves on a fragment is not logged: an entry with a sticky box below its top serves its own run only.
 *
 * Reclaim. The arrays of the entries only grow during a run. When a kept run starts with them holding twice what was live
 * after the last compaction (lc_compact), the entries that no run of the last LC_AGE_RUNS used, and that no entry that was
 * used references, are removed, the live entries, box states and references are moved down (the entries' chains by box and
 * the maps are made again), the records of the runs no entry indexes go, and the fragments that only the removed entries
 * held (their trees, less the fragments of entries that still hold a serial and of the boxes' current trees) go back on the
 * arena's free lists (lc_reclaim). So a long run of drags keeps a bounded amount, with no drop of the whole cache: about the
 * live entries of the last runs (LC_SLOTS per box at most) and the records they index.
 *
 * EMBER_VERIFY_INCREMENTAL=1 lays every document out a second time without the cache and compares the fragment trees, for
 * full layouts too (layout.c). EMBER_NO_LAYOUT_CACHE=1 turns the cache off (for bisecting a difference).
 */
#include "layout_int.h"

#include <SDL3/SDL_stdinc.h>
#include <string.h>

/* The force bits of a key. */
enum {
    LC_FORCED = 1u,
    LC_WSET = 2u,
    LC_HSET = 4u,
    LC_HNONE = 8u,
    LC_HSOFT = 16u,
    LC_NOMINMAXW = 32u,
    LC_HRAW = 64u,
};

#define LC_SLOTS 32u
#define LC_RECTS_MAX 64u
#define LC_GUT (EMBI_BF2_VGUT | EMBI_BF2_HGUT)
/* The box states and references one run may keep (about 16 and 200 bytes each); past these the run stops caching. */
#define LC_STATES_MAX (1u << 20)
#define LC_REFS_MAX (1u << 16)
/* The deepest chain of references an entry may have (the write-back recurses along it). */
#define LC_DEPTH_MAX 512u
/* An entry not used in the last LC_AGE_RUNS runs, and referenced by no entry that was, is removed when the arrays of the
 * entries are compacted (lc_compact): when they hold twice what was live after the last compaction, and LC_COMPACT_MIN box
 * states more. */
#define LC_AGE_RUNS 8u
static_assert(sizeof ((embi_lay_doc *)nullptr)->lc_age / sizeof(uint32_t) == LC_AGE_RUNS, "lc_age holds LC_AGE_RUNS runs");
#define LC_COMPACT_MIN (1u << 13)
/* The out-of-flow records of the last runs that are kept (lcseg): the newest run's always, older ones while they all
 * fit in this. An entry of a run whose records are gone is not reused when it made records. */
#define LC_SEG_BYTES_MAX ((size_t)4u << 20)

typedef struct embi_lc_bs {
    embi_box *box;   /* a box of the subtree (not a text run) */
    uintptr_t frag;  /* its fragment pointer after the layout, with EMBI_TF_SPLIT in bit 0 (bs_frag) */
} embi_lc_bs;

/* The fragment pointer a box state gives back. Bit 0 holds whether the layout left the box cut into columns
 * (EMBI_TF_SPLIT, multicol.c), which a hit gives back with it. */
static embi_frag *bs_frag(const embi_lc_bs *s)
{
    return (embi_frag *)(s->frag & ~(uintptr_t)1u);
}

static_assert(alignof(embi_frag) >= 2, "a fragment pointer has a free bit 0");

/* A scroll container of the subtree with overflow: auto on an axis: its gutter flags before and after the layout. No
 * layout reads or writes the gutter flags of the other boxes (block.c block_gutters), so they need none. */
typedef struct embi_lc_gs {
    embi_box *box;
    uint16_t g0, g1;
} embi_lc_gs;

typedef struct embi_lc_ref {
    embi_frag *frag; /* a fragment another entry made, in this entry's tree */
    uint32_t ent;    /* that entry: index + 1 in lcv */
    uint32_t owner;  /* the entry whose tree it is: index + 1 in lcv ... */
    uint32_t oserial; /* ... and its serial */
    uint32_t rnext;  /* the next reference to the same entry (ent): index + 1 in lcref, 0 for none */
    uint32_t cnext, cprev; /* the clean references to the same entry, while this one is clean (index + 1, 0 for none) */
    uint32_t dnext;  /* the next dirty reference of the owner, while this one is dirty (index + 1, 0 for none) */
    embi_frag snap;  /* the fragment's record as this entry's layout placed it */
    embi_fext xsnap;
    bool xhas;
    bool dirty;      /* the fragment's record or its tree may differ from what this entry's tree holds (refs_put) */
} embi_lc_ref;

/* The record of a fragment before the final pass changed it (ld->ulog): the fragment's tier, or its extension record. */
typedef struct embi_lc_undo {
    embi_frag *f;
    bool ext;
    union {
        embi_frag rec;
        embi_fext xrec;
    };
} embi_lc_undo;

typedef struct embi_lc_ent {
    const embi_box *box;
    uint32_t serial; /* 0: the slot holds nothing */
    uint32_t next;   /* the box's next entry: index + 1 in lcv, 0 for none */
    uint32_t used;   /* hits and stores stamp it (the slot written over is the least recently used) */
    /* the key */
    embi_cs cs;      /* excl is cleared: has_excl, the rectangles (lcr) and bfc_x, bfc_y stand for it */
    bool has_excl;
    uint32_t nrects, roff;
    uint8_t force;
    float fw, fh;
    uint32_t kh;     /* a digest of the key (key_make) */
    /* the result */
    embi_lres r;
    embi_frag snap;  /* the fragment record as the layout left it */
    embi_fext xsnap;
    bool xhas;
    uint32_t pos0, pos1;
    uint32_t ih_need;
    uint32_t soff, sn;   /* the boxes of the subtree, in lcs */
    uint32_t goff, gn;   /* its scroll containers, in lcg */
    uint32_t refoff, nref; /* the references, in lcref */
    uint32_t rhead;  /* the references to it: index + 1 in lcref of the newest (chained by rnext) */
    uint32_t chead;  /* ... those of them that are clean (chained by cnext, cprev) */
    uint32_t dhead;  /* its own dirty references: index + 1 in lcref of the newest (chained by dnext) */
    uint32_t depth;  /* 1 + the depth of the deepest entry it references */
    uint32_t run;    /* the run that made it (ld->lc_run) */
    bool xrun;       /* a later run may reuse it (sticky_below) */
} embi_lc_ent;

/* The tree of an entry that ended: its fragments go back to the free lists when the next run starts (lc_reclaim). */
typedef struct embi_lc_grave {
    embi_frag *top;
    uint32_t refoff, nref; /* its references (in lcref until the next compaction) */
} embi_lc_grave;

static int g_lc_off = -1; /* -1: not read yet, 0: on, 1: off */

void embi_lay_set_cache_enabled(bool on)
{
    g_lc_off = on ? 0 : 1;
}

static size_t g_seg_max = LC_SEG_BYTES_MAX;

void embi_lay_lc_set_seg_budget(size_t bytes)
{
    g_seg_max = bytes != 0 ? bytes : LC_SEG_BYTES_MAX;
}

static uint32_t g_compact_min = LC_COMPACT_MIN;

void embi_lay_lc_set_compact_min(uint32_t states)
{
    g_compact_min = states != 0 ? states : LC_COMPACT_MIN;
}

bool embi_lay_cache_enabled(void)
{
    if (g_lc_off < 0) {
        g_lc_off = SDL_getenv("EMBER_NO_LAYOUT_CACHE") != nullptr ? 1 : 0;
    }
    return g_lc_off == 0;
}

static size_t seg_bytes(const struct embi_lc_seg *g)
{
    return g->idx_bytes + g->pool_bytes + (g->map != nullptr ? (size_t)g->npool * sizeof *g->map : 0u);
}

/* Frees the n oldest record arrays (lcseg). */
static void seg_drop(embi_lay_doc *ld, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) {
        struct embi_lc_seg *g = &ld->lcseg.data[i];
        embi_free(g->idx, g->idx_bytes);
        embi_free(g->pool, g->pool_bytes);
        if (g->map != nullptr) {
            embi_free(g->map, (size_t)g->npool * sizeof *g->map);
        }
    }
    if (n > 0) {
        memmove(ld->lcseg.data, ld->lcseg.data + n, (size_t)(ld->lcseg.len - n) * sizeof ld->lcseg.data[0]);
        ld->lcseg.len -= n;
    }
}

void embi_lay_lc_keep_pos(embi_lay_doc *ld, const struct embi_lc_seg *g)
{
    struct embi_lc_seg k = *g;
    k.map = nullptr;
    k.map_run = 0;
    k.run = ld->lc_run;
    /* (kept at their size: the arrays grew by doubling) */
    size_t ib = (size_t)k.n * sizeof *k.idx;
    if (ib != 0 && ib < k.idx_bytes) {
        uint32_t *ni = embi_realloc(k.idx, k.idx_bytes, ib);
        if (ni != nullptr) {
            k.idx = ni;
            k.idx_bytes = ib;
        }
    }
    const size_t pb = (size_t)k.npool * k.pool_rec;
    if (pb != 0 && pb < k.pool_bytes) {
        void *np = embi_realloc(k.pool, k.pool_bytes, pb);
        if (np != nullptr) {
            k.pool = np;
            k.pool_bytes = pb;
        }
    }
    embi_vec_push(&ld->lcseg, k);
    uint32_t n = 0;
    size_t total = 0;
    for (uint32_t i = 0; i < ld->lcseg.len; i++) {
        total += seg_bytes(&ld->lcseg.data[i]);
    }
    while (n + 1u < ld->lcseg.len && total > g_seg_max) {
        total -= seg_bytes(&ld->lcseg.data[n]);
        n++;
    }
    seg_drop(ld, n);
}

/* The records of run r, if they are still kept. */
static struct embi_lc_seg *seg_of(embi_lay_doc *ld, uint32_t r)
{
    for (uint32_t i = ld->lcseg.len; i-- > 0;) {
        if (ld->lcseg.data[i].run == r) {
            return &ld->lcseg.data[i];
        }
    }
    return nullptr;
}

void embi_lay_lc_drop(embi_lay_doc *ld)
{
    embi_hashmap_clear(&ld->lcmap);
    embi_hashmap_clear(&ld->lcf);
    embi_vec_clear(&ld->lcv);
    embi_vec_clear(&ld->lcr);
    embi_vec_clear(&ld->lcs);
    embi_vec_clear(&ld->lcg);
    embi_vec_clear(&ld->lcref);
    embi_vec_clear(&ld->lct);
    embi_vec_clear(&ld->lcgrave); /* (the arena they are in is rewound) */
    ld->lc_live_states = 0;
    ld->lc_live_refs = 0;
    ld->lc_live_ents = 0;
    seg_drop(ld, ld->lcseg.len);
    embi_vec_clear(&ld->ulog); /* no entry reads those fragments any more */
    ld->ulog_on = false;
    ld->lc_keep = false;
}

/* The bytes of f's record that its tier has (block.c allocates no more). */
static size_t frag_rec_bytes(const embi_frag *f)
{
    if (f->kind == EMBI_FK_TEXT) {
        return EMBI_FSZ_TEXT;
    }
    if (f->kind == EMBI_FK_LINE) {
        return EMBI_FSZ_LINE;
    }
    return f->inl != 0 ? EMBI_FSZ_INLINE : EMBI_FSZ_FULL;
}

void embi_lay_lc_touch_ext(embi_lay_doc *ld, embi_frag *f)
{
    embi_lc_undo u;
    u.f = f;
    u.ext = true;
    u.xrec = *embi_frag_ext(f);
    embi_vec_push(&ld->ulog, u);
}

void embi_lay_lc_touch(embi_lay_doc *ld, embi_frag *f)
{
    embi_lc_undo u;
    u.f = f;
    u.ext = false;
    memcpy(&u.rec, f, frag_rec_bytes(f));
    embi_vec_push(&ld->ulog, u);
    if (f->kind != EMBI_FK_TEXT) {
        f->logged = 1; /* the record kept has 0: putting it back clears it */
    }
}

/* Puts back the records the last final pass changed, the newest first: a fragment logged twice (a text fragment has no
 * logged flag) gets the record it had before the pass. The fragments of kept entries are recycled only by a compaction,
 * which runs after this (embi_lay_lc_begin), so every logged address still holds its fragment. */
static void undo_final_pass(embi_lay_doc *ld)
{
    for (uint32_t i = ld->ulog.len; i-- > 0;) {
        const embi_lc_undo *u = &ld->ulog.data[i];
        if (u->ext) {
            *embi_frag_ext(u->f) = u->xrec; /* (the record pointing to it is put back by an older entry if it changed) */
        } else {
            memcpy(u->f, &u->rec, frag_rec_bytes(&u->rec));
        }
    }
    embi_vec_clear(&ld->ulog);
}

static void ent_stop(embi_lay_doc *ld, uint32_t ei);
static void ref_dirty(embi_lay_doc *ld, uint32_t ri);
static void ref_clean(embi_lay_doc *ld, uint32_t ri);

/* Walks the fragments the layout of a grave's entry made for its own content: depth first from the top, as collect_refs
 * did, so the references come in the order they were taken; a reference's subtree is not entered and the walk goes on
 * from the next sibling it had in that tree. With free, each fragment goes to the free list of its tier; without, the
 * walk only checks that it meets all the references (a tree that would not is left alone). */
static bool grave_walk(embi_lay_doc *ld, const embi_lc_grave *g, embi_frag *f, uint32_t *cur, uint32_t depth, bool free)
{
    if (depth > 1024u) {
        return false;
    }
    for (embi_frag *x = embi_frag_first(f); x != nullptr;) {
        if (*cur < g->nref && ld->lcref.data[g->refoff + *cur].frag == x) {
            x = ld->lcref.data[g->refoff + *cur].snap.next;
            (*cur)++;
            continue;
        }
        embi_frag *nx = x->next;
        if (x->kind != EMBI_FK_TEXT && (x->lcmark != 0 || !grave_walk(ld, g, x, cur, depth + 1u, free))) {
            return false;
        }
        if (free) {
            embi_lay_frag_recycle(ld, x);
            ld->lc_freed++;
        }
        x = nx;
    }
    return true;
}

/* The trees of the entries that ended since the last compaction go back to the free lists. Nothing reaches them any more:
 * an entry that referenced one ended with it (ent_stop), the boxes' fragment pointers are cleared before the run lays out
 * (embi_lay_reset_boxes), and the last run's final pass was put back (undo_final_pass, which ran before this). The
 * fragment pointers a live entry gives back to the boxes of its subtree can point into such a tree (a box whose last layout
 * there was a measure of a box below, cached in an entry that ended since): a tree holding one of those (marked here) is
 * left in the arena, which takes it back when it is rewound. */
static void lc_reclaim(embi_lay_doc *ld)
{
    for (uint32_t i = 0; i < ld->lcs.len; i++) {
        embi_frag *f = bs_frag(&ld->lcs.data[i]);
        if (f != nullptr && f->kind != EMBI_FK_TEXT) {
            f->lcmark = 0; /* (a dead entry's state may point to anything: only the live ones are marked below) */
        }
    }
    for (uint32_t ei = 1; ei <= ld->lcv.len; ei++) {
        const embi_lc_ent *e = &ld->lcv.data[ei - 1];
        for (uint32_t i = 0; e->serial != 0 && i < e->sn; i++) {
            embi_frag *f = bs_frag(&ld->lcs.data[e->soff + i]);
            if (f != nullptr && f->kind != EMBI_FK_TEXT) {
                f->lcmark = 1;
            }
        }
    }
    for (uint32_t i = 0; i < ld->lcgrave.len; i++) {
        const embi_lc_grave *g = &ld->lcgrave.data[i];
        uint32_t cur = 0;
        if (g->top->lcmark != 0 || !grave_walk(ld, g, g->top, &cur, 0, false) || cur != g->nref) {
            ld->lc_graves_kept++;
            continue;
        }
        cur = 0;
        (void)grave_walk(ld, g, g->top, &cur, 0, true);
        embi_lay_frag_recycle(ld, g->top);
        ld->lc_freed++;
    }
    embi_vec_clear(&ld->lcgrave);
    for (uint32_t ei = 1; ei <= ld->lcv.len; ei++) {
        const embi_lc_ent *e = &ld->lcv.data[ei - 1];
        for (uint32_t i = 0; e->serial != 0 && i < e->sn; i++) {
            embi_frag *f = bs_frag(&ld->lcs.data[e->soff + i]);
            if (f != nullptr && f->kind != EMBI_FK_TEXT) {
                f->lcmark = 0;
            }
        }
    }
}

/* Removes the entries no recent run used (see LC_AGE_RUNS) and copies the ranges of the others into arrays without the
 * ranges of the entries that ended. The chains of references are made again (their indices change). */
static void lc_compact(embi_lay_doc *ld)
{
    const uint32_t n = ld->lcv.len;
    /* (the run about to start is lc_run + 1; lc_age holds the serials of the starts of runs lc_run + 1 - LC_AGE_RUNS on) */
    const uint32_t old = ld->lc_run >= LC_AGE_RUNS ? ld->lc_age[(ld->lc_run + 1u) % LC_AGE_RUNS] : 0u;
    uint8_t *keep = embi_calloc(n != 0 ? n : 1u, 1);
    if (keep == nullptr) {
        return;
    }
    ld->lcstk.len = 0;
    for (uint32_t ei = 1; ei <= n; ei++) {
        const embi_lc_ent *e = &ld->lcv.data[ei - 1];
        if (e->serial != 0 && e->used > old) {
            keep[ei - 1] = 1;
            embi_vec_push(&ld->lcstk, ei);
        }
    }
    while (ld->lcstk.len > 0) { /* what a kept entry references is kept */
        const embi_lc_ent *e = &ld->lcv.data[ld->lcstk.data[--ld->lcstk.len] - 1];
        for (uint32_t i = 0; i < e->nref; i++) {
            uint32_t t = ld->lcref.data[e->refoff + i].ent;
            if (keep[t - 1] == 0) {
                keep[t - 1] = 1;
                embi_vec_push(&ld->lcstk, t);
            }
        }
    }
    for (uint32_t ei = 1; ei <= n; ei++) {
        if (ld->lcv.data[ei - 1].serial != 0 && keep[ei - 1] == 0) {
            ent_stop(ld, ei); /* (what references it is not kept either) */
            ld->lc_evicted++;
        }
    }
    embi_free(keep, n != 0 ? n : 1u);
    lc_reclaim(ld); /* (it reads the references of the graves) */
    EMBI_VEC(struct embi_lc_bs) ns = {0};
    EMBI_VEC(struct embi_lc_gs) ng = {0};
    EMBI_VEC(struct embi_lc_ref) nr = {0};
    EMBI_VEC(struct embi_excl_rect) nx = {0};
    for (uint32_t ei = 1; ei <= n; ei++) {
        embi_lc_ent *e = &ld->lcv.data[ei - 1];
        e->rhead = 0;
        e->chead = 0;
        e->dhead = 0;
        if (e->serial == 0) {
            e->sn = e->gn = e->nref = e->nrects = 0;
            e->soff = e->goff = e->refoff = e->roff = 0;
            continue;
        }
        uint32_t so = ns.len, go = ng.len, ro = nr.len, xo = nx.len;
        for (uint32_t i = 0; i < e->sn; i++) {
            embi_vec_push(&ns, ld->lcs.data[e->soff + i]);
        }
        for (uint32_t i = 0; i < e->gn; i++) {
            embi_vec_push(&ng, ld->lcg.data[e->goff + i]);
        }
        for (uint32_t i = 0; i < e->nref; i++) {
            embi_vec_push(&nr, ld->lcref.data[e->refoff + i]);
        }
        for (uint32_t i = 0; i < e->nrects; i++) {
            embi_vec_push(&nx, ld->lcr.data[e->roff + i]);
        }
        e->soff = so;
        e->goff = go;
        e->refoff = ro;
        e->roff = xo;
    }
    embi_vec_free(&ld->lcs);
    embi_vec_free(&ld->lcg);
    embi_vec_free(&ld->lcref);
    embi_vec_free(&ld->lcr);
    memcpy(&ld->lcs, &ns, sizeof ns);
    memcpy(&ld->lcg, &ng, sizeof ng);
    memcpy(&ld->lcref, &nr, sizeof nr);
    memcpy(&ld->lcr, &nx, sizeof nx);
    /* The entries that hold a layout move down too (the slots of the others, and the boxes that only they had, go): the box
     * chains and the maps are made again with the new indices, and so are the references' (an entry that holds a serial
     * references only entries that do, ent_stop). */
    uint32_t *nidx = embi_calloc(n != 0 ? n : 1u, sizeof *nidx);
    if (nidx == nullptr) {
        embi_lay_lc_drop(ld);
        return;
    }
    uint32_t live = 0;
    for (uint32_t ei = 1; ei <= n; ei++) {
        if (ld->lcv.data[ei - 1].serial != 0) {
            nidx[ei - 1] = ++live;
        }
    }
    bool ok = true;
    for (uint32_t i = 0; i < ld->lcref.len && ok; i++) {
        embi_lc_ref *r = &ld->lcref.data[i];
        ok = nidx[r->ent - 1] != 0 && nidx[r->owner - 1] != 0;
        if (ok) {
            r->ent = nidx[r->ent - 1];
            r->owner = nidx[r->owner - 1];
        }
    }
    EMBI_VEC(struct embi_lc_ent) nv = {0};
    embi_vec_reserve(&nv, live != 0 ? live : 1u);
    embi_hashmap_free(&ld->lcmap);
    embi_hashmap_free(&ld->lcf);
    embi_hashmap_init(&ld->lcmap);
    embi_hashmap_init(&ld->lcf);
    for (uint32_t ei = 1; ei <= n && ok; ei++) {
        embi_lc_ent e = ld->lcv.data[ei - 1];
        if (e.serial == 0) {
            continue;
        }
        uint64_t head = 0;
        e.next = embi_hashmap_get(&ld->lcmap, (uint64_t)(uintptr_t)e.box, &head) ? (uint32_t)head : 0u;
        embi_vec_push(&nv, e);
        (void)embi_hashmap_put(&ld->lcmap, (uint64_t)(uintptr_t)e.box, nv.len);
        if (e.r.frag != nullptr) {
            (void)embi_hashmap_put(&ld->lcf, (uint64_t)(uintptr_t)e.r.frag, nv.len);
        }
    }
    embi_free(nidx, (size_t)(n != 0 ? n : 1u) * sizeof *nidx);
    embi_vec_free(&ld->lcv);
    memcpy(&ld->lcv, &nv, sizeof nv);
    if (!ok) {
        embi_lay_lc_drop(ld); /* (cannot happen: see above) */
        return;
    }
    const uint32_t n2 = ld->lcv.len;
    /* the chains, from the references' states */
    for (uint32_t ei = 1; ei <= n2; ei++) {
        const embi_lc_ent *e = &ld->lcv.data[ei - 1];
        for (uint32_t i = 0; i < e->nref; i++) {
            uint32_t ri = e->refoff + i + 1u;
            embi_lc_ref *r = &ld->lcref.data[ri - 1];
            embi_lc_ent *t = &ld->lcv.data[r->ent - 1];
            r->rnext = t->rhead;
            t->rhead = ri;
            if (r->dirty) {
                ref_dirty(ld, ri);
            } else {
                ref_clean(ld, ri);
            }
        }
    }
    /* the out-of-flow records of the runs no entry indexes any more go (the newest run's stay) */
    uint32_t kept = 0;
    for (uint32_t i = 0; i < ld->lcseg.len; i++) {
        struct embi_lc_seg *g = &ld->lcseg.data[i];
        bool need = i + 1u == ld->lcseg.len;
        for (uint32_t ei = 1; ei <= n2 && !need; ei++) {
            const embi_lc_ent *e = &ld->lcv.data[ei - 1];
            need = e->run == g->run && e->pos1 > e->pos0;
        }
        if (need) {
            ld->lcseg.data[kept++] = *g;
        } else {
            embi_free(g->idx, g->idx_bytes);
            embi_free(g->pool, g->pool_bytes);
            if (g->map != nullptr) {
                embi_free(g->map, (size_t)g->npool * sizeof *g->map);
            }
        }
    }
    ld->lcseg.len = kept;
    ld->lc_live_states = ld->lcs.len;
    ld->lc_live_refs = ld->lcref.len;
    ld->lc_live_ents = ld->lcv.len;
    ld->lc_compacts++;
}

void embi_lay_lc_begin(embi_lay_doc *ld, bool on)
{
    ld->lc_on = on && !ld->scratch && embi_lay_cache_enabled();
    if (!ld->lc_keep || !ld->lc_on) {
        embi_lay_lc_drop(ld);
    } else {
        undo_final_pass(ld);
        if (ld->lcs.len > 2u * ld->lc_live_states + g_compact_min || ld->lcref.len > 2u * ld->lc_live_refs + g_compact_min / 8u ||
            ld->lcv.len > 2u * ld->lc_live_ents + g_compact_min / 16u) {
            lc_compact(ld);
        }
    }
    ld->ulog_on = false;
    embi_vec_clear(&ld->lct);
    ld->lc_hits = 0;
    ld->lc_misses = 0;
    ld->lc_xhits = 0;
    ld->lc_rput = 0;
    ld->lc_rvisit = 0;
    ld->lc_run++;
    ld->lc_age[ld->lc_run % LC_AGE_RUNS] = ld->lc_serial; /* the entries this run uses get later serials */
    ld->lc_keep = ld->lc_on; /* what this run caches may serve the next one (embi_lay_lc_end) */
}

static void wrote_top(embi_lay_doc *ld, uint32_t ei);

/* The reference ri (index + 1) becomes dirty: it goes on its owner's chain of dirty references. */
static void ref_dirty(embi_lay_doc *ld, uint32_t ri)
{
    embi_lc_ref *r = &ld->lcref.data[ri - 1];
    embi_lc_ent *o = &ld->lcv.data[r->owner - 1];
    r->dirty = true;
    r->dnext = o->dhead;
    o->dhead = ri;
}

/* The reference ri becomes clean: it goes on the chain of clean references to its entry. */
static void ref_clean(embi_lay_doc *ld, uint32_t ri)
{
    embi_lc_ref *r = &ld->lcref.data[ri - 1];
    embi_lc_ent *t = &ld->lcv.data[r->ent - 1];
    r->dirty = false;
    r->cprev = 0;
    r->cnext = t->chead;
    if (t->chead != 0) {
        ld->lcref.data[t->chead - 1].cprev = ri;
    }
    t->chead = ri;
}

/* The clean reference ri leaves the chain of clean references to its entry. */
static void ref_unclean(embi_lay_doc *ld, uint32_t ri)
{
    const embi_lc_ref *r = &ld->lcref.data[ri - 1];
    if (r->cprev != 0) {
        ld->lcref.data[r->cprev - 1].cnext = r->cnext;
    } else {
        ld->lcv.data[r->ent - 1].chead = r->cnext;
    }
    if (r->cnext != 0) {
        ld->lcref.data[r->cnext - 1].cprev = r->cprev;
    }
}

void embi_lay_lc_unclean_all(embi_lay_doc *ld)
{
    for (uint32_t ei = 1; ei <= ld->lcv.len; ei++) {
        const embi_lc_ent *e = &ld->lcv.data[ei - 1];
        if (e->serial == 0) {
            continue;
        }
        for (uint32_t i = 0; i < e->nref; i++) {
            if (!ld->lcref.data[e->refoff + i].dirty) {
                ref_unclean(ld, e->refoff + i + 1u);
                ref_dirty(ld, e->refoff + i + 1u);
            }
        }
    }
}

void embi_lay_lc_wrote(embi_lay_doc *ld, const embi_frag *f)
{
    uint64_t v = 0;
    if (embi_hashmap_len(&ld->lcf) != 0 && embi_hashmap_get(&ld->lcf, (uint64_t)(uintptr_t)f, &v) &&
        ld->lcv.data[v - 1].serial != 0) {
        wrote_top(ld, (uint32_t)v);
    }
}

void embi_lay_lc_end(embi_lay_doc *ld)
{
    ld->lc_on = false; /* the entries stay (ld->lc_keep) */
    embi_vec_clear(&ld->lct);
}

void embi_lay_lc_free(embi_lay_doc *ld)
{
    embi_hashmap_free(&ld->lcmap);
    embi_hashmap_free(&ld->lcf);
    embi_vec_free(&ld->lcv);
    embi_vec_free(&ld->lcr);
    embi_vec_free(&ld->lcs);
    embi_vec_free(&ld->lcg);
    embi_vec_free(&ld->lcref);
    embi_vec_free(&ld->lct);
    embi_vec_free(&ld->lcstk);
    embi_vec_free(&ld->lcgrave);
    seg_drop(ld, ld->lcseg.len);
    embi_vec_free(&ld->lcseg);
    embi_vec_free(&ld->ulog);
    ld->ulog_on = false;
    ld->lc_on = false;
    ld->lc_keep = false;
}

#define LC_VBYTES(v) ((size_t)(v).cap * sizeof((v).data[0]))

void embi_lay_lc_mem(const embi_lay_doc *ld, embi_lc_mem *out)
{
    memset(out, 0, sizeof *out);
    for (uint32_t i = 0; i < ld->lcv.len; i++) {
        out->entries += ld->lcv.data[i].serial != 0 ? 1u : 0u;
    }
    out->ents = LC_VBYTES(ld->lcv);
    out->states = LC_VBYTES(ld->lcs) + LC_VBYTES(ld->lcg);
    out->refs = LC_VBYTES(ld->lcref);
    out->maps = ((size_t)ld->lcmap.cap + ld->lcf.cap) * sizeof(embi_hash_slot) + LC_VBYTES(ld->lcr) + LC_VBYTES(ld->lct) +
                LC_VBYTES(ld->lcstk) + LC_VBYTES(ld->lcgrave) + LC_VBYTES(ld->lcseg);
    for (uint32_t i = 0; i < ld->lcseg.len; i++) {
        out->seg += seg_bytes(&ld->lcseg.data[i]);
    }
    out->ulog = LC_VBYTES(ld->ulog);
    out->total = out->ents + out->states + out->refs + out->maps + out->seg + out->ulog;
}

bool embi_lay_lc_keepable(const embi_lay_doc *ld, size_t fa_used)
{
    /* Each run adds the fragments of what it laid out to the arena (the earlier ones may still be given back), and the
     * compactions put back on the free lists those that no entry holds any more (lc_reclaim). Past three times what a run
     * left in an empty arena (which the reclaim keeps it well below), the next run starts it empty again, without the kept
     * entries. */
    return fa_used <= 3u * ld->lc_fa_base + (2u << 20) && ld->lcs.len <= LC_STATES_MAX / 2u &&
           ld->lcref.len <= LC_REFS_MAX / 2u && ld->lcr.len <= (1u << 20);
}

/* The next box after x in a pre-order walk of the subtree of top (text boxes have no children). */
static embi_box *walk_next(const embi_box *top, embi_box *x)
{
    if (!embi_box_is_text(x) && x->first != nullptr) {
        return x->first;
    }
    while (x != top && x->next == nullptr) {
        x = x->parent;
    }
    return x == top ? nullptr : x->next;
}

/* Entry ei (index + 1, holding a serial) no longer holds its layout. */
static void ent_stop1(embi_lay_doc *ld, uint32_t ei)
{
    embi_lc_ent *e = &ld->lcv.data[ei - 1];
    uint64_t fv = 0;
    if (embi_hashmap_get(&ld->lcf, (uint64_t)(uintptr_t)e->r.frag, &fv) && fv == ei) {
        (void)embi_hashmap_remove(&ld->lcf, (uint64_t)(uintptr_t)e->r.frag);
    }
    e->serial = 0;
    for (uint32_t i = 0; i < e->nref; i++) {
        if (!ld->lcref.data[e->refoff + i].dirty) {
            ref_unclean(ld, e->refoff + i + 1u);
        }
    }
    e->dhead = 0;
    if (e->r.frag != nullptr) {
        embi_lc_grave g = {e->r.frag, e->refoff, e->nref};
        embi_vec_push(&ld->lcgrave, g);
        e->r.frag = nullptr;
    }
    e->nref = 0;
}

/* Entry ei no longer holds its layout, nor do the entries whose trees reference it, and those that reference them: an
 * entry that holds a serial can always write its tree back. */
static void ent_stop(embi_lay_doc *ld, uint32_t ei)
{
    ent_stop1(ld, ei);
    ld->lcstk.len = 0;
    embi_vec_push(&ld->lcstk, ei);
    while (ld->lcstk.len > 0) {
        uint32_t x = ld->lcstk.data[--ld->lcstk.len];
        for (uint32_t ri = ld->lcv.data[x - 1].rhead; ri != 0; ri = ld->lcref.data[ri - 1].rnext) {
            const embi_lc_ref *r = &ld->lcref.data[ri - 1];
            const embi_lc_ent *o = &ld->lcv.data[r->owner - 1];
            if (o->serial != 0 && o->serial == r->oserial) {
                uint32_t oi = r->owner;
                ent_stop1(ld, oi);
                embi_vec_push(&ld->lcstk, oi);
            }
        }
        ld->lcv.data[x - 1].rhead = 0;
        ld->lcv.data[x - 1].chead = 0; /* (their owners ended above or before) */
    }
}

/* The entries of b no longer hold a layout of it, nor do the entries whose trees reference them. */
static void ent_kill(embi_lay_doc *ld, const embi_box *b)
{
    uint64_t v = 0;
    if (!embi_hashmap_get(&ld->lcmap, (uint64_t)(uintptr_t)b, &v)) {
        return;
    }
    for (uint32_t ei = (uint32_t)v; ei != 0; ei = ld->lcv.data[ei - 1].next) {
        if (ld->lcv.data[ei - 1].serial != 0) {
            ent_stop(ld, ei);
        }
    }
}

void embi_lay_lc_dirty(embi_lay_doc *ld, const embi_box *b)
{
    if (embi_hashmap_len(&ld->lcmap) == 0) {
        return;
    }
    for (const embi_box *p = b; p != nullptr; p = p->parent) {
        ent_kill(ld, p);
    }
}

void embi_lay_lc_dirty_subtree(embi_lay_doc *ld, const embi_box *b)
{
    if (embi_hashmap_len(&ld->lcmap) == 0 || b == nullptr) {
        return;
    }
    embi_box *top = (embi_box *)(uintptr_t)b;
    for (embi_box *x = top; x != nullptr; x = walk_next(top, x)) {
        if (!embi_box_is_text(x)) {
            ent_kill(ld, x);
        }
    }
    embi_lay_lc_dirty(ld, b->parent);
}

/* A box below the top of an entry on which the final pass leaves what it does not log (position.c: the sticky data, which the
 * scroll offsets read later). An entry made in an earlier run is reused only when its subtree has none: everything else that
 * pass changed in place was put back when this run started (undo_final_pass), and the out-of-flow records the entry made are
 * kept with it (lcseg). */
static bool sticky_below(const embi_lctx *c, const embi_box *x)
{
    if ((x->flags & EMBI_BF_ANON) != 0 || x->style == nullptr) {
        return false; /* (an anonymous box holds its parent's style for the inherited properties) */
    }
    return embi_lay_ssum_of(c, x->style)->pos == EMBI_KW_sticky;
}

/* A box whose layout reads and writes its gutter flags: a scroll container with overflow: auto on an axis (block.c
 * block_gutters; the flags of the other boxes are read by no layout). */
static bool gutter_box(const embi_lctx *c, const embi_box *x)
{
    if ((x->flags & EMBI_BF_SCROLL) == 0) {
        return false;
    }
    const embi_lay_ssum *sm = embi_lay_ssum_of(c, (x->flags & EMBI_BF_ANON) != 0 || x->style == nullptr ? c->initial : x->style);
    return sm->ox == EMBI_KW_auto || sm->oy == EMBI_KW_auto;
}

static bool same_bits(float a, float b)
{
    return memcmp(&a, &b, sizeof a) == 0;
}

/* The key of the layout of b with cs in the context c, in k (the rectangles are compared from cs). */
static void key_make(const embi_lctx *c, const embi_box *b, const embi_cs *cs, embi_lc_ent *k)
{
    memset(&k->cs, 0, sizeof k->cs);
    k->cs.avail_w = cs->avail_w;
    k->cs.cb_w = cs->cb_w;
    k->cs.cb_h = cs->cb_h;
    k->cs.fit = cs->fit;
    k->has_excl = cs->excl != nullptr;
    if (k->has_excl) {
        k->cs.bfc_x = cs->bfc_x; /* read only with an exclusion space */
        k->cs.bfc_y = cs->bfc_y;
    }
    k->cs.mg_ovr = cs->mg_ovr;
    if (cs->mg_ovr) {
        k->cs.ml_ovr = cs->ml_ovr;
        k->cs.mr_ovr = cs->mr_ovr;
    }
    k->nrects = cs->excl != nullptr ? cs->excl->rects.len : 0;
    k->force = 0;
    k->fw = 0.0f;
    k->fh = 0.0f;
    if (c->force_box == b) {
        k->force = (uint8_t)(LC_FORCED | (c->force_wset ? LC_WSET : 0u) | (c->force_hset ? LC_HSET : 0u) |
                             (c->force_hnone ? LC_HNONE : 0u) | (c->force_hsoft ? LC_HSOFT : 0u) |
                             (c->force_nominmaxw ? LC_NOMINMAXW : 0u) | (c->hraw_box == b ? LC_HRAW : 0u));
        k->fw = c->force_wset ? c->force_w : 0.0f;
        k->fh = c->force_hset ? c->force_h : 0.0f;
    }
    /* a digest of the fields key_same compares (equal keys have equal digests) */
    const float fv[9] = {k->cs.avail_w, k->cs.cb_w, k->cs.cb_h, k->cs.bfc_x, k->cs.bfc_y, k->cs.ml_ovr, k->cs.mr_ovr, k->fw, k->fh};
    uint32_t h = 2166136261u ^ ((uint32_t)k->cs.fit | (uint32_t)k->has_excl << 8 | (uint32_t)k->cs.mg_ovr << 9 |
                                (uint32_t)k->force << 10 | k->nrects << 18);
    for (int i = 0; i < 9; i++) {
        uint32_t u;
        memcpy(&u, &fv[i], sizeof u);
        h = (h ^ u) * 16777619u;
        h ^= h >> 15;
    }
    k->kh = h;
}

static bool key_same(const embi_lay_doc *ld, const embi_lc_ent *e, const embi_lc_ent *k, const embi_cs *cs)
{
    const embi_cs *a = &e->cs, *b = &k->cs;
    if (e->kh != k->kh || e->has_excl != k->has_excl || e->nrects != k->nrects || e->force != k->force || !same_bits(e->fw, k->fw) ||
        !same_bits(e->fh, k->fh) || !same_bits(a->avail_w, b->avail_w) || !same_bits(a->cb_w, b->cb_w) ||
        !same_bits(a->cb_h, b->cb_h) || a->fit != b->fit || a->mg_ovr != b->mg_ovr || !same_bits(a->ml_ovr, b->ml_ovr) ||
        !same_bits(a->mr_ovr, b->mr_ovr) || !same_bits(a->bfc_x, b->bfc_x) || !same_bits(a->bfc_y, b->bfc_y)) {
        return false;
    }
    return k->nrects == 0 ||
           memcmp(&ld->lcr.data[e->roff], cs->excl->rects.data, (size_t)k->nrects * sizeof(embi_excl_rect)) == 0;
}

static bool cacheable(const embi_lctx *c, const embi_box *b, const embi_cs *cs)
{
    return b->tr == EMBI_TR_NONE && c->gsub == nullptr && c->edge_box == nullptr && c->ncq == 0 && !c->cl.on &&
           c->mcflow == 0 && (cs->excl == nullptr || cs->excl->rects.len <= LC_RECTS_MAX);
}

static void put_record(embi_frag *f, const embi_frag *snap, const embi_fext *xsnap, bool xhas)
{
    *f = *snap;
    if (xhas) {
        *embi_frag_ext(f) = *xsnap;
    }
}

/* The record of entry ei's fragment was written: the references to it are dirty, the trees that hold it below their top
 * may no longer hold their records. An entry that gets its first dirty reference has a tree that changed, so the references
 * to it are made dirty too, and so on up; one that had dirty references already has only dirty references to it (that
 * holds whenever an entry has a dirty reference), so the walk stops there. Only the clean references are visited (each
 * entry chains those to it): the cost is the number of references that become dirty. */
static void wrote_top(embi_lay_doc *ld, uint32_t ei)
{
    ld->lcstk.len = 0;
    embi_vec_push(&ld->lcstk, ei);
    while (ld->lcstk.len > 0) {
        uint32_t x = ld->lcstk.data[--ld->lcstk.len];
        while (ld->lcv.data[x - 1].chead != 0) {
            uint32_t ri = ld->lcv.data[x - 1].chead;
            uint32_t oi = ld->lcref.data[ri - 1].owner;
            bool first = ld->lcv.data[oi - 1].dhead == 0;
            ref_unclean(ld, ri);
            ref_dirty(ld, ri);
            if (first) {
                embi_vec_push(&ld->lcstk, oi);
            }
        }
    }
}

static bool ext_same(const embi_fext *a, const embi_fext *b)
{
    return memcmp(&a->m, &b->m, sizeof a->m) == 0 && same_bits(a->sx, b->sx) && same_bits(a->sy, b->sy) &&
           memcmp(a->scr, b->scr, sizeof a->scr) == 0 && a->z_index == b->z_index && a->sticky == b->sticky &&
           a->mc == b->mc;
}

/* EMBER_VERIFY_INCREMENTAL: true when the tree of entry ei holds the records of its layout (as after refs_put). */
static bool tree_holds(const embi_lay_doc *ld, uint32_t ei)
{
    const embi_lc_ent *e = &ld->lcv.data[ei - 1];
    for (uint32_t i = 0; i < e->nref; i++) {
        const embi_lc_ref *r = &ld->lcref.data[e->refoff + i];
        if (memcmp(r->frag, &r->snap, sizeof r->snap) != 0 || (r->xhas && !ext_same(embi_frag_ext(r->frag), &r->xsnap)) ||
            !tree_holds(ld, r->ent)) {
            return false;
        }
    }
    return true;
}

/* Puts back the records below the top of the tree of entry ei: those of its dirty references, depth first. A reference is
 * clean from the store of the entry (when the entry it references has no dirty reference) or from its last write-back,
 * until the record of its fragment or of a fragment below it is written (wrote_top): by a hit of the entry that made it
 * (whose caller then places it), by the write-back of another tree that holds it, or outside a layout run
 * (embi_lay_lc_wrote, embi_lay_lc_unclean_all). The fragments an entry's layout made for its own content are never written
 * again (see the top of the file). So the tree of an entry without dirty references holds its records. A record that
 * already holds what is put back is not written (two layouts of a box that place a child alike do not make each other's
 * references dirty). */
static void tree_put(embi_lay_doc *ld, uint32_t ei)
{
    uint32_t ri = ld->lcv.data[ei - 1].dhead;
    ld->lcv.data[ei - 1].dhead = 0;
    while (ri != 0) {
        ld->lc_rvisit++;
        uint32_t t = ld->lcref.data[ri - 1].ent;
        if (ld->lcv.data[t - 1].dhead != 0) {
            tree_put(ld, t);
        }
        embi_lc_ref *r = &ld->lcref.data[ri - 1];
        if (memcmp(r->frag, &r->snap, sizeof r->snap) != 0 || (r->xhas && !ext_same(embi_frag_ext(r->frag), &r->xsnap))) {
            put_record(r->frag, &r->snap, &r->xsnap, r->xhas);
            ld->lc_rput++;
            wrote_top(ld, t); /* (this reference is still dirty: it is not chained again) */
            r = &ld->lcref.data[ri - 1];
        }
        uint32_t nx = r->dnext;
        ref_clean(ld, ri);
        ri = nx;
    }
}

/* A hit of entry ei: its fragment's record as its layout left it (the caller places it), and the records below. */
static void refs_put(embi_lay_doc *ld, uint32_t ei)
{
    const embi_lc_ent *e = &ld->lcv.data[ei - 1];
    put_record(e->r.frag, &e->snap, &e->xsnap, e->xhas);
    ld->lc_rput++;
    wrote_top(ld, ei);
    tree_put(ld, ei);
}

bool embi_lay_lc_get(embi_lctx *c, embi_box *b, const embi_cs *cs, embi_lres *out, embi_lc_mark *m)
{
    embi_lay_doc *ld = c->ld;
    memset(m, 0, sizeof *m);
    if (!ld->lc_on || embi_box_is_text(b) || !cacheable(c, b, cs)) {
        return false;
    }
    uint64_t v = 0;
    if (embi_hashmap_get(&ld->lcmap, (uint64_t)(uintptr_t)b, &v)) {
        embi_lc_ent k;
        key_make(c, b, cs, &k);
        for (uint32_t ei = (uint32_t)v; ei != 0; ei = ld->lcv.data[ei - 1].next) {
            embi_lc_ent *e = &ld->lcv.data[ei - 1];
            if (e->serial == 0 || (e->run != ld->lc_run && !e->xrun) || !key_same(ld, e, &k, cs)) {
                continue;
            }
            struct embi_lc_seg *seg = nullptr;
            if (e->run != ld->lc_run && e->pos1 > e->pos0) {
                seg = seg_of(ld, e->run);
                if (seg == nullptr || seg->n < e->pos1) {
                    break; /* the records it made are no longer kept */
                }
            }
            /* the gutters the scroll containers below start from must be the ones the cached layout started from */
            const embi_lc_gs *g = &ld->lcg.data[e->goff];
            bool same = true;
            for (uint32_t i = 0; i < e->gn && same; i++) {
                same = (g[i].box->flags2 & LC_GUT) == g[i].g0;
            }
            if (!same) {
                break; /* one entry per key */
            }
            refs_put(ld, ei); /* (the entries it references hold their serials: ent_stop) */
            if (embi_incr_verify_mode() != 0 && !tree_holds(ld, ei)) {
                embi_incr_verify_fail("layout cache: a fragment tree given back does not hold the records of its layout");
            }
            e = &ld->lcv.data[ei - 1];
            const embi_lc_bs *s = &ld->lcs.data[e->soff];
            for (uint32_t i = 0; i < e->sn; i++) {
                s[i].box->frag = bs_frag(&s[i]);
                s[i].box->tflags = (uint8_t)((s[i].box->tflags & ~EMBI_TF_SPLIT) | ((s[i].frag & 1u) != 0 ? EMBI_TF_SPLIT : 0u));
            }
            for (uint32_t i = 0; i < e->gn; i++) {
                g[i].box->flags2 = (uint16_t)((g[i].box->flags2 & ~LC_GUT) | g[i].g1);
            }
            *out = e->r;
            const bool xr = e->run != ld->lc_run;
            if (!xr && e->pos1 > e->pos0) {
                embi_lay_pos_replay(c, e->pos0, e->pos1);
            } else if (e->pos1 == e->pos0) {
                e->run = ld->lc_run;
            } else {
                /* The records come into this run's: the entry indexes them there from now on, so it needs no older run's
                 * records any more (a long drag keeps the last runs' records only, embi_lay_lc_keep_pos). */
                const uint32_t at = embi_lay_pos_count(c), nrec = e->pos1 - e->pos0;
                embi_lay_pos_push_saved(c, seg, e->pos0, e->pos1);
                if (embi_lay_pos_count(c) == at + nrec) {
                    e->pos0 = at;
                    e->pos1 = at + nrec;
                    e->run = ld->lc_run;
                }
            }
            c->ih_need += e->ih_need;
            e->used = ++ld->lc_serial;
            ld->lc_hits++;
            ld->lc_xhits += xr ? 1u : 0u;
            return true;
        }
    }
    /* a miss: the box is laid out, and an entry is written when that ends */
    m->slot = 1;
    m->pos0 = embi_lay_pos_count(c);
    m->nrects0 = cs->excl != nullptr ? cs->excl->rects.len : 0;
    m->ih_need0 = c->ih_need;
    m->t0 = ld->lct.len;
    for (embi_box *x = b; x != nullptr; x = walk_next(b, x)) {
        if (!embi_box_is_text(x) && gutter_box(c, x)) {
            embi_vec_push(&ld->lct, (uint16_t)(x->flags2 & LC_GUT));
        }
    }
    ld->lc_misses++;
    return false;
}

/* The slot for the layout of b with key k: the entry with the same key, else a new one while the box has fewer than
 * LC_SLOTS, else the least recently used. Returns index + 1. */
static uint32_t slot_for(embi_lay_doc *ld, const embi_box *b, const embi_lc_ent *k, const embi_cs *cs)
{
    uint64_t v = 0;
    uint32_t n = 0, lru = 0, last = 0;
    if (embi_hashmap_get(&ld->lcmap, (uint64_t)(uintptr_t)b, &v)) {
        for (uint32_t ei = (uint32_t)v; ei != 0; ei = ld->lcv.data[ei - 1].next) {
            const embi_lc_ent *e = &ld->lcv.data[ei - 1];
            if (e->serial != 0 && key_same(ld, e, k, cs)) {
                return ei; /* the same key: written over */
            }
        }
        for (uint32_t ei = (uint32_t)v; ei != 0; ei = ld->lcv.data[ei - 1].next) {
            const embi_lc_ent *e = &ld->lcv.data[ei - 1];
            if (e->serial == 0) {
                return ei;
            }
            if (lru == 0 || e->used < ld->lcv.data[lru - 1].used) {
                lru = ei;
            }
            last = ei;
            n++;
        }
    }
    if (n >= LC_SLOTS) {
        return lru;
    }
    embi_lc_ent z;
    memset(&z, 0, sizeof z);
    z.box = b;
    embi_vec_push(&ld->lcv, z);
    uint32_t ni = ld->lcv.len;
    if (last != 0) {
        ld->lcv.data[last - 1].next = ni;
    } else {
        (void)embi_hashmap_put(&ld->lcmap, (uint64_t)(uintptr_t)b, ni);
    }
    return ni;
}

/* Adds to lcref the fragments below g that other entries made (as they are placed now), and walks the others. */
static bool collect_refs(embi_lay_doc *ld, const embi_frag *g, uint32_t *n, uint32_t depth)
{
    if (depth > 1024u) {
        return false;
    }
    for (embi_frag *x = embi_frag_first(g); x != nullptr; x = x->next) {
        uint64_t rv = 0;
        if (x->kind == EMBI_FK_BOX && embi_hashmap_get(&ld->lcf, (uint64_t)(uintptr_t)x, &rv)) {
            const embi_lc_ent *re = &ld->lcv.data[rv - 1];
            if (re->serial != 0 && re->r.frag == x) {
                embi_lc_ref r;
                memset(&r, 0, sizeof r);
                r.frag = x;
                r.ent = (uint32_t)rv;
                r.snap = *x;
                r.xhas = (x->flags & EMBI_FF_EXT) != 0;
                if (r.xhas) {
                    r.xsnap = *embi_frag_ext(x);
                }
                embi_vec_push(&ld->lcref, r);
                (*n)++;
                continue;
            }
        }
        if (x->kind != EMBI_FK_TEXT && !collect_refs(ld, x, n, depth + 1u)) {
            return false;
        }
    }
    return true;
}

void embi_lay_lc_put(embi_lctx *c, embi_box *b, const embi_cs *cs, const embi_lres *out, const embi_lc_mark *m)
{
    embi_lay_doc *ld = c->ld;
    if (m->slot == 0) {
        return;
    }
    uint32_t t0 = m->t0, tn = ld->lct.len - t0;
    embi_frag *f = out->frag;
    uint32_t n1 = cs->excl != nullptr ? cs->excl->rects.len : 0;
    if (!ld->lc_on || f == nullptr || f->box != b || f->kind != EMBI_FK_BOX || f->inl != 0 ||
        (f->flags & EMBI_FF_TABLE) != 0 || n1 != m->nrects0 || ld->lcs.len + tn > LC_STATES_MAX ||
        ld->lcref.len > LC_REFS_MAX) {
        ld->lct.len = t0;
        return; /* no fragment of its own to give back, it added floats to the formatting context, or the run kept enough */
    }
    embi_lc_ent k;
    key_make(c, b, cs, &k);
    uint32_t ei = slot_for(ld, b, &k, cs);
    embi_lc_ent *e = &ld->lcv.data[ei - 1];
    if (e->serial != 0) {
        ent_stop(ld, ei); /* and the trees that reference the layout it held */
        e = &ld->lcv.data[ei - 1];
    }
    /* (a slot that ended was buried then: ent_stop1) */
    e->rhead = 0;
    e->chead = 0;
    e->dhead = 0;
    e->cs = k.cs;
    e->has_excl = k.has_excl;
    e->nrects = k.nrects;
    e->force = k.force;
    e->fw = k.fw;
    e->fh = k.fh;
    e->kh = k.kh;
    if (e->nrects != 0) {
        e->roff = ld->lcr.len;
        for (uint32_t i = 0; i < e->nrects; i++) {
            embi_vec_push(&ld->lcr, cs->excl->rects.data[i]);
        }
    }
    e->r = *out;
    e->snap = *f;
    e->xhas = (f->flags & EMBI_FF_EXT) != 0;
    if (e->xhas) {
        e->xsnap = *embi_frag_ext(f);
    }
    e->pos0 = m->pos0;
    e->pos1 = embi_lay_pos_count(c);
    e->ih_need = c->ih_need - m->ih_need0;
    /* the boxes of the subtree, and its scroll containers */
    e->soff = ld->lcs.len;
    e->goff = ld->lcg.len;
    e->run = ld->lc_run;
    e->xrun = true;
    uint32_t i = 0, gi = 0;
    bool ok = true;
    for (embi_box *x = b; x != nullptr; x = walk_next(b, x)) {
        if (!embi_box_is_text(x)) {
            if (x != b && e->xrun && ld->has_sticky && sticky_below(c, x)) {
                e->xrun = false;
            }
            embi_lc_bs s = {x, (uintptr_t)x->frag | ((x->tflags & EMBI_TF_SPLIT) != 0 ? 1u : 0u)};
            embi_vec_push(&ld->lcs, s);
            i++;
            if (gutter_box(c, x)) {
                if (gi >= tn) {
                    ok = false; /* the subtree changed shape: cannot happen within a run */
                    break;
                }
                embi_lc_gs g = {x, ld->lct.data[t0 + gi], (uint16_t)(x->flags2 & LC_GUT)};
                embi_vec_push(&ld->lcg, g);
                gi++;
            }
        }
    }
    e->sn = i;
    e->gn = gi;
    ld->lct.len = t0;
    /* the fragments of other entries in the tree: walked from f, not entering them */
    e->refoff = ld->lcref.len;
    e->nref = 0;
    uint32_t nref = 0;
    ok = ok && collect_refs(ld, f, &nref, 0);
    e = &ld->lcv.data[ei - 1];
    e->nref = nref;
    if (!ok || gi != tn) {
        e->nref = 0;
        e->r.frag = nullptr; /* (not buried: its references were not all taken) */
        return;
    }
    /* the depth of the write-back (refs_put) */
    uint32_t depth = 1;
    for (uint32_t q = 0; q < nref; q++) {
        const embi_lc_ent *t = &ld->lcv.data[ld->lcref.data[e->refoff + q].ent - 1];
        depth = t->depth + 1u > depth ? t->depth + 1u : depth;
    }
    if (depth > LC_DEPTH_MAX) {
        e->nref = 0;
        e->r.frag = nullptr;
        return;
    }
    e->depth = depth;
    e->serial = ++ld->lc_serial;
    e->used = e->serial;
    for (uint32_t q = 0; q < nref; q++) {
        uint32_t ri = e->refoff + q;
        embi_lc_ref *r = &ld->lcref.data[ri];
        embi_lc_ent *t = &ld->lcv.data[r->ent - 1];
        r->owner = ei;
        r->oserial = e->serial;
        r->rnext = t->rhead;
        t->rhead = ri + 1u;
        if (t->dhead != 0) {
            ref_dirty(ld, ri + 1u); /* the entry it references has dirty references: so has every tree that holds it */
        } else {
            ref_clean(ld, ri + 1u);
        }
    }
    (void)embi_hashmap_put(&ld->lcf, (uint64_t)(uintptr_t)f, ei);
}
