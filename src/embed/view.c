/*
 * Views (W4e, ember.h "views"): creation, loading, the update pipeline (style, layout,
 * display list, damage), the offscreen render entry, scrolling input and stats.
 *
 * Pipeline per update. If the document or the viewport changed, the document is restyled and laid out (doc.c). If
 * anything the paint depends on changed (a layout, a scroll, a scrollbar fade, a scheme, a size), the display list is
 * built into the list not on screen, its scrollbars are appended, and the damage is computed against the list on
 * screen (damage.c). A layout invalidates the list on screen (its text runs belong to the old layout), so the next
 * damage is the whole view. The renderer then replays the list into the view's texture (gfx.c), damage rects only.
 */
#include "embed_int.h"

#include "embed/frames.h"
#include "embed/input_int.h"
#include "embed/script_int.h"
#include "base/clock.h"
#include "embed/frame.h"
#include "bindings/observers.h"
#include "canvas/canvas.h"
#include "embed/url.h"
#include "embed/resource_int.h"
#include "embed/netload.h"
#include "loader/loader.h"
#include "layout/text_shim.h"
#include "paint/damage.h"
#include "paint/paint.h"
#include "layout/layout.h"

#include <math.h>
#include <stddef.h>
#include <string.h>

#include <SDL3/SDL_platform.h>
#include <SDL3/SDL_stdinc.h>
#include <SDL3/SDL_timer.h>

#define EMBI_VIEW_DEFAULT_W 800u
#define EMBI_VIEW_DEFAULT_H 600u

/* The smallest view (device px) whose damage after a layout is a compare of the lists. */
#define LAYOUT_DIFF_MIN_PX 1000000u

static double ticks_ms(void)
{
    return (double)SDL_GetTicks();
}

static double ticks_to_ms(uint64_t ticks)
{
    return (double)ticks * 1000.0 / (double)SDL_GetPerformanceFrequency();
}

/* The focus ring color of outline-style: auto: #1A73E8, packed as the paint colors are (0xAABBGGRR). */
#define EMBI_VIEW_FOCUS 0xFFE8731Au

/* The device size of the view's texture for a CSS size and a scale (at least 1 px per side). */
static uint32_t device_px(uint32_t css, float scale)
{
    float px = ceilf((float)css * scale);
    if (!(px >= 1.0f)) {
        return 1;
    }
    return px > 16384.0f ? 16384u : (uint32_t)px;
}

/* ------------------------------------------------------------------ callbacks for the document and the GPU side */

/* The renderer of v, with its loader callbacks pointed at v: the frames of a view share their root's renderer (IF1), so each
 * one sets itself before its images are measured, painted or drawn. */
static embi_gfx *gfx_of(emb_view *v)
{
    if (v->gfx != nullptr) {
        embi_gfx_set_user(v->gfx, v);
    }
    return v->gfx;
}

/* The style engine the renderer's SVG images are styled with: the root view's, which outlives every frame (the images are
 * shared by the frames and released only with the root). */
static struct embi_style_engine *svg_engine(emb_view *v)
{
    return embi_doc_style_engine(embi_frames_root(v)->doc);
}

/* The document's loader (stylesheets, @import): an http(s) URL goes over the network. One that has not arrived is pending (the
 * view's thread does not wait): the document load is suspended on a render-blocking sheet, later sheets are collected again,
 * and both happen when it arrives. */
static bool view_fetch(void *user, embi_str url, uint8_t **data, size_t *len)
{
    emb_view *v = user;
    if (!embi_netload_scheme_ok(v, url)) {
        return false;
    }
    if (embi_netload_claims(v, url)) {
        return embi_netload_get(v, url, EMBI_NL_SHEET, data, len, nullptr) == EMBI_NL_OK;
    }
    return embi_rt_fetch(v->rt, url, data, len);
}

/* Scripts: the source of one that has arrived (the callers check embi_netload_state first and never run a pending one). */
static bool view_fetch_script(void *user, embi_str url, uint8_t **data, size_t *len)
{
    emb_view *v = user;
    if (!embi_netload_scheme_ok(v, url)) {
        return false;
    }
    if (embi_netload_claims(v, url)) {
        return embi_netload_get(v, url, 0, data, len, nullptr) == EMBI_NL_OK;
    }
    return embi_rt_fetch(v->rt, url, data, len);
}

static void doc_load_done(void *user, const embi_doc_times *t, bool ok);

/* Whether url is a network resource that is still downloading (its download starts if nobody asked yet). */
static bool view_net_pending(void *user, embi_str url)
{
    emb_view *v = user;
    return embi_netload_claims(v, url) && embi_netload_scheme_ok(v, url) &&
           embi_netload_state(v, url) == EMBI_NL_PENDING;
}

/* Images (the renderer's loader): an http(s) image that has not arrived is pending, not failed. */
static bool view_fetch_image(void *user, embi_str url, uint8_t **data, size_t *len)
{
    emb_view *v = user;
    if (!embi_netload_scheme_ok(v, url)) {
        embi_netload_refuse_image(v, url);
        return false;
    }
    if (embi_netload_claims(v, url)) {
        return embi_netload_get(v, url, EMBI_NL_IMAGE, data, len, nullptr) == EMBI_NL_OK;
    }
    return embi_rt_fetch(v->rt, url, data, len);
}

/* Prefetch (the link hrefs of the document): a network URL starts downloading before the parser needs it. */
static void view_prefetch(void *user, embi_str url)
{
    emb_view *v = user;
    if (embi_netload_claims(v, url) && embi_netload_scheme_ok(v, url)) {
        embi_netload_prefetch(v, url);
    }
}

static uint32_t view_pending_count(void *user)
{
    return embi_netload_pending_count(user);
}

static bool view_fetch_font(void *user, embi_str url, uint8_t **data, size_t *len)
{
    emb_view *v = user;
    if (!embi_netload_scheme_ok(v, url)) {
        return false;
    }
    if (embi_netload_claims(v, url)) {
        return embi_netload_get(v, url, EMBI_NL_FONT, data, len, nullptr) == EMBI_NL_OK;
    }
    return embi_rt_fetch_font(v->rt, url, data, len);
}

static bool view_image_size(void *user, embi_str url, float *w, float *h, bool *has_ratio)
{
    emb_view *v = user;
    if (!embi_view_gfx_ready(v)) {
        return false;
    }
    embi_gfx_set_style_engine(gfx_of(v), svg_engine(v));
    return embi_gfx_image_size(gfx_of(v), url, w, h, has_ratio);
}

static const struct embi_svg_image *view_svg_image(void *user, embi_str url)
{
    emb_view *v = user;
    if (!embi_view_gfx_ready(v)) {
        return nullptr;
    }
    if ((url.len > 12 && memcmp(url.ptr, "ember-frame:", 12) == 0) ||
        (url.len > 13 && memcmp(url.ptr, "ember-canvas:", 13) == 0)) {
        return nullptr; /* the pictures of frames and canvases are textures, not images to fetch */
    }
    embi_gfx_set_style_engine(gfx_of(v), svg_engine(v));
    return embi_gfx_svg_image(gfx_of(v), url);
}

static embi_str view_resolve(void *user, embi_str raw)
{
    emb_view *v = user;
    return embi_doc_resolve(v->doc, raw);
}

#if EMBER_CANVAS
/* R4b: what a canvas needs from the view. */
static void canvas_dirty(void *user)
{
    emb_view *v = user;
    v->paint_other = v->paint_ext = true; /* the canvas is not a paint property the layout tracks */
    v->paint_dirty = true;
}

static bool canvas_pixels(void *user, embi_str url, const uint8_t **px, uint32_t *w, uint32_t *h)
{
    emb_view *v = user;
    return embi_view_gfx_ready(v) && embi_gfx_image_pixels(gfx_of(v), url, px, w, h);
}

static uint32_t canvas_image_gen(void *user)
{
    emb_view *v = user;
    return embi_view_gfx_ready(v) ? embi_gfx_image_generation(v->gfx) : 0;
}

static embi_canvas_gpu *canvas_gpu(void *user)
{
    emb_view *v = user;
    return embi_view_gfx_ready(v) ? embi_gfx_canvas(v->gfx) : nullptr;
}

void embi_view_canvas_env(emb_view *v, embi_canvas_env *e)
{
    memset(e, 0, sizeof *e);
    e->user = v;
    /* Not embi_view_gfx_ready here: this runs when a document's bindings are set up, and a windowed view's GPU device
     * should wait until a canvas is really made (canvas_gpu). */
    e->gpu = v->gfx != nullptr ? embi_gfx_canvas(v->gfx) : nullptr;
    e->gpu_get = canvas_gpu;
    e->text = v->rt->text;
    e->dirty = canvas_dirty;
    e->image_pixels = canvas_pixels;
    e->image_gen = canvas_image_gen;
}
#endif

/* ------------------------------------------------------------------ texture and sizes */

/* The mip levels of a w x h texture of the view: a full chain with EMB_VIEW_MIPMAPS, else one level. */
static uint32_t view_levels(const emb_view *v, uint32_t w, uint32_t h)
{
    if ((v->flags & EMB_VIEW_MIPMAPS) == 0 || (v->flags & EMB_VIEW_NO_TEXTURE) != 0) {
        return 1;
    }
    uint32_t m = w > h ? w : h;
    uint32_t levels = 1;
    while (m > 1) {
        m >>= 1;
        levels++;
    }
    return levels;
}

/* Makes the view's texture the given device size. A new texture holds nothing, so the next damage is the whole view. */
static void set_texture_size(emb_view *v, uint32_t dw, uint32_t dh)
{
    const bool no_texture = (v->flags & EMB_VIEW_NO_TEXTURE) != 0;
    if ((v->tex != nullptr || no_texture) && v->dev_w == dw && v->dev_h == dh) {
        return;
    }
    if (no_texture) {
        /* The view draws only into the host's rectangles (emb_view_render_to): its size is kept, and nothing is made. */
        v->dev_w = dw;
        v->dev_h = dh;
        v->force_full = true;
        v->paint_dirty = true;
        return;
    }
    if (v->gfx == nullptr) {
        /* A windowed view before its GPU device: the texture is made at embi_view_gfx_ready, at this size. */
        v->dev_w = dw;
        v->dev_h = dh;
        v->paint_dirty = true;
        v->paint_other = v->paint_ext = true;
        return;
    }
    embi_gfx_texture_destroy(v->gfx, v->tex);
    /* A frame's texture is drawn by its parent and a window's by the present: the renderer samples both. */
    const bool sampled = embi_frames_parent(v) != nullptr || v->mode == EMB_VIEW_WINDOWED;
    v->tex = embi_gfx_texture_create(v->gfx, dw, dh, sampled, view_levels(v, dw, dh));
    if (v->tex == nullptr) {
        embi_rt_log(v->rt, EMB_LOG_ERROR, "the view's texture (%ux%u px) could not be created", (unsigned)dw, (unsigned)dh);
    }
    v->dev_w = dw;
    v->dev_h = dh;
    v->force_full = v->hard_full = true;
    v->have_prev = false;
    v->prev_diff = false;
    v->paint_dirty = true;
    v->paint_other = v->paint_ext = true;
}

