#include "emb_render_test.h"

#include "render_check.h"
#include "slug_rig.h"

#include "gpu/glyph.h"
#include "gpu/scene.h"
#include "gpu/slug.h"

#include <SDL3/SDL_stdinc.h>

/* The glyph coverage cache (gpu/glyph.h): gray, grid-fitted text whose map to device px is an axis-aligned scale is drawn
 * from cells of a coverage atlas instead of by Slug. These tests draw synthetic glyphs (a ring and a slanted wedge, in
 * font units with y up, placed like the text path places glyphs) through embi_frame_fill_text, with the cache on and off,
 * and compare the pixels, the cache's counters and the draw counts. */

#define W 320
#define H 96
#define UPEM 1000.0f

/* A circle of radius r around (cx, cy) as 8 quadratic arcs, counter-clockwise (ccw) or clockwise. */
static uint32_t circle_curves(embi_qcurve *out, float cx, float cy, float r, bool ccw)
{
    const float pi = 3.14159265f;
    const float rc = r / SDL_cosf(pi / 8.0f);
    for (int k = 0; k < 8; k++) {
        const int a = ccw ? k : 8 - k;
        const int b = ccw ? k + 1 : 7 - k;
        const float t0 = (float)a * pi / 4.0f;
        const float t1 = (float)b * pi / 4.0f;
        const float tm = 0.5f * (t0 + t1);
        out[k] = (embi_qcurve){cx + r * SDL_cosf(t0), cy + r * SDL_sinf(t0), cx + rc * SDL_cosf(tm),
                               cy + rc * SDL_sinf(tm), cx + r * SDL_cosf(t1), cy + r * SDL_sinf(t1)};
    }
    return 8;
}

/* A polygon of n points as n straight quadratics. */
static uint32_t poly_curves(embi_qcurve *out, const float *xy, uint32_t n)
{
    for (uint32_t k = 0; k < n; k++) {
        const uint32_t j = (k + 1u) % n;
        out[k] = (embi_qcurve){xy[2 * k], xy[2 * k + 1], 0.5f * (xy[2 * k] + xy[2 * j]),
                               0.5f * (xy[2 * k + 1] + xy[2 * j + 1]), xy[2 * j], xy[2 * j + 1]};
    }
    return n;
}

/* Glyph 0: a ring (an "o"). Glyph 1: a slanted wedge (a "v" stroke). Glyph 2: a tall bar with a round top. Glyph 3:
 * two stems (an "n" without its arch), whose inner edges lie inside the glyph's box. */
static uint32_t glyph_curves(int g, embi_qcurve *out)
{
    if (g == 0) {
        uint32_t n = circle_curves(out, 280.0f, 260.0f, 250.0f, true);
        n += circle_curves(out + n, 280.0f, 260.0f, 160.0f, false);
        return n;
    }
    if (g == 1) {
        static const float v[] = {20.0f, 520.0f, 140.0f, 520.0f, 300.0f, 90.0f, 460.0f, 520.0f,
                                  580.0f, 520.0f, 360.0f, 0.0f, 240.0f, 0.0f};
        return poly_curves(out, v, 7);
    }
    if (g == 3) {
        static const float left[] = {60.0f, 0.0f, 150.0f, 0.0f, 150.0f, 520.0f, 60.0f, 520.0f};
        static const float right[] = {410.0f, 0.0f, 500.0f, 0.0f, 500.0f, 520.0f, 410.0f, 520.0f};
        uint32_t n = poly_curves(out, left, 4);
        n += poly_curves(out + n, right, 4);
        return n;
    }
    static const float bar[] = {60.0f, 0.0f, 160.0f, 0.0f, 160.0f, 700.0f, 60.0f, 700.0f};
    uint32_t n = poly_curves(out, bar, 4);
    n += circle_curves(out + n, 110.0f, 760.0f, 60.0f, true);
    return n;
}

/* One glyph of the text path at pen (x, y), size px (CSS px per em), color c. */
static void draw_glyph(embi_frame *f, int g, float size, float x, float y, uint32_t c, float darken, uint32_t xform)
{
    embi_qcurve q[32];
    const uint32_t n = glyph_curves(g, q);
    const float s = size / UPEM;
    const float m[6] = {s, 0.0f, 0.0f, -s, x, y};
    embi_frame_fill_text(f, 0x6100u + (uint64_t)g, q, n, m, c, darken, false, xform, 0);
}

/* A line of glyphs: sizes from 9 to 44 px, at pen positions with every kind of subpixel offset along x, on two rows: the
 * first on a whole px, the second on each quarter px in turn (off a whole px, which the cache leaves to Slug). exact:
 * the offsets along x are multiples of a quarter px (on the cells' samples), else they fall anywhere. */
typedef struct line_case {
    bool exact;
    float scale_x; /* the frame's device scale */
} line_case;

static void scene_line(embi_frame *f, void *user)
{
    const line_case *lc = user;
    static const float sizes[] = {9.0f, 11.0f, 13.0f, 16.0f, 20.0f, 27.0f, 36.0f, 44.0f};
    float x = 3.0f;
    uint32_t k = 0;
    for (int row = 0; row < 2; row++) {
        x = 3.0f;
        for (uint32_t i = 0; i < sizeof sizes / sizeof sizes[0]; i++) {
            for (int g = 0; g < 3; g++) {
                const float frac = lc->exact ? 0.25f * (float)(k % 4u) : 0.141f * (float)(k % 8u) + 0.011f;
                const uint32_t color = (k & 1u) ? RGBA(20, 24, 30, 255) : RGBA(200, 40, 30, 255);
                const float y = row == 0 ? 44.0f : 90.0f - 0.25f * (float)(i % 4u);
                draw_glyph(f, g, sizes[i], SDL_floorf(x) + frac, y, color, (k % 3u) * 0.1f, 0);
                x += sizes[i] * 0.62f;
                k++;
            }
        }
    }
}

typedef struct cmp {
    int max;
    uint32_t over;  /* pixels with a channel off by more than the tolerance */
    uint32_t over3; /* pixels with a channel off by more than 3 (the text goldens' tolerance) */
    uint32_t ink;   /* pixels where either image is not the background of render_both */
} cmp;

#define BG RGBA(250, 250, 245, 255)

