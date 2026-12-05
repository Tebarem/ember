#pragma once
/*
 * Internal declarations of the paint module (W4c). paint.c walks the fragment tree and calls the painters
 * of background.c, border.c and text_paint.c through the state below. Nothing here is used outside the
 * module: the public surface is paint.h.
 */
#include "paint/paint.h"

#include "css/props.h"
#include "layout/box.h"
#include "layout/fragment.h"
#include "layout/layout.h"
#include "layout/text_shim.h"
#include "layout/xform.h"
#include "style/style.h"

#include <stdbool.h>
#include <stdint.h>

/* An entry of a stacking context's pending list: a child stacking context with its parent state. */
typedef struct embi_pent {
    const embi_frag *f;
    float ox, oy;      /* the origin of its border box (sticky offset included) */
    uint32_t xform;    /* the transform of the parent state */
    uint32_t clip;     /* the clip of the parent state */
    int32_t z;
    uint32_t seq;      /* its position in the pending list when it was added (the order of equal z) */
    const uint64_t *kp; /* its document-order key (see paint.c), valid only while the entries are sorted; nullptr when
                         * the entries cannot be compared by key */
    uint32_t klen;     /* the key length in words */
    uint32_t koff;     /* its offset in the key stack while the keys are built */
} embi_pent;

/* A child of a flex or grid container with its order key, for the order-modified paint order (sorted by order, then
 * tree order). */
typedef struct embi_ordk {
    int64_t order;
    uint32_t seq;
    const embi_frag *f;
} embi_ordk;
typedef EMBI_VEC(embi_pent) embi_pent_vec;
typedef EMBI_VEC(embi_ordk) embi_ordk_vec;
typedef EMBI_VEC(const struct embi_frag *) embi_fragp_vec;
typedef EMBI_VEC(uint64_t) embi_u64_vec;

/* W6b (paint/incr.c): what paint_ctx was called with for a stacking context, to build that context again on its own. The
 * records are parallel to the context table of the list; sub_end is the index after the context's last nested context. */
typedef struct embi_pctx_rec {
    const embi_frag *f;
    float kx, ky;
    uint32_t xf_parent, clip_parent, parent_ctx, sub_end;
    /* What the context made in the tables of the list, so that an animation of its transform or opacity can move it in place:
     * the transform entries [xf_lo, xf_hi) and clip entries [clip_lo, clip_hi) made while it was painted (its own and those of
     * what it nests), its own transform entry (0: it has none), and EMBI_PCF_* flags. */
    uint32_t xf_lo, xf_hi, clip_lo, clip_hi, xf_own;
    /* the stop, run, shadow and scroll container entries it made, in the same way: a context built again in the same size writes over them */
    uint32_t st_lo, st_hi, rn_lo, rn_hi, sh_lo, sh_hi, sc_lo, sc_hi;
    uint8_t flags;
    /* paint/incr.c: the bounds of what the context paints (its items and those of what it nests, page px) when bbv is 1, none
     * painted when it is 2, not known when it is 0 (a build makes it 0; the cache forgets it when the items or the entries they
     * name change) */
    uint8_t bbv;
    float bb[4];
} embi_pctx_rec;
enum {
    EMBI_PCF_PLAIN = 1u, /* painted by paint_ctx as a plain 2D context (no 3D plane, no foreignObject, not the root's) */
    EMBI_PCF_LAYER = 2u, /* the context's first item is its own LAYER_BEGIN (an opacity below 1 that was not folded) */
    EMBI_PCF_GRPIN = 4u, /* painted inside a plain opacity group of an enclosing context: its records are EMBI_PRF_GROUPED */
    EMBI_PCF_UNSNAPIN = 8u,  /* painted inside a context whose transform is animating (embi_pst.unsnap) */
    EMBI_PCF_UNSNAPPED = 16u, /* what the context paints snaps to the grid of its own space, not to the device grid: it or a
                               * context around it animates its transform */
};
typedef EMBI_VEC(embi_pctx_rec) embi_pctx_vec;

/* what one element emitted as itself, to repaint it alone. A record is one call of the painter of a box (self_paint:
 * shadows, background, border, replaced content, control, outline) or of a text fragment, with the state the call was made
 * with, so that it can be made again into a scratch list and the items it gave replaced. The records are kept in paint
 * order, parallel to the items they name. */
enum { EMBI_PR_SELF = 1, EMBI_PR_TEXT = 2, EMBI_PR_CTX = 3 /* the start of a stacking context: no items of its own */ };
enum {
    EMBI_PRF_UNSAFE = 1u,  /* the call cannot be repeated alone: a stacking context root, a clip container, decorations, nested contexts */
    EMBI_PRF_CTL = 2u,     /* the box is a form control */
    EMBI_PRF_FOCUSED = 4u, /* ... and it was focused (it shows a caret or a selection) */
    EMBI_PRF_GROUPED = 8u, /* the call is inside an opacity group: it may change its items, not their number or kinds */
    EMBI_PRF_OWN = 16u,    /* a stacking context root, a transform or a clip container: repeated alone only for a change of what it
                            * paints itself (a color, a matrix that moved), never for a change of its style in general */
    EMBI_PRF_UNSNAPPED = 32u, /* made inside a context whose transform is animating: its rects snap in their own space (embi_pst.unsnap) */
};
typedef struct embi_prec {
    const embi_frag *f;
    const embi_element *el;  /* the element the fragment paints for */
    uint32_t first, count;   /* the items the call emitted */
    uint32_t ctx;            /* the stacking context being painted */
    uint32_t xf, clip;
    float bb[4];             /* SELF: the border box as given to the painter (before pixel snapping) */
    float lx, ly, baseline;  /* TEXT: the line origin and the baseline */
    uint8_t kind;            /* EMBI_PR_* */
    uint8_t flags;           /* EMBI_PRF_* */
    uint8_t ibv;             /* paint/incr.c: the bounds of the call's items (ib, page px) are known (1), it has none (2), or
                              * they are not known (0, as a build makes them) */
    uint32_t next;           /* the next record of the same element + 1 (the element index of the cache), 0 ends the chain */
    float ib[4];
} embi_prec;
typedef EMBI_VEC(embi_prec) embi_prec_vec;