static void sync_doc_viewport(emb_view *v)
{
    embi_doc_set_viewport(v->doc, (float)v->css_w, (float)v->css_h, v->scale, v->scheme == EMB_SCHEME_DARK);
}

/* The renderer of the view (pipelines, atlas, layer pool) on its GPU device. */
/* The renderer is made without the text engine so that it can be made on a thread (create_gfx_start) while the
 * view builds its document; create_gfx_finish joins and hooks the text engine in. */
typedef struct gfx_job {
    embi_gfx_cfg cfg;
    embi_gfx *gfx;
    double ms;
    SDL_Thread *thread;
    /* The view target (offscreen views): made by a thread of its own, since it needs only the device (FP2b). */
    SDL_GPUDevice *dev;
    uint32_t tex_w, tex_h;
    SDL_GPUTexture *tex;
    uint32_t levels;
    SDL_Thread *tex_thread;
} gfx_job;

static int SDLCALL tex_job_main(void *arg)
{
    gfx_job *j = arg;
    j->tex = embi_gfx_texture_create_on(j->dev, j->cfg.format, j->tex_w, j->tex_h, false, j->levels); /* an offscreen root view's */
    return 0;
}

static int SDLCALL gfx_job_main(void *arg)
{
    gfx_job *j = arg;
    uint64_t tp = SDL_GetPerformanceCounter();
    j->gfx = embi_gfx_create(&j->cfg);
    j->ms = ticks_to_ms(SDL_GetPerformanceCounter() - tp);
    return 0;
}

static void create_gfx_start(emb_view *v, gfx_job *j, bool threaded, uint32_t tex_w, uint32_t tex_h)
{
    memset(j, 0, sizeof *j);
    j->cfg.gpu = v->gpu;
    j->cfg.format = v->fmt;
    if (v->mode == EMB_VIEW_WINDOWED) {
        j->cfg.format = SDL_GetGPUSwapchainTextureFormat(v->dev, v->window);
        v->fmt = j->cfg.format;
    }
    j->cfg.text = nullptr;
    j->cfg.image_bytes = v->rt->image_bytes;
    j->cfg.user = v;
    j->cfg.fetch = view_fetch_image;
    j->cfg.pending_count = view_pending_count;
    j->cfg.resolve = view_resolve;
    j->levels = view_levels(v, tex_w, tex_h);
    if (threaded) {
        j->dev = v->dev;
        j->tex_w = tex_w;
        j->tex_h = tex_h;
        j->thread = SDL_CreateThread(gfx_job_main, "ember-gfx-create", j);
        if (j->thread != nullptr && (v->flags & EMB_VIEW_NO_TEXTURE) == 0) {
            j->tex_thread = SDL_CreateThread(tex_job_main, "ember-view-tex", j);
        }
    }
    if (j->thread == nullptr) {
        gfx_job_main(j);
    }
}

static bool create_gfx_finish(emb_view *v, gfx_job *j)
{
    if (j->thread != nullptr) {
        SDL_WaitThread(j->thread, nullptr);
        j->thread = nullptr;
    }
    if (j->tex_thread != nullptr) {
        SDL_WaitThread(j->tex_thread, nullptr);
        j->tex_thread = nullptr;
    }
    v->gfx = j->gfx;
    if (v->gfx == nullptr) {
        if (j->tex != nullptr) {
            SDL_ReleaseGPUTexture(v->dev, j->tex);
            j->tex = nullptr;
        }
        embi_rt_log(v->rt, EMB_LOG_ERROR, "the renderer could not be created");
        return false;
    }
    embi_gfx_attach_text(v->gfx, v->rt->text);
    embi_gfx_set_frame_lookup(v->gfx, embi_frames_texture, v); /* IF1: the iframes' pictures */
    v->st.gpu_pipelines_ms = j->ms;
    return true;
}

static bool create_gfx(emb_view *v)
{
    gfx_job j;
    create_gfx_start(v, &j, false, 0, 0);
    return create_gfx_finish(v, &j);
}

bool embi_view_gfx_ready(emb_view *v)
{
    if (v->gfx != nullptr) {
        return true;
    }
    if (embi_frames_parent(v) != nullptr) {
        /* A frame: the root's renderer, made by the root when it is windowed. */
        if (!embi_view_gfx_ready(embi_frames_root(v))) {
            return false;
        }
        embi_view_child_gfx(v);
        return v->gfx != nullptr;
    }
    if (v->failed || v->mode != EMB_VIEW_WINDOWED) {
        return false;
    }
    /* A windowed view: the device was left until now so that the page could load while the driver started. */
    uint32_t dw = v->dev_w, dh = v->dev_h;
    if (!embi_window_gpu_open(v) || !create_gfx(v)) {
        v->failed = true;
        return false;
    }
    v->dev_w = 0;
    v->dev_h = 0;
    set_texture_size(v, dw, dh);
    if (v->tex == nullptr) {
        embi_rt_log(v->rt, EMB_LOG_ERROR, "the view texture could not be created");
        v->failed = true;
        return false;
    }
    return true;
}

/* ------------------------------------------------------------------ lifetime */

/* The view's document state, with the view's loaders. */
static void make_doc(emb_view *v, bool no_script)
{
    embi_doc_cb cb = {v, view_fetch, view_image_size, v};
    v->doc = embi_doc_create(v->rt->text, v->rt->fonts, &cb);
    embi_doc_set_net(v->doc, view_fetch_script, view_pending_count, view_prefetch, view_net_pending);
    embi_doc_set_load_done(v->doc, doc_load_done);
    embi_doc_set_font_fetch(v->doc, view_fetch_font);
    embi_doc_set_svg_image(v->doc, view_svg_image);
    if (no_script && v->doc != nullptr) {
        embi_doc_set_scripting(v->doc, false);
    }
    sync_doc_viewport(v);
    embi_doc_prime_env(v->doc);
}

emb_view *embi_view_new_child(emb_view *parent)
{
    emb_view *v = embi_alloc(sizeof *v);
    memset(v, 0, sizeof *v);
    v->rt = parent->rt;
    v->mode = EMB_VIEW_OFFSCREEN;
    v->scheme = parent->scheme;
    v->text_aa = EMB_TEXT_AA_GRAY; /* a frame's texture is transparent where its document paints nothing */
    v->text_hinting = parent->text_hinting;
    v->css_w = 300; /* the default object size of an iframe; the parent's layout sets the real one */
    v->css_h = 150;
    v->scale = parent->scale;
    v->raster = parent->raster;
    v->st.size = sizeof v->st;
    v->fmt = parent->fmt;
    v->force_full = v->hard_full = true;
    v->paint_dirty = true;
    v->paint_other = v->paint_ext = true;
    embi_damage_init(&v->damage);
    embi_dl_init(&v->dl[0]);
    embi_dl_init(&v->dl[1]);
    if (!embi_frames_adopt(v, parent)) {
        embi_damage_free(&v->damage);
        embi_free(v, sizeof *v);
        return nullptr;
    }
    make_doc(v, parent->doc != nullptr && !embi_doc_scripting(parent->doc));
    if (v->doc == nullptr) {
        emb_view_destroy(v);
        return nullptr;
    }
    embi_view_child_gfx(v);
    return v;
}

void embi_view_child_gfx(emb_view *v)
{
    emb_view *root = embi_frames_root(v);
    if (v->gfx == nullptr && root != v && root->gfx != nullptr) {
        v->gfx = root->gfx;
        v->fmt = root->fmt;
        v->gpu = root->gpu;
        v->dev = root->dev;
        v->raster = root->raster;
        v->dev_w = 0;
        v->dev_h = 0;
        set_texture_size(v, device_px(v->css_w, embi_view_draw_scale(v)), device_px(v->css_h, embi_view_draw_scale(v)));
    }
}

void embi_view_set_child_size(emb_view *v, uint32_t css_w, uint32_t css_h)
{
    emb_view *root = embi_frames_root(v);
    v->css_w = css_w > 0 ? css_w : 1;
    v->css_h = css_h > 0 ? css_h : 1;
    if (v->scale != root->scale || v->raster != root->raster || v->scheme != root->scheme ||
        v->text_hinting != root->text_hinting) {
        v->scale = root->scale;
        v->raster = root->raster;
        v->scheme = root->scheme;
        v->text_hinting = root->text_hinting;
        v->force_full = v->hard_full = true;
    }
    sync_doc_viewport(v);
    set_texture_size(v, device_px(v->css_w, embi_view_draw_scale(v)), device_px(v->css_h, embi_view_draw_scale(v)));
    v->paint_dirty = true;
    v->paint_other = v->paint_ext = true;
}

