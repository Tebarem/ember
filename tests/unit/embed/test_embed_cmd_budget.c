/*
 * Offscreen views on a device whose command buffers hold a limited number of descriptors (Direct3D 12), or with a budget made
 * by embi_rec_test_budget so that every backend takes the same paths. Pages with hundreds of filters, masks, blend modes and
 * LCD text layers render within the budget on command buffers of Ember's own (emb_view_stats: command_buffers,
 * pipeline_binds, sampler_descriptors_peak), and their pictures equal the pictures of another split of the same frame. Two
 * heavy views share one caller command buffer. emb_view_render_to copies the view's rectangle into a texture of the host's
 * in the order of the host's command buffer: a clear recorded before it stays under the picture, the pixels around the
 * rectangle keep it, a call that changed nothing copies nothing, a resize remakes the backing texture. Without a GPU
 * device the tests skip.
 */
#include "emb_test.h"

#include "embed/embed_int.h"
#include "gpu/gpu.h"
#include "gpu/rec.h"

#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include <SDL3/SDL_gpu.h>
#include <SDL3/SDL_init.h>
#include <SDL3/SDL_stdinc.h>

#define SCREEN_W 1000u
#define SCREEN_H 800u

/* The budget of a run: the device's own, or a small one that splits every frame at other places than the device's. */
typedef enum { BUDGET_DEVICE, BUDGET_SMALL, BUDGET_HUGE } budget_kind;

#define SMALL_SAMPLERS 64u
#define SMALL_VIEWS 256u

static void set_budget(budget_kind k)
{
    switch (k) {
    case BUDGET_DEVICE:
        embi_rec_test_budget(0, 0);
        break;
    case BUDGET_SMALL:
        embi_rec_test_budget(SMALL_SAMPLERS, SMALL_VIEWS);
        break;
    case BUDGET_HUGE:
        embi_rec_test_budget(1u << 24, 1u << 24); /* a budget no frame reaches: one command buffer, never split */
        break;
    }
}

typedef struct host {
    embi_gpu *g;
    SDL_GPUDevice *dev;
    emb_runtime *rt;
} host;

static bool host_open(host *h)
{
    embi_rec_test_budget(0, 0); /* a test that returned early may have left a budget set */
    memset(h, 0, sizeof *h);
    h->g = embi_gpu_create(nullptr, false);
    if (h->g == nullptr) {
        emb_test_cur_skip = "no GPU device";
        return false;
    }
    h->dev = embi_gpu_device(h->g);
    h->rt = emb_runtime_create(nullptr);
    return h->rt != nullptr;
}

static void host_close(host *h)
{
    if (h->rt != nullptr) {
        emb_runtime_destroy(h->rt);
    }
    if (h->g != nullptr) {
        embi_gpu_destroy(h->g);
    }
    embi_rec_test_budget(0, 0);
}

static void submit_wait(SDL_GPUDevice *dev, SDL_GPUCommandBuffer *cmd)
{
    SDL_GPUFence *fence = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
    if (fence != nullptr) {
        SDL_WaitForGPUFences(dev, true, &fence, 1);
        SDL_ReleaseGPUFence(dev, fence);
    }
}

static emb_view *open_view(host *h, uint32_t w, uint32_t h_px, uint32_t flags, emb_text_aa aa)
{
    emb_view_desc d;
    memset(&d, 0, sizeof d);
    d.size = sizeof d;
    d.mode = EMB_VIEW_OFFSCREEN;
    d.width = w;
    d.height = h_px;
    d.scale = 1.0f;
    d.device = h->dev;
    d.flags = flags;
    d.text_aa = aa;
    return emb_view_create(h->rt, &d);
}

static uint8_t *readback(SDL_GPUDevice *dev, SDL_GPUTexture *tex, uint32_t w, uint32_t h)
{
    const size_t bytes = (size_t)w * h * 4u;
    SDL_GPUTransferBufferCreateInfo tbci;
    memset(&tbci, 0, sizeof tbci);
    tbci.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD;
    tbci.size = (Uint32)bytes;
    SDL_GPUTransferBuffer *tb = SDL_CreateGPUTransferBuffer(dev, &tbci);
    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(dev);
    uint8_t *out = nullptr;
    if (tb == nullptr || cmd == nullptr) {
        if (tb != nullptr) {
            SDL_ReleaseGPUTransferBuffer(dev, tb);
        }
        return nullptr;
    }
    SDL_GPUCopyPass *cp = SDL_BeginGPUCopyPass(cmd);
    SDL_GPUTextureRegion region;
    memset(&region, 0, sizeof region);
    region.texture = tex;
    region.w = w;
    region.h = h;
    region.d = 1;
    SDL_GPUTextureTransferInfo info;
    memset(&info, 0, sizeof info);
    info.transfer_buffer = tb;
    info.pixels_per_row = w;
    info.rows_per_layer = h;
    SDL_DownloadFromGPUTexture(cp, &region, &info);
    SDL_EndGPUCopyPass(cp);
    SDL_GPUFence *fence = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
    if (fence != nullptr) {
        SDL_WaitForGPUFences(dev, true, &fence, 1);
        SDL_ReleaseGPUFence(dev, fence);
        void *mapped = SDL_MapGPUTransferBuffer(dev, tb, false);
        if (mapped != nullptr) {
            out = SDL_malloc(bytes);
            SDL_memcpy(out, mapped, bytes);
            SDL_UnmapGPUTransferBuffer(dev, tb);
        }
    }
    SDL_ReleaseGPUTransferBuffer(dev, tb);
    return out;
}

