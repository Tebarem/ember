/*
 * Incremental display list (W6b): after an update that changed only paint properties (the
 * layout kept its fragments, EMBI_LU_PAINT) the stacking contexts that hold the changed elements are built again and
 * spliced into the previous list; the rest of the list is reused as it is.
 *
 * The cache keeps a master list with, for each stacking context, what paint_ctx was called with (paint_int.h
 * embi_pctx_rec). A context is built again into a scratch list that shares the master's tables (clips, transforms, stops,
 * runs, urls: they only grow, an item names an entry by index) and has its own items and contexts, which then replace the
 * context's range: the items after it move, the layer links and the context table are adjusted. The tables are only
 * appended to, so the unreferenced entries of the replaced range stay until the next full build (which comes when the
 * tables have doubled).
 *
 * Below the contexts there is a finer grain. The build records, for each call of the painter of a box or of a text
 * fragment, the items it emitted and the state the call was made with (paint_int.h embi_prec; the records are in paint order,
 * parallel to the items). An element whose paint changed (embi_layout_paint_dirty), or a form control whose state or caret
 * changed, is painted again alone: its calls are repeated into a scratch list over the master's tables and compared with the
 * items they made. What did not change is kept (a prefix and a suffix of each call's items are matched), the rest replaces the
 * range in place, or splices it in when the count changed; the contexts, layer links and records after it move. The same edit is
 * made on the list that was handed out last when the caller passes it (embi_paint_document_patch), so a hover or a caret blink
 * touches a handful of items instead of copying and comparing the whole list, and the damage is the bounds of the items replaced
 * and of the ones that replace them. What cannot be repeated alone (an element that makes a stacking context or sets text decorations, a table part,
 * one inside a group, a control painted without a record, one whose call now makes other kinds of items) goes to the context
 * rebuild. A scroll container is repeated like any box: what it paints outside its clip is in its record.
 *
 * Anything this cannot do exactly falls back to a full build of the list: a layout that rebuilt its fragments (the
 * serial of embi_layout_paint_dirty), too many dirty elements, the root or body among them (the canvas background), a
 * context that turns empty or non-empty (the layers of its ancestors depend on it). The text of form controls is shaped once
 * and kept by the cache (embi_ctlc), so a list does not own runs. With EMBER_VERIFY_INCREMENTAL every list is compared with a
 * full build (embi_dl_equal).
 */
#include "paint/paint_int.h"
#include "paint/damage.h"
#include "paint/layer.h"
#include "paint/scroll.h"

#include <SDL3/SDL_stdinc.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

/* One edit of the master (and of the list handed out): the items [pos, pos + old_n) of record rec become the new_n items at
 * off in the cache's patch items. */
typedef struct patch_op {
    uint32_t rec, pos, old_n, new_n, off;
    uint8_t flags; /* the record's control flags after the edit (written when the edit is applied) */
} patch_op;
typedef struct rect4 {
    float r[4];
} rect4;

/* The lengths of the tables that an item names an entry of by index. */
typedef struct tlens {
    uint32_t clips, xforms, stops, shadows, runs, urls, urltext, paths;
    uint32_t scrolls, planes, fx, cpaths, curves; /* the tables of the groups a repeat must not make: they are cut back too */
    bool scroll_rigid;
    uint32_t fx_items;
} tlens;

typedef EMBI_VEC(uint32_t) u32_vec;

enum { T_XF, T_CLIP, T_STOP, T_RUN, T_SHADOW, T_SCROLL, T_COUNT };

/* The entries a build made in one table: [nlo, nhi) now, and where they go (or where the context's last build made them),
 * from olo on. */
typedef struct tshift {
    uint32_t nlo, nhi, olo;
} tshift;

/* rebuild_batch: one of the dirty contexts built again in the same pass, and what it covers in the list before, in the scratch
 * the pass builds into, and in the list after. */
typedef struct bunit {
    uint32_t ci, sub_end, i0, i1, r0, r1; /* the list before: its contexts, items and records */
    uint32_t si0, si1, sc0, sc1, sr0, sr1; /* the scratch: what its build made */
    uint32_t ni0, nci;                     /* the list after: its first item and its first context */
    int64_t di, dc;                        /* the items and contexts it and the units before it added (fewer when negative) */
    tshift sh[T_COUNT];                    /* the entries it made in the tables, and where they go */
    uint8_t nbv;                           /* the bounds of what it paints now, as embi_pctx_rec keeps them */
    float nb[4];
    /* what it is: a context built again (U_CTX), a context that went (U_WENT: its box is painted as a unit of the context
     * around it, the first nph contexts of its scratch stand for that context), or one that came (U_CAME: the run its box
     * painted in the context around it is built as a context) */
    uint8_t kind, nph;
    uint8_t grp, unsnap;                   /* the state of the walk around it */
    const embi_frag *f;                    /* its box, at kx, ky under the transform xf and the clip clip of its parent */
    const embi_element *el;                /* the element of f (whose table ranges are its home) */
    float kx, ky;
    uint32_t xf, clip;
    uint32_t pc, npc;                      /* the context around it, in the list before and after */
} bunit;

enum { U_CTX = 0, U_WENT = 1, U_CAME = 2 };

/* The entries of the tables that the subtree of one element owns alone: what it made when it was built last, and what its
 * builds before left unnamed. When the element starts or stops being a stacking context, or a build of it makes another number
 * of entries, it writes them there again instead of adding to the tables, which otherwise grow with every such frame until a
 * full build. No other build writes over a home: a context built again whose old entries hold the home of an element outside
 * its subtree adds its entries after the tables instead (home_free). The homes go with every full build. */
typedef struct home {
    const void *el;
    uint32_t lo[T_COUNT], hi[T_COUNT];
} home;

static bool ctx_bounds(struct embi_paint_cache *c, float scale, uint32_t k, float out[4]);
static bool ctx_bounds_in(struct embi_paint_cache *c, const embi_dl *d, float scale, uint32_t k, float out[4]);
static bool dl_ctx_bounds(const embi_dl *m, float scale, uint32_t k, float out[4]);
static bool items_bounds(const embi_dl *m, float scale, uint32_t first, uint32_t end, float out[4]);
static void forget_bounds_up(struct embi_paint_cache *c, uint32_t k);
static void forget_bounds_all(struct embi_paint_cache *c);
static void verify_bounds(const struct embi_paint_cache *c, float scale);
/* A transform entry that an animation moved, with the matrix it had. */
typedef struct anim_undo {
    uint32_t xf;
    float m[6];
} anim_undo;

struct embi_paint_cache {
    embi_dl master;
    bool valid;
    embi_pctx_vec rec;
    embi_prec_vec prec;        /* the painter calls, in paint order */
    bool idx_valid;            /* emap and ctl_ids describe prec */
    embi_hashmap emap;         /* element -> 1 + the index of its last record (the others by embi_prec.next) */
    u32_vec ctl_ids; /* the records of form controls */
    embi_hashmap cmap;         /* element -> 1 + its stacking context (UINT32_MAX: it has several) */
    u32_vec crec;              /* context -> the index of its marker record (UINT32_MAX: none) */
    bool layers_valid;
    u32_vec layer_pos; /* the items of the master that are layer markers */
    embi_hashmap unrec;        /* elements that have a part not recorded (inside a group, a table part, hidden) */
    const embi_document *doc;
    uint64_t serial;
    uint64_t run_epoch;
    uint64_t scroll_epoch;     /* the layout's scroll epoch the offsets of the master are those of (embi_layout_scroll_epoch) */
    uint64_t gen;              /* moves with every change of the master that the handed-out list does not have */
    const embi_dl *sync_list;  /* the list the cache last filled, and the gen it has */
    uint64_t sync_gen;
    uint32_t sync_len;         /* the items of the master when it filled it */
    bool dmg_ok;               /* the last embi_paint_document_incr was incremental from the list sync_list was: pdmg is its damage */
    const embi_dl *dmg_prev;   /* ... and that list */
    uint32_t base_clips, base_xforms, base_stops, base_runs, base_urls, base_shadows, base_paths, base_scrolls;
    float cfg_vw, cfg_vh, cfg_scale;  /* scroll60: what the master was built for */
    uint32_t cfg_focus;
    bool painted;                     /* the last call produced a list for c->doc at c->serial (also when the master is not kept) */
    uint32_t rebuilt;     /* contexts rebuilt by the last call */
    bool last_incr;
    bool last_patch;      /* the last call changed the master by patches only */
    uint32_t last_patch_items; /* the items the last call's patches replaced */
    uint64_t n_full, n_incr, n_patch;
    uint32_t info_mode;   /* embi_paint_info: how the list was made, and why the cheaper ways were refused (kept until taken) */
    uint32_t info_why;
    uint32_t info_rebuilt, info_items;
    uint64_t n_color_skips; /* box records a change of color alone did not repeat */
    embi_hashmap ctxmap;  /* fragment -> context index */
    embi_hashmap dirty;   /* element -> 1 */
    embi_hashmap seen;    /* element -> 1: the targets of a patch */
    embi_hashmap lite;    /* element -> 1: a target whose change only touches what its own records paint (colors, a moved matrix);
                           * with bit 1 set, the only property that changed is color */
    EMBI_VEC(const embi_element *) targets;
    int touch;            /* EMBI_TOUCH_*: controls to paint again at the next call */
    embi_pscratch sc;     /* the scratch of the walk, kept between builds */
    embi_ctlc *ctlc;
    /* scratch kept between calls (nothing is allocated per frame once they have grown) */
    typeof(((embi_dl *)nullptr)->items) s_items;
    typeof(((embi_dl *)nullptr)->ctxs) s_ctxs;
    embi_pctx_vec s_rec;
    embi_prec_vec s_prec;
    EMBI_VEC(float) off;
    u32_vec todo;
    u32_vec w_stack, w_found;
    EMBI_VEC(patch_op) ops;
    EMBI_VEC(embi_ditem) pitems;
    EMBI_VEC(rect4) pdmg;
    EMBI_VEC(embi_ditem) old_copy;
    EMBI_VEC(anim_undo) a_undo;   /* the transform entries an animation moved: what to put back */
    u32_vec a_top, a_set;         /* the contexts an animation update moves (outermost first) and those it names */
    EMBI_VEC(embi_element *) a_els; /* the targets of an animation update: the dirty elements and the boxes a moved matrix re-snaps */
    EMBI_VEC(uint8_t) a_lite;       /* parallel to a_els: the colors-only value of embi_layout_paint_dirty_colors */
    EMBI_VEC(rect4) a_pre;          /* what the moved contexts covered before the update */
    u32_vec grp_delta;              /* plan_record: pairs (context, items added) of the opacity groups the planned edits resize */
    u32_vec grp_save;               /* plan_element: grp_delta before the element's records, put back when one cannot be planned */
    uint32_t splices;               /* rebuild_ctx: the contexts that came out another size and were spliced in */
    bool whole;                     /* rebuild_dirty built the whole list (its damage is still the dirty contexts') */
    EMBI_VEC(const embi_frag *) todo_f; /* rebuild_dirty: the fragments of the contexts of todo, taken before any is rebuilt */
    embi_hashmap dmg_ctx; /* restack_build: the contexts whose bounds are in the damage (context index -> 1) */
    embi_hashmap rs_pos;  /* restack_build: the context root fragments of the list before (fragment -> 1 + index, bit 32: of
                           * an element whose context came or went) */
    embi_hashmap rs_stk;  /* restack_build: the elements whose contexts came or went (element -> 1) */
    bool dmg_unknown;     /* the last call built the list and cannot tell its damage: the caller compares the lists */
    bool rigid0;          /* the master depended on the scroll offsets when the call began (scroll_rigid) */
    embi_dl old;          /* rebuild_whole: the master it builds over, kept until the contexts built again are compared */
    embi_thash thash;     /* the content hashes of the text items of the layout the master is for */
    struct embi_svg_icache *svgc; /* the items of inline svg subtrees, by content (svg.h): kept across layouts */
    embi_hashmap ctl_phase;       /* EMBER_VERIFY_INCREMENTAL: the caret phase each control was painted with (embi_pst) */
    EMBI_VEC(bunit) b_units; /* rebuild_batch: the contexts it builds, and the arrays it assembles the list after in */
    embi_pctx_vec b_rec;
    embi_prec_vec b_prec;
    uint32_t w_painted, w_copied; /* the last call: the items it painted, and those it kept from the list before by copy */
    uint64_t n_built, n_batch;    /* whole lists built (full_build), and batch builds, so far */
    EMBI_VEC(home) homes;         /* the homes of the elements (restack, rebuild_batch) */
    embi_hashmap hmap;            /* element -> 1 + its home */
    u32_vec howner[T_COUNT];      /* table entry -> 1 + the home it is in (0: none; past the end: none) */
    uint64_t n_restack;           /* restacks made without a build of the list, so far */
    uint32_t w_came, w_went;      /* the last call: the contexts that came and went in place */
    EMBI_VEC(uint8_t) rs_cov;     /* restack: the contexts of the list before that a unit builds again */
    EMBI_VEC(uint8_t) rs_rec;     /* restack: the records of the list before that a run that came or went builds again */
    u32_vec rs_pc;                /* restack: the contexts around the units that came or went, whose bounds change */
    /* the parts of the walk kept across layouts (embi_pseg, keep_build) */
    embi_pseg_vec segs, osegs;    /* the parts of the master (good while segs_ok and segs_gen is gen), and of the list before */
    embi_punrec_vec ulog, oulog;  /* their writes to unrec */
    embi_pkid_vec kids, okids;    /* the children of the roots of their step 6 units */
    embi_prec_vec oprec;          /* keep_build: the records of the list before */
    embi_dl kold;                 /* keep_build: the list before (the master it builds over) */
    u32_vec sidx;                 /* keep_build: open-addressed index of osegs by box and phase (1 + index, 0: empty) */
    /* the box of each scroll container of the master (parallel to master.scrolls, set by a build), and of the list before:
     * a container laid out again has a new fragment, which keep_build takes for the old one's (embi_pkeep_scroll) */
    EMBI_VEC(const struct embi_box *) sbox, osbox;
    embi_hashmap osidx; /* keep_build: osbox by box: 1 + the index of the box's one entry that is not the root's, 0 for several */
    u32_vec kidx; /* part_copy: where each part it copies goes */
    /* the fragments below which collect and gather find nothing (embi_pst.bare): of the master, and of the list before */
    embi_hashmap bare, obare;
    bool segs_ok;
    uint64_t segs_gen;
    uint64_t chg_serial;          /* the serial of the layout's change record when the cache cleared it last */
    bool keep_next;               /* the caller lets the next call keep parts across a layout (embi_paint_cache_keep_next) */
    bool keep_want;               /* ... and did so once: builds note their parts (until then they cost memory for nothing) */
    float k_rem, k_vw, k_vh;      /* the root font size and the root's size the master was built with */
    uint64_t k_root;              /* the root fragment it was built from (the viewport's scroll container) */
    embi_paint_keep_stats kst;
    EMBI_VEC(embi_damage_run) kruns; /* keep_build: the runs of the master it copied (embi_paint_cache_copied_runs) */
    uint64_t kruns_gen;              /* ... the gen of the master they are for (0: none) */
};

embi_paint_cache *embi_paint_cache_create(void)
{
    embi_paint_cache *c = embi_calloc(1, sizeof *c);
    embi_dl_init(&c->master);
    c->ctlc = embi_ctlc_create();
    c->svgc = embi_svg_icache_create();
    embi_hashmap_init(&c->ctl_phase);
    return c;
}

void embi_paint_cache_free(embi_paint_cache *c)
{
    if (c == nullptr) {
        return;
    }
    embi_dl_free(&c->master);
    embi_dl_free(&c->old);
    embi_dl_free(&c->kold);
    embi_vec_free(&c->segs);
    embi_vec_free(&c->osegs);
    embi_vec_free(&c->ulog);
    embi_vec_free(&c->oulog);
    embi_vec_free(&c->kids);
    embi_vec_free(&c->okids);
    embi_vec_free(&c->oprec);
    embi_vec_free(&c->sidx);
    embi_vec_free(&c->sbox);
    embi_vec_free(&c->osbox);
    embi_hashmap_free(&c->osidx);
    embi_vec_free(&c->kidx);
    embi_vec_free(&c->kruns);
    embi_thash_free(&c->thash);
    embi_vec_free(&c->rec);
    embi_vec_free(&c->prec);
    embi_hashmap_free(&c->emap);
    embi_vec_free(&c->ctl_ids);
    embi_vec_free(&c->layer_pos);
    embi_hashmap_free(&c->unrec);
    embi_hashmap_free(&c->ctxmap);
    embi_hashmap_free(&c->dirty);
    embi_hashmap_free(&c->seen);
    embi_hashmap_free(&c->bare);
    embi_hashmap_free(&c->obare);
    embi_hashmap_free(&c->lite);
    embi_vec_free(&c->a_els);
    embi_vec_free(&c->a_lite);
    embi_vec_free(&c->a_pre);
    embi_vec_free(&c->grp_delta);
    embi_vec_free(&c->grp_save);
    embi_vec_free(&c->todo_f);
    embi_vec_free(&c->b_units);
    embi_vec_free(&c->b_rec);
    embi_vec_free(&c->b_prec);
    embi_vec_free(&c->homes);
    embi_hashmap_free(&c->hmap);
    for (int t = 0; t < T_COUNT; t++) {
        embi_vec_free(&c->howner[t]);
    }
    embi_vec_free(&c->rs_cov);
    embi_vec_free(&c->rs_rec);
    embi_vec_free(&c->rs_pc);
    embi_hashmap_free(&c->dmg_ctx);
    embi_hashmap_free(&c->rs_pos);
    embi_hashmap_free(&c->rs_stk);
    embi_vec_free(&c->targets);
    embi_pscratch_free(&c->sc);
    embi_ctlc_free(c->ctlc);
    embi_svg_icache_free(c->svgc);
    embi_hashmap_free(&c->ctl_phase);
    embi_vec_free(&c->s_items);
    embi_vec_free(&c->s_ctxs);
    embi_vec_free(&c->s_rec);
    embi_vec_free(&c->s_prec);
    embi_vec_free(&c->off);
    embi_vec_free(&c->todo);
    embi_vec_free(&c->w_stack);
    embi_vec_free(&c->w_found);
    embi_vec_free(&c->ops);
    embi_vec_free(&c->pitems);
    embi_vec_free(&c->pdmg);
    embi_vec_free(&c->old_copy);
    embi_vec_free(&c->a_undo);
    embi_vec_free(&c->a_top);
    embi_vec_free(&c->a_set);
    embi_vec_free(&c->crec);
    embi_hashmap_free(&c->cmap);
    embi_free(c, sizeof *c);
}

#define WHY(c, w) ((c)->info_why |= 1u << (w))

void embi_paint_cache_info_take(embi_paint_cache *c, embi_paint_info *out)
{
    out->mode = c->info_mode;
    out->why = c->info_why;
    out->rebuilt = c->info_rebuilt;
    out->patch_items = c->info_items;
    c->info_mode = EMBI_PM_NONE;
    c->info_why = 0;
    c->info_rebuilt = 0;
    c->info_items = 0;
}

const char *embi_paint_why_name(uint32_t index)
{
    static const char *const names[EMBI_PW_COUNT] = {
        "not-allowed", "no-dirty-list", "stale", "master", "nothing-dirty", "root-dirty", "plan-open", "unrecorded",
        "no-record", "unsafe", "own", "risky", "edit", "rebuild", "anim-state", "anim-ctx", "anim-matrix", "anim-items", "anim-opacity", "anim-dirty",
    };
    return index < EMBI_PW_COUNT ? names[index] : "?";
}

uint64_t embi_paint_cache_color_skips(const embi_paint_cache *c)
{
    return c->n_color_skips;
}

uint32_t embi_paint_cache_rebuilt(const embi_paint_cache *c)
{
    return c->rebuilt;
}

void embi_paint_cache_work(const embi_paint_cache *c, embi_paint_work *out)
{
    out->painted = c->w_painted;
    out->copied = c->w_copied;
    out->rebuilt = c->rebuilt;
    out->full = c->n_built;
    out->batches = c->n_batch;
    out->restacks = c->n_restack;
    out->came = c->w_came;
    out->went = c->w_went;
}

void embi_paint_cache_keep_next(embi_paint_cache *c, bool on)
{
    c->keep_next = on;
    c->keep_want = c->keep_want || on;
}

bool embi_paint_cache_copied_runs(const embi_paint_cache *c, const embi_damage_run **runs, uint32_t *n)
{
    const bool ok = c->kruns_gen != 0 && c->kruns_gen == c->gen;
    *runs = ok ? c->kruns.data : nullptr;
    *n = ok ? c->kruns.len : 0u;
    return ok;
}

void embi_paint_cache_keep_stats(const embi_paint_cache *c, embi_paint_keep_stats *out)
{
    *out = c->kst;
}

bool embi_paint_cache_last_incremental(const embi_paint_cache *c)
{
    return c->last_incr;
}

bool embi_paint_cache_damage(const embi_paint_cache *c, const embi_dl *prev, const float (**rects)[4], uint32_t *n)
{
    if (!c->dmg_ok || c->dmg_prev != prev) {
        return false;
    }
    *rects = (const float (*)[4])c->pdmg.data;
    *n = c->pdmg.len;
    return true;
}

bool embi_paint_cache_last_patch(const embi_paint_cache *c, uint32_t *items)
{
    if (items != nullptr) {
        *items = c->last_patch_items;
    }
    return c->last_patch;
}

uint64_t embi_paint_cache_count(const embi_paint_cache *c, bool incremental)
{
    return incremental ? c->n_incr : c->n_full;
}

uint32_t embi_paint_cache_controls(const embi_paint_cache *c)
{
    return embi_ctlc_count(c->ctlc);
}

void embi_paint_cache_touch(embi_paint_cache *c, int mode)
{
    if (mode > c->touch) {
        c->touch = mode;
    }
}

/* ------------------------------------------------------------------ equality */

static bool same_f(const float *a, const float *b, size_t n)
{
    return memcmp(a, b, n * sizeof *a) == 0;
}

/* The offsets a scroll can have added to a transform in the content of the scroll container sc (1 + index) of d: the sum of
 * the offsets of it and the containers around it, in px. */
static float scroll_chain_offset(const embi_dl *d, uint32_t sc)
{
    float sum = 0.0f;
    for (uint32_t k = 0; sc != 0 && sc <= d->scrolls.len && k < d->scrolls.len; k++) {
        const embi_dscroll *s = &d->scrolls.data[sc - 1u];
        sum += fabsf(s->sx) + fabsf(s->sy);
        sc = s->parent;
    }
    return sum;
}

/* near: the translation of a transform that moves with the same scroll container on both sides (the same fragment) may differ
 * by rounding. A scroll moves the transforms of a list by adding the change of the offset (embi_dl_scroll_retarget), where a
 * build composes the offset into each, so the two differ in the last bits; entries copied from a moved list keep that. The
 * difference allowed is a few float ulps (1e-6) of the larger of the values and of the offsets that were added. Verify
 * compares that way. */
static bool xform_same(const embi_dl *a, uint32_t ia, const embi_dl *b, uint32_t ib, bool near)
{
    if (ia >= a->xforms.len || ib >= b->xforms.len) {
        return ia == ib;
    }
    const embi_dxform *x = &a->xforms.data[ia], *y = &b->xforms.data[ib];
    if (same_f(x->m, y->m, 6)) {
        return true;
    }
    if (!near || x->scroll == 0 || y->scroll == 0 || x->scroll > a->scrolls.len || y->scroll > b->scrolls.len ||
        a->scrolls.data[x->scroll - 1u].key != b->scrolls.data[y->scroll - 1u].key || !same_f(x->m, y->m, 4)) {
        return false;
    }
    const float off = fmaxf(scroll_chain_offset(a, x->scroll), scroll_chain_offset(b, y->scroll));
    for (int k = 4; k < 6; k++) {
        if (fabsf(x->m[k] - y->m[k]) > 1e-6f * fmaxf(fmaxf(fabsf(x->m[k]), fabsf(y->m[k])), off)) {
            return false;
        }
    }
    return true;
}

static bool clip_same(const embi_dl *a, uint32_t ia, const embi_dl *b, uint32_t ib, bool near)
{
    while (ia != 0 || ib != 0) {
        if (ia == 0 || ib == 0 || ia >= a->clips.len || ib >= b->clips.len) {
            return false;
        }
        const embi_dclip *x = &a->clips.data[ia], *y = &b->clips.data[ib];
        if (!same_f(x->rect, y->rect, 4) || !same_f(x->radii, y->radii, 4) || !xform_same(a, x->xform, b, y->xform, near)) {
            return false;
        }
        ia = x->parent;
        ib = y->parent;
    }
    return true;
}

static bool item_same(const embi_dl *a, const embi_ditem *x, const embi_dl *b, const embi_ditem *y, bool near)
{
    if (x->kind != y->kind || x->sub != y->sub || x->flags != y->flags || memcmp(x->styles, y->styles, 4) != 0 ||
        !same_f(x->rect, y->rect, 4) || !same_f(x->radii, y->radii, 4) || !same_f(x->widths, y->widths, 4) ||
        memcmp(x->colors, y->colors, sizeof x->colors) != 0 || !same_f(x->f, y->f, 6)) {
        return false;
    }
    if (!xform_same(a, x->xform, b, y->xform, near) || !clip_same(a, x->clip, b, y->clip, near)) {
        return false;
    }
    switch (x->kind) {
    case EMBI_DI_TEXT: {
        const void *ra = x->aux < a->runs.len ? a->runs.data[x->aux] : nullptr;
        const void *rb = y->aux < b->runs.len ? b->runs.data[y->aux] : nullptr;
        return ra == rb && x->aux2 == y->aux2 && x->aux3 == y->aux3;
    }
    case EMBI_DI_IMAGE: {
        embi_str ua = embi_dl_url(a, x->aux), ub = embi_dl_url(b, y->aux);
        return ua.len == ub.len && (ua.len == 0 || memcmp(ua.ptr, ub.ptr, ua.len) == 0) && x->aux2 == y->aux2 &&
               x->aux3 == y->aux3;
    }
    case EMBI_DI_GRADIENT: {
        if (x->aux2 != y->aux2 || x->aux3 != y->aux3 || x->aux + x->aux2 > a->stops.len || y->aux + y->aux2 > b->stops.len) {
            return false;
        }
        for (uint32_t i = 0; i < x->aux2; i++) {
            const embi_dstop *s = &a->stops.data[x->aux + i], *t = &b->stops.data[y->aux + i];
            if (s->offset != t->offset || s->color != t->color) {
                return false;
            }
        }
        return true;
    }
    case EMBI_DI_PATH: {
        /* R4c: the path table of each list holds its own copies; the content hash tells whether they are the same */
        if (x->aux >= a->paths.len || y->aux >= b->paths.len) {
            return x->aux >= a->paths.len && y->aux >= b->paths.len;
        }
        if (a->paths.data[x->aux].hash != b->paths.data[y->aux].hash || x->aux2 != y->aux2 || x->aux3 != y->aux3 ||
            x->aux2 + x->aux3 > a->stops.len || y->aux2 + y->aux3 > b->stops.len) {
            return false;
        }
        for (uint32_t i = 0; i < x->aux3; i++) {
            const embi_dstop *s = &a->stops.data[x->aux2 + i], *t = &b->stops.data[y->aux2 + i];
            if (s->offset != t->offset || s->color != t->color) {
                return false;
            }
        }
        return true;
    }
    case EMBI_DI_SHADOW: {
        /* R3a: the shadow table is shared and appended to, so the same shadow may sit at another index */
        if (x->aux >= a->shadows.len || y->aux >= b->shadows.len) {
            return x->aux >= a->shadows.len && y->aux >= b->shadows.len;
        }
        const embi_dshadow *s = &a->shadows.data[x->aux], *t = &b->shadows.data[y->aux];
        return same_f(s->shape, t->shape, 4) && same_f(s->shape_radii, t->shape_radii, 4) && same_f(s->clip, t->clip, 4) &&
               same_f(s->clip_radii, t->clip_radii, 4) && same_f(&s->sigma, &t->sigma, 1);
    }
    default:
        return x->aux == y->aux && x->aux2 == y->aux2 && x->aux3 == y->aux3;
    }
}

static bool dl_equal(const embi_dl *a, const embi_dl *b, bool near)
{
    if (a->items.len != b->items.len || a->ctxs.len != b->ctxs.len) {
        return false;
    }
    for (uint32_t i = 0; i < a->ctxs.len; i++) {
        const embi_dctx *x = &a->ctxs.data[i], *y = &b->ctxs.data[i];
        if (x->first != y->first || x->end != y->end || x->parent != y->parent) {
            return false;
        }
    }
    for (uint32_t i = 0; i < a->items.len; i++) {
        if (!item_same(a, &a->items.data[i], b, &b->items.data[i], near)) {
            return false;
        }
    }
    return true;
}

bool embi_dl_equal(const embi_dl *a, const embi_dl *b)
{
    return dl_equal(a, b, false);
}

bool embi_dl_equal_scrolled(const embi_dl *a, const embi_dl *b)
{
    return dl_equal(a, b, true);
}

/* ------------------------------------------------------------------ copies */

#define COPY_VEC(dst, src, f)                                                                                   \
    do {                                                                                                        \
        embi_vec_reserve(&(dst)->f, (src)->f.len);                                                              \
        if ((src)->f.len > 0) {                                                                                 \
            memcpy((dst)->f.data, (src)->f.data, (size_t)(src)->f.len * sizeof((src)->f.data[0]));              \
        }                                                                                                       \
        (dst)->f.len = (src)->f.len;                                                                            \
    } while (0)

static void dl_copy(embi_dl *dst, const embi_dl *src)
{
    embi_dl_reset(dst);
    COPY_VEC(dst, src, items);
    COPY_VEC(dst, src, clips);
    COPY_VEC(dst, src, xforms);
    COPY_VEC(dst, src, scrolls);
    dst->scroll_rigid = src->scroll_rigid;
    COPY_VEC(dst, src, stops);
    COPY_VEC(dst, src, ctxs);
    COPY_VEC(dst, src, runs);
    COPY_VEC(dst, src, urls);
    COPY_VEC(dst, src, urltext);
    COPY_VEC(dst, src, shadows); /* R3a */
    COPY_VEC(dst, src, fx);
    dst->fx_items = src->fx_items;
    COPY_VEC(dst, src, planes); /* R3c */
    COPY_VEC(dst, src, cpaths); /* R3b */
    COPY_VEC(dst, src, curves);
    embi_dl_copy_paths(dst, src); /* R4c: the copy shares the paths */
}


/* ------------------------------------------------------------------ the scratch list */

/* A scratch list that shares the master's tables (an item names an entry by index; the tables only grow) and has items and
 * contexts of its own, kept from call to call. */
static void scratch_open(embi_paint_cache *c, embi_dl *s)
{
    *s = c->master;
    s->items = c->s_items;
    s->items.len = 0;
    s->ctxs = c->s_ctxs;
    s->ctxs.len = 0;
    s->xf_keep = s->xforms.len; /* the master's entries are not the build's to share: a context built again moves its own */
}

