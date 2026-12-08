#include "gpu/glyph.h"

#include "base/base.h"

#include <SDL3/SDL_gpu.h>
#include <SDL3/SDL_stdinc.h>
#include <SDL3/SDL_thread.h>

#include "ember_shaders/glyph.h"

/* A cell: one glyph at one device scale. Its rect, relative to the glyph's origin rounded down to the device px grid,
 * starts at (cx0, cy0) and is w x h px; its texels start at (ax, ay) in the atlas and are w * EMBI_GLYPH_SUBPX + 2 wide,
 * h high. span is the part of a row within half a px of the em box, in samples (embi_glyph_place). */
typedef struct embi_glyph_cell {
    uint64_t key;
    float sx, sy;
    float span[2];
    uint16_t ax, ay;
    int16_t cx0, cy0;
    uint8_t w, h;
} embi_glyph_cell;

/* A shelf of the atlas: a row of cells h px high from y, filled up to x. */
typedef struct embi_glyph_shelf {
    uint32_t y, h, x;
} embi_glyph_shelf;

/* What shaders/glyph.slang reads per cell (64 bytes). */
typedef struct embi_glyph_cell_rec {
    float dst[4];   /* the cell's texel rect in the atlas */
    float map[4];   /* em = (pos - map.xy) / map.zw */
    float box[4];   /* the blob's em box */
    uint32_t words[4]; /* blob offset, band word, atlas width and height (float bits) */
} embi_glyph_cell_rec;
static_assert(sizeof(embi_glyph_cell_rec) == 64, "shaders/glyph.slang reads 64-byte cell records");
static_assert(EMBI_GLYPH_MAX_CELL <= 255u, "a cell's side fits its uint8 fields");
static_assert(EMBI_GLYPH_MAX_SIDE <= 65535u, "a texel position fits its uint16 fields");
static_assert(EMBI_GLYPH_MAX_CELL * EMBI_GLYPH_SUBPX + 2u <= EMBI_GLYPH_MAX_SIDE, "the widest cell fits the atlas");

struct embi_glyph_cache {
    embi_gpu *gpu;
    SDL_GPUDevice *dev;
    SDL_Thread *warm;
    SDL_GPUGraphicsPipeline *pipe;
    SDL_GPUTextureFormat fmt;
    bool prepared; /* embi_glyph_prepare ran: pipe is what it will be */
    bool enabled;

    SDL_GPUTexture *tex;
    uint32_t tex_side; /* the side of tex (0: none) */
    uint32_t side;     /* the side the cells are packed in; the next flush grows tex to it */
    uint32_t max_side;
    uint32_t want_max_side; /* embi_glyph_set_limits, applied at the next reset */
    uint32_t reset_frames;

    EMBI_VEC(embi_glyph_cell) cells;
    embi_hashmap index; /* hash of (key, scale) -> cell index */
    EMBI_VEC(embi_glyph_shelf) shelves;
    uint32_t shelf_y; /* the first row below every shelf */
    EMBI_VEC(embi_glyph_cell_rec) pending;

    SDL_GPUBuffer *buf; /* the records of a flush, read by both stages */
    uint32_t buf_cap;   /* records */
    SDL_GPUTransferBuffer *tb;
    uint32_t tb_cap; /* records */

    uint64_t frame;
    uint64_t generation;
    uint64_t last_reset;
    bool reset_once; /* a reset for pressure happened (last_reset is its frame) */
    bool want_reset;
    int fault;
    embi_glyph_stats st;
};

/* ------------------------------------------------------------------ pipeline */

static SDL_GPUTextureFormat embi_glyph_format(SDL_GPUDevice *dev)
{
    const SDL_GPUTextureUsageFlags use = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;
    if (SDL_GPUTextureSupportsFormat(dev, SDL_GPU_TEXTUREFORMAT_R8_UNORM, SDL_GPU_TEXTURETYPE_2D_ARRAY, use)) {
        return SDL_GPU_TEXTUREFORMAT_R8_UNORM;
    }
    return SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM; /* coverage in every channel; the shaders read red */
}

static int SDLCALL embi_glyph_warm_main(void *arg)
{
    embi_glyph_cache *c = arg;
    c->pipe = embi_gpu_make_graphics(c->gpu, &embi_shader_glyph, c->fmt);
    return 0;
}

