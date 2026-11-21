/*
 * Damage rects of W4d (damage.c): single and several item changes, merging, the half-view bounding box, the 60%
 * full redraw, scale, forced and first frames, changes that are clipped away, and a real page where one box changes. The exact
 * damage (the rects of the changed items as they are, for a check that another damage covers them). Fills that move or
 * change size (strips along the edges that moved), a clip that moves without cutting what it holds, and a border's ring.
 */
#include "paint_harness.h"

#include "base/base.h"
#include "paint/damage.h"
#include "paint/layer.h"
#include "paint/paint_int.h"

#include <SDL3/SDL_timer.h>
#include <math.h>

/* A list of the given fills (x, y, w, h, color), in order. */
typedef struct fillspec {
    float r[4];
    uint32_t rgba;
} fillspec;

static void build(embi_dl *d, const fillspec *f, uint32_t n)
{
    memset(d, 0, sizeof *d);
    embi_dl_init(d);
    embi_pst p;
    memset(&p, 0, sizeof p);
    p.d = d;
    float radii[4] = {0, 0, 0, 0};
    for (uint32_t i = 0; i < n; i++) {
        EMB_CHECK(embi_pb_fill(&p, f[i].r, radii, f[i].rgba, 0, 0));
    }
}

static bool rect_is(const embi_drect *r, int32_t x0, int32_t y0, int32_t x1, int32_t y1)
{
    return r->x0 == x0 && r->y0 == y0 && r->x1 == x1 && r->y1 == y1;
}

EMB_TEST(identical_lists_damage_nothing)
{
    fillspec f[3] = {{{0, 0, 10, 10}, PH_RED}, {{20, 20, 10, 10}, PH_BLUE}, {{50, 50, 10, 10}, PH_GREEN}};
    embi_dl a, b;
    build(&a, f, 3);
    build(&b, f, 3);
    embi_damage dmg;
    embi_damage_init(&dmg);
    embi_damage_compute(&dmg, &a, &b, 1.0f, 100, 100, false);
    EMB_CHECK(!dmg.any);
    EMB_CHECK(!dmg.full);
    EMB_CHECK_EQ_INT((int)dmg.rects.len, 0);
    EMB_CHECK_EQ_INT((int)dmg.area, 0);
    embi_damage_free(&dmg);
    embi_dl_free(&a);
    embi_dl_free(&b);
}

EMB_TEST(one_changed_item_damages_its_bounds)
{
    fillspec f[3] = {{{0, 0, 10, 10}, PH_RED}, {{20, 20, 10, 10}, PH_BLUE}, {{50, 50, 10, 10}, PH_GREEN}};
    fillspec g[3] = {{{0, 0, 10, 10}, PH_RED}, {{20, 20, 10, 10}, PH_GREEN}, {{50, 50, 10, 10}, PH_GREEN}};
    embi_dl a, b;
    build(&a, f, 3);
    build(&b, g, 3);
    embi_damage dmg;
    embi_damage_init(&dmg);
    embi_damage_compute(&dmg, &a, &b, 1.0f, 100, 100, false);
    EMB_CHECK(dmg.any);
    EMB_CHECK(!dmg.full);
    EMB_REQUIRE(dmg.rects.len == 1);
    EMB_CHECK(rect_is(&dmg.rects.data[0], 19, 19, 31, 31));
    EMB_CHECK_EQ_INT((int)dmg.area, 144);
    embi_damage_free(&dmg);
    embi_dl_free(&a);
    embi_dl_free(&b);
}

EMB_TEST(distant_changes_stay_separate_rects)
{
    fillspec f[3] = {{{0, 0, 10, 10}, PH_RED}, {{20, 20, 10, 10}, PH_BLUE}, {{50, 50, 10, 10}, PH_GREEN}};
    fillspec g[3] = {{{0, 0, 10, 10}, PH_BLUE}, {{20, 20, 10, 10}, PH_BLUE}, {{50, 50, 10, 10}, PH_RED}};
    embi_dl a, b;
    build(&a, f, 3);
    build(&b, g, 3);
    embi_damage dmg;
    embi_damage_init(&dmg);
    embi_damage_compute(&dmg, &a, &b, 1.0f, 100, 100, false);
    EMB_REQUIRE(dmg.rects.len == 2);
    EMB_CHECK(rect_is(&dmg.rects.data[0], 0, 0, 11, 11));
    EMB_CHECK(rect_is(&dmg.rects.data[1], 49, 49, 61, 61));
    EMB_CHECK(!dmg.full);
    embi_damage_free(&dmg);
    embi_dl_free(&a);
    embi_dl_free(&b);
}

EMB_TEST(overlapping_changes_merge)
{
    fillspec f[2] = {{{10, 10, 20, 20}, PH_RED}, {{20, 20, 20, 20}, PH_RED}};
    fillspec g[2] = {{{10, 10, 20, 20}, PH_BLUE}, {{20, 20, 20, 20}, PH_BLUE}};
    embi_dl a, b;
    build(&a, f, 2);
    build(&b, g, 2);
    embi_damage dmg;
    embi_damage_init(&dmg);
    embi_damage_compute(&dmg, &a, &b, 1.0f, 100, 100, false);
    EMB_REQUIRE(dmg.rects.len == 1);
    EMB_CHECK(rect_is(&dmg.rects.data[0], 9, 9, 41, 41));
    embi_damage_free(&dmg);
    embi_dl_free(&a);
    embi_dl_free(&b);
}

EMB_TEST(damage_is_in_device_px_at_scale)
{
    fillspec f[1] = {{{10, 10, 10, 10}, PH_RED}};
    fillspec g[1] = {{{10, 10, 10, 10}, PH_BLUE}};
    embi_dl a, b;
    build(&a, f, 1);
    build(&b, g, 1);
    embi_damage dmg;
    embi_damage_init(&dmg);
    embi_damage_compute(&dmg, &a, &b, 2.0f, 200, 200, false);
    EMB_REQUIRE(dmg.rects.len == 1);
    EMB_CHECK(rect_is(&dmg.rects.data[0], 19, 19, 41, 41));
    EMB_CHECK_EQ_INT((int)dmg.area, 484);
    embi_damage_free(&dmg);
    embi_dl_free(&a);
    embi_dl_free(&b);
}

EMB_TEST(first_frame_and_forced_frames_redraw_everything)
{
    fillspec f[1] = {{{10, 10, 10, 10}, PH_RED}};
    embi_dl a;
    build(&a, f, 1);
    embi_damage dmg;
    embi_damage_init(&dmg);
    embi_damage_compute(&dmg, nullptr, &a, 1.0f, 100, 60, false);
    EMB_CHECK(dmg.full);
    EMB_CHECK(dmg.any);
    EMB_CHECK_EQ_INT((int)dmg.area, 6000);
    /* A resize or a scale change forces a full redraw even when nothing differs. */
    embi_damage_compute(&dmg, &a, &a, 1.0f, 100, 60, true);
    EMB_CHECK(dmg.full);
    EMB_CHECK_EQ_INT((int)dmg.rects.len, 0);
    embi_damage_free(&dmg);
    embi_dl_free(&a);
}

EMB_TEST(damage_over_sixty_percent_of_the_view_is_a_full_redraw)
{
    fillspec f[1] = {{{0, 0, 80, 80}, PH_RED}};
    fillspec g[1] = {{{0, 0, 80, 80}, PH_BLUE}};
    embi_dl a, b;
    build(&a, f, 1);
    build(&b, g, 1);
    embi_damage dmg;
    embi_damage_init(&dmg);
    /* 6400 of 10000 px: 64% of the view. */
    embi_damage_compute(&dmg, &a, &b, 1.0f, 100, 100, false);
    EMB_CHECK(dmg.full);
    EMB_CHECK_EQ_INT((int)dmg.rects.len, 0);

    /* A 40 px box that becomes 70 px: the damage is the 70 px box (both boxes overlap) and the 1 px margin every item
     * gets, 51% of the view. */
    fillspec s[1] = {{{0, 0, 40, 40}, PH_RED}};
    fillspec h[1] = {{{0, 0, 70, 70}, PH_BLUE}};
    embi_dl c, sm;
    build(&sm, s, 1);
    build(&c, h, 1);
    embi_damage_compute(&dmg, &sm, &c, 1.0f, 100, 100, false);
    EMB_CHECK(!dmg.full);
    EMB_REQUIRE(dmg.rects.len == 1);
    EMB_CHECK(rect_is(&dmg.rects.data[0], 0, 0, 71, 71));
    embi_damage_free(&dmg);
    embi_dl_free(&a);
    embi_dl_free(&b);
    embi_dl_free(&c);
    embi_dl_free(&sm);
}

