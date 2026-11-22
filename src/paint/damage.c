/*
 * Damage between two display lists (W4d). See damage.h for the rules. The lists are
 * grouped by stacking context (the context of each item is the innermost one whose item range holds it), and each
 * group is compared with the group of the same index in the other list.
 */
#include "paint/damage.h"

#include "paint/layer.h"

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

/* Rects beyond this count are replaced by their bounding box before merging. */
#define DAMAGE_RECTS_MAX 1024u
/* The rects a merged damage keeps at most (the draw replays the list once per rect). */
#define DAMAGE_RECTS_OUT 16u

typedef EMBI_VEC(uint32_t) u32vec;
typedef embi_hashvec u64vec;
typedef EMBI_VEC(int32_t) i32vec;

/* The items of a list grouped by stacking context: group g holds order[start[g] .. start[g + 1]), in item order.
 * Group ctxs.len is the items no context covers (only possible for an empty context table). */
typedef struct dgroups {
    u32vec order;
    u32vec start;
    u32vec owner, fill; /* scratch */
    uint32_t groups;
} dgroups;

static void u32_fill(u32vec *v, uint32_t n, uint32_t val)
{
    embi_vec_reserve(v, n);
    for (uint32_t i = 0; i < n; i++) {
        v->data[i] = val;
    }
    v->len = n;
}

static void dgroups_build(dgroups *g, const embi_dl *d)
{
    uint32_t n = d->items.len;
    uint32_t nc = d->ctxs.len;
    g->groups = nc + 1;
    u32vec *owner = &g->owner;
    u32_fill(owner, n, nc);
    /* Contexts are created parent first, so a nested context overwrites its parent's items. */
    for (uint32_t k = 0; k < nc; k++) {
        const embi_dctx *c = &d->ctxs.data[k];
        uint32_t end = c->end < n ? c->end : n;
        for (uint32_t i = c->first; i < end; i++) {
            owner->data[i] = k;
        }
    }
    u32_fill(&g->start, g->groups + 1, 0);
    for (uint32_t i = 0; i < n; i++) {
        g->start.data[owner->data[i] + 1]++;
    }
    for (uint32_t k = 0; k < g->groups; k++) {
        g->start.data[k + 1] += g->start.data[k];
    }
    u32_fill(&g->fill, g->groups, 0);
    for (uint32_t k = 0; k < g->groups; k++) {
        g->fill.data[k] = g->start.data[k];
    }
    u32_fill(&g->order, n, 0);
    for (uint32_t i = 0; i < n; i++) {
        g->order.data[g->fill.data[owner->data[i]]++] = i;
    }
}

static void dgroups_free(dgroups *g)
{
    embi_vec_free(&g->order);
    embi_vec_free(&g->start);
    embi_vec_free(&g->owner);
    embi_vec_free(&g->fill);
    g->groups = 0;
}

/* The items of group k (empty when k is past the groups of the list). */
static void dgroup_seg(const dgroups *g, uint32_t k, const uint32_t **seg, uint32_t *n)
{
    if (k >= g->groups) {
        *seg = nullptr;
        *n = 0;
        return;
    }
    *n = g->start.data[k + 1] - g->start.data[k];
    /* No pointer arithmetic on an empty order (its data may be null, which UBSan reports even for an offset of 0). */
    *seg = *n > 0 ? g->order.data + g->start.data[k] : nullptr;
}

/* ------------------------------------------------------------------ the tables of one list */

/* What a compute knows of the transform and clip tables of one list, made as they are asked for: the hash of a transform's
 * matrix, and per clip the hash of its own rect, radii and matrix, its own box, and the box of its chain (each clip's rect
 * mapped by its matrix, intersected out to the root). */
typedef struct dclip {
    uint64_t sh;  /* the hash of its rect, radii and matrix */
    float ob[4];  /* its rect mapped by its matrix (x0, y0, x1, y1, canvas px) */
    float cb[4];  /* the box of its chain */
    uint8_t st;   /* 0 not made, 1 made, 2 made and the chain leaves nothing */
    bool trans;   /* its matrix only translates and its radii are numbers (clip_cuts can tell that it leaves a box whole) */
    bool plain;   /* it and every clip out from it is an axis-aligned rect with square corners: the chain is its box */
} dclip;

typedef struct dtab {
    const embi_dl *d;
    float fringe;           /* one device px, in canvas px */
    u64vec xh;              /* per transform: its hash, 0 until made */
    EMBI_VEC(dclip) cl;     /* per clip */
} dtab;

static const float k_identity[6] = {1, 0, 0, 1, 0, 0};

static const float *xform_m(const embi_dl *d, uint32_t xi)
{
    return xi < d->xforms.len ? d->xforms.data[xi].m : k_identity;
}

/* The axis-aligned box of the rect x0, y0, x1, y1 mapped by the transform m (CSS order a b c d e f). */
static void map_bbox(const float m[6], const float r[4], float out[4])
{
    if (m[1] == 0.0f && m[2] == 0.0f) {
        const float x0 = m[0] * r[0] + m[4], x1 = m[0] * r[2] + m[4];
        const float y0 = m[3] * r[1] + m[5], y1 = m[3] * r[3] + m[5];
        out[0] = fminf(x0, x1);
        out[2] = fmaxf(x0, x1);
        out[1] = fminf(y0, y1);
        out[3] = fmaxf(y0, y1);
        return;
    }
    float xs[4], ys[4];
    xs[0] = m[0] * r[0] + m[2] * r[1] + m[4];
    ys[0] = m[1] * r[0] + m[3] * r[1] + m[5];
    xs[1] = m[0] * r[2] + m[2] * r[1] + m[4];
    ys[1] = m[1] * r[2] + m[3] * r[1] + m[5];
    xs[2] = m[0] * r[0] + m[2] * r[3] + m[4];
    ys[2] = m[1] * r[0] + m[3] * r[3] + m[5];
    xs[3] = m[0] * r[2] + m[2] * r[3] + m[4];
    ys[3] = m[1] * r[2] + m[3] * r[3] + m[5];
    out[0] = out[2] = xs[0];
    out[1] = out[3] = ys[0];
    for (int i = 1; i < 4; i++) {
        out[0] = fminf(out[0], xs[i]);
        out[1] = fminf(out[1], ys[i]);
        out[2] = fmaxf(out[2], xs[i]);
        out[3] = fmaxf(out[3], ys[i]);
    }
}

static void dtab_begin(dtab *t, const embi_dl *d, float scale)
{
    t->d = d;
    t->fringe = 1.0f / (scale > 0.0f ? scale : 1.0f);
    const uint32_t nx = d->xforms.len, nc = d->clips.len;
    embi_vec_reserve(&t->xh, nx);
    if (nx > 0) {
        memset(t->xh.data, 0, (size_t)nx * sizeof *t->xh.data);
    }
    t->xh.len = nx;
    embi_vec_reserve(&t->cl, nc);
    for (uint32_t k = 0; k < nc; k++) {
        t->cl.data[k].st = 0;
    }
    t->cl.len = nc;
}

static void dtab_free(dtab *t)
{
    embi_vec_free(&t->xh);
    embi_vec_free(&t->cl);
}

static uint64_t xform_hash(dtab *t, uint32_t xi)
{
    if (xi >= t->xh.len) {
        return embi_hash_bytes(k_identity, sizeof k_identity, 0x7A11) | 1u; /* none: the identity */
    }
    if (t->xh.data[xi] == 0) {
        t->xh.data[xi] = embi_hash_bytes(t->d->xforms.data[xi].m, sizeof t->d->xforms.data[xi].m, 0x7A11) | 1u;
    }
    return t->xh.data[xi];
}

/* Makes what the compute knows of clip c, and of the clips out from it that are not made yet. */
static void clip_make(dtab *t, uint32_t c)
{
    const embi_dl *d = t->d;
    uint32_t chain[64], n = 0;
    while (c != 0 && c < d->clips.len && t->cl.data[c].st == 0 && n < 64) {
        chain[n++] = c;
        c = d->clips.data[c].parent;
    }
    if (n == 64 && c != 0 && c < d->clips.len && t->cl.data[c].st == 0) {
        clip_make(t, c); /* a chain deeper than the stack: the outer part first */
    }
    while (n > 0) {
        const uint32_t k = chain[--n];
        const embi_dclip *cl = &d->clips.data[k];
        dclip *o = &t->cl.data[k];
        const uint32_t p = cl->parent;
        const dclip *po = p != 0 && p < d->clips.len ? &t->cl.data[p] : nullptr;
        const float *m = xform_m(d, cl->xform);
        struct {
            float rect[4], radii[4], m[6];
        } key;
        memcpy(key.rect, cl->rect, sizeof key.rect);
        memcpy(key.radii, cl->radii, sizeof key.radii);
        memcpy(key.m, m, sizeof key.m);
        o->sh = embi_hash_bytes(&key, sizeof key, 0xC11F) | 1u;
        const float cr[4] = {cl->rect[0], cl->rect[1], cl->rect[0] + cl->rect[2], cl->rect[1] + cl->rect[3]};
        map_bbox(m, cr, o->ob);
        bool radii_ok = true, square = true;
        for (int q = 0; q < 4; q++) {
            radii_ok = radii_ok && cl->radii[q] >= 0.0f;
            square = square && cl->radii[q] == 0.0f;
        }
        o->trans = radii_ok && m[0] == 1.0f && m[3] == 1.0f && m[1] == 0.0f && m[2] == 0.0f;
        o->plain = square && m[1] == 0.0f && m[2] == 0.0f && (po == nullptr || po->plain);
        memcpy(o->cb, o->ob, sizeof o->cb);
        uint8_t st = 1;
        if (po != nullptr) {
            if (po->st == 2) {
                st = 2;
            } else {
                o->cb[0] = fmaxf(o->cb[0], po->cb[0]);
                o->cb[1] = fmaxf(o->cb[1], po->cb[1]);
                o->cb[2] = fminf(o->cb[2], po->cb[2]);
                o->cb[3] = fminf(o->cb[3], po->cb[3]);
            }
        }
        if (!(o->cb[2] > o->cb[0]) || !(o->cb[3] > o->cb[1])) {
            st = 2;
        }
        o->st = st;
    }
}

static const dclip *clip_of(dtab *t, uint32_t c)
{
    if (c == 0 || c >= t->cl.len) {
        return nullptr;
    }
    if (t->cl.data[c].st == 0) {
        clip_make(t, c);
    }
    return &t->cl.data[c];
}

/* The box of the clip chain c in out; false when the chain leaves nothing. No clip gives an unbounded box. */
static bool clip_box(dtab *t, uint32_t c, float out[4])
{
    const dclip *o = clip_of(t, c);
    if (o == nullptr) {
        out[0] = out[1] = -INFINITY;
        out[2] = out[3] = INFINITY;
        return true;
    }
    if (o->st == 2) {
        return false;
    }
    memcpy(out, o->cb, sizeof o->cb);
    return true;
}

/* Whether clip k (of list d) may leave some pixel of the box u (canvas px) out: a clip with more than a translation always
 * may; a rounded one may where the box meets a corner's square (as layer.c's clip_cuts). */
static bool clip_cuts(const embi_dl *d, uint32_t k, const dclip *o, const float u[4])
{
    if (!o->trans) {
        return true;
    }
    const float *cb = o->ob;
    if (!(cb[0] <= u[0] && cb[1] <= u[1] && cb[2] >= u[2] && cb[3] >= u[3])) {
        return true;
    }
    const float *r = d->clips.data[k].radii; /* top left, top right, bottom right, bottom left */
    return (r[0] > 0.0f && u[0] < cb[0] + r[0] && u[1] < cb[1] + r[0]) ||
           (r[1] > 0.0f && u[2] > cb[2] - r[1] && u[1] < cb[1] + r[1]) ||
           (r[2] > 0.0f && u[2] > cb[2] - r[2] && u[3] > cb[3] - r[2]) ||
           (r[3] > 0.0f && u[0] < cb[0] + r[3] && u[3] > cb[3] - r[3]);
}

/* The margin of an item's damage: one device px (the antialiased fringe of a rounded or transformed item can touch a pixel
 * just outside the floor/ceil box of its mapped rect), and for text a quarter of its height as well (glyphs overhang their
 * fragment: italics, negative bearings, accents). */
