#pragma once
/*
 * The cached layers of a document and the group layers (see layer.h): the bookkeeping and the group bounds and hash,
 * which need only the display list (dl.h), so the renderer can include them next to its own types.
 */
#include "base/base.h"
#include "paint/dl.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* The cached layers of a document: one entry per layer key (the fragment, as an integer), with the texture size in
 * device px and the content hash it was recorded with. Entries not used in a frame are dropped at its end, and
 * the least recently used ones beyond the byte budget too. */
typedef struct embi_lc_ent {
    uint64_t key;
    uint32_t w, h;
    uint64_t hash;
    uint64_t last; /* the frame it was last used in */
    uint64_t handle;       /* the renderer's texture of the layer (0: none bound), see embi_layer_cache_bind */
    uint32_t tex_w, tex_h; /* the texture's size when bound: the bytes the entry costs */
    uint32_t page;         /* 0: the texture is the entry's own; else the id of the atlas page that holds it at (ax, ay) */
    uint32_t ax, ay;       /* the origin of the layer's content in an atlas page; an atlas rect costs only w x h */
    int32_t rect[4];       /* where the layer lies in the target (device px), set by embi_layer_cache_set_rect */
    bool outside;          /* this frame did not cover the entry's rect: it was not expected to be touched */
    uint32_t hits; /* frames that touched it again unchanged: an entry that was never found again is a one-off */
    bool used;     /* used in the current frame */
} embi_lc_ent;

typedef struct embi_layer_cache {
    EMBI_VEC(embi_lc_ent) ents;
    uint64_t frame;
    size_t bytes;  /* texture bytes of the entries (w * h * 4 each) */
    size_t budget; /* the byte budget (default 64 MB) */
    uint32_t evicted_last; /* entries evicted by the last end_frame (for the tests and the stats) */
    uint32_t keep;         /* frames an entry nobody touches survives (0: it goes at the end of the first frame without it) */
    uint32_t keep_new;     /* the same for an entry that was never touched again after its first frame (default: keep) */
    void (*drop)(void *user, const embi_lc_ent *e); /* an entry with a bound texture leaves the cache: release the texture */
    void *drop_user;
} embi_layer_cache;

void embi_layer_cache_init(embi_layer_cache *c, size_t budget);
void embi_layer_cache_free(embi_layer_cache *c);
/* Starts a frame: the entries become unused until touched. */
void embi_layer_cache_begin(embi_layer_cache *c);
/* Uses the layer key in this frame at size w x h with content hash. Returns true when the layer must be recorded
 * (it is new, its size changed, or its content hash changed) and false when the texture can be composited as it is. */
bool embi_layer_cache_touch(embi_layer_cache *c, uint64_t key, uint32_t w, uint32_t h, uint64_t hash);
/* How many frames an entry that no frame touches stays (default 0). A group in a region of the page that is not redrawn is
 * not touched, but its layer is still good the next time the region is. */
void embi_layer_cache_set_keep(embi_layer_cache *c, uint32_t frames);
/* The grace of an entry that no frame found again (a group that changes every frame leaves one such entry per frame: its
 * texture should go back to the pool soon). Default: the same as set_keep. */
void embi_layer_cache_set_keep_new(embi_layer_cache *c, uint32_t frames);
/* The function that gets every entry with a bound texture that leaves the cache (evicted, cleared or freed). */
void embi_layer_cache_set_drop(embi_layer_cache *c, void (*fn)(void *user, const embi_lc_ent *e), void *user);
/* Binds the renderer's texture handle (and its size, which is what the entry costs) to the entry of key. */
void embi_layer_cache_bind(embi_layer_cache *c, uint64_t key, uint64_t handle, uint32_t tex_w, uint32_t tex_h);
/* Binds a rect of an atlas page (page: its id, handle: its texture, tex_w x tex_h: its size, (ax, ay): where the layer's content
 * starts in it). The entry costs w x h, not the page. The drop function gets the page. */
void embi_layer_cache_bind_rect(embi_layer_cache *c, uint64_t key, uint64_t handle, uint32_t page, uint32_t ax, uint32_t ay,
                                uint32_t tex_w, uint32_t tex_h);
/* Drops the entries that hold a rect of the atlas page (not the ones used in this frame: those stay) and returns how many were
 * dropped; the drop function gets each one. A page whose rects are scattered among long-lived entries is made free this way. */
