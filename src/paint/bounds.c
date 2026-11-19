/*
 * The bounds of display list items and the group mode of a group, as layer.c gives them (embi_layer_item_bounds_pad,
 * embi_layer_group_mode), for the callers that take them for every item or every group of a frame: the damage of a context
 * rebuilt in a batch and the opacity groups the renderer prepares each frame. The minimum and maximum here are inline (the math
 * library's fminf and fmaxf are calls, a dozen per item), and the overlap test of a group stops at the first overlap.
 */
#include "paint/paint.h"
#include "paint/layer.h"

#include <stdint.h>

/* fminf and fmaxf as the math library defines them: a NaN operand gives the other one. */
static inline float min_f(float a, float b)
{
    return a < b || b != b ? a : b;
}

static inline float max_f(float a, float b)
{
    return a > b || b != b ? a : b;
}

/* The axis-aligned box of the rect x0, y0, x1, y1 mapped by the transform m (CSS order a b c d e f). */
static void bbox_by(const float m[6], const float r[4], float out[4])
{
    const float xs[4] = {m[0] * r[0] + m[2] * r[1] + m[4], m[0] * r[2] + m[2] * r[1] + m[4], m[0] * r[0] + m[2] * r[3] + m[4],
                         m[0] * r[2] + m[2] * r[3] + m[4]};
    const float ys[4] = {m[1] * r[0] + m[3] * r[1] + m[5], m[1] * r[2] + m[3] * r[1] + m[5], m[1] * r[0] + m[3] * r[3] + m[5],
                         m[1] * r[2] + m[3] * r[3] + m[5]};
    out[0] = out[2] = xs[0];
    out[1] = out[3] = ys[0];
    for (int i = 1; i < 4; i++) {
        out[0] = min_f(out[0], xs[i]);
        out[1] = min_f(out[1], ys[i]);
        out[2] = max_f(out[2], xs[i]);
        out[3] = max_f(out[3], ys[i]);
    }
}

static const float k_ident[6] = {1, 0, 0, 1, 0, 0};

static const float *xform_of(const embi_dl *d, uint32_t xi)
{
    return xi < d->xforms.len ? d->xforms.data[xi].m : k_ident;
}

bool embi_paint_item_bounds(const embi_dl *d, const embi_ditem *it, float pad, float out[4])
{
    if (!embi_layer_drawable(it->kind)) {
        return false;
    }
    const float r[4] = {it->rect[0], it->rect[1], it->rect[0] + it->rect[2], it->rect[1] + it->rect[3]};
    if (!(r[2] > r[0]) || !(r[3] > r[1])) {
        return false;
    }
    bbox_by(xform_of(d, it->xform), r, out);
    if (pad > 0.0f) {
        out[0] -= pad;
        out[1] -= pad;
        out[2] += pad;
        out[3] += pad;
    }
    /* Intersect with every clip of the chain, each mapped by its own transform. Index 0 ends the chain. */
    for (uint32_t c = it->clip; c != 0 && c < d->clips.len; c = d->clips.data[c].parent) {
        const embi_dclip *k = &d->clips.data[c];
        const float cr[4] = {k->rect[0], k->rect[1], k->rect[0] + k->rect[2], k->rect[1] + k->rect[3]};
        float cb[4];
        bbox_by(xform_of(d, k->xform), cr, cb);
        out[0] = max_f(out[0], cb[0]);
        out[1] = max_f(out[1], cb[1]);
        out[2] = min_f(out[2], cb[2]);
        out[3] = min_f(out[3], cb[3]);
        if (!(out[2] > out[0]) || !(out[3] > out[1])) {
            return false;
        }
    }
    return out[2] > out[0] && out[3] > out[1];
}

/* The kinds whose alpha is a color (or stop color) alpha, so an opacity folds into them (layer.c). */
static bool foldable_kind(uint8_t kind)
{
    return embi_layer_drawable(kind) && kind != EMBI_DI_TRIANGLE && kind != EMBI_DI_CHECK && kind != EMBI_DI_BACKDROP &&
           kind != EMBI_DI_PATH;
}

/* The most items whose overlap is tested (layer.c): a larger group is a target. */
#define OVERLAP_MAX 256u

/* Strict overlap of two boxes (sharing an edge is not an overlap). */
static bool overlaps(const float a[4], const float b[4])
{
    return a[0] < b[2] && b[0] < a[2] && a[1] < b[3] && b[1] < a[3];
}

int embi_paint_group_mode(const embi_dl *d, uint32_t begin, uint32_t end)
{
    if (end > d->items.len || begin >= end) {
        return EMBI_GROUP_EMPTY;
    }
    uint32_t n = 0;
    bool foldable = true;
    if (d->items.data[begin].kind == EMBI_DI_LAYER_BEGIN &&
        (d->items.data[begin].sub == EMBI_LAYER_FILTERED || d->items.data[begin].sub == EMBI_LS_COMPOSITE)) {
        for (uint32_t i = begin + 1; i < end; i++) {
            if (embi_layer_drawable(d->items.data[i].kind)) {
                return EMBI_GROUP_TARGET;
            }
        }
        return EMBI_GROUP_EMPTY;
    }
    while (begin + 1 < end && d->items.data[begin + 1].kind == EMBI_DI_BACKDROP) {
        begin++;
    }
    for (uint32_t i = begin + 1; i < end; i++) {
        const embi_ditem *it = &d->items.data[i];
        if (it->kind == EMBI_DI_LAYER_BEGIN) {
            foldable = false;
            continue;
        }
        if (!embi_layer_drawable(it->kind)) {
            continue;
        }
        n++;
        if (!foldable_kind(it->kind) || (it->kind == EMBI_DI_TEXT && (it->flags & EMBI_DF_NOFOLD) != 0)) {
            foldable = false;
        }
    }
    if (n == 0) {
        return EMBI_GROUP_EMPTY;
    }
    if (!foldable || n > OVERLAP_MAX) {
        return EMBI_GROUP_TARGET;
    }
    float boxes[OVERLAP_MAX][4];
    uint32_t m = 0;
    for (uint32_t i = begin + 1; i < end; i++) {
        float b[4];
        if (!embi_paint_item_bounds(d, &d->items.data[i], 0.0f, b)) {
            continue;
        }
        for (uint32_t k = 0; k < m; k++) {
            if (overlaps(boxes[k], b)) {
                return EMBI_GROUP_TARGET;
            }
        }
        boxes[m][0] = b[0];
        boxes[m][1] = b[1];
        boxes[m][2] = b[2];
        boxes[m][3] = b[3];
        m++;
    }
    return EMBI_GROUP_FOLD;
}
