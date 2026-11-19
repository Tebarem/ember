#include "gpu/scene.h"

#include "gpu/gpu.h"

#include <SDL3/SDL_stdinc.h>

/* See scene.h. The largest a scene buffer may be is the storage-buffer range Vulkan guarantees (2^27 bytes); the per-kind
 * prim index (borders, image records, gradients) has 24 bits. */
#define EMBI_SCENE_MAX_BYTES (1u << 27)
#define EMBI_SCENE_MAX_KIND_INDEX (1u << 24)
/* The smallest GPU buffer of a kind. A growth recreates the buffer and uploads all it holds again (about half a millisecond with
 * the device's buffer creation): a page of a few hundred boxes whose chunks are recorded again in steady state (a list whose rows
 * stop being groups) must not cross the first size there. */
#define EMBI_SCENE_MIN_ELEMS 512u
/* Dirty ranges closer than this many bytes are uploaded as one (the gap goes up too, from the mirror). */
#define EMBI_SCENE_MERGE_GAP 4096u
/* Compaction: a buffer whose high-water mark is more than twice what is live, and at least this many elements. */
#define EMBI_SCENE_COMPACT_MIN 4096u

/* ------------------------------------------------------------------ range allocator */

void embi_ralloc_init(embi_ralloc *a, uint32_t base)
{
    SDL_memset(a, 0, sizeof *a);
    a->base = base;
    a->hwm = base;
}

void embi_ralloc_release(embi_ralloc *a)
{
    embi_vec_free(&a->free);
}

void embi_ralloc_reset(embi_ralloc *a)
{
    embi_vec_clear(&a->free);
    a->hwm = a->base;
    a->live = 0;
}

bool embi_ralloc_alloc(embi_ralloc *a, uint32_t n, uint32_t *off)
{
    if (n == 0) {
        *off = 0;
        return true;
    }
    for (uint32_t i = 0; i < a->free.len; i++) {
        embi_range *r = &a->free.data[i];
        if (r->n >= n) {
            *off = r->off;
            r->off += n;
            r->n -= n;
            if (r->n == 0) {
                SDL_memmove(r, r + 1, (size_t)(a->free.len - i - 1) * sizeof *r);
                a->free.len--;
            }
            a->live += n;
            return true;
        }
    }
    if (a->hwm > UINT32_MAX - n) {
        return false;
    }
    *off = a->hwm;
    a->hwm += n;
    a->live += n;
    return true;
}

void embi_ralloc_free(embi_ralloc *a, uint32_t off, uint32_t n)
{
    if (n == 0) {
        return;
    }
    a->live -= n;
    /* The insertion point: the first free range after off. */
    uint32_t i = 0;
    while (i < a->free.len && a->free.data[i].off < off) {
        i++;
    }
    const bool join_prev = i > 0 && a->free.data[i - 1].off + a->free.data[i - 1].n == off;
    const bool join_next = i < a->free.len && off + n == a->free.data[i].off;
    if (join_prev && join_next) {
        a->free.data[i - 1].n += n + a->free.data[i].n;
        SDL_memmove(&a->free.data[i], &a->free.data[i + 1], (size_t)(a->free.len - i - 1) * sizeof a->free.data[0]);
        a->free.len--;
        i--;
    } else if (join_prev) {
        a->free.data[i - 1].n += n;
        i--;
    } else if (join_next) {
        a->free.data[i].off = off;
        a->free.data[i].n += n;
    } else {
        embi_vec_reserve(&a->free, a->free.len + 1u);
        SDL_memmove(&a->free.data[i + 1], &a->free.data[i], (size_t)(a->free.len - i) * sizeof a->free.data[0]);
        a->free.data[i] = (embi_range){off, n};
        a->free.len++;
    }
    /* The range that ends at the high-water mark goes back to it. */
    const embi_range *last = &a->free.data[a->free.len - 1];
    if (last->off + last->n == a->hwm) {
        a->hwm = last->off;
        a->free.len--;
    }
}

/* ------------------------------------------------------------------ chunking */

uint32_t embi_scene_cut(const uint64_t *h, uint32_t n, uint32_t *ends)
{
    const uint64_t mask = (1ull << EMBI_SCENE_CUT_BITS) - 1u;
    uint32_t k = 0;
    uint32_t start = 0;
    for (uint32_t i = 0; i < n; i++) {
        if ((h[i] & mask) == 0 || i + 1 - start >= EMBI_SCENE_CHUNK_MAX || i + 1 == n) {
            ends[k++] = i + 1;
            start = i + 1;
        }
    }
    return k;
}