static emb_view_stats stats_of(emb_view *v)
{
    emb_view_stats st;
    memset(&st, 0, sizeof st);
    st.size = sizeof st;
    emb_view_stats_get(v, &st);
    return st;
}

/* ------------------------------------------------------------------ the pages */

typedef enum { PAGE_BLUR, PAGE_MASK, PAGE_BLEND, PAGE_LCD } page_kind;

static const char *const k_page_name[] = {"blurtext", "masktext", "blendtext", "lcd"};

/* A flex row of n boxes with a line of text each: filter: blur, mask-image, mix-blend-mode, or (the LCD page) a z-index layer
 * with LCD text. The boxes of the first three are 36 x 18 px with a 2 px margin: 25 to a row of the 1000 px view. The LCD ones
 * are 40 x 20 px. */
static char *make_page(page_kind kind, uint32_t n)
{
    static const char *const head[] = {
        "<!doctype html><html><head><style>body{margin:0;background:#fff;font:14px sans-serif}.f{display:flex;flex-wrap:wrap}"
        ".g{filter:blur(0.5px);width:36px;height:18px;margin:2px;background:#fdd}</style></head><body><div class=f>",
        "<!doctype html><html><head><style>body{margin:0;background:#fff;font:14px sans-serif}.f{display:flex;flex-wrap:wrap}"
        ".g{-webkit-mask-image:linear-gradient(#000,transparent);mask-image:linear-gradient(#000,rgba(0,0,0,.5));width:36px;"
        "height:18px;margin:2px;background:#fdd}</style></head><body><div class=f>",
        "<!doctype html><html><head><style>body{margin:0;background:#fff;font:14px sans-serif}.f{display:flex;flex-wrap:wrap;"
        "background:#8a8}.g{mix-blend-mode:multiply;width:36px;height:18px;margin:2px;background:#c99}</style></head><body>"
        "<div class=f>",
        "<!doctype html><html><head><style>body{margin:0;background:#fff;font:14px sans-serif}.f{display:flex;flex-wrap:wrap}"
        ".i{position:relative;z-index:1;width:40px;height:20px}</style></head><body><div class=f>",
    };
    const size_t cap = 256u + (size_t)n * 40u;
    char *p = SDL_malloc(cap);
    size_t len = (size_t)SDL_snprintf(p, cap, "%s", head[kind]);
    for (uint32_t i = 0; i < n; i++) {
        len += (size_t)SDL_snprintf(p + len, cap - len, kind == PAGE_LCD ? "<div class=i>t%u</div>" : "<div class=g>a%u</div>", i);
    }
    SDL_snprintf(p + len, cap - len, "</div></body></html>");
    return p;
}

static void box_origin(page_kind kind, uint32_t i, uint32_t *x, uint32_t *y)
{
    if (kind == PAGE_LCD) {
        *x = 40u * (i % 25u);
        *y = 20u * (i / 25u);
    } else {
        *x = 2u + 40u * (i % 25u);
        *y = 2u + 22u * (i / 25u);
    }
}

static const uint8_t *px_at(const uint8_t *pic, uint32_t x, uint32_t y)
{
    return pic + ((size_t)y * SCREEN_W + x) * 4u;
}

static bool near_px(const uint8_t *p, int r, int g, int b, int tol)
{
    return SDL_abs((int)p[0] - r) <= tol && SDL_abs((int)p[1] - g) <= tol && SDL_abs((int)p[2] - b) <= tol && p[3] == 255;
}

/* The pixel to the right of the text in box i has the color the box gives it, or (the LCD page) the box holds dark text. */
static bool box_ok(page_kind kind, const uint8_t *pic, uint32_t i)
{
    uint32_t x, y;
    box_origin(kind, i, &x, &y);
    switch (kind) {
    case PAGE_BLUR:
        return near_px(px_at(pic, x + 33, y + 9), 255, 221, 221, 10);
    case PAGE_MASK:
        /* the mask fades from opaque (top) to half (bottom): the box color over white, at 0.5 .. 1 */
        return near_px(px_at(pic, x + 33, y + 9), 255, 230, 230, 14);
    case PAGE_BLEND:
        /* multiply: #8a8 times #c99 */
        return near_px(px_at(pic, x + 33, y + 9), 109, 102, 82, 8);
    case PAGE_LCD:
        for (uint32_t r = 0; r < 20; r++) {
            for (uint32_t c = 0; c < 40; c++) {
                const uint8_t *p = px_at(pic, x + c, y + r);
                if (p[0] < 110 || p[1] < 110 || p[2] < 110) {
                    return true;
                }
            }
        }
        return false;
    }
    return false;
}