static float item_pad_t(const dtab *t, const embi_ditem *it)
{
    float pad = t->fringe;
    if (it->kind == EMBI_DI_TEXT) {
        pad += 0.25f * fabsf(it->rect[3]);
    }
    return pad;
}

/* The hash of the clips of item it that may leave out some pixel it draws (its mapped box grown by its margin and one more
 * device px), from the item out. A clip that leaves all of them in does not change what the item draws, so an item whose
 * scroller or panel only changed size around it keeps its hash. An item that draws nothing of its own (a layer marker) has
 * all its clips in the hash. */
static uint64_t cut_hash(dtab *t, const embi_ditem *it)
{
    const embi_dl *d = t->d;
    if (it->clip == 0 || it->clip >= d->clips.len) {
        return 0;
    }
    float u[4];
    bool have = false;
    if (embi_layer_drawable(it->kind) && it->rect[2] > 0.0f && it->rect[3] > 0.0f) {
        const float r[4] = {it->rect[0], it->rect[1], it->rect[0] + it->rect[2], it->rect[1] + it->rect[3]};
        map_bbox(xform_m(d, it->xform), r, u);
        const float pad = item_pad_t(t, it) + t->fringe;
        u[0] -= pad;
        u[1] -= pad;
        u[2] += pad;
        u[3] += pad;
        have = true;
    }
    uint64_t h = 0;
    for (uint32_t c = it->clip; c != 0 && c < d->clips.len; c = d->clips.data[c].parent) {
        const dclip *o = clip_of(t, c);
        if (!have || clip_cuts(d, c, o, u)) {
            h = (h ^ o->sh) * 0x9E3779B97F4A7C15ull + 0x632BE59BD9B4E019ull; /* the order counts: a hash of a sequence */
        }
    }
    return h;
}

/* 64x64 to 128-bit multiply, folded to 64 bits (the wyhash step). */
static uint64_t mum(uint64_t a, uint64_t b)
{
#if defined(__SIZEOF_INT128__)
    unsigned __int128 p = (unsigned __int128)a * b;
    return (uint64_t)p ^ (uint64_t)(p >> 64);
#else
    const uint64_t ha = a >> 32, la = (uint32_t)a, hb = b >> 32, lb = (uint32_t)b;
    const uint64_t rh = ha * hb, rm0 = ha * lb, rm1 = hb * la, rl = la * lb;
    const uint64_t t = rl + (rm0 << 32);
    uint64_t c = t < rl;
    const uint64_t lo = t + (rm1 << 32);
    c += lo < t;
    return lo ^ (rh + (rm0 >> 32) + (rm1 >> 32) + c);
#endif
}

/* A hash of the bytes of an item record, 16 bytes a step (as wyhash). */
static uint64_t record_hash(const embi_ditem *k, uint64_t seed)
{
    static_assert(sizeof *k == 124, "the steps below read 7 x 16 + 12 bytes");
    const unsigned char *p = (const unsigned char *)k;
    uint64_t h = seed ^ 0xA0761D6478BD642Full;
    for (int i = 0; i < 7; i++) {
        uint64_t a, b;
        memcpy(&a, p + 16 * i, 8);
        memcpy(&b, p + 16 * i + 8, 8);
        h = mum(a ^ h ^ 0xE7037ED1A0B428DBull, b ^ 0x8EBC6AF09C88C6E3ull);
    }
    uint64_t a, b = 0;
    memcpy(&a, p + 112, 8);
    memcpy(&b, p + 120, 4);
    h = mum(a ^ h ^ 0xE7037ED1A0B428DBull, b ^ 0x589965CC75374CC3ull);
    return mum(h ^ 0xA0761D6478BD642Full, 124u ^ 0xE7037ED1A0B428DBull);
}

/* The hash of item i of t's list: equal for two items that draw the same pixels. The fields are hashed as they are, with the
 * table references replaced by what they name (the matrix, the clips that cut the item, the stops, the path, the URL). */
static uint64_t item_hash_fast(dtab *t, uint32_t i)
{
    const embi_dl *d = t->d;
    const embi_ditem *it = &d->items.data[i];
    if (it->kind == EMBI_DI_SHADOW || it->kind == EMBI_DI_BACKDROP ||
        (it->kind == EMBI_DI_LAYER_BEGIN && (it->aux3 > 0 || it->sub == EMBI_LS_COMPOSITE))) {
        return embi_layer_item_hash(d, i, 0.0f, 0.0f); /* what they name in the shadow, filter and clip path tables */
    }
    embi_ditem k = *it;
    ((unsigned char *)&k)[offsetof(embi_ditem, styles) + sizeof k.styles] = 0; /* the padding byte */
    k.xform = 0;
    k.clip = 0;
    k.aux = 0;
    k.aux2 = 0;
    k.aux3 = 0;
    uint64_t h = record_hash(&k, xform_hash(t, it->xform) ^ (cut_hash(t, it) * 0x9E3779B97F4A7C15ull));
    switch (it->kind) {
    case EMBI_DI_LAYER_END:
        h = embi_hash64(h ^ (uint64_t)((int64_t)it->aux - (int64_t)i));
        break;
    case EMBI_DI_IMAGE: {
        embi_str u = embi_dl_url(d, it->aux);
        h = embi_hash_bytes(u.ptr, u.len, h);
        if (u.len > 13 && memcmp(u.ptr, "ember-canvas:", 13) == 0) {
            h = embi_hash64(h ^ it->aux2); /* the canvas version */
        }
        break;
    }
    case EMBI_DI_PATH:
        if (it->aux < d->paths.len) {
            h = embi_hash64(h ^ d->paths.data[it->aux].hash);
        }
        if (it->aux3 > 0 && it->aux2 < d->stops.len) {
            const uint32_t n = it->aux3 < d->stops.len - it->aux2 ? it->aux3 : d->stops.len - it->aux2;
            h = embi_hash_bytes(&d->stops.data[it->aux2], (size_t)n * sizeof *d->stops.data, h);
        }
        break;
    case EMBI_DI_GRADIENT:
        if (it->aux2 > 0 && it->aux < d->stops.len) {
            const uint32_t n = it->aux2 < d->stops.len - it->aux ? it->aux2 : d->stops.len - it->aux;
            h = embi_hash_bytes(&d->stops.data[it->aux], (size_t)n * sizeof *d->stops.data, h);
        }
        break;
    default:
        break;
    }
    return h;
}

/* ------------------------------------------------------------------ rects */

/* The output of one compute: the view and the scale, and the rects being collected. */
typedef struct dctx {
    embi_damage *out;
    float scale;
    int32_t vw, vh;
    /* a rect inside the last one pushed is dropped, and the last ones inside a rect pushed go (not for the exact damage) */
    bool merge;
} dctx;

static void push_rect(dctx *c, float x0, float y0, float x1, float y1)
{
    float fx0 = floorf(x0 * c->scale), fy0 = floorf(y0 * c->scale);
    float fx1 = ceilf(x1 * c->scale), fy1 = ceilf(y1 * c->scale);
    if (!(fx1 > fx0) || !(fy1 > fy0)) {
        return;
    }
    embi_drect r;
    r.x0 = fx0 < 0.0f ? 0 : (fx0 > (float)c->vw ? c->vw : (int32_t)fx0);
    r.y0 = fy0 < 0.0f ? 0 : (fy0 > (float)c->vh ? c->vh : (int32_t)fy0);
    r.x1 = fx1 > (float)c->vw ? c->vw : (fx1 < 0.0f ? 0 : (int32_t)fx1);
    r.y1 = fy1 > (float)c->vh ? c->vh : (fy1 < 0.0f ? 0 : (int32_t)fy1);
    if (r.x1 > r.x0 && r.y1 > r.y0) {
        if (c->merge) {
            /* the rects of one item's parts, or of an item and the box it is in, often come in a row: a rect inside the last
             * one adds nothing, and the last ones inside it go (the merge would join them first) */
            embi_drect *v = c->out->rects.data;
            uint32_t n = c->out->rects.len;
            if (n > 0 && v[n - 1].x0 <= r.x0 && v[n - 1].y0 <= r.y0 && r.x1 <= v[n - 1].x1 && r.y1 <= v[n - 1].y1) {
                return;
            }
            while (n > 0 && r.x0 <= v[n - 1].x0 && r.y0 <= v[n - 1].y0 && v[n - 1].x1 <= r.x1 && v[n - 1].y1 <= r.y1) {
                n--;
            }
            c->out->rects.len = n;
        }
        embi_vec_push(&c->out->rects, r);
    }
}

/* Damages the part r (x0, y0, x1, y1 in the item's own space) of item it: mapped by its transform, grown by pad, cut by its
 * clip chain. The clips are not grown, so damage never leaves the clip a change is made in. */
static void add_part(dctx *c, dtab *t, const embi_ditem *it, const float r[4], float pad)
{
    if (!(r[2] > r[0]) || !(r[3] > r[1])) {
        return;
    }
    float b[4], cb[4];
    map_bbox(xform_m(t->d, it->xform), r, b);
    if (!clip_box(t, it->clip, cb)) {
        return;
    }
    const float x0 = fmaxf(b[0] - pad, cb[0]), y0 = fmaxf(b[1] - pad, cb[1]);
    const float x1 = fminf(b[2] + pad, cb[2]), y1 = fminf(b[3] + pad, cb[3]);
    if (x1 > x0 && y1 > y0) { /* a box the clips leave no area of damages nothing */
        push_rect(c, x0, y0, x1, y1);
    }
}

/* The margin of an item's damage: one device px (the antialiased fringe of a rounded or transformed item can touch a pixel
 * just outside the floor/ceil box of its mapped rect), and for text a quarter of its height as well (glyphs overhang their
 * fragment: italics, negative bearings, accents). */
static float item_pad(const dctx *c, const embi_ditem *it)
{
    float pad = 1.0f / (c->scale > 0.0f ? c->scale : 1.0f);
    if (it->kind == EMBI_DI_TEXT) {
        pad += 0.25f * it->rect[3];
    }
    return pad;
}

/* The ring a border item draws in, as the depth of each side (top, right, bottom, left): the side's width, or the radius of a
 * corner of that side where that is larger (the inner edge of a rounded corner curves in by the radius). A border draws
 * nothing inside it. False when the ring is not clearly less than the box, which is then damaged whole. */
static bool border_ring(const embi_ditem *it, float s[4])
{
    const float *w = it->widths, *r = it->radii; /* widths top, right, bottom, left; radii tl, tr, br, bl */
    s[0] = fmaxf(w[0], fmaxf(r[0], r[1]));
    s[1] = fmaxf(w[1], fmaxf(r[1], r[2]));
    s[2] = fmaxf(w[2], fmaxf(r[2], r[3]));
    s[3] = fmaxf(w[3], fmaxf(r[3], r[0]));
    for (int k = 0; k < 4; k++) {
        if (!(s[k] >= 0.0f) || !isfinite(s[k])) {
            return false;
        }
    }
    return s[0] + s[2] < 0.5f * it->rect[3] && s[1] + s[3] < 0.5f * it->rect[2];
}

/* Adds the bounds of item i of t's list (its clipped bounds, grown by item_pad) when it has any. A border adds only its ring. */
static void add_item(dctx *c, dtab *t, uint32_t i)
{
    const embi_ditem *it = &t->d->items.data[i];
    if (!embi_layer_drawable(it->kind)) {
        return;
    }
    const float r[4] = {it->rect[0], it->rect[1], it->rect[0] + it->rect[2], it->rect[1] + it->rect[3]};
    const float pad = item_pad(c, it);
    float s[4];
    if (it->kind == EMBI_DI_BORDER && border_ring(it, s)) {
        const float top[4] = {r[0], r[1], r[2], r[1] + s[0]};
        const float bottom[4] = {r[0], r[3] - s[2], r[2], r[3]};
        const float left[4] = {r[0], r[1] + s[0], r[0] + s[3], r[3] - s[2]};
        const float right[4] = {r[2] - s[1], r[1] + s[0], r[2], r[3] - s[2]};
        add_part(c, t, it, top, pad);
        add_part(c, t, it, bottom, pad);
        add_part(c, t, it, left, pad);
        add_part(c, t, it, right, pad);
        return;
    }
    add_part(c, t, it, r, pad);
}