uint64_t embi_scene_chunk_key(const uint64_t *h, uint32_t n, uint64_t seed)
{
    uint64_t k = embi_hash64(seed ^ 0x6A09E667F3BCC909ull ^ n);
    for (uint32_t i = 0; i < n; i++) {
        k = embi_hash64(k ^ (h[i] + 0x9E3779B97F4A7C15ull + (k << 6) + (k >> 2)));
    }
    return k != 0 ? k : 1;
}

/* ------------------------------------------------------------------ the scene */

static const uint32_t embi_scene_elem[EMBI_SB_COUNT] = {
    sizeof(embi_prim),     sizeof(embi_xform),    sizeof(embi_clip),
    sizeof(embi_border),   sizeof(embi_gradient), sizeof(embi_stop),
};

embi_scene *embi_scene_create(embi_slug *slug)
{
    embi_scene *s = embi_calloc(1, sizeof *s);
    s->slug = slug;
    embi_hashmap_init(&s->index);
    for (int k = 0; k < EMBI_SB_COUNT; k++) {
        embi_scene_buf *b = &s->bufs[k];
        b->elem = embi_scene_elem[k];
        /* xform 0 (the identity) and clip 0 (the sentinel) are reserved. */
        embi_ralloc_init(&b->alloc, (k == EMBI_SB_XFORMS || k == EMBI_SB_CLIPS) ? 1u : 0u);
        b->cap = EMBI_SCENE_MIN_ELEMS;
        b->cpu = embi_calloc(b->cap, b->elem);
    }
    /* Clip 0 is all zeros (calloc). xform 0 starts as the unit identity, replaced by embi_scene_set_identity. */
    embi_xform id = {.m = {1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f}, .pad = {1.0f, 1.0f}};
    embi_scene_set_identity(s, &id);
    embi_vec_push(&s->bufs[EMBI_SB_CLIPS].dirty, ((embi_range){0, 1}));
    return s;
}

static void embi_scene_chunk_free(embi_scene *s, uint32_t id)
{
    embi_scene_chunk *c = &s->chunks.data[id];
    if (!c->live) {
        return;
    }
    if (c->key != 0) {
        embi_hashmap_remove_if(&s->index, c->key, id);
    }
    for (int k = 0; k < EMBI_SB_COUNT; k++) {
        embi_ralloc_free(&s->bufs[k].alloc, c->r[k].off, c->r[k].n);
        s->st.live_bytes -= (uint64_t)c->r[k].n * s->bufs[k].elem;
    }
    for (uint32_t i = 0; i < c->ntexs; i++) {
        embi_scene_tex *t = &s->texs.data[c->texs[i]];
        if (t->refs > 0 && --t->refs == 0) {
            t->ref = (embi_tex_ref){0};
            embi_vec_push(&s->free_texs, c->texs[i]);
        }
    }
    for (uint32_t i = 0; i < c->nslugs; i++) {
        embi_slug_unpin(s->slug, c->slugs[i]);
    }
    embi_free(c->runs, (size_t)c->nruns * sizeof *c->runs);
    embi_free(c->texs, (size_t)c->ntexs * sizeof *c->texs);
    embi_free(c->slugs, (size_t)c->nslugs * sizeof *c->slugs);
    SDL_memset(c, 0, sizeof *c);
    embi_vec_push(&s->free_chunks, id);
    s->st.chunks--;
}

void embi_scene_destroy(embi_scene *s, SDL_GPUDevice *dev)
{
    if (s == nullptr) {
        return;
    }
    for (uint32_t i = 0; i < s->chunks.len; i++) {
        embi_scene_chunk_free(s, i);
    }
    for (int k = 0; k < EMBI_SB_COUNT; k++) {
        embi_scene_buf *b = &s->bufs[k];
        if (b->gpu != nullptr && dev != nullptr) {
            SDL_ReleaseGPUBuffer(dev, b->gpu);
        }
        embi_free(b->cpu, (size_t)b->cap * b->elem);
        embi_ralloc_release(&b->alloc);
        embi_vec_free(&b->dirty);
    }
    embi_vec_free(&s->chunks);
    embi_vec_free(&s->free_chunks);
    embi_hashmap_free(&s->index);
    embi_vec_free(&s->texs);
    embi_vec_free(&s->free_texs);
    embi_vec_free(&s->slotmap);
    embi_vec_free(&s->scratch);
    embi_vec_free(&s->copies);
    embi_free(s, sizeof *s);
}