embi_glyph_cache *embi_glyph_create(embi_gpu *g)
{
    if (g == nullptr) {
        return nullptr;
    }
    embi_glyph_cache *c = embi_calloc(1, sizeof *c);
    c->gpu = g;
    c->dev = embi_gpu_device(g);
    c->fmt = embi_glyph_format(c->dev);
    const char *off = SDL_getenv("EMBER_NO_GLYPH_CACHE");
    c->enabled = !(off != nullptr && off[0] != '\0' && off[0] != '0');
    c->max_side = EMBI_GLYPH_MAX_SIDE;
    c->want_max_side = EMBI_GLYPH_MAX_SIDE;
    c->reset_frames = EMBI_GLYPH_RESET_FRAMES;
    c->side = EMBI_GLYPH_MIN_SIDE;
    return c;
}

void embi_glyph_warm(embi_glyph_cache *c)
{
    if (c == nullptr || c->prepared || c->warm != nullptr || !c->enabled) {
        return;
    }
    c->warm = SDL_CreateThread(embi_glyph_warm_main, "ember-gpu-glyph", c);
    /* No thread: embi_glyph_prepare makes the pipeline when it is first needed. */
}

bool embi_glyph_prepare(embi_glyph_cache *c)
{
    if (c == nullptr || !c->enabled) {
        return false;
    }
    if (!c->prepared) {
        if (c->warm != nullptr) {
            SDL_WaitThread(c->warm, nullptr);
            c->warm = nullptr;
        } else {
            (void)embi_glyph_warm_main(c);
        }
        c->prepared = true;
        if (c->pipe == nullptr) {
            embi_log_error("render: the glyph cache pipeline could not be made; text is drawn without the cache");
        }
    }
    return c->pipe != nullptr;
}

void embi_glyph_destroy(embi_glyph_cache *c)
{
    if (c == nullptr) {
        return;
    }
    if (c->warm != nullptr) {
        SDL_WaitThread(c->warm, nullptr);
    }
    if (c->pipe != nullptr) {
        SDL_ReleaseGPUGraphicsPipeline(c->dev, c->pipe);
    }
    if (c->tex != nullptr) {
        SDL_ReleaseGPUTexture(c->dev, c->tex);
    }
    if (c->buf != nullptr) {
        SDL_ReleaseGPUBuffer(c->dev, c->buf);
    }
    if (c->tb != nullptr) {
        SDL_ReleaseGPUTransferBuffer(c->dev, c->tb);
    }
    embi_vec_free(&c->cells);
    embi_hashmap_free(&c->index);
    embi_vec_free(&c->shelves);
    embi_vec_free(&c->pending);
    embi_free(c, sizeof *c);
}

/* ------------------------------------------------------------------ cells */

/* Drops every cell. A new generation starts when there was one to drop (with none, nothing can name a cell). */
static void embi_glyph_drop(embi_glyph_cache *c)
{
    if (c->cells.len > 0) {
        c->generation++;
    }
    embi_vec_clear(&c->cells);
    embi_hashmap_clear(&c->index);
    embi_vec_clear(&c->shelves);
    embi_vec_clear(&c->pending);
    c->shelf_y = 0;
    c->max_side = c->want_max_side;
    /* Packing starts again in what the texture holds (it never shrinks), within the limit. */
    uint32_t side = c->tex_side != 0 ? c->tex_side : EMBI_GLYPH_MIN_SIDE;
    c->side = side < c->max_side ? side : c->max_side;
    c->want_reset = false;
}

void embi_glyph_reset(embi_glyph_cache *c)
{
    if (c == nullptr) {
        return;
    }
    if (c->cells.len > 0) {
        c->st.drops++;
    }
    embi_glyph_drop(c);
}

uint64_t embi_glyph_generation(const embi_glyph_cache *c)
{
    return c != nullptr ? c->generation : 0;
}

void embi_glyph_set_enabled(embi_glyph_cache *c, bool on)
{
    if (c != nullptr && c->enabled != on) {
        embi_glyph_reset(c);
        c->enabled = on;
    }
}

void embi_glyph_set_limits(embi_glyph_cache *c, uint32_t max_side, uint32_t reset_frames)
{
    if (c == nullptr) {
        return;
    }
    uint32_t s = max_side != 0 ? max_side : EMBI_GLYPH_MAX_SIDE;
    s = s < EMBI_GLYPH_MIN_SIDE / 8u ? EMBI_GLYPH_MIN_SIDE / 8u : s > EMBI_GLYPH_MAX_SIDE ? EMBI_GLYPH_MAX_SIDE : s;
    c->want_max_side = s;
    c->reset_frames = reset_frames != 0 ? reset_frames : EMBI_GLYPH_RESET_FRAMES;
}

