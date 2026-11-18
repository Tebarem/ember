#pragma once
/*
 * Retained GPU scene: content-addressed chunks of prims that stay on the GPU between frames.
 *
 * A chunk is a short run of prims together with the records they index (transforms, clips, border and image records,
 * gradients, stops), recorded once by the ordinary embi_frame_* calls of a scene frame (see render.h,
 * embi_frame_begin_scene) and kept under a 64-bit key that names its content. A later frame that has the same key draws
 * the chunk again without recording, rebasing or uploading anything: it only lists the chunk in its run table.
 *
 * Storage. Each record kind lives in one persistent buffer, mirrored on the CPU: prims, xforms, clips, borders (image
 * records too), gradients, stops. A buffer is sub-allocated by a range allocator (embi_ralloc: a sorted free list over a
 * high-water mark). A chunk owns one range in each buffer. Its records are rebased into the ranges when it is added: the
 * frame-relative indices of xforms, clips, the per-kind index of the prim, the first stop of a gradient and the texture
 * ids become scene-global ones. Only the ranges written since the last upload go up (dirty ranges, merged). A buffer that
 * outgrows its GPU buffer is recreated at double the size and uploaded whole from the mirror.
 *
 * Index 0 of the xforms is the device-scale identity of the frames (rewritten when the scale changes) and index 0 of the
 * clips is the "no clip" sentinel, as in a plain frame, so a prim that names neither needs no rebasing.
 *
 * Textures. Chunks name textures by scene texture id (a registry of the atlas arrays, solo pages and layers chunks
 * sample, refcounted by chunk; ids are reused after release). Outline blobs are pinned in the slug cache while a chunk
 * uses them, so the cache never evicts a blob a live chunk draws.
 *
 * Lifetime. embi_scene_begin_frame starts a frame; every chunk looked up or added is marked used. Chunks with key 0
 * (volatile: recorded for one frame only, such as an effect's composite) are released by embi_scene_end_frame. Keyed
 * chunks unused for EMBI_SCENE_KEEP_FRAMES frames are released there too, and the least recently used ones go first
 * when the live bytes pass EMBI_SCENE_BUDGET. When the buffers are fragmented (their high-water marks more than twice
 * what is live), embi_scene_begin_frame drops every chunk: the frame records them again, packed (the compaction).
 *
 * Draw order. A frame lists the chunks it draws in paint order. Each chunk is split into runs at record time: a run is
 * a range of its prims with one pipeline and at most EMBI_DRAW_TEXS textures. The renderer groups consecutive runs into
 * batches (one draw each) and gives each batch its run table: per run, the instance at which it starts in the draw and
 * its first prim. The vertex shader finds an instance's run by a binary search of that table (shaders/box.slang).
 *
 * Nothing here records GPU commands except embi_scene_gpu_upload, called by the renderer.
 */

#include <stdbool.h>
#include <stdint.h>

#include <SDL3/SDL_atomic.h>
#include <SDL3/SDL_gpu.h>

#include "base/base.h"
#include "gpu/atlas.h"
#include "gpu/render_types.h"
#include "gpu/slug.h"

/* A prim that samples no texture (its tag's tex). */
#define EMBI_NO_TEX UINT32_MAX
#define EMBI_SCENE_NONE UINT32_MAX

/* Content-defined chunking: a chunk ends after an item whose hash has its low EMBI_SCENE_CUT_BITS bits zero (an average
 * of 32 items), and after EMBI_SCENE_CHUNK_MAX items at most. */
#define EMBI_SCENE_CUT_BITS 5u
#define EMBI_SCENE_CHUNK_MAX 128u
/* Frames a keyed chunk nobody drew stays (frames of every view sharing the renderer count), and the live bytes above which
 * the least recently used unused chunks are released. */
#define EMBI_SCENE_KEEP_FRAMES 3u
#define EMBI_SCENE_BUDGET ((size_t)64 << 20)

/* Per prim, parallel to the prims of a frame: the texture (frame slot, or EMBI_NO_TEX) and the pipeline (opaque here). */
typedef struct embi_ptag {
    uint32_t tex;
    uint8_t pipe;
} embi_ptag;

/* A texture a frame samples (render.c): a solo page or a layer by texture, the shared atlas array by atlas (resolved when
 * drawn, so a growth of the array is seen). owner is the atlas whose staged uploads must be flushed before a draw. */
typedef struct embi_tex_ref {
    SDL_GPUTexture *tex;
    embi_atlas *atlas;
    embi_atlas *owner;
} embi_tex_ref;

/* ------------------------------------------------------------------ range allocator */

typedef struct embi_range {
    uint32_t off, n;
} embi_range;

/* Hands out ranges of [base, ...): first fit in the free list (sorted, coalesced), else from the high-water mark. A range
 * freed at the top lowers the mark. */
typedef struct embi_ralloc {
    EMBI_VEC(embi_range) free;
    uint32_t base;
    uint32_t hwm;  /* first element never handed out (>= base) */
    uint32_t live; /* elements in allocated ranges */
} embi_ralloc;

