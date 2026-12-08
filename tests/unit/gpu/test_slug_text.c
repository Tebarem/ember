#include "emb_render_test.h"

#include "render_check.h"

#include "../text/coverage_tone.h"

#include <SDL3/SDL_stdinc.h>

/* The text path of the renderer: embi_frame_fill_text. A one px stem, wound counter-clockwise
 * and clockwise, at 10.5 .. 11.5: the two columns it touches are half covered, and the tone curve (coverage_tone.h) reshapes
 * that coverage, whichever way the outline is wound. */

#define W 48
#define H 32

static void rect_curves(embi_qcurve out[4], float x0, float y0, float x1, float y1, bool ccw)
{
    const float px[5] = {x0, x1, x1, x0, x0};
    const float py[5] = {y0, y0, y1, y1, y0};
    for (int k = 0; k < 4; k++) {
        const int a = ccw ? k : 4 - k;
        const int c = ccw ? k + 1 : 3 - k;
        out[k] = (embi_qcurve){px[a], py[a], 0.5f * (px[a] + px[c]), 0.5f * (py[a] + py[c]), px[c], py[c]};
    }
}

typedef struct stem_case {
    uint32_t color;
    bool ccw;
    bool lcd_requested;
} stem_case;

static void scene_stem(embi_frame *f, void *user)
{
    const stem_case *c = user;
    embi_qcurve q[4];
    rect_curves(q, 10.5f, 8.0f, 11.5f, 24.0f, c->ccw);
    const float id[6] = {1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f};
    embi_frame_fill_text(f, c->ccw ? 0x1001u : 0x1002u, q, 4, id, c->color, c->lcd_requested, 0.0f, 0, 0);
}

static int alpha_at(const uint8_t *px, int x, int y)
{
    return px[((size_t)y * W + (size_t)x) * 4u + 3u];
}

EMB_TEST(text_tone_reshapes_half_coverage_for_both_windings_and_colors)
{
    static const uint32_t colors[3] = {RGBA(0, 0, 0, 255), RGBA(255, 255, 255, 255), RGBA(29, 29, 29, 255)};
    for (int k = 0; k < 3; k++) {
        for (int w = 0; w < 2; w++) {
            stem_case c = {colors[k], w == 0, false};
            uint8_t *a = emb_test_render(W, H, scene_stem, &c);
            EMB_RENDER_OR_SKIP(a);
            /* The tone of the color, as covtone says: lighter text lifts half coverage, darker text lowers it. */
            const int want = (int)(255.0f * covtone(0.5f, covtone_lum(colors[k])) + 0.5f);
            SDL_Log("tone: color %d, half coverage gives alpha %d, want %d", k, alpha_at(a, 10, 16), want);
            EMB_CHECK(want > 90 && want < 220);
            EMB_CHECK(SDL_abs(alpha_at(a, 10, 16) - want) <= 3);
            EMB_CHECK(SDL_abs(alpha_at(a, 11, 16) - want) <= 3);
            /* The neighbors outside stay empty. */
            EMB_CHECK_EQ_INT(alpha_at(a, 9, 16), 0);
            EMB_CHECK_EQ_INT(alpha_at(a, 12, 16), 0);
            /* So do the rows beyond the ends of the stem. */
            EMB_CHECK_EQ_INT(alpha_at(a, 10, 7), 0);
            EMB_CHECK_EQ_INT(alpha_at(a, 10, 24), 0);
            SDL_free(a);
        }
    }
}

/* LCD is honored only where the frame allows it: with no opaque backdrop (the default of a new
 * frame) a request for LCD draws the gray result. */
EMB_TEST(text_lcd_request_without_backdrop_is_gray)
{
    stem_case gray = {RGBA(0, 0, 0, 255), true, false};
    stem_case lcd = {RGBA(0, 0, 0, 255), true, true};
    uint8_t *a = emb_test_render(W, H, scene_stem, &gray);
    EMB_RENDER_OR_SKIP(a);
    uint8_t *b = emb_test_render(W, H, scene_stem, &lcd);
    EMB_REQUIRE(b != nullptr);
    for (int x = 8; x < 14; x++) {
        EMB_CHECK_EQ_INT(alpha_at(a, x, 16), alpha_at(b, x, 16));
        EMB_CHECK_EQ_INT(b[((size_t)16 * W + (size_t)x) * 4u], a[((size_t)16 * W + (size_t)x) * 4u]);
    }
    SDL_free(a);
    SDL_free(b);
}

/* LCD text takes the tone curve per color channel, with that channel's own value. A wide bar whose top edge runs through
 * the middle of a pixel row covers half of every channel in that row, whatever the filter along x; over a mid gray
 * backdrop each channel then lands where covtone_lcd says for its value, on RGB and BGR panels alike. */
