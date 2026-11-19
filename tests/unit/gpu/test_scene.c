#include "emb_render_test.h"

#include "render_check.h"

#include "base/base.h"
#include "gpu/atlas.h"
#include "gpu/scene.h"
#include "gpu/slug.h"

/* The retained scene (gpu/scene.h): the range allocator against a model, content-defined chunking, slug pinning, and
 * scene frames against plain frames on the GPU (the same pixels; a repeated frame records and uploads nothing). */

/* ------------------------------------------------------------------ range allocator */

static uint32_t rnd(uint64_t *s)
{
    *s = *s * 6364136223846793005ull + 1442695040888963407ull;
    return (uint32_t)(*s >> 33);
}

EMB_TEST(ralloc_random_against_model)
{
    enum { SPACE = 4096, LIVE_MAX = 200 };
    uint8_t *used = SDL_calloc(SPACE, 1);
    EMB_REQUIRE(used != nullptr);
    embi_range live[LIVE_MAX];
    uint32_t nlive = 0;
    embi_ralloc a;
    embi_ralloc_init(&a, 1);
    uint64_t seed = 12345;
    uint32_t model_live = 0;
    for (uint32_t step = 0; step < 20000; step++) {
        const bool do_alloc = nlive == 0 || (nlive < LIVE_MAX && (rnd(&seed) % 3u) != 0);
        if (do_alloc) {
            const uint32_t n = 1u + rnd(&seed) % 24u;
            uint32_t off = 0;
            EMB_REQUIRE(embi_ralloc_alloc(&a, n, &off));
            EMB_REQUIRE(off >= 1 && off + n <= SPACE);
            for (uint32_t k = off; k < off + n; k++) {
                EMB_CHECK(used[k] == 0); /* never overlaps a live range */
                used[k] = 1;
            }
            live[nlive++] = (embi_range){off, n};
            model_live += n;
        } else {
            const uint32_t i = rnd(&seed) % nlive;
            const embi_range r = live[i];
            embi_ralloc_free(&a, r.off, r.n);
            for (uint32_t k = r.off; k < r.off + r.n; k++) {
                used[k] = 0;
            }
            live[i] = live[--nlive];
            model_live -= r.n;
        }
        EMB_CHECK_EQ_INT(a.live, model_live);
        /* The free list is sorted, coalesced, below the mark, and holds only unused elements. */
        for (uint32_t i = 0; i < a.free.len; i++) {
            const embi_range *f = &a.free.data[i];
            EMB_CHECK(f->n > 0 && f->off + f->n <= a.hwm);
            if (i > 0) {
                EMB_CHECK(a.free.data[i - 1].off + a.free.data[i - 1].n < f->off);
            }
            for (uint32_t k = f->off; k < f->off + f->n; k += 7) {
                EMB_CHECK(used[k] == 0);
            }
        }
        /* The element just below the mark is in use (a free range at the top lowers the mark). */
        if (a.hwm > 1) {
            EMB_CHECK(used[a.hwm - 1] == 1);
        }
    }
    while (nlive > 0) {
        nlive--;
        embi_ralloc_free(&a, live[nlive].off, live[nlive].n);
    }
    EMB_CHECK_EQ_INT(a.live, 0);
    EMB_CHECK_EQ_INT(a.hwm, 1);
    EMB_CHECK_EQ_INT(a.free.len, 0);
    embi_ralloc_release(&a);
    SDL_free(used);
}

EMB_TEST(ralloc_reuses_first_fit_and_zero_size)
{
    embi_ralloc a;
    embi_ralloc_init(&a, 0);
    uint32_t x = 0, y = 0, z = 0, w = 0;
    EMB_REQUIRE(embi_ralloc_alloc(&a, 10, &x));
    EMB_REQUIRE(embi_ralloc_alloc(&a, 10, &y));
    EMB_REQUIRE(embi_ralloc_alloc(&a, 10, &z));
    embi_ralloc_free(&a, y, 10);
    EMB_REQUIRE(embi_ralloc_alloc(&a, 4, &w));
    EMB_CHECK_EQ_INT(w, y); /* the hole is reused */
    EMB_CHECK_EQ_INT(a.hwm, 30);
    uint32_t e = 99;
    EMB_CHECK(embi_ralloc_alloc(&a, 0, &e));
    EMB_CHECK_EQ_INT(e, 0);
    embi_ralloc_release(&a);
}

