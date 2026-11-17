/*
 * The bounds and the hash of a group that is rendered into a cached layer (embi_layer_group_bounds,
 * embi_layer_group_hash), and the cache's keep, drop and budget rules for layers whose textures the renderer owns.
 */
#include "paint_harness.h"

#include "base/base.h"
#include "paint/layer.h"
#include "paint/paint_int.h"

typedef struct gl {
    embi_dl dl;
    embi_pst p;
} gl;

static void gl_init(gl *g)
{
    memset(g, 0, sizeof *g);
    embi_dl_init(&g->dl);
    g->p.d = &g->dl;
}

static void gl_free(gl *g)
{
    embi_dl_free(&g->dl);
}

static void fill(gl *g, float x, float y, float w, float h, uint32_t rgba, uint32_t xf, uint32_t clip)
{
    float r[4] = {x, y, w, h};
    float radii[4] = {0, 0, 0, 0};
    EMB_CHECK(embi_pb_fill(&g->p, r, radii, rgba, xf, clip));
}

/* A group of two overlapping fills at (x, y) with the given opacity. Returns the index of its LAYER_BEGIN. */
static uint32_t group_at(gl *g, float x, float y, float opacity, uint32_t xf, uint32_t clip)
{
    uint32_t b = embi_pb_fx_begin(&g->p, 0, 0, opacity, 0, 0);
    fill(g, x, y, 20, 20, PH_RED, xf, clip);
    fill(g, x + 10, y + 10, 20, 20, PH_BLUE, xf, clip);
    embi_pb_fx_end(&g->p, b);
    return b;
}

static uint64_t group_hash(const gl *g, uint32_t b, float pad, uint64_t extra, uint64_t (*ik)(void *, embi_str), void *user)
{
    float bb[4];
    uint32_t fl = 0;
    EMB_CHECK(embi_layer_group_bounds(&g->dl, b + 1, g->dl.items.data[b].aux, pad, bb, &fl));
    embi_group_key k = {bb[0], bb[1], pad, 1.0f, extra, ik, user};
    return embi_layer_group_hash(&g->dl, b + 1, g->dl.items.data[b].aux, &k);
}

EMB_TEST(group_bounds_are_the_union_of_the_items_with_the_pad)
{
    gl g;
    gl_init(&g);
    uint32_t b = group_at(&g, 30, 40, 0.5f, 0, 0);
    float bb[4];
    uint32_t fl = 7;
    EMB_CHECK(embi_layer_group_bounds(&g.dl, b + 1, g.dl.items.data[b].aux, 2.0f, bb, &fl));
    EMB_CHECK_EQ_INT((int)bb[0], 28);
    EMB_CHECK_EQ_INT((int)bb[1], 38);
    EMB_CHECK_EQ_INT((int)bb[2], 62);
    EMB_CHECK_EQ_INT((int)bb[3], 72);
    EMB_CHECK_EQ_INT((int)fl, 0);
    gl_free(&g);
}

EMB_TEST(group_bounds_are_cut_by_the_clip)
{
    gl g;
    gl_init(&g);
    const float cr[4] = {0, 0, 40, 100};
    const float rad[4] = {0, 0, 0, 0};
    uint32_t clip = embi_pb_clip(&g.p, cr, rad, 0, 0);
    uint32_t b = group_at(&g, 30, 40, 0.5f, 0, clip);
    float bb[4];
    EMB_CHECK(embi_layer_group_bounds(&g.dl, b + 1, g.dl.items.data[b].aux, 2.0f, bb, nullptr));
    EMB_CHECK_EQ_INT((int)bb[0], 28);
    EMB_CHECK_EQ_INT((int)bb[2], 40);
    gl_free(&g);
}

EMB_TEST(a_group_with_a_backdrop_filter_cannot_be_cached)
{
    gl g;
    gl_init(&g);
    uint32_t b = embi_pb_fx_begin(&g.p, 0, 0, 0.5f, 0, 0);
    fill(&g, 0, 0, 20, 20, PH_RED, 0, 0);
    embi_ditem *it = embi_pb_item(&g.p, EMBI_DI_BACKDROP, 0, 0);
    EMB_REQUIRE(it != nullptr);
    it->rect[2] = 10;
    it->rect[3] = 10;
    embi_pb_fx_end(&g.p, b);
    float bb[4];
    uint32_t fl = 0;
    EMB_CHECK(embi_layer_group_bounds(&g.dl, b + 1, g.dl.items.data[b].aux, 1.0f, bb, &fl));
    EMB_CHECK((fl & EMBI_GB_NOCACHE) != 0);
    gl_free(&g);
}

