#include "layer_rig.h"

#include "base/base.h"
#include "gpu/atlas.h"
#include "gpu/gpu.h"

/* Multi-texture draws and staged atlas uploads. A draw samples up to EMBI_DRAW_TEXS = 12 textures: the prims
 * carry a texture id, and each batch's lookup table maps it to a bound slot in the vertex shader. Every expected pixel is
 * hand-computed: a pixel center is (x + 0.5, y + 0.5). Needs a GPU device; without one the tests are skipped. */

/* ------------------------------------------------------------------ the texture id encoding (no GPU) */

EMB_TEST(texid_index_packs_the_layer_low_and_the_id_above)
{
    EMB_CHECK_EQ_INT((int)embi_tex_index(0, 0), 0);
    EMB_CHECK_EQ_INT((int)embi_tex_index(63, 0), 63);
    EMB_CHECK_EQ_INT((int)embi_tex_index(0, 1), 256);
    EMB_CHECK_EQ_INT((int)embi_tex_index(5, 300), 5 + (300 << 8));
    for (uint32_t id = 0; id <= EMBI_TEX_ID_MAX; id += 251u) {
        for (uint32_t layer = 0; layer < EMBI_ATLAS_MAX_SHARED; layer += 9u) {
            const uint32_t idx = embi_tex_index(layer, id);
            EMB_CHECK(idx < (1u << 24)); /* the kind word keeps the index in its top 24 bits */
            EMB_CHECK_EQ_INT((int)embi_tex_layer(idx), (int)layer);
            EMB_CHECK_EQ_INT((int)embi_tex_id(idx), (int)id);
        }
    }
    EMB_CHECK_EQ_INT((int)embi_tex_id(embi_tex_index(7, EMBI_TEX_ID_MAX)), (int)EMBI_TEX_ID_MAX);
    EMB_CHECK_EQ_INT((int)embi_tex_layer(embi_tex_index(7, EMBI_TEX_ID_MAX)), 7);
}

/* ------------------------------------------------------------------ rig */

typedef struct trig {
    layer_rig k;
    embi_atlas *atlas;
    SDL_GPUTexture *tex;
    uint32_t w;
    uint32_t h;
} trig;

static bool trig_open(trig *t, uint32_t w, uint32_t h)
{
    *t = (trig){0};
    t->w = w;
    t->h = h;
    if (!layer_rig_open(&t->k)) {
        return false;
    }
    t->atlas = embi_atlas_create(t->k.dev);
    t->tex = layer_rig_target(&t->k, w, h);
    return t->atlas != nullptr && t->tex != nullptr;
}

static void trig_close(trig *t)
{
    if (t->k.dev != nullptr) {
        SDL_WaitForGPUIdle(t->k.dev);
        if (t->tex != nullptr) {
            SDL_ReleaseGPUTexture(t->k.dev, t->tex);
        }
        embi_atlas_destroy(t->atlas);
        layer_rig_close(&t->k);
    }
    *t = (trig){0};
}

/* The color of item (texture) j: distinct per item, opaque. */
static uint32_t item_color(uint32_t j)
{
    return RGBA(20u + (j * 17u) % 200u, 230u - (j * 13u) % 190u, 40u + (j * 29u) % 180u, 255u);
}

static void fill_solid(uint8_t *px, uint32_t w, uint32_t h, uint32_t rgba)
{
    for (uint32_t i = 0; i < w * h; i++) {
        SDL_memcpy(px + (size_t)i * 4u, &rgba, 4);
    }
}

#define SOLO_W 1100u /* a side above the solo limit: a texture of its own */

/* A solo image of one color (SOLO_W x 1). */
static bool make_solo(trig *t, SDL_GPUCommandBuffer *cmd, uint32_t rgba, embi_atlas_region *reg)
{
    if (!embi_atlas_alloc(t->atlas, SOLO_W, 1, reg) || reg->atlas != nullptr) {
        return false;
    }
    uint8_t *px = SDL_malloc((size_t)SOLO_W * 4u);
    if (px == nullptr) {
        return false;
    }
    fill_solid(px, SOLO_W, 1, rgba);
    const bool ok = embi_atlas_upload(t->atlas, reg, px, SOLO_W * 4u, cmd);
    SDL_free(px);
    return ok;
}

/* A pooled layer of one color, rendered in its own frame into cmd. */
static bool make_layer(trig *t, SDL_GPUCommandBuffer *cmd, uint32_t rgba, embi_layer *L)
{
    if (!embi_layer_acquire(t->k.pool, 8, 8, L)) {
        return false;
    }
    embi_frame *lf = embi_frame_begin(t->k.r, L->tex_w, L->tex_h, 1.0f);
    if (lf == nullptr) {
        return false;
    }
    const float all[4] = {0, 0, (float)L->tex_w, (float)L->tex_h};
    const float z[4] = {0, 0, 0, 0};
    embi_frame_fill(lf, all, z, rgba, 0, 0);
    embi_frame_end(lf, cmd, L->tex, true, 0);
    return true;
}

