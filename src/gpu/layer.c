#include "gpu/layer.h"

#include "base/base.h"

#include "gpu/atlas.h"

#include <SDL3/SDL_timer.h>

/* Textures are 4 bytes per texel (RGBA8 or BGRA8, the only formats the renderer draws to). */
#define EMBI_LAYER_BPP 4u
#define EMBI_LAYER_MIN_CLASS 64u

typedef struct embi_layer_idle {
    SDL_GPUTexture *tex;
    uint32_t tw;
    uint32_t th;
    uint64_t released_ms; /* SDL_GetTicks when it was released */
} embi_layer_idle;

struct embi_layer_pool {
    SDL_GPUDevice *dev;
    SDL_GPUTextureFormat format;
    size_t budget;
    size_t owned;                   /* bytes of every texture the pool created and not freed */
    uint32_t live;                  /* textures acquired and not released */
    EMBI_VEC(embi_layer_idle) idle; /* released textures, oldest first */
};

static uint32_t embi_layer_class(uint32_t d)
{
    uint32_t c = EMBI_LAYER_MIN_CLASS;
    while (c < d) {
        c <<= 1; /* d <= EMBI_LAYER_MAX_SIDE, so c stays at or below it */
    }
    return c;
}

static size_t embi_layer_bytes(uint32_t w, uint32_t h)
{
    return (size_t)w * (size_t)h * EMBI_LAYER_BPP;
}

/* Frees the idle texture at index i and keeps the order of the rest. */
static void embi_layer_free_idle_at(embi_layer_pool *p, uint32_t i)
{
    const embi_layer_idle e = embi_vec_at(&p->idle, i);
    SDL_ReleaseGPUTexture(p->dev, e.tex); /* SDL keeps it alive until the GPU is done with it */
    p->owned -= embi_layer_bytes(e.tw, e.th);
    for (uint32_t k = i + 1; k < p->idle.len; k++) {
        p->idle.data[k - 1] = p->idle.data[k];
    }
    p->idle.len--;
}

embi_layer_pool *embi_layer_pool_create(embi_gpu *g, SDL_GPUTextureFormat format,
                                        size_t budget_bytes)
{
    if (g == nullptr || format == SDL_GPU_TEXTUREFORMAT_INVALID) {
        return nullptr;
    }
    embi_layer_pool *p = embi_calloc(1, sizeof *p);
    p->dev = embi_gpu_device(g);
    p->format = format;
    p->budget = budget_bytes;
    return p;
}

void embi_layer_pool_destroy(embi_layer_pool *p)
{
    if (p == nullptr) {
        return;
    }
    if (p->live > 0) {
        embi_log_warn("layer: pool destroyed with %u layers still acquired", (unsigned)p->live);
    }
    while (p->idle.len > 0) {
        embi_layer_free_idle_at(p, p->idle.len - 1);
    }
    embi_vec_free(&p->idle);
    embi_free(p, sizeof *p);
}

bool embi_layer_acquire(embi_layer_pool *p, uint32_t w, uint32_t h, embi_layer *out)
{
    if (out == nullptr) {
        return false;
    }
    *out = (embi_layer){0};
    if (p == nullptr || w == 0 || h == 0 || w > EMBI_LAYER_MAX_SIDE || h > EMBI_LAYER_MAX_SIDE) {
        return false;
    }
    const uint32_t tw = embi_layer_class(w);
    const uint32_t th = embi_layer_class(h);

    SDL_GPUTexture *tex = nullptr;
    /* Reuse the most recently released texture of this class. */
    for (uint32_t i = p->idle.len; i-- > 0;) {
        const embi_layer_idle e = embi_vec_at(&p->idle, i);
        if (e.tw == tw && e.th == th) {
            tex = e.tex;
            for (uint32_t k = i + 1; k < p->idle.len; k++) {
                p->idle.data[k - 1] = p->idle.data[k];
            }
            p->idle.len--;
            break;
        }
    }
    if (tex == nullptr) {
        /* Make room under the budget by freeing the oldest idle textures. A budget smaller than
         * one texture, or only textures in use, leaves the pool over budget. */
        const size_t bytes = embi_layer_bytes(tw, th);
        while (p->owned + bytes > p->budget && p->idle.len > 0) {
            embi_layer_free_idle_at(p, 0);
        }
        /* A one-layer array, like every texture the renderer samples (see gpu/atlas.h). */
        tex = SDL_CreateGPUTexture(
            p->dev, &(SDL_GPUTextureCreateInfo){
                        .type = SDL_GPU_TEXTURETYPE_2D_ARRAY,
                        .format = p->format,
                        .usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER,
                        .width = tw,
                        .height = th,
                        .layer_count_or_depth = 1,
                        .num_levels = 1,
                        .sample_count = SDL_GPU_SAMPLECOUNT_1,
                    });
        if (tex == nullptr) {
            embi_log_error("layer: SDL_CreateGPUTexture(%ux%u) failed: %s", (unsigned)tw,
                           (unsigned)th, SDL_GetError());
            return false;
        }
        p->owned += bytes;
    }
    out->tex = tex;
    out->w = w;
    out->h = h;
    out->tex_w = tw;
    out->tex_h = th;
    p->live++;
    return true;
}

