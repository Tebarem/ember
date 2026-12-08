/*
 * Opacity groups that overlap are rendered into layers of their own size, cached by what they draw, and composited into
 * the main frame without splitting it. Each test renders the same steps through two views, one with the cached group layers and
 * one with the old view-sized layer that splits the frame (embi_gfx_set_group_layers), and requires the pixels to be equal; the
 * counters of the cache and of the frame (emb_view_stats) prove what was rendered again. Without a GPU device the tests skip.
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

/* The largest level difference a byte may show on WARP (see pair_step). */
#define WARP_LEVELS 2
/* The most bytes that may differ at all on WARP: CI showed up to about 500; a faint wrong layer over an area shows more. */
#define WARP_BYTES 2000u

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

/* A pair of views fed the same steps: a is the cached group layers, b the old path. */
typedef struct pair {
    host a, b;
    bool warp; /* the device is WARP, computed once per pair */
} pair;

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
    /* On WARP the layer sampling rounds differently from the hardware path, so a byte may differ by up to WARP_LEVELS. A
     * misplaced or wrong layer differs by far more, and those bytes still fail on every device. Elsewhere every byte must be
     * equal. */
    const int allowed = p->warp ? WARP_LEVELS : 0;
    size_t bad = 0, differ = 0, first = 0;
    int worst = 0;
    for (size_t i = 0; i < n; i++) {
        const int d = SDL_abs((int)pa[i] - (int)pb[i]);
        if (d != 0) {
            differ++;
            if (d > worst) {
                worst = d;
            }
        }
        if (d > allowed) {
            if (bad++ == 0) {
                first = i;
            }
        }
    }
    if (differ != 0) {
        SDL_Log("pair_step: %u bytes differ, largest difference %d levels, %u of them by more than %d, first at x %u, y %u",
                (unsigned)differ, worst, (unsigned)bad, allowed, (unsigned)((first / 4) % VW), (unsigned)((first / 4) / VW));
    }
    EMB_CHECK_EQ_INT((int)bad, 0);
    if (p->warp) {
        EMB_CHECK(differ <= WARP_BYTES);
    }
    SDL_free(pa);
    SDL_free(pb);
    return ca;
}

/* Two overlapping boxes at opacity .5: the group needs a target. */
#define PAGE_BASIC                                                                                                         \
    "<!doctype html><body style=\"margin:0;background:#fff\">"                                                            \
    "<div id=g style=\"position:absolute;left:30px;top:30px;opacity:.5\">"                                                \
    "<div style=\"position:absolute;left:0;top:0;width:20px;height:20px;background:#c00\"></div>"                         \
    "<div id=b2 style=\"position:absolute;left:10px;top:10px;width:20px;height:20px;background:#00c\"></div></div>"       \
    "<div id=other style=\"position:absolute;left:100px;top:80px;width:30px;height:20px;background:#0a0\"></div></body>"

EMB_TEST(a_group_layer_is_sized_to_the_group_and_draws_what_the_old_layer_drew)
{
    pair p;
    if (!pair_open(&p, PAGE_BASIC, 1.0f)) {
        return;
    }
    (void)pair_step(&p, nullptr);
    embi_gfx_gcache_info ci = cache_of(&p.a);
    EMB_CHECK_EQ_INT((int)ci.misses, 1);
    EMB_CHECK(ci.max_w >= 30 && ci.max_w <= 40);
    EMB_CHECK(ci.max_h >= 30 && ci.max_h <= 40);
    EMB_CHECK(ci.max_tex_w <= 64 && ci.max_tex_h <= 64);
    EMB_CHECK(ci.bytes <= 64u * 64u * 4u);
    EMB_CHECK_EQ_INT((int)cache_of(&p.b).misses, 0);
    pair_close(&p);
}