/* Control text kept across lists (control.c): the shaped lines of a text field, textarea or select row, by element. */
typedef struct embi_ctlc embi_ctlc;
embi_ctlc *embi_ctlc_create(void);
void embi_ctlc_free(embi_ctlc *c);
/* Starts a build: the cache is emptied when the text system's run epoch moved (what it shaped may name freed fonts). With full
 * set, the entries the build does not use are dropped at embi_ctlc_end, but those whose runs the list kept names (a build that
 * copied items of the list before: incr.c, keep_build; nullptr for none). */
void embi_ctlc_begin(embi_ctlc *c, uint64_t epoch, bool full);
void embi_ctlc_end(embi_ctlc *c, const embi_dl *kept);
/* The build (or patch) in progress succeeded: the entries it retired are freed at the next build. A failed attempt does not
 * call this, so the lists it did not replace keep the runs they name. */
void embi_ctlc_commit(embi_ctlc *c);
uint32_t embi_ctlc_count(const embi_ctlc *c);

/* A box that has a perspective, while its content is painted: the matrix it gives its children (R3c). */
typedef struct embi_pers {
    const embi_element *el;   /* the element of the box with the perspective */
    embi_m4 m;
} embi_pers;

/* The scratch the walk keeps across builds (the vectors and maps embi_paint_end used to free). */
typedef EMBI_VEC(embi_pers) embi_pers_vec;
/* The stops a gradient expanded to (background.c grad_stops), kept for the rest of the build: n stops from at in the pool. */
typedef struct embi_gcache {
    const void *g, *s;
    float ref, wmax, opa;
    uint32_t at, n;
} embi_gcache;
typedef struct embi_pscratch {
    embi_pent_vec pend;
    embi_pers_vec pers;
    embi_fragp_vec ord;
    embi_ordk_vec oks;
    embi_pent_vec units;
    embi_u64_vec keys;
    embi_hashmap sibs, sibs_done, scr;
    EMBI_VEC(embi_gcache) grads; /* the gradients expanded by the build under way (emptied when a build begins) */
    EMBI_VEC(embi_dstop) gstops;
} embi_pscratch;
void embi_pscratch_free(embi_pscratch *s);

/* The content hashes of text items (embi_tshim_content_hash of a run's bytes [lo, hi)), kept by the incremental cache across
 * the builds of one layout: the hash walks every glyph of the bytes, and the same text is painted again and again. The
 * entries are good while the runs are those of the layout they were taken from: the owner empties the table when the document,
 * the layout's serial or its run epoch changes (embi_thash_sync). */
typedef struct embi_thash_ent {
    const void *run;
    uint32_t lo, hi;
    uint64_t h;
} embi_thash_ent;
typedef struct embi_thash {
    embi_thash_ent *ents; /* direct-mapped, EMBI_THASH_SIZE entries (run nullptr: empty) */
    const void *doc;
    uint64_t serial, epoch;
    uint64_t hits, misses;
} embi_thash;
enum { EMBI_THASH_SIZE = 4096 };
/* Empties the table unless it is for doc at this layout serial and run epoch. */
void embi_thash_sync(embi_thash *t, const void *doc, uint64_t serial, uint64_t epoch);
void embi_thash_free(embi_thash *t);
/* The content hash of the bytes [lo, hi) of run, from the table when it has it. t may be nullptr. */
uint64_t embi_thash_get(embi_thash *t, const void *run, uint32_t lo, uint32_t hi);

struct embi_p3ctx;

/* A part of the list that one call of the walk made (incr.c keeps them across layouts): one phase of a box that is not a
 * stacking context nor positioned (walk_child), or a positioned box that is not a stacking context as a step 6 unit
 * (paint_unit, ph EMBI_SEG_UNIT). Its items, records and the entries it made in the clip, transform and scroll tables are
 * contiguous; it was called at kx, ky under the transform xf and the clip clip, with the scroll container cur_scroll, for its
 * root fragment as sh was. The parts it nests follow it, up to end. ok: it can be copied into another list (a plain state, no
 * stacking context, group, effect or 3D plane made inside it, nothing that follows the scroll offsets other than by a
 * transform, no focused control). */
enum { EMBI_SEG_UNIT = 7 };
/* What the walk of a part reads of its root fragment besides its place: the fragment's record without its position and its
 * links to its parent and siblings, with the metrics and the side data (but the scroll offset) by value. The layout of a
 * parent sets some of it again on a fragment that the layout cache gave back, without laying that box out (a flex or grid
 * item stretched in place, the height an absolutely positioned box fills, the margins and flags a parent gives its children:
 * layout.h, embi_layout_changes), so a part is copied only while its root is the same (incr.c, embi_pkeep_copy). */