/* ------------------------------------------------------------------ one frame of a page */

typedef struct shot {
    uint8_t *pic; /* SCREEN_W x SCREEN_H RGBA, SDL_free */
    emb_view_stats st;
    bool changed;
} shot;

/* Renders a page into a fresh view (own runtime state: caches start empty) with a caller's command buffer and reads it back.
 * With extra, a second view of the same page is rendered into the same command buffer first. */
static bool render_page(host *h, page_kind kind, uint32_t n, budget_kind b, shot *out)
{
    set_budget(b);
    char *html = make_page(kind, n);
    emb_view *v = open_view(h, SCREEN_W, SCREEN_H, 0, kind == PAGE_LCD ? EMB_TEXT_AA_LCD_RGB : EMB_TEXT_AA_GRAY);
    bool ok = v != nullptr && emb_view_load_html(v, html, strlen(html), "http://127.0.0.1/page.html");
    SDL_free(html);
    memset(out, 0, sizeof *out);
    if (ok) {
        SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(h->dev);
        ok = cmd != nullptr;
        if (ok) {
            out->changed = emb_view_render(v, cmd);
            submit_wait(h->dev, cmd);
            out->st = stats_of(v);
            out->pic = readback(h->dev, emb_view_texture(v), SCREEN_W, SCREEN_H);
            ok = out->pic != nullptr;
        }
    }
    emb_view_destroy(v);
    return ok;
}

static uint32_t device_budget_samplers(host *h)
{
    set_budget(BUDGET_DEVICE);
    uint32_t s = 0, v = 0;
    return embi_gpu_cmd_budget(h->dev, &s, &v) ? s : 0;
}

static size_t pic_diff(const uint8_t *a, const uint8_t *b, size_t px)
{
    size_t bad = 0;
    for (size_t i = 0; i < px; i++) {
        bad += memcmp(a + i * 4u, b + i * 4u, 4) != 0 ? 1u : 0u;
    }
    return bad;
}

/* True when a budget can be set on the device (not with -DEMBI_D3D12_HEAP_GUARD=0). The tests that count command buffers
 * need one, and so do the tests of the heavy pages: without one such a page is recorded into one command buffer, which on
 * Direct3D 12 is the very device loss these tests are about. */
static bool budget_settable(host *h)
{
    set_budget(BUDGET_SMALL);
    uint32_t s = 0, v = 0;
    const bool ok = embi_gpu_cmd_budget(h->dev, &s, &v);
    set_budget(BUDGET_DEVICE);
    return ok;
}

/* The heavy pages: each renders; the descriptors one command buffer needed stay within the budget; the frames of the effect
 * pages are split over more than one command buffer; the picture has the expected pixels in the first, a middle and the last
 * box, and is the picture the other budget makes of it. */
static void heavy_page(page_kind kind, uint32_t n)
{
    host h;
    if (!host_open(&h)) {
        host_close(&h);
        return;
    }
    if (!budget_settable(&h)) {
        host_close(&h);
        EMB_SKIP("no descriptor budget on this device");
    }
    const uint32_t dev_budget = device_budget_samplers(&h);
    shot a, c;
    EMB_REQUIRE(render_page(&h, kind, n, BUDGET_DEVICE, &a));
    EMB_REQUIRE(render_page(&h, kind, n, BUDGET_SMALL, &c));
    SDL_Log("%s%u: device budget: %u command buffers, %u pipeline binds, %u sampler descriptors at most in one; small budget: "
            "%u command buffers, %u pipeline binds, %u at most in one",
            k_page_name[kind], n, a.st.command_buffers, a.st.pipeline_binds, a.st.sampler_descriptors_peak,
            c.st.command_buffers, c.st.pipeline_binds, c.st.sampler_descriptors_peak);
    EMB_CHECK(a.changed && c.changed);
    const uint32_t picks[3] = {0, n / 2, n - 1};
    for (int k = 0; k < 3; k++) {
        EMB_CHECK(box_ok(kind, a.pic, picks[k]));
        EMB_CHECK(box_ok(kind, c.pic, picks[k]));
    }
    EMB_CHECK_EQ_INT((long long)pic_diff(a.pic, c.pic, (size_t)SCREEN_W * SCREEN_H), 0);
    EMB_CHECK(c.st.sampler_descriptors_peak <= SMALL_SAMPLERS);
    EMB_CHECK(c.st.command_buffers > 1 || kind == PAGE_LCD); /* the LCD page is a handful of binds: it fits one */
    EMB_CHECK(c.st.pipeline_binds > 0);
    if (dev_budget != 0) {
        EMB_CHECK(a.st.sampler_descriptors_peak <= dev_budget);
        if (kind != PAGE_LCD) {
            EMB_CHECK(a.st.command_buffers > 1);
        }
    } else {
        EMB_CHECK_EQ_INT(a.st.command_buffers, 0); /* no budget: the caller's command buffer only */
        /* The picture of the frame in one command buffer is the one of the split frame. */
    }
    SDL_free(a.pic);
    SDL_free(c.pic);
    host_close(&h);
}