void embi_layer_release(embi_layer_pool *p, embi_layer *l)
{
    if (l == nullptr) {
        return;
    }
    if (p == nullptr || l->tex == nullptr) {
        *l = (embi_layer){0};
        return;
    }
    const embi_layer_idle e = {.tex = l->tex, .tw = l->tex_w, .th = l->tex_h, .released_ms = SDL_GetTicks()};
    embi_vec_push(&p->idle, e);
    if (p->live > 0) {
        p->live--;
    }
    *l = (embi_layer){0};
    while (p->owned > p->budget && p->idle.len > 0) {
        embi_layer_free_idle_at(p, 0);
    }
}

void embi_layer_pool_trim(embi_layer_pool *p)
{
    if (p == nullptr) {
        return;
    }
    while (p->idle.len > 0) {
        embi_layer_free_idle_at(p, p->idle.len - 1);
    }
}

void embi_layer_pool_trim_unused(embi_layer_pool *p, uint64_t now_ms, uint64_t keep_ms)
{
    if (p == nullptr) {
        return;
    }
    /* The list is in release order, so the textures unused the longest come first. */
    while (p->idle.len > 0 && embi_vec_at(&p->idle, 0).released_ms + keep_ms <= now_ms) {
        embi_layer_free_idle_at(p, 0);
    }
}

size_t embi_layer_pool_bytes(const embi_layer_pool *p)
{
    return p == nullptr ? 0 : p->owned;
}

uint32_t embi_layer_pool_idle(const embi_layer_pool *p)
{
    return p == nullptr ? 0 : p->idle.len;
}

void embi_frame_layer_proj(embi_frame *f, const embi_layer *layer, const float src[4],
                           const float dst[4], float opacity, const float h[9], uint32_t clip)
{
    if (f == nullptr || layer == nullptr || layer->tex == nullptr || src == nullptr ||
        dst == nullptr || h == nullptr || layer->w == 0 || layer->h == 0 || !(opacity > 0.0f)) {
        return;
    }
    if (opacity > 1.0f) {
        opacity = 1.0f;
    }
    const float lw = (float)layer->w;
    const float lh = (float)layer->h;
    const float uv[4] = {src[0] / lw, src[1] / lh, (src[0] + src[2]) / lw, (src[1] + src[3]) / lh};
    const uint32_t alpha = (uint32_t)(opacity * 255.0f + 0.5f);
    const uint32_t tint = 0x00ffffffu | (alpha << 24);
    const embi_atlas_region img = {
        .tex = layer->tex,
        .page = 0,
        .x = (uint16_t)layer->x,
        .y = (uint16_t)layer->y,
        .w = (uint16_t)layer->w,
        .h = (uint16_t)layer->h,
        .page_w = (uint16_t)layer->tex_w,
        .page_h = (uint16_t)layer->tex_h,
    };
    embi_frame_image_proj(f, dst, img, uv, tint, h, clip);
}