typedef struct embi_pshape {
    float w, h, bl[2], ov[4];
    embi_fmet met;
    float scr[2];
    const embi_frag *first, *last;
    const void *mc;
    int32_t z;
    uint8_t kind, flags, inl, cut;
} embi_pshape;
void embi_pshape_of(const embi_frag *f, embi_pshape *out);
/* A child of the root fragment of a step 6 unit's part, as the part was made: the fragment (an address: it may be gone), its
 * place in the root and its shape. A unit whose box was only laid out again, with the same children where they were, is the
 * same part but for its own painting (incr.c, embi_pkeep_copy). */
typedef struct embi_pkid {
    const embi_frag *f;
    const struct embi_box *box;
    float x, y;
    embi_pshape sh;
} embi_pkid;
typedef EMBI_VEC(embi_pkid) embi_pkid_vec;
enum { EMBI_PKID_MAX = 16 };
typedef struct embi_pseg {
    const embi_frag *f;
    const struct embi_box *box;
    embi_pshape sh; /* its root fragment as the part was made from it */
    float kx, ky;
    uint32_t xf, clip, cur_scroll, scroll_out;
    uint32_t i0, i1, r0, r1;
    uint32_t c0, c1, x0, x1, s0, s1;
    uint32_t u0, u1; /* its writes to the set of unrecorded elements (embi_punrec) */
    uint32_t end;    /* the index after the last part nested in it */
    uint32_t k0, k1; /* a step 6 unit: the children of its root (embi_pkid), k0 == k1 for none; UINT32_MAX when not noted */
    uint32_t from;   /* a part copied whole from the list before (part_copy): 1 + the index of its first item there; else 0 */
    /* the box as the part was made (its address may be another box's now: a box the layouts built again is laid out), and
     * for a unit with its children noted whether it painted nothing itself whatever its size (embi_pb_size_free) */
    uint16_t bflags;
    uint8_t bkind, bpe, bfree;
    uint8_t ph, ok;
} embi_pseg;
typedef EMBI_VEC(embi_pseg) embi_pseg_vec;
/* A write to the set of unrecorded elements: the bits clr are cleared and set are set (an entry is made with 1). f is the
 * fragment el was found from (embi_pb_frag_element): a part copied into another list takes the element from it again. */
typedef struct embi_punrec {
    const embi_element *el;
    const embi_frag *f;
    uint8_t clr, set;
} embi_punrec;
typedef EMBI_VEC(embi_punrec) embi_punrec_vec;
struct embi_pkeep;

/* The slots of the cache of needs_order's answers in a build (paint.c). */
enum { EMBI_PST_ORD_BITS = 8, EMBI_PST_ORD = 1 << EMBI_PST_ORD_BITS };

