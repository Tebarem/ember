/*
 * Opacity-group layers while a transform animation runs (a requestAnimationFrame loop keeps the view animating): a group that
 * only moved keeps its layer, which is composited at the fractional place; the layers a frame needs are rendered in one pass
 * through a shared atlas; the frame after the animation is exact. Without a GPU device the tests skip.
 */
#include "emb_test.h"

#include "embed/embed_int.h"
#include "gpu/gpu.h"

#include <ember/ember_script.h>

#include <stddef.h>
#include <string.h>

#include <SDL3/SDL_gpu.h>
#include <SDL3/SDL_init.h>
#include <SDL3/SDL_properties.h>
#include <SDL3/SDL_stdinc.h>
#include <SDL3/SDL_timer.h>

#define VW 160
#define VH 120

typedef struct host {
    embi_gpu *g;
    SDL_GPUDevice *dev;
    emb_runtime *rt;
    emb_view *v;
} host;

static bool host_open(host *h, const char *html, float scale, bool layers)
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
    d.scale = scale;
    d.device = h->dev;
    h->v = emb_view_create(h->rt, &d);
    if (h->v == nullptr || !emb_view_load_html(h->v, html, strlen(html), "http://127.0.0.1/page.html")) {
        return false;
    }
    embi_gfx_set_group_layers(h->v->gfx, layers);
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

static bool render_now(host *h)
{
    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(h->dev);
    if (cmd == nullptr) {
        return false;
    }
    bool changed = emb_view_render(h->v, cmd);
    SDL_GPUFence *fence = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
    if (fence != nullptr) {
        SDL_WaitForGPUFences(h->dev, true, &fence, 1);
        SDL_ReleaseGPUFence(h->dev, fence);
    }
    return changed;
}

static uint8_t *readback(host *h)
{
    const uint32_t w = (uint32_t)((float)VW * h->v->scale + 0.5f), hh = (uint32_t)((float)VH * h->v->scale + 0.5f);
    size_t bytes = (size_t)w * hh * 4u;
    SDL_GPUTransferBufferCreateInfo tbci;
    memset(&tbci, 0, sizeof tbci);
    tbci.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD;
    tbci.size = (Uint32)bytes;
    SDL_GPUTransferBuffer *tb = SDL_CreateGPUTransferBuffer(h->dev, &tbci);
    uint8_t *out = nullptr;
    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(h->dev);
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
    SDL_GPUFence *fence = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
    if (fence != nullptr) {
        SDL_WaitForGPUFences(h->dev, true, &fence, 1);
        SDL_ReleaseGPUFence(h->dev, fence);
        void *mapped = SDL_MapGPUTransferBuffer(h->dev, tb, false);
        if (mapped != nullptr) {
            out = SDL_malloc(bytes);
            SDL_memcpy(out, mapped, bytes);
            SDL_UnmapGPUTransferBuffer(h->dev, tb);
        }
    }
    SDL_ReleaseGPUTransferBuffer(h->dev, tb);
    return out;
}

static void ignore_result(void *user, bool ok, const char *text, size_t len)
{
    (void)user;
    (void)ok;
    (void)text;
    (void)len;
}

static void run_js(host *h, const char *js)
{
    (void)emb_view_eval(h->v, js, strlen(js), ignore_result, nullptr);
}

static emb_view_stats stats_of(host *h)
{
    emb_view_stats st;
    memset(&st, 0, sizeof st);
    st.size = sizeof st;
    emb_view_stats_get(h->v, &st);
    return st;
}

static embi_gfx_gcache_info cache_of(host *h)
{
    embi_gfx_gcache_info ci;
    embi_gfx_group_cache_info(h->v->gfx, &ci);
    return ci;
}

/* Whether the device is the Microsoft Basic Render Driver (WARP), the software rasterizer Direct3D 12 uses on a host without a
 * GPU. Null-safe. */
static bool device_is_warp(SDL_GPUDevice *dev)
{
    if (dev == nullptr) {
        return false;
    }
    const char *name = SDL_GetStringProperty(SDL_GetGPUDeviceProperties(dev), SDL_PROP_GPU_DEVICE_NAME_STRING, nullptr);
    return name != nullptr && SDL_strstr(name, "Microsoft Basic Render Driver") != nullptr;
}

/* A pair of views fed the same steps: a is the cached group layers, b the old path. warp is computed once per pair. */
typedef struct pair {
    host a, b;
    bool warp;
} pair;

static bool pair_open(pair *p, const char *html, float scale)
{
    memset(p, 0, sizeof *p);
    if (!host_open(&p->a, html, scale, true)) {
        host_close(&p->a);
        return false;
    }
    if (!host_open(&p->b, html, scale, false)) {
        host_close(&p->a);
        host_close(&p->b);
        return false;
    }
    p->warp = device_is_warp(p->a.dev);
    return true;
}