EMB_TEST(rects_over_half_the_view_collapse_to_their_bounds)
{
    /* Two rects of 4500 px each, apart: 90% of the view in total, so they become one bounding box, which is the whole
     * view, and the frame is a full redraw. */
    fillspec f[2] = {{{0, 0, 45, 100}, PH_RED}, {{55, 0, 45, 100}, PH_RED}};
    fillspec g[2] = {{{0, 0, 45, 100}, PH_BLUE}, {{55, 0, 45, 100}, PH_BLUE}};
    embi_dl a, b;
    build(&a, f, 2);
    build(&b, g, 2);
    embi_damage dmg;
    embi_damage_init(&dmg);
    embi_damage_compute(&dmg, &a, &b, 1.0f, 100, 100, false);
    EMB_CHECK(dmg.full);
    embi_damage_free(&dmg);
    embi_dl_free(&a);
    embi_dl_free(&b);
}

EMB_TEST(a_changed_item_clipped_away_damages_nothing)
{
    embi_dl a, b;
    memset(&a, 0, sizeof a);
    memset(&b, 0, sizeof b);
    embi_dl_init(&a);
    embi_dl_init(&b);
    embi_pst pa, pb;
    memset(&pa, 0, sizeof pa);
    memset(&pb, 0, sizeof pb);
    pa.d = &a;
    pb.d = &b;
    float cr[4] = {50, 50, 10, 10};
    float zero[4] = {0, 0, 0, 0};
    float r[4] = {0, 0, 10, 10};
    float radii[4] = {0, 0, 0, 0};
    uint32_t clip_a = embi_pb_clip(&pa, cr, zero, 0, 0);
    uint32_t clip_b = embi_pb_clip(&pb, cr, zero, 0, 0);
    EMB_CHECK(embi_pb_fill(&pa, r, radii, PH_RED, 0, clip_a));
    EMB_CHECK(embi_pb_fill(&pb, r, radii, PH_BLUE, 0, clip_b));
    embi_damage dmg;
    embi_damage_init(&dmg);
    embi_damage_compute(&dmg, &a, &b, 1.0f, 100, 100, false);
    EMB_CHECK(!dmg.any);
    EMB_CHECK(!dmg.full);
    EMB_CHECK_EQ_INT((int)dmg.rects.len, 0);
    embi_damage_free(&dmg);
    embi_dl_free(&a);
    embi_dl_free(&b);
}

EMB_TEST(page_box_color_change_damages_only_that_box)
{
    ph h1 = ph_make("<div style=\"height:10px;background:#f00\"></div>"
                    "<div style=\"height:10px;background:#00f\"></div>",
                    "");
    ph h2 = ph_make("<div style=\"height:10px;background:#f00\"></div>"
                    "<div style=\"height:10px;background:#0f0\"></div>",
                    "");
    embi_damage dmg;
    embi_damage_init(&dmg);
    embi_damage_compute(&dmg, &h1.dl, &h2.dl, 1.0f, 800, 600, false);
    EMB_CHECK(dmg.any);
    EMB_CHECK(!dmg.full);
    EMB_REQUIRE(dmg.rects.len == 1);
    EMB_CHECK(rect_is(&dmg.rects.data[0], 0, 9, 800, 21));
    embi_damage_free(&dmg);
    ph_free(&h1);
    ph_free(&h2);
}

EMB_TEST(damage_leaves_no_live_memory)
{
    size_t base = embi_mem_live();
    fillspec f[2] = {{{0, 0, 10, 10}, PH_RED}, {{20, 20, 10, 10}, PH_BLUE}};
    fillspec g[2] = {{{0, 0, 10, 10}, PH_GREEN}, {{20, 20, 10, 10}, PH_BLUE}};
    embi_dl a, b;
    build(&a, f, 2);
    build(&b, g, 2);
    embi_damage dmg;
    embi_damage_init(&dmg);
    embi_damage_compute(&dmg, &a, &b, 1.0f, 100, 100, false);
    EMB_CHECK_EQ_INT((int)dmg.rects.len, 1);
    embi_damage_free(&dmg);
    embi_dl_free(&a);
    embi_dl_free(&b);
    EMB_CHECK(embi_mem_live() == base);
}

/* The text item of a list (the first), and whether a damage rect covers its device px box. */
static bool text_item_covered(const embi_dl *d, const embi_damage *dmg, float scale)
{
    int t = ph_find(d, 0, EMBI_DI_TEXT);
    if (t < 0) {
        return false;
    }
    const float *r = d->items.data[t].rect;
    int32_t x0 = (int32_t)floorf(r[0] * scale), y0 = (int32_t)floorf(r[1] * scale);
    int32_t x1 = (int32_t)ceilf((r[0] + r[2]) * scale), y1 = (int32_t)ceilf((r[1] + r[3]) * scale);
    for (uint32_t i = 0; i < dmg->rects.len; i++) {
        const embi_drect *q = &dmg->rects.data[i];
        if (q->x0 <= x0 && q->y0 <= y0 && q->x1 >= x1 && q->y1 >= y1) {
            return true;
        }
    }
    return false;
}

EMB_TEST(text_change_with_equal_advances_damages_the_text_box)
{
    /* "10" and "11" in the same font, size and place: the item's rect, baseline and color are the same, only the glyphs
     * differ. The damage must still cover the text box (the item hash covers the shaped run's content). */
    ph h1 = ph_make("<div style=\"font-size:24px;font-family:monospace\">10</div>", "");
    ph h2 = ph_make("<div style=\"font-size:24px;font-family:monospace\">11</div>", "");
    int a = ph_find(&h1.dl, 0, EMBI_DI_TEXT), b = ph_find(&h2.dl, 0, EMBI_DI_TEXT);
    EMB_REQUIRE(a >= 0 && b >= 0);
    EMB_CHECK(h1.dl.items.data[a].rect[0] == h2.dl.items.data[b].rect[0]);
    EMB_CHECK(h1.dl.items.data[a].rect[2] == h2.dl.items.data[b].rect[2]);
    EMB_CHECK(embi_layer_item_hash(&h1.dl, (uint32_t)a, 0, 0) != embi_layer_item_hash(&h2.dl, (uint32_t)b, 0, 0));
    embi_damage dmg;
    embi_damage_init(&dmg);
    embi_damage_compute(&dmg, &h1.dl, &h2.dl, 1.0f, 800, 600, false);
    EMB_CHECK(dmg.any);
    EMB_CHECK(!dmg.full);
    EMB_CHECK(text_item_covered(&h2.dl, &dmg, 1.0f));
    embi_damage_free(&dmg);

    /* The same text again, shaped with the same faces (the documents of one runtime share its text system), is no change at
     * all. */
    ph h3 = ph_make_sharing("<div style=\"font-size:24px;font-family:monospace\">11</div>", "", &h2);
    embi_damage_compute(&dmg, &h2.dl, &h3.dl, 1.0f, 800, 600, false);
    EMB_CHECK(!dmg.any);
    EMB_CHECK_EQ_INT((int)dmg.rects.len, 0);
    embi_damage_free(&dmg);

    /* The same text shaped with another face that gives the same glyph ids and advances (here the same font loaded by
     * another text system) is a change: the content hash tells the faces apart. */
    ph h4 = ph_make("<div style=\"font-size:24px;font-family:monospace\">11</div>", "");
    embi_damage_compute(&dmg, &h2.dl, &h4.dl, 1.0f, 800, 600, false);
    EMB_CHECK(dmg.any);
    EMB_CHECK(text_item_covered(&h4.dl, &dmg, 1.0f));
    embi_damage_free(&dmg);
    ph_free(&h1);
    ph_free(&h3);
    ph_free(&h2);
    ph_free(&h4);
}