/* The items of a scene: two regions of the shared atlas on layers 0 and 1 (one texture), nsolo solo images, nlayer layers. */
#define MAX_SOLO 16u
#define MAX_LAYER 8u
#define MAX_ITEMS (2u + MAX_SOLO + MAX_LAYER)

typedef struct tset {
    embi_atlas_region atl[2];
    embi_atlas_region solo[MAX_SOLO];
    embi_layer lay[MAX_LAYER];
    uint32_t nsolo;
    uint32_t nlayer;
    uint32_t n;       /* items: 2 + nsolo + nlayer */
    uint32_t color[MAX_ITEMS];
    embi_atlas_region fillers[4];
} tset;

/* Allocates and uploads the textures. Items 0 and 1 are the atlas regions of layers 0 and 1, then the solo images, then
 * the layers. Returns false on a failure. */
static bool tset_make(trig *t, SDL_GPUCommandBuffer *cmd, tset *s, uint32_t nsolo, uint32_t nlayer)
{
    *s = (tset){0};
    s->nsolo = nsolo;
    s->nlayer = nlayer;
    s->n = 2u + nsolo + nlayer;
    for (uint32_t j = 0; j < s->n; j++) {
        s->color[j] = item_color(j);
    }
    /* Four 1000 x 1000 fillers take page 0 (layer 0); a fifth image goes to page 1 (layer 1). */
    for (uint32_t i = 0; i < 4; i++) {
        if (!embi_atlas_alloc(t->atlas, 1000, 1000, &s->fillers[i])) {
            return false;
        }
    }
    uint8_t *px = SDL_malloc((size_t)1000 * 1000 * 4u);
    if (px == nullptr) {
        return false;
    }
    bool ok = true;
    /* atlas item 0 is the first filler region (layer 0), item 1 a new region on layer 1. */
    s->atl[0] = s->fillers[0];
    ok = ok && embi_atlas_alloc(t->atlas, 1000, 1000, &s->atl[1]);
    ok = ok && s->atl[0].layer == 0 && s->atl[1].layer == 1;
    if (ok) {
        fill_solid(px, 1000, 1000, s->color[0]);
        ok = embi_atlas_upload(t->atlas, &s->atl[0], px, 1000u * 4u, cmd);
        fill_solid(px, 1000, 1000, s->color[1]);
        ok = ok && embi_atlas_upload(t->atlas, &s->atl[1], px, 1000u * 4u, cmd);
    }
    SDL_free(px);
    for (uint32_t i = 0; ok && i < nsolo; i++) {
        ok = make_solo(t, cmd, s->color[2u + i], &s->solo[i]);
    }
    for (uint32_t i = 0; ok && i < nlayer; i++) {
        ok = make_layer(t, cmd, s->color[2u + nsolo + i], &s->lay[i]);
    }
    return ok;
}

static void tset_free(trig *t, tset *s)
{
    SDL_WaitForGPUIdle(t->k.dev);
    for (uint32_t i = 0; i < s->nlayer; i++) {
        embi_layer_release(t->k.pool, &s->lay[i]);
    }
    for (uint32_t i = 0; i < s->nsolo; i++) {
        embi_atlas_free(t->atlas, &s->solo[i]);
    }
    embi_atlas_free(t->atlas, &s->atl[1]);
    for (uint32_t i = 0; i < 4; i++) {
        embi_atlas_free(t->atlas, &s->fillers[i]);
    }
}

/* Draws item j into rect (x, y, w, h). */
static void draw_item(embi_frame *f, const tset *s, uint32_t j, float x, float y, float w, float h)
{
    const float rect[4] = {x, y, w, h};
    const float z[4] = {0, 0, 0, 0};
    const float uv[4] = {0.25f, 0.25f, 0.75f, 0.75f}; /* inside the solid image */
    const uint32_t white = RGBA(255, 255, 255, 255);
    if (j < 2u) {
        embi_frame_image(f, rect, z, s->atl[j], uv, white, 0, 0);
    } else if (j < 2u + s->nsolo) {
        embi_frame_image(f, rect, z, s->solo[j - 2u], uv, white, 0, 0);
    } else {
        const embi_layer *L = &s->lay[j - 2u - s->nsolo];
        const float src[4] = {1, 1, 6, 6};
        embi_frame_layer(f, L, src, rect, z, 1.0f, 0, 0);
    }
}