static void pair_close(pair *p)
{
    host_close(&p->a);
    host_close(&p->b);
}

/* The same picture: the two views reach a pixel center through different float sums, and where a ray meets a curved edge
 * of a glyph near a tangent the coverage moves by a level for that. So a byte may differ by up to SAME_LEVELS in at most
 * SAME_BYTES bytes of a view; a group composited at a place between pixels differs by tens of levels in hundreds. */
#define SAME_LEVELS 2
#define SAME_BYTES 96u
/* On WARP the layer sampling also rounds differently from the hardware path (see pair_step), so more bytes may differ by up
 * to SAME_LEVELS there: CI showed up to about 500; a faint wrong layer over an area shows more. */
#define WARP_BYTES 2000u

/* Runs js in both views, renders both, and requires the same pixels. Returns whether the frame changed the cached view. */
static bool pair_step(pair *p, const char *js)
{
    if (js != nullptr) {
        run_js(&p->a, js);
        run_js(&p->b, js);
    }
    bool ca = render_now(&p->a);
    bool cb = render_now(&p->b);
    EMB_CHECK_EQ_INT((int)ca, (int)cb);
    uint8_t *pa = readback(&p->a), *pb = readback(&p->b);
    EMB_CHECK(pa != nullptr && pb != nullptr);
    if (pa == nullptr || pb == nullptr) {
        SDL_free(pa);
        SDL_free(pb);
        return false;
    }
    const size_t n = (size_t)((float)VW * p->a.v->scale + 0.5f) * (size_t)((float)VH * p->a.v->scale + 0.5f) * 4u;
    size_t bad = 0, near = 0, first = 0;
    for (size_t i = 0; i < n; i++) {
        const int d = SDL_abs((int)pa[i] - (int)pb[i]);
        near += d != 0 ? 1u : 0u;
        if (d > SAME_LEVELS) {
            if (bad++ == 0) {
                first = i;
            }
        }
    }
    /* On WARP the layer sampling rounds differently from the hardware path, so a few hundred bytes differ by a level or two.
     * A misplaced or wrong layer differs by far more, and those bytes still fail on every device. */
    const size_t limit = p->warp ? WARP_BYTES : SAME_BYTES;
    if (bad != 0 || near > limit) {
        SDL_Log("pair_step: %u bytes differ, %u of them by more than %d, the first of those at x %u, y %u", (unsigned)near,
                (unsigned)bad, SAME_LEVELS, (unsigned)((first / 4) % VW), (unsigned)((first / 4) / VW));
    }
    EMB_CHECK_EQ_INT((int)bad, 0);
    EMB_CHECK(near <= limit);
    SDL_free(pa);
    SDL_free(pb);
    return ca;
}


/* A group (two overlapping boxes at opacity .5) under a translation, in a page whose rAF loop runs until `run` is cleared. */
#define PAGE_MOVE                                                                                                          \
    "<!doctype html><body style=\"margin:0;background:#fff\">"                                                            \
    "<div id=g style=\"position:absolute;left:30px;top:30px;opacity:.5;transform:translateX(0px)\">"                      \
    "<div style=\"position:absolute;left:0;top:0;width:20px;height:20px;background:#c00\"></div>"                         \
    "<div style=\"position:absolute;left:10px;top:10px;width:20px;height:20px;background:#00c\"></div></div>"             \
    "<script>var run = true; function tick() { if (run) requestAnimationFrame(tick); } tick();</script></body>"

static size_t columns_differ(pair *p, uint32_t x0, uint32_t x1);

/* Renders h until its view no longer animates, then twice more with nothing changing. */
static void settle(host *h)
{
    for (int i = 0; i < 40 && (embi_view_animating(h->v) || i < 3); i++) {
        (void)render_now(h);
        SDL_Delay(20);
    }
    (void)render_now(h);
    (void)render_now(h);
}

/* A view that stood still at the final state from its first frame: the exact picture to compare with. */
static size_t differs_from_still(host *h, const char *html, const char *setup)
{
    pair q;
    memset(&q, 0, sizeof q);
    q.a = *h;
    if (!host_open(&q.b, html, 1.0f, false)) {
        host_close(&q.b);
        return 1;
    }
    run_js(&q.b, setup);
    settle(&q.b);
    const size_t bad = columns_differ(&q, 0, VW);
    host_close(&q.b);
    return bad;
}

static void move_to(host *h, const char *x)
{
    char js[160];
    SDL_snprintf(js, sizeof js, "document.getElementById('g').style.transform = 'translateX(%spx)'; 1", x);
    run_js(h, js);
}

static uint32_t passes_of(host *h)
{
    return stats_of(h).render_passes;
}

