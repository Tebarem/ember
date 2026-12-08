/*
 * Text coverage against an exact reference.
 *
 * A test string is drawn by the text pipeline in gray antialiasing, white on a transparent target, with the grid fit off
 * (a tiny skew in the transform turns the fit and the baseline snap off, as in test_text_crisp_lcd.c). The same outlines
 * go through the CPU box-filter reference (coverage_ref.h) with the same glyph-to-device map. The alpha channel of the
 * target is compared with the reference coverage:
 *   - mean and p99 of |alpha - ref| over the pixels where either is nonzero (the text paths apply the text tone curve
 *     to the coverage, so their reference goes through the same curve, text_tone), and the maximum;
 *   - holes: pixels with reference coverage 1 where the GPU is not within 2/255 of 1, leaks: pixels with reference
 *     coverage 0 where the GPU is not within 2/255 of 0.
 * One line per font and size is printed. The assertions are loose on purpose: they are the baseline, and the printed
 * numbers are the tuning gate for later work on the text pipeline (tighten the assertions as it improves).
 */
#include "text_fixture.h"

#include "coverage_ref.h"
#include "coverage_tone.h"
#include "emb_gold.h"
#include "emb_render_test.h"

#include "../gpu/render_check.h"
#include "../gpu/slug_rig.h"

#include "gpu/glyph.h"

#include <SDL3/SDL_init.h>

#define TW 560
#define TH 64
#define TEXT_X 3.3f
#define TEXT_Y 40.6f
#define SKEW 1e-3f
#define TEXT_STRING "Hamburgefonstiv 0123 &@ewzk"
#define PI_D 3.14159265358979323846

/* ------------------------------------------------------------------ reference self-test */

static void quad_line(float (*q)[6], uint32_t *n, float x0, float y0, float x1, float y1)
{
    float *p = q[(*n)++];
    p[0] = x0;
    p[1] = y0;
    p[2] = 0.5f * (x0 + x1);
    p[3] = 0.5f * (y0 + y1);
    p[4] = x1;
    p[5] = y1;
}

static float overlap(float a0, float a1, float b0, float b1)
{
    const float lo = a0 > b0 ? a0 : b0, hi = a1 < b1 ? a1 : b1;
    return hi > lo ? hi - lo : 0.0f;
}

EMB_TEST(reference_rect_and_circle)
{
    /* A 3.5 x 2.25 rectangle at a fractional offset: every pixel is the product of two overlaps. */
    const float rx0 = 1.3f, ry0 = 0.6f, rx1 = rx0 + 3.5f, ry1 = ry0 + 2.25f;
    float q[64][6];
    uint32_t n = 0;
    quad_line(q, &n, rx0, ry0, rx1, ry0);
    quad_line(q, &n, rx1, ry0, rx1, ry1);
    quad_line(q, &n, rx1, ry1, rx0, ry1);
    quad_line(q, &n, rx0, ry1, rx0, ry0);
    float out[8 * 6];
    covref_raster((const float (*)[6])q, n, 8, 6, out);
    float worst = 0.0f;
    for (int y = 0; y < 6; y++) {
        for (int x = 0; x < 8; x++) {
            const float want = overlap((float)x, (float)x + 1.0f, rx0, rx1) * overlap((float)y, (float)y + 1.0f, ry0, ry1);
            const float d = SDL_fabsf(out[y * 8 + x] - want);
            worst = d > worst ? d : worst;
        }
    }
    SDL_Log("reference rect: worst error %.6f", (double)worst);
    EMB_CHECK(worst < 1e-4f);

    /* The same rectangle drawn the other way round gives the same coverage. */
    n = 0;
    quad_line(q, &n, rx0, ry0, rx0, ry1);
    quad_line(q, &n, rx0, ry1, rx1, ry1);
    quad_line(q, &n, rx1, ry1, rx1, ry0);
    quad_line(q, &n, rx1, ry0, rx0, ry0);
    float rev[8 * 6];
    covref_raster((const float (*)[6])q, n, 8, 6, rev);
    float dd = 0.0f;
    for (int i = 0; i < 48; i++) {
        dd = SDL_fabsf(rev[i] - out[i]) > dd ? SDL_fabsf(rev[i] - out[i]) : dd;
    }
    EMB_CHECK(dd < 1e-6f);

    /* A circle of radius 10 made of 32 quads: total area within 0.1% of pi r^2. */
    const float cx = 12.3f, cy = 11.7f, r = 10.0f;
    const int segs = 32;
    const float step = (float)(2.0 * PI_D) / (float)segs;
    n = 0;
    for (int i = 0; i < segs; i++) {
        const float a0 = (float)i * step, a1 = a0 + step, am = 0.5f * (a0 + a1);
        const float rc = r / SDL_cosf(0.5f * step);
        float *p = q[n++];
        p[0] = cx + r * SDL_cosf(a0);
        p[1] = cy + r * SDL_sinf(a0);
        p[2] = cx + rc * SDL_cosf(am);
        p[3] = cy + rc * SDL_sinf(am);
        p[4] = cx + r * SDL_cosf(a1);
        p[5] = cy + r * SDL_sinf(a1);
    }
    float circ[26 * 26];
    covref_raster((const float (*)[6])q, n, 26, 26, circ);
    double area = 0.0;
    for (int i = 0; i < 26 * 26; i++) {
        area += (double)circ[i];
    }
    const double want = PI_D * (double)r * (double)r;
    SDL_Log("reference circle: area %.3f, pi r^2 %.3f (%.4f%%)", area, want, 100.0 * (area - want) / want);
    EMB_CHECK(SDL_fabs(area - want) < 0.001 * want);
}

