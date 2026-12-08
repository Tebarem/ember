#pragma once
/*
 * Glyph coverage cache: the Slug coverage of untransformed text, rendered once per glyph and device scale into cells of
 * a coverage atlas, so that the box ubershader reads two texels per pixel of a glyph instead of evaluating its curves
 * (shaders/glyph.slang renders the cells, box.slang draws them as EMBI_PRIM_GLYPH prims).
 *
 * What goes through it. The renderer asks for a glyph of the text path (embi_frame_fill_text) whose map from em to device
 * px is an axis-aligned scale plus a translation, gray or LCD (an LCD pass reads the cell at the pixel shifted by its color
 * channel's offset, a third of a px at most, which the empty px around a cell's ink covers). Along y the glyph's device origin
 * must be on a whole px (within EMBI_GLYPH_Y_TOL px: the text path puts the baseline of grid-fitted text on a pixel row),
 * else the glyph stays on Slug. Along x any offset shares the cell: a cell row holds the glyph's coverage at offset 0
 * sampled EMBI_GLYPH_SUBPX times per device px, and a pixel of the glyph at offset f blends the two samples around its
 * own center less f. A glyph whose cell would be over EMBI_GLYPH_MAX_CELL device px on a side (large text) stays on Slug
 * too.
 *
 * Cells. A cell covers the glyph's em box grown by half a device px (the pixels the ubershader's quad of the glyph
 * covers) at any offset along x within a px, plus one empty px on each side, so a pixel that reads past the glyph's ink
 * reads zero coverage. A cell w device px wide is w * EMBI_GLYPH_SUBPX + 2 texels wide. Cells are packed in shelves of
 * an R8 texture (one layer of a 2D array) that starts at EMBI_GLYPH_MIN_SIDE px and doubles when a cell does not fit, up
 * to the side limit (EMBI_GLYPH_MAX_SIDE). A growth copies the old texture into the new one, so a
 * cell keeps its texel position for as long as it lives.
 *
 * Pressure. A glyph whose cell does not fit an atlas at the side limit stays on Slug, and the cache asks for a reset. The
 * next embi_glyph_begin_frame drops every cell, unless the last reset is less than EMBI_GLYPH_RESET_FRAMES frames old: a
 * working set that does not fit then keeps its overflow on Slug instead of thrashing the atlas.
 *
 * Generations. Whatever drops the cells (a reset for pressure, a failed flush, embi_glyph_reset, turning the cache off)
 * starts a new generation (embi_glyph_generation). The cells packed after it reuse the texels of the dropped ones, so
 * whatever kept a cell's place (the retained scene's chunks) must be dropped when the generation it recorded with is
 * gone, whichever frame the drop happened in.
 *
 * Per frame: embi_glyph_begin_frame, then embi_glyph_find (and embi_glyph_add on a miss) for each glyph, then
 * embi_glyph_flush in the frame's command buffer after the slug upload and before the draw that samples the atlas. A cell
 * added is rendered by the same frame's flush, so a cell is never drawn before it holds its coverage. A frame that ends
 * without its flush leaves its cells pending; the next embi_glyph_begin_frame drops every cell then (their blobs may not
 * outlive the frame they were current in).
 */

#include <stdbool.h>
#include <stdint.h>

#include <SDL3/SDL_gpu.h>

#include "gpu/gpu.h"
#include "gpu/rec.h"
#include "gpu/slug.h"

#define EMBI_GLYPH_SUBPX 16u           /* coverage samples per device px along x (GLYPH_SUBPX in shaders/lib/types.slang) */
#define EMBI_GLYPH_Y_TOL (1.0 / 256.0) /* device px an origin may be off a whole px along y and still be cached */
#define EMBI_GLYPH_MAX_CELL 64u        /* the largest cell side in device px, its empty margins included */
#define EMBI_GLYPH_MIN_SIDE 512u       /* the atlas side to start with */
#define EMBI_GLYPH_MAX_SIDE 2048u      /* the atlas side limit (4 MB of R8) */
#define EMBI_GLYPH_RESET_FRAMES 60u    /* frames between two resets for pressure, at least */

typedef struct embi_glyph_cache embi_glyph_cache;

/* A glyph to look up: its outline's key (the slug key, gpu/slug.h), the device px per em unit along x and y (signs kept:
 * a glyph's y axis points up), and the device position of its em origin. */
typedef struct embi_glyph_req {
    uint64_t key;
    float sx, sy;
    double ox, oy;
} embi_glyph_req;

/* Where a cached glyph draws: the device px rect of its cell (whole px), the cell's texel origin in the atlas, the
 * glyph's offset along x within its whole device px (0 to 1) that the draw applies, and the span of a cell row (in
 * samples from its first) whose pixels Slug draws: a pixel whose center falls outside it is outside the glyph's quad. */
typedef struct embi_glyph_place {
    float rect[4];
    float texel[2];
    float offset;
    float span[2];
} embi_glyph_place;