static void square_curves(embi_qcurve c[4], float x0, float y0, float x1, float y1)
{
    const float xs[5] = {x0, x1, x1, x0, x0};
    const float ys[5] = {y0, y0, y1, y1, y0};
    for (int i = 0; i < 4; i++) {
        c[i].x0 = xs[i];
        c[i].y0 = ys[i];
        c[i].cx = 0.5f * (xs[i] + xs[i + 1]);
        c[i].cy = 0.5f * (ys[i] + ys[i + 1]);
        c[i].x1 = xs[i + 1];
        c[i].y1 = ys[i + 1];
    }
}

/* Reads the rig target after the frame: submits cmd and returns the pixels (SDL_free). */
static uint8_t *trig_finish(trig *t, SDL_GPUCommandBuffer *cmd)
{
    layer_dl d = layer_rig_download(&t->k, cmd, t->tex, t->w, t->h);
    if (!layer_rig_submit(&t->k, cmd)) {
        return nullptr;
    }
    return layer_rig_map(&t->k, d);
}

/* ------------------------------------------------------------------ twelve textures, one draw */

#define CELL 10u

/* Per item: its image, a fill beside it, a glyph (outline prim) under it, a gradient under that. */
static void scene_interleaved(embi_frame *f, const tset *s)
{
    const float z[4] = {0, 0, 0, 0};
    const float ident[6] = {1, 0, 0, 1, 0, 0};
    for (uint32_t j = 0; j < s->n; j++) {
        const float x = (float)(j * CELL);
        draw_item(f, s, j, x, 0, 6, 6);
        const float fr[4] = {x + 6, 0, 2, 6};
        embi_frame_fill(f, fr, z, RGBA(10u + j, 20, 30, 255), 0, 0);
        embi_qcurve sq[4];
        square_curves(sq, x, 8, x + 6, 14);
        const embi_paint p = embi_paint_solid(RGBA(200, 100u + j, 0, 255));
        embi_frame_fill_quads(f, 0x7000u + j, sq, 4, ident, &p, EMBI_FILL_NONZERO, 0, 0);
        const embi_stop stops[2] = {{0.0f, RGBA(255, 255, 255, 255)}, {1.0f, RGBA(0, 0, 0, 255)}};
        const float gr[4] = {x, 16, 6, 6};
        embi_frame_linear(f, gr, z, x, 16, x + 6, 16, stops, 2, false, 0, 0);
    }
}

static void check_interleaved(const uint8_t *out, uint32_t w, const tset *s)
{
    for (uint32_t j = 0; j < s->n; j++) {
        const uint32_t c = s->color[j];
        const uint32_t x = j * CELL;
        EMB_CHECK_PIXEL(out, w, x + 3, 3, c & 255u, (c >> 8) & 255u, (c >> 16) & 255u, 255);
        EMB_CHECK_PIXEL(out, w, x + 7, 3, 10u + j, 20, 30, 255);
        EMB_CHECK_PIXEL(out, w, x + 3, 11, 200, 100u + j, 0, 255);
        CHECK_PX_NEAR(out, w, x + 3, 19, 106, 106, 106, 255, 3); /* 1 - 3.5 / 6 */
    }
}

EMB_TEST(texwindow_twelve_textures_are_one_draw)
{
    trig t;
    if (!trig_open(&t, 160, 24)) {
        trig_close(&t);
        EMB_SKIP("no GPU device");
    }
    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(t.k.dev);
    tset s;
    /* The atlas array (layers 0 and 1), 6 solo images and 5 layers: 12 textures, 13 images. */
    EMB_REQUIRE(tset_make(&t, cmd, &s, 6, 5));
    embi_frame *f = embi_frame_begin(t.k.r, t.w, t.h, 1.0f);
    EMB_REQUIRE(f != nullptr);
    scene_interleaved(f, &s);
    embi_frame_end(f, cmd, t.tex, true, 0);
    EMB_CHECK_EQ_INT((int)embi_renderer_last_draw_calls(t.k.r), 1);
    EMB_CHECK_EQ_INT((int)embi_renderer_last_batches(t.k.r), 1);
    uint8_t *out = trig_finish(&t, cmd);
    EMB_REQUIRE(out != nullptr);
    check_interleaved(out, t.w, &s);
    SDL_free(out);
    tset_free(&t, &s);
    trig_close(&t);
}

/* The same scene drawn the old way: one frame per texture (each frame draws only that texture's prims, in the order of
 * the scene), over the same target. The pixels must equal the one-draw frame. */
