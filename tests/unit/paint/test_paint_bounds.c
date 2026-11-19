/*
 * The item bounds and group modes of bounds.c (embi_paint_item_bounds, embi_paint_group_mode) against layer.c's
 * (embi_layer_item_bounds_pad with its clips, embi_layer_group_mode): the same result, bit for bit, on random lists (every
 * kind, transforms that rotate, skew and flip, clip chains in their own transforms, empty and NaN rects, nested and filtered
 * groups, groups over the overlap limit) and on the lists of real pages.
 */
#include "paint_harness.h"

#include "paint/layer.h"

#include <math.h>

static uint64_t rng_state = 0x9E3779B97F4A7C15ull;

static uint32_t rnd(uint32_t n)
{
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 7;
    rng_state ^= rng_state << 17;
    return (uint32_t)(rng_state >> 11) % n;
}

static float rndf(float lo, float hi)
{
    return lo + (hi - lo) * (float)rnd(10001) / 10000.0f;
}

/* A rect coordinate: mostly ordinary, sometimes zero sized, negative or not a number. */
static void rnd_rect(float r[4])
{
    r[0] = rndf(-50.0f, 400.0f);
    r[1] = rndf(-50.0f, 400.0f);
    r[2] = rndf(0.0f, 120.0f);
    r[3] = rndf(0.0f, 120.0f);
    switch (rnd(16)) {
    case 0:
        r[2] = 0.0f;
        break;
    case 1:
        r[3] = -rndf(0.0f, 10.0f);
        break;
    case 2:
        r[rnd(4)] = NAN;
        break;
    default:
        break;
    }
}

static void rnd_list(embi_dl *d, uint32_t nitems)
{
    const uint32_t nx = 1 + rnd(6), nc = 1 + rnd(6);
    for (uint32_t i = 1; i < nx; i++) {
        embi_dxform x;
        memset(&x, 0, sizeof x);
        const float a = rndf(-3.2f, 3.2f), s = rndf(0.25f, 2.0f);
        x.m[0] = s * cosf(a);
        x.m[1] = s * sinf(a);
        x.m[2] = -s * sinf(a) + (rnd(3) == 0 ? rndf(-1.0f, 1.0f) : 0.0f); /* a skew */
        x.m[3] = (rnd(5) == 0 ? -s : s) * cosf(a);                         /* a flip */
        x.m[4] = rndf(-100.0f, 100.0f);
        x.m[5] = rndf(-100.0f, 100.0f);
        if (rnd(12) == 0) {
            x.m[rnd(6)] = NAN;
        }
        embi_vec_push(&d->xforms, x);
    }
    for (uint32_t i = 1; i < nc; i++) {
        embi_dclip c;
        memset(&c, 0, sizeof c);
        rnd_rect(c.rect);
        c.radii[0] = rndf(0.0f, 8.0f);
        c.xform = rnd(d->xforms.len);
        c.parent = d->clips.len > 1 && rnd(2) == 0 ? 1 + rnd(d->clips.len - 1) : 0;
        embi_vec_push(&d->clips, c);
    }
    for (uint32_t i = 0; i < nitems; i++) {
        embi_ditem it;
        memset(&it, 0, sizeof it);
        it.kind = (uint8_t)(1 + rnd(EMBI_DI_PATH));
        if (it.kind == EMBI_DI_LAYER_BEGIN || it.kind == EMBI_DI_LAYER_END) {
            it.kind = rnd(2) == 0 ? EMBI_DI_FILL : it.kind;
        }
        if (it.kind == EMBI_DI_LAYER_BEGIN) {
            it.sub = (uint8_t)(rnd(4) == 0 ? (rnd(2) == 0 ? EMBI_LAYER_FILTERED : EMBI_LS_COMPOSITE) : 0);
        }
        if (it.kind == EMBI_DI_TEXT && rnd(4) == 0) {
            it.flags = EMBI_DF_NOFOLD;
        }
        rnd_rect(it.rect);
        it.xform = rnd(d->xforms.len + 1); /* one past the table: the identity, as layer.c reads it */
        it.clip = rnd(4) == 0 ? 0 : rnd(d->clips.len + 1);
        embi_vec_push(&d->items, it);
    }
}

static bool same_bounds(const embi_dl *d, const embi_ditem *it, float pad)
{
    float a[4] = {0}, b[4] = {0};
    const bool ra = embi_paint_item_bounds(d, it, pad, a);
    const bool rb = embi_layer_item_bounds_pad(d, it, true, pad, b);
    if (ra != rb || (ra && memcmp(a, b, sizeof a) != 0)) {
        SDL_Log("  kind %u: %d %g,%g %g,%g against %d %g,%g %g,%g", it->kind, ra, (double)a[0], (double)a[1], (double)a[2], (double)a[3],
                rb, (double)b[0], (double)b[1], (double)b[2], (double)b[3]);
        return false;
    }
    return true;
}