/* The tables grew in the scratch list: the master takes them back. */
static void scratch_close(embi_paint_cache *c, embi_dl *s)
{
    embi_dl *m = &c->master;
    m->clips = s->clips;
    m->xforms = s->xforms;
    m->scrolls = s->scrolls; /* scroll60: containers inside the rebuilt context are added (the old entries stay, unreferenced) */
    m->scroll_rigid = s->scroll_rigid;
    m->stops = s->stops;
    m->runs = s->runs;
    m->own_runs = s->own_runs;
    m->urls = s->urls;
    m->urltext = s->urltext;
    m->shadows = s->shadows; /* R3a */
    m->fx = s->fx;
    m->fx_items = s->fx_items;
    m->cpaths = s->cpaths; /* R3b (a list with composite groups is never rebuilt in part; fx_items says so) */
    m->curves = s->curves;
    m->planes = s->planes; /* R3c (a list with planes is never rebuilt in part; the table is still the scratch's) */
    m->paths = s->paths;   /* R4c: the path table is shared like the others; the replaced range's paths stay until the next full build */
    c->s_items = s->items;
    c->s_ctxs = s->ctxs;
}

static tlens tlens_of(const embi_dl *d)
{
    return (tlens){d->clips.len,   d->xforms.len,  d->stops.len,   d->shadows.len, d->runs.len,   d->urls.len,
                   d->urltext.len, d->paths.len,   d->scrolls.len, d->planes.len,  d->fx.len,     d->cpaths.len,
                   d->curves.len,  d->scroll_rigid, d->fx_items};
}

static void tlens_restore(embi_dl *d, const tlens *t)
{
    d->clips.len = t->clips;
    d->xforms.len = t->xforms;
    d->stops.len = t->stops;
    d->shadows.len = t->shadows;
    d->runs.len = t->runs;
    d->urls.len = t->urls;
    d->urltext.len = t->urltext;
    embi_dl_trim_paths(d, t->paths);
    d->scrolls.len = t->scrolls;
    d->planes.len = t->planes;
    d->fx.len = t->fx;
    d->cpaths.len = t->cpaths;
    d->curves.len = t->curves;
    d->scroll_rigid = t->scroll_rigid;
    d->fx_items = t->fx_items;
}

/* ------------------------------------------------------------------ the full build */

/* ------------------------------------------------------------------ homes */

static void homes_clear(embi_paint_cache *c)
{
    c->homes.len = 0;
    embi_hashmap_clear(&c->hmap);
    for (int t = 0; t < T_COUNT; t++) {
        c->howner[t].len = 0;
    }
}

/* The home of el (an index of c->homes), or UINT32_MAX. */
static uint32_t home_find(const embi_paint_cache *c, const void *el)
{
    uint64_t v = 0;
    if (el == nullptr || c->homes.len == 0 || !embi_hashmap_get(&c->hmap, (uint64_t)(uintptr_t)el, &v) || v == 0) {
        return UINT32_MAX;
    }
    return (uint32_t)v - 1u;
}

/* Whether el is top or one of its descendants. */
static bool el_within(const embi_element *el, const embi_element *top)
{
    if (top == nullptr) {
        return false;
    }
    for (const embi_node *n = el != nullptr ? &el->base : nullptr; n != nullptr; n = n->parent) {
        if (n == &top->base) {
            return true;
        }
    }
    return false;
}

/* Whether a build of el's subtree may write over the entries [lo, hi) of table t: none of them is in the home of an element
 * outside the path from el up (a home holds what its element's subtree made, el's build among it). */
static bool home_free(const embi_paint_cache *c, int t, uint32_t lo, uint32_t hi, const embi_element *el)
{
    const u32_vec *o = &c->howner[t];
    uint32_t ok_h = 0; /* 1 + the last home found to be el's or an ancestor's */
    for (uint32_t k = lo; k < hi && k < o->len; k++) {
        const uint32_t h = o->data[k];
        if (h == 0 || h == ok_h) {
            continue;
        }
        if (!el_within(el, (const embi_element *)c->homes.data[h - 1u].el)) {
            return false;
        }
        ok_h = h;
    }
    return true;
}

/* Home h has no entries of table t any more. */
static void home_drop(embi_paint_cache *c, uint32_t h, int t)
{
    home *m = &c->homes.data[h];
    u32_vec *o = &c->howner[t];
    for (uint32_t k = m->lo[t]; k < m->hi[t] && k < o->len; k++) {
        if (o->data[k] == h + 1u) {
            o->data[k] = 0;
        }
    }
    m->lo[t] = 0;
    m->hi[t] = 0;
}

/* Makes [lo, hi) of table t the part of el's home in that table (the part it had goes). The homes do not overlap: one that
 * held an entry of [lo, hi) (an ancestor's around it, a descendant's inside it) loses its part of the table, so that each
 * entry is in one home at most and howner names it. A home inside another would let the outer one's build write its entries
 * where the inner one's element writes its own later (or the reverse), over entries that are live. */
static void home_put(embi_paint_cache *c, const void *el, int t, uint32_t lo, uint32_t hi)
{
    uint32_t h = home_find(c, el);
    if (h == UINT32_MAX) {
        if (hi <= lo) {
            return;
        }
        home z;
        memset(&z, 0, sizeof z);
        z.el = el;
        embi_vec_push(&c->homes, z);
        h = c->homes.len - 1u;
        (void)embi_hashmap_put(&c->hmap, (uint64_t)(uintptr_t)el, (uint64_t)h + 1u);
    }
    u32_vec *o = &c->howner[t];
    for (uint32_t k = lo; k < hi && k < o->len; k++) {
        if (o->data[k] != 0 && o->data[k] != h + 1u) {
            home_drop(c, o->data[k] - 1u, t);
        }
    }
    home *m = &c->homes.data[h];
    for (uint32_t k = m->lo[t]; k < m->hi[t] && k < o->len; k++) {
        if (o->data[k] == h + 1u) {
            o->data[k] = 0;
        }
    }
    m->lo[t] = lo;
    m->hi[t] = hi;
    if (hi > o->len) {
        embi_vec_reserve(o, hi);
        memset(&o->data[o->len], 0, (size_t)(hi - o->len) * sizeof o->data[0]);
        o->len = hi;
    }
    for (uint32_t k = lo; k < hi; k++) {
        o->data[k] = h + 1u;
    }
}

static void note_tables(embi_paint_cache *c)
{
    embi_dl *m = &c->master;
    homes_clear(c); /* the tables are new */
    c->base_clips = m->clips.len;
    c->base_xforms = m->xforms.len;
    c->base_stops = m->stops.len;
    c->base_runs = m->runs.len;
    c->base_urls = m->urls.len;
    c->base_shadows = m->shadows.len;
    c->base_paths = m->paths.len;
    c->base_scrolls = m->scrolls.len;
}

/* ------------------------------------------------------------------ parts kept across layouts (embi_pseg) */

/* A build that copies the parts of the list before whose boxes the layouts since kept (keep_build). */
typedef struct embi_pkeep embi_pkeep;
struct embi_pkeep {
    embi_paint_cache *c;
    const embi_dl *o;              /* the list before */
    const embi_layout_changes *ch; /* what the layouts changed since it was built */
    uint32_t mask;                 /* of c->sidx */
    uint32_t parts, items, missed, reshaped, rescrolled, empties, bare, laid, other, moved;
    /* embi_layout_change_of of the boxes asked last (a box is asked once in each phase of its walk), by box address: room for
     * the boxes of a page's walk, which mostly ask the record about boxes it does not hold (several lookups each) */
    const struct embi_box *cb[512];
    uint8_t cv[512];
};

static uint32_t keep_change_of(embi_pkeep *k, const struct embi_box *b)
{
    const uint32_t i = (uint32_t)(((uint64_t)(uintptr_t)b * 0x9E3779B97F4A7C15ull) >> 55);
    if (k->cb[i] != b) {
        k->cb[i] = b;
        k->cv[i] = (uint8_t)embi_layout_change_of(k->ch, b);
    }
    return k->cv[i];
}

static uint32_t seg_hash(const struct embi_box *b, int ph)
{
    uint64_t k = ((uint64_t)(uintptr_t)b ^ (uint64_t)ph) * 0x9E3779B97F4A7C15ull;
    return (uint32_t)(k >> 32);
}

/* Indexes c->osegs by box and phase (a part's root is the one fragment of its box). A box walked twice in one phase is not
 * copied. */
static uint32_t seg_index(embi_paint_cache *c)
{
    uint32_t cap = 64;
    while (cap < 2u * c->osegs.len + 2u) {
        cap *= 2u;
    }
    embi_vec_reserve(&c->sidx, cap);
    c->sidx.len = cap;
    memset(c->sidx.data, 0, (size_t)cap * sizeof *c->sidx.data);
    const uint32_t mask = cap - 1u;
    for (uint32_t i = 0; i < c->osegs.len; i++) {
        embi_pseg *g = &c->osegs.data[i];
        uint32_t h = seg_hash(g->box, g->ph) & mask;
        bool dup = false;
        while (c->sidx.data[h] != 0) {
            embi_pseg *o = &c->osegs.data[c->sidx.data[h] - 1u];
            if (o->box == g->box && o->ph == g->ph) {
                o->ok = 0;
                g->ok = 0;
                dup = true;
                break;
            }
            h = (h + 1u) & mask;
        }
        if (!dup) {
            c->sidx.data[h] = i + 1u;
        }
    }
    return mask;
}

static uint32_t seg_find(const embi_pkeep *k, const struct embi_box *b, int ph)
{
    const embi_paint_cache *c = k->c;
    uint32_t h = seg_hash(b, ph) & k->mask;
    while (c->sidx.data[h] != 0) {
        const embi_pseg *g = &c->osegs.data[c->sidx.data[h] - 1u];
        if (g->box == b && g->ph == ph) {
            return c->sidx.data[h];
        }
        h = (h + 1u) & k->mask;
    }
    return 0;
}

static const float k_id[6] = {1, 0, 0, 1, 0, 0};

static const float *xf_mat(const embi_dl *d, uint32_t x)
{
    return x != 0 && x < d->xforms.len ? d->xforms.data[x].m : k_id;
}

/* The key (the scroll container's fragment) of scroll tag t of d (1 + an index of d->scrolls), 0 for none. */
static uint64_t tag_key(const embi_dl *d, uint32_t t)
{
    return t != 0 && t <= d->scrolls.len ? d->scrolls.data[t - 1u].key : 0u;
}

static uint32_t xf_tag(const embi_dl *d, uint32_t x)
{
    return x < d->xforms.len ? d->xforms.data[x].scroll : 0u;
}

/* Whether transform xa of a and xb of b are the same matrix in the same scroll container. */
static bool xf_same(const embi_dl *a, uint32_t xa, const embi_dl *b, uint32_t xb)
{
    return memcmp(xf_mat(a, xa), xf_mat(b, xb), sizeof k_id) == 0 && tag_key(a, xf_tag(a, xa)) == tag_key(b, xf_tag(b, xb));
}

/* Whether clip ca of a and clip cb of b are the same chain of rounded rects, exactly. */
static bool clip_eq(const embi_dl *a, uint32_t ca, const embi_dl *b, uint32_t cb)
{
    for (uint32_t g = 0; g < 256u; g++) {
        if (ca == 0 || cb == 0) {
            return ca == cb;
        }
        if (ca >= a->clips.len || cb >= b->clips.len) {
            return false;
        }
        const embi_dclip *x = &a->clips.data[ca], *y = &b->clips.data[cb];
        if (memcmp(x->rect, y->rect, sizeof x->rect) != 0 || memcmp(x->radii, y->radii, sizeof x->radii) != 0 ||
            !xf_same(a, x->xform, b, y->xform)) {
            return false;
        }
        ca = x->parent;
        cb = y->parent;
    }
    return false;
}

/* Whether part g (at index j of its list) holds nothing: no item, record, table entry, write to unrec or nested part, and it
 * leaves the scroll container as it found it. */
static bool seg_empty(const embi_pseg *g, uint32_t j)
{
    return g->i0 == g->i1 && g->r0 == g->r1 && g->c0 == g->c1 && g->x0 == g->x1 && g->s0 == g->s1 && g->u0 == g->u1 &&
           g->end == j + 1u && g->scroll_out == g->cur_scroll;
}

/* Whether part g holds nothing in its whole range: no item, record, table entry or write to unrec, its nested parts included
 * (they may be parts that hold nothing either). */
static bool seg_void(const embi_pseg *g)
{
    return g->i0 == g->i1 && g->r0 == g->r1 && g->c0 == g->c1 && g->x0 == g->x1 && g->s0 == g->s1 && g->u0 == g->u1 &&
           g->scroll_out == g->cur_scroll;
}

static bool xf_translation(const float *m);

/* Whether a walk of f at x, y under xf snaps each rect as one at x0, y0 does, moved by the same whole device pixels.
 * snap_rect (paint.c) rounds (e + t) * scale for each edge e under the translation t of xf, halves away from zero: where
 * that value is not negative it is floor(v + 0.5), which a whole move shifts by the move; where it is negative, or where the
 * move takes it across zero, a half rounds the other way. So the move must be a whole number of device pixels exactly (in
 * double: a CSS move that only rounds to one in float, such as 0.8 px at a scale of 1.25, is not), and every edge the walk
 * may snap must give a value that is not negative at both places: the edges of f's border box and of the boxes below it,
 * which its scrollable overflow holds (a part that holds nothing makes no clip, transform or scroll container: they all
 * snap under xf). Under a transform that is not a translation nothing snaps. */
static bool grid_move(const embi_pst *p, const embi_frag *f, uint32_t xf, float x0, float y0, float x, float y)
{
    const double sc = p->cfg != nullptr && p->cfg->scale > 0.0f ? (double)p->cfg->scale : 1.0;
    const double dx = ((double)x - (double)x0) * sc, dy = ((double)y - (double)y0) * sc;
    if (!(dx == round(dx) && dy == round(dy) && fabs(dx) < 65536.0 && fabs(dy) < 65536.0) || f->kind != EMBI_FK_BOX) {
        return false;
    }
    float tx = 0.0f, ty = 0.0f;
    if (xf != 0) {
        const float *m = p->d->xforms.data[xf].m;
        if (!xf_translation(m)) {
            return true;
        }
        tx = m[4]; /* p->unsnap is 0 in a plain state (embi_pseg_plain) */
        ty = m[5];
    }
    float ov[4];
    embi_frag_ov(f, ov);
    const float lx = ov[0] < 0.0f ? ov[0] : 0.0f, ly = ov[1] < 0.0f ? ov[1] : 0.0f, fs = (float)sc;
    return (x0 + lx + tx) * fs >= 0.0f && (x + lx + tx) * fs >= 0.0f && (y0 + ly + ty) * fs >= 0.0f &&
           (y + ly + ty) * fs >= 0.0f;
}

/* Where the entries a part of the list before names go in the list being built: its own entries after the tables, at bc, bx
 * and bs; the state it was called with is the state it is copied with; the content transform of a scroll container another
 * part entered is the one this build made for the same container (p->scr). */
typedef struct kmap {
    const embi_dl *o;
    const embi_pst *p;
    const embi_pseg *s;
    uint32_t xf, clip;
    uint32_t bc, bx, bs;
} kmap;

static bool map_tag(const kmap *m, uint32_t t, uint32_t *out)
{
    const embi_pseg *s = m->s;
    const embi_dl *n = m->p->d;
    if (t == 0) {
        *out = 0;
        return true;
    }
    if (t - 1u >= s->s0 && t - 1u < s->s1) {
        *out = m->bs + (t - 1u - s->s0) + 1u;
        return true;
    }
    uint64_t key = tag_key(m->o, t);
    if (key == 0) {
        return false;
    }
    uint32_t nt = xf_tag(n, m->xf);
    if (t == xf_tag(m->o, s->xf) && tag_key(n, nt) == key) {
        *out = nt;
        return true;
    }
    uint64_t v = 0;
    if (!embi_hashmap_get(&m->p->scr, key, &v)) {
        return false;
    }
    nt = xf_tag(n, (uint32_t)v);
    if (tag_key(n, nt) != key) {
        return false;
    }
    *out = nt;
    return true;
}

static bool map_xf(const kmap *m, uint32_t x, uint32_t *out)
{
    const embi_pseg *s = m->s;
    if (x == 0) {
        *out = 0;
        return true;
    }
    if (x >= s->x0 && x < s->x1) {
        *out = m->bx + (x - s->x0);
        return true;
    }
    if (x == s->xf) {
        *out = m->xf;
        return true;
    }
    /* the content transform of a scroll container another part entered */
    uint32_t t = xf_tag(m->o, x);
    if (t == 0 || t > m->o->scrolls.len || m->o->scrolls.data[t - 1u].xform != x) {
        return false;
    }
    uint64_t v = 0;
    if (!embi_hashmap_get(&m->p->scr, m->o->scrolls.data[t - 1u].key, &v) || !xf_same(m->o, x, m->p->d, (uint32_t)v)) {
        return false;
    }
    *out = (uint32_t)v;
    return true;
}

static bool map_clip(const kmap *m, uint32_t c, uint32_t *out)
{
    const embi_pseg *s = m->s;
    if (c == 0) {
        *out = 0;
        return true;
    }
    if (c >= s->c0 && c < s->c1) {
        *out = m->bc + (c - s->c0);
        return true;
    }
    if (c == s->clip) {
        *out = m->clip;
        return true;
    }
    return false;
}

/* Whether every entry that the part's tables, items and records name can be mapped, its scroll containers are at the offsets
 * they were, and its items are of kinds that can be copied. */
static bool part_mappable(const kmap *m, const embi_prec_vec *oprec)
{
    const embi_dl *o = m->o;
    const embi_pseg *s = m->s;
    uint32_t t;
    for (uint32_t i = s->c0; i < s->c1; i++) {
        if (!map_clip(m, o->clips.data[i].parent, &t) || !map_xf(m, o->clips.data[i].xform, &t)) {
            return false;
        }
    }
    for (uint32_t i = s->x0; i < s->x1; i++) {
        if (!map_tag(m, o->xforms.data[i].scroll, &t)) {
            return false;
        }
    }
    const float q = m->p->cfg != nullptr && m->p->cfg->scale > 0.0f ? m->p->cfg->scale : 1.0f;
    for (uint32_t i = s->s0; i < s->s1; i++) {
        const embi_dscroll *sc = &o->scrolls.data[i];
        const embi_frag *f = (const embi_frag *)(uintptr_t)sc->key;
        /* the offset the container has now, rounded as embi_pb_scroll_enter rounds it */
        if (sc->root || !map_xf(m, sc->xform, &t) || !map_xf(m, sc->outer, &t) || !map_tag(m, sc->parent, &t) ||
            roundf(embi_frag_sx(f) * q) / q != sc->sx || roundf(embi_frag_sy(f) * q) / q != sc->sy) {
            return false;
        }
    }
    for (uint32_t i = s->i0; i < s->i1; i++) {
        const embi_ditem *it = &o->items.data[i];
        if (!map_xf(m, it->xform, &t) || !map_clip(m, it->clip, &t)) {
            return false;
        }
        switch (it->kind) {
        case EMBI_DI_FILL:
        case EMBI_DI_BORDER:
        case EMBI_DI_DECORATION:
        case EMBI_DI_TRIANGLE:
        case EMBI_DI_CHECK:
            break;
        case EMBI_DI_TEXT:
            if (it->aux >= o->runs.len) {
                return false;
            }
            break;
        case EMBI_DI_IMAGE:
            if (it->aux >= o->urls.len / 2u) {
                return false;
            }
            break;
        case EMBI_DI_GRADIENT:
            if (it->aux > o->stops.len || it->aux2 > o->stops.len - it->aux) {
                return false;
            }
            break;
        case EMBI_DI_PATH:
            if (it->aux >= o->paths.len ||
                (it->styles[0] != 0 && (it->aux2 > o->stops.len || it->aux3 > o->stops.len - it->aux2))) {
                return false;
            }
            break;
        case EMBI_DI_SHADOW:
            if (it->aux >= o->shadows.len) {
                return false;
            }
            break;
        case EMBI_DI_LAYER_BEGIN:
        case EMBI_DI_LAYER_END:
            if (it->aux < s->i0 || it->aux >= s->i1 || (it->kind == EMBI_DI_LAYER_BEGIN && it->sub == EMBI_LS_PLANE)) {
                return false;
            }
            break;
        default:
            return false;
        }
    }
    for (uint32_t r = s->r0; r < s->r1; r++) {
        const embi_prec *pr = &oprec->data[r];
        if (pr->first < s->i0 || pr->first + pr->count > s->i1 || !map_xf(m, pr->xf, &t) || !map_clip(m, pr->clip, &t)) {
            return false;
        }
    }
    return true;
}

/* Appends the part (mappable) to the list being built, with its records, its writes to unrec and the parts it nests. f is its
 * root now, at kx, ky; with laid, a unit whose box was laid out again or that the layout cache gave back with another fragment
 * (embi_pkeep_copy): f is another fragment than the part's, and its own record takes f's size. */
static void part_copy(const kmap *m, embi_pkeep *k, uint32_t si, const embi_frag *f, bool laid, float kx, float ky)
{
    embi_paint_cache *c = k->c;
    embi_pst *p = (embi_pst *)(uintptr_t)m->p;
    embi_dl *n = p->d;
    const embi_dl *o = m->o;
    const embi_pseg *s = m->s;
    /* each table and the items are copied whole, then the entries they name mapped in place */
    const uint32_t nc0 = n->clips.len, ncn = s->c1 - s->c0;
    embi_vec_reserve(&n->clips, nc0 + ncn);
    if (ncn > 0) {
        memcpy(n->clips.data + nc0, o->clips.data + s->c0, (size_t)ncn * sizeof *n->clips.data);
    }
    n->clips.len = nc0 + ncn;
    for (uint32_t i = 0; i < ncn; i++) {
        embi_dclip *x = &n->clips.data[nc0 + i];
        (void)map_clip(m, x->parent, &x->parent);
        (void)map_xf(m, x->xform, &x->xform);
    }
    const uint32_t nx0 = n->xforms.len, nxn = s->x1 - s->x0;
    embi_vec_reserve(&n->xforms, nx0 + nxn);
    if (nxn > 0) {
        memcpy(n->xforms.data + nx0, o->xforms.data + s->x0, (size_t)nxn * sizeof *n->xforms.data);
    }
    n->xforms.len = nx0 + nxn;
    for (uint32_t i = 0; i < nxn; i++) {
        embi_dxform *x = &n->xforms.data[nx0 + i];
        (void)map_tag(m, x->scroll, &x->scroll);
    }
    for (uint32_t i = s->s0; i < s->s1; i++) {
        embi_dscroll x = o->scrolls.data[i];
        (void)map_xf(m, x.xform, &x.xform);
        (void)map_xf(m, x.outer, &x.outer);
        (void)map_tag(m, x.parent, &x.parent);
        embi_vec_push(&n->scrolls, x);
        (void)embi_hashmap_put(&p->scr, x.key, ((uint64_t)x.outer << 32) | x.xform);
    }
    const uint32_t ni0 = n->items.len, nin = s->i1 - s->i0;
    embi_vec_reserve(&n->items, ni0 + nin);
    if (nin > 0) {
        memcpy(n->items.data + ni0, o->items.data + s->i0, (size_t)nin * sizeof *n->items.data);
    }
    n->items.len = ni0 + nin;
    for (uint32_t i = 0; i < nin; i++) {
        embi_ditem *it = &n->items.data[ni0 + i];
        (void)map_xf(m, it->xform, &it->xform);
        (void)map_clip(m, it->clip, &it->clip);
        switch (it->kind) {
        case EMBI_DI_TEXT:
            embi_vec_push(&n->runs, o->runs.data[it->aux]);
            it->aux = n->runs.len - 1u;
            break;
        case EMBI_DI_IMAGE:
            it->aux = embi_pb_url(p, embi_dl_url(o, it->aux));
            break;
        case EMBI_DI_GRADIENT: {
            const uint32_t at = n->stops.len;
            embi_vec_reserve(&n->stops, at + it->aux2);
            if (it->aux2 > 0) {
                memcpy(n->stops.data + at, o->stops.data + it->aux, (size_t)it->aux2 * sizeof *n->stops.data);
            }
            n->stops.len = at + it->aux2;
            it->aux = at;
            break;
        }
        case EMBI_DI_PATH:
            it->aux = embi_dl_add_path_ref(n, &o->paths.data[it->aux]);
            if (it->styles[0] != 0) {
                const uint32_t at = n->stops.len;
                embi_vec_reserve(&n->stops, at + it->aux3);
                if (it->aux3 > 0) {
                    memcpy(n->stops.data + at, o->stops.data + it->aux2, (size_t)it->aux3 * sizeof *n->stops.data);
                }
                n->stops.len = at + it->aux3;
                it->aux2 = at;
            }
            break;
        case EMBI_DI_SHADOW:
            embi_vec_push(&n->shadows, o->shadows.data[it->aux]);
            it->aux = n->shadows.len - 1u;
            break;
        case EMBI_DI_LAYER_BEGIN:
        case EMBI_DI_LAYER_END:
            it->aux = it->aux - s->i0 + ni0;
            break;
        default:
            break;
        }
    }
    /* the records are copied whole too, then set in place */
    const uint32_t nr0 = p->prec->len, nrn = s->r1 - s->r0;
    embi_vec_reserve(p->prec, nr0 + nrn);
    if (nrn > 0) {
        memcpy(p->prec->data + nr0, c->oprec.data + s->r0, (size_t)nrn * sizeof *p->prec->data);
    }
    p->prec->len = nr0 + nrn;
    for (uint32_t r = 0; r < nrn; r++) {
        embi_prec *x = &p->prec->data[nr0 + r];
        x->first = x->first - s->i0 + ni0;
        x->ctx = p->cur_ctx;
        (void)map_xf(m, x->xf, &x->xf);
        (void)map_clip(m, x->clip, &x->clip);
        x->next = 0;
        x->ibv = 0;
        if (laid && x->f == s->f) {
            x->f = f;
            x->bb[2] = f->w;
            x->bb[3] = f->h;
        }
        /* the element is found from the fragment again: a box kept by the layouts may hold another element, equal to the one it
         * had (adopt.c; layout.h, embi_layout_changes) */
        if (x->f != nullptr) {
            x->el = embi_pb_frag_element(x->f);
        }
    }
    const uint32_t nu0 = p->ulog->len;
    for (uint32_t u = s->u0; u < s->u1; u++) {
        embi_punrec x = c->oulog.data[u];
        if (laid && x.f == s->f) {
            x.f = f;
        }
        if (x.f != nullptr) {
            x.el = embi_pb_frag_element(x.f);
        }
        bool added = false;
        uint64_t *v = embi_hashmap_ref(p->unrec, (uint64_t)(uintptr_t)x.el, 1, &added);
        *v = (*v & ~(uint64_t)x.clr) | x.set;
        embi_vec_push(p->ulog, x);
    }
    /* The part and the parts it nests, for the next build. A nested part that holds nothing is left out: it is there to spare a
     * walk of its subtree when its parent is walked, and a part copied whole is walked again only after its box was laid out,
     * when its children note their empty parts again. */
    const uint32_t ns0 = p->segs->len;
    embi_vec_reserve(&c->kidx, s->end - si + 1u);
    uint32_t nk = 0;
    for (uint32_t j = si; j < s->end; j++) {
        c->kidx.data[j - si] = nk;
        nk += j == si || !seg_empty(&c->osegs.data[j], j) ? 1u : 0u;
    }
    c->kidx.data[s->end - si] = nk;
    /* each part is written where it goes and set in place there (a part is a large record, and a unit's children with it) */
    embi_vec_reserve(p->segs, ns0 + nk);
    for (uint32_t j = si; j < s->end; j++) {
        if (j != si && seg_empty(&c->osegs.data[j], j)) {
            continue;
        }
        embi_pseg *g = &p->segs->data[p->segs->len++];
        *g = c->osegs.data[j];
        g->from = j == si ? s->i0 + 1u : 0u;
        g->i0 = g->i0 - s->i0 + ni0;
        g->i1 = g->i1 - s->i0 + ni0;
        g->r0 = g->r0 - s->r0 + nr0;
        g->r1 = g->r1 - s->r0 + nr0;
        g->c0 = g->c0 - s->c0 + m->bc;
        g->c1 = g->c1 - s->c0 + m->bc;
        g->x0 = g->x0 - s->x0 + m->bx;
        g->x1 = g->x1 - s->x0 + m->bx;
        g->s0 = g->s0 - s->s0 + m->bs;
        g->s1 = g->s1 - s->s0 + m->bs;
        g->u0 = g->u0 - s->u0 + nu0;
        g->u1 = g->u1 - s->u0 + nu0;
        g->end = c->kidx.data[g->end - si] + ns0;
        if (g->k0 != UINT32_MAX && p->kids != nullptr) {
            const uint32_t nk0 = p->kids->len, nkn = g->k1 - g->k0;
            embi_vec_reserve(p->kids, nk0 + nkn);
            if (nkn > 0) {
                memcpy(p->kids->data + nk0, c->okids.data + g->k0, (size_t)nkn * sizeof *p->kids->data);
            }
            p->kids->len = nk0 + nkn;
            g->k0 = nk0;
            g->k1 = nk0 + nkn;
        } else {
            g->k0 = UINT32_MAX;
            g->k1 = UINT32_MAX;
        }
        /* where it is now: a part that holds nothing may be placed again (embi_pkeep_copy), its nested parts with it */
        g->kx = j == si ? kx : g->kx + (kx - s->kx);
        g->ky = j == si ? ky : g->ky + (ky - s->ky);
        if (j == si) {
            if (laid) {
                g->f = f;
                embi_pshape_of(f, &g->sh);
            }
            g->xf = m->xf;
            g->clip = m->clip;
            g->cur_scroll = n->cur_scroll;
        } else if (!map_xf(m, g->xf, &g->xf) || !map_clip(m, g->clip, &g->clip) ||
                   !map_tag(m, g->cur_scroll, &g->cur_scroll)) {
            g->ok = 0;
        }
        if (!map_tag(m, g->scroll_out, &g->scroll_out)) {
            g->ok = 0;
        }
    }
    uint32_t out = 0;
    if (map_tag(m, s->scroll_out, &out)) {
        n->cur_scroll = out;
    }
    if (seg_empty(s, si)) {
        k->empties++;
    } else {
        k->parts++;
    }
    k->items += s->i1 - s->i0;
}

/* Whether a part of the list before called with clip a may be copied under clip b of the list being built, for root f. The
 * walk of a part reads nothing of the clip it is given: its items and the clips it makes name it (map_clip), so another clip
 * chain there (a parent that clips to a new size) gives the items a fresh walk makes, with that clip. Both or neither must be
 * a clip: an item that names none under a part called without one is not told from one that names the clip it was given. An
 * absolutely positioned unit with the legacy clip property makes its clip from its own size and the one it is given
 * (abs_clip): there the chains must be the same. */