void embi_frame_layer(embi_frame *f, const embi_layer *layer, const float src[4],
                      const float dst[4], const float radii[4], float opacity, uint32_t xform,
                      uint32_t clip)
{
    if (f == nullptr || layer == nullptr || layer->tex == nullptr || src == nullptr ||
        dst == nullptr || layer->w == 0 || layer->h == 0 || !(opacity > 0.0f)) {
        return;
    }
    if (opacity > 1.0f) {
        opacity = 1.0f;
    }
    /* The layer is an image of its own texture: uv runs over the content, 0..1 per side. */
    const float lw = (float)layer->w;
    const float lh = (float)layer->h;
    const float uv[4] = {src[0] / lw, src[1] / lh, (src[0] + src[2]) / lw, (src[1] + src[3]) / lh};
    const uint32_t alpha = (uint32_t)(opacity * 255.0f + 0.5f);
    const uint32_t tint = 0x00ffffffu | (alpha << 24); /* white: the texel is kept */
    const embi_atlas_region img = {
        .tex = layer->tex,
        .page = 0,
        .x = (uint16_t)layer->x,
        .y = (uint16_t)layer->y,
        .w = (uint16_t)layer->w,
        .h = (uint16_t)layer->h,
        .page_w = (uint16_t)layer->tex_w,
        .page_h = (uint16_t)layer->tex_h,
    };
    embi_frame_image_ex(f, dst, radii, img, uv, tint, xform, clip, layer->nearest);
}

/* ------------------------------------------------------------------ atlas */

#define EMBI_LAYER_ATLAS_GUTTER 1u
#define EMBI_LAYER_ATLAS_SHELF_STEP 4u /* shelf heights are multiples of this, so layers of similar heights share one */

typedef struct embi_lat_shelf {
    uint32_t y;
    uint32_t h;
    uint32_t used; /* the x where the next rect starts */
} embi_lat_shelf;

typedef struct embi_lat_page {
    embi_layer tex; /* the page's texture (tex.tex == nullptr: no texture, the slot is free) */
    uint32_t live;  /* rects in use */
    bool clear;     /* just acquired: the next frame into it clears it */
    uint32_t next_y; /* the y where a new shelf starts */
    EMBI_VEC(embi_lat_shelf) shelves;
} embi_lat_page;

struct embi_layer_atlas {
    embi_layer_pool *pool;
    uint32_t page_w, page_h;
    uint32_t max_pages;
    EMBI_VEC(embi_lat_page) pages;
};

embi_layer_atlas *embi_layer_atlas_create(embi_layer_pool *pool, uint32_t page_w, uint32_t page_h, uint32_t max_pages)
{
    if (pool == nullptr || page_w <= 2u * EMBI_LAYER_ATLAS_GUTTER || page_h <= 2u * EMBI_LAYER_ATLAS_GUTTER ||
        page_w > EMBI_LAYER_MAX_SIDE || page_h > EMBI_LAYER_MAX_SIDE || max_pages == 0) {
        return nullptr;
    }
    embi_layer_atlas *a = embi_calloc(1, sizeof *a);
    a->pool = pool;
    a->page_w = page_w;
    a->page_h = page_h;
    a->max_pages = max_pages;
    return a;
}

static void embi_lat_release_page(embi_layer_atlas *a, embi_lat_page *pg)
{
    embi_layer_release(a->pool, &pg->tex);
    pg->live = 0;
    pg->clear = false;
    pg->next_y = 0;
    pg->shelves.len = 0;
}

void embi_layer_atlas_destroy(embi_layer_atlas *a)
{
    if (a == nullptr) {
        return;
    }
    for (uint32_t i = 0; i < a->pages.len; i++) {
        embi_lat_page *pg = &a->pages.data[i];
        embi_lat_release_page(a, pg);
        embi_vec_free(&pg->shelves);
    }
    embi_vec_free(&a->pages);
    embi_free(a, sizeof *a);
}

/* Places a cell of cw x ch in the page: the best fitting shelf, or a new one. */
static bool embi_lat_place(const embi_layer_atlas *a, embi_lat_page *pg, uint32_t cw, uint32_t ch, uint32_t *x,
                           uint32_t *y)
{
    uint32_t best = UINT32_MAX, waste = UINT32_MAX;
    for (uint32_t i = 0; i < pg->shelves.len; i++) {
        const embi_lat_shelf *sh = &pg->shelves.data[i];
        if (sh->h >= ch && sh->used + cw <= a->page_w && sh->h - ch < waste) {
            best = i;
            waste = sh->h - ch;
        }
    }
    /* A shelf much taller than the cell is only used when no new shelf fits. */
    const uint32_t sh_h = (ch + EMBI_LAYER_ATLAS_SHELF_STEP - 1u) / EMBI_LAYER_ATLAS_SHELF_STEP * EMBI_LAYER_ATLAS_SHELF_STEP;
    if (best == UINT32_MAX || waste > ch / 2u + EMBI_LAYER_ATLAS_SHELF_STEP) {
        if (cw <= a->page_w && pg->next_y + sh_h <= a->page_h) {
            const embi_lat_shelf sh = {.y = pg->next_y, .h = sh_h, .used = cw};
            embi_vec_push(&pg->shelves, sh);
            *x = 0;
            *y = pg->next_y;
            pg->next_y += sh_h;
            return true;
        }
    }
    if (best == UINT32_MAX) {
        return false;
    }
    embi_lat_shelf *sh = &pg->shelves.data[best];
    *x = sh->used;
    *y = sh->y;
    sh->used += cw;
    return true;
}