/* The same group with a line of text in it, the one thing whose pixels depend on where it falls on the device grid. */
#define PAGE_MOVE_TEXT                                                                                                     \
    "<!doctype html><body style=\"margin:0;background:#fff\">"                                                            \
    "<div id=g style=\"position:absolute;left:30px;top:30px;opacity:.5;transform:translateX(0px)\">"                      \
    "<div style=\"position:absolute;left:0;top:0;width:20px;height:20px;background:#c00\"></div>"                         \
    "<div style=\"position:absolute;left:10px;top:10px;width:20px;height:20px;background:#00c\"></div>"                   \
    "<div style=\"position:absolute;left:2px;top:32px;font:14px sans-serif;color:#000\">Hxe</div></div>"                  \
    "<script>var run = true; function tick() { if (run) requestAnimationFrame(tick); } tick();</script></body>"

EMB_TEST(a_group_that_only_moves_is_rendered_once_and_composited_every_frame)
{
    host h;
    if (!host_open(&h, PAGE_MOVE, 1.0f, true)) {
        host_close(&h);
        return;
    }
    (void)render_now(&h);
    EMB_CHECK(embi_view_animating(h.v));
    EMB_CHECK_EQ_INT((int)cache_of(&h).misses, 1);
    /* The first frame that moves renders the layer for moving (it is another key than the exact one), the next ones do not. */
    move_to(&h, "10.3");
    EMB_CHECK(render_now(&h));
    EMB_CHECK_EQ_INT((int)cache_of(&h).misses, 2);
    const char *xs[] = {"11.6", "12.9", "14.2", "15.45", "16.7", "3.1"};
    for (size_t i = 0; i < sizeof xs / sizeof xs[0]; i++) {
        move_to(&h, xs[i]);
        EMB_CHECK(render_now(&h));
        EMB_CHECK_EQ_INT((int)cache_of(&h).misses, 2);
        EMB_CHECK_EQ_INT((int)passes_of(&h), 1); /* no layer pass: the main frame composites the layer */
    }
    host_close(&h);
}

EMB_TEST(a_view_that_stops_animating_draws_the_exact_picture_with_nothing_else_changing)
{
    pair p;
    if (!pair_open(&p, PAGE_MOVE_TEXT, 1.0f)) {
        return;
    }
    (void)render_now(&p.a);
    (void)render_now(&p.b);
    const char *xs[] = {"10.3", "11.6", "12.9"};
    for (size_t i = 0; i < sizeof xs / sizeof xs[0]; i++) {
        move_to(&p.a, xs[i]);
        move_to(&p.b, xs[i]);
        (void)render_now(&p.a);
        (void)render_now(&p.b);
    }
    EMB_CHECK(columns_differ(&p, 0, VW) != 0); /* the moving layer is on screen, filtered */
    /* The loop stops and the picture does not change: nothing is dirty, yet the exact picture must be drawn once the view no
     * longer animates. */
    run_js(&p.a, "run = false; 1");
    settle(&p.a);
    EMB_CHECK(!embi_view_animating(p.a.v));
    /* The old path's view draws nothing either (and keeps the animating picture's text), so the reference is a view that stood
     * still at the final place. */
    EMB_CHECK_EQ_INT((int)differs_from_still(&p.a, PAGE_MOVE_TEXT,
                                             "run = false; document.getElementById('g').style.transform = "
                                             "'translateX(12.9px)'; 1"),
                      0);
    pair_close(&p);
}

EMB_TEST(the_frame_after_the_animation_is_exact)
{
    pair p;
    if (!pair_open(&p, PAGE_MOVE, 1.0f)) {
        return;
    }
    /* Both views animate; a reuses the moving layer, b renders every frame exactly (its layers are off). */
    (void)render_now(&p.a);
    (void)render_now(&p.b);
    const char *xs[] = {"10.3", "11.6", "12.9", "14.2"};
    for (size_t i = 0; i < sizeof xs / sizeof xs[0]; i++) {
        move_to(&p.a, xs[i]);
        move_to(&p.b, xs[i]);
        (void)render_now(&p.a);
        (void)render_now(&p.b);
    }
    EMB_CHECK_EQ_INT((int)cache_of(&p.a).misses, 2);
    /* The animation ends: the loop stops, and once the view no longer animates the next frame is a still picture. */
    run_js(&p.a, "run = false; 1");
    run_js(&p.b, "run = false; 1");
    int tries = 0;
    while (embi_view_animating(p.a.v) && tries++ < 20) {
        (void)render_now(&p.a);
        (void)render_now(&p.b);
        SDL_Delay(20);
    }
    EMB_CHECK(!embi_view_animating(p.a.v));
    /* The frame the animation settles in draws the layer exactly: the pixels are the old path's. */
    (void)pair_step(&p, "document.getElementById('g').style.opacity = '.55'; 1");
    pair_close(&p);
}

