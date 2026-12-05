#pragma once
/*
 * The display list (W4c). It is built from the fragment tree of a laid-out
 * document in CSS 2.1 Appendix E paint order, and it is a plain CPU structure: nothing here touches the
 * GPU. W4b's renderer replays it (embi_frame_* calls), and W4d compares two lists item by item.
 *
 * Layout of the list. Items are kept in one array in paint order. A stacking context is a contiguous
 * range of that array (embi_dctx.first .. end), and a context's nested contexts lie inside its range, so
 * a dirty context can be rebuilt alone (W6). Every item has a bounds rect in page px (the untransformed
 * coordinates of the layout), a transform index into xforms (the composed 2D transforms of its ancestors,
 * applied to the rect by the renderer, 0 is the identity) and a clip index into clips (a chain through
 * the parent field, 0 is no clip). Opacity below 1 is either folded into the colors of one item or kept
 * as a LAYER_BEGIN .. LAYER_END pair.
 *
 * Lifetime. The text items and the image URLs refer to the layout of the document: the runs are the
 * layout's shaped runs, valid until the document is laid out again, so a list is valid for one build
 * (the same rule as the fragment tree). embi_dl_reset keeps the arrays, so a pooled list does not
 * allocate on every frame.
 */
#include "paint/dl.h"
#include "layout/layout.h"
#include "svg/svg.h"

#include <stdbool.h>
#include <stdint.h>

struct embi_document;

/* ---- W5e: the state of a form control as the painter needs it (src/paint/control.c) ---- */
enum {
    EMBI_PCTL_NONE = 0,
    EMBI_PCTL_TEXT,     /* single-line text field (text, search, email, url, tel, password, number) */
    EMBI_PCTL_TEXTAREA, /* multi-line text, wrapped unless nowrap */
    EMBI_PCTL_BUTTON,   /* button, input button / submit / reset: the element's own box holds the label */
    EMBI_PCTL_CHECKBOX,
    EMBI_PCTL_RADIO,
    EMBI_PCTL_SELECT,   /* drop-down: the selected option's label and an arrow; open draws the popup list */
    EMBI_PCTL_LISTBOX,  /* select multiple / size > 1: the options in flow */
    EMBI_PCTL_RANGE,
    EMBI_PCTL_PROGRESS,
    EMBI_PCTL_METER,
};

/* One option of a select (label is UTF-8 and stays valid until the next state call for any control). */
typedef struct embi_paint_opt {
    const char *label;
    uint32_t label_len;
    bool selected, disabled;
} embi_paint_opt;

/* The row height of the options of a select list and of its popup, in CSS px. */
#define EMBI_CTL_ROW_H 24.0f

typedef struct embi_paint_ctl {
    uint8_t kind;                  /* EMBI_PCTL_* */
    bool focused, disabled, readonly;
    bool checked, indeterminate;   /* checkbox and radio */
    bool caret_on;                 /* the blink phase: the caret is drawn */
    bool password;                 /* the text is drawn as bullets */
    bool nowrap;                   /* textarea wrap=off */
    bool open;                     /* select: the popup list is open */
    const char *text;              /* the value (UTF-8); for a select the label of the selected option */
    uint32_t text_len;
    const char *placeholder;       /* drawn while text_len is 0 */
    uint32_t placeholder_len;
    uint32_t sel_a, sel_b;         /* selection in bytes of text, sel_a <= sel_b */
    uint32_t caret;                /* the caret (selection focus) in bytes of text */
    uint32_t comp_a, comp_b;       /* the composition range in bytes (underlined) when comp_on */
    bool comp_on;
    double value, min, max;        /* range, progress, meter */
    double low, high, optimum;     /* meter */
    bool indeterminate_bar;        /* progress without a value */
    const embi_paint_opt *opts;    /* select: the options, nopts of them (nullptr for none) */
    uint32_t nopts;
    int32_t hot;                   /* select popup: the highlighted option index (-1 none) */
    uint32_t first_row;            /* listbox: the first visible option */
} embi_paint_ctl;