void embi_scene_clear(embi_scene *s)
{
    for (uint32_t i = 0; i < s->chunks.len; i++) {
        embi_scene_chunk_free(s, i);
    }
    for (int k = 0; k < EMBI_SB_COUNT; k++) {
        embi_ralloc_reset(&s->bufs[k].alloc);
        embi_vec_clear(&s->bufs[k].dirty);
    }
    /* The reserved entries keep their contents; mark them for upload in case the GPU buffers are new. */
    embi_vec_push(&s->bufs[EMBI_SB_XFORMS].dirty, ((embi_range){0, 1}));
    embi_vec_push(&s->bufs[EMBI_SB_CLIPS].dirty, ((embi_range){0, 1}));
}

void embi_scene_begin_frame(embi_scene *s)
{
    s->frame++;
    embi_scene_reset_frame_stats(s);
    bool compact = s->want_reset;
    for (int k = 0; k < EMBI_SB_COUNT && !compact; k++) {
        const embi_ralloc *a = &s->bufs[k].alloc;
        const uint32_t used = a->hwm - a->base;
        compact = used >= EMBI_SCENE_COMPACT_MIN && used > 2u * a->live;
    }
    if (compact) {
        embi_scene_clear(s);
        s->want_reset = false;
        s->st.resets++;
    }
}

void embi_scene_reset_frame_stats(embi_scene *s)
{
    s->st.hits = 0;
    s->st.added = 0;
    s->st.prims_added = 0;
}

static uint64_t embi_scene_chunk_bytes(const embi_scene *s, const embi_scene_chunk *c)
{
    uint64_t b = 0;
    for (int k = 0; k < EMBI_SB_COUNT; k++) {
        b += (uint64_t)c->r[k].n * s->bufs[k].elem;
    }
    return b;
}

void embi_scene_end_frame(embi_scene *s)
{
    uint32_t released = 0;
    for (uint32_t i = 0; i < s->chunks.len; i++) {
        const embi_scene_chunk *c = &s->chunks.data[i];
        if (c->live && (c->key == 0 || c->last_frame + EMBI_SCENE_KEEP_FRAMES <= s->frame)) {
            embi_scene_chunk_free(s, i);
            released++;
        }
    }
    /* Over the budget: the least recently used chunks this frame did not draw. */
    while (s->st.live_bytes > EMBI_SCENE_BUDGET) {
        uint32_t oldest = EMBI_SCENE_NONE;
        for (uint32_t i = 0; i < s->chunks.len; i++) {
            const embi_scene_chunk *c = &s->chunks.data[i];
            if (c->live && c->last_frame != s->frame &&
                (oldest == EMBI_SCENE_NONE || c->last_frame < s->chunks.data[oldest].last_frame)) {
                oldest = i;
            }
        }
        if (oldest == EMBI_SCENE_NONE) {
            break;
        }
        embi_scene_chunk_free(s, oldest);
        released++;
    }
    s->st.released = released;
}

uint32_t embi_scene_lookup(embi_scene *s, uint64_t key)
{
    uint64_t id = 0;
    if (key == 0 || !embi_hashmap_get(&s->index, key, &id)) {
        return EMBI_SCENE_NONE;
    }
    s->chunks.data[id].last_frame = s->frame;
    s->st.hits++;
    return (uint32_t)id;
}

void embi_scene_drop(embi_scene *s, uint32_t id)
{
    if (id < s->chunks.len) {
        embi_scene_chunk_free(s, id);
    }
}

void embi_scene_set_identity(embi_scene *s, const embi_xform *x)
{
    if (SDL_memcmp(&s->identity, x, sizeof *x) == 0) {
        return;
    }
    s->identity = *x;
    SDL_memcpy(s->bufs[EMBI_SB_XFORMS].cpu, x, sizeof *x);
    embi_vec_push(&s->bufs[EMBI_SB_XFORMS].dirty, ((embi_range){0, 1}));
}

void embi_scene_frame_start(embi_scene *s)
{
    embi_vec_clear(&s->slotmap);
}