EMB_TEST(a_kind_change_damages_the_item_and_counts_every_changed_item)
{
    /* prev: red, blue, green fills. cur: a triangle where red was (a kind change), then two different fills. Three items
     * differ, so changed is 3 (it used to stop at the first). */
    fillspec f[3] = {{{0, 0, 10, 10}, PH_RED}, {{20, 20, 10, 10}, PH_BLUE}, {{50, 50, 10, 10}, PH_GREEN}};
    embi_dl a, b;
    build(&a, f, 3);
    embi_dl_init(&b);
    embi_pst p;
    memset(&p, 0, sizeof p);
    p.d = &b;
    float r0[4] = {0, 0, 10, 10}, r1[4] = {20, 20, 10, 10}, r2[4] = {50, 50, 10, 10};
    float radii[4] = {0, 0, 0, 0};
    embi_pb_triangle(&p, r0, EMBI_TRI_DOWN, PH_RED, 0, 0);
    EMB_CHECK(embi_pb_fill(&p, r1, radii, PH_RED, 0, 0));
    EMB_CHECK(embi_pb_fill(&p, r2, radii, PH_RED, 0, 0));
    EMB_REQUIRE(b.items.len == 3);
    embi_damage dmg;
    embi_damage_init(&dmg);
    embi_damage_compute(&dmg, &a, &b, 1.0f, 100, 100, false);
    EMB_CHECK(dmg.any);
    EMB_CHECK_EQ_INT((int)dmg.changed, 3);
    embi_damage_free(&dmg);
    embi_dl_free(&a);
    embi_dl_free(&b);
}

EMB_TEST(an_item_inserted_or_removed_early_damages_only_that_item)
{
    fillspec f[4] = {{{0, 0, 10, 10}, PH_RED},
                     {{20, 0, 10, 10}, PH_BLUE},
                     {{40, 0, 10, 10}, PH_GREEN},
                     {{60, 0, 10, 10}, PH_RED}};
    fillspec g[5] = {{{0, 50, 10, 10}, PH_GREEN}, f[0], f[1], f[2], f[3]};
    embi_dl a, b;
    build(&a, f, 4);
    build(&b, g, 5);
    embi_damage dmg;
    embi_damage_init(&dmg);
    /* Inserted first: later items shift by one index in the group but are unchanged. */
    embi_damage_compute(&dmg, &a, &b, 1.0f, 200, 100, false);
    EMB_CHECK(dmg.any && !dmg.full);
    EMB_REQUIRE(dmg.rects.len == 1);
    EMB_CHECK(rect_is(&dmg.rects.data[0], 0, 49, 11, 61));
    EMB_CHECK_EQ_INT((int)dmg.changed, 1);
    /* Removed first: the same rect. */
    embi_damage_compute(&dmg, &b, &a, 1.0f, 200, 100, false);
    EMB_REQUIRE(dmg.rects.len == 1);
    EMB_CHECK(rect_is(&dmg.rects.data[0], 0, 49, 11, 61));
    EMB_CHECK_EQ_INT((int)dmg.changed, 1);
    embi_damage_free(&dmg);
    embi_dl_free(&a);
    embi_dl_free(&b);
}

static void add_ctx(embi_dl *d, uint32_t first, uint32_t end)
{
    embi_dctx c = {first, end, 0};
    embi_vec_push(&d->ctxs, c);
}

EMB_TEST(a_context_inserted_early_does_not_damage_the_later_ones)
{
    fillspec f[4] = {{{0, 0, 10, 10}, PH_RED},
                     {{20, 0, 10, 10}, PH_BLUE},
                     {{40, 0, 10, 10}, PH_GREEN},
                     {{60, 0, 10, 10}, PH_RED}};
    fillspec g[5] = {{{0, 50, 10, 10}, PH_GREEN}, f[0], f[1], f[2], f[3]};
    embi_dl a, b;
    build(&a, f, 4);
    build(&b, g, 5);
    add_ctx(&a, 0, 4);
    add_ctx(&a, 0, 2);
    add_ctx(&a, 2, 4);
    add_ctx(&b, 0, 5);
    add_ctx(&b, 0, 1);
    add_ctx(&b, 1, 3);
    add_ctx(&b, 3, 5);
    embi_damage dmg;
    embi_damage_init(&dmg);
    embi_damage_compute(&dmg, &a, &b, 1.0f, 200, 100, false);
    EMB_REQUIRE(dmg.rects.len == 1);
    EMB_CHECK(rect_is(&dmg.rects.data[0], 0, 49, 11, 61));
    /* A change inside the second of two kept contexts, after an inserted one, damages that item only. */
    fillspec h[5] = {g[0], f[0], f[1], f[2], {{60, 0, 10, 10}, PH_BLUE}};
    embi_dl c;
    build(&c, h, 5);
    add_ctx(&c, 0, 5);
    add_ctx(&c, 0, 1);
    add_ctx(&c, 1, 3);
    add_ctx(&c, 3, 5);
    embi_damage_compute(&dmg, &b, &c, 1.0f, 200, 100, false);
    EMB_REQUIRE(dmg.rects.len == 1);
    EMB_CHECK(rect_is(&dmg.rects.data[0], 59, 0, 71, 11));
    embi_damage_free(&dmg);
    embi_dl_free(&a);
    embi_dl_free(&b);
    embi_dl_free(&c);
}

EMB_TEST(text_damage_covers_overhang_beyond_the_fragment_box)
{
    ph h1 = ph_make("<div style=\"font-size:24px;font-family:monospace;font-style:italic\">fj</div>", "");
    ph h2 = ph_make("<div style=\"font-size:24px;font-family:monospace;font-style:italic\">fl</div>", "");
    embi_damage dmg;
    embi_damage_init(&dmg);
    embi_damage_compute(&dmg, &h1.dl, &h2.dl, 1.0f, 800, 600, false);
    int t = ph_find(&h1.dl, 0, EMBI_DI_TEXT);
    EMB_REQUIRE(t >= 0 && dmg.rects.len >= 1);
    const float *r = h1.dl.items.data[t].rect;
    float pad = 0.25f * r[3];
    /* The rect covers the text box plus a quarter of its height on every side (clamped to the view). */
    const embi_drect *q = &dmg.rects.data[0];
    EMB_CHECK((float)q->x0 <= fmaxf(0.0f, r[0] - pad) && (float)q->y0 <= fmaxf(0.0f, r[1] - pad));
    EMB_CHECK((float)q->x1 >= r[0] + r[2] + pad && (float)q->y1 >= r[1] + r[3] + pad);
    embi_damage_free(&dmg);
    ph_free(&h1);
    ph_free(&h2);
}

static bool match_gif(void *user, embi_str url)
{
    (void)user;
    return url.len == 5 && memcmp(url.ptr, "a.gif", 5) == 0;
}

/* W6c: an animated image that changed its frame has the same item hash, so the compare finds nothing; its rects are added
 * by URL, and only for the items that draw that URL. */
