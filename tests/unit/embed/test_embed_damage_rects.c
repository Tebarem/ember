/*
 * A draw over several damage rects (embed/gfx.c, embi_frame_region_rects of the renderer): rects that cover little of their
 * bounding box are drawn one by one, with a scissor each in the one pass, so the pixels between them are not touched; a denser
 * list, one with more rects than the renderer takes, and overlapping rects are drawn over their bounding box. Each test draws
 * a page twice into two views of the same page: the reference over the whole view, and the other, whose texture was painted
 * blue first, over the rects. The pixels inside the rects must equal the reference, and those outside must still be blue (a
 * dense draw repaints the pixels between its rects, which then equal the reference). The draw statistics give the number of
 * draw calls. Without a GPU device the tests skip.
 */
#include "emb_test.h"

#include "embed/doc.h"
#include "embed/embed_int.h"
#include "embed/gfx.h"
#include "gpu/gpu.h"
#include "gpu/render.h"
#include "paint/damage.h"

#include <ember/ember_script.h>

#include <stddef.h>
#include <string.h>

#include <SDL3/SDL_gpu.h>
#include <SDL3/SDL_init.h>
#include <SDL3/SDL_stdinc.h>

#define VW 240
#define VH 160
#define WHITE_CANVAS 0xFFFFFFFFu /* the canvas color of the page */

typedef struct host {
    embi_gpu *g;
    SDL_GPUDevice *dev;
    emb_runtime *rt;
    emb_view *v;
} host;

/* Blocks of colors over the view, a text, a bordered and a rounded box, a gradient, a half-transparent group. */
#define PAGE                                                                                                           \
    "<!doctype html><body style=\"margin:0;background:#fff;font:14px sans-serif\">"                                  \
    "<div style=\"position:absolute;left:10px;top:10px;width:40px;height:30px;background:#c00\"></div>"              \
    "<div style=\"position:absolute;left:180px;top:110px;width:40px;height:30px;background:#0a0\">hi</div>"          \
    "<div style=\"position:absolute;left:90px;top:60px;width:50px;height:30px;border:3px solid #04c;"                \
    "border-radius:8px;background:linear-gradient(90deg,#fa0,#a0f)\"></div>"                                        \
    "<div style=\"position:absolute;left:10px;top:110px;width:50px;height:30px;opacity:.5;background:#000\">"       \
    "<div style=\"position:absolute;left:10px;top:5px;width:20px;height:20px;background:#f0f\"></div></div>"        \
    "<div style=\"position:absolute;left:180px;top:10px;color:#123\">text</div></body>"

static bool host_open(host *h, bool retained)
{
    memset(h, 0, sizeof *h);
    h->g = embi_gpu_create(nullptr, false);
    if (h->g == nullptr) {
        emb_test_cur_skip = "no GPU device";
        return false;
    }
    h->dev = embi_gpu_device(h->g);
    h->rt = emb_runtime_create(nullptr);
    if (h->rt == nullptr) {
        return false;
    }
    emb_view_desc d;
    memset(&d, 0, sizeof d);
    d.size = sizeof d;
    d.mode = EMB_VIEW_OFFSCREEN;
    d.width = VW;
    d.height = VH;
    d.scale = 1.0f;
    d.device = h->dev;
    h->v = emb_view_create(h->rt, &d);
    if (h->v == nullptr || !emb_view_load_html(h->v, PAGE, strlen(PAGE), "http://127.0.0.1/page.html")) {
        return false;
    }
    embi_gfx_set_retained(h->v->gfx, retained, false);
    return true;
}

static void host_close(host *h)
{
    if (h->v != nullptr) {
        emb_view_destroy(h->v);
    }
    if (h->rt != nullptr) {
        emb_runtime_destroy(h->rt);
    }
    if (h->g != nullptr) {
        embi_gpu_destroy(h->g);
    }
}

static void submit_wait(host *h, SDL_GPUCommandBuffer *cmd)
{
    SDL_GPUFence *fence = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
    if (fence != nullptr) {
        SDL_WaitForGPUFences(h->dev, true, &fence, 1);
        SDL_ReleaseGPUFence(h->dev, fence);
    }
}

static void render_now(host *h)
{
    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(h->dev);
    EMB_REQUIRE(cmd != nullptr);
    (void)emb_view_render(h->v, cmd);
    submit_wait(h, cmd);
}