/* ------------------------------------------------------------------ the comparison */

/* The text path applies the text tone curve to the coverage (white text), so the reference is
 * passed through the same curve (coverage_tone.h) before the GPU alpha is compared with it. */
static float text_tone(float c)
{
    return covtone(c, 1.0f);
}

static void tone_ref(float *ref, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) {
        ref[i] = text_tone(ref[i] < 0.0f ? 0.0f : (ref[i] > 1.0f ? 1.0f : ref[i]));
    }
}

typedef struct curve_buf {
    float (*q)[6];
    uint32_t n, cap;
} curve_buf;

/* Appends one curve to b, mapped to the device by x += skew * y. */
static void curve_push(curve_buf *b, const float q[6], float skew)
{
    if (b->n == b->cap) {
        b->cap = b->cap ? b->cap * 2u : 1024u;
        b->q = SDL_realloc(b->q, (size_t)b->cap * sizeof *b->q);
        if (b->q == nullptr) {
            b->n = b->cap = 0;
            return;
        }
    }
    float *o = b->q[b->n++];
    for (int i = 0; i < 6; i += 2) {
        o[i] = q[i] + skew * q[i + 1];
        o[i + 1] = q[i + 1];
    }
}

static void collect(void *user, const float q[6])
{
    /* The map to the device: the tiny skew of the transform (x += SKEW * y). */
    curve_push(user, q, SKEW);
}

static void collect_plain(void *user, const float q[6])
{
    curve_push(user, q, 0.0f);
}

typedef struct scene {
    embi_text *t;
    embi_text_layout lay;
    embi_text_vruns vr;
    /* 0: the text through embi_text_draw (the plain path, as the skew turns the grid fit off). 1: the same device outlines
     * through embi_frame_fill_text, the path of real text. Both apply the text tone curve. 2: as 1, with the size
     * given in px per em (the small text path of embi_frame_fill_text). */
    int mode;
    float size;
    const float (*q)[6];
    uint32_t nq;
} scene;

static void draw_scene(embi_frame *f, void *user)
{
    scene *s = user;
    const float xf[6] = {1.0f, 0.0f, SKEW, 1.0f, 0.0f, 0.0f};
    embi_frame_set_text_aa(f, EMBI_TEXT_AA_GRAY, false);
    if (s->mode != 0) {
        const float id[6] = {1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f};
        embi_frame_fill_text(f, 0x7000u + (uint64_t)s->size, (const embi_qcurve *)s->q, s->nq, id,
                             RGBA(255, 255, 255, 255), false,
                             s->mode == 2 ? s->size : 0.0f, 0, 0);
        return;
    }
    embi_text_draw(s->t, f, &s->lay, &s->vr, TEXT_X, TEXT_Y, RGBA(255, 255, 255, 255), embi_frame_xform(f, xf), 0);
}