EMB_TEST(blurred_text_boxes_render_within_the_budget)
{
    heavy_page(PAGE_BLUR, 300);
}

EMB_TEST(masked_text_boxes_render_within_the_budget)
{
    heavy_page(PAGE_MASK, 300);
}

EMB_TEST(blended_text_boxes_render_within_the_budget)
{
    heavy_page(PAGE_BLEND, 300);
}

EMB_TEST(lcd_text_layers_render_within_the_budget)
{
    heavy_page(PAGE_LCD, 200);
}

/* A page small enough for one command buffer on any device: the budget off (the caller's command buffer), a budget no frame
 * reaches (one command buffer of Ember's own) and the small one give the same picture. */
EMB_TEST(a_small_page_is_the_same_picture_with_every_budget)
{
    host h;
    if (!host_open(&h)) {
        host_close(&h);
        return;
    }
    if (!budget_settable(&h)) {
        host_close(&h);
        EMB_SKIP("no descriptor budget on this device");
    }
    for (int kind = PAGE_BLUR; kind <= PAGE_LCD; kind++) {
        shot a, b, c;
        EMB_REQUIRE(render_page(&h, (page_kind)kind, 30, BUDGET_DEVICE, &a));
        EMB_REQUIRE(render_page(&h, (page_kind)kind, 30, BUDGET_HUGE, &b));
        EMB_REQUIRE(render_page(&h, (page_kind)kind, 30, BUDGET_SMALL, &c));
        EMB_CHECK(box_ok((page_kind)kind, a.pic, 29));
        EMB_CHECK_EQ_INT((long long)pic_diff(a.pic, b.pic, (size_t)SCREEN_W * SCREEN_H), 0);
        EMB_CHECK_EQ_INT((long long)pic_diff(a.pic, c.pic, (size_t)SCREEN_W * SCREEN_H), 0);
        EMB_CHECK_EQ_INT(b.st.command_buffers, 1); /* one of Ember's own, whatever the device */
        EMB_CHECK(c.st.command_buffers > 1 || kind == PAGE_LCD);
        SDL_free(a.pic);
        SDL_free(b.pic);
        SDL_free(c.pic);
    }
    host_close(&h);
}

/* ------------------------------------------------------------------ two heavy views, one command buffer */

static void two_views(budget_kind b)
{
    host h;
    if (!host_open(&h)) {
        host_close(&h);
        return;
    }
    if (!budget_settable(&h)) {
        host_close(&h);
        EMB_SKIP("no descriptor budget on this device");
    }
    shot solo1, solo2;
    EMB_REQUIRE(render_page(&h, PAGE_BLUR, 300, b, &solo1));
    EMB_REQUIRE(render_page(&h, PAGE_MASK, 300, b, &solo2));
    set_budget(b);
    char *p1 = make_page(PAGE_BLUR, 300);
    char *p2 = make_page(PAGE_MASK, 300);
    emb_view *v1 = open_view(&h, SCREEN_W, SCREEN_H, 0, EMB_TEXT_AA_GRAY);
    emb_view *v2 = open_view(&h, SCREEN_W, SCREEN_H, 0, EMB_TEXT_AA_GRAY);
    EMB_REQUIRE(v1 != nullptr && v2 != nullptr);
    EMB_CHECK(emb_view_load_html(v1, p1, strlen(p1), "http://127.0.0.1/a.html"));
    EMB_CHECK(emb_view_load_html(v2, p2, strlen(p2), "http://127.0.0.1/b.html"));
    SDL_free(p1);
    SDL_free(p2);
    /* One command buffer of the caller for both: with a budget it receives nothing, without one both frames. */
    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(h.dev);
    EMB_REQUIRE(cmd != nullptr);
    EMB_CHECK(emb_view_render(v1, cmd));
    EMB_CHECK(emb_view_render(v2, cmd));
    submit_wait(h.dev, cmd);
    uint8_t *r1 = readback(h.dev, emb_view_texture(v1), SCREEN_W, SCREEN_H);
    uint8_t *r2 = readback(h.dev, emb_view_texture(v2), SCREEN_W, SCREEN_H);
    EMB_REQUIRE(r1 != nullptr && r2 != nullptr);
    EMB_CHECK_EQ_INT((long long)pic_diff(r1, solo1.pic, (size_t)SCREEN_W * SCREEN_H), 0);
    EMB_CHECK_EQ_INT((long long)pic_diff(r2, solo2.pic, (size_t)SCREEN_W * SCREEN_H), 0);
    EMB_CHECK(box_ok(PAGE_BLUR, r1, 299));
    EMB_CHECK(box_ok(PAGE_MASK, r2, 299));
    SDL_free(r1);
    SDL_free(r2);
    SDL_free(solo1.pic);
    SDL_free(solo2.pic);
    emb_view_destroy(v1);
    emb_view_destroy(v2);
    host_close(&h);
}