EMB_TEST(animated_image_frame_damages_only_its_image_rects)
{
    embi_dl b;
    memset(&b, 0, sizeof b);
    embi_dl_init(&b);
    embi_pst p;
    memset(&p, 0, sizeof p);
    p.d = &b;
    float radii[4] = {0, 0, 0, 0};
    float fill[4] = {0, 0, 100, 10};
    float r1[4] = {10, 20, 30, 40}, r2[4] = {60, 70, 20, 20}, r3[4] = {5, 5, 4, 4};
    float uv[4] = {0, 0, 1, 1};
    EMB_CHECK(embi_pb_fill(&p, fill, radii, PH_RED, 0, 0));
    embi_pb_image(&p, (embi_str){"a.gif", 5}, r1, uv, 0xFFFFFFFFu, false, 0, 0);
    embi_pb_image(&p, (embi_str){"b.png", 5}, r3, uv, 0xFFFFFFFFu, false, 0, 0);
    embi_pb_image(&p, (embi_str){"a.gif", 5}, r2, uv, 0xFFFFFFFFu, false, 0, 0);
    embi_damage dmg;
    embi_damage_init(&dmg);
    embi_damage_compute(&dmg, &b, &b, 1.0f, 200, 200, false);
    EMB_CHECK(!dmg.any);
    embi_damage_add_images(&dmg, &b, 1.0f, 200, 200, match_gif, nullptr);
    EMB_CHECK(dmg.any);
    EMB_CHECK(!dmg.full);
    EMB_CHECK_EQ_INT((int)dmg.rects.len, 2);
    bool one = false, two = false;
    for (uint32_t i = 0; i < dmg.rects.len; i++) {
        const embi_drect *r = &dmg.rects.data[i];
        one = one || (r->x0 <= 10 && r->y0 <= 20 && r->x1 >= 40 && r->y1 >= 60 && r->x1 <= 42 && r->y1 <= 62);
        two = two || (r->x0 <= 60 && r->y0 <= 70 && r->x1 >= 80 && r->y1 >= 90 && r->x1 <= 82 && r->y1 <= 92);
    }
    EMB_CHECK(one && two); /* b.png at (5, 5) is not damaged */
    EMB_CHECK(dmg.area < 3000);
    embi_damage_free(&dmg);
    embi_dl_free(&b);
}

/* TSHIMUAF: the list on screen is compared after the next layout, whose text-cache sweep frees the shaped runs the old
 * list points at (the text of a rebuilt tree that the new layout does not use). The old items' hashes must not read them:
 * under ASan this was a heap-use-after-free in embi_tshim_content_hash. */
EMB_TEST(previous_list_hashes_survive_the_text_cache_sweep)
{
    ph h = ph_make("<style>.a{font-size:20px}.b{font-size:31px}</style><div id=d class=a>sweep me <b>and me</b></div>"
                   "<div id=e>stays</div>", "");

    embi_dl_free(&h.dl);
    embi_paint_cfg cfg = {nullptr, nullptr, 0xFF1A73E8u, 800.0f, 600.0f, 1.0f};
    embi_dl old, cur;
    embi_dl_init(&old);
    embi_dl_init(&cur);
    embi_paint_document(&old, h.eng, h.doc, &cfg);
    uint32_t n = old.items.len;
    EMB_REQUIRE(n > 0 && ph_find(&old, 0, EMBI_DI_TEXT) >= 0);
    uint64_t *before = SDL_malloc(n * sizeof *before);
    for (uint32_t i = 0; i < n; i++) {
        before[i] = embi_layer_item_hash(&old, i, 0.0f, 0.0f);
    }
    /* A new size: the tree is built again and the runs of the old size are swept at the end of the layout. */
    embi_element *el = ph_id(&h, "d");
    EMB_REQUIRE(el != nullptr);
    EMB_REQUIRE(embi_el_set_attribute(el, (embi_str){"class", 5}, embi_dstr_from_utf8(h.doc->slab, (embi_str){"b", 1})) ==
                EMBI_DOM_OK);
    embi_layout_invalidate_all(h.eng, h.doc); /* a full build, the only kind that sweeps (a kept tree keeps its runs) */
    (void)embi_layout_document(h.eng, h.doc);
    embi_paint_document(&cur, h.eng, h.doc, &cfg);
    for (uint32_t i = 0; i < n; i++) {
        EMB_CHECK(embi_layer_item_hash(&old, i, 0.0f, 0.0f) == before[i]);
    }
    embi_damage dmg;
    embi_damage_init(&dmg);
    embi_damage_compute(&dmg, &old, &cur, 1.0f, 800, 600, false);
    EMB_CHECK(dmg.any);
    embi_damage_free(&dmg);
    SDL_free(before);
    embi_dl_free(&old);
    embi_dl_free(&cur);
    memset(&h.dl, 0, sizeof h.dl);
    embi_dl_init(&h.dl);
    ph_free(&h);
}

/* The exact damage keeps the rect of each changed item: more rects than the merged damage keeps stay apart (the merged damage
 * joins them into a few boxes, which hold pixels between them that did not change), and a large area is no full redraw. */
EMB_TEST(exact_damage_keeps_each_changed_item_apart)
{
    fillspec f[70], g[70];
    for (uint32_t i = 0; i < 70; i++) {
        const float x = (float)(i % 10u) * 10.0f, y = (float)(i / 10u) * 12.0f;
        f[i] = (fillspec){{x, y, 4, 4}, PH_RED};
        g[i] = (fillspec){{x, y, 4, 4}, PH_BLUE};
    }
    embi_dl a, b;
    build(&a, f, 70);
    build(&b, g, 70);
    embi_damage merged, exact;
    embi_damage_init(&merged);
    embi_damage_init(&exact);
    embi_damage_compute(&merged, &a, &b, 1.0f, 400, 400, false);
    embi_damage_compute_exact(&exact, &a, &b, 1.0f, 400, 400);
    const embi_drect gap = {6, 0, 8, 4}; /* between the first two items */
    EMB_CHECK(!merged.full && merged.rects.len >= 1 && merged.rects.len <= 16);
    for (uint32_t i = 0; i < exact.rects.len; i++) {
        EMB_CHECK(embi_drect_covered(&exact.rects.data[i], merged.rects.data, merged.rects.len));
    }
    EMB_CHECK(exact.any && !exact.full);
    EMB_CHECK_EQ_INT((int)exact.rects.len, 140); /* each item as it was and as it is */
    EMB_CHECK(rect_is(&exact.rects.data[0], 0, 0, 5, 5));
    EMB_CHECK(!embi_drect_covered(&gap, exact.rects.data, exact.rects.len));
    /* most of the view: still the rects */
    fillspec big_f[2] = {{{0, 0, 100, 40}, PH_RED}, {{0, 50, 100, 40}, PH_RED}};
    fillspec big_g[2] = {{{0, 0, 100, 40}, PH_BLUE}, {{0, 50, 100, 40}, PH_BLUE}};
    embi_dl c, d;
    build(&c, big_f, 2);
    build(&d, big_g, 2);
    embi_damage_compute(&merged, &c, &d, 1.0f, 100, 100, false);
    embi_damage_compute_exact(&exact, &c, &d, 1.0f, 100, 100);
    EMB_CHECK(merged.full);
    EMB_CHECK(!exact.full);
    EMB_CHECK_EQ_INT((int)exact.rects.len, 4);
    embi_damage_free(&merged);
    embi_damage_free(&exact);
    embi_dl_free(&a);
    embi_dl_free(&b);
    embi_dl_free(&c);
    embi_dl_free(&d);
}

/* The box of id in device px at scale 1, as a damage rect. */
static embi_drect box_rect(ph *h, const char *id)
{
    embi_rectf r = {0, 0, 0, 0};
    EMB_CHECK(embi_layout_border_box(h->eng, ph_id(h, id), &r));
    return (embi_drect){(int32_t)floorf(r.x), (int32_t)floorf(r.y), (int32_t)ceilf(r.x + r.w), (int32_t)ceilf(r.y + r.h)};
}

/* A group (an opacity) whose content shrinks: its end moves, but the exact damage holds only what changed in it, not the
 * items of the group that stayed as they were. */