EMB_TEST(a_moving_frame_is_close_to_the_exact_picture)
{
    pair p;
    if (!pair_open(&p, PAGE_MOVE_TEXT, 1.0f)) {
        return;
    }
    (void)render_now(&p.a);
    (void)render_now(&p.b);
    const char *xs[] = {"10.3", "11.6", "12.9"};
    for (size_t i = 0; i < sizeof xs / sizeof xs[0]; i++) {
        move_to(&p.a, xs[i]);
        move_to(&p.b, xs[i]);
        (void)render_now(&p.a);
        (void)render_now(&p.b);
    }
    uint8_t *pa = readback(&p.a), *pb = readback(&p.b);
    EMB_REQUIRE(pa != nullptr && pb != nullptr);
    /* The layer is composited with a linear filter at the fractional place: boxes come out as in the exact picture (a linear
     * filter of a box edge is its area coverage), and only the glyphs differ, by the hinting the exact picture has and the
     * filtered one has not. Measured: a worst channel difference of 60 (of 255) over 856 bytes, the text's own area; the
     * bounds leave room for the rasterizers of other devices but not for a layer drawn in a wrong place or at a wrong scale. */
    int worst = 0;
    size_t differ = 0;
    for (size_t i = 0; i < (size_t)VW * VH * 4u; i++) {
        const int d = pa[i] > pb[i] ? pa[i] - pb[i] : pb[i] - pa[i];
        worst = d > worst ? d : worst;
        differ += d != 0 ? 1u : 0u;
    }
    EMB_CHECK(differ != 0); /* the moving layer was composited filtered, not redrawn */
    EMB_CHECK(worst <= 90);
    EMB_CHECK(differ < 1500);
    SDL_free(pa);
    SDL_free(pb);
    pair_close(&p);
}

/* The same group moved by a CSS transition (80 ms), to a fractional place. */
#define PAGE_TRANSITION                                                                                                    \
    "<!doctype html><body style=\"margin:0;background:#fff\">"                                                            \
    "<div id=g style=\"position:absolute;left:30px;top:30px;opacity:.5;transform:translateX(0px);"                         \
    "transition:transform 80ms linear\">"                                                                                  \
    "<div style=\"position:absolute;left:0;top:0;width:20px;height:20px;background:#c00\"></div>"                         \
    "<div style=\"position:absolute;left:10px;top:10px;width:20px;height:20px;background:#00c\"></div>"                   \
    "<div style=\"position:absolute;left:2px;top:32px;font:14px sans-serif;color:#000\">Hxe</div></div></body>"

EMB_TEST(the_picture_a_css_transition_ends_on_is_exact)
{
    pair p;
    if (!pair_open(&p, PAGE_TRANSITION, 1.0f)) {
        return;
    }
    (void)render_now(&p.a);
    (void)render_now(&p.b);
    move_to(&p.a, "23.37");
    move_to(&p.b, "23.37");
    bool saw_animating = false;
    for (int i = 0; i < 80; i++) {
        (void)render_now(&p.a);
        (void)render_now(&p.b);
        saw_animating = saw_animating || embi_view_animating(p.a.v);
        if (i > 2 && !embi_view_animating(p.a.v) && !embi_view_animating(p.b.v)) {
            break;
        }
        SDL_Delay(8);
    }
    EMB_CHECK(saw_animating);
    EMB_CHECK(!embi_view_animating(p.a.v));
    /* Whatever the last frames drew, nothing is drawn after the animation ended but the exact picture of the final state, the
     * one a view that stood still there draws. */
    settle(&p.a);
    EMB_CHECK_EQ_INT((int)differs_from_still(&p.a, PAGE_TRANSITION, "document.getElementById('g').style.transition = 'none'; "
                                                                    "document.getElementById('g').style.transform = "
                                                                    "'translateX(23.37px)'; 1"),
                      0);
    pair_close(&p);
}

/* Six groups at distinct places, each of two overlapping boxes, the second box in another color: six different layers. */
#define PAGE_SIX                                                                                                           \
    "<!doctype html><body style=\"margin:0;background:#fff\">"                                                            \
    "<style>.g{position:absolute;opacity:.5}.g i{position:absolute;display:block;width:16px;height:16px}"                  \
    ".g i:first-child{left:0;top:0;background:#c00}.g i:last-child{left:8px;top:8px;background:#00c}"                      \
    ".g:nth-of-type(2) i:last-child{background:#0a0}.g:nth-of-type(3) i:last-child{background:#a0a}"                       \
    ".g:nth-of-type(4) i:last-child{background:#0aa}.g:nth-of-type(5) i:last-child{background:#aa0}"                       \
    ".g:nth-of-type(6) i:last-child{background:#555}</style>"                                                              \
    "<div class=g style=\"left:5px;top:5px\"><i></i><i></i></div><div class=g style=\"left:45px;top:5px\"><i></i><i></i></div>" \
    "<div class=g style=\"left:85px;top:5px\"><i></i><i></i></div><div class=g style=\"left:5px;top:45px\"><i></i><i></i></div>" \
    "<div class=g style=\"left:45px;top:45px\"><i></i><i></i></div><div class=g style=\"left:85.5px;top:45.5px\"><i></i><i></i></div></body>"