EMB_TEST(group_hash_ignores_a_move_and_the_groups_opacity_and_sees_a_change)
{
    gl a, b, c, d, e;
    gl_init(&a);
    gl_init(&b);
    gl_init(&c);
    gl_init(&d);
    gl_init(&e);
    uint32_t ia = group_at(&a, 30, 40, 0.5f, 0, 0);
    uint32_t ib = group_at(&b, 130.37f, 91.2f, 0.8f, 0, 0); /* moved, other opacity */
    uint32_t ic = embi_pb_fx_begin(&c.p, 0, 0, 0.5f, 0, 0);
    fill(&c, 30, 40, 20, 20, PH_RED, 0, 0);
    fill(&c, 40, 50, 20, 20, PH_GREEN, 0, 0); /* a color changed */
    embi_pb_fx_end(&c.p, ic);
    uint32_t id = embi_pb_fx_begin(&d.p, 0, 0, 0.5f, 0, 0);
    fill(&d, 30, 40, 20, 20, PH_RED, 0, 0);
    fill(&d, 41, 50, 20, 20, PH_BLUE, 0, 0); /* an item moved on its own */
    embi_pb_fx_end(&d.p, id);
    uint32_t ie = group_at(&e, 30, 40, 0.5f, 0, 0);
    const uint64_t ha = group_hash(&a, ia, 2.0f, 5, nullptr, nullptr);
    /* b is the same group moved by (100.37, 51.2) and at another opacity: the origin takes the move away (the sub-pixel phase
     * of the origin in the layer is the renderer's to add, in extra). */
    EMB_CHECK(ha == group_hash(&b, ib, 2.0f, 5, nullptr, nullptr));
    EMB_CHECK(ha != group_hash(&c, ic, 2.0f, 5, nullptr, nullptr));
    EMB_CHECK(ha != group_hash(&d, id, 2.0f, 5, nullptr, nullptr));
    EMB_CHECK(ha == group_hash(&e, ie, 2.0f, 5, nullptr, nullptr));
    EMB_CHECK(ha != group_hash(&e, ie, 2.0f, 6, nullptr, nullptr)); /* the caller's extra: size, text mode */
    gl_free(&a);
    gl_free(&b);
    gl_free(&c);
    gl_free(&d);
    gl_free(&e);
}

EMB_TEST(group_hash_follows_a_scroll_transform_and_a_clip_that_does_not_cut)
{
    gl a, b;
    gl_init(&a);
    gl_init(&b);
    /* The same group under a scroll translation, 100 px and 140 px up, inside a scroller clip that holds it whole. */
    const float cr[4] = {0, 0, 400, 400};
    const float rad[4] = {0, 0, 0, 0};
    uint32_t ca = embi_pb_clip(&a.p, cr, rad, 0, 0);
    uint32_t cb = embi_pb_clip(&b.p, cr, rad, 0, 0);
    const float ma[6] = {1, 0, 0, 1, 0, -100};
    const float mb[6] = {1, 0, 0, 1, 0, -140};
    uint32_t xa = embi_pb_xform(&a.p, ma);
    uint32_t xb = embi_pb_xform(&b.p, mb);
    uint32_t ia = group_at(&a, 30, 240, 0.5f, xa, ca);
    uint32_t ib = group_at(&b, 30, 240, 0.5f, xb, cb);
    EMB_CHECK(group_hash(&a, ia, 2.0f, 1, nullptr, nullptr) != 0);
    float ba[4], bb[4];
    EMB_CHECK(embi_layer_group_bounds(&a.dl, ia + 1, a.dl.items.data[ia].aux, 2.0f, ba, nullptr));
    EMB_CHECK(embi_layer_group_bounds(&b.dl, ib + 1, b.dl.items.data[ib].aux, 2.0f, bb, nullptr));
    EMB_CHECK_EQ_INT((int)(ba[1] - bb[1]), 40); /* the bounds follow the transform: the content moved by 40 */
    EMB_CHECK(group_hash(&a, ia, 2.0f, 1, nullptr, nullptr) == group_hash(&b, ib, 2.0f, 1, nullptr, nullptr));
    gl_free(&a);
    gl_free(&b);

    /* A clip that cuts the group makes another picture when it cuts at another place. */
    gl_init(&a);
    gl_init(&b);
    const float cr1[4] = {0, 0, 400, 150};
    ca = embi_pb_clip(&a.p, cr1, rad, 0, 0);
    cb = embi_pb_clip(&b.p, cr1, rad, 0, 0);
    xa = embi_pb_xform(&a.p, ma);
    xb = embi_pb_xform(&b.p, mb);
    ia = group_at(&a, 30, 240, 0.5f, xa, ca); /* y 140..170: cut at 150 */
    ib = group_at(&b, 30, 240, 0.5f, xb, cb); /* y 100..130: whole */
    EMB_CHECK(group_hash(&a, ia, 2.0f, 1, nullptr, nullptr) != group_hash(&b, ib, 2.0f, 1, nullptr, nullptr));
    gl_free(&a);
    gl_free(&b);
}