/* ------------------------------------------------------------------ chunking */

static uint32_t keys_of(const uint64_t *h, uint32_t n, uint64_t *keys, uint32_t *ends)
{
    const uint32_t nk = embi_scene_cut(h, n, ends);
    uint32_t start = 0;
    for (uint32_t k = 0; k < nk; k++) {
        keys[k] = embi_scene_chunk_key(h + start, ends[k] - start, 0);
        start = ends[k];
    }
    return nk;
}

/* Keys of b that a does not have. */
static uint32_t new_keys(const uint64_t *a, uint32_t na, const uint64_t *b, uint32_t nb)
{
    uint32_t n = 0;
    for (uint32_t j = 0; j < nb; j++) {
        bool found = false;
        for (uint32_t i = 0; i < na && !found; i++) {
            found = a[i] == b[j];
        }
        n += found ? 0u : 1u;
    }
    return n;
}

EMB_TEST(cut_is_content_defined)
{
    enum { N = 2000 };
    uint64_t *h = SDL_malloc((N + 1) * sizeof *h);
    uint64_t *h2 = SDL_malloc((N + 1) * sizeof *h2);
    uint64_t *k1 = SDL_malloc((N + 1) * sizeof *k1);
    uint64_t *k2 = SDL_malloc((N + 1) * sizeof *k2);
    uint32_t *ends = SDL_malloc((N + 1) * sizeof *ends);
    EMB_REQUIRE(h && h2 && k1 && k2 && ends);
    for (uint32_t i = 0; i < N; i++) {
        h[i] = embi_hash64(i + 1);
    }
    const uint32_t n1 = keys_of(h, N, k1, ends);
    /* About 2000 / 32 chunks, none longer than the cap. */
    EMB_CHECK(n1 > 30 && n1 < 130);
    uint32_t start = 0;
    for (uint32_t k = 0; k < n1; k++) {
        EMB_CHECK(ends[k] - start <= EMBI_SCENE_CHUNK_MAX);
        start = ends[k];
    }
    EMB_CHECK_EQ_INT(ends[n1 - 1], N);

    /* An item inserted in the middle changes at most 2 keys. */
    for (uint32_t at = 900; at < 1100; at += 37) {
        SDL_memcpy(h2, h, at * sizeof *h);
        h2[at] = embi_hash64(0xABCDEFull + at);
        SDL_memcpy(h2 + at + 1, h + at, (N - at) * sizeof *h);
        const uint32_t n2 = keys_of(h2, N + 1, k2, ends);
        EMB_CHECK(new_keys(k1, n1, k2, n2) <= 2u);
        EMB_CHECK(new_keys(k2, n2, k1, n1) <= 2u);
    }
    /* One item changed (neither its old nor its new hash a cut point) changes exactly 1 key. */
    const uint64_t mask = (1u << EMBI_SCENE_CUT_BITS) - 1u;
    uint32_t tried = 0;
    for (uint32_t at = 100; at < 1900 && tried < 20; at += 89) {
        if ((h[at] & mask) == 0) {
            continue;
        }
        SDL_memcpy(h2, h, N * sizeof *h);
        uint64_t nh = embi_hash64(0x5150ull + at);
        while ((nh & mask) == 0) {
            nh = embi_hash64(nh);
        }
        h2[at] = nh;
        const uint32_t n2 = keys_of(h2, N, k2, ends);
        EMB_CHECK_EQ_INT(n2, n1);
        EMB_CHECK_EQ_INT(new_keys(k1, n1, k2, n2), 1);
        tried++;
    }
    EMB_CHECK(tried > 10);
    SDL_free(h);
    SDL_free(h2);
    SDL_free(k1);
    SDL_free(k2);
    SDL_free(ends);
}

/* ------------------------------------------------------------------ slug pinning */

static void square(embi_qcurve c[4], float x0, float y0, float x1, float y1)
{
    const float xs[5] = {x0, x1, x1, x0, x0};
    const float ys[5] = {y0, y0, y1, y1, y0};
    for (int i = 0; i < 4; i++) {
        c[i] = (embi_qcurve){xs[i], ys[i], (xs[i] + xs[i + 1]) * 0.5f, (ys[i] + ys[i + 1]) * 0.5f, xs[i + 1], ys[i + 1]};
    }
}