EMB_TEST(an_unrelated_full_redraw_finds_the_layer_in_the_cache)
{
    pair p;
    if (!pair_open(&p, PAGE_BASIC, 1.0f)) {
        return;
    }
    (void)pair_step(&p, nullptr);
    const emb_view_stats first = stats_of(&p.a);
    EMB_CHECK(first.render_passes >= 2); /* the layer, then the page */
    /* The page color changes: everything is drawn again, the group's items are the same. */
    EMB_CHECK(pair_step(&p, "document.body.style.background = '#ffe'; 1"));
    embi_gfx_gcache_info ci = cache_of(&p.a);
    EMB_CHECK_EQ_INT((int)ci.misses, 1);
    EMB_CHECK(ci.hits >= 1);
    const emb_view_stats st = stats_of(&p.a);
    EMB_CHECK_EQ_INT((int)st.render_passes, 1); /* no layer pass, no split of the page frame */
    EMB_CHECK(st.gpu_draws <= 2);               /* the page and the composite of the layer */
    pair_close(&p);
}

EMB_TEST(a_change_of_the_groups_opacity_does_not_render_it_again)
{
    pair p;
    if (!pair_open(&p, PAGE_BASIC, 1.0f)) {
        return;
    }
    (void)pair_step(&p, nullptr);
    EMB_CHECK(pair_step(&p, "document.getElementById('g').style.opacity = '.8'; 1"));
    embi_gfx_gcache_info ci = cache_of(&p.a);
    EMB_CHECK_EQ_INT((int)ci.misses, 1);
    EMB_CHECK_EQ_INT((int)stats_of(&p.a).render_passes, 1);
    EMB_CHECK(pair_step(&p, "document.getElementById('g').style.opacity = '.3'; 1"));
    EMB_CHECK_EQ_INT((int)cache_of(&p.a).misses, 1);
    pair_close(&p);
}

EMB_TEST(a_change_of_the_groups_content_renders_it_again)
{
    pair p;
    if (!pair_open(&p, PAGE_BASIC, 1.0f)) {
        return;
    }
    (void)pair_step(&p, nullptr);
    EMB_CHECK(pair_step(&p, "document.getElementById('b2').style.background = '#0cc'; 1"));
    EMB_CHECK_EQ_INT((int)cache_of(&p.a).misses, 2);
    /* An unrelated change in another place leaves the group alone. */
    EMB_CHECK(pair_step(&p, "document.getElementById('other').style.background = '#a0a'; 1"));
    EMB_CHECK_EQ_INT((int)cache_of(&p.a).misses, 2);
    pair_close(&p);
}

EMB_TEST(a_moved_group_is_found_in_the_cache_and_drawn_at_the_new_place)
{
    pair p;
    if (!pair_open(&p, PAGE_BASIC, 1.0f)) {
        return;
    }
    (void)pair_step(&p, nullptr);
    EMB_CHECK(pair_step(&p, "var g = document.getElementById('g'); g.style.left = '53px'; g.style.top = '61px'; 1"));
    embi_gfx_gcache_info ci = cache_of(&p.a);
    EMB_CHECK_EQ_INT((int)ci.misses, 1);
    EMB_CHECK(ci.hits >= 1);
    pair_close(&p);
}

/* The group lies in the scrolled page: a scroll moves it. */
#define PAGE_SCROLL                                                                                                            "<!doctype html><body style=\"margin:0;background:#fff\">"                                                                "<div style=\"height:600px;position:relative\">"                                                                          "<div style=\"position:absolute;left:20px;top:150px;opacity:.5\">"                                                        "<div style=\"position:absolute;left:0;top:0;width:24px;height:24px;background:#c00\"></div>"                             "<div style=\"position:absolute;left:12px;top:12px;width:24px;height:24px;background:#00c\"></div></div>"                 "</div></body>"

static void scroll_both(pair *p, float dy)
{
    emb_view_scroll_by(p->a.v, 0.0f, dy);
    emb_view_scroll_by(p->b.v, 0.0f, dy);
}