bool embi_glyph_begin_frame(embi_glyph_cache *c)
{
    if (c == nullptr) {
        return false;
    }
    c->frame++;
    if (c->pending.len > 0) {
        /* A frame ended without its flush: the blobs its cells name were current in that frame only (the slug cache may
         * evict them and reuse their bytes from now on), so the cells cannot be rendered later. */
        embi_glyph_reset(c);
        return true;
    }
    if (!c->want_reset || (c->reset_once && c->frame - c->last_reset < c->reset_frames)) {
        return false;
    }
    const uint64_t gen = c->generation;
    embi_glyph_drop(c);
    c->reset_once = true;
    c->last_reset = c->frame;
    c->st.resets++;
    return c->generation != gen;
}

static uint32_t embi_f32_bits(float x)
{
    uint32_t u;
    SDL_memcpy(&u, &x, sizeof u);
    return u;
}

typedef struct embi_glyph_at {
    int32_t ix, iy;
    double fx; /* the offset along x within px ix, 0 to 1 */
    uint64_t hash;
} embi_glyph_at;

/* Where the glyph of q falls on the device grid, and the hash of its cell. False when the cache does not take it. */
static bool embi_glyph_locate(const embi_glyph_req *q, embi_glyph_at *at)
{
    if (!(SDL_fabsf(q->sx) > 1e-6f) || !(SDL_fabsf(q->sy) > 1e-6f) || !(SDL_fabsf(q->sx) < 1e6f) ||
        !(SDL_fabsf(q->sy) < 1e6f)) {
        return false;
    }
    if (!(q->ox > -1.0e9 && q->ox < 1.0e9) || !(q->oy > -1.0e9 && q->oy < 1.0e9)) {
        return false; /* also NaN */
    }
    const double wy = SDL_floor(q->oy + 0.5);
    if (SDL_fabs(q->oy - wy) > EMBI_GLYPH_Y_TOL) {
        return false;
    }
    const double wx = SDL_floor(q->ox);
    at->ix = (int32_t)wx;
    at->iy = (int32_t)wy;
    at->fx = q->ox - wx;
    const uint64_t scale = ((uint64_t)embi_f32_bits(q->sx) << 32) | embi_f32_bits(q->sy);
    at->hash = embi_hash64(q->key ^ embi_hash64(scale));
    return true;
}

static void embi_glyph_place_of(const embi_glyph_cell *cl, const embi_glyph_at *at, embi_glyph_place *place)
{
    place->rect[0] = (float)(at->ix + cl->cx0);
    place->rect[1] = (float)(at->iy + cl->cy0);
    place->rect[2] = (float)cl->w;
    place->rect[3] = (float)cl->h;
    place->texel[0] = (float)cl->ax;
    place->texel[1] = (float)cl->ay;
    /* Below 1 as a float too (the draw reads the cell at the offset, and the cell ends a sample past offset 1). */
    const float off = (float)at->fx;
    place->offset = off < 1.0f ? off : 0x1.fffffep-1f;
    place->span[0] = cl->span[0];
    place->span[1] = cl->span[1];
}

embi_glyph_found embi_glyph_find(embi_glyph_cache *c, const embi_glyph_req *q, embi_glyph_place *place)
{
    embi_glyph_at at;
    if (c == nullptr || q == nullptr || place == nullptr || !c->enabled || !embi_glyph_locate(q, &at)) {
        if (c != nullptr) {
            c->st.refused++;
        }
        return EMBI_GLYPH_NO;
    }
    uint64_t v = 0;
    if (!embi_hashmap_get(&c->index, at.hash, &v)) {
        return EMBI_GLYPH_MISS;
    }
    const embi_glyph_cell *cl = &c->cells.data[v];
    if (cl->key != q->key || cl->sx != q->sx || cl->sy != q->sy) {
        c->st.refused++; /* another glyph has this hash: this one stays on Slug */
        return EMBI_GLYPH_NO;
    }
    embi_glyph_place_of(cl, &at, place);
    c->st.hits++;
    return EMBI_GLYPH_HIT;
}