emb_view *emb_view_create(emb_runtime *rt, const emb_view_desc *desc)
{
    if (desc == nullptr || rt == nullptr) {
        return nullptr;
    }
    emb_view *v = embi_alloc(sizeof *v);
    memset(v, 0, sizeof *v);
    v->rt = rt;
    v->mode = desc->mode;
    v->scheme = desc->scheme;
    if (desc->size >= offsetof(emb_view_desc, text_aa) + sizeof desc->text_aa) {
        v->text_aa = desc->text_aa;
    }
    if (desc->size >= offsetof(emb_view_desc, text_hinting) + sizeof desc->text_hinting &&
        (unsigned)desc->text_hinting <= (unsigned)EMB_TEXT_HINTING_NONE) {
        v->text_hinting = desc->text_hinting;
    }
    if (desc->size >= offsetof(emb_view_desc, transparent) + sizeof desc->transparent) {
        v->transparent = desc->mode == EMB_VIEW_OFFSCREEN && desc->transparent;
    }
    v->css_w = desc->width > 0 ? desc->width : EMBI_VIEW_DEFAULT_W;
    v->css_h = desc->height > 0 ? desc->height : EMBI_VIEW_DEFAULT_H;
    v->scale = desc->scale > 0.0f ? desc->scale : 1.0f;
    v->raster = 1.0f;
    if (desc->size >= offsetof(emb_view_desc, flags) + sizeof desc->flags && desc->mode == EMB_VIEW_OFFSCREEN) {
        v->flags = desc->flags;
    }
    v->st.size = sizeof v->st;
    v->st.runtime_init_ms = rt->runtime_init_ms;
    v->fmt = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    v->force_full = v->hard_full = true;
    v->paint_dirty = true;
    v->paint_other = v->paint_ext = true;
    embi_damage_init(&v->damage);
    embi_dl_init(&v->dl[0]);
    embi_dl_init(&v->dl[1]);

    uint32_t dev_w = 0, dev_h = 0;
    if (v->mode == EMB_VIEW_OFFSCREEN) {
        if (desc->size >= offsetof(emb_view_desc, format) + sizeof desc->format) {
            /* 0 is the default format (RGBA8, which may also be named); the other accepted one is BGRA. */
            if (desc->format == SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM) {
                v->fmt = SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM;
            } else if (desc->format != 0 && desc->format != SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM) {
                embi_rt_log(rt, EMB_LOG_ERROR, "emb_view_create: unsupported format");
                emb_view_destroy(v);
                return nullptr;
            }
        }
        if (desc->device == nullptr) {
            embi_rt_log(rt, EMB_LOG_ERROR, "emb_view_create: offscreen mode needs a device");
            emb_view_destroy(v);
            return nullptr;
        }
        v->gpu = embi_gpu_create(desc->device, false);
        v->gpu_owned = false;
        v->dev = desc->device;
        dev_w = device_px(v->css_w, embi_view_draw_scale(v));
        dev_h = device_px(v->css_h, embi_view_draw_scale(v));
    } else {
        if (!embi_window_open(v, desc)) {
            emb_view_destroy(v);
            return nullptr;
        }
        int lw = 0, lh = 0, pw = 0, ph = 0;
        SDL_GetWindowSize(v->window, &lw, &lh);
        SDL_GetWindowSizeInPixels(v->window, &pw, &ph);
        v->css_w = lw > 0 ? (uint32_t)lw : v->css_w;
        v->css_h = lh > 0 ? (uint32_t)lh : v->css_h;
        dev_w = pw > 0 ? (uint32_t)pw : v->css_w;
        dev_h = ph > 0 ? (uint32_t)ph : v->css_h;
        v->scale = (float)dev_w / (float)v->css_w;
    }
    if (v->mode == EMB_VIEW_OFFSCREEN && v->gpu == nullptr) {
        embi_rt_log(rt, EMB_LOG_ERROR, "emb_view_create: no GPU device");
        emb_view_destroy(v);
        return nullptr;
    }

    /* The pipelines and buffers are made on a thread while the document (the UA sheet, the style engine) is built. */
    gfx_job gj;
    memset(&gj, 0, sizeof gj);
    if (v->mode == EMB_VIEW_OFFSCREEN) {
        create_gfx_start(v, &gj, true, dev_w, dev_h);
    }

    make_doc(v, desc->size >= offsetof(emb_view_desc, no_script) + sizeof desc->no_script && desc->no_script);
    if (v->mode == EMB_VIEW_OFFSCREEN && !create_gfx_finish(v, &gj)) {
        emb_view_destroy(v);
        return nullptr;
    }
    v->dev_w = 0;
    v->dev_h = 0;
    if (gj.tex != nullptr) {
        /* The target made by the thread (the same as set_texture_size would make). */
        v->tex = gj.tex;
        v->dev_w = dev_w;
        v->dev_h = dev_h;
        v->force_full = v->hard_full = true;
        v->have_prev = false;
        v->prev_diff = false;
        v->paint_dirty = true;
        v->paint_other = v->paint_ext = true;
    }
    set_texture_size(v, dev_w, dev_h);
    if (v->mode == EMB_VIEW_OFFSCREEN && v->tex == nullptr && (v->flags & EMB_VIEW_NO_TEXTURE) == 0) {
        embi_rt_log(rt, EMB_LOG_ERROR, "emb_view_create: the view texture could not be created");
        emb_view_destroy(v);
        return nullptr;
    }
    if (v->mode == EMB_VIEW_WINDOWED) {
        embi_view_apply_title(v);
    }
    return v;
}

void emb_view_destroy(emb_view *v)
{
    if (v == nullptr) {
        return;
    }
    /* IF1: the frames first (they share this view's renderer). A frame keeps its root's renderer and device. */
    const bool child = embi_frames_parent(v) != nullptr;
    embi_frames_destroy(v);
    SDL_free(v->defer_html);
    SDL_free(v->defer_base);
    embi_netload_detach(v); /* the network thread posts to the view's document: stop before it goes */
    embi_input_destroy(v); /* unpins the nodes while the document (and its binding context) still exists */
    if (!child) {
        embi_gfx_svg_clear(v->gfx); /* the parsed SVG images are styled by the document's engine: they go first */
#if EMBER_SVG
        embi_svg_pcache_free(); /* the parsed path strings of this thread's paints */
#endif
    }
    if (v->doc != nullptr) {
        embi_doc_destroy(v->doc);
        v->doc = nullptr;
    }
    embi_netload_free(v); /* after the document: its tasks that hold a record are dropped with its loop */
    if (v->gfx != nullptr) {
        embi_gfx_texture_destroy(v->gfx, v->tex);
        v->tex = nullptr;
        embi_gfx_texture_destroy(v->gfx, v->bk_tex);
        v->bk_tex = nullptr;
        if (!child) {
            embi_gfx_destroy(v->gfx);
        }
        v->gfx = nullptr;
    }
    SDL_free(v->tracks);
    SDL_free(v->sbs_buf);
    SDL_free(v->tail_buf);
    embi_damage_free(&v->damage);
    embi_dl_free(&v->dl[0]);
    embi_dl_free(&v->dl[1]);
    /* SDL's order: the window leaves the device, the device goes, then the window and the video subsystem. */
    if (v->mode == EMB_VIEW_WINDOWED) {
        embi_window_release(v);
    }
    /* The device of an offscreen view is the host's: embi_gpu_destroy leaves it alone. A frame's is its root's. */
    if (!child) {
        embi_gpu_destroy(v->gpu);
    }
    if (v->mode == EMB_VIEW_WINDOWED) {
        embi_window_close(v);
    }
    SDL_free(v->fallback_title);
    embi_free(v, sizeof *v);
}

SDL_GPUTexture *emb_view_texture(const emb_view *view)
{
    return view != nullptr ? view->tex : nullptr;
}

const char *emb_view_title(const emb_view *view)
{
    return view != nullptr && view->doc != nullptr ? embi_doc_title(view->doc) : "";
}

/* ------------------------------------------------------------------ loading */

bool emb_view_load_html(emb_view *view, const char *html, size_t len, const char *base_url)
{
    if (view == nullptr || (html == nullptr && len > 0) || len > UINT32_MAX) {
        return false;
    }
    if (view->doc != nullptr && embi_doc_script_running(view->doc)) {
        /* Called from inside a script of the current document (a navigation hook): the load waits for the script to return, and the call returns true. */
        char *h = SDL_malloc(len + 1);
        char *b = base_url != nullptr ? SDL_strdup(base_url) : nullptr;
        if (h == nullptr || (base_url != nullptr && b == nullptr)) {
            SDL_free(h);
            SDL_free(b);
            return false;
        }
        if (len > 0) {
            memcpy(h, html, len);
        }
        h[len] = '\0';
        SDL_free(view->defer_html);
        SDL_free(view->defer_base);
        view->defer_html = h;
        view->defer_len = len;
        view->defer_base = b;
        view->defer_has = true;
        return true;
    }
    embi_frames_doc_begin(view); /* IF1: the old document's frames go; the new one has a new window id */
    embi_input_reset(view); /* the hover, press and focus of the old document go before its binding context does */
    embi_netload_reset(view); /* the network loads of the old document (and a navigation still in flight) are over */
    size_t base_len = base_url != nullptr ? strlen(base_url) : 0;
    if (base_len > UINT32_MAX) {
        return false;
    }
    embi_str base = base_url != nullptr ? (embi_str){base_url, (uint32_t)base_len} : (embi_str){"", 0};
    /* The images of the previous document are not the new document's, even for the same URL. A frame shares the cache of its
     * root's renderer with the other documents of the tree: it keeps it. */
    if (view->gfx != nullptr && embi_frames_parent(view) == nullptr) {
        embi_gfx_reset_images(view->gfx);
    } else if (view->gfx != nullptr) {
        embi_gfx *gx = gfx_of(view); /* the frame's old document resolves its URLs */
        embi_gfx_forget_images(gx, &view->dl[0]);
        embi_gfx_forget_images(gx, &view->dl[1]);
    }
    view->net_doc = view->net_doc_next; /* decided before parsing, so the inline scripts see it */
    view->net_doc_next = false;
    embi_doc_times tm;
    memset(&tm, 0, sizeof tm);
    /* A page from the network may be suspended on a script or a stylesheet: the view then keeps showing what it showed (the
     * frame in its texture) until the document finishes and embi_view_load_done starts the new one. */
    embi_doc_load_status st = embi_doc_load_begin(view->doc, (embi_str){html != nullptr ? html : "", (uint32_t)len}, base, &tm);
    if (st == EMBI_DOC_LOAD_SUSPENDED || st == EMBI_DOC_LOAD_GONE) {
        return true; /* gone: a nested load replaced this document and reports for itself */
    }
    embi_view_load_done(view, &tm, st != EMBI_DOC_LOAD_FAILED);
    return st != EMBI_DOC_LOAD_FAILED;
}

void embi_view_run_deferred_load(void *vp)
{
    emb_view *view = vp;
    if (view == nullptr || !view->defer_has) {
        return;
    }
    char *h = view->defer_html;
    char *b = view->defer_base;
    size_t n = view->defer_len;
    view->defer_html = nullptr;
    view->defer_base = nullptr;
    view->defer_has = false;
    (void)emb_view_load_html(view, h, n, b);
    SDL_free(h);
    SDL_free(b);
}

/* A document finished loading (the end of emb_view_load_html, or later when it was suspended): the new picture replaces the old. */
void embi_view_load_done(emb_view *view, const embi_doc_times *tm, bool ok)
{
    (void)ok;
    view->st.parse_ms = tm->parse_ms;
    view->st.script_realm_ms = tm->script_realm_ms;
    view->st.script_compile_ms = tm->script_compile_ms;
    view->st.script_run_ms = tm->script_run_ms;
    view->st.style_ms = tm->style_ms;
    view->st.layout_ms = tm->layout_ms;
    view->st.stylesheets_ms = tm->sheets_ms;
    view->st.fonts_ms = ticks_to_ms(embi_tshim_first_ticks());
    view->have_prev = false;
    view->prev_diff = false;
    view->force_full = view->hard_full = true;
    view->paint_dirty = true;
    view->paint_other = view->paint_ext = true;
    view->anim.active = false;
    view->ntracks = 0;
    if (view->mode == EMB_VIEW_WINDOWED) {
        embi_view_apply_title(view);
    }
}