/* The state of one build. */
typedef struct embi_pst {
    embi_dl *d;
    const embi_paint_cfg *cfg;
    float vw, vh;                 /* the viewport (the root fragment's size) */
    float rem;                    /* the root element's font size (rem units in transforms) */
    float lh;                     /* the line-height in px of the box whose image layers are being painted (the lh unit) */
    bool canvas_bg;               /* painting the root's background onto the canvas: the clip area is the viewport */
    const embi_element *bg_skip;  /* the element whose background moved to the canvas (it paints none), or nullptr */
    const embi_frag *bg_f;        /* the box whose background (or border image) is being painted: its relative units resolve here */
    const embi_style *bg_s;
    const float *bg_raw;          /* the border box of bg_f before pixel snapping (self_paint), or nullptr: background
                                   * positions are computed from it and then snapped, as Blink does */
    uint32_t cur_ctx;             /* the stacking context being painted (its index in the context table) */
    embi_pent_vec pend;           /* pending stacking children; each context owns a segment */
    uint32_t clamp_clip;          /* the clip of the floats of the line-clamp container being walked (paint.c), 0 when none */
    embi_fragp_vec ord;            /* scratch: the children of flex and grid containers in paint order (a stack) */
    embi_ordk_vec oks;            /* scratch: their order keys while they are sorted (a stack) */
    embi_pent_vec units;          /* scratch: the step 6 units of the open scopes (a stack) */
    embi_u64_vec keys;            /* scratch: the document-order keys of the entries being sorted (a stack) */
    embi_hashmap sibs;            /* sibling indices of nodes in wide parents (node -> index) */
    embi_hashmap sibs_done;       /* the wide parents whose children are all in sibs */
    embi_hashmap scr;             /* scroll60: scroll container fragment -> (outer transform << 32 | content transform) made for it */
    embi_style_engine *se;        /* the style engine: the ::first-line styles of blocks */
    const embi_frag *root;        /* the root fragment (the initial containing block) */
    embi_text *text;              /* W5e: the text system of the layout (control text is shaped at paint time) */
    embi_layout_control_fn ctl_fn; /* W5e: the form control state hook of the engine */
    void *ctl_user;
    bool popup;                   /* W5e: an open select's popup list is drawn last (control.c) */
    embi_paint_ctl popup_ctl;
    float popup_bb[4];
    const embi_style *popup_s;
    const embi_element *popup_el;
    const embi_frag *html;        /* the document element's fragment when it is a child of root, else nullptr: root and
                                   * html form one stacking context (CSS 2.1 9.9.1: the root element's context) */
    embi_pctx_vec *rec;           /* W6b: records the stacking contexts (nullptr: not recorded) */
    uint32_t rec_xf_parent, rec_clip_parent; /* W6b: the parent state paint_ctx gave the context being recorded */
    uint32_t rec_xf_lo, rec_xf_own;          /* the transform table length before paint_ctx made the context's transform, and that entry */
    bool rec_plain;                          /* the context being recorded was painted by paint_ctx's plain path */
    /* The root context's box origin and transform before its scroll offset (set when its body is painted): a fixed box of
     * the viewport is placed with them, so the viewport's scroll does not move it (embi_lay_frag_vp_fixed). */
    float vp_x, vp_y;
    uint32_t vp_xf;
    embi_pers_vec pers;           /* the boxes with a perspective whose content is being painted (a stack) */
    struct embi_p3ctx *c3;        /* the 3D rendering context being painted (plane3d.c), or nullptr */
    const embi_frag *bg_src;      /* R3b: the canvas background (root or body) is painted inside the root context's group when it has one */
    const embi_style *bg_style;
    float bg_rbb[4];
    uint32_t bg_vclip;
    bool bg_pending;              /* the background is still to be painted by the root context */
    bool bg_deferred;             /* it was deferred: an incremental build cannot rebuild the root context in place */
    uint32_t nblend;              /* R3b: the blend groups finished so far that no isolated group has absorbed yet */
    uint32_t nbackdrop;           /* R3b: the backdrop-filter items emitted so far that no backdrop root has absorbed yet */
    bool mask_svg;                /* R4e: the mask layer just painted is an SVG mask (url(#id)): its items hold the mask value as alpha */
    /* the records of the painter calls */
    embi_prec_vec *prec;          /* records the painter calls of the elements (nullptr: not recorded) */
    uint32_t grp;                 /* inside a plain opacity group whose items are recorded (EMBI_PRF_GROUPED) */
    /* inside a context whose transform is animating: rects snap to the grid of their own space, not to the device grid
     * (snap_rect), so that what the context paints does not change while its matrix moves and the compositor path can move it
     * without painting it again */
    uint32_t unsnap;
    uint32_t no_rec;              /* inside an opacity or effect group: its items move when the group closes, so nothing is recorded */
    bool in_rec;                  /* inside a recorded call (what it paints nested is part of it) */
    bool rec_unsafe;              /* the recorded call painted something that cannot be repeated alone (a nested context) */
    bool rec_ctxroot;             /* the call being made is the one of a stacking context's own box */
    uint8_t ctl_flags;            /* EMBI_PRF_* the form control painter saw in the call being recorded */
    embi_hashmap *unrec;          /* elements with a part that is not recorded (a group, a table part, hidden): they are repainted by context */
    embi_ctlc *ctlc;              /* shaped control text kept across lists, or nullptr (the list then owns the runs) */
    uint64_t run_epoch;           /* the layout's run epoch the build is for */
    embi_pscratch *sc;            /* the scratch of the walk kept by the caller across builds, or nullptr */
    embi_thash *thash;            /* the content hashes of text kept by the caller, or nullptr */
    struct embi_svg_icache *svgc; /* the items of inline svg subtrees kept by the caller (svg.h), or nullptr */
    /* EMBER_VERIFY_INCREMENTAL: the caret blink phase each control was painted with, by element (nullptr: not kept). A build
     * that compares with the list writes it; the fresh build of the check (ctl_phase_replay) paints each control in the
     * phase the list shows it in, since the phase follows the clock and two builds may fall on both sides of a blink. */
    embi_hashmap *ctl_phase;
    bool ctl_phase_replay;
    embi_pseg_vec *segs;          /* records the parts of the walk (nullptr: not recorded); needs prec and unrec */
    embi_punrec_vec *ulog;        /* ... and the writes to unrec, in order */
    embi_pkid_vec *kids;          /* ... and the children of the roots of the step 6 units among them */
    uint32_t nrigid;              /* the calls of embi_pb_scroll_rigid so far */
    struct embi_pkeep *keep;      /* incr.c: the parts of the last list that this build may copy instead of walking them */
    /* The box fragments below which collect or gather found nothing (paint.c, bare_note): fragment -> its box | BARE_* bits.
     * bare is filled by a build that records its parts (nullptr: none); obare is the one the list before filled, read by a
     * build that keeps parts (nullptr: none). */
    embi_hashmap *bare;
    const embi_hashmap *obare;
    uint32_t bare_side;           /* the scroll containers and sticky boxes collect and gather met so far */
    uint32_t bare_visit;          /* the children collect and gather visited so far */
    uint32_t bare_skips;          /* the walks below a fragment left out (obare) */
    /* paint.c, needs_order: the flex and grid containers asked last (each is asked in several phases of its walk), by
     * fragment address, with the answer + 1 (0: none) */
    const embi_frag *ord_f[EMBI_PST_ORD];
    uint8_t ord_v[EMBI_PST_ORD];
} embi_pst;

/* W6b: the setup of embi_paint_document, split so that paint/incr.c can build one stacking context again. begin fills p
 * (zeroed by the caller) for the document in d; false when there is no root fragment. With emit_bg the canvas background
 * is painted and *vclip is the viewport clip; without it nothing is added to d and *vclip is 0. end frees the scratch
 * state. reenter paints the context f exactly as the full build did. */
