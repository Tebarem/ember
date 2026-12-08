#include "layer_rig.h"

#include "base/base.h"
#include "ember_shaders/fx.h"
#include "gpu/fx.h"
#include "gpu/rec.h"
#include "gpu/scene.h"

/* The recording (gpu/rec.h): what its ledger counts for a known sequence of binds and draws, and that work recorded through
 * an owned recording on a device with a budget per command buffer (the real one on Direct3D 12, a test one anywhere) goes
 * on in new command buffers, stays within the budget in each, and gives the picture of the same work recorded in command
 * buffers of the caller. */

/* The warning that a command buffer of the caller is past the budget is logged once per process: count it. */
static int g_past_budget_warnings;
static SDL_LogOutputFunction g_prev_log;
static void *g_prev_log_user;

static void SDLCALL count_warnings(void *user, int category, SDL_LogPriority priority, const char *message)
{
    if (SDL_strstr(message, "past the descriptor budget") != nullptr) {
        g_past_budget_warnings++;
    }
    g_prev_log(user, category, priority, message);
}

static void warnings_hook(void)
{
    if (g_prev_log == nullptr) {
        SDL_GetLogOutputFunction(&g_prev_log, &g_prev_log_user);
        SDL_SetLogOutputFunction(count_warnings, g_prev_log_user);
    }
}

#define ZERO_RADII ((float[4]){0.0f, 0.0f, 0.0f, 0.0f})

/* A device with a renderer, a layer pool, a color target and its readback. */
typedef struct rig {
    layer_rig k;
    SDL_GPUTexture *tex;
    uint32_t w, h;
} rig;

static bool rig_open(rig *r, uint32_t w, uint32_t h)
{
    *r = (rig){0};
    warnings_hook();
    if (!layer_rig_open(&r->k)) {
        return false;
    }
    r->w = w;
    r->h = h;
    r->tex = layer_rig_target(&r->k, w, h);
    return r->tex != nullptr;
}

static void rig_close(rig *r)
{
    if (r->k.dev != nullptr) {
        SDL_WaitForGPUIdle(r->k.dev);
        if (r->tex != nullptr) {
            SDL_ReleaseGPUTexture(r->k.dev, r->tex);
        }
    }
    embi_rec_test_budget(0, 0);
    layer_rig_close(&r->k);
}

/* The pixels of tex (SDL_free them). */
static uint8_t *rig_read(rig *r, SDL_GPUTexture *tex, uint32_t w, uint32_t h)
{
    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(r->k.dev);
    layer_dl d = layer_rig_download(&r->k, cmd, tex, w, h);
    if (!layer_rig_submit(&r->k, cmd)) {
        return nullptr;
    }
    return layer_rig_map(&r->k, d);
}

/* Ends the frame into a command buffer of the caller of its own and submits it: one command buffer per frame. */
static void end_in_own_cmd(rig *r, embi_frame *f, SDL_GPUTexture *tex, bool clear, uint32_t rgba)
{
    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(r->k.dev);
    embi_frame_end(f, cmd, tex, clear, rgba);
    SDL_SubmitGPUCommandBuffer(cmd);
}

/* The smallest budget the clamp allows: one three-pass LCD batch (39 samplers, 81 views) fits an empty command buffer. */
#define TB_S 39u
#define TB_V 81u

/* The budget of the device in force (the real one, or the environment's), false when there is none. */
static bool device_budget(rig *r, uint32_t *samplers, uint32_t *views)
{
    return embi_gpu_cmd_budget(embi_gpu_device(r->k.g), samplers, views);
}

/* ------------------------------------------------------------------ ledger */

