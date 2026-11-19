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
    embi_group_key k = {bb[0], bb[1], pad, 1.0f, extra, ik, user, false};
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

/* A group under a translate-only transform, the way the paint snaps it during an animation: the box is placed at whole device
 * px and the remainder stays in the translation, so the two halves of the position differ in every frame while their sum is
 * the same, and the size of the box carries float noise. */
static uint32_t snapped_group(gl *g, float tx, float rect_x, float w_noise, const float cr[4], uint32_t *xf_out)
{
    const float m[6] = {1, 0, 0, 1, tx, 0};
    uint32_t xf = embi_pb_xform(&g->p, m);
    const float rad[4] = {0, 0, 0, 0};
    uint32_t clip = embi_pb_clip(&g->p, cr, rad, 0, 0);
    uint32_t b = embi_pb_fx_begin(&g->p, 0, 0, 0.5f, 0, 0);
    float r1[4] = {rect_x, 30, 20 + w_noise, 20};
    float r2[4] = {rect_x + 10, 40, 20 + w_noise, 20};
    EMB_CHECK(embi_pb_fill(&g->p, r1, rad, PH_RED, xf, clip));
    EMB_CHECK(embi_pb_fill(&g->p, r2, rad, PH_BLUE, xf, clip));
    embi_pb_fx_end(&g->p, b);
    *xf_out = xf;
    return b;
}

static uint64_t hash_of(const gl *g, uint32_t b, bool moving, bool cut)
{
    float bb[4];
    EMB_CHECK(embi_layer_group_bounds_ex(&g->dl, b + 1, g->dl.items.data[b].aux, 1.0f, cut, bb, nullptr));
    embi_group_key k = {bb[0], bb[1], 1.0f, 1.0f, 0, nullptr, nullptr, moving};
    return embi_layer_group_hash(&g->dl, b + 1, g->dl.items.data[b].aux, &k);
}

EMB_TEST(a_moving_hash_is_the_same_for_every_frame_of_a_translation)
{
    gl a, b, c;
    gl_init(&a);
    gl_init(&b);
    gl_init(&c);
    const float view[4] = {0, 0, 400, 400};
    uint32_t xa, xb, xc;
    uint32_t ia = snapped_group(&a, 3.644f, 0.356f, 0.0f, view, &xa);
    uint32_t ib = snapped_group(&b, 7.102f, -0.102f, 0.000002f, view, &xb); /* another frame: same sum, size noise */
    uint32_t ic = snapped_group(&c, 10.414f, -0.414f, -0.000002f, view, &xc);
    /* The exact hash tells them apart (the sub-pixel positions are different pictures), the moving one does not. */
    EMB_CHECK(hash_of(&a, ia, false, true) != hash_of(&b, ib, false, true));
    EMB_CHECK(hash_of(&a, ia, true, false) == hash_of(&b, ib, true, false));
    EMB_CHECK(hash_of(&a, ia, true, false) == hash_of(&c, ic, true, false));
    gl_free(&a);
    gl_free(&b);
    gl_free(&c);
}

EMB_TEST(a_moving_hash_leaves_out_the_clip_and_a_changed_box_still_changes_it)
{
    gl a, b, c;
    gl_init(&a);
    gl_init(&b);
    gl_init(&c);
    const float wide[4] = {0, 0, 400, 400};
    const float narrow[4] = {0, 0, 40, 400}; /* cuts the group */
    uint32_t xa, xb, xc;
    uint32_t ia = snapped_group(&a, 5.0f, 20.0f, 0.0f, wide, &xa);
    uint32_t ib = snapped_group(&b, 5.0f, 20.0f, 0.0f, narrow, &xb);
    uint32_t ic = snapped_group(&c, 5.0f, 20.0f, 3.0f, wide, &xc); /* a wider box: another picture */
    EMB_CHECK(hash_of(&a, ia, false, true) != hash_of(&b, ib, false, true));
    EMB_CHECK(hash_of(&a, ia, true, false) == hash_of(&b, ib, true, false));
    EMB_CHECK(hash_of(&a, ia, true, false) != hash_of(&c, ic, true, false));
    /* The bounds without the cut hold the whole group; with it, only what the clip leaves. */
    float cut[4], whole[4];
    EMB_CHECK(embi_layer_group_bounds_ex(&b.dl, ib + 1, b.dl.items.data[ib].aux, 1.0f, true, cut, nullptr));
    EMB_CHECK(embi_layer_group_bounds_ex(&b.dl, ib + 1, b.dl.items.data[ib].aux, 1.0f, false, whole, nullptr));
    EMB_CHECK(cut[2] <= 40.0f && whole[2] > 40.0f);
    gl_free(&a);
    gl_free(&b);
    gl_free(&c);
}