/* Room for n elements in a kind: a range, with the mirror grown to hold it. False when the buffer would pass its cap. */
static bool embi_scene_buf_alloc(embi_scene_buf *b, uint32_t n, uint32_t max_elems, embi_range *out)
{
    uint32_t off = 0;
    if (!embi_ralloc_alloc(&b->alloc, n, &off)) {
        return false;
    }
    if (n > 0 && (uint64_t)off + n > max_elems) {
        embi_ralloc_free(&b->alloc, off, n);
        return false;
    }
    if (n > 0 && off + n > b->cap) {
        uint32_t ncap = b->cap;
        while (ncap < off + n) {
            ncap = ncap > max_elems / 2u ? max_elems : ncap * 2u;
        }
        b->cpu = embi_realloc(b->cpu, (size_t)b->cap * b->elem, (size_t)ncap * b->elem);
        SDL_memset(b->cpu + (size_t)b->cap * b->elem, 0, (size_t)(ncap - b->cap) * b->elem);
        b->cap = ncap;
    }
    *out = (embi_range){n > 0 ? off : 0, n};
    if (n > 0) {
        embi_vec_push(&b->dirty, *out);
    }
    return true;
}

/* The scene texture id of a frame's texture slot, registering the texture when it is new. */
static uint32_t embi_scene_tex_of(embi_scene *s, const embi_scene_capture *cap, uint32_t slot)
{
    if (slot >= cap->ntexs) {
        return EMBI_SCENE_NONE;
    }
    while (s->slotmap.len < cap->ntexs) {
        embi_vec_push(&s->slotmap, 0u);
    }
    const embi_tex_ref *want = &cap->texs[slot];
    if (s->slotmap.data[slot] != 0) {
        /* Mapped earlier this frame; a chunk released since then may have freed the entry (its ref is then cleared). */
        const uint32_t id = s->slotmap.data[slot] - 1u;
        if (id < s->texs.len && s->texs.data[id].ref.tex == want->tex && s->texs.data[id].ref.atlas == want->atlas) {
            return id;
        }
        s->slotmap.data[slot] = 0;
    }
    uint32_t id = EMBI_SCENE_NONE;
    for (uint32_t i = 0; i < s->texs.len; i++) {
        const embi_scene_tex *t = &s->texs.data[i];
        if (t->refs > 0 && t->ref.tex == want->tex && t->ref.atlas == want->atlas) {
            id = i;
            break;
        }
    }
    if (id == EMBI_SCENE_NONE) {
        if (s->free_texs.len > 0) {
            id = embi_vec_pop(&s->free_texs);
        } else {
            if (s->texs.len > EMBI_TEX_ID_MAX) {
                return EMBI_SCENE_NONE;
            }
            embi_vec_push(&s->texs, ((embi_scene_tex){0}));
            id = s->texs.len - 1u;
        }
        s->texs.data[id].ref = *want;
        s->texs.data[id].refs = 0; /* the chunk that adds it takes the first reference */
    }
    s->slotmap.data[slot] = id + 1u;
    return id;
}

static bool embi_scene_run_has(const embi_scene_run *r, uint32_t tex)
{
    for (uint32_t k = 0; k < r->ntex; k++) {
        if (r->texs[k] == tex) {
            return true;
        }
    }
    return false;
}

static uint32_t embi_rebase(uint32_t idx, uint32_t first, uint32_t n, uint32_t off)
{
    if (idx == 0) {
        return 0;
    }
    if (idx < first || idx - first >= n) {
        return 0; /* outside the capture: the recorder must not do this; the identity or no clip is the safe choice */
    }
    return idx - first + off;
}

static int embi_u32_cmp(const void *pa, const void *pb)
{
    const uint32_t a = *(const uint32_t *)pa, b = *(const uint32_t *)pb;
    return a < b ? -1 : a > b;
}