static void doc_load_done(void *user, const embi_doc_times *t, bool ok)
{
    emb_view *view = user;
    if (!ok) {
        /* A load that finished later and could not be laid out: the caller of emb_view_load_html has long returned, so the
         * view shows the same error page a failed main document gets. */
        embi_str u = embi_doc_url(view->doc);
        char *url = SDL_strndup(u.ptr, u.len);
        embi_rt_log(view->rt, EMB_LOG_WARN, "cannot show %s: the page could not be laid out", url);
        embi_netload_show_error(view, url, "the page could not be laid out");
        SDL_free(url);
        return;
    }
    embi_view_load_done(view, t, ok);
}

bool emb_view_load_url(emb_view *view, const char *url)
{
    if (view == nullptr || url == nullptr) {
        return false;
    }
    size_t url_len = strlen(url);
    if (url_len > UINT32_MAX) {
        return false;
    }
    embi_str u = {url, (uint32_t)url_len};
    embi_str scheme;
    if (!embi_url_scheme(u, &scheme)) {
        /* A bare path (relative paths resolve against the current directory): its file: URL is the document's URL. */
        size_t cap = embi_url_from_bare_path(u, nullptr, 0) + 1;
        char *furl = SDL_malloc(cap);
        if (furl == nullptr) {
            return false;
        }
        embi_url_from_bare_path(u, furl, cap);
        bool ok = emb_view_load_url(view, furl);
        SDL_free(furl);
        return ok;
    }
    if (embi_netload_claims(view, u)) {
        /* An http(s) page: the request starts now and the old document stays until the response is in (the load then runs
         * on the view's thread, from the event queue). */
        return embi_netload_navigate(view, u);
    }
    uint8_t *bytes = nullptr;
    size_t blen = 0;
    embi_sb mime = {nullptr, 0, 0};
    uint64_t t0 = SDL_GetPerformanceCounter();
    bool fetched;
    if (embi_url_scheme_is(scheme, "file") || embi_url_scheme_is(scheme, "data") || embi_url_scheme_is(scheme, "blob")) {
        fetched = embi_rt_fetch(view->rt, u, &bytes, &blen);
    } else {
        /* A handler's response carries its Content-Type: its charset is the transport label of the sniffing. */
        fetched = embi_rt_load(view->rt, u, &bytes, &blen, &mime);
    }
    if (!fetched) {
        embi_sb_free(&mime);
        return false;
    }
    double fetch_ms = ticks_to_ms(SDL_GetPerformanceCounter() - t0);
    bool ok = embi_view_load_bytes(view, bytes, blen, &mime, url);
    embi_sb_free(&mime);
    view->st.fetch_ms = fetch_ms;
    SDL_free(bytes);
    return ok;
}

bool embi_view_load_bytes(emb_view *view, const uint8_t *bytes, size_t blen, const embi_sb *mime, const char *base_url)
{
    /* The parser takes UTF-8: sniff the encoding (BOM, Content-Type charset, meta charset). Without any of them the
     * document is UTF-8, not windows-1252: files and app:// bundles are overwhelmingly UTF-8. */
    embi_str label = {nullptr, 0};
    embi_mime mt = {0};
    if (mime != nullptr && mime->len > 0 && embi_mime_parse((embi_str){mime->data, (uint32_t)mime->len}, &mt)) {
        label = embi_mime_param_value(&mt, EMBI_STR("charset"));
    }
    embi_sb utf8 = {nullptr, 0, 0};
    embi_decode_document_fb(bytes, blen, label, embi_encoding_named("utf-8"), &utf8, nullptr);
    embi_mime_free(&mt);
    bool ok = emb_view_load_html(view, utf8.len ? utf8.data : "", utf8.len, base_url);
    embi_sb_free(&utf8);
    return ok;
}

/* ------------------------------------------------------------------ viewport and presentation settings */

void emb_view_resize(emb_view *view, uint32_t width, uint32_t height)
{
    if (view == nullptr) {
        return;
    }
    if (view->mode == EMB_VIEW_WINDOWED) {
        if (width > 0 && height > 0) {
            SDL_SetWindowSize(view->window, (int)width, (int)height);
        }
        return;
    }
    if (width > 0) {
        view->css_w = width;
    }
    if (height > 0) {
        view->css_h = height;
    }
    sync_doc_viewport(view);
    set_texture_size(view, device_px(view->css_w, embi_view_draw_scale(view)), device_px(view->css_h, embi_view_draw_scale(view)));
}

void emb_view_set_scale(emb_view *view, float scale)
{
    if (view == nullptr || view->mode == EMB_VIEW_WINDOWED || !(scale > 0.0f)) {
        return;
    }
    view->scale = scale;
    sync_doc_viewport(view);
    set_texture_size(view, device_px(view->css_w, embi_view_draw_scale(view)), device_px(view->css_h, embi_view_draw_scale(view)));
    view->force_full = view->hard_full = true;
    view->paint_dirty = true;
    view->paint_other = view->paint_ext = true;
}

void emb_view_set_color_scheme(emb_view *view, emb_color_scheme scheme)
{
    if (view == nullptr || view->scheme == scheme) {
        return;
    }
    view->scheme = scheme;
    sync_doc_viewport(view);
    view->force_full = view->hard_full = true;
    view->paint_dirty = true;
    view->paint_other = view->paint_ext = true;
}

void emb_view_set_text_aa(emb_view *view, emb_text_aa mode)
{
    if (view == nullptr || view->text_aa == mode) {
        return;
    }
    view->text_aa = mode;
    view->force_full = view->hard_full = true;
    view->paint_dirty = true;
    view->paint_other = view->paint_ext = true;
}

void emb_view_set_text_hinting(emb_view *view, emb_text_hinting mode)
{
    if (view == nullptr || view->text_hinting == mode || (unsigned)mode > (unsigned)EMB_TEXT_HINTING_NONE) {
        return;
    }
    view->text_hinting = mode;
    view->force_full = true;
    view->paint_dirty = true;
}

void emb_view_set_raster_scale(emb_view *view, float raster)
{
    if (view == nullptr || view->mode == EMB_VIEW_WINDOWED || !(raster > 0.0f) || !isfinite(raster)) {
        return;
    }
    if (view->raster == raster) {
        return;
    }
    /* The document keeps its scale: only the drawing and its texture change. The frames take the raster at their next
     * update (embi_view_set_child_size). */
    view->raster = raster;
    set_texture_size(view, device_px(view->css_w, embi_view_draw_scale(view)), device_px(view->css_h, embi_view_draw_scale(view)));
    view->force_full = true;
    view->paint_dirty = true;
    view->rt_valid = false;
}

void emb_view_device_size(const emb_view *view, uint32_t *w, uint32_t *h)
{
    uint32_t dw = 0, dh = 0;
    if (view != nullptr) {
        if (view->tex != nullptr) {
            dw = view->dev_w;
            dh = view->dev_h;
        } else {
            dw = device_px(view->css_w, embi_view_draw_scale(view));
            dh = device_px(view->css_h, embi_view_draw_scale(view));
        }
    }
    if (w != nullptr) {
        *w = dw;
    }
    if (h != nullptr) {
        *h = dh;
    }
}

/* The antialiasing a view draws with (an embi_text_aa value): AUTO is LCD RGB on a windowed view on
 * Windows and Linux below 2x, gray otherwise. */
static int resolve_text_aa(const emb_view *v)
{
    switch (v->text_aa) {
    case EMB_TEXT_AA_GRAY:
        return 0;
    case EMB_TEXT_AA_LCD_RGB:
        return 1;
    case EMB_TEXT_AA_LCD_BGR:
        return 2;
    default:
        break;
    }
    if (v->mode != EMB_VIEW_WINDOWED || v->scale >= 2.0f) {
        return 0;
    }
    const char *pf = SDL_GetPlatform();
    return (pf != nullptr && (SDL_strcmp(pf, "Windows") == 0 || SDL_strcmp(pf, "Linux") == 0)) ? 1 : 0;
}

void embi_view_set_window_size(emb_view *v, uint32_t css_w, uint32_t css_h, uint32_t dev_w, uint32_t dev_h)
{
    if (css_w == 0 || css_h == 0 || dev_w == 0 || dev_h == 0) {
        return;
    }
    v->css_w = css_w;
    v->css_h = css_h;
    v->scale = (float)dev_w / (float)css_w;
    sync_doc_viewport(v);
    set_texture_size(v, dev_w, dev_h);
    v->paint_dirty = true;
    v->paint_other = v->paint_ext = true;
}

/* ------------------------------------------------------------------ scrolling */

/* Drops the tracks whose bar has faded out (their fade is 0), so a page with many scrollers keeps room for new ones. A
 * track that was on screen makes the view repaint, so its bar is removed from the picture. */
static void prune_tracks(emb_view *v, double now)
{
    uint32_t k = 0;
    for (uint32_t i = 0; i < v->ntracks; i++) {
        embi_view_track *tr = &v->tracks[i];
        if (embi_doc_fade_alpha(tr->last_ms, tr->seen, now) > 0.0f) {
            v->tracks[k++] = *tr;
        } else if (tr->shown) {
            v->paint_dirty = true;
            v->paint_other = v->paint_ext = true;
        }
    }
    v->ntracks = k;
}

void embi_view_note_scroll(emb_view *v, const void *key)
{
    double now = ticks_ms();
    for (uint32_t i = 0; i < v->ntracks; i++) {
        if (v->tracks[i].key == key) {
            v->tracks[i].last_ms = now;
            v->tracks[i].seen = true;
            return;
        }
    }
    if (v->ntracks == v->captracks) {
        /* Bars that faded out make room first; the table grows only when they all still show. */
        prune_tracks(v, now);
    }
    if (v->ntracks == v->captracks) {
        uint32_t cap = v->captracks ? v->captracks * 2 : 16;
        embi_view_track *t = SDL_realloc(v->tracks, (size_t)cap * sizeof *t);
        EMBI_ASSERT(t != nullptr);
        v->tracks = t;
        v->captracks = cap;
    }
    v->tracks[v->ntracks++] = (embi_view_track){key, now, true, false};
}