static cmp compare(const uint8_t *a, const uint8_t *b, uint32_t w, uint32_t h, int tol)
{
    static const uint8_t bg[4] = {250, 250, 245, 255};
    cmp c = {0, 0, 0, 0};
    for (uint32_t i = 0; i < w * h; i++) {
        int m = 0;
        for (int ch = 0; ch < 4; ch++) {
            int d = (int)a[i * 4 + ch] - (int)b[i * 4 + ch];
            d = d < 0 ? -d : d;
            m = d > m ? d : m;
        }
        c.max = m > c.max ? m : c.max;
        c.over += m > tol ? 1u : 0u;
        c.over3 += m > 3 ? 1u : 0u;
        bool ink = false;
        for (int ch = 0; ch < 4; ch++) {
            ink = ink || a[i * 4 + ch] != bg[ch] || b[i * 4 + ch] != bg[ch];
        }
        c.ink += ink ? 1u : 0u;
    }
    return c;
}

/* The same frame with the cache off (Slug) and on. Returns both images (SDL_free them). */
static bool render_both(slug_rig *rg, emb_test_scene_fn scene, void *user, float scale, uint8_t **slug, uint8_t **cache)
{
    embi_glyph_cache *gc = embi_renderer_glyphs(rg->r);
    embi_glyph_set_enabled(gc, false);
    (void)slug_rig_frame(rg, scale, scene, user, true, BG);
    *slug = slug_rig_read(rg);
    embi_glyph_set_enabled(gc, true);
    (void)slug_rig_frame(rg, scale, scene, user, true, BG);
    *cache = slug_rig_read(rg);
    return *slug != nullptr && *cache != nullptr;
}

/* Cached glyphs at offsets on the cells' samples are the Slug glyphs, to the rounding of the 8-bit coverage. */
EMB_TEST(glyph_cache_matches_slug_on_its_samples)
{
    slug_rig rg;
    if (!slug_rig_open(&rg, W, H)) {
        slug_rig_close(&rg);
        EMB_SKIP("no GPU device");
    }
    EMB_REQUIRE(embi_glyph_prepare(embi_renderer_glyphs(rg.r)));
    line_case lc = {true, 1.0f};
    uint8_t *a = nullptr;
    uint8_t *b = nullptr;
    EMB_REQUIRE(render_both(&rg, scene_line, &lc, 1.0f, &a, &b));
    const embi_glyph_stats st = embi_glyph_get_stats(embi_renderer_glyphs(rg.r));
    /* Every glyph on a whole px went through the cache: a cell per glyph and size, which every offset along x shares (the
     * 24 of the first row, and hits for the 6 of the second row's sizes 9 and 20, on a whole px too). The other 18 of the
     * second row are off a whole px along y: drawn by Slug, in the same frame. */
    EMB_CHECK_EQ_INT((int)st.cells, 24);
    EMB_CHECK_EQ_INT((int)st.hits, 6);
    EMB_CHECK_EQ_INT((int)st.refused, 18);
    const cmp c = compare(a, b, W, H, 2);
    SDL_Log("glyph cache vs Slug on the samples: max %d, %u of %u ink pixels over 2", c.max, c.over, c.ink);
    EMB_CHECK(c.ink > 2000u);
    EMB_CHECK(c.max <= 4);
    EMB_CHECK(c.over * 200u <= c.ink); /* at most 0.5% of the ink off by more than 2 */
    SDL_free(a);
    SDL_free(b);
    slug_rig_close(&rg);
}

/* Between the samples a pixel blends the two samples around it (a sixteenth of a px apart). Where the coverage is
 * straight along x that is exact; the error is where it bends (the ends of an edge's ramp) or jumps (Slug's ray along y
 * crossing a vertical edge as the pixel center does, at a corner), and is held to the text goldens' tolerance but for
 * a few pixels. */
EMB_TEST(glyph_cache_matches_slug_between_samples)
{
    slug_rig rg;
    if (!slug_rig_open(&rg, W, H)) {
        slug_rig_close(&rg);
        EMB_SKIP("no GPU device");
    }
    line_case lc = {false, 1.0f};
    uint8_t *a = nullptr;
    uint8_t *b = nullptr;
    EMB_REQUIRE(render_both(&rg, scene_line, &lc, 1.0f, &a, &b));
    const cmp c = compare(a, b, W, H, 8);
    SDL_Log("glyph cache vs Slug between the samples: max %d, %u / %u of %u ink pixels over 3 / 8", c.max, c.over3,
            c.over, c.ink);
    EMB_CHECK(c.ink > 2000u);
    EMB_CHECK(c.max <= 48);
    EMB_CHECK(c.over3 * 200u <= c.ink); /* at most 0.5% of the ink off by more than 3 */
    EMB_CHECK(c.over * 400u <= c.ink); /* at most 0.25% of the ink off by more than 8 */
    /* A device scale of 2 (a HiDPI view) goes through the cache too, with the same bounds. */
    SDL_free(a);
    SDL_free(b);
    EMB_REQUIRE(render_both(&rg, scene_line, &lc, 2.0f, &a, &b));
    const cmp c2 = compare(a, b, W, H, 8);
    SDL_Log("glyph cache vs Slug at scale 2: max %d, %u / %u of %u ink pixels over 3 / 8", c2.max, c2.over3, c2.over,
            c2.ink);
    EMB_CHECK(c2.ink > 2000u);
    EMB_CHECK(c2.max <= 48);
    EMB_CHECK(c2.over3 * 200u <= c2.ink);
    EMB_CHECK(c2.over * 400u <= c2.ink);
    SDL_free(a);
    SDL_free(b);
    slug_rig_close(&rg);
}

/* Where Slug leaves a pixel untouched (past the foot of an edge's ramp, or outside the glyph's quad), so does the cache:
 * text clipped at a glyph's edge then looks the same as text that is not (a fringe would show on one side only). Stems,
 * bowls and caps at offsets across a px, at several sizes, side by side. Where Slug's own coverage jumps along x (its
 * ray along y leaving a curve's end, at a cap) a pixel can keep a trace of a few levels. Both the cut at the quad's span
 * and the kink reconstruction (box.slang) keep the feet of edges clean; either alone does for this scene. */
typedef struct fringe_case {
    float size;
} fringe_case;