EMB_TEST(texwindow_twelve_textures_equal_one_frame_per_texture)
{
    trig t;
    if (!trig_open(&t, 160, 24)) {
        trig_close(&t);
        EMB_SKIP("no GPU device");
    }
    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(t.k.dev);
    tset s;
    EMB_REQUIRE(tset_make(&t, cmd, &s, 6, 5));
    embi_frame *f = embi_frame_begin(t.k.r, t.w, t.h, 1.0f);
    EMB_REQUIRE(f != nullptr);
    scene_interleaved(f, &s);
    embi_frame_end(f, cmd, t.tex, true, 0);
    uint8_t *one = trig_finish(&t, cmd);
    EMB_REQUIRE(one != nullptr);

    /* One frame per item: the cells do not overlap, so the order of the frames does not matter. */
    cmd = SDL_AcquireGPUCommandBuffer(t.k.dev);
    for (uint32_t j = 0; j < s.n; j++) {
        embi_frame *g = embi_frame_begin(t.k.r, t.w, t.h, 1.0f);
        EMB_REQUIRE(g != nullptr);
        const float z[4] = {0, 0, 0, 0};
        const float ident[6] = {1, 0, 0, 1, 0, 0};
        const float x = (float)(j * CELL);
        draw_item(g, &s, j, x, 0, 6, 6);
        const float fr[4] = {x + 6, 0, 2, 6};
        embi_frame_fill(g, fr, z, RGBA(10u + j, 20, 30, 255), 0, 0);
        embi_qcurve sq[4];
        square_curves(sq, x, 8, x + 6, 14);
        const embi_paint p = embi_paint_solid(RGBA(200, 100u + j, 0, 255));
        embi_frame_fill_quads(g, 0x7000u + j, sq, 4, ident, &p, EMBI_FILL_NONZERO, 0, 0);
        const embi_stop stops[2] = {{0.0f, RGBA(255, 255, 255, 255)}, {1.0f, RGBA(0, 0, 0, 255)}};
        const float gr[4] = {x, 16, 6, 6};
        embi_frame_linear(g, gr, z, x, 16, x + 6, 16, stops, 2, false, 0, 0);
        embi_frame_end(g, cmd, t.tex, j == 0, 0);
    }
    uint8_t *many = trig_finish(&t, cmd);
    EMB_REQUIRE(many != nullptr);
    EMB_CHECK(SDL_memcmp(one, many, (size_t)t.w * t.h * 4u) == 0);
    SDL_free(one);
    SDL_free(many);
    tset_free(&t, &s);
    trig_close(&t);
}

/* ------------------------------------------------------------------ thirteen textures, two draws */

/* Item j covers x in [4j, 4j + 8): neighbors overlap by 4 px, and the later item is on top. */
static void scene_overlap(embi_frame *f, const tset *s)
{
    for (uint32_t j = 0; j < s->n; j++) {
        draw_item(f, s, j, (float)(j * 4u), 0, 8, 4);
    }
}

EMB_TEST(texwindow_thirteen_textures_are_two_draws_in_paint_order)
{
    trig t;
    if (!trig_open(&t, 80, 4)) {
        trig_close(&t);
        EMB_SKIP("no GPU device");
    }
    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(t.k.dev);
    tset s;
    /* The atlas array, 7 solo images and 5 layers: 13 textures. */
    EMB_REQUIRE(tset_make(&t, cmd, &s, 7, 5));
    embi_frame *f = embi_frame_begin(t.k.r, t.w, t.h, 1.0f);
    EMB_REQUIRE(f != nullptr);
    scene_overlap(f, &s);
    embi_frame_end(f, cmd, t.tex, true, 0);
    EMB_CHECK_EQ_INT((int)embi_renderer_last_draw_calls(t.k.r), 2);
    uint8_t *out = trig_finish(&t, cmd);
    EMB_REQUIRE(out != nullptr);
    for (uint32_t j = 0; j < s.n; j++) {
        /* x = 4j + 6 lies in the overlap of items j and j + 1 (the last item has none): the later item wins. */
        const uint32_t top = (j + 1u < s.n) ? j + 1u : j;
        const uint32_t c = s.color[top];
        EMB_CHECK_PIXEL(out, t.w, j * 4u + 6u, 2, c & 255u, (c >> 8) & 255u, (c >> 16) & 255u, 255);
    }
    SDL_free(out);
    tset_free(&t, &s);
    trig_close(&t);
}