void emb_view_scroll_by(emb_view *view, float dx, float dy)
{
    if (view == nullptr || embi_view_load_suspended(view)) {
        return;
    }
    embi_view_scroll_root(view, dx, dy);
}

void embi_view_scroll_root(emb_view *v, float dx, float dy)
{
    if (embi_doc_scroll_root_by(v->doc, dx, dy, (float)v->css_w, (float)v->css_h)) {
        embi_view_note_scroll(v, embi_doc_root_key(v->doc));
        v->scroll_dirty = true;
    }
}

void emb_view_scroll_to(emb_view *view, float x, float y)
{
    if (view == nullptr || embi_view_load_suspended(view)) {
        return;
    }
    if (embi_doc_root_smooth(view->doc)) {
        embi_doc_anim_start(view->doc, &view->anim, x, y, ticks_ms(), (float)view->css_w, (float)view->css_h);
        embi_view_note_scroll(view, embi_doc_root_key(view->doc));
        view->scroll_dirty = true;
        return;
    }
    float cx = 0.0f, cy = 0.0f;
    embi_doc_root_offset(view->doc, &cx, &cy);
    embi_view_scroll_root(view, x - cx, y - cy);
}

bool embi_view_wheel(emb_view *v, float x, float y, float dx, float dy)
{
    const void *key = nullptr;
    v->anim.active = false;
    if (embi_doc_wheel(v->doc, x, y, dx, dy, (float)v->css_w, (float)v->css_h, &key)) {
        embi_view_note_scroll(v, key);
        v->scroll_dirty = true;
        return true;
    }
    return false;
}

void emb_view_wheel(emb_view *view, float x, float y, float dx, float dy)
{
    if (view != nullptr) {
        embi_input_wheel_at(view, x, y, dx, dy); /* the cancelable wheel event first, then embi_view_wheel (input.c) */
    }
}

/* ------------------------------------------------------------------ scheme-dependent queries */

bool embi_view_animating(const emb_view *v)
{
    if (v->anim.active) {
        return true;
    }
    if (v->doc != nullptr && embi_doc_animating(v->doc)) {
        return true; /* W6c: a running animation or transition, or a requestAnimationFrame callback */
    }
    if (embi_frames_animating((emb_view *)(uintptr_t)v)) {
        return true; /* IF1: a frame animates, or one waits to be made, loaded or removed */
    }
    if (v->gfx != nullptr && embi_gfx_anim_active(v->gfx, embi_clock_ms())) {
        return true; /* W6c: an animated GIF on screen */
    }
    double now = ticks_ms();
    for (uint32_t i = 0; i < v->ntracks; i++) {
        if (embi_doc_fade_alpha(v->tracks[i].last_ms, v->tracks[i].seen, now) > 0.0f) {
            return true;
        }
    }
    return false;
}

void embi_view_apply_title(emb_view *v)
{
    if (v->window == nullptr) {
        return;
    }
    const char *t = v->doc != nullptr ? embi_doc_title(v->doc) : "";
    if (t[0] != '\0') {
        SDL_SetWindowTitle(v->window, t);
    } else {
        SDL_SetWindowTitle(v->window, v->fallback_title != nullptr ? v->fallback_title : "Ember");
    }
}

/* ------------------------------------------------------------------ update and frame */

void embi_view_layout(emb_view *v)
{
    if (v->doc == nullptr || embi_doc_load_suspended(v->doc)) {
        return;
    }
    /* Style and layout. A layout replaces the runs of the list on screen, so that list is no longer comparable. */
    embi_doc_times tm;
    memset(&tm, 0, sizeof tm);
    const uint64_t dt0 = v->dbg.on ? SDL_GetPerformanceCounter() : 0;
    const bool upd = embi_doc_update(v->doc, &tm);
    if (v->dbg.on) {
        v->dbg.update_ms += ticks_to_ms(SDL_GetPerformanceCounter() - dt0);
        v->dbg.layouts++;
    }
    if (upd) {
        v->st.style_ms = tm.style_ms;
        v->st.layout_ms = tm.layout_ms;
        v->have_prev = false;
        v->layout_ff = v->layout_ff || !v->force_full; /* a flag set before the layout stays a whole redraw */
        v->force_full = true;
        /* A layout that freed shaped runs leaves the list on screen naming freed runs. It is still compared: the damage reads
         * its items and their content hashes (taken when they were made, embi_ditem_chash), never the runs they name. */
        v->paint_dirty = true;
        v->paint_other = true;
        if (v->mode == EMB_VIEW_WINDOWED) {
            embi_view_apply_title(v);
        }
    } else if (embi_doc_take_paint_pending(v->doc)) {
        /* W6b: only paint properties changed. The fragments and their runs stand; the picture needs a (partial) repaint. */
        v->st.style_ms = tm.style_ms;
        v->st.layout_ms = tm.layout_ms;
        v->style_paint = true;
    }
}

/* Takes the layout serial and the run epoch of the document and notes what they say of the list on screen: a layout that
 * rebuilt the fragments changed the picture; one that freed shaped runs left the list naming freed runs. */
static void note_layout_serial(emb_view *v, uint64_t *serial, uint64_t *epoch)
{
    *serial = embi_doc_layout_serial(v->doc);
    *epoch = embi_doc_run_epoch(v->doc);
    if (*serial != v->prev_serial) {
        v->paint_dirty = true;
    }
    if (v->have_prev && *epoch != v->prev_runs) {
        v->have_prev = false;
        v->layout_ff = v->layout_ff || !v->force_full; /* a flag set before the layout stays a whole redraw */
        v->force_full = true;
        v->paint_dirty = true;
        v->paint_other = true;
    }
}

/* Copies the scrollbar items the list on screen has after its content into the kept scratch (*tail, *n). */
static void save_tail(emb_view *v, embi_ditem **tail, uint32_t *n)
{
    const embi_dl *cl = &v->dl[v->cur];
    *n = cl->items.len - v->content_len[v->cur];
    if (*n > v->tail_cap) {
        SDL_free(v->tail_buf);
        v->tail_cap = *n + 16u;
        v->tail_buf = SDL_malloc((size_t)v->tail_cap * sizeof(embi_ditem));
        EMBI_ASSERT(v->tail_buf != nullptr);
    }
    *tail = *n > 0 ? v->tail_buf : nullptr;
    if (*n > 0) {
        memcpy(*tail, cl->items.data + v->content_len[v->cur], (size_t)*n * sizeof **tail);
    }
}

