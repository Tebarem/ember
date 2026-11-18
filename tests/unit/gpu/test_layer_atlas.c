#include "layer_rig.h"

#include "base/base.h"

/* The layer atlas: rects packed into shared pages, a page that goes back to the pool when its last rect is freed, and the
 * rendering of several rects into one page by one frame. */

#define FMT SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM

EMB_TEST(layer_atlas_packs_rects_into_a_page_with_a_gutter)
{
    layer_rig k;
    if (!layer_rig_open(&k)) {
        EMB_SKIP("no GPU device");
        return;
    }
    embi_layer_atlas *a = embi_layer_atlas_create(k.pool, 256, 128, 2);
    EMB_REQUIRE(a != nullptr);
    embi_layer r0, r1, r2;
    uint32_t p0 = 0, p1 = 0, p2 = 0;
    EMB_REQUIRE(embi_layer_atlas_alloc(a, 100, 40, &r0, &p0));
    EMB_REQUIRE(embi_layer_atlas_alloc(a, 100, 40, &r1, &p1));
    EMB_REQUIRE(embi_layer_atlas_alloc(a, 30, 20, &r2, &p2));
    EMB_CHECK(p0 == 1 && p1 == 1 && p2 == 1);
    EMB_CHECK(r0.tex != nullptr && r0.tex == r1.tex && r1.tex == r2.tex);
    EMB_CHECK(r0.tex_w == 256 && r0.tex_h == 128);
    EMB_CHECK(r0.w == 100 && r0.h == 40);
    /* The first rect starts one px in; the second lies right of the first with at least two px between the contents. */
    EMB_CHECK(r0.x == 1 && r0.y == 1);
    EMB_CHECK(r1.y == r0.y && r1.x >= r0.x + r0.w + 2);
    /* No two contents touch, and every one is inside the page. */
    const embi_layer *rs[3] = {&r0, &r1, &r2};
    for (int i = 0; i < 3; i++) {
        EMB_CHECK(rs[i]->x + rs[i]->w <= rs[i]->tex_w && rs[i]->y + rs[i]->h <= rs[i]->tex_h);
        for (int j = i + 1; j < 3; j++) {
            const bool apart = rs[i]->x + rs[i]->w + 1 <= rs[j]->x || rs[j]->x + rs[j]->w + 1 <= rs[i]->x ||
                               rs[i]->y + rs[i]->h + 1 <= rs[j]->y || rs[j]->y + rs[j]->h + 1 <= rs[i]->y;
            EMB_CHECK(apart);
        }
    }
    EMB_CHECK_EQ_INT((int)embi_layer_atlas_pages(a), 1);
    EMB_CHECK_EQ_INT((int)embi_layer_atlas_rects(a), 3);
    /* A rect larger than a page (with its gutter) is refused. */
    embi_layer big;
    uint32_t pb = 0;
    EMB_CHECK(!embi_layer_atlas_alloc(a, 255, 20, &big, &pb));
    EMB_CHECK(big.tex == nullptr);
    embi_layer_atlas_free(a, p0);
    embi_layer_atlas_free(a, p1);
    embi_layer_atlas_free(a, p2);
    embi_layer_atlas_destroy(a);
    layer_rig_close(&k);
}

EMB_TEST(layer_atlas_recycles_a_page_when_its_last_rect_goes)
{
    layer_rig k;
    if (!layer_rig_open(&k)) {
        EMB_SKIP("no GPU device");
        return;
    }
    embi_layer_atlas *a = embi_layer_atlas_create(k.pool, 128, 64, 2);
    EMB_REQUIRE(a != nullptr);
    /* Two 100 x 40 rects do not fit one 128 x 64 page: two pages. */
    embi_layer r0, r1, r2;
    uint32_t p0 = 0, p1 = 0, p2 = 0;
    EMB_REQUIRE(embi_layer_atlas_alloc(a, 100, 40, &r0, &p0));
    EMB_REQUIRE(embi_layer_atlas_alloc(a, 100, 40, &r1, &p1));
    EMB_CHECK(p0 != p1 && r0.tex != r1.tex);
    EMB_CHECK_EQ_INT((int)embi_layer_atlas_pages(a), 2);
    /* Both pages are full and the limit is two: no room. */
    EMB_CHECK(!embi_layer_atlas_alloc(a, 100, 40, &r2, &p2));
    /* A fresh page asks to be cleared once, and only once. */
    EMB_CHECK(embi_layer_atlas_take_clear(a, p0));
    EMB_CHECK(!embi_layer_atlas_take_clear(a, p0));
    /* Freeing the only rect of the first page gives its texture back to the pool, and the next page is that texture again. */
    SDL_GPUTexture *first = r0.tex;
    EMB_CHECK_EQ_INT((int)embi_layer_pool_idle(k.pool), 0);
    embi_layer_atlas_free(a, p0);
    EMB_CHECK_EQ_INT((int)embi_layer_atlas_pages(a), 1);
    EMB_CHECK_EQ_INT((int)embi_layer_pool_idle(k.pool), 1);
    EMB_REQUIRE(embi_layer_atlas_alloc(a, 100, 40, &r2, &p2));
    EMB_CHECK(r2.tex == first);
    EMB_CHECK_EQ_INT((int)embi_layer_pool_idle(k.pool), 0);
    EMB_CHECK(embi_layer_atlas_take_clear(a, p2)); /* it holds old pixels */
    /* A page with two rects stays until both are freed. */
    embi_layer s0, s1;
    uint32_t q0 = 0, q1 = 0;
    embi_layer_atlas_free(a, p2);
    EMB_REQUIRE(embi_layer_atlas_alloc(a, 30, 20, &s0, &q0));
    EMB_REQUIRE(embi_layer_atlas_alloc(a, 30, 20, &s1, &q1));
    EMB_CHECK(q0 == q1);
    embi_layer_atlas_free(a, q0);
    EMB_CHECK_EQ_INT((int)embi_layer_atlas_pages(a), 2);
    embi_layer_atlas_free(a, q1);
    EMB_CHECK_EQ_INT((int)embi_layer_atlas_pages(a), 1);
    embi_layer_atlas_free(a, p1);
    EMB_CHECK_EQ_INT((int)embi_layer_atlas_pages(a), 0);
    EMB_CHECK_EQ_INT((int)embi_layer_atlas_rects(a), 0);
    embi_layer_atlas_destroy(a);
    layer_rig_close(&k);
}