/* A place for a w x h cell in the shelves of an atlas of side s. */
static bool embi_glyph_pack_in(embi_glyph_cache *c, uint32_t w, uint32_t h, uint32_t s, uint32_t *x, uint32_t *y)
{
    for (uint32_t i = 0; i < c->shelves.len; i++) {
        embi_glyph_shelf *sh = &c->shelves.data[i];
        if (sh->h >= h && sh->h <= h + h / 4u + 2u && sh->x + w <= s) {
            *x = sh->x;
            *y = sh->y;
            sh->x += w;
            return true;
        }
    }
    const uint32_t hs = (h + 3u) & ~3u; /* shelf heights in steps of 4, so near sizes share */
    if (c->shelf_y + hs > s || w > s) {
        return false;
    }
    const embi_glyph_shelf sh = {.y = c->shelf_y, .h = hs, .x = w};
    embi_vec_push(&c->shelves, sh);
    c->shelf_y += hs;
    *x = 0;
    *y = sh.y;
    return true;
}

bool embi_glyph_add(embi_glyph_cache *c, const embi_glyph_req *q, const embi_slug_entry *ent, embi_glyph_place *place)
{
    embi_glyph_at at;
    if (c == nullptr || q == nullptr || ent == nullptr || place == nullptr || !c->enabled ||
        !embi_glyph_locate(q, &at)) {
        if (c != nullptr) {
            c->st.refused++;
        }
        return false;
    }
    /* The em box in device px, relative to the whole px of the origin, at offset 0 along x. */
    const double n = (double)EMBI_GLYPH_SUBPX;
    const double xa = (double)q->sx * ent->box[0];
    const double xb = (double)q->sx * ent->box[2];
    const double ya = (double)q->sy * ent->box[1];
    const double yb = (double)q->sy * ent->box[3];
    const double lx = xa < xb ? xa : xb;
    const double hx = xa < xb ? xb : xa;
    const double ly = ya < yb ? ya : yb;
    const double hy = ya < yb ? yb : ya;
    if (!(hx - lx < (double)EMBI_GLYPH_MAX_CELL) || !(hy - ly < (double)EMBI_GLYPH_MAX_CELL)) {
        c->st.refused++;
        return false;
    }
    /* Every px whose center is within half a px of the box, at any offset along x below a px, and an empty px on each
     * side. */
    const int32_t x0 = (int32_t)SDL_floor(lx - 1.0) - 1;
    const int32_t x1 = (int32_t)SDL_ceil(hx) + 3;
    const int32_t y0 = (int32_t)SDL_floor(ly - 1.0) - 1;
    const int32_t y1 = (int32_t)SDL_ceil(hy) + 2;
    const uint32_t w = (uint32_t)(x1 - x0);
    const uint32_t h = (uint32_t)(y1 - y0);
    const uint32_t tw = w * EMBI_GLYPH_SUBPX + 2u;
    if (w > EMBI_GLYPH_MAX_CELL || h > EMBI_GLYPH_MAX_CELL || tw > c->max_side || h > c->max_side) {
        c->st.refused++;
        return false;
    }
    uint32_t ax = 0;
    uint32_t ay = 0;
    while (!embi_glyph_pack_in(c, tw, h, c->side, &ax, &ay)) {
        if (c->side >= c->max_side) {
            c->want_reset = true;
            c->st.refused++;
            c->st.full++;
            return false;
        }
        /* The shelves widen with it; the next flush grows the texture. */
        c->side = c->side * 2u < c->max_side ? c->side * 2u : c->max_side;
    }
    /* Sample j of a row is the pixel centered at x0 - 0.5 + j / n (below), and Slug draws the centers from lx - 0.5 to
     * hx + 0.5. */
    const embi_glyph_cell cl = {
        .key = q->key,
        .sx = q->sx,
        .sy = q->sy,
        .span = {(float)((lx - (double)x0) * n), (float)((hx - (double)x0 + 1.0) * n)},
        .ax = (uint16_t)ax,
        .ay = (uint16_t)ay,
        .cx0 = (int16_t)x0,
        .cy0 = (int16_t)y0,
        .w = (uint8_t)w,
        .h = (uint8_t)h,
    };
    embi_hashmap_put(&c->index, at.hash, c->cells.len);
    embi_vec_push(&c->cells, cl);
    /* The cell's texel (j, v) is the pixel centered at (x0 - 0.5 + j / n, y0 + v + 0.5) relative to the origin's whole
     * px, at em ((x0 - 0.5 + j / n) / sx, (y0 + v + 0.5) / sy). In atlas texels its center is (ax + j + 0.5,
     * ay + v + 0.5). */
    embi_glyph_cell_rec rec = {0};
    rec.dst[0] = (float)ax;
    rec.dst[1] = (float)ay;
    rec.dst[2] = (float)tw;
    rec.dst[3] = (float)h;
    rec.map[0] = (float)((double)ax + 0.5 - n * ((double)x0 - 0.5));
    rec.map[1] = (float)((double)ay - (double)y0);
    rec.map[2] = (float)(n * (double)q->sx);
    rec.map[3] = q->sy;
    for (int i = 0; i < 4; i++) {
        rec.box[i] = ent->box[i];
    }
    rec.words[0] = ent->offset;
    rec.words[1] = ent->nh | (ent->nv << 5);
    embi_vec_push(&c->pending, rec);
    c->st.adds++;
    embi_glyph_place_of(&c->cells.data[c->cells.len - 1u], &at, place);
    return true;
}