static void scene_fringe(embi_frame *f, void *user)
{
    const fringe_case *fc = user;
    for (int k = 0; k < 40; k++) {
        const float x = 4.0f + (float)k * 7.0f + (float)k * (1.0f / 37.0f);
        draw_glyph(f, k % 4, fc->size + (float)(k % 5), x, 60.0f, RGBA(0, 0, 0, 255), (k % 3) * 0.1f, 0);
    }
}

EMB_TEST(glyph_cache_leaves_no_fringe)
{
    slug_rig rg;
    if (!slug_rig_open(&rg, W, H)) {
        slug_rig_close(&rg);
        EMB_SKIP("no GPU device");
    }
    static const uint8_t bg[4] = {255, 255, 255, 255};
    embi_glyph_cache *gc = embi_renderer_glyphs(rg.r);
    uint32_t fringe = 0; /* off the background by more than 4 */
    uint32_t trace = 0;  /* by 1 to 4 */
    uint32_t blank = 0;
    for (int size = 9; size <= 18; size += 3) {
        fringe_case fc = {(float)size};
        /* Black on white, as in a reftest. */
        embi_glyph_set_enabled(gc, false);
        (void)slug_rig_frame(&rg, 1.0f, scene_fringe, &fc, true, RGBA(255, 255, 255, 255));
        uint8_t *a = slug_rig_read(&rg);
        embi_glyph_set_enabled(gc, true);
        (void)slug_rig_frame(&rg, 1.0f, scene_fringe, &fc, true, RGBA(255, 255, 255, 255));
        uint8_t *b = slug_rig_read(&rg);
        EMB_REQUIRE(a != nullptr && b != nullptr);
        EMB_CHECK_EQ_INT((int)embi_glyph_get_stats(gc).refused, 0);
        for (uint32_t i = 0; i < W * H; i++) {
            if (SDL_memcmp(a + i * 4u, bg, 4) != 0) {
                continue;
            }
            blank++;
            int d = 0;
            for (int ch = 0; ch < 4; ch++) {
                const int e = (int)b[i * 4u + ch] - (int)bg[ch];
                d = e < 0 ? (-e > d ? -e : d) : (e > d ? e : d);
            }
            fringe += d > 4 ? 1u : 0u;
            trace += d > 0 && d <= 4 ? 1u : 0u;
        }
        SDL_free(a);
        SDL_free(b);
    }
    SDL_Log("glyph cache: %u pixels with ink and %u with a trace where Slug left the background (of %u)", fringe, trace,
            blank);
    EMB_CHECK(blank > 10000u);
    EMB_CHECK_EQ_INT((int)fringe, 0);
    EMB_CHECK(trace <= 8u);
    slug_rig_close(&rg);
}

/* Hits, misses and subpixel offsets: every offset along x shares a cell, and so does every whole px along y; an origin
 * off a whole px along y is turned away. */
typedef struct offs_case {
    float xs[8];
    float ys[8];
    uint32_t n;
    float size;
} offs_case;

static void scene_offsets(embi_frame *f, void *user)
{
    const offs_case *oc = user;
    for (uint32_t i = 0; i < oc->n; i++) {
        draw_glyph(f, 0, oc->size, oc->xs[i], oc->ys[i], RGBA(0, 0, 0, 255), 0.0f, 0);
    }
}

EMB_TEST(glyph_cache_hit_miss_and_offsets)
{
    slug_rig rg;
    if (!slug_rig_open(&rg, W, H)) {
        slug_rig_close(&rg);
        EMB_SKIP("no GPU device");
    }
    embi_glyph_cache *gc = embi_renderer_glyphs(rg.r);
    /* Offsets anywhere along x on one row: one cell, rendered once. */
    offs_case a = {{10.0f, 30.25f, 50.5f, 70.8f, 90.0625f}, {40.0f, 40.0f, 40.0f, 40.0f, 40.0f}, 5, 16.0f};
    (void)slug_rig_frame(&rg, 1.0f, scene_offsets, &a, true, RGBA(255, 255, 255, 255));
    embi_glyph_stats s = embi_glyph_get_stats(gc);
    EMB_CHECK_EQ_INT((int)s.cells, 1);
    EMB_CHECK_EQ_INT((int)s.adds, 1);
    EMB_CHECK_EQ_INT((int)s.hits, 4);
    EMB_CHECK_EQ_INT((int)s.rendered, 1);
    EMB_CHECK_EQ_INT((int)s.pending, 0);
    EMB_CHECK_EQ_INT((int)s.refused, 0);
    /* The same frame again: all hits, nothing rendered. */
    (void)slug_rig_frame(&rg, 1.0f, scene_offsets, &a, true, RGBA(255, 255, 255, 255));
    s = embi_glyph_get_stats(gc);
    EMB_CHECK_EQ_INT((int)s.cells, 1);
    EMB_CHECK_EQ_INT((int)s.hits, 9);
    EMB_CHECK_EQ_INT((int)s.rendered, 0);
    /* Along y: another whole px, or an origin off one by less than the tolerance (either way), is a hit; an origin
     * further off is turned away. */
    offs_case b = {{10.0f, 30.0f, 50.0f, 70.0f, 90.0f, 110.0f, 130.0f},
                   {60.0f, 41.0f + 1.0f / 512.0f, 52.0f - 1.0f / 512.0f, 40.25f, 40.5f, 40.0f + 1.0f / 64.0f, 40.9f},
                   7,
                   16.0f};
    (void)slug_rig_frame(&rg, 1.0f, scene_offsets, &b, true, RGBA(255, 255, 255, 255));
    s = embi_glyph_get_stats(gc);
    EMB_CHECK_EQ_INT((int)s.cells, 1);
    EMB_CHECK_EQ_INT((int)s.adds, 1);
    EMB_CHECK_EQ_INT((int)s.hits, 12);
    EMB_CHECK_EQ_INT((int)s.refused, 4);
    /* Another size is another cell, and so is another device scale. */
    offs_case c = {{20.0f}, {40.0f}, 1, 17.0f};
    (void)slug_rig_frame(&rg, 1.0f, scene_offsets, &c, true, RGBA(255, 255, 255, 255));
    EMB_CHECK_EQ_INT((int)embi_glyph_get_stats(gc).cells, 2);
    offs_case d = {{20.0f}, {40.0f}, 1, 16.0f};
    (void)slug_rig_frame(&rg, 2.0f, scene_offsets, &d, true, RGBA(255, 255, 255, 255));
    EMB_CHECK_EQ_INT((int)embi_glyph_get_stats(gc).cells, 3);
    slug_rig_close(&rg);
}