uint32_t embi_scene_add(embi_scene *s, const embi_scene_capture *cap, uint64_t key, uint64_t check, const int32_t bounds[4])
{
    if (key != 0) {
        uint64_t old = 0;
        if (embi_hashmap_get(&s->index, key, &old)) {
            embi_scene_chunk_free(s, (uint32_t)old);
        }
    }
    const uint32_t counts[EMBI_SB_COUNT] = {cap->np, cap->nx, cap->nc, cap->nb, cap->ng, cap->ns};
    embi_range r[EMBI_SB_COUNT] = {0};
    bool ok = true;
    int got = 0;
    for (int k = 0; k < EMBI_SB_COUNT && ok; k++) {
        uint32_t max_elems = (s->limit != 0 && s->limit < EMBI_SCENE_MAX_BYTES ? s->limit : EMBI_SCENE_MAX_BYTES) /
                             s->bufs[k].elem;
        if ((k == EMBI_SB_BORDERS || k == EMBI_SB_GRADIENTS) && max_elems > EMBI_SCENE_MAX_KIND_INDEX) {
            max_elems = EMBI_SCENE_MAX_KIND_INDEX;
        }
        ok = embi_scene_buf_alloc(&s->bufs[k], counts[k], max_elems, &r[k]);
        got = k + 1;
    }
    if (!ok) {
        for (int k = 0; k < got - 1; k++) {
            embi_ralloc_free(&s->bufs[k].alloc, r[k].off, r[k].n);
        }
        s->want_reset = true;
        return EMBI_SCENE_NONE;
    }

    /* Records with no indices go over as they are. */
    embi_xform *xs = (embi_xform *)(void *)s->bufs[EMBI_SB_XFORMS].cpu + r[EMBI_SB_XFORMS].off;
    if (cap->nx > 0) {
        SDL_memcpy(xs, cap->xforms, (size_t)cap->nx * sizeof *xs);
    }
    embi_stop *ss = (embi_stop *)(void *)s->bufs[EMBI_SB_STOPS].cpu + r[EMBI_SB_STOPS].off;
    if (cap->ns > 0) {
        SDL_memcpy(ss, cap->stops, (size_t)cap->ns * sizeof *ss);
    }
    embi_border *bs = (embi_border *)(void *)s->bufs[EMBI_SB_BORDERS].cpu + r[EMBI_SB_BORDERS].off;
    if (cap->nb > 0) {
        SDL_memcpy(bs, cap->borders, (size_t)cap->nb * sizeof *bs);
    }
    /* Clips: their transform and parent. */
    embi_clip *cs = (embi_clip *)(void *)s->bufs[EMBI_SB_CLIPS].cpu + r[EMBI_SB_CLIPS].off;
    for (uint32_t i = 0; i < cap->nc; i++) {
        embi_clip c = cap->clips[i];
        c.xform = embi_rebase(c.xform, cap->x0, cap->nx, r[EMBI_SB_XFORMS].off);
        c.parent = embi_rebase(c.parent, cap->c0, cap->nc, r[EMBI_SB_CLIPS].off);
        cs[i] = c;
    }
    /* Gradients: their first stop. */
    embi_gradient *gs = (embi_gradient *)(void *)s->bufs[EMBI_SB_GRADIENTS].cpu + r[EMBI_SB_GRADIENTS].off;
    for (uint32_t i = 0; i < cap->ng; i++) {
        embi_gradient g = cap->grads[i];
        g.first_stop = g.first_stop >= cap->s0 ? g.first_stop - cap->s0 + r[EMBI_SB_STOPS].off : 0;
        gs[i] = g;
    }

    /* Prims, and the runs they fall into. */
    embi_vec_clear(&s->scratch); /* the scene texture ids the chunk uses */
    EMBI_VEC(embi_scene_run) runs = {0};
    embi_prim *ps = (embi_prim *)(void *)s->bufs[EMBI_SB_PRIMS].cpu + r[EMBI_SB_PRIMS].off;
    bool tex_full = false;
    for (uint32_t i = 0; i < cap->np; i++) {
        embi_prim p = cap->prims[i];
        p.xform = embi_rebase(p.xform, cap->x0, cap->nx, r[EMBI_SB_XFORMS].off);
        if (p.xform != 0 && (p.kind & EMBI_PRIM_KIND_MASK) == EMBI_PRIM_PLANE && (p.kind & EMBI_PRIM_OUTLINE) == 0u &&
            cap->prims[i].xform + 1u - cap->x0 >= cap->nx) {
            p.xform = 0; /* a plane's w row must be in the capture with its first row */
        }
        p.clip = embi_rebase(p.clip, cap->c0, cap->nc, r[EMBI_SB_CLIPS].off);
        const uint32_t low = p.kind & EMBI_PRIM_KIND_MASK;
        const uint32_t outline = p.kind & EMBI_PRIM_OUTLINE;
        uint32_t idx = p.kind >> 8;
        const bool grad = low == EMBI_PRIM_LINEAR || low == EMBI_PRIM_RADIAL || low == EMBI_PRIM_CONIC;
        uint32_t gid = EMBI_SCENE_NONE;
        if (grad) {
            idx = idx >= cap->g0 ? idx - cap->g0 + r[EMBI_SB_GRADIENTS].off : 0;
        } else if (outline == 0u) {
            if (low == EMBI_PRIM_BORDER || low == EMBI_PRIM_SHADOW || low == EMBI_PRIM_IMAGE_REC) {
                const uint32_t local = idx >= cap->b0 ? idx - cap->b0 : 0;
                idx = local + r[EMBI_SB_BORDERS].off;
                if (low == EMBI_PRIM_IMAGE_REC && local < cap->nb) {
                    embi_image_rec rec;
                    SDL_memcpy(&rec, &bs[local], sizeof rec);
                    gid = embi_scene_tex_of(s, cap, embi_tex_id(rec.layer));
                    rec.layer = embi_tex_index(embi_tex_layer(rec.layer), gid != EMBI_SCENE_NONE ? gid : 0u);
                    SDL_memcpy(&bs[local], &rec, sizeof rec);
                }
            } else if (low == EMBI_PRIM_IMAGE || low == EMBI_PRIM_PLANE) {
                gid = embi_scene_tex_of(s, cap, embi_tex_id(idx));
                idx = embi_tex_index(embi_tex_layer(idx), gid != EMBI_SCENE_NONE ? gid : 0u);
            }
        }
        p.kind = (p.kind & 0xFFu) | (idx << 8);
        ps[i] = p;
        tex_full = tex_full || ((low == EMBI_PRIM_IMAGE || low == EMBI_PRIM_PLANE || low == EMBI_PRIM_IMAGE_REC) &&
                                outline == 0u && gid == EMBI_SCENE_NONE);

        /* Runs: a new one where the pipeline changes or a texture would be the 13th. */
        const uint8_t pipe = cap->tags[i].pipe;
        embi_scene_run *last = runs.len > 0 ? &runs.data[runs.len - 1] : nullptr;
        if (last == nullptr || last->pipe != pipe ||
            (gid != EMBI_SCENE_NONE && last->ntex >= EMBI_DRAW_TEXS && !embi_scene_run_has(last, gid))) {
            embi_scene_run nr = {.first = r[EMBI_SB_PRIMS].off + i, .count = 0, .ntex = 0, .pipe = pipe};
            embi_vec_push(&runs, nr);
            last = &runs.data[runs.len - 1];
        }
        if (gid != EMBI_SCENE_NONE && !embi_scene_run_has(last, gid)) {
            last->texs[last->ntex++] = gid;
            bool seen = false;
            for (uint32_t k = 0; k < s->scratch.len && !seen; k++) {
                seen = s->scratch.data[k] == gid;
            }
            if (!seen) {
                embi_vec_push(&s->scratch, gid);
            }
        }
        last->count++;
    }
    if (tex_full) {
        /* The texture registry is full: a prim would draw with another texture, so the add fails (the caller draws the
         * frame without the scene) and the next frame starts from a compacted scene. */
        for (int k = 0; k < EMBI_SB_COUNT; k++) {
            embi_ralloc_free(&s->bufs[k].alloc, r[k].off, r[k].n);
        }
        embi_vec_free(&runs);
        s->want_reset = true;
        return EMBI_SCENE_NONE;
    }

    uint32_t id = 0;
    if (s->free_chunks.len > 0) {
        id = embi_vec_pop(&s->free_chunks);
    } else {
        embi_vec_push(&s->chunks, ((embi_scene_chunk){0}));
        id = s->chunks.len - 1u;
    }
    embi_scene_chunk *c = &s->chunks.data[id];
    SDL_memset(c, 0, sizeof *c);
    c->key = key;
    c->check = check;
    c->last_frame = s->frame;
    c->live = true;
    for (int k = 0; k < EMBI_SB_COUNT; k++) {
        c->r[k] = r[k];
    }
    if (runs.len > 0) {
        c->nruns = runs.len;
        c->runs = embi_alloc((size_t)runs.len * sizeof *c->runs);
        SDL_memcpy(c->runs, runs.data, (size_t)runs.len * sizeof *c->runs);
    }
    embi_vec_free(&runs);
    if (s->scratch.len > 0) {
        c->ntexs = s->scratch.len;
        c->texs = embi_alloc((size_t)c->ntexs * sizeof *c->texs);
        SDL_memcpy(c->texs, s->scratch.data, (size_t)c->ntexs * sizeof *c->texs);
        for (uint32_t k = 0; k < c->ntexs; k++) {
            s->texs.data[c->texs[k]].refs++;
        }
    }
    if (cap->nslugs > 0) {
        /* Distinct blobs, each pinned once. */
        embi_vec_clear(&s->scratch);
        embi_vec_reserve(&s->scratch, cap->nslugs);
        SDL_memcpy(s->scratch.data, cap->slugs, (size_t)cap->nslugs * sizeof(uint32_t));
        s->scratch.len = cap->nslugs;
        SDL_qsort(s->scratch.data, s->scratch.len, sizeof(uint32_t), embi_u32_cmp);
        uint32_t n = 0;
        for (uint32_t k = 0; k < s->scratch.len; k++) {
            if (n == 0 || s->scratch.data[n - 1] != s->scratch.data[k]) {
                s->scratch.data[n++] = s->scratch.data[k];
            }
        }
        c->nslugs = n;
        c->slugs = embi_alloc((size_t)n * sizeof *c->slugs);
        SDL_memcpy(c->slugs, s->scratch.data, (size_t)n * sizeof *c->slugs);
        for (uint32_t k = 0; k < n; k++) {
            embi_slug_pin(s->slug, c->slugs[k]);
        }
    }
    if (bounds != nullptr) {
        for (int k = 0; k < 4; k++) {
            c->bounds[k] = bounds[k];
        }
    }
    if (key != 0) {
        embi_hashmap_put(&s->index, key, id);
    }
    s->st.chunks++;
    s->st.added++;
    s->st.prims_added += cap->np;
    s->st.live_bytes += embi_scene_chunk_bytes(s, c);
    return id;
}