/* A blob of n squares (n * 4 curves), different for every key. */
static bool get_blob(embi_slug *s, uint64_t key, uint32_t n, embi_slug_entry *out)
{
    embi_qcurve *c = SDL_malloc((size_t)n * 4u * sizeof *c);
    for (uint32_t i = 0; i < n; i++) {
        const float x = (float)(i % 32u) * 2.0f + (float)(key % 7u) * 0.01f;
        const float y = (float)(i / 32u) * 2.0f;
        square(c + i * 4u, x, y, x + 1.0f, y + 1.0f);
    }
    const bool ok = embi_slug_get(s, key, c, n * 4u, out);
    SDL_free(c);
    return ok;
}

EMB_TEST(slug_pinned_blob_survives_eviction_pressure)
{
    embi_gpu *g = embi_gpu_create(nullptr, false);
    if (g == nullptr) {
        EMB_SKIP("no GPU device");
    }
    embi_slug *s = embi_slug_create(embi_gpu_device(g));
    EMB_REQUIRE(s != nullptr);
    embi_slug_begin_frame(s);
    embi_slug_entry pinned;
    EMB_REQUIRE(get_blob(s, 1, 64, &pinned));
    embi_slug_pin(s, pinned.id);
    EMB_CHECK_EQ_INT(embi_slug_pinned(s), 1);
    /* Many frames of other blobs, well past the soft cap: the oldest unpinned ones are evicted, never the pinned one, and no
     * new blob lands on its bytes. */
    uint64_t key = 100;
    const uint32_t lo = pinned.offset;
    for (uint32_t f = 0; f < 400; f++) {
        embi_slug_begin_frame(s);
        for (uint32_t k = 0; k < 10; k++) {
            embi_slug_entry e;
            if (get_blob(s, key++, 64, &e)) {
                EMB_CHECK(e.offset + 16u <= lo || e.offset >= lo + 16u);
            }
        }
    }
    const embi_slug_stats st = embi_slug_get_stats(s);
    EMB_CHECK(st.evictions > 0);
    EMB_CHECK(embi_slug_has(s, 1));
    embi_slug_entry again;
    EMB_CHECK(embi_slug_get(s, 1, nullptr, 0, &again));
    EMB_CHECK_EQ_INT(again.offset, pinned.offset);
    /* Dropped while pinned: out of the index at once, the range kept until the unpin. */
    embi_slug_drop(s, 1);
    EMB_CHECK(!embi_slug_has(s, 1));
    EMB_CHECK_EQ_INT(embi_slug_pinned(s), 1);
    embi_slug_unpin(s, pinned.id);
    EMB_CHECK_EQ_INT(embi_slug_pinned(s), 0);
    embi_slug_destroy(s);
    embi_gpu_destroy(g);
}

/* Unpinned, the same blob ages out like any other (the check above is not vacuous). */
EMB_TEST(slug_unpinned_blob_is_evicted)
{
    embi_gpu *g = embi_gpu_create(nullptr, false);
    if (g == nullptr) {
        EMB_SKIP("no GPU device");
    }
    embi_slug *s = embi_slug_create(embi_gpu_device(g));
    EMB_REQUIRE(s != nullptr);
    embi_slug_begin_frame(s);
    embi_slug_entry first;
    EMB_REQUIRE(get_blob(s, 1, 64, &first));
    uint64_t key = 100;
    for (uint32_t f = 0; f < 400; f++) {
        embi_slug_begin_frame(s);
        for (uint32_t k = 0; k < 10; k++) {
            embi_slug_entry e;
            (void)get_blob(s, key++, 64, &e);
        }
    }
    EMB_CHECK(!embi_slug_has(s, 1));
    embi_slug_destroy(s);
    embi_gpu_destroy(g);
}

/* ------------------------------------------------------------------ scene frames on the GPU */