static bool clip_fits(const embi_dl *a, uint32_t ca, const embi_dl *b, uint32_t cb, int ph, const embi_frag *f)
{
    if (ph == EMBI_SEG_UNIT && (f->box->flags & EMBI_BF_ABSPOS) != 0 && f->box->style != nullptr) {
        const embi_value *v = embi_style_value(f->box->style, EMBI_PROP_clip);
        if (v != nullptr && v->kind == EMBI_V_LIST) {
            return clip_eq(a, ca, b, cb);
        }
    }
    return (ca == 0) == (cb == 0);
}

void embi_pkeep_scroll(embi_pst *p, const embi_frag *k)
{
    embi_pkeep *kp = p->keep;
    embi_paint_cache *c = kp->c;
    if (k->box == nullptr || c->osbox.len != kp->o->scrolls.len) {
        return;
    }
    /* The list before is the cache's own copy (kold): its key of the container becomes k, so that the parts below it compare
     * and map their scroll tags with the container as it is now. Only addresses are compared: the old fragment may be gone.
     * A box that had more than one scroll container (its fragments in columns) is left alone. */
    embi_dl *o = (embi_dl *)(uintptr_t)kp->o;
    const uint64_t nk = (uint64_t)(uintptr_t)k;
    uint64_t v = 0;
    if (!embi_hashmap_get(&c->osidx, (uint64_t)(uintptr_t)k->box, &v) || v == 0) {
        return; /* (no entry of the box, or several) */
    }
    const uint32_t at = (uint32_t)(v - 1u);
    if (o->scrolls.data[at].key != nk) {
        o->scrolls.data[at].key = nk;
        kp->rescrolled++;
    }
}

bool embi_pkeep_kept(embi_pst *p, const struct embi_box *b)
{
    return p->keep != nullptr && b != nullptr && (keep_change_of(p->keep, b) & (EMBI_LCH_SELF | EMBI_LCH_BELOW)) == 0;
}

/* Whether the root of a unit's part, now (a) and when the part was made (b), differ only in what a box that paints nothing
 * itself at any size does not read (embi_pb_size_free): its size, its overflow and its baselines. */
static bool shape_fits(const embi_pshape *a, const embi_pshape *b)
{
    embi_pshape x = *a;
    x.w = b->w;
    x.h = b->h;
    memcpy(x.bl, b->bl, sizeof x.bl);
    memcpy(x.ov, b->ov, sizeof x.ov);
    return memcmp(&x, b, sizeof x) == 0;
}

/* Whether the children of the unit's root f are those of part s, where they were and with the same shape, none in the layout's
 * record: then all below f is as it was when the part was made. An address compared is that of a fragment alive then and of a
 * box the layouts did not lay out since: a fragment of that box now (the layout cache's) was alive then too, so it is that one. */
static bool kids_same(embi_pkeep *k, const embi_pseg *s, const embi_frag *f)
{
    if (s->k0 == UINT32_MAX) {
        return false;
    }
    const embi_pkid *kd = k->c->okids.data + s->k0;
    const uint32_t n = s->k1 - s->k0;
    uint32_t i = 0;
    for (const embi_frag *c = embi_frag_first(f); c != nullptr; c = c->next, i++) {
        if (i == n || c != kd[i].f || c->box != kd[i].box || c->x != kd[i].x || c->y != kd[i].y ||
            (keep_change_of(k, c->box) & (EMBI_LCH_SELF | EMBI_LCH_BELOW)) != 0) {
            return false;
        }
        embi_pshape sh;
        embi_pshape_of(c, &sh);
        if (memcmp(&sh, &kd[i].sh, sizeof sh) != 0) {
            return false;
        }
    }
    return i == n;
}

/* Whether box b, laid out again, paints what part s holds for its own: b and the box s was made for (the same, maybe with
 * another element that the box tree adopted it for, or a box the layouts built again at its address, which they report as laid
 * out too) are of the same kind and paint nothing themselves whatever their size, and the part's own writes are the record
 * (EMBI_PR_SELF) that a walk of b makes now, with the border box it had then (at kx, ky), and no write to unrec. The record
 * takes its element from its fragment (part_copy). */
static bool own_fits(const embi_pst *p, const embi_pkeep *k, const embi_pseg *s, const embi_frag *f)
{
    const struct embi_box *b = f->box;
    uint8_t flags = 0;
    if (s->bfree == 0 || s->bflags != b->flags || s->bkind != b->kind || s->bpe != b->pe ||
        !embi_pb_size_free(p, f) || !embi_pb_self_rec(p, f, &flags)) {
        return false;
    }
    uint32_t own = 0;
    for (uint32_t r = s->r0; r < s->r1; r++) {
        const embi_prec *x = &k->c->oprec.data[r];
        if (x->f == s->f) {
            if (x->kind != EMBI_PR_SELF || x->flags != flags || x->bb[0] != s->kx || x->bb[1] != s->ky || x->bb[2] != s->sh.w ||
                x->bb[3] != s->sh.h) {
                return false;
            }
            own++;
        }
    }
    for (uint32_t u = s->u0; u < s->u1; u++) {
        if (k->c->oulog.data[u].f == s->f) {
            return false;
        }
    }
    return own == 1u;
}

bool embi_pkeep_copy(embi_pst *p, const embi_frag *f, int ph, float kx, float ky, uint32_t xf, uint32_t clip)
{
    embi_pkeep *k = p->keep;
    if (f->box == nullptr) {
        return false;
    }
    /* A step 6 unit whose box was only laid out again (EMBI_LCH_LAID) has a new fragment: its part is the same when the
     * children are the fragments they were, where they were (all below them is then as it was), and the unit paints nothing
     * itself at any size and makes no clip (then its new size changes only the border box of its own record). */
    const uint32_t v = keep_change_of(k, f->box);
    const bool laid = (v & (EMBI_LCH_SELF | EMBI_LCH_BELOW)) != 0;
    if (laid && (ph != EMBI_SEG_UNIT ||
                 (v & (EMBI_LCH_SELF | EMBI_LCH_BELOW | EMBI_LCH_LAID)) != (EMBI_LCH_SELF | EMBI_LCH_LAID))) {
        return false;
    }
    const uint32_t h = seg_find(k, f->box, ph);
    if (h == 0) {
        return false;
    }
    const embi_pseg *s = &k->c->osegs.data[h - 1u];
    /* A box the layouts did not lay out may have another fragment than the part's: another layout of it that the layout cache
     * gave back, with that layout's fragments below it. A step 6 unit is then taken as one laid out again: its part is the
     * same when that fragment's children are the ones the part noted, where they were. */
    const bool other = !laid && s->f != f;
    if (other && ph != EMBI_SEG_UNIT) {
        return false;
    }
    const bool regen = laid || other;
    if (s->ok != 0) {
        /* The record says that nothing below f changed, but the layout of f's parent may have set f's own fragment again
         * (its size, margins or flags: embi_pshape). Then f's own items and the clip of its content are made again, and its
         * children, walked, are each copied only if they are where they were, under the same transform and clip. */
        embi_pshape now;
        embi_pshape_of(f, &now);
        if (regen ? !shape_fits(&now, &s->sh) || !own_fits(p, k, s, f) || !kids_same(k, s, f)
                  : memcmp(&now, &s->sh, sizeof now) != 0) {
            k->reshaped++;
            return false;
        }
    }
    const embi_dl *o = k->o;
    const embi_dl *n = p->d;
    kmap m = {o, p, s, xf, clip, n->clips.len, n->xforms.len, n->scrolls.len};
    uint32_t cs = 0;
    /* A part that holds nothing at all is copied for its nested parts, placed where it is now, when it moved by whole device
     * pixels: what its boxes paint is then the same at both places, as are the rects that snap to nothing (paint.c). */
    const bool moved = s->kx != kx || s->ky != ky;
    if (s->ok == 0 || (moved && (!seg_void(s) || !grid_move(p, f, xf, s->kx, s->ky, kx, ky))) || !embi_pseg_plain(p) ||
        !xf_same(o, s->xf, n, xf) || !clip_fits(o, s->clip, n, clip, ph, f) || !map_tag(&m, s->cur_scroll, &cs) ||
        cs != n->cur_scroll || !part_mappable(&m, &k->c->oprec)) {
        k->missed++;
        return false;
    }
    part_copy(&m, k, h - 1u, f, regen, kx, ky);
    k->laid += laid ? 1u : 0u;
    k->other += other ? 1u : 0u;
    k->moved += moved ? 1u : 0u;
    return true;
}

static bool full_build_ex(embi_paint_cache *c, const embi_layout_engine *e, const embi_document *doc, const embi_paint_cfg *cfg,
                          uint64_t serial, embi_pkeep *keep);

static bool full_build(embi_paint_cache *c, const embi_layout_engine *e, const embi_document *doc, const embi_paint_cfg *cfg,
                       uint64_t serial)
{
    return full_build_ex(c, e, doc, cfg, serial, nullptr);
}

static bool cfg_same(const embi_paint_cache *c, const embi_paint_cfg *cfg);

/* After layouts: the list built as full_build does, with the parts of the master whose boxes the layouts kept copied instead
 * of walked (embi_layout_changes). False, with nothing changed, when that cannot be done (the master is not the list of a build,
 * something other than the layouts changed it, the layout's record does not reach back to it). */
static bool keep_build(embi_paint_cache *c, embi_layout_engine *e, const embi_document *doc, const embi_paint_cfg *cfg,
                       uint64_t serial)
{
    uint64_t cs = 0;
    const embi_frag *root = embi_layout_root(e, doc);
    if (!c->keep_next || !c->valid || !c->segs_ok || c->segs_gen != c->gen || c->doc != doc || !cfg_same(c, cfg) ||
        c->touch != 0 || c->run_epoch != embi_layout_run_epoch(e, doc) || c->master.own_runs.len != 0 || root == nullptr ||
        embi_lay_root_font_px(root) != c->k_rem || root->w != c->k_vw || root->h != c->k_vh) {
        return false;
    }
    const embi_layout_changes *ch = embi_layout_changes_get(e, doc, &cs);
    if (ch == nullptr || cs != c->chg_serial) {
        return false;
    }
    /* the master becomes the list before */
    embi_dl t = c->kold;
    c->kold = c->master;
    c->master = t;
    embi_prec_vec tp = c->oprec;
    c->oprec = c->prec;
    c->prec = tp;
    embi_pseg_vec ts = c->osegs;
    c->osegs = c->segs;
    c->segs = ts;
    embi_punrec_vec tu = c->oulog;
    c->oulog = c->ulog;
    c->ulog = tu;
    embi_pkid_vec tk = c->okids;
    c->okids = c->kids;
    c->kids = tk;
    typeof(c->sbox) tb = c->osbox;
    c->osbox = c->sbox;
    c->sbox = tb;
    embi_hashmap th = c->obare;
    c->obare = c->bare;
    c->bare = th;
    /* the scroll containers of the list before by box (embi_pkeep_scroll) */
    embi_hashmap_clear(&c->osidx);
    for (uint32_t i = 0; i < c->kold.scrolls.len && c->osbox.len == c->kold.scrolls.len; i++) {
        if (!c->kold.scrolls.data[i].root) {
            bool added = false;
            uint64_t *v = embi_hashmap_ref(&c->osidx, (uint64_t)(uintptr_t)c->osbox.data[i], 0, &added);
            *v = added ? i + 1u : 0u;
        }
    }
    /* every layout run makes a new root fragment: the viewport's scroll container of the list before is the new one */
    const uint64_t nroot = (uint64_t)(uintptr_t)root;
    for (uint32_t i = 0; i < c->kold.scrolls.len && c->k_root != nroot; i++) {
        if (c->kold.scrolls.data[i].key == c->k_root) {
            c->kold.scrolls.data[i].key = nroot;
        }
    }
    embi_pkeep k;
    memset(&k, 0, sizeof k);
    k.c = c;
    k.o = &c->kold;
    k.ch = ch;
    k.mask = seg_index(c);
    bool ok = full_build_ex(c, e, doc, cfg, serial, &k);
    c->kst.parts = k.parts;
    c->kst.items = k.items;
    c->kst.missed = k.missed;
    c->kst.reshaped = k.reshaped;
    c->kst.rescrolled = k.rescrolled;
    c->kst.empties = k.empties;
    c->kst.bare = k.bare;
    c->kst.laid = k.laid;
    c->kst.other = k.other;
    c->kst.moved = k.moved;
    c->kst.painted = c->master.items.len - k.items;
    c->w_copied = k.items;
    c->w_painted = c->master.items.len - k.items;
    /* the runs it copied, for the damage (the parts kept are the ones whose items are where the part says) */
    c->kruns.len = 0;
    c->kruns_gen = 0;
    if (ok && c->segs_ok) {
        for (uint32_t i = 0; i < c->segs.len; i++) {
            const embi_pseg *g = &c->segs.data[i];
            if (g->from != 0 && g->i1 > g->i0) {
                const embi_damage_run r = {g->i0, g->from - 1u, g->i1 - g->i0};
                embi_vec_push(&c->kruns, r);
            }
        }
        c->kruns_gen = c->gen;
    }
    return ok;
}

static bool full_build_ex(embi_paint_cache *c, const embi_layout_engine *e, const embi_document *doc, const embi_paint_cfg *cfg,
                          uint64_t serial, embi_pkeep *keep)
{
    embi_dl *m = &c->master;
    embi_dl_reset(m);
    embi_vec_clear(&c->segs);
    embi_vec_clear(&c->ulog);
    embi_vec_clear(&c->kids);
    c->segs_ok = false;
    embi_vec_clear(&c->rec);
    embi_vec_clear(&c->prec);
    embi_hashmap_clear(&c->unrec);
    c->idx_valid = false;
    c->layers_valid = false;
    c->gen++;
    c->doc = doc;
    c->serial = serial;
    c->run_epoch = embi_layout_run_epoch((embi_layout_engine *)(uintptr_t)e, doc);
    c->scroll_epoch = embi_layout_scroll_epoch((embi_layout_engine *)(uintptr_t)e, doc);
    c->valid = false;
    c->painted = false;
    c->cfg_vw = cfg != nullptr ? cfg->viewport_w : 0.0f;
    c->cfg_vh = cfg != nullptr ? cfg->viewport_h : 0.0f;
    c->cfg_scale = cfg != nullptr ? cfg->scale : 0.0f;
    c->cfg_focus = cfg != nullptr ? cfg->focus_rgba : 0u;
    embi_ctlc_begin(c->ctlc, c->run_epoch, true);
    embi_pst p;
    memset(&p, 0, sizeof p);
    p.rec = &c->rec;
    p.prec = &c->prec;
    p.unrec = &c->unrec;
    p.ctlc = c->ctlc;
    p.sc = &c->sc;
    p.thash = &c->thash;
    p.svgc = c->svgc;
    p.ctl_phase = embi_incr_verify_mode() != 0 ? &c->ctl_phase : nullptr;
    p.segs = c->keep_want ? &c->segs : nullptr;
    p.ulog = c->keep_want ? &c->ulog : nullptr;
    p.kids = c->keep_want ? &c->kids : nullptr;
    p.keep = keep;
    embi_hashmap_clear(&c->bare);
    p.bare = c->keep_want ? &c->bare : nullptr;
    p.obare = keep != nullptr ? &c->obare : nullptr;
    uint32_t vclip;
    if (!embi_paint_begin(&p, m, e, doc, cfg, true, &vclip)) {
        return false;
    }
    const embi_frag *root = p.root;
    embi_paint_reenter(&p, p.root, 0.0f, 0.0f, 0, vclip, 0);
    embi_pb_control_popup(&p); /* W5e: the open select's list over everything, as embi_paint_document does */
    bool popup = p.popup;
    embi_paint_end(&p);
    if (keep != nullptr) {
        keep->bare = p.bare_skips;
    }
    /* the text of the controls that left the document goes (a build that copied parts keeps what the copied items name) */
    embi_ctlc_end(c->ctlc, keep != nullptr ? m : nullptr);
    note_tables(c);
    c->n_built++;
    c->w_painted += m->items.len;
    c->segs_ok = !popup && c->keep_want;
    c->sbox.len = 0;
    if (c->keep_want) {
        /* every key is a fragment of this layout here */
        embi_vec_reserve(&c->sbox, m->scrolls.len);
        for (uint32_t i = 0; i < m->scrolls.len; i++) {
            c->sbox.data[i] = ((const embi_frag *)(uintptr_t)m->scrolls.data[i].key)->box;
        }
        c->sbox.len = m->scrolls.len;
    }
    c->k_rem = embi_lay_root_font_px(root);
    c->k_root = (uint64_t)(uintptr_t)root;
    c->k_vw = root->w;
    c->k_vh = root->h;
    /* An open popup sits at the end of the list: no context is rebuilt in place. A canvas background inside the root group
     * (R3b) is rebuilt with the whole list. */
    c->valid = m->own_runs.len == 0 && !popup && !p.bg_deferred;
    c->segs_gen = c->gen;
    return true;
}

/* The list as a full build makes it, with the same control text (so that its runs compare equal), for the verification. */
static void build_fresh(embi_paint_cache *c, const embi_layout_engine *e, const embi_document *doc, const embi_paint_cfg *cfg,
                        embi_dl *fresh, embi_prec_vec *fprec, embi_hashmap *fun)
{
    embi_dl_reset(fresh);
    embi_pst p;
    memset(&p, 0, sizeof p);
    p.prec = fprec;
    p.unrec = fun;
    p.ctlc = c->ctlc;
    p.sc = &c->sc;
    p.ctl_phase = &c->ctl_phase; /* each control in the phase the list it is compared with shows it in */
    p.ctl_phase_replay = true;
    uint32_t vclip;
    if (!embi_paint_begin(&p, fresh, e, doc, cfg, true, &vclip)) {
        return;
    }
    embi_paint_reenter(&p, p.root, 0.0f, 0.0f, 0, vclip, 0);
    embi_pb_control_popup(&p);
    embi_paint_end(&p);
}

/* ------------------------------------------------------------------ rebuilding contexts */

typedef struct dirty_walk {
    u32_vec *stack; /* the context of each open fragment */
    u32_vec *found; /* context indices with a dirty element */
} dirty_walk;

/* The contexts that hold a fragment of a dirty element: the nearest context root at or above the fragment. */
static void find_dirty_ctxs(embi_paint_cache *c, const embi_frag *root, dirty_walk *w)
{
    const embi_frag *f = root;
    while (f != nullptr) {
        uint64_t v = 0;
        uint32_t ctx = w->stack->len > 0 ? w->stack->data[w->stack->len - 1] : 0;
        if (embi_hashmap_get(&c->ctxmap, (uint64_t)(uintptr_t)f, &v)) {
            ctx = (uint32_t)v;
        }
        /* The element the fragment paints for: the nearest element of its box and the boxes above it. A text run belongs to
         * the inline box around it (the line fragment that holds it belongs to the block), so the fragments are not asked. */
        const embi_element *el = embi_pb_frag_element(f);
        if (el != nullptr && embi_hashmap_get(&c->dirty, (uint64_t)(uintptr_t)el, &v)) {
            embi_vec_push(w->found, ctx);
        }
        const embi_frag *first = embi_frag_first(f);
        if (first != nullptr) {
            embi_vec_push(w->stack, ctx);
            f = first;
            continue;
        }
        for (;;) {
            if (f == root) {
                f = nullptr;
                break;
            }
            if (f->next != nullptr) {
                f = f->next;
                break;
            }
            f = f->parent;
            (void)embi_vec_pop(w->stack);
        }
    }
}

static int cmp_u32(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return x < y ? -1 : (x > y ? 1 : 0);
}

/* ------------------------------------------------------------------ a context built again in its own entries */


static uint32_t sh_idx(const tshift *t, uint32_t v)
{
    return v >= t->nlo && v < t->nhi ? v - t->nlo + t->olo : v;
}

/* A range end may be the end of the range of entries. */
static uint32_t sh_end(const tshift *t, uint32_t v)
{
    return v >= t->nlo && v <= t->nhi ? v - t->nlo + t->olo : v;
}

/* Whether the entries [nlo, nhi) that a build made in table t, put at lo, stay after the parents they name outside the range
 * (a clip its parent clip, a scroll container the one around it): embi_dl_scroll_retarget adds up the offsets of the containers
 * in index order, and the frame takes a clip's parent only from a lower index. The parents inside the range move with it and
 * keep their order. The other tables name no entry of their own. */
static bool parents_below(const embi_dl *s, int t, uint32_t nlo, uint32_t nhi, uint32_t lo)
{
    for (uint32_t i = nlo; i < nhi; i++) {
        uint32_t p = 0; /* 1 + the index of the parent outside the range, or 0 */
        if (t == T_CLIP) {
            const uint32_t q = s->clips.data[i].parent;
            p = q != 0 && (q < nlo || q >= nhi) ? q + 1u : 0;
        } else if (t == T_SCROLL) {
            const uint32_t q = s->scrolls.data[i].parent;
            p = q != 0 && (q - 1u < nlo || q - 1u >= nhi) ? q : 0;
        }
        if (p > lo) {
            return false;
        }
    }
    return true;
}

/* Whether the context that was built again (nw is its new record, r the old one) made as many entries in each table as it made
 * when it was built last, and nothing outside what its record names, so that the new entries can be written over the old ones.
 * Fills sh. Reads only. */
static bool in_place_ok(const embi_dl *s, const tlens *sv, const embi_pctx_rec *r, const embi_pctx_rec *nw, tshift sh[T_COUNT])
{
    if ((r->flags & EMBI_PCF_PLAIN) == 0 || (nw->flags & EMBI_PCF_PLAIN) == 0) {
        return false;
    }
    if (s->planes.len != sv->planes || s->fx.len != sv->fx || s->cpaths.len != sv->cpaths ||
        s->curves.len != sv->curves || s->paths.len != sv->paths || s->urls.len != sv->urls || s->urltext.len != sv->urltext ||
        s->fx_items != sv->fx_items) {
        return false;
    }
    const uint32_t cur[T_COUNT] = {sv->xforms, sv->clips, sv->stops, sv->runs, sv->shadows, sv->scrolls};
    const uint32_t end[T_COUNT] = {s->xforms.len, s->clips.len, s->stops.len, s->runs.len, s->shadows.len, s->scrolls.len};
    const uint32_t olo[T_COUNT] = {r->xf_lo, r->clip_lo, r->st_lo, r->rn_lo, r->sh_lo, r->sc_lo};
    const uint32_t ohi[T_COUNT] = {r->xf_hi, r->clip_hi, r->st_hi, r->rn_hi, r->sh_hi, r->sc_hi};
    const uint32_t nlo[T_COUNT] = {nw->xf_lo, nw->clip_lo, nw->st_lo, nw->rn_lo, nw->sh_lo, nw->sc_lo};
    const uint32_t nhi[T_COUNT] = {nw->xf_hi, nw->clip_hi, nw->st_hi, nw->rn_hi, nw->sh_hi, nw->sc_hi};
    for (int t = 0; t < T_COUNT; t++) {
        if (nlo[t] != cur[t] || nhi[t] != end[t] || olo[t] > ohi[t] || ohi[t] > cur[t] || ohi[t] - olo[t] != end[t] - cur[t] ||
            (t <= T_CLIP && olo[t] == 0 && ohi[t] != 0) || !parents_below(s, t, cur[t], end[t], olo[t])) {
            return false;
        }
        sh[t] = (tshift){cur[t], end[t], olo[t]};
    }
    for (uint32_t k = 0; k < s->items.len; k++) {
        const embi_ditem *it = &s->items.data[k];
        switch (it->kind) {
        case EMBI_DI_FILL:
        case EMBI_DI_BORDER:
        case EMBI_DI_IMAGE:
        case EMBI_DI_GRADIENT:
        case EMBI_DI_TEXT:
        case EMBI_DI_DECORATION:
        case EMBI_DI_TRIANGLE:
        case EMBI_DI_CHECK:
        case EMBI_DI_SHADOW:
            break;
        case EMBI_DI_LAYER_BEGIN:
        case EMBI_DI_LAYER_END:
            if (it->sub != 0) {
                return false; /* a filtered group or a plane names the tables of another build */
            }
            break;
        default:
            return false;
        }
    }
    return true;
}

/* The context's new items, contexts and records over the old ones, the new table entries over the old entries, and the indices
 * they hold moved to where the entries are. The tables are cut back to what they were before the build. True when the items,
 * the contexts and the entries came out as they were (byte for byte): the picture did not change. */
static bool replace_in_place(embi_paint_cache *c, embi_dl *s, const tlens *sv, const tshift sh[T_COUNT], uint32_t ci, uint32_t r0,
                             uint32_t i0, const embi_pctx_rec *old, const embi_pctx_vec *srec, const embi_prec_vec *sprec)
{
    embi_dl *m = &c->master;
    const uint32_t new_n = s->items.len, ncx = s->ctxs.len, nr = sprec->len;
    bool layers_same = true, idx_same = true, same = true;
    for (uint32_t k = 0; k < new_n; k++) {
        embi_ditem *it = &s->items.data[k];
        it->xform = sh_idx(&sh[T_XF], it->xform);
        it->clip = sh_idx(&sh[T_CLIP], it->clip);
        switch (it->kind) {
        case EMBI_DI_TEXT:
            it->aux = sh_idx(&sh[T_RUN], it->aux);
            break;
        case EMBI_DI_GRADIENT:
            it->aux = sh_idx(&sh[T_STOP], it->aux);
            break;
        case EMBI_DI_SHADOW:
            it->aux = sh_idx(&sh[T_SHADOW], it->aux);
            break;
        case EMBI_DI_LAYER_BEGIN:
        case EMBI_DI_LAYER_END:
            it->aux += i0;
            break;
        default:
            break;
        }
        const embi_ditem *od = &m->items.data[i0 + k];
        layers_same = layers_same && (it->kind == EMBI_DI_LAYER_BEGIN || it->kind == EMBI_DI_LAYER_END) ==
                                         (od->kind == EMBI_DI_LAYER_BEGIN || od->kind == EMBI_DI_LAYER_END);
        same = same && memcmp(it, od, sizeof *it) == 0;
    }
    /* the entries: the new ones over the old ones, the indices they hold moved with them */
    for (uint32_t j = 0; j < sh[T_XF].nhi - sh[T_XF].nlo; j++) {
        embi_dxform x = m->xforms.data[sh[T_XF].nlo + j];
        if (x.scroll != 0) {
            x.scroll = sh_idx(&sh[T_SCROLL], x.scroll - 1u) + 1u; /* 1 + the index of the scroll container */
        }
        same = same && memcmp(&m->xforms.data[sh[T_XF].olo + j], &x, sizeof x) == 0;
        m->xforms.data[sh[T_XF].olo + j] = x;
    }
    for (uint32_t j = 0; j < sh[T_CLIP].nhi - sh[T_CLIP].nlo; j++) {
        embi_dclip e = m->clips.data[sh[T_CLIP].nlo + j];
        e.xform = sh_idx(&sh[T_XF], e.xform);
        e.parent = sh_idx(&sh[T_CLIP], e.parent);
        same = same && memcmp(&m->clips.data[sh[T_CLIP].olo + j], &e, sizeof e) == 0;
        m->clips.data[sh[T_CLIP].olo + j] = e;
    }
    for (uint32_t j = 0; j < sh[T_STOP].nhi - sh[T_STOP].nlo; j++) {
        same = same && memcmp(&m->stops.data[sh[T_STOP].olo + j], &m->stops.data[sh[T_STOP].nlo + j], sizeof m->stops.data[0]) == 0;
        m->stops.data[sh[T_STOP].olo + j] = m->stops.data[sh[T_STOP].nlo + j];
    }
    for (uint32_t j = 0; j < sh[T_RUN].nhi - sh[T_RUN].nlo; j++) {
        same = same && memcmp(&m->runs.data[sh[T_RUN].olo + j], &m->runs.data[sh[T_RUN].nlo + j], sizeof m->runs.data[0]) == 0;
        m->runs.data[sh[T_RUN].olo + j] = m->runs.data[sh[T_RUN].nlo + j];
    }
    for (uint32_t j = 0; j < sh[T_SHADOW].nhi - sh[T_SHADOW].nlo; j++) {
        same = same && memcmp(&m->shadows.data[sh[T_SHADOW].olo + j], &m->shadows.data[sh[T_SHADOW].nlo + j], sizeof m->shadows.data[0]) == 0;
        m->shadows.data[sh[T_SHADOW].olo + j] = m->shadows.data[sh[T_SHADOW].nlo + j];
    }
    for (uint32_t j = 0; j < sh[T_SCROLL].nhi - sh[T_SCROLL].nlo; j++) {
        embi_dscroll e = m->scrolls.data[sh[T_SCROLL].nlo + j];
        e.xform = sh_idx(&sh[T_XF], e.xform);
        e.outer = sh_idx(&sh[T_XF], e.outer);
        if (e.parent != 0) {
            e.parent = sh_idx(&sh[T_SCROLL], e.parent - 1u) + 1u;
        }
        same = same && memcmp(&m->scrolls.data[sh[T_SCROLL].olo + j], &e, sizeof e) == 0;
        m->scrolls.data[sh[T_SCROLL].olo + j] = e;
    }
    m->scrolls.len = sv->scrolls;
    m->xforms.len = sv->xforms;
    m->clips.len = sv->clips;
    m->stops.len = sv->stops;
    m->runs.len = sv->runs;
    m->shadows.len = sv->shadows;
    if (new_n > 0) {
        memcpy(&m->items.data[i0], s->items.data, (size_t)new_n * sizeof(embi_ditem));
    }
    for (uint32_t k = 0; k < ncx; k++) {
        embi_dctx x = s->ctxs.data[k];
        x.first += i0;
        x.end += i0;
        x.parent = k == 0 ? old->parent_ctx : x.parent + ci;
        same = same && memcmp(&m->ctxs.data[ci + k], &x, sizeof x) == 0;
        m->ctxs.data[ci + k] = x;
        embi_pctx_rec q = srec->data[k];
        q.parent_ctx = k == 0 ? old->parent_ctx : q.parent_ctx + ci;
        q.sub_end += ci;
        q.xf_parent = sh_idx(&sh[T_XF], q.xf_parent);
        q.clip_parent = sh_idx(&sh[T_CLIP], q.clip_parent);
        q.xf_lo = sh_end(&sh[T_XF], q.xf_lo);
        q.xf_hi = sh_end(&sh[T_XF], q.xf_hi);
        q.xf_own = sh_idx(&sh[T_XF], q.xf_own);
        q.clip_lo = sh_end(&sh[T_CLIP], q.clip_lo);
        q.clip_hi = sh_end(&sh[T_CLIP], q.clip_hi);
        q.st_lo = sh_end(&sh[T_STOP], q.st_lo);
        q.st_hi = sh_end(&sh[T_STOP], q.st_hi);
        q.rn_lo = sh_end(&sh[T_RUN], q.rn_lo);
        q.rn_hi = sh_end(&sh[T_RUN], q.rn_hi);
        q.sh_lo = sh_end(&sh[T_SHADOW], q.sh_lo);
        q.sh_hi = sh_end(&sh[T_SHADOW], q.sh_hi);
        q.sc_lo = sh_end(&sh[T_SCROLL], q.sc_lo);
        q.sc_hi = sh_end(&sh[T_SCROLL], q.sc_hi);
        idx_same = idx_same && c->rec.data[ci + k].f == q.f;
        c->rec.data[ci + k] = q;
    }
    for (uint32_t k = 0; k < nr; k++) {
        embi_prec q = sprec->data[k];
        q.first += i0;
        q.ctx += ci;
        q.xf = sh_idx(&sh[T_XF], q.xf);
        q.clip = sh_idx(&sh[T_CLIP], q.clip);
        const embi_prec *o = &c->prec.data[r0 + k];
        idx_same = idx_same && o->el == q.el && o->kind == q.kind && ((o->flags ^ q.flags) & EMBI_PRF_CTL) == 0;
        q.next = o->next;
        c->prec.data[r0 + k] = q;
    }
    c->idx_valid = c->idx_valid && idx_same;
    c->layers_valid = c->layers_valid && layers_same;
    return same;
}