/* ------------------------------------------------------------------ GPU side */

bool embi_scene_gpu_ensure(embi_scene *s, SDL_GPUDevice *dev, SDL_AtomicInt *creates)
{
    for (int k = 0; k < EMBI_SB_COUNT; k++) {
        embi_scene_buf *b = &s->bufs[k];
        const uint32_t need = b->alloc.hwm > EMBI_SCENE_MIN_ELEMS ? b->alloc.hwm : EMBI_SCENE_MIN_ELEMS;
        if (b->gpu != nullptr && b->gpu_cap >= need) {
            continue;
        }
        const uint32_t max_elems = EMBI_SCENE_MAX_BYTES / b->elem;
        uint32_t want = b->gpu_cap * 2u > need ? b->gpu_cap * 2u : need;
        if (want > max_elems) {
            want = max_elems;
        }
        if (want > b->cap) {
            /* The mirror covers what the GPU buffer holds, so a whole-buffer upload reads only the mirror. */
            b->cpu = embi_realloc(b->cpu, (size_t)b->cap * b->elem, (size_t)want * b->elem);
            SDL_memset(b->cpu + (size_t)b->cap * b->elem, 0, (size_t)(want - b->cap) * b->elem);
            b->cap = want;
        }
        SDL_GPUBuffer *nb = SDL_CreateGPUBuffer(dev, &(SDL_GPUBufferCreateInfo){
                                                         .usage = SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ,
                                                         .size = want * b->elem,
                                                     });
        if (nb == nullptr) {
            embi_log_error("scene: SDL_CreateGPUBuffer(%u bytes) failed: %s", want * b->elem, SDL_GetError());
            return false;
        }
        if (creates != nullptr) {
            SDL_AddAtomicInt(creates, 1);
        }
        if (b->gpu != nullptr) {
            SDL_ReleaseGPUBuffer(dev, b->gpu);
            s->st.growths++;
        }
        b->gpu = nb;
        b->gpu_cap = want;
        /* Everything in use goes up again. */
        embi_vec_clear(&b->dirty);
        const uint32_t used = b->alloc.hwm > 1u ? b->alloc.hwm : 1u;
        embi_vec_push(&b->dirty, ((embi_range){0, used}));
    }
    return true;
}