/* The frame of a page draws each layer clipped to its rect, and a composite from the page shows the rect only. */
EMB_TEST(layer_atlas_rects_of_one_page_render_in_one_pass_and_composite_apart)
{
    layer_rig k;
    if (!layer_rig_open(&k)) {
        EMB_SKIP("no GPU device");
        return;
    }
    embi_layer_atlas *a = embi_layer_atlas_create(k.pool, 64, 64, 1);
    EMB_REQUIRE(a != nullptr);
    embi_layer red, blue;
    uint32_t pr = 0, pb = 0;
    EMB_REQUIRE(embi_layer_atlas_alloc(a, 20, 20, &red, &pr));
    EMB_REQUIRE(embi_layer_atlas_alloc(a, 20, 20, &blue, &pb));
    EMB_CHECK(pr == pb);

    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(k.dev);
    EMB_REQUIRE(cmd != nullptr);
    /* One frame over the page, with a clip per rect: both fills overshoot their rect, so the clip is what keeps them apart. */
    embi_frame *pf = embi_frame_begin(k.r, red.tex_w, red.tex_h, 1.0f);
    EMB_REQUIRE(pf != nullptr);
    const float no_radii[4] = {0, 0, 0, 0};
    const float rr[4] = {(float)red.x, (float)red.y, (float)red.w, (float)red.h};
    const float br[4] = {(float)blue.x, (float)blue.y, (float)blue.w, (float)blue.h};
    const uint32_t cr = embi_frame_clip(pf, rr, no_radii, 0, 0);
    const uint32_t cb = embi_frame_clip(pf, br, no_radii, 0, 0);
    const float wide[4] = {0, 0, 64, 64};
    embi_frame_fill(pf, wide, no_radii, 0xFF0000FFu, 0, cr); /* r8g8b8a8: red */
    embi_frame_fill(pf, wide, no_radii, 0xFFFF0000u, 0, cb); /* blue */
    embi_frame_end(pf, cmd, red.tex, embi_layer_atlas_take_clear(a, pr), 0);

    /* Composite both onto a 48 x 24 target at (2, 2) and (26, 2). */
    SDL_GPUTexture *t = layer_rig_target(&k, 48, 24);
    EMB_REQUIRE(t != nullptr);
    embi_frame *f = embi_frame_begin(k.r, 48, 24, 1.0f);
    EMB_REQUIRE(f != nullptr);
    const float src[4] = {0, 0, 20, 20};
    const float d0[4] = {2, 2, 20, 20};
    const float d1[4] = {26, 2, 20, 20};
    embi_frame_layer(f, &red, src, d0, no_radii, 1.0f, 0, 0);
    embi_frame_layer(f, &blue, src, d1, no_radii, 1.0f, 0, 0);
    embi_frame_end(f, cmd, t, true, 0);
    layer_dl dl = layer_rig_download(&k, cmd, t, 48, 24);
    layer_rig_submit(&k, cmd);
    uint8_t *px = layer_rig_map(&k, dl);
    EMB_REQUIRE(px != nullptr);
    const uint8_t *r = px + ((size_t)10 * 48 + 10) * 4, *b = px + ((size_t)10 * 48 + 34) * 4;
    EMB_CHECK(r[0] == 255 && r[1] == 0 && r[2] == 0 && r[3] == 255);
    EMB_CHECK(b[0] == 0 && b[1] == 0 && b[2] == 255 && b[3] == 255);
    /* Next to each rect nothing was drawn: the gutter and the neighbour stayed clear. */
    const uint8_t *gap = px + ((size_t)10 * 48 + 23) * 4;
    EMB_CHECK(gap[3] == 0);
    /* The red layer ends at its own edge: its last column is red, the one past it (the target's) is clear. */
    const uint8_t *last = px + ((size_t)10 * 48 + 21) * 4, *past = px + ((size_t)10 * 48 + 22) * 4;
    EMB_CHECK(last[0] == 255 && last[3] == 255);
    EMB_CHECK(past[3] == 0);
    SDL_free(px);
    embi_layer_atlas_free(a, pr);
    embi_layer_atlas_free(a, pb);
    embi_layer_atlas_destroy(a);
    layer_rig_close(&k);
}

EMB_RENDER_TEST_MAIN()
