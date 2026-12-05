/*
 * The GPU side of a view (W4e, see gfx.h): the replay of a display list into renderer frames.
 *
 * Replay. The list is walked in order. Every item maps to the renderer's calls (fills, borders, gradients, atlas images,
 * text through the text system, decorations and triangles as fills or outlines). A frame is one renderer frame; the
 * renderer allows one open frame. A plain opacity group that needs an intermediate target (EMBI_GROUP_TARGET, W4d) is
 * rendered before the main frame, into a cached layer the size of the group (see "cached opacity groups"), and the main
 * frame composites it without a split. The other groups with a layer (filters, masks, planes, backdrops) end the frame in
 * progress, render into a pooled layer texture, begin a new frame on the target and composite the layer into it. Frames of a
 * partial redraw are region frames, so the rect is cleared once and the rest is kept.
 *
 * Opacity. A group that folds (EMBI_GROUP_FOLD) multiplies the alpha of each of its items. The frame's transforms and
 * clips are numbered per frame, so the replay maps the list's indices to the frame's as it goes (per frame arrays).
 */
#include "canvas/canvas.h"
#include "gpu/atlas.h"
#include "gpu/fx.h"
#include "gpu/gpu.h"
#include "gpu/layer.h"
#include "gpu/path.h"
#include "gpu/stroke.h"
#include "gpu/render.h"
#include "gpu/scene.h"
#include "gpu/slug.h"
#include "image/image.h"
#include "embed/gfx.h"
#include "embed/svgcache.h"
#include "layout/text_shim.h"
#include "paint/damage.h"
#include "paint/dl.h"
#include "paint/layer_cache.h"

#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include <SDL3/SDL_gpu.h>
#include <SDL3/SDL_stdinc.h>
#include <SDL3/SDL_timer.h>

#define EMBI_GFX_DEFAULT_BUDGET ((size_t)64 << 20)
/* How long a layer texture nothing used stays in the pool. A layer the size of the view costs about a millisecond to create
 * (the driver allocates and clears it), and a page that changes draws the same layers frame after frame. */
#define EMBI_GFX_LAYER_KEEP_MS 2000u
#define EMBI_GFX_MAX_LAYER_DEPTH 8u
#define EMBI_GFX_MAX_TILES 65536u
#define EMBI_GFX_MAX_WAVE 512u
#define EMBI_GFX_MAX_DASHES 4096u   /* dashes or dots of one decoration line; more are drawn as a solid line */
#define EMBI_GFX_CULL_MARGIN 32.0f  /* CSS px an item may reach beyond its rect (glyph overhang, outlines) */
#define EMBI_GFX_UNMAPPED 0xFFFFFFFFu
/* The retained scene: a damage under 1/EMBI_GFX_SCENE_MIN_DAMAGE of the target is recorded directly; two scene draws in a
 * row that each recorded EMBI_GFX_SCENE_MISS_ITEMS items or more, three times what they reused, send the next
 * EMBI_GFX_SCENE_SKIP_DRAWS draws the direct way. */
#define EMBI_GFX_SCENE_MIN_DAMAGE 4u
/* A region draw is drawn rect by rect (a scissor each, in one pass: a draw per batch and rect) when its rects leave out at
 * least 1/4 of the target of the pixels of their bounding box, and cover at most 3/4 of the box. Fewer saved pixels (hover
 * and scroll frames) cost less than the extra draws: those are drawn over the box, one draw per batch. */
#define EMBI_GFX_RECTS_DENSITY_NUM 3u
#define EMBI_GFX_RECTS_DENSITY_DEN 4u
#define EMBI_GFX_RECTS_MIN_SAVED 4u
#define EMBI_GFX_SCENE_MISS_ITEMS 256u
#define EMBI_GFX_SCENE_SKIP_DRAWS 7u
/* The cached layers of opacity groups: the bytes of textures they may hold, the frames a layer nobody drew stays, and how
 * long a page that stopped drawing keeps them. */
#define EMBI_GFX_GROUP_CACHE_BYTES ((size_t)32 << 20)
#define EMBI_GFX_GROUP_KEEP_FRAMES 120u
#define EMBI_GFX_GROUP_KEEP_NEW_FRAMES 3u /* a layer that was never found again goes back to the pool after this many draws */
/* The layer atlas (see "cached opacity groups"): the pages' size in px, how many there may be, and the longest side of a
 * layer that is packed into one (a larger one has a texture of its own). */
#define EMBI_GFX_ATLAS_W 2048u
#define EMBI_GFX_ATLAS_H 512u
#define EMBI_GFX_ATLAS_PAGES 4u
/* A layer that only moves while a transform animation runs is rendered at its own origin and composited at the fractional
 * position: the largest side such a layer may have (px), and how many groups the table of their last positions holds. */
#define EMBI_GFX_MOVING_MAX_SIDE 2048u
#define EMBI_GFX_MOTION_SLOTS 4096u
#define EMBI_GFX_MOTION_WAYS 4u

typedef struct irect {
    int32_t x0, y0, x1, y1;
} irect;

/* How a group of the list was decided before the frames (the pre-pass of embi_gfx_draw). */
enum {
    GP_EMPTY,  /* nothing to draw */
    GP_FOLD,   /* its alpha folds into its items */
    GP_INLINE, /* a target group drawn in place (the depth limit) */
    GP_OLD,    /* a target group drawn through render_group: it cannot be cached */
    GP_SKIP,   /* a target group outside the view or the damage */
    GP_LAYER,  /* a target group whose layer is ready: one composite */
};

typedef struct gprep {
    uint32_t begin;   /* the index of its LAYER_BEGIN */
    uint8_t state;    /* GP_* */
    int32_t lay[4];   /* the layer's device rect in the target (x0, y0, x1, y1) */
    uint32_t clip;    /* GP_LAYER: the list clip the composite applies (0: none) */
    float px, py;     /* GP_LAYER: where the layer's origin lies in the target, device px (fractional: a moving layer) */
    embi_layer L;     /* GP_LAYER: the layer (the cache owns the texture) */
} gprep;

/* A layer to render into a rect of an atlas page, recorded by the pre-pass and rendered with the others of its page in one
 * frame (atlas_flush). */
typedef struct gjob {
    uint32_t page;       /* the atlas page (id of embi_layer_atlas) */
    uint32_t first, end; /* the items of the group */
    irect cull;          /* the device rect of the target the layer covers: the items outside it are not recorded */
    int32_t ox, oy;      /* the target device px (ox + fox, oy + foy) that is the origin of the layer's content ... */
    float fox, foy;
    uint32_t ax, ay, w, h; /* ... and the content's rect in the page */
    SDL_GPUTexture *tex;   /* the page's texture and size */
    uint32_t tex_w, tex_h;
    uint32_t clip_base;    /* the list clip the items are not cut by (the composite applies it) */
    uint64_t key;          /* its entry in the layer cache, and its group in the table of the draw: for a frame that fails */
    uint32_t gi;
} gjob;

/* Where a group was in the last draw (its identity and content, without the position): a group that is somewhere else is
 * moving. */
typedef struct gmotion {
    uint64_t key;
    uint64_t frame; /* the draw that noted it: the oldest of a bucket is the one replaced */
    float x, y;
} gmotion;

/* A chunk of the retained scene that a draw listed: its key, its items [first, end) of the list and its device px bounds. */
typedef struct gchunk {
    uint64_t key;
    uint32_t first, end;
    int32_t b[4];
} gchunk;

struct gverify;

struct embi_gfx {
    EMBI_VEC(uint32_t) pxmap, pcmap; /* draw_pass: the seg's xmap and cmap, kept from draw to draw */
    embi_svgcache *svgs;               /* R4c: parsed SVG images by URL */
    struct embi_style_engine *svg_se;  /* R4c: the engine they are styled with */
    embi_gpu *g;
    SDL_GPUDevice *dev;
    SDL_GPUTextureFormat fmt;
    embi_text *text;
    embi_renderer *r;
    embi_atlas *atlas;
    embi_layer_pool *pool;
    uint32_t image_gen; /* changes whenever a url of the image cache may decode to other pixels (R4b: drawImage's cache) */
    embi_canvas_gpu *canvas; /* R4b: the canvases' textures and their replay */
    embi_fx *fx;        /* filter passes (R3a), made on first use */
    bool fx_failed;     /* embi_fx_create failed once: not retried */
    embi_image_cache *images;
    size_t image_bytes;
    int text_aa;        /* embi_text_aa of the draw in progress */
    int text_hinting;   /* embi_text_hinting of the draw in progress */
    bool animating;
    void *user;
    bool (*fetch)(void *user, embi_str url, uint8_t **data, size_t *len);
    uint32_t (*pending_count)(void *user);
    embi_str (*resolve)(void *user, embi_str raw);
    embi_stop *stops;   /* scratch for the stops of a gradient (the frame copies them) */
    uint32_t nstops, capstops;
    embi_hashmap bitmaps;        /* W4i: bitmap colour glyph key -> embi_atlas_region * (text sink below) */
    uint32_t nbitmaps;
    SDL_GPUCommandBuffer *cmd;   /* the command buffer of the draw in progress (the glyph uploads go into it) */
    EMBI_VEC(embi_str) changed;  /* W6c: URLs (heap copies) of the animated images whose frame changed, until damaged */
    /* IF1: the textures of the iframes' documents ("ember-frame:" items), looked up by the iframe element. */
    SDL_GPUTexture *(*frame_tex)(void *user, const void *key, uint32_t *w, uint32_t *h);
    void *frame_user;
    /* The cached layers of opacity groups, and the groups of the draw in progress (sorted by list index). */
    embi_layer_cache lcache;
    embi_layer_atlas *latlas; /* the pages the small group layers are packed into */
    EMBI_VEC(gprep) gp;
    EMBI_VEC(gjob) gjobs;     /* the layers the pre-pass has decided to render into the atlas, not yet rendered */
    gmotion motion[EMBI_GFX_MOTION_SLOTS];
    /* Where the draw in progress composited moving layers (device px, cut to the view), and the draw before: the pixels there
     * are a moving picture, not an exact one. */
    EMBI_VEC(irect) mrects, mprev;
    bool group_layers;       /* false: every target group is drawn through render_group (the tests compare both) */
    uint64_t last_draw_ms;   /* SDL_GetTicks of the last draw, for the idle trim */
    uint32_t gc_hits, gc_misses; /* group layers found in the cache / rendered, since the renderer was made */
    /* The retained scene (gpu/scene.h): the root frames of a draw are cut into chunks that the renderer keeps between draws.
     * EMBER_NO_RETAINED=1 records every item into every frame instead; EMBER_VERIFY_RETAINED=1 draws both ways and compares. */
    bool retained;
    uint32_t scene_skip;           /* draws left that record directly (the last scene draws recorded most of their items) */
    uint32_t scene_misses;         /* scene draws in a row that recorded most of their items */
    bool scene_redo;               /* a scene frame of the draw failed: the draw is recorded again without the scene */
    uint32_t bitmap_gen;           /* changes when the bitmap glyph regions are released (chunks that drew them are stale) */
    EMBI_VEC(uint32_t) xtouch, ctouch; /* the root frame's mapped transforms and clips, unmapped when a chunk call closes */
    EMBI_VEC(uint32_t) ck_idx;     /* the chunk being cut: its items and their hashes */
    EMBI_VEC(uint64_t) ck_hash;
    EMBI_VEC(gchunk) chunks, chunks_prev; /* the chunks the last draw / the one before listed (damage, diagnostics) */
    bool verify_on;
    bool fail_bitmaps;             /* tests: the bitmap glyph uploads fail (embi_gfx_test_fail_bitmaps) */
    struct gverify *verify;        /* EMBER_VERIFY_RETAINED: the comparison in flight */
};

/* One frame stream: a target and the frame being recorded into it, with the index maps of that frame. */
typedef struct seg {
    embi_gfx *gx;
    const embi_dl *d;
    SDL_GPUCommandBuffer *cmd;
    SDL_GPUTexture *target;
    int32_t tx, ty;           /* the frame's rectangle in the target (0, 0 for a layer) */
    uint32_t ttw, tth;        /* the target's size in device px (the frame's size for a layer) */
    uint32_t tw, th;          /* the frame's size in device px */
    uint32_t cw, ch;          /* the content size in device px (the composite covers it) */
    float scale;
    bool region;
    embi_dev_rect rect;
    embi_dev_rect rects[EMBI_REGION_RECTS]; /* a region draw: the disjoint rects inside rect that are drawn (nrects >= 2), else all of rect */
    uint32_t nrects;
    bool clear_pending;       /* the next end clears (the first frame of a target) */
    uint32_t clear_rgba;
    embi_frame *f;
    uint32_t *xmap, *cmap;    /* the frame's indices of the list's transforms and clips */
    uint32_t nx, nc;
    EMBI_VEC(embi_layer) pending; /* layers composited into the current frame: released when it ends */
    embi_gfx_stats *st;
    embi_gfx_group_fn group;
    uint32_t depth;
    bool cull;                /* skip the items whose bounds miss cull_rect (device px), when they have no transform */
    int32_t cull_rect[4];     /* x0, y0, x1, y1 */
    int32_t ox, oy;           /* a filter (R3a) or plane (R3c) layer: the target device px (ox, oy) is the texture's (0, 0) */
    float fox, foy;           /* a group layer that moves: the origin is (ox + fox, oy + foy), not a whole number of px */
    uint32_t base_clip;       /* an atlas layer: the frame clip of its rect, which cuts every item (0: none) */
    uint32_t clip_base;       /* a filter layer: the list clip that the layer's composite applies, so the items inside
                               * are not clipped by it (nor by its parents) before the filter runs (R3a) */
    bool retained;            /* the root of a draw records its frames into the scene (seg_retained) */
    uint64_t seed;            /* retained: what every chunk key of the frame mixes in (size, scale, text antialiasing) */
} seg;

/* ------------------------------------------------------------------ images */

static void gpu_release(void *user, uint64_t handle);

static uint64_t gpu_upload(void *user, const uint8_t *px, uint32_t w, uint32_t h, SDL_GPUCommandBuffer *cmd)
{
    embi_gfx *gx = user;
    embi_atlas_region *reg = embi_alloc(sizeof *reg);
    memset(reg, 0, sizeof *reg);
    if (!embi_atlas_alloc(gx->atlas, w, h, reg)) {
        embi_free(reg, sizeof *reg);
        return 0;
    }
    if (!embi_atlas_upload(gx->atlas, reg, px, w * 4, cmd)) {
        embi_atlas_free(gx->atlas, reg);
        embi_free(reg, sizeof *reg);
        return 0;
    }
    return (uint64_t)(uintptr_t)reg;
}

static void gpu_release(void *user, uint64_t handle)
{
    embi_gfx *gx = user;
    embi_atlas_region *reg = (embi_atlas_region *)(uintptr_t)handle;
    if (reg != nullptr) {
        embi_atlas_free(gx->atlas, reg);
        embi_free(reg, sizeof *reg);
    }
}

/* ------------------------------------------------------------------ bitmap colour glyphs (W4i) */

/* The text system hands decoded CBDT/sbix glyph pixels to this sink (fonts.c registers it). They are uploaded to the
 * atlas once per key (face, glyph, strike) and drawn as an image quad, in the text's order with the other glyphs. */
#define EMBI_GFX_MAX_BITMAPS 1024u

void embi_fonts_set_bitmap_sink(embi_text *t,
                                bool (*fn)(void *, embi_frame *, const embi_pixels *, uint64_t, const float[4], uint32_t,
                                           uint32_t),
                                void *user);

static void bitmaps_release(embi_gfx *gx)
{
    embi_hashmap_iter it = embi_hashmap_iter_begin(&gx->bitmaps);
    uint64_t k = 0, v = 0;
    while (embi_hashmap_iter_next(&it, &k, &v)) {
        gpu_release(gx, v);
    }
    embi_hashmap_clear(&gx->bitmaps);
    gx->nbitmaps = 0;
    gx->bitmap_gen++;
}