bool embi_paint_begin(embi_pst *p, embi_dl *d, const embi_layout_engine *e, const embi_document *doc,
                      const embi_paint_cfg *cfg, bool emit_bg, uint32_t *vclip);
void embi_paint_end(embi_pst *p);
void embi_paint_reenter(embi_pst *p, const embi_frag *f, float kx, float ky, uint32_t xf_parent, uint32_t clip_parent,
                        uint32_t parent_ctx);
/* Paints the box f, which is not a stacking context, as the step 6 unit of its context (its own painting, its flow and its
 * positioned descendants), its border box at kx, ky under the transform xf and the clip clip of that context. The records
 * name p->cur_ctx, and so do the contexts it nests as their parent. */
void embi_paint_reenter_unit(embi_pst *p, const embi_frag *f, float kx, float ky, uint32_t xf, uint32_t clip);
/* Whether f paints at the same place among the items of its context whether it is a stacking context or not: a box positioned
 * relative with z-index auto (or 0), one fragment, whose subtree (down to the stacking contexts it holds) has no stacking
 * context with a z-index other than 0, which would paint from the lists of the nearest context, and no fixed box. Then only
 * the grouping of its run changes when it starts or stops being one. */
bool embi_paint_restack_flat(const embi_frag *f);
/* Whether the stacking context f paints its content in a group (an opacity, a filter, a blend, a mask, a backdrop root): such a
 * group folds or not with the contexts it nests. */
bool embi_paint_ctx_grouped(const embi_pst *p, const embi_frag *f);
/* The transform that paint_ctx gives the stacking context f (its border box at kx, ky) under the transform entry xf_parent: the
 * 2D matrix of the entry it would make, with live (nullptr: none) in place of the style's transform. Returns 0 when the context
 * has no transform of its own (its content is under xf_parent), 1 with m set, and -1 when it cannot be moved by editing a
 * table entry (a 3D plane, a perspective, a singular matrix): the caller builds it again. */
int embi_paint_ctx_matrix(embi_pst *p, const embi_frag *f, float kx, float ky, uint32_t xf_parent, const embi_value *live,
                          float m[6]);
/* incr.c: copies the part of the last list that the walk is about to make for box k in phase ph (EMBI_SEG_UNIT: as a unit) at
 * kx, ky under xf and clip, when the layout kept k's subtree and the part is the same; false when it must be walked. */
bool embi_pkeep_copy(embi_pst *p, const embi_frag *k, int ph, float kx, float ky, uint32_t xf, uint32_t clip);
/* incr.c: the walk entered the scroll container k (a scroll entry is made for it): the list before's entry of the same box, if
 * that box was laid out again since (another fragment), is taken for k's, so that the parts below it can be copied. */
void embi_pkeep_scroll(embi_pst *p, const embi_frag *k);
/* incr.c: whether box b is not in the layout's record (it and the boxes below it were not laid out, changed or restyled) in a
 * build that keeps parts; false in any other build. */
bool embi_pkeep_kept(embi_pst *p, const struct embi_box *b);

/* Whether the walk's state lets a part be recorded or copied (paint.c). */
bool embi_pseg_plain(const embi_pst *p);
/* Whether a step 6 unit's box fragment k paints nothing itself and makes no clip, whatever its size: then what its part holds
 * does not depend on its size, but for the border box of its own record (paint.c). */
bool embi_pb_size_free(const embi_pst *p, const embi_frag *k);
/* Whether self_paint makes a record (EMBI_PR_SELF) for box fragment k painted as a unit in a plain state, and its flags then
 * (*flags), for a box that paints nothing itself (paint.c). */
bool embi_pb_self_rec(const embi_pst *p, const embi_frag *k, uint8_t *flags);
/* makes the call of record r again (into p's list, which must share the tables of the list r was made in). */
void embi_paint_replay(embi_pst *p, const embi_prec *r);
/* The element a fragment paints for: the nearest element of its box and the boxes above it (nullptr for none). */
const embi_element *embi_pb_frag_element(const embi_frag *f);
/* Whether the style sets text decorations (text-decoration-line other than none): its descendants' text draws them too. */
bool embi_pb_has_deco(const embi_style *s);
/* Whether the replay of a record of fragment f may be wrong because of what f's style gives other boxes: it sets text
 * decorations (which its descendants' text draws), it makes a stacking context or sets contain: paint, it has a transform or is
 * hidden, or it is a positioned box with a clip or the block of a ::first-line. The record of a call is marked with it when the
 * call is made (EMBI_PRF_UNSAFE), so that a call that was risky stays so for the repaint after the style stopped saying it.
 * own_only: the repaint is for a change of what the box paints itself (a color, a matrix that moved), which cannot change the
 * stacking context, the containment, the transform or the clip: only hidden, spreading decorations and ::first-line count. */
bool embi_paint_frag_risky(const embi_pst *p, const embi_frag *f, bool own_only);

/* The painting of a stacking context f (its border box at kx, ky) from its own items down, under the transform xf and the
 * clip clip_parent. alpha below 1 puts it in an opacity layer. paint_ctx and plane3d.c share it. */
void embi_pb_paint_body(embi_pst *p, const embi_frag *f, float kx, float ky, const float bb[4], uint32_t xf,
                        uint32_t clip_parent, uint32_t parent_ctx, float alpha);