/* Adds the bounds of every drawable item in [lo, hi] of t's list: the content of a group that changed. */
static void add_range(dctx *c, dtab *t, uint32_t lo, uint32_t hi)
{
    const embi_dl *d = t->d;
    if (d->items.len == 0) {
        return;
    }
    if (hi >= d->items.len) {
        hi = d->items.len - 1;
    }
    for (uint32_t i = lo; i <= hi && i < d->items.len; i++) {
        add_item(c, t, i);
    }
}

/* The index of the marker that pairs with the layer marker at index i of d (its LAYER_END, or its LAYER_BEGIN), or i when
 * it has none. paint.c (finish_layer) sets the aux of both markers of a group: a LAYER_END's aux is its begin and a
 * LAYER_BEGIN's aux is its end. A group that was folded or dropped has no markers left, so there is nothing to pair. The
 * aux is checked before it is trusted; the forward scan is the fallback for a list built by hand. */
static uint32_t layer_partner(const embi_dl *d, uint32_t i)
{
    const embi_ditem *it = &d->items.data[i];
    if (it->kind == EMBI_DI_LAYER_END) {
        return it->aux < d->items.len ? it->aux : i;
    }
    if (it->aux > i && it->aux < d->items.len && d->items.data[it->aux].kind == EMBI_DI_LAYER_END) {
        return it->aux;
    }
    int depth = 0;
    for (uint32_t j = i + 1; j < d->items.len; j++) {
        if (d->items.data[j].kind == EMBI_DI_LAYER_BEGIN) {
            depth++;
        } else if (d->items.data[j].kind == EMBI_DI_LAYER_END) {
            if (depth == 0) {
                return j;
            }
            depth--;
        }
    }
    return i;
}

/* A layer marker at index i of t's list covers the items between it and its partner. */
static void add_layer(dctx *c, dtab *t, uint32_t i)
{
    uint32_t other = layer_partner(t->d, i);
    uint32_t lo = other < i ? other : i;
    uint32_t hi = other < i ? i : other;
    add_range(c, t, lo, hi);
}

static bool is_layer(const embi_ditem *it)
{
    return it->kind == EMBI_DI_LAYER_BEGIN || it->kind == EMBI_DI_LAYER_END;
}

/* The bounds of the markers of a group segment (their ranges are damaged when the group changed). */
static void add_markers(dctx *c, dtab *t, const uint32_t *seg, uint32_t n)
{
    for (uint32_t j = 0; j < n; j++) {
        if (is_layer(&t->d->items.data[seg[j]])) {
            add_layer(c, t, seg[j]);
        }
    }
}

static void add_group_all(dctx *c, dtab *t, const uint32_t *seg, uint32_t n)
{
    for (uint32_t j = 0; j < n; j++) {
        if (!is_layer(&t->d->items.data[seg[j]])) {
            add_item(c, t, seg[j]);
        }
    }
    add_markers(c, t, seg, n);
}

static bool rect_touch(const embi_drect *a, const embi_drect *b)
{
    return a->x0 <= b->x1 && b->x0 <= a->x1 && a->y0 <= b->y1 && b->y0 <= a->y1;
}

static uint64_t rect_area(const embi_drect *r)
{
    return (uint64_t)(r->x1 - r->x0) * (uint64_t)(r->y1 - r->y0);
}

static embi_drect rect_join(const embi_drect *a, const embi_drect *b)
{
    embi_drect r;
    r.x0 = a->x0 < b->x0 ? a->x0 : b->x0;
    r.y0 = a->y0 < b->y0 ? a->y0 : b->y0;
    r.x1 = a->x1 > b->x1 ? a->x1 : b->x1;
    r.y1 = a->y1 > b->y1 ? a->y1 : b->y1;
    return r;
}

static embi_drect bbox_of(const embi_drect *r, uint32_t n)
{
    embi_drect b = r[0];
    for (uint32_t i = 1; i < n; i++) {
        b = rect_join(&b, &r[i]);
    }
    return b;
}

/* What joining a and b into their bounding box adds to the area they cover apart (negative when they overlap). */
static int64_t join_cost(const embi_drect *a, const embi_drect *b)
{
    const embi_drect j = rect_join(a, b);
    return (int64_t)rect_area(&j) - (int64_t)rect_area(a) - (int64_t)rect_area(b);
}

/* join_cost of a and b, with their areas known */
static int64_t pair_cost(const embi_drect *a, int64_t aa, const embi_drect *b, int64_t ab)
{
    const int64_t x0 = a->x0 < b->x0 ? a->x0 : b->x0, y0 = a->y0 < b->y0 ? a->y0 : b->y0;
    const int64_t x1 = a->x1 > b->x1 ? a->x1 : b->x1, y1 = a->y1 > b->y1 ? a->y1 : b->y1;
    return (x1 - x0) * (y1 - y0) - aa - ab;
}

/* Sorts the rects by x0 (a shell sort: there are at most DAMAGE_RECTS_MAX). */
static void sort_x0(embi_drect *r, uint32_t n)
{
    static const uint32_t gaps[] = {701, 301, 132, 57, 23, 10, 4, 1};
    for (uint32_t g = 0; g < sizeof gaps / sizeof gaps[0]; g++) {
        const uint32_t gap = gaps[g];
        for (uint32_t i = gap; i < n; i++) {
            const embi_drect v = r[i];
            uint32_t j = i;
            while (j >= gap && r[j - gap].x0 > v.x0) {
                r[j] = r[j - gap];
                j -= gap;
            }
            r[j] = v;
        }
    }
}

/* Joins the rects that touch where their bounding box covers no more than the two do apart (one inside the other, a box and
 * its copy moved by a few px, two pieces of one strip), until none is left to join. */
static uint32_t join_free(embi_drect *r, uint32_t n)
{
    bool joined = true;
    for (int pass = 0; joined && pass < 3 && n > 1; pass++) {
        joined = false;
        sort_x0(r, n);
        for (uint32_t i = 0; i < n; i++) {
            if (r[i].x1 <= r[i].x0) {
                continue; /* joined into another */
            }
            for (uint32_t j = i + 1; j < n && r[j].x0 <= r[i].x1; j++) {
                if (r[j].x1 > r[j].x0 && rect_touch(&r[i], &r[j]) && join_cost(&r[i], &r[j]) <= 0) {
                    r[i] = rect_join(&r[i], &r[j]);
                    r[j].x1 = r[j].x0;
                    joined = true;
                }
            }
        }
        uint32_t k = 0;
        for (uint32_t i = 0; i < n; i++) {
            if (r[i].x1 > r[i].x0) {
                r[k++] = r[i];
            }
        }
        n = k;
    }
    return n;
}

/* Joins pairs of rects, the pair whose bounding box adds the least area first, until max are left. */
static uint32_t join_to(embi_drect *r, uint32_t n, uint32_t max)
{
    if (n <= max) {
        return n;
    }
    enum { CAP = 64, GX = 8, GY = 8 };
    if (n > CAP) {
        /* by place first: the rects in each cell of a grid over their bounds (by their centre) join into one */
        const embi_drect b = bbox_of(r, n);
        const int64_t w = (int64_t)b.x1 - b.x0 + 1, h = (int64_t)b.y1 - b.y0 + 1;
        embi_drect cell[GX * GY];
        bool used[GX * GY] = {false};
        for (uint32_t i = 0; i < n; i++) {
            const int64_t cx = ((int64_t)r[i].x0 + r[i].x1) / 2 - b.x0, cy = ((int64_t)r[i].y0 + r[i].y1) / 2 - b.y0;
            const uint32_t k = (uint32_t)(cy * GY / h) * GX + (uint32_t)(cx * GX / w);
            cell[k] = used[k] ? rect_join(&cell[k], &r[i]) : r[i];
            used[k] = true;
        }
        n = 0;
        for (uint32_t k = 0; k < GX * GY; k++) {
            if (used[k]) {
                r[n++] = cell[k];
            }
        }
        n = join_free(r, n);
        if (n <= max) {
            return n;
        }
    }
    /* the cost of joining each pair (m, made once and kept up to date as pairs join: the joined rect's row and column are made
     * again), and the best partner of each rect */
    int64_t area[CAP], m[CAP][CAP];
    uint32_t best[CAP];
    int64_t cost[CAP];
    for (uint32_t i = 0; i < n; i++) {
        area[i] = (int64_t)rect_area(&r[i]);
    }
    for (uint32_t i = 0; i < n; i++) {
        for (uint32_t j = i + 1; j < n; j++) {
            m[i][j] = m[j][i] = pair_cost(&r[i], area[i], &r[j], area[j]);
        }
    }
    for (uint32_t i = 0; i < n; i++) {
        cost[i] = INT64_MAX;
        for (uint32_t j = 0; j < n; j++) {
            const int64_t c = j != i ? m[i][j] : INT64_MAX;
            if (c < cost[i]) {
                cost[i] = c;
                best[i] = j;
            }
        }
    }
    while (n > max) {
        uint32_t a = 0;
        for (uint32_t i = 1; i < n; i++) {
            if (cost[i] < cost[a]) {
                a = i;
            }
        }
        uint32_t b = best[a];
        r[a] = rect_join(&r[a], &r[b]);
        area[a] = (int64_t)rect_area(&r[a]);
        /* b goes: the last rect takes its place */
        n--;
        if (b != n) {
            r[b] = r[n];
            area[b] = area[n];
            cost[b] = cost[n];
            best[b] = best[n];
            for (uint32_t k = 0; k < n; k++) {
                m[b][k] = m[n][k];
                m[k][b] = m[k][n];
            }
            for (uint32_t i = 0; i < n; i++) {
                if (best[i] == n) {
                    best[i] = b;
                }
            }
            if (a == n) {
                a = b;
            }
        }
        for (uint32_t k = 0; k < n; k++) {
            if (k != a) {
                m[a][k] = m[k][a] = pair_cost(&r[a], area[a], &r[k], area[k]);
            }
        }
        for (uint32_t i = 0; i < n; i++) {
            if (i == a || best[i] == a || best[i] == b) {
                /* its partner changed or went: looked for again */
                cost[i] = INT64_MAX;
                for (uint32_t j = 0; j < n; j++) {
                    const int64_t c = j != i ? m[i][j] : INT64_MAX;
                    if (c < cost[i]) {
                        cost[i] = c;
                        best[i] = j;
                    }
                }
            } else {
                const int64_t c = m[i][a];
                if (c < cost[i]) {
                    cost[i] = c;
                    best[i] = a;
                }
            }
        }
    }
    return n;
}

/* Merges the collected rects (see damage.h) and sets full, any and area. exact: the rects are kept as they were collected (no
 * merge, no bounding box, no full redraw for a large area), for a check that another damage covers every one of them. */
static void finish(embi_damage *out, int32_t vw, int32_t vh, bool exact)
{
    uint64_t view_area = (uint64_t)vw * (uint64_t)vh;
    out->full = false;
    out->area = 0;
    if (exact) {
        for (uint32_t i = 0; i < out->rects.len; i++) {
            out->area += rect_area(&out->rects.data[i]);
        }
        out->any = out->rects.len > 0;
        return;
    }
    embi_drect *r = out->rects.data;
    uint32_t n = out->rects.len;
    if (n > DAMAGE_RECTS_MAX) {
        r[0] = bbox_of(r, n);
        n = 1;
    }
    /* A list of rects, at most DAMAGE_RECTS_OUT, when it covers clearly less than their bounding box; else the box. */
    n = join_free(r, n);
    n = join_to(r, n, DAMAGE_RECTS_OUT);
    uint64_t sum = 0;
    for (uint32_t i = 0; i < n; i++) {
        sum += rect_area(&r[i]);
    }
    if (n > 1) {
        const embi_drect b = bbox_of(r, n);
        if (sum * 4 > rect_area(&b) * 3) {
            r[0] = b;
            n = 1;
            sum = rect_area(&b);
        }
    }
    out->area = sum;
    out->rects.len = n;
    if (out->area * 10 > view_area * 6) {
        out->full = true;
        out->rects.len = 0;
        out->area = view_area;
    }
    out->any = out->full || out->rects.len > 0;
}