EMB_TEST(exact_damage_of_a_group_that_shrinks_is_what_changed_in_it)
{
    ph h1 = ph_make("<div style=\"position:relative;opacity:.9;transform:translateX(2px)\">"
                    "<div id=a style=\"position:relative;height:20px;background:#f00\"></div>"
                    "<div id=b style=\"position:relative;height:20px;background:#00f\"></div>"
                    "<div id=c style=\"position:relative;height:20px;background:#0f0;transform:translateX(3px);opacity:.5\">c</div></div>",
                    "");
    ph h2 = ph_make("<div style=\"position:relative;opacity:.9;transform:translateX(2px)\">"
                    "<div id=a style=\"position:relative;height:20px;background:#f00\"></div>"
                    "<div id=b style=\"position:relative;height:20px;background:#00f\"></div>"
                    "<div id=c style=\"position:relative;height:20px;background:#0f0;transform:translateX(3px)\">c</div></div>",
                    "");
    embi_damage merged, exact;
    embi_damage_init(&merged);
    embi_damage_init(&exact);
    embi_damage_compute(&merged, &h1.dl, &h2.dl, 1.0f, 800, 600, false);
    embi_damage_compute_exact(&exact, &h1.dl, &h2.dl, 1.0f, 800, 600);
    /* rows in y: the boxes move in x by their transforms */
    const embi_drect a = box_rect(&h2, "a"), c = box_rect(&h2, "c");
    int32_t mtop = 1 << 30, etop = 1 << 30, ebot = 0;
    for (uint32_t i = 0; i < merged.rects.len; i++) {
        mtop = merged.rects.data[i].y0 < mtop ? merged.rects.data[i].y0 : mtop;
    }
    for (uint32_t i = 0; i < exact.rects.len; i++) {
        etop = exact.rects.data[i].y0 < etop ? exact.rects.data[i].y0 : etop;
        ebot = exact.rects.data[i].y1 > ebot ? exact.rects.data[i].y1 : ebot;
    }
    EMB_CHECK(merged.any && !merged.full && mtop <= a.y0); /* the whole group */
    EMB_CHECK(exact.any && !exact.full);
    /* c and its text (which may overhang by a quarter of its height), not a or b */
    const embi_drect b = box_rect(&h2, "b");
    EMB_CHECK(etop > b.y0 + 8 && etop <= c.y0 && ebot >= c.y1);
    embi_damage_free(&merged);
    embi_damage_free(&exact);
    ph_free(&h1);
    ph_free(&h2);
}

/* An item that leaves a group (or comes into one) is drawn under another effect, although it is the same item in the same
 * order and the group (two items left in it, so it stays a group) has the same effect: the exact damage holds it. */
EMB_TEST(exact_damage_holds_an_item_that_leaves_a_group)
{
    ph h1 = ph_make("<div style=\"opacity:.5\"><div id=a style=\"height:20px;background:#f00\">a</div>"
                    "<div id=b style=\"height:20px;background:#00f\"></div></div>"
                    "<div id=c style=\"height:20px;background:#0f0\"></div>",
                    "");
    ph h2 = ph_make("<div style=\"opacity:.5\"><div id=a style=\"height:20px;background:#f00\">a</div></div>"
                    "<div id=b style=\"height:20px;background:#00f\"></div>"
                    "<div id=c style=\"height:20px;background:#0f0\"></div>",
                    "");
    embi_damage exact;
    embi_damage_init(&exact);
    for (int k = 0; k < 2; k++) {
        embi_damage_compute_exact(&exact, k == 0 ? &h1.dl : &h2.dl, k == 0 ? &h2.dl : &h1.dl, 1.0f, 800, 600);
        const embi_drect b = box_rect(&h2, "b"), c = box_rect(&h2, "c");
        EMB_CHECK(exact.any && !exact.full);
        EMB_CHECK(embi_drect_covered(&b, exact.rects.data, exact.rects.len));
        EMB_CHECK(!embi_drect_covered(&c, exact.rects.data, exact.rects.len));
    }
    embi_damage_free(&exact);
    ph_free(&h1);
    ph_free(&h2);
}

/* A grid of n distinct fills (more than the aligner's table holds), as a list with some of them left out, changed or added. */
static void grid_list(embi_dl *d, uint32_t n, const uint32_t *skip, uint32_t nskip, const uint32_t *recolor, uint32_t nrec, uint32_t extra)
{
    fillspec f[1500];
    uint32_t k = 0;
    for (uint32_t i = 0; i < n && k < 1450; i++) {
        bool drop = false, rec = false;
        for (uint32_t s = 0; s < nskip; s++) {
            drop = drop || skip[s] == i;
        }
        for (uint32_t s = 0; s < nrec; s++) {
            rec = rec || recolor[s] == i;
        }
        if (drop) {
            continue;
        }
        /* items 205 and 206 are the same fill twice: a value that occurs twice anchors nothing */
        const uint32_t at = i == 206 ? 205 : i;
        const float x = (float)(at % 20) * 30.0f, y = (float)(at / 20) * 30.0f;
        f[k++] = (fillspec){{x, y, 20, 20}, rec ? 0xFF00FF00u : 0xFF000000u | (at * 0x00010203u & 0x00FFFFFFu) | 0x00101010u};
    }
    for (uint32_t e = 0; e < extra; e++) {
        f[k++] = (fillspec){{(float)e * 40.0f, 5.0f, 8, 8}, 0xFFAA5500u};
    }
    build(d, f, k);
}

/* Does every rect of the exact damage lie inside the damage? */
static bool covers_exact(const embi_damage *dmg, const embi_damage *ex)
{
    if (dmg->full) {
        return true;
    }
    for (uint32_t i = 0; i < ex->rects.len; i++) {
        if (!embi_drect_covered(&ex->rects.data[i], dmg->rects.data, dmg->rects.len)) {
            return false;
        }
    }
    return true;
}

EMB_TEST(a_long_list_damages_what_changed_and_leaves_the_far_items_alone)
{
    embi_dl a, b;
    /* 1200 items (a table of 1.4 million cells, more than the aligner makes): items 3 and 4 are left out, 7 changes color, two are added at the end */
    const uint32_t skip[2] = {3, 4}, rec[1] = {7};
    grid_list(&a, 1200, nullptr, 0, nullptr, 0, 0);
    grid_list(&b, 1200, skip, 2, rec, 1, 2);
    embi_damage dmg, ex;
    embi_damage_init(&dmg);
    embi_damage_init(&ex);
    embi_damage_compute(&dmg, &a, &b, 1.0f, 600, 1900, false);
    embi_damage_compute_exact(&ex, &a, &b, 1.0f, 600, 450);
    EMB_CHECK(dmg.any && !dmg.full);
    EMB_CHECK(ex.rects.len >= 3);
    EMB_CHECK(covers_exact(&dmg, &ex)); /* every pixel that differs is damaged */
    /* the items 3, 4 and 7 are in row 0, 30 px apart; the grid's last rows are not touched (the added items are on row 0) */
    for (uint32_t i = 0; i < dmg.rects.len; i++) {
        EMB_CHECK(dmg.rects.data[i].y1 < 100);
    }
    EMB_CHECK((double)dmg.area < 0.2 * 600.0 * 1900.0);
    /* the same lists the other way round */
    embi_damage_compute(&dmg, &b, &a, 1.0f, 600, 1900, false);
    embi_damage_compute_exact(&ex, &b, &a, 1.0f, 600, 450);
    EMB_CHECK(covers_exact(&dmg, &ex));
    for (uint32_t i = 0; i < dmg.rects.len; i++) {
        EMB_CHECK(dmg.rects.data[i].y1 < 100);
    }
    /* equal long lists: nothing */
    embi_dl c;
    grid_list(&c, 1200, nullptr, 0, nullptr, 0, 0);
    embi_damage_compute(&dmg, &a, &c, 1.0f, 600, 1900, false);
    EMB_CHECK(!dmg.any);
    embi_damage_free(&dmg);
    embi_damage_free(&ex);
    embi_dl_free(&a);
    embi_dl_free(&b);
    embi_dl_free(&c);
}