EMB_TEST(a_scrolled_group_is_a_cache_hit_and_is_drawn_at_the_moved_place)
{
    pair p;
    if (!pair_open(&p, PAGE_SCROLL, 1.0f)) {
        return;
    }
    scroll_both(&p, 100.0f);
    (void)pair_step(&p, nullptr);
    EMB_CHECK_EQ_INT((int)cache_of(&p.a).misses, 1);
    /* The group (y 150..186 on the page) shows at 50..86, then at 20..56: whole in both. */
    scroll_both(&p, 30.0f);
    EMB_CHECK(pair_step(&p, nullptr));
    embi_gfx_gcache_info c1 = cache_of(&p.a);
    EMB_CHECK_EQ_INT((int)c1.misses, 1);
    EMB_CHECK(c1.hits >= 1);
    EMB_CHECK_EQ_INT((int)stats_of(&p.a).render_passes, 1);
    /* Scrolled so that the top of the view cuts it: another picture. */
    scroll_both(&p, 30.0f);
    EMB_CHECK(pair_step(&p, nullptr));
    EMB_CHECK_EQ_INT((int)cache_of(&p.a).misses, 2);
    pair_close(&p);
}

/* Groups inside groups. */
#define PAGE_NESTED                                                                                                        \
    "<!doctype html><body style=\"margin:0;background:#fff\">"                                                            \
    "<div id=o style=\"position:absolute;left:20px;top:20px;width:80px;height:60px;opacity:.7\">"                         \
    "<div style=\"position:absolute;left:0;top:0;width:50px;height:40px;background:#c00\"></div>"                         \
    "<div id=i style=\"position:absolute;left:25px;top:15px;width:50px;height:40px;opacity:.5;background:#00c\">"         \
    "<div style=\"position:absolute;left:5px;top:5px;width:30px;height:20px;background:#0c0\"></div></div></div>"        \
    "</body>"

EMB_TEST(nested_groups_draw_as_before)
{
    pair p;
    if (!pair_open(&p, PAGE_NESTED, 1.0f)) {
        return;
    }
    (void)pair_step(&p, nullptr);
    embi_gfx_gcache_info ci = cache_of(&p.a);
    EMB_CHECK(ci.misses >= 1);
    /* The inner group changes: the outer one is another picture too. */
    EMB_CHECK(pair_step(&p, "document.getElementById('i').style.opacity = '.9'; 1"));
    EMB_CHECK(pair_step(&p, "document.getElementById('o').style.opacity = '.4'; 1"));
    EMB_CHECK(pair_step(&p, "document.body.style.background = '#eef'; 1"));
    EMB_CHECK_EQ_INT((int)stats_of(&p.a).render_passes, 1);
    pair_close(&p);
}

EMB_TEST(a_scaled_view_draws_the_same_pixels)
{
    pair p;
    if (!pair_open(&p, PAGE_NESTED, 1.5f)) {
        return;
    }
    (void)pair_step(&p, nullptr);
    EMB_CHECK(pair_step(&p, "document.body.style.background = '#eef'; 1"));
    EMB_CHECK(cache_of(&p.a).hits >= 1);
    pair_close(&p);
}

#define PAGE_TEXT                                                                                                          \
    "<!doctype html><body style=\"margin:0;background:#fff;font:16px sans-serif\">"                                       \
    "<div id=g style=\"position:absolute;left:12.5px;top:20.25px;opacity:.6\">"                                           \
    "<span style=\"position:absolute;left:0;top:0;color:#000\">Hello</span>"                                              \
    "<span style=\"position:absolute;left:3px;top:4px;color:#c00\">World</span></div></body>"

EMB_TEST(text_in_a_group_layer_draws_as_before)
{
    pair p;
    if (!pair_open(&p, PAGE_TEXT, 1.0f)) {
        return;
    }
    (void)pair_step(&p, nullptr);
    EMB_CHECK(pair_step(&p, "document.body.style.background = '#fef'; 1"));
    EMB_CHECK(cache_of(&p.a).hits >= 1);
    pair_close(&p);
}