bool embi_view_update(emb_view *v)
{
    uint64_t t0 = SDL_GetPerformanceCounter();
    if (v->doc == nullptr) {
        return false;
    }
    if (embi_doc_script(v->doc) != nullptr) {
        embi_script_safepoint(embi_doc_script(v->doc));
    }
    if (embi_doc_load_suspended(v->doc)) {
        /* N1f: the document is half built and waits for the network. Its tasks and timers run (the arrivals that resume the
         * load are among them) and nothing is laid out or painted: the view keeps what it showed before. */
        (void)embi_script_pump(embi_doc_script(v->doc));
        if (v->doc == nullptr || embi_doc_load_suspended(v->doc)) {
            return false;
        }
    }
    double now = ticks_ms();

    /* A smooth scroll advances with the clock. */
    if (v->anim.active) {
        embi_doc_anim_step(v->doc, &v->anim, now, (float)v->css_w, (float)v->css_h);
        embi_view_note_scroll(v, embi_doc_root_key(v->doc));
        v->scroll_dirty = true;
    }

    /* W6c: animated GIFs follow the frame clock; a changed frame repaints (the damage is the image rects, below). A frame's
     * renderer is its root's, which ticks it once for the whole tree before the frames update. */
    const bool child = embi_frames_parent(v) != nullptr;
    if (!child && v->gfx != nullptr && embi_gfx_anim_tick(gfx_of(v), embi_clock_ms()) > 0) {
        v->paint_dirty = true;
        v->paint_other = v->paint_ext = true;
    }

    /* W6c: the rendering opportunity. The due timers, the animation timeline and events, the animation frame callbacks. */
    if (v->dbg.on) {
        v->dbg.frame_ms = v->dbg.update_ms = v->dbg.obs_ms = v->dbg.paint_ms = 0.0;
        v->dbg.layouts = 0;
        v->dbg.pmode = v->dbg.pwhy = v->dbg.prebuilt = v->dbg.pitems = 0;
        uint32_t m0, w0, r0, i0;
        embi_doc_paint_info_take(v->doc, &m0, &w0, &r0, &i0); /* what an event between the frames did is not this frame's */
    }
    const uint64_t df0 = v->dbg.on ? SDL_GetPerformanceCounter() : 0;
    const embi_doc *const sdoc = v->doc; /* a script may replace the document (and its layout engine) */
    embi_layout_engine *const sle = embi_doc_layout_engine(v->doc);
    embi_layout_prof slp0;
    embi_layout_prof_get(sle, &slp0);
    const uint64_t sst0 = SDL_GetPerformanceCounter();
    v->split.steps_ticks = v->split.steps_lay_ticks = 0;
    embi_doc_frame(v->doc);
    if (v->dbg.on) {
        v->dbg.frame_ms = ticks_to_ms(SDL_GetPerformanceCounter() - df0);
    }
    if (v->doc == nullptr) {
        return false;
    }
    /* A script may have moved the focus since the last input: the state the rules read is brought up to date first. */
    embi_input_refresh_state(v);
    embi_view_layout(v);
    /* ResizeObserver and IntersectionObserver run once per frame after layout and before paint. Their callbacks may
     * change the DOM (or load another document), so the layout is brought up to date again before painting. */
    embi_script *script = v->doc != nullptr ? embi_doc_script(v->doc) : nullptr;
    embi_bind_ctx *bc = script != nullptr ? embi_script_bind(script) : nullptr;
    const double upd_before_obs = v->dbg.update_ms;
    const uint64_t do0 = v->dbg.on ? SDL_GetPerformanceCounter() : 0;
    if (bc != nullptr) {
        embi_observers_after_layout(bc);
        if (v->doc == nullptr) {
            return false;
        }
        embi_view_layout(v);
    }
    if (v->doc != nullptr) {
        embi_doc_frame_end(v->doc);
    }
    if (v->dbg.on) {
        v->dbg.obs_ms = ticks_to_ms(SDL_GetPerformanceCounter() - do0) - (v->dbg.update_ms - upd_before_obs);
    }
    /* W6e: the events the frame end dispatches (animation and transition events, their promises) run script; a change they make
     * to the DOM (a test removing its elements when it completes) is laid out before the paint reads the boxes. */
    if (v->doc != nullptr) {
        embi_view_layout(v);
    }
    if (v->doc == sdoc) {
        embi_layout_prof slp1;
        embi_layout_prof_get(sle, &slp1);
        v->split.steps_ticks = SDL_GetPerformanceCounter() - sst0;
        v->split.steps_lay_ticks = slp1.ticks - slp0.ticks;
    }
    /* The pointer's cursor follows the style this frame resolved (a :hover rule or a script may have changed it). */
    embi_input_cursor_refresh(v);
    /* IF1: the frames, now that the iframes' boxes are laid out (their viewports). */
    const bool kids_changed = v->doc != nullptr && embi_frames_update(v);
    if (v->doc == nullptr) {
        return false;
    }
    /* N1f: a task of this frame resumed the load and the parse stopped again (at a render-blocking sheet or a parser-blocking
     * script), or a script laid the half-built document out: nothing of it is painted until the load goes on. The layout
     * serial is not taken, so the first update after the load paints the document. */
    if (embi_doc_load_suspended(v->doc)) {
        return false;
    }
    const bool anim_kept = child && embi_gfx_anim_pending(v->gfx);

    /* Scrollbars: those that fade are repainted until they are gone. */
    bool fading = false, sb_dirty = false;
    if (v->ntracks > v->sbs_cap) {
        SDL_free(v->sbs_buf);
        v->sbs_cap = v->ntracks + 4u;
        v->sbs_buf = SDL_malloc((size_t)v->sbs_cap * sizeof(embi_doc_sb));
        EMBI_ASSERT(v->sbs_buf != nullptr);
    }
    embi_doc_sb *sbs = v->ntracks > 0 ? v->sbs_buf : nullptr; /* kept between frames: nothing is allocated per frame */
    uint32_t nsb = 0;
    for (uint32_t i = 0; i < v->ntracks; i++) {
        embi_view_track *tr = &v->tracks[i];
        float alpha = embi_doc_fade_alpha(tr->last_ms, tr->seen, now);
        bool shown = alpha > 0.0f;
        if (shown != tr->shown) {
            sb_dirty = true;
        }
        tr->shown = shown;
        if (shown) {
            fading = true;
            sbs[nsb++] = (embi_doc_sb){tr->key, alpha};
        }
    }
    if (fading) {
        sb_dirty = true;
    }
    if (v->sbar_dirty) {
        sb_dirty = true; /* the pointer moved on or off the thumb of a styled scrollbar */
        v->sbar_dirty = false;
    }

    const int forms = embi_input_forms_tick_ex(v);
    if (forms != 0) {
        v->paint_dirty = true; /* W5e: a form control changed or the caret blinked */
        v->forms_touch = true; /* the paint cache repaints those controls alone */
        embi_doc_paint_touch(v->doc, forms >= 2 ? EMBI_TOUCH_CONTROLS : EMBI_TOUCH_FOCUSED);
    }
    /* Layouts this update did not see through embi_view_layout: a script that read geometry (a task, a host message, a timer,
     * an event or an observer callback) laid the document out at once, and embi_doc_update then had nothing to do. A layout
     * that rebuilt the fragments changed the picture: it is painted again (compared with the list on screen). One that freed
     * shaped runs (a tree built again sweeps the runs it no longer uses) left the list on screen naming freed runs: that list
     * is not reused for a scroll, and it is still compared (its text items carry the hash of what they draw). */
    uint64_t lay_serial = 0, run_epoch = 0;
    note_layout_serial(v, &lay_serial, &run_epoch);
    const bool scroll_pending = v->scroll_dirty;
    v->scroll_dirty = false;
    if (embi_gfx_moving_pending(gfx_of(v)) && !embi_view_animating(v)) {
        v->force_full = v->hard_full = true; /* the last draw left layers composited at fractional places: the exact picture is drawn */
    }
    /* Compositor animations: the animator sampled elements (transform and opacity only) without a restyle. When nothing else
     * changed the picture, their stacking contexts are updated in the list on screen below; otherwise they are restyled now
     * (the style engine marks them) and the frame paints as usual. */
    bool comp_ok = embi_doc_comp_pending(v->doc);
    if (comp_ok && (v->force_full || !v->have_prev) && !v->forms_touch && !scroll_pending && !sb_dirty && !kids_changed && !anim_kept) {
        /* The whole list is built again (a layout rebuilt the fragments): the build reads the live values of the sampled
         * elements, so they need no restyle and the in-place update is not needed. */
        embi_doc_updates_done(v->doc);
        comp_ok = false;
    }
    /* (style_paint is not among them: the elements whose paint changed, their colors animating or not, are repainted by the same
     * in-place update, which gives the frame to the restyle below when it cannot) */
    if (comp_ok && (v->paint_dirty || v->paint_other || v->force_full || v->forms_touch || !v->have_prev || scroll_pending ||
                    sb_dirty || kids_changed || anim_kept || v->content_len[v->cur] > v->dl[v->cur].items.len)) {
        embi_doc_flush_anim(v->doc);
        embi_view_layout(v);
        note_layout_serial(v, &lay_serial, &run_epoch);
        comp_ok = false;
    }
    if (!v->paint_dirty && !v->force_full && !v->style_paint && !scroll_pending && !sb_dirty && !comp_ok && v->have_prev &&
        (kids_changed || anim_kept)) {
        /* IF1: only the pictures of frames (or of animated images a frame shows) changed: the list on screen stays, and the
         * damage is the rects of the items that show them. */
        embi_damage_set_page_rects(&v->damage, nullptr, 0, embi_view_draw_scale(v), v->dev_w, v->dev_h);
        embi_frames_add_damage(v, &v->damage, &v->dl[v->cur]);
        if (anim_kept) {
            embi_gfx_anim_damage_keep(gfx_of(v), &v->damage, &v->dl[v->cur], embi_view_draw_scale(v), v->dev_w, v->dev_h);
        }
        v->st.paint_ms = ticks_to_ms(SDL_GetPerformanceCounter() - t0);
        return v->damage.any;
    }
    if (!v->paint_dirty && !v->force_full && !v->style_paint && !scroll_pending && !sb_dirty && !comp_ok) {
        v->st.damage_rects = 0;
        /* CF2: a frame with nothing to paint while nothing animates is idle time: the realm does one step of the work the
         * next interaction would otherwise pay for (embi_doc_idle). */
        if (v->doc != nullptr && !embi_view_animating(v)) {
            (void)embi_doc_idle(v->doc);
        }
        return false;
    }

    /* The display list into the list not on screen, then its scrollbars after their content. */
    uint32_t next = 1u - v->cur;
    embi_dl *out = &v->dl[next];
    /* scroll60: a change of scroll offsets only, or of the scrollbars only, reuses the list on screen: its content is moved by its
     * scroll transforms in place and nothing is built. The scrollbars (which fade, and follow the offsets) are made again after
     * the content as for any list. */
    int reused = 0;
    double paint_ms = 0.0;
    embi_scroll_damage sdmg;
    memset(&sdmg, 0, sizeof sdmg);
    embi_ditem *old_tail = nullptr; /* the scrollbar items the list on screen has after its content (kept scratch) */
    uint32_t old_n = 0;
    const float(*prects)[4] = nullptr;
    uint32_t nprects = 0;
    uint32_t patched_len = v->content_len[v->cur];
    bool patched = false;
    bool rect_damage = false; /* the damage is the rects the cache gave (prects), as for a patch, though the list was built */
    if (comp_ok) {
        /* the moved contexts of the list on screen are updated in place: no restyle, no layout, no build */
        save_tail(v, &old_tail, &old_n);
        const int r = embi_doc_paint_anim(v->doc, &v->dl[v->cur], &patched_len, (float)v->css_w, (float)v->css_h, EMBI_VIEW_FOCUS,
                                          &prects, &nprects, &paint_ms);
        if (r != 0) {
            patched = true;
            embi_doc_updates_done(v->doc);
        } else {
            /* it cannot be done in place: the elements are restyled, painted as usual */
            old_tail = nullptr;
            old_n = 0;
            embi_doc_flush_anim(v->doc);
            embi_view_layout(v);
            note_layout_serial(v, &lay_serial, &run_epoch);
        }
    }
    const bool in_place = !patched && (scroll_pending || sb_dirty) && !v->paint_dirty && !v->force_full && !v->style_paint &&
                          v->have_prev && v->content_len[v->cur] <= v->dl[v->cur].items.len;
    /* a hover, a control's state or the caret changed single elements: the list on screen is patched in place. */
    const bool patchable = !patched && (v->style_paint || v->forms_touch) && !v->paint_other && !v->force_full && v->have_prev &&
                           !scroll_pending && !sb_dirty && v->content_len[v->cur] <= v->dl[v->cur].items.len;
    if (in_place || patchable) {
        save_tail(v, &old_tail, &old_n);
    }
    if (in_place) {
        reused = embi_doc_paint_scroll(v->doc, &v->dl[v->cur], v->content_len[v->cur], (float)v->css_w, (float)v->css_h,
                                       EMBI_VIEW_FOCUS, &sdmg, &paint_ms);
    } else if (patchable) {
        patched = embi_doc_paint_patch(v->doc, &v->dl[v->cur], &patched_len, (float)v->css_w, (float)v->css_h, EMBI_VIEW_FOCUS,
                                       &prects, &nprects, &paint_ms) != 0;
    }
    if (patched) {
        next = v->cur;
        out = &v->dl[next];
        v->content_len[next] = patched_len;
        out->items.len = patched_len; /* the page; its scrollbars follow */
    } else if (reused != 0) {
        next = v->cur;
        out = &v->dl[next];
        out->items.len = v->content_len[next]; /* the page; its scrollbars follow */
    } else {
        /* A paint that only the update's paint-only changes asked for may rebuild just the contexts they touch. */
        bool incr = (v->style_paint || v->forms_touch) && !v->paint_other && !v->force_full && v->have_prev && !scroll_pending &&
                    !sb_dirty;
        if (incr) {
            save_tail(v, &old_tail, &old_n); /* the scrollbars of the list on screen, for the damage below */
        }
        /* After layouts alone, the parts of the list whose boxes the layouts kept are copied (paint/incr.c, keep_build). */
        embi_doc_paint_keep(v->doc, !incr && v->layout_ff && !v->hard_full && !v->paint_ext);
        paint_ms = embi_doc_paint_ex(v->doc, out, (float)v->css_w, (float)v->css_h, EMBI_VIEW_FOCUS, true, incr);
        v->content_len[next] = out->items.len;
        /* what an incremental build replaced is the damage: the rest of the list is the one on screen */
        rect_damage = incr && embi_doc_paint_damage(v->doc, &v->dl[v->cur], &prects, &nprects);
        if (!rect_damage) {
            old_tail = nullptr;
            old_n = 0;
        }
    }
    v->st.scroll_reused = reused == 2;
    embi_doc_emit_scrollbars(v->doc, out, sbs, nsb);
    v->st.display_list_ms = paint_ms;
    v->st.items = out->items.len;

    /* The damage against the list on screen, which is compared only when it belongs to the same layout. */
    /* After a layout the lists are compared only for a big view: there a partial redraw saves more of the GPU's time than the
     * compare takes of the CPU's; for a small view a full redraw is cheap and the compare is not. */
    bool full = v->hard_full || (v->force_full && !v->layout_ff) || !v->prev_diff ||
                (v->layout_ff && (uint64_t)v->dev_w * v->dev_h < LAYOUT_DIFF_MIN_PX);
    uint64_t td0 = SDL_GetPerformanceCounter();
    if (patched || rect_damage) {
        /* A patch: the damage is the bounds of the items it replaced and of the ones that replace them, and the scrollbar items
         * that differ from the ones on screen. */
        enum { PR_MAX = 160 };
        float rr[PR_MAX][4];
        uint32_t nr = nprects;
        bool whole = nprects > PR_MAX / 2;
        if (!whole && nprects > 0) {
            memcpy(rr, prects, (size_t)nprects * sizeof rr[0]);
        }
        uint32_t new_n = out->items.len - v->content_len[next];
        const embi_ditem *nt = new_n > 0 ? out->items.data + v->content_len[next] : out->items.data;
        if (old_n != new_n || (new_n > 0 && memcmp(old_tail, nt, (size_t)new_n * sizeof *nt) != 0)) {
            for (uint32_t i = 0; i < old_n + new_n && !whole; i++) {
                const embi_ditem *it = i < old_n ? &old_tail[i] : &nt[i - old_n];
                if (nr >= PR_MAX) {
                    whole = true;
                    break;
                }
                rr[nr][0] = it->rect[0];
                rr[nr][1] = it->rect[1];
                rr[nr][2] = it->rect[0] + it->rect[2];
                rr[nr][3] = it->rect[1] + it->rect[3];
                nr++;
            }
        }
        if (whole) {
            embi_damage_set_full(&v->damage, v->dev_w, v->dev_h, out->items.len);
        } else {
            embi_damage_set_page_rects(&v->damage, rr, nr, embi_view_draw_scale(v), v->dev_w, v->dev_h);
        }
    } else if (reused != 0) {
        /* The content moved or stayed: the damage is the boxes of the containers that moved, and the scrollbar items that
         * differ from the ones on screen (before and after). The transforms differ in every item of the moved content, so a
         * compare would only say so. */
        enum { RR_MAX = 64 };
        float rr[RR_MAX][4];
        uint32_t nr = 0;
        bool whole = reused == 2 && sdmg.full;
        if (reused == 2 && !whole) {
            memcpy(rr, sdmg.r, (size_t)sdmg.n * sizeof rr[0]);
            nr = sdmg.n;
        }
        uint32_t new_n = out->items.len - v->content_len[next];
        const embi_ditem *nt = new_n > 0 ? out->items.data + v->content_len[next] : out->items.data;
        if (old_n != new_n || (new_n > 0 && memcmp(old_tail, nt, (size_t)new_n * sizeof *nt) != 0)) {
            for (uint32_t i = 0; i < old_n + new_n && !whole; i++) {
                const embi_ditem *it = i < old_n ? &old_tail[i] : &nt[i - old_n];
                if (nr >= RR_MAX) {
                    whole = true;
                    break;
                }
                rr[nr][0] = it->rect[0];
                rr[nr][1] = it->rect[1];
                rr[nr][2] = it->rect[0] + it->rect[2];
                rr[nr][3] = it->rect[1] + it->rect[3];
                nr++;
            }
        }
        if (whole) {
            embi_damage_set_full(&v->damage, v->dev_w, v->dev_h, out->items.len);
        } else {
            embi_damage_set_page_rects(&v->damage, rr, nr, embi_view_draw_scale(v), v->dev_w, v->dev_h);
        }
    } else {
        /* after a build that copied parts of the list on screen, the runs it copied spare most of the compare */
        const embi_damage_run *runs = nullptr;
        uint32_t nruns = 0;
        if (embi_doc_paint_runs(v->doc, &runs, &nruns)) {
            embi_damage_compute_hinted(&v->damage, v->prev_diff ? &v->dl[v->cur] : nullptr, out, embi_view_draw_scale(v), v->dev_w, v->dev_h,
                                       full, runs, nruns);
        } else {
            embi_damage_compute_kept(&v->damage, v->prev_diff ? &v->dl[v->cur] : nullptr, out, embi_view_draw_scale(v), v->dev_w, v->dev_h,
                                     full);
        }
        if (embi_incr_verify_mode() != 0 && v->prev_diff && !full && !v->damage.full) {
            /* the merged rects cover the rects of the items that changed, as they are */
            embi_damage ex;
            embi_damage_init(&ex);
            embi_damage_compute_exact(&ex, &v->dl[v->cur], out, embi_view_draw_scale(v), v->dev_w, v->dev_h);
            for (uint32_t i = 0; i < ex.rects.len && !ex.full; i++) {
                if (!embi_drect_covered(&ex.rects.data[i], v->damage.rects.data, v->damage.rects.len)) {
                    embi_incr_verify_fail("view: the damage of a compare does not cover the exact damage of the lists");
                    break;
                }
            }
            embi_damage_free(&ex);
        }
    }
    v->st.damage_ms = ticks_to_ms(SDL_GetPerformanceCounter() - td0);
    if (v->gfx != nullptr) {
        /* An animated image that changed frame has the same item hash: its rects are damaged by URL. A frame leaves the
         * changes to its root, which forgets them after its frames have seen them. */
        if (child) {
            embi_gfx_anim_damage_keep(gfx_of(v), &v->damage, out, embi_view_draw_scale(v), v->dev_w, v->dev_h);
        } else {
            embi_gfx_anim_damage(gfx_of(v), &v->damage, out, embi_view_draw_scale(v), v->dev_w, v->dev_h);
        }
    }
    /* IF1: a frame whose picture changed has the same item: its rect is damaged by name. */
    embi_frames_add_damage(v, &v->damage, out);
    v->cur = next;
    v->have_prev = true;
    v->prev_diff = true;
    v->hard_full = false;
    v->layout_ff = false;
    v->prev_serial = lay_serial;
    v->prev_runs = run_epoch;
    v->paint_dirty = false;
    v->style_paint = false;
    v->paint_other = v->paint_ext = false;
    v->forms_touch = false;
    v->force_full = false;
    v->st.paint_ms = ticks_to_ms(SDL_GetPerformanceCounter() - t0);
    return v->damage.any;
}