EMB_TEST(rec_ledger_counts_what_the_backend_writes)
{
    rig r;
    if (!rig_open(&r, 16, 16)) {
        rig_close(&r);
        EMB_SKIP("no GPU device");
    }
    SDL_GPUDevice *dev = r.k.dev;
    SDL_GPUGraphicsPipeline *pipe = embi_gpu_make_graphics(r.k.g, &embi_shader_fx, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM);
    SDL_GPUSampler *samp = SDL_CreateGPUSampler(dev, &(SDL_GPUSamplerCreateInfo){.min_filter = SDL_GPU_FILTER_LINEAR});
    SDL_GPUTexture *t[3];
    for (int i = 0; i < 3; i++) {
        t[i] = SDL_CreateGPUTexture(dev, &(SDL_GPUTextureCreateInfo){
                                             .type = SDL_GPU_TEXTURETYPE_2D,
                                             .format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
                                             .usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET,
                                             .width = 8,
                                             .height = 8,
                                             .layer_count_or_depth = 1,
                                             .num_levels = 1,
                                         });
    }
    EMB_REQUIRE(pipe != nullptr && samp != nullptr && t[0] != nullptr && t[1] != nullptr && t[2] != nullptr);

    embi_rec rec;
    embi_rec_own(&rec, dev);
    rec.limited = false; /* the ledger only: no split, whatever budget the environment gives the device */
    embi_gpu_counters_reset();
    static const uint8_t zero_uniforms[256];
    const SDL_GPUColorTargetInfo ct = {.texture = r.tex, .load_op = SDL_GPU_LOADOP_CLEAR, .store_op = SDL_GPU_STOREOP_STORE};
    const SDL_GPUTextureSamplerBinding ab[2] = {{t[0], samp}, {t[1], samp}};
    const SDL_GPUTextureSamplerBinding ac[2] = {{t[0], samp}, {t[2], samp}};

    SDL_GPURenderPass *pass = embi_rec_begin_render_pass(&rec, &ct, 1, nullptr);
    EMB_REQUIRE(pass != nullptr);
    SDL_PushGPUFragmentUniformData(embi_rec_cmd(&rec), 0, zero_uniforms, 160);
    /* A pipeline bind makes every table dirty: the first draw writes the 2 samplers and their 2 textures. */
    embi_rec_bind_pipeline(&rec, pass, pipe, 2, 0, 0);
    embi_rec_bind_fragment_samplers(&rec, pass, ab, 2);
    embi_rec_draw(&rec, pass, 3, 1, 0, 0);
    EMB_CHECK_EQ_INT(rec.samplers, 2);
    EMB_CHECK_EQ_INT(rec.views, 2);
    /* The same textures again, and more draws: nothing is written. */
    embi_rec_bind_fragment_samplers(&rec, pass, ab, 2);
    embi_rec_draw(&rec, pass, 3, 1, 0, 0);
    embi_rec_draw(&rec, pass, 3, 1, 0, 0);
    EMB_CHECK_EQ_INT(rec.samplers, 2);
    EMB_CHECK_EQ_INT(rec.views, 2);
    /* One texture changed: the whole table is written again. */
    embi_rec_bind_fragment_samplers(&rec, pass, ac, 2);
    embi_rec_draw(&rec, pass, 3, 1, 0, 0);
    EMB_CHECK_EQ_INT(rec.samplers, 4);
    EMB_CHECK_EQ_INT(rec.views, 4);
    /* The pipeline bound again (even the same one) writes every table again. */
    embi_rec_bind_pipeline(&rec, pass, pipe, 2, 0, 0);
    embi_rec_draw(&rec, pass, 3, 1, 0, 0);
    EMB_CHECK_EQ_INT(rec.samplers, 6);
    EMB_CHECK_EQ_INT(rec.views, 6);
    embi_rec_end_render_pass(&rec, pass);

    /* A new pass forgets every binding: its first draw writes the table although the textures are the same. */
    pass = embi_rec_begin_render_pass(&rec, &ct, 1, nullptr);
    EMB_REQUIRE(pass != nullptr);
    SDL_PushGPUFragmentUniformData(embi_rec_cmd(&rec), 0, zero_uniforms, 160);
    embi_rec_bind_pipeline(&rec, pass, pipe, 2, 0, 0);
    embi_rec_bind_fragment_samplers(&rec, pass, ac, 2);
    embi_rec_draw(&rec, pass, 3, 1, 0, 0);
    EMB_CHECK_EQ_INT(rec.samplers, 8);
    EMB_CHECK_EQ_INT(rec.views, 8);
    embi_rec_end_render_pass(&rec, pass);

    /* A blit is a pass with a pipeline of one sampler. */
    SDL_GPUBlitInfo bi = {0};
    bi.source = (SDL_GPUBlitRegion){.texture = t[0], .w = 8, .h = 8};
    bi.destination = (SDL_GPUBlitRegion){.texture = r.tex, .w = 8, .h = 8};
    bi.load_op = SDL_GPU_LOADOP_DONT_CARE;
    bi.filter = SDL_GPU_FILTER_LINEAR;
    embi_rec_blit(&rec, &bi);
    EMB_CHECK_EQ_INT(rec.samplers, 9);
    EMB_CHECK_EQ_INT(rec.views, 9);

    embi_gpu_counters c;
    embi_gpu_counters_get(&c);
    EMB_CHECK_EQ_INT(c.pipeline_binds, 4); /* three binds of the pipeline and the blit's */
    EMB_CHECK_EQ_INT(c.sampler_descs, 9);
    EMB_CHECK_EQ_INT(c.view_descs, 9);
    EMB_CHECK_EQ_INT(c.blits, 1);
    EMB_CHECK_EQ_INT(c.peak_sampler_descs, 9);
    EMB_CHECK_EQ_INT(c.peak_view_descs, 9);
    embi_rec_finish(&rec);
    embi_gpu_counters_get(&c);
    EMB_CHECK_EQ_INT(c.cmds, 1);
    EMB_CHECK_EQ_INT(rec.samplers, 0); /* a new command buffer: the ledger starts again */

    SDL_WaitForGPUIdle(dev);
    SDL_ReleaseGPUGraphicsPipeline(dev, pipe);
    SDL_ReleaseGPUSampler(dev, samp);
    for (int i = 0; i < 3; i++) {
        SDL_ReleaseGPUTexture(dev, t[i]);
    }
    rig_close(&r);
}

/* A frame of the renderer: one batch is one draw that writes the 13 samplers and 27 views of the main pipeline, and every
 * batch after it (a pipeline change here) writes them again. */
EMB_TEST(rec_ledger_counts_the_frames_of_the_renderer)
{
    rig r;
    if (!rig_open(&r, 64, 64)) {
        rig_close(&r);
        EMB_SKIP("no GPU device");
    }
    embi_rec rec;
    embi_rec_own(&rec, r.k.dev);
    rec.limited = false; /* the ledger only: no split, whatever budget the environment gives the device */
    embi_gpu_counters_reset();
    for (uint32_t n = 1; n <= 3; n++) {
        embi_frame *f = embi_frame_begin(r.k.r, 64, 64, 1.0f);
        EMB_REQUIRE(f != nullptr);
        const float rect[4] = {2, 2, 10, 10};
        for (uint32_t i = 0; i < n; i++) {
            embi_frame_set_blend(f, (i & 1u) ? EMBI_BLEND_DSTIN : EMBI_BLEND_OVER);
            embi_frame_fill(f, rect, ZERO_RADII, RGBA(200, 100, 50, 255 - 10 * i), 0, 0);
        }
        const uint32_t before = rec.samplers;
        embi_frame_end_rec(f, &rec, r.tex, true, 0);
        /* n batches: each binds the pipeline (all tables written). */
        EMB_CHECK_EQ_INT(embi_renderer_last_batches(r.k.r), n);
        EMB_CHECK_EQ_INT(rec.samplers - before, 13u * n);
        EMB_CHECK_EQ_INT(rec.views, rec.samplers / 13u * 27u);
    }
    embi_gpu_counters c;
    embi_gpu_counters_get(&c);
    EMB_CHECK_EQ_INT(c.pipeline_binds, 6);
    EMB_CHECK_EQ_INT(c.sampler_descs, 13 * 6);
    EMB_CHECK_EQ_INT(c.view_descs, 27 * 6);
    embi_rec_finish(&rec);
    rig_close(&r);
}

/* ------------------------------------------------------------------ many frames in one recording */

#define MANY_FRAMES 400u
#define MANY_COLS 20u

/* One glyph of the text path per frame (a ring, a cached glyph prim), at the cell of frame i. */
static void many_scene(embi_frame *f, uint32_t i)
{
    embi_qcurve q[16];
    const float pi = 3.14159265f;
    for (int pass = 0; pass < 2; pass++) {
        const float rad = pass == 0 ? 250.0f : 150.0f;
        const float rc = rad / SDL_cosf(pi / 8.0f);
        for (int k = 0; k < 8; k++) {
            const int a = pass == 0 ? k : 8 - k;
            const int b = pass == 0 ? k + 1 : 7 - k;
            const float t0 = (float)a * pi / 4.0f;
            const float t1 = (float)b * pi / 4.0f;
            const float tm = 0.5f * (t0 + t1);
            q[pass * 8 + k] = (embi_qcurve){300.0f + rad * SDL_cosf(t0), 300.0f + rad * SDL_sinf(t0),
                                            300.0f + rc * SDL_cosf(tm), 300.0f + rc * SDL_sinf(tm),
                                            300.0f + rad * SDL_cosf(t1), 300.0f + rad * SDL_sinf(t1)};
        }
    }
    const float s = 14.0f / 1000.0f;
    const float x = 4.0f + 20.0f * (float)(i % MANY_COLS);
    const float y = 20.0f + 20.0f * (float)(i / MANY_COLS);
    const float m[6] = {s, 0.0f, 0.0f, -s, x, y};
    embi_frame_fill_text(f, 0x7100u, q, 16, m, RGBA(20 + (i * 7u) % 200u, 40 + (i * 13u) % 180u, 90, 255), false, 14.0f, 0, 0);
}