typedef enum embi_glyph_found {
    EMBI_GLYPH_HIT = 0,  /* *place is set */
    EMBI_GLYPH_MISS = 1, /* not cached: embi_glyph_add can add it */
    EMBI_GLYPH_NO = 2,   /* the cache does not take this glyph (offset, size, scale): draw it with Slug */
} embi_glyph_found;

typedef struct embi_glyph_stats {
    uint32_t cells;    /* live cells */
    uint32_t side;     /* the atlas side the cells are packed in (0 before the first cell) */
    uint32_t pending;  /* cells added and not rendered yet */
    uint32_t rendered; /* cells the last flush rendered */
    uint64_t hits;
    uint64_t adds;
    uint64_t refused;  /* glyphs embi_glyph_find or embi_glyph_add turned away (the caller drew them with Slug) */
    uint64_t full;     /* of those, glyphs that did not fit the atlas at its side limit */
    uint32_t resets;   /* resets for pressure */
    uint32_t drops;    /* other drops of every cell: a failed flush, cells left pending by a frame, embi_glyph_reset */
    uint32_t growths;  /* atlas growths */
} embi_glyph_stats;

/* A cache on the device of g. Nothing is created on the GPU until embi_glyph_prepare. */
[[nodiscard]] embi_glyph_cache *embi_glyph_create(embi_gpu *g);
void embi_glyph_destroy(embi_glyph_cache *c);

/* Makes the pipeline that renders cells on a thread of its own (the first frame with text then does not wait for its
 * compile, unless it comes before the compile is done). Once per cache; embi_glyph_prepare joins it. */
void embi_glyph_warm(embi_glyph_cache *c);
/* Whether the cache can be used: makes the pipeline the first time (joining embi_glyph_warm's thread). False when the cache
 * is off (embi_glyph_set_enabled, EMBER_NO_GLYPH_CACHE=1) or its pipeline could not be made: text then stays on Slug.
 * The answer never changes while the cache is enabled, so the same text always takes the same path. */
[[nodiscard]] bool embi_glyph_prepare(embi_glyph_cache *c);
/* Turns the cache on or off (tests, comparisons). Turning it off drops every cell (as a reset does). */
void embi_glyph_set_enabled(embi_glyph_cache *c, bool on);
/* Tests: the atlas side limit (a power of two from EMBI_GLYPH_MIN_SIDE / 8 up to EMBI_GLYPH_MAX_SIDE; 0: the default),
 * and the frames between resets (0: the default). Takes effect at the next reset. */
void embi_glyph_set_limits(embi_glyph_cache *c, uint32_t max_side, uint32_t reset_frames);

/* Starts a frame: drops the cells a frame left pending, and does a reset that pressure asked for when it is due.
 * Returns true when every cell was dropped (the generation changed). */
[[nodiscard]] bool embi_glyph_begin_frame(embi_glyph_cache *c);
/* The generation of the cells (see Generations above): it changes whenever the cells are dropped. */
[[nodiscard]] uint64_t embi_glyph_generation(const embi_glyph_cache *c);
/* Looks the glyph up. */
[[nodiscard]] embi_glyph_found embi_glyph_find(embi_glyph_cache *c, const embi_glyph_req *q, embi_glyph_place *place);
/* Adds the glyph after a miss, given its blob (ent, from embi_slug_get, built and current in this frame). False when it
 * does not fit (too large, or the atlas is full: only the latter asks for a reset): draw it with Slug. */
[[nodiscard]] bool embi_glyph_add(embi_glyph_cache *c, const embi_glyph_req *q, const embi_slug_entry *ent,
                                  embi_glyph_place *place);
/* Renders the cells added since the last flush into the atlas (growing it first when the cells need it), with one copy
 * pass for their records and one render pass, recorded into cmd. slug_buf is the slug buffer, with every blob the cells
 * read uploaded. Call outside any pass. With nothing pending it records nothing and returns true. False on a GPU failure:
 * the cache then dropped every cell, so the caller must not draw a cached glyph of this frame, nor keep one. */
[[nodiscard]] bool embi_glyph_flush(embi_glyph_cache *c, SDL_GPUCommandBuffer *cmd, SDL_GPUBuffer *slug_buf);
/* The same, recording into a recording (gpu/rec.h): its passes reserve their descriptors first. */
[[nodiscard]] bool embi_glyph_flush_rec(embi_glyph_cache *c, embi_rec *rec, SDL_GPUBuffer *slug_buf);
/* Drops every cell now (the blobs of the pending cells never reached the GPU, say), starting a new generation. */
void embi_glyph_reset(embi_glyph_cache *c);

/* The atlas, a one-layer 2D array texture; nullptr before the first flush that rendered a cell. */
[[nodiscard]] SDL_GPUTexture *embi_glyph_texture(const embi_glyph_cache *c);
[[nodiscard]] embi_glyph_stats embi_glyph_get_stats(const embi_glyph_cache *c);
/* Test hook: the next embi_glyph_flush fails at one step, then disarms (1: the atlas texture, 2: the record buffers, 3: the
 * render pass). */
void embi_glyph_fault_next_flush(embi_glyph_cache *c, int step);