/* Copies the GPU work counters into the stats. */
void embi_view_stats_gpu(emb_view *v)
{
    embi_gpu_counters c;
    embi_gpu_counters_get(&c);
    v->st.render_passes = c.render_passes;
    v->st.copy_passes = c.copy_passes;
    v->st.compute_passes = c.compute_passes;
    v->st.gpu_draws = c.draws;
    v->st.blits = c.blits;
    v->st.upload_bytes = c.upload_bytes;
    v->st.pipeline_binds = c.pipeline_binds;
    v->st.command_buffers = c.cmds;
    v->st.sampler_descriptors_peak = c.peak_sampler_descs;
}

bool embi_view_frame(emb_view *v, embi_rec *rec)
{
    const uint64_t t0 = SDL_GetPerformanceCounter();
    embi_gpu_counters_reset();
    bool changed = embi_view_update(v);
    if (v->dbg.on && v->doc != nullptr) {
        embi_doc_paint_info_take(v->doc, &v->dbg.pmode, &v->dbg.pwhy, &v->dbg.prebuilt, &v->dbg.pitems);
        v->dbg.paint_ms = v->st.display_list_ms;
    }
    /* IF1: the frames draw into their textures first: this view's list samples them. */
    embi_frames_draw(v, rec);
    bool drew = embi_view_draw(v, rec, changed);
    embi_view_stats_gpu(v);
    v->st.frame_cpu_ms = (double)(SDL_GetPerformanceCounter() - t0) * 1000.0 / (double)SDL_GetPerformanceFrequency();
    return drew;
}

/* The target of a draw into t's texture (the view's own, or a rectangle of a host's): the canvas color, text antialiasing and
 * animation of the view. The caller gives the texture and its device size. */
static void fill_target(emb_view *v, embi_gfx_target *t, SDL_GPUTexture *tex, uint32_t w, uint32_t h)
{
    memset(t, 0, sizeof *t);
    t->tex = tex;
    t->w = w;
    t->h = h;
    t->scale = embi_view_draw_scale(v);
    /* A frame's canvas is transparent (IF1): the parent shows through where its document paints nothing; so is the canvas of
     * an offscreen view made transparent (emb_view_desc.transparent). */
    const bool child = embi_frames_parent(v) != nullptr;
    t->clear_rgba = child || v->transparent ? 0u : embi_doc_canvas_rgba(v->doc);
    t->text_aa = resolve_text_aa(v);
    t->text_hinting = (int)v->text_hinting;
    t->animating = embi_view_animating(v);
}

/* Records the damage of the last update into t. Returns whether the frame was recorded. */
static bool draw_damage(emb_view *v, embi_rec *rec, const embi_gfx_target *t)
{
    const bool child = embi_frames_parent(v) != nullptr;
    embi_gfx_stats gs;
    memset(&gs, 0, sizeof gs);
    bool ok = embi_gfx_draw(gfx_of(v), rec, t, &v->dl[v->cur], &v->damage, embi_doc_group_mode, &gs);
    v->st.upload_ms = gs.upload_ms;
    v->st.gpu_ms = gs.record_ms;
    v->st.record_ms = gs.record_ms;
    v->st.effects = gs.effects;
    v->st.layers = gs.layers;
    v->st.draw_calls = gs.draw_calls;
    v->st.items_recorded = gs.items_recorded;
    v->st.items_culled = gs.items_culled;
    v->st.batches = gs.batches;
    if (!child) {
        embi_gfx_trim(v->gfx); /* between frames: the root trims once its frames have drawn */
    }
    return ok;
}

/* Draws the damage of the last update into tex, a texture of the view's device size that holds the view's last picture (the
 * view's own, or the backing texture of emb_view_render_to). *ok is false when the frame could not be started. Returns whether
 * anything was drawn. */