EMB_TEST(a_long_list_with_one_far_change_damages_only_that_item)
{
    embi_dl a, b;
    const uint32_t rec[1] = {1187};
    grid_list(&a, 1200, nullptr, 0, nullptr, 0, 0);
    grid_list(&b, 1200, nullptr, 0, rec, 1, 0);
    embi_damage dmg;
    embi_damage_init(&dmg);
    embi_damage_compute(&dmg, &a, &b, 1.0f, 600, 1900, false);
    EMB_REQUIRE(dmg.rects.len == 1);
    /* item 1187: column 7, row 59 */
    EMB_CHECK(rect_is(&dmg.rects.data[0], 7 * 30 - 1, 59 * 30 - 1, 7 * 30 + 21, 59 * 30 + 21));
    embi_damage_free(&dmg);
    embi_dl_free(&a);
    embi_dl_free(&b);
}

EMB_TEST(equal_items_between_two_changes_are_matched_inside_the_gap)
{
    embi_dl a, b;
    const uint32_t skip[1] = {203}, rec[1] = {204};
    grid_list(&a, 1200, nullptr, 0, nullptr, 0, 0);
    grid_list(&b, 1200, skip, 1, rec, 1, 0);
    embi_damage dmg, ex;
    embi_damage_init(&dmg);
    embi_damage_init(&ex);
    embi_damage_compute(&dmg, &a, &b, 1.0f, 600, 1900, false);
    embi_damage_compute_exact(&ex, &a, &b, 1.0f, 600, 1900);
    EMB_CHECK(dmg.any && !dmg.full && covers_exact(&dmg, &ex));
    /* the two equal fills after the changed ones are not damaged: item 205 is at x 150 */
    for (uint32_t i = 0; i < dmg.rects.len; i++) {
        EMB_CHECK(dmg.rects.data[i].x1 < 150);
    }
    embi_damage_free(&dmg);
    embi_damage_free(&ex);
    embi_dl_free(&a);
    embi_dl_free(&b);
}

/* A run of lists compared one after the other keeps the hashes of each new list for the next compare: the rects equal those of
 * compares that hash both lists afresh, also after the damage was set by something else in between (the kept hashes are
 * dropped) and when the list changed its length. */
EMB_TEST(kept_hashes_give_the_same_damage_as_fresh_ones)
{
    fillspec s0[6] = {{{0, 0, 10, 10}, PH_RED},     {{20, 0, 10, 10}, PH_BLUE},  {{40, 0, 10, 10}, PH_GREEN},
                      {{60, 0, 10, 10}, PH_RED},    {{80, 0, 10, 10}, PH_BLUE},  {{0, 40, 10, 10}, PH_GREEN}};
    fillspec s1[6] = {{{0, 0, 10, 10}, PH_RED},     {{20, 0, 10, 10}, PH_GREEN}, {{40, 0, 10, 10}, PH_GREEN},
                      {{60, 0, 10, 10}, PH_RED},    {{80, 0, 10, 10}, PH_BLUE},  {{0, 40, 10, 10}, PH_GREEN}};
    fillspec s2[5] = {{{0, 0, 10, 10}, PH_RED},     {{20, 0, 10, 10}, PH_GREEN}, {{40, 0, 10, 10}, PH_GREEN},
                      {{60, 0, 10, 10}, PH_BLUE},   {{0, 40, 10, 10}, PH_GREEN}};
    fillspec s3[5] = {{{0, 0, 10, 10}, PH_BLUE},    {{20, 0, 10, 10}, PH_GREEN}, {{40, 0, 10, 10}, PH_GREEN},
                      {{60, 0, 10, 10}, PH_BLUE},   {{0, 40, 10, 10}, PH_GREEN}};
    embi_dl l[4];
    build(&l[0], s0, 6);
    build(&l[1], s1, 6);
    build(&l[2], s2, 5);
    build(&l[3], s3, 5);
    embi_damage kept, fresh;
    embi_damage_init(&kept);
    embi_damage_init(&fresh);
    for (int round = 0; round < 2; round++) {
        for (int i = 0; i < 3; i++) {
            embi_damage_compute_kept(&kept, &l[i], &l[i + 1], 1.0f, 100, 100, false);
            if (i == 0) {
                EMB_CHECK(!round || kept.hash_valid); /* the second round starts from the hashes of the last compare of the first */
            }
            EMB_CHECK(kept.hash_valid && kept.item_hash.len == l[i + 1].items.len);
            embi_damage_free(&fresh);
            embi_damage_init(&fresh);
            embi_damage_compute(&fresh, &l[i], &l[i + 1], 1.0f, 100, 100, false);
            EMB_CHECK(kept.any == fresh.any && kept.full == fresh.full && kept.area == fresh.area &&
                      kept.rects.len == fresh.rects.len);
            for (uint32_t k = 0; k < kept.rects.len && k < fresh.rects.len; k++) {
                EMB_CHECK(memcmp(&kept.rects.data[k], &fresh.rects.data[k], sizeof kept.rects.data[k]) == 0);
            }
        }
        /* the damage set by something else drops the hashes; the next compare hashes the old list afresh */
        embi_damage_set_full(&kept, 100, 100, 1);
        EMB_CHECK(!kept.hash_valid);
        embi_damage_compute_kept(&kept, &l[3], &l[0], 1.0f, 100, 100, false);
        embi_damage_compute(&fresh, &l[3], &l[0], 1.0f, 100, 100, false);
        EMB_CHECK(kept.area == fresh.area && kept.rects.len == fresh.rects.len);
        const float one[1][4] = {{0, 0, 5, 5}};
        embi_damage_set_page_rects(&kept, one, 1, 1.0f, 100, 100);
        EMB_CHECK(!kept.hash_valid);
    }
    /* hashes of a list of another length than the old list of the compare are not used (a view out of step) */
    embi_damage_compute_kept(&kept, &l[0], &l[1], 1.0f, 100, 100, false);
    embi_damage_compute_kept(&kept, &l[2], &l[3], 1.0f, 100, 100, false);
    embi_damage_compute(&fresh, &l[2], &l[3], 1.0f, 100, 100, false);
    EMB_CHECK(kept.area == fresh.area && kept.rects.len == fresh.rects.len && kept.area > 0);
    /* a stale kept list (another list of the same length than the one the hashes belong to) is the caller's to drop: after a
     * forced full the hashes are gone */
    embi_damage_compute_kept(&kept, &l[0], &l[1], 1.0f, 100, 100, true);
    EMB_CHECK(kept.full && !kept.hash_valid);
    embi_damage_free(&kept);
    embi_damage_free(&fresh);
    for (int i = 0; i < 4; i++) {
        embi_dl_free(&l[i]);
    }
}

/* A longest match is kept for the exact damage: two unique items that swap places around many equal ones. A match anchored on the
 * unique items would line up the two of them and leave the equal ones unmatched; the exact damage must leave them alone. */
EMB_TEST(the_exact_damage_uses_a_longest_match)
{
    fillspec fa[102], fb[102];
    fa[0] = (fillspec){{0, 0, 10, 10}, PH_RED};
    fb[101] = fa[0];
    fa[101] = (fillspec){{400, 0, 10, 10}, PH_BLUE};
    fb[0] = fa[101];
    for (int i = 1; i < 101; i++) {
        fa[i] = fb[i] = (fillspec){{200, 0, 10, 10}, PH_GREEN};
    }
    embi_dl a, b;
    build(&a, fa, 102);
    build(&b, fb, 102);
    embi_damage ex;
    embi_damage_init(&ex);
    embi_damage_compute_exact(&ex, &a, &b, 1.0f, 600, 100);
    EMB_CHECK(ex.any && !ex.full);
    for (uint32_t i = 0; i < ex.rects.len; i++) {
        EMB_CHECK(ex.rects.data[i].x1 <= 12 || ex.rects.data[i].x0 >= 398); /* the equal items at x 200 are not damaged */
    }
    embi_damage_free(&ex);
    embi_dl_free(&a);
    embi_dl_free(&b);
}

