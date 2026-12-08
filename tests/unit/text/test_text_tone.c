/*
 * The text tone curve (shaders/box.slang textTone, mirrored in coverage_tone.h):
 *   - monotonic in coverage for every text color, 0 to 0 and 1 to 1;
 *   - continuous in the text color, in particular across the mid luminance where the correction has no background to work
 *     against (the text value equals its opposite at 0.5), on the mirror and on the GPU (the ink of gray text of
 *     luminance 0.49, 0.50 and 0.51);
 *   - text on a rotated transform (drawn unfitted) has the ink weight of the same text unrotated (fitted), within 5%.
 */
#include "text_fixture.h"

#include "coverage_tone.h"
#include "emb_render_test.h"

#include "../gpu/render_check.h"

#include <SDL3/SDL_init.h>

/* The gray tone (lcd false) or the tone of an LCD channel. */
static float tone_of(bool lcd, float cov, float src)
{
    return lcd ? covtone_lcd(cov, src) : covtone(cov, src);
}

EMB_TEST(tone_is_monotonic_in_coverage_for_every_color)
{
    for (int lcd = 0; lcd < 2; lcd++) {
        for (int c = 0; c <= 255; c++) {
            const float src = (float)c / 255.0f;
            EMB_CHECK(SDL_fabsf(tone_of(lcd != 0, 0.0f, src)) < 1e-3f);
            EMB_CHECK(SDL_fabsf(tone_of(lcd != 0, 1.0f, src) - 1.0f) < 1e-3f);
            float prev = tone_of(lcd != 0, 0.0f, src);
            for (int i = 1; i <= 256; i++) {
                const float v = tone_of(lcd != 0, (float)i / 256.0f, src);
                EMB_CHECK(v >= prev - 1e-5f);
                EMB_CHECK(v >= 0.0f && v <= 1.0f);
                prev = v;
            }
        }
    }
}

EMB_TEST(tone_is_continuous_in_color_across_mid_luminance)
{
    /* Steps of 1/2048 of luminance across 0.4 to 0.6: neighbours differ by far less than one 8-bit step of alpha scaled
     * by the steepest part of the curve. */
    float worst = 0.0f;
    for (int i = 0; i < 410; i++) {
        const float s0 = 0.4f + (float)i / 2048.0f, s1 = 0.4f + (float)(i + 1) / 2048.0f;
        for (int k = 1; k < 32; k++) {
            const float a = (float)k / 32.0f;
            const float d = SDL_fabsf(covtone(a, s1) - covtone(a, s0));
            worst = d > worst ? d : worst;
        }
    }
    SDL_Log("tone: largest alpha step across 0.4 to 0.6 of luminance: %.5f", worst);
    EMB_CHECK(worst < 0.004f);
    /* Across the guard band itself (|2 src - 1| < 1/256), where the closed form is replaced by its limit. */
    const float lo = 0.5f - 1.0f / 512.0f, hi = 0.5f + 1.0f / 512.0f;
    for (int k = 1; k < 32; k++) {
        const float a = (float)k / 32.0f;
        EMB_CHECK(SDL_fabsf(covtone(a, hi + 1e-4f) - covtone(a, hi - 1e-4f)) < 0.002f);
        EMB_CHECK(SDL_fabsf(covtone(a, lo + 1e-4f) - covtone(a, lo - 1e-4f)) < 0.002f);
    }
}

#define W 240
#define H 240

typedef struct scene {
    embi_text *t;
    embi_text_layout lay;
    embi_text_vruns vr;
    float xf[6];
    bool use_xf;
    uint32_t bg, fg;
} scene;

static bool scene_open(scene *s, const char *text, float size)
{
    SDL_memset(s, 0, sizeof *s);
    s->t = embi_text_create();
    if (s->t == nullptr) {
        return false;
    }
    embi_face_desc d = {0};
    d.family = tx_s("Noto Test");
    if (tx_add_file(s->t, "tests/fonts/NotoSans-Regular.ttf", &d) != 1) {
        return false;
    }
    static embi_str fam;
    fam = tx_s("Noto Test");
    embi_text_style st;
    tx_style(&st, &fam, 1, size);
    if (!tx_shape(s->t, text, &st, &s->lay) || !embi_text_line(&s->lay, 0, s->lay.text_len, &s->vr)) {
        return false;
    }
    s->bg = RGBA(255, 255, 255, 255);
    s->fg = RGBA(29, 29, 29, 255);
    return true;
}

static void scene_close(scene *s)
{
    embi_text_vruns_free(&s->vr);
    embi_text_layout_free(&s->lay);
    embi_text_destroy(s->t);
}