static int cmp_float(const void *a, const void *b)
{
    const float x = *(const float *)a, y = *(const float *)b;
    return (x > y) - (x < y);
}

typedef struct stats {
    double mean, p99, max;
    uint32_t holes, leaks, glyph_px;
} stats;

enum { M_OK = 0, M_FAIL = 1, M_NO_GPU = 2 };

static int measure(embi_text *t, const char *family, float size, int mode, stats *st)
{
    SDL_memset(st, 0, sizeof *st);
    scene s = {.t = t, .mode = mode, .size = size};
    embi_str fam = tx_s(family);
    embi_text_style style;
    tx_style(&style, &fam, 1, size);
    if (!tx_shape(t, TEXT_STRING, &style, &s.lay)) {
        return M_FAIL;
    }
    if (!embi_text_line(&s.lay, 0, s.lay.text_len, &s.vr)) {
        embi_text_layout_free(&s.lay);
        return M_FAIL;
    }
    curve_buf cb = {0};
    embi_text_outline(t, &s.lay, &s.vr, TEXT_X, TEXT_Y, collect, &cb);
    s.q = (const float (*)[6])cb.q;
    s.nq = cb.n;
    uint8_t *px = emb_test_render(TW, TH, draw_scene, &s);
    if (px == nullptr) {
        SDL_free(cb.q);
        embi_text_vruns_free(&s.vr);
        embi_text_layout_free(&s.lay);
        return emb_test_cur_skip != nullptr ? M_NO_GPU : M_FAIL;
    }
    float *ref = SDL_calloc((size_t)TW * TH, sizeof(float));
    float *diff = SDL_calloc((size_t)TW * TH, sizeof(float));
    bool ok = ref != nullptr && diff != nullptr && cb.n > 0;
    if (ok) {
        covref_raster((const float (*)[6])cb.q, cb.n, TW, TH, ref);
        tone_ref(ref, (uint32_t)TW * TH);
        uint32_t nd = 0;
        double sum = 0.0;
        for (uint32_t i = 0; i < (uint32_t)TW * TH; i++) {
            const float g = (float)px[i * 4 + 3] / 255.0f;
            const float r = ref[i];
            if (r > 0.002f) {
                st->glyph_px++;
            }
            if (r > 0.998f && g < 1.0f - 2.0f / 255.0f - 1e-4f) {
                st->holes++;
            }
            if (r < 0.002f && g > 2.0f / 255.0f + 1e-4f) {
                st->leaks++;
            }
            if (r > 0.002f || px[i * 4 + 3] != 0) {
                const float d = SDL_fabsf(g - r);
                diff[nd++] = d;
                sum += (double)d;
                st->max = (double)d > st->max ? (double)d : st->max;
            }
        }
        if (nd > 0) {
            SDL_qsort(diff, nd, sizeof(float), cmp_float);
            st->mean = sum / (double)nd;
            st->p99 = (double)diff[(size_t)((double)(nd - 1) * 0.99)];
        }
        ok = st->glyph_px > 0;
    }
    SDL_free(ref);
    SDL_free(diff);
    SDL_free(cb.q);
    SDL_free(px);
    embi_text_vruns_free(&s.vr);
    embi_text_layout_free(&s.lay);
    return ok ? M_OK : M_FAIL;
}