EMB_TEST(two_heavy_views_share_one_caller_command_buffer)
{
    two_views(BUDGET_DEVICE);
}

EMB_TEST(two_heavy_views_share_one_caller_command_buffer_with_a_small_budget)
{
    two_views(BUDGET_SMALL);
}

/* ------------------------------------------------------------------ emb_view_render_to into an atlas */

#define ATLAS_W 300u
#define ATLAS_H 200u
#define VIEW_W 100u
#define VIEW_H 80u
#define SENTINEL 0x80u, 0x40u, 0xC0u, 0xFFu

#define PAGE_HEAD "<!doctype html><title>R</title><style>body{margin:0;background:#fff}"
#define PAGE_BOX(COLOR)                                                                                                \
    ".box{position:absolute;left:10px;top:8px;width:56px;height:30px;background:" COLOR                                 \
    ";border:3px solid #000;border-radius:6px}"
#define PAGE_TEXT ".t{position:absolute;left:6px;top:52px;font:14px sans-serif;color:#222}</style>"                    \
    "<div class=box id=box></div><div class=t>Render me</div>"
static const char k_page_red[] = PAGE_HEAD PAGE_BOX("#e53935") PAGE_TEXT;
static const char k_page_blue[] = PAGE_HEAD PAGE_BOX("#1e88e5") PAGE_TEXT;

static SDL_GPUTexture *make_atlas(SDL_GPUDevice *dev)
{
    SDL_GPUTextureCreateInfo ci;
    memset(&ci, 0, sizeof ci);
    ci.type = SDL_GPU_TEXTURETYPE_2D;
    ci.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    ci.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
    ci.width = ATLAS_W;
    ci.height = ATLAS_H;
    ci.layer_count_or_depth = 1;
    ci.num_levels = 1;
    return SDL_CreateGPUTexture(dev, &ci);
}

/* Records a clear of the atlas to the sentinel color into cmd. */
static void clear_atlas(SDL_GPUCommandBuffer *cmd, SDL_GPUTexture *tex)
{
    SDL_GPUColorTargetInfo ci;
    memset(&ci, 0, sizeof ci);
    ci.texture = tex;
    const float s[4] = {(float)0x80 / 255.0f, (float)0x40 / 255.0f, (float)0xC0 / 255.0f, 1.0f};
    ci.clear_color = (SDL_FColor){s[0], s[1], s[2], s[3]};
    ci.load_op = SDL_GPU_LOADOP_CLEAR;
    ci.store_op = SDL_GPU_STOREOP_STORE;
    SDL_GPURenderPass *pass = SDL_BeginGPURenderPass(cmd, &ci, 1, nullptr);
    if (pass != nullptr) {
        SDL_EndGPURenderPass(pass);
    }
}

static bool render_to(emb_view *v, SDL_GPUCommandBuffer *cmd, SDL_GPUTexture *atlas, int32_t x, int32_t y, uint32_t flags)
{
    emb_render_target t;
    memset(&t, 0, sizeof t);
    t.size = sizeof t;
    t.texture = atlas;
    t.texture_w = ATLAS_W;
    t.texture_h = ATLAS_H;
    t.x = x;
    t.y = y;
    t.flags = flags;
    return emb_view_render_to(v, cmd, &t);
}

/* One command buffer of the caller: optionally a clear of the atlas first, then the call. Submitted and waited for. */
static bool render_to_now(host *h, emb_view *v, SDL_GPUTexture *atlas, bool clear, int32_t x, int32_t y, uint32_t flags)
{
    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(h->dev);
    if (cmd == nullptr) {
        return false;
    }
    if (clear) {
        clear_atlas(cmd, atlas);
    }
    const bool r = render_to(v, cmd, atlas, x, y, flags);
    submit_wait(h->dev, cmd);
    return r;
}