/* ------------------------------------------------------------------ flush */

/* The atlas texture at the packing side, the old contents copied in by cp (opened on demand into *cp). */
static bool embi_glyph_tex_ensure(embi_glyph_cache *c, SDL_GPUCommandBuffer *cmd, SDL_GPUCopyPass **cp)
{
    if (c->tex != nullptr && c->tex_side >= c->side) {
        return true;
    }
    SDL_GPUTexture *t = nullptr;
    if (c->fault != 1) {
        t = SDL_CreateGPUTexture(c->dev, &(SDL_GPUTextureCreateInfo){
                                             .type = SDL_GPU_TEXTURETYPE_2D_ARRAY,
                                             .format = c->fmt,
                                             .usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET,
                                             .width = c->side,
                                             .height = c->side,
                                             .layer_count_or_depth = 1,
                                             .num_levels = 1,
                                             .sample_count = SDL_GPU_SAMPLECOUNT_1,
                                         });
    }
    if (t == nullptr) {
        return false;
    }
    if (c->tex != nullptr) {
        if (*cp == nullptr) {
            *cp = embi_gpu_begin_copy_pass(cmd);
        }
        if (*cp == nullptr) {
            SDL_ReleaseGPUTexture(c->dev, t);
            return false;
        }
        const SDL_GPUTextureLocation src = {.texture = c->tex};
        const SDL_GPUTextureLocation dst = {.texture = t};
        SDL_CopyGPUTextureToTexture(*cp, &src, &dst, c->tex_side, c->tex_side, 1, false);
        SDL_ReleaseGPUTexture(c->dev, c->tex); /* SDL keeps it until the copy is done */
        c->st.growths++;
    }
    c->tex = t;
    c->tex_side = c->side;
    return true;
}

/* The record buffer and its transfer buffer, for n records. */
static bool embi_glyph_bufs_ensure(embi_glyph_cache *c, uint32_t n)
{
    if (c->fault == 2) {
        return false;
    }
    uint32_t want = 64u;
    while (want < n) {
        want *= 2u;
    }
    if (c->buf == nullptr || c->buf_cap < n) {
        SDL_GPUBuffer *b = SDL_CreateGPUBuffer(
            c->dev, &(SDL_GPUBufferCreateInfo){.usage = SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ,
                                               .size = want * (uint32_t)sizeof(embi_glyph_cell_rec)});
        if (b == nullptr) {
            return false;
        }
        if (c->buf != nullptr) {
            SDL_ReleaseGPUBuffer(c->dev, c->buf);
        }
        c->buf = b;
        c->buf_cap = want;
    }
    if (c->tb == nullptr || c->tb_cap < n) {
        SDL_GPUTransferBuffer *t = SDL_CreateGPUTransferBuffer(
            c->dev, &(SDL_GPUTransferBufferCreateInfo){.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD,
                                                       .size = want * (uint32_t)sizeof(embi_glyph_cell_rec)});
        if (t == nullptr) {
            return false;
        }
        if (c->tb != nullptr) {
            SDL_ReleaseGPUTransferBuffer(c->dev, c->tb);
        }
        c->tb = t;
        c->tb_cap = want;
    }
    return true;
}