EMB_TEST(the_cache_gives_its_textures_back_when_the_view_goes)
{
    host h;
    if (!host_open(&h, PAGE_BASIC, 1.0f, true)) {
        host_close(&h);
        return;
    }
    EMB_CHECK(render_now(&h));
    EMB_CHECK_EQ_INT((int)cache_of(&h).entries, 1);
    EMB_CHECK(cache_of(&h).pool_bytes > 0);
    host_close(&h);
}

#define PAGE_WAVY                                                                                                              "<!doctype html><body style=\"margin:0;background:#fff;font:20px sans-serif\">"                                           "<div id=g style=\"position:absolute;left:10px;top:20px;opacity:.6\">"                                                    "<span style=\"position:absolute;left:0;top:0;white-space:nowrap;text-decoration:underline wavy #c00;"                    "text-decoration-thickness:6px;text-underline-offset:14px\">Squiggle line</span>"                                           "<span style=\"position:absolute;left:30px;top:6px;white-space:nowrap;color:#00c\">overlap</span></div></body>"

EMB_TEST(a_wavy_underline_in_a_group_layer_is_not_cut_by_the_bounds)
{
    pair p;
    if (!pair_open(&p, PAGE_WAVY, 1.0f)) {
        return;
    }
    (void)pair_step(&p, nullptr);
    EMB_CHECK(pair_step(&p, "document.body.style.background = '#eef'; 1"));
    EMB_CHECK(cache_of(&p.a).hits >= 1);
    pair_close(&p);
}

/* Three groups, then frames that redraw only a small box far from them: the layers are not found again by those frames but
 * nothing replaced them, so a later redraw over them finds them. */
#define PAGE_THREE                                                                                                             "<!doctype html><body style=\"margin:0;background:#fff\">"                                                                "<div style=\"position:absolute;left:10px;top:10px;opacity:.5\"><div style=\"position:absolute;width:20px;height:20px;"     "background:#c00\"></div><div style=\"position:absolute;left:10px;top:10px;width:20px;height:20px;background:#00c\">"       "</div></div>"                                                                                                             "<div style=\"position:absolute;left:60px;top:10px;opacity:.5\"><div style=\"position:absolute;width:20px;height:20px;"     "background:#c00\"></div><div style=\"position:absolute;left:10px;top:10px;width:20px;height:20px;background:#00c\">"       "</div></div>"                                                                                                             "<div style=\"position:absolute;left:110px;top:10px;opacity:.5\"><div style=\"position:absolute;width:20px;height:20px;"     "background:#c00\"></div><div style=\"position:absolute;left:10px;top:10px;width:20px;height:20px;background:#00c\">"       "</div></div>"                                                                                                             "<div id=far style=\"position:absolute;left:10px;top:100px;width:8px;height:8px;background:#0a0\"></div></body>"

EMB_TEST(layers_away_from_region_frames_are_still_there_when_the_damage_reaches_them)
{
    pair p;
    if (!pair_open(&p, PAGE_THREE, 1.0f)) {
        return;
    }
    (void)pair_step(&p, nullptr);
    EMB_CHECK_EQ_INT((int)cache_of(&p.a).misses, 1); /* the three groups are one picture: one entry */
    for (int i = 0; i < 10; i++) {
        EMB_CHECK(pair_step(&p, (i & 1) ? "document.getElementById('far').style.background = '#0a0'; 1"
                                         : "document.getElementById('far').style.background = '#a0a'; 1"));
        EMB_CHECK_EQ_INT((int)stats_of(&p.a).render_passes, 1);
    }
    EMB_CHECK(pair_step(&p, "document.body.style.background = '#ffe'; 1"));
    embi_gfx_gcache_info ci = cache_of(&p.a);
    EMB_CHECK_EQ_INT((int)ci.misses, 1);
    EMB_CHECK(ci.hits >= 3);
    EMB_CHECK_EQ_INT((int)stats_of(&p.a).render_passes, 1);
    pair_close(&p);
}