typedef struct srig {
    embi_gpu *g;
    embi_renderer *r;
    embi_atlas *atlas;
    SDL_GPUDevice *dev;
    SDL_GPUTexture *tex;
    SDL_GPUTransferBuffer *tb;
    uint32_t w, h;
    embi_atlas_region img[2];
} srig;

static void fill_solid(uint8_t *px, uint32_t n, uint32_t rgba)
{
    for (uint32_t i = 0; i < n; i++) {
        SDL_memcpy(px + (size_t)i * 4u, &rgba, 4);
    }
}

static bool srig_open(srig *rg, uint32_t w, uint32_t h)
{
    SDL_memset(rg, 0, sizeof *rg);
    rg->w = w;
    rg->h = h;
    rg->g = embi_gpu_create(nullptr, false);
    if (rg->g == nullptr) {
        return false;
    }
    rg->dev = embi_gpu_device(rg->g);
    rg->r = embi_renderer_create(rg->g, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM);
    rg->atlas = embi_atlas_create(rg->dev);
    rg->tex = SDL_CreateGPUTexture(rg->dev, &(SDL_GPUTextureCreateInfo){
                                                .type = SDL_GPU_TEXTURETYPE_2D,
                                                .format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
                                                .usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET,
                                                .width = w,
                                                .height = h,
                                                .layer_count_or_depth = 1,
                                                .num_levels = 1,
                                            });
    rg->tb = SDL_CreateGPUTransferBuffer(rg->dev, &(SDL_GPUTransferBufferCreateInfo){
                                                      .usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD,
                                                      .size = w * h * 4u,
                                                  });
    if (rg->r == nullptr || rg->atlas == nullptr || rg->tex == nullptr || rg->tb == nullptr) {
        return false;
    }
    /* Two 16 x 16 images. */
    uint8_t px[16 * 16 * 4];
    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(rg->dev);
    for (int i = 0; i < 2; i++) {
        if (!embi_atlas_alloc(rg->atlas, 16, 16, &rg->img[i])) {
            return false;
        }
        fill_solid(px, 256, i == 0 ? RGBA(255, 0, 255, 255) : RGBA(0, 200, 255, 255));
        for (int k = 0; k < 16; k++) {
            px[(k * 16 + k) * 4] = 0; /* a diagonal, so a wrong uv shows */
        }
        if (!embi_atlas_upload(rg->atlas, &rg->img[i], px, 16 * 4, cmd)) {
            return false;
        }
    }
    (void)embi_atlas_flush(rg->atlas, cmd);
    SDL_SubmitGPUCommandBuffer(cmd);
    return true;
}

static void srig_close(srig *rg)
{
    if (rg->dev != nullptr) {
        SDL_WaitForGPUIdle(rg->dev);
        if (rg->tb != nullptr) {
            SDL_ReleaseGPUTransferBuffer(rg->dev, rg->tb);
        }
        if (rg->tex != nullptr) {
            SDL_ReleaseGPUTexture(rg->dev, rg->tex);
        }
    }
    if (rg->atlas != nullptr) {
        for (int i = 0; i < 2; i++) {
            if (rg->img[i].owner != nullptr) {
                embi_atlas_free(rg->atlas, &rg->img[i]);
            }
        }
        embi_atlas_destroy(rg->atlas);
    }
    if (rg->r != nullptr) {
        embi_renderer_destroy(rg->r);
    }
    if (rg->g != nullptr) {
        embi_gpu_destroy(rg->g);
    }
    SDL_memset(rg, 0, sizeof *rg);
}

static uint8_t *srig_read(srig *rg)
{
    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(rg->dev);
    SDL_GPUCopyPass *cp = SDL_BeginGPUCopyPass(cmd);
    SDL_DownloadFromGPUTexture(cp, &(SDL_GPUTextureRegion){.texture = rg->tex, .w = rg->w, .h = rg->h, .d = 1},
                               &(SDL_GPUTextureTransferInfo){.transfer_buffer = rg->tb});
    SDL_EndGPUCopyPass(cp);
    SDL_SubmitGPUCommandBuffer(cmd);
    SDL_WaitForGPUIdle(rg->dev);
    const size_t n = (size_t)rg->w * rg->h * 4u;
    uint8_t *out = SDL_malloc(n);
    uint8_t *m = SDL_MapGPUTransferBuffer(rg->dev, rg->tb, false);
    if (out != nullptr && m != nullptr) {
        SDL_memcpy(out, m, n);
    }
    if (m != nullptr) {
        SDL_UnmapGPUTransferBuffer(rg->dev, rg->tb);
    }
    return out;
}