/* Whether the parent element of the context's box has a perspective: the walk that paints the parent applies it to the
 * transform of the context (paint.c, parent_perspective), and a context painted again on its own would not have it. */
static bool under_perspective(const embi_frag *f)
{
    const embi_element *par = f != nullptr && f->box != nullptr ? embi_lay_parent_el(f->box) : nullptr;
    const embi_style *ps = par != nullptr ? (const embi_style *)par->style : nullptr;
    if (ps == nullptr) {
        return false;
    }
    const embi_value *v = embi_style_value(ps, EMBI_PROP_perspective);
    return v != nullptr && v->kind != EMBI_V_NONE && !(v->kind == EMBI_V_KEYWORD && v->kw == EMBI_KW_none);
}

/* Whether a build of the context of r may write over the entries its record names (home_free). */
static bool ctx_homes_free(const embi_paint_cache *c, const embi_pctx_rec *r)
{
    if (c->homes.len == 0) {
        return true;
    }
    const embi_element *el = embi_pb_frag_element(r->f);
    const uint32_t lo[T_COUNT] = {r->xf_lo, r->clip_lo, r->st_lo, r->rn_lo, r->sh_lo, r->sc_lo};
    const uint32_t hi[T_COUNT] = {r->xf_hi, r->clip_hi, r->st_hi, r->rn_hi, r->sh_hi, r->sc_hi};
    for (int t = 0; t < T_COUNT; t++) {
        if (!home_free(c, t, lo[t], hi[t], el)) {
            return false;
        }
    }
    return true;
}

/* Builds context ci again and replaces its range. False (the master is then useless: the caller builds it again) when
 * the context cannot be replaced in place. *changed is false when the context came out as it was. */
static bool rebuild_ctx(embi_paint_cache *c, const embi_layout_engine *e, const embi_document *doc, const embi_paint_cfg *cfg,
                        uint32_t ci, bool *changed)
{
    *changed = true;
    embi_dl *m = &c->master;
    embi_pctx_rec r = c->rec.data[ci];
    if (under_perspective(r.f)) {
        return false; /* the list is built again, with the perspective */
    }
    uint32_t sub_end = r.sub_end;
    uint32_t i0 = m->ctxs.data[ci].first, i1 = m->ctxs.data[ci].end;

    /* the records of the context and what it nests: from its marker to the first record of another context */
    uint32_t r0 = UINT32_MAX, r1 = 0;
    uint32_t from = 0;
    if (c->idx_valid && ci < c->crec.len && c->crec.data[ci] < c->prec.len && c->prec.data[c->crec.data[ci]].kind == EMBI_PR_CTX &&
        c->prec.data[c->crec.data[ci]].ctx == ci) {
        from = c->crec.data[ci]; /* the index names the marker record of the context */
    }
    for (uint32_t i = from; i < c->prec.len; i++) {
        const embi_prec *q = &c->prec.data[i];
        if (r0 == UINT32_MAX) {
            if (q->kind == EMBI_PR_CTX && q->ctx == ci) {
                r0 = i;
                r1 = i + 1;
            }
        } else if (q->ctx >= ci && q->ctx < sub_end) {
            r1 = i + 1;
        } else {
            break;
        }
    }
    if (r0 == UINT32_MAX) {
        return false; /* the records of the context were dropped (an isolated group): build the list again */
    }

    embi_dl s;
    scratch_open(c, &s);
    const tlens sv0 = tlens_of(&s);
    embi_pctx_vec srec = c->s_rec;
    srec.len = 0;
    embi_prec_vec sprec = c->s_prec;
    sprec.len = 0;
    embi_pst p;
    memset(&p, 0, sizeof p);
    p.rec = &srec;
    p.prec = &sprec;
    p.unrec = &c->unrec;
    p.ctlc = c->ctlc;
    p.sc = &c->sc;
    p.thash = &c->thash;
    p.svgc = c->svgc;
    p.ctl_phase = embi_incr_verify_mode() != 0 ? &c->ctl_phase : nullptr;
    uint32_t vclip;
    bool ok = embi_paint_begin(&p, &s, e, doc, cfg, false, &vclip);
    if (ok) {
        /* the group the context sits in is not repainted: its records are still flagged as those of a group */
        p.grp = (r.flags & EMBI_PCF_GRPIN) != 0 ? 1u : 0u;
        p.unsnap = (r.flags & EMBI_PCF_UNSNAPIN) != 0 ? 1u : 0u; /* nor is the animating transform around it */
        embi_paint_reenter(&p, r.f, r.kx, r.ky, r.xf_parent, r.clip_parent, 0);
        embi_paint_end(&p);
    }
    scratch_close(c, &s);
    c->s_rec = srec;
    c->s_prec = sprec;
    uint32_t new_n = s.items.len, old_n = i1 - i0;
    c->w_painted += new_n;
    uint32_t ncx = s.ctxs.len, ocx = sub_end - ci;
    if (!ok || m->own_runs.len != 0 || ncx == 0 || srec.len != ncx || (new_n == 0) != (old_n == 0)) {
        return false;
    }
    int64_t idelta = (int64_t)new_n - (int64_t)old_n;
    int64_t cdelta = (int64_t)ncx - (int64_t)ocx;
    const uint32_t nr = sprec.len, orr = r1 - r0;
    if (idelta == 0 && cdelta == 0 && nr == orr) {
        /* The context came out the size it was (a value changed: a color, a position): nothing moves. What it made in the tables
         * is written over what it made when it was built last, so that the tables do not grow with every frame, and the items,
         * contexts and records are written over the old ones. */
        tshift sh[T_COUNT];
        if (in_place_ok(&s, &sv0, &r, &srec.data[0], sh) && ctx_homes_free(c, &r)) {
            *changed = !replace_in_place(c, &s, &sv0, sh, ci, r0, i0, &r, &srec, &sprec);
            if (ci > 0) {
                forget_bounds_up(c, r.parent_ctx);
            }
            c->gen++;
            return true;
        }
    }
    c->splices++;
    c->w_copied += m->items.len - i1;
    /* the layer links of the items outside the range that point past it */
    for (uint32_t k = 0; k < m->items.len; k++) {
        if (k >= i0 && k < i1) {
            k = i1 - 1;
            continue;
        }
        embi_ditem *it = &m->items.data[k];
        if ((it->kind == EMBI_DI_LAYER_BEGIN || it->kind == EMBI_DI_LAYER_END) && it->aux >= i1) {
            it->aux = (uint32_t)((int64_t)it->aux + idelta);
        }
    }
    for (uint32_t k = 0; k < new_n; k++) {
        embi_ditem *it = &s.items.data[k];
        if (it->kind == EMBI_DI_LAYER_BEGIN || it->kind == EMBI_DI_LAYER_END) {
            it->aux += i0;
        }
    }
    /* the items */
    uint32_t tail = m->items.len - i1;
    embi_vec_reserve(&m->items, (uint32_t)((int64_t)m->items.len + (idelta > 0 ? idelta : 0)));
    if (tail > 0) {
        memmove(&m->items.data[i0 + new_n], &m->items.data[i1], (size_t)tail * sizeof(embi_ditem));
    }
    if (new_n > 0) {
        memcpy(&m->items.data[i0], s.items.data, (size_t)new_n * sizeof(embi_ditem));
    }
    m->items.len = (uint32_t)((int64_t)m->items.len + idelta);

    /* the contexts: the ancestors' ends, the contexts after, the replaced entries */
    for (uint32_t k = 0; k < ci; k++) {
        if (c->rec.data[k].sub_end > ci) {
            m->ctxs.data[k].end = (uint32_t)((int64_t)m->ctxs.data[k].end + idelta);
            c->rec.data[k].sub_end = (uint32_t)((int64_t)c->rec.data[k].sub_end + cdelta);
            c->rec.data[k].bbv = 0; /* it holds the context */
        }
    }
    for (uint32_t k = sub_end; k < m->ctxs.len; k++) {
        embi_dctx *x = &m->ctxs.data[k];
        x->first = (uint32_t)((int64_t)x->first + idelta);
        x->end = (uint32_t)((int64_t)x->end + idelta);
        embi_pctx_rec *q = &c->rec.data[k];
        if (x->parent >= sub_end) {
            x->parent = (uint32_t)((int64_t)x->parent + cdelta);
        }
        if (q->parent_ctx >= sub_end) {
            q->parent_ctx = (uint32_t)((int64_t)q->parent_ctx + cdelta);
        }
        q->sub_end = (uint32_t)((int64_t)q->sub_end + cdelta);
    }
    uint32_t ctail = m->ctxs.len - sub_end;
    embi_vec_reserve(&m->ctxs, (uint32_t)((int64_t)m->ctxs.len + (cdelta > 0 ? cdelta : 0)));
    embi_vec_reserve(&c->rec, (uint32_t)((int64_t)c->rec.len + (cdelta > 0 ? cdelta : 0)));
    if (ctail > 0) {
        memmove(&m->ctxs.data[ci + ncx], &m->ctxs.data[sub_end], (size_t)ctail * sizeof(embi_dctx));
        memmove(&c->rec.data[ci + ncx], &c->rec.data[sub_end], (size_t)ctail * sizeof(embi_pctx_rec));
    }
    for (uint32_t k = 0; k < ncx; k++) {
        embi_dctx x = s.ctxs.data[k];
        x.first += i0;
        x.end += i0;
        x.parent = k == 0 ? r.parent_ctx : x.parent + ci;
        m->ctxs.data[ci + k] = x;
        embi_pctx_rec q = srec.data[k];
        q.parent_ctx = k == 0 ? r.parent_ctx : q.parent_ctx + ci;
        q.sub_end += ci;
        c->rec.data[ci + k] = q;
    }
    m->ctxs.len = (uint32_t)((int64_t)m->ctxs.len + cdelta);
    c->rec.len = m->ctxs.len;

    /* the records: those of the replaced contexts are replaced, those after move with the items and the context indices */
    int64_t rdelta = (int64_t)nr - (int64_t)orr;
    for (uint32_t i = r1; i < c->prec.len; i++) {
        embi_prec *q = &c->prec.data[i];
        q->first = (uint32_t)((int64_t)q->first + idelta);
        if (q->ctx >= sub_end) {
            q->ctx = (uint32_t)((int64_t)q->ctx + cdelta);
        }
    }
    uint32_t rtail = c->prec.len - r1;
    embi_vec_reserve(&c->prec, (uint32_t)((int64_t)c->prec.len + (rdelta > 0 ? rdelta : 0)));
    if (rtail > 0) {
        memmove(&c->prec.data[r0 + nr], &c->prec.data[r1], (size_t)rtail * sizeof(embi_prec));
    }
    for (uint32_t k = 0; k < nr; k++) {
        embi_prec q = sprec.data[k];
        q.first += i0;
        q.ctx += ci;
        c->prec.data[r0 + k] = q;
    }
    c->prec.len = (uint32_t)((int64_t)c->prec.len + rdelta);
    c->idx_valid = false;
    c->layers_valid = false;
    c->gen++;
    return true;
}

/* ------------------------------------------------------------------ the index of the records */

static void index_build(embi_paint_cache *c)
{
    if (c->idx_valid) {
        return;
    }
    embi_hashmap_clear(&c->emap);
    embi_vec_clear(&c->ctl_ids);
    for (uint32_t i = 0; i < c->prec.len; i++) {
        embi_prec *r = &c->prec.data[i];
        r->next = 0;
        if (r->el == nullptr) {
            continue;
        }
        bool added = false;
        uint64_t *head = embi_hashmap_ref(&c->emap, (uint64_t)(uintptr_t)r->el, 0, &added);
        r->next = (uint32_t)*head;
        *head = (uint64_t)i + 1u;
        if ((r->flags & EMBI_PRF_CTL) != 0) {
            embi_vec_push(&c->ctl_ids, i);
        }
    }
    /* the contexts: by element, and the marker record of each */
    embi_hashmap_clear(&c->cmap);
    embi_vec_clear(&c->crec);
    for (uint32_t k = 0; k < c->rec.len; k++) {
        embi_vec_push(&c->crec, UINT32_MAX);
        const embi_element *el = c->rec.data[k].f != nullptr ? embi_pb_frag_element(c->rec.data[k].f) : nullptr;
        if (el != nullptr) {
            bool added = false;
            uint64_t *v = embi_hashmap_ref(&c->cmap, (uint64_t)(uintptr_t)el, 0, &added);
            *v = added ? (uint64_t)k + 1u : (uint64_t)UINT32_MAX;
        }
    }
    for (uint32_t i = 0; i < c->prec.len; i++) {
        const embi_prec *r = &c->prec.data[i];
        if (r->kind == EMBI_PR_CTX && r->ctx < c->crec.len) {
            c->crec.data[r->ctx] = i;
        }
    }
    c->idx_valid = true;
}

static void layers_build(embi_paint_cache *c)
{
    if (c->layers_valid) {
        return;
    }
    embi_vec_clear(&c->layer_pos);
    const embi_dl *m = &c->master;
    for (uint32_t i = 0; i < m->items.len; i++) {
        uint8_t k = m->items.data[i].kind;
        if (k == EMBI_DI_LAYER_BEGIN || k == EMBI_DI_LAYER_END) {
            embi_vec_push(&c->layer_pos, i);
        }
    }
    c->layers_valid = true;
}

/* ------------------------------------------------------------------ patches */

typedef struct plan {
    const embi_layout_engine *e;
    embi_dl s;
    embi_pst p;
    float scale;
    bool open;
    bool color_only; /* the element being planned changed its color and nothing else */
} plan;

static bool plan_open(embi_paint_cache *c, const embi_layout_engine *e, const embi_document *doc, const embi_paint_cfg *cfg,
                      plan *pl)
{
    memset(pl, 0, sizeof *pl);
    pl->e = e;
    scratch_open(c, &pl->s);
    pl->p.sc = &c->sc;
    pl->p.ctlc = c->ctlc;
    pl->p.thash = &c->thash;
    pl->p.svgc = c->svgc;
    pl->p.ctl_phase = embi_incr_verify_mode() != 0 ? &c->ctl_phase : nullptr;
    pl->scale = cfg != nullptr && cfg->scale > 0.0f ? cfg->scale : 1.0f;
    uint32_t vclip;
    if (!embi_paint_begin(&pl->p, &pl->s, e, doc, cfg, false, &vclip)) {
        scratch_close(c, &pl->s);
        return false;
    }
    pl->open = true;
    return true;
}

static void plan_close(embi_paint_cache *c, plan *pl)
{
    if (!pl->open) {
        return;
    }
    embi_paint_end(&pl->p);
    scratch_close(c, &pl->s);
    pl->open = false;
}

static void dmg_add(embi_paint_cache *c, const plan *pl, const embi_ditem *it)
{
    float pad = 1.0f / pl->scale;
    if (it->kind == EMBI_DI_TEXT) {
        pad += 0.25f * it->rect[3];
    }
    rect4 b;
    if (embi_paint_item_bounds(&pl->s, it, pad, b.r)) {
        embi_vec_push(&c->pdmg, b);
    }
}

static bool has_layer(const embi_ditem *it, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) {
        if (it[i].kind == EMBI_DI_LAYER_BEGIN || it[i].kind == EMBI_DI_LAYER_END) {
            return true;
        }
    }
    return false;
}

static bool stops_same(const embi_dl *d, uint32_t a, uint32_t b, uint32_t n)
{
    if (a + n > d->stops.len || b + n > d->stops.len) {
        return false;
    }
    for (uint32_t i = 0; i < n; i++) {
        if (d->stops.data[a + i].offset != d->stops.data[b + i].offset || d->stops.data[a + i].color != d->stops.data[b + i].color) {
            return false;
        }
    }
    return true;
}

static bool shadow_same(const embi_dl *d, uint32_t a, uint32_t b)
{
    if (a >= d->shadows.len || b >= d->shadows.len) {
        return false;
    }
    const embi_dshadow *s = &d->shadows.data[a], *t = &d->shadows.data[b];
    return same_f(s->shape, t->shape, 4) && same_f(s->shape_radii, t->shape_radii, 4) && same_f(s->clip, t->clip, 4) &&
           same_f(s->clip_radii, t->clip_radii, 4) && same_f(&s->sigma, &t->sigma, 1);
}

/* Damages the items of the outermost opacity group around context k: a group whose number of items changes has markers that
 * pair otherwise, and a full diff damages it whole. */
static void group_damage(embi_paint_cache *c, const plan *pl, uint32_t k)
{
    const embi_dl *m = &c->master;
    uint32_t g = UINT32_MAX;
    for (uint32_t x = k; x < c->rec.len; x = m->ctxs.data[x].parent) {
        if ((c->rec.data[x].flags & EMBI_PCF_LAYER) != 0) {
            g = x;
        }
        if (x == 0) {
            break;
        }
    }
    if (g == UINT32_MAX) {
        return;
    }
    for (uint32_t i = m->ctxs.data[g].first; i < m->ctxs.data[g].end && i < m->items.len; i++) {
        if (m->items.data[i].kind != EMBI_DI_LAYER_BEGIN && m->items.data[i].kind != EMBI_DI_LAYER_END) {
            dmg_add(c, pl, &m->items.data[i]);
        }
    }
}

/* Whether the innermost opacity group around context k (the group of k or of the nearest context above it that has one) keeps
 * two items or more when the edits planned so far and one that adds delta items are made: it then closes as it did. Notes the
 * delta when it does, and damages the groups around when their number of items changes. */
static bool group_keeps(embi_paint_cache *c, const plan *pl, uint32_t k, int64_t delta)
{
    const embi_dl *m = &c->master;
    if (delta != 0) {
        group_damage(c, pl, k);
    }
    for (uint32_t x = k; x < c->rec.len; x = m->ctxs.data[x].parent) {
        if ((c->rec.data[x].flags & EMBI_PCF_LAYER) != 0) {
            const embi_dctx *g = &m->ctxs.data[x];
            if (g->end < g->first + 2u || m->items.data[g->first].kind != EMBI_DI_LAYER_BEGIN) {
                return false;
            }
            int64_t n = (int64_t)g->end - (int64_t)g->first - 2 + delta;
            uint32_t at = UINT32_MAX;
            for (uint32_t i = 0; i < c->grp_delta.len; i += 2) {
                if (c->grp_delta.data[i] == x) {
                    at = i;
                    n += (int32_t)c->grp_delta.data[i + 1];
                }
            }
            if (n < 2) {
                return false;
            }
            if (at == UINT32_MAX) {
                embi_vec_push(&c->grp_delta, x);
                embi_vec_push(&c->grp_delta, (uint32_t)(int32_t)delta);
            } else {
                c->grp_delta.data[at + 1] = (uint32_t)((int32_t)c->grp_delta.data[at + 1] + (int32_t)delta);
            }
            return true;
        }
        if (x == 0) {
            break;
        }
    }
    return false;
}

/* Repeats the call of record ri into the scratch list and plans the edit of the master: false when it cannot be made alone. */
static bool plan_record(embi_paint_cache *c, plan *pl, uint32_t ri)
{
    embi_prec *r = &c->prec.data[ri];
    embi_dl *s = &pl->s;
    const embi_dl *m = &c->master;
    if (r->first + r->count > m->items.len) {
        return false;
    }
    const tlens sv = tlens_of(s);
    s->items.len = 0;
    s->ctxs.len = 0;
    if (pl->color_only && r->kind == EMBI_PR_SELF && (r->flags & EMBI_PRF_CTL) == 0 && embi_pb_self_color_free(r->f)) {
        c->n_color_skips++;
        return true; /* its color changed and nothing this call paints reads it: its items are as they were */
    }
    pl->p.cur_ctx = r->ctx;
    pl->p.ctl_flags = 0;
    embi_paint_replay(&pl->p, r);
    /* a repeat that made a context, a scroll container or a plane is not an edit of items alone: the checks below refuse it
     * and the tables it grew are cut back (the fallback is the guard, there is nothing to assert before the repeat) */
    /* the control's state as of now (a blink of the caret finds the focused control by it): written with the edit */
    const uint8_t nflags = (uint8_t)((r->flags & ~(EMBI_PRF_CTL | EMBI_PRF_FOCUSED)) | pl->p.ctl_flags);
    embi_ditem *nw = s->items.data;
    const uint32_t nn = s->items.len;
    const embi_ditem *od = m->items.data + r->first;
    const uint32_t on = r->count;
    if (s->ctxs.len != 0 || s->scrolls.len != sv.scrolls || s->planes.len != sv.planes || s->fx_items != sv.fx_items || has_layer(nw, nn) ||
        has_layer(od, on)) {
        tlens_restore(s, &sv);
        return false;
    }
    if ((r->flags & EMBI_PRF_GROUPED) != 0) {
        /* inside an opacity group the items may change but not their number or kinds while the group may close otherwise (a
         * group left with one item folds its opacity into it, with none it goes): the markers and the contexts around stay
         * valid. A group that keeps two items or more closes as it did whatever they are. */
        bool same = nn == on;
        for (uint32_t q = 0; same && q < nn; q++) {
            same = nw[q].kind == od[q].kind && nw[q].flags == od[q].flags && nw[q].sub == od[q].sub;
        }
        if (!same && !group_keeps(c, pl, r->ctx, (int64_t)nn - (int64_t)on)) {
            tlens_restore(s, &sv);
            return false;
        }
    }
    /* what is the same at the start and at the end of the call's items stays as it is */
    uint32_t pre = 0, mn = on < nn ? on : nn;
    while (pre < mn && item_same(s, &od[pre], s, &nw[pre], false)) {
        pre++;
    }
    uint32_t suf = 0;
    while (suf < mn - pre && item_same(s, &od[on - 1 - suf], s, &nw[nn - 1 - suf], false)) {
        suf++;
    }
    const uint32_t mo = on - pre - suf, mnw = nn - pre - suf;
    if (mo == 0 && mnw == 0) {
        tlens_restore(s, &sv); /* nothing changed: the entries the repeat made are not named */
        if (nflags != r->flags) {
            patch_op fo = {ri, r->first, 0, 0, c->pitems.len, nflags};
            embi_vec_push(&c->ops, fo);
        }
        return true;
    }
    embi_ditem *mid = nw + pre;
    /* a new item names the entries of the old ones when they are the same (the table does not grow for a blink) */
    for (uint32_t k = 0; k < mnw; k++) {
        embi_ditem *it = &mid[k];
        bool dc = false, dx = false, dr = false, dt = false;
        for (uint32_t j = 0; j < on; j++) {
            const embi_ditem *o = &od[j];
            if (!dc && it->clip != o->clip && clip_same(s, o->clip, s, it->clip, false)) {
                it->clip = o->clip;
                dc = true;
            }
            if (!dx && it->xform != o->xform && xform_same(s, o->xform, s, it->xform, false)) {
                it->xform = o->xform;
                dx = true;
            }
            if (!dr && it->kind == EMBI_DI_TEXT && o->kind == EMBI_DI_TEXT && it->aux != o->aux && it->aux < s->runs.len &&
                o->aux < s->runs.len && s->runs.data[it->aux] == s->runs.data[o->aux]) {
                it->aux = o->aux;
                dr = true;
            }
            if (!dt && it->kind == o->kind) {
                switch (it->kind) {
                case EMBI_DI_GRADIENT:
                    if (it->aux != o->aux && it->aux2 == o->aux2 && stops_same(s, o->aux, it->aux, it->aux2)) {
                        it->aux = o->aux;
                        dt = true;
                    }
                    break;
                case EMBI_DI_SHADOW:
                    if (it->aux != o->aux && shadow_same(s, o->aux, it->aux)) {
                        it->aux = o->aux;
                        dt = true;
                    }
                    break;
                case EMBI_DI_PATH:
                    if (it->aux2 != o->aux2 && it->aux3 == o->aux3 && stops_same(s, o->aux2, it->aux2, it->aux3)) {
                        it->aux2 = o->aux2;
                    }
                    if (it->aux != o->aux && it->aux < s->paths.len && o->aux < s->paths.len &&
                        s->paths.data[it->aux].hash == s->paths.data[o->aux].hash) {
                        it->aux = o->aux;
                    }
                    break;
                default:
                    break;
                }
            }
        }
    }
    /* the entries the repeat made that the new items do not name go */
    uint32_t mc = 0, mx = 0, mr = 0, msh = 0, mst = 0, mp = 0;
    bool img = false;
    for (uint32_t k = 0; k < mnw; k++) {
        const embi_ditem *it = &mid[k];
        mc = it->clip + 1 > mc ? it->clip + 1 : mc;
        mx = it->xform + 1 > mx ? it->xform + 1 : mx;
        switch (it->kind) {
        case EMBI_DI_TEXT:
            mr = it->aux + 1 > mr ? it->aux + 1 : mr;
            break;
        case EMBI_DI_SHADOW:
            msh = it->aux + 1 > msh ? it->aux + 1 : msh;
            break;
        case EMBI_DI_GRADIENT:
            mst = it->aux + it->aux2 > mst ? it->aux + it->aux2 : mst;
            break;
        case EMBI_DI_PATH:
            mp = it->aux + 1 > mp ? it->aux + 1 : mp;
            mst = it->aux2 + it->aux3 > mst ? it->aux2 + it->aux3 : mst;
            break;
        case EMBI_DI_IMAGE:
            img = true;
            break;
        default:
            break;
        }
    }
    if (mc <= sv.clips) {
        s->clips.len = sv.clips;
    }
    if (mx <= sv.xforms) {
        s->xforms.len = sv.xforms;
    }
    if (mr <= sv.runs) {
        s->runs.len = sv.runs;
    }
    if (msh <= sv.shadows) {
        s->shadows.len = sv.shadows;
    }
    if (mst <= sv.stops) {
        s->stops.len = sv.stops;
    }
    if (mp <= sv.paths) {
        embi_dl_trim_paths(s, sv.paths);
    }
    if (!img) {
        s->urls.len = sv.urls;
        s->urltext.len = sv.urltext;
    }
    for (uint32_t j = 0; j < mo; j++) {
        dmg_add(c, pl, &od[pre + j]);
    }
    for (uint32_t k = 0; k < mnw; k++) {
        dmg_add(c, pl, &mid[k]);
    }
    patch_op op = {ri, r->first + pre, mo, mnw, c->pitems.len, nflags};
    embi_vec_reserve(&c->pitems, c->pitems.len + mnw);
    if (mnw > 0) {
        memcpy(&c->pitems.data[c->pitems.len], mid, (size_t)mnw * sizeof *mid);
    }
    c->pitems.len += mnw;
    embi_vec_push(&c->ops, op);
    return true;
}

/* Plans the repaint of element el alone: false when it must be painted by context. */
static bool plan_element(embi_paint_cache *c, plan *pl, const embi_element *el)
{
    uint64_t head = 0;
    uint64_t lv = 0;
    const bool lite = embi_hashmap_len(&c->lite) > 0 && embi_hashmap_get(&c->lite, (uint64_t)(uintptr_t)el, &lv);
    pl->color_only = lite && (lv & 2u) != 0;
    if (embi_hashmap_get(&c->unrec, (uint64_t)(uintptr_t)el, &head)) {
        WHY(c, EMBI_PW_UNREC);
        return false; /* it has a part that is not recorded (inside a group, a table part, hidden) */
    }
    if (!embi_hashmap_get(&c->emap, (uint64_t)(uintptr_t)el, &head) || head == 0) {
        /* Nothing of it was recorded. That is right for an element without a box (display: none, a head element), whose paint
         * the layout did not change. An element that has a box but no record has a part the walk did not report (a call that
         * is made some other way): its paint is not known, so its context is built again. */
        embi_rectf bx;
        if (embi_layout_border_box(pl->e, el, &bx)) {
            WHY(c, EMBI_PW_NORECORD);
            return false;
        }
        return true;
    }
    for (uint32_t i = (uint32_t)head; i != 0; i = c->prec.data[i - 1].next) {
        const embi_prec *r = &c->prec.data[i - 1];
        if ((r->flags & EMBI_PRF_UNSAFE) != 0) {
            WHY(c, EMBI_PW_UNSAFE);
            return false;
        }
        if ((r->flags & EMBI_PRF_OWN) != 0 && !lite) {
            WHY(c, EMBI_PW_OWN);
            return false;
        }
        if (r->kind == EMBI_PR_SELF && embi_paint_frag_risky(&pl->p, r->f, lite)) {
            WHY(c, EMBI_PW_RISKY);
            return false;
        }
    }
    /* when one of the records cannot be planned, the element is built by context: the edits its other records planned go,
     * and the group sizes they noted with them (a later element's edits count the groups as they are) */
    embi_vec_reserve(&c->grp_save, c->grp_delta.len);
    if (c->grp_delta.len > 0) {
        memcpy(c->grp_save.data, c->grp_delta.data, (size_t)c->grp_delta.len * sizeof(uint32_t));
    }
    c->grp_save.len = c->grp_delta.len;
    const uint32_t ops0 = c->ops.len, pitems0 = c->pitems.len;
    for (uint32_t i = (uint32_t)head; i != 0; i = c->prec.data[i - 1].next) {
        if (!plan_record(c, pl, i - 1)) {
            WHY(c, EMBI_PW_EDIT);
            if (c->grp_save.len > 0) {
                memcpy(c->grp_delta.data, c->grp_save.data, (size_t)c->grp_save.len * sizeof(uint32_t));
            }
            c->grp_delta.len = c->grp_save.len;
            c->ops.len = ops0;
            c->pitems.len = pitems0;
            return false;
        }
    }
    return true;
}

/* Whether an ancestor of el is left to its context's rebuild. el is then left to it too, unplanned: the contexts that hold its
 * fragments are the ancestor's or nested in it, which that rebuild makes again (or, for a fragment that leaves the ancestor's
 * context, one of their own). The targets come in tree order, so the rows of a list whose contexts are rebuilt do not plan
 * their children. */