/* What the cache turns away: a glyph too large for a cell, an origin off a whole px along y, a transform that is not an
 * axis-aligned scale, LCD text, a glyph map with a skew. Each is still drawn, by Slug. */
typedef struct refuse_case {
    int which;
} refuse_case;

static void scene_refuse(embi_frame *f, void *user)
{
    const refuse_case *rc = user;
    if (rc->which == 0) {
        draw_glyph(f, 0, 140.0f, 10.0f, 85.0f, RGBA(0, 0, 0, 255), 0.0f, 0); /* a ring of 70 px */
    } else if (rc->which == 1) {
        draw_glyph(f, 0, 16.0f, 10.0f, 40.3f, RGBA(0, 0, 0, 255), 0.0f, 0); /* off a whole px along y */
    } else if (rc->which == 2) {
        const float skew[6] = {1.0f, 0.0f, 0.2f, 1.0f, 0.0f, 0.0f};
        draw_glyph(f, 0, 16.0f, 10.0f, 40.0f, RGBA(0, 0, 0, 255), 0.0f, embi_frame_xform(f, skew));
    } else if (rc->which == 4) {
        draw_glyph(f, 0, 120.0f, 10.0f, 80.0f, RGBA(0, 0, 0, 255), 0.0f, 0); /* 60 px, its cell over 64 */
    } else if (rc->which == 5) {
        /* Synthetic oblique: the glyph's own map has a skew. */
        embi_qcurve q[32];
        const uint32_t n = glyph_curves(2, q);
        const float m[6] = {0.016f, 0.0f, 0.0032f, -0.016f, 10.0f, 40.0f};
        embi_frame_fill_text(f, 0x6102u, q, n, m, RGBA(0, 0, 0, 255), 0.0f, false, 0, 0);
    } else if (rc->which == 6) {
        draw_glyph(f, 0, 110.0f, 10.0f, 85.0f, RGBA(0, 0, 0, 255), 0.0f, 0);
    } else {
        embi_frame_set_text_aa(f, EMBI_TEXT_AA_LCD_RGB, false);
        embi_frame_set_opaque_backdrop(f, true);
        embi_qcurve q[32];
        const uint32_t n = glyph_curves(0, q);
        const float m[6] = {0.016f, 0.0f, 0.0f, -0.016f, 10.0f, 40.0f};
        embi_frame_fill_text(f, 0x6100u, q, n, m, RGBA(0, 0, 0, 255), 0.0f, true, 0, 0);
    }
}

EMB_TEST(glyph_cache_refuses_large_offset_transformed_and_lcd)
{
    slug_rig rg;
    if (!slug_rig_open(&rg, W, H)) {
        slug_rig_close(&rg);
        EMB_SKIP("no GPU device");
    }
    embi_glyph_cache *gc = embi_renderer_glyphs(rg.r);
    for (int which = 0; which < 6; which++) {
        refuse_case rc = {which};
        (void)slug_rig_frame(&rg, 1.0f, scene_refuse, &rc, true, RGBA(255, 255, 255, 255));
        const embi_glyph_stats s = embi_glyph_get_stats(gc);
        EMB_CHECK_EQ_INT((int)s.cells, 0);
        EMB_CHECK_EQ_INT((int)s.adds, 0);
        uint8_t *px = slug_rig_read(&rg);
        EMB_REQUIRE(px != nullptr);
        uint32_t ink = 0;
        for (uint32_t i = 0; i < W * H; i++) {
            ink += px[i * 4u] < 160 ? 1u : 0u;
        }
        EMB_CHECK(ink > 20u); /* drawn all the same */
        SDL_free(px);
    }
    /* The two large ones (embi_glyph_add refuses them) and the one off a whole px (embi_glyph_find does); the other
     * three never reach the cache. */
    EMB_CHECK_EQ_INT((int)embi_glyph_get_stats(gc).refused, 3);
    EMB_CHECK_EQ_INT((int)embi_glyph_get_stats(gc).full, 0);
    /* A ring of 55 px (a cell under the limit) is cached. */
    refuse_case below = {6};
    (void)slug_rig_frame(&rg, 1.0f, scene_refuse, &below, true, RGBA(255, 255, 255, 255));
    EMB_CHECK_EQ_INT((int)embi_glyph_get_stats(gc).cells, 1);
    slug_rig_close(&rg);
}

/* A frame of cached text, fills and gradients is one draw, in a plain frame and in a scene frame. */
static void scene_mixed(embi_frame *f, void *user)
{
    (void)user;
    const float r0[4] = {0, 0, 0, 0};
    const embi_stop stops[2] = {{0.0f, RGBA(255, 0, 0, 255)}, {1.0f, RGBA(0, 0, 255, 255)}};
    for (int i = 0; i < 40; i++) {
        const float rect[4] = {(float)(i * 7), (float)(i % 5) * 9.0f, 30.0f, 12.0f};
        if (i % 2 == 0) {
            embi_frame_fill(f, rect, r0, RGBA(i * 5, 100, 50, 255), 0, 0);
        } else {
            embi_frame_linear(f, rect, r0, rect[0], 0.0f, rect[0] + 30.0f, 0.0f, stops, 2, false, 0, 0);
        }
        draw_glyph(f, i % 3, 12.0f + (float)(i % 4) * 3.0f, (float)(i * 7) + 0.3f * (float)i, 70.0f,
                   RGBA(0, 0, 0, 255), 0.0f, 0);
    }
}