/* Item k of the test scene: one of fills, borders, gradients, images, glyph-like outlines, each with its own transform and
 * clip (so every chunk has records of every kind to rebase). tint changes the fill colors. */
static void scene_item(srig *rg, embi_frame *f, uint32_t k, uint32_t tint)
{
    const float x = (float)(k % 12u) * 20.0f + 2.0f;
    const float y = (float)(k / 12u) * 20.0f + 2.0f;
    const float m[6] = {1.0f, 0.0f, (k % 5u == 0) ? 0.2f : 0.0f, 1.0f, 0.5f, 0.25f};
    const uint32_t xf = embi_frame_xform(f, m);
    const float crect[4] = {x - 1.0f, y - 1.0f, 17.0f, 15.0f};
    const float cradii[4] = {3.0f, 3.0f, 3.0f, 3.0f};
    const uint32_t cl = (k % 3u == 0) ? embi_frame_clip(f, crect, cradii, xf, 0) : 0;
    const float rect[4] = {x, y, 16.0f, 16.0f};
    const float radii[4] = {(float)(k % 4u), 0.0f, 2.0f, 0.0f};
    switch (k % 5u) {
    case 0:
        embi_frame_fill(f, rect, radii, tint ^ (k * 0x1F3Du & 0xFFFFu), xf, cl);
        break;
    case 1: {
        const float widths[4] = {1.0f, 2.0f, 3.0f, 1.0f};
        const uint32_t colors[4] = {RGBA(255, 0, 0, 255), RGBA(0, 255, 0, 255), RGBA(0, 0, 255, 255), tint};
        const uint32_t styles[4] = {EMBI_BSTYLE_SOLID, EMBI_BSTYLE_DASHED, EMBI_BSTYLE_DOTTED, EMBI_BSTYLE_SOLID};
        embi_frame_border_styled(f, rect, radii, widths, colors, styles, xf, cl);
        break;
    }
    case 2: {
        const embi_stop stops[3] = {{0.0f, RGBA(255, 0, 0, 255)}, {0.5f, tint}, {1.0f, RGBA(0, 0, 255, 128)}};
        embi_frame_linear(f, rect, radii, x, y, x + 16.0f, y + 16.0f, stops, 3, false, xf, cl);
        break;
    }
    case 3: {
        const float uv[4] = {0.0f, 0.0f, 1.0f, 1.0f};
        const float sub[4] = {0.25f, 0.25f, 0.75f, 0.75f};
        embi_frame_image_ex(f, rect, radii, rg->img[k % 2u], (k % 4u == 3) ? sub : uv, 0xFFFFFFFFu, xf, cl, k % 7u == 3);
        break;
    }
    default: {
        embi_qcurve c[8];
        square(c, 0.0f, 0.0f, 10.0f, 10.0f);
        square(c + 4, 3.0f, 3.0f, 7.0f, 7.0f); /* a hole (even-odd) */
        const float to_local[6] = {1.2f, 0.0f, 0.0f, 1.2f, x + 1.0f, y + 1.0f};
        const embi_paint paint = embi_paint_solid(tint | 0xFF000000u);
        embi_frame_fill_quads(f, 0x1000u + k, c, 8, to_local, &paint, EMBI_FILL_EVENODD, xf, cl);
        break;
    }
    }
}

enum { SCENE_ITEMS = 120, CHUNK_ITEMS = 7 };
static uint64_t g_salt; /* mixed into every key of render_scene: a new salt makes every chunk new */

static uint8_t *render_plain(srig *rg, uint32_t tint)
{
    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(rg->dev);
    embi_frame *f = embi_frame_begin(rg->r, rg->w, rg->h, 1.0f);
    for (uint32_t k = 0; k < SCENE_ITEMS; k++) {
        scene_item(rg, f, k, k == 40 ? tint : RGBA(20, 160, 60, 255));
    }
    embi_frame_end(f, cmd, rg->tex, true, RGBA(250, 250, 240, 255));
    SDL_SubmitGPUCommandBuffer(cmd);
    return srig_read(rg);
}