static void many_run(rig *r, embi_rec *rec, SDL_GPUTexture *tex)
{
    for (uint32_t i = 0; i < MANY_FRAMES; i++) {
        embi_frame *f = embi_frame_begin(r->k.r, r->w, r->h, 1.0f);
        many_scene(f, i);
        embi_frame_end_rec(f, rec, tex, i == 0, RGBA(250, 250, 240, 255));
    }
}

static void many_case(bool test_budget)
{
    rig r;
    if (!rig_open(&r, 400, 400)) {
        rig_close(&r);
        EMB_SKIP("no GPU device");
    }
    SDL_GPUTexture *ref_tex = layer_rig_target(&r.k, 400, 400);
    EMB_REQUIRE(ref_tex != nullptr);
    /* The reference: one command buffer per frame. */
    for (uint32_t i = 0; i < MANY_FRAMES; i++) {
        embi_frame *f = embi_frame_begin(r.k.r, r.w, r.h, 1.0f);
        many_scene(f, i);
        end_in_own_cmd(&r, f, ref_tex, i == 0, RGBA(250, 250, 240, 255));
    }
    uint8_t *want = rig_read(&r, ref_tex, 400, 400);
    EMB_REQUIRE(want != nullptr);

    if (test_budget) {
        embi_rec_test_budget(64, 256);
    }
    uint32_t bs = 0, bv = 0;
    const bool limited = device_budget(&r, &bs, &bv);
    if (!limited) {
        SDL_free(want);
        SDL_ReleaseGPUTexture(r.k.dev, ref_tex);
        rig_close(&r);
        EMB_SKIP("no descriptor budget on this device");
    }
    embi_rec rec;
    embi_rec_own(&rec, r.k.dev);
    embi_gpu_counters_reset();
    many_run(&r, &rec, r.tex);
    embi_rec_finish(&rec);
    embi_gpu_counters c;
    embi_gpu_counters_get(&c);
    SDL_Log("%u frames: %u command buffers, peak %u samplers (budget %u), %u views (budget %u)", (unsigned)MANY_FRAMES,
            (unsigned)c.cmds, (unsigned)c.peak_sampler_descs, (unsigned)bs, (unsigned)c.peak_view_descs, (unsigned)bv);
    EMB_CHECK(13u * MANY_FRAMES > bs ? c.cmds > 1u : c.cmds == 1u);
    EMB_CHECK(c.peak_sampler_descs <= bs);
    EMB_CHECK(c.peak_view_descs <= bv);
    EMB_CHECK(c.peak_sampler_descs > 0);
    uint8_t *got = rig_read(&r, r.tex, 400, 400);
    EMB_REQUIRE(got != nullptr);
    EMB_CHECK(SDL_memcmp(got, want, 400u * 400u * 4u) == 0);
    SDL_free(got);
    SDL_free(want);
    SDL_ReleaseGPUTexture(r.k.dev, ref_tex);
    rig_close(&r);
}

EMB_TEST(rec_many_frames_in_one_owned_recording_split_at_the_real_budget)
{
    many_case(false);
}

EMB_TEST(rec_many_frames_in_one_owned_recording_split_at_a_test_budget)
{
    many_case(true);
}

/* ------------------------------------------------------------------ one frame larger than a command buffer */

#define ALT_PRIMS 300u
#define ALT_COLS 20u
#define ALT_W 200u
#define ALT_H 150u
#define ALT_CLEAR RGBA(30, 60, 90, 255)

/* Prims i in [a, b): an opaque fill on every even one, and on every odd one a destination-in fill over the cell of the one
 * before, which halves what is there. The two pipelines alternate, so every prim is a batch of its own. */
static void alt_scene(embi_frame *f, uint32_t a, uint32_t b)
{
    for (uint32_t i = a; i < b; i++) {
        const uint32_t cell = i / 2u;
        const float rect[4] = {10.0f * (float)(cell % ALT_COLS), 10.0f * (float)(cell / ALT_COLS), 7.0f, 7.0f};
        if ((i & 1u) == 0u) {
            embi_frame_set_blend(f, EMBI_BLEND_OVER);
            embi_frame_fill(f, rect, ZERO_RADII, RGBA(40 + (i * 3u) % 200u, 200 - (i * 5u) % 150u, 60 + (i * 11u) % 180u, 255), 0, 0);
        } else {
            embi_frame_set_blend(f, EMBI_BLEND_DSTIN);
            embi_frame_fill(f, rect, ZERO_RADII, RGBA(255, 255, 255, 40 + (i * 17u) % 200u), 0, 0);
        }
    }
}