EMB_TEST(glyph_cache_text_is_one_draw)
{
    slug_rig rg;
    if (!slug_rig_open(&rg, W, H)) {
        slug_rig_close(&rg);
        EMB_SKIP("no GPU device");
    }
    embi_glyph_cache *gc = embi_renderer_glyphs(rg.r);
    EMB_CHECK_EQ_INT((int)slug_rig_frame(&rg, 1.0f, scene_mixed, nullptr, true, RGBA(255, 255, 255, 255)), 1);
    EMB_CHECK(embi_glyph_get_stats(gc).cells > 10u);
    EMB_CHECK_EQ_INT((int)embi_glyph_get_stats(gc).refused, 0);
    embi_gpu_counters_reset();
    EMB_CHECK_EQ_INT((int)slug_rig_frame(&rg, 1.0f, scene_mixed, nullptr, true, RGBA(255, 255, 255, 255)), 1);
    embi_gpu_counters gcnt;
    embi_gpu_counters_get(&gcnt);
    EMB_CHECK_EQ_INT((int)gcnt.draws, 1); /* a warm frame renders no cell */
    EMB_CHECK_EQ_INT((int)gcnt.render_passes, 1);
    /* The retained scene: the chunk's glyphs are cache prims, and the redraw of the chunk is one draw. */
    embi_scene *sc = embi_renderer_scene(rg.r);
    for (int pass = 0; pass < 2; pass++) {
        embi_scene_begin_frame(sc);
        SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(rg.dev);
        const embi_dev_rect none = {0, 0, 0, 0};
        embi_frame *f = embi_frame_begin_scene(rg.r, W, H, 1.0f, false, none);
        EMB_REQUIRE(f != nullptr);
        if (!embi_frame_chunk_use(f, 0x77u, 0)) {
            embi_frame_chunk_begin(f);
            scene_mixed(f, nullptr);
            embi_frame_chunk_end(f, 0x77u, 0, nullptr);
        }
        embi_frame_end(f, cmd, rg.tex, true, RGBA(255, 255, 255, 255));
        embi_scene_end_frame(sc);
        SDL_SubmitGPUCommandBuffer(cmd);
        SDL_WaitForGPUIdle(rg.dev);
        EMB_CHECK_EQ_INT((int)embi_renderer_last_draw_calls(rg.r), 1);
    }
    slug_rig_close(&rg);
}

/* Pressure: an atlas that cannot grow fills up. The glyphs that do not fit are drawn by Slug, the next frame drops every
 * cell (and every chunk of the scene), and a second reset waits for the reset interval. */
typedef struct many_case {
    uint32_t first, count;
} many_case;

static void scene_many(embi_frame *f, void *user)
{
    const many_case *mc = user;
    for (uint32_t i = 0; i < mc->count; i++) {
        const uint32_t k = mc->first + i;
        /* Distinct sizes make distinct cells. */
        draw_glyph(f, (int)(k % 3u), 10.0f + 0.25f * (float)k, 4.0f + (float)(i % 12u) * 26.0f,
                   30.0f + (float)(i / 12u % 3u) * 30.0f, RGBA(0, 0, 0, 255), 0.0f, 0);
    }
}

EMB_TEST(glyph_cache_pressure_resets_and_falls_back)
{
    slug_rig rg;
    if (!slug_rig_open(&rg, W, H)) {
        slug_rig_close(&rg);
        EMB_SKIP("no GPU device");
    }
    embi_glyph_cache *gc = embi_renderer_glyphs(rg.r);
    embi_glyph_set_limits(gc, 512u, 3u);
    embi_glyph_reset(gc); /* the limits apply from here */
    many_case mc = {0, 120};
    uint8_t *slug = nullptr;
    uint8_t *cache = nullptr;
    EMB_REQUIRE(render_both(&rg, scene_many, &mc, 1.0f, &slug, &cache));
    embi_glyph_stats s = embi_glyph_get_stats(gc);
    EMB_CHECK(s.full > 0u); /* the 512 px atlas could not take them all */
    EMB_CHECK(s.cells > 10u);
    EMB_CHECK_EQ_INT((int)s.side, 512);
    EMB_CHECK_EQ_INT((int)s.resets, 0);
    /* Every glyph is drawn: the overflow by Slug. */
    const cmp c = compare(slug, cache, W, H, 8);
    EMB_CHECK(c.ink > 2000u);
    EMB_CHECK(c.over * 200u <= c.ink);
    SDL_free(slug);
    SDL_free(cache);
    /* The next frame starts with a reset. */
    many_case other = {1, 4};
    (void)slug_rig_frame(&rg, 1.0f, scene_many, &other, true, RGBA(255, 255, 255, 255));
    s = embi_glyph_get_stats(gc);
    EMB_CHECK_EQ_INT((int)s.resets, 1);
    EMB_CHECK_EQ_INT((int)s.cells, 4);
    /* Full again at once: no reset before the interval (3 frames), the overflow stays on Slug meanwhile. */
    (void)slug_rig_frame(&rg, 1.0f, scene_many, &mc, true, RGBA(255, 255, 255, 255));
    (void)slug_rig_frame(&rg, 1.0f, scene_many, &other, true, RGBA(255, 255, 255, 255));
    s = embi_glyph_get_stats(gc);
    EMB_CHECK_EQ_INT((int)s.resets, 1);
    (void)slug_rig_frame(&rg, 1.0f, scene_many, &other, true, RGBA(255, 255, 255, 255));
    (void)slug_rig_frame(&rg, 1.0f, scene_many, &other, true, RGBA(255, 255, 255, 255));
    s = embi_glyph_get_stats(gc);
    EMB_CHECK_EQ_INT((int)s.resets, 2);

    /* A reset drops the scene's chunks, which name cells: the chunk is recorded again and draws the right pixels. */
    embi_glyph_set_limits(gc, 512u, 1u);
    embi_scene *sc = embi_renderer_scene(rg.r);
    many_case one = {2, 3};
    uint8_t *frames[3] = {nullptr, nullptr, nullptr};
    uint32_t recorded[3] = {0, 0, 0};
    for (int pass = 0; pass < 3; pass++) {
        if (pass == 2) {
            /* Fill the atlas from a plain frame: the next frame resets. */
            (void)slug_rig_frame(&rg, 1.0f, scene_many, &mc, true, RGBA(255, 255, 255, 255));
            EMB_CHECK(embi_glyph_get_stats(gc).full > 0u);
        }
        embi_scene_begin_frame(sc);
        embi_scene_reset_frame_stats(sc);
        SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(rg.dev);
        const embi_dev_rect none = {0, 0, 0, 0};
        embi_frame *f = embi_frame_begin_scene(rg.r, W, H, 1.0f, false, none);
        EMB_REQUIRE(f != nullptr);
        if (!embi_frame_chunk_use(f, 0x99u, 0)) {
            embi_frame_chunk_begin(f);
            scene_many(f, &one);
            embi_frame_chunk_end(f, 0x99u, 0, nullptr);
        }
        embi_frame_end(f, cmd, rg.tex, true, RGBA(255, 255, 255, 255));
        embi_scene_end_frame(sc);
        SDL_SubmitGPUCommandBuffer(cmd);
        SDL_WaitForGPUIdle(rg.dev);
        recorded[pass] = embi_scene_get_stats(sc).prims_added;
        frames[pass] = slug_rig_read(&rg);
        EMB_REQUIRE(frames[pass] != nullptr);
    }
    EMB_CHECK_EQ_INT((int)recorded[0], 3);
    EMB_CHECK_EQ_INT((int)recorded[1], 0); /* a hit */
    EMB_CHECK_EQ_INT((int)recorded[2], 3); /* recorded again after the reset */
    const cmp c01 = compare(frames[0], frames[1], W, H, 0);
    const cmp c02 = compare(frames[0], frames[2], W, H, 0);
    EMB_CHECK_EQ_INT(c01.max, 0);
    EMB_CHECK_EQ_INT(c02.max, 0);
    for (int i = 0; i < 3; i++) {
        SDL_free(frames[i]);
    }
    slug_rig_close(&rg);
}