/* The same scene as chunks of CHUNK_ITEMS items, keyed by their index and (for the chunk of item 40) the tint. Items 30..32
 * are recorded outside any chunk (volatile). */
static uint8_t *render_scene(srig *rg, uint32_t tint, uint32_t *draws)
{
    embi_scene *sc = embi_renderer_scene(rg->r);
    embi_scene_begin_frame(sc);
    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(rg->dev);
    const embi_dev_rect none = {0, 0, 0, 0};
    embi_frame *f = embi_frame_begin_scene(rg->r, rg->w, rg->h, 1.0f, false, none);
    for (uint32_t k = 0; k < SCENE_ITEMS;) {
        if (k >= 30 && k < 33) {
            scene_item(rg, f, k, RGBA(20, 160, 60, 255));
            k++;
            continue;
        }
        uint32_t end = k + CHUNK_ITEMS < SCENE_ITEMS ? k + CHUNK_ITEMS : SCENE_ITEMS;
        if (k < 30 && end > 30) {
            end = 30;
        }
        const bool has40 = k <= 40 && 40 < end;
        const uint64_t key = embi_hash64((k + 1u) ^ (g_salt << 20)) ^ (has40 ? tint : 0u);
        if (!embi_frame_chunk_use(f, key, 0)) {
            embi_frame_chunk_begin(f);
            for (uint32_t i = k; i < end; i++) {
                scene_item(rg, f, i, i == 40 ? tint : RGBA(20, 160, 60, 255));
            }
            embi_frame_chunk_end(f, key, 0, nullptr);
        }
        k = end;
    }
    embi_frame_end(f, cmd, rg->tex, true, RGBA(250, 250, 240, 255));
    *draws = embi_renderer_last_draw_calls(rg->r);
    embi_scene_end_frame(sc);
    SDL_SubmitGPUCommandBuffer(cmd);
    return srig_read(rg);
}

static uint32_t px_diff(const uint8_t *a, const uint8_t *b, uint32_t n)
{
    uint32_t bad = 0;
    for (uint32_t i = 0; i < n * 4u; i++) {
        bad += a[i] != b[i] ? 1u : 0u;
    }
    return bad;
}

EMB_TEST(scene_equals_plain_frame_and_repeats_record_nothing)
{
    srig rg;
    if (!srig_open(&rg, 256, 224)) {
        srig_close(&rg);
        EMB_SKIP("no GPU device");
    }
    const uint32_t n = rg.w * rg.h;
    const uint32_t red = RGBA(230, 20, 20, 255);
    const uint32_t blue = RGBA(20, 20, 230, 255);
    uint8_t *plain = render_plain(&rg, red);
    EMB_REQUIRE(plain != nullptr);

    uint32_t draws = 0;
    uint8_t *first = render_scene(&rg, red, &draws);
    EMB_REQUIRE(first != nullptr);
    embi_scene_stats st = embi_scene_get_stats(embi_renderer_scene(rg.r));
    EMB_CHECK_EQ_INT(px_diff(plain, first, n), 0);
    EMB_CHECK_EQ_INT(draws, 1);
    EMB_CHECK(st.prims_added >= SCENE_ITEMS - 2u); /* every item but the ones culled or empty */

    /* The same frame again: every keyed chunk is a hit. Only the volatile items are recorded, and nothing but their records
     * goes up. */
    uint8_t *second = render_scene(&rg, red, &draws);
    EMB_REQUIRE(second != nullptr);
    st = embi_scene_get_stats(embi_renderer_scene(rg.r));
    EMB_CHECK_EQ_INT(px_diff(plain, second, n), 0);
    EMB_CHECK_EQ_INT(st.added, 1);        /* the volatile chunk of items 30..32 */
    EMB_CHECK(st.prims_added <= 3u);
    EMB_CHECK(st.upload_bytes <= 3u * (sizeof(embi_prim) + sizeof(embi_xform) + sizeof(embi_clip) + sizeof(embi_border) +
                                       sizeof(embi_gradient) + 3u * sizeof(embi_stop)) +
                                     6u * 4096u); /* the volatile records, merged with their gaps at most */
    EMB_CHECK_EQ_INT(draws, 1);

    /* One item changes color: its chunk is the only one recorded again. */
    uint8_t *changed = render_scene(&rg, blue, &draws);
    EMB_REQUIRE(changed != nullptr);
    st = embi_scene_get_stats(embi_renderer_scene(rg.r));
    EMB_CHECK_EQ_INT(st.added, 2); /* that chunk and the volatile one */
    uint8_t *plain_blue = render_plain(&rg, blue);
    EMB_REQUIRE(plain_blue != nullptr);
    EMB_CHECK_EQ_INT(px_diff(plain_blue, changed, n), 0);
    EMB_CHECK(px_diff(plain, plain_blue, n) > 0);

    SDL_free(plain);
    SDL_free(first);
    SDL_free(second);
    SDL_free(changed);
    SDL_free(plain_blue);
    srig_close(&rg);
}