static bool draw_into(emb_view *v, embi_rec *rec, SDL_GPUTexture *tex, bool changed, bool *ok)
{
    *ok = true;
    v->st.damage_rects = changed ? v->damage.rects.len : 0;
    v->st.damage_area = changed ? v->damage.area : 0;
    v->st.full_redraw = changed && v->damage.full;
    if (changed && tex == nullptr) {
        v->force_full = v->hard_full = true;
        v->paint_dirty = true;
        v->paint_other = v->paint_ext = true;
    }
    if (!changed || tex == nullptr) {
        if (embi_frames_parent(v) == nullptr) {
            embi_gfx_trim_idle(v->gfx);
        }
        /* Nothing was recorded: the GPU stats of this frame are zero, not the last frame's. */
        v->st.upload_ms = 0.0;
        v->st.gpu_ms = 0.0;
        v->st.layers = 0;
        v->st.draw_calls = 0;
        v->st.items_recorded = 0;
        v->st.items_culled = 0;
        v->st.batches = 0;
        v->st.record_ms = 0.0;
        v->st.effects = false;
        return false;
    }
    embi_gfx_target t;
    fill_target(v, &t, tex, v->dev_w, v->dev_h);
    *ok = draw_damage(v, rec, &t);
    if (*ok && tex == v->tex && (v->flags & EMB_VIEW_MIPMAPS) != 0) {
        embi_rec_mipmaps(rec, tex, view_levels(v, v->dev_w, v->dev_h));
    }
    v->drew_own = true;
    v->rt_valid = false;
    if (!*ok) {
        /* The damage is consumed but the texture was not drawn: the next frame redraws everything. */
        v->force_full = v->hard_full = true;
        v->have_prev = false;
        v->prev_diff = false;
        v->paint_dirty = true;
        v->paint_other = v->paint_ext = true;
        embi_rt_log(v->rt, EMB_LOG_WARN, "a frame could not be started");
    }
    return true;
}

bool embi_view_draw(emb_view *v, embi_rec *rec, bool changed)
{
    bool ok;
    return draw_into(v, rec, v->tex, changed, &ok);
}

/* A recording for the frames of an offscreen view: the caller's command buffer when the device has no budget per command
 * buffer, else command buffers of Ember's own. */
static bool view_rec(emb_view *view, embi_rec *rec, SDL_GPUCommandBuffer *cmd)
{
    uint32_t s, vw;
    if (embi_gpu_cmd_budget(view->dev, &s, &vw)) {
        embi_rec_own(rec, view->dev);
        return true;
    }
    embi_rec_host(rec, view->dev, cmd);
    return false;
}

bool emb_view_render(emb_view *view, SDL_GPUCommandBuffer *cmd)
{
    if (view == nullptr || cmd == nullptr || view->mode != EMB_VIEW_OFFSCREEN || (view->flags & EMB_VIEW_NO_TEXTURE) != 0) {
        return false;
    }
    if (!view->drew_own && view->rt_tex != nullptr) {
        /* The last picture went to a host rectangle: the view's own texture holds an older one, so it is drawn whole. */
        view->force_full = true;
        view->paint_dirty = true;
    }
    const uint64_t t0 = SDL_GetPerformanceCounter();
    embi_rec rec;
    const bool owned = view_rec(view, &rec, cmd);
    const bool drew = embi_view_frame(view, &rec);
    if (owned) {
        embi_rec_finish(&rec); /* what the frame recorded on its own command buffers goes to the queue now */
        embi_view_stats_gpu(view);
        view->st.frame_cpu_ms = (double)(SDL_GetPerformanceCounter() - t0) * 1000.0 / (double)SDL_GetPerformanceFrequency();
    }
    return drew;
}

/* The texture emb_view_render_to draws into on a device with a budget per command buffer: the view's own, else a private one
 * of the device size (made on first need, remade when the size changes). */
static SDL_GPUTexture *backing_texture(emb_view *view, uint32_t w, uint32_t h)
{
    if (view->tex != nullptr) {
        return view->tex;
    }
    if (view->bk_tex == nullptr || view->bk_w != w || view->bk_h != h) {
        embi_gfx_texture_destroy(view->gfx, view->bk_tex);
        view->bk_tex = embi_gfx_texture_create(view->gfx, w, h, embi_frames_parent(view) != nullptr, 1u);
        view->bk_w = w;
        view->bk_h = h;
        view->drew_own = false; /* the new texture holds nothing */
        view->rt_valid = false;
    }
    return view->bk_tex;
}

/* emb_view_render_to on a device with a budget per command buffer. The frame is drawn into the backing texture on Ember's own
 * command buffers, which always hold the last picture, and the whole rectangle is copied from it into the host's texture in
 * cmd. The rectangle is copied when the picture changed or when it is not the one that holds the last picture (the call
 * before drew elsewhere, or did not preserve it). */
static bool render_to_copy(emb_view *view, SDL_GPUCommandBuffer *cmd, const emb_render_target *target, uint32_t w, uint32_t h)
{
    const uint64_t t0 = SDL_GetPerformanceCounter();
    SDL_GPUTexture *bk = backing_texture(view, w, h);
    if (bk == nullptr) {
        embi_rt_log(view->rt, EMB_LOG_ERROR, "emb_view_render_to: the view's texture (%ux%u px) could not be created",
                    (unsigned)w, (unsigned)h);
        return false;
    }
    const bool same = (target->flags & EMB_RENDER_PRESERVED) != 0 && view->rt_valid && view->rt_tex == target->texture &&
                      view->rt_x == target->x && view->rt_y == target->y && view->rt_w == w && view->rt_h == h;
    if (!view->drew_own) {
        view->force_full = true;
        view->paint_dirty = true;
    }
    embi_gpu_counters_reset();
    embi_rec rec;
    embi_rec_own(&rec, view->dev);
    const bool changed = embi_view_update(view);
    embi_frames_draw(view, &rec);
    bool ok = true;
    (void)draw_into(view, &rec, bk, changed, &ok);
    embi_rec_finish(&rec);
    bool copied = false;
    if (ok && (changed || !same)) {
        SDL_GPUCopyPass *cp = embi_gpu_begin_copy_pass(cmd);
        if (cp != nullptr) {
            const SDL_GPUTextureLocation from = {.texture = bk};
            const SDL_GPUTextureLocation to = {.texture = target->texture, .x = (Uint32)target->x, .y = (Uint32)target->y};
            SDL_CopyGPUTextureToTexture(cp, &from, &to, w, h, 1, false);
            SDL_EndGPUCopyPass(cp);
            copied = true;
        }
        ok = copied;
    }
    if (ok) {
        view->rt_tex = target->texture;
        view->rt_x = target->x;
        view->rt_y = target->y;
        view->rt_w = w;
        view->rt_h = h;
        view->rt_valid = true;
    } else {
        view->rt_valid = false;
        embi_rt_log(view->rt, EMB_LOG_WARN, "emb_view_render_to: a frame could not be started");
    }
    embi_view_stats_gpu(view);
    view->st.frame_cpu_ms = (double)(SDL_GetPerformanceCounter() - t0) * 1000.0 / (double)SDL_GetPerformanceFrequency();
    return ok && (changed || copied);
}

bool emb_view_render_to(emb_view *view, SDL_GPUCommandBuffer *cmd, const emb_render_target *target)
{
    if (view == nullptr) {
        return false;
    }
    if (view->mode != EMB_VIEW_OFFSCREEN || cmd == nullptr || target == nullptr) {
        embi_rt_log(view->rt, EMB_LOG_WARN, "emb_view_render_to: needs an offscreen view, a command buffer and a target");
        return false;
    }
    if (target->size < offsetof(emb_render_target, flags) + sizeof target->flags) {
        embi_rt_log(view->rt, EMB_LOG_WARN, "emb_view_render_to: the target's size is too small");
        return false;
    }
    if (target->texture == nullptr) {
        embi_rt_log(view->rt, EMB_LOG_WARN, "emb_view_render_to: the target has no texture");
        return false;
    }
    uint32_t w = 0, h = 0;
    emb_view_device_size(view, &w, &h);
    if (target->x < 0 || target->y < 0 || (uint64_t)target->x + w > target->texture_w ||
        (uint64_t)target->y + h > target->texture_h) {
        embi_rt_log(view->rt, EMB_LOG_WARN, "emb_view_render_to: the view's rectangle lies outside the target texture");
        return false;
    }
    {
        uint32_t s, vw;
        if (view->gfx != nullptr && embi_gpu_cmd_budget(view->dev, &s, &vw)) {
            return render_to_copy(view, cmd, target, w, h);
        }
    }

    /* A rectangle that holds the previous picture of this view is drawn in part; any other is drawn whole. */
    const bool preserved = (target->flags & EMB_RENDER_PRESERVED) != 0;
    const bool same = preserved && view->rt_valid && view->rt_tex == target->texture && view->rt_x == target->x &&
                      view->rt_y == target->y && view->rt_w == w && view->rt_h == h;
    if (!same || view->drew_own) {
        view->force_full = true;
        view->paint_dirty = true;
    }
    embi_rec rec;
    embi_rec_host(&rec, view->dev, cmd);
    const bool changed = embi_view_update(view);
    /* IF1: the frames draw into their textures first: this view's list samples them. */
    embi_frames_draw(view, &rec);
    if (!changed) {
        return embi_view_draw(view, &rec, false);
    }
    view->st.damage_rects = view->damage.rects.len;
    view->st.damage_area = view->damage.area;
    view->st.full_redraw = view->damage.full;

    embi_gfx_target t;
    fill_target(view, &t, target->texture, w, h);
    t.tex_x = target->x;
    t.tex_y = target->y;
    t.tex_w = target->texture_w;
    t.tex_h = target->texture_h;
    const bool ok = draw_damage(view, &rec, &t);
    if (ok) {
        view->rt_tex = target->texture;
        view->rt_x = target->x;
        view->rt_y = target->y;
        view->rt_w = w;
        view->rt_h = h;
        view->rt_valid = true;
        view->drew_own = false;
    } else {
        view->rt_valid = false;
        view->force_full = true;
        view->paint_dirty = true;
        embi_rt_log(view->rt, EMB_LOG_WARN, "emb_view_render_to: a frame could not be started");
    }
    return ok;
}

void emb_view_stats_get(const emb_view *view, emb_view_stats *out)
{
    if (view == nullptr || out == nullptr) {
        return;
    }
    /* The caller's size field says how much of the struct it has: only that much is written. */
    uint32_t caller_size = out->size;
    size_t n = caller_size < sizeof view->st ? caller_size : sizeof view->st;
    if (n < sizeof(uint32_t)) {
        return;
    }
    memcpy(out, &view->st, n);
    out->size = caller_size;
}