/* A 14th prim of a texture already in the window does not break the batch: 12 textures, then the first again. */
EMB_TEST(texwindow_a_texture_in_the_window_does_not_break_the_batch)
{
    trig t;
    if (!trig_open(&t, 160, 24)) {
        trig_close(&t);
        EMB_SKIP("no GPU device");
    }
    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(t.k.dev);
    tset s;
    EMB_REQUIRE(tset_make(&t, cmd, &s, 6, 5));
    embi_frame *f = embi_frame_begin(t.k.r, t.w, t.h, 1.0f);
    EMB_REQUIRE(f != nullptr);
    for (uint32_t j = 0; j < s.n; j++) {
        draw_item(f, &s, j, (float)(j * CELL), 0, 6, 6);
    }
    for (uint32_t j = 0; j < s.n; j++) { /* the same textures again, below */
        draw_item(f, &s, s.n - 1u - j, (float)(j * CELL), 8, 6, 6);
    }
    embi_frame_end(f, cmd, t.tex, true, 0);
    EMB_CHECK_EQ_INT((int)embi_renderer_last_draw_calls(t.k.r), 1);
    uint8_t *out = trig_finish(&t, cmd);
    EMB_REQUIRE(out != nullptr);
    for (uint32_t j = 0; j < s.n; j++) {
        const uint32_t c = s.color[j];
        const uint32_t c2 = s.color[s.n - 1u - j];
        EMB_CHECK_PIXEL(out, t.w, j * CELL + 3, 3, c & 255u, (c >> 8) & 255u, (c >> 16) & 255u, 255);
        EMB_CHECK_PIXEL(out, t.w, j * CELL + 3, 11, c2 & 255u, (c2 >> 8) & 255u, (c2 >> 16) & 255u, 255);
    }
    SDL_free(out);
    tset_free(&t, &s);
    trig_close(&t);
}

/* ------------------------------------------------------------------ texture ids above 255 */

#define MANY 300u

EMB_TEST(texwindow_ids_above_255_resolve)
{
    trig t;
    if (!trig_open(&t, 50u * 8u, 6u * 8u)) {
        trig_close(&t);
        EMB_SKIP("no GPU device");
    }
    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(t.k.dev);
    embi_atlas_region *reg = SDL_calloc(MANY, sizeof *reg);
    EMB_REQUIRE(reg != nullptr);
    for (uint32_t i = 0; i < MANY; i++) {
        EMB_REQUIRE(make_solo(&t, cmd, item_color(i), &reg[i]));
    }
    embi_frame *f = embi_frame_begin(t.k.r, t.w, t.h, 1.0f);
    EMB_REQUIRE(f != nullptr);
    const float z[4] = {0, 0, 0, 0};
    const float uv[4] = {0, 0, 1, 1};
    for (uint32_t i = 0; i < MANY; i++) {
        const float r[4] = {(float)((i % 50u) * 8u), (float)((i / 50u) * 8u), 6, 6};
        embi_frame_image(f, r, z, reg[i], uv, RGBA(255, 255, 255, 255), 0, 0);
    }
    embi_frame_end(f, cmd, t.tex, true, 0);
    /* 300 textures, 12 to a draw. */
    EMB_CHECK_EQ_INT((int)embi_renderer_last_draw_calls(t.k.r), (int)((MANY + EMBI_DRAW_TEXS - 1u) / EMBI_DRAW_TEXS));
    uint8_t *out = trig_finish(&t, cmd);
    EMB_REQUIRE(out != nullptr);
    for (uint32_t i = 0; i < MANY; i++) {
        const uint32_t c = item_color(i);
        EMB_CHECK_PIXEL(out, t.w, (i % 50u) * 8u + 3u, (i / 50u) * 8u + 3u, c & 255u, (c >> 8) & 255u, (c >> 16) & 255u, 255);
    }
    SDL_free(out);
    SDL_WaitForGPUIdle(t.k.dev);
    for (uint32_t i = 0; i < MANY; i++) {
        embi_atlas_free(t.atlas, &reg[i]);
    }
    SDL_free(reg);
    trig_close(&t);
}

/* ------------------------------------------------------------------ image records on a non-zero slot */

/* An 8 x 1 band: texels 0..3 red, 4..7 blue. */
static void fill_band(uint8_t *px, uint32_t w, uint32_t h)
{
    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++) {
            const uint32_t c = x < w / 2u ? RGBA(255, 0, 0, 255) : RGBA(0, 0, 255, 255);
            SDL_memcpy(px + ((size_t)y * w + x) * 4u, &c, 4);
        }
    }
}