/* A value read from a computed style, in px where a length is relative. ref is the 100% base, fs the font
 * size for em. ok is false for keywords and values of another type. */
float embi_pb_len(const embi_pst *p, const embi_value *v, float ref, float fs, bool *ok);
/* The color of a computed value (COLOR, or LIGHT_DARK as its light member), as RGBA8. currentcolor
 * resolves to the element's color property. False for other kinds. */
bool embi_pb_color(const embi_style *s, const embi_value *v, uint32_t *rgba);
/* The same color before it is rounded to 8 bits: currentcolor, light-dark() and a deferred color resolved. */
bool embi_pb_color_full(const embi_style *s, const embi_value *v, embi_color *out);
/* The keyword of a computed value, or 0. */
uint16_t embi_pb_kw(const embi_style *s, embi_prop_id prop);
/* The font size of a style in px (16 when it is not a px length). */
float embi_pb_fontsize(const embi_style *s);
/* The computed line-height of s in px (normal is 1.2 times the font size). */
float embi_pb_lineheight(const embi_style *s);
/* The border radii of a box of size w x h (border box) as circular px, scaled as CSS Backgrounds 3 section
 * 5.5 when two adjacent radii overflow a side. Order: top-left, top-right, bottom-right, bottom-left. */
void embi_pb_radii(const embi_pst *p, const embi_style *s, float w, float h, float fs, float r[4]);
/* As embi_pb_radii, with the corners of the bits of zero (1 << corner) square before the radii are scaled. */
void embi_pb_radii_mask(const embi_pst *p, const embi_style *s, float w, float h, float fs, unsigned zero, float r[4]);
/* The radii of fragment f: as embi_pb_radii, with the corners at the broken ends of an inline box piece square (a piece
 * that does not start or end its box: box-decoration-break: slice rounds only the box's own ends). */
void embi_pb_frag_radii(const embi_pst *p, const embi_frag *f, const embi_style *s, float w, float h, float fs,
                        float r[4]);
/* The radii of the inner edge of a border (the padding edge), from the outer radii and the widths
 * (left, top, right, bottom). */
void embi_pb_inner_radii(const float outer[4], const float bdr[4], float out[4]);
/* The paint rects of a box: the border box bb (x, y, w, h), the padding box and the content box. */
void embi_pb_boxes(const embi_frag *f, const float bb[4], float pb[4], float cb[4]);

/* Clip and transform entries. The clip's parent is the one given. Return the index. */
uint32_t embi_pb_clip(embi_pst *p, const float rect[4], const float radii[4], uint32_t xform, uint32_t parent);
uint32_t embi_pb_xform(embi_pst *p, const float m[6]);
/* scroll60: the scroll offset of the container k as a translation. Returns the transform k's content is in: xf moved by minus
 * the offset (rounded to device px), recorded in the list's scroll table so that a scroll can move it; xf itself when k has no
 * offset to apply (nothing scrolls). The transforms made while the content is painted carry the container (dl->cur_scroll). */
uint32_t embi_pb_scroll_enter(embi_pst *p, const embi_frag *k, float kx, float ky, uint32_t xf);
/* The scroll container tag (index + 1) of transform xf, 0 when it is in none. */
uint32_t embi_pb_xform_scroll(const embi_dl *d, uint32_t xf);
/* The offsets of the list's containers are not the only thing that places the content: the list must be built again to scroll. */
void embi_pb_scroll_rigid(embi_pst *p);
/* The translation that the scroll containers around transform xf add to it (what a viewport-fixed rect must be moved back by). */
void embi_pb_unscroll_delta(embi_pst *p, uint32_t xf, float *dx, float *dy);
/* Item builders. Each returns false when the item is not emitted (the empty rect, a transparent color). */
embi_ditem *embi_pb_item(embi_pst *p, uint8_t kind, uint32_t xform, uint32_t clip);
bool embi_pb_fill(embi_pst *p, const float rect[4], const float radii[4], uint32_t rgba, uint32_t xform,
                  uint32_t clip);
void embi_pb_gradient(embi_pst *p, uint8_t kind, const float rect[4], const float radii[4], const float geo[6],
                      const embi_dstop *stops, uint32_t n, bool repeat, uint32_t xform, uint32_t clip);
/* A gradient item whose stops are already in dl->stops at [first, first + n): several items may share one stop range. */
void embi_pb_gradient_at(embi_pst *p, uint8_t kind, const float rect[4], const float geo[6], uint32_t first,
                         uint32_t n, bool repeat, uint32_t xform, uint32_t clip);
void embi_pb_image(embi_pst *p, embi_str url, const float rect[4], const float uv[4], uint32_t tint,
                   bool nearest, uint32_t xform, uint32_t clip);
uint32_t embi_pb_url(embi_pst *p, embi_str url);
/* A tiled image (EMBI_DF_TILE, see EMBI_DI_IMAGE): the area span, the first tile origin, the tile size and the step; sub (or
 * nullptr for the whole image) is the uv rect (x0, y0, x1, y1) of the part of the image a tile shows. */
void embi_pb_image_tile(embi_pst *p, embi_str url, const float span[4], const float first[2], const float size[2],
                        const float step[2], const float sub[4], uint32_t tint, bool nearest, uint32_t xform, uint32_t clip);