EMB_TEST(the_layers_a_frame_needs_are_rendered_in_one_pass)
{
    pair p;
    if (!pair_open(&p, PAGE_SIX, 1.0f)) {
        return;
    }
    (void)pair_step(&p, nullptr);
    EMB_CHECK_EQ_INT((int)cache_of(&p.a).misses, 6);
    EMB_CHECK_EQ_INT((int)passes_of(&p.a), 2); /* the six layers into one atlas page, then the page */
    EMB_CHECK(passes_of(&p.b) >= 7);           /* the old path: a layer pass for each */
    /* Everything is cached now: a repaint of the page draws one frame. */
    EMB_CHECK(pair_step(&p, "document.body.style.background = '#ffe'; 1"));
    EMB_CHECK_EQ_INT((int)cache_of(&p.a).misses, 6);
    EMB_CHECK_EQ_INT((int)passes_of(&p.a), 1);
    EMB_CHECK_EQ_INT((int)stats_of(&p.a).gpu_draws, 1); /* the page and the composites of six layers from one texture: one draw */
    pair_close(&p);
}

EMB_TEST(layers_in_the_atlas_draw_the_same_pixels_at_a_fractional_scale)
{
    pair p;
    if (!pair_open(&p, PAGE_SIX, 1.5f)) {
        return;
    }
    (void)pair_step(&p, nullptr);
    EMB_CHECK_EQ_INT((int)cache_of(&p.a).misses, 6);
    (void)pair_step(&p, "document.querySelector('.g').style.left = '12.4px'; 1");
    pair_close(&p);
}

/* A leaf group in a box that clips it (overflow:hidden), sliding in from outside it. */
#define PAGE_CLIP                                                                                                          \
    "<!doctype html><body style=\"margin:0;background:#fff\">"                                                            \
    "<div style=\"position:absolute;left:20px;top:20px;width:60px;height:60px;overflow:hidden\">"                         \
    "<div id=g style=\"position:absolute;left:30px;top:10px;opacity:.5;transform:translateX(-40px)\">"                    \
    "<div style=\"position:absolute;left:0;top:0;width:20px;height:20px;background:#c00\"></div>"                         \
    "<div style=\"position:absolute;left:10px;top:10px;width:20px;height:20px;background:#00c\"></div></div></div>"       \
    "<script>var run = true; function tick() { if (run) requestAnimationFrame(tick); } tick();</script></body>"

EMB_TEST(a_group_that_slides_in_under_a_clip_is_not_cut_by_it_when_rendered)
{
    pair p;
    if (!pair_open(&p, PAGE_CLIP, 1.0f)) {
        return;
    }
    (void)pair_step(&p, nullptr);
    EMB_CHECK(embi_view_animating(p.a.v));
    /* Whole px: the moving frames are the exact picture. The first frame that moves renders the layer for moving, while the
     * group is partly outside the clip: the layer must hold all of it, the clip is applied when it is composited. */
    const char *xs[] = {"-34", "-28", "-22", "-16", "-10"};
    for (size_t i = 0; i < sizeof xs / sizeof xs[0]; i++) {
        char js[160];
        SDL_snprintf(js, sizeof js, "document.getElementById('g').style.transform = 'translateX(%spx)'; 1", xs[i]);
        (void)pair_step(&p, js);
    }
    EMB_CHECK_EQ_INT((int)cache_of(&p.a).misses, 2); /* the exact layer, and the moving one that every later frame reuses */
    pair_close(&p);
}

/* Two groups far apart, each of two overlapping boxes (other colors in the second). */
#define PAGE_TWO                                                                                                           \
    "<!doctype html><body style=\"margin:0;background:#fff\">"                                                            \
    "<div id=g1 style=\"position:absolute;left:10px;top:30px;opacity:.5;transform:translateX(0px)\">"                     \
    "<div style=\"position:absolute;left:0;top:0;width:20px;height:20px;background:#c00\"></div>"                         \
    "<div style=\"position:absolute;left:10px;top:10px;width:20px;height:20px;background:#00c\"></div>"                    \
    "<div style=\"position:absolute;left:2px;top:30px;font:14px sans-serif;color:#000\">Hxe</div></div>"               \
    "<div id=g2 style=\"position:absolute;left:90px;top:30px;opacity:.5;transform:translateX(0px)\">"                     \
    "<div style=\"position:absolute;left:0;top:0;width:20px;height:20px;background:#0a0\"></div>"                         \
    "<div style=\"position:absolute;left:10px;top:10px;width:20px;height:20px;background:#a0a\"></div></div>"             \
    "<script>var run = true; function tick() { if (run) requestAnimationFrame(tick); } tick();</script></body>"