/* ------------------------------------------------------------------ alignment */

/* A value of the two sequences being anchored: how often it occurs in each, and where it occurs last. */
typedef struct hent {
    uint64_t h;
    uint32_t ia, ib; /* the last index in a and in b */
    uint32_t na, nb; /* occurrences in a and in b */
} hent;

/* The work arrays of a match (lcs_match): the table of values of an anchoring, the table of a longest common subsequence. Each is
 * done with before the match recurses. */
typedef struct dlcs {
    EMBI_VEC(hent) ht;
    EMBI_VEC(uint16_t) dp;
    u32vec pairs;
} dlcs;

/* Scratch arrays reused across the groups of one compute. */
typedef struct dscratch {
    dlcs lcs;
    u64vec ha, hb, sp, sc; /* group item hashes of both sides; context signatures of both sides */
    i32vec ma, mb, cp, cc; /* match results for items and for contexts */
    u32vec head, next;     /* the fills of a stretch being paired (diff_gap) */
    u32vec pk, pmin;       /* diff_gap: the new fill each old one is paired with, and the least of those after it */
    bool exact;            /* the matches must be longest ones */
} dscratch;

/* The work arrays of a compute, kept on the embi_damage between computes. */
struct embi_damage_scratch {
    dgroups gp, gc;
    dscratch sc;
    dtab tp, tc;
    u64vec h; /* the hashes of a list whose kept hashes are not taken */
    /* a compare with runs (hint_diff): per new item the old one it is matched with (-1 for none), the indices 0, 1, 2, ... (the
     * stretches between two matches, as groups), and per new clip the old clip (+ 1) its chain was found the same as / not the
     * same as */
    i32vec mate;
    u32vec iota, ceq, cne;
};

static void u64_fill(u64vec *v, uint32_t n)
{
    embi_vec_reserve(v, n);
    v->len = n;
}

static void i32_fill(i32vec *v, uint32_t n)
{
    embi_vec_reserve(v, n);
    for (uint32_t i = 0; i < n; i++) {
        v->data[i] = -1;
    }
    v->len = n;
}

/* Table cells above which the longest common subsequence is not computed (the unmatched middle is then damaged). */
#define LCS_CELLS_MAX (1u << 20)
/* Table cells above which the values that occur once in both sequences anchor the match first (see lcs_anchor). */
#define LCS_ANCHOR_CELLS 4096u
/* Levels of anchoring one match may nest (a stretch between two anchors is matched on its own, and may anchor again): deeper
 * than this the stretch is matched by the table (or left unmatched when too large), so an adversarial input cannot make the
 * recursion as deep as the sequence is long. */
#define LCS_ANCHOR_DEPTH 8u
/* Added to the depth of a match that must be a longest one (the exact damage): it anchors only where the table would be too large. */
#define LCS_EXACT 0x10000u

static void lcs_match_d(dlcs *lw, const uint64_t *a, uint32_t na, const uint64_t *b, uint32_t nb, int32_t *ma, int32_t *mb,
                        uint32_t depth);

/* The entry of value h in the table of cap (a power of two) entries, empty (na == nb == 0) when it is not there. */
static hent *hent_at(hent *t, uint32_t cap, uint64_t h)
{
    uint32_t k = (uint32_t)(embi_hash64(h) & (cap - 1u));
    while ((t[k].na != 0 || t[k].nb != 0) && t[k].h != h) {
        k = (k + 1u) & (cap - 1u);
    }
    return &t[k];
}

/* Matches the middle a[0, m) and b[0, n) (after the common prefix and suffix are cut off) through the values that occur once in
 * each: the longest run of them in the same order anchors the match, and what lies between two anchors is matched on its own,
 * so a table (m x n) is only made for the stretches between anchors. The result is a common subsequence, not always a longest
 * one. False when there are no such values (the caller makes the table). */
static bool lcs_anchor(dlcs *lw, const uint64_t *a, uint32_t m, const uint64_t *b, uint32_t n, int32_t *ma, int32_t *mb,
                       uint32_t depth)
{
    uint32_t cap = 16;
    while (cap < 2u * (m + n)) {
        cap *= 2u;
    }
    embi_vec_reserve(&lw->ht, cap);
    hent *t = lw->ht.data;
    memset(t, 0, (size_t)cap * sizeof *t);
    for (uint32_t i = 0; i < m; i++) {
        hent *e = hent_at(t, cap, a[i]);
        e->h = a[i];
        e->ia = i;
        e->na++;
    }
    for (uint32_t j = 0; j < n; j++) {
        hent *e = hent_at(t, cap, b[j]);
        e->h = b[j];
        e->ib = j;
        e->nb++;
    }
    /* pairs (i, j) of values unique in both, in the order of i */
    /* the pairs' i, then their j, then the predecessor, then tail[l]: the last pair of the best run of length l + 1 */
    embi_vec_reserve(&lw->pairs, (m + 1) * 4u);
    uint32_t *pi = lw->pairs.data;
    uint32_t np = 0;
    for (uint32_t i = 0; i < m; i++) {
        const hent *e = hent_at(t, cap, a[i]);
        if (e->na == 1 && e->nb == 1) {
            pi[np++] = i;
        }
    }
    uint32_t *pjj = pi + m + 1, *prev = pi + 2 * (m + 1);
    for (uint32_t k = 0; k < np; k++) {
        pjj[k] = hent_at(t, cap, a[pi[k]])->ib;
    }
    if (np == 0) {
        return false;
    }
    /* the longest increasing run of j over the pairs in the order of i (patience sorting) */
    uint32_t *tail = pi + 3 * (m + 1);
    uint32_t len = 0;
    for (uint32_t k = 0; k < np; k++) {
        uint32_t lo = 0, hi = len;
        while (lo < hi) {
            const uint32_t mid = (lo + hi) / 2;
            if (pjj[tail[mid]] < pjj[k]) {
                lo = mid + 1;
            } else {
                hi = mid;
            }
        }
        prev[k] = lo > 0 ? tail[lo - 1] : UINT32_MAX;
        tail[lo] = k;
        if (lo == len) {
            len++;
        }
    }
    for (uint32_t i = 0; i < m; i++) {
        ma[i] = -1;
    }
    for (uint32_t j = 0; j < n; j++) {
        mb[j] = -1;
    }
    for (uint32_t k = tail[len - 1]; k != UINT32_MAX; k = prev[k]) {
        ma[pi[k]] = (int32_t)pjj[k];
        mb[pjj[k]] = (int32_t)pi[k];
    }
    /* the stretches between two anchors (and before the first, after the last) */
    uint32_t ai = 0, bj = 0;
    for (;;) {
        uint32_t ae = ai, be = bj;
        while (ae < m && ma[ae] < 0) {
            ae++;
        }
        be = ae < m ? (uint32_t)ma[ae] : n;
        if (ae - ai > 0 && be > bj) {
            lcs_match_d(lw, a + ai, ae - ai, b + bj, be - bj, ma + ai, mb + bj, depth + 1);
            for (uint32_t i = ai; i < ae; i++) {
                if (ma[i] >= 0) {
                    ma[i] += (int32_t)bj;
                }
            }
            for (uint32_t j = bj; j < be; j++) {
                if (mb[j] >= 0) {
                    mb[j] += (int32_t)ai;
                }
            }
        }
        if (ae >= m) {
            break;
        }
        ai = ae + 1;
        bj = be + 1;
    }
    return true;
}

/* Aligns the sequences a (na) and b (nb) by value: ma[i] is the index in b matched with a[i], or -1; mb is the inverse.
 * A longest common subsequence, after trimming the common prefix and suffix; when the differing middle is too large for
 * the table it stays unmatched (and is damaged whole by the caller). */
static void lcs_match_d(dlcs *lw, const uint64_t *a, uint32_t na, const uint64_t *b, uint32_t nb, int32_t *ma, int32_t *mb,
                        uint32_t depth)
{
    for (uint32_t i = 0; i < na; i++) {
        ma[i] = -1;
    }
    for (uint32_t j = 0; j < nb; j++) {
        mb[j] = -1;
    }
    uint32_t pre = 0;
    while (pre < na && pre < nb && a[pre] == b[pre]) {
        ma[pre] = (int32_t)pre;
        mb[pre] = (int32_t)pre;
        pre++;
    }
    uint32_t suf = 0;
    while (suf < na - pre && suf < nb - pre && a[na - 1 - suf] == b[nb - 1 - suf]) {
        ma[na - 1 - suf] = (int32_t)(nb - 1 - suf);
        mb[nb - 1 - suf] = (int32_t)(na - 1 - suf);
        suf++;
    }
    uint32_t m = na - pre - suf, n = nb - pre - suf;
    if (m == 0 || n == 0) {
        return;
    }
    if ((uint64_t)(m + 1) * (uint64_t)(n + 1) > (depth >= LCS_EXACT ? LCS_CELLS_MAX : LCS_ANCHOR_CELLS) &&
        depth % LCS_EXACT < LCS_ANCHOR_DEPTH && lcs_anchor(lw, a + pre, m, b + pre, n, ma + pre, mb + pre, depth)) {
        for (uint32_t i = pre; i < pre + m; i++) {
            if (ma[i] >= 0) {
                ma[i] += (int32_t)pre;
            }
        }
        for (uint32_t j = pre; j < pre + n; j++) {
            if (mb[j] >= 0) {
                mb[j] += (int32_t)pre;
            }
        }
        return;
    }
    if ((uint64_t)(m + 1) * (uint64_t)(n + 1) > LCS_CELLS_MAX) {
        return;
    }
    /* t[i][j]: the common subsequence length of a[pre + i ..) and b[pre + j ..); at most min(m, n) <= 1024. */
    uint32_t w = n + 1;
    size_t cells = (size_t)(m + 1) * w;
    embi_vec_reserve(&lw->dp, (uint32_t)cells);
    uint16_t *t = lw->dp.data;
    memset(t, 0, cells * sizeof *t);
    for (uint32_t i = m; i-- > 0;) {
        for (uint32_t j = n; j-- > 0;) {
            if (a[pre + i] == b[pre + j]) {
                t[(size_t)i * w + j] = (uint16_t)(t[(size_t)(i + 1) * w + j + 1] + 1);
            } else {
                uint16_t x = t[(size_t)(i + 1) * w + j], y = t[(size_t)i * w + j + 1];
                t[(size_t)i * w + j] = x > y ? x : y;
            }
        }
    }
    uint32_t i = 0, j = 0;
    while (i < m && j < n) {
        if (a[pre + i] == b[pre + j]) {
            ma[pre + i] = (int32_t)(pre + j);
            mb[pre + j] = (int32_t)(pre + i);
            i++;
            j++;
        } else if (t[(size_t)(i + 1) * w + j] >= t[(size_t)i * w + j + 1]) {
            i++;
        } else {
            j++;
        }
    }
}

/* Damages the bounds of an item that has no counterpart in the other list. A layer marker damages the whole group it
 * opens or closes. */
static void add_unmatched(dctx *c, dtab *t, uint32_t i)
{
    if (is_layer(&t->d->items.data[i])) {
        add_layer(c, t, i);
    } else {
        add_item(c, t, i);
    }
}

static void lcs_match(dscratch *sc, const uint64_t *a, uint32_t na, const uint64_t *b, uint32_t nb, int32_t *ma, int32_t *mb)
{
    /* The exact damage (the check of a patch against the full diff) needs a longest match; the normal damage may anchor. */
    lcs_match_d(&sc->lcs, a, na, b, nb, ma, mb, sc->exact ? LCS_EXACT : 0u);
}

/* Two fills, of the old list and of the new one, that differ in where they are only: the same color. What a fill draws at a
 * pixel is its color times the coverage of its own box and of each clip of its chain there, and the coverage of a box (with
 * its rounded corners) changes only near its edges. So a fill that keeps its place among the matched items around it changes
 * only the pixels near the edges that moved, of its box or of one of its clips, which are what it damages (fill_delta), not
 * both its boxes. */
