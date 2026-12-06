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
 *     it (position, parent, next sibling, margins, flags) and may set its size without laying it out again (a stretched flex
 *     or grid item whose content does not read its height, the height an absolutely positioned box fills): the fragments a
 *     layout makes for its own content (lines, text runs,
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
 *     included), written back with whether the layout left the box cut into columns (EMBI_TF_SPLIT, which client rects and
 *     embi_lay_restack read), and the gutter flags of its overflow: auto scroll containers (the only boxes whose layout sets
 *     them, gutter_box). The pointers are kept once: a reference whose box was last laid out by the entry it references (the
 *     box still points to the referenced fragment when b's layout ends) gives the pointers of that box's subtree, which are
 *     then what that entry holds (states_put); the entry keeps the pointers of the other boxes of its subtree only. A layout
 *     reaches the boxes below a box only through that box's layout, so nothing else changed them in between. The gutter
 *     flags are kept for the whole subtree (the referenced layout may have started from other flags), and the walks that
 *     find the scroll containers enter only the subtrees that hold one (EMBI_TF_LCGUT, marked when a run starts). The
 *     subtrees of out-of-flow boxes below b are left out: they are placed after the layout of the whole tree (position.c),
 *     so b's layout never reaches them (their pointers are null then and stay so until they are placed), and their own
 *     layouts keep their states. So the entries above a host of out-of-flow boxes do not hold its children
 *     (embi_lay_rebuild_oof).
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
 * above them, are removed by the update (embi_lay_lc_dirty), except when only the out-of-flow children of a host changed
 * (embi_lay_oof_host: the entries of the children that went end, embi_lay_lc_kill_subtree). What a later run finds must
 * be what the layout left, but the final pass of each run changes fragments in place: it moves the relatively positioned
 * ones, appends the out-of-flow boxes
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
#include <math.h>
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
    LC_SIZEFREE = 128u, /* the key leaves out the available width and the containing block's size (size_free) */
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
    bool bs;         /* the box states of the fragment's box subtree are those of the entry ent (states_put) */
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
    /* (what a lookup reads of every entry of the box's chain comes first, in the first cache line) */
    uint32_t run;    /* the run that made it (ld->lc_run) */
    bool xrun;       /* a later run may reuse it (sticky_below) */
    bool oof;        /* an out-of-flow subtree lies below it: a hit does not give its boxes their fragments (states_put) */
    uint32_t kh;     /* a digest of the key (key_make) */
    /* the key */
    embi_cs cs;      /* excl is cleared: has_excl, the rectangles (lcr) and bfc_x, bfc_y stand for it */
    bool has_excl;
    uint32_t nrects, roff;
    uint8_t force;
    float fw, fh;
    /* the result */
    embi_lres r;
    embi_frag snap;  /* the fragment record as the layout left it */
    embi_fext xsnap;
    bool xhas;
    uint32_t pos0, pos1;
    uint32_t ih_need;
    uint32_t soff, sn;   /* the boxes of the subtree that no reference gives (embi_lc_ref.bs), in lcs */
    uint32_t goff, gn;   /* its scroll containers, in lcg */
    uint32_t refoff, nref; /* the references, in lcref */
    uint32_t rhead;  /* the references to it: index + 1 in lcref of the newest (chained by rnext) */
    uint32_t chead;  /* ... those of them that are clean (chained by cnext, cprev) */
    uint32_t dhead;  /* its own dirty references: index + 1 in lcref of the newest (chained by dnext) */
    uint32_t depth;  /* 1 + the depth of the deepest entry it references */
    /* An elastic entry (see elastic_get): its layout holds at other widths of its box (embi_lay_el); ekh is a digest of its
     * key without the widths (0: not elastic), el_x1 the right edge of its children's overflow. */
    uint32_t ekh;
    uint8_t el_mode; /* EMBI_EL_* */
    bool el_rtl;
    float el_lo, el_imn, el_eh, el_ml, el_mr, el_br, el_ox, el_pr, el_x1;
} embi_lc_ent;

/* What a lookup reads of an entry (ld->lck, at the entry's index in lcv): copies of its fields, kept with them (lead_sync). */
typedef struct embi_lc_lead {
    uint32_t kh;     /* embi_lc_ent.kh */
    uint32_t next;   /* .next */
    uint32_t serial; /* .serial */
    uint32_t used;   /* .used */
    uint32_t ekh;    /* .ekh */
} embi_lc_lead;

/* Copies to lck what a lookup reads of entry ei (index + 1). Called after each change of those fields. */
static void lead_sync(embi_lay_doc *ld, uint32_t ei)
{
    const embi_lc_ent *e = &ld->lcv.data[ei - 1];
    ld->lck.data[ei - 1] = (embi_lc_lead){e->kh, e->next, e->serial, e->used, e->ekh};
}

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

static bool g_size_free = true;

void embi_lay_lc_set_size_free(bool on)
{
    g_size_free = on;
}

static bool g_cbh_free = true;

void embi_lay_lc_set_cbh_free(bool on)
{
    g_cbh_free = on;
}

static bool g_elastic = true;

void embi_lay_lc_set_elastic(bool on)
{
    g_elastic = on;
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
    embi_vec_clear(&ld->lck);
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
    ld->lc_oof_skip = false;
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
    embi_lay_chg_keep(ld, f, true); /* what it was, for the record of paint (lchange.c) */
    embi_lc_undo u;
    u.f = f;
    u.ext = true;
    u.xrec = *embi_frag_ext(f);
    embi_vec_push(&ld->ulog, u);
}