/* Fills the state of the control el. False when the element has no state (the painter then reads the attributes). The hook
 * lives on the layout engine (embi_layout_set_control_hook), whose out is an embi_paint_ctl. */
typedef bool (*embi_paint_control_fn)(void *user, const embi_element *el, embi_paint_ctl *out);

/* The configuration of a build. image_size gives the natural size of a URL (false when unknown); it is
 * used for backgrounds with auto sizes and for replaced images. focus_rgba is the color of outline-style:
 * auto. A zero config is valid. */
typedef struct embi_paint_cfg {
    void *user;
    embi_layout_image_size_fn image_size;
    uint32_t focus_rgba;
    float viewport_w, viewport_h; /* the viewport in CSS px (the canvas and vw/vh units); 0 takes the root's size */
    float scale;                  /* device pixels per CSS px: box edges snap to device pixels (0 takes 1) */
} embi_paint_cfg;

/* W5e (control.c): the byte offset in the value of a text control that is at the page point (x, y), for placing the caret
 * from the pointer. bb is the control's border box in page px (embi_layout_border_box). False when el is not a laid out text
 * control. The state comes from the engine's control hook (the attributes when it has none). */
bool embi_paint_control_offset(const embi_layout_engine *e, const embi_element *el, const float bb[4], float x, float y,
                               uint32_t *byte);
/* The caret rectangle (x, y, w, h) in page px of a text control (the IME area and the blink damage). */
bool embi_paint_control_caret(const embi_layout_engine *e, const embi_element *el, const float bb[4], float rect[4]);

/* The track of a range input whose parts are styled (appearance: none with a ::-webkit-slider-runnable-track or
 * ::-webkit-slider-thumb style): *left and *width are the content box of the track along the page's x axis for the input's
 * border box bb (page px) and *thumb_w the width of the thumb, so that the thumb's left edge runs from *left to *left + *width -
 * *thumb_w with the value. False for a range drawn natively. */
bool embi_paint_range_track(const embi_layout_engine *e, embi_style_engine *se, const embi_element *el, const float bb[4],
                            float *left, float *width, float *thumb_w);

/* R4c: the host's lookup of SVG images by URL as written in the document (called with the build's cfg->user). It returns the
 * parsed SVG image behind the URL, or nullptr when the URL is not one (or not loaded). Process-wide: set it once; nullptr
 * (the default) means no SVG images, and <img src=x.svg> then paints nothing. */
void embi_paint_set_svg_image_fn(const embi_svg_image *(*fn)(void *user, embi_str url));

/* Builds the display list of the document's last layout (through the engine e) into d, which is reset first. A
 * document with no layout gives an empty list. Allocation failure is fatal: the allocator aborts (embi_alloc), so
 * the build has no failure result. */
void embi_paint_document(embi_dl *d, const embi_layout_engine *e, const embi_document *doc,
                         const embi_paint_cfg *cfg);

/* ---- W6b (incr.c): the incremental display list ---- */

/* A cache of the last list of a document. embi_paint_document_incr builds the list like embi_paint_document does, but when
 * allow is true and the layout reports that only the paint of some elements changed since the last call
 * (embi_layout_paint_dirty), only the stacking contexts that hold them are built again and spliced into the cached list.
 * Everything else, and every case this cannot do exactly, is a full build. The list is copied into out (reset first). */
typedef struct embi_paint_cache embi_paint_cache;
embi_paint_cache *embi_paint_cache_create(void);
void embi_paint_cache_free(embi_paint_cache *c);
void embi_paint_document_incr(embi_paint_cache *c, embi_dl *out, embi_layout_engine *e, const embi_document *doc,
                              const embi_paint_cfg *cfg, bool allow);