static void embi_lat_fill(const embi_lat_page *pg, uint32_t x, uint32_t y, uint32_t w, uint32_t h, embi_layer *out)
{
    *out = pg->tex;
    out->w = w;
    out->h = h;
    out->x = x + EMBI_LAYER_ATLAS_GUTTER;
    out->y = y + EMBI_LAYER_ATLAS_GUTTER;
}

bool embi_layer_atlas_alloc(embi_layer_atlas *a, uint32_t w, uint32_t h, embi_layer *out, uint32_t *page)
{
    if (out != nullptr) {
        *out = (embi_layer){0};
    }
    if (a == nullptr || out == nullptr || page == nullptr || w == 0 || h == 0) {
        return false;
    }
    const uint32_t g2 = 2u * EMBI_LAYER_ATLAS_GUTTER;
    if (w > a->page_w - g2 || h > a->page_h - g2) {
        return false;
    }
    const uint32_t cw = w + g2, ch = h + g2;
    uint32_t x = 0, y = 0;
    for (uint32_t i = 0; i < a->pages.len; i++) {
        embi_lat_page *pg = &a->pages.data[i];
        if (pg->tex.tex != nullptr && embi_lat_place(a, pg, cw, ch, &x, &y)) {
            pg->live++;
            embi_lat_fill(pg, x, y, w, h, out);
            *page = i + 1u;
            return true;
        }
    }
    /* A page of its own: a free slot first, then a new one, up to the limit. */
    uint32_t slot = UINT32_MAX, used = 0;
    for (uint32_t i = 0; i < a->pages.len; i++) {
        if (a->pages.data[i].tex.tex == nullptr) {
            if (slot == UINT32_MAX) {
                slot = i;
            }
        } else {
            used++;
        }
    }
    if (used >= a->max_pages) {
        return false;
    }
    embi_layer t;
    if (!embi_layer_acquire(a->pool, a->page_w, a->page_h, &t)) {
        return false;
    }
    if (slot == UINT32_MAX) {
        const embi_lat_page np = {0};
        embi_vec_push(&a->pages, np);
        slot = a->pages.len - 1u;
    }
    embi_lat_page *pg = &a->pages.data[slot];
    pg->tex = t;
    pg->live = 0;
    pg->clear = true;
    pg->next_y = 0;
    pg->shelves.len = 0;
    if (!embi_lat_place(a, pg, cw, ch, &x, &y)) {
        embi_lat_release_page(a, pg);
        return false;
    }
    pg->live = 1;
    embi_lat_fill(pg, x, y, w, h, out);
    *page = slot + 1u;
    return true;
}

void embi_layer_atlas_free(embi_layer_atlas *a, uint32_t page)
{
    if (a == nullptr || page == 0 || page > a->pages.len) {
        return;
    }
    embi_lat_page *pg = &a->pages.data[page - 1u];
    if (pg->tex.tex == nullptr || pg->live == 0) {
        return;
    }
    if (--pg->live == 0) {
        embi_lat_release_page(a, pg);
    }
}

bool embi_layer_atlas_take_clear(embi_layer_atlas *a, uint32_t page)
{
    if (a == nullptr || page == 0 || page > a->pages.len) {
        return false;
    }
    embi_lat_page *pg = &a->pages.data[page - 1u];
    const bool c = pg->clear && pg->tex.tex != nullptr;
    pg->clear = false;
    return c;
}

uint32_t embi_layer_atlas_pages(const embi_layer_atlas *a)
{
    uint32_t n = 0;
    for (uint32_t i = 0; a != nullptr && i < a->pages.len; i++) {
        n += a->pages.data[i].tex.tex != nullptr ? 1u : 0u;
    }
    return n;
}

uint32_t embi_layer_atlas_rects(const embi_layer_atlas *a)
{
    uint32_t n = 0;
    for (uint32_t i = 0; a != nullptr && i < a->pages.len; i++) {
        n += a->pages.data[i].live;
    }
    return n;
}