/* The pixels of the rectangle (x, y, w, h) of the atlas picture that differ from the w x h picture ref. */
static size_t rect_diff(const uint8_t *atlas, int32_t x, int32_t y, const uint8_t *ref, uint32_t w, uint32_t hh)
{
    size_t bad = 0;
    for (uint32_t r = 0; r < hh; r++) {
        const uint8_t *ra = atlas + (((size_t)((uint32_t)y + r) * ATLAS_W) + (size_t)x) * 4u;
        bad += (size_t)(memcmp(ra, ref + (size_t)r * w * 4u, (size_t)w * 4u) != 0 ? 1 : 0) * w;
    }
    return bad;
}

/* The pixels outside the rectangle (x, y, w, h) that are not the sentinel. */
static size_t outside_not_sentinel(const uint8_t *atlas, int32_t x, int32_t y, uint32_t w, uint32_t hh)
{
    static const uint8_t s[4] = {SENTINEL};
    size_t bad = 0;
    for (uint32_t r = 0; r < ATLAS_H; r++) {
        for (uint32_t c = 0; c < ATLAS_W; c++) {
            const bool inside = (int32_t)c >= x && (int32_t)c < x + (int32_t)w && (int32_t)r >= y && (int32_t)r < y + (int32_t)hh;
            if (!inside && memcmp(atlas + ((size_t)r * ATLAS_W + c) * 4u, s, 4) != 0) {
                bad++;
            }
        }
    }
    return bad;
}

static bool rect_is_sentinel(const uint8_t *atlas, int32_t x, int32_t y, uint32_t w, uint32_t hh)
{
    static const uint8_t s[4] = {SENTINEL};
    for (uint32_t r = 0; r < hh; r++) {
        for (uint32_t c = 0; c < w; c++) {
            if (memcmp(atlas + (((size_t)((uint32_t)y + r) * ATLAS_W) + (size_t)x + c) * 4u, s, 4) != 0) {
                return false;
            }
        }
    }
    return true;
}

static uint8_t *view_picture(host *h, const char *html, uint32_t w, uint32_t hh)
{
    emb_view *rv = open_view(h, w, hh, 0, EMB_TEXT_AA_GRAY);
    uint8_t *pic = nullptr;
    if (rv != nullptr && emb_view_load_html(rv, html, strlen(html), "http://127.0.0.1/ref.html")) {
        SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(h->dev);
        if (cmd != nullptr) {
            (void)emb_view_render(rv, cmd);
            submit_wait(h->dev, cmd);
            pic = readback(h->dev, emb_view_texture(rv), w, hh);
        }
    }
    emb_view_destroy(rv);
    return pic;
}