/* A triangle (a disclosure marker) in its box, pointing dir (EMBI_TRI_*). */
void embi_pb_triangle(embi_pst *p, const float rect[4], uint8_t dir, uint32_t rgba, uint32_t xform, uint32_t clip);

/* Painters. The box's own boxes (bb: border box, in page px) with the transform and clip of its paint. */
void embi_pb_background(embi_pst *p, const embi_frag *f, const embi_style *s, const float bb[4], uint32_t xform,
                        uint32_t clip);
void embi_pb_border(embi_pst *p, const embi_frag *f, const embi_style *s, const float bb[4], uint32_t xform,
                    uint32_t clip);
/* The rules between the columns of a multi-column container (column-rule-*), over its border. */
void embi_pb_colrules(embi_pst *p, const embi_frag *f, const embi_style *s, const float bb[4], uint32_t xform,
                      uint32_t clip);
void embi_pb_outline(embi_pst *p, const embi_frag *f, const embi_style *s, const float bb[4], uint32_t xform,
                     uint32_t clip);
/* A replaced element (img) with its content box. */
void embi_pb_replaced(embi_pst *p, const embi_frag *f, const embi_box *b, const embi_style *s, const float bb[4],
                      uint32_t xform, uint32_t clip);
/* Form controls (W5e, control.c). _pre paints the face under the background and border, embi_pb_control the content and chrome
 * over the border, and embi_pb_control_popup the open select's list on top of the page at the end of the build. */
void embi_pb_control_pre(embi_pst *p, const embi_frag *f, const embi_box *b, const embi_style *s, const float bb[4], uint32_t xform,
                         uint32_t clip);
void embi_pb_control(embi_pst *p, const embi_frag *f, const embi_box *b, const embi_style *s, const float bb[4], uint32_t xform,
                     uint32_t clip);
void embi_pb_control_popup(embi_pst *p);
/* The used width of side i (left, top, right, bottom) of the border and the padding of a part that has no box (the style of a
 * pseudo-element such as ::-webkit-slider-thumb or ::-webkit-scrollbar-thumb): a side whose style is none has no border, a
 * width snaps to whole px as the layout's borders do. */
float embi_pb_part_border(const embi_style *s, int i);
float embi_pb_part_padding(const embi_style *s, int i);
/* The collapsed borders of a table fragment (border-collapse: collapse) from the W3 per-edge winners, drawn
 * at the table's border-box origin (ox, oy). Nothing for a table with separate borders. */
void embi_pb_collapsed(embi_pst *p, const embi_frag *t, float ox, float oy, uint32_t xf, uint32_t clip);
/* border-image (bimage.c): true when it painted the border of box bb (page px, snapped) instead of the border styles,
 * which it does not when the source is none, an image that has not loaded, or a table in the collapsing model. */
bool embi_pb_border_image(embi_pst *p, const embi_frag *f, const embi_style *s, const float bb[4], uint32_t xf,
                          uint32_t clip);
/* The url() or gradient an image() or image-set() paints, or nullptr (background.c). */
const embi_image *embi_pb_simple_image(const embi_pst *p, const embi_image *im);
/* A gradient prepared for border-image pieces: its kind and geometry over the box img (page px), and its stops at
 * [*first, *first + *n) (background.c). False when it has no color stop. */
bool embi_pb_grad_prepare(embi_pst *p, const embi_gradient *g, const embi_style *s, const float img[4], float fs,
                          uint8_t *kind, float geo[6], uint32_t *first, uint32_t *n);
/* A text fragment: its rect (page px) and the baseline origin. */
/* baseline is the run's own (vertical-align shifted) baseline, line_baseline the line's: a decoration that an ancestor
 * sets is drawn on the line's, one that the text's own element sets on the run's. */
void embi_pb_text(embi_pst *p, const embi_frag *f, const embi_box *b, const float rect[4], float baseline, float line_baseline,
                  uint32_t xform, uint32_t clip);
/* A list marker drawn as a shape (list-style-type disc, circle, square, disclosure-open, disclosure-closed) instead
 * of its text. True when the marker is a shape: the caller then paints nothing of its text fragment. The shape is
 * emitted by the first fragment of the marker only. */
bool embi_pb_marker_shape(embi_pst *p, const embi_frag *f, const embi_box *b, const float rect[4], float baseline,
                          uint32_t xform, uint32_t clip);
/* The transform of a box (its own transforms only): returns the composed transform, or the parent one when
 * the box has none. A 3D transform is composed as 4x4 and projected to 2D (see paint.c). */
uint32_t embi_pb_box_xform(embi_pst *p, const embi_style *s, const float bb[4], uint32_t parent_xform);
/* True when the value of visibility on s hides the box's own painting. */
bool embi_pb_hidden(const embi_style *s);
/* True when the element is a HTML element with the given (lowercase ASCII) name. */
bool embi_pb_named(const embi_element *el, const char *name);
/* Whether what the box of f paints itself (shadows, background, border, outline, column rules; not its text) is the same for
 * any value of its color property: no currentcolor, no gradient, no control. A change of that property alone leaves the
 * items of such a call as they are. */
bool embi_pb_self_color_free(const embi_frag *f);
/* R4c: the environment of the SVG painter for this build. */
void embi_pb_svg_env(embi_pst *p, embi_svg_env *env);
const embi_svg_image *embi_pb_svg_lookup(void *user, embi_str url);
/* R4c: paints the stacking context of a foreignObject's box (its content) with its border box at the origin of the transform
 * xf, under clip (the SVG walk gives its user space, viewport clip and group effects). Nothing when it has no box. */