/* A region scene frame repaints the damage from the chunks (cleared first) and keeps the rest; the scene's buffers grow (many
 * frames of new chunks) without changing the picture. */
EMB_TEST(scene_region_and_growth)
{
    srig rg;
    if (!srig_open(&rg, 256, 224)) {
        srig_close(&rg);
        EMB_SKIP("no GPU device");
    }
    const uint32_t n = rg.w * rg.h;
    uint8_t *plain = render_plain(&rg, RGBA(230, 20, 20, 255));
    EMB_REQUIRE(plain != nullptr);
    /* Fill the scene with many distinct chunks over several frames (forcing growth), then draw the real scene. */
    embi_scene *sc = embi_renderer_scene(rg.r);
    for (uint32_t round = 0; round < 3; round++) {
        uint32_t draws = 0;
        for (uint32_t k = 0; k < 4; k++) {
            g_salt = 1 + round * 4 + k;
            uint8_t *tmp = render_scene(&rg, RGBA(1 + round * 4 + k, 2, 3, 255), &draws);
            SDL_free(tmp);
        }
    }
    /* and one frame of more chunks than the smallest buffers hold (a scene of a few hundred items fits in them) */
    {
        embi_scene_begin_frame(sc);
        SDL_GPUCommandBuffer *gcmd = SDL_AcquireGPUCommandBuffer(rg.dev);
        const embi_dev_rect none = {0, 0, 0, 0};
        embi_frame *gf = embi_frame_begin_scene(rg.r, rg.w, rg.h, 1.0f, false, none);
        EMB_REQUIRE(gf != nullptr);
        for (uint32_t copy = 0; copy < 8; copy++) {
            for (uint32_t k = 0; k < SCENE_ITEMS; k += CHUNK_ITEMS) {
                const uint32_t end = k + CHUNK_ITEMS < SCENE_ITEMS ? k + CHUNK_ITEMS : SCENE_ITEMS;
                const uint64_t key = embi_hash64(0x99000u + copy * 1000u + k);
                if (!embi_frame_chunk_use(gf, key, 0)) {
                    embi_frame_chunk_begin(gf);
                    for (uint32_t i = k; i < end; i++) {
                        scene_item(&rg, gf, i, RGBA(5 + copy, 2, 3, 255));
                    }
                    embi_frame_chunk_end(gf, key, 0, nullptr);
                }
            }
        }
        embi_frame_end(gf, gcmd, rg.tex, true, RGBA(250, 250, 240, 255));
        embi_scene_end_frame(sc);
        SDL_SubmitGPUCommandBuffer(gcmd);
        SDL_free(srig_read(&rg));
    }
    g_salt = 0;
    uint32_t draws = 0;
    uint8_t *full = render_scene(&rg, RGBA(230, 20, 20, 255), &draws);
    EMB_REQUIRE(full != nullptr);
    EMB_CHECK_EQ_INT(px_diff(plain, full, n), 0);

    /* A region frame over damage that only some chunks touch: the scene draws only those (here all of them; the caller
     * culls), and the pixels outside the damage are kept. */
    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(rg.dev);
    embi_scene_begin_frame(sc);
    const embi_dev_rect dmg = {40, 30, 60, 50};
    embi_frame *f = embi_frame_begin_scene(rg.r, rg.w, rg.h, 1.0f, true, dmg);
    EMB_REQUIRE(f != nullptr);
    for (uint32_t k = 0; k < SCENE_ITEMS; k += CHUNK_ITEMS) {
        const uint32_t end = k + CHUNK_ITEMS < SCENE_ITEMS ? k + CHUNK_ITEMS : SCENE_ITEMS;
        const uint64_t key = embi_hash64(0x77000u + k);
        if (!embi_frame_chunk_use(f, key, 0)) {
            embi_frame_chunk_begin(f);
            for (uint32_t i = k; i < end; i++) {
                scene_item(&rg, f, i, RGBA(20, 160, 60, 255));
            }
            embi_frame_chunk_end(f, key, 0, nullptr);
        }
    }
    embi_frame_end(f, cmd, rg.tex, true, RGBA(250, 250, 240, 255));
    embi_scene_end_frame(sc);
    SDL_SubmitGPUCommandBuffer(cmd);
    uint8_t *region = srig_read(&rg);
    EMB_REQUIRE(region != nullptr);
    /* Item 40 is the only one that differs (red before, green now); the damage covers it. */
    uint8_t *plain_green = render_plain(&rg, RGBA(20, 160, 60, 255));
    EMB_REQUIRE(plain_green != nullptr);
    uint32_t bad = 0;
    for (uint32_t y = 0; y < rg.h; y++) {
        for (uint32_t x = 0; x < rg.w; x++) {
            const bool in = (int32_t)x >= dmg.x && (int32_t)x < dmg.x + dmg.w && (int32_t)y >= dmg.y && (int32_t)y < dmg.y + dmg.h;
            const uint8_t *want = in ? plain_green : plain;
            bad += SDL_memcmp(region + ((size_t)y * rg.w + x) * 4u, want + ((size_t)y * rg.w + x) * 4u, 4) != 0;
        }
    }
    EMB_CHECK_EQ_INT(bad, 0);
    const embi_scene_stats st = embi_scene_get_stats(sc);
    EMB_CHECK(st.growths > 0);
    SDL_free(plain);
    SDL_free(full);
    SDL_free(region);
    SDL_free(plain_green);
    srig_close(&rg);
}