static void alt_case(bool test_budget)
{
    rig r;
    if (!rig_open(&r, ALT_W, ALT_H)) {
        rig_close(&r);
        EMB_SKIP("no GPU device");
    }
    SDL_GPUTexture *ref_tex = layer_rig_target(&r.k, ALT_W, ALT_H);
    EMB_REQUIRE(ref_tex != nullptr);
    /* The reference: the same prims in frames of 20, one command buffer each, the first one clearing. */
    for (uint32_t a = 0; a < ALT_PRIMS; a += 20u) {
        embi_frame *f = embi_frame_begin(r.k.r, ALT_W, ALT_H, 1.0f);
        alt_scene(f, a, a + 20u);
        end_in_own_cmd(&r, f, ref_tex, a == 0, ALT_CLEAR);
    }
    uint8_t *want = rig_read(&r, ref_tex, ALT_W, ALT_H);
    EMB_REQUIRE(want != nullptr);

    if (test_budget) {
        embi_rec_test_budget(TB_S, TB_V);
    }
    uint32_t bs = 0, bv = 0;
    if (!device_budget(&r, &bs, &bv)) {
        SDL_free(want);
        SDL_ReleaseGPUTexture(r.k.dev, ref_tex);
        rig_close(&r);
        EMB_SKIP("no descriptor budget on this device");
    }
    embi_rec rec;
    embi_rec_own(&rec, r.k.dev);
    embi_gpu_counters_reset();
    embi_frame *f = embi_frame_begin(r.k.r, ALT_W, ALT_H, 1.0f);
    alt_scene(f, 0, ALT_PRIMS);
    embi_frame_end_rec(f, &rec, r.tex, true, ALT_CLEAR);
    EMB_CHECK_EQ_INT(embi_renderer_last_batches(r.k.r), ALT_PRIMS);
    embi_rec_finish(&rec);
    embi_gpu_counters c;
    embi_gpu_counters_get(&c);
    SDL_Log("one frame of %u batches: %u command buffers, %u render passes, peak %u samplers (budget %u), %u views (budget %u)",
            (unsigned)ALT_PRIMS, (unsigned)c.cmds, (unsigned)c.render_passes, (unsigned)c.peak_sampler_descs, (unsigned)bs,
            (unsigned)c.peak_view_descs, (unsigned)bv);
    EMB_CHECK(c.cmds > 1u);
    EMB_CHECK(c.render_passes > 1u); /* the pass was split */
    EMB_CHECK(c.peak_sampler_descs <= bs);
    EMB_CHECK(c.peak_view_descs <= bv);
    uint8_t *got = rig_read(&r, r.tex, ALT_W, ALT_H);
    EMB_REQUIRE(got != nullptr);
    EMB_CHECK(SDL_memcmp(got, want, (size_t)ALT_W * ALT_H * 4u) == 0);
    /* The frame's clear is applied once: below the cells the target holds the clear color, and the cells (drawn before and
     * after each split) are there. */
    const uint8_t *gap = got + ((size_t)140 * ALT_W + 100u) * 4u;
    const uint8_t *cell = got + ((size_t)3 * ALT_W + 3u) * 4u;
    EMB_CHECK(cell[0] != 30 || cell[1] != 60 || cell[2] != 90);
    EMB_CHECK(gap[0] == 30 && gap[1] == 60 && gap[2] == 90 && gap[3] == 255);
    SDL_free(got);
    SDL_free(want);
    SDL_ReleaseGPUTexture(r.k.dev, ref_tex);
    rig_close(&r);
}

EMB_TEST(rec_one_frame_over_the_budget_is_split_at_the_real_budget)
{
    alt_case(false);
}

EMB_TEST(rec_one_frame_over_the_budget_is_split_at_a_test_budget)
{
    alt_case(true);
}

/* A frame of the retained scene (its chunks) larger than a command buffer is split the same way. */
EMB_TEST(rec_scene_frame_over_the_budget_is_split)
{
    rig r;
    if (!rig_open(&r, ALT_W, ALT_H)) {
        rig_close(&r);
        EMB_SKIP("no GPU device");
    }
    SDL_GPUTexture *ref_tex = layer_rig_target(&r.k, ALT_W, ALT_H);
    EMB_REQUIRE(ref_tex != nullptr);
    for (uint32_t a = 0; a < ALT_PRIMS; a += 20u) {
        embi_frame *f = embi_frame_begin(r.k.r, ALT_W, ALT_H, 1.0f);
        alt_scene(f, a, a + 20u);
        end_in_own_cmd(&r, f, ref_tex, a == 0, ALT_CLEAR);
    }
    uint8_t *want = rig_read(&r, ref_tex, ALT_W, ALT_H);
    EMB_REQUIRE(want != nullptr);

    embi_rec_test_budget(TB_S, TB_V);
    uint32_t bs = 0, bv = 0;
    if (!device_budget(&r, &bs, &bv)) {
        SDL_free(want);
        SDL_ReleaseGPUTexture(r.k.dev, ref_tex);
        rig_close(&r);
        EMB_SKIP("no descriptor budget on this device");
    }
    embi_rec rec;
    embi_rec_own(&rec, r.k.dev);
    embi_gpu_counters_reset();
    embi_scene *sc = embi_renderer_scene(r.k.r);
    embi_scene_begin_frame(sc);
    const embi_dev_rect none = {0, 0, 0, 0};
    embi_frame *f = embi_frame_begin_scene(r.k.r, ALT_W, ALT_H, 1.0f, false, none);
    for (uint32_t a = 0; a < ALT_PRIMS; a += 50u) {
        embi_frame_chunk_begin(f);
        alt_scene(f, a, a + 50u);
        embi_frame_chunk_end(f, 0x5100u + a, 0, nullptr);
    }
    embi_frame_end_rec(f, &rec, r.tex, true, ALT_CLEAR);
    const uint32_t batches = embi_renderer_last_batches(r.k.r);
    embi_scene_end_frame(sc);
    embi_rec_finish(&rec);
    embi_gpu_counters c;
    embi_gpu_counters_get(&c);
    SDL_Log("scene frame of %u batches: %u command buffers, peak %u samplers, %u views", (unsigned)batches, (unsigned)c.cmds,
            (unsigned)c.peak_sampler_descs, (unsigned)c.peak_view_descs);
    EMB_CHECK(batches >= ALT_PRIMS / 2u);
    EMB_CHECK(c.cmds > 1u);
    EMB_CHECK(c.peak_sampler_descs <= TB_S);
    EMB_CHECK(c.peak_view_descs <= TB_V);
    uint8_t *got = rig_read(&r, r.tex, ALT_W, ALT_H);
    EMB_REQUIRE(got != nullptr);
    EMB_CHECK(SDL_memcmp(got, want, (size_t)ALT_W * ALT_H * 4u) == 0);
    SDL_free(got);
    SDL_free(want);
    SDL_ReleaseGPUTexture(r.k.dev, ref_tex);
    rig_close(&r);
}

/* Layers of one color each, composited by one frame that names more textures than a batch holds. */
#define LAYERS_N 40u

static bool make_layers(rig *r, embi_rec *rec, embi_layer *L, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) {
        if (!embi_layer_acquire(r->k.pool, 8, 8, &L[i])) {
            return false;
        }
        embi_frame *f = embi_frame_begin(r->k.r, L[i].tex_w, L[i].tex_h, 1.0f);
        const float rect[4] = {0, 0, 8, 8};
        embi_frame_fill(f, rect, ZERO_RADII, RGBA((10u + 5u * i) & 255u, (250u + 256u - 5u * (i % 50u)) & 255u, (37u * i) & 255u, 255), 0, 0);
        embi_frame_end_rec(f, rec, L[i].tex, true, 0);
    }
    return true;
}