EMB_TEST(texwindow_image_records_sample_the_right_texture_and_layer)
{
    trig t;
    if (!trig_open(&t, 64, 24)) {
        trig_close(&t);
        EMB_SKIP("no GPU device");
    }
    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(t.k.dev);
    tset s;
    EMB_REQUIRE(tset_make(&t, cmd, &s, 2, 1));
    /* A band on a shared page (a record of the atlas array) and a
     * wide band as a solo image. */
    embi_atlas_region band_atlas;
    embi_atlas_region band_solo;
    EMB_REQUIRE(embi_atlas_alloc(t.atlas, 16, 2, &band_atlas));
    EMB_REQUIRE(embi_atlas_alloc(t.atlas, SOLO_W, 2, &band_solo));
    EMB_CHECK(band_atlas.atlas == t.atlas && band_solo.atlas == nullptr);
    uint8_t *px = SDL_malloc((size_t)SOLO_W * 2u * 4u);
    EMB_REQUIRE(px != nullptr);
    fill_band(px, 16, 2);
    EMB_REQUIRE(embi_atlas_upload(t.atlas, &band_atlas, px, 16 * 4u, cmd));
    fill_band(px, SOLO_W, 2);
    EMB_REQUIRE(embi_atlas_upload(t.atlas, &band_solo, px, SOLO_W * 4u, cmd));
    SDL_free(px);

    embi_frame *f = embi_frame_begin(t.k.r, t.w, t.h, 1.0f);
    EMB_REQUIRE(f != nullptr);
    const float z[4] = {0, 0, 0, 0};
    const uint32_t white = RGBA(255, 255, 255, 255);
    /* Images of other textures first, so the records below do not sit on slot 0. */
    draw_item(f, &s, 4, 0, 0, 4, 4);                      /* the layer */
    draw_item(f, &s, 2, 8, 0, 4, 4);                      /* a solo image */
    const float left[4] = {0, 0, 0.5f, 1};
    const float right[4] = {0.5f, 0, 1, 1};
    const float r1[4] = {16, 0, 8, 4};
    const float r2[4] = {24, 0, 8, 4};
    const float r3[4] = {32, 0, 8, 4};
    const float r4[4] = {40, 0, 8, 4};
    embi_frame_image_ex(f, r1, z, band_atlas, left, white, 0, 0, true);   /* the atlas band, left half, nearest: red */
    embi_frame_image_ex(f, r2, z, band_atlas, right, white, 0, 0, true);  /* right half: blue */
    embi_frame_image_ex(f, r3, z, band_solo, left, white, 0, 0, true);    /* the solo band: red */
    embi_frame_image_ex(f, r4, z, band_solo, right, white, 0, 0, true);   /* blue */
    embi_frame_end(f, cmd, t.tex, true, 0);
    EMB_CHECK_EQ_INT((int)embi_renderer_last_draw_calls(t.k.r), 1);
    uint8_t *out = trig_finish(&t, cmd);
    EMB_REQUIRE(out != nullptr);
    const uint32_t lc = s.color[2u + s.nsolo];
    const uint32_t sc = s.color[2];
    EMB_CHECK_PIXEL(out, t.w, 2, 2, lc & 255u, (lc >> 8) & 255u, (lc >> 16) & 255u, 255);
    EMB_CHECK_PIXEL(out, t.w, 10, 2, sc & 255u, (sc >> 8) & 255u, (sc >> 16) & 255u, 255);
    EMB_CHECK_PIXEL(out, t.w, 19, 2, 255, 0, 0, 255);
    EMB_CHECK_PIXEL(out, t.w, 28, 2, 0, 0, 255, 255);
    EMB_CHECK_PIXEL(out, t.w, 35, 2, 255, 0, 0, 255);
    EMB_CHECK_PIXEL(out, t.w, 44, 2, 0, 0, 255, 255);
    SDL_free(out);
    SDL_WaitForGPUIdle(t.k.dev);
    embi_atlas_free(t.atlas, &band_atlas);
    embi_atlas_free(t.atlas, &band_solo);
    tset_free(&t, &s);
    trig_close(&t);
}

/* ------------------------------------------------------------------ region clear */

static uint32_t region_frame(trig *t, SDL_GPUCommandBuffer *cmd, uint32_t clear_rgba)
{
    const float z[4] = {0, 0, 0, 0};
    /* A full frame of red first, so the region frame has something outside its damage to keep. */
    embi_frame *f0 = embi_frame_begin(t->k.r, t->w, t->h, 1.0f);
    const float all[4] = {0, 0, (float)t->w, (float)t->h};
    embi_frame_fill(f0, all, z, RGBA(255, 0, 0, 255), 0, 0);
    embi_frame_end(f0, cmd, t->tex, true, 0);
    const embi_dev_rect dmg = {0, 0, 32, 16};
    embi_frame *f = embi_frame_begin_region(t->k.r, t->w, t->h, 1.0f, dmg);
    const float g[4] = {4, 4, 8, 8};
    embi_frame_fill(f, g, z, RGBA(0, 255, 0, 255), 0, 0);
    embi_frame_end(f, cmd, t->tex, true, clear_rgba);
    return embi_renderer_last_draw_calls(t->k.r);
}