/* Of the last call: the number of stacking contexts built again (0 for a full build), and whether it was incremental. */
/* scroll60: a paint after a change of scroll offsets only. When the cache's last paint was of this document at this layout and
 * nothing but the offsets of the scroll containers differs (same fragments, nothing dirty, same config), the list that is on
 * screen (list: its first content_len items are the page, the rest its scrollbars) is moved to the new offsets in place:
 * its content is translated, nothing is built, and it is cut back to the page. Returns 0 when it cannot (paint as usual, the
 * list is not touched), 1 when no offset changed (the list is not touched), 2 when it was moved; dmg then holds what moved. */
int embi_paint_document_scroll(embi_paint_cache *c, embi_dl *list, uint32_t content_len, embi_layout_engine *e,
                               const embi_document *doc, const embi_paint_cfg *cfg, embi_scroll_damage *dmg);
uint32_t embi_paint_cache_rebuilt(const embi_paint_cache *c);
bool embi_paint_cache_last_incremental(const embi_paint_cache *c);
/* The number of incremental and of full builds so far. */
uint64_t embi_paint_cache_count(const embi_paint_cache *c, bool incremental);
/* What the last embi_paint_document_incr call did to make the list, and the builds so far. */
typedef struct embi_paint_work {
    uint32_t painted; /* items the last call painted */
    uint32_t copied;  /* items of the list before that it copied or moved into the list after */
    uint32_t rebuilt; /* stacking contexts it built again */
    uint64_t full;    /* whole lists built so far (also those an incremental call made: a restack, many changed contexts) */
    uint64_t batches; /* calls so far that built many contexts again in one pass and copied the rest of the list */
    uint64_t restacks; /* calls so far where contexts came or went in place, without a build of the whole list */
    uint32_t came, went; /* the last call: the stacking contexts that came and went in place */
} embi_paint_work;
void embi_paint_cache_work(const embi_paint_cache *c, embi_paint_work *out);
/* After layouts (layout.h, embi_layout_changes): the next embi_paint_document_incr call that builds the whole list may copy the
 * parts of the list before whose boxes the layouts kept (one phase of a box, or a positioned box as a unit: the same fragment,
 * with the same size, margins and flags, at the same place, under the same transform and clip) and walk only the rest. The caller says so when nothing but layouts
 * changed what the document paints since the last call. The list is the one a full build makes. embi_paint_cache_info gives
 * such a call as EMBI_PM_REBUILD, with the items it painted as rebuilt and those it copied as items. The builds note their parts
 * only after the first call with on true (that call itself builds in full): a document that never asks pays nothing for them. */
void embi_paint_cache_keep_next(embi_paint_cache *c, bool on);
typedef struct embi_paint_keep_stats {
    uint64_t builds;  /* lists built so, so far */
    uint64_t refused; /* calls that were let and made a full build instead, so far */
    uint32_t parts;   /* the last such build: the parts it copied */
    uint32_t items;   /* ... the items they hold */
    uint32_t painted; /* ... the items it painted */
    uint32_t missed;  /* ... the parts of kept boxes that the list before has and that could not be copied */
    uint32_t reshaped; /* ... and those not copied because the layout set their root fragment again in place (its size,
                        * margins or flags: a stretched flex or grid item) */
    uint32_t rescrolled; /* ... the scroll containers laid out again (a new fragment) whose parts it could compare */
    uint32_t empties;    /* ... the parts that hold nothing it found again, without walking them */
    uint32_t bare;       /* ... the walks below kept boxes, for their contexts or step 6 units, that it left out: the build
                          * before found nothing there */
    uint32_t laid;       /* ... the parts it copied of step 6 units whose box was only laid out again (EMBI_LCH_LAID) */
    uint32_t other;      /* ... and of step 6 units whose box the layout cache gave back with another fragment */
    uint32_t moved;      /* ... the parts that hold nothing it copied to where their box is now */
} embi_paint_keep_stats;
void embi_paint_cache_keep_stats(const embi_paint_cache *c, embi_paint_keep_stats *out);
/* The runs of items of the master that the last call copied whole from the list before it (embi_paint_cache_keep_next), in the
 * order of both lists: the hint of a damage compare between the list the cache filled before and the one it filled now
 * (damage.h, embi_damage_compute_hinted). False, with no runs, when the last call kept no parts. Valid until the next call. */