/* A group of two overlapping fills, each under a transform that translates by its own amount (a card that slides with a child
 * that has its own translation). Returns the index of its LAYER_BEGIN. */
static uint32_t two_translations(gl *g, float tx1, float tx2)
{
    const float m1[6] = {1, 0, 0, 1, tx1, 0}, m2[6] = {1, 0, 0, 1, tx2, 0};
    uint32_t x1 = embi_pb_xform(&g->p, m1), x2 = embi_pb_xform(&g->p, m2);
    uint32_t b = embi_pb_fx_begin(&g->p, 0, 0, 0.5f, 0, 0);
    fill(g, 30, 30, 20, 20, PH_RED, x1, 0);
    fill(g, 40, 40, 20, 20, PH_BLUE, x2, 0);
    embi_pb_fx_end(&g->p, b);
    return b;
}

EMB_TEST(a_moving_hash_keeps_the_translation_of_one_item_relative_to_another)
{
    gl a, b, c, d;
    gl_init(&a);
    gl_init(&b);
    gl_init(&c);
    gl_init(&d);
    uint32_t ia = two_translations(&a, 5.0f, 8.0f);
    uint32_t ib = two_translations(&b, 9.3f, 12.3f);  /* the whole group moved by 4.3: the same picture */
    uint32_t ic = two_translations(&c, 9.3f, 16.3f);  /* the second item moved by 4 more: another picture */
    uint32_t id = two_translations(&d, 9.3f, 12.31f); /* by a hundredth of a px: the same within the precision */
    EMB_CHECK(hash_of(&a, ia, true, false) == hash_of(&b, ib, true, false));
    EMB_CHECK(hash_of(&a, ia, true, false) != hash_of(&c, ic, true, false));
    EMB_CHECK(hash_of(&a, ia, true, false) == hash_of(&d, id, true, false));
    gl_free(&a);
    gl_free(&b);
    gl_free(&c);
    gl_free(&d);
}

/* A group of a translated item and an item in canvas space (no transform): the second one is the group's origin. */
static uint32_t translated_and_fixed(gl *g, float tx)
{
    const float m[6] = {1, 0, 0, 1, tx, 0};
    uint32_t xf = embi_pb_xform(&g->p, m);
    uint32_t b = embi_pb_fx_begin(&g->p, 0, 0, 0.5f, 0, 0);
    fill(g, 30, 30, 20, 20, PH_RED, xf, 0);
    fill(g, 10, 10, 20, 20, PH_BLUE, 0, 0);
    embi_pb_fx_end(&g->p, b);
    return b;
}

EMB_TEST(a_moving_hash_sees_an_item_that_moves_while_one_in_canvas_space_stays)
{
    gl a, b;
    gl_init(&a);
    gl_init(&b);
    uint32_t ia = translated_and_fixed(&a, 5.0f);
    uint32_t ib = translated_and_fixed(&b, 9.0f); /* the origin (the fixed item) did not move: the picture is another */
    EMB_CHECK(hash_of(&a, ia, true, false) != hash_of(&b, ib, true, false));
    gl_free(&a);
    gl_free(&b);
}

typedef struct rect_drop {
    uint32_t page, n;
    uint32_t ax, ay;
} rect_drop;