static void move_both(pair *p, const char *id1, const char *x1, const char *id2, const char *x2)
{
    char js[256];
    SDL_snprintf(js, sizeof js,
                 "document.getElementById('%s').style.transform = 'translateX(%spx)'; "
                 "document.getElementById('%s').style.transform = 'translateX(%spx)'; 1",
                 id1, x1, id2, x2);
    run_js(&p->a, js);
    run_js(&p->b, js);
    (void)render_now(&p->a);
    (void)render_now(&p->b);
}

/* The number of bytes that differ by more than SAME_LEVELS between the two views' pixels in the columns x0..x1 (all rows),
 * or the number that differ at all when those are more than SAME_BYTES. */
static size_t columns_differ(pair *p, uint32_t x0, uint32_t x1)
{
    uint8_t *pa = readback(&p->a), *pb = readback(&p->b);
    EMB_CHECK(pa != nullptr && pb != nullptr);
    size_t bad = 0, near = 0;
    if (pa != nullptr && pb != nullptr) {
        for (uint32_t y = 0; y < VH; y++) {
            for (uint32_t x = x0; x < x1; x++) {
                for (uint32_t c = 0; c < 4; c++) {
                    const int d = SDL_abs((int)pa[((size_t)y * VW + x) * 4u + c] - (int)pb[((size_t)y * VW + x) * 4u + c]);
                    near += d != 0 ? 1u : 0u;
                    bad += d > SAME_LEVELS ? 1u : 0u;
                }
            }
        }
    }
    SDL_free(pa);
    SDL_free(pb);
    /* On WARP more small differences are the rasterizer's rounding (see pair_step): up to WARP_BYTES of them are allowed. */
    return near > (p->warp ? WARP_BYTES : SAME_BYTES) ? near : bad;
}

EMB_TEST(a_group_that_stopped_is_drawn_exactly_while_another_keeps_moving)
{
    pair p;
    if (!pair_open(&p, PAGE_TWO, 1.0f)) {
        return;
    }
    (void)render_now(&p.a);
    (void)render_now(&p.b);
    move_both(&p, "g1", "10.3", "g2", "10.3");
    move_both(&p, "g1", "11.6", "g2", "11.6");
    move_both(&p, "g1", "12.9", "g2", "12.9");
    /* Both were composited at fractional places by the cached view: they are a little blurred. */
    EMB_CHECK(columns_differ(&p, 0, 70) != 0);
    /* The first stands still, the second moves on (so the view still animates, and nothing of the first changed in the
     * list): the first is the exact picture again, as the old path draws it. */
    move_both(&p, "g1", "12.9", "g2", "14.2");
    EMB_CHECK(embi_view_animating(p.a.v));
    EMB_CHECK_EQ_INT((int)columns_differ(&p, 0, 70), 0);
    /* And it stays so. */
    move_both(&p, "g1", "12.9", "g2", "15.5");
    EMB_CHECK_EQ_INT((int)columns_differ(&p, 0, 70), 0);
    pair_close(&p);
}

/* A card that slides (opacity .5) with a child that has a translation of its own. */
#define PAGE_CARD                                                                                                          \
    "<!doctype html><body style=\"margin:0;background:#fff\">"                                                            \
    "<div id=c style=\"position:absolute;left:10px;top:30px;opacity:.5;transform:translateX(0px)\">"                      \
    "<div style=\"position:absolute;left:0;top:0;width:70px;height:30px;background:#c00\"></div>"                         \
    "<div id=k style=\"position:absolute;left:5px;top:5px;width:20px;height:20px;background:#00c;"                      \
    "transform:translateX(0px)\"></div></div>"                                                                            \
    "<script>var run = true; function tick() { if (run) requestAnimationFrame(tick); } tick();</script></body>"

EMB_TEST(a_child_that_moves_inside_a_sliding_group_is_not_frozen)
{
    pair p;
    if (!pair_open(&p, PAGE_CARD, 1.0f)) {
        return;
    }
    (void)pair_step(&p, nullptr);
    /* Whole px, so every frame is the exact picture: the card and the child move by different amounts each frame. */
    const char *cs[] = {"2", "4", "6", "8"}, *ks[] = {"3", "6", "9", "12"};
    for (size_t i = 0; i < 4; i++) {
        char js[256];
        SDL_snprintf(js, sizeof js,
                     "document.getElementById('c').style.transform = 'translateX(%spx)'; "
                     "document.getElementById('k').style.transform = 'translateX(%spx)'; 1",
                     cs[i], ks[i]);
        (void)pair_step(&p, js);
    }
    pair_close(&p);
}