static void layers_scene(embi_frame *f, const embi_layer *L, uint32_t a, uint32_t b)
{
    for (uint32_t i = a; i < b; i++) {
        const float src[4] = {0, 0, 8, 8};
        const float dst[4] = {10.0f * (float)(i % 8u), 10.0f * (float)(i / 8u), 8, 8};
        embi_frame_layer(f, &L[i], src, dst, ZERO_RADII, 1.0f, 0, 0);
    }
}

EMB_TEST(rec_one_frame_with_more_textures_than_fit_is_split)
{
    rig r;
    if (!rig_open(&r, 80, 50)) {
        rig_close(&r);
        EMB_SKIP("no GPU device");
    }
    embi_rec rec;
    embi_rec_own(&rec, r.k.dev);
    embi_layer L[LAYERS_N];
    EMB_REQUIRE(make_layers(&r, &rec, L, LAYERS_N));
    embi_rec_finish(&rec);
    /* The reference: 10 layers (a batch) per frame, one command buffer each. */
    SDL_GPUTexture *ref_tex = layer_rig_target(&r.k, 80, 50);
    EMB_REQUIRE(ref_tex != nullptr);
    for (uint32_t a = 0; a < LAYERS_N; a += 10u) {
        embi_frame *f = embi_frame_begin(r.k.r, 80, 50, 1.0f);
        layers_scene(f, L, a, a + 10u);
        end_in_own_cmd(&r, f, ref_tex, a == 0, RGBA(0, 0, 0, 255));
    }
    uint8_t *want = rig_read(&r, ref_tex, 80, 50);
    EMB_REQUIRE(want != nullptr);

    embi_rec_test_budget(TB_S, TB_V); /* three batches per command buffer */
    uint32_t bs = 0, bv = 0;
    if (!device_budget(&r, &bs, &bv)) {
        SDL_free(want);
        for (uint32_t i = 0; i < LAYERS_N; i++) {
            embi_layer_release(r.k.pool, &L[i]);
        }
        SDL_ReleaseGPUTexture(r.k.dev, ref_tex);
        rig_close(&r);
        EMB_SKIP("no descriptor budget on this device");
    }
    embi_rec_own(&rec, r.k.dev);
    embi_gpu_counters_reset();
    embi_frame *f = embi_frame_begin(r.k.r, 80, 50, 1.0f);
    layers_scene(f, L, 0, LAYERS_N);
    embi_frame_end_rec(f, &rec, r.tex, true, RGBA(0, 0, 0, 255));
    const uint32_t batches = embi_renderer_last_batches(r.k.r);
    embi_rec_finish(&rec);
    embi_gpu_counters c;
    embi_gpu_counters_get(&c);
    SDL_Log("%u layers: %u batches, %u command buffers", (unsigned)LAYERS_N, (unsigned)batches, (unsigned)c.cmds);
    EMB_CHECK(batches >= 4u);
    EMB_CHECK(c.cmds > 1u && c.cmds >= (batches + 2u) / 3u);
    EMB_CHECK(c.peak_sampler_descs <= TB_S);
    EMB_CHECK(c.peak_view_descs <= TB_V);
    uint8_t *got = rig_read(&r, r.tex, 80, 50);
    EMB_REQUIRE(got != nullptr);
    EMB_CHECK(SDL_memcmp(got, want, 80u * 50u * 4u) == 0);
    SDL_free(got);
    SDL_free(want);
    for (uint32_t i = 0; i < LAYERS_N; i++) {
        embi_layer_release(r.k.pool, &L[i]);
    }
    SDL_ReleaseGPUTexture(r.k.dev, ref_tex);
    rig_close(&r);
}

/* ------------------------------------------------------------------ LCD text */

#define LCD_SEGS 100u
#define LCD_BG RGBA(240, 240, 240, 255)

/* A glyph with LCD antialiasing. */
static void lcd_glyph(embi_frame *f, uint32_t i)
{
    embi_qcurve q[16];
    const float pi = 3.14159265f;
    for (int pass = 0; pass < 2; pass++) {
        const float rad = pass == 0 ? 250.0f : 150.0f;
        const float rc = rad / SDL_cosf(pi / 8.0f);
        for (int k = 0; k < 8; k++) {
            const int a = pass == 0 ? k : 8 - k;
            const int b = pass == 0 ? k + 1 : 7 - k;
            const float t0 = (float)a * pi / 4.0f;
            const float t1 = (float)b * pi / 4.0f;
            const float tm = 0.5f * (t0 + t1);
            q[pass * 8 + k] = (embi_qcurve){300.0f + rad * SDL_cosf(t0), 300.0f + rad * SDL_sinf(t0),
                                            300.0f + rc * SDL_cosf(tm), 300.0f + rc * SDL_sinf(tm),
                                            300.0f + rad * SDL_cosf(t1), 300.0f + rad * SDL_sinf(t1)};
        }
    }
    const float s = 20.0f / 1000.0f;
    const float x = 4.0f + 24.0f * (float)(i % 10u);
    const float y = 22.0f + 24.0f * (float)(i / 10u);
    const float m[6] = {s, 0.0f, 0.0f, -s, x, y};
    embi_frame_fill_text(f, 0x7200u, q, 16, m, RGBA(20, 24 + (i * 9u) % 120u, 30, 255), true, 20.0f, 0, 0);
}

/* Segments [a, b): an LCD glyph and a layer composite after it. Every segment is a batch of LCD glyph and a batch of its own
 * layer texture, so a frame of many segments has more than EMBI_LCD_BATCHES_MAX (24) LCD batches (the ordinary prims then
 * join the LCD batches, and every batch is drawn in three passes), and the layers (a texture each) are more than the
 * textures of a batch (12): texture cuts split the batches after the join. */
static void lcd_segments(embi_frame *f, const embi_layer *L, uint32_t a, uint32_t b)
{
    embi_frame_set_text_aa(f, EMBI_TEXT_AA_LCD_RGB, false);
    embi_frame_set_opaque_backdrop(f, true);
    for (uint32_t i = a; i < b; i++) {
        lcd_glyph(f, i);
        const float src[4] = {0, 0, 8, 8};
        const float dst[4] = {4.0f + 24.0f * (float)(i % 10u) + 12.0f, 6.0f + 24.0f * (float)(i / 10u), 8, 8};
        embi_frame_layer(f, &L[i], src, dst, ZERO_RADII, 1.0f, 0, 0);
    }
}