static void on_rect_drop(void *user, const embi_lc_ent *e)
{
    rect_drop *r = user;
    r->page = e->page;
    r->ax = e->ax;
    r->ay = e->ay;
    r->n++;
}

EMB_TEST(an_atlas_rect_costs_its_own_size_and_the_drop_names_the_page)
{
    embi_layer_cache c;
    rect_drop rd;
    memset(&rd, 0, sizeof rd);
    embi_layer_cache_init(&c, 1u << 20);
    embi_layer_cache_set_drop(&c, on_rect_drop, &rd);
    embi_layer_cache_begin(&c);
    EMB_CHECK(embi_layer_cache_touch(&c, 1, 30, 20, 1));
    embi_layer_cache_bind_rect(&c, 1, 0x500, 2, 5, 7, 2048, 1024);
    EMB_CHECK_EQ_INT((int)c.bytes, 30 * 20 * 4); /* not the 2048 x 1024 page */
    const embi_lc_ent *e = embi_layer_cache_find(&c, 1);
    EMB_REQUIRE(e != nullptr);
    EMB_CHECK(e->page == 2 && e->ax == 5 && e->ay == 7 && e->handle == 0x500);
    /* A size change gives the rect back and leaves the entry unbound. */
    EMB_CHECK(embi_layer_cache_touch(&c, 1, 31, 20, 1));
    EMB_CHECK_EQ_INT((int)rd.n, 1);
    EMB_CHECK(rd.page == 2 && rd.ax == 5 && rd.ay == 7);
    e = embi_layer_cache_find(&c, 1);
    EMB_REQUIRE(e != nullptr);
    EMB_CHECK(e->page == 0 && e->handle == 0);
    embi_layer_cache_bind_rect(&c, 1, 0x501, 3, 1, 1, 2048, 1024);
    embi_layer_cache_free(&c);
    EMB_CHECK_EQ_INT((int)rd.n, 2);
    EMB_CHECK(rd.page == 3);
}

EMB_TEST(a_page_is_emptied_of_the_entries_a_frame_does_not_use)
{
    embi_layer_cache c;
    rect_drop rd;
    memset(&rd, 0, sizeof rd);
    embi_layer_cache_init(&c, 1u << 20);
    embi_layer_cache_set_drop(&c, on_rect_drop, &rd);
    embi_layer_cache_begin(&c);
    for (uint64_t k = 1; k <= 4; k++) {
        EMB_CHECK(embi_layer_cache_touch(&c, k, 30, 20, k));
        embi_layer_cache_bind_rect(&c, k, 0x500 + k, k <= 3 ? 1 : 2, (uint32_t)k, 1, 2048, 512);
    }
    embi_layer_cache_end(&c);
    embi_layer_cache_begin(&c);
    (void)embi_layer_cache_touch(&c, 3, 30, 20, 3); /* page 1 is used by this frame again */
    uint32_t live[3], busy[3];
    embi_layer_cache_page_use(&c, 3, live, busy);
    EMB_CHECK(live[0] == 3 && busy[0] == 1);
    EMB_CHECK(live[1] == 1 && busy[1] == 0);
    EMB_CHECK(live[2] == 0 && busy[2] == 0);
    /* The entries of page 1 that are not in use go, the one in use stays; page 2's single entry goes. */
    EMB_CHECK_EQ_INT((int)embi_layer_cache_drop_page(&c, 1), 2);
    EMB_CHECK(embi_layer_cache_find(&c, 3) != nullptr && embi_layer_cache_find(&c, 1) == nullptr);
    EMB_CHECK_EQ_INT((int)embi_layer_cache_drop_page(&c, 2), 1);
    EMB_CHECK_EQ_INT((int)rd.n, 3);
    EMB_CHECK_EQ_INT((int)c.bytes, 30 * 20 * 4);
    embi_layer_cache_free(&c);
}