static bool ancestor_dirty(const embi_paint_cache *c, const embi_element *el)
{
    if (embi_hashmap_len(&c->dirty) == 0) {
        return false;
    }
    for (const embi_node *n = el->base.parent; n != nullptr; n = n->parent) {
        uint64_t v = 0;
        if (n->type == EMBI_NODE_ELEMENT && embi_hashmap_get(&c->dirty, (uint64_t)(uintptr_t)n, &v)) {
            return true;
        }
    }
    return false;
}

static void add_target(embi_paint_cache *c, const embi_element *el, uint8_t lite)
{
    if (embi_hashmap_put(&c->seen, (uint64_t)(uintptr_t)el, 1)) {
        embi_vec_push(&c->targets, el);
        if (lite != 0) {
            (void)embi_hashmap_put(&c->lite, (uint64_t)(uintptr_t)el, lite);
        }
    } else if (lite == 0) {
        (void)embi_hashmap_remove(&c->lite, (uint64_t)(uintptr_t)el);
    } else {
        uint64_t old = 0;
        if (embi_hashmap_get(&c->lite, (uint64_t)(uintptr_t)el, &old)) {
            (void)embi_hashmap_put(&c->lite, (uint64_t)(uintptr_t)el, 1u | (old & lite & 2u)); /* both: color only when both are */
        }
    }
}

/* Plans the repaint of the dirty elements and of the controls the caller touched. The elements that cannot be painted alone
 * are left in c->dirty. False when the list has to be built again (the root or body is dirty). *opened says that pl is open. */
static bool plan_targets(embi_paint_cache *c, const embi_layout_engine *e, const embi_document *doc, const embi_paint_cfg *cfg,
                         embi_element *const *els, const uint8_t *lite, uint32_t nels, plan *pl, bool *opened)
{
    *opened = false;
    embi_vec_clear(&c->ops);
    embi_vec_clear(&c->grp_delta);
    embi_vec_clear(&c->pitems);
    embi_vec_clear(&c->pdmg);
    embi_vec_clear(&c->targets);
    embi_hashmap_clear(&c->dirty);
    embi_hashmap_clear(&c->seen);
    embi_hashmap_clear(&c->lite);
    for (uint32_t i = 0; i < nels; i++) {
        const embi_element *el = els[i];
        if (embi_pb_named(el, "html") || embi_pb_named(el, "body")) {
            WHY(c, EMBI_PW_ROOT);
            return false; /* the canvas background may come from them */
        }
        add_target(c, el, lite != nullptr ? lite[i] : 0u);
    }
    index_build(c);
    if (c->touch != 0) {
        /* the controls whose state the caller knows changed (a caret blink: the focused one) */
        for (uint32_t i = 0; i < c->ctl_ids.len; i++) {
            const embi_prec *r = &c->prec.data[c->ctl_ids.data[i]];
            if (c->touch >= EMBI_TOUCH_CONTROLS || (r->flags & EMBI_PRF_FOCUSED) != 0) {
                add_target(c, r->el, 0);
            }
        }
    }
    if (c->touch != 0) {
        /* a control painted without a record (inside a group, or with an opacity or a filter of its own) cannot be repainted
         * alone: its context is built again */
        embi_hashmap_iter it = embi_hashmap_iter_begin(&c->unrec);
        uint64_t key = 0, val = 0;
        while (embi_hashmap_iter_next(&it, &key, &val)) {
            if ((val & EMBI_PRF_CTL) != 0 && (c->touch >= EMBI_TOUCH_CONTROLS || (val & EMBI_PRF_FOCUSED) != 0)) {
                add_target(c, (const embi_element *)(uintptr_t)key, 0);
            }
        }
    }
    c->touch = 0;
    if (c->targets.len == 0) {
        return true;
    }
    if (!plan_open(c, e, doc, cfg, pl)) {
        WHY(c, EMBI_PW_PLAN_OPEN);
        return false;
    }
    *opened = true;
    for (uint32_t i = 0; i < c->targets.len; i++) {
        const embi_element *el = c->targets.data[i];
        if (ancestor_dirty(c, el) || !plan_element(c, pl, el)) {
            (void)embi_hashmap_put(&c->dirty, (uint64_t)(uintptr_t)el, 1);
        }
    }
    return true;
}

static int cmp_op_desc(const void *a, const void *b)
{
    const patch_op *x = a, *y = b;
    if (x->pos != y->pos) {
        return x->pos > y->pos ? -1 : 1;
    }
    return x->rec > y->rec ? -1 : (x->rec < y->rec ? 1 : 0);
}

static bool in_chain(const embi_dl *d, uint32_t from, uint32_t k)
{
    for (uint32_t x = from;; x = d->ctxs.data[x].parent) {
        if (x == k) {
            return true;
        }
        if (x == 0) {
            return false;
        }
    }
}

/* Whether context k, which starts where items are inserted into record rec (of context ctx), comes after the record in paint
 * order, so that it moves with the items after the insertion. Its marker record says so: an empty context painted just before
 * the record (a sticky inline, whose items its line painted) starts there too and keeps its place. Without the index, the
 * contexts that hold the record keep their start and the others move. */
static bool ctx_after_record(const embi_paint_cache *c, const embi_dl *d, uint32_t ctx, uint32_t k, uint32_t rec)
{
    if (c->idx_valid && k < c->crec.len && c->crec.data[k] < c->prec.len) {
        return c->crec.data[k] > rec;
    }
    return !in_chain(d, ctx, k);
}

/* One edit of the items of d (the master or the list handed out): the context table and the layer links follow it. The layer
 * markers are those of c->layer_pos (their positions before the edit). */
static void op_apply(embi_paint_cache *c, embi_dl *d, uint32_t ctx, const patch_op *op)
{
    /* (an edit that adds no items may come with no array: no offset from a null pointer) */
    const embi_ditem *nw = op->new_n > 0 ? c->pitems.data + op->off : c->pitems.data;
    const uint32_t pos = op->pos, q = op->pos + op->old_n;
    const int64_t delta = (int64_t)op->new_n - (int64_t)op->old_n;
    if (delta == 0) {
        if (op->new_n > 0) {
            memcpy(&d->items.data[pos], nw, (size_t)op->new_n * sizeof *nw);
        }
        return;
    }
    const uint32_t len = d->items.len;
    embi_vec_reserve(&d->items, (uint32_t)((int64_t)len + (delta > 0 ? delta : 0)));
    if (len > q) {
        memmove(&d->items.data[pos + op->new_n], &d->items.data[q], (size_t)(len - q) * sizeof(embi_ditem));
    }
    if (op->new_n > 0) {
        memcpy(&d->items.data[pos], nw, (size_t)op->new_n * sizeof *nw);
    }
    d->items.len = (uint32_t)((int64_t)len + delta);
    for (uint32_t i = 0; i < c->layer_pos.len; i++) {
        uint32_t at = c->layer_pos.data[i];
        embi_ditem *it = &d->items.data[at >= q ? (uint32_t)((int64_t)at + delta) : at];
        if (it->aux >= q) {
            it->aux = (uint32_t)((int64_t)it->aux + delta);
        }
    }
    for (uint32_t k = 0; k < d->ctxs.len; k++) {
        embi_dctx *x = &d->ctxs.data[k];
        if (x->first >= q && (x->first > q || op->old_n > 0 || ctx_after_record(c, d, ctx, k, op->rec))) {
            x->first = (uint32_t)((int64_t)x->first + delta);
            x->end = (uint32_t)((int64_t)x->end + delta);
        }
    }
    for (uint32_t k = ctx;; k = d->ctxs.data[k].parent) {
        /* the contexts that hold the edit grow or shrink with it; a context that starts where it is keeps its start */
        embi_dctx *x = &d->ctxs.data[k];
        if (!(x->first >= q && (x->first > q || op->old_n > 0))) {
            x->end = (uint32_t)((int64_t)x->end + delta);
        }
        if (k == 0) {
            break;
        }
    }
}

/* Applies the planned edits to the master and, when given, to the list that was handed out last (the same items). */
static void ops_apply(embi_paint_cache *c, embi_dl *list)
{
    if (c->ops.len == 0) {
        return;
    }
    qsort(c->ops.data, c->ops.len, sizeof(patch_op), cmp_op_desc);
    layers_build(c);
    uint32_t items = 0;
    for (uint32_t i = 0; i < c->ops.len; i++) {
        const patch_op *op = &c->ops.data[i];
        embi_prec *r = &c->prec.data[op->rec];
        const int64_t delta = (int64_t)op->new_n - (int64_t)op->old_n;
        op_apply(c, &c->master, r->ctx, op);
        if (list != nullptr) {
            op_apply(c, list, r->ctx, op);
        }
        r->ibv = 0;
        forget_bounds_up(c, r->ctx);
        r->count = (uint32_t)((int64_t)r->count + delta);
        r->flags = op->flags;
        items += op->old_n > op->new_n ? op->old_n : op->new_n;
        if (delta != 0) {
            const uint32_t q = op->pos + op->old_n;
            for (uint32_t k = op->rec + 1; k < c->prec.len; k++) {
                c->prec.data[k].first = (uint32_t)((int64_t)c->prec.data[k].first + delta);
            }
            for (uint32_t k = 0; k < c->layer_pos.len; k++) {
                if (c->layer_pos.data[k] >= q) {
                    c->layer_pos.data[k] = (uint32_t)((int64_t)c->layer_pos.data[k] + delta);
                }
            }
        }
    }
    c->last_patch_items = items;
}

/* The master's tables that an in-place edit of the list needs: the list takes the entries the master gained. False when the
 * list is not at the state the master was at (a table that must not have changed did, or the list has more). */
static bool list_tables_ok(const embi_dl *list, const embi_dl *m)
{
    return list->scrolls.len == m->scrolls.len && list->fx.len == m->fx.len && list->planes.len == m->planes.len &&
           list->cpaths.len == m->cpaths.len && list->curves.len == m->curves.len && list->paths.len <= m->paths.len &&
           list->fx_items == m->fx_items && list->clips.len <= m->clips.len && list->xforms.len <= m->xforms.len &&
           list->stops.len <= m->stops.len && list->shadows.len <= m->shadows.len && list->runs.len <= m->runs.len &&
           list->urls.len <= m->urls.len && list->urltext.len <= m->urltext.len;
}

#define TAIL_VEC(dst, src, f)                                                                                          \
    do {                                                                                                               \
        uint32_t n0_ = (dst)->f.len, n1_ = (src)->f.len;                                                               \
        if (n1_ > n0_) {                                                                                               \
            embi_vec_reserve(&(dst)->f, n1_);                                                                          \
            memcpy(&(dst)->f.data[n0_], &(src)->f.data[n0_], (size_t)(n1_ - n0_) * sizeof((src)->f.data[0]));          \
            (dst)->f.len = n1_;                                                                                        \
        }                                                                                                              \
    } while (0)

static void list_take_tables(embi_dl *list, const embi_dl *m)
{
    list->scroll_rigid = list->scroll_rigid || m->scroll_rigid; /* a call made while patching may have set it */
    TAIL_VEC(list, m, clips);
    TAIL_VEC(list, m, xforms);
    TAIL_VEC(list, m, stops);
    TAIL_VEC(list, m, shadows);
    TAIL_VEC(list, m, runs);
    TAIL_VEC(list, m, urls);
    TAIL_VEC(list, m, urltext);
    embi_dl_take_paths(list, m);
}

/* ------------------------------------------------------------------ the incremental call */

/* Whether the master can be edited at all, and is at the offsets of the scroll containers now. */
static bool master_ok(embi_paint_cache *c)
{
    embi_dl *m = &c->master;
    if (m->clips.len > 2u * c->base_clips + 256u || m->xforms.len > 2u * c->base_xforms + 256u ||
        m->stops.len > 2u * c->base_stops + 1024u || m->runs.len > 2u * c->base_runs + 1024u ||
        m->urls.len > 2u * c->base_urls + 256u || m->paths.len > 2u * c->base_paths + 256u || m->shadows.len > 2u * c->base_shadows + 256u ||
        m->scrolls.len > 2u * c->base_scrolls + 64u || m->ctxs.len != c->rec.len ||
        m->planes.len != 0 /* R3c: contexts painted inside 3D planes are not re-entered alone */ ||
        m->fx_items != 0 /* R3a: filter groups and backdrops are rebuilt with the whole list */) {
        return false;
    }
    /* The offsets the master was built for are those of the fragments now (a scroll goes through embi_paint_document_scroll). */
    for (uint32_t i = 0; i < m->scrolls.len; i++) {
        const embi_dscroll *n = &m->scrolls.data[i];
        const embi_frag *f = (const embi_frag *)(uintptr_t)n->key;
        if (embi_scroll_quantize(embi_frag_sx(f), c->cfg_scale) != n->sx ||
            embi_scroll_quantize(embi_frag_sy(f), c->cfg_scale) != n->sy) {
            return false;
        }
    }
    return true;
}

static bool cfg_same(const embi_paint_cache *c, const embi_paint_cfg *cfg)
{
    return cfg != nullptr && cfg->viewport_w == c->cfg_vw && cfg->viewport_h == c->cfg_vh && cfg->scale == c->cfg_scale &&
           cfg->focus_rgba == c->cfg_focus;
}

/* The most dirty contexts of a frame built again one by one (each in place, or spliced in when it came out another size);
 * more are built in one pass (rebuild_batch). */
enum { SPLICE_MAX = 8 };

static bool full_build(embi_paint_cache *c, const embi_layout_engine *e, const embi_document *doc, const embi_paint_cfg *cfg,
                       uint64_t serial);

/* Whether the damage of the change the call made to the master can be told from the bounds of its items. Not when the list
 * has filter groups or backdrops (a blur spreads beyond its items, a backdrop reads what is under it) or 3D planes (their
 * items are in the planes' own space): the full diff of the lists redraws the whole view for them, and so must the damage the
 * cache gives. The comparison of contexts by their items does not compare the filter, plane and clip path tables either. Nor
 * when the change made a part that depends on the scroll offsets (a list that had one before keeps its damage: what it
 * paints is at the offsets now, as the diff sees it). */
static bool damage_from_items(const embi_paint_cache *c)
{
    const embi_dl *m = &c->master;
    return m->fx_items == 0 && m->planes.len == 0 && (!m->scroll_rigid || c->rigid0);
}

/* Whether context a of list x and context b of list y paint the same: the same items, naming the same entries. */
static bool ctx_same(const embi_dl *x, uint32_t a, const embi_dl *y, uint32_t b)
{
    const embi_dctx *p = &x->ctxs.data[a], *q = &y->ctxs.data[b];
    if (p->end - p->first != q->end - q->first || p->end > x->items.len || q->end > y->items.len) {
        return false;
    }
    for (uint32_t i = 0; i < p->end - p->first; i++) {
        if (!item_same(x, &x->items.data[p->first + i], y, &y->items.data[q->first + i], false)) {
            return false;
        }
    }
    return true;
}

/* The dirty contexts todo[0, left) not built yet, and those built before, are built with the whole list. The damage stays theirs:
 * what they covered before (pushed for those built) and what the contexts of the same fragments (todo_f, taken before the first
 * rebuild: a splice moves the indices of the contexts after it) cover in the new list, but for those not built yet that came
 * out as they were (the list before is kept in c->old to compare them). The layout said the contexts are the ones the list had
 * (no stacking flag changed), so nothing else moves. */
static bool rebuild_whole(embi_paint_cache *c, const embi_layout_engine *e, const embi_document *doc, const embi_paint_cfg *cfg,
                          float scale, uint32_t left)
{
    embi_hashmap_clear(&c->ctxmap);
    for (uint32_t j = 0; j < c->todo_f.len; j++) {
        (void)embi_hashmap_put(&c->ctxmap, (uint64_t)(uintptr_t)c->todo_f.data[j], (uint64_t)j + 1u);
    }
    embi_dl prev = c->master;
    c->master = c->old;
    const bool built = full_build(c, e, doc, cfg, c->serial);
    if (built) {
        uint32_t found = 0;
        for (uint32_t k = 0; k < c->rec.len; k++) {
            uint64_t v = 0;
            if (!embi_hashmap_get(&c->ctxmap, (uint64_t)(uintptr_t)c->rec.data[k].f, &v)) {
                continue;
            }
            const uint32_t j = (uint32_t)v - 1u;
            rect4 b;
            if (j < left) {
                /* below the context that was spliced in: its index in the list before did not move */
                const uint32_t was = c->todo.data[j];
                found++;
                if (was < prev.ctxs.len && ctx_same(&prev, was, &c->master, k)) {
                    continue;
                }
                if (was < prev.ctxs.len && dl_ctx_bounds(&prev, scale, was, b.r)) {
                    embi_vec_push(&c->pdmg, b);
                }
            }
            if (ctx_bounds(c, scale, k, b.r)) {
                embi_vec_push(&c->pdmg, b);
            }
        }
        for (uint32_t j = 0; j < left && found != left; j++) {
            /* a context that is not in the new list (the layout says it is): what it covered before, for all of them */
            rect4 b;
            if (c->todo.data[j] < prev.ctxs.len && dl_ctx_bounds(&prev, scale, c->todo.data[j], b.r)) {
                embi_vec_push(&c->pdmg, b);
            }
        }
    }
    /* the list before keeps its arrays for the next time */
    embi_dl_reset(&prev);
    c->old = prev;
    if (!built) {
        return false;
    }
    if (!damage_from_items(c)) {
        c->dmg_unknown = true; /* the caller compares the lists */
    }
    c->whole = true;
    return true;
}

/* ------------------------------------------------------------------ many contexts built again in one pass */

/* Whether rebuild_batch can move an item of a context it built (the entries it names): what names a table the batch
 * does not move (urls, paths) is kept where it is, and what names a table a list it edits never has (filters, planes,
 * clip paths) is refused. */
static bool batch_kind_ok(const embi_ditem *it)
{
    switch (it->kind) {
    case EMBI_DI_FILL:
    case EMBI_DI_BORDER:
    case EMBI_DI_IMAGE:
    case EMBI_DI_GRADIENT:
    case EMBI_DI_TEXT:
    case EMBI_DI_DECORATION:
    case EMBI_DI_TRIANGLE:
    case EMBI_DI_CHECK:
    case EMBI_DI_SHADOW:
    case EMBI_DI_PATH:
        return true;
    case EMBI_DI_LAYER_BEGIN:
    case EMBI_DI_LAYER_END:
        return it->sub == 0;
    default:
        return false;
    }
}

/* Item x of the list before (in a, its context from item a0) and item y that the build made (in b, from b0) paint the same:
 * a layer marker names its pair by index, which compares from the start of the context. */
static bool unit_item_same(const embi_dl *a, const embi_ditem *x, uint32_t a0, const embi_dl *b, const embi_ditem *y, uint32_t b0)
{
    if (x->kind != EMBI_DI_LAYER_BEGIN && x->kind != EMBI_DI_LAYER_END) {
        return item_same(a, x, b, y, false);
    }
    embi_ditem p = *x, q = *y;
    if (p.aux < a0 || q.aux < b0 || p.aux - a0 != q.aux - b0) {
        return false;
    }
    p.aux = q.aux = 0;
    return item_same(a, &p, b, &q, false);
}

/* An item index (or the end of a range of items) of the list before, outside the units, in the list after: the units that
 * end at or before it moved it by what they added. */
static uint32_t batch_item_at(const bunit *u, uint32_t n, uint32_t v)
{
    uint32_t lo = 0, hi = n; /* the units [0, lo) end at or before v */
    while (lo < hi) {
        const uint32_t mid = lo + (hi - lo) / 2u;
        if (u[mid].i1 <= v) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }
    return lo == 0 ? v : (uint32_t)((int64_t)v + u[lo - 1u].di);
}

/* The same for a context index (or the end of a range of contexts). */
static uint32_t batch_ctx_at(const bunit *u, uint32_t n, uint32_t v)
{
    uint32_t lo = 0, hi = n;
    while (lo < hi) {
        const uint32_t mid = lo + (hi - lo) / 2u;
        if (u[mid].sub_end <= v) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }
    return lo == 0 ? v : (uint32_t)((int64_t)v + u[lo - 1u].dc);
}

/* Whether context k of the list before is one of the units or nested in one. */
static bool batch_in_unit(const bunit *u, uint32_t n, uint32_t k)
{
    uint32_t lo = 0, hi = n; /* the units [0, lo) start at or before k */
    while (lo < hi) {
        const uint32_t mid = lo + (hi - lo) / 2u;
        if (u[mid].ci <= k) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }
    return lo > 0 && k < u[lo - 1u].sub_end;
}

/* The entries [nlo, nhi) of table t that a unit made, moved to olo on, with the indices they hold moved as the unit's. */
static void batch_move_entries(embi_dl *s, int t, const tshift sh[T_COUNT])
{
    const tshift *h = &sh[t];
    const uint32_t n = h->nhi - h->nlo;
    if (n == 0 || (h->olo == h->nlo && t != T_XF && t != T_CLIP && t != T_SCROLL)) {
        return;
    }
    for (uint32_t k = 0; k < n; k++) {
        const uint32_t from = h->nlo + k, to = h->olo + k;
        switch (t) {
        case T_XF: {
            embi_dxform x = s->xforms.data[from];
            if (x.scroll != 0) {
                x.scroll = sh_idx(&sh[T_SCROLL], x.scroll - 1u) + 1u;
            }
            s->xforms.data[to] = x;
            break;
        }
        case T_CLIP: {
            embi_dclip e = s->clips.data[from];
            e.xform = sh_idx(&sh[T_XF], e.xform);
            e.parent = sh_idx(&sh[T_CLIP], e.parent);
            s->clips.data[to] = e;
            break;
        }
        case T_STOP:
            s->stops.data[to] = s->stops.data[from];
            break;
        case T_RUN:
            s->runs.data[to] = s->runs.data[from];
            break;
        case T_SHADOW:
            s->shadows.data[to] = s->shadows.data[from];
            break;
        default: {
            embi_dscroll e = s->scrolls.data[from];
            e.xform = sh_idx(&sh[T_XF], e.xform);
            e.outer = sh_idx(&sh[T_XF], e.outer);
            if (e.parent != 0) {
                e.parent = sh_idx(&sh[T_SCROLL], e.parent - 1u) + 1u;
            }
            s->scrolls.data[to] = e;
            break;
        }
        }
    }
}

/* The urls and the paths of the units: each image or path item a unit made can name the entry that the item of its kind at
 * the same rank in the unit's last build named, when that entry holds the same url (or the same path). True when every one
 * can; with apply, the items are then pointed at those entries, and the entries the pass made are named by none, so that they
 * can be dropped: rows whose images and paths did not change do not grow the tables. */
static bool batch_names_old(const embi_dl *m, embi_dl *s, const bunit *u, uint32_t nu, bool apply)
{
    for (uint32_t j = 0; j < nu; j++) {
        uint32_t oi = u[j].i0, op = u[j].i0;
        for (uint32_t k = u[j].si0; k < u[j].si1; k++) {
            embi_ditem *it = &s->items.data[k];
            if (it->kind != EMBI_DI_IMAGE && it->kind != EMBI_DI_PATH) {
                continue;
            }
            const bool img = it->kind == EMBI_DI_IMAGE;
            uint32_t *o = img ? &oi : &op;
            while (*o < u[j].i1 && m->items.data[*o].kind != it->kind) {
                (*o)++;
            }
            if (*o == u[j].i1) {
                return false;
            }
            const uint32_t was = m->items.data[(*o)++].aux; /* an entry of the tables before the pass */
            if (img) {
                const embi_str a = embi_dl_url(s, was), b = embi_dl_url(s, it->aux);
                if (a.len != b.len || (a.len > 0 && memcmp(a.ptr, b.ptr, a.len) != 0)) {
                    return false;
                }
            } else if (s->paths.data[was].hash != s->paths.data[it->aux].hash) {
                return false; /* equal hashes are equal paths */
            }
            if (apply) {
                it->aux = was;
            }
        }
    }
    return true;
}

/* The dirty contexts todo (the outermost, in paint order) built again in one pass, and the list after assembled from the
 * list before: what lies between them is copied (its items, contexts and records, the indices of what moved rebased), and
 * each of them is put where it was. A context that makes as many entries in a table as its last build did (a value changed)
 * writes them over its old ones, and one that makes another number writes them in its home when they fit there (or over its
 * old ones when fewer), so that the tables do not grow with every frame; the others are added after the table. Neither puts
 * a clip or a scroll container below a parent it names (parents_below): a home can lie below the entries of a context around
 * it built again since. The cost is
 * that of the contexts built and of the copy, not that of a build of the list. The damage is what each context covered
 * before and covers after, but for those that came out as they were. With given, the units are in c->b_units already, with
 * their records (restack_inplace): some of them are boxes whose contexts came or went, painted as a context or as a unit of
 * the context around them; their damage is what they covered before and cover after, and the context around them whole
 * when it is not the root (ctx_whole_damage). False, with the master as it was, when the pass cannot be made exactly: a
 * context under a perspective, records that are not where they should be, a build that made filters, planes or another kind
 * of item, a context that turned empty or non-empty. */