static void scene_lcd_bar(embi_frame *f, void *user)
{
    const embi_text_aa *aa = user;
    const float square[4] = {0, 0, 0, 0};
    const float page[4] = {0, 0, (float)W, (float)H};
    embi_frame_fill(f, page, square, RGBA(128, 128, 128, 255), 0, 0);
    embi_frame_set_text_aa(f, *aa, false);
    embi_frame_set_opaque_backdrop(f, true);
    embi_qcurve q[4];
    rect_curves(q, 10.0f, 8.5f, 34.0f, 24.0f, true);
    const float id[6] = {1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f};
    embi_frame_fill_text(f, 0x1003u, q, 4, id, RGBA(255, 128, 0, 255), true, 0.0f, 0, 0);
}

EMB_TEST(text_lcd_tone_is_per_channel)
{
    static const embi_text_aa orders[2] = {EMBI_TEXT_AA_LCD_RGB, EMBI_TEXT_AA_LCD_BGR};
    static const int text[3] = {255, 128, 0};
    for (int k = 0; k < 2; k++) {
        embi_text_aa aa = orders[k];
        uint8_t *a = emb_test_render(W, H, scene_lcd_bar, &aa);
        EMB_RENDER_OR_SKIP(a);
        const uint8_t *half = a + ((size_t)8 * W + 22u) * 4u, *full = a + ((size_t)16 * W + 22u) * 4u;
        int want[3];
        for (int c = 0; c < 3; c++) {
            const float t = covtone_lcd(0.5f, (float)text[c] / 255.0f);
            want[c] = (int)(128.0f + ((float)text[c] - 128.0f) * t + 0.5f);
            EMB_CHECK(SDL_abs((int)half[c] - want[c]) <= 3);
            EMB_CHECK(SDL_abs((int)full[c] - text[c]) <= 1);
        }
        SDL_Log("lcd tone, order %d: half covered row gives %d %d %d, want %d %d %d", k, half[0], half[1], half[2], want[0],
                want[1], want[2]);
        /* Red is lifted and blue lowered by different amounts: a channel toned with another's value would miss by tens. */
        EMB_CHECK(want[0] - 128 > 128 - want[2] + 20);
        SDL_free(a);
    }
}

/* LCD text among other prims: each run of LCD text between other prims is a batch drawn in three passes, and a frame is
 * held to a number of those; past it the other prims are drawn in the three passes too. A row of stems a third of a px off
 * the grid, each followed by a fill: with few stems or many, every stem is there with red and blue apart, and the fills
 * and the page have their colors in all three channels. */
#define ROW_W 400
#define ROW_H 40

static void scene_lcd_row(embi_frame *f, void *user)
{
    const int *stems = user;
    const float square[4] = {0, 0, 0, 0};
    const float page[4] = {0, 0, (float)ROW_W, (float)ROW_H};
    embi_frame_fill(f, page, square, RGBA(255, 255, 255, 255), 0, 0);
    embi_frame_set_text_aa(f, EMBI_TEXT_AA_LCD_RGB, false);
    embi_frame_set_opaque_backdrop(f, true);
    const float id[6] = {1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f};
    for (int k = 0; k < *stems; k++) {
        const float x = 4.0f + 3.0f * (float)k + 1.0f / 3.0f;
        embi_qcurve q[4];
        rect_curves(q, x, 8.0f, x + 1.0f, 24.0f, true);
        embi_frame_fill_text(f, 0x2000u + (uint64_t)k, q, 4, id, RGBA(0, 0, 0, 255), true, 0.0f, 0, 0);
        const float dot[4] = {4.0f + 3.0f * (float)k, 30.0f, 2.0f, 2.0f};
        embi_frame_fill(f, dot, square, RGBA(200, 120, 40, 255), 0, 0);
    }
}