/* A draw of the view's list over dm (nullptr: the whole view). */
static embi_gfx_stats draw_over(host *h, const embi_damage *dm)
{
    embi_gfx_stats gs;
    memset(&gs, 0, sizeof gs);
    emb_view *v = h->v;
    embi_gfx_target t;
    memset(&t, 0, sizeof t);
    t.tex = v->tex;
    t.w = v->dev_w;
    t.h = v->dev_h;
    t.scale = v->scale;
    t.clear_rgba = WHITE_CANVAS;
    embi_damage full;
    embi_damage_init(&full);
    if (dm == nullptr) {
        embi_damage_set_full(&full, v->dev_w, v->dev_h, 1);
        dm = &full;
    }
    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(h->dev);
    if (cmd != nullptr) {
        embi_rec rec;
        embi_rec_host(&rec, h->dev, cmd);
        EMB_CHECK(embi_gfx_draw(v->gfx, &rec, &t, &v->dl[v->cur], dm, embi_doc_group_mode, &gs));
        submit_wait(h, cmd);
    }
    embi_damage_free(&full);
    return gs;
}

/* Paints the view's texture blue (a color the page has nowhere), so that what a draw leaves alone shows. */
static void paint_blue(host *h)
{
    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(h->dev);
    EMB_REQUIRE(cmd != nullptr);
    SDL_GPUColorTargetInfo ct;
    memset(&ct, 0, sizeof ct);
    ct.texture = h->v->tex;
    ct.clear_color = (SDL_FColor){0.0f, 0.0f, 1.0f, 1.0f};
    ct.load_op = SDL_GPU_LOADOP_CLEAR;
    ct.store_op = SDL_GPU_STOREOP_STORE;
    SDL_GPURenderPass *pass = SDL_BeginGPURenderPass(cmd, &ct, 1, nullptr);
    EMB_REQUIRE(pass != nullptr);
    SDL_EndGPURenderPass(pass);
    submit_wait(h, cmd);
}

static uint8_t *readback(host *h)
{
    const uint32_t w = h->v->dev_w, hh = h->v->dev_h;
    const size_t bytes = (size_t)w * hh * 4u;
    SDL_GPUTransferBufferCreateInfo tbci;
    memset(&tbci, 0, sizeof tbci);
    tbci.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD;
    tbci.size = (Uint32)bytes;
    SDL_GPUTransferBuffer *tb = SDL_CreateGPUTransferBuffer(h->dev, &tbci);
    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(h->dev);
    uint8_t *out = nullptr;
    if (tb == nullptr || cmd == nullptr) {
        if (tb != nullptr) {
            SDL_ReleaseGPUTransferBuffer(h->dev, tb);
        }
        return nullptr;
    }
    SDL_GPUCopyPass *cp = SDL_BeginGPUCopyPass(cmd);
    SDL_GPUTextureRegion region;
    memset(&region, 0, sizeof region);
    region.texture = emb_view_texture(h->v);
    region.w = w;
    region.h = hh;
    region.d = 1;
    SDL_GPUTextureTransferInfo info;
    memset(&info, 0, sizeof info);
    info.transfer_buffer = tb;
    info.pixels_per_row = w;
    info.rows_per_layer = hh;
    SDL_DownloadFromGPUTexture(cp, &region, &info);
    SDL_EndGPUCopyPass(cp);
    submit_wait(h, cmd);
    void *mapped = SDL_MapGPUTransferBuffer(h->dev, tb, false);
    if (mapped != nullptr) {
        out = SDL_malloc(bytes);
        SDL_memcpy(out, mapped, bytes);
        SDL_UnmapGPUTransferBuffer(h->dev, tb);
    }
    SDL_ReleaseGPUTransferBuffer(h->dev, tb);
    return out;
}

/* A damage of the rects r (x0, y0, x1, y1 device px, scale 1). */
static void damage_of(embi_damage *dm, const int32_t (*r)[4], uint32_t n)
{
    embi_damage_init(dm);
    float pr[16][4];
    for (uint32_t i = 0; i < n; i++) {
        for (int k = 0; k < 4; k++) {
            pr[i][k] = (float)r[i][k];
        }
    }
    embi_damage_set_page_rects(dm, pr, n, 1.0f, VW, VH);
}

/* A damage of exactly these rects, as given: not merged (embi_damage_set_page_rects joins neighbors and overlaps). */
static void damage_raw(embi_damage *dm, const int32_t (*r)[4], uint32_t n)
{
    embi_damage_init(dm);
    dm->any = true;
    for (uint32_t i = 0; i < n; i++) {
        const embi_drect q = {r[i][0], r[i][1], r[i][2], r[i][3]};
        embi_vec_push(&dm->rects, q);
        dm->area += (uint64_t)(q.x1 - q.x0) * (uint64_t)(q.y1 - q.y0);
    }
}