/* A list that comes in the opposite order of the other: every match leaves two big stretches to match again. Matching is
 * bounded in depth, so it takes about the time of one level, and the damage still covers the exact damage. */
EMB_TEST(a_reversed_long_list_is_matched_in_bounded_time)
{
    enum { N = 20000 };
    fillspec *fa = SDL_malloc(N * sizeof *fa), *fb = SDL_malloc(N * sizeof *fb);
    EMB_REQUIRE(fa != nullptr && fb != nullptr);
    for (uint32_t i = 0; i < N; i++) {
        fa[i] = (fillspec){{(float)(i % 100) * 12.0f, (float)(i / 100) * 3.0f, 10, 10}, 0xFF000000u | (i * 2654435u & 0xFFFFFFu)};
    }
    for (uint32_t i = 0; i < N; i++) {
        fb[i] = fa[N - 1 - i];
    }
    embi_dl a, b;
    build(&a, fa, N);
    build(&b, fb, N);
    embi_damage dmg, ex;
    embi_damage_init(&dmg);
    embi_damage_init(&ex);
    const uint64_t t0 = SDL_GetTicks();
    embi_damage_compute(&dmg, &a, &b, 1.0f, 1200, 720, false);
    const uint64_t ms = SDL_GetTicks() - t0;
    EMB_CHECK(ms < 1500); /* a match as deep as the list is long took many seconds */
    embi_damage_compute_exact(&ex, &a, &b, 1.0f, 1200, 720);
    EMB_CHECK(dmg.any && covers_exact(&dmg, &ex));
    embi_damage_free(&dmg);
    embi_damage_free(&ex);
    embi_dl_free(&a);
    embi_dl_free(&b);
    SDL_free(fa);
    SDL_free(fb);
}

/* ------------------------------------------------------------------ fills that move, borders, clips */

/* An item of kind k at (x, y, w, h) with the same radius at each corner, in transform xf under clip. */
static embi_ditem item_at(uint8_t k, float x, float y, float w, float h, float rad, uint32_t rgba, uint32_t xf, uint32_t clip)
{
    embi_ditem it;
    memset(&it, 0, sizeof it);
    it.kind = k;
    it.rect[0] = x;
    it.rect[1] = y;
    it.rect[2] = w;
    it.rect[3] = h;
    for (int q = 0; q < 4; q++) {
        it.radii[q] = rad;
        it.colors[q] = rgba;
    }
    it.xform = xf;
    it.clip = clip;
    return it;
}

static uint32_t clip_at(embi_dl *d, float x, float y, float w, float h, float rad, uint32_t parent)
{
    embi_dclip k = {{x, y, w, h}, {rad, rad, rad, rad}, 0, parent};
    embi_vec_push(&d->clips, k);
    return d->clips.len - 1;
}

/* Whether the damage covers every whole px inside one of the rects (x0, y0, x1, y1) and outside the other: those px change. */
static bool covers_moved_px(const embi_damage *dmg, const float a[4], const float b[4], int32_t vw, int32_t vh)
{
    if (dmg->full) {
        return true;
    }
    for (int32_t y = 0; y < vh; y++) {
        for (int32_t x = 0; x < vw; x++) {
            const float cx = (float)x + 0.5f, cy = (float)y + 0.5f;
            const bool in_a = cx > a[0] && cx < a[2] && cy > a[1] && cy < a[3];
            const bool in_b = cx > b[0] && cx < b[2] && cy > b[1] && cy < b[3];
            const embi_drect px = {x, y, x + 1, y + 1};
            if (in_a != in_b && !embi_drect_covered(&px, dmg->rects.data, dmg->rects.len)) {
                return false;
            }
        }
    }
    return true;
}

/* A rounded fill that moves by a few px keeps its pairing with itself: what it damages is strips along its edges, which cover
 * every px it left or came to, and far less than its two boxes. */
EMB_TEST(a_moved_fill_damages_strips_along_the_edges_that_moved)
{
    embi_dl a, b;
    embi_dl_init(&a);
    embi_dl_init(&b);
    embi_vec_push(&a.items, item_at(EMBI_DI_FILL, 0, 0, 400, 300, 0, PH_WHITE, 0, 0));
    embi_vec_push(&b.items, item_at(EMBI_DI_FILL, 0, 0, 400, 300, 0, PH_WHITE, 0, 0));
    embi_vec_push(&a.items, item_at(EMBI_DI_FILL, 40, 30, 200, 150, 6, PH_RED, 0, 0));
    embi_vec_push(&b.items, item_at(EMBI_DI_FILL, 43, 30, 200, 150, 6, PH_RED, 0, 0));
    embi_damage dmg, ex;
    embi_damage_init(&dmg);
    embi_damage_init(&ex);
    embi_damage_compute(&dmg, &a, &b, 1.0f, 400, 300, false);
    embi_damage_compute_exact(&ex, &a, &b, 1.0f, 400, 300);
    const float ra[4] = {40, 30, 240, 180}, rb[4] = {43, 30, 243, 180};
    EMB_CHECK(dmg.any && !dmg.full && dmg.rects.len == 2);
    EMB_CHECK(covers_moved_px(&dmg, ra, rb, 400, 300) && covers_exact(&dmg, &ex));
    /* two strips of (3 px moved + 6 px corner + 1 px fringe each side) x (150 + 2) px */
    EMB_CHECK(dmg.area <= 2u * 11u * 152u && dmg.area < 203u * 150u / 4u);
    SDL_Log("a fill moved by 3 px: %llu px damaged of the %u px of its boxes' bounds", (unsigned long long)dmg.area, 203u * 150u);
    /* other corners: no pairing, both boxes */
    b.items.data[1].radii[0] = 7;
    embi_damage_compute(&dmg, &a, &b, 1.0f, 400, 300, false);
    EMB_CHECK(dmg.rects.len == 1 && rect_is(&dmg.rects.data[0], 39, 29, 244, 181));
    embi_damage_free(&dmg);
    embi_damage_free(&ex);
    embi_dl_free(&a);
    embi_dl_free(&b);
}

/* A fill that grows under a rounded clip, and a fill whose clip moves: the strips cover the px that changed, and stay inside the
 * clips. */