EMB_TEST(text_lcd_among_many_prims_stays_lcd)
{
    static const int counts[2] = {8, 120};
    uint8_t *rows[2] = {nullptr, nullptr};
    for (int n = 0; n < 2; n++) {
        int stems = counts[n];
        uint8_t *a = emb_test_render(ROW_W, ROW_H, scene_lcd_row, &stems);
        if (a == nullptr) {
            SDL_free(rows[0]);
            EMB_SKIP("no GPU device");
        }
        rows[n] = a;
        int colored = 0, inked = 0, dots = 0;
        for (int k = 0; k < stems; k++) {
            int ink = 0;
            for (int x = 4 + 3 * k; x < 4 + 3 * k + 3; x++) {
                const uint8_t *p = a + ((size_t)16 * ROW_W + (size_t)x) * 4u;
                ink += 255 - p[1];
                colored += SDL_abs((int)p[0] - (int)p[2]) > 24 ? 1 : 0;
            }
            inked += ink > 150 ? 1 : 0;
            const uint8_t *d = a + ((size_t)30 * ROW_W + (size_t)(4 + 3 * k)) * 4u;
            dots += d[0] == 200 && d[1] == 120 && d[2] == 40 && d[3] == 255 ? 1 : 0;
        }
        const uint8_t *page = a + ((size_t)36 * ROW_W + 390u) * 4u;
        SDL_Log("lcd row of %d stems: %d with ink, %d pixels with red and blue apart, %d fills right", stems, inked, colored,
                dots);
        EMB_CHECK_EQ_INT(inked, stems);
        EMB_CHECK(colored >= stems);
        EMB_CHECK_EQ_INT(dots, stems);
        EMB_CHECK(page[0] == 255 && page[1] == 255 && page[2] == 255 && page[3] == 255);
    }
    /* The first stems are the same pixels in both frames: the way the frame is batched does not show. */
    int differ = 0;
    for (int y = 0; y < ROW_H; y++) {
        for (int x = 0; x < 4 + 3 * counts[0]; x++) {
            const size_t i = ((size_t)y * ROW_W + (size_t)x) * 4u;
            differ += SDL_memcmp(rows[0] + i, rows[1] + i, 4) != 0 ? 1 : 0;
        }
    }
    EMB_CHECK_EQ_INT(differ, 0);
    SDL_free(rows[0]);
    SDL_free(rows[1]);
}

/* embi_frame_text_target: the device matrix, and fit and lcd flags per transform. */
static void scene_target(embi_frame *f, void *user)
{
    int *bad = user;
    embi_text_target t;
    if (!embi_frame_text_target(f, 0, &t) || !t.fit || t.lcd) {
        *bad |= 1; /* device scale: fit, no LCD without a backdrop */
    }
    embi_frame_set_text_aa(f, EMBI_TEXT_AA_LCD_RGB, false);
    embi_frame_set_opaque_backdrop(f, true);
    if (!embi_frame_text_target(f, 0, &t) || !t.fit || !t.lcd) {
        *bad |= 2;
    }
    const float rot[6] = {0.0f, 1.0f, -1.0f, 0.0f, 0.0f, 0.0f};
    if (!embi_frame_text_target(f, embi_frame_xform(f, rot), &t) || t.fit || t.lcd) {
        *bad |= 4; /* a quarter turn is not axis aligned for the fit */
    }
    const float turn[6] = {1.0f, -2.4e-7f, 2.4e-7f, 1.0f, 0.0f, 0.0f};
    if (!embi_frame_text_target(f, embi_frame_xform(f, turn), &t) || !t.fit || !t.lcd) {
        *bad |= 256; /* rotate(360deg): float noise in the matrix is not a rotation */
    }
    const float mirror[6] = {-1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f};
    if (!embi_frame_text_target(f, embi_frame_xform(f, mirror), &t) || t.fit) {
        *bad |= 8;
    }
    embi_frame_set_text_aa(f, EMBI_TEXT_AA_LCD_RGB, true);
    const float scl[6] = {2.0f, 0.0f, 0.0f, 2.0f, 3.0f, 4.0f};
    const uint32_t xs = embi_frame_xform(f, scl);
    if (!embi_frame_text_target(f, xs, &t) || t.fit || t.lcd) {
        *bad |= 16; /* a transform animation runs */
    }
    if (!embi_frame_text_target(f, 0, &t) || !t.fit || !t.lcd) {
        *bad |= 32; /* the device-scale transform is unaffected */
    }
    embi_frame_set_text_aa(f, EMBI_TEXT_AA_LCD_RGB, false);
    if (!embi_frame_text_target(f, xs, &t) || !t.fit || !t.lcd || t.m[0] != 2.0f || t.m[4] != 3.0f) {
        *bad |= 64;
    }
    embi_frame_set_lcd_allowed(f, false);
    if (!embi_frame_text_target(f, xs, &t) || !t.fit || t.lcd) {
        *bad |= 128;
    }
}

EMB_TEST(text_target_reports_fit_and_lcd)
{
    int bad = 0;
    uint8_t *px = emb_test_render(8, 8, scene_target, &bad);
    EMB_RENDER_OR_SKIP(px);
    EMB_CHECK_EQ_INT(bad, 0);
    SDL_free(px);
}

EMB_RENDER_TEST_MAIN()