enum { FILL_PARTS_MAX = 16 };
typedef struct fill_part {
    float r[4];  /* x0, y0, x1, y1, canvas px */
    float er[4]; /* per edge (x0, y0, x1, y1): the larger radius of its two corners, canvas px */
    float corner[6]; /* the radius of each corner (tl, tr, br, bl) in its own space, and the x and y scale of the space */
} fill_part;
typedef struct fill_shape {
    fill_part p[FILL_PARTS_MAX]; /* the fill's box, then its clips from the fill out */
    uint32_t n;
    float eff[4]; /* what they leave: the box of the pixels the fill may draw */
    bool own[4];  /* that side of eff is the fill's own edge, not a clip's (its fringe goes beyond: a clip cuts) */
} fill_shape;

static void part_of(fill_part *p, const float m[6], const float r[4], const float rad[4])
{
    map_bbox(m, r, p->r);
    const float s = fmaxf(fabsf(m[0]), fabsf(m[3]));
    p->er[0] = s * fmaxf(rad[0], rad[3]);
    p->er[1] = s * fmaxf(rad[0], rad[1]);
    p->er[2] = s * fmaxf(rad[1], rad[2]);
    p->er[3] = s * fmaxf(rad[2], rad[3]);
    memcpy(p->corner, rad, 4 * sizeof(float));
    p->corner[4] = m[0];
    p->corner[5] = m[3];
}

/* The shape of fill it of t's list as fill_delta compares it: its box and the boxes of its clips, all axis-aligned (matrices
 * that only scale and translate). False when it is not such a shape, or draws nothing. */
static bool fill_shape_of(dtab *t, const embi_ditem *it, fill_shape *s)
{
    const embi_dl *d = t->d;
    const float *m = xform_m(d, it->xform);
    if (m[1] != 0.0f || m[2] != 0.0f) {
        return false;
    }
    const float r[4] = {it->rect[0], it->rect[1], it->rect[0] + it->rect[2], it->rect[1] + it->rect[3]};
    part_of(&s->p[0], m, r, it->radii);
    s->n = 1;
    memcpy(s->eff, s->p[0].r, sizeof s->eff);
    for (uint32_t c = it->clip; c != 0 && c < d->clips.len; c = d->clips.data[c].parent) {
        const embi_dclip *k = &d->clips.data[c];
        const float *km = xform_m(d, k->xform);
        if (s->n == FILL_PARTS_MAX || km[1] != 0.0f || km[2] != 0.0f) {
            return false;
        }
        for (int q = 0; q < 4; q++) {
            if (!(k->radii[q] >= 0.0f)) {
                return false;
            }
        }
        const float kr[4] = {k->rect[0], k->rect[1], k->rect[0] + k->rect[2], k->rect[1] + k->rect[3]};
        fill_part *p = &s->p[s->n++];
        part_of(p, km, kr, k->radii);
        s->eff[0] = fmaxf(s->eff[0], p->r[0]);
        s->eff[1] = fmaxf(s->eff[1], p->r[1]);
        s->eff[2] = fminf(s->eff[2], p->r[2]);
        s->eff[3] = fminf(s->eff[3], p->r[3]);
    }
    for (int e = 0; e < 4; e++) {
        if (!isfinite(s->eff[e])) {
            return false;
        }
        bool own = true;
        for (uint32_t k = 1; k < s->n && own; k++) {
            own = e < 2 ? s->p[k].r[e] < s->p[0].r[e] : s->p[k].r[e] > s->p[0].r[e];
        }
        s->own[e] = own;
    }
    return s->eff[2] > s->eff[0] && s->eff[3] > s->eff[1];
}

/* Whether fill a of tp's list and fill b of tc's list draw the same color with the same corners, in shapes of as many parts
 * that overlap; the shapes are made. */
static bool fill_pair(dtab *tp, const embi_ditem *a, dtab *tc, const embi_ditem *b, fill_shape *sa, fill_shape *sb)
{
    static_assert(offsetof(embi_ditem, clip) < offsetof(embi_ditem, rect), "the references come before the rect");
    const size_t r1 = offsetof(embi_ditem, rect) + sizeof a->rect;
    const unsigned char *pa = (const unsigned char *)a, *pb = (const unsigned char *)b;
    if (a->kind != EMBI_DI_FILL || b->kind != EMBI_DI_FILL || memcmp(pa, pb, offsetof(embi_ditem, styles) + sizeof a->styles) != 0 ||
        memcmp(pa + r1, pb + r1, sizeof(embi_ditem) - r1) != 0) {
        return false;
    }
    if (!fill_shape_of(tp, a, sa) || !fill_shape_of(tc, b, sb) || sa->n != sb->n) {
        return false;
    }
    for (uint32_t k = 0; k < sa->n; k++) {
        if (memcmp(sa->p[k].corner, sb->p[k].corner, sizeof sa->p[k].corner) != 0) { /* each corner, not the edges' */
            return false;
        }
    }
    return sa->eff[0] < sb->eff[2] && sb->eff[0] < sa->eff[2] && sa->eff[1] < sb->eff[3] && sb->eff[1] < sa->eff[3];
}

/* Damages what changed between the paired fills a (shape sa) and b (sb): for each part (the box, each clip) and each of its
 * edges that moved, the strip between the edge's two places, as deep as the radius of the corners on that edge (a rounded
 * corner follows its two edges), across what the two shapes leave, with the margin of the antialiased fringe. A pixel away from
 * those strips has the same coverage of every part before and after, so the same color. Each strip is cut to the box of each
 * shape (grown by the fringe where the edge is the fill's own), where that shape may draw. */
static void fill_delta(dctx *c, const dtab *tp, const fill_shape *sa, const fill_shape *sb)
{
    const float pad = tp->fringe;
    float ua[4], ub[4];
    for (int e = 0; e < 4; e++) {
        const float g = e < 2 ? -pad : pad;
        ua[e] = sa->eff[e] + (sa->own[e] ? g : 0.0f);
        ub[e] = sb->eff[e] + (sb->own[e] ? g : 0.0f);
    }
    for (uint32_t k = 0; k < sa->n; k++) {
        const float *ra = sa->p[k].r, *rb = sb->p[k].r, *er = sa->p[k].er;
        for (int e = 0; e < 4; e++) {
            if (ra[e] == rb[e]) {
                continue;
            }
            float lo = fminf(ra[e], rb[e]), hi = fmaxf(ra[e], rb[e]);
            if (e < 2) {
                hi += er[e];
            } else {
                lo -= er[e];
            }
            /* the strip, where either shape may draw */
            const bool vertical = e % 2 == 0; /* an x edge: the strip runs down */
            for (int side = 0; side < 2; side++) {
                const float *u = side == 0 ? ua : ub;
                const float s[4] = {vertical ? lo - pad : u[0], vertical ? u[1] : lo - pad, vertical ? hi + pad : u[2],
                                    vertical ? u[3] : hi + pad};
                push_rect(c, fmaxf(s[0], u[0]), fmaxf(s[1], u[1]), fminf(s[2], u[2]), fminf(s[3], u[3]));
            }
        }
    }
}

/* Damages one stretch of unmatched items between two matched ones: sa[0, na) of the old list and sb[0, nb) of the new one. A
 * fill of one side paired with a fill of the other (fill_pair, in order, each of the new side's fills once) damages what
 * changed between the two (fill_delta) when the pairs keep their order; the other items damage their bounds. Both fills keep their place among the matched
 * items around them, and the unmatched items between them are damaged whole. */
static void diff_gap(dctx *c, dscratch *sc, dtab *tp, const uint32_t *sa, uint32_t na, dtab *tc, const uint32_t *sb, uint32_t nb)
{
    /* the new side's fills by their paint (kind, color, corners and the rest but where they are), each one's next in a bucket */
    uint32_t nf = 0;
    for (uint32_t k = 0; k < nb; k++) {
        nf += tc->d->items.data[sb[k]].kind == EMBI_DI_FILL;
    }
    uint32_t cap = 0;
    bool any_a = false;
    for (uint32_t i = 0; i < na && !any_a; i++) {
        any_a = tp->d->items.data[sa[i]].kind == EMBI_DI_FILL;
    }
    if (nf > 0 && any_a) {
        cap = 8;
        while (cap < 2u * nf) {
            cap *= 2u;
        }
        embi_vec_reserve(&sc->head, cap);
        sc->head.len = cap;
        for (uint32_t q = 0; q < cap; q++) {
            sc->head.data[q] = UINT32_MAX;
        }
        embi_vec_reserve(&sc->next, nb);
        sc->next.len = nb;
        for (uint32_t k = nb; k-- > 0;) {
            const embi_ditem *b = &tc->d->items.data[sb[k]];
            sc->next.data[k] = UINT32_MAX;
            if (b->kind == EMBI_DI_FILL) {
                const uint32_t q = (uint32_t)(b->colors[0] * 0x9E3779B1u) & (cap - 1u);
                sc->next.data[k] = sc->head.data[q]; /* in order: the bucket's first is the earliest */
                sc->head.data[q] = k;
            }
        }
    }
    /* each old fill's partner, in order */
    if (cap > 0) {
        embi_vec_reserve(&sc->pk, na);
        sc->pk.len = na;
    }
    for (uint32_t i = 0; i < na; i++) {
        const embi_ditem *a = &tp->d->items.data[sa[i]];
        bool done = false;
        if (cap > 0) {
            sc->pk.data[i] = UINT32_MAX;
        }
        if (cap > 0 && a->kind == EMBI_DI_FILL) {
            const uint32_t q = (uint32_t)(a->colors[0] * 0x9E3779B1u) & (cap - 1u);
            uint32_t *link = &sc->head.data[q];
            for (uint32_t k = *link; k != UINT32_MAX; link = &sc->next.data[k], k = *link) {
                const embi_ditem *b = &tc->d->items.data[sb[k]];
                fill_shape fa, fb;
                if (fill_pair(tp, a, tc, b, &fa, &fb)) {
                    *link = sc->next.data[k]; /* paired: out of the bucket */
                    sc->next.data[k] = UINT32_MAX - 1u;
                    sc->pk.data[i] = k;
                    done = true;
                    break;
                }
            }
        }
        if (!done) {
            add_unmatched(c, tp, sa[i]);
        }
    }
    /* A pair keeps the strips only when it keeps its order among the other pairs: two fills that overlap and change their
     * order change the color of the overlap, which no edge strip holds. A pair whose partner comes before the partner of an
     * earlier pair, or after that of a later one, damages both boxes. */
    if (cap > 0) {
        embi_vec_reserve(&sc->pmin, na + 1u);
        sc->pmin.len = na + 1u;
        sc->pmin.data[na] = UINT32_MAX;
        for (uint32_t i = na; i-- > 0;) {
            const uint32_t k = sc->pk.data[i];
            sc->pmin.data[i] = k < sc->pmin.data[i + 1] ? k : sc->pmin.data[i + 1];
        }
        uint32_t pmax = 0;
        bool any = false;
        for (uint32_t i = 0; i < na; i++) {
            const uint32_t k = sc->pk.data[i];
            if (k == UINT32_MAX) {
                continue;
            }
            const bool ordered = (!any || pmax < k) && k < sc->pmin.data[i + 1];
            pmax = !any || k > pmax ? k : pmax;
            any = true;
            fill_shape fa, fb;
            if (ordered && fill_pair(tp, &tp->d->items.data[sa[i]], tc, &tc->d->items.data[sb[k]], &fa, &fb)) {
                fill_delta(c, tp, &fa, &fb);
            } else {
                add_unmatched(c, tp, sa[i]);
                add_unmatched(c, tc, sb[k]);
            }
        }
    }
    for (uint32_t k = 0; k < nb; k++) {
        if (cap == 0 || sc->next.data[k] != UINT32_MAX - 1u) {
            add_unmatched(c, tc, sb[k]);
        }
    }
}

/* Compares one pair of groups (the item indices sa of prev and sb of cur, in item order) by aligning their item hashes.
 * hp and hc are the per-item hashes of the two lists. */