static void render_to_cases(budget_kind b, bool no_texture)
{
    host h;
    if (!host_open(&h)) {
        host_close(&h);
        return;
    }
    set_budget(b);
    uint32_t bs = 0, bv = 0;
    const bool limited = embi_gpu_cmd_budget(h.dev, &bs, &bv);
    uint8_t *ref_red = view_picture(&h, k_page_red, VIEW_W, VIEW_H);
    uint8_t *ref_blue = view_picture(&h, k_page_blue, VIEW_W, VIEW_H);
    EMB_REQUIRE(ref_red != nullptr && ref_blue != nullptr);
    SDL_GPUTexture *atlas = make_atlas(h.dev);
    emb_view *v = open_view(&h, VIEW_W, VIEW_H, no_texture ? EMB_VIEW_NO_TEXTURE : 0, EMB_TEXT_AA_GRAY);
    EMB_REQUIRE(atlas != nullptr && v != nullptr);
    EMB_CHECK(emb_view_load_html(v, k_page_red, sizeof k_page_red - 1, "http://127.0.0.1/a.html"));
    EMB_CHECK((emb_view_texture(v) == nullptr) == no_texture);

    /* 1. The clear is recorded before the call in the same command buffer: it stays under the picture and around it. */
    EMB_CHECK(render_to_now(&h, v, atlas, true, 20, 30, EMB_RENDER_PRESERVED));
    uint8_t *pic = readback(h.dev, atlas, ATLAS_W, ATLAS_H);
    EMB_REQUIRE(pic != nullptr);
    EMB_CHECK_EQ_INT((long long)rect_diff(pic, 20, 30, ref_red, VIEW_W, VIEW_H), 0);
    EMB_CHECK_EQ_INT((long long)outside_not_sentinel(pic, 20, 30, VIEW_W, VIEW_H), 0);
    SDL_free(pic);
    if (limited) {
        /* The frame went through command buffers of Ember's own; the caller's got the copy. */
        const emb_view_stats st = stats_of(v);
        EMB_CHECK(st.command_buffers >= 1);
        EMB_CHECK(st.copy_passes >= 1);
        EMB_CHECK_EQ_INT((no_texture ? 1 : 0), (v->bk_tex != nullptr ? 1 : 0));
        if (no_texture) {
            EMB_CHECK_EQ_INT(v->bk_w, VIEW_W);
            EMB_CHECK_EQ_INT(v->bk_h, VIEW_H);
        }
    }

    /* 2. Nothing changed and the rectangle is preserved: nothing is drawn and nothing is copied (the rectangle is cleared
     *    again by the caller to show it). */
    {
        SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(h.dev);
        EMB_REQUIRE(cmd != nullptr);
        clear_atlas(cmd, atlas);
        EMB_CHECK(!render_to(v, cmd, atlas, 20, 30, EMB_RENDER_PRESERVED));
        submit_wait(h.dev, cmd);
        pic = readback(h.dev, atlas, ATLAS_W, ATLAS_H);
        EMB_REQUIRE(pic != nullptr);
        EMB_CHECK(rect_is_sentinel(pic, 20, 30, VIEW_W, VIEW_H));
        SDL_free(pic);
        if (limited) {
            const emb_view_stats st = stats_of(v);
            EMB_CHECK_EQ_INT(st.command_buffers, 0);
            EMB_CHECK_EQ_INT(st.copy_passes, 0);
            EMB_CHECK_EQ_INT(st.render_passes, 0);
        }
    }

    /* 3. Without the flag the whole rectangle is drawn again, and so it holds the whole picture. */
    EMB_CHECK(render_to_now(&h, v, atlas, false, 20, 30, 0));
    pic = readback(h.dev, atlas, ATLAS_W, ATLAS_H);
    EMB_REQUIRE(pic != nullptr);
    EMB_CHECK_EQ_INT((long long)rect_diff(pic, 20, 30, ref_red, VIEW_W, VIEW_H), 0);
    SDL_free(pic);

    /* 4. A change under the flag. */
    EMB_CHECK(emb_view_load_html(v, k_page_blue, sizeof k_page_blue - 1, "http://127.0.0.1/a.html"));
    EMB_CHECK(render_to_now(&h, v, atlas, false, 20, 30, EMB_RENDER_PRESERVED));
    pic = readback(h.dev, atlas, ATLAS_W, ATLAS_H);
    EMB_REQUIRE(pic != nullptr);
    EMB_CHECK_EQ_INT((long long)rect_diff(pic, 20, 30, ref_blue, VIEW_W, VIEW_H), 0);
    SDL_free(pic);

    /* 5. The rectangle moves: the new one holds the whole picture, the old one is left as it was. */
    EMB_CHECK(render_to_now(&h, v, atlas, false, 150, 100, EMB_RENDER_PRESERVED));
    pic = readback(h.dev, atlas, ATLAS_W, ATLAS_H);
    EMB_REQUIRE(pic != nullptr);
    EMB_CHECK_EQ_INT((long long)rect_diff(pic, 150, 100, ref_blue, VIEW_W, VIEW_H), 0);
    EMB_CHECK_EQ_INT((long long)rect_diff(pic, 20, 30, ref_blue, VIEW_W, VIEW_H), 0);
    SDL_free(pic);

    /* 6. The view's own picture and the rectangle's in turn (a view with a texture). */
    if (!no_texture) {
        EMB_CHECK(emb_view_load_html(v, k_page_red, sizeof k_page_red - 1, "http://127.0.0.1/a.html"));
        SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(h.dev);
        EMB_REQUIRE(cmd != nullptr);
        EMB_CHECK(emb_view_render(v, cmd));
        submit_wait(h.dev, cmd);
        pic = readback(h.dev, emb_view_texture(v), VIEW_W, VIEW_H);
        EMB_REQUIRE(pic != nullptr);
        EMB_CHECK_EQ_INT((long long)pic_diff(pic, ref_red, (size_t)VIEW_W * VIEW_H), 0);
        SDL_free(pic);
        EMB_CHECK(render_to_now(&h, v, atlas, false, 150, 100, EMB_RENDER_PRESERVED));
        pic = readback(h.dev, atlas, ATLAS_W, ATLAS_H);
        EMB_REQUIRE(pic != nullptr);
        EMB_CHECK_EQ_INT((long long)rect_diff(pic, 150, 100, ref_red, VIEW_W, VIEW_H), 0);
        SDL_free(pic);
        /* and back: the view's own texture holds the picture, whatever the rectangle got */
        EMB_CHECK(emb_view_load_html(v, k_page_blue, sizeof k_page_blue - 1, "http://127.0.0.1/a.html"));
        cmd = SDL_AcquireGPUCommandBuffer(h.dev);
        EMB_REQUIRE(cmd != nullptr);
        EMB_CHECK(emb_view_render(v, cmd));
        submit_wait(h.dev, cmd);
        pic = readback(h.dev, emb_view_texture(v), VIEW_W, VIEW_H);
        EMB_REQUIRE(pic != nullptr);
        EMB_CHECK_EQ_INT((long long)pic_diff(pic, ref_blue, (size_t)VIEW_W * VIEW_H), 0);
        SDL_free(pic);
    }

    /* 7. A resize: the backing texture is made again at the new size, and the rectangle holds the new picture. */
    emb_view_resize(v, 120, 90);
    uint32_t dw = 0, dh = 0;
    emb_view_device_size(v, &dw, &dh);
    EMB_CHECK_EQ_INT(dw, 120);
    EMB_CHECK_EQ_INT(dh, 90);
    uint8_t *ref_big = view_picture(&h, k_page_blue, 120, 90);
    EMB_REQUIRE(ref_big != nullptr);
    EMB_CHECK(render_to_now(&h, v, atlas, false, 20, 30, EMB_RENDER_PRESERVED));
    pic = readback(h.dev, atlas, ATLAS_W, ATLAS_H);
    EMB_REQUIRE(pic != nullptr);
    EMB_CHECK_EQ_INT((long long)rect_diff(pic, 20, 30, ref_big, 120, 90), 0);
    SDL_free(pic);
    if (limited && no_texture) {
        EMB_CHECK(v->bk_tex != nullptr); /* made again (the old one's address may be reused, so only its size says so) */
        EMB_CHECK_EQ_INT(v->bk_w, 120);
        EMB_CHECK_EQ_INT(v->bk_h, 90);
    }
    if (!no_texture) {
        EMB_CHECK(v->bk_tex == nullptr);
    }

    SDL_free(ref_big);
    SDL_free(ref_red);
    SDL_free(ref_blue);
    emb_view_destroy(v);
    SDL_ReleaseGPUTexture(h.dev, atlas);
    host_close(&h);
}