static int embi_range_cmp(const void *pa, const void *pb)
{
    const embi_range *a = pa, *b = pb;
    return a->off < b->off ? -1 : a->off > b->off;
}

/* Sorts and merges the dirty ranges of a buffer (ranges closer than the merge gap become one). */
static void embi_scene_merge_dirty(embi_scene_buf *b)
{
    if (b->dirty.len < 2) {
        return;
    }
    SDL_qsort(b->dirty.data, b->dirty.len, sizeof(embi_range), embi_range_cmp);
    const uint32_t gap = EMBI_SCENE_MERGE_GAP / b->elem;
    uint32_t n = 0;
    for (uint32_t i = 0; i < b->dirty.len; i++) {
        const embi_range r = b->dirty.data[i];
        if (n > 0) {
            embi_range *p = &b->dirty.data[n - 1];
            const uint32_t pend = p->off + p->n;
            if (r.off <= pend + gap) {
                const uint32_t end = r.off + r.n > pend ? r.off + r.n : pend;
                p->n = end - p->off;
                continue;
            }
        }
        b->dirty.data[n++] = r;
    }
    b->dirty.len = n;
}

size_t embi_scene_dirty_bytes(embi_scene *s)
{
    size_t bytes = 0;
    for (int k = 0; k < EMBI_SB_COUNT; k++) {
        embi_scene_buf *b = &s->bufs[k];
        embi_scene_merge_dirty(b);
        for (uint32_t i = 0; i < b->dirty.len; i++) {
            bytes += ((size_t)b->dirty.data[i].n * b->elem + 15u) & ~(size_t)15u;
        }
    }
    return bytes;
}

