#pragma once
/*
 * Damage between two display lists (W4d). The new list is compared with the previous
 * one per stacking context. The stacking contexts are aligned first (by the hash of their items, a longest common
 * subsequence), so inserting or removing a context does not shift the pairing of the rest; contexts that differ
 * between two identical ones are paired by position. The items of a context pair are aligned by their hash the same
 * way (layer.h embi_layer_item_hash: kind, rect, transform, clip chain, colors, references), so inserting or removing
 * one item damages only that item. An item's hash takes its clip chain only as far as a clip cuts the item (its bounds,
 * grown as below, are not inside the clip), so a clip that moves around content it does not cut changes nothing. Items
 * without a counterpart (changed, appeared, disappeared) contribute their bounds as device px damage rects; a border
 * whose sides and corners leave its middle undrawn contributes the four strips of its ring only; a layer marker among
 * them contributes the bounds of every drawable item between the marker and its partner, since an opacity group paints
 * its content as one. Two fills, one without a counterpart on each side between the same matched items, that differ in
 * where they are only (the same color and corners, axis-aligned with axis-aligned clips with the same corners) and keep
 * their order among the other such pairs contribute only strips along the edges that moved, of the fill or of one of its
 * clips, as deep as the corners' radius. Past a size limit (about
 * one million table cells) the unaligned middle of a very large group is damaged whole instead of aligned.
 *
 * Every item's bounds are grown by 1 device px (the antialiased fringe of a rounded or transformed item), and a text
 * item's by a quarter of its height as well (glyph overhang), before the clip chain is applied.
 *
 * The rects are merged: rects that touch are joined when the join adds no area, then the pairs whose join adds the
 * least area are joined until at most 16 are left (past 64, rects with close centres are joined first). When those
 * cover three quarters of their bounding box or more they are replaced by it; when the damage then exceeds 60% of the
 * view the frame is a full redraw. A frame with nothing changed has no rects and no full redraw, and records no GPU work.
 *
 * Nothing here touches the GPU. The renderer replays the list clipped to each rect (W4b's partial redraw).
 */
#include "paint/dl.h"

#include <stdbool.h>
#include <stdint.h>

/* A device px rectangle, half-open: [x0, x1) x [y0, y1). */
typedef struct embi_drect {
    int32_t x0, y0, x1, y1;
} embi_drect;
/* Whether the rectangle a lies inside the union of the n rects (exact: the rects may overlap). */
bool embi_drect_covered(const embi_drect *a, const embi_drect *rects, uint32_t n);

typedef EMBI_VEC(uint64_t) embi_hashvec;

typedef struct embi_damage {
    EMBI_VEC(embi_drect) rects; /* the damage, in device px, inside the view; empty for a full redraw */
    bool full;                  /* redraw the whole view */
    bool any;                   /* something changed on screen: full, or rects */
    uint64_t area;              /* the damage area in device px (the view's area for a full redraw) */
    uint32_t changed;           /* items that changed, appeared or disappeared (for the stats) */
    /* The item hashes of the list the last compare took as its new one, kept for the next compare, which takes that list as its
     * old one. Valid only until anything but a compare of lists sets the damage (a patch, a full redraw), which drops them. */
    embi_hashvec item_hash;
    bool hash_valid;
    uint32_t hinted; /* items of the last compare matched through its runs without a hash (embi_damage_compute_hinted) */
    struct embi_damage_scratch *scratch; /* the work arrays of a compute, kept for the next one (embi_damage_free frees them) */
} embi_damage;

void embi_damage_init(embi_damage *d);
void embi_damage_free(embi_damage *d);

/* Computes the damage from prev (the list of the previous frame, nullptr when there is none) to cur, for a view of
 * view_w x view_h device px at scale (device px per page px). force_full is set on a resize, a scale change or any
 * other reason to redraw everything. out is reset first. */
void embi_damage_compute(embi_damage *out, const embi_dl *prev, const embi_dl *cur, float scale, uint32_t view_w,
                         uint32_t view_h, bool force_full);

/* As embi_damage_compute, for a caller whose old list is always the new list of the call before on the same embi_damage: the item
 * hashes of that list kept from then are used, and the hashes of the new list are kept for the next call. Any other way to set
 * the damage in between drops them. A caller that cannot promise it uses embi_damage_compute. */
void embi_damage_compute_kept(embi_damage *out, const embi_dl *prev, const embi_dl *cur, float scale, uint32_t view_w,
                              uint32_t view_h, bool force_full);

/* A run of items the new list copied from the old one: cur's items [c0, c0 + n) were prev's [p0, p0 + n). */
typedef struct embi_damage_run {
    uint32_t c0, p0, n;
} embi_damage_run;

/* As embi_damage_compute_kept, with the runs of cur that a build copied from prev (in the order of both lists), as a hint. An
 * item of a run that is the same as the old item (the same record but for the table indices, the same matrix, clip chain and
 * table entries) takes the old item's hash and is matched with it, so it is neither hashed nor aligned; an item of a run that
 * is not the same is hashed and matched when its hash is the old one's. The other items, between two matched ones, are compared
 * as the items of a context are. The matches keep the order of both lists, so the damage covers every pixel that changed, as
 * the compare without runs does (it may pair a few items otherwise and so give other rects). A run that crosses another or
 * leaves the lists is not taken. Without the hashes of prev kept from the call before, it is embi_damage_compute_kept. */
void embi_damage_compute_hinted(embi_damage *out, const embi_dl *prev, const embi_dl *cur, float scale, uint32_t view_w,
                                uint32_t view_h, bool force_full, const embi_damage_run *runs, uint32_t nruns);

/* As embi_damage_compute, with the rects of the items that changed as they are: not merged, not joined into one bounding box
 * when there are many or they cover much of the view (full only for planes and filters), and a layer whose content grew or
 * shrank damages only what came or went in it, not all of it. A damage that covers each of them covers every pixel the lists
 * differ in; the rects of embi_damage_compute also hold pixels that did not change. */
void embi_damage_compute_exact(embi_damage *out, const embi_dl *prev, const embi_dl *cur, float scale, uint32_t view_w,
                               uint32_t view_h);

/* Adds to d the bounds of every image item of cur whose URL match accepts (an animated image that changed its frame:
 * the item hash is the same but the pixels are not). d is merged again like a compute's output. Does nothing for a full
 * redraw. */
void embi_damage_add_images(embi_damage *d, const embi_dl *cur, float scale, uint32_t view_w, uint32_t view_h,
                            bool (*match)(void *user, embi_str url), void *user);

/* The damage of a frame that redraws the whole view (a scroll moved all the content). out is reset first. */
void embi_damage_set_full(embi_damage *out, uint32_t view_w, uint32_t view_h, uint32_t changed);

/* The damage of a frame in which the boxes r (x0, y0, x1, y1 in page px) changed: device rects, merged like a compute's. */
void embi_damage_set_page_rects(embi_damage *out, const float (*r)[4], uint32_t n, float scale, uint32_t view_w,
                                uint32_t view_h);