void embi_ralloc_init(embi_ralloc *a, uint32_t base);
void embi_ralloc_release(embi_ralloc *a); /* frees the free list's memory */
void embi_ralloc_reset(embi_ralloc *a);   /* everything free again */
/* n == 0 gives off = 0 and always succeeds. */
bool embi_ralloc_alloc(embi_ralloc *a, uint32_t n, uint32_t *off);
void embi_ralloc_free(embi_ralloc *a, uint32_t off, uint32_t n);

/* ------------------------------------------------------------------ content-defined chunking */

/* Cuts the n hashes into chunks: a chunk ends after item i when (h[i] & mask) == 0 (mask = 2^EMBI_SCENE_CUT_BITS - 1),
 * when it holds EMBI_SCENE_CHUNK_MAX items, or at n. ends[k] is the exclusive end of chunk k; returns the chunk count
 * (ends must hold n entries). */
uint32_t embi_scene_cut(const uint64_t *h, uint32_t n, uint32_t *ends);
/* The key of a chunk of n item hashes (never 0). */
uint64_t embi_scene_chunk_key(const uint64_t *h, uint32_t n, uint64_t seed);

/* ------------------------------------------------------------------ the scene */

enum {
    EMBI_SB_PRIMS,
    EMBI_SB_XFORMS,
    EMBI_SB_CLIPS,
    EMBI_SB_BORDERS,
    EMBI_SB_GRADIENTS,
    EMBI_SB_STOPS,
    EMBI_SB_COUNT,
};

/* A run of a chunk: count prims from first (scene prim index), one pipeline, its textures (scene texture ids). */
typedef struct embi_scene_run {
    uint32_t first;
    uint32_t count;
    uint32_t texs[EMBI_DRAW_TEXS];
    uint8_t ntex;
    uint8_t pipe;
} embi_scene_run;

typedef struct embi_scene_chunk {
    uint64_t key;   /* 0: volatile, or a free slot when live is false */
    uint64_t check; /* what the caller checks besides the key (embi_frame_chunk_use) */
    uint64_t last_frame;
    bool live;
    embi_range r[EMBI_SB_COUNT];
    embi_scene_run *runs;
    uint32_t nruns;
    uint32_t *texs; /* the distinct scene texture ids it holds a reference to */
    uint32_t ntexs;
    uint32_t *slugs; /* the slug blobs it pinned */
    uint32_t nslugs;
    int32_t bounds[4]; /* device px, x0 y0 x1 y1, as given by the recorder (informational) */
} embi_scene_chunk;

/* A texture the chunks sample, by scene-wide id. The ref holds raw pointers and the registry is not told when a texture is
 * released: that is safe because a chunk is drawn only after the recorder checked it this frame. Atlas regions are
 * covered by the check value of the chunk's images (a region that moved or was dropped records the chunk again), bitmap
 * glyph regions by the generation in the key, and layer, canvas and iframe textures are drawn by volatile chunks only. A
 * chunk that is not drawn may hold a stale pointer; it is never dereferenced. */
typedef struct embi_scene_tex {
    embi_tex_ref ref;
    uint32_t refs; /* chunks that hold it; 0: a free id */
} embi_scene_tex;

typedef struct embi_scene_buf {
    uint8_t *cpu;      /* the mirror, cap elements */
    uint32_t cap;      /* elements the mirror holds */
    uint32_t elem;     /* bytes per element */
    embi_ralloc alloc;
    EMBI_VEC(embi_range) dirty; /* element ranges written since the last upload */
    SDL_GPUBuffer *gpu;
    uint32_t gpu_cap;  /* elements the GPU buffer holds */
} embi_scene_buf;

typedef struct embi_scene_stats {
    uint32_t chunks;        /* live chunks */
    uint32_t hits;          /* chunks found by embi_scene_lookup this frame */
    uint32_t added;         /* chunks added this frame (volatile ones included) */
    uint32_t prims_added;   /* prims of the chunks added this frame */
    uint32_t released;      /* chunks released by the last embi_scene_end_frame */
    uint64_t upload_bytes;  /* bytes of scene records the last sync uploaded */
    uint64_t live_bytes;    /* bytes of live chunks */
    uint32_t resets;        /* compactions (every chunk dropped) so far */
    uint32_t growths;       /* GPU buffers recreated larger so far */
} embi_scene_stats;

/* One upload of embi_scene_gpu_write: bytes from the transfer buffer's src to the kind's buffer at dst. */
typedef struct embi_scene_copy {
    uint32_t kind, src, dst, bytes;
} embi_scene_copy;

typedef struct embi_scene {
    embi_slug *slug; /* not owned: pins */
    uint64_t frame;
    embi_scene_buf bufs[EMBI_SB_COUNT];
    EMBI_VEC(embi_scene_chunk) chunks;
    EMBI_VEC(uint32_t) free_chunks;
    embi_hashmap index; /* key -> chunk id */
    EMBI_VEC(embi_scene_tex) texs;
    EMBI_VEC(uint32_t) free_texs;
    EMBI_VEC(uint32_t) slotmap; /* per frame: frame texture slot -> scene texture id + 1 (0: not mapped yet) */
    EMBI_VEC(uint32_t) scratch;
    EMBI_VEC(embi_scene_copy) copies;
    embi_xform identity; /* xform 0 as written */
    bool want_reset;     /* compaction requested (a failed add): done by the next begin_frame */
    uint32_t limit;      /* embi_scene_set_limit: bytes per buffer (0: the default) */
    embi_scene_stats st;
} embi_scene;