struct embi_damage_run;
bool embi_paint_cache_copied_runs(const embi_paint_cache *c, const struct embi_damage_run **runs, uint32_t *n);

/* The bounds of the item it of d with its clips (page px), padded by pad on each side: embi_layer_item_bounds_pad(d, it, true,
 * pad, out), without the math library calls (bounds.c). False when it shows nothing. */
bool embi_paint_item_bounds(const embi_dl *d, const embi_ditem *it, float pad, float out[4]);
/* embi_layer_group_mode(d, begin, end) (an enum embi_group_mode), computed with embi_paint_item_bounds and stopping at the
 * first overlap: the renderer asks it for every group of every frame. */
int embi_paint_group_mode(const embi_dl *d, uint32_t begin, uint32_t end);
/* Whether two lists draw the same: the items, the contexts and the clips and transforms they name, compared by content. */
bool embi_dl_equal(const embi_dl *a, const embi_dl *b);
/* The same, but the translation of a transform that moves with the same scroll container on both sides may differ by a few
 * float ulps (a scroll adds the change of the offset to a list, a build composes the offset): what EMBER_VERIFY_INCREMENTAL
 * compares with. */
bool embi_dl_equal_scrolled(const embi_dl *a, const embi_dl *b);

/* ---- Patches below the context grain ---- */

/* What the caller knows changed without the layout saying so (embi_paint_cache_touch): the next incremental paint repaints
 * the focused control (a caret blink, a selection) or every form control (a value or a state changed). */
enum {
    EMBI_TOUCH_NONE = 0,
    EMBI_TOUCH_FOCUSED = 1,
    EMBI_TOUCH_CONTROLS = 2,
};
void embi_paint_cache_touch(embi_paint_cache *c, int mode);
/* Updates the list that was handed out by the last embi_paint_document_incr call in place, when the change since is a patch
 * of single elements (hover, a caret, a control's state): *content_len is the length of the page part of the list (what
 * follows is the caller's scrollbars; the items after content_len are kept and move with the edits, so the caller
 * cuts and re-emits them as it does after a scroll). Returns 1 when the list was patched, with the page-px rectangles
 * to repaint in *rects (valid until the next call; the bounds of the replaced items and of the new ones, not yet in device
 * pixels), 0 when it cannot (nothing was changed: call embi_paint_document_incr). */
int embi_paint_document_patch(embi_paint_cache *c, embi_dl *list, uint32_t *content_len, embi_layout_engine *e,
                              const embi_document *doc, const embi_paint_cfg *cfg, const float (**rects)[4], uint32_t *nrects);
/* Compositor animations: the elements in upd have transform and opacity values newer than the style their boxes were built
 * from (embi_style_live). When each of them is a stacking context of the list on screen that stays one (a plain 2D transform
 * that stays a transform, an opacity group that stays below 1), the list is updated in place: the transform entries are
 * recomputed, the boxes that snap to the device grid under a translation are painted again, and the opacity of the groups is
 * set. Nothing else is touched. Returns 0 when it cannot (nothing was changed: the elements are restyled and painted as
 * usual), 1 when it patched, with the page-px rectangles to repaint in *rects (the union of each moved context before and
 * after; one rectangle around them all when there are many). */
int embi_paint_document_anim(embi_paint_cache *c, embi_dl *list, uint32_t *content_len, embi_layout_engine *e,
                             const embi_document *doc, const embi_paint_cfg *cfg, const embi_style_live *upd, uint32_t nupd,
                             const float (**rects)[4], uint32_t *nrects);