/* The atlas grows (its cells keep their place: a frame drawn before the growth is drawn the same after it). */
EMB_TEST(glyph_cache_grows_and_keeps_cells)
{
    slug_rig rg;
    if (!slug_rig_open(&rg, W, H)) {
        slug_rig_close(&rg);
        EMB_SKIP("no GPU device");
    }
    embi_glyph_cache *gc = embi_renderer_glyphs(rg.r);
    embi_glyph_set_limits(gc, 0u, 0u);
    embi_glyph_reset(gc);
    many_case few = {0, 6};
    (void)slug_rig_frame(&rg, 1.0f, scene_many, &few, true, RGBA(255, 255, 255, 255));
    uint8_t *before = slug_rig_read(&rg);
    EMB_REQUIRE(before != nullptr);
    const uint32_t side0 = embi_glyph_get_stats(gc).side;
    /* Many more cells (larger ones), drawn elsewhere: the atlas grows. */
    for (uint32_t k = 0; k < 6; k++) {
        many_case more = {6 + k * 30, 30};
        (void)slug_rig_frame(&rg, 1.0f, scene_many, &more, true, RGBA(255, 255, 255, 255));
    }
    const embi_glyph_stats s = embi_glyph_get_stats(gc);
    EMB_CHECK(s.growths > 0u);
    EMB_CHECK(s.side > side0);
    const uint64_t adds = s.adds;
    (void)slug_rig_frame(&rg, 1.0f, scene_many, &few, true, RGBA(255, 255, 255, 255));
    EMB_CHECK_EQ_INT((int)(embi_glyph_get_stats(gc).adds - adds), 0); /* still cached */
    uint8_t *after = slug_rig_read(&rg);
    EMB_REQUIRE(after != nullptr);
    EMB_CHECK_EQ_INT(compare(before, after, W, H, 0).max, 0);
    SDL_free(before);
    SDL_free(after);
    slug_rig_close(&rg);
}

/* A cell render that fails drops the cache, the frame draws no cached glyph (never stale texels), and the next frame
 * renders the cells again. */
EMB_TEST(glyph_cache_failed_flush_draws_no_stale_cells)
{
    slug_rig rg;
    if (!slug_rig_open(&rg, W, H)) {
        slug_rig_close(&rg);
        EMB_SKIP("no GPU device");
    }
    embi_glyph_cache *gc = embi_renderer_glyphs(rg.r);
    line_case lc = {true, 1.0f};
    /* Step 1 fails the atlas texture's creation, so it comes first, while there is none. The good frame is the one after
     * it. */
    uint8_t *good = nullptr;
    for (int step = 1; step <= 3; step++) {
        embi_glyph_reset(gc);
        embi_glyph_fault_next_flush(gc, step);
        (void)slug_rig_frame(&rg, 1.0f, scene_line, &lc, true, RGBA(255, 255, 255, 255));
        EMB_CHECK_EQ_INT((int)embi_glyph_get_stats(gc).cells, 0);
        EMB_CHECK_EQ_INT(step == 1 ? (embi_glyph_texture(gc) == nullptr ? 1 : 0) : 1, 1);
        uint8_t *bad = slug_rig_read(&rg);
        EMB_REQUIRE(bad != nullptr);
        /* The first row (above y 50) is all cached glyphs: hidden in the failed frame. The second is drawn by Slug. */
        uint32_t ink = 0;
        uint32_t ink2 = 0;
        for (uint32_t i = 0; i < W * H; i++) {
            if (i / W < 50u) {
                ink += bad[i * 4u] != 255 ? 1u : 0u;
            } else {
                ink2 += bad[i * 4u] != 255 ? 1u : 0u;
            }
        }
        EMB_CHECK_EQ_INT((int)ink, 0); /* the glyphs of the failed frame are hidden */
        EMB_CHECK(ink2 > 500u);
        SDL_free(bad);
        (void)slug_rig_frame(&rg, 1.0f, scene_line, &lc, true, RGBA(255, 255, 255, 255));
        EMB_CHECK_EQ_INT((int)embi_glyph_get_stats(gc).cells, 24);
        uint8_t *again = slug_rig_read(&rg);
        EMB_REQUIRE(again != nullptr);
        if (good == nullptr) {
            good = again;
            continue;
        }
        EMB_CHECK_EQ_INT(compare(good, again, W, H, 0).max, 0);
        SDL_free(again);
    }
    /* The frames drawn after a failure are the cached frames: the same glyphs with the cache off are within the bounds
     * of the sample comparison. */
    embi_glyph_set_enabled(gc, false);
    (void)slug_rig_frame(&rg, 1.0f, scene_line, &lc, true, RGBA(255, 255, 255, 255));
    uint8_t *slug = slug_rig_read(&rg);
    EMB_REQUIRE(slug != nullptr);
    EMB_CHECK(compare(good, slug, W, H, 2).max <= 4);
    SDL_free(slug);
    SDL_free(good);
    slug_rig_close(&rg);
}