/* Two groups of one picture, one of them partly outside the view (so its exact layer is another one), standing still. */
#define PAGE_TWINS                                                                                                         \
    "<!doctype html><body style=\"margin:0;background:#fff\">"                                                            \
    "<style>.g{position:absolute;top:30px;opacity:.5}.g i{position:absolute;display:block;width:20px;height:20px}"         \
    ".g i:first-child{left:0;top:0;background:#c00}.g i:last-child{left:10px;top:10px;background:#00c}</style>"           \
    "<div class=g style=\"left:-10px\"><i></i><i></i></div><div class=g style=\"left:90px\"><i></i><i></i></div>"         \
    "<script>var run = true; function tick() { if (run) requestAnimationFrame(tick); } tick();</script></body>"

EMB_TEST(two_identical_groups_that_stand_still_are_not_taken_for_moving_ones)
{
    pair p;
    if (!pair_open(&p, PAGE_TWINS, 1.0f)) {
        return;
    }
    /* The first draw already animates: both groups are new to it, and they are one picture to the table of moves. */
    (void)pair_step(&p, nullptr);
    EMB_CHECK(embi_view_animating(p.a.v));
    EMB_CHECK_EQ_INT((int)cache_of(&p.a).moving, 0);
    const uint32_t misses = cache_of(&p.a).misses;
    /* Something else changes every frame (the whole page repaints), while the loop keeps the view animating. */
    const char *bg[] = {"#fee", "#efe", "#eef", "#ffe", "#fef"};
    for (size_t i = 0; i < sizeof bg / sizeof bg[0]; i++) {
        char js[96];
        SDL_snprintf(js, sizeof js, "document.body.style.background = '%s'; 1", bg[i]);
        EMB_CHECK(pair_step(&p, js));
        EMB_CHECK(embi_view_animating(p.a.v));
        EMB_CHECK_EQ_INT((int)cache_of(&p.a).moving, 0); /* neither is composited as a moving layer */
    }
    EMB_CHECK_EQ_INT((int)cache_of(&p.a).misses, (int)misses);
    pair_close(&p);
}

/* Two groups with other colors. */
#define PAGE_PAIR                                                                                                          \
    "<!doctype html><body style=\"margin:0;background:#fff\">"                                                            \
    "<style>.g{position:absolute;top:30px;opacity:.5}.g i{position:absolute;display:block;width:16px;height:16px}"         \
    ".g i:first-child{left:0;top:0}.g i:last-child{left:8px;top:8px}</style>"                                              \
    "<div class=g style=\"left:10px\"><i style=\"background:#c00\"></i><i style=\"background:#00c\"></i></div>"            \
    "<div class=g style=\"left:70px\"><i style=\"background:#0a0\"></i><i style=\"background:#a0a\"></i></div></body>"

EMB_TEST(a_full_atlas_page_is_emptied_for_the_layers_a_frame_needs)
{
    pair p;
    if (!pair_open(&p, PAGE_PAIR, 1.0f)) {
        return;
    }
    /* One page that holds two layers of the page's size and no more. */
    EMB_REQUIRE(embi_gfx_set_atlas(p.a.v->gfx, 64, 32, 1));
    (void)pair_step(&p, nullptr);
    EMB_CHECK_EQ_INT((int)cache_of(&p.a).misses, 2);
    EMB_CHECK_EQ_INT((int)passes_of(&p.a), 2); /* the page, then the main frame */
    /* Both groups change: two other layers are needed, the page is full of the two old ones, which this frame does not use. */
    const char *js = "var c = document.querySelectorAll('.g i'); c[0].style.background = '#444'; "
                     "c[2].style.background = '#840'; 1";
    EMB_CHECK(pair_step(&p, js));
    EMB_CHECK_EQ_INT((int)cache_of(&p.a).misses, 4);
    EMB_CHECK_EQ_INT((int)passes_of(&p.a), 2); /* still one page pass: the old rects were dropped, not a texture per layer */
    pair_close(&p);
}

/* The transition page with a loop that keeps running after the transition ended. */
#define PAGE_TRANSITION_LOOP                                                                                               \
    "<!doctype html><body style=\"margin:0;background:#fff\">"                                                            \
    "<div id=g style=\"position:absolute;left:30px;top:30px;opacity:.5;transform:translateX(0px);"                         \
    "transition:transform 80ms linear\">"                                                                                  \
    "<div style=\"position:absolute;left:0;top:0;width:20px;height:20px;background:#c00\"></div>"                         \
    "<div style=\"position:absolute;left:10px;top:10px;width:20px;height:20px;background:#00c\"></div></div>"             \
    "<script>var run = true; function tick() { if (run) requestAnimationFrame(tick); } tick();</script></body>"