/* Of the last call: whether it changed the list by patches of single elements only, and the items they replaced. */
/* The damage of the last embi_paint_document_incr in page px rects, when it was incremental and the master it started from was
 * the list prev (the one the cache filled before): what the call patched and rebuilt, before and after, so the rest of the list is
 * the same as in prev. False when the caller must compare the lists (a full build, another list). */
bool embi_paint_cache_damage(const embi_paint_cache *c, const embi_dl *prev, const float (**rects)[4], uint32_t *n);
bool embi_paint_cache_last_patch(const embi_paint_cache *c, uint32_t *items);
/* The form controls whose text the cache keeps shaped. */
uint32_t embi_paint_cache_controls(const embi_paint_cache *c);

/* What the cache did since the last embi_paint_cache_info_take, for diagnostics (the benches): how the list was made, and the
 * reasons the cheaper ways were refused (a bit of EMBI_PW_* each). */
enum {
    EMBI_PM_NONE = 0,    /* no paint call */
    EMBI_PM_FULL,        /* the whole list was built */
    EMBI_PM_PATCH,       /* single elements were patched */
    EMBI_PM_REBUILD,     /* stacking contexts were built again */
    EMBI_PM_ANIM,        /* a compositor update of moved contexts */
    EMBI_PM_SCROLL,      /* the list was moved in place for a scroll */
};
enum {
    EMBI_PW_NOT_ALLOWED = 0, /* the caller asked for a full build */
    EMBI_PW_NO_DIRTY_LIST,   /* the layout did not report the dirty elements */
    EMBI_PW_STALE,           /* no cache, another document, layout, config or run epoch */
    EMBI_PW_MASTER,          /* the cached list cannot be edited (tables grown, planes, effects, scroll offsets) */
    EMBI_PW_NOTHING_DIRTY,   /* a paint was asked for and nothing was reported dirty */
    EMBI_PW_ROOT,            /* the html or body element is dirty */
    EMBI_PW_PLAN_OPEN,       /* the painter could not be opened */
    EMBI_PW_UNREC,           /* a dirty element has a part that is not recorded */
    EMBI_PW_NORECORD,        /* a dirty element has a box and no record */
    EMBI_PW_UNSAFE,          /* a record of a dirty element is unsafe to repeat */
    EMBI_PW_OWN,             /* a record reads more than a color of its element */
    EMBI_PW_RISKY,           /* a box of a dirty element is risky to repeat alone */
    EMBI_PW_EDIT,            /* the repeat made a context, a layer or a scroll container, or changed a group */
    EMBI_PW_REBUILD,         /* a context could not be built again */
    EMBI_PW_ANIM_STATE,      /* the compositor update has no valid cache state */
    EMBI_PW_ANIM_CTX,        /* a moved element is not a plain stacking context of its own */
    EMBI_PW_ANIM_MATRIX,     /* a moved context's matrix entry appeared, went, or cannot be computed */
    EMBI_PW_ANIM_ITEMS,      /* a moved context's items are not all records of its subtree */
    EMBI_PW_ANIM_OPACITY,    /* a moved opacity has no group in the list, or crosses 1 without one */
    EMBI_PW_ANIM_DIRTY,      /* the repaint of the dirty elements left some to rebuild */
    EMBI_PW_COUNT
};
typedef struct embi_paint_info {
    uint32_t mode;        /* EMBI_PM_* of the last call that made the list */
    uint32_t why;         /* bits (1u << EMBI_PW_*) of the refusals since the last take */
    uint32_t rebuilt;     /* contexts built again */
    uint32_t patch_items; /* items replaced by patches */
} embi_paint_info;
void embi_paint_cache_info_take(embi_paint_cache *c, embi_paint_info *out);
/* The box records so far that a change of the element's color alone did not repeat, because nothing the box paints reads the color. */
uint64_t embi_paint_cache_color_skips(const embi_paint_cache *c);
const char *embi_paint_why_name(uint32_t index);