void embi_pb_paint_foreign(embi_pst *p, const embi_element *fo, uint32_t xf, uint32_t clip);
/* The alpha of opacity on s, clamped to 0..1 (1 when none). */
float embi_pb_opacity(const embi_style *s);

/* ---- R3a effects (effects.c) ---- */
/* The radius of a corner of a shadow shape after a spread (CSS Backgrounds 3 section 7.1.1). */
float embi_pb_spread_radius(float r, float spread);
/* The outer (inset == false) or inset box shadows of a box with border box bb, as SHADOW items. */
void embi_pb_shadows(embi_pst *p, const embi_frag *f, const embi_style *s, const float bb[4], bool inset, uint32_t xform,
                     uint32_t clip);
/* Appends the steps of the filter list `prop` (filter or backdrop-filter) of s to dl->fx. Returns the number of steps
 * and sets *first to the index of the first. */
uint32_t embi_pb_filter_ops(embi_pst *p, const embi_style *s, embi_prop_id prop, uint32_t *first);
/* Opens a group (LAYER_BEGIN) with opacity and the fx steps [first, first + n) (filtered when n > 0) and closes it
 * (LAYER_END). embi_pb_fx_end drops a group that holds no item. Returns the index of the begin item. */
uint32_t embi_pb_fx_begin(embi_pst *p, uint32_t first, uint32_t n, float opacity, uint32_t xform, uint32_t clip);
void embi_pb_fx_end(embi_pst *p, uint32_t begin);
/* The backdrop-filter item of a box with border box bb, when it has one. */
void embi_pb_backdrop(embi_pst *p, const embi_frag *f, const embi_style *s, const float bb[4], uint32_t xform,
                      uint32_t clip);

/* ---- R3b: blend modes, isolation, masks, clip-path (composite.c, background.c) ---- */
/* The EMBI_BM_* of a blend mode keyword (normal for any other). */
uint32_t embi_pb_blend_kw(uint16_t kw);
/* Opens a COMPOSITE group (dl.h) with the blend mode and, with isolate, the isolation flag; xform and clip are what the
 * composite applies. Returns the index of its LAYER_BEGIN. embi_pb_group_end closes it, drops it when it holds no item, and
 * counts a blend group in p->nblend. */
uint32_t embi_pb_group_begin(embi_pst *p, uint32_t blend, bool isolate, uint32_t xform, uint32_t clip);
void embi_pb_group_end(embi_pst *p, uint32_t begin);
/* A mask layer group (EMBI_LS_MASK) with its mode and composite operator; an empty one is kept. */
uint32_t embi_pb_mask_begin(embi_pst *p, uint32_t mode, uint32_t comp, uint32_t xform, uint32_t clip);
void embi_pb_mask_end(embi_pst *p, uint32_t begin);
/* The area of a background, mask or clip-path box keyword (EMBI_KW_border_box, padding_box, content_box, margin_box, fill_box,
 * stroke_box, view_box) of a box with border box bb, and its corner radii (background.c). */
void embi_pb_area(const embi_frag *f, const float bb[4], uint16_t kw, float out[4]);
void embi_pb_area_radii(const embi_pst *p, const embi_style *s, const embi_frag *f, const float bb[4], uint16_t kw,
                        float out[4]);
/* The mask layers of the box (mask-image, mask-mode, ...) as mask groups; returns their number (background.c). */
uint32_t embi_pb_mask_layers(embi_pst *p, const embi_frag *f, const embi_style *s, const float bb[4], uint32_t xform,
                             uint32_t clip);

/* What the effect properties of a style ask of its stacking context (R3b). */
typedef struct embi_pcomp {
    uint32_t blend;        /* mix-blend-mode, EMBI_BM_* */
    bool isolate;          /* isolation: isolate */
    bool clip_path;        /* a clip-path that is a shape or a box */
    bool clip_ref;         /* R4e: a clip-path url(#id) */
    bool mask;             /* a mask-image with an image layer */
    bool backdrop_root;    /* backdrop-filter or a will-change that names a property that makes a backdrop root */
} embi_pcomp;
void embi_pb_comp_scan(const embi_style *s, embi_pcomp *c);
/* Whether the context needs a COMPOSITE group of its own (blend, clip-path, mask). */
static inline bool embi_pb_comp_group(const embi_pcomp *c)
{
    return c->blend != 0 || c->clip_path || c->clip_ref || c->mask;
}
/* Opens the COMPOSITE group of a stacking context with border box bb, whose style is s (effect properties), and emits its mask
 * layers. The filter steps [fx_first, fx_first + fx_n) and the opacity go in the same group. Returns the begin index. */
uint32_t embi_pb_comp_open(embi_pst *p, const embi_frag *f, const embi_style *s, const embi_pcomp *c, const float bb[4],
                           uint32_t fx_first, uint32_t fx_n, float opacity, uint32_t xform, uint32_t clip);
/* Wraps the items from `at` on (a stacking context's body, after its backdrop-filter items) in an isolated group, shifting the
 * indices the list holds (the markers' links and the contexts from ctx_index + 1 on). */
void embi_pb_isolate_from(embi_pst *p, uint32_t at, uint32_t ctx_index);