EMB_TEST(texwindow_opaque_region_clear_is_one_draw)
{
    trig t;
    if (!trig_open(&t, 64, 16)) {
        trig_close(&t);
        EMB_SKIP("no GPU device");
    }
    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(t.k.dev);
    const uint32_t draws = region_frame(&t, cmd, RGBA(0, 0, 255, 255));
    EMB_CHECK_EQ_INT((int)draws, 1);
    uint8_t *out = trig_finish(&t, cmd);
    EMB_REQUIRE(out != nullptr);
    EMB_CHECK_PIXEL(out, t.w, 6, 6, 0, 255, 0, 255);    /* the fill */
    EMB_CHECK_PIXEL(out, t.w, 20, 4, 0, 0, 255, 255);   /* cleared to blue */
    EMB_CHECK_PIXEL(out, t.w, 0, 0, 0, 0, 255, 255);    /* the damage's corner is cleared too */
    EMB_CHECK_PIXEL(out, t.w, 31, 15, 0, 0, 255, 255);
    EMB_CHECK_PIXEL(out, t.w, 32, 4, 255, 0, 0, 255);   /* outside the damage: kept */
    EMB_CHECK_PIXEL(out, t.w, 50, 4, 255, 0, 0, 255);
    SDL_free(out);
    trig_close(&t);
}

EMB_TEST(texwindow_transparent_region_clear_is_two_draws)
{
    trig t;
    if (!trig_open(&t, 64, 16)) {
        trig_close(&t);
        EMB_SKIP("no GPU device");
    }
    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(t.k.dev);
    const uint32_t draws = region_frame(&t, cmd, 0);
    EMB_CHECK_EQ_INT((int)draws, 2);
    uint8_t *out = trig_finish(&t, cmd);
    EMB_REQUIRE(out != nullptr);
    EMB_CHECK_PIXEL(out, t.w, 6, 6, 0, 255, 0, 255);
    EMB_CHECK_PIXEL(out, t.w, 20, 4, 0, 0, 0, 0);       /* cleared to transparent */
    EMB_CHECK_PIXEL(out, t.w, 0, 0, 0, 0, 0, 0);
    EMB_CHECK_PIXEL(out, t.w, 31, 15, 0, 0, 0, 0);
    EMB_CHECK_PIXEL(out, t.w, 32, 4, 255, 0, 0, 255);
    EMB_CHECK_PIXEL(out, t.w, 50, 4, 255, 0, 0, 255);
    SDL_free(out);
    trig_close(&t);
}

/* A region clear that is opaque but half transparent in alpha (a translucent clear) still replaces, through the clear pipeline. */
EMB_TEST(texwindow_translucent_region_clear_replaces)
{
    trig t;
    if (!trig_open(&t, 64, 16)) {
        trig_close(&t);
        EMB_SKIP("no GPU device");
    }
    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(t.k.dev);
    const uint32_t draws = region_frame(&t, cmd, RGBA(0, 0, 255, 128));
    EMB_CHECK_EQ_INT((int)draws, 2);
    uint8_t *out = trig_finish(&t, cmd);
    EMB_REQUIRE(out != nullptr);
    /* The red under it is replaced, not blended over. */
    CHECK_PX_NEAR(out, t.w, 20, 4, 0, 0, 128, 128, 1);
    SDL_free(out);
    trig_close(&t);
}

/* ------------------------------------------------------------------ staged uploads */

#define IMGS 50u

EMB_TEST(upload_fifty_images_record_at_most_two_copy_passes)
{
    trig t;
    if (!trig_open(&t, 50u * 4u, 4)) {
        trig_close(&t);
        EMB_SKIP("no GPU device");
    }
    embi_atlas_region reg[IMGS];
    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(t.k.dev);
    embi_gpu_counters_reset();
    uint8_t *px = SDL_malloc(32u * 32u * 4u);
    EMB_REQUIRE(px != nullptr);
    for (uint32_t i = 0; i < IMGS; i++) {
        EMB_REQUIRE(embi_atlas_alloc(t.atlas, 32, 32, &reg[i]));
        fill_solid(px, 32, 32, item_color(i));
        EMB_REQUIRE(embi_atlas_upload(t.atlas, &reg[i], px, 32u * 4u, cmd));
    }
    SDL_free(px);
    embi_gpu_counters c;
    embi_gpu_counters_get(&c);
    EMB_CHECK_EQ_INT((int)c.copy_passes, 0); /* the uploads only staged their pixels */

    embi_frame *f = embi_frame_begin(t.k.r, t.w, t.h, 1.0f);
    EMB_REQUIRE(f != nullptr);
    const float z[4] = {0, 0, 0, 0};
    const float uv[4] = {0, 0, 1, 1};
    for (uint32_t i = 0; i < IMGS; i++) {
        const float r[4] = {(float)(i * 4u), 0, 4, 4};
        embi_frame_image(f, r, z, reg[i], uv, RGBA(255, 255, 255, 255), 0, 0);
    }
    embi_frame_end(f, cmd, t.tex, true, 0);
    embi_gpu_counters_get(&c);
    EMB_CHECK(c.copy_passes <= 2u); /* the frame's own buffers, and all 50 uploads in one more */
    EMB_CHECK_EQ_INT((int)embi_renderer_last_draw_calls(t.k.r), 1);
    uint8_t *out = trig_finish(&t, cmd);
    EMB_REQUIRE(out != nullptr);
    for (uint32_t i = 0; i < IMGS; i++) {
        const uint32_t col = item_color(i);
        EMB_CHECK_PIXEL(out, t.w, i * 4u + 2u, 2, col & 255u, (col >> 8) & 255u, (col >> 16) & 255u, 255);
    }
    SDL_free(out);
    SDL_WaitForGPUIdle(t.k.dev);
    for (uint32_t i = 0; i < IMGS; i++) {
        embi_atlas_free(t.atlas, &reg[i]);
    }
    trig_close(&t);
}