static bool text_bitmap_sink(void *user, embi_frame *f, const embi_pixels *px, uint64_t key, const float rect[4],
                             uint32_t xform, uint32_t clip)
{
    embi_gfx *gx = user;
    if (gx->cmd == nullptr || px == nullptr || px->px == nullptr) {
        embi_frame_note_dropped(f); /* the outline is drawn instead, this frame only */
        return false;
    }
    uint64_t h = 0;
    if (!embi_hashmap_get(&gx->bitmaps, key, &h)) {
        h = gx->fail_bitmaps ? 0 : gpu_upload(gx, px->px, px->w, px->h, gx->cmd);
        if (h == 0) {
            embi_frame_note_dropped(f); /* the outline is drawn instead, this frame only: a later frame uploads it again */
            return false;
        }
        embi_hashmap_put(&gx->bitmaps, key, h);
        gx->nbitmaps++;
    }
    static const float full[4] = {0.0f, 0.0f, 1.0f, 1.0f};
    static const float square[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    embi_frame_image(f, rect, square, *(const embi_atlas_region *)(uintptr_t)h, full, 0xFFFFFFFFu, xform, clip);
    return true;
}

/* Requests and decodes url when it was never requested. */
static void fetch_into_cache(embi_gfx *gx, embi_str url)
{
    uint8_t *bytes = nullptr;
    size_t len = 0;
    uint32_t p0 = gx->pending_count != nullptr ? gx->pending_count(gx->user) : 0;
    bool fetched = gx->fetch != nullptr && gx->fetch(gx->user, url, &bytes, &len);
    if (!fetched && gx->pending_count != nullptr && gx->pending_count(gx->user) != p0) {
        return; /* a network image that has not arrived: not requested yet, not failed */
    }
    gx->image_gen++;
    if (fetched) {
        if (gx->svg_se != nullptr && gx->svgs != nullptr && embi_svgcache_add(gx->svgs, gx->svg_se, url, bytes, len)) {
            SDL_free(bytes); /* an SVG image is kept parsed, not decoded */
            return;
        }
        embi_image_cache_finish(gx->images, url, bytes, len);
        SDL_free(bytes);
    } else {
        embi_image_cache_fail(gx->images, url);
    }
}

void embi_gfx_set_style_engine(embi_gfx *gx, struct embi_style_engine *se)
{
    gx->svg_se = se;
}

const struct embi_svg_image *embi_gfx_svg_image(embi_gfx *gx, embi_str url)
{
    const struct embi_svg_image *si = embi_svgcache_get(gx->svgs, url);
    if (si != nullptr) {
        return si;
    }
    uint32_t iw = 0, ih = 0;
    if (embi_image_cache_query(gx->images, url, &iw, &ih) == EMBI_IMAGE_NONE) {
        fetch_into_cache(gx, url);
    }
    return embi_svgcache_get(gx->svgs, url);
}

void embi_gfx_svg_clear(embi_gfx *gx)
{
    if (gx != nullptr && gx->svgs != nullptr) {
        embi_svgcache_destroy(gx->svgs);
        gx->svgs = embi_svgcache_create();
    }
}

bool embi_gfx_image_size(embi_gfx *gx, embi_str url, float *w, float *h, bool *has_ratio)
{
    if (embi_svgcache_size(gx->svgs, url, w, h, has_ratio)) {
        return true;
    }
    uint32_t iw = 0, ih = 0;
    embi_image_state st = embi_image_cache_query(gx->images, url, &iw, &ih);
    if (st == EMBI_IMAGE_NONE) {
        fetch_into_cache(gx, url);
        if (embi_svgcache_size(gx->svgs, url, w, h, has_ratio)) {
            return true;
        }
        st = embi_image_cache_query(gx->images, url, &iw, &ih);
    }
    if (st != EMBI_IMAGE_READY) {
        return false;
    }
    *w = (float)iw;
    *h = (float)ih;
    *has_ratio = true;
    return true;
}

bool embi_gfx_image_pixels(embi_gfx *gx, embi_str url, const uint8_t **px, uint32_t *w, uint32_t *h)
{
    uint32_t iw = 0, ih = 0;
    embi_image_state st = embi_image_cache_query(gx->images, url, &iw, &ih);
    if (st == EMBI_IMAGE_NONE) {
        fetch_into_cache(gx, url);
        st = embi_image_cache_query(gx->images, url, &iw, &ih);
    }
    return st == EMBI_IMAGE_READY && embi_image_cache_pixels(gx->images, url, px, w, h);
}

uint32_t embi_gfx_image_generation(const embi_gfx *gx)
{
    return gx->image_gen;
}

embi_canvas_gpu *embi_gfx_canvas(embi_gfx *gx)
{
    return gx->canvas;
}

/* The atlas region of a raw URL of the list, uploaded for this frame's command buffer (its time goes to the upload
 * stat). False when it is not drawable. */
static bool image_region(seg *s, embi_str raw, embi_atlas_region *out)
{
    embi_gfx *gx = s->gx;
    embi_str url = gx->resolve != nullptr ? gx->resolve(gx->user, raw) : raw;
    uint32_t iw = 0, ih = 0;
    embi_image_state st = embi_image_cache_query(gx->images, url, &iw, &ih);
    if (st == EMBI_IMAGE_NONE) {
        fetch_into_cache(gx, url);
        st = embi_image_cache_query(gx->images, url, &iw, &ih);
    }
    if (st != EMBI_IMAGE_READY) {
        return false;
    }
    uint64_t t0 = SDL_GetPerformanceCounter();
    uint64_t handle = 0;
    bool ok = embi_image_cache_upload(gx->images, url, s->cmd, &handle) && handle != 0;
    s->st->upload_ms += (double)(SDL_GetPerformanceCounter() - t0) * 1000.0 / (double)SDL_GetPerformanceFrequency();
    if (!ok) {
        return false;
    }
    *out = *(const embi_atlas_region *)(uintptr_t)handle;
    return true;
}

/* ------------------------------------------------------------------ colors and indices */

/* A color with its alpha multiplied by a. */
static uint32_t scale_rgba(uint32_t c, float a)
{
    if (a >= 1.0f) {
        return c;
    }
    uint32_t na = (uint32_t)lroundf((float)(c >> 24) * (a > 0.0f ? a : 0.0f));
    return (c & 0x00FFFFFFu) | (na << 24);
}

/* Whether the list's transform is the content transform of a scroll container that no transform around it moves: a pure
 * translation by the scroll offset, which a transform animation does not touch (text under it stays fitted). */
static bool scroll_still(const embi_dl *d, uint32_t dl_index)
{
    for (uint32_t guard = 0; guard < 16; guard++) {
        const embi_dscroll *n = nullptr;
        for (uint32_t i = 0; i < d->scrolls.len; i++) {
            if (d->scrolls.data[i].xform == dl_index) {
                n = &d->scrolls.data[i];
                break;
            }
        }
        if (n == nullptr) {
            return false;
        }
        if (n->outer == 0) {
            return true;
        }
        dl_index = n->outer;
    }
    return false;
}

static uint32_t frame_xform(seg *s, uint32_t dl_index)
{
    bool shifted = s->ox != 0 || s->oy != 0 || s->fox != 0.0f || s->foy != 0.0f;
    if (dl_index == 0 && !shifted) {
        return 0;
    }
    if (dl_index >= s->nx) {
        return 0;
    }
    if (s->xmap[dl_index] == EMBI_GFX_UNMAPPED) {
        float m[6];
        memcpy(m, s->d->xforms.data[dl_index].m, sizeof m);
        if (shifted) {
            /* A layer that starts at (ox, oy) of the target: every transform also moves by minus that. */
            m[4] -= ((float)s->ox + s->fox) / s->scale;
            m[5] -= ((float)s->oy + s->foy) / s->scale;
        }
        s->xmap[dl_index] = embi_frame_xform(s->f, m);
        if (s->retained && s->depth == 0) {
            embi_vec_push(&s->gx->xtouch, dl_index);
        }
        /* The shift of a layer is a whole number of device px (or the layer is rendered at its own origin: a moving layer is
         * composited at the fractional position, so its content is fitted to its own pixels): it does not move text off its
         * fit. */
        if (scroll_still(s->d, dl_index) || (dl_index == 0 && shifted)) {
            embi_frame_xform_set_still(s->f, s->xmap[dl_index]);
        }
    }
    return s->xmap[dl_index];
}

/* The frame's clip of a list clip, creating its parent chain first. */
static uint32_t frame_clip(seg *s, uint32_t dl_index)
{
    if (dl_index == 0 || dl_index >= s->nc || dl_index == s->clip_base) {
        return s->base_clip;
    }
    if (s->cmap[dl_index] != EMBI_GFX_UNMAPPED) {
        return s->cmap[dl_index];
    }
    const embi_dclip *c = &s->d->clips.data[dl_index];
    uint32_t parent = c->parent < dl_index ? frame_clip(s, c->parent) : s->base_clip;
    uint32_t xf = frame_xform(s, c->xform);
    uint32_t idx = embi_frame_clip(s->f, c->rect, c->radii, xf, parent);
    s->cmap[dl_index] = idx;
    if (s->retained && s->depth == 0) {
        embi_vec_push(&s->gx->ctouch, dl_index);
    }
    return idx;
}

/* ------------------------------------------------------------------ frames */

static void seg_begin(seg *s)
{
    /* A seg drawn into a rectangle of a larger target (an offset, or a texture larger than the frame) is a region frame
     * over the whole rectangle when it is not a region already: only the rectangle is cleared then. Without the replacing
     * pipeline the frame is not begun, and the draw fails. */
    const bool retained = s->retained && s->depth == 0;
    const bool offset = s->tx != 0 || s->ty != 0 || s->ttw != s->tw || s->tth != s->th;
    if (offset && !s->region && !embi_renderer_region_ok(s->gx->r)) {
        s->f = nullptr;
        return;
    }
    const embi_dev_rect whole = {0, 0, (int32_t)s->tw, (int32_t)s->th};
    if (retained) {
        s->f = embi_frame_begin_scene(s->gx->r, s->tw, s->th, s->scale, s->region || offset, s->region ? s->rect : whole);
    } else if (s->region) {
        s->f = embi_frame_begin_region(s->gx->r, s->tw, s->th, s->scale, s->rect);
    } else if (offset) {
        s->f = embi_frame_begin_region(s->gx->r, s->tw, s->th, s->scale, whole);
    } else {
        s->f = embi_frame_begin(s->gx->r, s->tw, s->th, s->scale);
    }
    if (s->f != nullptr) {
        embi_frame_set_target_offset(s->f, s->tx, s->ty, s->ttw, s->tth);
        /* LCD text needs an opaque backdrop in the same target: the root target when the canvas is
         * opaque. A layer starts transparent, so text in it is drawn gray. */
        if (s->region && s->nrects >= 2u) {
            embi_frame_region_rects(s->f, s->rects, s->nrects);
        }
        embi_frame_set_text_aa(s->f, (embi_text_aa)s->gx->text_aa, s->gx->animating);
        embi_frame_set_text_hinting(s->f, (embi_text_hinting)s->gx->text_hinting);
        embi_frame_set_opaque_backdrop(s->f, s->depth == 0 && (s->clear_rgba >> 24) == 0xFFu);
        memset(s->xmap, 0xFF, s->nx * sizeof *s->xmap);
        memset(s->cmap, 0xFF, s->nc * sizeof *s->cmap);
        if (s->xmap != nullptr && s->nx > 0 && s->ox == 0 && s->oy == 0 && s->fox == 0.0f && s->foy == 0.0f) {
            s->xmap[0] = 0;
        }
        if (retained) {
            embi_gfx *gx = s->gx;
            gx->xtouch.len = 0;
            gx->ctouch.len = 0;
            /* Everything a chunk's prims depend on besides its items: the frame, the text antialiasing and hinting (and whether
             * the backdrop is opaque, which LCD text needs) and the bitmap glyphs' regions. */
            float sc = s->scale;
            uint32_t scb;
            memcpy(&scb, &sc, sizeof scb);
            uint64_t k = (uint64_t)s->tw | (uint64_t)s->th << 32;
            k = embi_hash64(k ^ ((uint64_t)scb << 7));
            k = embi_hash64(k ^ ((uint64_t)(uint32_t)gx->text_aa | (uint64_t)gx->animating << 8 |
                                 (uint64_t)((s->clear_rgba >> 24) == 0xFFu) << 9 | (uint64_t)((uint32_t)gx->text_hinting & 3u) << 10 |
                                 (uint64_t)gx->bitmap_gen << 16));
            s->seed = k;
        }
    }
}

static void release_pending(seg *s)
{
    for (uint32_t i = 0; i < s->pending.len; i++) {
        embi_layer_release(s->gx->pool, &s->pending.data[i]);
    }
    s->pending.len = 0;
}

/* Ends the frame in progress (recording its passes into the command buffer). The layers it composited can be reused
 * from now on, since their composites are recorded before anything a later frame records. */
static void seg_end(seg *s)
{
    if (s->f != nullptr) {
        embi_frame_end(s->f, s->cmd, s->target, s->clear_pending, s->clear_rgba);
        if (s->retained && s->depth == 0 && embi_renderer_scene_failed(s->gx->r)) {
            s->gx->scene_redo = true;
        }
        s->st->draw_calls += embi_renderer_last_draw_calls(s->gx->r);
        s->st->batches += embi_renderer_last_batches(s->gx->r);
        s->clear_pending = false;
        s->f = nullptr;
    }
    release_pending(s);
}

/* ------------------------------------------------------------------ item drawing */

/* Copies n stops of the list (scaled by alpha) into the gradient scratch, and returns it. */
static embi_stop *gradient_stops(embi_gfx *gx, const embi_dl *d, uint32_t first, uint32_t n, float alpha)
{
    if (gx->capstops < n) {
        uint32_t cap = n > 16 ? n : 16;
        embi_stop *p = SDL_realloc(gx->stops, cap * sizeof *p);
        EMBI_ASSERT(p != nullptr);
        gx->stops = p;
        gx->capstops = cap;
    }
    for (uint32_t i = 0; i < n; i++) {
        const embi_dstop *src = &d->stops.data[first + i];
        gx->stops[i].offset = src->offset;
        gx->stops[i].color = scale_rgba(src->color, alpha);
    }
    gx->nstops = n;
    return gx->stops;
}

static void draw_tiles(seg *s, const embi_ditem *it, const embi_atlas_region *reg, uint32_t tint, uint32_t xf,
                       uint32_t cl)
{
    float fx = it->f[0], fy = it->f[1], sw = it->f[2], sh = it->f[3], stx = it->f[4], sty = it->f[5];
    if (!(sw > 0.0f) || !(sh > 0.0f) || !(stx > 0.0f) || !(sty > 0.0f)) {
        return;
    }
    float x0 = it->rect[0], y0 = it->rect[1], x1 = x0 + it->rect[2], y1 = y0 + it->rect[3];
    const bool nn = (it->flags & EMBI_DF_NEAREST) != 0;
    /* The tiles that overlap the span: tile i covers [fx + i*stx, fx + i*stx + sw), so a tile that only touches the
     * span's edge is not drawn. */
    float ia = floorf((x0 - sw - fx) / stx) + 1.0f, ib = ceilf((x1 - fx) / stx) - 1.0f;
    float ja = floorf((y0 - sh - fy) / sty) + 1.0f, jb = ceilf((y1 - fy) / sty) - 1.0f;
    if (!(ib >= ia) || !(jb >= ja)) {
        return;
    }
    float count = (ib - ia + 1.0f) * (jb - ja + 1.0f);
    const float uv[4] = {0.0f, 0.0f, 1.0f, 1.0f};
    const float radii[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    const float *w = it->widths;
    bool sub = w[2] > w[0] && w[3] > w[1]; /* a sub-rect of the image per tile, each tile clipped to the span */
    if (!(count <= (float)EMBI_GFX_MAX_TILES)) {
        /* Too many tiles to draw one by one. Contiguous tiles of a one texel image are all the same color: one quad over
         * the span (a 1x1 image is a common solid background, and tiled over a page it is millions of tiles). */
        if (reg->w == 1 && reg->h == 1 && stx == sw && sty == sh) {
            embi_frame_image_ex(s->f, it->rect, radii, *reg, uv, tint, xf, cl, nn);
        }
        return;
    }
    for (float j = ja; j <= jb; j += 1.0f) {
        for (float i = ia; i <= ib; i += 1.0f) {
            float rect[4] = {fx + i * stx, fy + j * sty, sw, sh};
            if (sub) {
                float ax = fmaxf(rect[0], x0), ay = fmaxf(rect[1], y0);
                float bx = fminf(rect[0] + sw, x1), by = fminf(rect[1] + sh, y1);
                if (!(bx > ax) || !(by > ay)) {
                    continue;
                }
                float t[4] = {w[0] + (ax - rect[0]) / sw * (w[2] - w[0]), w[1] + (ay - rect[1]) / sh * (w[3] - w[1]),
                              w[0] + (bx - rect[0]) / sw * (w[2] - w[0]), w[1] + (by - rect[1]) / sh * (w[3] - w[1])};
                float r[4] = {ax, ay, bx - ax, by - ay};
                embi_frame_image_ex(s->f, r, radii, *reg, t, tint, xf, cl, nn);
                continue;
            }
            embi_frame_image_ex(s->f, rect, radii, *reg, uv, tint, xf, cl, nn);
        }
    }
}

/* The top edge of a wave at vertex i: alternately at the centerline and one amplitude below it. */
static float wave_top(float yc, float amp, uint32_t i)
{
    return yc - amp / 2.0f + ((i & 1u) ? amp : 0.0f);
}

/* A straight edge as a quadratic curve (its control point at the midpoint). */
static embi_qcurve wave_line(float x0, float y0, float x1, float y1)
{
    return (embi_qcurve){x0, y0, (x0 + x1) / 2.0f, (y0 + y1) / 2.0f, x1, y1};
}

static void draw_decoration(seg *s, const embi_ditem *it, uint32_t rgba, uint32_t xf, uint32_t cl)
{
    float x = it->rect[0], y = it->rect[1], w = it->rect[2], h = it->rect[3];
    if (!(w > 0.0f) || !(h > 0.0f)) {
        return;
    }
    const float zero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    switch (it->sub) {
    case EMBI_DECO_DOUBLE: {
        float t = floorf(h / 3.0f);
        if (t < 1.0f) {
            t = 1.0f;
        }
        float top[4] = {x, y, w, t}, bot[4] = {x, y + h - t, w, t};
        embi_frame_fill(s->f, top, zero, rgba, xf, cl);
        embi_frame_fill(s->f, bot, zero, rgba, xf, cl);
        break;
    }
    case EMBI_DECO_DOTTED:
    case EMBI_DECO_DASHED: {
        /* A dash or a gap is at least one device px (a thinner line would make an unbounded number of pieces), and the
         * count is capped: a line with more pieces than that is drawn solid. The loop is over an integer count, so it
         * always ends. */
        float unit = 1.0f / s->scale;
        bool dotted = it->sub == EMBI_DECO_DOTTED;
        float dash = fmaxf(dotted ? h : 3.0f * h, unit);
        float gap = fmaxf(dotted ? h : 3.0f * h, unit);
        float step = dash + gap;
        float off = fmodf(fmaxf(it->f[0], 0.0f), step); /* the pattern continues from the previous run of the line */
        float count = ceilf((w + off) / step);
        if (!(count <= (float)EMBI_GFX_MAX_DASHES)) {
            float r[4] = {x, y, w, h};
            embi_frame_fill(s->f, r, zero, rgba, xf, cl);
            break;
        }
        uint32_t n = (uint32_t)count;
        float dot = dotted ? h / 2.0f : 0.0f;
        for (uint32_t i = 0; i < n; i++) {
            float p = x - off + (float)i * step;
            if (p < x - 0.001f) {
                continue; /* it started in the previous run of the line, which drew it whole */
            }
            /* A piece that starts here is drawn whole when the line goes on in a later run, so a dot is not cut. */
            float len = it->f[1] > 0.0f ? dash : fminf(dash, x + w - p);
            if (!(len > 0.0f)) {
                break;
            }
            float r[4] = {p, y, len, h};
            const float rr[4] = {dot, dot, dot, dot};
            embi_frame_fill(s->f, r, rr, rgba, xf, cl);
        }
        break;
    }
    case EMBI_DECO_WAVY: {
        /* A zigzag band. Its top edge and bottom edge are polylines, each segment a quadratic curve whose control point
         * is the midpoint (a straight line), joined into one closed outline. The outline depends only on the rect, so
         * its key is the hash of the rect. */
        float half = fmaxf(2.0f, h);
        uint32_t n = (uint32_t)ceilf(w / half);
        if (n < 1) {
            n = 1;
        }
        if (n > EMBI_GFX_MAX_WAVE) {
            n = EMBI_GFX_MAX_WAVE;
        }
        float step = w / (float)n;
        float amp = h;
        float yc = y + h / 2.0f;
        embi_qcurve *cv = SDL_malloc((2 * (size_t)n + 2) * sizeof *cv);
        EMBI_ASSERT(cv != nullptr);
        uint32_t k = 0;
        for (uint32_t i = 0; i < n; i++) {
            cv[k++] = wave_line(x + (float)i * step, wave_top(yc, amp, i), x + (float)(i + 1) * step,
                                wave_top(yc, amp, i + 1));
        }
        cv[k++] = wave_line(x + w, wave_top(yc, amp, n), x + w, wave_top(yc, amp, n) + h);
        for (uint32_t i = n; i > 0; i--) {
            cv[k++] = wave_line(x + (float)i * step, wave_top(yc, amp, i) + h, x + (float)(i - 1) * step,
                                wave_top(yc, amp, i - 1) + h);
        }
        cv[k++] = wave_line(x, wave_top(yc, amp, 0) + h, x, wave_top(yc, amp, 0));
        float rect_key[4] = {x, y, w, h};
        uint64_t key = embi_hash_bytes(rect_key, sizeof rect_key, 0x7a7e) & ~(1ull << 63);
        const float to_local[6] = {1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f};
        embi_paint paint = embi_paint_solid(rgba);
        embi_frame_fill_quads(s->f, key, cv, k, to_local, &paint, EMBI_FILL_NONZERO, xf, cl);
        SDL_free(cv);
        break;
    }
    default: {
        float r[4] = {x, y, w, h};
        embi_frame_fill(s->f, r, zero, rgba, xf, cl);
        break;
    }
    }
}

static void draw_triangle(seg *s, const embi_ditem *it, uint32_t rgba, uint32_t xf, uint32_t cl)
{
    float x = it->rect[0], y = it->rect[1], w = it->rect[2], h = it->rect[3];
    float p[3][2];
    switch (it->sub) {
    case EMBI_TRI_DOWN:
        p[0][0] = x; p[0][1] = y; p[1][0] = x + w; p[1][1] = y; p[2][0] = x + w / 2.0f; p[2][1] = y + h;
        break;
    case EMBI_TRI_LEFT:
        p[0][0] = x + w; p[0][1] = y; p[1][0] = x; p[1][1] = y + h / 2.0f; p[2][0] = x + w; p[2][1] = y + h;
        break;
    case EMBI_TRI_UP:
        p[0][0] = x; p[0][1] = y + h; p[1][0] = x + w / 2.0f; p[1][1] = y; p[2][0] = x + w; p[2][1] = y + h;
        break;
    default:
        p[0][0] = x; p[0][1] = y; p[1][0] = x + w; p[1][1] = y + h / 2.0f; p[2][0] = x; p[2][1] = y + h;
        break;
    }
    embi_qcurve cv[3];
    for (int i = 0; i < 3; i++) {
        int j = (i + 1) % 3;
        cv[i] = (embi_qcurve){p[i][0], p[i][1], (p[i][0] + p[j][0]) / 2.0f, (p[i][1] + p[j][1]) / 2.0f, p[j][0], p[j][1]};
    }
    uint64_t key = embi_hash_bytes(p, sizeof p, 0x7121) & ~(1ull << 63);
    const float to_local[6] = {1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f};
    embi_paint paint = embi_paint_solid(rgba);
    embi_frame_fill_quads(s->f, key, cv, 3, to_local, &paint, EMBI_FILL_NONZERO, xf, cl);
}

/* A check mark (W5e): a six-point polygon in the item's rect. */
static void draw_check(seg *s, const embi_ditem *it, uint32_t rgba, uint32_t xf, uint32_t cl)
{
    static const float k[6][2] = {{0.12f, 0.55f}, {0.27f, 0.42f}, {0.42f, 0.58f},
                                  {0.76f, 0.18f}, {0.90f, 0.31f}, {0.42f, 0.86f}};
    float x = it->rect[0], y = it->rect[1], w = it->rect[2], h = it->rect[3];
    float p[6][2];
    for (int i = 0; i < 6; i++) {
        p[i][0] = x + k[i][0] * w;
        p[i][1] = y + k[i][1] * h;
    }
    embi_qcurve cv[6];
    for (int i = 0; i < 6; i++) {
        int j = (i + 1) % 6;
        cv[i] = (embi_qcurve){p[i][0], p[i][1], (p[i][0] + p[j][0]) / 2.0f, (p[i][1] + p[j][1]) / 2.0f, p[j][0], p[j][1]};
    }
    uint64_t key = embi_hash_bytes(p, sizeof p, 0x7122) & ~(1ull << 63);
    const float to_local[6] = {1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f};
    embi_paint paint = embi_paint_solid(rgba);
    embi_frame_fill_quads(s->f, key, cv, 6, to_local, &paint, EMBI_FILL_NONZERO, xf, cl);
}

/* Whether an item lies wholly outside the region the frame draws: its rect, mapped by its transform when it has one, grown
 * by the margin. Only the items the clip chain cannot hide are tested by their own bounds (the clip chain is not intersected:
 * a bound test per item is all the scan costs). */
/* The device px box (x0, y0, x1, y1) an item may paint, grown by EMBI_GFX_CULL_MARGIN. False: unbounded (a transformed item
 * of a layer segment, or a transform that is not finite). */
static bool item_dev_bounds(const seg *s, const embi_ditem *it, float out[4])
{
    float m = EMBI_GFX_CULL_MARGIN * s->scale;
    float x0, y0, x1, y1;
    if (it->xform == 0) {
        x0 = it->rect[0] * s->scale - m;
        y0 = it->rect[1] * s->scale - m;
        x1 = (it->rect[0] + it->rect[2]) * s->scale + m;
        y1 = (it->rect[1] + it->rect[3]) * s->scale + m;
    } else {
        /* Layer segments (filters, planes) keep their transformed items: those live in the layer's own space. */
        if (s->depth != 0 || it->xform >= s->d->xforms.len) {
            return false;
        }
        const float *xm = s->d->xforms.data[it->xform].m;
        const float *r = it->rect;
        float lx0 = r[0], ly0 = r[1], lx1 = r[0] + r[2], ly1 = r[1] + r[3];
        if (!isfinite(lx0 + ly0 + lx1 + ly1) || !isfinite(xm[0] + xm[1] + xm[2] + xm[3] + xm[4] + xm[5])) {
            return false;
        }
        float px[4] = {lx0, lx1, lx0, lx1}, py[4] = {ly0, ly0, ly1, ly1};
        x0 = y0 = INFINITY;
        x1 = y1 = -INFINITY;
        for (int i = 0; i < 4; i++) {
            float x = xm[0] * px[i] + xm[2] * py[i] + xm[4];
            float y = xm[1] * px[i] + xm[3] * py[i] + xm[5];
            x0 = fminf(x0, x);
            y0 = fminf(y0, y);
            x1 = fmaxf(x1, x);
            y1 = fmaxf(y1, y);
        }
        x0 = x0 * s->scale - m;
        y0 = y0 * s->scale - m;
        x1 = x1 * s->scale + m;
        y1 = y1 * s->scale + m;
    }
    out[0] = x0;
    out[1] = y0;
    out[2] = x1;
    out[3] = y1;
    return true;
}

static bool culled(const seg *s, const embi_ditem *it)
{
    if (!s->cull) {
        return false;
    }
    float b[4];
    if (!item_dev_bounds(s, it, b)) {
        return false;
    }
    return b[2] <= (float)s->cull_rect[0] || b[3] <= (float)s->cull_rect[1] || b[0] >= (float)s->cull_rect[2] ||
           b[1] >= (float)s->cull_rect[3];
}

/* Draws one drawable item with its alpha multiplied by alpha. */
static float fx_scale_of(const seg *s, uint32_t xform);

static void draw_item(seg *s, const embi_ditem *it, float alpha)
{
    embi_gfx *gx = s->gx;
    uint32_t xf = frame_xform(s, it->xform);
    uint32_t cl = frame_clip(s, it->clip);
    switch (it->kind) {
    case EMBI_DI_FILL:
        embi_frame_fill(s->f, it->rect, it->radii, scale_rgba(it->colors[0], alpha), xf, cl);
        break;
    case EMBI_DI_BORDER: {
        uint32_t colors[4], styles[4];
        for (int i = 0; i < 4; i++) {
            colors[i] = scale_rgba(it->colors[i], alpha);
            styles[i] = it->styles[i];
        }
        embi_frame_border_styled(s->f, it->rect, it->radii, it->widths, colors, styles, xf, cl);
        break;
    }
    case EMBI_DI_IMAGE: {
        embi_atlas_region reg;
        embi_str curl = embi_dl_url(s->d, it->aux);
        if (curl.len > 13 && memcmp(curl.ptr, "ember-canvas:", 13) == 0) {
            /* R4b: a canvas element, drawn from its own texture (the version rides in aux2). */
            uint32_t cw = 0, ch = 0;
            char name[64];
            void *key = nullptr;
            size_t n = curl.len - 13 < sizeof name - 1 ? curl.len - 13 : sizeof name - 1;
            memcpy(name, (const char *)curl.ptr + 13, n);
            name[n] = '\0';
            (void)SDL_sscanf(name, "%p", &key);
            SDL_GPUTexture *ct = embi_canvas_gpu_texture(gx->canvas, key, &cw, &ch);
            if (ct != nullptr) {
                s->st->effects = true; /* a texture composite: a draw of its own */
                embi_layer lay = {.tex = ct, .w = cw, .h = ch, .tex_w = cw, .tex_h = ch,
                                  .nearest = (it->flags & EMBI_DF_NEAREST) != 0};
                const float csrc[4] = {0.0f, 0.0f, (float)cw, (float)ch};
                embi_frame_layer(s->f, &lay, csrc, it->rect, it->radii, alpha * (float)(it->colors[0] >> 24) / 255.0f, xf,
                                 cl);
            }
            break;
        }
        if (curl.len > 12 && memcmp(curl.ptr, "ember-frame:", 12) == 0) {
            /* IF1: an iframe, drawn from the texture its document was drawn into (premultiplied, transparent where the
             * document painted nothing). */
            uint32_t fw = 0, fh = 0;
            char name[64];
            void *key = nullptr;
            size_t n = curl.len - 12 < sizeof name - 1 ? curl.len - 12 : sizeof name - 1;
            memcpy(name, (const char *)curl.ptr + 12, n);
            name[n] = '\0';
            (void)SDL_sscanf(name, "%p", &key);
            SDL_GPUTexture *ft = gx->frame_tex != nullptr ? gx->frame_tex(gx->frame_user, key, &fw, &fh) : nullptr;
            if (ft != nullptr && fw > 0 && fh > 0) {
                s->st->effects = true;
                embi_layer lay = {.tex = ft, .w = fw, .h = fh, .tex_w = fw, .tex_h = fh};
                const float fsrc[4] = {0.0f, 0.0f, (float)fw, (float)fh};
                /* 1:1 in device pixels: the texture is the frame's viewport at the view's scale, drawn at its own size
                 * from the content box's corner snapped to a device pixel (the item's clip is the content box), so a
                 * fractional box does not resample the frame's picture. */
                float dst[4] = {it->rect[0], it->rect[1], it->rect[2], it->rect[3]};
                if (s->scale > 0.0f) {
                    dst[0] = roundf(dst[0] * s->scale) / s->scale;
                    dst[1] = roundf(dst[1] * s->scale) / s->scale;
                    dst[2] = (float)fw / s->scale;
                    dst[3] = (float)fh / s->scale;
                }
                embi_frame_layer(s->f, &lay, fsrc, dst, it->radii, alpha * (float)(it->colors[0] >> 24) / 255.0f, xf, cl);
            }
            break;
        }
        if (!image_region(s, embi_dl_url(s->d, it->aux), &reg)) {
            break;
        }
        uint32_t tint = scale_rgba(it->colors[0], alpha);
        if (it->flags & EMBI_DF_TILE) {
            draw_tiles(s, it, &reg, tint, xf, cl);
        } else {
            embi_frame_image_ex(s->f, it->rect, it->radii, reg, it->f, tint, xf, cl, (it->flags & EMBI_DF_NEAREST) != 0);
        }
        break;
    }
    case EMBI_DI_GRADIENT: {
        embi_stop *st = gradient_stops(gx, s->d, it->aux, it->aux2, alpha);
        bool rep = (it->flags & EMBI_DF_REPEAT) != 0;
        switch (it->sub) {
        case EMBI_GRAD_RADIAL_DL:
            embi_frame_radial(s->f, it->rect, it->radii, it->f[0], it->f[1], it->f[2], it->f[3], st, gx->nstops, rep, xf, cl);
            break;
        case EMBI_GRAD_CONIC_DL:
            embi_frame_conic(s->f, it->rect, it->radii, it->f[0], it->f[1], it->f[2], st, gx->nstops, rep, xf, cl);
            break;
        default:
            embi_frame_linear(s->f, it->rect, it->radii, it->f[0], it->f[1], it->f[2], it->f[3], st, gx->nstops, rep, xf,
                              cl);
            break;
        }
        break;
    }
    case EMBI_DI_TEXT: {
        const embi_lay_shaped *run = (const embi_lay_shaped *)s->d->runs.data[it->aux];
        embi_frame_set_lcd_allowed(s->f, alpha >= 1.0f);
        /* text-rendering: geometricPrecision (EMBI_DF_GEOMPREC) draws with no fitting, whatever the view's hinting. */
        const bool geom = (it->flags & EMBI_DF_GEOMPREC) != 0;
        const embi_text_hinting view_mode = embi_frame_text_hinting(s->f);
        if (geom) {
            embi_frame_set_text_hinting(s->f, EMBI_TEXT_HINTING_NONE);
        }
        const uint32_t rgba = scale_rgba(it->colors[0], alpha);
        /* The glyphs of a run drawn as the frame before drew them are taken from the renderer (embi_frame_text_key): the item's
         * content hash says what the run holds in its range, and the origin and color are the rest of what the draw reads.
         * The content hash covers the run's key, which for a run the layout shaped is the hash of its text and of its whole
         * shaping style (the weight, style and font-synthesis that make a synthetic bold or oblique, the direction that sets
         * the bidi levels the draw orders runs by). A run shaped without one (key 0: a form control's text, a list marker,
         * SVG text) has a content hash that does not tell those apart, so its glyphs are drawn every time. */
        uint64_t key = 0, k1 = 0, k2 = 0;
        const uint64_t chash = embi_ditem_chash(it);
        if (run != nullptr) {
            embi_tshim_key(run, &k1, &k2);
        }
        if (chash != 0 && (k1 | k2) != 0) {
            const uint64_t w[4] = {chash, (uint64_t)it->aux3 | (uint64_t)it->aux2 << 32, (uint64_t)rgba,
                                   embi_hash_bytes(it->f, 2 * sizeof it->f[0], 0x7E47u)};
            key = embi_frame_text_key(s->f, embi_hash_bytes(w, sizeof w, 0x7E47u), xf);
        }
        if (key == 0) {
            embi_tshim_draw_range(gx->text, s->f, run, it->aux3, it->aux2, it->f[0], it->f[1], rgba, xf, cl);
        } else if (!embi_frame_text_reuse(s->f, key, xf, cl)) {
            embi_frame_text_keep_begin(s->f);
            embi_tshim_draw_range(gx->text, s->f, run, it->aux3, it->aux2, it->f[0], it->f[1], rgba, xf, cl);
            embi_frame_text_keep_end(s->f, key);
        }
        if (geom) {
            embi_frame_set_text_hinting(s->f, view_mode);
        }
        break;
    }
    case EMBI_DI_DECORATION:
        draw_decoration(s, it, scale_rgba(it->colors[0], alpha), xf, cl);
        break;
    case EMBI_DI_TRIANGLE:
        draw_triangle(s, it, scale_rgba(it->colors[0], alpha), xf, cl);
        break;
    case EMBI_DI_CHECK:
        draw_check(s, it, scale_rgba(it->colors[0], alpha), xf, cl);
        break;
    case EMBI_DI_SHADOW:
        if (it->aux < s->d->shadows.len) {
            const embi_dshadow *sh = &s->d->shadows.data[it->aux];
            embi_frame_shadow(s->f, it->rect, sh->shape, sh->shape_radii, sh->clip, sh->clip_radii, sh->sigma,
                              it->sub == EMBI_SHADOW_INSET, scale_rgba(it->colors[0], alpha), xf, cl);
        }
        break;
    case EMBI_DI_PATH: {
        /* R4c: an SVG shape or stroke: the path of the list filled with a solid color or a gradient. */
        if (it->aux >= s->d->paths.len || it->aux2 + it->aux3 > s->d->stops.len) {
            break;
        }
        embi_path *pp = s->d->paths.data[it->aux].path;
        embi_paint paint;
        memset(&paint, 0, sizeof paint);
        if (it->styles[0] == 0 || it->aux3 == 0) {
            paint = embi_paint_solid(scale_rgba(it->colors[0], alpha));
        } else {
            embi_stop *st = gradient_stops(gx, s->d, it->aux2, it->aux3, alpha);
            paint.kind = it->styles[0] == EMBI_GRAD_RADIAL_DL ? EMBI_PRIM_RADIAL : EMBI_PRIM_LINEAR;
            memcpy(paint.g, it->f, sizeof paint.g);
            paint.stops = st;
            paint.n_stops = gx->nstops;
            paint.repeat = (it->flags & EMBI_DF_REPEAT) != 0;
        }
        if ((it->flags & EMBI_DF_STROKE) != 0) {
            embi_stroke_style ss;
            memset(&ss, 0, sizeof ss);
            ss.width = it->f[0];
            ss.miter_limit = it->f[1];
            ss.cap = (embi_stroke_cap)it->styles[1];
            ss.join = (embi_stroke_join)it->styles[2];
            float sc = fx_scale_of(s, it->xform);
            ss.scale = sc > 1e-6f ? sc : 1.0f;
            embi_frame_stroke_path(s->f, pp, &ss, 0.2f / ss.scale, &paint, xf, cl);
        } else {
            embi_frame_fill_path(s->f, pp, it->sub == 1 ? EMBI_FILL_EVENODD : EMBI_FILL_NONZERO, &paint, xf, cl);
        }
        break;
    }
    default:
        break;
    }
}

/* ------------------------------------------------------------------ replay */

static void replay_range(seg *s, uint32_t begin, uint32_t end, float alpha);
static void render_backdrop(seg *s, const embi_ditem *it, float alpha, SDL_GPUTexture *from_tex, int32_t from_ox,
                            int32_t from_oy, uint32_t from_w, uint32_t from_h, int32_t from_tx, int32_t from_ty);

/* Renders the group [begin, end) into a layer and composites it into the stream with opacity. With mask the layer is a
 * mask (R4c, EMBI_LS_SVGMASK): it multiplies what the stream holds by its alpha (destination-in) instead of drawing over it. */
static void render_group(seg *s, uint32_t begin, uint32_t end, float opacity, bool mask)
{
    embi_gfx *gx = s->gx;
    seg_end(s);
    embi_layer L;
    if (!embi_layer_acquire(gx->pool, s->cw, s->ch, &L)) {
        /* No layer: the items are drawn in place, which is the same picture without the group's isolation. A mask that
         * cannot be rendered leaves its content unmasked. */
        seg_begin(s);
        if (!mask) {
            replay_range(s, begin, end, opacity);
        }
        return;
    }
    seg ls = *s;
    ls.target = L.tex;
    ls.tw = L.tex_w;
    ls.th = L.tex_h;
    ls.tx = 0;
    ls.ty = 0;
    ls.ttw = L.tex_w;
    ls.tth = L.tex_h;
    ls.region = false;
    ls.clear_pending = true;
    ls.clear_rgba = 0;
    ls.f = nullptr;
    ls.pending.data = nullptr;
    ls.pending.len = 0;
    ls.pending.cap = 0;
    ls.depth = s->depth + 1;
    /* The layer's own index maps: the same sizes, fresh arrays. */
    ls.xmap = SDL_malloc(s->nx * sizeof *ls.xmap);
    ls.cmap = SDL_malloc(s->nc * sizeof *ls.cmap);
    EMBI_ASSERT(ls.xmap != nullptr && ls.cmap != nullptr);
    seg_begin(&ls);
    replay_range(&ls, begin, end, 1.0f);
    seg_end(&ls);
    SDL_free(ls.xmap);
    SDL_free(ls.cmap);
    embi_vec_free(&ls.pending);

    seg_begin(s);
    if (s->f != nullptr) {
        const float src[4] = {0.0f, 0.0f, (float)s->cw, (float)s->ch};
        const float dst[4] = {0.0f, 0.0f, (float)s->cw / s->scale, (float)s->ch / s->scale};
        const float radii[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        if (mask) {
            embi_frame_set_blend(s->f, EMBI_BLEND_DSTIN);
        }
        embi_frame_layer(s->f, &L, src, dst, radii, opacity, 0, 0);
        if (mask) {
            embi_frame_set_blend(s->f, EMBI_BLEND_OVER);
        }
        embi_vec_push(&s->pending, L);
        s->st->layers++;
        s->st->effects = true;
    } else {
        embi_layer_release(gx->pool, &L);
    }
}

/* ------------------------------------------------------------------ 3D planes (R3c) */

typedef struct pt2 {
    double x, y;
} pt2;

/* Keeps the part of the polygon where a x + b y + c >= 0. out has room for n + 1 vertices; returns the count. */
static int poly_keep(const pt2 *in, int n, double a, double b, double c, pt2 *out)
{
    int m = 0;
    for (int i = 0; i < n; i++) {
        int k = (i + 1) % n;
        double fi = a * in[i].x + b * in[i].y + c, fk = a * in[k].x + b * in[k].y + c;
        if (fi >= 0.0) {
            out[m++] = in[i];
        }
        if ((fi > 0.0 && fk < 0.0) || (fi < 0.0 && fk > 0.0)) {
            double t = fi / (fi - fk);
            out[m++] = (pt2){in[i].x + (in[k].x - in[i].x) * t, in[i].y + (in[k].y - in[i].y) * t};
        }
    }
    return m;
}

/* The part of the plane that can be seen, and the scale to rasterize it at. The plane's bounds (local px) are cut to the
 * target window (vx0..vy1, in the space the plane is composed into) and to W > 0 through its homography h; every one of
 * those cuts is linear in the local point. The box of what is left is the layer's region (local px, out[4]), and *k the
 * device px per local px the plane takes on screen at its nearest visible point (largest singular value of the map's
 * Jacobian), within [1/16, 2] and exactly 1 between 0.75 and 1.25. False when nothing is visible. */
static bool plane_visible(const embi_dplane *pl, const float vwin[4], float out[4], float *k)
{
    const float *h = pl->h;
    pt2 a[24], b[24];
    int n = 4;
    a[0] = (pt2){pl->bounds[0], pl->bounds[1]};
    a[1] = (pt2){pl->bounds[2], pl->bounds[1]};
    a[2] = (pt2){pl->bounds[2], pl->bounds[3]};
    a[3] = (pt2){pl->bounds[0], pl->bounds[3]};
    n = poly_keep(a, n, h[6], h[7], h[8] - 1e-3, b);
    if (n < 3) {
        return false;
    }
    /* X - x0 W >= 0, x1 W - X >= 0, and the same for Y. */
    const double wx0 = vwin[0], wy0 = vwin[1], wx1 = vwin[2], wy1 = vwin[3];
    n = poly_keep(b, n, h[0] - wx0 * h[6], h[1] - wx0 * h[7], h[2] - wx0 * h[8], a);
    if (n >= 3) {
        n = poly_keep(a, n, wx1 * h[6] - h[0], wx1 * h[7] - h[1], wx1 * h[8] - h[2], b);
    }
    if (n >= 3) {
        n = poly_keep(b, n, h[3] - wy0 * h[6], h[4] - wy0 * h[7], h[5] - wy0 * h[8], a);
    }
    if (n >= 3) {
        n = poly_keep(a, n, wy1 * h[6] - h[3], wy1 * h[7] - h[4], wy1 * h[8] - h[5], b);
    }
    if (n < 3) {
        return false;
    }
    double mnx = 1e30, mny = 1e30, mxx = -1e30, mxy = -1e30, sig = 0.0;
    for (int i = 0; i < n; i++) {
        double x = b[i].x, y = b[i].y;
        mnx = fmin(mnx, x);
        mny = fmin(mny, y);
        mxx = fmax(mxx, x);
        mxy = fmax(mxy, y);
        double X = h[0] * x + h[1] * y + h[2], Y = h[3] * x + h[4] * y + h[5], W = h[6] * x + h[7] * y + h[8];
        if (!(W > 1e-6)) {
            sig = 1e9;
            continue;
        }
        double j00 = (h[0] * W - X * h[6]) / (W * W), j01 = (h[1] * W - X * h[7]) / (W * W);
        double j10 = (h[3] * W - Y * h[6]) / (W * W), j11 = (h[4] * W - Y * h[7]) / (W * W);
        double s1 = 0.5 * (j00 * j00 + j01 * j01 + j10 * j10 + j11 * j11);
        double det = j00 * j11 - j01 * j10;
        double s2 = sqrt(fmax(s1 * s1 - det * det, 0.0));
        sig = fmax(sig, sqrt(s1 + s2));
    }
    mnx = fmax(mnx, pl->bounds[0]);
    mny = fmax(mny, pl->bounds[1]);
    mxx = fmin(mxx, pl->bounds[2]);
    mxy = fmin(mxy, pl->bounds[3]);
    if (!(mxx > mnx) || !(mxy > mny)) {
        return false;
    }
    out[0] = (float)mnx;
    out[1] = (float)mny;
    out[2] = (float)mxx;
    out[3] = (float)mxy;
    /* Near native size the layer stays at native size: resampling a plane that is 0.75 to 1.25 times its size would blur edges
     * that look fine at 1, for a saving of nothing. */
    *k = (sig >= 0.75 && sig <= 1.25) ? 1.0f : (float)fmin(2.0, fmax(1.0 / 16.0, sig));
    return true;
}

/* Renders the plane (the LAYER_BEGIN at index bi, its items up to end) into a layer of its own and composites it with the
 * plane's homography (R3c). The layer covers the visible part of the plane only (plane_visible) at the scale the plane has
 * on screen, snapped to whole layer px; its items keep the space they were built in, with the layer's origin subtracted
 * from every transform (seg.ox, oy: x0, y0 at the layer's scale). */
static void render_plane(seg *s, uint32_t bi, uint32_t end)
{
    embi_gfx *gx = s->gx;
    const embi_ditem *bit = &s->d->items.data[bi];
    if (bit->aux2 >= s->d->planes.len) {
        return;
    }
    const embi_dplane pl = s->d->planes.data[bit->aux2];
    const float sc = s->scale;
    /* The target window in the space the plane is composed into, with a px of margin for the filtering at the edge. */
    const float ssx = (float)s->ox / sc, ssy = (float)s->oy / sc; /* this seg's origin in its items' space */
    const float vwin[4] = {ssx - 1.0f, ssy - 1.0f, ssx + (float)s->cw / sc + 1.0f, ssy + (float)s->ch / sc + 1.0f};
    float reg[4], k = 1.0f;
    if (!plane_visible(&pl, vwin, reg, &k)) {
        return;
    }
    /* The layer holds at most a few viewports of px, and no side is longer than 8192. */
    const double budget = 2.0 * (double)s->cw * (double)s->ch + 65536.0;
    float scl = sc * k;
    float x0 = 0.0f, y0 = 0.0f, x1 = 0.0f, y1 = 0.0f;
    for (int iter = 0; iter < 24; iter++) {
        x0 = floorf(reg[0] * scl);
        y0 = floorf(reg[1] * scl);
        x1 = ceilf(reg[2] * scl);
        y1 = ceilf(reg[3] * scl);
        if ((double)(x1 - x0) <= 8192.0 && (double)(y1 - y0) <= 8192.0 &&
            (double)(x1 - x0) * (double)(y1 - y0) <= budget) {
            break;
        }
        scl *= 0.8f;
    }
    if (!(x1 > x0) || !(y1 > y0) || (x1 - x0) > 8192.0f || (y1 - y0) > 8192.0f || !(fabsf(x0) < 1e9f) || !(fabsf(y0) < 1e9f)) {
        return; /* nothing to draw, or an origin seg.ox, oy cannot hold */
    }
    uint32_t w = (uint32_t)(x1 - x0), h = (uint32_t)(y1 - y0);
    seg_end(s);
    embi_layer L;
    if (!embi_layer_acquire(gx->pool, w, h, &L)) {
        seg_begin(s);
        return;
    }
    seg ls = *s;
    ls.target = L.tex;
    ls.tw = L.tex_w;
    ls.th = L.tex_h;
    ls.tx = 0;
    ls.ty = 0;
    ls.ttw = L.tex_w;
    ls.tth = L.tex_h;
    ls.cw = w;
    ls.ch = h;
    ls.region = false;
    ls.cull = false;
    ls.clear_pending = true;
    ls.clear_rgba = 0;
    ls.f = nullptr;
    ls.pending.data = nullptr;
    ls.pending.len = 0;
    ls.pending.cap = 0;
    ls.depth = s->depth + 1;
    ls.scale = scl;
    ls.ox = (int32_t)x0; /* x0, y0 are whole layer px within +-8192 * 2^k: exact */
    ls.oy = (int32_t)y0;
    ls.xmap = SDL_malloc((s->nx > 0 ? s->nx : 1) * sizeof *ls.xmap);
    ls.cmap = SDL_malloc((s->nc > 0 ? s->nc : 1) * sizeof *ls.cmap);
    EMBI_ASSERT(ls.xmap != nullptr && ls.cmap != nullptr);
    seg_begin(&ls);
    replay_range(&ls, bi + 1, end, 1.0f);
    seg_end(&ls);
    SDL_free(ls.xmap);
    SDL_free(ls.cmap);
    embi_vec_free(&ls.pending);

    seg_begin(s);
    if (s->f != nullptr) {
        /* The homography into this seg's space: subtract the seg's own origin from X and Y. */
        float hm[9];
        for (int i = 0; i < 9; i++) {
            hm[i] = pl.h[i];
        }
        for (int c = 0; c < 3; c++) {
            hm[c] -= ssx * pl.h[6 + c];
            hm[3 + c] -= ssy * pl.h[6 + c];
        }
        const float src[4] = {0.0f, 0.0f, (float)w, (float)h};
        const float dst[4] = {x0 / scl, y0 / scl, (float)w / scl, (float)h / scl};
        embi_frame_layer_proj(s->f, &L, src, dst, bit->f[0], hm, frame_clip(s, bit->clip));
        embi_vec_push(&s->pending, L);
        s->st->layers++;
        s->st->effects = true;
    } else {
        embi_layer_release(gx->pool, &L);
    }
}


/* ------------------------------------------------------------------ filters (R3a) */

static embi_fx *gfx_fx(embi_gfx *gx)
{
    if (gx->fx == nullptr && !gx->fx_failed) {
        gx->fx = embi_fx_create(gx->g, gx->fmt, gx->pool);
        gx->fx_failed = gx->fx == nullptr;
    }
    return gx->fx;
}

/* An integer device rect, half open. */


static bool irect_empty(const irect *r)
{
    return r->x1 <= r->x0 || r->y1 <= r->y0;
}

static irect irect_clip(irect a, irect b)
{
    irect r = {a.x0 > b.x0 ? a.x0 : b.x0, a.y0 > b.y0 ? a.y0 : b.y0, a.x1 < b.x1 ? a.x1 : b.x1,
               a.y1 < b.y1 ? a.y1 : b.y1};
    return r;
}

static void map_bbox(const float m[6], const float r[4], float out[4])
{
    float xs[4] = {r[0], r[0] + r[2], r[0], r[0] + r[2]};
    float ys[4] = {r[1], r[1], r[1] + r[3], r[1] + r[3]};
    for (int i = 0; i < 4; i++) {
        float x = m[0] * xs[i] + m[2] * ys[i] + m[4];
        float y = m[1] * xs[i] + m[3] * ys[i] + m[5];
        if (i == 0) {
            out[0] = out[2] = x;
            out[1] = out[3] = y;
        } else {
            out[0] = fminf(out[0], x);
            out[1] = fminf(out[1], y);
            out[2] = fmaxf(out[2], x);
            out[3] = fmaxf(out[3], y);
        }
    }
}

/* The page px box of an item (its rect mapped by its transform) intersected with its clip chain up to the clip `stop`
 * (exclusive; 0 for the whole chain); x0, y0, x1, y1. */
static bool page_bounds(const embi_dl *d, const embi_ditem *it, bool clipped, uint32_t stop, float out[4])
{
    if (!(it->rect[2] > 0.0f) || !(it->rect[3] > 0.0f)) {
        return false;
    }
    static const float id[6] = {1, 0, 0, 1, 0, 0};
    map_bbox(it->xform < d->xforms.len ? d->xforms.data[it->xform].m : id, it->rect, out);
    if (!clipped) {
        return true;
    }
    for (uint32_t c = it->clip; c != 0 && c != stop && c < d->clips.len; c = d->clips.data[c].parent) {
        const embi_dclip *k = &d->clips.data[c];
        float b[4];
        map_bbox(k->xform < d->xforms.len ? d->xforms.data[k->xform].m : id, k->rect, b);
        out[0] = fmaxf(out[0], b[0]);
        out[1] = fmaxf(out[1], b[1]);
        out[2] = fminf(out[2], b[2]);
        out[3] = fminf(out[3], b[3]);
        if (!(out[2] > out[0]) || !(out[3] > out[1])) {
            return false;
        }
    }
    return true;
}

static float fx_scale_of(const seg *s, uint32_t xform);

static bool is_paint_item(uint8_t kind)
{
    return kind != EMBI_DI_LAYER_BEGIN && kind != EMBI_DI_LAYER_END;
}

/* The CSS px lengths of a filter turn into layer px by the scale of the filtered box's transform and the device scale. */
static float fx_scale_of(const seg *s, uint32_t xform)
{
    static const float id[6] = {1, 0, 0, 1, 0, 0};
    const float *m = xform < s->d->xforms.len ? s->d->xforms.data[xform].m : id;
    float det = fabsf(m[0] * m[3] - m[1] * m[2]);
    return sqrtf(det) * s->scale;
}

/* How far the filter steps spread ink, in layer px. */
static float fx_reach(const embi_dl *d, uint32_t first, uint32_t n, float k)
{
    float r = 0.0f;
    for (uint32_t i = 0; i < n && first + i < d->fx.len; i++) {
        const embi_dfx *x = &d->fx.data[first + i];
        if (x->kind == EMBI_FX_BLUR) {
            r += 3.0f * fminf(x->sigma, EMBI_FX_SIGMA_MAX) * k;
        } else if (x->kind == EMBI_FX_SHADOW) {
            r += (fminf(fmaxf(fabsf(x->dx), fabsf(x->dy)), 1e7f) + 3.0f * fminf(x->sigma, EMBI_FX_SIGMA_MAX)) * k;
        }
    }
    return ceilf(fminf(r, 4.0e6f)) + 1.0f;
}

/* The grid the blur pyramid of the steps [first, first + n) runs on, in layer px: a layer whose origin is a multiple of 2^k
 * (k levels for the largest sigma, at most 6) downsamples the same page texels whatever its offset, so two layers that hold
 * the same picture blur the same. 1 when no blur needs a pyramid. */
static int32_t fx_pyramid_grid(const embi_dl *d, uint32_t first, uint32_t n, float k)
{
    float smax = 0.0f;
    for (uint32_t i = 0; i < n && first + i < d->fx.len; i++) {
        const embi_dfx *x = &d->fx.data[first + i];
        if (x->kind == EMBI_FX_BLUR || x->kind == EMBI_FX_SHADOW) {
            smax = fmaxf(smax, fminf(x->sigma, EMBI_FX_SIGMA_MAX) * k);
        }
    }
    int32_t g = 1;
    while (smax > EMBI_FX_SIGMA_DIRECT && g < 64) {
        smax *= 0.5f;
        g *= 2;
    }
    return g;
}

/* Floor of v to a multiple of g (g > 0). */
static int32_t floor_to(int32_t v, int32_t g)
{
    int32_t r = v % g;
    return r == 0 ? v : (r > 0 ? v - r : v - r - g);
}

/* Applies the steps [first, first + n) to the layer *cur: the result replaces *cur (the layers in between come
 * from the pool and go back to it). False when a pass failed (the layer is then unspecified). */
static bool fx_apply(embi_gfx *gx, SDL_GPUCommandBuffer *cmd, const embi_dl *d, uint32_t first, uint32_t n, float k,
                     embi_layer *cur, bool clamp)
{
    embi_fx *fx = gfx_fx(gx);
    if (fx == nullptr) {
        return false;
    }
    for (uint32_t i = 0; i < n && first + i < d->fx.len; i++) {
        const embi_dfx *x = &d->fx.data[first + i];
        embi_layer out;
        if (!embi_layer_acquire(gx->pool, cur->w, cur->h, &out)) {
            return false;
        }
        bool ok = false;
        if (x->kind == EMBI_FX_BLUR) {
            ok = embi_fx_blur_edge(fx, cmd, cur, &out, x->sigma * k, clamp);
        } else if (x->kind == EMBI_FX_MATRIX) {
            ok = embi_fx_matrix(fx, cmd, cur, &out, x->m);
        } else if (x->kind == EMBI_FX_SHADOW) {
            embi_layer blurred;
            if (embi_layer_acquire(gx->pool, cur->w, cur->h, &blurred)) {
                ok = embi_fx_blur(fx, cmd, cur, &blurred, x->sigma * k) &&
                     embi_fx_drop_shadow(fx, cmd, cur, &blurred, &out, x->dx * k, x->dy * k, x->color);
                embi_layer_release(gx->pool, &blurred);
            }
        }
        embi_layer_release(gx->pool, cur);
        *cur = out;
        if (!ok) {
            return false;
        }
    }
    return true;
}

/* The first index of the content of a group: a composite group holds its mask layers (EMBI_LS_MASK groups) first. */
static uint32_t content_first(const embi_dl *d, uint32_t begin, uint32_t end)
{
    const embi_ditem *b = &d->items.data[begin];
    uint32_t first = begin + 1;
    if (b->sub != EMBI_LS_COMPOSITE) {
        return first;
    }
    for (uint32_t m = 0; m < b->colors[2] && first < end; m++) {
        const embi_ditem *it = &d->items.data[first];
        if (it->kind != EMBI_DI_LAYER_BEGIN || it->sub != EMBI_LS_MASK || it->aux <= first || it->aux >= end) {
            break;
        }
        first = it->aux + 1;
    }
    return first;
}

/* A layer-sized stream: a seg that renders into the pooled layer L, whose pixel (0, 0) is the device px lay.(x0, y0) of the
 * parent stream s. The items inside keep the space they were built in. clip_base is the list clip the group's composite
 * applies (the items are not clipped by it nor by its parents). */
/* Opens the stream of a layer of its own texture whose content starts at the target device px (lay->x0 + fox, lay->y0 + foy). */
static void layer_seg_open_at(seg *ls, const seg *s, const embi_layer *L, const irect *lay, uint32_t clip_base, float fox,
                              float foy)
{
    *ls = *s;
    ls->fox = fox;
    ls->foy = foy;
    ls->base_clip = 0;
    ls->target = L->tex;
    ls->tw = L->tex_w;
    ls->th = L->tex_h;
    ls->tx = 0;
    ls->ty = 0;
    ls->ttw = L->tex_w;
    ls->tth = L->tex_h;
    ls->cw = L->w;
    ls->ch = L->h;
    ls->ox = lay->x0;
    ls->oy = lay->y0;
    ls->clip_base = clip_base;
    ls->region = false;
    ls->clear_pending = true;
    ls->clear_rgba = 0;
    ls->f = nullptr;
    ls->pending.data = nullptr;
    ls->pending.len = 0;
    ls->pending.cap = 0;
    ls->depth = s->depth + 1;
    ls->cull = true;
    ls->cull_rect[0] = lay->x0;
    ls->cull_rect[1] = lay->y0;
    ls->cull_rect[2] = lay->x1;
    ls->cull_rect[3] = lay->y1;
    ls->xmap = SDL_malloc((s->nx > 0 ? s->nx : 1) * sizeof *ls->xmap);
    ls->cmap = SDL_malloc((s->nc > 0 ? s->nc : 1) * sizeof *ls->cmap);
    EMBI_ASSERT(ls->xmap != nullptr && ls->cmap != nullptr);
    seg_begin(ls);
}

static void layer_seg_open(seg *ls, const seg *s, const embi_layer *L, const irect *lay, uint32_t clip_base)
{
    layer_seg_open_at(ls, s, L, lay, clip_base, 0.0f, 0.0f);
}

static void layer_seg_close(seg *ls)
{
    seg_end(ls);
    SDL_free(ls->xmap);
    SDL_free(ls->cmap);
    embi_vec_free(&ls->pending);
}

/* Replaces *L by `out` (released *L). */
static void layer_swap(embi_gfx *gx, embi_layer *L, embi_layer *out)
{
    embi_layer_release(gx->pool, L);
    *L = *out;
}

/* Multiplies the layer *L by the coverage of the clip-path cp (R3b): the shape is drawn opaque white into a layer of its own
 * (the outline in the space of the group's transform) and the pass scales L by its alpha. */
static bool apply_clip_path(seg *s, const embi_ditem *b, const embi_dcpath *cp, const irect *lay, embi_layer *L)
{
    embi_gfx *gx = s->gx;
    embi_fx *fx = gfx_fx(gx);
    embi_layer C, out;
    if (fx == nullptr || !embi_layer_acquire(gx->pool, L->w, L->h, &C)) {
        return false;
    }
    seg cs;
    layer_seg_open(&cs, s, &C, lay, b->clip);
    if (cs.f != nullptr) {
        uint32_t xf = frame_xform(&cs, b->xform);
        if (cp->kind == EMBI_CP_RRECT) {
            embi_frame_fill(cs.f, cp->rect, cp->radii, 0xFFFFFFFFu, xf, 0);
        } else if (cp->kind == EMBI_CP_PATH && cp->n > 0 && cp->first + cp->n <= s->d->curves.len) {
            static_assert(sizeof(embi_dcurve) == sizeof(embi_qcurve), "the curve layouts match");
            const embi_qcurve *qc = (const embi_qcurve *)(const void *)&s->d->curves.data[cp->first];
            uint64_t key = embi_hash_bytes(qc, (size_t)cp->n * sizeof *qc, 0xC11Bu) | (1ull << 63);
            static const float id[6] = {1, 0, 0, 1, 0, 0};
            embi_paint white = embi_paint_solid(0xFFFFFFFFu);
            embi_frame_fill_quads(cs.f, key, qc, cp->n, id, &white, cp->evenodd ? EMBI_FILL_EVENODD : EMBI_FILL_NONZERO, xf, 0);
        }
    }
    layer_seg_close(&cs);
    bool ok = embi_layer_acquire(gx->pool, L->w, L->h, &out);
    if (ok) {
        ok = embi_fx_mask_apply(fx, s->cmd, L, &C, &out);
        if (ok) {
            layer_swap(gx, L, &out);
        } else {
            embi_layer_release(gx->pool, &out);
        }
    }
    embi_layer_release(gx->pool, &C);
    return ok;
}

/* Multiplies *L by the mask layers (R3b) of the group b: each layer is rendered into a layer, converted to its mask values
 * (the alpha, or the luminance), and the layers are combined from the bottom one up by their mask-composite operators. */
static bool apply_masks(seg *s, const embi_ditem *b, uint32_t begin, const irect *lay, embi_layer *L)
{
    embi_gfx *gx = s->gx;
    const embi_dl *d = s->d;
    embi_fx *fx = gfx_fx(gx);
    if (fx == nullptr) {
        return false;
    }
    uint32_t n = b->colors[2];
    uint32_t *starts = SDL_malloc((n > 0 ? n : 1) * sizeof *starts);
    EMBI_ASSERT(starts != nullptr);
    uint32_t cnt = 0, i = begin + 1;
    for (uint32_t m = 0; m < n; m++) {
        const embi_ditem *it = &d->items.data[i];
        if (it->kind != EMBI_DI_LAYER_BEGIN || it->sub != EMBI_LS_MASK) {
            break;
        }
        starts[cnt++] = i;
        i = it->aux + 1;
    }
    embi_layer acc;
    bool have = false, ok = true;
    for (uint32_t m = cnt; m-- > 0 && ok;) {
        const embi_ditem *mit = &d->items.data[starts[m]];
        embi_layer M;
        if (!embi_layer_acquire(gx->pool, L->w, L->h, &M)) {
            ok = false;
            break;
        }
        seg ms;
        layer_seg_open(&ms, s, &M, lay, b->clip);
        replay_range(&ms, starts[m] + 1, mit->aux, 1.0f);
        layer_seg_close(&ms);
        if (mit->colors[0] == EMBI_MM_LUMINANCE) {
            embi_layer lum;
            if (embi_layer_acquire(gx->pool, L->w, L->h, &lum)) {
                if (embi_fx_mask_luminance(fx, s->cmd, &M, &lum)) {
                    layer_swap(gx, &M, &lum);
                } else {
                    embi_layer_release(gx->pool, &lum);
                    ok = false;
                }
            } else {
                ok = false;
            }
        }
        if (!ok) {
            embi_layer_release(gx->pool, &M);
            break;
        }
        if (!have) {
            acc = M; /* the bottom layer has nothing below it: its operator does not apply */
            have = true;
            continue;
        }
        embi_layer out;
        if (embi_layer_acquire(gx->pool, L->w, L->h, &out)) {
            ok = embi_fx_mask_combine(fx, s->cmd, &M, &acc, &out, mit->colors[1]);
            if (ok) {
                layer_swap(gx, &acc, &out);
            } else {
                embi_layer_release(gx->pool, &out);
            }
        } else {
            ok = false;
        }
        embi_layer_release(gx->pool, &M);
    }
    SDL_free(starts);
    if (!have) {
        return ok;
    }
    if (ok) {
        embi_layer out;
        if (embi_layer_acquire(gx->pool, L->w, L->h, &out)) {
            ok = embi_fx_mask_apply(fx, s->cmd, L, &acc, &out);
            if (ok) {
                layer_swap(gx, L, &out);
            } else {
                embi_layer_release(gx->pool, &out);
            }
        } else {
            ok = false;
        }
    }
    embi_layer_release(gx->pool, &acc);
    return ok;
}

/* Blends *L onto what the target of s holds under it (R3b): copies that region of the target (every frame of s so far has
 * been recorded), runs the blend pass and replaces L by the blended layer. vis is the part of the layer that is inside the
 * target. */
static bool apply_blend(seg *s, uint32_t mode, const irect *lay, const irect *vis, embi_layer *L)
{
    embi_gfx *gx = s->gx;
    embi_fx *fx = gfx_fx(gx);
    embi_layer bk, out;
    if (fx == nullptr || !embi_layer_acquire(gx->pool, L->w, L->h, &bk)) {
        return false;
    }
    SDL_GPUCopyPass *cp = embi_gpu_begin_copy_pass(s->cmd);
    if (cp == nullptr) {
        embi_layer_release(gx->pool, &bk);
        return false;
    }
    const SDL_GPUTextureLocation from = {
        .texture = s->target, .x = (Uint32)(vis->x0 - s->ox + s->tx), .y = (Uint32)(vis->y0 - s->oy + s->ty)};
    const SDL_GPUTextureLocation to = {
        .texture = bk.tex, .x = (Uint32)(vis->x0 - lay->x0), .y = (Uint32)(vis->y0 - lay->y0)};
    SDL_CopyGPUTextureToTexture(cp, &from, &to, (Uint32)(vis->x1 - vis->x0), (Uint32)(vis->y1 - vis->y0), 1, false);
    SDL_EndGPUCopyPass(cp);
    bool ok = embi_layer_acquire(gx->pool, L->w, L->h, &out);
    if (ok) {
        ok = embi_fx_blend(fx, s->cmd, L, &bk, &out, mode);
        if (ok) {
            layer_swap(gx, L, &out);
        } else {
            embi_layer_release(gx->pool, &out);
        }
    }
    embi_layer_release(gx->pool, &bk);
    return ok;
}

/* mix-blend-mode: plus-lighter (R3b): the sum of the layer (with the group's clip and opacity applied) and the target replaces
 * the target under the layer. Everything the composite would do (the clip, the opacity) is done on the layer first, because
 * the result is copied into the target and not drawn. */
static bool apply_plus(seg *s, const embi_ditem *b, const irect *lay, const irect *vis, float opacity, embi_layer *L)
{
    embi_gfx *gx = s->gx;
    embi_fx *fx = gfx_fx(gx);
    if (fx == nullptr) {
        return false;
    }
    if (b->clip != 0) {
        embi_layer C, out;
        if (!embi_layer_acquire(gx->pool, L->w, L->h, &C)) {
            return false;
        }
        seg cs;
        layer_seg_open(&cs, s, &C, lay, 0);
        if (cs.f != nullptr) {
            const float r[4] = {(float)lay->x0 / s->scale, (float)lay->y0 / s->scale, (float)(lay->x1 - lay->x0) / s->scale,
                                (float)(lay->y1 - lay->y0) / s->scale};
            const float zero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            uint32_t xf = frame_xform(&cs, 0);
            embi_frame_fill(cs.f, r, zero, 0xFFFFFFFFu, xf, frame_clip(&cs, b->clip));
        }
        layer_seg_close(&cs);
        bool ok = embi_layer_acquire(gx->pool, L->w, L->h, &out);
        if (ok) {
            ok = embi_fx_mask_apply(fx, s->cmd, L, &C, &out);
            if (ok) {
                layer_swap(gx, L, &out);
            } else {
                embi_layer_release(gx->pool, &out);
            }
        }
        embi_layer_release(gx->pool, &C);
        if (!ok) {
            return false;
        }
    }
    embi_layer bk, sum;
    if (!embi_layer_acquire(gx->pool, L->w, L->h, &bk)) {
        return false;
    }
    if (!embi_layer_acquire(gx->pool, L->w, L->h, &sum)) {
        embi_layer_release(gx->pool, &bk);
        return false;
    }
    SDL_GPUCopyPass *cp = embi_gpu_begin_copy_pass(s->cmd);
    bool ok = cp != nullptr;
    if (ok) {
        const SDL_GPUTextureLocation from = {
            .texture = s->target, .x = (Uint32)(vis->x0 - s->ox + s->tx), .y = (Uint32)(vis->y0 - s->oy + s->ty)};
        const SDL_GPUTextureLocation to = {
            .texture = bk.tex, .x = (Uint32)(vis->x0 - lay->x0), .y = (Uint32)(vis->y0 - lay->y0)};
        SDL_CopyGPUTextureToTexture(cp, &from, &to, (Uint32)(vis->x1 - vis->x0), (Uint32)(vis->y1 - vis->y0), 1, false);
        SDL_EndGPUCopyPass(cp);
    }
    ok = ok && embi_fx_plus(fx, s->cmd, L, &bk, &sum, opacity);
    if (ok) {
        cp = embi_gpu_begin_copy_pass(s->cmd);
        ok = cp != nullptr;
        if (ok) {
            const SDL_GPUTextureLocation from = {
                .texture = sum.tex, .x = (Uint32)(vis->x0 - lay->x0), .y = (Uint32)(vis->y0 - lay->y0)};
            const SDL_GPUTextureLocation to = {
                .texture = s->target, .x = (Uint32)(vis->x0 - s->ox + s->tx), .y = (Uint32)(vis->y0 - s->oy + s->ty)};
            SDL_CopyGPUTextureToTexture(cp, &from, &to, (Uint32)(vis->x1 - vis->x0), (Uint32)(vis->y1 - vis->y0), 1, false);
            SDL_EndGPUCopyPass(cp);
        }
    }
    embi_layer_release(gx->pool, &bk);
    embi_layer_release(gx->pool, &sum);
    return ok;
}

/* Renders the group [begin + 1, end) (the group opened at index begin: filtered, or composite with a blend mode, a clip-path, a
 * mask or an isolation) into a layer sized to its ink, applies the filter steps, the clip-path, the mask and the opacity, and
 * composites the result with the group's clip, blended onto the target when the group has a blend mode. */
static void render_filter_group(seg *s, uint32_t begin, uint32_t end, float opacity)
{
    embi_gfx *gx = s->gx;
    const embi_dl *d = s->d;
    const embi_ditem *b = &d->items.data[begin];
    const bool comp = b->sub == EMBI_LS_COMPOSITE;
    const uint32_t blend = comp ? b->colors[0] : 0;
    const embi_dcpath *cpath = comp && b->colors[1] > 0 && b->colors[1] - 1 < d->cpaths.len ? &d->cpaths.data[b->colors[1] - 1]
                                                                                              : nullptr;
    if (cpath != nullptr && cpath->kind == EMBI_CP_EMPTY) {
        return; /* a clip-path with no area clips everything away */
    }
    const uint32_t cfirst = content_first(d, begin, end);
    float k = fx_scale_of(s, b->xform);
    float reach = fminf(fx_reach(d, b->aux2, b->aux3, k), 4.0f * (float)EMBI_LAYER_MAX_SIDE);

    /* The ink of the group in page px. */
    float u[4] = {INFINITY, INFINITY, -INFINITY, -INFINITY};
    for (uint32_t i = cfirst; i < end; i++) {
        const embi_ditem *it = &d->items.data[i];
        float pb[4];
        if (!is_paint_item(it->kind) || !page_bounds(d, it, true, b->clip, pb)) {
            continue;
        }
        float m = it->kind == EMBI_DI_TEXT ? 0.25f * it->rect[3] + 1.0f : 1.0f;
        u[0] = fminf(u[0], pb[0] - m);
        u[1] = fminf(u[1], pb[1] - m);
        u[2] = fmaxf(u[2], pb[2] + m);
        u[3] = fmaxf(u[3], pb[3] + m);
    }
    if (!(u[2] > u[0]) || !(u[3] > u[1])) {
        return;
    }
    const irect view = {s->ox, s->oy, s->ox + (int32_t)s->cw, s->oy + (int32_t)s->ch};
    irect ink = {(int32_t)floorf(fmaxf(u[0] * s->scale, -1e8f)), (int32_t)floorf(fmaxf(u[1] * s->scale, -1e8f)),
                 (int32_t)ceilf(fminf(u[2] * s->scale, 1e8f)), (int32_t)ceilf(fminf(u[3] * s->scale, 1e8f))};
    /* reach <= 4 * MAX_SIDE and every operand is within +-1e8 plus a view size, so int32 cannot overflow. */
    const int32_t rc = (int32_t)reach;
    irect grown = {ink.x0 - rc, ink.y0 - rc, ink.x1 + rc, ink.y1 + rc};
    irect vis = irect_clip(grown, view);
    irect big = {view.x0 - rc, view.y0 - rc, view.x1 + rc, view.y1 + rc};
    irect lay = irect_clip(grown, big);
    if (irect_empty(&vis) || irect_empty(&lay)) {
        return;
    }
    {
        /* The pyramid grid follows the page: the origin of the layer is a multiple of its factor. */
        const int32_t g = fx_pyramid_grid(d, b->aux2, b->aux3, k);
        if (g > 1) {
            irect snapped = lay;
            snapped.x0 = floor_to(lay.x0, g);
            snapped.y0 = floor_to(lay.y0, g);
            if (snapped.x1 - snapped.x0 <= (int32_t)EMBI_LAYER_MAX_SIDE &&
                snapped.y1 - snapped.y0 <= (int32_t)EMBI_LAYER_MAX_SIDE) {
                lay = snapped;
            }
        }
    }
    if (lay.x1 - lay.x0 > (int32_t)EMBI_LAYER_MAX_SIDE || lay.y1 - lay.y0 > (int32_t)EMBI_LAYER_MAX_SIDE) {
        lay = vis;
    }
    seg_end(s);
    embi_layer L;
    if (!embi_layer_acquire(gx->pool, (uint32_t)(lay.x1 - lay.x0), (uint32_t)(lay.y1 - lay.y0), &L)) {
        /* No layer: the items are drawn in place, the same picture without the filter. */
        seg_begin(s);
        replay_range(s, cfirst, end, opacity);
        return;
    }
    seg ls;
    layer_seg_open(&ls, s, &L, &lay, b->clip);
    uint32_t first = cfirst;
    /* A backdrop-filter of the filtered element itself is part of what the filter applies to: it reads the target
     * the group is drawn into (the parent's), then the layer holds its result. */
    for (; first < end && d->items.data[first].kind == EMBI_DI_BACKDROP; first++) {
        if (ls.f != nullptr && !culled(&ls, &d->items.data[first])) {
            render_backdrop(&ls, &d->items.data[first], 1.0f, s->target, s->ox, s->oy, s->cw, s->ch, s->tx, s->ty);
        }
    }
    replay_range(&ls, first, end, 1.0f);
    layer_seg_close(&ls);
    s->st->layers++;
    s->st->effects = true;

    bool ok = fx_apply(gx, s->cmd, d, b->aux2, b->aux3, k, &L, false);
    if (ok && cpath != nullptr) {
        ok = apply_clip_path(s, b, cpath, &lay, &L);
        s->st->layers++;
        s->st->effects = true;
    }
    if (ok && comp && b->colors[2] > 0) {
        ok = apply_masks(s, b, begin, &lay, &L);
        s->st->layers += b->colors[2];
        s->st->effects = true;
    }
    if (ok && blend == EMBI_BM_PLUS_LIGHTER) {
        ok = apply_plus(s, b, &lay, &vis, opacity, &L);
        s->st->layers += 2;
        s->st->effects = true;
        seg_begin(s);
        embi_layer_release(gx->pool, &L);
        return;
    }
    if (ok && blend != EMBI_BM_NORMAL) {
        ok = apply_blend(s, blend, &lay, &vis, &L);
        s->st->layers++;
        s->st->effects = true;
    }
    seg_begin(s);
    if (s->f == nullptr || !ok || L.tex == nullptr) {
        embi_layer_release(gx->pool, &L);
        return;
    }
    const float src[4] = {(float)(vis.x0 - lay.x0), (float)(vis.y0 - lay.y0), (float)(vis.x1 - vis.x0),
                          (float)(vis.y1 - vis.y0)};
    const float dst[4] = {(float)vis.x0 / s->scale, (float)vis.y0 / s->scale, (float)(vis.x1 - vis.x0) / s->scale,
                          (float)(vis.y1 - vis.y0) / s->scale};
    const float radii[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    embi_frame_layer(s->f, &L, src, dst, radii, opacity, frame_xform(s, 0), frame_clip(s, b->clip));
    embi_vec_push(&s->pending, L);
}

/* backdrop-filter: copies what the target holds under the border box (clipped to the view), filters the copy and
 * draws it clipped to the rounded border box. The frame in progress ends first (the copy needs the pixels drawn so
 * far), so each backdrop-filter box splits the frame in two. The backdrop image is the box itself and its edges repeat
 * outward (edge mode duplicate), so the blur needs no margin.
 *
 * Cost per box: one texture copy of the box, the filter passes over a box-sized layer (a blur is two passes, plus a
 * 2x pyramid of 4/3 of a pass above sigma 8 px), one rounded composite and a frame break. Nothing is paid by boxes
 * without a backdrop-filter (the display list holds no item for them). from_tex is the texture the backdrop is read
 * from: the target of s, or the parent's target for the filter of the element a group is drawn for. */
static void render_backdrop(seg *s, const embi_ditem *it, float alpha, SDL_GPUTexture *from_tex, int32_t from_ox,
                            int32_t from_oy, uint32_t from_w, uint32_t from_h, int32_t from_tx, int32_t from_ty)
{
    embi_gfx *gx = s->gx;
    const embi_dl *d = s->d;
    float k = fx_scale_of(s, it->xform);
    float reach = fx_reach(d, it->aux2, it->aux3, k);
    float pb[4];
    if (!page_bounds(d, it, false, 0, pb)) {
        return;
    }
    const irect view = {s->ox, s->oy, s->ox + (int32_t)s->cw, s->oy + (int32_t)s->ch};
    irect box = {(int32_t)floorf(fmaxf(pb[0] * s->scale, -1e8f)), (int32_t)floorf(fmaxf(pb[1] * s->scale, -1e8f)),
                 (int32_t)ceilf(fminf(pb[2] * s->scale, 1e8f)), (int32_t)ceilf(fminf(pb[3] * s->scale, 1e8f))};
    /* The source texture may be smaller than the view (the parent of a filter layer): never read outside it. */
    const irect srcv = {from_ox, from_oy, from_ox + (int32_t)from_w, from_oy + (int32_t)from_h};
    irect vis = irect_clip(irect_clip(box, view), srcv);
    /* The backdrop image is the border box only and its edges repeat outward (edge mode duplicate), so nothing
     * outside the box is read. */
    (void)reach;
    irect lay = vis;
    if (irect_empty(&vis) || irect_empty(&lay)) {
        return;
    }
    seg_end(s);
    embi_layer L;
    if (!embi_layer_acquire(gx->pool, (uint32_t)(lay.x1 - lay.x0), (uint32_t)(lay.y1 - lay.y0), &L)) {
        seg_begin(s);
        return;
    }
    SDL_GPUCopyPass *cp = embi_gpu_begin_copy_pass(s->cmd);
    if (cp != nullptr) {
        const SDL_GPUTextureLocation from = {
            .texture = from_tex, .x = (Uint32)(lay.x0 - from_ox + from_tx), .y = (Uint32)(lay.y0 - from_oy + from_ty)};
        const SDL_GPUTextureLocation to = {.texture = L.tex};
        SDL_CopyGPUTextureToTexture(cp, &from, &to, L.w, L.h, 1, false);
        SDL_EndGPUCopyPass(cp);
    }
    s->st->layers++;
    s->st->effects = true;
    bool ok = cp != nullptr && fx_apply(gx, s->cmd, d, it->aux2, it->aux3, k, &L, true);
    seg_begin(s);
    if (s->f == nullptr || !ok || L.tex == nullptr) {
        embi_layer_release(gx->pool, &L);
        return;
    }
    uint32_t xf = frame_xform(s, it->xform);
    uint32_t ck = embi_frame_clip(s->f, it->rect, it->radii, xf, frame_clip(s, it->clip));
    const float src[4] = {(float)(vis.x0 - lay.x0), (float)(vis.y0 - lay.y0), (float)(vis.x1 - vis.x0),
                          (float)(vis.y1 - vis.y0)};
    const float dst[4] = {(float)vis.x0 / s->scale, (float)vis.y0 / s->scale, (float)(vis.x1 - vis.x0) / s->scale,
                          (float)(vis.y1 - vis.y0) / s->scale};
    const float radii[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    embi_frame_layer(s->f, &L, src, dst, radii, alpha, frame_xform(s, 0), ck);
    embi_vec_push(&s->pending, L);
}

/* ------------------------------------------------------------------ cached opacity groups */

/* A group that needs an intermediate target (EMBI_GROUP_TARGET) is rendered into a layer of its own size, cached by what it
 * draws, and composited into the frame that is open: the frame is not split. Before the first frame of a draw, a pre-pass walks
 * the list and decides every plain opacity group, rendering the layers that are not cached yet (the nested groups of a layer
 * first: they are composited into it). The replay then finds each group's decision by its index (gp_find).
 *
 * Only the groups reached through plain opacity groups are decided: what lies in a filter, a mask, a plane or an isolated SVG
 * group is replayed in a space of its own and keeps the render_group path.
 *
 * The cache key is the content (embi_layer_group_hash: the items relative to the group's origin, the device scale, the text
 * antialiasing, the layer's size and sub-pixel phase, the state of its images), not an element identity: the display list
 * carries no stable identity for a plain group, and a group that is the same picture elsewhere (a scroll, a move, the same icon
 * twice) is then the same entry. A layer is never rendered into again: a changed group is another key and another texture.
 *
 * Layers of groups that draw only plain items (a leaf: no nested group, filter or backdrop-filter) are packed into the pages of a
 * layer atlas (gpu/layer.h): the layers a draw needs are all rendered by one frame per page, each shifted into its rect and cut
 * by it, and the main frame composites them from one texture, so a frame of cached layers is one draw and a cold frame is one
 * extra pass. The others (and a leaf the atlas has no room for) have a pooled texture and a pass of their own.
 *
 * While a transform animation runs (gx->animating) a leaf group that moved is another kind of entry: its layer is rendered once
 * at its own origin, uncut by the view and by the clip its items share, under a hash that has no position and no sub-pixel
 * detail in it; the frames of the animation composite it at the fractional place with a linear filter and apply the clip then.
 * Groups that stand still keep their exact layers, and the frame after the animation is exact, as every frame was before. */

static const gprep *gp_find(const embi_gfx *gx, uint32_t begin)
{
    uint32_t lo = 0, hi = gx->gp.len;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        const gprep *g = &gx->gp.data[mid];
        if (g->begin == begin) {
            return g;
        }
        if (g->begin < begin) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return nullptr;
}

typedef struct prep_ctx {
    embi_gfx *gx;
    const embi_dl *d;
    seg base;          /* the root stream, no frame open: the layers' streams are made from it */
    embi_gfx_group_fn group;
    int32_t view[4];   /* the target, device px */
    bool cull;         /* only the groups that touch cull_rect (the region of the draw) are needed */
    int32_t cull_rect[4];
} prep_ctx;

/* The state of an image item for the key of a layer: loading, loaded, failed, the frame of an animation. An image that was never
 * requested is requested now, as drawing it would. */
static uint64_t gfx_image_key(void *user, embi_str raw)
{
    embi_gfx *gx = user;
    if (raw.len >= 6 && memcmp(raw.ptr, "ember-", 6) == 0) {
        return 0; /* a canvas carries its version in the item; an iframe makes the group uncacheable */
    }
    embi_str url = gx->resolve != nullptr ? gx->resolve(gx->user, raw) : raw;
    uint32_t iw = 0, ih = 0;
    embi_image_state st = embi_image_cache_query(gx->images, url, &iw, &ih);
    if (st == EMBI_IMAGE_NONE) {
        fetch_into_cache(gx, url);
        st = embi_image_cache_query(gx->images, url, &iw, &ih);
    }
    return (uint64_t)st | ((uint64_t)(embi_image_cache_frame(gx->images, url) & 0xFFFFu) << 8) | ((uint64_t)iw << 24) |
           ((uint64_t)ih << 44);
}

static void prep_walk(prep_ctx *pc, uint32_t begin, uint32_t end, uint32_t depth);

/* True when replaying [first, end) never splits the frame it is recorded into: a nested group, a backdrop-filter, a filter or a
 * plane would end it. Such a group is a leaf, and its layers of one draw can share one frame. */
static bool group_is_leaf(const embi_dl *d, uint32_t first, uint32_t end)
{
    for (uint32_t i = first; i < end && i < d->items.len; i++) {
        const uint8_t k = d->items.data[i].kind;
        if (k == EMBI_DI_LAYER_BEGIN || k == EMBI_DI_BACKDROP) {
            return false;
        }
    }
    return true;
}

/* A leaf whose items all have the same list clip: *clip gets it. */
static bool group_leaf_clip(const embi_dl *d, uint32_t first, uint32_t end, uint32_t *clip)
{
    bool have = false;
    for (uint32_t i = first; i < end && i < d->items.len; i++) {
        const embi_ditem *it = &d->items.data[i];
        if (it->kind == EMBI_DI_LAYER_BEGIN || it->kind == EMBI_DI_BACKDROP) {
            return false;
        }
        if (!have) {
            *clip = it->clip;
            have = true;
        } else if (it->clip != *clip) {
            return false;
        }
    }
    return have;
}

/* Two words and a base hash into a key (never 0). */
static uint64_t gk_mix(uint64_t base, uint64_t a, uint64_t b)
{
    uint64_t h = embi_hash64(base ^ (a * 0x9E3779B97F4A7C15ull));
    return embi_hash64(h ^ b) | 1u;
}

/* Notes where the group of identity key is in this draw; true when the draw before had it somewhere else. An entry the draw
 * before did not refresh is stale (the group was not seen, or the list changed under its identity): it says nothing. */
static bool motion_note(embi_gfx *gx, uint64_t key, float x, float y)
{
    const uint32_t base = (uint32_t)(key >> 11) % (EMBI_GFX_MOTION_SLOTS / EMBI_GFX_MOTION_WAYS) * EMBI_GFX_MOTION_WAYS;
    gmotion *m = &gx->motion[base];
    for (uint32_t k = 0; k < EMBI_GFX_MOTION_WAYS; k++) {
        if (gx->motion[base + k].key == key) {
            m = &gx->motion[base + k];
            break;
        }
        if (gx->motion[base + k].frame < m->frame) {
            m = &gx->motion[base + k];
        }
    }
    const bool moved = m->key == key && m->frame + 1u == gx->lcache.frame && (fabsf(m->x - x) > (1.0f / 64.0f) || fabsf(m->y - y) > (1.0f / 64.0f));
    m->key = key;
    m->frame = gx->lcache.frame;
    m->x = x;
    m->y = y;
    return moved;
}

/* Every page holds some rect and none is free: the page with the fewest entries that this draw does not use is emptied (its
 * entries are dropped and render again when they are next needed), so that a draw does not fall back to a texture of its own
 * for each layer because the pages are scattered among long-lived layers. False when every page is in use by this draw. */
static bool atlas_make_room(embi_gfx *gx)
{
    uint32_t live[EMBI_GFX_ATLAS_PAGES], busy[EMBI_GFX_ATLAS_PAGES];
    embi_layer_cache_page_use(&gx->lcache, EMBI_GFX_ATLAS_PAGES, live, busy);
    uint32_t best = 0;
    for (uint32_t i = 0; i < EMBI_GFX_ATLAS_PAGES; i++) {
        if (live[i] != 0 && busy[i] == 0 && (best == 0 || live[i] < live[best - 1u])) {
            best = i + 1u;
        }
    }
    return best != 0 && embi_layer_cache_drop_page(&gx->lcache, best) != 0;
}

/* Renders the layers the pre-pass queued into their atlas pages: one frame (one render pass) per page, with each layer's items
 * shifted to its rect and cut by it. */
static void atlas_flush(prep_ctx *pc)
{
    embi_gfx *gx = pc->gx;
    if (gx->gjobs.len == 0) {
        return;
    }
    seg as = pc->base;
    as.depth = pc->base.depth + 1;
    as.region = false;
    as.clear_rgba = 0;
    as.cull = true;
    as.pending.data = nullptr;
    as.pending.len = 0;
    as.pending.cap = 0;
    as.xmap = SDL_malloc((as.nx > 0 ? as.nx : 1) * sizeof *as.xmap);
    as.cmap = SDL_malloc((as.nc > 0 ? as.nc : 1) * sizeof *as.cmap);
    EMBI_ASSERT(as.xmap != nullptr && as.cmap != nullptr);
    for (uint32_t i = 0; i < gx->gjobs.len; i++) {
        const uint32_t page = gx->gjobs.data[i].page;
        if (page == 0) {
            continue; /* rendered with an earlier job of its page */
        }
        as.target = gx->gjobs.data[i].tex;
        as.tw = as.cw = gx->gjobs.data[i].tex_w;
        as.th = as.ch = gx->gjobs.data[i].tex_h;
        as.tx = as.ty = 0; /* the page is the whole target, whatever the view's rectangle in its own */
        as.ttw = as.tw;
        as.tth = as.th;
        as.clear_pending = embi_layer_atlas_take_clear(gx->latlas, page);
        as.f = nullptr;
        as.ox = as.oy = 0;
        as.fox = as.foy = 0.0f;
        as.base_clip = 0;
        seg_begin(&as);
        for (uint32_t k = i; k < gx->gjobs.len; k++) {
            gjob *jb = &gx->gjobs.data[k];
            if (jb->page != page) {
                continue;
            }
            jb->page = 0;
            if (as.f == nullptr) {
                /* The frame did not begin: the rect was never drawn, so the entry must not serve it, and the group is drawn
                 * where it stands (the layer of the composite is not ready). */
                embi_layer_cache_drop_key(&gx->lcache, jb->key);
                if (jb->gi < gx->gp.len) {
                    gx->gp.data[jb->gi].state = GP_OLD;
                }
                continue;
            }
            memset(as.xmap, 0xFF, as.nx * sizeof *as.xmap);
            memset(as.cmap, 0xFF, as.nc * sizeof *as.cmap);
            as.ox = jb->ox;
            as.oy = jb->oy;
            as.fox = jb->fox;
            as.foy = jb->foy;
            if (as.nx > 0 && as.ox == 0 && as.oy == 0 && as.fox == 0.0f && as.foy == 0.0f) {
                as.xmap[0] = 0;
            }
            as.clip_base = jb->clip_base;
            as.cull_rect[0] = jb->cull.x0;
            as.cull_rect[1] = jb->cull.y0;
            as.cull_rect[2] = jb->cull.x1;
            as.cull_rect[3] = jb->cull.y1;
            /* Everything the layer draws stays inside its rect: its neighbours in the page are not touched. */
            const float rect[4] = {(float)jb->ax / as.scale, (float)jb->ay / as.scale, (float)jb->w / as.scale,
                                   (float)jb->h / as.scale};
            const float radii[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            as.base_clip = embi_frame_clip(as.f, rect, radii, 0, 0);
            replay_range(&as, jb->first, jb->end, 1.0f);
            pc->base.st->layers++;
            pc->base.st->effects = true;
        }
        seg_end(&as);
    }
    SDL_free(as.xmap);
    SDL_free(as.cmap);
    embi_vec_free(&as.pending);
    gx->gjobs.len = 0;
}

/* Decides the target group whose items start at `first` and end before j, at nesting depth: its layer is found in the cache or
 * rendered (or queued for the atlas), and the entry gi of the table says so.
 *
 * A layer is cached by what the group draws and where its pixels fall relative to the device grid: the sub-pixel phase of its
 * origin is part of its picture. While a transform animation runs (gx->animating) a group that moved is another matter: its
 * layer is rendered once at its own origin (phase 0, no cut by the view) under a key that has no position in it, and every
 * frame composites it at the fractional place with a linear filter, as a compositor does. A group that did not move keeps the
 * exact layer, so nothing that stands still is blurred; the frame after the animation is exact for all of them. */
static void prep_group(prep_ctx *pc, uint32_t gi, uint32_t first, uint32_t j, uint32_t depth)
{
    embi_gfx *gx = pc->gx;
    const embi_dl *d = pc->d;
    const float scale = pc->base.scale;
    const float pad = fmaxf(1.0f, 1.0f / scale);
    float b[4];
    uint32_t fl = 0;
    if (!embi_layer_group_bounds(d, first, j, pad, b, &fl)) {
        gx->gp.data[gi].state = GP_SKIP;
        return;
    }
    if ((fl & EMBI_GB_NOCACHE) != 0) {
        gx->gp.data[gi].state = GP_OLD;
        return;
    }
    /* The device rect of the bounds, cut to the target. The picture of a group is the same wherever the damage is, so only the
     * view cuts it (a nested group has no damage of its own: it is part of its parent's picture). */
    irect box = {(int32_t)floorf(fmaxf(b[0] * scale, -1e8f)), (int32_t)floorf(fmaxf(b[1] * scale, -1e8f)),
                 (int32_t)ceilf(fminf(b[2] * scale, 1e8f)), (int32_t)ceilf(fminf(b[3] * scale, 1e8f))};
    const irect view = {pc->view[0], pc->view[1], pc->view[2], pc->view[3]};
    irect lay = irect_clip(box, view);
    if (irect_empty(&lay)) {
        gx->gp.data[gi].state = GP_SKIP;
        return;
    }
    irect cr = view;
    if (depth == 0 && pc->cull) {
        cr = (irect){pc->cull_rect[0], pc->cull_rect[1], pc->cull_rect[2], pc->cull_rect[3]};
        irect need = irect_clip(lay, cr);
        if (irect_empty(&need)) {
            gx->gp.data[gi].state = GP_SKIP;
            return;
        }
    }
    if (lay.x1 - lay.x0 > (int32_t)EMBI_LAYER_MAX_SIDE || lay.y1 - lay.y0 > (int32_t)EMBI_LAYER_MAX_SIDE) {
        gx->gp.data[gi].state = GP_OLD;
        return;
    }
    uint32_t w = (uint32_t)(lay.x1 - lay.x0), h = (uint32_t)(lay.y1 - lay.y0);
    /* What the picture depends on besides its position. */
    uint64_t extra = (uint64_t)((uint32_t)gx->text_aa & 7u) | (uint64_t)((uint32_t)gx->text_hinting & 3u) << 3;
    embi_group_key gk = {b[0], b[1], pad, scale, extra, (fl & EMBI_GB_IMAGES) != 0 ? gfx_image_key : nullptr, gx, false};
    uint64_t key0 = embi_layer_group_hash(d, first, j, &gk);
    if ((fl & EMBI_GB_IMAGES) != 0) {
        key0 = embi_hash64(key0 ^ ((uint64_t)gx->image_gen << 1 | 1u)); /* a url may decode to other pixels (forget, reset) */
    }
    /* The sub-pixel phase of the group's origin in the layer (and the cut of a group wider than the view) is part of its
     * picture. */
    const float px = b[0] * scale, py = b[1] * scale;
    const float phx = px - (float)lay.x0, phy = py - (float)lay.y0;
    const uint64_t qx = (uint64_t)(int64_t)lroundf(fminf(fmaxf(phx, -1e9f), 1e9f) * 128.0f);
    const uint64_t qy = (uint64_t)(int64_t)lroundf(fminf(fmaxf(phy, -1e9f), 1e9f) * 128.0f);
    /* Whether transforms animate changes how text under a transform is drawn (it is not fitted to the pixel grid), and
     * nothing else: a group without such text keeps its layer when an animation starts or ends. */
    const bool anim_key = gx->animating && (fl & EMBI_GB_XTEXT) != 0;
    uint64_t key = gk_mix(key0, (uint64_t)w | ((uint64_t)h << 20) | ((uint64_t)anim_key << 40),
                          embi_hash64(qx * 0x9E3779B97F4A7C15ull ^ qy));
    bool moving = false;
    float fx = 0.0f, fy = 0.0f; /* the origin's fractional part: the layer is composited at (cx, cy) */
    float cx = (float)lay.x0, cy = (float)lay.y0;
    uint32_t cclip = 0; /* the list clip the composite applies (a moving layer is rendered without it) */
    bool leaf_known = false, leaf = false;
    if (gx->animating && gx->latlas != nullptr) {
        const embi_lc_ent *ee = embi_layer_cache_find(&gx->lcache, key);
        uint32_t cb = 0;
        float bm[4];
        if ((ee == nullptr || ee->handle == 0) && group_leaf_clip(d, first, j, &cb) &&
            embi_layer_group_bounds_ex(d, first, j, pad, false, bm, nullptr)) {
            leaf = true;
            leaf_known = true;
            const uint32_t mw = (uint32_t)ceilf((bm[2] - bm[0]) * scale), mh = (uint32_t)ceilf((bm[3] - bm[1]) * scale);
            if (mw > 0 && mh > 0 && mw <= EMBI_GFX_MOVING_MAX_SIDE && mh <= EMBI_GFX_MOVING_MAX_SIDE) {
                /* The hash of the group's picture to whole px with the translation of its transforms and its clips left out
                 * (see embi_group_key): the same for every frame of a translation. Where the group was in the last draw says
                 * whether it moved. */
                embi_group_key mg = {bm[0], bm[1], pad, scale, extra, gk.image_key, gx, true};
                uint64_t keyc = embi_layer_group_hash(d, first, j, &mg);
                if ((fl & EMBI_GB_IMAGES) != 0) {
                    keyc = embi_hash64(keyc ^ ((uint64_t)gx->image_gen << 1 | 1u));
                }
                const float mpx = bm[0] * scale, mpy = bm[1] * scale;
                /* Two groups of the same picture are two groups: the table knows them by where they are in the list. */
                const bool moved = motion_note(gx, gk_mix(keyc, gx->gp.data[gi].begin, 0x4944u), mpx, mpy);
                const uint64_t mk = gk_mix(keyc, (uint64_t)mw | ((uint64_t)mh << 20) | (3ull << 40), 0x4D4F56u);
                if (moved) {
                    const int32_t ix = (int32_t)floorf(mpx), iy = (int32_t)floorf(mpy);
                    const irect ml = {ix, iy, ix + (int32_t)mw + 1, iy + (int32_t)mh + 1};
                    irect need = irect_clip(irect_clip(ml, view), cr);
                    if (irect_empty(&need)) {
                        gx->gp.data[gi].state = GP_SKIP;
                        return;
                    }
                    key = mk;
                    lay = ml;
                    w = mw;
                    h = mh;
                    fx = mpx - (float)ix;
                    fy = mpy - (float)iy;
                    cx = mpx;
                    cy = mpy;
                    cclip = cb;
                    moving = true;
                    embi_vec_push(&gx->mrects, need);
                }
            }
        }
    }

    const bool changed = embi_layer_cache_touch(&gx->lcache, key, w, h, key);
    const embi_lc_ent *e = embi_layer_cache_find(&gx->lcache, key);
    embi_layer L;
    memset(&L, 0, sizeof L);
    if (!changed && e != nullptr && e->handle != 0) {
        L.tex = (SDL_GPUTexture *)(uintptr_t)e->handle;
        L.w = w;
        L.h = h;
        L.tex_w = e->tex_w;
        L.tex_h = e->tex_h;
        L.x = e->ax;
        L.y = e->ay;
        gx->gc_hits++;
    } else {
        if (!leaf_known) {
            leaf = group_is_leaf(d, first, j);
        }
        bool done = false;
        if (leaf && gx->latlas != nullptr) {
            uint32_t page = 0;
            bool got = embi_layer_atlas_alloc(gx->latlas, w, h, &L, &page);
            if (!got && atlas_make_room(gx)) {
                got = embi_layer_atlas_alloc(gx->latlas, w, h, &L, &page);
            }
            if (got) {
                const gjob jb = {.page = page,
                                 .first = first,
                                 .end = j,
                                 .cull = lay,
                                 .ox = lay.x0 - (int32_t)L.x,
                                 .oy = lay.y0 - (int32_t)L.y,
                                 .fox = fx,
                                 .foy = fy,
                                 .ax = L.x,
                                 .ay = L.y,
                                 .w = w,
                                 .h = h,
                                 .tex = L.tex,
                                 .tex_w = L.tex_w,
                                 .tex_h = L.tex_h,
                                 .clip_base = moving ? cclip : 0,
                                 .key = key,
                                 .gi = gi};
                embi_vec_push(&gx->gjobs, jb);
                embi_layer_cache_bind_rect(&gx->lcache, key, (uint64_t)(uintptr_t)L.tex, page, L.x, L.y, L.tex_w, L.tex_h);
                done = true;
            }
        }
        if (!done) {
            if (!leaf) {
                /* Not cached: the groups nested in it are composited into it, so they come first. */
                prep_walk(pc, first, j, depth + 1);
                atlas_flush(pc);
            }
            bool aq = embi_layer_acquire(gx->pool, w, h, &L);
            if (!aq) {
                gx->gp.data[gi].state = GP_OLD;
                return;
            }
            seg ls;
            pc->base.depth = depth;
            layer_seg_open_at(&ls, &pc->base, &L, &lay, moving ? cclip : 0, fx, fy);
            replay_range(&ls, first, j, 1.0f);
            layer_seg_close(&ls);
            pc->base.st->layers++;
            pc->base.st->effects = true;
            embi_layer_cache_bind(&gx->lcache, key, (uint64_t)(uintptr_t)L.tex, L.tex_w, L.tex_h);
        }
        gx->gc_misses++;
    }
    const int32_t lrect[4] = {lay.x0, lay.y0, lay.x1, lay.y1};
    embi_layer_cache_set_rect(&gx->lcache, key, lrect);
    gprep *g = &gx->gp.data[gi];
    g->state = GP_LAYER;
    g->lay[0] = lay.x0;
    g->lay[1] = lay.y0;
    g->lay[2] = lay.x1;
    g->lay[3] = lay.y1;
    g->px = cx;
    g->py = cy;
    g->clip = cclip;
    g->L = L;
}

static void prep_walk(prep_ctx *pc, uint32_t begin, uint32_t end, uint32_t depth)
{
    embi_gfx *gx = pc->gx;
    const embi_dl *d = pc->d;
    if (end > d->items.len) {
        end = d->items.len;
    }
    for (uint32_t i = begin; i < end;) {
        const embi_ditem *it = &d->items.data[i];
        if (it->kind != EMBI_DI_LAYER_BEGIN) {
            i++;
            continue;
        }
        const uint32_t j = it->aux;
        if (j <= i || j >= d->items.len || d->items.data[j].kind != EMBI_DI_LAYER_END) {
            i++;
            continue;
        }
        if (it->sub != 0 || !(it->f[0] > 0.0f)) {
            i = j + 1; /* a filter, mask, plane, isolation, or a group that shows nothing: replay decides it */
            continue;
        }
        uint32_t first = i + 1;
        while (first < j && d->items.data[first].kind == EMBI_DI_BACKDROP) {
            first++;
        }
        const int mode = pc->group != nullptr ? pc->group(d, i, j) : 1;
        gprep g;
        memset(&g, 0, sizeof g);
        g.begin = i;
        g.state = mode == 0 ? GP_EMPTY : mode == 1 ? GP_FOLD : GP_OLD;
        embi_vec_push(&gx->gp, g);
        const uint32_t gi = gx->gp.len - 1;
        /* Only the children of target groups that get a layer are walked (in prep_group). A target group under a fold parent
         * cannot occur (a nested group makes its parent a target). One under a parent drawn in place (the depth limit) is
         * replayed in that parent's stream, where it keeps the render_group path that splits the frame: it has no layer of
         * its own to render before the frame. */
        if (mode >= 2) {
            if (depth >= EMBI_GFX_MAX_LAYER_DEPTH) {
                gx->gp.data[gi].state = GP_INLINE;
            } else if (gx->group_layers) {
                prep_group(pc, gi, first, j, depth);
            }
        }
        i = j + 1;
    }
}

/* Decides the plain opacity groups of the list before its first frame (see above). cull_rect: the device rect the draw covers. */
static void prep_groups(const seg *root, const int32_t cull_rect[4], bool cull)
{
    embi_gfx *gx = root->gx;
    gx->gp.len = 0;
    if (!gx->group_layers) {
        return;
    }
    prep_ctx pc;
    memset(&pc, 0, sizeof pc);
    pc.gx = gx;
    pc.d = root->d;
    pc.base = *root;
    pc.base.f = nullptr;
    pc.base.pending.data = nullptr;
    pc.base.pending.len = 0;
    pc.base.pending.cap = 0;
    pc.group = root->group;
    pc.view[0] = 0;
    pc.view[1] = 0;
    pc.view[2] = (int32_t)root->tw;
    pc.view[3] = (int32_t)root->th;
    pc.cull = cull;
    if (cull) {
        memcpy(pc.cull_rect, cull_rect, sizeof pc.cull_rect);
    }
    prep_walk(&pc, 0, root->d->items.len, 0);
    atlas_flush(&pc);
    if (cull) {
        /* The layers of groups the damage does not reach were not touched, and nothing replaced them. */
        embi_layer_cache_mark_outside(&gx->lcache, cull_rect);
    }
}

/* Composites the ready layer of a group into the stream with its opacity. */
static void composite_group(seg *s, const gprep *g, float opacity)
{
    const float sc = s->scale;
    const float src[4] = {0.0f, 0.0f, (float)g->L.w, (float)g->L.h};
    const float dst[4] = {g->px / sc, g->py / sc, (float)g->L.w / sc, (float)g->L.h / sc};
    const float radii[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    embi_frame_layer(s->f, &g->L, src, dst, radii, opacity, frame_xform(s, 0), g->clip != 0 ? frame_clip(s, g->clip) : 0);
}

/* ------------------------------------------------------------------ retained scene */

/* paint/layer.h (its style headers clash with the renderer's names, so the one function is declared here). */
uint64_t embi_layer_item_hash_cut(const embi_dl *d, uint32_t i);

/* Unmaps the transforms and clips the root frame mapped: a chunk call closes the capture they were recorded into. */
static void maps_reset(seg *s)
{
    embi_gfx *gx = s->gx;
    for (uint32_t k = 0; k < gx->xtouch.len; k++) {
        s->xmap[gx->xtouch.data[k]] = EMBI_GFX_UNMAPPED;
    }
    for (uint32_t k = 0; k < gx->ctouch.len; k++) {
        s->cmap[gx->ctouch.data[k]] = EMBI_GFX_UNMAPPED;
    }
    gx->xtouch.len = 0;
    gx->ctouch.len = 0;
}

/* An item drawn from a texture that changes without the item changing (a canvas, an iframe's document): it is recorded into
 * every frame, never kept in a chunk. */
static bool item_volatile(const embi_dl *d, const embi_ditem *it)
{
    if (it->kind != EMBI_DI_IMAGE) {
        return false;
    }
    embi_str u = embi_dl_url(d, it->aux);
    return (u.len > 13 && memcmp(u.ptr, "ember-canvas:", 13) == 0) || (u.len > 12 && memcmp(u.ptr, "ember-frame:", 12) == 0);
}

/* What an item's prims depend on: its hash (layer.h), and for a transformed item whether the transform is a still scroll
 * offset (text is fitted to it). */
static uint64_t scene_item_hash(const seg *s, uint32_t i)
{
    const embi_dl *d = s->d;
    uint64_t h = embi_layer_item_hash_cut(d, i);
    const embi_ditem *it = &d->items.data[i];
    if (it->xform != 0 && it->kind == EMBI_DI_TEXT && scroll_still(d, it->xform)) {
        h = embi_hash64(h ^ 0x5C4011ull);
    }
    return h;
}

/* Draws the chunk of the n items idx (hashes h, device px bounds b) from the scene, recording it when the scene does not
 * hold it. The images it draws are checked: a region that moved in the atlas (or an image that became ready) records it
 * again. */
static void scene_chunk(seg *s, const uint32_t *idx, const uint64_t *h, uint32_t n, float alpha, const int32_t b[4])
{
    embi_gfx *gx = s->gx;
    const embi_dl *d = s->d;
    uint32_t ab;
    memcpy(&ab, &alpha, sizeof ab);
    const uint64_t key = embi_scene_chunk_key(h, n, embi_hash64(s->seed ^ ab));
    if (s->cull && (b[2] <= s->cull_rect[0] || b[3] <= s->cull_rect[1] || b[0] >= s->cull_rect[2] ||
                    b[1] >= s->cull_rect[3])) {
        embi_frame_chunk_touch(s->f, key); /* still on screen: kept for the next draw that shows it */
        s->st->items_culled += n;
        return;
    }
    uint64_t check = 0;
    for (uint32_t k = 0; k < n; k++) {
        const embi_ditem *it = &d->items.data[idx[k]];
        if (it->kind != EMBI_DI_IMAGE) {
            continue;
        }
        embi_atlas_region reg;
        uint64_t v = 1;
        if (image_region(s, embi_dl_url(d, it->aux), &reg)) {
            const uint64_t w[4] = {(uint64_t)(uintptr_t)reg.tex, (uint64_t)(uintptr_t)reg.atlas,
                                   (uint64_t)reg.page | (uint64_t)reg.layer << 32,
                                   (uint64_t)reg.x | (uint64_t)reg.y << 16 | (uint64_t)reg.w << 32 | (uint64_t)reg.h << 48};
            v = embi_hash_bytes(w, sizeof w, (uint64_t)reg.page_w | (uint64_t)reg.page_h << 16);
        }
        check = embi_hash64(check ^ v) + k;
    }
    gchunk c = {key, idx[0], idx[n - 1] + 1, {b[0], b[1], b[2], b[3]}};
    embi_vec_push(&gx->chunks, c);
    if (embi_frame_chunk_use(s->f, key, check)) {
        maps_reset(s);
        s->st->items_reused += n;
        s->st->chunks_reused++;
        return;
    }
    maps_reset(s);
    embi_frame_chunk_begin(s->f);
    for (uint32_t k = 0; k < n; k++) {
        draw_item(s, &d->items.data[idx[k]], alpha);
    }
    embi_frame_chunk_end(s->f, key, check, b);
    maps_reset(s);
    s->st->items_recorded += n;
    s->st->chunks_recorded++;
}

static void scene_flush(seg *s, float alpha, int32_t b[4])
{
    embi_gfx *gx = s->gx;
    if (gx->ck_idx.len > 0) {
        scene_chunk(s, gx->ck_idx.data, gx->ck_hash.data, gx->ck_idx.len, alpha, b);
    }
    gx->ck_idx.len = 0;
    gx->ck_hash.len = 0;
    b[0] = b[1] = INT32_MAX;
    b[2] = b[3] = INT32_MIN;
}

/* The drawable items in [begin, end) (no layer marker, no backdrop) of a retained root frame: the ones on screen are cut
 * into chunks where an item's hash says so (gpu/scene.h embi_scene_cut), so a change re-records the chunks around it and
 * every other chunk keeps its key. The chunks are cut over what the target shows, whatever the damage, and those that miss
 * the damage are left out. */
static void scene_run(seg *s, uint32_t begin, uint32_t end, float alpha)
{
    embi_gfx *gx = s->gx;
    const embi_dl *d = s->d;
    const uint64_t mask = ((uint64_t)1 << EMBI_SCENE_CUT_BITS) - 1u;
    int32_t b[4] = {INT32_MAX, INT32_MAX, INT32_MIN, INT32_MIN};
    gx->ck_idx.len = 0;
    gx->ck_hash.len = 0;
    for (uint32_t i = begin; i < end; i++) {
        const embi_ditem *it = &d->items.data[i];
        if (it->kind == EMBI_DI_LAYER_END) {
            continue;
        }
        float ib[4];
        const bool bounded = item_dev_bounds(s, it, ib);
        if (bounded && (ib[2] <= 0.0f || ib[3] <= 0.0f || ib[0] >= (float)s->tw || ib[1] >= (float)s->th)) {
            s->st->items_culled++;
            continue;
        }
        if (item_volatile(d, it)) {
            scene_flush(s, alpha, b);
            if (culled(s, it)) {
                s->st->items_culled++;
            } else {
                s->st->items_recorded++;
                draw_item(s, it, alpha);
            }
            continue;
        }
        embi_vec_push(&gx->ck_idx, i);
        const uint64_t h = scene_item_hash(s, i);
        embi_vec_push(&gx->ck_hash, h);
        if (bounded) {
            const int32_t q[4] = {(int32_t)floorf(fmaxf(ib[0], -1e9f)), (int32_t)floorf(fmaxf(ib[1], -1e9f)),
                                  (int32_t)ceilf(fminf(ib[2], 1e9f)), (int32_t)ceilf(fminf(ib[3], 1e9f))};
            b[0] = q[0] < b[0] ? q[0] : b[0];
            b[1] = q[1] < b[1] ? q[1] : b[1];
            b[2] = q[2] > b[2] ? q[2] : b[2];
            b[3] = q[3] > b[3] ? q[3] : b[3];
        } else {
            b[0] = b[1] = INT32_MIN / 2;
            b[2] = b[3] = INT32_MAX / 2;
        }
        if ((h & mask) == 0 || gx->ck_idx.len >= EMBI_SCENE_CHUNK_MAX) {
            scene_flush(s, alpha, b);
        }
    }
    scene_flush(s, alpha, b);
}

static void replay_range(seg *s, uint32_t begin, uint32_t end, float alpha)
{
    const embi_dl *d = s->d;
    if (end > d->items.len) {
        end = d->items.len;
    }
    for (uint32_t i = begin; i < end;) {
        const embi_ditem *it = &d->items.data[i];
        if (it->kind == EMBI_DI_LAYER_BEGIN) {
            uint32_t j = it->aux;
            if (j <= i || j >= d->items.len || d->items.data[j].kind != EMBI_DI_LAYER_END) {
                i++;
                continue;
            }
            if (it->sub == EMBI_LS_PLANE) {
                if (s->f != nullptr && s->depth < EMBI_GFX_MAX_LAYER_DEPTH) {
                    render_plane(s, i, j);
                }
                i = j + 1;
                continue;
            }
            float opacity = alpha * it->f[0];
            if (it->sub == EMBI_LS_MASK) {
                i = j + 1; /* the mask layers are read by their composite group, never drawn */
                continue;
            }
            if (!(opacity > 0.0f) && it->sub != EMBI_LS_SVGMASK) {
                /* A group drawn at opacity 0 (its filters, blend mode and backdrop-filter included) shows nothing, so it
                 * is skipped rather than given a layer. TodoMVC's checkboxes are opacity: 0 and a checked one holds a
                 * check mark, which cannot fold into the group's alpha: each got a layer, and the first frame with 100
                 * of them took about 800 ms on Direct3D 12 (SDL_gpu creates new buffers for every extra pass of a
                 * command buffer). An SVG mask group always draws: it multiplies what is under it. */
                i = j + 1;
                continue;
            }
            if (it->sub == EMBI_LS_ISO || it->sub == EMBI_LS_SVGMASK) {
                /* R4c: an isolated group of an SVG element, and the mask group inside it. Neither goes through the group
                 * callback: they always render into a layer (when none is left, the content is drawn in place). */
                if (s->depth >= EMBI_GFX_MAX_LAYER_DEPTH || s->f == nullptr) {
                    if (it->sub == EMBI_LS_ISO) {
                        replay_range(s, i + 1, j, opacity);
                    }
                } else if (it->sub == EMBI_LS_ISO) {
                    if (j > i + 1) {
                        render_group(s, i + 1, j, opacity, false);
                    }
                } else {
                    render_group(s, i + 1, j, 1.0f, true);
                }
                i = j + 1;
                continue;
            }
            if (it->sub == EMBI_LAYER_FILTERED || it->sub == EMBI_LS_COMPOSITE) {
                if (s->depth >= EMBI_GFX_MAX_LAYER_DEPTH || s->f == nullptr) {
                    replay_range(s, content_first(d, i, j), j, opacity);
                } else {
                    render_filter_group(s, i, j, opacity);
                }
                i = j + 1;
                continue;
            }
            /* The backdrop-filter of the grouped element itself reads what is under the group, then the group's
             * opacity applies to its result: it is drawn here with the group's alpha, outside the group. */
            uint32_t first = i + 1;
            for (; first < j && d->items.data[first].kind == EMBI_DI_BACKDROP; first++) {
                if (s->f != nullptr && s->depth < EMBI_GFX_MAX_LAYER_DEPTH && !culled(s, &d->items.data[first])) {
                    render_backdrop(s, &d->items.data[first], opacity, s->target, s->ox, s->oy, s->cw, s->ch, s->tx, s->ty);
                }
            }
            const gprep *gp = gp_find(s->gx, i);
            if (gp != nullptr && gp->state != GP_OLD) {
                switch (gp->state) {
                case GP_FOLD:
                case GP_INLINE:
                    replay_range(s, first, j, opacity);
                    break;
                case GP_LAYER:
                    if (s->f != nullptr) {
                        composite_group(s, gp, opacity);
                    }
                    break;
                default: /* empty, or outside what the draw shows */
                    break;
                }
                i = j + 1;
                continue;
            }
            int mode = s->group != nullptr ? s->group(d, i, j) : 1;
            if (mode == 0) {
                /* Empty: nothing to draw. */
            } else if (mode == 1 || s->depth >= EMBI_GFX_MAX_LAYER_DEPTH || s->f == nullptr) {
                replay_range(s, first, j, opacity);
            } else {
                render_group(s, first, j, opacity, false);
            }
            i = j + 1;
            continue;
        }
        if (s->retained && s->depth == 0 && s->f != nullptr && it->kind != EMBI_DI_BACKDROP) {
            uint32_t k = i + 1;
            while (k < end && d->items.data[k].kind != EMBI_DI_LAYER_BEGIN && d->items.data[k].kind != EMBI_DI_BACKDROP) {
                k++;
            }
            scene_run(s, i, k, alpha);
            i = k;
            continue;
        }
        if (it->kind == EMBI_DI_BACKDROP) {
            if (s->f != nullptr && s->depth < EMBI_GFX_MAX_LAYER_DEPTH && !culled(s, it)) {
                render_backdrop(s, it, alpha, s->target, s->ox, s->oy, s->cw, s->ch, s->tx, s->ty);
            }
        } else if (it->kind != EMBI_DI_LAYER_END && s->f != nullptr) {
            if (culled(s, it)) {
                s->st->items_culled++;
            } else {
                s->st->items_recorded++;
                draw_item(s, it, alpha);
            }
        }
        i++;
    }
}

/* Whether the list has a blend group (R3b): the page then draws onto a transparent target and the canvas color goes under it
 * afterwards, because the backdrop of the root element group is transparent (a blend mode does not see the canvas color). */
static bool has_blend_group(const embi_dl *d)
{
    if (d->fx_items == 0) {
        return false;
    }
    for (uint32_t i = 0; i < d->items.len; i++) {
        const embi_ditem *it = &d->items.data[i];
        if (it->kind == EMBI_DI_LAYER_BEGIN && it->sub == EMBI_LS_COMPOSITE && it->colors[0] != EMBI_BM_NORMAL) {
            return true;
        }
    }
    return false;
}

/* Puts the canvas color under what the target holds: the target is copied into a layer, cleared to the color, and the layer is
 * composited over it. */
static void canvas_under(seg *s, uint32_t canvas_rgba)
{
    embi_gfx *gx = s->gx;
    embi_layer L;
    if (!embi_layer_acquire(gx->pool, s->cw, s->ch, &L)) {
        return;
    }
    SDL_GPUCopyPass *cp = embi_gpu_begin_copy_pass(s->cmd);
    if (cp != nullptr) {
        const SDL_GPUTextureLocation from = {.texture = s->target, .x = (Uint32)s->tx, .y = (Uint32)s->ty};
        const SDL_GPUTextureLocation to = {.texture = L.tex};
        SDL_CopyGPUTextureToTexture(cp, &from, &to, s->cw, s->ch, 1, false);
        SDL_EndGPUCopyPass(cp);
    }
    s->clear_pending = true;
    s->clear_rgba = canvas_rgba;
    s->region = false;
    seg_begin(s);
    if (s->f != nullptr) {
        const float src[4] = {0.0f, 0.0f, (float)s->cw, (float)s->ch};
        const float dst[4] = {0.0f, 0.0f, (float)s->cw / s->scale, (float)s->ch / s->scale};
        const float radii[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        embi_frame_layer(s->f, &L, src, dst, radii, 1.0f, 0, 0);
        embi_vec_push(&s->pending, L);
    } else {
        embi_layer_release(gx->pool, &L);
    }
    seg_end(s);
}

/* ------------------------------------------------------------------ retained verification */

/* EMBER_VERIFY_RETAINED=1: a scene draw is first drawn twice into two copies of the target, before anything else of the draw:
 * retained into one, recorded in full into the other. Both are drawn before the groups' layers are decided (every group goes
 * through render_group, the path the cached group layers are tested against), so no state the draw into the target uses is
 * changed, and nothing another pass released is composited. Each copy is drawn on a command buffer of its own, read back into
 * a transfer buffer of its own (offset 0), submitted and waited for; the pair is then compared before the draw goes on. A
 * second full draw recorded into the command buffer of another one is not done: some drivers fail writing its descriptors. */
typedef struct gvpair {
    SDL_GPUTransferBuffer *tb[2];
    uint32_t w, h;
    EMBI_VEC(gchunk) chunks; /* the chunks the retained copy listed, for the log */
} gvpair;

typedef struct gverify {
    SDL_GPUTexture *scratch[2];
    uint32_t sw, sh;
    uint64_t draws, failures;
} gverify;

static bool verify_format_ok(SDL_GPUTextureFormat f)
{
    return f == SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM || f == SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM ||
           f == SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM_SRGB || f == SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM_SRGB;
}

/* Makes the two copies for a w x h target. */
static bool verify_prepare(embi_gfx *gx, uint32_t w, uint32_t h)
{
    if ((uint64_t)w * h * 4u > UINT32_MAX) {
        return false;
    }
    if (gx->verify == nullptr) {
        gx->verify = embi_alloc(sizeof *gx->verify);
        memset(gx->verify, 0, sizeof *gx->verify);
    }
    gverify *v = gx->verify;
    if (v->sw != w || v->sh != h) {
        for (int k = 0; k < 2; k++) {
            if (v->scratch[k] != nullptr) {
                SDL_ReleaseGPUTexture(gx->dev, v->scratch[k]);
                v->scratch[k] = nullptr;
            }
        }
    }
    for (int k = 0; k < 2; k++) {
        if (v->scratch[k] == nullptr) {
            v->scratch[k] = embi_gfx_texture_create_on(gx->dev, gx->fmt, w, h, false, 1u);
        }
    }
    v->sw = w;
    v->sh = h;
    return v->scratch[0] != nullptr && v->scratch[1] != nullptr;
}

static void verify_release(embi_gfx *gx, gvpair *p)
{
    for (int k = 0; k < 2; k++) {
        if (p->tb[k] != nullptr) {
            SDL_ReleaseGPUTransferBuffer(gx->dev, p->tb[k]);
        }
    }
    embi_vec_free(&p->chunks);
}

/* Compares a readback pair (its command buffer has completed), logging the first differences and the chunks over them. */
static void verify_compare(embi_gfx *gx, const gvpair *p)
{
    gverify *v = gx->verify;
    const uint32_t w = p->w, h = p->h;
    const uint8_t *a = SDL_MapGPUTransferBuffer(gx->dev, p->tb[0], false);
    const uint8_t *b = a != nullptr ? SDL_MapGPUTransferBuffer(gx->dev, p->tb[1], false) : nullptr;
    if (a == nullptr || b == nullptr) {
        if (a != nullptr) {
            SDL_UnmapGPUTransferBuffer(gx->dev, p->tb[0]);
        }
        return;
    }
    uint64_t bad = 0;
    int32_t bx0 = INT32_MAX, by0 = INT32_MAX, bx1 = INT32_MIN, by1 = INT32_MIN;
    for (uint32_t y = 0; y < h; y++) {
        const uint8_t *ra = a + (size_t)y * w * 4u, *rb = b + (size_t)y * w * 4u;
        if (memcmp(ra, rb, (size_t)w * 4u) == 0) {
            continue;
        }
        for (uint32_t x = 0; x < w; x++) {
            if (memcmp(ra + x * 4u, rb + x * 4u, 4) != 0) {
                bad++;
                bx0 = (int32_t)x < bx0 ? (int32_t)x : bx0;
                bx1 = (int32_t)x > bx1 ? (int32_t)x : bx1;
                by0 = (int32_t)y < by0 ? (int32_t)y : by0;
                by1 = (int32_t)y > by1 ? (int32_t)y : by1;
            }
        }
    }
    SDL_UnmapGPUTransferBuffer(gx->dev, p->tb[1]);
    SDL_UnmapGPUTransferBuffer(gx->dev, p->tb[0]);
    v->draws++;
    if (bad == 0) {
        return;
    }
    v->failures++;
    if (v->failures > 20) {
        return;
    }
    SDL_Log("retained verify: draw %" PRIu64 " differs from the full recording in %" PRIu64 " px, box %d,%d .. %d,%d",
            v->draws, bad, bx0, by0, bx1, by1);
    uint32_t shown = 0;
    for (uint32_t k = 0; k < p->chunks.len && shown < 8; k++) {
        const gchunk *c = &p->chunks.data[k];
        if (c->b[2] <= bx0 || c->b[3] <= by0 || c->b[0] > bx1 || c->b[1] > by1) {
            continue;
        }
        SDL_Log("retained verify:   chunk %016" PRIx64 " items [%u, %u) bounds %d,%d .. %d,%d", c->key, c->first, c->end,
                c->b[0], c->b[1], c->b[2], c->b[3]);
        shown++;
    }
}

static bool draw_pass(embi_gfx *gx, SDL_GPUCommandBuffer *cmd, const embi_gfx_target *t, SDL_GPUTexture *target,
                      const embi_dl *d, const embi_damage *dm, embi_gfx_group_fn group, embi_gfx_stats *st, bool retained,
                      bool prep);

/* One copy: on a command buffer of its own (a draw's frames, and their descriptors, in one command buffer as without the
 * verification), the target copied into the copy k, the draw recorded into it, its readback, then submitted and waited for.
 * Both copies start from the target's pixels of the work submitted so far. */
static bool verify_copy(embi_gfx *gx, gvpair *p, int k, const embi_gfx_target *t, const embi_dl *d, const embi_damage *dm,
                        embi_gfx_group_fn group, bool retained)
{
    gverify *v = gx->verify;
    SDL_GPUCommandBuffer *vc = SDL_AcquireGPUCommandBuffer(gx->dev);
    if (vc == nullptr) {
        return false;
    }
    SDL_GPUCopyPass *cp = embi_gpu_begin_copy_pass(vc);
    if (cp != nullptr) {
        const SDL_GPUTextureLocation from = {.texture = t->tex};
        const SDL_GPUTextureLocation to = {.texture = v->scratch[k]};
        SDL_CopyGPUTextureToTexture(cp, &from, &to, t->w, t->h, 1, false);
        SDL_EndGPUCopyPass(cp);
    }
    embi_gfx_stats vst;
    memset(&vst, 0, sizeof vst);
    gx->cmd = vc;
    gx->scene_redo = false;
    bool ok = cp != nullptr && draw_pass(gx, vc, t, v->scratch[k], d, dm, group, &vst, retained, false) && !gx->scene_redo;
    cp = ok ? embi_gpu_begin_copy_pass(vc) : nullptr;
    if (cp != nullptr) {
        const SDL_GPUTextureRegion rg = {.texture = v->scratch[k], .w = t->w, .h = t->h, .d = 1};
        const SDL_GPUTextureTransferInfo ti = {.transfer_buffer = p->tb[k], .offset = 0, .pixels_per_row = t->w,
                                               .rows_per_layer = t->h};
        SDL_DownloadFromGPUTexture(cp, &rg, &ti);
        SDL_EndGPUCopyPass(cp);
    }
    SDL_GPUFence *fence = SDL_SubmitGPUCommandBufferAndAcquireFence(vc);
    if (fence != nullptr) {
        SDL_WaitForGPUFences(gx->dev, true, &fence, 1);
        SDL_ReleaseGPUFence(gx->dev, fence);
    }
    return fence != nullptr && cp != nullptr;
}

static void verify_draw(embi_gfx *gx, SDL_GPUCommandBuffer *cmd, const embi_gfx_target *t, const embi_dl *d,
                        const embi_damage *dm, embi_gfx_group_fn group)
{
    if (!verify_format_ok(gx->fmt) || !verify_prepare(gx, t->w, t->h)) {
        return;
    }
    embi_renderer_settle(gx->r); /* no pipeline is made on another thread while this submits and waits */
    gvpair p;
    memset(&p, 0, sizeof p);
    const SDL_GPUTransferBufferCreateInfo ci = {.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD, .size = t->w * t->h * 4u};
    for (int k = 0; k < 2; k++) {
        p.tb[k] = SDL_CreateGPUTransferBuffer(gx->dev, &ci);
    }
    bool ok = p.tb[0] != nullptr && p.tb[1] != nullptr && verify_copy(gx, &p, 0, t, d, dm, group, true);
    for (uint32_t k = 0; ok && k < gx->chunks.len; k++) {
        embi_vec_push(&p.chunks, gx->chunks.data[k]);
    }
    gx->chunks.len = 0;
    ok = ok && verify_copy(gx, &p, 1, t, d, dm, group, false);
    gx->cmd = cmd;
    if (ok) {
        p.w = t->w;
        p.h = t->h;
        verify_compare(gx, &p);
    }
    verify_release(gx, &p);
}

static void verify_destroy(embi_gfx *gx)
{
    gverify *v = gx->verify;
    if (v == nullptr) {
        return;
    }
    SDL_Log("retained verify: %" PRIu64 " draws compared, %" PRIu64 " differed", v->draws, v->failures);
    for (int k = 0; k < 2; k++) {
        if (v->scratch[k] != nullptr) {
            SDL_ReleaseGPUTexture(gx->dev, v->scratch[k]);
        }
    }
    embi_free(v, sizeof *v);
    gx->verify = nullptr;
}

void embi_gfx_test_fail_bitmaps(embi_gfx *gx, bool fail)
{
    gx->fail_bitmaps = fail;
    if (fail) {
        bitmaps_release(gx); /* the glyphs already uploaded must be uploaded again */
    }
}

void embi_gfx_set_text_keep(embi_gfx *gx, bool on)
{
    embi_renderer_text_keep_set(gx->r, on);
}

void embi_gfx_text_keep(const embi_gfx *gx, embi_gfx_text_keep_info *out)
{
    memset(out, 0, sizeof *out);
    if (gx == nullptr || gx->r == nullptr) {
        return;
    }
    embi_text_keep_stats st;
    embi_renderer_text_keep_stats(gx->r, &st);
    out->hits = st.hits;
    out->misses = st.misses;
    out->stores = st.stores;
    out->trims = st.trims;
    out->prims_reused = st.prims_reused;
    out->entries = st.entries;
    out->prims = st.prims;
    out->bytes = st.bytes;
}

void embi_gfx_test_slug_limit(embi_gfx *gx, uint32_t bytes)
{
    embi_slug_set_limit(embi_renderer_slug(gx->r), bytes);
}

embi_scene *embi_gfx_test_scene(embi_gfx *gx)
{
    return embi_renderer_scene(gx->r);
}

uint64_t embi_gfx_scene_live_bytes(embi_gfx *gx)
{
    const embi_scene *sc = gx != nullptr && gx->r != nullptr ? embi_renderer_scene(gx->r) : nullptr;
    return sc != nullptr ? embi_scene_get_stats(sc).live_bytes : 0u;
}

uint64_t embi_gfx_verify_failures(embi_gfx *gx, uint64_t *draws)
{
    if (draws != nullptr) {
        *draws = gx->verify != nullptr ? gx->verify->draws : 0;
    }
    return gx->verify != nullptr ? gx->verify->failures : 0;
}

/* Grows the bounding box u of the rects added so far (any: there is one) by [x0, x1) x [y0, y1). Returns true. */
static bool union_add(bool any, int32_t u[4], int32_t x0, int32_t y0, int32_t x1, int32_t y1)
{
    if (!any) {
        u[0] = x0;
        u[1] = y0;
        u[2] = x1;
        u[3] = y1;
        return true;
    }
    u[0] = x0 < u[0] ? x0 : u[0];
    u[1] = y0 < u[1] ? y0 : u[1];
    u[2] = x1 > u[2] ? x1 : u[2];
    u[3] = y1 > u[3] ? y1 : u[3];
    return true;
}

/* The rects of a region draw as disjoint rects (device px, inside the target): each new one is joined with every rect it
 * overlaps (their bounding box), until nothing overlaps; overflow when more than EMBI_REGION_RECTS remain. */
typedef struct draw_rects {
    embi_dev_rect r[EMBI_REGION_RECTS];
    uint32_t n;
    bool overflow;
} draw_rects;

static void draw_rects_add(draw_rects *d, int32_t x0, int32_t y0, int32_t x1, int32_t y1, int32_t tw, int32_t th)
{
    x0 = x0 < 0 ? 0 : x0;
    y0 = y0 < 0 ? 0 : y0;
    x1 = x1 > tw ? tw : x1;
    y1 = y1 > th ? th : y1;
    if (d->overflow || x1 <= x0 || y1 <= y0) {
        return;
    }
    for (bool joined = true; joined;) {
        joined = false;
        for (uint32_t i = 0; i < d->n; i++) {
            const embi_dev_rect *q = &d->r[i];
            if (x0 < q->x + q->w && q->x < x1 && y0 < q->y + q->h && q->y < y1) {
                x0 = q->x < x0 ? q->x : x0;
                y0 = q->y < y0 ? q->y : y0;
                x1 = q->x + q->w > x1 ? q->x + q->w : x1;
                y1 = q->y + q->h > y1 ? q->y + q->h : y1;
                d->r[i] = d->r[--d->n];
                joined = true;
                break;
            }
        }
    }
    if (d->n >= EMBI_REGION_RECTS) {
        d->overflow = true;
        return;
    }
    d->r[d->n++] = (embi_dev_rect){x0, y0, x1 - x0, y1 - y0};
}

/* One pass of a draw into target (the view's texture, or the verification's copy of it): retained records the root frames
 * into the scene; prep decides the groups' layers first (a second pass of the same draw reuses the first one's). */
static bool draw_pass(embi_gfx *gx, SDL_GPUCommandBuffer *cmd, const embi_gfx_target *t, SDL_GPUTexture *target,
                      const embi_dl *d, const embi_damage *dm, embi_gfx_group_fn group, embi_gfx_stats *st, bool retained,
                      bool prep)
{
    seg s;
    memset(&s, 0, sizeof s);
    s.retained = retained;
    s.gx = gx;
    s.d = d;
    s.cmd = cmd;
    s.target = target;
    s.tw = t->w;
    s.th = t->h;
    s.tx = t->tex_x;
    s.ty = t->tex_y;
    s.ttw = t->tex_w != 0 ? t->tex_w : t->w;
    s.tth = t->tex_h != 0 ? t->tex_h : t->h;
    s.cw = t->w;
    s.ch = t->h;
    s.scale = t->scale;
    s.clear_rgba = t->clear_rgba;
    s.st = st;
    s.group = group;
    s.nx = d->xforms.len;
    s.nc = d->clips.len;
    embi_vec_reserve(&gx->pxmap, s.nx > 0 ? s.nx : 1u);
    embi_vec_reserve(&gx->pcmap, s.nc > 0 ? s.nc : 1u);
    s.xmap = gx->pxmap.data;
    s.cmap = gx->pcmap.data;
    bool ok = true;
    /* A region frame needs the replacing pipeline; without it the damage is repainted as a full frame. */
    const bool as_full = dm->full || !embi_renderer_region_ok(gx->r);
    if (as_full) {
        s.region = false;
        s.clear_pending = true;
        /* The canvas color goes under the page by copying the target into a layer, which exists only up to
         * EMBI_LAYER_MAX_SIDE: a larger target keeps the opaque clear (blend modes then see the canvas color). */
        const bool under = (t->clear_rgba >> 24) != 0 && has_blend_group(d) && t->w <= EMBI_LAYER_MAX_SIDE &&
                           t->h <= EMBI_LAYER_MAX_SIDE;
        if (under) {
            s.clear_rgba = 0;
        }
        /* Only what is on screen is recorded: the items whose bounds miss the target are skipped, so a long page costs
         * what its visible part costs. */
        s.cull = true;
        s.cull_rect[0] = 0;
        s.cull_rect[1] = 0;
        s.cull_rect[2] = (int32_t)t->w;
        s.cull_rect[3] = (int32_t)t->h;
        if (prep) {
            prep_groups(&s, s.cull_rect, true);
        }
        seg_begin(&s);
        if (s.f != nullptr) {
            replay_range(&s, 0, d->items.len, 1.0f);
        } else {
            ok = false;
        }
        seg_end(&s);
        s.cull = false;
        if (under && ok) {
            canvas_under(&s, t->clear_rgba);
        }
    } else {
        /* One region frame over the union of the damage rects: the list is replayed once (so its layers are rendered
         * once per frame) and the items outside the union are culled. The rects are also kept as a list of disjoint
         * ones (overlapping ones joined); when they cover little of the union the frame draws each batch once per rect,
         * so the pixels between them are not drawn at all, else the pixels of the union that lie outside the rects are
         * repainted from the same list and come out as they were. */
        bool any = false;
        int32_t u[4] = {0, 0, 0, 0};
        draw_rects dr;
        dr.n = 0;
        dr.overflow = false;
        for (uint32_t k = 0; k < dm->rects.len; k++) {
            const embi_drect *q = &dm->rects.data[k];
            if (q->x1 <= q->x0 || q->y1 <= q->y0) {
                continue;
            }
            any = union_add(any, u, q->x0, q->y0, q->x1, q->y1);
            draw_rects_add(&dr, q->x0, q->y0, q->x1, q->y1, (int32_t)t->w, (int32_t)t->h);
        }
        for (uint32_t k = 0; k < gx->mprev.len; k++) {
            const irect *q = &gx->mprev.data[k];
            if (q->x1 <= q->x0 || q->y1 <= q->y0) {
                continue;
            }
            any = union_add(any, u, q->x0, q->y0, q->x1, q->y1);
            draw_rects_add(&dr, q->x0, q->y0, q->x1, q->y1, (int32_t)t->w, (int32_t)t->h);
        }
        if (any) {
            s.region = true;
            s.rect = (embi_dev_rect){u[0], u[1], u[2] - u[0], u[3] - u[1]};
            s.nrects = 0;
            if (!dr.overflow && dr.n >= 2u) {
                uint64_t sum = 0;
                for (uint32_t k = 0; k < dr.n; k++) {
                    sum += (uint64_t)(dr.r[k].w) * (uint64_t)(dr.r[k].h);
                }
                const uint64_t box = (uint64_t)(u[2] - u[0]) * (uint64_t)(u[3] - u[1]);
                if (sum * EMBI_GFX_RECTS_DENSITY_DEN <= box * EMBI_GFX_RECTS_DENSITY_NUM &&
                    (box - sum) * EMBI_GFX_RECTS_MIN_SAVED >= (uint64_t)t->w * t->h) {
                    for (uint32_t k = 0; k < dr.n; k++) {
                        s.rects[k] = dr.r[k];
                    }
                    s.nrects = dr.n;
                }
            }
            s.cull = true;
            s.cull_rect[0] = u[0];
            s.cull_rect[1] = u[1];
            s.cull_rect[2] = u[2];
            s.cull_rect[3] = u[3];
            s.clear_pending = true;
            if (prep) {
            prep_groups(&s, s.cull_rect, true);
        }
            seg_begin(&s);
            if (s.f == nullptr) {
                ok = false;
            } else {
                replay_range(&s, 0, d->items.len, 1.0f);
            }
            seg_end(&s);
            s.cull = false;
        }
    }
    embi_vec_free(&s.pending);
    return ok;
}

/* Draws the list into the target (see gfx.h). */
bool embi_gfx_draw(embi_gfx *gx, SDL_GPUCommandBuffer *cmd, const embi_gfx_target *t, const embi_dl *d,
                   const embi_damage *dm, embi_gfx_group_fn group, embi_gfx_stats *st)
{
    uint64_t t0 = SDL_GetPerformanceCounter();
    if (!dm->any || t->w == 0 || t->h == 0) {
        return true;
    }
    gx->text_aa = t->text_aa;
    gx->text_hinting = t->text_hinting;
    gx->animating = t->animating;
    gx->cmd = cmd;
    gx->last_draw_ms = SDL_GetTicks();
    embi_layer_cache_begin(&gx->lcache);
    /* The moving layers composited last time: the pixels there are not exact, so they are repainted now (below) unless this
     * draw composites them moving again. */
    {
        typeof(gx->mprev) swap = gx->mprev;
        gx->mprev = gx->mrects;
        gx->mrects = swap;
        gx->mrects.len = 0;
    }
    if (gx->canvas != nullptr) {
        embi_canvas_gpu_flush(gx->canvas, cmd); /* the canvases' recorded drawing, before any frame of the view */
    }
    if (gx->nbitmaps > EMBI_GFX_MAX_BITMAPS) {
        bitmaps_release(gx); /* between frames: the regions of the last frame are not in use any more */
    }
    {
        typeof(gx->chunks_prev) swap = gx->chunks_prev;
        gx->chunks_prev = gx->chunks;
        gx->chunks = swap;
        gx->chunks.len = 0;
    }
    /* The scene pays when most of what a draw shows was drawn before: a full draw, or a large damage. A small damage is
     * cheaper recorded item by item (only what it covers), and after a draw that recorded most of its items again (a scroll,
     * a moving page) the next draws record directly, then try the scene again. */
    bool use_scene = gx->retained;
    if (use_scene && !dm->full && embi_renderer_region_ok(gx->r)) {
        uint64_t area = 0;
        for (uint32_t k = 0; k < dm->rects.len; k++) {
            const embi_drect *q = &dm->rects.data[k];
            if (q->x1 > q->x0 && q->y1 > q->y0) {
                area += (uint64_t)(q->x1 - q->x0) * (uint64_t)(q->y1 - q->y0);
            }
        }
        use_scene = area * EMBI_GFX_SCENE_MIN_DAMAGE >= (uint64_t)t->w * t->h;
    }
    if (use_scene && gx->scene_skip > 0) {
        gx->scene_skip--;
        use_scene = false;
    }
    embi_scene *scene = use_scene ? embi_renderer_scene(gx->r) : nullptr;
    if (scene != nullptr) {
        embi_scene_begin_frame(scene);
    }
    const uint32_t reused0 = st->items_reused, recorded0 = st->items_recorded;
    /* The verification's copies are of the view's size: a view drawn into a rectangle of a larger texture is not verified. */
    const bool whole_tex = t->tex_x == 0 && t->tex_y == 0 && (t->tex_w == 0 || t->tex_w == t->w) &&
                           (t->tex_h == 0 || t->tex_h == t->h);
    if (scene != nullptr && gx->verify_on && whole_tex) {
        verify_draw(gx, cmd, t, d, dm, group);
    }
    gx->scene_redo = false;
    bool ok = draw_pass(gx, cmd, t, t->tex, d, dm, group, st, scene != nullptr, true);
    if (gx->scene_redo) {
        /* A scene frame could not be drawn (the scene was full): the draw is recorded again without it, over the same
         * damage (each frame repaints what it covers), and the scene rebuilds before its next draw. */
        gx->scene_redo = false;
        ok = draw_pass(gx, cmd, t, t->tex, d, dm, group, st, false, false) && ok;
    }
    if (scene != nullptr) {
        embi_scene_end_frame(scene);
        const uint32_t reused = st->items_reused - reused0, recorded = st->items_recorded - recorded0;
        if (recorded >= EMBI_GFX_SCENE_MISS_ITEMS && reused * 3u < recorded) {
            if (++gx->scene_misses >= 2) { /* the first draw of a page records everything */
                gx->scene_skip = EMBI_GFX_SCENE_SKIP_DRAWS;
            }
        } else {
            gx->scene_misses = 0;
        }
    }
    gx->gp.len = 0;
    embi_layer_cache_end(&gx->lcache); /* the textures of the layers it drops were composited by the frames above */
    st->record_ms += (double)(SDL_GetPerformanceCounter() - t0) * 1000.0 / (double)SDL_GetPerformanceFrequency();
    return ok;
}

bool embi_gfx_blit(embi_gfx *gx, SDL_GPUCommandBuffer *cmd, SDL_GPUTexture *src, uint32_t sw, uint32_t sh,
                   SDL_GPUTexture *dst, uint32_t dw, uint32_t dh)
{
    if (gx == nullptr || cmd == nullptr || src == nullptr || dst == nullptr || sw == 0 || sh == 0 || dw == 0 || dh == 0) {
        return false;
    }
    /* The present copy is one SDL_BlitGPUTexture of the whole source over the whole destination, not a frame of the
     * renderer: no pipeline, prim or storage buffer is set up. The view texture (SAMPLER | COLOR_TARGET) and the
     * swapchain share the renderer's format (view.c takes it from the swapchain), so the blit converts nothing; the
     * destination is overwritten, so its old contents are not loaded. The filter only matters when the sizes differ. */
    SDL_GPUBlitInfo bi;
    memset(&bi, 0, sizeof bi);
    bi.source.texture = src;
    bi.source.w = sw;
    bi.source.h = sh;
    bi.destination.texture = dst;
    bi.destination.w = dw;
    bi.destination.h = dh;
    bi.load_op = SDL_GPU_LOADOP_DONT_CARE;
    bi.flip_mode = SDL_FLIP_NONE;
    bi.filter = (sw != dw || sh != dh) ? SDL_GPU_FILTER_LINEAR : SDL_GPU_FILTER_NEAREST;
    bi.cycle = false;
    embi_gpu_blit(cmd, &bi);
    return true;
}

/* ------------------------------------------------------------------ lifetime */

/* A cached group layer leaves the cache: its texture goes back to the pool. */
static void group_layer_drop(void *user, const embi_lc_ent *e)
{
    embi_gfx *gx = user;
    if (e->page != 0) {
        embi_layer_atlas_free(gx->latlas, e->page); /* a rect of a shared page: the page goes back when its last rect does */
        return;
    }
    embi_layer L = {.tex = (SDL_GPUTexture *)(uintptr_t)e->handle, .w = e->w, .h = e->h, .tex_w = e->tex_w, .tex_h = e->tex_h};
    embi_layer_release(gx->pool, &L);
}

bool embi_gfx_moving_pending(const embi_gfx *gx)
{
    return gx != nullptr && gx->mrects.len != 0;
}

bool embi_gfx_set_atlas(embi_gfx *gx, uint32_t page_w, uint32_t page_h, uint32_t max_pages)
{
    if (gx == nullptr || max_pages == 0 || max_pages > EMBI_GFX_ATLAS_PAGES) {
        return false;
    }
    embi_layer_atlas *na = embi_layer_atlas_create(gx->pool, page_w, page_h, max_pages);
    if (na == nullptr) {
        return false;
    }
    embi_layer_cache_clear(&gx->lcache); /* the old pages' rects go back with their entries */
    embi_layer_atlas_destroy(gx->latlas);
    gx->latlas = na;
    return true;
}

void embi_gfx_set_retained(embi_gfx *gx, bool on, bool verify)
{
    gx->retained = on;
    gx->verify_on = on && verify;
    gx->scene_skip = 0;
    gx->scene_misses = 0;
}

void embi_gfx_set_group_layers(embi_gfx *gx, bool on)
{
    if (gx != nullptr) {
        gx->group_layers = on;
    }
}

void embi_gfx_group_cache_info(const embi_gfx *gx, embi_gfx_gcache_info *out)
{
    memset(out, 0, sizeof *out);
    if (gx == nullptr) {
        return;
    }
    out->entries = gx->lcache.ents.len;
    out->bytes = gx->lcache.bytes;
    out->hits = gx->gc_hits;
    out->misses = gx->gc_misses;
    out->moving = gx->mrects.len;
    out->pool_bytes = embi_layer_pool_bytes(gx->pool);
    for (uint32_t i = 0; i < gx->lcache.ents.len; i++) {
        const embi_lc_ent *e = &gx->lcache.ents.data[i];
        if (e->used) {
            out->used++;
            if (e->w > out->max_w) {
                out->max_w = e->w;
            }
            if (e->h > out->max_h) {
                out->max_h = e->h;
            }
            const uint32_t etw = e->page != 0 ? e->w : e->tex_w, eth = e->page != 0 ? e->h : e->tex_h; /* a rect: its own size */
            if (etw > out->max_tex_w) {
                out->max_tex_w = etw;
            }
            if (eth > out->max_tex_h) {
                out->max_tex_h = eth;
            }
        }
    }
}

embi_gfx *embi_gfx_create(const embi_gfx_cfg *cfg)
{
    embi_gfx *gx = embi_alloc(sizeof *gx);
    memset(gx, 0, sizeof *gx);
    gx->g = cfg->gpu;
    gx->dev = embi_gpu_device(cfg->gpu);
    gx->fmt = cfg->format;
    gx->text = cfg->text;
    embi_hashmap_init(&gx->bitmaps);
    gx->user = cfg->user;
    gx->fetch = cfg->fetch;
    gx->pending_count = cfg->pending_count;
    gx->resolve = cfg->resolve;
    gx->r = embi_renderer_create(cfg->gpu, cfg->format);
    gx->atlas = embi_atlas_create(gx->dev);
    size_t layer_bytes = cfg->layer_bytes != 0 ? cfg->layer_bytes : EMBI_GFX_DEFAULT_BUDGET;
    gx->retained = SDL_getenv("EMBER_NO_RETAINED") == nullptr;
    if (gx->retained) {
        embi_renderer_warm_scene(gx->r);
    }
    embi_renderer_warm(gx->r); /* the first frame's buffers are made while the page loads */
    gx->pool = embi_layer_pool_create(cfg->gpu, cfg->format, layer_bytes);
    embi_layer_cache_init(&gx->lcache, layer_bytes < EMBI_GFX_GROUP_CACHE_BYTES ? layer_bytes : EMBI_GFX_GROUP_CACHE_BYTES);
    embi_layer_cache_set_keep(&gx->lcache, EMBI_GFX_GROUP_KEEP_FRAMES);
    embi_layer_cache_set_keep_new(&gx->lcache, EMBI_GFX_GROUP_KEEP_NEW_FRAMES);
    embi_layer_cache_set_drop(&gx->lcache, group_layer_drop, gx);
    gx->latlas = embi_layer_atlas_create(gx->pool, EMBI_GFX_ATLAS_W, EMBI_GFX_ATLAS_H, EMBI_GFX_ATLAS_PAGES);
    gx->group_layers = SDL_getenv("EMBER_NO_GROUP_LAYERS") == nullptr; /* the switch lets the benches compare the two paths */
    gx->verify_on = gx->retained && SDL_getenv("EMBER_VERIFY_RETAINED") != nullptr;
    size_t image_bytes = cfg->image_bytes != 0 ? cfg->image_bytes : EMBI_GFX_DEFAULT_BUDGET;
    gx->image_bytes = image_bytes;
    gx->svgs = embi_svgcache_create();
    gx->images = embi_image_cache_create(image_bytes);
    gx->canvas = embi_canvas_gpu_create(gx->g, gx->r, gx->pool, (int)cfg->format);
    if (gx->r == nullptr || gx->atlas == nullptr || gx->pool == nullptr || gx->images == nullptr) {
        embi_gfx_destroy(gx);
        return nullptr;
    }
    embi_image_gpu hook = {gx, gpu_upload, gpu_release};
    embi_image_cache_set_gpu(gx->images, &hook);
    if (gx->text != nullptr) {
        embi_fonts_set_bitmap_sink(gx->text, text_bitmap_sink, gx);
    }
    return gx;
}

/* Sets the text engine of a renderer made with cfg.text == nullptr and hooks its bitmap sink. It is split from
 * embi_gfx_create so that the creation can run on a thread while the caller builds the text-side state. */
void embi_gfx_attach_text(embi_gfx *gx, embi_text *text)
{
    if (gx == nullptr || gx->text != nullptr || text == nullptr) {
        return;
    }
    gx->text = text;
    embi_fonts_set_bitmap_sink(gx->text, text_bitmap_sink, gx);
}

static void anim_clear(embi_gfx *gx);

void embi_gfx_destroy(embi_gfx *gx)
{
    if (gx == nullptr) {
        return;
    }
    anim_clear(gx);
    verify_destroy(gx);
    embi_vec_free(&gx->changed);
    embi_vec_free(&gx->pxmap);
    embi_vec_free(&gx->pcmap);
    if (gx->text != nullptr) {
        embi_fonts_set_bitmap_sink(gx->text, nullptr, nullptr);
    }
    if (gx->atlas != nullptr) {
        bitmaps_release(gx);
        embi_hashmap_free(&gx->bitmaps);
    }
    if (gx->canvas != nullptr) {
        embi_canvas_gpu_destroy(gx->canvas);
    }
    embi_svgcache_destroy(gx->svgs);
    /* The cache releases its atlas regions through the hook, so it goes first. */
    if (gx->images != nullptr) {
        embi_image_cache_set_gpu(gx->images, nullptr);
        embi_image_cache_destroy(gx->images);
    }
    if (gx->atlas != nullptr) {
        embi_atlas_destroy(gx->atlas);
    }
    if (gx->fx != nullptr) {
        embi_fx_destroy(gx->fx);
    }
    embi_layer_cache_free(&gx->lcache); /* gives its textures back to the pool */
    embi_layer_atlas_destroy(gx->latlas);
    embi_vec_free(&gx->gp);
    embi_vec_free(&gx->gjobs);
    embi_vec_free(&gx->mrects);
    embi_vec_free(&gx->mprev);
    embi_vec_free(&gx->xtouch);
    embi_vec_free(&gx->ctouch);
    embi_vec_free(&gx->ck_idx);
    embi_vec_free(&gx->ck_hash);
    embi_vec_free(&gx->chunks);
    embi_vec_free(&gx->chunks_prev);
    if (gx->pool != nullptr) {
        embi_layer_pool_destroy(gx->pool);
    }
    if (gx->r != nullptr) {
        embi_renderer_destroy(gx->r);
    }
    SDL_free(gx->stops);
    embi_free(gx, sizeof *gx);
}

SDL_GPUTexture *embi_gfx_texture_create(embi_gfx *gx, uint32_t w, uint32_t h, bool sampled, uint32_t levels)
{
    return embi_gfx_texture_create_on(gx->dev, gx->fmt, w, h, sampled, levels);
}

SDL_GPUTexture *embi_gfx_texture_create_on(SDL_GPUDevice *dev, SDL_GPUTextureFormat fmt, uint32_t w, uint32_t h,
                                           bool sampled, uint32_t levels)
{
    SDL_GPUTextureCreateInfo ci;
    memset(&ci, 0, sizeof ci);
    ci.type = sampled ? SDL_GPU_TEXTURETYPE_2D_ARRAY : SDL_GPU_TEXTURETYPE_2D;
    ci.format = fmt;
    ci.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
    ci.width = w > 0 ? w : 1;
    ci.height = h > 0 ? h : 1;
    ci.layer_count_or_depth = 1;
    ci.num_levels = levels > 0 ? levels : 1;
    return SDL_CreateGPUTexture(dev, &ci);
}

void embi_gfx_texture_destroy(embi_gfx *gx, SDL_GPUTexture *t)
{
    if (t != nullptr) {
        SDL_ReleaseGPUTexture(gx->dev, t);
    }
}

void embi_gfx_forget_images(embi_gfx *gx, const embi_dl *d)
{
    for (uint32_t i = 0; d != nullptr && i < d->items.len; i++) {
        const embi_ditem *it = &d->items.data[i];
        if (it->kind != EMBI_DI_IMAGE) {
            continue;
        }
        embi_str raw = embi_dl_url(d, it->aux);
        if (raw.len > 6 && memcmp(raw.ptr, "ember-", 6) == 0) {
            continue; /* a frame's or a canvas's picture */
        }
        embi_str url = gx->resolve != nullptr ? gx->resolve(gx->user, raw) : raw;
        embi_image_cache_forget(gx->images, url);
    }
    gx->image_gen++;
}

void embi_gfx_reset_images(embi_gfx *gx)
{
    anim_clear(gx);
    /* The destroy releases the atlas regions through the hook, which stays set until then. */
    gx->image_gen++;
    embi_gfx_svg_clear(gx);
    embi_image_cache_destroy(gx->images);
    gx->images = embi_image_cache_create(gx->image_bytes);
    EMBI_ASSERT(gx->images != nullptr);
    embi_image_gpu hook = {gx, gpu_upload, gpu_release};
    embi_image_cache_set_gpu(gx->images, &hook);
}

/* ------------------------------------------------------------------ W6c: animated images */

static void anim_note(void *user, embi_str url)
{
    embi_gfx *gx = user;
    char *copy = embi_alloc((size_t)url.len + 1);
    memcpy(copy, url.ptr, url.len);
    copy[url.len] = 0;
    embi_vec_push(&gx->changed, ((embi_str){copy, url.len}));
}

static void anim_clear(embi_gfx *gx)
{
    for (uint32_t i = 0; i < gx->changed.len; i++) {
        embi_free((char *)gx->changed.data[i].ptr, (size_t)gx->changed.data[i].len + 1);
    }
    gx->changed.len = 0;
}

uint32_t embi_gfx_anim_tick(embi_gfx *gx, double now_ms)
{
    return embi_image_cache_tick(gx->images, now_ms, anim_note, gx);
}

bool embi_gfx_anim_active(const embi_gfx *gx, double now_ms)
{
    return embi_image_cache_animating(gx->images, now_ms);
}

static bool anim_match(void *user, embi_str raw)
{
    embi_gfx *gx = user;
    embi_str url = gx->resolve != nullptr ? gx->resolve(gx->user, raw) : raw;
    for (uint32_t i = 0; i < gx->changed.len; i++) {
        embi_str c = gx->changed.data[i];
        if (c.len == url.len && memcmp(c.ptr, url.ptr, url.len) == 0) {
            return true;
        }
    }
    return false;
}

void embi_gfx_anim_damage(embi_gfx *gx, embi_damage *d, const embi_dl *cur, float scale, uint32_t view_w,
                          uint32_t view_h)
{
    if (gx->changed.len > 0) {
        embi_damage_add_images(d, cur, scale, view_w, view_h, anim_match, gx);
        anim_clear(gx);
    }
}

bool embi_gfx_anim_pending(const embi_gfx *gx)
{
    return gx != nullptr && gx->changed.len > 0;
}

void embi_gfx_anim_damage_keep(embi_gfx *gx, embi_damage *d, const embi_dl *cur, float scale, uint32_t view_w,
                               uint32_t view_h)
{
    if (gx != nullptr && gx->changed.len > 0) {
        embi_damage_add_images(d, cur, scale, view_w, view_h, anim_match, gx);
    }
}

void embi_gfx_set_user(embi_gfx *gx, void *user)
{
    if (gx != nullptr) {
        gx->user = user;
    }
}

void embi_gfx_set_frame_lookup(embi_gfx *gx, SDL_GPUTexture *(*fn)(void *user, const void *key, uint32_t *w, uint32_t *h),
                               void *user)
{
    if (gx != nullptr) {
        gx->frame_tex = fn;
        gx->frame_user = user;
    }
}

void embi_gfx_trim(embi_gfx *gx)
{
    embi_svgcache_trim(gx->svgs); /* R4c: after a draw no paint holds an SVG image */
    embi_image_cache_trim(gx->images);
    embi_gfx_trim_idle(gx);
}

void embi_gfx_trim_idle(embi_gfx *gx)
{
    if (gx != nullptr) {
        const uint64_t now = SDL_GetTicks();
        /* A page that stopped drawing gives its group layers back (they then wait in the pool for the idle rule). */
        if (gx->lcache.ents.len > 0 && gx->last_draw_ms + EMBI_GFX_LAYER_KEEP_MS <= now) {
            embi_layer_cache_clear(&gx->lcache);
        }
        embi_layer_pool_trim_unused(gx->pool, now, EMBI_GFX_LAYER_KEEP_MS);
        if (gx->canvas != nullptr) {
            embi_canvas_gpu_trim(gx->canvas, now);
        }
    }
}