static bool rebuild_batch(embi_paint_cache *c, const embi_layout_engine *e, const embi_document *doc, const embi_paint_cfg *cfg,
                          float scale, bool given)
{
    embi_dl *m = &c->master;
    uint32_t j = 0;
    if (!given) {
        const uint32_t n = c->todo.len;
        embi_vec_clear(&c->b_units);
        for (j = 0; j < n; j++) {
            const uint32_t ci = c->todo.data[j];
            const embi_pctx_rec *r = &c->rec.data[ci];
            if (under_perspective(r->f)) {
                return false; /* the list is built again, with the perspective */
            }
            bunit u;
            memset(&u, 0, sizeof u);
            u.kind = U_CTX;
            u.ci = ci;
            u.sub_end = r->sub_end;
            u.i0 = m->ctxs.data[ci].first;
            u.i1 = m->ctxs.data[ci].end;
            u.r0 = UINT32_MAX;
            u.f = r->f;
            u.el = embi_pb_frag_element(r->f);
            u.kx = r->kx;
            u.ky = r->ky;
            u.xf = r->xf_parent;
            u.clip = r->clip_parent;
            u.pc = r->parent_ctx;
            u.grp = (r->flags & EMBI_PCF_GRPIN) != 0 ? 1u : 0u;
            u.unsnap = (r->flags & EMBI_PCF_UNSNAPIN) != 0 ? 1u : 0u;
            if (j > 0 && (ci < c->b_units.data[j - 1].sub_end || u.i0 < c->b_units.data[j - 1].i1)) {
                return false;
            }
            embi_vec_push(&c->b_units, u);
        }
    }
    const uint32_t nu = c->b_units.len;
    bunit *U = c->b_units.data;
    if (!given) {
        /* the records of each: from its marker to the first record of another context; those between belong to no unit */
        j = 0;
        for (uint32_t i = 0; i < c->prec.len; i++) {
            const embi_prec *q = &c->prec.data[i];
            if (j < nu && U[j].r0 != UINT32_MAX) {
                if (q->ctx >= U[j].ci && q->ctx < U[j].sub_end) {
                    U[j].r1 = i + 1u;
                    continue;
                }
                j++;
            }
            if (j < nu && q->kind == EMBI_PR_CTX && q->ctx == U[j].ci) {
                U[j].r0 = i;
                U[j].r1 = i + 1u;
            } else if (batch_in_unit(U, nu, q->ctx)) {
                return false; /* a record of a unit outside its range */
            }
        }
        if (j + (j < nu && U[j].r0 != UINT32_MAX ? 1u : 0u) != nu) {
            return false; /* the records of a context were dropped (an isolated group) */
        }
    }

    /* the build of each, one after the other, into one scratch over the master's tables */
    embi_dl s;
    scratch_open(c, &s);
    const tlens sv0 = tlens_of(&s);
    const uint32_t scroll0 = s.cur_scroll;
    embi_pctx_vec srec = c->s_rec;
    srec.len = 0;
    embi_prec_vec sprec = c->s_prec;
    sprec.len = 0;
    embi_pst p;
    memset(&p, 0, sizeof p);
    p.rec = &srec;
    p.prec = &sprec;
    p.unrec = &c->unrec;
    p.ctlc = c->ctlc;
    p.sc = &c->sc;
    p.thash = &c->thash;
    p.svgc = c->svgc;
    p.ctl_phase = embi_incr_verify_mode() != 0 ? &c->ctl_phase : nullptr;
    uint32_t vclip;
    const bool begun = embi_paint_begin(&p, &s, e, doc, cfg, false, &vclip);
    bool ok = begun;
    for (j = 0; j < nu && ok; j++) {
        bunit *u = &U[j];
        u->si0 = s.items.len;
        u->sc0 = s.ctxs.len;
        u->sr0 = sprec.len;
        u->nph = 0;
        s.xf_keep = s.xforms.len; /* the entries of each unit move apart from the others' */
        const uint32_t lo[T_COUNT] = {s.xforms.len, s.clips.len, s.stops.len, s.runs.len, s.shadows.len, s.scrolls.len};
        if (u->kind != U_CTX && embi_paint_ctx_grouped(&p, c->rec.data[u->pc].f)) {
            ok = false; /* a group around it folds or not with the contexts it nests */
            break;
        }
        /* the state of the walk around the unit, as rebuild_ctx has it */
        p.grp = u->grp;
        p.unsnap = u->unsnap;
        p.nblend = 0;
        p.nbackdrop = 0;
        s.cur_scroll = scroll0;
        if (u->kind == U_WENT) {
            /* the context around it, which its records and the contexts it nests name; and one more when the list after has
             * contexts between that one and the run (an inline group in the run folds its opacity by that) */
            const uint32_t npc = batch_ctx_at(U, j, u->pc);
            const uint32_t nci = (uint32_t)((int64_t)u->ci + (j > 0 ? U[j - 1].dc : 0));
            u->nph = nci > npc + 1u ? 2u : 1u;
            for (uint32_t k = 0; k < u->nph; k++) {
                const embi_dctx x = {s.items.len, s.items.len, u->sc0};
                embi_vec_push(&s.ctxs, x);
                embi_pctx_rec z;
                memset(&z, 0, sizeof z);
                z.sub_end = s.ctxs.len;
                embi_vec_push(&srec, z);
            }
            const uint32_t cur0 = p.cur_ctx;
            p.cur_ctx = u->sc0;
            embi_paint_reenter_unit(&p, u->f, u->kx, u->ky, u->xf, u->clip);
            p.cur_ctx = cur0;
        } else {
            embi_paint_reenter(&p, u->f, u->kx, u->ky, u->xf, u->clip, 0);
        }
        u->si1 = s.items.len;
        u->sc1 = s.ctxs.len;
        u->sr1 = sprec.len;
        const uint32_t hi[T_COUNT] = {s.xforms.len, s.clips.len, s.stops.len, s.runs.len, s.shadows.len, s.scrolls.len};
        for (int t = 0; t < T_COUNT; t++) {
            u->sh[t] = (tshift){lo[t], hi[t], lo[t]};
        }
        ok = srec.len == s.ctxs.len && u->sc1 > u->sc0 && (u->si1 == u->si0) == (u->i1 == u->i0);
        if (ok && u->kind != U_CTX) {
            /* it paints, and is a context now when it came and not when it went */
            ok = u->si1 > u->si0 && p.nblend == 0 && p.nbackdrop == 0 && (u->kind == U_WENT || srec.data[u->sc0].f == u->f);
            for (uint32_t k = u->sc0 + u->nph; k < u->sc1 && ok && u->kind == U_WENT; k++) {
                ok = srec.data[k].f != u->f;
            }
        }
        u->dc = (j > 0 ? U[j - 1].dc : 0) + (int64_t)(u->sc1 - u->sc0 - u->nph) - (int64_t)(u->sub_end - u->ci);
    }
    if (begun) {
        embi_paint_end(&p);
    }
    ok = ok && s.own_runs.len == 0 && s.planes.len == sv0.planes && s.fx.len == sv0.fx && s.cpaths.len == sv0.cpaths &&
         s.curves.len == sv0.curves && s.fx_items == sv0.fx_items;
    for (uint32_t k = 0; k < s.items.len && ok; k++) {
        ok = batch_kind_ok(&s.items.data[k]);
    }
    if (!ok) {
        tlens_restore(&s, &sv0);
        scratch_close(c, &s);
        c->s_rec = srec;
        c->s_prec = sprec;
        return false;
    }

    if ((s.urls.len > sv0.urls || s.paths.len > sv0.paths) && batch_names_old(m, &s, U, nu, false)) {
        (void)batch_names_old(m, &s, U, nu, true);
        s.urls.len = sv0.urls;
        s.urltext.len = sv0.urltext;
        embi_dl_trim_paths(&s, sv0.paths);
    }

    /* the damage: what a context covered before and covers now, unless it came out as it was (compared over the tables as
     * they are now: the entries it named before are still there) */
    embi_dl before = s;
    before.items = m->items;
    before.ctxs = m->ctxs;
    embi_vec_clear(&c->rs_pc);
    for (j = 0; j < nu; j++) {
        bunit *u = &U[j];
        rect4 b;
        if (u->kind != U_CTX) {
            /* the run it painted in the list before and paints now, as a context or not; the context around it whole, unless it
             * is the root (records_damage) */
            if (u->kind == U_WENT ? ctx_bounds_in(c, &before, scale, u->ci, b.r) : items_bounds(&before, scale, u->i0, u->i1, b.r)) {
                embi_vec_push(&c->pdmg, b);
            }
            if (u->kind == U_CAME) {
                u->nbv = dl_ctx_bounds(&s, scale, u->sc0, u->nb) ? 1u : 2u;
                if (u->nbv == 1) {
                    memcpy(b.r, u->nb, sizeof b.r);
                    embi_vec_push(&c->pdmg, b);
                }
            } else if (items_bounds(&s, scale, u->si0, u->si1, b.r)) {
                embi_vec_push(&c->pdmg, b);
            }
            if (u->pc != 0 && (c->rs_pc.len == 0 || c->rs_pc.data[c->rs_pc.len - 1] != u->pc)) {
                embi_vec_push(&c->rs_pc, u->pc);
                if (ctx_bounds_in(c, &before, scale, u->pc, b.r)) {
                    embi_vec_push(&c->pdmg, b);
                }
            }
            continue;
        }
        const uint32_t on = u->i1 - u->i0, nn = u->si1 - u->si0;
        bool same = on == nn;
        for (uint32_t k = 0; k < nn && same; k++) {
            same = unit_item_same(&before, &m->items.data[u->i0 + k], u->i0, &s, &s.items.data[u->si0 + k], u->si0);
        }
        if (same) {
            /* it paints what it painted: its bounds too */
            u->nbv = c->rec.data[u->ci].bbv;
            memcpy(u->nb, c->rec.data[u->ci].bb, sizeof u->nb);
            continue;
        }
        if (ctx_bounds_in(c, &before, scale, u->ci, b.r)) {
            embi_vec_push(&c->pdmg, b);
        }
        u->nbv = dl_ctx_bounds(&s, scale, u->sc0, u->nb) ? 1u : 2u;
        if (u->nbv == 1) {
            memcpy(b.r, u->nb, sizeof b.r);
            embi_vec_push(&c->pdmg, b);
        }
    }

    /* the entries: over the old ones of the context when it made as many as its last build did, else in its home or over its
     * old ones when they fit there, else after the table (where they come after every parent); what it leaves unnamed becomes
     * its home */
    const uint32_t len0[T_COUNT] = {sv0.xforms, sv0.clips, sv0.stops, sv0.runs, sv0.shadows, sv0.scrolls};
    uint32_t w[T_COUNT], last[T_COUNT] = {0};
    memcpy(w, len0, sizeof w);
    for (j = 0; j < nu; j++) {
        bunit *u = &U[j];
        const bool has_old = u->kind != U_CAME; /* a context in the list before, whose entries its record names */
        const embi_pctx_rec *o = has_old ? &c->rec.data[u->ci] : nullptr;
        const embi_pctx_rec *nw = u->kind != U_WENT ? &srec.data[u->sc0] : nullptr;
        const bool plain = has_old && (o->flags & EMBI_PCF_PLAIN) != 0 && (nw == nullptr || (nw->flags & EMBI_PCF_PLAIN) != 0);
        const uint32_t olo[T_COUNT] = {has_old ? o->xf_lo : 0, has_old ? o->clip_lo : 0, has_old ? o->st_lo : 0,
                                       has_old ? o->rn_lo : 0, has_old ? o->sh_lo : 0, has_old ? o->sc_lo : 0};
        const uint32_t ohi[T_COUNT] = {has_old ? o->xf_hi : 0, has_old ? o->clip_hi : 0, has_old ? o->st_hi : 0,
                                       has_old ? o->rn_hi : 0, has_old ? o->sh_hi : 0, has_old ? o->sc_hi : 0};
        for (int t = 0; t < T_COUNT; t++) {
            tshift *h = &u->sh[t];
            const uint32_t n = h->nhi - h->nlo;
            /* the context's record names all the unit made in the table (nothing was made around it) */
            uint32_t nlo = h->nlo, nhi = h->nhi;
            if (nw != nullptr) {
                const uint32_t a[T_COUNT] = {nw->xf_lo, nw->clip_lo, nw->st_lo, nw->rn_lo, nw->sh_lo, nw->sc_lo};
                const uint32_t z[T_COUNT] = {nw->xf_hi, nw->clip_hi, nw->st_hi, nw->rn_hi, nw->sh_hi, nw->sc_hi};
                nlo = a[t];
                nhi = z[t];
            }
            const bool r_ok = plain && nlo == h->nlo && nhi == h->nhi && olo[t] >= last[t] && olo[t] <= ohi[t] &&
                              ohi[t] <= len0[t] && !(t <= T_CLIP && olo[t] == 0 && ohi[t] != 0) &&
                              (c->homes.len == 0 || home_free(c, t, olo[t], ohi[t], u->el)) &&
                              parents_below(&s, t, h->nlo, h->nhi, olo[t]);
            const uint32_t rn = r_ok ? ohi[t] - olo[t] : 0;
            const uint32_t hm = c->homes.len > 0 ? home_find(c, u->el) : UINT32_MAX;
            const uint32_t hlo = hm != UINT32_MAX ? c->homes.data[hm].lo[t] : 0;
            const uint32_t hhi = hm != UINT32_MAX ? c->homes.data[hm].hi[t] : 0;
            int where = 0; /* 1: over its old ones, 2: in its home, 0: after the table */
            if (r_ok && rn == n) {
                where = 1;
            } else if (n > 0 && hhi - hlo >= n && !(t <= T_CLIP && hlo == 0) && parents_below(&s, t, h->nlo, h->nhi, hlo)) {
                where = 2;
            } else if (r_ok && rn > n) {
                where = 1;
            }
            if (where == 1) {
                h->olo = olo[t];
                last[t] = ohi[t];
            } else if (where == 2) {
                h->olo = hlo;
            } else {
                h->olo = w[t];
                w[t] += n;
            }
            if (u->kind == U_CTX && hm == UINT32_MAX && where == 1 && rn == n) {
                continue; /* the common case: the context's entries are where they were, and all of them are named */
            }
            /* its home: the larger of what it had, its old entries and what it added after the table */
            uint32_t blo = hlo, bhi = hhi;
            if (r_ok && rn > bhi - blo) {
                blo = olo[t];
                bhi = ohi[t];
            }
            if (where == 0 && n > bhi - blo) {
                blo = h->olo;
                bhi = h->olo + n;
            }
            if (blo != hlo || bhi != hhi) {
                home_put(c, u->el, t, blo, bhi);
            }
        }
        for (int t = 0; t < T_COUNT; t++) {
            batch_move_entries(&s, t, u->sh);
        }
    }
    s.xforms.len = w[T_XF];
    s.clips.len = w[T_CLIP];
    s.stops.len = w[T_STOP];
    s.runs.len = w[T_RUN];
    s.shadows.len = w[T_SHADOW];
    s.scrolls.len = w[T_SCROLL];

    /* where each unit goes in the list after */
    int64_t di = 0, dc = 0;
    uint32_t painted = 0, came = 0, went = 0;
    for (j = 0; j < nu; j++) {
        bunit *u = &U[j];
        u->ni0 = (uint32_t)((int64_t)u->i0 + di);
        u->nci = (uint32_t)((int64_t)u->ci + dc);
        di += (int64_t)(u->si1 - u->si0) - (int64_t)(u->i1 - u->i0);
        dc += (int64_t)(u->sc1 - u->sc0 - u->nph) - (int64_t)(u->sub_end - u->ci);
        u->di = di;
        u->dc = dc;
        painted += u->si1 - u->si0;
        came += u->kind == U_CAME ? 1u : 0u;
        went += u->kind == U_WENT ? 1u : 0u;
    }
    for (j = 0; j < nu; j++) {
        U[j].npc = batch_ctx_at(U, nu, U[j].pc);
    }

    /* the items: those between the units copied (a layer marker names its pair where it is now), the units' moved */
    if (c->old.clips.cap == 0) {
        embi_dl_init(&c->old);
    }
    typeof(m->items) *ni = &c->old.items;
    embi_vec_clear(ni);
    embi_vec_reserve(ni, (uint32_t)((int64_t)m->items.len + di));
    uint32_t pos = 0;
    for (j = 0; j <= nu; j++) {
        const uint32_t to = j < nu ? U[j].i0 : m->items.len;
        const uint32_t at = ni->len;
        if (to > pos) {
            memcpy(&ni->data[at], &m->items.data[pos], (size_t)(to - pos) * sizeof(embi_ditem));
            ni->len += to - pos;
            for (uint32_t k = at; k < ni->len; k++) {
                embi_ditem *it = &ni->data[k];
                if (it->kind == EMBI_DI_LAYER_BEGIN || it->kind == EMBI_DI_LAYER_END) {
                    it->aux = batch_item_at(U, nu, it->aux);
                }
            }
        }
        if (j == nu) {
            break;
        }
        const bunit *u = &U[j];
        for (uint32_t k = u->si0; k < u->si1; k++) {
            embi_ditem it = s.items.data[k];
            it.xform = sh_idx(&u->sh[T_XF], it.xform);
            it.clip = sh_idx(&u->sh[T_CLIP], it.clip);
            switch (it.kind) {
            case EMBI_DI_TEXT:
                it.aux = sh_idx(&u->sh[T_RUN], it.aux);
                break;
            case EMBI_DI_GRADIENT:
                it.aux = sh_end(&u->sh[T_STOP], it.aux);
                break;
            case EMBI_DI_PATH:
                it.aux2 = sh_end(&u->sh[T_STOP], it.aux2);
                break;
            case EMBI_DI_SHADOW:
                it.aux = sh_idx(&u->sh[T_SHADOW], it.aux);
                break;
            case EMBI_DI_LAYER_BEGIN:
            case EMBI_DI_LAYER_END:
                it.aux = it.aux - u->si0 + u->ni0;
                break;
            default:
                break;
            }
            ni->data[ni->len++] = it;
        }
        pos = u->i1;
    }

    /* the contexts and their records (a unit that went has none of its own: the first nph of its scratch stand for the
     * context around it) */
    typeof(m->ctxs) *nc = &c->old.ctxs;
    embi_vec_clear(nc);
    embi_vec_clear(&c->b_rec);
    const uint32_t ncx = (uint32_t)((int64_t)m->ctxs.len + dc);
    embi_vec_reserve(nc, ncx);
    embi_vec_reserve(&c->b_rec, ncx);
    pos = 0;
    for (j = 0; j <= nu; j++) {
        const uint32_t to = j < nu ? U[j].ci : m->ctxs.len;
        for (uint32_t k = pos; k < to; k++) {
            embi_dctx x = m->ctxs.data[k];
            x.first = batch_item_at(U, nu, x.first);
            x.end = batch_item_at(U, nu, x.end);
            x.parent = batch_ctx_at(U, nu, x.parent);
            nc->data[nc->len++] = x;
            embi_pctx_rec q = c->rec.data[k];
            q.parent_ctx = batch_ctx_at(U, nu, q.parent_ctx);
            q.sub_end = batch_ctx_at(U, nu, q.sub_end);
            c->b_rec.data[c->b_rec.len++] = q;
        }
        if (j == nu) {
            break;
        }
        const bunit *u = &U[j];
        const uint32_t parent = u->npc, k0 = u->sc0 + u->nph;
        for (uint32_t k = k0; k < u->sc1; k++) {
            embi_dctx x = s.ctxs.data[k];
            x.first = x.first - u->si0 + u->ni0;
            x.end = x.end - u->si0 + u->ni0;
            x.parent = (k == k0 && u->kind != U_WENT) || x.parent < k0 ? parent : x.parent - k0 + u->nci;
            nc->data[nc->len++] = x;
            embi_pctx_rec q = srec.data[k];
            q.parent_ctx = x.parent;
            q.sub_end = q.sub_end - k0 + u->nci;
            q.xf_parent = sh_idx(&u->sh[T_XF], q.xf_parent);
            q.clip_parent = sh_idx(&u->sh[T_CLIP], q.clip_parent);
            q.xf_own = sh_idx(&u->sh[T_XF], q.xf_own);
            q.xf_lo = sh_end(&u->sh[T_XF], q.xf_lo);
            q.xf_hi = sh_end(&u->sh[T_XF], q.xf_hi);
            q.clip_lo = sh_end(&u->sh[T_CLIP], q.clip_lo);
            q.clip_hi = sh_end(&u->sh[T_CLIP], q.clip_hi);
            q.st_lo = sh_end(&u->sh[T_STOP], q.st_lo);
            q.st_hi = sh_end(&u->sh[T_STOP], q.st_hi);
            q.rn_lo = sh_end(&u->sh[T_RUN], q.rn_lo);
            q.rn_hi = sh_end(&u->sh[T_RUN], q.rn_hi);
            q.sh_lo = sh_end(&u->sh[T_SHADOW], q.sh_lo);
            q.sh_hi = sh_end(&u->sh[T_SHADOW], q.sh_hi);
            q.sc_lo = sh_end(&u->sh[T_SCROLL], q.sc_lo);
            q.sc_hi = sh_end(&u->sh[T_SCROLL], q.sc_hi);
            if (k == k0 && u->kind != U_WENT) {
                q.bbv = u->nbv;
                memcpy(q.bb, u->nb, sizeof q.bb);
            }
            c->b_rec.data[c->b_rec.len++] = q;
        }
        pos = u->sub_end;
    }

    /* the records: those between the units moved with the items and the contexts, the units' new ones */
    embi_prec_vec *np = &c->b_prec;
    embi_vec_clear(np);
    uint32_t nrec = c->prec.len;
    for (j = 0; j < nu; j++) {
        nrec = nrec - (U[j].r1 - U[j].r0) + (U[j].sr1 - U[j].sr0);
    }
    embi_vec_reserve(np, nrec);
    pos = 0;
    for (j = 0; j <= nu; j++) {
        const uint32_t to = j < nu ? U[j].r0 : c->prec.len;
        const int64_t shift = j > 0 ? U[j - 1].di : 0; /* the records between units j - 1 and j come after the first */
        for (uint32_t k = pos; k < to; k++) {
            embi_prec q = c->prec.data[k];
            q.first = (uint32_t)((int64_t)q.first + shift);
            q.ctx = batch_ctx_at(U, nu, q.ctx);
            q.next = 0;
            np->data[np->len++] = q;
        }
        if (j == nu) {
            break;
        }
        const bunit *u = &U[j];
        const uint32_t k0 = u->sc0 + u->nph;
        for (uint32_t k = u->sr0; k < u->sr1; k++) {
            embi_prec q = sprec.data[k];
            q.first = q.first - u->si0 + u->ni0;
            q.ctx = q.ctx < k0 ? u->npc : q.ctx - k0 + u->nci;
            q.xf = sh_idx(&u->sh[T_XF], q.xf);
            q.clip = sh_idx(&u->sh[T_CLIP], q.clip);
            q.next = 0;
            np->data[np->len++] = q;
        }
        pos = u->r1;
    }

    c->w_painted += painted;
    c->w_copied += ni->len - painted;
    scratch_close(c, &s);
    c->s_rec = srec;
    c->s_prec = sprec;
    /* the list after takes the arrays it was assembled in; those of the list before are the spares of the next pass */
    typeof(m->items) ti = m->items;
    m->items = *ni;
    *ni = ti;
    typeof(m->ctxs) tc = m->ctxs;
    m->ctxs = *nc;
    *nc = tc;
    embi_pctx_vec tr = c->rec;
    c->rec = c->b_rec;
    c->b_rec = tr;
    embi_prec_vec tp = c->prec;
    c->prec = c->b_prec;
    c->b_prec = tp;
    embi_vec_clear(&c->old.items);
    embi_vec_clear(&c->old.ctxs);
    if (came + went > 0) {
        /* the contexts that hold those that came or went hold more or fewer: their ends in the context table, from the parents */
        for (uint32_t k = 0; k < c->rec.len; k++) {
            c->rec.data[k].sub_end = k + 1u;
        }
        for (uint32_t k = c->rec.len; k-- > 1u;) {
            const uint32_t q = c->rec.data[k].parent_ctx;
            if (q < k && c->rec.data[k].sub_end > c->rec.data[q].sub_end) {
                c->rec.data[q].sub_end = c->rec.data[k].sub_end;
            }
        }
    }
    for (j = 0; j < nu; j++) {
        if (U[j].nci > 0 || U[j].kind != U_CTX) {
            forget_bounds_up(c, U[j].npc); /* the contexts around it hold what changed */
        }
    }
    for (j = 0; j < c->rs_pc.len; j++) {
        rect4 b;
        if (ctx_bounds(c, scale, batch_ctx_at(U, nu, c->rs_pc.data[j]), b.r)) {
            embi_vec_push(&c->pdmg, b); /* the context around those that came or went, whole */
        }
    }
    c->idx_valid = false;
    c->layers_valid = false;
    c->gen++;
    c->rebuilt += nu;
    c->n_batch++;
    c->w_came += came;
    c->w_went += went;
    if (came + went > 0) {
        c->n_restack++;
    }
    return true;
}

/* The dirty elements that planning left (c->dirty): their contexts are built again, the outermost of them only. */
static bool rebuild_dirty(embi_paint_cache *c, const embi_layout_engine *e, const embi_document *doc, const embi_paint_cfg *cfg)
{
    const embi_frag *root = embi_layout_root(e, doc);
    if (root == nullptr || c->rec.len == 0 || c->rec.data[0].f != root) {
        return false;
    }
    embi_hashmap_clear(&c->ctxmap);
    for (uint32_t k = 0; k < c->rec.len; k++) {
        (void)embi_hashmap_put(&c->ctxmap, (uint64_t)(uintptr_t)c->rec.data[k].f, k);
    }
    dirty_walk w = {&c->w_stack, &c->w_found};
    embi_vec_clear(w.stack);
    embi_vec_clear(w.found);
    find_dirty_ctxs(c, root, &w);
    bool ok = true;
    if (w.found->len > 0) {
        qsort(w.found->data, w.found->len, sizeof(uint32_t), cmp_u32);
        /* the outermost of the dirty contexts only: a context rebuilds its nested ones */
        embi_vec_clear(&c->todo);
        uint32_t reach = 0;
        for (uint32_t i = 0; i < w.found->len; i++) {
            uint32_t ci = w.found->data[i];
            if (c->todo.len > 0 && ci < reach) {
                continue;
            }
            embi_vec_push(&c->todo, ci);
            reach = c->rec.data[ci].sub_end;
        }
        /* from the last to the first, so that a rebuilt context does not move the indices still to do. The damage is what the
         * context covered before and what it covers after: the rest of the list is as it was. */
        const float scale = cfg != nullptr && cfg->scale > 0.0f ? cfg->scale : 1.0f;
        c->splices = 0;
        embi_vec_clear(&c->todo_f);
        for (uint32_t j = 0; j < c->todo.len; j++) {
            embi_vec_push(&c->todo_f, c->rec.data[c->todo.data[j]].f);
        }
        if (c->todo.len > SPLICE_MAX) {
            /* many contexts (the rows of a list that change together): built in one pass, the rest of the list copied, rather
             * than one by one, each splice moving the rest of the list */
            if (rebuild_batch(c, e, doc, cfg, scale, false)) {
                if (!damage_from_items(c)) {
                    c->dmg_unknown = true;
                }
                return true;
            }
            WHY(c, EMBI_PW_REBUILD);
            return rebuild_whole(c, e, doc, cfg, scale, c->todo.len);
        }
        for (uint32_t i = c->todo.len; i > 0 && ok; i--) {
            const uint32_t ci = c->todo.data[i - 1];
            rect4 b0, b;
            const bool had = ctx_bounds(c, scale, ci, b0.r);
            bool changed = true;
            ok = rebuild_ctx(c, e, doc, cfg, ci, &changed);
            c->rebuilt++;
            if (ok && changed) {
                /* a context that came out as it was (a transition that starts at the value the element had) damages nothing */
                if (had) {
                    embi_vec_push(&c->pdmg, b0);
                }
                if (ctx_bounds(c, scale, ci, b.r)) {
                    embi_vec_push(&c->pdmg, b);
                }
            }
        }
    }
    if (ok && !damage_from_items(c)) {
        c->dmg_unknown = true; /* a rebuilt context made filters, planes or a dependence on the offsets: the caller compares */
    }
    return ok;
}

static bool incremental(embi_paint_cache *c, const embi_layout_engine *e, const embi_document *doc, const embi_paint_cfg *cfg,
                        embi_element *const *els, uint32_t nels)
{
    if (!master_ok(c)) {
        WHY(c, EMBI_PW_MASTER);
        return false;
    }
    c->rebuilt = 0;
    c->last_patch = false;
    c->last_patch_items = 0;
    embi_ctlc_begin(c->ctlc, c->run_epoch, false);
    if (nels == 0 && c->touch == 0) {
        WHY(c, EMBI_PW_NOTHING_DIRTY);
        /* a paint was asked for and the layout says nothing is dirty: something changed that it does not track (an animated
         * value read when the list is built): the list is built in full */
        return false;
    }
    plan pl = {0}; /* plan_close reads pl.open: plan_targets may return before it opens the plan */
    bool opened = false;
    const uint8_t *lite = embi_layout_paint_dirty_colors((embi_layout_engine *)(uintptr_t)e, doc);
    bool ok = plan_targets(c, e, doc, cfg, els, lite, nels, &pl, &opened);
    plan_close(c, &pl);
    if (!ok) {
        return false;
    }
    bool any = c->ops.len > 0;
    if (any) {
        ops_apply(c, nullptr);
        c->gen++;
    }
    if (embi_hashmap_len(&c->dirty) == 0) {
        c->last_patch = true;
        return true;
    }
    bool rb = rebuild_dirty(c, e, doc, cfg);
    if (!rb) {
        WHY(c, EMBI_PW_REBUILD);
    }
    return rb;
}

int embi_paint_document_scroll(embi_paint_cache *c, embi_dl *list, uint32_t content_len, embi_layout_engine *e,
                               const embi_document *doc, const embi_paint_cfg *cfg, embi_scroll_damage *dmg)
{
    uint64_t serial = 0;
    embi_element *const *els = nullptr;
    uint32_t nels = 0;
    bool lay_ok = embi_layout_paint_dirty(e, doc, &serial, &els, &nels);
    if (!lay_ok || nels != 0 || !c->painted || c->doc != doc || c->serial != serial || cfg == nullptr ||
        cfg->viewport_w != c->cfg_vw || cfg->viewport_h != c->cfg_vh || cfg->scale != c->cfg_scale ||
        cfg->focus_rgba != c->cfg_focus || content_len > list->items.len) {
        return 0;
    }
    uint32_t n = list->scrolls.len;
    embi_vec_reserve(&c->off, n * 2u + 2u);
    float *off = c->off.data;
    bool moved = false;
    for (uint32_t i = 0; i < n; i++) {
        const embi_frag *f = (const embi_frag *)(uintptr_t)list->scrolls.data[i].key;
        off[2 * i] = embi_scroll_quantize(embi_frag_sx(f), c->cfg_scale);
        off[2 * i + 1] = embi_scroll_quantize(embi_frag_sy(f), c->cfg_scale);
        moved = moved || off[2 * i] != list->scrolls.data[i].sx || off[2 * i + 1] != list->scrolls.data[i].sy;
    }
    int r = 1;
    if (moved) {
        r = embi_dl_scroll_retarget(list, off, dmg) ? 2 : 0;
        if (r == 2 && c->valid && c->master.scrolls.len == n) {
            /* the cached master follows, so that a later incremental paint builds on the offsets that are on screen */
            if (!embi_dl_scroll_retarget(&c->master, off, nullptr)) {
                c->valid = false;
            } else {
                c->scroll_epoch = embi_layout_scroll_epoch(e, doc); /* the master holds the offsets now */
            }
            forget_bounds_all(c);
        }
        if (r == 2) {
            list->items.len = content_len; /* the scrollbars after the content are made again by the caller */
        }
        if (r == 2 && list != c->sync_list) {
            c->gen++; /* a list the cache did not fill moved: the master no longer matches the one it handed out */
        }
        if (r == 2 && !c->valid) {
            c->gen++;
        }
    }
    return r;
}

/* Whether every entry of d's tables that names a parent entry of the same table (a clip its parent clip, a scroll container
 * the one around it) comes after it: embi_dl_scroll_retarget adds up the offsets of the containers in index order, and the
 * frame takes a clip's parent only from a lower index. Returns nullptr, or what is out of order. */
static const char *tables_order(const embi_dl *d)
{
    for (uint32_t i = 1; i < d->clips.len; i++) {
        if (d->clips.data[i].parent >= i) {
            return "a clip of the list comes before its parent clip";
        }
    }
    for (uint32_t i = 0; i < d->scrolls.len; i++) {
        if (d->scrolls.data[i].parent > i) {
            return "a scroll container of the list comes before the one around it";
        }
    }
    return nullptr;
}

/* The state the cache keeps next to the list: the context table and the side tables of the list handed out match the master's,
 * the records match the ones a full build makes, and the tables are in order (tables_order). Returns nullptr, or what differs. */
static const char *state_diff(const embi_paint_cache *c, const embi_dl *list, const embi_prec_vec *fprec,
                              const embi_hashmap *fun)
{
    const embi_dl *m = &c->master;
    const char *order = tables_order(list);
    if (order != nullptr) {
        return order;
    }
#define SAME_PREFIX(f)                                                                                                   if (list->f.len < m->f.len || (m->f.len > 0 && memcmp(list->f.data, m->f.data, (size_t)m->f.len * sizeof m->f.data[0]) != 0)) {         return "a side table of the list differs from the master's (" #f ")";                                           }
    SAME_PREFIX(clips)
    SAME_PREFIX(xforms)
    SAME_PREFIX(stops)
    SAME_PREFIX(shadows)
    SAME_PREFIX(runs)
    SAME_PREFIX(urls)
    SAME_PREFIX(urltext)
    SAME_PREFIX(ctxs)
#undef SAME_PREFIX
    if (list->scroll_rigid != m->scroll_rigid) {
        return "the list handed out and the master differ in scroll_rigid";
    }
    if (list->ctxs.len != m->ctxs.len || list->scrolls.len != m->scrolls.len || list->paths.len < m->paths.len) {
        return "the contexts or tables of the list differ from the master's";
    }
    for (uint32_t i = 0; i < m->paths.len; i++) {
        if (list->paths.data[i].hash != m->paths.data[i].hash) {
            return "a path of the list differs from the master's";
        }
    }
    if (fprec != nullptr) {
        if (fprec->len != c->prec.len) {
            return "the records differ from a full build's (count)";
        }
        for (uint32_t i = 0; i < c->prec.len; i++) {
            const embi_prec *a = &c->prec.data[i], *b = &fprec->data[i];
            if (a->kind != b->kind || a->first != b->first || a->count != b->count || a->ctx != b->ctx || a->el != b->el ||
                a->f != b->f || a->flags != b->flags || memcmp(a->bb, b->bb, sizeof a->bb) != 0) {
                return "a record differs from a full build's";
            }
        }
    }
    if (fun != nullptr) {
        /* every element a full build leaves unrecorded must be so in the cache (a missing entry patches an element whose paint
         * is not all in its records; an extra one only costs a context rebuild), and a control painted without a record is
         * known as one */
        embi_hashmap_iter it = embi_hashmap_iter_begin(fun);
        uint64_t key = 0, val = 0, have = 0;
        while (embi_hashmap_iter_next(&it, &key, &val)) {
            if (!embi_hashmap_get(&c->unrec, key, &have)) {
                return "an element a full build leaves unrecorded is not in the cache's set";
            }
            if ((val & (EMBI_PRF_CTL | EMBI_PRF_FOCUSED) & ~have) != 0) {
                return "a control a full build paints without a record is not known as one by the cache";
            }
        }
    }
    return nullptr;
}

/* The damage the cache gives for the change from before to after (c->pdmg, page px) covers what the full diff of the two lists
 * gives, exactly (embi_drect_covered); what is outside the rects is the same on both. */
static void verify_damage(const embi_paint_cache *c, const embi_paint_cfg *cfg, const embi_dl *before, const embi_dl *after,
                          const char *msg)
{
    if (cfg == nullptr || !(cfg->scale > 0.0f) || !(cfg->viewport_w > 0.0f) || !(cfg->viewport_h > 0.0f)) {
        return;
    }
    uint32_t vw = (uint32_t)ceilf(cfg->viewport_w * cfg->scale), vh = (uint32_t)ceilf(cfg->viewport_h * cfg->scale);
    embi_damage full, patch;
    embi_damage_init(&full);
    embi_damage_init(&patch);
    /* the rects of the items that differ, as they are: the merged damage of a diff also holds the unchanged pixels between them
     * (many rects become one bounding box), which a damage that knows what changed need not cover */
    embi_damage_compute_exact(&full, before, after, cfg->scale, vw, vh);
    embi_damage_set_page_rects(&patch, (const float (*)[4])c->pdmg.data, c->pdmg.len, cfg->scale, vw, vh);
    if (full.any && !full.full && !patch.full) {
        for (uint32_t i = 0; i < full.rects.len; i++) {
            const embi_drect *a = &full.rects.data[i];
            if (!embi_drect_covered(a, patch.rects.data, patch.rects.len)) {
                embi_incr_verify_fail(msg);
                break;
            }
        }
    } /* a bigger damage (a full redraw of the patch's) is fine */
    embi_damage_free(&full);
    embi_damage_free(&patch);
}