uint32_t embi_layer_cache_drop_page(embi_layer_cache *c, uint32_t page);
/* Drops the entry of key, used in this frame or not (a layer that was never rendered): the drop function gets it if a texture
 * is bound. False when there is none. */
bool embi_layer_cache_drop_key(embi_layer_cache *c, uint64_t key);
/* Counts the entries that hold a rect of each atlas page 1..n (live[i - 1]), and how many of them were used in this frame
 * (busy[i - 1]); pages above n are not counted. */
void embi_layer_cache_page_use(const embi_layer_cache *c, uint32_t n, uint32_t *live, uint32_t *busy);
/* Records where the entry of key lies in the target (x0, y0, x1, y1, device px). */
void embi_layer_cache_set_rect(embi_layer_cache *c, uint64_t key, const int32_t rect[4]);
/* Marks the entries not used in this frame whose rect does not meet covered (x0, y0, x1, y1): a frame that redraws only part of
 * the target does not touch the layers elsewhere, and they are not superseded by it, so they keep the long grace. */
void embi_layer_cache_mark_outside(embi_layer_cache *c, const int32_t covered[4]);
/* Drops every entry. */
void embi_layer_cache_clear(embi_layer_cache *c);
/* Ends a frame: drops the entries not used in it for more than the grace and evicts least recently used ones while over
 * budget. The entries of the frame that ends go last, and a texture leaves through the drop function only here, after the
 * frame composited it. */
void embi_layer_cache_end(embi_layer_cache *c);
/* The entry of key, or nullptr. */
const embi_lc_ent *embi_layer_cache_find(const embi_layer_cache *c, uint64_t key);

/* ------------------------------------------------------------------ group layers */

/* Flags of embi_layer_group_bounds. */
#define EMBI_GB_NOCACHE 1u /* the group's picture is not a function of its items: render it again every frame */
#define EMBI_GB_IMAGES 2u  /* the group draws images (their state is part of its key) */
#define EMBI_GB_XTEXT 4u   /* the group draws text under a transform, which is drawn otherwise while transforms animate */

/* The device-independent ink bounds of the drawable items in [first, end) (nested groups' items included), each grown by pad
 * canvas px (text by a quarter of its height more: glyph overhang) and cut by its clip chain; x0, y0, x1, y1. False when
 * nothing is visible. *flags (optional) gets EMBI_GB_*: a group with a backdrop-filter, an iframe, or a nested filter, plane or
 * composite group is NOCACHE. */
bool embi_layer_group_bounds(const embi_dl *d, uint32_t first, uint32_t end, float pad, float out[4], uint32_t *flags);

/* Like embi_layer_group_bounds; with cut false the items' bounds are not cut by their clips (the layer of a group that moves under
 * its clip: the clip is applied when the layer is composited). */
bool embi_layer_group_bounds_ex(const embi_dl *d, uint32_t first, uint32_t end, float pad, bool cut, float out[4], uint32_t *flags);

/* What a cached group layer depends on besides its items. */
typedef struct embi_group_key {
    float sx, sy;   /* the group's origin in canvas px: the corner of embi_layer_group_bounds */
    float pad;      /* the pad the bounds were made with */
    float scale;    /* device px per canvas px */
    uint64_t extra; /* anything else the picture depends on (text antialiasing, the layer's size and subpixel phase) */
    /* The key of the state of an image (loading, loaded, the frame of an animation); mixed in for each image item. */
    uint64_t (*image_key)(void *user, embi_str url);
    void *user;
    /* A key for a group that moves while a transform animation runs: the items under a transform that only translates are
     * hashed by their own-space positions to whole px with the translation left out, so the frames of a translation are one
     * key whatever the sub-pixel positions of the box and of its text, and the clips are left out (the layer's clip is applied
     * when it is composited). Left false, the hash is exact (to 1/128 px). */
    bool moving;
} embi_group_key;

/* A hash of the items in [first, end) that is the same wherever the group lies: positions are taken from the origin (sx, sy)
 * and quantized to 1/128 px, and a clip that cuts none of the item's pixels is left out. The group's own opacity is not an
 * item of the range, so a change of it does not change the hash. */
uint64_t embi_layer_group_hash(const embi_dl *d, uint32_t first, uint32_t end, const embi_group_key *k);