/* More than the ring holds (4 MiB): 24 images of 512 x 512 (1 MiB each) wrap it several times, and every image still lands. */
#define BIGIMGS 24u

EMB_TEST(upload_ring_wraps_without_losing_images)
{
    trig t;
    if (!trig_open(&t, BIGIMGS * 4u, 4)) {
        trig_close(&t);
        EMB_SKIP("no GPU device");
    }
    embi_atlas_region reg[BIGIMGS];
    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(t.k.dev);
    uint8_t *px = SDL_malloc(512u * 512u * 4u);
    EMB_REQUIRE(px != nullptr);
    for (uint32_t i = 0; i < BIGIMGS; i++) {
        EMB_REQUIRE(embi_atlas_alloc(t.atlas, 512, 512, &reg[i]));
        fill_solid(px, 512, 512, item_color(i));
        EMB_REQUIRE(embi_atlas_upload(t.atlas, &reg[i], px, 512u * 4u, cmd));
    }
    SDL_free(px);
    embi_frame *f = embi_frame_begin(t.k.r, t.w, t.h, 1.0f);
    EMB_REQUIRE(f != nullptr);
    const float z[4] = {0, 0, 0, 0};
    const float uv[4] = {0, 0, 1, 1};
    for (uint32_t i = 0; i < BIGIMGS; i++) {
        const float r[4] = {(float)(i * 4u), 0, 4, 4};
        embi_frame_image(f, r, z, reg[i], uv, RGBA(255, 255, 255, 255), 0, 0);
    }
    embi_frame_end(f, cmd, t.tex, true, 0);
    uint8_t *out = trig_finish(&t, cmd);
    EMB_REQUIRE(out != nullptr);
    for (uint32_t i = 0; i < BIGIMGS; i++) {
        const uint32_t col = item_color(i);
        EMB_CHECK_PIXEL(out, t.w, i * 4u + 2u, 2, col & 255u, (col >> 8) & 255u, (col >> 16) & 255u, 255);
    }
    SDL_free(out);
    SDL_WaitForGPUIdle(t.k.dev);
    for (uint32_t i = 0; i < BIGIMGS; i++) {
        embi_atlas_free(t.atlas, &reg[i]);
    }
    trig_close(&t);
}

/* A solo image freed before its upload is recorded: the page is gone, and a new image that takes its slot is not
 * overwritten by the stale upload. */
EMB_TEST(upload_freed_solo_image_drops_its_staged_upload)
{
    trig t;
    if (!trig_open(&t, 16, 4)) {
        trig_close(&t);
        EMB_SKIP("no GPU device");
    }
    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(t.k.dev);
    embi_atlas_region a;
    embi_atlas_region b;
    EMB_REQUIRE(make_solo(&t, cmd, RGBA(255, 0, 0, 255), &a));
    embi_atlas_free(t.atlas, &a);
    EMB_REQUIRE(make_solo(&t, cmd, RGBA(0, 255, 0, 255), &b));
    embi_frame *f = embi_frame_begin(t.k.r, t.w, t.h, 1.0f);
    EMB_REQUIRE(f != nullptr);
    const float z[4] = {0, 0, 0, 0};
    const float uv[4] = {0, 0, 1, 1};
    const float r[4] = {0, 0, 8, 4};
    embi_frame_image(f, r, z, b, uv, RGBA(255, 255, 255, 255), 0, 0);
    embi_frame_end(f, cmd, t.tex, true, 0);
    uint8_t *out = trig_finish(&t, cmd);
    EMB_REQUIRE(out != nullptr);
    EMB_CHECK_PIXEL(out, t.w, 4, 2, 0, 255, 0, 255);
    SDL_free(out);
    SDL_WaitForGPUIdle(t.k.dev);
    embi_atlas_free(t.atlas, &b);
    trig_close(&t);
}

EMB_RENDER_TEST_MAIN()