static bool in_rects(const embi_damage *dm, int32_t x, int32_t y)
{
    for (uint32_t i = 0; i < dm->rects.len; i++) {
        const embi_drect *q = &dm->rects.data[i];
        if (x >= q->x0 && x < q->x1 && y >= q->y0 && y < q->y1) {
            return true;
        }
    }
    return false;
}

/* The two views show the same page. The view `got` is drawn over the rects, the reference `want` over everything. */
typedef struct outcome {
    embi_gfx_stats ref, got;
    uint32_t outside_differs; /* pixels outside the damage that are not what the view showed before */
    uint32_t inside_differs;  /* pixels inside the damage that differ from the reference */
    uint32_t between_changed; /* pixels inside the bounding box and outside the rects that were repainted (the blue canvas) */
    uint32_t rects;           /* the damage's rects after the merging of the damage */
} outcome;

static outcome run(bool retained, const int32_t (*r)[4], uint32_t n, bool raw)
{
    outcome o;
    memset(&o, 0, sizeof o);
    host a, b;
    const bool oa = host_open(&a, retained);
    const bool ob = oa && host_open(&b, retained);
    if (!oa || !ob) {
        host_close(&a);
        if (oa) {
            host_close(&b);
        }
        return o;
    }
    render_now(&a);
    render_now(&b);
    paint_blue(&a);
    uint8_t *before = readback(&a);
    o.ref = draw_over(&b, nullptr);
    uint8_t *want = readback(&b);
    embi_damage dm;
    if (raw) {
        damage_raw(&dm, r, n);
    } else {
        damage_of(&dm, r, n);
    }
    o.rects = dm.rects.len;
    o.got = draw_over(&a, &dm);
    uint8_t *got = readback(&a);
    EMB_CHECK(before != nullptr && want != nullptr && got != nullptr);
    if (before != nullptr && want != nullptr && got != nullptr) {
        int32_t bb[4] = {VW, VH, 0, 0};
        for (uint32_t i = 0; i < dm.rects.len; i++) {
            const embi_drect *q = &dm.rects.data[i];
            bb[0] = SDL_min(bb[0], q->x0);
            bb[1] = SDL_min(bb[1], q->y0);
            bb[2] = SDL_max(bb[2], q->x1);
            bb[3] = SDL_max(bb[3], q->y1);
        }
        for (int32_t y = 0; y < VH; y++) {
            for (int32_t x = 0; x < VW; x++) {
                const size_t i = ((size_t)y * VW + (size_t)x) * 4u;
                if (in_rects(&dm, x, y)) {
                    o.inside_differs += SDL_memcmp(got + i, want + i, 4) != 0;
                } else if (SDL_memcmp(got + i, before + i, 4) != 0) {
                    /* Not what was there: only a pixel of the bounding box the draw repainted (a dense list draws it all). */
                    if (x >= bb[0] && x < bb[2] && y >= bb[1] && y < bb[3] && SDL_memcmp(got + i, want + i, 4) == 0) {
                        o.between_changed++;
                    } else {
                        o.outside_differs++;
                    }
                }
            }
        }
    }
    SDL_free(before);
    SDL_free(want);
    SDL_free(got);
    embi_damage_free(&dm);
    host_close(&a);
    host_close(&b);
    return o;
}

/* Two small rects far apart, with a block of the page between them: drawn rect by rect. */
static void check_sparse(bool retained, const int32_t (*r)[4])
{
    const outcome o = run(retained, r, 2, false);
    if (emb_test_cur_skip != nullptr) {
        return; /* no GPU device */
    }
    EMB_CHECK_EQ_INT((int)o.rects, 2);
    EMB_CHECK_EQ_INT((int)o.inside_differs, 0);
    EMB_CHECK_EQ_INT((int)o.outside_differs, 0);
    EMB_CHECK_EQ_INT((int)o.between_changed, 0); /* the pixels between the rects are not drawn at all */
    EMB_CHECK(o.got.batches >= 1);
    EMB_CHECK_EQ_INT((int)o.got.draw_calls, (int)(2 * o.got.batches)); /* every batch once per rect */
}

EMB_TEST(sparse_rects_are_drawn_one_by_one_and_leave_the_pixels_between_them)
{
    static const int32_t R[2][4] = {{4, 4, 60, 50}, {170, 100, 236, 150}};
    check_sparse(false, R);
}