/* Glyphs drawn under keys of their own (so their blobs are new to the slug cache, and its next upload has work), like
 * scene_many otherwise. */
typedef struct keyed_case {
    uint64_t key;
    uint32_t first, count;
} keyed_case;

static void scene_keyed(embi_frame *f, void *user)
{
    const keyed_case *kc = user;
    for (uint32_t i = 0; i < kc->count; i++) {
        const uint32_t k = kc->first + i;
        const int g = (int)(k % 3u);
        embi_qcurve q[32];
        const uint32_t n = glyph_curves(g, q);
        const float s = (10.0f + 0.25f * (float)k) / UPEM;
        const float m[6] = {s, 0.0f, 0.0f, -s, 4.0f + (float)(i % 12u) * 26.0f, 30.0f + (float)(i / 12u % 3u) * 30.0f};
        embi_frame_fill_text(f, kc->key + (uint64_t)g, q, n, m, RGBA(0, 0, 0, 255), 0.0f, false, 0, 0);
    }
}

/* One scene frame: the chunk key holds the glyphs of mc (recorded when the scene does not have it), and the chunk key2
 * those of extra (when not null). Returns the pixels (SDL_free them), the prims the frame recorded, and whether the
 * renderer asked for the frame to be drawn again without the scene. */
static uint8_t *chunk_frame(slug_rig *rg, uint64_t key, many_case *mc, uint64_t key2, many_case *extra,
                            uint32_t *recorded, bool *failed)
{
    embi_scene *sc = embi_renderer_scene(rg->r);
    embi_scene_begin_frame(sc);
    embi_scene_reset_frame_stats(sc);
    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(rg->dev);
    const embi_dev_rect none = {0, 0, 0, 0};
    embi_frame *f = embi_frame_begin_scene(rg->r, W, H, 1.0f, false, none);
    if (f == nullptr) {
        SDL_CancelGPUCommandBuffer(cmd);
        return nullptr;
    }
    if (!embi_frame_chunk_use(f, key, 0)) {
        embi_frame_chunk_begin(f);
        scene_many(f, mc);
        embi_frame_chunk_end(f, key, 0, nullptr);
    }
    if (extra != nullptr && !embi_frame_chunk_use(f, key2, 0)) {
        embi_frame_chunk_begin(f);
        scene_many(f, extra);
        embi_frame_chunk_end(f, key2, 0, nullptr);
    }
    embi_frame_end(f, cmd, rg->tex, true, RGBA(255, 255, 255, 255));
    embi_scene_end_frame(sc);
    SDL_SubmitGPUCommandBuffer(cmd);
    SDL_WaitForGPUIdle(rg->dev);
    *recorded = embi_scene_get_stats(sc).prims_added;
    *failed = embi_renderer_scene_failed(rg->r);
    return slug_rig_read(rg);
}

/* A plain frame of the glyphs of a and of b (when not null). */
typedef struct pair_case {
    many_case *a, *b;
} pair_case;

static void scene_pair(embi_frame *f, void *user)
{
    const pair_case *pc = user;
    scene_many(f, pc->a);
    if (pc->b != nullptr) {
        scene_many(f, pc->b);
    }
}

/* The cells are dropped at the end of a frame drawn without the scene (a failed cell render, a failed blob upload),
 * while the scene keeps a chunk recorded with them, and new cells take their texels. The scene's next frame records
 * the chunk again (it may not draw the texels it named) and draws what it drew at first. */
EMB_TEST(glyph_cache_drop_outside_the_scene_drops_its_chunks)
{
    slug_rig rg;
    if (!slug_rig_open(&rg, W, H)) {
        slug_rig_close(&rg);
        EMB_SKIP("no GPU device");
    }
    embi_glyph_cache *gc = embi_renderer_glyphs(rg.r);
    many_case chunk = {2, 3};
    many_case other = {50, 3}; /* larger glyphs, packed from the atlas origin like the chunk's once the cells are gone */
    for (int how = 0; how < 2; how++) {
        embi_glyph_reset(gc);
        embi_scene_clear(embi_renderer_scene(rg.r));
        uint32_t recorded = 0;
        bool failed = false;
        uint8_t *first = chunk_frame(&rg, 0x99u, &chunk, 0, nullptr, &recorded, &failed);
        EMB_REQUIRE(first != nullptr);
        EMB_CHECK_EQ_INT((int)recorded, 3);
        EMB_CHECK(!failed);
        const uint64_t gen = embi_glyph_generation(gc);
        const uint32_t drops = embi_glyph_get_stats(gc).drops;
        /* A plain frame with new cells whose render (how 0) or whose blobs' upload (how 1) fails: every cell goes. */
        keyed_case fresh = {0x7100u + 16u * (uint64_t)how, 50, 3};
        if (how == 0) {
            embi_glyph_fault_next_flush(gc, 3);
        } else {
            embi_slug_fault_next_upload(embi_renderer_slug(rg.r), 3);
        }
        (void)slug_rig_frame(&rg, 1.0f, scene_keyed, &fresh, true, RGBA(255, 255, 255, 255));
        const embi_glyph_stats st = embi_glyph_get_stats(gc);
        EMB_CHECK_EQ_INT((int)st.cells, 0);
        EMB_CHECK_EQ_INT((int)(st.drops - drops), 1);
        EMB_CHECK(embi_glyph_generation(gc) != gen);
        /* New cells over the chunk's texels. */
        (void)slug_rig_frame(&rg, 1.0f, scene_many, &other, true, RGBA(255, 255, 255, 255));
        EMB_CHECK_EQ_INT((int)embi_glyph_get_stats(gc).cells, 3);
        uint8_t *again = chunk_frame(&rg, 0x99u, &chunk, 0, nullptr, &recorded, &failed);
        EMB_REQUIRE(again != nullptr);
        EMB_CHECK_EQ_INT((int)recorded, 3); /* recorded again */
        EMB_CHECK(!failed);
        EMB_CHECK_EQ_INT(compare(first, again, W, H, 0).max, 0);
        SDL_free(again);
        /* And kept from there on. */
        again = chunk_frame(&rg, 0x99u, &chunk, 0, nullptr, &recorded, &failed);
        EMB_REQUIRE(again != nullptr);
        EMB_CHECK_EQ_INT((int)recorded, 0);
        EMB_CHECK_EQ_INT(compare(first, again, W, H, 0).max, 0);
        SDL_free(again);
        SDL_free(first);
    }
    slug_rig_close(&rg);
}