/* Verification of a patched list: it equals a full build, and its damage covers what the full diff of the lists gives. */
static void verify_patch(embi_paint_cache *c, const embi_layout_engine *e, const embi_document *doc, const embi_paint_cfg *cfg,
                         const embi_dl *list, const embi_dl *before)
{
    embi_dl fresh;
    memset(&fresh, 0, sizeof fresh);
    embi_prec_vec fprec = {0};
    embi_hashmap fun;
    embi_hashmap_init(&fun);
    build_fresh(c, e, doc, cfg, &fresh, &fprec, &fun);
    const char *diff = nullptr;
    if (!embi_dl_equal_scrolled(&c->master, &fresh)) {
        embi_incr_verify_fail("paint: a patched master list differs from a full build");
    } else if (list->items.len < c->master.items.len ||
               (c->master.items.len > 0 &&
                memcmp(list->items.data, c->master.items.data, (size_t)c->master.items.len * sizeof(embi_ditem)) != 0)) {
        embi_incr_verify_fail("paint: a list patched in place differs from the master");
    } else if ((diff = state_diff(c, list, &fprec, &fun)) != nullptr) {
        embi_incr_verify_fail(diff);
    } else if (before != nullptr) {
        verify_damage(c, cfg, before, list, "paint: the damage of a patch does not cover the damage of the full diff");
    }
    if (cfg != nullptr && cfg->scale > 0.0f) {
        verify_bounds(c, cfg->scale);
    }
    embi_dl_free(&fresh);
    embi_vec_free(&fprec);
    embi_hashmap_free(&fun);
}

int embi_paint_document_patch(embi_paint_cache *c, embi_dl *list, uint32_t *content_len, embi_layout_engine *e,
                              const embi_document *doc, const embi_paint_cfg *cfg, const float (**rects)[4], uint32_t *nrects)
{
    uint64_t serial = 0;
    embi_element *const *els = nullptr;
    uint32_t nels = 0;
    *nrects = 0;
    *rects = nullptr;
    bool lay_ok = embi_layout_paint_dirty(e, doc, &serial, &els, &nels);
    if (!lay_ok || !c->painted || !c->valid || c->doc != doc || c->serial != serial || !cfg_same(c, cfg) ||
        c->run_epoch != embi_layout_run_epoch((embi_layout_engine *)(uintptr_t)e, doc) || list != c->sync_list || c->sync_gen != c->gen ||
        *content_len != c->master.items.len || list->items.len < *content_len || !master_ok(c)) {
        WHY(c, EMBI_PW_STALE);
        return 0;
    }
    embi_thash_sync(&c->thash, doc, serial, c->run_epoch);
    if (nels == 0 && c->touch == 0) {
        WHY(c, EMBI_PW_NOTHING_DIRTY);
        return 0; /* see incremental() */
    }
    c->rebuilt = 0;
    const int touch0 = c->touch;
    embi_ctlc_begin(c->ctlc, c->run_epoch, false);
    plan pl = {0}; /* plan_close reads pl.open: plan_targets may return before it opens the plan */
    bool opened = false;
    bool ok = true;
    if (nels != 0 || c->touch != 0) {
        ok = plan_targets(c, e, doc, cfg, els, embi_layout_paint_dirty_colors(e, doc), nels, &pl, &opened);
        plan_close(c, &pl);
    } else {
        embi_vec_clear(&c->ops);
        embi_vec_clear(&c->pitems);
        embi_vec_clear(&c->pdmg);
        embi_hashmap_clear(&c->dirty);
    }
    if (!ok || embi_hashmap_len(&c->dirty) != 0 || !list_tables_ok(list, &c->master)) {
        if (ok && embi_hashmap_len(&c->dirty) == 0) {
            WHY(c, EMBI_PW_MASTER);
        }
        /* the ops are dropped; the entries they made in the tables are not named by any item, and stay until the next build */
        embi_vec_clear(&c->ops);
        embi_vec_clear(&c->pitems);
        embi_vec_clear(&c->pdmg);
        c->touch = touch0; /* the incremental build that follows repaints them */
        return 0;
    }
    embi_dl before;
    bool keep_before = embi_incr_verify_mode() != 0 && c->ops.len > 0;
    memset(&before, 0, sizeof before);
    if (keep_before) {
        dl_copy(&before, list);
    }
    list->scroll_rigid = list->scroll_rigid || c->master.scroll_rigid;
    if (c->ops.len > 0) {
        list_take_tables(list, &c->master);
        ops_apply(c, list);
    }
    if (embi_incr_verify_mode() != 0) {
        verify_patch(c, e, doc, cfg, list, keep_before ? &before : nullptr);
    }
    if (keep_before) {
        embi_dl_free(&before);
    }
    embi_layout_paint_clean(e, doc);
    embi_ctlc_commit(c->ctlc);
    c->n_incr++;
    c->n_patch++;
    c->last_incr = true;
    c->last_patch = true;
    c->painted = true;
    c->info_mode = EMBI_PM_PATCH;
    c->info_items = c->ops.len > 0 ? c->last_patch_items : 0;
    *content_len = c->master.items.len;
    *rects = (const float (*)[4])c->pdmg.data;
    *nrects = c->pdmg.len;
    return 1;
}

/* ------------------------------------------------------------------ compositor animations */

/* Whether snap_rect (paint.c) moves the edges of the rects under this transform: a pure translation. */
static bool xf_translation(const float *m)
{
    return !(fabsf(m[0] - 1.0f) > 1e-5f || fabsf(m[1]) > 1e-5f || fabsf(m[2]) > 1e-5f || fabsf(m[3] - 1.0f) > 1e-5f);
}

static float anim_opacity(const embi_value *v)
{
    if (v == nullptr || v->kind != EMBI_V_NUMBER) {
        return 1.0f;
    }
    float a = (float)v->num;
    return !(a >= 0.0f) ? 0.0f : (a > 1.0f ? 1.0f : a);
}

/* fminf and fmaxf as the math library defines them (a NaN operand gives the other one), without its call. */
static inline float min_f(float a, float b)
{
    return a < b || b != b ? a : b;
}

static inline float max_f(float a, float b)
{
    return a > b || b != b ? a : b;
}

/* The union of the bounds of the items [first, end) of m (page px); false when none has an area. */
static bool items_bounds(const embi_dl *m, float scale, uint32_t first, uint32_t end, float out[4])
{
    bool any = false;
    const float pad = 1.0f / scale;
    for (uint32_t i = first; i < end && i < m->items.len; i++) {
        const embi_ditem *it = &m->items.data[i];
        if (it->kind == EMBI_DI_LAYER_BEGIN || it->kind == EMBI_DI_LAYER_END) {
            continue;
        }
        float b[4];
        if (!embi_paint_item_bounds(m, it, it->kind == EMBI_DI_TEXT ? pad + 0.25f * it->rect[3] : pad, b)) {
            continue;
        }
        if (!any) {
            memcpy(out, b, sizeof b);
            any = true;
        } else {
            out[0] = min_f(out[0], b[0]);
            out[1] = min_f(out[1], b[1]);
            out[2] = max_f(out[2], b[2]);
            out[3] = max_f(out[3], b[3]);
        }
    }
    return any;
}

/* The union of the bounds of the items of context k of m (page px); false when none has an area. */
static bool dl_ctx_bounds(const embi_dl *m, float scale, uint32_t k, float out[4])
{
    return items_bounds(m, scale, m->ctxs.data[k].first, m->ctxs.data[k].end, out);
}

/* The bounds of context k as dl_ctx_bounds gives them over d (the master, or a view of it with its tables in the scratch),
 * kept in its record: they are taken again only when what the context paints changed since (forget_bounds_up). */
static bool ctx_bounds_in(embi_paint_cache *c, const embi_dl *d, float scale, uint32_t k, float out[4])
{
    embi_pctx_rec *r = &c->rec.data[k];
    if (r->bbv == 0) {
        r->bbv = dl_ctx_bounds(d, scale, k, r->bb) ? 1u : 2u;
    }
    if (r->bbv == 1) {
        memcpy(out, r->bb, sizeof r->bb);
    }
    return r->bbv == 1;
}

static bool ctx_bounds(embi_paint_cache *c, float scale, uint32_t k, float out[4])
{
    return ctx_bounds_in(c, &c->master, scale, k, out);
}

/* The bounds of the items of record i, kept in it in the same way. */
static bool rec_bounds(embi_paint_cache *c, float scale, uint32_t i, float out[4])
{
    embi_prec *r = &c->prec.data[i];
    if (r->ibv == 0) {
        r->ibv = items_bounds(&c->master, scale, r->first, r->first + r->count, r->ib) ? 1u : 2u;
    }
    if (r->ibv == 1) {
        memcpy(out, r->ib, sizeof r->ib);
    }
    return r->ibv == 1;
}

/* What context k paints changed: its bounds and those of the contexts around it are taken again. */
static void forget_bounds_up(embi_paint_cache *c, uint32_t k)
{
    while (k < c->rec.len) {
        c->rec.data[k].bbv = 0;
        if (k == 0) {
            break;
        }
        k = c->rec.data[k].parent_ctx;
    }
}

/* The entries of the transforms the contexts [top, sub_end) of top made moved: their bounds, those of their records and those of
 * the contexts around top are taken again. The record index must be valid. */
static void forget_bounds_subtree(embi_paint_cache *c, uint32_t top)
{
    const uint32_t end = c->rec.data[top].sub_end;
    for (uint32_t k = top; k < end && k < c->rec.len; k++) {
        c->rec.data[k].bbv = 0;
    }
    forget_bounds_up(c, top);
    if (top < c->crec.len && c->crec.data[top] < c->prec.len) {
        for (uint32_t i = c->crec.data[top]; i < c->prec.len && c->prec.data[i].ctx >= top && c->prec.data[i].ctx < end; i++) {
            c->prec.data[i].ibv = 0;
        }
    }
}

/* The entries of the transforms moved everywhere (a scroll): no bounds are known. */
static void forget_bounds_all(embi_paint_cache *c)
{
    for (uint32_t k = 0; k < c->rec.len; k++) {
        c->rec.data[k].bbv = 0;
    }
    for (uint32_t i = 0; i < c->prec.len; i++) {
        c->prec.data[i].ibv = 0;
    }
}

/* With the verification: every bounds the cache keeps are those the items give now. */
static void verify_bounds(const embi_paint_cache *c, float scale)
{
    float b[4];
    for (uint32_t k = 0; k < c->rec.len && k < c->master.ctxs.len; k++) {
        const embi_pctx_rec *r = &c->rec.data[k];
        if (r->bbv != 0 && (dl_ctx_bounds(&c->master, scale, k, b) != (r->bbv == 1) || (r->bbv == 1 && memcmp(b, r->bb, sizeof b) != 0))) {
            embi_incr_verify_fail("paint: the bounds a context keeps are not those of its items");
            return;
        }
    }
    for (uint32_t i = 0; i < c->prec.len; i++) {
        const embi_prec *r = &c->prec.data[i];
        if (r->ibv != 0 && (items_bounds(&c->master, scale, r->first, r->first + r->count, b) != (r->ibv == 1) ||
                            (r->ibv == 1 && memcmp(b, r->ib, sizeof b) != 0))) {
            embi_incr_verify_fail("paint: the bounds a record keeps are not those of its items");
            return;
        }
    }
}

static void anim_undo_all(embi_paint_cache *c)
{
    for (uint32_t i = c->a_undo.len; i > 0; i--) {
        const anim_undo *u = &c->a_undo.data[i - 1];
        memcpy(c->master.xforms.data[u->xf].m, u->m, sizeof u->m);
    }
    embi_vec_clear(&c->a_undo);
    embi_vec_clear(&c->ops);
    embi_vec_clear(&c->pitems);
}

int embi_paint_document_anim(embi_paint_cache *c, embi_dl *list, uint32_t *content_len, embi_layout_engine *e,
                             const embi_document *doc, const embi_paint_cfg *cfg, const embi_style_live *upd, uint32_t nupd,
                             const float (**rects)[4], uint32_t *nrects)
{
    uint64_t serial = 0;
    embi_element *const *els = nullptr;
    uint32_t nels = 0;
    *nrects = 0;
    *rects = nullptr;
    bool lay_ok = embi_layout_paint_dirty(e, doc, &serial, &els, &nels);
    /* The elements whose paint changed in this frame (their colors moved with the animation, or something else painted) are
     * repainted in the same update: they are targets of the patch below, next to the boxes a moved matrix re-snaps. */
    if (nupd == 0 || !lay_ok || c->touch != 0 || !c->painted || !c->valid || c->doc != doc || c->serial != serial ||
        !cfg_same(c, cfg) || c->run_epoch != embi_layout_run_epoch((embi_layout_engine *)(uintptr_t)e, doc) ||
        list != c->sync_list || c->sync_gen != c->gen || *content_len != c->master.items.len ||
        list->items.len < *content_len || !master_ok(c)) {
        WHY(c, EMBI_PW_ANIM_STATE);
        return 0;
    }
    embi_thash_sync(&c->thash, doc, serial, c->run_epoch);
    index_build(c);
    embi_dl *m = &c->master;
    /* the contexts the updates name */
    embi_vec_clear(&c->a_set);
    for (uint32_t i = 0; i < nupd; i++) {
        uint64_t v = 0;
        if (!embi_hashmap_get(&c->cmap, (uint64_t)(uintptr_t)upd[i].el, &v) || v == 0 || v == UINT32_MAX) {
            WHY(c, EMBI_PW_ANIM_CTX);
            return 0; /* a box that makes no stacking context of its own (or several): its paint is built by the context */
        }
        const uint32_t k = (uint32_t)v - 1u;
        if (k == 0 || (c->rec.data[k].flags & EMBI_PCF_PLAIN) == 0 || embi_pb_named(upd[i].el, "html") ||
            embi_pb_named(upd[i].el, "body") || c->crec.data[k] == UINT32_MAX) {
            WHY(c, EMBI_PW_ANIM_CTX);
            return 0;
        }
        embi_vec_push(&c->a_set, k);
    }
    qsort(c->a_set.data, c->a_set.len, sizeof(uint32_t), cmp_u32);
    /* the outermost of them: a context moves what it nests */
    embi_vec_clear(&c->a_top);
    for (uint32_t i = 0, reach = 0; i < c->a_set.len; i++) {
        const uint32_t k = c->a_set.data[i];
        if (c->a_top.len > 0 && k < reach) {
            continue;
        }
        embi_vec_push(&c->a_top, k);
        reach = c->rec.data[k].sub_end;
    }
    const bool verify = embi_incr_verify_mode() != 0;
    const float scale = cfg != nullptr && cfg->scale > 0.0f ? cfg->scale : 1.0f;
    embi_dl before;
    memset(&before, 0, sizeof before);
    if (verify) {
        dl_copy(&before, list);
    }
    embi_vec_clear(&c->a_undo);
    embi_vec_clear(&c->ops);
    embi_vec_clear(&c->pitems);
    embi_vec_clear(&c->a_pre);
    embi_vec_clear(&c->a_els);
    embi_vec_clear(&c->a_lite);
    for (uint32_t i = 0; i < c->a_top.len; i++) {
        rect4 b;
        if (ctx_bounds(c, scale, c->a_top.data[i], b.r)) {
            embi_vec_push(&c->a_pre, b);
        }
    }
    plan pl = {0};
    if (!plan_open(c, e, doc, cfg, &pl)) {
        WHY(c, EMBI_PW_PLAN_OPEN);
        if (verify) {
            embi_dl_free(&before);
        }
        return 0;
    }
    bool ok = true;
    /* the transforms: each context of the subtree gets the matrix its style and live value give, under its parent's entry */
    for (uint32_t t = 0; t < c->a_top.len && ok; t++) {
        const uint32_t top = c->a_top.data[t];
        const embi_pctx_rec *tr = &c->rec.data[top];
        const uint32_t undo0 = c->a_undo.len;
        uint32_t nown = 0;
        for (uint32_t j = top; j < tr->sub_end && ok; j++) {
            const embi_pctx_rec *rj = &c->rec.data[j];
            if ((rj->flags & EMBI_PCF_PLAIN) == 0) {
                WHY(c, EMBI_PW_ANIM_CTX);
                ok = false;
                break;
            }
            const embi_element *el = embi_pb_frag_element(rj->f);
            const embi_value *live = el != nullptr && rj->f->box->pe == 0
                                         ? embi_style_live_value(pl.p.se, el, EMBI_PROP_transform)
                                         : nullptr;
            float mx[6];
            const int rc = embi_paint_ctx_matrix(&pl.p, rj->f, rj->kx, rj->ky, rj->xf_parent, live, mx);
            if (rc < 0 || (rc == 1) != (rj->xf_own != 0) || (rc == 1 && rj->xf_own >= m->xforms.len)) {
                WHY(c, EMBI_PW_ANIM_MATRIX);
                ok = false;
                break;
            }
            if (rc == 1) {
                nown++;
                float *cur = m->xforms.data[rj->xf_own].m;
                if (memcmp(cur, mx, sizeof mx) != 0) {
                    anim_undo u;
                    u.xf = rj->xf_own;
                    memcpy(u.m, cur, sizeof u.m);
                    embi_vec_push(&c->a_undo, u);
                    memcpy(cur, mx, sizeof mx);
                }
            }
        }
        if (!ok) {
            break;
        }
        if (c->a_undo.len == undo0) {
            continue; /* no transform of the subtree moved (an opacity only) */
        }
        forget_bounds_subtree(c, top);
        /* every transform entry the context made is the own entry of a context of its subtree */
        if (nown != tr->xf_hi - tr->xf_lo) {
            WHY(c, EMBI_PW_ANIM_ITEMS);
            ok = false;
            break;
        }
        if ((tr->flags & EMBI_PCF_UNSNAPPED) != 0) {
            /* snapped in its own space (its transform animates): what it paints is the same under any matrix that is a
             * translation when the old one was, and under any other when the old one was not */
            bool kept = true;
            for (uint32_t u = undo0; u < c->a_undo.len && kept; u++) {
                const uint32_t x = c->a_undo.data[u].xf;
                kept = xf_translation(c->a_undo.data[u].m) == xf_translation(m->xforms.data[x].m);
            }
            if (!kept) {
                WHY(c, EMBI_PW_ANIM_MATRIX);
                ok = false;
                break;
            }
            continue;
        }
        /* what it paints is all in records */
        if (tr->clip_hi != tr->clip_lo) {
            WHY(c, EMBI_PW_ANIM_ITEMS);
            ok = false;
            break;
        }
        uint32_t nlayer = 0, counted = 0;
        for (uint32_t j = top; j < tr->sub_end; j++) {
            nlayer += (c->rec.data[j].flags & EMBI_PCF_LAYER) != 0 ? 1u : 0u;
        }
        for (uint32_t i = c->crec.data[top] + 1; i < c->prec.len && c->prec.data[i].ctx >= top && c->prec.data[i].ctx < tr->sub_end; i++) {
            if (c->prec.data[i].kind != EMBI_PR_CTX) {
                counted += c->prec.data[i].count;
            }
        }
        if (m->ctxs.data[top].end - m->ctxs.data[top].first != counted + 2u * nlayer) {
            WHY(c, EMBI_PW_ANIM_ITEMS);
            ok = false;
            break;
        }
        /* a box that is snapped to the device grid under a translation is made again where an edge of it moved: it is a target
         * of the patch below, whose repeat of its records is the check */
        for (uint32_t i = c->crec.data[top] + 1; i < c->prec.len; i++) {
            const embi_prec *r = &c->prec.data[i];
            if (r->ctx < top || r->ctx >= tr->sub_end) {
                break;
            }
            if (r->kind != EMBI_PR_SELF || r->count == 0 || r->el == nullptr) {
                continue;
            }
            bool moved = false, snaps = false;
            for (uint32_t u = undo0; u < c->a_undo.len; u++) {
                if (c->a_undo.data[u].xf == r->xf) {
                    moved = true;
                    snaps = xf_translation(c->a_undo.data[u].m) || xf_translation(m->xforms.data[r->xf].m);
                }
            }
            if (moved && snaps) {
                embi_vec_push(&c->a_els, (embi_element *)(uintptr_t)r->el);
                embi_vec_push(&c->a_lite, (uint8_t)1u);
            }
        }
    }
    /* the opacities */
    for (uint32_t i = 0; i < nupd && ok; i++) {
        if (upd[i].opacity == nullptr) {
            continue;
        }
        uint64_t v = 0;
        (void)embi_hashmap_get(&c->cmap, (uint64_t)(uintptr_t)upd[i].el, &v);
        const embi_pctx_rec *r = &c->rec.data[(uint32_t)v - 1u];
        /* the group stays at an opacity of 1 only for a running opacity animation (the style's flag), as a full build makes it */
        if ((r->flags & EMBI_PCF_LAYER) == 0 ||
            (!(anim_opacity(upd[i].opacity) < 1.0f) && !embi_style_opacity_anim(r->f->box->style))) {
            WHY(c, EMBI_PW_ANIM_OPACITY);
            ok = false;
        }
    }
    plan_close(c, &pl);
    /* the elements whose paint changed, and those a moved matrix re-snaps: repainted over the matrices the master holds now */
    bool patched = false;
    if (ok && (nels > 0 || c->a_els.len > 0)) {
        const uint8_t *lite = embi_layout_paint_dirty_colors(e, doc);
        for (uint32_t i = 0; i < nels; i++) {
            embi_vec_push(&c->a_els, els[i]);
            embi_vec_push(&c->a_lite, (uint8_t)(lite != nullptr ? lite[i] : 0u));
        }
        embi_ctlc_begin(c->ctlc, c->run_epoch, false);
        plan pl2 = {0};
        bool opened = false;
        ok = plan_targets(c, e, doc, cfg, c->a_els.data, c->a_lite.data, c->a_els.len, &pl2, &opened);
        plan_close(c, &pl2);
        ok = ok && embi_hashmap_len(&c->dirty) == 0 && (c->ops.len == 0 || list_tables_ok(list, &c->master));
        patched = true;
    }
    if (!ok) {
        if (patched) {
            WHY(c, EMBI_PW_ANIM_DIRTY);
        }
        anim_undo_all(c);
        embi_vec_clear(&c->pdmg);
        embi_hashmap_clear(&c->dirty);
        if (verify) {
            embi_dl_free(&before);
        }
        return 0;
    }
    if (!patched) {
        embi_vec_clear(&c->pdmg);
    }
    /* commit: the transforms, the repainted boxes and the opacities, in the master and in the list handed out */
    for (uint32_t i = 0; i < c->a_undo.len; i++) {
        const uint32_t x = c->a_undo.data[i].xf;
        if (x < list->xforms.len) {
            memcpy(list->xforms.data[x].m, m->xforms.data[x].m, sizeof list->xforms.data[x].m);
        }
    }
    uint32_t replayed = 0;
    if (c->ops.len > 0) {
        list->scroll_rigid = list->scroll_rigid || m->scroll_rigid;
        list_take_tables(list, m);
        ops_apply(c, list);
        replayed = c->last_patch_items;
    }
    for (uint32_t i = 0; i < nupd; i++) {
        if (upd[i].opacity == nullptr) {
            continue;
        }
        uint64_t v = 0;
        (void)embi_hashmap_get(&c->cmap, (uint64_t)(uintptr_t)upd[i].el, &v);
        const uint32_t first = m->ctxs.data[(uint32_t)v - 1u].first;
        const float a = anim_opacity(upd[i].opacity);
        m->items.data[first].f[0] = a;
        list->items.data[first].f[0] = a;
    }
    /* the damage: what the contexts covered before, and what they cover now */
    for (uint32_t i = 0; i < c->a_pre.len; i++) {
        embi_vec_push(&c->pdmg, c->a_pre.data[i]);
    }
    for (uint32_t i = 0; i < c->a_top.len; i++) {
        rect4 b;
        if (ctx_bounds(c, scale, c->a_top.data[i], b.r)) {
            embi_vec_push(&c->pdmg, b);
        }
    }
    if (verify) {
        verify_patch(c, e, doc, cfg, list, &before);
        embi_dl_free(&before);
    }
    embi_vec_clear(&c->a_undo);
    embi_vec_clear(&c->ops);
    embi_vec_clear(&c->pitems);
    if (patched) {
        embi_layout_paint_clean(e, doc);
        embi_ctlc_commit(c->ctlc);
    }
    c->last_patch_items = replayed;
    c->info_mode = EMBI_PM_ANIM;
    c->info_items = replayed;
    c->n_incr++;
    c->n_patch++;
    c->last_incr = true;
    c->last_patch = true;
    c->painted = true;
    c->rebuilt = 0;
    *content_len = m->items.len;
    if (c->pdmg.len > 16) {
        /* many contexts moved: one rectangle around what they covered and cover */
        rect4 u = c->pdmg.data[0];
        for (uint32_t i = 1; i < c->pdmg.len; i++) {
            u.r[0] = fminf(u.r[0], c->pdmg.data[i].r[0]);
            u.r[1] = fminf(u.r[1], c->pdmg.data[i].r[1]);
            u.r[2] = fmaxf(u.r[2], c->pdmg.data[i].r[2]);
            u.r[3] = fmaxf(u.r[3], c->pdmg.data[i].r[3]);
        }
        c->pdmg.len = 1;
        c->pdmg.data[0] = u;
    }
    *rects = (const float (*)[4])c->pdmg.data;
    *nrects = c->pdmg.len;
    return 1;
}

/* Pushes onto c->pdmg the bounds of the nearest context at or above the fragment of el's box (c->ctxmap: the context of each
 * context root fragment), whose items hold all that el paints; for the pieces of an inline box, which lie on the lines of the
 * block around them, from that block. False when it cannot tell: no box or fragment. */
static bool enclosing_ctx_damage(embi_paint_cache *c, float scale, const embi_element *el)
{
    const embi_box *b = (const embi_box *)el->box;
    if (b == nullptr || embi_box_is_text(b) || b->el != el || b->frag == nullptr) {
        return false;
    }
    const embi_frag *from = b->frag;
    while (from != nullptr && from->kind == EMBI_FK_BOX && from->inl != 0) {
        from = from->parent;
    }
    for (const embi_frag *f = from; f != nullptr; f = f->parent) {
        uint64_t k = 0;
        if (embi_hashmap_get(&c->ctxmap, (uint64_t)(uintptr_t)f, &k)) {
            rect4 r;
            if (ctx_bounds(c, scale, (uint32_t)k, r.r)) {
                embi_vec_push(&c->pdmg, r);
            }
            return true;
        }
    }
    return false;
}

/* Pushes onto c->pdmg the bounds of what the records of el paint in the master, with those of its descendants when subtree.
 * False when a part of them is not known: a part of an element that is not recorded, or an element with a box and no record. */