static void diff_group(dctx *c, dscratch *sc, dtab *tp, const uint64_t *hp, const uint32_t *sa, uint32_t na, dtab *tc,
                       const uint64_t *hc, const uint32_t *sb, uint32_t nb)
{
    if (na == 0 && nb == 0) {
        return;
    }
    u64_fill(&sc->ha, na);
    u64_fill(&sc->hb, nb);
    i32_fill(&sc->ma, na);
    i32_fill(&sc->mb, nb);
    for (uint32_t j = 0; j < na; j++) {
        sc->ha.data[j] = hp[sa[j]];
    }
    for (uint32_t j = 0; j < nb; j++) {
        sc->hb.data[j] = hc[sb[j]];
    }
    lcs_match(sc, sc->ha.data, na, sc->hb.data, nb, sc->ma.data, sc->mb.data);
    /* the stretches of unmatched items between two matched ones (the match keeps the order of both sides) */
    uint32_t i = 0, j = 0, ua = 0, ub = 0;
    for (;;) {
        uint32_t i1 = i, j1 = j;
        while (i1 < na && sc->ma.data[i1] < 0) {
            i1++;
        }
        while (j1 < nb && sc->mb.data[j1] < 0) {
            j1++;
        }
        if (i1 > i || j1 > j) {
            /* (a side with no items may have no array: no offset from a null pointer) */
            diff_gap(c, sc, tp, i1 > i ? sa + i : sa, i1 - i, tc, j1 > j ? sb + j : sb, j1 - j);
            ua += i1 - i;
            ub += j1 - j;
        }
        if (i1 >= na || j1 >= nb) {
            /* the match is over on one side, so on both: what is left of the other is unmatched (none, for a valid match) */
            for (uint32_t k = i1; k < na; k++) {
                if (sc->ma.data[k] >= 0) {
                    continue;
                }
                add_unmatched(c, tp, sa[k]);
                ua++;
            }
            for (uint32_t k = j1; k < nb; k++) {
                if (sc->mb.data[k] >= 0) {
                    continue;
                }
                add_unmatched(c, tc, sb[k]);
                ub++;
            }
            break;
        }
        i = i1 + 1;
        j = j1 + 1;
    }
    c->out->changed += ua > ub ? ua : ub;
}

static int cmp_u64(const void *a, const void *b)
{
    const uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : (x > y ? 1 : 0);
}

/* The size of the multiset intersection of the sorted hashes a (na) and b (nb). */
static uint32_t common_count(const uint64_t *a, uint32_t na, const uint64_t *b, uint32_t nb)
{
    uint32_t i = 0, j = 0, n = 0;
    while (i < na && j < nb) {
        if (a[i] == b[j]) {
            n++;
            i++;
            j++;
        } else if (a[i] < b[j]) {
            i++;
        } else {
            j++;
        }
    }
    return n;
}

/* Bounds of the pairing by content: the pairs scored, and the items of the run sorted. */
#define PAIR_CELLS_MAX 4096u
#define PAIR_ITEMS_MAX (1u << 16)

/* The rp groups of prev from gi and the rc groups of cur from gj paired by position and compared item by item; the ones over
 * are damaged whole. */
static void gap_by_position(dctx *c, dscratch *sc, const dgroups *gp, dtab *tp, const uint64_t *hp, uint32_t gi, uint32_t rp,
                            const dgroups *gc, dtab *tc, const uint64_t *hc, uint32_t gj, uint32_t rc)
{
    const uint32_t both = rp < rc ? rp : rc;
    for (uint32_t k = 0; k < rp || k < rc; k++) {
        const uint32_t *s, *t;
        uint32_t n, m;
        if (k < both) {
            dgroup_seg(gp, gi + k, &s, &n);
            dgroup_seg(gc, gj + k, &t, &m);
            diff_group(c, sc, tp, hp, s, n, tc, hc, t, m);
        } else if (k < rp) {
            dgroup_seg(gp, gi + k, &s, &n);
            c->out->changed += n;
            add_group_all(c, tp, s, n);
        } else {
            dgroup_seg(gc, gj + k, &s, &n);
            c->out->changed += n;
            add_group_all(c, tc, s, n);
        }
    }
}

/* Exact damage: the rp groups of prev from gi and the rc groups of cur from gj (the contexts that differ between two anchors)
 * are paired in order by the items they share, the most in all (a weighted common subsequence), and the pairs compared item by
 * item; the groups between two pairs are paired by position. Pairing them all by position damages what did not change when a
 * context came or went between them: the context after it is compared with the one before. False when the run is too large (the
 * caller pairs them by position). */
static bool pair_by_content(dctx *c, dscratch *sc, const dgroups *gp, dtab *tp, const uint64_t *hp, uint32_t gi,
                            uint32_t rp, const dgroups *gc, dtab *tc, const uint64_t *hc, uint32_t gj, uint32_t rc)
{
    const uint32_t ia = gp->start.data[gi], ib = gc->start.data[gj];
    const uint32_t na = gp->start.data[gi + rp] - ia, nb = gc->start.data[gj + rc] - ib;
    if ((uint64_t)rp * rc > PAIR_CELLS_MAX || (uint64_t)na + nb > PAIR_ITEMS_MAX) {
        return false;
    }
    const size_t w = (size_t)rc + 1u;
    const size_t bytes = (size_t)(na + nb) * sizeof(uint64_t) + ((size_t)rp * rc + (size_t)(rp + 1) * w) * sizeof(uint32_t);
    unsigned char *mem = embi_calloc(bytes, 1);
    if (mem == nullptr) {
        return false;
    }
    uint64_t *sa = (uint64_t *)mem, *sb = sa + na;
    uint32_t *score = (uint32_t *)(sb + nb), *best = score + (size_t)rp * rc;
    for (uint32_t k = 0; k < na; k++) {
        sa[k] = hp[gp->order.data[ia + k]];
    }
    for (uint32_t k = 0; k < nb; k++) {
        sb[k] = hc[gc->order.data[ib + k]];
    }
    for (uint32_t i = 0; i < rp; i++) {
        qsort(sa + gp->start.data[gi + i] - ia, gp->start.data[gi + i + 1] - gp->start.data[gi + i], sizeof *sa, cmp_u64);
    }
    for (uint32_t j = 0; j < rc; j++) {
        qsort(sb + gc->start.data[gj + j] - ib, gc->start.data[gj + j + 1] - gc->start.data[gj + j], sizeof *sb, cmp_u64);
    }
    for (uint32_t i = 0; i < rp; i++) {
        const uint64_t *x = sa + gp->start.data[gi + i] - ia;
        const uint32_t nx = gp->start.data[gi + i + 1] - gp->start.data[gi + i];
        for (uint32_t j = 0; j < rc; j++) {
            const uint64_t *y = sb + gc->start.data[gj + j] - ib;
            score[(size_t)i * rc + j] = common_count(x, nx, y, gc->start.data[gj + j + 1] - gc->start.data[gj + j]);
        }
    }
    /* best[i][j]: the most items shared by pairs of the groups from i and from j */
    for (uint32_t i = rp + 1; i-- > 0;) {
        for (uint32_t j = rc + 1; j-- > 0;) {
            uint32_t v = 0;
            if (i < rp && j < rc) {
                const uint32_t s = score[(size_t)i * rc + j];
                const uint32_t p = s > 0 ? s + best[(size_t)(i + 1) * w + j + 1] : 0;
                const uint32_t x = best[(size_t)(i + 1) * w + j], y = best[(size_t)i * w + j + 1];
                v = p > x ? p : x;
                v = v > y ? v : y;
            }
            best[(size_t)i * w + j] = v;
        }
    }
    /* the groups left between two pairs are paired by position, as without the pairing (diff_group finds what stayed the same
     * in them, a moved box's overlap with its old place for one); only the ones over are damaged whole */
    uint32_t i = 0, j = 0, pi = 0, pj = 0;
    for (;;) {
        bool pair = false;
        if (i < rp && j < rc) {
            const uint32_t sij = score[(size_t)i * rc + j];
            pair = sij > 0 && best[(size_t)i * w + j] == sij + best[(size_t)(i + 1) * w + j + 1];
        }
        const bool end = i >= rp && j >= rc;
        if (pair || end) {
            gap_by_position(c, sc, gp, tp, hp, gi + pi, i - pi, gc, tc, hc, gj + pj, j - pj);
            if (end) {
                break;
            }
            const uint32_t *s, *t;
            uint32_t n, m;
            dgroup_seg(gp, gi + i, &s, &n);
            dgroup_seg(gc, gj + j, &t, &m);
            diff_group(c, sc, tp, hp, s, n, tc, hc, t, m);
            pi = ++i;
            pj = ++j;
        } else if (j >= rc || (i < rp && best[(size_t)(i + 1) * w + j] >= best[(size_t)i * w + j + 1])) {
            i++;
        } else {
            j++;
        }
    }
    embi_free(mem, bytes);
    return true;
}

static void list_hashes(dtab *t, u64vec *h)
{
    u64_fill(h, t->d->items.len);
    for (uint32_t i = 0; i < t->d->items.len; i++) {
        h->data[i] = item_hash_fast(t, i);
    }
}

/* For the exact damage: the hash of each item also holds the chain of layers (groups with an effect) it is drawn in, and a
 * layer end hashes as its begin. The hash of a layer end holds the length of its group, so a group whose content grew or
 * shrank has an end that matches nothing, and the whole group would be damaged although only the items that came or went
 * changed pixels. With the chain in every hash, an item that moved into or out of a group still differs, and a group whose
 * effect changed still has an unmatched begin (which damages the whole group). */
static void exact_hashes(const embi_dl *d, u64vec *h)
{
    u64vec stack = {nullptr, 0, 0}; /* per open layer: the chain inside it, then the hash of its begin */
    uint64_t chain = 0x8EBC6AF09C88C6E3ull;
    for (uint32_t i = 0; i < d->items.len; i++) {
        const embi_ditem *it = &d->items.data[i];
        if (it->kind == EMBI_DI_LAYER_END && stack.len >= 2) {
            uint64_t begin = stack.data[stack.len - 1];
            stack.len -= 2;
            chain = stack.len >= 2 ? stack.data[stack.len - 2] : 0x8EBC6AF09C88C6E3ull;
            h->data[i] = embi_hash64(begin ^ 0x2545F4914F6CDD1Dull);
            continue;
        }
        h->data[i] = embi_hash64(h->data[i] ^ (chain + 0x9E3779B97F4A7C15ull + (h->data[i] << 6) + (h->data[i] >> 2)));
        if (it->kind == EMBI_DI_LAYER_BEGIN) {
            chain = embi_hash64(chain ^ h->data[i]);
            embi_vec_push(&stack, chain);
            embi_vec_push(&stack, h->data[i]);
        }
    }
    embi_vec_free(&stack);
}

static uint64_t group_signature(const uint64_t *h, const uint32_t *seg, uint32_t n)
{
    uint64_t sig = 0xC2B2AE3D27D4EB4Full ^ n;
    for (uint32_t j = 0; j < n; j++) {
        sig = embi_hash64(sig ^ (h[seg[j]] + 0x9E3779B97F4A7C15ull + (sig << 6) + (sig >> 2)));
    }
    return sig;
}

/* Whether two item arrays are equal field by field: the byte after styles[] is padding with no defined value, so it is
 * skipped (memcmp over the whole record would see differences that are not there). */
static bool items_equal(const embi_ditem *a, const embi_ditem *b, uint32_t n)
{
    const size_t pad = offsetof(embi_ditem, styles) + sizeof a->styles;
    static_assert(offsetof(embi_ditem, xform) > offsetof(embi_ditem, styles) + sizeof(((embi_ditem *)0)->styles),
                  "the padding byte after styles");
    for (uint32_t i = 0; i < n; i++) {
        const unsigned char *pa = (const unsigned char *)&a[i], *pb = (const unsigned char *)&b[i];
        if (memcmp(pa, pb, pad) != 0 ||
            memcmp(pa + offsetof(embi_ditem, xform), pb + offsetof(embi_ditem, xform),
                   sizeof(embi_ditem) - offsetof(embi_ditem, xform)) != 0) {
            return false;
        }
    }
    return true;
}

/* Whether two display lists hold the same items, clips, transforms, planes, stops and runs. The other records have no
 * padding, so they compare byte for byte. */