EMB_TEST(coverage_against_reference)
{
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        EMB_SKIP("no video subsystem");
    }
    static const struct {
        const char *file, *family, *label;
    } fonts[] = {
        {"tests/fonts/NotoSans-Regular.ttf", "Noto Test", "NotoSans"},
        {"tests/fonts/SourceSans3-Regular.otf", "Source Test", "SourceSans3"},
    };
    static const float sizes[] = {8, 9, 10, 11, 12, 13, 14, 16, 18, 20, 24, 32};
    embi_text *t = embi_text_create();
    EMB_REQUIRE(t != nullptr);
    for (uint32_t i = 0; i < 2; i++) {
        embi_face_desc d = {0};
        d.family = tx_s(fonts[i].family);
        EMB_REQUIRE(tx_add_file(t, fonts[i].file, &d) == 1);
    }
    for (uint32_t i = 0; i < 2; i++) {
        for (uint32_t k = 0; k < sizeof sizes / sizeof sizes[0]; k++) {
            static const char *const mode_name[3] = {"coverage", "coverage_text", "coverage-uncached-ss"};
            double text_mean = 0.0;
            for (int mode = 0; mode < 3; mode++) {
                stats st;
                const int rc = measure(t, fonts[i].family, sizes[k], mode, &st);
                if (rc == M_NO_GPU) {
                    embi_text_destroy(t);
                    EMB_SKIP("no GPU device");
                }
                EMB_CHECK(rc == M_OK);
                SDL_Log("%s %s %.0fpx mean=%.4f p99=%.4f max=%.4f holes=%u leaks=%u (glyph px %u)", mode_name[mode],
                        fonts[i].label, (double)sizes[k], st.mean, st.p99, st.max, st.holes, st.leaks, st.glyph_px);
                if (mode != 0) {
                    EMB_CHECK(st.holes + st.leaks <= st.glyph_px / 100u);
                    EMB_CHECK(st.mean <= 0.08);
                } else {
                    /* Text through embi_text_draw: its unfitted path grows small outlines by the stem darkening (a sixteenth
                     * of a px on each side at most), which the reference's bare outline does not have, so a few pixels at
                     * the edges have ink where the reference has none. Measured: at most 1.9% of the glyph pixels, and a
                     * mean of 0.040. */
                    EMB_CHECK(st.holes + st.leaks <= st.glyph_px * 3u / 100u);
                    EMB_CHECK(st.mean <= 0.06);
                }
                /* Small text the cache does not take is measured with two rays per axis: its error stays well under
                 * that of the same text with one (measured 27% to 35% of it). */
                if (mode == 1) {
                    text_mean = st.mean;
                } else if (mode == 2 && sizes[k] < 20.0f) {
                    EMB_CHECK(st.mean <= 0.6 * text_mean);
                }
            }
        }
    }
    embi_text_destroy(t);
}

/* ------------------------------------------------------------------ cached glyphs
 *
 * Gray text drawn fitted takes the glyph coverage cache (gpu/glyph.h), and the measurement above does not reach it (its
 * skew turns the fit off). This one draws each glyph as its own embi_frame_fill_text call, one key per glyph as real text
 * does, with no skew, the baseline on the whole device row CACHED_Y, and the pen x of the string moved by a fraction f
 * (CACHED_F). Before a frame is trusted, the cache statistics must show that every glyph of the frame was looked up in the
 * cache without a refusal. The printed coverage-cached lines are a tuning gate for later work on the glyph cache, as the
 * coverage lines are for the text pipeline: the assertions are the same loose bounds, and the numbers are pooled over the
 * five offsets. */

#define CACHED_Y 40.0f
#define CACHED_FRAMES 5
static const float cached_f[CACHED_FRAMES] = {0.0f, 0.2f, 0.4f, 0.6f, 0.8f};

typedef struct cached_glyph {
    uint64_t key;
    float x;      /* the glyph's origin on the device before the fraction f: the pen of the string */
    curve_buf cb; /* the glyph's outline, relative to its origin */
} cached_glyph;

typedef struct cached_scene {
    cached_glyph *gl;
    uint32_t n;
    float f;
} cached_scene;

static void draw_cached(embi_frame *f, void *user)
{
    const cached_scene *s = user;
    embi_frame_set_text_aa(f, EMBI_TEXT_AA_GRAY, false);
    for (uint32_t i = 0; i < s->n; i++) {
        const cached_glyph *g = &s->gl[i];
        const float to_local[6] = {1.0f, 0.0f, 0.0f, 1.0f, g->x + s->f, CACHED_Y};
        embi_frame_fill_text(f, g->key, (const embi_qcurve *)g->cb.q, g->cb.n, to_local, RGBA(255, 255, 255, 255),
                             false, 0.0f, 0, 0);
    }
}

/* Each glyph of the layout with outline curves, drawn alone: its outline relative to its origin, and that origin on the
 * device (before the fraction f). Spaces have no outline and are left out, as the text path draws nothing for them. */