[[nodiscard]] embi_scene *embi_scene_create(embi_slug *slug);
/* Releases the GPU buffers too (dev may be nullptr when none was made). */
void embi_scene_destroy(embi_scene *s, SDL_GPUDevice *dev);

/* Starts a frame of the scene (one per drawn picture, however many renderer frames it takes). */
void embi_scene_begin_frame(embi_scene *s);
/* Ends it: releases the volatile chunks, the keyed ones unused for EMBI_SCENE_KEEP_FRAMES, and the oldest unused ones
 * over the byte budget. Call it after the last renderer frame that draws the chunks has ended. */
void embi_scene_end_frame(embi_scene *s);
/* Drops every chunk (the next frame records what it draws again). */
void embi_scene_clear(embi_scene *s);

/* The chunk of key (marked used), or EMBI_SCENE_NONE. */
uint32_t embi_scene_lookup(embi_scene *s, uint64_t key);
/* Releases one chunk now (its ranges are reused by later adds; the GPU reads them only after their upload). */
void embi_scene_drop(embi_scene *s, uint32_t id);

/* Sets xform 0 (the device-scale identity of the frame about to record). */
void embi_scene_set_identity(embi_scene *s, const embi_xform *x);
/* Called at the start of every renderer frame that records into the scene: forgets the frame texture slot map. */
void embi_scene_frame_start(embi_scene *s);

/* What a renderer frame recorded into one chunk: frame-relative arrays and the frame index of their first element. */
typedef struct embi_scene_capture {
    const embi_prim *prims;
    const embi_ptag *tags;
    uint32_t np;
    const embi_xform *xforms;
    uint32_t nx, x0;
    const embi_clip *clips;
    uint32_t nc, c0;
    const embi_border *borders;
    uint32_t nb, b0;
    const embi_gradient *grads;
    uint32_t ng, g0;
    const embi_stop *stops;
    uint32_t ns, s0;
    const embi_tex_ref *texs; /* the frame's texture list: tags[i].tex indexes it */
    uint32_t ntexs;
    const uint32_t *slugs; /* slug blob ids the prims read (duplicates allowed) */
    uint32_t nslugs;
} embi_scene_capture;

/* Adds a chunk made of cap, rebased into the scene, under key (0: volatile) with check, and marks it used. Returns its id,
 * or EMBI_SCENE_NONE when a buffer or an index field is full (the scene then compacts at the next frame). An existing
 * chunk of the same key is replaced. */
uint32_t embi_scene_add(embi_scene *s, const embi_scene_capture *cap, uint64_t key, uint64_t check, const int32_t bounds[4]);

/* Bytes the next embi_scene_gpu_write writes (the dirty ranges, merged). */
[[nodiscard]] size_t embi_scene_dirty_bytes(embi_scene *s);
/* Makes the GPU buffers hold every element in use (a growth marks the whole buffer dirty), counting the buffers it creates
 * in creates. False on a GPU failure. Call before embi_scene_dirty_bytes when its value sizes an upload. */
[[nodiscard]] bool embi_scene_gpu_ensure(embi_scene *s, SDL_GPUDevice *dev, SDL_AtomicInt *creates);
/* Copies the dirty ranges into mapped (the transfer buffer mapped at its byte base, at least embi_scene_dirty_bytes long)
 * and clears the dirty lists; embi_scene_gpu_upload then records their uploads into cp, after the buffer is unmapped. */
/* Marks everything in use dirty: the upload of the last writes did not happen (its copy pass failed). */
void embi_scene_dirty_all(embi_scene *s);
/* Test hook: caps what each of the scene's buffers holds at bytes (0: the default cap), so that adds fail early. */
void embi_scene_set_limit(embi_scene *s, uint32_t bytes);
void embi_scene_gpu_write(embi_scene *s, uint8_t *mapped, size_t base);
void embi_scene_gpu_upload(embi_scene *s, SDL_GPUCopyPass *cp, SDL_GPUTransferBuffer *tb);
/* The GPU buffer of a kind (EMBI_SB_*), valid after embi_scene_gpu_ensure. */
[[nodiscard]] SDL_GPUBuffer *embi_scene_buffer(const embi_scene *s, int kind);
/* The texture of scene texture id (nullptr for a free id). */
[[nodiscard]] const embi_tex_ref *embi_scene_texture(const embi_scene *s, uint32_t id);

[[nodiscard]] embi_scene_stats embi_scene_get_stats(const embi_scene *s);
/* Resets the per-frame counters of the stats (hits, added, prims_added). */
void embi_scene_reset_frame_stats(embi_scene *s);