static bool lists_equal(const embi_dl *a, const embi_dl *b)
{
#define SAME(v, T) ((a)->v.len == (b)->v.len && ((a)->v.len == 0 || memcmp((a)->v.data, (b)->v.data, (a)->v.len * sizeof(T)) == 0))
    return a->items.len == b->items.len && items_equal(a->items.data, b->items.data, a->items.len) &&
           SAME(clips, embi_dclip) && SAME(xforms, embi_dxform) && SAME(planes, embi_dplane) && SAME(stops, embi_dstop) &&
           SAME(runs, const void *) && a->urltext.len == b->urltext.len &&
           (a->urltext.len == 0 || memcmp(a->urltext.data, b->urltext.data, a->urltext.len) == 0);
#undef SAME
}

void embi_damage_set_full(embi_damage *out, uint32_t view_w, uint32_t view_h, uint32_t changed)
{
    out->rects.len = 0;
    out->hash_valid = false;
    out->changed = changed;
    out->area = (uint64_t)view_w * (uint64_t)view_h;
    out->full = out->area > 0;
    out->any = out->area > 0;
}

void embi_damage_set_page_rects(embi_damage *out, const float (*r)[4], uint32_t n, float scale, uint32_t view_w, uint32_t view_h)
{
    out->rects.len = 0;
    out->hash_valid = false;
    out->changed = n;
    out->full = false;
    out->any = false;
    out->area = 0;
    dctx c = {out, scale, (int32_t)view_w, (int32_t)view_h, false};
    for (uint32_t i = 0; i < n; i++) {
        push_rect(&c, r[i][0] - 1.0f / scale, r[i][1] - 1.0f / scale, r[i][2] + 1.0f / scale, r[i][3] + 1.0f / scale);
    }
    finish(out, (int32_t)view_w, (int32_t)view_h, false);
}

void embi_damage_init(embi_damage *d)
{
    memset(d, 0, sizeof *d);
}

static void dscratch_free(dscratch *sc)
{
    embi_vec_free(&sc->ha);
    embi_vec_free(&sc->hb);
    embi_vec_free(&sc->sp);
    embi_vec_free(&sc->sc);
    embi_vec_free(&sc->ma);
    embi_vec_free(&sc->mb);
    embi_vec_free(&sc->cp);
    embi_vec_free(&sc->cc);
    embi_vec_free(&sc->head);
    embi_vec_free(&sc->next);
    embi_vec_free(&sc->pk);
    embi_vec_free(&sc->pmin);
    embi_vec_free(&sc->lcs.ht);
    embi_vec_free(&sc->lcs.dp);
    embi_vec_free(&sc->lcs.pairs);
}

void embi_damage_free(embi_damage *d)
{
    if (d->scratch != nullptr) {
        struct embi_damage_scratch *w = d->scratch;
        dgroups_free(&w->gp);
        dgroups_free(&w->gc);
        dscratch_free(&w->sc);
        dtab_free(&w->tp);
        dtab_free(&w->tc);
        embi_vec_free(&w->h);
        embi_vec_free(&w->mate);
        embi_vec_free(&w->iota);
        embi_vec_free(&w->ceq);
        embi_vec_free(&w->cne);
        embi_free(w, sizeof *w);
        d->scratch = nullptr;
    }
    embi_vec_free(&d->rects);
    embi_vec_free(&d->item_hash);
    d->hash_valid = false;
    d->full = false;
    d->any = false;
    d->area = 0;
    d->changed = 0;
}

/* ------------------------------------------------------------------ the runs a build copied (embi_damage_compute_hinted) */

static_assert(offsetof(embi_dclip, radii) == offsetof(embi_dclip, rect) + sizeof(((embi_dclip *)0)->rect),
              "a clip's rect and radii are compared as one");

/* Whether clip chain pc of p and clip chain cc of c are the same rounded rects in the same matrices, out to the root. w->ceq
 * and w->cne remember per clip of c the clip of p (+ 1) its chain was last found the same as, or not the same as. */
static bool hint_clips_same(struct embi_damage_scratch *w, const embi_dl *p, uint32_t pc, const embi_dl *c, uint32_t cc,
                            uint32_t depth)
{
    if (pc == 0 || cc == 0) {
        return pc == cc;
    }
    if (pc >= p->clips.len || cc >= c->clips.len || depth >= 64u) {
        return false;
    }
    if (w->ceq.data[cc] == pc + 1u) {
        return true;
    }
    if (w->cne.data[cc] == pc + 1u) {
        return false;
    }
    const embi_dclip *x = &p->clips.data[pc], *y = &c->clips.data[cc];
    const bool same = memcmp(x->rect, y->rect, sizeof x->rect + sizeof x->radii) == 0 &&
                      memcmp(xform_m(p, x->xform), xform_m(c, y->xform), sizeof k_identity) == 0 &&
                      hint_clips_same(w, p, x->parent, c, y->parent, depth + 1u);
    if (same) {
        w->ceq.data[cc] = pc + 1u;
    } else {
        w->cne.data[cc] = pc + 1u;
    }
    return same;
}

/* Whether the n stops at a of p and the n stops at b of c are there and the same (m stops at b: no stop is the same as none). */
static bool hint_stops_same(const embi_dl *p, uint32_t a, uint32_t n, const embi_dl *c, uint32_t b, uint32_t m)
{
    if (n != m) {
        return false;
    }
    if (n == 0) {
        return true;
    }
    return a <= p->stops.len && n <= p->stops.len - a && b <= c->stops.len && n <= c->stops.len - b &&
           memcmp(&p->stops.data[a], &c->stops.data[b], (size_t)n * sizeof *p->stops.data) == 0;
}

/* Whether the clip chains pc of tp's list and cc of tc's list cut an item with the box u (cut_hash: its mapped box grown by its
 * margin and a device px) alike: out from the item, level by level, the same clip, or two clips neither of which cuts u. Then
 * the item has the same cut_hash in both lists. */
static bool hint_cuts_same(struct embi_damage_scratch *w, dtab *tp, uint32_t pc, dtab *tc, uint32_t cc, const float u[4])
{
    const embi_dl *p = tp->d, *c = tc->d;
    for (uint32_t depth = 0; depth < 64u; depth++) {
        if (pc == 0 || cc == 0) {
            return pc == cc;
        }
        if (pc >= p->clips.len || cc >= c->clips.len) {
            return false;
        }
        if (w->ceq.data[cc] == pc + 1u) {
            return true; /* the rest of the chains is the same */
        }
        const embi_dclip *x = &p->clips.data[pc], *y = &c->clips.data[cc];
        if (memcmp(x->rect, y->rect, sizeof x->rect + sizeof x->radii) != 0 ||
            memcmp(xform_m(p, x->xform), xform_m(c, y->xform), sizeof k_identity) != 0) {
            if (clip_cuts(p, pc, clip_of(tp, pc), u) || clip_cuts(c, cc, clip_of(tc, cc), u)) {
                return false;
            }
        }
        pc = x->parent;
        cc = y->parent;
    }
    return false;
}

/* Whether item pi of p and item ci of c have the same hash for what they are, without hashing them (item_hash_fast): the same
 * record but for the table indices, the same matrix, the same clip chain or one that cuts the item alike (hint_cuts_same), and
 * the same entries of the tables they name. The kinds whose hash reads the shadow, filter or clip path tables
 * (embi_layer_item_hash) are not compared. */
static bool hint_pair_same(struct embi_damage_scratch *w, dtab *tp, uint32_t pi, dtab *tc, uint32_t ci)
{
    const embi_dl *p = tp->d, *c = tc->d;
    const embi_ditem *a = &p->items.data[pi], *b = &c->items.data[ci];
    const size_t head = offsetof(embi_ditem, styles) + sizeof a->styles; /* then the padding byte, the transform and the clip */
    const size_t r0 = offsetof(embi_ditem, rect), r1 = offsetof(embi_ditem, aux), f0 = offsetof(embi_ditem, f);
    static_assert(offsetof(embi_ditem, xform) >= offsetof(embi_ditem, styles) + sizeof(((embi_ditem *)0)->styles) &&
                      offsetof(embi_ditem, clip) < offsetof(embi_ditem, rect) &&
                      offsetof(embi_ditem, aux3) < offsetof(embi_ditem, f),
                  "the fields compared and the ones that are table indices");
    const unsigned char *pa = (const unsigned char *)a, *pb = (const unsigned char *)b;
    if (memcmp(pa, pb, head) != 0 || memcmp(pa + r0, pb + r0, r1 - r0) != 0 || memcmp(pa + f0, pb + f0, sizeof *a - f0) != 0) {
        return false;
    }
    switch (a->kind) {
    case EMBI_DI_SHADOW:
    case EMBI_DI_BACKDROP:
        return false;
    case EMBI_DI_LAYER_BEGIN:
        if (a->aux3 > 0 || a->sub == EMBI_LS_COMPOSITE) {
            return false;
        }
        break;
    case EMBI_DI_LAYER_END:
        if ((int64_t)a->aux - (int64_t)pi != (int64_t)b->aux - (int64_t)ci) {
            return false;
        }
        break;
    case EMBI_DI_IMAGE: {
        const embi_str u = embi_dl_url(p, a->aux), v = embi_dl_url(c, b->aux);
        if (a->aux2 != b->aux2 || u.len != v.len || (u.len > 0 && memcmp(u.ptr, v.ptr, u.len) != 0)) {
            return false;
        }
        break;
    }
    case EMBI_DI_PATH:
        if (a->aux >= p->paths.len || b->aux >= c->paths.len || p->paths.data[a->aux].hash != c->paths.data[b->aux].hash ||
            !hint_stops_same(p, a->aux2, a->aux3, c, b->aux2, b->aux3)) {
            return false;
        }
        break;
    case EMBI_DI_GRADIENT:
        if (!hint_stops_same(p, a->aux, a->aux2, c, b->aux, b->aux2)) {
            return false;
        }
        break;
    default:
        break;
    }
    if (memcmp(xform_m(p, a->xform), xform_m(c, b->xform), sizeof k_identity) != 0) {
        return false;
    }
    if (hint_clips_same(w, p, a->clip, c, b->clip, 0)) {
        return true;
    }
    /* the chains differ (a scroller or panel resized around the item): the same where they cut it */
    if (!embi_layer_drawable(b->kind) || !(b->rect[2] > 0.0f) || !(b->rect[3] > 0.0f)) {
        return false; /* every clip is in its hash */
    }
    const float r[4] = {b->rect[0], b->rect[1], b->rect[0] + b->rect[2], b->rect[1] + b->rect[3]};
    float u[4];
    map_bbox(xform_m(c, b->xform), r, u);
    const float pad = item_pad_t(tc, b) + tc->fringe;
    u[0] -= pad;
    u[1] -= pad;
    u[2] += pad;
    u[3] += pad;
    return hint_cuts_same(w, tp, a->clip, tc, b->clip, u);
}

/* The compare of embi_damage_compute_hinted: hashes cur into hc (an item of a run that is the same as its old item takes that
 * item's hash, hp), matches the items of the runs with the old ones, and compares each stretch between two matches as a pair of
 * groups (diff_group), which aligns what is in it by hash. */