EMB_TEST(a_fill_resized_or_reclipped_damages_what_changed_inside_its_clips)
{
    embi_dl a, b;
    embi_dl_init(&a);
    embi_dl_init(&b);
    const uint32_t ka = clip_at(&a, 100, 50, 200, 100, 12, 0), kb = clip_at(&b, 100, 50, 200, 100, 12, 0);
    embi_vec_push(&a.items, item_at(EMBI_DI_FILL, 90, 40, 120, 120, 0, PH_BLUE, 0, ka));
    embi_vec_push(&b.items, item_at(EMBI_DI_FILL, 90, 40, 170, 120, 0, PH_BLUE, 0, kb));
    embi_damage dmg;
    embi_damage_init(&dmg);
    embi_damage_compute(&dmg, &a, &b, 1.0f, 400, 300, false);
    const float ea[4] = {100, 50, 210, 150}, eb[4] = {100, 50, 260, 150}; /* what the clip leaves of each */
    EMB_CHECK(dmg.any && !dmg.full && covers_moved_px(&dmg, ea, eb, 400, 300));
    for (uint32_t i = 0; i < dmg.rects.len; i++) {
        const embi_drect *q = &dmg.rects.data[i];
        EMB_CHECK(q->x0 >= 99 && q->y0 >= 49 && q->x1 <= 301 && q->y1 <= 151);
    }
    EMB_CHECK(dmg.area < 60u * 102u);
    SDL_Log("a fill grown by 50 px under a rounded clip: %llu px damaged", (unsigned long long)dmg.area);
    /* the clip moves in on the left and the top, the fill stays */
    embi_dl c, d;
    embi_dl_init(&c);
    embi_dl_init(&d);
    const uint32_t kc = clip_at(&c, 100, 50, 200, 100, 0, 0), kd = clip_at(&d, 106, 54, 194, 96, 0, 0);
    embi_vec_push(&c.items, item_at(EMBI_DI_FILL, 90, 40, 300, 200, 0, PH_BLUE, 0, kc));
    embi_vec_push(&d.items, item_at(EMBI_DI_FILL, 90, 40, 300, 200, 0, PH_BLUE, 0, kd));
    embi_damage_compute(&dmg, &c, &d, 1.0f, 400, 300, false);
    const float ec[4] = {100, 50, 300, 150}, ed[4] = {106, 54, 300, 150};
    EMB_CHECK(dmg.any && !dmg.full && covers_moved_px(&dmg, ec, ed, 400, 300));
    EMB_CHECK(dmg.area < 2u * 12u * 102u);
    /* the clip keeps its place and its corners grow round: the corner px (104, 54) is drawn before (radius 12) and not
     * after (radius 20), so the fills are not paired by their moved edges (there are none) */
    d.clips.data[kd] = c.clips.data[kc];
    for (int q = 0; q < 4; q++) {
        c.clips.data[kc].radii[q] = 12;
        d.clips.data[kd].radii[q] = 20;
    }
    embi_damage_compute(&dmg, &c, &d, 1.0f, 400, 300, false);
    const embi_drect corner = {104, 54, 105, 55};
    EMB_CHECK(dmg.any && !dmg.full && embi_drect_covered(&corner, dmg.rects.data, dmg.rects.len));
    /* one corner of the clip changes and the edges' largest radii do not (10, 5, 5, 0 to 10, 0, 5, 0) while the fill moves:
     * the corner px (299, 50) is cut before and drawn after */
    const float r1[4] = {10, 5, 5, 0}, r2[4] = {10, 0, 5, 0};
    memcpy(c.clips.data[kc].radii, r1, sizeof r1);
    memcpy(d.clips.data[kd].radii, r2, sizeof r2);
    d.items.data[0].rect[0] = 93;
    embi_damage_compute(&dmg, &c, &d, 1.0f, 400, 300, false);
    const embi_drect tr = {299, 50, 300, 51};
    EMB_CHECK(dmg.any && !dmg.full && embi_drect_covered(&tr, dmg.rects.data, dmg.rects.len));
    embi_damage_free(&dmg);
    embi_dl_free(&a);
    embi_dl_free(&b);
    embi_dl_free(&c);
    embi_dl_free(&d);
}

/* A clip that moves around content it does not cut changes no pixel of it: nothing is damaged. */
EMB_TEST(a_clip_that_cuts_nothing_moves_without_damage)
{
    embi_dl a, b;
    embi_dl_init(&a);
    embi_dl_init(&b);
    const uint32_t ka = clip_at(&a, 0, 0, 300, 200, 0, 0), kb = clip_at(&b, 0, 0, 340, 210, 0, 0);
    embi_vec_push(&a.items, item_at(EMBI_DI_FILL, 20, 20, 50, 50, 4, PH_RED, 0, ka));
    embi_vec_push(&b.items, item_at(EMBI_DI_FILL, 20, 20, 50, 50, 4, PH_RED, 0, kb));
    embi_damage dmg;
    embi_damage_init(&dmg);
    embi_damage_compute(&dmg, &a, &b, 1.0f, 400, 300, false);
    EMB_CHECK(!dmg.any && dmg.rects.len == 0);
    /* once it cuts the fill, the fill is damaged */
    b.clips.data[kb].rect[2] = 50;
    embi_damage_compute(&dmg, &a, &b, 1.0f, 400, 300, false);
    EMB_CHECK(dmg.any && !dmg.full);
    const float ra[4] = {20, 20, 70, 70}, rb[4] = {20, 20, 50, 70};
    EMB_CHECK(covers_moved_px(&dmg, ra, rb, 400, 300));
    embi_damage_free(&dmg);
    embi_dl_free(&a);
    embi_dl_free(&b);
}

/* A border that changes color damages the ring it draws in (its sides, as deep as the corners), not its box; a border whose
 * ring fills most of its box damages the box. */
EMB_TEST(a_changed_border_damages_its_ring)
{
    embi_dl a, b;
    embi_dl_init(&a);
    embi_dl_init(&b);
    embi_ditem ba = item_at(EMBI_DI_BORDER, 20, 20, 200, 100, 10, PH_RED, 0, 0);
    embi_ditem bb = item_at(EMBI_DI_BORDER, 20, 20, 200, 100, 10, PH_BLUE, 0, 0);
    for (int q = 0; q < 4; q++) {
        ba.widths[q] = 2;
        bb.widths[q] = 2;
    }
    embi_vec_push(&a.items, ba);
    embi_vec_push(&b.items, bb);
    embi_damage dmg;
    embi_damage_init(&dmg);
    embi_damage_compute(&dmg, &a, &b, 1.0f, 400, 300, false);
    EMB_CHECK(dmg.any && !dmg.full && dmg.rects.len == 4);
    /* the ring of depth 10 (the corner radius) with the 1 px fringe around each strip: (202 x 12) x 2 + (12 x 82) x 2 */
    EMB_CHECK_EQ_INT((int)dmg.area, 202 * 12 * 2 + 12 * 82 * 2);
    const embi_drect inner = {31, 31, 209, 109};
    for (uint32_t i = 0; i < dmg.rects.len; i++) {
        const embi_drect *q = &dmg.rects.data[i];
        EMB_CHECK(!(q->x0 < inner.x1 && inner.x0 < q->x1 && q->y0 < inner.y1 && inner.y0 < q->y1));
    }
    /* thick sides: the box */
    a.items.data[0].widths[0] = 45;
    b.items.data[0].widths[0] = 45;
    embi_damage_compute(&dmg, &a, &b, 1.0f, 400, 300, false);
    EMB_CHECK(dmg.rects.len == 1 && rect_is(&dmg.rects.data[0], 19, 19, 221, 121));
    embi_damage_free(&dmg);
    embi_dl_free(&a);
    embi_dl_free(&b);
}

/* Two overlapping fills that move a little and swap their order: the overlap changes color, so it is damaged, not just the
 * edges that moved. */
EMB_TEST(fills_that_swap_order_damage_their_overlap)
{
    embi_dl a, b;
    embi_dl_init(&a);
    embi_dl_init(&b);
    embi_vec_push(&a.items, item_at(EMBI_DI_FILL, 20, 20, 80, 80, 0, PH_RED, 0, 0));
    embi_vec_push(&a.items, item_at(EMBI_DI_FILL, 60, 60, 80, 80, 0, PH_BLUE, 0, 0));
    embi_vec_push(&b.items, item_at(EMBI_DI_FILL, 62, 60, 80, 80, 0, PH_BLUE, 0, 0));
    embi_vec_push(&b.items, item_at(EMBI_DI_FILL, 22, 20, 80, 80, 0, PH_RED, 0, 0));
    embi_damage dmg;
    embi_damage_init(&dmg);
    embi_damage_compute(&dmg, &a, &b, 1.0f, 400, 300, false);
    const embi_drect overlap = {64, 62, 100, 100};
    EMB_CHECK(dmg.any && embi_drect_covered(&overlap, dmg.rects.data, dmg.rects.len));
    /* the same move in the same order: only strips */
    embi_dl_reset(&b);
    embi_vec_push(&b.items, item_at(EMBI_DI_FILL, 22, 20, 80, 80, 0, PH_RED, 0, 0));
    embi_vec_push(&b.items, item_at(EMBI_DI_FILL, 62, 60, 80, 80, 0, PH_BLUE, 0, 0));
    embi_damage_compute(&dmg, &a, &b, 1.0f, 400, 300, false);
    EMB_CHECK(dmg.any && !dmg.full && dmg.area < 4u * 5u * 84u);
    embi_damage_free(&dmg);
    embi_dl_free(&a);
    embi_dl_free(&b);
}

EMB_TEST_MAIN()