/* ---- an image in a group that finishes loading ---- */

static const char k_png_b64[] =
    "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABAQMAAAAl21bKAAAABGdBTUEAAK/INwWK6QAAAANQTFRFAIAAnPmlkQAAAApJREFUeNpjYAAAAAIAAeUn3vwAAAAZdEVYdFNvZnR3YXJlAEFkb2JlIEltYWdlUmVhZHlxyWU8AAAAAElFTkSuQmCC";
static const char k_img_page[] =
    "<!doctype html><body style=\"margin:0;background:#fff\">"
    "<div style=\"position:absolute;left:20px;top:20px;opacity:.5\">"
    "<img src=\"g.png\" style=\"position:absolute;left:0;top:0;width:30px;height:30px\">"
    "<div style=\"position:absolute;left:20px;top:20px;width:20px;height:20px;background:#00c\"></div></div></body>";
static uint8_t g_png[256];
static size_t g_png_len;

static bool b64_decode(void)
{
    static const char tab[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    uint32_t acc = 0;
    int bits = 0;
    g_png_len = 0;
    for (const char *c = k_png_b64; *c != 0 && *c != '='; c++) {
        const char *q = strchr(tab, *c);
        if (q == nullptr) {
            return false;
        }
        acc = (acc << 6) | (uint32_t)(q - tab);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            g_png[g_png_len++] = (uint8_t)(acc >> bits);
            acc &= (1u << bits) - 1u;
        }
    }
    return true;
}

static bool img_handler(void *user, const char *url, size_t url_len, emb_resource *out)
{
    (void)user;
    (void)url_len;
    const char *tail = strrchr(url, '/');
    tail = tail != nullptr ? tail + 1 : url;
    if (strcmp(tail, "page.html") == 0) {
        out->data = (const uint8_t *)k_img_page;
        out->len = sizeof k_img_page - 1;
        return true;
    }
    if (strcmp(tail, "g.png") == 0) {
        out->data = g_png;
        out->len = g_png_len;
        return true;
    }
    return false;
}

EMB_TEST(an_image_in_a_group_that_finishes_loading_invalidates_the_layer)
{
    host h;
    memset(&h, 0, sizeof h);
    h.g = embi_gpu_create(nullptr, false);
    if (h.g == nullptr) {
        emb_test_cur_skip = "no GPU device";
        return;
    }
    h.dev = embi_gpu_device(h.g);
    EMB_REQUIRE(b64_decode());
    h.rt = emb_runtime_create(nullptr);
    EMB_REQUIRE(h.rt != nullptr);
    EMB_REQUIRE(emb_runtime_set_resource_handler(h.rt, "mem", img_handler, nullptr));
    emb_view_desc d;
    memset(&d, 0, sizeof d);
    d.size = sizeof d;
    d.mode = EMB_VIEW_OFFSCREEN;
    d.width = VW;
    d.height = VH;
    d.scale = 1.0f;
    d.device = h.dev;
    h.v = emb_view_create(h.rt, &d);
    EMB_REQUIRE(h.v != nullptr);
    EMB_CHECK(emb_view_load_url(h.v, "mem://site/page.html"));
    bool green = false;
    for (int i = 0; i < 200 && !green; i++) {
        (void)render_now(&h);
        uint8_t *px = readback(&h);
        EMB_REQUIRE(px != nullptr);
        const uint8_t *q = px + ((size_t)35 * VW + 35) * 4u; /* inside the image, outside the blue box: green at half opacity */
        green = q[1] > 150 && q[0] < 170 && q[2] < 170;
        SDL_free(px);
        if (!green) {
            SDL_Delay(10);
        }
    }
    EMB_CHECK(green); /* a stale layer would keep what it drew before the image came */
    EMB_CHECK(cache_of(&h).misses >= 1);
    emb_view_destroy(h.v);
    h.v = nullptr;
    EMB_CHECK(emb_runtime_set_resource_handler(h.rt, "mem", nullptr, nullptr));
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