void embi_scene_set_limit(embi_scene *s, uint32_t bytes)
{
    s->limit = bytes;
}

void embi_scene_dirty_all(embi_scene *s)
{
    for (int k = 0; k < EMBI_SB_COUNT; k++) {
        embi_scene_buf *b = &s->bufs[k];
        embi_vec_clear(&b->dirty);
        const uint32_t used = b->alloc.hwm > 1u ? b->alloc.hwm : 1u;
        embi_vec_push(&b->dirty, ((embi_range){0, used < b->cap ? used : b->cap}));
    }
}

void embi_scene_gpu_write(embi_scene *s, uint8_t *mapped, size_t base)
{
    size_t at = 0;
    uint64_t bytes = 0;
    embi_vec_clear(&s->copies);
    for (int k = 0; k < EMBI_SB_COUNT; k++) {
        embi_scene_buf *b = &s->bufs[k];
        embi_scene_merge_dirty(b);
        for (uint32_t i = 0; i < b->dirty.len; i++) {
            embi_range r = b->dirty.data[i];
            if (r.off + r.n > b->gpu_cap) {
                r.n = r.off < b->gpu_cap ? b->gpu_cap - r.off : 0; /* the merged gap may pass the buffer's end */
            }
            if (r.n == 0 || b->gpu == nullptr) {
                continue;
            }
            const size_t n = (size_t)r.n * b->elem;
            SDL_memcpy(mapped + at, b->cpu + (size_t)r.off * b->elem, n);
            const embi_scene_copy c = {.kind = (uint32_t)k, .src = (uint32_t)(base + at), .dst = r.off * b->elem,
                                       .bytes = (uint32_t)n};
            embi_vec_push(&s->copies, c);
            at += (n + 15u) & ~(size_t)15u;
            bytes += n;
        }
        embi_vec_clear(&b->dirty);
    }
    s->st.upload_bytes = bytes;
}

void embi_scene_gpu_upload(embi_scene *s, SDL_GPUCopyPass *cp, SDL_GPUTransferBuffer *tb)
{
    for (uint32_t i = 0; i < s->copies.len; i++) {
        const embi_scene_copy *c = &s->copies.data[i];
        const SDL_GPUTransferBufferLocation src = {.transfer_buffer = tb, .offset = c->src};
        const SDL_GPUBufferRegion dst = {.buffer = s->bufs[c->kind].gpu, .offset = c->dst, .size = c->bytes};
        SDL_UploadToGPUBuffer(cp, &src, &dst, false);
    }
    embi_vec_clear(&s->copies);
}

SDL_GPUBuffer *embi_scene_buffer(const embi_scene *s, int kind)
{
    return kind >= 0 && kind < EMBI_SB_COUNT ? s->bufs[kind].gpu : nullptr;
}

const embi_tex_ref *embi_scene_texture(const embi_scene *s, uint32_t id)
{
    if (id >= s->texs.len || s->texs.data[id].refs == 0) {
        return nullptr;
    }
    return &s->texs.data[id].ref;
}

embi_scene_stats embi_scene_get_stats(const embi_scene *s)
{
    return s->st;
}