static bool cached_glyphs(embi_text *t, const embi_text_layout *lay, const embi_text_vruns *vr, cached_glyph **out,
                          uint32_t *count)
{
    uint32_t total = 0;
    for (uint32_t i = 0; i < vr->items.len; i++) {
        total += vr->items.data[i].glyph_end - vr->items.data[i].glyph_begin;
    }
    cached_glyph *gl = SDL_calloc(total > 0 ? total : 1u, sizeof *gl);
    if (gl == nullptr) {
        return false;
    }
    uint32_t n = 0;
    for (uint32_t i = 0; i < vr->items.len; i++) {
        const embi_text_vrun *it = &vr->items.data[i];
        float pen = TEXT_X + it->x;
        for (uint32_t g = it->glyph_begin; g < it->glyph_end; g++) {
            const embi_text_glyph *eg = &lay->glyphs.data[g];
            /* The glyph alone: a one-glyph item at the origin 0 of its outline. */
            embi_text_vrun one_run = {.run = it->run, .glyph_begin = g, .glyph_end = g + 1, .x = 0.0f, .level = it->level};
            embi_text_vruns one;
            SDL_memset(&one, 0, sizeof one);
            one.items.data = &one_run;
            one.items.len = 1;
            one.items.cap = 1;
            curve_buf cb = {0};
            embi_text_outline(t, lay, &one, 0.0f, 0.0f, collect_plain, &cb);
            if (cb.n > 0) {
                gl[n].key = ((uint64_t)(it->run + 1u) << 32) | eg->gid;
                gl[n].x = pen;
                gl[n].cb = cb;
                n++;
            } else {
                SDL_free(cb.q);
            }
            pen += eg->advance;
        }
    }
    *out = gl;
    *count = n;
    return true;
}

static void cached_glyphs_free(cached_glyph *gl, uint32_t n)
{
    if (gl == nullptr) {
        return;
    }
    for (uint32_t i = 0; i < n; i++) {
        SDL_free(gl[i].cb.q);
    }
    SDL_free(gl);
}

/* Adds the pixels of one frame to the statistics, as measure does for a frame. */
static void compare_alpha(const uint8_t *px, const float *ref, stats *st, float *diff, uint32_t *nd, double *sum)
{
    for (uint32_t i = 0; i < (uint32_t)TW * TH; i++) {
        const float g = (float)px[i * 4 + 3] / 255.0f;
        const float r = ref[i];
        if (r > 0.002f) {
            st->glyph_px++;
        }
        if (r > 0.998f && g < 1.0f - 2.0f / 255.0f - 1e-4f) {
            st->holes++;
        }
        if (r < 0.002f && g > 2.0f / 255.0f + 1e-4f) {
            st->leaks++;
        }
        if (r > 0.002f || px[i * 4 + 3] != 0) {
            const float d = SDL_fabsf(g - r);
            diff[(*nd)++] = d;
            *sum += (double)d;
            st->max = (double)d > st->max ? (double)d : st->max;
        }
    }
}