#define EMBI_LCD_BATCHES_MAX 24u /* as in render.c */
#define LCD_W 248u
#define LCD_H 248u

EMB_TEST(rec_lcd_frame_over_the_batch_limit_with_texture_cuts_is_split)
{
    rig r;
    if (!rig_open(&r, LCD_W, LCD_H)) {
        rig_close(&r);
        EMB_SKIP("no GPU device");
    }
    embi_rec rec;
    embi_rec_own(&rec, r.k.dev);
    embi_layer L[LCD_SEGS];
    EMB_REQUIRE(make_layers(&r, &rec, L, LCD_SEGS));
    embi_rec_finish(&rec);
    /* The reference: 5 segments per frame (few batches, no joining), one command buffer each. */
    SDL_GPUTexture *ref_tex = layer_rig_target(&r.k, LCD_W, LCD_H);
    EMB_REQUIRE(ref_tex != nullptr);
    for (uint32_t a = 0; a < LCD_SEGS; a += 5u) {
        embi_frame *f = embi_frame_begin(r.k.r, LCD_W, LCD_H, 1.0f);
        lcd_segments(f, L, a, a + 5u);
        end_in_own_cmd(&r, f, ref_tex, a == 0, LCD_BG);
    }
    uint8_t *want = rig_read(&r, ref_tex, LCD_W, LCD_H);
    EMB_REQUIRE(want != nullptr);

    embi_rec_test_budget(TB_S, TB_V); /* one three-pass batch of 39 samplers and 81 views per command buffer */
    uint32_t bs = 0, bv = 0;
    const bool limited = device_budget(&r, &bs, &bv);

    /* A prefix frame of 12 segments has 12 LCD batches (at most 24): not joined, so a batch of ordinary prims is one pass
     * and an LCD batch three. */
    embi_rec_own(&rec, r.k.dev);
    SDL_GPUTexture *scratch = layer_rig_target(&r.k, LCD_W, LCD_H);
    EMB_REQUIRE(scratch != nullptr);
    embi_frame *f = embi_frame_begin(r.k.r, LCD_W, LCD_H, 1.0f);
    lcd_segments(f, L, 0, 12);
    embi_frame_end_rec(f, &rec, scratch, true, LCD_BG);
    const uint32_t pre_batches = embi_renderer_last_batches(r.k.r);
    const uint32_t pre_draws = embi_renderer_last_draw_calls(r.k.r);
    embi_rec_finish(&rec);
    SDL_WaitForGPUIdle(r.k.dev);
    SDL_ReleaseGPUTexture(r.k.dev, scratch);
    SDL_Log("LCD prefix frame: %u batches, %u draws", (unsigned)pre_batches, (unsigned)pre_draws);
    EMB_CHECK(pre_draws != 3u * pre_batches);

    embi_rec_own(&rec, r.k.dev);
    embi_gpu_counters_reset();
    f = embi_frame_begin(r.k.r, LCD_W, LCD_H, 1.0f);
    lcd_segments(f, L, 0, LCD_SEGS);
    embi_frame_end_rec(f, &rec, r.tex, true, LCD_BG);
    const uint32_t batches = embi_renderer_last_batches(r.k.r);
    const uint32_t draws = embi_renderer_last_draw_calls(r.k.r);
    embi_rec_finish(&rec);
    embi_gpu_counters c;
    embi_gpu_counters_get(&c);
    SDL_Log("LCD frame: %u batches, %u draws, %u command buffers, peak %u samplers, %u views", (unsigned)batches,
            (unsigned)draws, (unsigned)c.cmds, (unsigned)c.peak_sampler_descs, (unsigned)c.peak_view_descs);
    /* The join happened (every batch is three passes), with the cuts: 100 layer textures are more than 8 windows of 12. */
    EMB_CHECK_EQ_INT(draws, 3u * batches);
    EMB_CHECK(pre_batches == 2u * 12u);              /* 12 segments: a glyph batch and a layer batch each, not joined */
    EMB_CHECK(LCD_SEGS > EMBI_LCD_BATCHES_MAX);      /* 100 glyph batches without the join */
    EMB_CHECK(batches >= (LCD_SEGS + 11u) / 12u);    /* a cut at every 12 layer textures */
    EMB_CHECK(batches < LCD_SEGS);                   /* the layers joined the glyph batches */
    if (limited) {
        EMB_CHECK(c.cmds >= batches); /* a command buffer holds one three-pass batch */
        EMB_CHECK(c.peak_sampler_descs <= TB_S);
        EMB_CHECK(c.peak_view_descs <= TB_V);
    }
    uint8_t *got = rig_read(&r, r.tex, LCD_W, LCD_H);
    EMB_REQUIRE(got != nullptr);
    uint32_t differ = 0;
    for (size_t i = 0; i < (size_t)LCD_W * LCD_H * 4u; i++) {
        differ += got[i] != want[i];
    }
    EMB_CHECK_EQ_INT(differ, 0);
    uint32_t ink = 0;
    for (size_t i = 0; i < (size_t)LCD_W * LCD_H; i++) {
        ink += got[i * 4u] != 240u || got[i * 4u + 1u] != 240u || got[i * 4u + 2u] != 240u;
    }
    EMB_CHECK(ink > 500u); /* a picture, not a blank */
    SDL_free(got);
    SDL_free(want);
    for (uint32_t i = 0; i < LCD_SEGS; i++) {
        embi_layer_release(r.k.pool, &L[i]);
    }
    SDL_ReleaseGPUTexture(r.k.dev, ref_tex);
    rig_close(&r);
}

/* ------------------------------------------------------------------ a frame that is not the whole target */

#define RG_TW 260u
#define RG_TH 200u
#define RG_PRE RGBA(200, 10, 10, 255)

/* A region frame (a damage, two rects inside it) of the alt scene, at an offset in a larger target. */
static embi_frame *region_frame(rig *r)
{
    const embi_dev_rect damage = {10, 10, 150, 100};
    embi_frame *f = embi_frame_begin_region(r->k.r, ALT_W, ALT_H, 1.0f, damage);
    embi_frame_set_target_offset(f, 30, 20, RG_TW, RG_TH);
    const embi_dev_rect rects[2] = {{10, 10, 60, 100}, {100, 10, 60, 100}};
    embi_frame_region_rects(f, rects, 2);
    return f;
}