/* Random lists: every item's bounds with and without a pad, and the group mode of random ranges, each range opened by a
 * group (plain, filtered or composite) and sometimes with backdrops after it. */
EMB_TEST(bounds_and_group_modes_equal_the_layer_ones_on_random_lists)
{
    uint32_t bad = 0, groups = 0, modes[4] = {0};
    for (int round = 0; round < 400; round++) {
        embi_dl d;
        memset(&d, 0, sizeof d);
        embi_dl_init(&d);
        rnd_list(&d, 4 + rnd(round % 50 == 0 ? 600 : 40));
        for (uint32_t i = 0; i < d.items.len; i++) {
            bad += same_bounds(&d, &d.items.data[i], 0.0f) ? 0u : 1u;
            bad += same_bounds(&d, &d.items.data[i], 1.5f) ? 0u : 1u;
        }
        for (int g = 0; g < 20; g++) {
            const uint32_t b = rnd(d.items.len), e = b + rnd(d.items.len - b + 2); /* sometimes past the end, or empty */
            embi_ditem save;
            const bool open = b < d.items.len && rnd(4) != 0;
            if (open) {
                save = d.items.data[b];
                d.items.data[b].kind = EMBI_DI_LAYER_BEGIN;
                d.items.data[b].sub = (uint8_t)(rnd(6) == 0 ? EMBI_LAYER_FILTERED : rnd(6) == 0 ? EMBI_LS_COMPOSITE : 0);
                for (uint32_t k = b + 1; k < d.items.len && k < b + 3 && rnd(3) == 0; k++) {
                    d.items.data[k].kind = EMBI_DI_BACKDROP;
                }
            }
            const int ma = embi_paint_group_mode(&d, b, e);
            const int mb = (int)embi_layer_group_mode(&d, b, e);
            if (ma != mb) {
                SDL_Log("  group %u..%u of %u: %d against %d", b, e, d.items.len, ma, mb);
                bad++;
            }
            modes[mb & 3]++;
            groups++;
            if (open) {
                d.items.data[b] = save;
            }
        }
        embi_dl_free(&d);
    }
    EMB_CHECK_EQ_INT((int)bad, 0);
    EMB_CHECK(groups > 0);
    /* every mode came out some times */
    EMB_CHECK(modes[EMBI_GROUP_EMPTY] > 0 && modes[EMBI_GROUP_FOLD] > 0 && modes[EMBI_GROUP_TARGET] > 0);
}

/* Groups of items that touch, overlap by a hair, or overlap only through a transform or apart through a clip. */
EMB_TEST(group_modes_at_the_edges_equal_the_layer_ones)
{
    embi_dl d;
    memset(&d, 0, sizeof d);
    embi_dl_init(&d);
    embi_dxform x;
    memset(&x, 0, sizeof x);
    x.m[0] = 0.70710678f;
    x.m[1] = 0.70710678f;
    x.m[2] = -0.70710678f;
    x.m[3] = 0.70710678f;
    x.m[4] = 30.0f;
    embi_vec_push(&d.xforms, x);
    embi_dclip c;
    memset(&c, 0, sizeof c);
    c.rect[2] = 15.0f;
    c.rect[3] = 100.0f;
    embi_vec_push(&d.clips, c);
    static const float rects[][4] = {{0, 0, 10, 10}, {10, 0, 10, 10}, {19.999f, 0, 10, 10}, {0, 10, 10, 10}, {5, 5, 10, 10}};
    static const uint32_t xfs[] = {0, 0, 0, 1, 0};
    static const uint32_t clips[] = {0, 1, 0, 0, 1};
    uint32_t bad = 0;
    for (uint32_t mask = 1; mask < 32; mask++) {
        d.items.len = 0;
        embi_ditem o;
        memset(&o, 0, sizeof o);
        o.kind = EMBI_DI_LAYER_BEGIN;
        embi_vec_push(&d.items, o);
        for (uint32_t i = 0; i < 5; i++) {
            if ((mask >> i) & 1u) {
                embi_ditem it;
                memset(&it, 0, sizeof it);
                it.kind = i == 3 ? EMBI_DI_TEXT : EMBI_DI_FILL;
                memcpy(it.rect, rects[i], sizeof it.rect);
                it.xform = xfs[i] < d.xforms.len ? xfs[i] : 0;
                it.clip = clips[i] < d.clips.len ? clips[i] : 0;
                embi_vec_push(&d.items, it);
                bad += same_bounds(&d, &d.items.data[d.items.len - 1], 0.0f) ? 0u : 1u;
            }
        }
        embi_ditem e;
        memset(&e, 0, sizeof e);
        e.kind = EMBI_DI_LAYER_END;
        embi_vec_push(&d.items, e);
        const int ma = embi_paint_group_mode(&d, 0, d.items.len - 1);
        const int mb = (int)embi_layer_group_mode(&d, 0, d.items.len - 1);
        if (ma != mb) {
            SDL_Log("  mask %u: %d against %d", mask, ma, mb);
            bad++;
        }
    }
    EMB_CHECK_EQ_INT((int)bad, 0);
    embi_dl_free(&d);
}