static int measure_cached(embi_text *t, const char *family, float size, stats *st)
{
    SDL_memset(st, 0, sizeof *st);
    embi_str fam = tx_s(family);
    embi_text_style style;
    tx_style(&style, &fam, 1, size);
    embi_text_layout lay;
    if (!tx_shape(t, TEXT_STRING, &style, &lay)) {
        return M_FAIL;
    }
    embi_text_vruns vr;
    SDL_memset(&vr, 0, sizeof vr);
    cached_scene s;
    SDL_memset(&s, 0, sizeof s);
    if (!embi_text_line(&lay, 0, lay.text_len, &vr) || !cached_glyphs(t, &lay, &vr, &s.gl, &s.n)) {
        embi_text_vruns_free(&vr);
        embi_text_layout_free(&lay);
        return M_FAIL;
    }

    slug_rig rg;
    const bool open = slug_rig_open(&rg, TW, TH);
    int rc = M_FAIL;
    if (!open && rg.g == nullptr) {
        rc = M_NO_GPU;
    } else if (open && s.n > 0) {
        float *ref = SDL_calloc((size_t)TW * TH, sizeof(float));
        float *diff = SDL_calloc((size_t)CACHED_FRAMES * TW * TH, sizeof(float));
        embi_glyph_cache *gc = embi_renderer_glyphs(rg.r);
        bool ok = ref != nullptr && diff != nullptr && gc != nullptr;
        uint32_t nd = 0;
        double sum = 0.0;
        for (uint32_t k = 0; ok && k < CACHED_FRAMES; k++) {
            s.f = cached_f[k];
            /* The reference: the device outlines of the whole string at this offset, without the skew. */
            curve_buf rb = {0};
            embi_text_outline(t, &lay, &vr, TEXT_X + s.f, CACHED_Y, collect_plain, &rb);
            ok = rb.n > 0;
            if (ok) {
                covref_raster((const float (*)[6])rb.q, rb.n, TW, TH, ref);
                tone_ref(ref, (uint32_t)TW * TH);
            }
            SDL_free(rb.q);

            const embi_glyph_stats before = embi_glyph_get_stats(gc);
            (void)slug_rig_frame(&rg, 1.0f, draw_cached, &s, true, RGBA(0, 0, 0, 0));
            const embi_glyph_stats after = embi_glyph_get_stats(gc);
            uint8_t *px = ok ? slug_rig_read(&rg) : nullptr;
            ok = px != nullptr;
            if (ok) {
                const uint64_t looked_up = (after.hits + after.adds) - (before.hits + before.adds);
                if (looked_up != s.n || after.refused != before.refused) {
                    SDL_Log("coverage-cached: frame at f=%.1f took %llu glyphs from the cache, want %u (refused %llu)",
                            (double)s.f, (unsigned long long)looked_up, s.n,
                            (unsigned long long)(after.refused - before.refused));
                    ok = false;
                } else {
                    compare_alpha(px, ref, st, diff, &nd, &sum);
                }
            }
            SDL_free(px);
        }
        if (ok) {
            if (nd > 0) {
                SDL_qsort(diff, nd, sizeof(float), cmp_float);
                st->mean = sum / (double)nd;
                st->p99 = (double)diff[(size_t)((double)(nd - 1) * 0.99)];
            }
            ok = st->glyph_px > 0;
        }
        rc = ok ? M_OK : M_FAIL;
        SDL_free(ref);
        SDL_free(diff);
    }
    slug_rig_close(&rg);
    cached_glyphs_free(s.gl, s.n);
    embi_text_vruns_free(&vr);
    embi_text_layout_free(&lay);
    return rc;
}

EMB_TEST(coverage_cached_against_reference)
{
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        EMB_SKIP("no video subsystem");
    }
    static const struct {
        const char *file, *family, *label;
    } fonts[] = {
        {"tests/fonts/NotoSans-Regular.ttf", "Noto Test", "NotoSans"},
        {"tests/fonts/SourceSans3-Regular.otf", "Source Test", "SourceSans3"},
    };
    static const float sizes[] = {8, 9, 10, 11, 12, 13, 14, 16, 18, 20, 24, 32};
    embi_text *t = embi_text_create();
    EMB_REQUIRE(t != nullptr);
    for (uint32_t i = 0; i < 2; i++) {
        embi_face_desc d = {0};
        d.family = tx_s(fonts[i].family);
        EMB_REQUIRE(tx_add_file(t, fonts[i].file, &d) == 1);
    }
    for (uint32_t i = 0; i < 2; i++) {
        for (uint32_t k = 0; k < sizeof sizes / sizeof sizes[0]; k++) {
            stats st;
            const int rc = measure_cached(t, fonts[i].family, sizes[k], &st);
            if (rc == M_NO_GPU) {
                embi_text_destroy(t);
                EMB_SKIP("no GPU device");
            }
            EMB_CHECK(rc == M_OK);
            SDL_Log("coverage-cached %s %.0fpx mean=%.4f p99=%.4f max=%.4f holes=%u leaks=%u (glyph px %u)",
                    fonts[i].label, (double)sizes[k], st.mean, st.p99, st.max, st.holes, st.leaks, st.glyph_px);
            EMB_CHECK(st.holes + st.leaks <= st.glyph_px / 100u);
            /* A cell is made with four rays per axis: measured at most 0.0074 mean and 0.052 p99 (8 px). */
            EMB_CHECK(st.mean <= 0.012);
            /* The tone curve is steep near zero coverage and amplifies the error of the cell's coverage there: measured at
             * most 0.082 p99 (SourceSans3 8 px). */
            EMB_CHECK(st.p99 <= 0.09);
        }
    }
    embi_text_destroy(t);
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