EMB_TEST(render_to_keeps_the_callers_order_and_pixels_with_the_device_budget)
{
    render_to_cases(BUDGET_DEVICE, false);
}

EMB_TEST(render_to_keeps_the_callers_order_and_pixels_with_a_small_budget)
{
    render_to_cases(BUDGET_SMALL, false);
}

EMB_TEST(render_to_without_a_texture_of_its_own_with_the_device_budget)
{
    render_to_cases(BUDGET_DEVICE, true);
}

EMB_TEST(render_to_without_a_texture_of_its_own_with_a_small_budget)
{
    render_to_cases(BUDGET_SMALL, true);
}

/* A view with a mipmapped texture goes through the recording's mipmaps: the levels hold the picture, with a budget too. */
EMB_TEST(a_mipmapped_view_renders_with_a_small_budget)
{
    host h;
    if (!host_open(&h)) {
        host_close(&h);
        return;
    }
    if (!budget_settable(&h)) {
        host_close(&h);
        EMB_SKIP("no descriptor budget on this device");
    }
    set_budget(BUDGET_SMALL);
    emb_view *v = open_view(&h, VIEW_W, VIEW_H, EMB_VIEW_MIPMAPS, EMB_TEXT_AA_GRAY);
    EMB_REQUIRE(v != nullptr);
    EMB_CHECK(emb_view_load_html(v, k_page_red, sizeof k_page_red - 1, "http://127.0.0.1/a.html"));
    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(h.dev);
    EMB_REQUIRE(cmd != nullptr);
    EMB_CHECK(emb_view_render(v, cmd));
    submit_wait(h.dev, cmd);
    const emb_view_stats st = stats_of(v);
    EMB_CHECK(st.command_buffers >= 1);
    EMB_CHECK(st.pipeline_binds >= 6); /* the blits of the levels are counted */
    emb_view_destroy(v);
    host_close(&h);
}

/* The new fields are the end of the struct: a caller of an older size does not receive them. */
EMB_TEST(an_older_caller_size_does_not_receive_the_budget_fields)
{
    host h;
    if (!host_open(&h)) {
        host_close(&h);
        return;
    }
    emb_view *v = open_view(&h, VIEW_W, VIEW_H, 0, EMB_TEXT_AA_GRAY);
    EMB_REQUIRE(v != nullptr);
    EMB_CHECK(emb_view_load_html(v, k_page_red, sizeof k_page_red - 1, "http://127.0.0.1/a.html"));
    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(h.dev);
    EMB_REQUIRE(cmd != nullptr);
    EMB_CHECK(emb_view_render(v, cmd));
    submit_wait(h.dev, cmd);
    emb_view_stats st;
    memset(&st, 0x5A, sizeof st);
    st.size = (uint32_t)offsetof(emb_view_stats, pipeline_binds);
    emb_view_stats_get(v, &st);
    EMB_CHECK_EQ_INT((int)st.pipeline_binds, 0x5A5A5A5A);
    EMB_CHECK_EQ_INT((int)st.command_buffers, 0x5A5A5A5A);
    EMB_CHECK_EQ_INT((int)st.sampler_descriptors_peak, 0x5A5A5A5A);
    EMB_CHECK(st.frame_cpu_ms > 0.0);
    st = stats_of(v);
    EMB_CHECK(st.pipeline_binds >= 1);
    emb_view_destroy(v);
    host_close(&h);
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