static bool embi_glyph_flush_do(embi_glyph_cache *c, embi_rec *rec, SDL_GPUBuffer *slug_buf)
{
    const uint32_t n = c->pending.len;
    if (n == 0 && (c->tex == nullptr || c->tex_side >= c->side)) {
        return true;
    }
    /* The cell pass writes three view descriptors (its storage buffers); an owned recording moves to a new command buffer
     * first when this one is full. */
    (void)embi_rec_reserve(rec, 0, 3);
    SDL_GPUCommandBuffer *cmd = embi_rec_cmd(rec);
    if (cmd == nullptr || (n > 0 && (slug_buf == nullptr || c->pipe == nullptr))) {
        return false;
    }
    SDL_GPUCopyPass *cp = nullptr;
    if (!embi_glyph_tex_ensure(c, cmd, &cp)) {
        if (cp != nullptr) {
            SDL_EndGPUCopyPass(cp);
        }
        return false;
    }
    if (n == 0) {
        if (cp != nullptr) {
            SDL_EndGPUCopyPass(cp);
        }
        return true;
    }
    if (!embi_glyph_bufs_ensure(c, n)) {
        if (cp != nullptr) {
            SDL_EndGPUCopyPass(cp);
        }
        return false;
    }
    embi_glyph_cell_rec *m = SDL_MapGPUTransferBuffer(c->dev, c->tb, true);
    if (m == nullptr) {
        if (cp != nullptr) {
            SDL_EndGPUCopyPass(cp);
        }
        return false;
    }
    const uint32_t side = embi_f32_bits((float)c->tex_side);
    for (uint32_t i = 0; i < n; i++) {
        m[i] = c->pending.data[i];
        m[i].words[2] = side;
        m[i].words[3] = side;
    }
    SDL_UnmapGPUTransferBuffer(c->dev, c->tb);
    const uint32_t bytes = n * (uint32_t)sizeof(embi_glyph_cell_rec);
    embi_gpu_count_upload(bytes);
    if (cp == nullptr) {
        cp = embi_gpu_begin_copy_pass(cmd);
    }
    if (cp == nullptr) {
        return false;
    }
    const SDL_GPUTransferBufferLocation src = {.transfer_buffer = c->tb, .offset = 0};
    const SDL_GPUBufferRegion dst = {.buffer = c->buf, .offset = 0, .size = bytes};
    SDL_UploadToGPUBuffer(cp, &src, &dst, false);
    SDL_EndGPUCopyPass(cp);

    const SDL_GPUColorTargetInfo ct = {
        .texture = c->tex,
        .load_op = SDL_GPU_LOADOP_LOAD,
        .store_op = SDL_GPU_STOREOP_STORE,
    };
    SDL_GPURenderPass *pass = c->fault == 3 ? nullptr : embi_rec_begin_render_pass(rec, &ct, 1, nullptr);
    if (pass == nullptr) {
        return false;
    }
    embi_rec_bind_pipeline(rec, pass, c->pipe, 0, 1, 2);
    embi_rec_bind_vertex_buffers(rec, pass, &c->buf, 1);
    SDL_GPUBuffer *fs[2] = {c->buf, slug_buf};
    embi_rec_bind_fragment_buffers(rec, pass, fs, 2);
    embi_rec_draw(rec, pass, 6, n, 0, 0);
    embi_rec_end_render_pass(rec, pass);
    c->st.rendered = n;
    embi_vec_clear(&c->pending);
    return true;
}

bool embi_glyph_flush_rec(embi_glyph_cache *c, embi_rec *rec, SDL_GPUBuffer *slug_buf)
{
    if (c == nullptr) {
        return true;
    }
    c->st.rendered = 0;
    const bool ok = embi_glyph_flush_do(c, rec, slug_buf);
    c->fault = 0;
    if (!ok) {
        embi_log_error("render: the glyph cache could not render its cells; they are dropped");
        embi_glyph_reset(c);
    }
    return ok;
}

bool embi_glyph_flush(embi_glyph_cache *c, SDL_GPUCommandBuffer *cmd, SDL_GPUBuffer *slug_buf)
{
    if (c == nullptr) {
        return true;
    }
    embi_rec rec;
    embi_rec_host(&rec, c->dev, cmd);
    return embi_glyph_flush_rec(c, &rec, slug_buf);
}

SDL_GPUTexture *embi_glyph_texture(const embi_glyph_cache *c)
{
    return c != nullptr ? c->tex : nullptr;
}

embi_glyph_stats embi_glyph_get_stats(const embi_glyph_cache *c)
{
    embi_glyph_stats s = {0};
    if (c != nullptr) {
        s = c->st;
        s.cells = c->cells.len;
        s.side = c->cells.len > 0 ? c->side : 0;
        s.pending = c->pending.len;
    }
    return s;
}

void embi_glyph_fault_next_flush(embi_glyph_cache *c, int step)
{
    if (c != nullptr) {
        c->fault = step;
    }
}