static uint64_t image_state;

static uint64_t image_key(void *user, embi_str url)
{
    (void)user;
    (void)url;
    return image_state;
}

EMB_TEST(group_hash_sees_the_state_of_an_image)
{
    gl a;
    gl_init(&a);
    uint32_t b = embi_pb_fx_begin(&a.p, 0, 0, 0.5f, 0, 0);
    const float r1[4] = {10, 10, 20, 20}, uv[4] = {0, 0, 1, 1};
    embi_pb_image(&a.p, (embi_str){"x.png", 5}, r1, uv, 0xFFFFFFFFu, false, 0, 0);
    fill(&a, 20, 20, 20, 20, PH_BLUE, 0, 0);
    embi_pb_fx_end(&a.p, b);
    float bb[4];
    uint32_t fl = 0;
    EMB_CHECK(embi_layer_group_bounds(&a.dl, b + 1, a.dl.items.data[b].aux, 1.0f, bb, &fl));
    EMB_CHECK((fl & EMBI_GB_IMAGES) != 0);
    EMB_CHECK((fl & EMBI_GB_NOCACHE) == 0);
    image_state = 1; /* loading */
    const uint64_t h1 = group_hash(&a, b, 1.0f, 0, image_key, nullptr);
    EMB_CHECK(h1 == group_hash(&a, b, 1.0f, 0, image_key, nullptr));
    image_state = 2; /* loaded */
    EMB_CHECK(h1 != group_hash(&a, b, 1.0f, 0, image_key, nullptr));
    gl_free(&a);
}

EMB_TEST(an_iframe_in_a_group_makes_it_uncacheable)
{
    gl a;
    gl_init(&a);
    uint32_t b = embi_pb_fx_begin(&a.p, 0, 0, 0.5f, 0, 0);
    const float r1[4] = {10, 10, 20, 20}, uv[4] = {0, 0, 1, 1};
    embi_pb_image(&a.p, (embi_str){"ember-frame:0x1", 15}, r1, uv, 0xFFFFFFFFu, false, 0, 0);
    embi_pb_fx_end(&a.p, b);
    float bb[4];
    uint32_t fl = 0;
    EMB_CHECK(embi_layer_group_bounds(&a.dl, b + 1, a.dl.items.data[b].aux, 1.0f, bb, &fl));
    EMB_CHECK((fl & EMBI_GB_NOCACHE) != 0);
    gl_free(&a);
}

/* ---- the cache with textures ---- */

typedef struct dropped {
    uint64_t handles[16];
    uint32_t n;
    uint64_t frame_seen;
} dropped;

static void on_drop(void *user, const embi_lc_ent *e)
{
    dropped *d = user;
    if (d->n < 16) {
        d->handles[d->n++] = e->handle;
    }
}

EMB_TEST(an_entry_nobody_touches_survives_the_grace_and_its_texture_goes_once)
{
    embi_layer_cache c;
    dropped dr;
    memset(&dr, 0, sizeof dr);
    embi_layer_cache_init(&c, 1u << 20);
    embi_layer_cache_set_keep(&c, 2);
    embi_layer_cache_set_drop(&c, on_drop, &dr);
    embi_layer_cache_begin(&c);
    EMB_CHECK(embi_layer_cache_touch(&c, 7, 20, 20, 1));
    embi_layer_cache_bind(&c, 7, 0xAA, 64, 64);
    EMB_CHECK_EQ_INT((int)c.bytes, 64 * 64 * 4); /* the texture is what it costs */
    embi_layer_cache_end(&c);
    for (int f = 0; f < 2; f++) { /* two frames without it: it stays */
        embi_layer_cache_begin(&c);
        embi_layer_cache_end(&c);
        EMB_CHECK(embi_layer_cache_find(&c, 7) != nullptr);
        EMB_CHECK_EQ_INT((int)dr.n, 0);
    }
    embi_layer_cache_begin(&c); /* the third: gone */
    embi_layer_cache_end(&c);
    EMB_CHECK(embi_layer_cache_find(&c, 7) == nullptr);
    EMB_CHECK_EQ_INT((int)dr.n, 1);
    EMB_CHECK(dr.handles[0] == 0xAA);
    EMB_CHECK_EQ_INT((int)c.bytes, 0);
    embi_layer_cache_free(&c);
    EMB_CHECK_EQ_INT((int)dr.n, 1);
}