/* A cell render that fails in a scene frame: the frame asks to be drawn again without the scene, the redo draws what a
 * good frame draws, and the scene's next frame records its chunks again and draws the same. */
EMB_TEST(glyph_cache_failed_flush_in_a_scene_frame_is_drawn_again)
{
    slug_rig rg;
    if (!slug_rig_open(&rg, W, H)) {
        slug_rig_close(&rg);
        EMB_SKIP("no GPU device");
    }
    embi_glyph_cache *gc = embi_renderer_glyphs(rg.r);
    many_case chunk = {2, 3};
    many_case extra = {50, 3};
    pair_case both = {&chunk, &extra};
    /* The glyphs drawn from cells rendered without a failure. */
    (void)slug_rig_frame(&rg, 1.0f, scene_pair, &both, true, RGBA(255, 255, 255, 255));
    uint8_t *good = slug_rig_read(&rg);
    EMB_REQUIRE(good != nullptr);
    embi_glyph_reset(gc);
    uint32_t recorded = 0;
    bool failed = false;
    uint8_t *px = chunk_frame(&rg, 0x99u, &chunk, 0, nullptr, &recorded, &failed);
    EMB_REQUIRE(px != nullptr);
    EMB_CHECK_EQ_INT((int)recorded, 3);
    SDL_free(px);
    /* The kept chunk plus a new one with new cells, whose render fails. */
    embi_glyph_fault_next_flush(gc, 3);
    px = chunk_frame(&rg, 0x99u, &chunk, 0x9Au, &extra, &recorded, &failed);
    EMB_REQUIRE(px != nullptr);
    SDL_free(px);
    EMB_CHECK(failed);
    EMB_CHECK_EQ_INT((int)embi_glyph_get_stats(gc).cells, 0);
    /* The redo, without the scene. */
    (void)slug_rig_frame(&rg, 1.0f, scene_pair, &both, true, RGBA(255, 255, 255, 255));
    EMB_CHECK_EQ_INT((int)embi_glyph_get_stats(gc).cells, 6);
    px = slug_rig_read(&rg);
    EMB_REQUIRE(px != nullptr);
    EMB_CHECK_EQ_INT(compare(good, px, W, H, 0).max, 0);
    SDL_free(px);
    /* The scene's next frame: both chunks recorded again, the same pixels; and kept from there on. */
    for (int pass = 0; pass < 2; pass++) {
        px = chunk_frame(&rg, 0x99u, &chunk, 0x9Au, &extra, &recorded, &failed);
        EMB_REQUIRE(px != nullptr);
        EMB_CHECK(!failed);
        EMB_CHECK_EQ_INT((int)recorded, pass == 0 ? 6 : 0);
        EMB_CHECK_EQ_INT(compare(good, px, W, H, 0).max, 0);
        SDL_free(px);
    }
    SDL_free(good);
    slug_rig_close(&rg);
}

/* A frame that ends before its cells are rendered (here: no command buffer) leaves them pending. The next frame drops
 * every cell (the blobs they name were current in that frame only), and the scene's chunks with them, and renders the
 * cells it draws again. */
EMB_TEST(glyph_cache_cells_left_pending_are_dropped)
{
    slug_rig rg;
    if (!slug_rig_open(&rg, W, H)) {
        slug_rig_close(&rg);
        EMB_SKIP("no GPU device");
    }
    embi_glyph_cache *gc = embi_renderer_glyphs(rg.r);
    many_case chunk = {2, 3};
    many_case other = {50, 3};
    (void)slug_rig_frame(&rg, 1.0f, scene_many, &other, true, RGBA(255, 255, 255, 255));
    uint8_t *other_px = slug_rig_read(&rg);
    EMB_REQUIRE(other_px != nullptr);
    embi_glyph_reset(gc);
    uint32_t recorded = 0;
    bool failed = false;
    uint8_t *first = chunk_frame(&rg, 0x99u, &chunk, 0, nullptr, &recorded, &failed);
    EMB_REQUIRE(first != nullptr);
    EMB_CHECK_EQ_INT((int)recorded, 3);
    /* A frame that ends without a command buffer. */
    embi_frame *f = embi_frame_begin(rg.r, W, H, 1.0f);
    EMB_REQUIRE(f != nullptr);
    scene_many(f, &other);
    embi_frame_end(f, nullptr, rg.tex, true, RGBA(255, 255, 255, 255));
    embi_glyph_stats st = embi_glyph_get_stats(gc);
    EMB_CHECK_EQ_INT((int)st.pending, 3);
    const uint32_t drops = st.drops;
    const uint64_t adds = st.adds;
    /* The next frame drops them and renders its cells again (over the chunk's texels). */
    (void)slug_rig_frame(&rg, 1.0f, scene_many, &other, true, RGBA(255, 255, 255, 255));
    st = embi_glyph_get_stats(gc);
    EMB_CHECK_EQ_INT((int)(st.drops - drops), 1);
    EMB_CHECK_EQ_INT((int)(st.adds - adds), 3);
    EMB_CHECK_EQ_INT((int)st.cells, 3);
    EMB_CHECK_EQ_INT((int)st.pending, 0);
    uint8_t *px = slug_rig_read(&rg);
    EMB_REQUIRE(px != nullptr);
    EMB_CHECK_EQ_INT(compare(other_px, px, W, H, 0).max, 0);
    SDL_free(px);
    /* The chunk is recorded again and draws what it drew. */
    px = chunk_frame(&rg, 0x99u, &chunk, 0, nullptr, &recorded, &failed);
    EMB_REQUIRE(px != nullptr);
    EMB_CHECK_EQ_INT((int)recorded, 3);
    EMB_CHECK_EQ_INT(compare(first, px, W, H, 0).max, 0);
    SDL_free(px);
    SDL_free(other_px);
    SDL_free(first);
    slug_rig_close(&rg);
}

EMB_RENDER_TEST_MAIN()