static bool records_damage(embi_paint_cache *c, const embi_layout_engine *e, float scale, const embi_element *el, bool subtree)
{
    bool any = false;
    float u[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    const embi_node *top = &el->base;
    for (const embi_node *n = top; n != nullptr;) {
        if (n->type == EMBI_NODE_ELEMENT) {
            uint64_t head = 0;
            if (embi_hashmap_len(&c->unrec) > 0 && embi_hashmap_get(&c->unrec, (uint64_t)(uintptr_t)n, &head)) {
                /* a part of it is not recorded (it was in a group that folded, say): the context around it, which holds all of
                 * its items */
                if (!enclosing_ctx_damage(c, scale, (const embi_element *)n)) {
                    return false;
                }
                head = 0;
            } else if (!embi_hashmap_get(&c->emap, (uint64_t)(uintptr_t)n, &head) || head == 0) {
                embi_rectf bx;
                if (embi_layout_border_box(e, (const embi_element *)n, &bx) &&
                    !enclosing_ctx_damage(c, scale, (const embi_element *)n)) {
                    return false;
                }
                head = 0;
            }
            for (uint32_t i = (uint32_t)head; i != 0; i = c->prec.data[i - 1].next) {
                float b[4];
                if (!rec_bounds(c, scale, i - 1, b)) {
                    continue;
                }
                if (!any) {
                    memcpy(u, b, sizeof b);
                    any = true;
                } else {
                    u[0] = fminf(u[0], b[0]);
                    u[1] = fminf(u[1], b[1]);
                    u[2] = fmaxf(u[2], b[2]);
                    u[3] = fmaxf(u[3], b[3]);
                }
            }
        }
        /* the next node of the subtree, in tree order */
        if (subtree && n->first_child != nullptr) {
            n = n->first_child;
            continue;
        }
        while (n != top && n->next == nullptr) {
            n = n->parent;
        }
        n = n == top ? nullptr : n->next;
    }
    if (any) {
        rect4 b;
        memcpy(b.r, u, sizeof u);
        embi_vec_push(&c->pdmg, b);
    }
    return true;
}

/* Pushes onto c->pdmg the bounds of the nearest context that holds what el paints (all of its subtree when el is a context),
 * once per context (c->dmg_ctx), unless it is the root context. True when it did or had: those bounds hold what the records of
 * el and its subtree paint. A diff of two lists pairs the contexts whose content changed by their position between those that
 * did not, and compares a pair item by item: when a context came or went, a context that changed may be paired with another
 * and be damaged whole, so the damage has them whole. For an element whose context came or went, this is the context around
 * it in the list where it has none. The root context is first in both lists, and is always paired with itself: what changed
 * in it is the records' (records_damage). */
static bool ctx_whole_damage(embi_paint_cache *c, float scale, const embi_element *el)
{
    for (const embi_node *n = &el->base; n != nullptr; n = n->parent) {
        const embi_box *b = n->type == EMBI_NODE_ELEMENT ? (const embi_box *)((const embi_element *)n)->box : nullptr;
        if (b == nullptr || embi_box_is_text(b) || b->el != (const embi_element *)n || b->frag == nullptr) {
            continue; /* no box of its own (display: contents, an anonymous wrapper): its parent's */
        }
        const embi_frag *f = b->frag;
        while (f != nullptr && f->kind == EMBI_FK_BOX && f->inl != 0) {
            f = f->parent; /* the pieces of an inline box: from the block around their lines */
        }
        for (; f != nullptr; f = f->parent) {
            uint64_t k = 0;
            if (embi_hashmap_get(&c->ctxmap, (uint64_t)(uintptr_t)f, &k)) {
                if (k == 0) {
                    return false;
                }
                rect4 r;
                if (embi_hashmap_put(&c->dmg_ctx, k, 1) && ctx_bounds(c, scale, (uint32_t)k, r.r)) {
                    embi_vec_push(&c->pdmg, r);
                }
                return true;
            }
        }
        return false;
    }
    return false;
}

/* restack_build: records the contexts of the list before (pass 0), or checks those of the list after against them (pass 1):
 * true when the contexts that are in both lists keep their order, and the contexts that came or went are those of the
 * elements that restacked. Then the diff of the lists keeps the contexts that did not change where they are, and pairs the
 * others among themselves. */
static bool restack_order(embi_paint_cache *c, int pass)
{
    const uint64_t of_stk = (uint64_t)1 << 32;
    uint64_t n_stk = 0, common = 0, common_stk = 0, last = 0;
    if (pass == 0) {
        embi_hashmap_clear(&c->rs_pos);
    }
    for (uint32_t k = 0; k < c->rec.len; k++) {
        const embi_frag *f = c->rec.data[k].f;
        const embi_element *el = f != nullptr ? embi_pb_frag_element(f) : nullptr;
        uint64_t one = 0;
        const bool stk = el != nullptr && embi_hashmap_get(&c->rs_stk, (uint64_t)(uintptr_t)el, &one);
        if (f == nullptr) {
            return false;
        }
        if (pass == 0) {
            (void)embi_hashmap_put(&c->rs_pos, (uint64_t)(uintptr_t)f, ((uint64_t)k + 1u) | (stk ? of_stk : 0u));
            continue;
        }
        uint64_t v = 0;
        if (embi_hashmap_get(&c->rs_pos, (uint64_t)(uintptr_t)f, &v)) {
            const uint64_t at = v & (of_stk - 1u);
            if (at <= last) {
                return false; /* it moved against another that is in both */
            }
            last = at;
            common++;
            common_stk += (v & of_stk) != 0 ? 1u : 0u;
        } else if (!stk) {
            return false; /* it came, and is not one of the restacked elements' */
        }
    }
    if (pass == 0) {
        return true;
    }
    /* those that went: the restacked elements' only */
    embi_hashmap_iter it = embi_hashmap_iter_begin(&c->rs_pos);
    uint64_t key = 0, v = 0, n0 = 0;
    while (embi_hashmap_iter_next(&it, &key, &v)) {
        n0++;
        n_stk += (v & of_stk) != 0 ? 1u : 0u;
    }
    return n0 - common == n_stk - common_stk;
}

/* The fragment the walk paints el from (the block around the pieces of an inline box), or that of the nearest ancestor with a
 * box of its own; nullptr when there is none. */
static const embi_frag *el_frag(const embi_element *el)
{
    for (const embi_node *n = &el->base; n != nullptr; n = n->parent) {
        const embi_box *b = n->type == EMBI_NODE_ELEMENT ? (const embi_box *)((const embi_element *)n)->box : nullptr;
        if (b == nullptr || embi_box_is_text(b) || b->el != (const embi_element *)n || b->frag == nullptr) {
            continue;
        }
        const embi_frag *f = b->frag;
        while (f != nullptr && f->kind == EMBI_FK_BOX && f->inl != 0) {
            f = f->parent;
        }
        return f;
    }
    return nullptr;
}

/* The records [*r0, *r1) of context ci and the contexts it nests: from its marker on (index_build). */
static bool ctx_records(const embi_paint_cache *c, uint32_t ci, uint32_t *r0, uint32_t *r1)
{
    if (ci >= c->crec.len || c->crec.data[ci] >= c->prec.len) {
        return false;
    }
    uint32_t i = c->crec.data[ci];
    if (c->prec.data[i].kind != EMBI_PR_CTX || c->prec.data[i].ctx != ci) {
        return false;
    }
    const uint32_t end = c->rec.data[ci].sub_end;
    *r0 = i;
    for (i++; i < c->prec.len && c->prec.data[i].ctx >= ci && c->prec.data[i].ctx < end; i++) {
    }
    *r1 = i;
    return true;
}

/* The first context whose marker record is at or after record r (the contexts are made in the order of their markers):
 * the context index a run that ends before r and nests none sits at. */
static uint32_t ctx_at_record(const embi_paint_cache *c, uint32_t r)
{
    uint32_t lo = 0, hi = c->crec.len;
    while (lo < hi) {
        const uint32_t mid = lo + (hi - lo) / 2u;
        if (c->crec.data[mid] < r) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }
    return lo;
}

/* The run that S (its fragment f, now a stacking context) painted as a unit of the context around it in the list before:
 * from the record of its box on, the records of its subtree and the contexts it nests, up to the next record of that context
 * or of a context it holds (index_build). False when the run is not known exactly: no record of the box, records of the
 * subtree that are not together, items after the run that no record names. */
static bool restack_came(const embi_paint_cache *c, const embi_element *S, const embi_frag *f, bunit *u)
{
    const embi_dl *m = &c->master;
    uint64_t head = 0;
    if (!embi_hashmap_get(&c->emap, (uint64_t)(uintptr_t)S, &head) || head == 0) {
        return false;
    }
    uint32_t r0 = UINT32_MAX;
    for (uint32_t i = (uint32_t)head; i != 0; i = c->prec.data[i - 1u].next) {
        const embi_prec *q = &c->prec.data[i - 1u];
        if (q->kind == EMBI_PR_SELF && q->f == f) {
            if (r0 != UINT32_MAX) {
                return false;
            }
            r0 = i - 1u;
        }
    }
    if (r0 == UINT32_MAX) {
        return false;
    }
    const embi_prec *s0 = &c->prec.data[r0];
    const uint32_t pc = s0->ctx;
    if (pc >= c->rec.len) {
        return false;
    }
    uint32_t cA = UINT32_MAX, cB = 0, cov = s0->first + s0->count, r = r0 + 1u;
    for (; r < c->prec.len; r++) {
        const embi_prec *q = &c->prec.data[r];
        if (cA != UINT32_MAX && q->ctx >= cA && q->ctx < cB) {
            continue; /* in a context the run nests */
        }
        if (q->kind == EMBI_PR_CTX) {
            const uint32_t k = q->ctx;
            if (k >= c->rec.len || c->rec.data[k].parent_ctx != pc || !el_within(embi_pb_frag_element(c->rec.data[k].f), S)) {
                break;
            }
            if (cA == UINT32_MAX) {
                cA = cB = k;
            }
            if (k != cB) {
                return false;
            }
            cB = c->rec.data[k].sub_end;
            cov = m->ctxs.data[k].end > cov ? m->ctxs.data[k].end : cov;
            continue;
        }
        if (q->ctx != pc || !el_within(q->el, S)) {
            break;
        }
        cov = q->first + q->count > cov ? q->first + q->count : cov;
    }
    /* the end of the run: the next unit of the context, or the end of the context. The records of the run must cover it to there:
     * items between them and the next unit that no record names may be the next unit's (a table's backgrounds and borders), and
     * the run is built again without them */
    uint32_t i1 = m->ctxs.data[pc].end;
    if (r < c->prec.len) {
        const embi_prec *q = &c->prec.data[r];
        if (q->kind == EMBI_PR_CTX && q->ctx < c->rec.len && c->rec.data[q->ctx].parent_ctx == pc) {
            i1 = m->ctxs.data[q->ctx].first;
        } else if (q->kind != EMBI_PR_CTX && q->ctx == pc) {
            i1 = q->first;
        }
    }
    if (cov != i1 || s0->first >= i1) {
        return false;
    }
    u->kind = U_CAME;
    u->ci = cA != UINT32_MAX ? cA : ctx_at_record(c, r);
    u->sub_end = cA != UINT32_MAX ? cB : u->ci;
    u->i0 = s0->first;
    u->i1 = i1;
    u->r0 = r0;
    u->r1 = r;
    u->kx = s0->bb[0];
    u->ky = s0->bb[1];
    u->xf = s0->xf;
    u->clip = s0->clip;
    u->pc = pc;
    u->grp = (s0->flags & EMBI_PRF_GROUPED) != 0 ? 1u : 0u;
    u->unsnap = (s0->flags & EMBI_PRF_UNSNAPPED) != 0 ? 1u : 0u;
    return true;
}

/* Whether the records [r0, r1) and the contexts [k0, k1) are exactly what S paints, so that the run can be built again from S
 * alone: every record there paints for S or an element inside it (in the context pc around the run, or in one of those
 * contexts), and every record and every context of the list whose element is S or inside it (its pseudo-elements and markers
 * too) is there. A record of another element inside the run (the marker of a list item around S, painted in S's first line),
 * or one of S's outside it (a box laid out elsewhere), and the run is not S's alone. */
static bool run_owned(const embi_paint_cache *c, const embi_element *S, uint32_t r0, uint32_t r1, uint32_t k0, uint32_t k1,
                      uint32_t pc)
{
    if (r1 > c->prec.len || r0 >= r1) {
        return false;
    }
    for (uint32_t i = r0; i < r1; i++) {
        const embi_prec *q = &c->prec.data[i];
        if (q->kind == EMBI_PR_CTX) {
            if (q->ctx < k0 || q->ctx >= k1 || q->ctx >= c->rec.len || !el_within(embi_pb_frag_element(c->rec.data[q->ctx].f), S)) {
                return false;
            }
        } else if ((q->ctx != pc && (q->ctx < k0 || q->ctx >= k1)) || !el_within(q->el, S)) {
            return false;
        }
    }
    const embi_node *n = &S->base;
    while (n != nullptr) {
        if (n->type == EMBI_NODE_ELEMENT) {
            const uint64_t key = (uint64_t)(uintptr_t)n;
            uint64_t v = 0;
            if (embi_hashmap_get(&c->emap, key, &v)) {
                for (uint32_t i = (uint32_t)v; i != 0; i = c->prec.data[i - 1u].next) {
                    if (i - 1u < r0 || i - 1u >= r1) {
                        return false;
                    }
                }
            }
            if (embi_hashmap_get(&c->cmap, key, &v) && (v == UINT32_MAX || v == 0 || v - 1u < k0 || v - 1u >= k1)) {
                return false;
            }
        }
        if (n->first_child != nullptr) {
            n = n->first_child;
            continue;
        }
        while (n != &S->base && n->next == nullptr) {
            n = n->parent;
        }
        n = n == &S->base ? nullptr : n->next;
    }
    return true;
}

static int cmp_bunit(const void *a, const void *b)
{
    const bunit *x = a, *y = b;
    if (x->i0 != y->i0) {
        return x->i0 < y->i0 ? -1 : 1;
    }
    return x->ci < y->ci ? -1 : x->ci > y->ci ? 1 : 0;
}

/* A context that a dirty element paints in is built again (unless a unit that came or went builds it): false for the root
 * context, which is the whole list. */
static bool dirty_ctx_add(embi_paint_cache *c, uint32_t k)
{
    if (k == 0 || k >= c->rec.len) {
        return false;
    }
    if (c->rs_cov.data[k] == 0 && embi_hashmap_put(&c->dmg_ctx, k, 1)) {
        embi_vec_push(&c->todo, k);
    }
    return true;
}

/* The same for the nearest context at or above fragment f; nothing when a run that came or went holds f. */
static bool dirty_at_frag(embi_paint_cache *c, const embi_frag *f)
{
    uint64_t k = 0;
    for (; f != nullptr; f = f->parent) {
        uint64_t one = 0;
        if (embi_hashmap_get(&c->rs_stk, (uint64_t)(uintptr_t)f, &one)) {
            return true;
        }
        if (embi_hashmap_get(&c->ctxmap, (uint64_t)(uintptr_t)f, &k)) {
            return dirty_ctx_add(c, (uint32_t)k);
        }
    }
    return false;
}

/* Stacking contexts that came or went where the item order does not change: each element of stk is a box positioned relative
 * with z-index auto whose subtree holds no context with a z-index (embi_paint_restack_flat). Painted as a context or as a unit
 * of the context around it, it paints the same items in the same place among the others; only the context entries around its
 * run, its own group and transform, and the parents of what it nests change. So the list is not built: the runs of those
 * elements are built again into their new grouping, with the contexts that hold the other dirty elements (els), and the rest
 * of the list is copied (rebuild_batch). False, with the master as it was, when that cannot be done exactly: an element that
 * is not such a box, a run or a context whose records are not known, the root context dirty, a group around a run that came or
 * went (it folds or not with what it nests), a run under a perspective. */
static bool restack_inplace(embi_paint_cache *c, const embi_layout_engine *e, const embi_document *doc, const embi_paint_cfg *cfg,
                            float scale, embi_element *const *els, uint32_t nels, embi_element *const *stk, uint32_t nstk)
{
    embi_dl *m = &c->master;
    const embi_frag *root = embi_layout_root(e, doc);
    if (nstk == 0 || root == nullptr || c->rec.len == 0 || m->ctxs.len != c->rec.len || c->rec.data[0].f != root) {
        return false;
    }
    index_build(c);
    for (uint32_t k = 0; k < c->rec.len; k++) {
        if (k >= c->crec.len || c->crec.data[k] == UINT32_MAX) {
            return false; /* a context without its marker record */
        }
    }
    embi_hashmap_clear(&c->ctxmap);
    for (uint32_t k = 0; k < c->rec.len; k++) {
        (void)embi_hashmap_put(&c->ctxmap, (uint64_t)(uintptr_t)c->rec.data[k].f, k);
    }
    embi_vec_clear(&c->b_units);
    embi_hashmap_clear(&c->rs_stk); /* the fragments of the elements whose contexts came or went -> 1 */
    for (uint32_t i = 0; i < nstk; i++) {
        const embi_element *S = stk[i];
        const embi_box *b = (const embi_box *)S->box;
        if (b == nullptr || embi_box_is_text(b) || b->el != S || b->frag == nullptr || S->base.parent == nullptr ||
            S->base.parent->type != EMBI_NODE_ELEMENT) {
            return false;
        }
        const embi_frag *f = b->frag;
        if (!embi_paint_restack_flat(f) || under_perspective(f)) {
            return false;
        }
        bunit u;
        memset(&u, 0, sizeof u);
        u.f = f;
        u.el = S;
        uint64_t k = 0;
        const bool was = embi_hashmap_get(&c->ctxmap, (uint64_t)(uintptr_t)f, &k);
        const bool now = (f->flags & EMBI_FF_STACKING) != 0;
        if (was == now) {
            return false; /* a context in both lists (its z-index changed), or in neither */
        }
        if (was) {
            const uint32_t ci = (uint32_t)k;
            const embi_pctx_rec *r = &c->rec.data[ci];
            if (ci == 0 || !ctx_records(c, ci, &u.r0, &u.r1)) {
                return false;
            }
            u.kind = U_WENT;
            u.ci = ci;
            u.sub_end = r->sub_end;
            u.i0 = m->ctxs.data[ci].first;
            u.i1 = m->ctxs.data[ci].end;
            u.kx = r->kx;
            u.ky = r->ky;
            u.xf = r->xf_parent;
            u.clip = r->clip_parent;
            u.pc = r->parent_ctx;
            u.grp = (r->flags & EMBI_PCF_GRPIN) != 0 ? 1u : 0u;
            u.unsnap = (r->flags & EMBI_PCF_UNSNAPIN) != 0 ? 1u : 0u;
        } else if (!restack_came(c, S, f, &u)) {
            return false;
        }
        if (!run_owned(c, S, u.r0, u.r1, u.ci, u.sub_end, u.kind == U_WENT ? UINT32_MAX : u.pc)) {
            return false;
        }
        if (u.i1 <= u.i0 || u.pc >= c->rec.len || (c->rec.data[u.pc].flags & EMBI_PCF_LAYER) != 0) {
            return false;
        }
        embi_vec_push(&c->b_units, u);
        (void)embi_hashmap_put(&c->rs_stk, (uint64_t)(uintptr_t)f, 1);
    }
    /* the contexts of the list before that the runs build again */
    embi_vec_reserve(&c->rs_cov, c->rec.len);
    c->rs_cov.len = c->rec.len;
    memset(c->rs_cov.data, 0, c->rec.len);
    for (uint32_t j = 0; j < c->b_units.len; j++) {
        for (uint32_t k = c->b_units.data[j].ci; k < c->b_units.data[j].sub_end; k++) {
            c->rs_cov.data[k] = 1;
        }
    }
    /* the records of those runs */
    embi_vec_reserve(&c->rs_rec, c->prec.len);
    c->rs_rec.len = c->prec.len;
    memset(c->rs_rec.data, 0, c->prec.len);
    for (uint32_t j = 0; j < c->b_units.len; j++) {
        memset(c->rs_rec.data + c->b_units.data[j].r0, 1, c->b_units.data[j].r1 - c->b_units.data[j].r0);
    }
    /* the contexts each other dirty element paints in, now and in the list before, unless a run holds them: the nearest context
     * of every fragment of its boxes (its own, its pseudo-elements', its anonymous ones: a fixed ::before hangs off the root) and
     * the context of every record it has */
    embi_vec_clear(&c->todo);
    embi_hashmap_clear(&c->dmg_ctx);
    for (uint32_t i = 0; i < nels; i++) {
        const embi_element *el = els[i];
        const embi_box *eb = (const embi_box *)el->box;
        if (eb == nullptr || embi_box_is_text(eb) || eb->el != el || eb->frag == nullptr) {
            if (!dirty_at_frag(c, el_frag(el))) {
                return false; /* no box, or the root context: the list is built */
            }
        } else {
            const embi_box *b = eb;
            while (b != nullptr) {
                const bool other = b != eb && b->el != nullptr && b->el != el; /* another element's boxes */
                if (!other && !embi_box_is_text(b) && b->frag != nullptr &&
                    ((b->tflags & EMBI_TF_SPLIT) != 0 || !dirty_at_frag(c, b->frag))) {
                    return false;
                }
                const embi_box *ch = other ? nullptr : embi_box_first(b);
                if (ch != nullptr) {
                    b = ch;
                    continue;
                }
                while (b != eb && b->next == nullptr) {
                    b = b->parent;
                }
                b = b == eb ? nullptr : b->next;
            }
        }
        uint64_t head = 0;
        if (embi_hashmap_get(&c->emap, (uint64_t)(uintptr_t)el, &head)) {
            for (uint32_t r = (uint32_t)head; r != 0; r = c->prec.data[r - 1u].next) {
                if (c->rs_rec.data[r - 1u] == 0 && !dirty_ctx_add(c, c->prec.data[r - 1u].ctx)) {
                    return false;
                }
            }
        }
    }
    if (c->todo.len > 1) {
        qsort(c->todo.data, c->todo.len, sizeof c->todo.data[0], cmp_u32);
    }
    /* the outermost of those; a run inside one of them is built with it */
    uint32_t kept = 0, end = 0;
    for (uint32_t i = 0; i < c->todo.len; i++) {
        const uint32_t k = c->todo.data[i];
        if (i > 0 && k < end) {
            continue;
        }
        end = c->rec.data[k].sub_end;
        c->todo.data[kept++] = k;
        for (uint32_t q = k; q < end; q++) {
            c->rs_cov.data[q] = 2;
        }
    }
    c->todo.len = kept;
    uint32_t n = 0;
    for (uint32_t j = 0; j < c->b_units.len; j++) {
        const bunit *u = &c->b_units.data[j];
        if (c->rs_cov.data[u->kind == U_WENT ? u->ci : u->pc] != 2) {
            c->b_units.data[n++] = *u;
        }
    }
    c->b_units.len = n;
    for (uint32_t i = 0; i < c->todo.len; i++) {
        const uint32_t ci = c->todo.data[i];
        const embi_pctx_rec *r = &c->rec.data[ci];
        bunit u;
        memset(&u, 0, sizeof u);
        if (under_perspective(r->f) || !ctx_records(c, ci, &u.r0, &u.r1)) {
            return false;
        }
        u.kind = U_CTX;
        u.ci = ci;
        u.sub_end = r->sub_end;
        u.i0 = m->ctxs.data[ci].first;
        u.i1 = m->ctxs.data[ci].end;
        u.f = r->f;
        u.el = embi_pb_frag_element(r->f);
        u.kx = r->kx;
        u.ky = r->ky;
        u.xf = r->xf_parent;
        u.clip = r->clip_parent;
        u.pc = r->parent_ctx;
        u.grp = (r->flags & EMBI_PCF_GRPIN) != 0 ? 1u : 0u;
        u.unsnap = (r->flags & EMBI_PCF_UNSNAPIN) != 0 ? 1u : 0u;
        embi_vec_push(&c->b_units, u);
    }
    if (c->b_units.len > 1) {
        qsort(c->b_units.data, c->b_units.len, sizeof(bunit), cmp_bunit);
    }
    for (uint32_t j = 1; j < c->b_units.len; j++) {
        const bunit *a = &c->b_units.data[j - 1], *b = &c->b_units.data[j];
        if (b->i0 < a->i1 || b->ci < a->sub_end || b->r0 < a->r1) {
            return false; /* runs that overlap: one restacked inside another */
        }
    }
    return rebuild_batch(c, e, doc, cfg, scale, true);
}

/* Stacking contexts came or went in place (an element starts or stops being one, nothing else about the layout changed): the
 * list is built again, and the damage is what the elements that changed painted before and paint now, the subtrees of those
 * whose contexts changed, and the contexts around them whole (ctx_whole_damage). The rest of the list paints what it painted:
 * a context that comes or goes changes the order of its subtree's items against the others, which shows only where it
 * paints. When a context moved against the others (a z-index passed another), or a part of the damage is not known, the
 * damage is left to the caller (c->dmg_unknown), which compares the lists. False when that is known before the build: the
 * caller builds the list. */
static bool restack_build(embi_paint_cache *c, const embi_layout_engine *e, const embi_document *doc, const embi_paint_cfg *cfg,
                          uint64_t serial, embi_element *const *els, uint32_t nels, embi_element *const *stk, uint32_t nstk)
{
    if (c->touch != 0 || !master_ok(c)) {
        WHY(c, EMBI_PW_MASTER);
        return false;
    }
    /* No offset changed since the master was built or followed a scroll (embi_paint_document_scroll). master_ok compares the
     * offsets the master holds, but it holds one for a scroll container only when that had one to show (a range or an
     * offset): a copy of the rest of the list would keep a container that starts to scroll where it was, and the damage of
     * the elements that changed would not hold it. The caller builds the list, and compares it. */
    if (c->scroll_epoch != embi_layout_scroll_epoch((embi_layout_engine *)(uintptr_t)e, doc)) {
        WHY(c, EMBI_PW_MASTER);
        return false;
    }
    /* the canvas background may come from the root or the body, which no context and no record of theirs paints (incremental()
     * refuses them too): the caller builds the list, and compares it */
    for (uint32_t i = 0; i < nels + nstk; i++) {
        const embi_element *el = i < nels ? els[i] : stk[i - nels];
        if (embi_pb_named(el, "html") || embi_pb_named(el, "body")) {
            WHY(c, EMBI_PW_ROOT);
            return false;
        }
    }
    const float scale = cfg != nullptr && cfg->scale > 0.0f ? cfg->scale : 1.0f;
    embi_vec_clear(&c->pdmg);
    if (restack_inplace(c, e, doc, cfg, scale, els, nels, stk, nstk)) {
        if (!damage_from_items(c)) {
            c->dmg_unknown = true; /* the change made filters, planes or a dependence on the offsets: the caller compares */
        }
        return true;
    }
    embi_vec_clear(&c->pdmg);
    embi_hashmap_clear(&c->rs_stk);
    for (uint32_t i = 0; i < nstk; i++) {
        (void)embi_hashmap_put(&c->rs_stk, (uint64_t)(uintptr_t)stk[i], 1);
    }
    for (int pass = 0; pass < 2; pass++) {
        index_build(c);
        embi_hashmap_clear(&c->ctxmap);
        for (uint32_t k = 0; k < c->rec.len; k++) {
            (void)embi_hashmap_put(&c->ctxmap, (uint64_t)(uintptr_t)c->rec.data[k].f, k);
        }
        const bool order = restack_order(c, pass);
        if (!order) {
            WHY(c, EMBI_PW_EDIT);
        }
        bool known = order;
        embi_hashmap_clear(&c->dmg_ctx);
        for (uint32_t i = 0; i < nels && known; i++) {
            known = ctx_whole_damage(c, scale, els[i]) || records_damage(c, e, scale, els[i], false);
        }
        for (uint32_t i = 0; i < nstk && known; i++) {
            known = ctx_whole_damage(c, scale, stk[i]) || records_damage(c, e, scale, stk[i], true);
        }
        if (!known) {
            if (order) {
                WHY(c, EMBI_PW_UNREC);
            }
            if (pass == 0) {
                return false; /* the caller builds the list, and compares it */
            }
            c->dmg_unknown = true; /* the list is built: its damage is the diff's */
        }
        if (pass == 0) {
            if (!full_build(c, e, doc, cfg, serial)) {
                return false;
            }
            if (!damage_from_items(c)) {
                /* the change made filters, planes or a dependence on the offsets: the list is built, its damage is the diff's */
                c->dmg_unknown = true;
                break;
            }
        }
    }
    c->whole = true;
    return true;
}

void embi_paint_document_incr(embi_paint_cache *c, embi_dl *out, embi_layout_engine *e, const embi_document *doc,
                              const embi_paint_cfg *cfg, bool allow)
{
    uint64_t serial = 0;
    embi_element *const *els = nullptr;
    uint32_t nels = 0;
    bool lay_ok = embi_layout_paint_dirty(e, doc, &serial, &els, &nels);
    bool used = false;
    embi_thash_sync(&c->thash, doc, serial, embi_layout_run_epoch(e, doc));
    /* the list the cache filled last is the one the damage of this call is taken from, when the master has not moved since */
    const embi_dl *prev_list = c->sync_list;
    const uint32_t prev_len = c->sync_len;
    const bool chain = c->painted && c->valid && prev_list != nullptr && prev_list != out && c->sync_gen == c->gen;
    c->dmg_ok = false;
    c->kruns_gen = 0; /* keep_build sets the runs it copied */
    c->rebuilt = 0;
    c->w_painted = 0;
    c->w_copied = 0;
    c->w_came = 0;
    c->w_went = 0;
    c->last_patch = false;
    c->last_patch_items = 0;
    c->whole = false;
    c->dmg_unknown = false;
    c->rigid0 = c->master.scroll_rigid;
    const bool same = c->valid && c->doc == doc && c->serial == serial && cfg_same(c, cfg) &&
                      c->run_epoch == embi_layout_run_epoch((embi_layout_engine *)(uintptr_t)e, doc);
    embi_element *const *stk = nullptr;
    uint32_t nstk = 0;
    if (allow && lay_ok && same) {
        used = incremental(c, e, doc, cfg, els, nels);
    } else if (allow && same && embi_layout_paint_restacked(e, doc, &els, &nels, &stk, &nstk)) {
        WHY(c, EMBI_PW_NO_DIRTY_LIST);
        used = restack_build(c, e, doc, cfg, serial, els, nels, stk, nstk);
    } else {
        WHY(c, !allow ? EMBI_PW_NOT_ALLOWED : (!lay_ok ? EMBI_PW_NO_DIRTY_LIST : EMBI_PW_STALE));
    }
    const bool kept = !used && keep_build(c, e, doc, cfg, serial);
    if (!used && c->keep_next && !kept) {
        c->kst.refused++;
    }
    c->keep_next = false;
    c->touch = 0;
    if (kept) {
        c->kst.builds++;
        c->rebuilt = 0;
        c->last_patch = false;
        c->n_full++;
        c->info_mode = EMBI_PM_REBUILD;
        c->info_why &= ~(1u << EMBI_PW_NOT_ALLOWED);
        c->info_rebuilt = c->kst.painted;
        c->info_items = c->kst.items;
    } else if (!used) {
        c->rebuilt = 0;
        c->last_patch = false;
        if (!full_build(c, e, doc, cfg, serial)) {
            embi_dl_reset(out);
            embi_dl_reset(&c->master);
            c->valid = false;
            embi_layout_paint_clean(e, doc);
            c->chg_serial = embi_layout_changes_clear(e, doc);
            c->last_incr = false;
            return;
        }
        c->n_full++;
        c->info_mode = EMBI_PM_FULL;
    } else {
        c->segs_ok = false; /* the master was edited: its parts are not those of a build */
        c->n_incr++;
        if (c->last_patch) {
            c->n_patch++;
        }
        c->info_mode = c->whole ? EMBI_PM_FULL : c->last_patch ? EMBI_PM_PATCH : EMBI_PM_REBUILD;
        c->info_rebuilt = c->rebuilt;
        c->info_items = c->last_patch_items;
    }
    embi_ctlc_commit(c->ctlc);
    c->last_incr = used;
    c->painted = true;
    c->doc = doc;
    c->serial = serial;
    embi_layout_paint_clean(e, doc);
    c->chg_serial = embi_layout_changes_clear(e, doc); /* the master is the fragments as they are now */
    if (c->master.own_runs.len > 0) {
        /* the list owns runs (a list built without the control text cache): it cannot be copied, nor reused */
        embi_dl tmp = *out;
        *out = c->master;
        c->master = tmp;
        embi_dl_reset(&c->master);
        c->valid = false;
        c->gen++;
        return;
    }
    dl_copy(out, &c->master);
    c->sync_list = out;
    c->sync_gen = c->gen;
    c->sync_len = c->master.items.len;
    if (used && chain && !c->dmg_unknown) {
        /* the damage is what the call patched and rebuilt, before and after: the rest of the list is the one on screen */
        c->dmg_ok = true;
        c->dmg_prev = prev_list;
        if (c->pdmg.len > 64) {
            rect4 u = c->pdmg.data[0];
            for (uint32_t i = 1; i < c->pdmg.len; i++) {
                u.r[0] = fminf(u.r[0], c->pdmg.data[i].r[0]);
                u.r[1] = fminf(u.r[1], c->pdmg.data[i].r[1]);
                u.r[2] = fmaxf(u.r[2], c->pdmg.data[i].r[2]);
                u.r[3] = fmaxf(u.r[3], c->pdmg.data[i].r[3]);
            }
            c->pdmg.len = 1;
            c->pdmg.data[0] = u;
        }
    }
    if (embi_incr_verify_mode() != 0) {
        /* a full build is checked too: it takes kept items (the svg item cache) where a fresh build walks */
        embi_dl fresh;
        memset(&fresh, 0, sizeof fresh);
        embi_prec_vec fprec = {0};
        embi_hashmap fun;
        embi_hashmap_init(&fun);
        build_fresh(c, e, doc, cfg, &fresh, &fprec, &fun);
        const char *diff = nullptr;
        if (!embi_dl_equal_scrolled(out, &fresh)) {
            embi_incr_verify_fail(used ? "paint: an incrementally rebuilt display list differs from a full build"
                                       : "paint: a display list built with kept items differs from a fresh build");
        } else if ((diff = state_diff(c, out, &fprec, &fun)) != nullptr) {
            embi_incr_verify_fail(diff);
        } else if (c->dmg_ok && prev_len <= prev_list->items.len) {
            embi_dl before = *prev_list;
            before.items.len = prev_len; /* the page of the list on screen: its scrollbars are the caller's */
            verify_damage(c, cfg, &before, out, "paint: the damage of an incremental build does not cover the damage of the full diff");
        }
        if (cfg != nullptr && cfg->scale > 0.0f) {
            verify_bounds(c, cfg->scale);
        }
        embi_dl_free(&fresh);
        embi_vec_free(&fprec);
        embi_hashmap_free(&fun);
    }
}