/* A region frame whose damage clear finds no room in the scene is not drawn over the old pixels: the renderer reports the
 * frame as failed, so that the caller draws it again without the scene. */
EMB_TEST(scene_without_room_for_the_damage_clear_fails_the_frame)
{
    srig rg;
    if (!srig_open(&rg, 64, 64)) {
        srig_close(&rg);
        EMB_SKIP("no GPU device");
    }
    embi_scene *sc = embi_renderer_scene(rg.r);
    EMB_REQUIRE(sc != nullptr);
    const uint64_t key = embi_hash64(0x5ca1eu);
    for (int round = 0; round < 2; round++) {
        /* Room for the chunk's 4 prims and the clear, then (the chunk kept) only for the chunk. */
        embi_scene_set_limit(sc, (round == 0 ? 5u : 4u) * (uint32_t)sizeof(embi_prim));
        SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(rg.dev);
        embi_scene_begin_frame(sc);
        embi_frame *f = embi_frame_begin_scene(rg.r, rg.w, rg.h, 1.0f, true, (embi_dev_rect){8, 8, 16, 16});
        EMB_REQUIRE(f != nullptr);
        if (!embi_frame_chunk_use(f, key, 0)) {
            embi_frame_chunk_begin(f);
            for (uint32_t i = 0; i < 4; i++) {
                const float rect[4] = {(float)(i * 10u), 4.0f, 8.0f, 8.0f};
                const float radii[4] = {0, 0, 0, 0};
                embi_frame_fill(f, rect, radii, RGBA(200, 10, 10, 255), 0, 0);
            }
            embi_frame_chunk_end(f, key, 0, nullptr);
        }
        embi_frame_end(f, cmd, rg.tex, true, RGBA(255, 255, 255, 255));
        embi_scene_end_frame(sc);
        SDL_SubmitGPUCommandBuffer(cmd);
        SDL_WaitForGPUIdle(rg.dev);
        EMB_CHECK(embi_renderer_scene_failed(rg.r) == (round == 1));
    }
    srig_close(&rg);
}

EMB_RENDER_TEST_MAIN()