EMB_TEST(an_entry_that_was_never_rendered_is_dropped_by_its_key_even_in_use)
{
    embi_layer_cache c;
    rect_drop rd;
    memset(&rd, 0, sizeof rd);
    embi_layer_cache_init(&c, 1u << 20);
    embi_layer_cache_set_drop(&c, on_rect_drop, &rd);
    embi_layer_cache_begin(&c);
    EMB_CHECK(embi_layer_cache_touch(&c, 1, 30, 20, 1));
    embi_layer_cache_bind_rect(&c, 1, 0x500, 1, 4, 4, 2048, 512);
    EMB_CHECK(embi_layer_cache_touch(&c, 2, 30, 20, 2));
    embi_layer_cache_bind_rect(&c, 2, 0x500, 1, 40, 4, 2048, 512);
    /* Both are used in this frame; the first one's frame did not begin, so it goes, and its rect with it. */
    EMB_CHECK(embi_layer_cache_drop_key(&c, 1));
    EMB_CHECK(!embi_layer_cache_drop_key(&c, 1));
    EMB_CHECK(embi_layer_cache_find(&c, 1) == nullptr && embi_layer_cache_find(&c, 2) != nullptr);
    EMB_CHECK_EQ_INT((int)rd.n, 1);
    EMB_CHECK(rd.page == 1 && rd.ax == 4);
    EMB_CHECK_EQ_INT((int)c.bytes, 30 * 20 * 4);
    embi_layer_cache_free(&c);
}

/* A group (30,y)..(60,y+30) under a clip rect cr with corner radius rad; the hash of the group and of its first item. */
static uint64_t clipped_group_hash(const float cr[4], float rad, float y, uint64_t *item_cut)
{
    gl g;
    gl_init(&g);
    const float radii[4] = {rad, rad, rad, rad};
    uint32_t clip = embi_pb_clip(&g.p, cr, radii, 0, 0);
    uint32_t b = group_at(&g, 30, y, 0.5f, 0, clip);
    const uint64_t h = group_hash(&g, b, 2.0f, 1, nullptr, nullptr);
    if (item_cut != nullptr) {
        *item_cut = embi_layer_item_hash_cut(&g.dl, b + 1);
    }
    gl_free(&g);
    return h;
}

EMB_TEST(a_group_the_clip_does_not_cut_has_the_same_content_under_any_such_clip)
{
    uint64_t ia, ib;
    /* a panel that got wider or taller around the group: the same picture */
    const float wa[4] = {0, 0, 400, 400}, wb[4] = {0, 0, 520, 400}, wc[4] = {-10, -20, 430, 700};
    const uint64_t ha = clipped_group_hash(wa, 0, 100, &ia);
    EMB_CHECK(ha == clipped_group_hash(wb, 0, 100, &ib) && ia == ib);
    EMB_CHECK(ha == clipped_group_hash(wc, 0, 100, &ib) && ia == ib);
    /* a rounded clip whose corners are far from the group counts the same */
    const uint64_t hr = clipped_group_hash(wa, 12, 100, &ia);
    EMB_CHECK(hr == clipped_group_hash(wb, 12, 100, &ib) && ia == ib);
    EMB_CHECK(hr == ha);
    /* the clip cuts at the group's top edge: another place of the cut is another picture */
    const float ca[4] = {0, 0, 400, 110}, cb[4] = {0, 0, 400, 115}, cc[4] = {0, 0, 400, 400};
    const uint64_t hca = clipped_group_hash(ca, 0, 100, &ia);
    EMB_CHECK(hca != clipped_group_hash(cb, 0, 100, &ib) && ia != ib);
    EMB_CHECK(hca != clipped_group_hash(cc, 0, 100, &ib) && ia != ib);
    /* the group sits in a corner of a rounded clip: the radius reaches it, and so does a change of the corner */
    const float k1[4] = {20, 90, 400, 400}, k2[4] = {22, 90, 400, 400};
    const uint64_t hk = clipped_group_hash(k1, 16, 100, &ia);
    EMB_CHECK(hk != clipped_group_hash(k2, 16, 100, &ib) && ia != ib);
    EMB_CHECK(hk != clipped_group_hash(k1, 8, 100, &ib) && ia != ib);
}

EMB_TEST_MAIN()