EMB_TEST(a_touched_entry_is_kept_over_an_untouched_one_when_the_budget_is_small)
{
    embi_layer_cache c;
    dropped dr;
    memset(&dr, 0, sizeof dr);
    embi_layer_cache_init(&c, 64 * 64 * 4 + 100); /* room for one texture */
    embi_layer_cache_set_keep(&c, 10);
    embi_layer_cache_set_drop(&c, on_drop, &dr);
    embi_layer_cache_begin(&c);
    EMB_CHECK(embi_layer_cache_touch(&c, 1, 20, 20, 1));
    embi_layer_cache_bind(&c, 1, 0x11, 64, 64);
    embi_layer_cache_end(&c);
    embi_layer_cache_begin(&c);
    EMB_CHECK(embi_layer_cache_touch(&c, 2, 20, 20, 2));
    embi_layer_cache_bind(&c, 2, 0x22, 64, 64);
    /* Both textures exist during the frame (the cache only evicts at its end): the frame can composite either. */
    EMB_CHECK_EQ_INT((int)dr.n, 0);
    EMB_CHECK_EQ_INT((int)c.ents.len, 2);
    embi_layer_cache_end(&c);
    EMB_CHECK_EQ_INT((int)dr.n, 1);
    EMB_CHECK(dr.handles[0] == 0x11); /* the one nobody touched this frame */
    EMB_CHECK(embi_layer_cache_find(&c, 2) != nullptr);
    embi_layer_cache_free(&c);
    EMB_CHECK_EQ_INT((int)dr.n, 2);
}

EMB_TEST(an_entry_outside_the_redrawn_area_keeps_the_long_grace_but_a_replaced_one_does_not)
{
    embi_layer_cache c;
    dropped dr;
    memset(&dr, 0, sizeof dr);
    embi_layer_cache_init(&c, 1u << 20);
    embi_layer_cache_set_keep(&c, 50);
    embi_layer_cache_set_keep_new(&c, 2);
    embi_layer_cache_set_drop(&c, on_drop, &dr);
    const int32_t ra[4] = {0, 0, 50, 50}, rb[4] = {200, 0, 250, 50}, covered[4] = {0, 0, 100, 100};
    embi_layer_cache_begin(&c);
    EMB_CHECK(embi_layer_cache_touch(&c, 1, 20, 20, 1)); /* inside what the next frames redraw */
    embi_layer_cache_bind(&c, 1, 0x11, 64, 64);
    embi_layer_cache_set_rect(&c, 1, ra);
    EMB_CHECK(embi_layer_cache_touch(&c, 2, 20, 20, 2)); /* far from it */
    embi_layer_cache_bind(&c, 2, 0x22, 64, 64);
    embi_layer_cache_set_rect(&c, 2, rb);
    embi_layer_cache_end(&c);
    for (int f = 0; f < 6; f++) {
        embi_layer_cache_begin(&c);
        embi_layer_cache_mark_outside(&c, covered);
        embi_layer_cache_end(&c);
    }
    EMB_CHECK(embi_layer_cache_find(&c, 1) == nullptr); /* redrawn over and not found: replaced */
    EMB_CHECK(embi_layer_cache_find(&c, 2) != nullptr);
    EMB_CHECK_EQ_INT((int)dr.n, 1);
    embi_layer_cache_free(&c);
}

EMB_TEST(clear_gives_every_texture_back)
{
    embi_layer_cache c;
    dropped dr;
    memset(&dr, 0, sizeof dr);
    embi_layer_cache_init(&c, 1u << 20);
    embi_layer_cache_set_drop(&c, on_drop, &dr);
    embi_layer_cache_begin(&c);
    for (uint64_t k = 1; k <= 3; k++) {
        EMB_CHECK(embi_layer_cache_touch(&c, k, 10, 10, k));
        embi_layer_cache_bind(&c, k, 0x100 + k, 64, 64);
    }
    EMB_CHECK(embi_layer_cache_touch(&c, 4, 10, 10, 4)); /* never bound: nothing to give back */
    embi_layer_cache_clear(&c);
    EMB_CHECK_EQ_INT((int)dr.n, 3);
    EMB_CHECK_EQ_INT((int)c.ents.len, 0);
    EMB_CHECK_EQ_INT((int)c.bytes, 0);
    embi_layer_cache_free(&c);
}

EMB_TEST_MAIN()