void embi_lay_lc_touch(embi_lay_doc *ld, embi_frag *f)
{
    embi_lay_chg_keep(ld, f, false); /* what it was, for the record of paint (lchange.c) */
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
        embi_lay_chg_keep(ld, u->f, u->ext); /* what the last pass left, for the record of paint (lchange.c) */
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

/* A compaction that cannot go on drops the whole cache (counted for the tests). */
static void lc_compact_drop(embi_lay_doc *ld)
{
    ld->lc_compact_drops++;
    embi_lay_lc_drop(ld);
}

/* The ranges an entry holds in the arrays of the cache. */
enum { LC_RS, LC_RG, LC_RREF, LC_RRECT };

static uint32_t *range_off(embi_lc_ent *e, int which, uint32_t *len)
{
    switch (which) {
    case LC_RS:
        *len = e->sn;
        return &e->soff;
    case LC_RG:
        *len = e->gn;
        return &e->goff;
    case LC_RREF:
        *len = e->nref;
        return &e->refoff;
    default:
        *len = e->nrects;
        return &e->roff;
    }
}

static int ord_cmp(const void *a, const void *b)
{
    const uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y ? 1 : 0;
}

/* Moves the ranges of the live entries in one array (data, of items of size sz) down to its start, in the order of their
 * offsets, and returns the length they take (UINT32_MAX: two of them overlap). ord: room for an index per entry; unordered
 * is set when the ranges could not be moved in the order of the entries (a range would be written over before it moved). */
static uint32_t lc_pack(embi_lay_doc *ld, uint64_t *ord, int which, void *data, size_t sz, bool *unordered)
{
    uint32_t m = 0, len = 0, acc = 0;
    for (uint32_t ei = 1; ei <= ld->lcv.len; ei++) {
        embi_lc_ent *e = &ld->lcv.data[ei - 1];
        const uint32_t off = *range_off(e, which, &len);
        if (e->serial != 0 && len != 0) {
            ord[m++] = (uint64_t)off << 32 | ei;
            *unordered |= off < acc; /* (moved in the order of the entries, an earlier one would overwrite it) */
            acc += len;
        }
    }
    SDL_qsort(ord, m, sizeof *ord, ord_cmp);
    uint32_t at = 0;
    for (uint32_t i = 0; i < m; i++) {
        embi_lc_ent *e = &ld->lcv.data[(uint32_t)ord[i] - 1u];
        uint32_t *off = range_off(e, which, &len);
        if (*off < at) {
            return UINT32_MAX; /* (two live ranges overlap: cannot happen, see above) */
        }
        if (*off != at) {
            memmove((char *)data + (size_t)at * sz, (char *)data + (size_t)*off * sz, (size_t)len * sz);
        }
        *off = at;
        at += len;
    }
    return at;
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
    /* The ranges move down in place, each array's in the order of their offsets: an entry's ranges were appended when it
     * was stored, so the live ones do not overlap, and moved in that order each only moves towards the start (the arrays
     * keep their capacity for the next runs). A slot written over gets new ranges at the ends of the arrays, so the order
     * of the offsets need not be the order of the entries. */
    for (uint32_t ei = 1; ei <= n; ei++) {
        embi_lc_ent *e = &ld->lcv.data[ei - 1];
        e->rhead = 0;
        e->chead = 0;
        e->dhead = 0;
        if (e->serial == 0) {
            e->sn = e->gn = e->nref = e->nrects = 0;
            e->soff = e->goff = e->refoff = e->roff = 0;
        }
    }
    uint64_t *ord = embi_calloc(n != 0 ? n : 1u, sizeof *ord);
    if (ord == nullptr) {
        lc_compact_drop(ld);
        return;
    }
    bool unordered = false;
    const uint32_t ls = lc_pack(ld, ord, LC_RS, ld->lcs.data, sizeof ld->lcs.data[0], &unordered);
    const uint32_t lg = lc_pack(ld, ord, LC_RG, ld->lcg.data, sizeof ld->lcg.data[0], &unordered);
    const uint32_t lr = lc_pack(ld, ord, LC_RREF, ld->lcref.data, sizeof ld->lcref.data[0], &unordered);
    const uint32_t lx = lc_pack(ld, ord, LC_RRECT, ld->lcr.data, sizeof ld->lcr.data[0], &unordered);
    embi_free(ord, (size_t)(n != 0 ? n : 1u) * sizeof *ord);
    ld->lc_compact_unordered += unordered ? 1u : 0u;
    if (ls == UINT32_MAX || lg == UINT32_MAX || lr == UINT32_MAX || lx == UINT32_MAX) {
        lc_compact_drop(ld);
        return;
    }
    ld->lcs.len = ls;
    ld->lcg.len = lg;
    ld->lcref.len = lr;
    ld->lcr.len = lx;
    /* The entries that hold a layout move down too (the slots of the others, and the boxes that only they had, go): the box
     * chains and the maps are made again with the new indices, and so are the references' (an entry that holds a serial
     * references only entries that do, ent_stop). */
    uint32_t *nidx = embi_calloc(n != 0 ? n : 1u, sizeof *nidx);
    if (nidx == nullptr) {
        lc_compact_drop(ld);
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
    embi_hashmap_clear(&ld->lcmap);
    embi_hashmap_clear(&ld->lcf);
    uint32_t w = 0;
    for (uint32_t ei = 1; ei <= n && ok; ei++) {
        embi_lc_ent e = ld->lcv.data[ei - 1];
        if (e.serial == 0) {
            continue;
        }
        uint64_t head = 0;
        e.next = embi_hashmap_get(&ld->lcmap, (uint64_t)(uintptr_t)e.box, &head) ? (uint32_t)head : 0u;
        ld->lcv.data[w++] = e;
        (void)embi_hashmap_put(&ld->lcmap, (uint64_t)(uintptr_t)e.box, w);
        if (e.r.frag != nullptr) {
            (void)embi_hashmap_put(&ld->lcf, (uint64_t)(uintptr_t)e.r.frag, w);
        }
    }
    embi_free(nidx, (size_t)(n != 0 ? n : 1u) * sizeof *nidx);
    if (!ok) {
        lc_compact_drop(ld); /* (cannot happen: see above) */
        return;
    }
    ld->lcv.len = w;
    ld->lck.len = w;
    for (uint32_t ei = 1; ei <= w; ei++) {
        lead_sync(ld, ei);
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
    /* the out-of-flow records of the runs no entry indexes any more go (the newest run's stay); the records are in the
     * order of their runs, so each entry finds its run's by a binary search (lcstk holds a flag per run's records) */
    ld->lcstk.len = 0;
    for (uint32_t i = 0; i < ld->lcseg.len; i++) {
        embi_vec_push(&ld->lcstk, i + 1u == ld->lcseg.len ? 1u : 0u);
    }
    if (ld->lcstk.len != ld->lcseg.len) {
        ld->lcstk.len = 0; /* (out of memory: every run's records stay) */
        for (uint32_t i = 0; i < ld->lcseg.len; i++) {
            embi_vec_push(&ld->lcstk, 1u);
        }
    }
    for (uint32_t ei = 1; ei <= n2 && ld->lcstk.len == ld->lcseg.len; ei++) {
        const embi_lc_ent *e = &ld->lcv.data[ei - 1];
        if (e->pos1 <= e->pos0) {
            continue;
        }
        uint32_t lo = 0, hi = ld->lcseg.len;
        while (lo < hi) {
            const uint32_t mid = lo + (hi - lo) / 2u;
            if (ld->lcseg.data[mid].run < e->run) {
                lo = mid + 1u;
            } else {
                hi = mid;
            }
        }
        if (lo < ld->lcseg.len && ld->lcseg.data[lo].run == e->run) {
            ld->lcstk.data[lo] = 1u;
        }
    }
    uint32_t kept = 0;
    for (uint32_t i = 0; i < ld->lcseg.len; i++) {
        struct embi_lc_seg *g = &ld->lcseg.data[i];
        bool need = ld->lcstk.len != ld->lcseg.len || ld->lcstk.data[i] != 0;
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
    ld->lcstk.len = 0;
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
    ld->lc_elastic = 0;
    ld->lc_fit_free = 0;
    ld->lc_run++;
    ld->lc_age[ld->lc_run % LC_AGE_RUNS] = ld->lc_serial; /* the entries this run uses get later serials */
    ld->lc_keep = ld->lc_on; /* what this run caches may serve the next one (embi_lay_lc_end) */
    ld->lc_marked = false;   /* the tree is marked again before this run reads or stores an entry (mark_tree) */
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
    embi_vec_free(&ld->lck);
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
    embi_lay_adopt_free(ld);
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
    out->ents = LC_VBYTES(ld->lcv) + LC_VBYTES(ld->lck);
    out->states = LC_VBYTES(ld->lcs) + LC_VBYTES(ld->lcg);
    out->refs = LC_VBYTES(ld->lcref);
    out->maps = ((size_t)ld->lcmap.cap + ld->lcf.cap) * sizeof(embi_hash_slot) + LC_VBYTES(ld->lcr) + LC_VBYTES(ld->lct) +
                LC_VBYTES(ld->lcstk) + LC_VBYTES(ld->lcgrave) + LC_VBYTES(ld->lcseg) + embi_lay_adopt_bytes(ld);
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

/* As walk_next, without entering x's subtree. */
static embi_box *walk_skip(const embi_box *top, embi_box *x)
{
    while (x != top && x->next == nullptr) {
        x = x->parent;
    }
    return x == top ? nullptr : x->next;
}

/* True when x is below top in the box tree. */
static bool box_below(const embi_box *top, const embi_box *x)
{
    for (const embi_box *p = x->parent; p != nullptr; p = p->parent) {
        if (p == top) {
            return true;
        }
    }
    return false;
}

void embi_lay_lc_chain(const embi_lay_doc *ld, const embi_box *b, uint32_t *len, uint32_t *live)
{
    *len = 0;
    *live = 0;
    uint64_t v = 0;
    if (!embi_hashmap_get(&ld->lcmap, (uint64_t)(uintptr_t)b, &v)) {
        return;
    }
    for (uint32_t ei = (uint32_t)v; ei != 0 && *len <= ld->lcv.len; ei = ld->lcv.data[ei - 1].next) {
        (*len)++;
        *live += ld->lcv.data[ei - 1].serial != 0 ? 1u : 0u;
    }
}

bool embi_lay_lc_consistent(const embi_lay_doc *ld)
{
    if (ld->lck.len != ld->lcv.len) {
        return false;
    }
    for (uint32_t ei = 1; ei <= ld->lcv.len; ei++) {
        const embi_lc_ent *e = &ld->lcv.data[ei - 1];
        const embi_lc_lead *ln = &ld->lck.data[ei - 1];
        if (ln->next != e->next || ln->serial != e->serial ||
            (e->serial != 0 && (ln->kh != e->kh || ln->used != e->used || ln->ekh != e->ekh))) {
            return false; /* (the copies a lookup reads are the entry's) */
        }
        if (e->serial == 0) {
            continue;
        }
        if ((e->sn != 0 && e->soff + e->sn > ld->lcs.len) || (e->gn != 0 && e->goff + e->gn > ld->lcg.len) ||
            (e->nref != 0 && e->refoff + e->nref > ld->lcref.len)) {
            return false;
        }
        for (uint32_t i = 0; i < e->sn; i++) {
            const embi_box *x = ld->lcs.data[e->soff + i].box;
            if (x != e->box && !box_below(e->box, x)) {
                return false;
            }
        }
        for (uint32_t i = 0; i < e->gn; i++) {
            const embi_box *x = ld->lcg.data[e->goff + i].box;
            if (x != e->box && !box_below(e->box, x)) {
                return false;
            }
        }
        for (uint32_t i = 0; i < e->nref; i++) {
            if (ld->lcref.data[e->refoff + i].owner != ei) {
                return false;
            }
        }
    }
    return true;
}

/* EMBER_VERIFY_INCREMENTAL: true when every box state entry ei gives back (states_put) is the box's state now; *n counts
 * them. Just after the entry is stored, the states it gives must be those of every box of its subtree, each once. */
static bool states_hold(const embi_lay_doc *ld, uint32_t ei, uint32_t *n)
{
    const embi_lc_ent *e = &ld->lcv.data[ei - 1];
    const embi_lc_bs *s = &ld->lcs.data[e->soff];
    for (uint32_t i = 0; i < e->sn; i++) {
        if (s[i].box->frag != bs_frag(&s[i]) || ((s[i].box->tflags & EMBI_TF_SPLIT) != 0) != ((s[i].frag & 1u) != 0)) {
            return false;
        }
    }
    *n += e->sn;
    for (uint32_t i = 0; i < e->nref; i++) {
        const embi_lc_ref *r = &ld->lcref.data[e->refoff + i];
        if (r->bs && !states_hold(ld, r->ent, n)) {
            return false;
        }
    }
    return true;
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
    ld->lck.data[ei - 1].serial = 0;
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
    for (uint32_t ei = (uint32_t)v; ei != 0; ei = ld->lck.data[ei - 1].next) {
        if (ld->lck.data[ei - 1].serial != 0) {
            ent_stop(ld, ei);
        }
    }
}

void embi_lay_lc_dirty(embi_lay_doc *ld, const embi_box *b)
{
    embi_lay_adopt_forget_up(ld, b); /* the digests of the children above no longer describe their boxes (adopt.c) */
    if (embi_hashmap_len(&ld->lcmap) == 0) {
        return;
    }
    for (const embi_box *p = b; p != nullptr; p = p->parent) {
        ent_kill(ld, p);
    }
}

void embi_lay_lc_dirty_subtree(embi_lay_doc *ld, const embi_box *b)
{
    if (b != nullptr && embi_hashmap_len(&ld->adopt_fa) != 0) {
        for (embi_box *x = (embi_box *)(uintptr_t)b; x != nullptr; x = walk_next(b, x)) {
            embi_lay_adopt_forget(ld, x);
        }
        embi_lay_adopt_forget_up(ld, b->parent);
    }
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

void embi_lay_lc_kill_subtree(embi_lay_doc *ld, const embi_box *b)
{
    if (b != nullptr && embi_hashmap_len(&ld->adopt_fa) != 0) {
        for (embi_box *x = (embi_box *)(uintptr_t)b; x != nullptr; x = walk_next(b, x)) {
            embi_lay_adopt_forget(ld, x);
        }
    }
    if (embi_hashmap_len(&ld->lcmap) == 0 || b == nullptr) {
        return;
    }
    embi_box *top = (embi_box *)(uintptr_t)b;
    for (embi_box *x = top; x != nullptr; x = walk_next(top, x)) {
        if (!embi_box_is_text(x)) {
            ent_kill(ld, x);
        }
    }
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

/* Marks the boxes of the tree that are gutter boxes or hold one below them (EMBI_TF_LCGUT), once per run: the tree does
 * not change within a run. One walk in pre-order: a box's marks are cleared before any box below it is met, so the marks
 * a gutter box sets on the boxes above it stay. */
static void mark_tree(const embi_lctx *c, embi_lay_doc *ld)
{
    ld->lc_marked = true;
    embi_box *top = ld->root_box;
    for (embi_box *x = top; x != nullptr; x = walk_next(top, x)) {
        x->tflags &= (uint8_t)~(EMBI_TF_LCGUT | EMBI_TF_LCSKIP);
        if ((x->flags & EMBI_BF_SCROLL) != 0 && !embi_box_is_text(x) && gutter_box(c, x)) {
            for (embi_box *p = x; p != nullptr && (p->tflags & EMBI_TF_LCGUT) == 0; p = p->parent) {
                p->tflags |= EMBI_TF_LCGUT;
            }
        }
    }
}

bool embi_lay_gutter_below(const embi_lctx *c, const embi_box *b)
{
    if (!c->ld->lc_marked) {
        mark_tree(c, c->ld);
    }
    return (b->tflags & EMBI_TF_LCGUT) != 0;
}

/* The next box after x, in the order of walk_next, that is marked EMBI_TF_LCGUT (the subtrees of the others hold no gutter
 * box), leaving out the out-of-flow subtrees below top (laid out after, by their own layout). x is top or such a box. */
static embi_box *gut_next(const embi_box *top, embi_box *x)
{
    if (!embi_box_is_text(x)) {
        for (embi_box *k = x->first; k != nullptr; k = k->next) {
            if ((k->tflags & EMBI_TF_LCGUT) != 0 && (k->flags & EMBI_BF_ABSPOS) == 0) {
                return k;
            }
        }
    }
    for (; x != top; x = x->parent) {
        for (embi_box *k = x->next; k != nullptr; k = k->next) {
            if ((k->tflags & EMBI_TF_LCGUT) != 0 && (k->flags & EMBI_BF_ABSPOS) == 0) {
                return k;
            }
        }
    }
    return nullptr;
}

/* The first gutter box of b's subtree in the order of walk_next, then the next ones with gut_box_next. */
static embi_box *gut_box_next(const embi_lctx *c, const embi_box *top, embi_box *x)
{
    for (; x != nullptr; x = gut_next(top, x)) {
        if (!embi_box_is_text(x) && gutter_box(c, x)) {
            return x;
        }
    }
    return nullptr;
}

static embi_box *gut_box_first(const embi_lctx *c, embi_box *b)
{
    return (b->tflags & EMBI_TF_LCGUT) != 0 ? gut_box_next(c, b, b) : nullptr;
}

/* The gutter flags of the scroll containers of b's subtree, pushed on the stack of the layouts in progress (ld->lct) before
 * a layout of b that only measures it, and put back by embi_lay_gut_restore after it: the layout of b that places it then
 * starts from the gutters it starts from when the measuring layout does not run (block.c starts an overflow: auto box with
 * the gutters its last layout needed, and a box whose content fits with a gutter and overflows without one keeps either). */
uint32_t embi_lay_gut_save(const embi_lctx *c, embi_box *b)
{
    embi_lay_doc *ld = c->ld;
    const uint32_t t0 = ld->lct.len;
    if (embi_lay_gutter_below(c, b)) {
        for (embi_box *x = gut_box_first(c, b); x != nullptr; x = gut_box_next(c, b, gut_next(b, x))) {
            embi_vec_push(&ld->lct, (uint16_t)(x->flags2 & LC_GUT));
        }
    }
    return t0;
}

void embi_lay_gut_restore(const embi_lctx *c, embi_box *b, uint32_t t0)
{
    embi_lay_doc *ld = c->ld;
    uint32_t i = t0;
    if (ld->lct.len == t0) {
        return;
    }
    for (embi_box *x = gut_box_first(c, b); x != nullptr && i < ld->lct.len; x = gut_box_next(c, b, gut_next(b, x))) {
        x->flags2 = (uint16_t)((x->flags2 & ~LC_GUT) | ld->lct.data[i++]);
    }
    ld->lct.len = t0;
}

static bool same_bits(float a, float b)
{
    return memcmp(&a, &b, sizeof a) == 0;
}

/* Whether the layout of b at a set width (embi_lctx.force_w) with EMBI_FIT_SHRINK reads neither the available width nor the
 * containing block's size of its constraint space, so that the key leaves them out (a flex or grid item whose container
 * changed width while the item's own size did not). The block layout of such a box reads them only for: its width
 * (block_width returns the set width first); its horizontal margins (not with EMBI_FIT_SHRINK); percentages and calc() in
 * its margins and padding (edges_vary); its height, min-height and max-height when they are not lengths, auto or none
 * (h_vary), and calc-size() (calc_size). Its content gets the sizes of its own content box. A replaced box and a table size
 * themselves from their containing block in other ways, and are left out. */
static bool size_free(const embi_lctx *c, const embi_box *b)
{
    if (!g_size_free || (b->kind != EMBI_BK_BLOCK && b->kind != EMBI_BK_FLEX && b->kind != EMBI_BK_GRID)) {
        return false;
    }
    const embi_lay_ssum *sm = embi_lay_ssum_of(c, (b->flags & EMBI_BF_ANON) != 0 || b->style == nullptr ? c->initial : b->style);
    return !sm->edges_vary && !sm->h_vary && !sm->calc_size;
}

/* Whether the layout of b with cs reads nothing of the containing block's height, so that the key leaves it out (a block of
 * a set height, or of an auto one, laid out under a containing block whose height changes: the measuring and final layouts of
 * a column of flex items give it several). The block layout reads it for: its height, min-height and max-height when they
 * are not lengths, auto or none (h_vary), and calc-size() (calc_size); the percentage basis of its intrinsic sizes, which it
 * asks for only when it is sized to fit (EMBI_FIT_SHRINK), is a table or a button, or has an intrinsic keyword in a size
 * property or an aspect-ratio (incr_dep); and nothing else: its children's containing block height is its own height or
 * none, and its out-of-flow descendants are laid out in their own containing blocks. Flex, grid, table and replaced boxes
 * read it in other ways, and are left out. (The fit is in the key, and b's style is the same for every entry of b, so all
 * the entries of b under one fit leave the height out, or none does.) */
static bool cbh_free(const embi_lctx *c, const embi_box *b, const embi_cs *cs)
{
    if (!g_cbh_free || b->kind != EMBI_BK_BLOCK || cs->fit != EMBI_FIT_FILL || embi_lay_is_table(b) ||
        (b->flags & EMBI_BF_REPLACED) != 0 || (b->flags2 & (EMBI_BF2_BUTTON | EMBI_BF2_CONTROL)) != 0) {
        return false;
    }
    const embi_lay_ssum *sm = embi_lay_ssum_of(c, (b->flags & EMBI_BF_ANON) != 0 || b->style == nullptr ? c->initial : b->style);
    return !sm->h_vary && !sm->calc_size && !sm->incr_dep;
}

/* The key of the layout of b with cs in the context c, in k (the rectangles are compared from cs). */
static void key_make(const embi_lctx *c, const embi_box *b, const embi_cs *cs, embi_lc_ent *k)
{
    memset(&k->cs, 0, sizeof k->cs);
    k->cs.avail_w = cs->avail_w;
    k->cs.cb_w = cs->cb_w;
    k->cs.cb_h = cs->cb_h;
    if (cbh_free(c, b, cs)) {
        k->cs.cb_h = 0.0f; /* not read: see cbh_free */
        c->ld->lc_cbh_keys++;
    }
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
        if (c->force_wset && cs->fit == EMBI_FIT_SHRINK && size_free(c, b)) {
            k->cs.avail_w = 0.0f; /* not read: see size_free */
            k->cs.cb_w = 0.0f;
            k->cs.cb_h = 0.0f;
            k->force |= LC_SIZEFREE;
        }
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
    return k->nrects == 0 || embi_excl_rects_same(&ld->lcr.data[e->roff], cs->excl->rects.data, k->nrects);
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

/* The fragment pointers of the boxes of entry ei's subtree, as its layout left them: its own states, and those of the
 * entries its references with bs give (their serials hold, ent_stop, so their states are there). */
static void states_put(embi_lay_doc *ld, uint32_t ei)
{
    const embi_lc_ent *e = &ld->lcv.data[ei - 1];
    const embi_lc_bs *s = &ld->lcs.data[e->soff];
    for (uint32_t i = 0; i < e->sn; i++) {
        s[i].box->frag = bs_frag(&s[i]);
        s[i].box->tflags = (uint8_t)((s[i].box->tflags & ~EMBI_TF_SPLIT) | ((s[i].frag & 1u) != 0 ? EMBI_TF_SPLIT : 0u));
    }
    for (uint32_t i = 0; i < e->nref; i++) {
        const embi_lc_ref *r = &ld->lcref.data[e->refoff + i];
        if (r->bs) {
            states_put(ld, r->ent); /* (the depth is bounded: LC_DEPTH_MAX) */
        }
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

/* EMBER_VERIFY_INCREMENTAL, after a lookup found nothing in the chain of entries from head: true when the chain, read in full
 * entry by entry as before the digests of lck, gives nothing back either (the digests skipped only entries of other keys). */
static bool lead_miss_holds(embi_lay_doc *ld, uint32_t head, const embi_lc_ent *k, const embi_cs *cs)
{
    for (uint32_t ei = head; ei != 0; ei = ld->lcv.data[ei - 1].next) {
        const embi_lc_ent *e = &ld->lcv.data[ei - 1];
        if (e->serial == 0 || (e->run != ld->lc_run && !e->xrun) || !key_same(ld, e, k, cs)) {
            continue;
        }
        if (e->run != ld->lc_run && e->pos1 > e->pos0) {
            const struct embi_lc_seg *seg = seg_of(ld, e->run);
            if (seg == nullptr || seg->n < e->pos1) {
                return true; /* (the lookup stops there) */
            }
        }
        bool same = true;
        for (uint32_t i = 0; i < e->gn && same; i++) {
            const embi_lc_gs *g = &ld->lcg.data[e->goff + i];
            same = (g->box->flags2 & LC_GUT) == g->g0;
        }
        if (same) {
            return false;
        }
    }
    return true;
}

/* Whether entry e can be given back now: -1 when the out-of-flow records it made are no longer kept (the lookup stops), 0
 * when the scroll containers below do not start from the gutters its layout started from, else 1, with *seg the earlier
 * run that keeps its records when it needs them. */
static int ent_ready(embi_lay_doc *ld, const embi_lc_ent *e, struct embi_lc_seg **seg)
{
    *seg = nullptr;
    if (e->run != ld->lc_run && e->pos1 > e->pos0) {
        *seg = seg_of(ld, e->run);
        if (*seg == nullptr || (*seg)->n < e->pos1) {
            return -1; /* the records it made are no longer kept */
        }
    }
    /* the gutters the scroll containers below start from must be the ones the cached layout started from */
    const embi_lc_gs *g = e->gn > 0 ? &ld->lcg.data[e->goff] : nullptr; /* (none kept: the store may be empty) */
    for (uint32_t i = 0; i < e->gn; i++) {
        if ((g[i].box->flags2 & LC_GUT) != g[i].g0) {
            return 0; /* (another entry of the key may have started from these gutters: slot_for) */
        }
    }
    return 1;
}

/* A hit of entry ei (ent_ready gave seg): the tree, the box states, the gutters and the out-of-flow records of its layout. */
static void ent_give(embi_lctx *c, embi_box *b, uint32_t ei, struct embi_lc_seg *seg, embi_lres *out, bool clear)
{
    embi_lay_doc *ld = c->ld;
    embi_lc_ent *e = &ld->lcv.data[ei - 1];
    if (clear && e->oof) {
        embi_lay_clear_frags(c, b); /* the boxes states_put gives no fragment to (the rest it overwrites) */
    }
    refs_put(ld, ei); /* (the entries it references hold their serials: ent_stop) */
    if (embi_incr_verify_mode() != 0 && !tree_holds(ld, ei)) {
        embi_incr_verify_fail("layout cache: a fragment tree given back does not hold the records of its layout");
    }
    states_put(ld, ei);
    e = &ld->lcv.data[ei - 1];
    const embi_lc_gs *g = e->gn > 0 ? &ld->lcg.data[e->goff] : nullptr;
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
    ld->lck.data[ei - 1].used = e->used;
    ld->lc_hits++;
    ld->lc_xhits += xr ? 1u : 0u;
}

/* The elastic entries. A flex container whose content is a single row of inflexible items packed at its start, none of
 * which reads the container's size, and that the row does not shrink, places its items alike at every content width above
 * the outer size of the items, lo (flex.c el_content; the cross sizes do not read the width either). Its own layout reads
 * its constraint space's widths only for its width when that is the fill width of an auto width with no limits, or its
 * set width (block.c block_pass: no percentages, calc() or container units in its sizes and edges, no aspect ratio,
 * scrollbars, multicol, containment of its size or line clamp, and no out-of-flow box below, whose containing block it
 * could be). So when the lookup of such a box misses, an entry whose key differs only in the available width, the
 * containing block's width and the set width is given back when the new content width is above its lo: its tree as its
 * layout left it, with the box's own width and the right edge of its overflow made again for the new width as block_pass
 * makes them (the items, their fragments and the box's height are the same). The fill width gives the same margins too,
 * or the entry is not used. The change record (lchange.c) takes the box as laid out, which is what it is in effect: a
 * fragment with the layout of the box at the new width, the fragments below it given back as they were. */
static uint32_t key_ekh(const embi_lc_ent *k)
{
    const float fv[6] = {k->cs.cb_h, k->cs.bfc_x, k->cs.bfc_y, k->cs.ml_ovr, k->cs.mr_ovr, k->fh};
    uint32_t h = 2166136261u ^ ((uint32_t)k->cs.fit | (uint32_t)k->has_excl << 8 | (uint32_t)k->cs.mg_ovr << 9 |
                                (uint32_t)k->force << 10 | k->nrects << 18);
    for (int i = 0; i < 6; i++) {
        uint32_t u;
        memcpy(&u, &fv[i], sizeof u);
        h = (h ^ u) * 16777619u;
        h ^= h >> 15;
    }
    return h | 1u; /* (0: not elastic) */
}

/* key_same, less the widths an elastic entry does not read (avail_w, cb_w, fw). */
static bool key_same_el(const embi_lay_doc *ld, const embi_lc_ent *e, const embi_lc_ent *k, const embi_cs *cs)
{
    const embi_cs *a = &e->cs, *b = &k->cs;
    if (e->has_excl != k->has_excl || e->nrects != k->nrects || e->force != k->force || !same_bits(e->fh, k->fh) ||
        !same_bits(a->cb_h, b->cb_h) || a->fit != b->fit || a->mg_ovr != b->mg_ovr || !same_bits(a->ml_ovr, b->ml_ovr) ||
        !same_bits(a->mr_ovr, b->mr_ovr) || !same_bits(a->bfc_x, b->bfc_x) || !same_bits(a->bfc_y, b->bfc_y)) {
        return false;
    }
    return k->nrects == 0 || embi_excl_rects_same(&ld->lcr.data[e->roff], cs->excl->rects.data, k->nrects);
}

bool embi_lay_lc_el_item(const embi_lctx *c, const embi_box *k)
{
    if ((k->kind != EMBI_BK_BLOCK && k->kind != EMBI_BK_FLEX && k->kind != EMBI_BK_GRID) || (k->flags & EMBI_BF_REPLACED) != 0 ||
        k->tr != EMBI_TR_NONE || embi_lay_is_table(k)) {
        return false;
    }
    const embi_lay_ssum *sm = embi_lay_ssum_of(c, (k->flags & EMBI_BF_ANON) != 0 || k->style == nullptr ? c->initial : k->style);
    return !sm->edges_vary && !sm->h_vary && !sm->calc_size && !sm->w_vary && !sm->fb_vary && !sm->incr_dep;
}

/* The right edge of the overflow the children of f give it (embi_lay_ov_add_child), -infinity for none. */
static float el_children_x1(const embi_frag *f)
{
    float x1 = -INFINITY;
    for (const embi_frag *k = embi_frag_first(f); k != nullptr; k = k->next) {
        float v = k->x + k->w;
        if (k->kind != EMBI_FK_TEXT && (k->flags & (EMBI_FF_SCROLL | EMBI_FF_CLIP)) == 0) {
            float co[4];
            embi_frag_ov(k, co);
            v = fmaxf(v, k->x + co[2]);
        }
        x1 = fmaxf(x1, v);
    }
    return x1;
}

/* After an exact miss of b with key k: an elastic entry of b for the new width, given back (true) or none. */
static bool elastic_get(embi_lctx *c, embi_box *b, const embi_cs *cs, uint32_t head, const embi_lc_ent *k, embi_lres *out,
                        bool clear)
{
    embi_lay_doc *ld = c->ld;
    const uint32_t ekh = key_ekh(k);
    for (uint32_t ei = head; ei != 0; ei = ld->lck.data[ei - 1].next) {
        const embi_lc_lead *ln = &ld->lck.data[ei - 1];
        if (ln->serial == 0 || ln->ekh != ekh) {
            continue;
        }
        const embi_lc_ent *e = &ld->lcv.data[ei - 1];
        if ((e->run != ld->lc_run && !e->xrun) || !key_same_el(ld, e, k, cs)) {
            continue;
        }
        if (e->el_mode != EMBI_EL_FIT && (e->oof || e->pos1 != e->pos0)) {
            continue; /* (an out-of-flow box below whose containing block may be the box: its width changes) */
        }
        float cw, ml = e->el_ml, mr = e->el_mr;
        if (e->el_mode == EMBI_EL_FIT) {
            /* the max-content width still fits (block_width): the same layout */
            float fit = cs->avail_w - e->el_eh - ml - mr;
            fit = fit < e->el_imn ? e->el_imn : fit;
            struct embi_lc_seg *seg = nullptr;
            if (fit < e->el_lo || ent_ready(ld, e, &seg) != 1) {
                continue;
            }
            ent_give(c, b, ei, seg, out, clear);
            ld->lc_fit_free++;
            return true;
        }
        if (e->el_mode == EMBI_EL_FILL) {
            cw = cs->avail_w - e->el_eh - ml - mr; /* (block_width) */
            cw = cw > 0 ? cw : 0;
            embi_lay_hmargins(cs->avail_w, cw + e->el_eh, &ml, &mr, e->el_rtl);
            if (!same_bits(ml, e->r.ml) || !same_bits(mr, e->r.mr)) {
                continue;
            }
        } else {
            cw = c->force_w - e->el_eh;
            cw = cw > 0 ? cw : 0;
        }
        if (!(e->el_lo < cw) || !isfinite(cw)) {
            continue;
        }
        struct embi_lc_seg *seg = nullptr;
        if (ent_ready(ld, e, &seg) != 1) {
            continue;
        }
        ent_give(c, b, ei, seg, out, clear);
        e = &ld->lcv.data[ei - 1];
        /* the box's width and the right edge of its overflow, as block_pass makes them (the rest is the layout's) */
        embi_frag *f = e->r.frag;
        f->w = cw + e->el_eh;
        float x1 = f->w - e->el_br;
        x1 = e->el_x1 > x1 ? e->el_x1 : x1;
        const float pe = e->el_ox + cw + e->el_pr;
        f->ov[2] = pe > x1 ? pe : x1;
        /* The box has the layout a layout at the new width makes: it is recorded as laid out (lchange.c), as it would have
         * been, its children being what the cache gives back. */
        embi_lay_chg_laid(ld, b);
        ld->lc_elastic++;
        return true;
    }
    return false;
}

bool embi_lay_lc_get(embi_lctx *c, embi_box *b, const embi_cs *cs, embi_lres *out, embi_lc_mark *m, bool clear)
{
    embi_lay_doc *ld = c->ld;
    memset(m, 0, sizeof *m);
    if (!ld->lc_on || embi_box_is_text(b) || !cacheable(c, b, cs)) {
        return false;
    }
    if (!ld->lc_marked) {
        mark_tree(c, ld);
    }
    uint64_t v = 0;
    if (embi_hashmap_get(&ld->lcmap, (uint64_t)(uintptr_t)b, &v)) {
        embi_lc_ent k;
        key_make(c, b, cs, &k);
        for (uint32_t ei = (uint32_t)v; ei != 0; ei = ld->lck.data[ei - 1].next) {
            const embi_lc_lead *ln = &ld->lck.data[ei - 1];
            ld->lc_lead_steps++;
            if (ln->serial == 0 || ln->kh != k.kh) {
                continue; /* (equal keys have equal digests) */
            }
            ld->lc_lead_full++;
            const embi_lc_ent *e = &ld->lcv.data[ei - 1];
            if ((e->run != ld->lc_run && !e->xrun) || !key_same(ld, e, &k, cs)) {
                continue;
            }
            struct embi_lc_seg *seg = nullptr;
            const int ready = ent_ready(ld, e, &seg);
            if (ready < 0) {
                break;
            }
            if (ready == 0) {
                continue;
            }
            ent_give(c, b, ei, seg, out, clear);
            return true;
        }
        if (embi_incr_verify_mode() != 0 && !lead_miss_holds(ld, (uint32_t)v, &k, cs)) {
            embi_incr_verify_fail("layout cache: a lookup by the entries' digests missed an entry whose key is the box's");
        }
        if (g_elastic && (b->kind == EMBI_BK_FLEX || b->kind == EMBI_BK_BLOCK || b->kind == EMBI_BK_GRID) && !ld->has_sticky &&
            elastic_get(c, b, cs, (uint32_t)v, &k, out, clear)) {
            return true;
        }
    }
    /* a miss: the box is laid out, and an entry is written when that ends */
    m->slot = 1;
    m->pos0 = embi_lay_pos_count(c);
    m->nrects0 = cs->excl != nullptr ? cs->excl->rects.len : 0;
    m->ih_need0 = c->ih_need;
    m->t0 = ld->lct.len;
    for (embi_box *x = gut_box_first(c, b); x != nullptr; x = gut_box_next(c, b, gut_next(b, x))) {
        embi_vec_push(&ld->lct, (uint16_t)(x->flags2 & LC_GUT));
    }
    ld->lc_misses++;
    return false;
}

/* True when entry e's layout started from the gutters g0[0..n) (the flags of the scroll containers of the subtree, in the
 * order of gut_box_first). */
static bool gut_same(const embi_lay_doc *ld, const embi_lc_ent *e, const uint16_t *g0, uint32_t n)
{
    if (e->gn != n) {
        return false;
    }
    const embi_lc_gs *g = &ld->lcg.data[e->goff];
    for (uint32_t i = 0; i < n; i++) {
        if (g[i].g0 != g0[i]) {
            return false;
        }
    }
    return true;
}

/* The slot for the layout of b with key k that started from the gutters g0[0..n): the entry with the same key and the same
 * gutters, else a new one while the box has fewer than LC_SLOTS, else the least recently used. Returns index + 1. A box
 * whose scroll containers below start its layouts of one key from other gutters at different points of a run (a measuring
 * layout before and after the final one) keeps an entry for each. */
static uint32_t slot_for(embi_lay_doc *ld, const embi_box *b, const embi_lc_ent *k, const embi_cs *cs, const uint16_t *g0,
                         uint32_t n0)
{
    uint64_t v = 0;
    uint32_t n = 0, lru = 0, last = 0;
    if (embi_hashmap_get(&ld->lcmap, (uint64_t)(uintptr_t)b, &v)) {
        for (uint32_t ei = (uint32_t)v; ei != 0; ei = ld->lck.data[ei - 1].next) {
            const embi_lc_lead *ln = &ld->lck.data[ei - 1];
            ld->lc_lead_steps++;
            if (ln->serial == 0 || ln->kh != k->kh) {
                continue;
            }
            ld->lc_lead_full++;
            const embi_lc_ent *e = &ld->lcv.data[ei - 1];
            if (key_same(ld, e, k, cs) && gut_same(ld, e, g0, n0)) {
                return ei; /* the same key and gutters: written over */
            }
        }
        for (uint32_t ei = (uint32_t)v; ei != 0; ei = ld->lck.data[ei - 1].next) {
            const embi_lc_lead *ln = &ld->lck.data[ei - 1];
            if (ln->serial == 0) {
                return ei;
            }
            if (lru == 0 || ln->used < ld->lck.data[lru - 1].used) {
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
    const embi_lc_lead zl = {0, 0, 0, 0, 0};
    embi_vec_push(&ld->lck, zl);
    uint32_t ni = ld->lcv.len;
    if (last != 0) {
        ld->lcv.data[last - 1].next = ni;
        ld->lck.data[last - 1].next = ni;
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
    uint32_t ei = slot_for(ld, b, &k, cs, tn != 0 ? &ld->lct.data[t0] : nullptr, tn);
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
    e->ekh = 0;
    if (c->el.box == b && g_elastic) {
        /* an elastic entry (elastic_get) */
        e->ekh = key_ekh(&k);
        e->el_mode = c->el.mode;
        e->el_rtl = c->el.cb_rtl;
        e->el_lo = c->el.lo;
        e->el_imn = c->el.imn;
        e->el_eh = c->el.eh;
        e->el_ml = c->el.ml;
        e->el_mr = c->el.mr;
        e->el_br = c->el.br;
        e->el_ox = c->el.ox;
        e->el_pr = c->el.pr;
        e->el_x1 = el_children_x1(f);
    }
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
    e->soff = ld->lcs.len;
    e->goff = ld->lcg.len;
    e->run = ld->lc_run;
    e->xrun = true;
    /* the fragments of other entries in the tree: walked from f, not entering them */
    e->refoff = ld->lcref.len;
    e->nref = 0;
    uint32_t nref = 0;
    bool ok = collect_refs(ld, f, &nref, 0);
    e = &ld->lcv.data[ei - 1];
    e->nref = nref;
    /* The references whose box was last laid out by the entry they reference give the states of that box's subtree. */
    bool oof = false;
    for (uint32_t q = 0; q < nref && ok; q++) {
        embi_lc_ref *r = &ld->lcref.data[e->refoff + q];
        embi_box *rb = r->frag->box;
        r->bs = rb != nullptr && rb != b && rb->frag == r->frag && (rb->tflags & EMBI_TF_LCSKIP) == 0 && box_below(b, rb);
        if (r->bs) {
            oof = oof || ld->lcv.data[r->ent - 1].oof;
            rb->tflags |= EMBI_TF_LCSKIP;
            if (!ld->lcv.data[r->ent - 1].xrun || (ld->has_sticky && sticky_below(c, rb))) {
                e->xrun = false;
            }
        }
    }
    /* the boxes of the subtree that no reference gives */
    uint32_t i = 0;
    for (embi_box *x = b; x != nullptr;) {
        if (x != b && (x->tflags & EMBI_TF_LCSKIP) != 0) {
            x = walk_skip(b, x);
            continue;
        }
        if (x != b && (x->flags & EMBI_BF_ABSPOS) != 0) {
            oof = true;
            x = walk_skip(b, x); /* placed after the layout (position.c): its subtree has no fragment here */
            continue;
        }
        if (!embi_box_is_text(x)) {
            if (x != b && e->xrun && ld->has_sticky && sticky_below(c, x)) {
                e->xrun = false;
            }
            embi_lc_bs s = {x, (uintptr_t)x->frag | ((x->tflags & EMBI_TF_SPLIT) != 0 ? 1u : 0u)};
            embi_vec_push(&ld->lcs, s);
            i++;
        }
        x = walk_next(b, x);
    }
    e = &ld->lcv.data[ei - 1];
    for (uint32_t q = 0; q < nref; q++) {
        const embi_lc_ref *r = &ld->lcref.data[e->refoff + q];
        if (r->bs) {
            r->frag->box->tflags &= (uint8_t)~EMBI_TF_LCSKIP;
        }
    }
    e->sn = i;
    /* the scroll containers of the subtree: all of them (a referenced layout may have started from other gutters) */
    uint32_t gi = 0;
    for (embi_box *x = gut_box_first(c, b); x != nullptr && ok; x = gut_box_next(c, b, gut_next(b, x))) {
        if (gi >= tn) {
            ok = false; /* the subtree changed shape: cannot happen within a run */
            break;
        }
        embi_lc_gs g = {x, ld->lct.data[t0 + gi], (uint16_t)(x->flags2 & LC_GUT)};
        embi_vec_push(&ld->lcg, g);
        gi++;
    }
    e = &ld->lcv.data[ei - 1];
    e->gn = gi;
    e->oof = oof;
    ld->lct.len = t0;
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
    lead_sync(ld, ei);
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
    if (embi_incr_verify_mode() != 0) {
        uint32_t held = 0, boxes = 0;
        for (embi_box *x = b; x != nullptr;) {
            if (x != b && (x->flags & EMBI_BF_ABSPOS) != 0) {
                x = walk_skip(b, x);
                continue;
            }
            boxes += embi_box_is_text(x) ? 0u : 1u;
            x = walk_next(b, x);
        }
        if (!states_hold(ld, ei, &held) || held != boxes) {
            embi_incr_verify_fail("layout cache: the box states an entry gives back are not those its layout left");
        }
    }
}