static void hint_diff(dctx *c, struct embi_damage_scratch *w, dtab *tp, const uint64_t *hp, dtab *tc, u64vec *hc,
                      const embi_damage_run *runs, uint32_t nruns)
{
    const embi_dl *p = tp->d, *d = tc->d;
    const uint32_t np = p->items.len, nc = d->items.len;
    u64_fill(hc, nc);
    i32_fill(&w->mate, nc);
    const uint32_t ncl = d->clips.len;
    embi_vec_reserve(&w->ceq, ncl);
    embi_vec_reserve(&w->cne, ncl);
    if (ncl > 0) {
        memset(w->ceq.data, 0, (size_t)ncl * sizeof *w->ceq.data);
        memset(w->cne.data, 0, (size_t)ncl * sizeof *w->cne.data);
    }
    w->ceq.len = w->cne.len = ncl;
    uint32_t ci = 0, nextp = 0;
    for (uint32_t r = 0; r <= nruns; r++) {
        uint32_t c0 = nc, p0 = nextp, n = 0;
        if (r < nruns) {
            c0 = runs[r].c0;
            p0 = runs[r].p0;
            n = runs[r].n;
            if (c0 < ci || p0 < nextp || c0 > nc || n > nc - c0 || p0 > np || n > np - p0) {
                continue; /* it crosses a run taken, or leaves a list */
            }
        }
        for (; ci < c0; ci++) {
            hc->data[ci] = item_hash_fast(tc, ci);
        }
        for (uint32_t k = 0; k < n; k++, ci++) {
            const uint32_t pi = p0 + k;
            if (hint_pair_same(w, tp, pi, tc, ci)) {
                hc->data[ci] = hp[pi];
                w->mate.data[ci] = (int32_t)pi;
                c->out->hinted++;
            } else {
                hc->data[ci] = item_hash_fast(tc, ci);
                if (hc->data[ci] == hp[pi]) {
                    w->mate.data[ci] = (int32_t)pi;
                }
            }
        }
        nextp = p0 + n;
    }
    const uint32_t most = np > nc ? np : nc;
    if (w->iota.len < most) {
        embi_vec_reserve(&w->iota, most);
        for (uint32_t k = w->iota.len; k < most; k++) {
            w->iota.data[k] = k;
        }
        w->iota.len = most;
    }
    w->sc.exact = false;
    uint32_t pa = 0, ca = 0;
    for (uint32_t i = 0; i <= nc; i++) {
        if (i < nc && w->mate.data[i] < 0) {
            continue;
        }
        const uint32_t pe = i < nc ? (uint32_t)w->mate.data[i] : np;
        if (pe > pa || i > ca) {
            diff_group(c, &w->sc, tp, hp, pe > pa ? w->iota.data + pa : nullptr, pe - pa, tc, hc->data,
                       i > ca ? w->iota.data + ca : nullptr, i - ca);
        }
        pa = pe + 1u;
        ca = i + 1u;
    }
}

static void damage_compute(embi_damage *out, const embi_dl *prev, const embi_dl *cur, float scale, uint32_t view_w,
                           uint32_t view_h, bool force_full, bool exact, bool kept,
                           const embi_damage_run *runs, uint32_t nruns)
{
    out->rects.len = 0;
    out->changed = 0;
    out->hinted = 0;
    out->full = false;
    out->any = false;
    out->area = 0;
    const bool had_hashes = out->hash_valid && !exact && kept; /* the hashes of prev from the last compare */
    out->hash_valid = false;
    int32_t vw = (int32_t)view_w, vh = (int32_t)view_h;
    uint64_t view_area = (uint64_t)view_w * (uint64_t)view_h;
    if (!force_full && prev != nullptr && (cur->planes.len > 0 || prev->planes.len > 0)) {
        /* A 3D plane (R3c) holds items in its own space, so their bounds say nothing about the pixels they change: a list
         * with planes is compared whole, and any difference is a full redraw. */
        if (!lists_equal(prev, cur)) {
            force_full = true;
        } else {
            return;
        }
    }
    if (force_full || prev == nullptr) {
        out->full = true;
        out->any = view_area > 0;
        out->area = view_area;
        return;
    }
    dctx c = {out, scale, vw, vh, !exact};
    if (out->scratch == nullptr) {
        out->scratch = embi_calloc(1, sizeof *out->scratch);
    }
    struct embi_damage_scratch *w = out->scratch;
    const bool hinted = runs != nullptr && !exact && had_hashes && out->item_hash.len == prev->items.len;
    dgroups *gpp = &w->gp, *gcp = &w->gc;
    if (!hinted) {
        dgroups_build(gpp, prev);
        dgroups_build(gcp, cur);
    }
    dscratch *scp = &w->sc;
    scp->exact = exact;
    dtab *tp = &w->tp, *tc = &w->tc;
    dtab_begin(tp, prev, scale);
    dtab_begin(tc, cur, scale);
    /* hp: the hashes of prev (kept from the last compare, or made into the scratch); hc: those of cur, made into the vector the
     * damage keeps for the next compare */
    u64vec hp, hc = out->item_hash;
    out->item_hash = (u64vec){nullptr, 0, 0};
    const bool reuse = had_hashes && hc.len == prev->items.len;
    if (reuse) {
        hp = hc;
        hc = w->h;
    } else {
        list_hashes(tp, &w->h);
        hp = w->h;
    }
    if (hinted) {
        hint_diff(&c, w, tp, hp.data, tc, &hc, runs, nruns);
    } else {
        list_hashes(tc, &hc);
    }
    if (exact) {
        exact_hashes(prev, &hp);
        exact_hashes(cur, &hc);
    }
    /* The stacking contexts are aligned by their content signature first: inserting or removing one context shifts the
     * indices of the rest, which must not damage them. Contexts that differ between two anchors are paired by position
     * and compared item by item (items aligned by hash too); the leftovers are damaged whole. The last group of each
     * list (the items no context covers) pairs with its counterpart. */
    if (!hinted) {
        const dgroups gp = *gpp, gc = *gcp;
        dscratch sc = *scp;
        uint32_t np = gp.groups - 1, nc = gc.groups - 1;
        u64_fill(&sc.sp, np);
        u64_fill(&sc.sc, nc);
        i32_fill(&sc.cp, np);
        i32_fill(&sc.cc, nc);
        for (uint32_t k = 0; k < np; k++) {
            const uint32_t *seg;
            uint32_t n;
            dgroup_seg(&gp, k, &seg, &n);
            sc.sp.data[k] = group_signature(hp.data, seg, n);
        }
        for (uint32_t k = 0; k < nc; k++) {
            const uint32_t *seg;
            uint32_t n;
            dgroup_seg(&gc, k, &seg, &n);
            sc.sc.data[k] = group_signature(hc.data, seg, n);
        }
        lcs_match(&sc, sc.sp.data, np, sc.sc.data, nc, sc.cp.data, sc.cc.data);
        uint32_t i = 0, j = 0;
        while (i < np || j < nc) {
            uint32_t i0 = i, j0 = j;
            while (i < np && sc.cp.data[i] < 0) {
                i++;
            }
            while (j < nc && sc.cc.data[j] < 0) {
                j++;
            }
            uint32_t rp = i - i0, rc = j - j0;
            if (exact && rp > 0 && rc > 0 && pair_by_content(&c, &sc, &gp, tp, hp.data, i0, rp, &gc, tc, hc.data, j0, rc)) {
                rp = rc = 0; /* all compared */
            }
            uint32_t both = rp < rc ? rp : rc;
            for (uint32_t k = 0; k < both; k++) {
                const uint32_t *sa, *sb;
                uint32_t na, nb;
                dgroup_seg(&gp, i0 + k, &sa, &na);
                dgroup_seg(&gc, j0 + k, &sb, &nb);
                diff_group(&c, &sc, tp, hp.data, sa, na, tc, hc.data, sb, nb);
            }
            for (uint32_t k = both; k < rp; k++) {
                const uint32_t *sa;
                uint32_t na;
                dgroup_seg(&gp, i0 + k, &sa, &na);
                out->changed += na;
                add_group_all(&c, tp, sa, na);
            }
            for (uint32_t k = both; k < rc; k++) {
                const uint32_t *sb;
                uint32_t nb;
                dgroup_seg(&gc, j0 + k, &sb, &nb);
                out->changed += nb;
                add_group_all(&c, tc, sb, nb);
            }
            if (i < np && j < nc) { /* an anchor: two identical contexts */
                i++;
                j++;
            } else if (i == i0 && j == j0) {
                break;
            }
        }
        const uint32_t *sa, *sb;
        uint32_t na, nb;
        dgroup_seg(&gp, np, &sa, &na);
        dgroup_seg(&gc, nc, &sb, &nb);
        diff_group(&c, &sc, tp, hp.data, sa, na, tc, hc.data, sb, nb);
        *scp = sc; /* the vectors it grew */
    }
    /* a large match table is not kept between computes (the hinted compare grows it too, in its gaps) */
    if (scp->lcs.dp.cap > 32768u) {
        embi_vec_free(&scp->lcs.dp);
    }
    if (scp->lcs.ht.cap > 8192u) {
        embi_vec_free(&scp->lcs.ht);
    }
    if (scp->lcs.pairs.cap > 16384u) {
        embi_vec_free(&scp->lcs.pairs);
    }
    /* the hashes of cur are those of the next compare's prev (exact hashes are not: they hold the chain of layers); the vector
     * of prev's goes back to the scratch */
    if (reuse) {
        w->h = hp;
    }
    out->item_hash = hc;
    out->hash_valid = !exact && kept;
    finish(out, vw, vh, exact);
    /* Filters and backdrop filters (R3a) read pixels beyond the item that changed (a blur spreads, a backdrop depends on
     * everything under it), so any change on a page that has them redraws the whole view. Pages without them are
     * unaffected. */
    if (out->any && !out->full && (prev->fx_items > 0 || cur->fx_items > 0)) {
        out->full = true;
        out->rects.len = 0;
        out->area = view_area;
    }
}

void embi_damage_compute(embi_damage *out, const embi_dl *prev, const embi_dl *cur, float scale, uint32_t view_w,
                         uint32_t view_h, bool force_full)
{
    damage_compute(out, prev, cur, scale, view_w, view_h, force_full, false, false, nullptr, 0);
}

void embi_damage_compute_kept(embi_damage *out, const embi_dl *prev, const embi_dl *cur, float scale, uint32_t view_w,
                              uint32_t view_h, bool force_full)
{
    damage_compute(out, prev, cur, scale, view_w, view_h, force_full, false, true, nullptr, 0);
}

void embi_damage_compute_hinted(embi_damage *out, const embi_dl *prev, const embi_dl *cur, float scale, uint32_t view_w,
                                uint32_t view_h, bool force_full, const embi_damage_run *runs, uint32_t nruns)
{
    damage_compute(out, prev, cur, scale, view_w, view_h, force_full, false, true, runs, nruns);
}

void embi_damage_compute_exact(embi_damage *out, const embi_dl *prev, const embi_dl *cur, float scale, uint32_t view_w,
                               uint32_t view_h)
{
    damage_compute(out, prev, cur, scale, view_w, view_h, false, true, false, nullptr, 0);
}

void embi_damage_add_images(embi_damage *d, const embi_dl *cur, float scale, uint32_t view_w, uint32_t view_h,
                            bool (*match)(void *user, embi_str url), void *user)
{
    if (d->full || cur == nullptr || match == nullptr) {
        return;
    }
    dctx c = {d, scale, (int32_t)view_w, (int32_t)view_h, false};
    uint32_t before = d->rects.len;
    dtab t;
    memset(&t, 0, sizeof t);
    for (uint32_t i = 0; i < cur->items.len; i++) {
        const embi_ditem *it = &cur->items.data[i];
        if (it->kind == EMBI_DI_IMAGE && match(user, embi_dl_url(cur, it->aux))) {
            if (t.d == nullptr) {
                dtab_begin(&t, cur, scale);
            }
            add_item(&c, &t, i);
            d->changed++;
        }
    }
    dtab_free(&t);
    if (d->rects.len != before) {
        finish(d, (int32_t)view_w, (int32_t)view_h, false);
    }
}

/* Whether the rectangle [x0,x1) x [y0,y1) lies inside the union of rects[from..n): each rect that meets it is cut out and the
 * pieces that are left must be covered by the rects after it (exact whatever the rects overlap). */
static bool covered_from(int32_t x0, int32_t y0, int32_t x1, int32_t y1, const embi_drect *r, uint32_t from, uint32_t n)
{
    if (x1 <= x0 || y1 <= y0) {
        return true;
    }
    for (uint32_t j = from; j < n; j++) {
        const embi_drect *b = &r[j];
        const int32_t ix0 = x0 > b->x0 ? x0 : b->x0, ix1 = x1 < b->x1 ? x1 : b->x1;
        const int32_t iy0 = y0 > b->y0 ? y0 : b->y0, iy1 = y1 < b->y1 ? y1 : b->y1;
        if (ix1 <= ix0 || iy1 <= iy0) {
            continue;
        }
        return covered_from(x0, y0, x1, iy0, r, j + 1, n) && covered_from(x0, iy1, x1, y1, r, j + 1, n) &&
               covered_from(x0, iy0, ix0, iy1, r, j + 1, n) && covered_from(ix1, iy0, x1, iy1, r, j + 1, n);
    }
    return false;
}

bool embi_drect_covered(const embi_drect *a, const embi_drect *rects, uint32_t n)
{
    return covered_from(a->x0, a->y0, a->x1, a->y1, rects, 0, n);
}