static void region_fill_target(rig *r, SDL_GPUTexture *tex)
{
    embi_frame *f = embi_frame_begin(r->k.r, RG_TW, RG_TH, 1.0f);
    end_in_own_cmd(r, f, tex, true, RG_PRE);
}

EMB_TEST(rec_region_frame_with_rects_at_an_offset_is_split)
{
    rig r;
    if (!rig_open(&r, RG_TW, RG_TH)) {
        rig_close(&r);
        EMB_SKIP("no GPU device");
    }
    SDL_GPUTexture *ref_tex = layer_rig_target(&r.k, RG_TW, RG_TH);
    EMB_REQUIRE(ref_tex != nullptr);
    if (!embi_renderer_region_ok(r.k.r)) {
        SDL_ReleaseGPUTexture(r.k.dev, ref_tex);
        rig_close(&r);
        EMB_SKIP("no region frames");
    }
    /* The reference: 20 prims per frame, the same region, rects and offset, one command buffer each. */
    region_fill_target(&r, ref_tex);
    for (uint32_t a = 0; a < ALT_PRIMS; a += 20u) {
        embi_frame *f = region_frame(&r);
        alt_scene(f, a, a + 20u);
        end_in_own_cmd(&r, f, ref_tex, a == 0, ALT_CLEAR);
    }
    uint8_t *want = rig_read(&r, ref_tex, RG_TW, RG_TH);
    EMB_REQUIRE(want != nullptr);

    embi_rec_test_budget(TB_S, TB_V);
    uint32_t bs = 0, bv = 0;
    if (!device_budget(&r, &bs, &bv)) {
        SDL_free(want);
        SDL_ReleaseGPUTexture(r.k.dev, ref_tex);
        rig_close(&r);
        EMB_SKIP("no descriptor budget on this device");
    }
    region_fill_target(&r, r.tex);
    embi_rec rec;
    embi_rec_own(&rec, r.k.dev);
    embi_gpu_counters_reset();
    embi_frame *f = region_frame(&r);
    alt_scene(f, 0, ALT_PRIMS);
    embi_frame_end_rec(f, &rec, r.tex, true, ALT_CLEAR);
    embi_rec_finish(&rec);
    embi_gpu_counters c;
    embi_gpu_counters_get(&c);
    SDL_Log("region frame: %u batches, %u command buffers, %u render passes, peak %u samplers, %u views",
            (unsigned)embi_renderer_last_batches(r.k.r), (unsigned)c.cmds, (unsigned)c.render_passes,
            (unsigned)c.peak_sampler_descs, (unsigned)c.peak_view_descs);
    EMB_CHECK(c.cmds > 1u);
    EMB_CHECK(c.render_passes > 1u);
    EMB_CHECK(c.peak_sampler_descs <= TB_S);
    EMB_CHECK(c.peak_view_descs <= TB_V);
    uint8_t *got = rig_read(&r, r.tex, RG_TW, RG_TH);
    EMB_REQUIRE(got != nullptr);
    EMB_CHECK(SDL_memcmp(got, want, (size_t)RG_TW * RG_TH * 4u) == 0);
    /* Outside the frame, and between its two rects, the target is as it was; inside a rect it was cleared and drawn. */
    const uint8_t *outside = got + ((size_t)5 * RG_TW + 5u) * 4u;
    const uint8_t *between = got + ((size_t)(20 + 50) * RG_TW + (30 + 85)) * 4u;
    EMB_CHECK(outside[0] == 200 && outside[1] == 10 && outside[2] == 10);
    EMB_CHECK(between[0] == 200 && between[1] == 10 && between[2] == 10);
    const uint8_t *cleared = got + ((size_t)(20 + 90) * RG_TW + (30 + 30)) * 4u;
    EMB_CHECK(cleared[0] == 30 && cleared[1] == 60 && cleared[2] == 90);
    SDL_free(got);
    SDL_free(want);
    SDL_ReleaseGPUTexture(r.k.dev, ref_tex);
    rig_close(&r);
}

/* ------------------------------------------------------------------ effect passes */

#define FX_PASSES 1201u

/* The passes through rec, or (rec nullptr) each in a command buffer of its own. */
static void fx_run(rig *r, embi_fx *fx, embi_rec *rec, embi_layer *a, embi_layer *b)
{
    /* A permutation of the channels (r <- g, g <- b, b <- r): a pass changes the picture, an odd count leaves it permuted. */
    static const float m[20] = {0, 1, 0, 0, 0, 0, 0, 1, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 1, 0};
    for (uint32_t i = 0; i < FX_PASSES; i++) {
        const embi_layer *src = (i & 1u) ? b : a;
        const embi_layer *dst = (i & 1u) ? a : b;
        if (rec == nullptr) {
            SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(r->k.dev);
            EMB_CHECK(embi_fx_matrix(fx, cmd, src, dst, m));
            SDL_SubmitGPUCommandBuffer(cmd);
        } else {
            EMB_CHECK(embi_fx_matrix_rec(fx, rec, src, dst, m));
        }
    }
}

static uint8_t *fx_result(rig *r, embi_rec *rec, const embi_layer *L)
{
    embi_frame *f = embi_frame_begin(r->k.r, 32, 32, 1.0f);
    const float src[4] = {0, 0, 32, 32};
    embi_frame_layer(f, L, src, src, ZERO_RADII, 1.0f, 0, 0);
    embi_frame_end_rec(f, rec, r->tex, true, 0);
    embi_rec_finish(rec);
    return rig_read(r, r->tex, 32, 32);
}