EMB_TEST(the_picture_a_transition_ends_on_is_exact_while_another_animation_runs)
{
    pair p;
    if (!pair_open(&p, PAGE_TRANSITION_LOOP, 1.0f)) {
        return;
    }
    (void)render_now(&p.a);
    (void)render_now(&p.b);
    move_to(&p.a, "23.37");
    move_to(&p.b, "23.37");
    for (int i = 0; i < 40; i++) {
        (void)render_now(&p.a);
        (void)render_now(&p.b);
        SDL_Delay(8);
    }
    EMB_CHECK(embi_view_animating(p.a.v)); /* the loop still runs: the transition ended inside an animating view */
    /* The frames after the transition, whatever they draw, leave the exact picture of the final state. */
    (void)pair_step(&p, "document.body.style.background = '#ffe'; 1");
    (void)pair_step(&p, nullptr);
    pair_close(&p);
}

/* A group (two overlapping boxes at opacity .5) with no transform, in a page whose rAF loop runs until `run` is cleared. */
#define PAGE_STILL                                                                                                         \
    "<!doctype html><body style=\"margin:0;background:#fff\">"                                                            \
    "<div style=\"position:absolute;left:30px;top:30px;opacity:.5\">"                                                    \
    "<div style=\"position:absolute;left:0;top:0;width:20px;height:20px;background:#c00\"></div>"                         \
    "<div style=\"position:absolute;left:10px;top:10px;width:20px;height:20px;background:#00c\"></div></div>"             \
    "<script>var run = true; function tick() { if (run) requestAnimationFrame(tick); } tick();</script></body>"

/* The same with a line of text, all of it under a transform that does not change. */
#define PAGE_STILL_XTEXT                                                                                                   \
    "<!doctype html><body style=\"margin:0;background:#fff\">"                                                            \
    "<div style=\"position:absolute;left:30px;top:30px;opacity:.5;transform:translateX(2px)\">"                           \
    "<div style=\"position:absolute;left:0;top:0;width:20px;height:20px;background:#c00\"></div>"                         \
    "<div style=\"position:absolute;left:10px;top:10px;width:20px;height:20px;background:#00c\"></div>"                   \
    "<div style=\"position:absolute;left:2px;top:32px;font:14px sans-serif;color:#000\">Hxe</div></div>"                  \
    "<script>var run = true; function tick() { if (run) requestAnimationFrame(tick); } tick();</script></body>"

/* Renders a pair while its rAF loop runs, stops the loop and lets both views settle, then repaints the whole page (the group
 * is drawn again). Returns the cached view's layers rendered by that repaint. */
static uint32_t misses_after_the_animation(pair *p)
{
    (void)pair_step(p, nullptr);
    EMB_CHECK(embi_view_animating(p->a.v));
    EMB_CHECK_EQ_INT((int)cache_of(&p->a).misses, 1);
    run_js(&p->a, "run = false; 1");
    run_js(&p->b, "run = false; 1");
    settle(&p->a);
    settle(&p->b);
    EMB_CHECK(!embi_view_animating(p->a.v));
    const uint32_t m0 = cache_of(&p->a).misses;
    EMB_CHECK(pair_step(p, "document.body.style.background = '#ffe'; 1"));
    return cache_of(&p->a).misses - m0;
}

EMB_TEST(a_group_without_transformed_text_keeps_the_layer_it_got_while_the_view_animated)
{
    pair p;
    if (!pair_open(&p, PAGE_STILL, 1.0f)) {
        return;
    }
    /* Its picture does not depend on whether transforms animate: the layer is found, and the frame is one pass and one draw. */
    EMB_CHECK_EQ_INT((int)misses_after_the_animation(&p), 0);
    EMB_CHECK_EQ_INT((int)cache_of(&p.a).misses, 1);
    EMB_CHECK_EQ_INT((int)passes_of(&p.a), 1);
    EMB_CHECK_EQ_INT((int)stats_of(&p.a).gpu_draws, 1);
    EMB_CHECK(!stats_of(&p.a).effects);
    pair_close(&p);
}

EMB_TEST(a_group_with_transformed_text_gets_another_layer_once_the_view_no_longer_animates)
{
    pair p;
    if (!pair_open(&p, PAGE_STILL_XTEXT, 1.0f)) {
        return;
    }
    /* Text under a transform is drawn unfitted while transforms animate: the layer of the still view is another one (and the
     * pixels are the old path's, which pair_step checks). */
    EMB_CHECK_EQ_INT((int)misses_after_the_animation(&p), 1);
    pair_close(&p);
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