/* The lists of pages with transforms, clips, rounded clips, scrolls, shadows, text and opacity groups: every item's bounds and
 * every group's mode. */
EMB_TEST(bounds_and_group_modes_equal_the_layer_ones_on_pages)
{
    static const char *const pages[] = {
        "<style>div{width:120px;height:40px;margin:4px;background-color:#ccc} .o{opacity:.5} .r{transform:rotate(30deg)}"
        " .k{overflow:hidden;border-radius:12px} .s{box-shadow:4px 4px 6px #000} .sc{overflow:auto;height:60px}"
        " .sc div{height:200px} .t{transform:skewX(20deg) scale(1.5)}</style>"
        "<div class=o>text <span>more</span></div><div class=\"o r\">a<div class=s>b</div></div>"
        "<div class=k><div class=\"o t\">clipped and skewed</div></div><div class=sc><div class=o>scrolled</div></div>"
        "<div class=o><div class=o>nested</div><div class=s>shadow</div></div>",
        "<style>p{opacity:.7;font:16px serif} span{background-color:#ff0} .g{background-image:linear-gradient(#fff,#000)}"
        " .u{text-decoration:underline}</style><p>one <span>two</span> <span class=u>three</span></p>"
        "<p class=g>gradient and <b>bold</b></p><p style=\"transform:rotate(-45deg)\">turned</p>",
    };
    uint32_t bad = 0, groups = 0;
    for (int pg = 0; pg < 2; pg++) {
        ph h = ph_make(pages[pg], "");
        const embi_dl *d = &h.dl;
        for (uint32_t i = 0; i < d->items.len; i++) {
            bad += same_bounds(d, &d->items.data[i], 0.0f) ? 0u : 1u;
            bad += same_bounds(d, &d->items.data[i], 2.0f) ? 0u : 1u;
            if (d->items.data[i].kind == EMBI_DI_LAYER_BEGIN) {
                const uint32_t e = d->items.data[i].aux;
                bad += embi_paint_group_mode(d, i, e) == (int)embi_layer_group_mode(d, i, e) ? 0u : 1u;
                groups++;
            }
        }
        ph_free(&h);
    }
    EMB_CHECK_EQ_INT((int)bad, 0);
    EMB_CHECK(groups >= 6);
}

/* Groups of 255, 256 and 257 items that do not overlap: the overlap of up to 256 is tested (they fold), a larger group is a
 * target; both ways agree. */
EMB_TEST(group_modes_at_the_overlap_limit_equal_the_layer_ones)
{
    embi_dl d;
    memset(&d, 0, sizeof d);
    embi_dl_init(&d);
    static const uint32_t ns[] = {255, 256, 257};
    for (int k = 0; k < 3; k++) {
        d.items.len = 0;
        embi_ditem o;
        memset(&o, 0, sizeof o);
        o.kind = EMBI_DI_LAYER_BEGIN;
        embi_vec_push(&d.items, o);
        for (uint32_t i = 0; i < ns[k]; i++) {
            embi_ditem it;
            memset(&it, 0, sizeof it);
            it.kind = EMBI_DI_FILL;
            it.rect[0] = (float)(i % 20) * 10.0f;
            it.rect[1] = (float)(i / 20) * 10.0f;
            it.rect[2] = 10.0f;
            it.rect[3] = 10.0f;
            embi_vec_push(&d.items, it);
        }
        embi_ditem e;
        memset(&e, 0, sizeof e);
        e.kind = EMBI_DI_LAYER_END;
        embi_vec_push(&d.items, e);
        const int ma = embi_paint_group_mode(&d, 0, d.items.len - 1);
        EMB_CHECK_EQ_INT(ma, (int)embi_layer_group_mode(&d, 0, d.items.len - 1));
        EMB_CHECK_EQ_INT(ma, ns[k] <= 256 ? EMBI_GROUP_FOLD : EMBI_GROUP_TARGET);
    }
    embi_dl_free(&d);
}

EMB_TEST_MAIN()