EMB_TEST(rec_fx_passes_stay_within_the_budget_and_give_the_same_picture)
{
    rig r;
    if (!rig_open(&r, 32, 32)) {
        rig_close(&r);
        EMB_SKIP("no GPU device");
    }
    embi_fx *fx = embi_fx_create(r.k.g, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM, r.k.pool);
    EMB_REQUIRE(fx != nullptr);
    for (int round = 0; round < 2; round++) {
        embi_layer a, b;
        EMB_REQUIRE(embi_layer_acquire(r.k.pool, 32, 32, &a) && embi_layer_acquire(r.k.pool, 32, 32, &b));
        embi_rec rec;
        embi_rec_own(&rec, r.k.dev);
        /* A picture: three color blocks. */
        embi_frame *f = embi_frame_begin(r.k.r, a.tex_w, a.tex_h, 1.0f);
        const float r1[4] = {0, 0, 16, 32}, r2[4] = {16, 0, 16, 16}, r3[4] = {16, 16, 16, 16};
        embi_frame_fill(f, r1, ZERO_RADII, RGBA(255, 20, 10, 255), 0, 0);
        embi_frame_fill(f, r2, ZERO_RADII, RGBA(10, 255, 40, 255), 0, 0);
        embi_frame_fill(f, r3, ZERO_RADII, RGBA(30, 60, 250, 255), 0, 0);
        embi_frame_end_rec(f, &rec, a.tex, true, 0);
        embi_rec_finish(&rec);
        /* The reference: a command buffer per pass. */
        fx_run(&r, fx, nullptr, &a, &b);
        embi_rec_own(&rec, r.k.dev);
        uint8_t *want = fx_result(&r, &rec, FX_PASSES & 1u ? &b : &a);
        EMB_REQUIRE(want != nullptr);

        if (round == 1) {
            embi_rec_test_budget(TB_S, TB_V);
        }
        uint32_t bs = 0, bv = 0;
        const bool limited = device_budget(&r, &bs, &bv);
        if (!limited) {
            SDL_free(want);
            embi_layer_release(r.k.pool, &a);
            embi_layer_release(r.k.pool, &b);
            break;
        }
        /* Same picture again, from the start, through one owned recording. */
        embi_rec_own(&rec, r.k.dev);
        f = embi_frame_begin(r.k.r, a.tex_w, a.tex_h, 1.0f);
        embi_frame_fill(f, r1, ZERO_RADII, RGBA(255, 20, 10, 255), 0, 0);
        embi_frame_fill(f, r2, ZERO_RADII, RGBA(10, 255, 40, 255), 0, 0);
        embi_frame_fill(f, r3, ZERO_RADII, RGBA(30, 60, 250, 255), 0, 0);
        embi_frame_end_rec(f, &rec, a.tex, true, 0);
        embi_gpu_counters_reset();
        fx_run(&r, fx, &rec, &a, &b);
        embi_gpu_counters c;
        embi_gpu_counters_get(&c);
        uint8_t *got = fx_result(&r, &rec, FX_PASSES & 1u ? &b : &a);
        embi_gpu_counters_get(&c);
        SDL_Log("%u fx passes: %u command buffers, peak %u samplers (budget %u), %u views (budget %u)", (unsigned)FX_PASSES,
                (unsigned)c.cmds, (unsigned)c.peak_sampler_descs, (unsigned)bs, (unsigned)c.peak_view_descs, (unsigned)bv);
        EMB_CHECK(2u * FX_PASSES > bs ? c.cmds > 1u : true);
        EMB_CHECK(c.peak_sampler_descs <= bs);
        EMB_CHECK(c.peak_view_descs <= bv);
        EMB_REQUIRE(got != nullptr);
        EMB_CHECK(SDL_memcmp(got, want, 32u * 32u * 4u) == 0);
        EMB_CHECK(got[0] != 0 || got[1] != 0 || got[2] != 0); /* a picture, not a blank */
        SDL_free(got);
        SDL_free(want);
        embi_layer_release(r.k.pool, &a);
        embi_layer_release(r.k.pool, &b);
    }
    embi_fx_destroy(fx);
    rig_close(&r);
}

/* ------------------------------------------------------------------ host recordings */

EMB_TEST(rec_host_recording_past_the_budget_records_on_and_warns_once)
{
    rig r;
    if (!rig_open(&r, ALT_W, ALT_H)) {
        rig_close(&r);
        EMB_SKIP("no GPU device");
    }
    embi_rec_test_budget(TB_S, TB_V);
    uint32_t bs = 0, bv = 0;
    if (!device_budget(&r, &bs, &bv)) {
        rig_close(&r);
        EMB_SKIP("no descriptor budget on this device");
    }
    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(r.k.dev);
    embi_rec host;
    embi_rec_host(&host, r.k.dev, cmd);
    EMB_CHECK(embi_rec_limited(&host));
    EMB_CHECK(embi_rec_reserve(&host, 10, 10));
    EMB_CHECK(!embi_rec_reserve(&host, 100, 100)); /* never splits, so it cannot make room */
    /* A warning once per process: whatever the tests before this one did, a second overrun adds none, and at most one
     * was logged in all. */
    const int after_first = g_past_budget_warnings;
    EMB_CHECK(!embi_rec_reserve(&host, 100, 100));
    EMB_CHECK_EQ_INT(g_past_budget_warnings, after_first);
    EMB_CHECK(g_past_budget_warnings <= 1);
    EMB_CHECK(embi_rec_cmd(&host) == cmd);

    /* A frame of 30 batches (390 samplers) is past the budget: it records on, in the caller's command buffer. */
    embi_gpu_counters_reset();
    embi_frame *f = embi_frame_begin(r.k.r, ALT_W, ALT_H, 1.0f);
    alt_scene(f, 0, 30);
    embi_frame_end_rec(f, &host, r.tex, true, ALT_CLEAR);
    embi_gpu_counters c;
    embi_gpu_counters_get(&c);
    EMB_CHECK_EQ_INT(c.cmds, 0);
    EMB_CHECK_EQ_INT(c.render_passes, 1); /* one pass, not split */
    EMB_CHECK(embi_rec_cmd(&host) == cmd);
    embi_rec_finish(&host); /* nothing: the command buffer is the caller's */
    embi_gpu_counters_get(&c);
    EMB_CHECK_EQ_INT(c.cmds, 0);
    SDL_SubmitGPUCommandBuffer(cmd);
    embi_rec_test_budget(0, 0);
    uint8_t *got = rig_read(&r, r.tex, ALT_W, ALT_H);
    EMB_REQUIRE(got != nullptr);
    /* The same 30 prims in a command buffer of their own and no budget in the way. */
    SDL_GPUTexture *ref_tex = layer_rig_target(&r.k, ALT_W, ALT_H);
    f = embi_frame_begin(r.k.r, ALT_W, ALT_H, 1.0f);
    alt_scene(f, 0, 30);
    end_in_own_cmd(&r, f, ref_tex, true, ALT_CLEAR);
    uint8_t *want = rig_read(&r, ref_tex, ALT_W, ALT_H);
    EMB_REQUIRE(want != nullptr);
    EMB_CHECK(SDL_memcmp(got, want, (size_t)ALT_W * ALT_H * 4u) == 0);
    SDL_free(got);
    SDL_free(want);
    SDL_ReleaseGPUTexture(r.k.dev, ref_tex);
    rig_close(&r);
}

EMB_RENDER_TEST_MAIN()