static void draw_scene(embi_frame *f, void *user)
{
    scene *s = user;
    const float square[4] = {0, 0, 0, 0};
    const float page[4] = {0, 0, (float)W, (float)H};
    embi_frame_fill(f, page, square, s->bg, 0, 0);
    embi_frame_set_text_aa(f, EMBI_TEXT_AA_GRAY, false);
    embi_frame_set_opaque_backdrop(f, true);
    embi_text_draw(s->t, f, &s->lay, &s->vr, 10.0f, 40.0f, s->fg, s->use_xf ? embi_frame_xform(f, s->xf) : 0, 0);
}

/* The ink weight of a render: the sum over pixels of the pixel's position between the backdrop and the text color (taken
 * along the green channel, in which every test color differs from the backdrop). */
static double ink_weight(const uint8_t *px, uint32_t bg, uint32_t fg)
{
    const double b = (double)((bg >> 8) & 255u), f = (double)((fg >> 8) & 255u);
    double sum = 0.0;
    for (int i = 0; i < W * H; i++) {
        sum += ((double)px[i * 4 + 1] - b) / (f - b);
    }
    return sum;
}

EMB_TEST(tone_is_continuous_in_color_on_the_gpu)
{
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        EMB_SKIP("no video subsystem");
    }
    scene s;
    EMB_REQUIRE(scene_open(&s, "Hamburgefonstiv 0123", 14.0f));
    s.bg = RGBA(255, 255, 255, 255);
    double w[3];
    const int grays[3] = {120, 128, 136};
    for (int i = 0; i < 3; i++) {
        s.fg = RGBA(grays[i], grays[i], grays[i], 255);
        uint8_t *px = emb_test_render(W, H, draw_scene, &s);
        if (px == nullptr) {
            scene_close(&s);
            EMB_SKIP("no GPU device");
        }
        w[i] = ink_weight(px, s.bg, s.fg);
        SDL_free(px);
    }
    SDL_Log("tone: ink weight of gray text 120 / 128 / 136: %.1f %.1f %.1f", w[0], w[1], w[2]);
    EMB_CHECK(w[1] > 100.0);
    EMB_CHECK(SDL_fabs(w[0] - w[1]) < 0.03 * w[1]);
    EMB_CHECK(SDL_fabs(w[2] - w[1]) < 0.03 * w[1]);
    scene_close(&s);
}

EMB_TEST(rotated_text_has_the_ink_weight_of_unrotated_text)
{
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        EMB_SKIP("no video subsystem");
    }
    /* A quarter turn: x' = -y + 90, y' = x + 10, so the text runs down the target. */
    const float quarter[6] = {0.0f, 1.0f, -1.0f, 0.0f, 90.0f, 10.0f};
    const float sizes[5] = {12.0f, 14.0f, 16.0f, 20.0f, 24.0f};
    const uint32_t colors[2][2] = {{RGBA(255, 255, 255, 255), RGBA(29, 29, 29, 255)},
                                   {RGBA(30, 30, 30, 255), RGBA(232, 232, 232, 255)}};
    for (int c = 0; c < 2; c++) {
        for (int i = 0; i < 5; i++) {
            scene s;
            EMB_REQUIRE(scene_open(&s, "Hamburgefonstiv 0123", sizes[i]));
            s.bg = colors[c][0];
            s.fg = colors[c][1];
            uint8_t *flat = emb_test_render(W, H, draw_scene, &s);
            if (flat == nullptr) {
                scene_close(&s);
                EMB_SKIP("no GPU device");
            }
            s.use_xf = true;
            SDL_memcpy(s.xf, quarter, sizeof quarter);
            uint8_t *turned = emb_test_render(W, H, draw_scene, &s);
            if (turned == nullptr) {
                SDL_free(flat);
                scene_close(&s);
            }
            EMB_REQUIRE(turned != nullptr);
            const double wf = ink_weight(flat, s.bg, s.fg), wt = ink_weight(turned, s.bg, s.fg);
            SDL_Log("rotated text, %s theme, %.0f px: ink %.1f unrotated, %.1f rotated (ratio %.3f)", c == 0 ? "light" : "dark",
                    sizes[i], wf, wt, wt / wf);
            EMB_CHECK(wf > 50.0);
            EMB_CHECK(SDL_fabs(wt - wf) < 0.05 * wf);
            SDL_free(flat);
            SDL_free(turned);
            scene_close(&s);
        }
    }
}

int main(void)
{
    const bool video = SDL_Init(SDL_INIT_VIDEO);
    const int rc = emb_test_run_all();
    if (video) {
        SDL_Quit();
    }
    return rc;
}