EMB_TEST(sparse_rects_of_a_retained_draw_equal_the_reference)
{
    /* Large enough for the draw to go through the retained scene. */
    static const int32_t R[2][4] = {{0, 0, 110, 70}, {130, 90, 240, 160}};
    check_sparse(true, R);
}

EMB_TEST(three_sparse_rects_cost_three_draws_per_batch)
{
    static const int32_t R[3][4] = {{4, 4, 60, 50}, {170, 100, 236, 150}, {170, 4, 236, 30}};
    const outcome o = run(false, R, 3, false);
    if (emb_test_cur_skip != nullptr) {
        return; /* no GPU device */
    }
    EMB_CHECK_EQ_INT((int)o.rects, 3);
    EMB_CHECK_EQ_INT((int)o.inside_differs, 0);
    EMB_CHECK_EQ_INT((int)o.outside_differs, 0);
    EMB_CHECK_EQ_INT((int)o.between_changed, 0);
    EMB_CHECK_EQ_INT((int)o.got.draw_calls, (int)(3 * o.got.batches));
}

EMB_TEST(sparse_rects_that_save_few_pixels_are_drawn_over_the_box)
{
    /* The rects leave out little of their box (under a quarter of the view): one draw per batch is cheaper than a draw per rect. */
    static const int32_t R[2][4] = {{4, 4, 20, 20}, {40, 30, 56, 46}};
    const outcome o = run(false, R, 2, true);
    if (emb_test_cur_skip != nullptr) {
        return; /* no GPU device */
    }
    EMB_CHECK_EQ_INT((int)o.inside_differs, 0);
    EMB_CHECK_EQ_INT((int)o.outside_differs, 0);
    EMB_CHECK_EQ_INT((int)o.got.draw_calls, (int)o.got.batches);
}

EMB_TEST(rects_that_cover_most_of_their_box_are_drawn_over_the_box)
{
    /* Two rects side by side with a 2 px gap: 98% of the box. */
    static const int32_t R[2][4] = {{4, 4, 100, 100}, {102, 4, 200, 100}};
    const outcome o = run(false, R, 2, true);
    if (emb_test_cur_skip != nullptr) {
        return; /* no GPU device */
    }
    EMB_CHECK_EQ_INT((int)o.rects, 2);
    EMB_CHECK_EQ_INT((int)o.inside_differs, 0);
    EMB_CHECK_EQ_INT((int)o.outside_differs, 0);
    EMB_CHECK_EQ_INT((int)o.got.draw_calls, (int)o.got.batches); /* one draw per batch */
    EMB_CHECK(o.between_changed > 0);                            /* the gap is repainted with the rest of the box */
}

EMB_TEST(more_rects_than_the_renderer_takes_are_drawn_over_the_box)
{
    int32_t r[12][4];
    for (int i = 0; i < 12; i++) {
        r[i][0] = 2 + (i % 6) * 38;
        r[i][1] = 2 + (i / 6) * 70;
        r[i][2] = r[i][0] + 6;
        r[i][3] = r[i][1] + 6;
    }
    const outcome o = run(false, r, 12, true);
    if (emb_test_cur_skip != nullptr) {
        return; /* no GPU device */
    }
    EMB_CHECK_EQ_INT((int)o.rects, 12);
    EMB_CHECK_EQ_INT((int)o.inside_differs, 0);
    EMB_CHECK_EQ_INT((int)o.outside_differs, 0);
    EMB_CHECK_EQ_INT((int)o.got.draw_calls, (int)o.got.batches);
}

EMB_TEST(overlapping_rects_are_joined_and_not_drawn_twice)
{
    /* Two rects that overlap over the half-transparent block, and a third far away (so the draw goes rect by rect): drawn
     * separately, the block would be blended twice. The two are joined: two rects, two draws per batch. */
    static const int32_t R[3][4] = {{0, 100, 80, 150}, {40, 120, 120, 160}, {200, 2, 236, 30}};
    const outcome o = run(false, R, 3, true);
    if (emb_test_cur_skip != nullptr) {
        return; /* no GPU device */
    }
    EMB_CHECK_EQ_INT((int)o.inside_differs, 0);
    EMB_CHECK_EQ_INT((int)o.outside_differs, 0);
    EMB_CHECK_EQ_INT((int)o.got.draw_calls, (int)(2 * o.got.batches));
}

int main(void)
{
    (void)SDL_SetEnvironmentVariable(SDL_GetEnvironment(), "SDL_VIDEO_DRIVER", "offscreen", false);
    const bool video = SDL_Init(SDL_INIT_VIDEO);
    const int rc = emb_test_run_all();
    if (video) {
        SDL_Quit();
    }
    return rc;
}
