/*
 * Partial restyle and the change set (W6b): the walk over the marked paths, the classification of a style change
 * (layout, paint, nothing visible), the tracking of old styles for a layout engine, and the verification pass of
 * EMBER_VERIFY_INCREMENTAL.
 */
#include "inval.h"

#include <string.h>

#include <SDL3/SDL_stdinc.h>

/* ------------------------------------------------------------------ classification */

static bool value_same(const embi_value *x, const embi_value *y)
{
    if (x == y) {
        return true;
    }
    if (x == nullptr || y == nullptr || x->kind != y->kind) {
        return false;
    }
    if (embi_value_identical(x, y)) {
        return true; /* CF1: equal field by field, so their serializations are too */
    }
    if (embi_value_clearly_differs(x, y)) {
        return false; /* the serializations differ, so skip making them (every animated value differs on every frame) */
    }
    /* Complex values are not canonical: the same declared value can be a different object after another cascade. */
    embi_sb a = {0}, b = {0};
    embi_value_serialize(&a, x);
    embi_value_serialize(&b, y);
    bool same = a.len == b.len && (a.len == 0 || memcmp(a.data, b.data, a.len) == 0);
    embi_sb_free(&a);
    embi_sb_free(&b);
    return same;
}

static bool is_none_v(const embi_value *v)
{
    return v == nullptr || v->kind == EMBI_V_NONE || (v->kind == EMBI_V_KEYWORD && v->kw == EMBI_KW_none);
}

static bool translucent(const embi_value *v)
{
    if (v == nullptr || v->kind != EMBI_V_NUMBER) {
        return false;
    }
    return v->num < 1.0;
}

/* Whether the style has a transform, translate, rotate or scale other than none. */
static bool transformed(const embi_style *s)
{
    return !is_none_v(embi_style_value(s, EMBI_PROP_transform)) || !is_none_v(embi_style_value(s, EMBI_PROP_translate)) ||
           !is_none_v(embi_style_value(s, EMBI_PROP_rotate)) || !is_none_v(embi_style_value(s, EMBI_PROP_scale));
}

static bool vis_ok(const embi_value *v)
{
    return v != nullptr && v->kind == EMBI_V_KEYWORD && (v->kw == EMBI_KW_visible || v->kw == EMBI_KW_hidden);
}

/* The class of the change of one property from value a to value b. */
static uint8_t prop_class(uint16_t p, const embi_value *a, const embi_value *b, uint32_t in_place)
{
    switch (p) {
    case EMBI_PROP_color:
    case EMBI_PROP_background_color:
    case EMBI_PROP_background_image:
    case EMBI_PROP_background_repeat:
    case EMBI_PROP_background_position_x:
    case EMBI_PROP_background_position_y:
    case EMBI_PROP_background_size:
    case EMBI_PROP_background_origin:
    case EMBI_PROP_background_clip:
    case EMBI_PROP_background_attachment:
    case EMBI_PROP_background_blend_mode:
    case EMBI_PROP_border_top_color:
    case EMBI_PROP_border_right_color:
    case EMBI_PROP_border_bottom_color:
    case EMBI_PROP_border_left_color:
    case EMBI_PROP_outline_color:
    case EMBI_PROP_outline_style:
    case EMBI_PROP_outline_width:
    case EMBI_PROP_outline_offset:
    case EMBI_PROP_text_decoration_line:
    case EMBI_PROP_text_decoration_color:
    case EMBI_PROP_text_decoration_style:
    case EMBI_PROP_text_decoration_thickness:
    case EMBI_PROP_text_underline_offset:
    case EMBI_PROP_text_underline_position:
    case EMBI_PROP_caret_color:
    case EMBI_PROP_accent_color:
    case EMBI_PROP_box_shadow:
    case EMBI_PROP_text_shadow:
    case EMBI_PROP_transform_origin:
        return EMBI_SCH_PAINT;
    case EMBI_PROP_cursor:
    case EMBI_PROP_pointer_events:
    case EMBI_PROP_user_select:
        return EMBI_SCH_REFRESH;
    case EMBI_PROP_opacity:
        /* below 1 the box is a stacking context (position.c): crossing 1 changes the fragments' flags */
        return (in_place & EMBI_INPLACE_OPACITY) != 0 || translucent(a) == translucent(b) ? EMBI_SCH_PAINT : EMBI_SCH_LAYOUT;
    case EMBI_PROP_transform:
    case EMBI_PROP_translate:
    case EMBI_PROP_rotate:
    case EMBI_PROP_scale:
        /* layout reads only whether the property is none (stacking context, containing block) */
        return (in_place & EMBI_INPLACE_TRANSFORM) != 0 || is_none_v(a) == is_none_v(b) ? EMBI_SCH_PAINT : EMBI_SCH_LAYOUT;
    case EMBI_PROP_visibility:
        return vis_ok(a) && vis_ok(b) ? EMBI_SCH_PAINT : EMBI_SCH_LAYOUT;
    case EMBI_PROP_grid_template_columns:
    case EMBI_PROP_grid_template_rows:
    case EMBI_PROP_row_gap:
    case EMBI_PROP_column_gap:
    case EMBI_PROP_justify_content:
    case EMBI_PROP_align_content:
    case EMBI_PROP_justify_items:
    case EMBI_PROP_align_items:
    case EMBI_PROP_justify_self:
    case EMBI_PROP_align_self:
    case EMBI_PROP_flex_grow:
    case EMBI_PROP_flex_shrink:
    case EMBI_PROP_flex_basis:
    case EMBI_PROP_width:
    case EMBI_PROP_height:
    case EMBI_PROP_min_width:
    case EMBI_PROP_min_height:
    case EMBI_PROP_max_width:
    case EMBI_PROP_max_height:
    case EMBI_PROP_margin_top:
    case EMBI_PROP_margin_right:
    case EMBI_PROP_margin_bottom:
    case EMBI_PROP_margin_left:
    case EMBI_PROP_padding_top:
    case EMBI_PROP_padding_right:
    case EMBI_PROP_padding_bottom:
    case EMBI_PROP_padding_left:
        return (in_place & EMBI_INPLACE_SIZING) != 0 ? EMBI_SCH_PAINT : EMBI_SCH_LAYOUT;
    default:
        return EMBI_SCH_LAYOUT;
    }
}

/* The custom property name has the same text in the maps x and y. */
static bool entry_same(const embi_custom_map *x, const embi_custom_map *y, embi_atom name)
{
    embi_sb p = {0}, q = {0};
    embi_style_map_text(x, name, &p);
    embi_style_map_text(y, name, &q);
    bool same = p.len == q.len && (p.len == 0 || memcmp(p.data, q.data, p.len) == 0);
    embi_sb_free(&p);
    embi_sb_free(&q);
    return same;
}

static bool custom_same(const embi_style *a, const embi_style *b)
{
    return embi_style_maps_same(a->custom, b->custom);
}

bool embi_style_maps_same(const embi_custom_map *x, const embi_custom_map *y)
{
    if (x == y) {
        return true;
    }
    uint32_t nx = x != nullptr ? x->n : 0, ny = y != nullptr ? y->n : 0;
    if (nx != ny) {
        return false;
    }
    for (uint32_t i = 0; i < nx; i++) {
        if (x->e[i].name != y->e[i].name) {
            return false;
        }
        if (x->e[i].val.p == y->e[i].val.p && x->e[i].val.n == y->e[i].val.n) {
            continue; /* the same tokens (an inherited entry): no need to serialize them */
        }
        if (!entry_same(x, y, x->e[i].name)) {
            return false;
        }
    }
    return true;
}

/* (style_diff) The custom maps are not compared: the caller compares them as the elements have them (embi_style_map_of). */
#define DIFF_NO_CUSTOM 0x80000000u

static uint8_t style_diff(const embi_style *a, const embi_style *b, uint32_t in_place)
{
    if (a == b) {
        return 0;
    }
    if (a == nullptr || b == nullptr) {
        return EMBI_SCH_LAYOUT;
    }
    const embi_layout *L = embi_layout_get();
    uint8_t cls = (in_place & DIFF_NO_CUSTOM) != 0 || custom_same(a, b) ? 0 : EMBI_SCH_REFRESH;
    /* What layout and paint read of opacity and of the transform properties is whether the element is translucent (a group, a
     * stacking context) and whether it is transformed. A running animation keeps either state whatever the value (the flags):
     * a value that crosses 1 or none, or a flag that comes or goes, changes nothing while the state stays. */
    const bool op_a = (a->flags & EMBI_STYLEF_OPACITY_ANIM) != 0 || translucent(embi_style_value(a, EMBI_PROP_opacity));
    const bool op_b = (b->flags & EMBI_STYLEF_OPACITY_ANIM) != 0 || translucent(embi_style_value(b, EMBI_PROP_opacity));
    const bool xf_a = (a->flags & EMBI_STYLEF_TRANSFORM_ANIM) != 0 || transformed(a);
    const bool xf_b = (b->flags & EMBI_STYLEF_TRANSFORM_ANIM) != 0 || transformed(b);
    /* The containing block of the fixed and absolute descendants comes from the transform property (and its animation) alone,
     * not from translate, rotate or scale: a change of that state is a layout change even when the element stays transformed. */
    const bool cb_a = (a->flags & EMBI_STYLEF_TRANSFORM_ANIM) != 0 || !is_none_v(embi_style_value(a, EMBI_PROP_transform));
    const bool cb_b = (b->flags & EMBI_STYLEF_TRANSFORM_ANIM) != 0 || !is_none_v(embi_style_value(b, EMBI_PROP_transform));
    if (cb_a != cb_b && (in_place & EMBI_INPLACE_TRANSFORM) == 0) {
        return EMBI_SCH_LAYOUT;
    }
    if (op_a == op_b) {
        in_place |= EMBI_INPLACE_OPACITY;
    }
    if (xf_a == xf_b && cb_a == cb_b) {
        in_place |= EMBI_INPLACE_TRANSFORM;
    }
    /* an animation starts or ends and the element becomes a stacking context or stops being one, like opacity crossing 1 or a
     * transform crossing none (the crossings of the values are the properties' classes, below) */
    if (op_a != op_b && ((a->flags ^ b->flags) & EMBI_STYLEF_OPACITY_ANIM) != 0) {
        if ((in_place & EMBI_INPLACE_OPACITY) == 0) {
            return EMBI_SCH_LAYOUT;
        }
        cls = EMBI_SCH_PAINT;
    }
    if (xf_a != xf_b && ((a->flags ^ b->flags) & EMBI_STYLEF_TRANSFORM_ANIM) != 0) {
        if ((in_place & EMBI_INPLACE_TRANSFORM) == 0) {
            return EMBI_SCH_LAYOUT;
        }
        cls = EMBI_SCH_PAINT;
    }
    if (((a->flags ^ b->flags) & EMBI_STYLEF_TRANSFORM_ANIM) != 0) {
        cls = EMBI_SCH_PAINT; /* what a context with an animating transform paints is not snapped to the device grid */
    } else if (cls == 0 && ((a->flags ^ b->flags) & EMBI_STYLEF_OPACITY_ANIM) != 0) {
        cls = EMBI_SCH_REFRESH; /* not the same style: the boxes take the new one */
    }
    for (uint32_t g = 0; g < L->ngroups; g++) {
        const embi_style_group *ga = a->groups[g], *gb = b->groups[g];
        if (ga == gb) {
            continue;
        }
        for (uint32_t i = 0; i < L->n[g]; i++) {
            const embi_value *va = ga->vals[i], *vb = gb->vals[i];
            if (va == vb || value_same(va, vb)) {
                continue;
            }
            uint8_t c = prop_class(L->props[g][i], va, vb, in_place);
            if (c > cls) {
                cls = c;
                if (cls == EMBI_SCH_LAYOUT) {
                    return cls;
                }
            }
        }
    }
    return cls;
}

uint8_t embi_style_diff(const embi_style *a, const embi_style *b)
{
    return style_diff(a, b, 0);
}

/* Whether the properties that differ between a and b are all colors the element's own box paints (the ones that paint-only
 * animations overlay): the painter can repeat the element's own paint alone, whatever its style gives other boxes. */
static bool colors_only(const embi_style *a, const embi_style *b, bool *only_color)
{
    *only_color = false;
    if (a == nullptr || b == nullptr || ((a->flags ^ b->flags) & (EMBI_STYLEF_OPACITY_ANIM | EMBI_STYLEF_TRANSFORM_ANIM)) != 0 ||
        !custom_same(a, b)) {
        return false;
    }
    bool other = false, color = false;
    const embi_layout *L = embi_layout_get();
    for (uint32_t g = 0; g < L->ngroups; g++) {
        const embi_style_group *ga = a->groups[g], *gb = b->groups[g];
        if (ga == gb) {
            continue;
        }
        for (uint32_t i = 0; i < L->n[g]; i++) {
            const embi_value *va = ga->vals[i], *vb = gb->vals[i];
            if (va == vb || value_same(va, vb)) {
                continue;
            }
            switch (L->props[g][i]) {
            case EMBI_PROP_color:
                color = true;
                break;
            case EMBI_PROP_background_color:
            case EMBI_PROP_border_top_color:
            case EMBI_PROP_border_right_color:
            case EMBI_PROP_border_bottom_color:
            case EMBI_PROP_border_left_color:
            case EMBI_PROP_outline_color:
                other = true;
                break;
            default:
                return false;
            }
        }
    }
    *only_color = color && !other;
    return true;
}

/* W6e: the class of the change when the crossings named by in_place (EMBI_INPLACE_*) are not counted as layout changes: they
 * only flip the stacking-context and containing-block flags of the element's fragment, which layout can redo in place.
 * LAYOUT only when something else needs layout. */
uint8_t embi_style_classify_in_place(const embi_style *old_style, const embi_style *new_style, uint32_t in_place)
{
    if (old_style == new_style) {
        return EMBI_SCH_NONE;
    }
    uint8_t c = style_diff(old_style, new_style, in_place);
    return c != 0 ? c : (uint8_t)EMBI_SCH_REFRESH;
}

uint8_t embi_style_classify(const embi_style *old_style, const embi_style *new_style)
{
    if (old_style == new_style) {
        return EMBI_SCH_NONE;
    }
    uint8_t c = embi_style_diff(old_style, new_style);
    return c != 0 ? c : (uint8_t)EMBI_SCH_REFRESH; /* a different object: the boxes' pointers must still be refreshed */
}

/* ------------------------------------------------------------------ tracking */

#define EMBI_CHG_LIMIT 60000u

static void drop_tracking(embi_style_engine *e, embi_docstate *ds)
{
    for (uint32_t i = 0; i < ds->chg.len; i++) {
        if (ds->chg.data[i].old != nullptr) {
            embi_style_unref(e, ds->chg.data[i].old);
        }
    }
    embi_vec_clear(&ds->chg);
    embi_hashmap_clear(&ds->cmap);
    embi_hashmap_clear(&ds->omap);
}

static embi_style_chg *chg_entry(embi_docstate *ds, embi_element *el, const embi_style *old)
{
    uint64_t key = (uint64_t)(uintptr_t)el;
    uint64_t idx = 0;
    if (embi_hashmap_len(&ds->cmap) > 0 && embi_hashmap_get(&ds->cmap, key, &idx)) {
        return &ds->chg.data[idx - 1];
    }
    if (ds->chg.len >= EMBI_CHG_LIMIT) {
        ds->lost = true;
        drop_tracking(ds->eng, ds);
        return nullptr;
    }
    embi_style_ref(old);
    embi_style_chg c = {el, old, false};
    embi_vec_push(&ds->chg, c);
    embi_hashmap_insert_new(&ds->cmap, key, ds->chg.len); /* absent: the get above missed */
    return &ds->chg.data[ds->chg.len - 1];
}

static void verify_el_fail(embi_element *el, const char *what)
{
    char msg[160];
    embi_str n = embi_atom_str(el->base.name);
    SDL_snprintf(msg, sizeof msg, "<%.*s> %s", (int)(n.len < 40 ? n.len : 40), n.ptr, what);
    embi_incr_verify_fail(msg);
}

void embi_style_note_change(embi_docstate *ds, embi_element *el, const embi_style *old, const embi_style *cur)
{
    if (old == cur || old == nullptr) {
        return;
    }
    if (ds->verifying) {
        /* The custom maps are compared by the full pass, as the elements have them (a style that passes its parent's map on
         * may hold an older one, which nothing reads), but for an SVG use element's, which is read as the map of the parent
         * of its instances. */
        const bool use = el->base.extra == EMBI_NS_SVG && el->base.name == EMBI_ATOM_use;
        if (style_diff(old, cur, use ? 0u : DIFF_NO_CUSTOM) != 0) {
            verify_el_fail(el, "style differs between the partial and the full restyle");
        }
        /* The full pass replaces the slot all the same, with an equal style that is another object (an animated one, whose
         * values are sampled again, or one with a newer custom map). The element's boxes may hold the old one: it is a
         * change like any other, whose record keeps the old style alive until the layout has taken the new one. */
    }
    if (!ds->track || ds->lost) {
        return;
    }
    (void)chg_entry(ds, el, old);
}

void embi_style_note_pseudo(embi_docstate *ds, embi_element *el, uint8_t cls, bool differs)
{
    if (ds->verifying && differs) {
        verify_el_fail(el, "pseudo-element style differs between the partial and the full restyle");
        return;
    }
    if (!ds->track || ds->lost) {
        return;
    }
    embi_style_chg *c = chg_entry(ds, el, (const embi_style *)el->style);
    if (c != nullptr) {
        c->pseudo = cls > c->pseudo ? cls : c->pseudo; /* CF1: the worst class of the element's pseudo-element changes */
    }
}

/* ------------------------------------------------------------------ the partial walk */

typedef struct pframe {
    embi_element *el;
    const embi_style *style;
    uint64_t child_anc; /* (lit frames only) */
    embi_node *next;
    bool kids_force; /* restyle every child */
    bool kids_all;   /* ... and everything below them */
    bool kids_inval; /* WPTASAN: kids_force for an invalidation (not only because this element's style changed) */
    bool kids_custom; /* this element's restyle changed its custom properties and nothing else the children read ... */
    uint64_t cmask;   /* ... those named in this bloom (embi_style_vbit) */
    bool kids_reset;  /* ... but properties no child reads unless it takes one with inherit (EMBI_STYLEF_INHERIT_RESET) */
    const embi_custom_map *map, *omap; /* the element's custom map (embi_style_map_of), and the one it had before the pass */
    bool sib_force;  /* the siblings after a SIB-marked child */
    bool sib_deep;
    bool next_force; /* the next child (after a NEXT-marked one) */
    bool next_deep;  /* ... and everything below it */
    /* Only the custom properties in cmask changed for the children, and the elements below that do not follow such a change
     * (ds->csens) and the marked ones carry EMBI_NF_STYLE_PATH with their ancestors: a child without it is not looked at (its
     * subtree follows the change as it is). */
    bool cmode;
    bool sout; /* the element contains no element in a user-action state (embi_style_enter_element found it) */
} pframe;

/* The frames of the walk are the ancestors of the element being looked at. The first nlit of them are lit: their child_anc
 * is known. The others were pushed by restyles that did not match selectors (the custom-only ones) or by elements only passed
 * through; they are lit (in order) when a restyle below them needs the ancestor chain (anc_up), so a subtree whose restyles
 * take their parent's custom properties alone hashes no identity. The first nbloom frames (nbloom <= nlit) are in the bloom:
 * the others go in when a selector is matched with it (light_up, through e->bloom_fill), so a subtree whose elements all take
 * a shared style (embi_style_enter_element) puts none of them in. */
/* A frame under which the elements of ds->csens whose bloom meets mask carry EMBI_NF_STYLE_PATH, with their ancestors up to
 * it: the frames below with a change of names in mask alone skip the others. */
typedef struct pcover {
    uint32_t level; /* the frame's index */
    uint64_t mask;
} pcover;
#define PCOVER_MAX 32u

typedef struct pwalk {
    embi_style_engine *e;
    embi_docstate *ds;
    pframe *st;
    uint32_t n, cap;
    uint32_t nlit;
    uint32_t nbloom;
    pcover cover[PCOVER_MAX];
    uint32_t ncover;
    embi_node **marked; /* the nodes given EMBI_NF_STYLE_PATH (cleared when the pass ends) */
    uint32_t nmarked, capmarked;
    embi_node **under; /* the nodes given EMBI_NF_STYLE_UNDER by cover_build (cleared when it ends) */
    uint32_t nunder, capunder;
} pwalk;

static void path_mark(pwalk *w, embi_node *n)
{
    if ((n->flags & EMBI_NF_STYLE_PATH) != 0) {
        return;
    }
    if (w->nmarked == w->capmarked) {
        uint32_t ncap = w->capmarked == 0 ? 64u : w->capmarked * 2u;
        w->marked = embi_realloc(w->marked, sizeof(embi_node *) * w->capmarked, sizeof(embi_node *) * ncap);
        w->capmarked = ncap;
    }
    w->marked[w->nmarked++] = n;
    n->flags |= EMBI_NF_STYLE_PATH;
}

/* Marks the elements below el (the frame at level) that do not follow a change of the names in mask, and their ancestors up
 * to el. False when that cannot be done (the frame then looks at every child). The nodes it marks are kept (ds->cover_memo):
 * the same frame of the next pass marks them again without looking at every element of ds->csens, while nothing changed
 * there (csens_epoch: an entry came, went or changed, or an element left the tree, which releases the styles below it). */
static bool cover_build(pwalk *w, embi_element *el, uint32_t level, uint64_t mask)
{
    if (w->ncover == PCOVER_MAX) {
        return false;
    }
    embi_docstate *ds = w->ds;
    for (uint32_t i = 0; i < 2; i++) {
        const struct embi_cover_memo *m = &ds->cover_memo[i];
        if (m->set && m->el == el && m->mask == mask && m->epoch == ds->csens_epoch) {
            for (uint32_t k = 0; k < m->n; k++) {
                path_mark(w, m->nodes[k]);
            }
            if (m->ok) {
                w->cover[w->ncover++] = (pcover){level, mask};
            }
            ds->cover_hits++;
            return m->ok;
        }
    }
    ds->cover_builds++;
    enum { CHAIN = 512 };
    embi_node *chain[CHAIN];
    uint64_t k = 0, v = 0;
    bool ok = true;
    w->nunder = 0;
    for (embi_hashmap_iter it = embi_hashmap_iter_begin(&w->ds->csens); ok && embi_hashmap_iter_next(&it, &k, &v);) {
        if ((v & mask) == 0) {
            continue;
        }
        /* up to el, or to a node found below it already (EMBI_NF_STYLE_UNDER) */
        uint32_t n = 0;
        embi_node *p = (embi_node *)(uintptr_t)k;
        while (p != nullptr && p != &el->base && p->type == EMBI_NODE_ELEMENT && (p->flags & EMBI_NF_STYLE_UNDER) == 0) {
            if (n == CHAIN) {
                ok = false; /* deeper than the chain: give up the skipping */
                break;
            }
            chain[n++] = p;
            p = p->parent;
        }
        if (ok && p != nullptr && (p == &el->base || (p->flags & EMBI_NF_STYLE_UNDER) != 0)) {
            for (uint32_t i = 0; i < n; i++) {
                path_mark(w, chain[i]);
                if (w->nunder == w->capunder) {
                    uint32_t ncap = w->capunder == 0 ? 64u : w->capunder * 2u;
                    w->under = embi_realloc(w->under, sizeof(embi_node *) * w->capunder, sizeof(embi_node *) * ncap);
                    w->capunder = ncap;
                }
                w->under[w->nunder++] = chain[i];
                chain[i]->flags |= EMBI_NF_STYLE_UNDER;
            }
        }
    }
    for (uint32_t i = 0; i < w->nunder; i++) {
        w->under[i]->flags &= (uint8_t)~EMBI_NF_STYLE_UNDER;
    }
    struct embi_cover_memo *m = &ds->cover_memo[ds->cover_next];
    ds->cover_next = (ds->cover_next + 1u) & 1u;
    if (m->cap < w->nunder) {
        uint32_t ncap = w->nunder < 64u ? 64u : w->nunder;
        m->nodes = embi_realloc(m->nodes, sizeof(embi_node *) * m->cap, sizeof(embi_node *) * ncap);
        m->cap = ncap;
    }
    if (w->nunder > 0) {
        memcpy(m->nodes, w->under, sizeof(embi_node *) * w->nunder); /* (the nodes cover_build marked: each once) */
    }
    m->n = w->nunder;
    m->el = el;
    m->mask = mask;
    m->epoch = ds->csens_epoch;
    m->ok = ok;
    m->set = true;
    ds->cover_masks = (ds->cover_memo[0].set ? ds->cover_memo[0].mask : 0u) | (ds->cover_memo[1].set ? ds->cover_memo[1].mask : 0u);
    w->nunder = 0;
    if (ok) {
        w->cover[w->ncover++] = (pcover){level, mask};
    }
    return ok;
}

static void anc_up(pwalk *w)
{
    for (uint32_t i = w->nlit; i < w->n; i++) {
        pframe *f = &w->st[i];
        uint64_t fanc = 0;
        (void)embi_style_identities(w->ds, f->el, &fanc);
        f->child_anc = embi_style_mix(i > 0 ? w->st[i - 1].child_anc : 0, fanc);
        w->ds->lit++;
    }
    w->nlit = w->n;
}

static void light_up(pwalk *w)
{
    anc_up(w);
    for (uint32_t i = w->nbloom; i < w->n; i++) {
        embi_bloom_push(&w->e->bloom, w->st[i].el);
    }
    w->nbloom = w->n;
}

static void light_up_cb(void *user)
{
    light_up(user);
}

/* lit: child_anc is the element's chain (the frames below are lit). */
static void push_frame(pwalk *w, embi_element *el, const embi_style *style, const embi_custom_map *map,
                       const embi_custom_map *omap, bool lit, uint64_t child_anc, bool kids_force, bool kids_all, bool kids_inval,
                       bool kids_custom, uint64_t cmask, bool kids_reset)
{
    if (w->n == w->cap) {
        uint32_t ncap = w->cap * 2u;
        w->st = embi_realloc(w->st, sizeof(pframe) * w->cap, sizeof(pframe) * ncap);
        w->cap = ncap;
    }
    pframe *f = &w->st[w->n++];
    f->el = el;
    f->style = style;
    f->child_anc = child_anc;
    f->next = el->base.first_child;
    f->kids_force = kids_force;
    f->kids_all = kids_all;
    f->kids_inval = kids_inval;
    f->kids_custom = kids_custom;
    f->cmask = cmask;
    f->kids_reset = kids_reset;
    f->map = map;
    f->omap = omap;
    embi_style_custom_ref(omap); /* (its children compare their old maps with it after its old style is released) */
    f->cmode = false;
    f->sout = false;
    /* (a child that takes a changed property with inherit is restyled, and the marks do not name it: no skipping then) */
    if (kids_custom && kids_force && !kids_inval && !kids_all && !kids_reset) {
        bool covered = false;
        for (uint32_t i = 0; i < w->ncover && !covered; i++) {
            covered = (cmask & ~w->cover[i].mask) == 0;
        }
        f->cmode = covered || cover_build(w, el, w->n - 1, cmask);
    }
    f->sib_force = false;
    f->sib_deep = false;
    f->next_force = false;
    f->next_deep = false;
    if (lit) {
        EMBI_ASSERT(w->nlit == w->n - 1);
        w->nlit = w->n;
    }
}

static void pop_frame(pwalk *w)
{
    if (w->ncover > 0 && w->cover[w->ncover - 1].level == w->n - 1) {
        w->ncover--;
    }
    if (w->nbloom == w->n) {
        embi_bloom_pop(&w->e->bloom, w->st[w->n - 1].el);
        w->nbloom--;
    }
    if (w->nlit == w->n) {
        w->nlit--;
    }
    embi_style_custom_unref(w->e, w->st[w->n - 1].omap);
    w->n--;
}

/* The groups of its parent's style a child's cascade can read without taking a property with inherit: the inherited ones, and
 * the one of display (blockification) and of the legacy box marker (embi_style_parent_value is the only reader). */
static uint64_t kid_read_groups(void)
{
    const embi_layout *L = embi_layout_get();
    uint64_t m = L->inherited_mask;
    static const embi_prop_id read[] = {EMBI_PROP_display, EMBI_PROP__internal_legacy_box};
    for (uint32_t i = 0; i < sizeof read / sizeof read[0]; i++) {
        m |= L->gid[read[i]] != EMBI_STYLE_NO_GROUP ? 1ull << L->gid[read[i]] : ~0ull;
    }
    return m;
}

/* True when the restyle from a to b (both set), whose custom maps are x and y (embi_style_map_of), changed nothing the
 * children read but custom properties; *mask gets a bloom (embi_style_vbit) of the names whose entries differ (added,
 * removed, or other tokens). *reset: other properties changed too, which a child reads only when it takes one with inherit
 * (EMBI_STYLEF_INHERIT_RESET): such a child is restyled in full. */
static bool custom_only(const embi_style *a, const embi_style *b, const embi_custom_map *x, const embi_custom_map *y,
                        uint64_t *mask, bool *reset)
{
    *mask = 0;
    *reset = false;
    if (a == nullptr || b == nullptr) {
        return false;
    }
    if (a != b) {
        const embi_layout *L = embi_layout_get();
        const uint64_t kread = kid_read_groups();
        for (uint32_t g = 0; g < L->ngroups; g++) {
            if (a->groups[g] != b->groups[g]) {
                if ((kread >> g & 1u) != 0) {
                    return false;
                }
                *reset = true;
            }
        }
    }
    if (x == y && !*reset) {
        return false;
    }
    /* The maps are sorted by name: merge them. */
    uint32_t nx = x != nullptr ? x->n : 0, ny = y != nullptr ? y->n : 0, i = 0, j = 0;
    uint64_t m = 0;
    while (i < nx || j < ny) {
        if (j >= ny || (i < nx && x->e[i].name < y->e[j].name)) {
            m |= embi_style_vbit(x->e[i++].name);
        } else if (i >= nx || y->e[j].name < x->e[i].name) {
            m |= embi_style_vbit(y->e[j++].name);
        } else {
            /* Other tokens of the same text count: what keeps an entry below (a merge of declarations over the new map, a
             * subtree not entered) keeps the old tokens, and a full restyle takes the new ones (the maps would be other
             * objects than the full restyle's, and so the styles). */
            if (x->e[i].val.p != y->e[j].val.p || x->e[i].val.n != y->e[j].val.n) {
                m |= embi_style_vbit(x->e[i].name);
            }
            i++;
            j++;
        }
    }
    *mask = m;
    return true;
}

static void walk_root(pwalk *w, embi_element *root)
{
    embi_style_engine *e = w->e;
    embi_docstate *ds = w->ds;
    uint16_t fl = embi_inval_get(ds, root);
    bool own = (fl & (EMBI_IVD_SELF | EMBI_IVD_DESC | EMBI_IVD_CUST)) != 0 || root->style == nullptr;
    bool force = own || (fl & EMBI_IVD_ANIM) != 0;
    if (!force && fl == 0) {
        return;
    }
    uint64_t rootanc = 0;
    uint64_t ident = embi_style_identities(ds, root, &rootanc);
    const embi_style *rs = (const embi_style *)root->style;
    const embi_custom_map *imap = e->init != nullptr ? e->init->custom : nullptr;
    const embi_custom_map *romap = embi_style_map_of(rs, imap), *rmap = romap;
    bool changed = false, rcustom = false, rreset = false;
    uint64_t rmask = 0;
    const embi_style *rold = nullptr;
    if (force) {
        const embi_style *old = rs;
        if (old != nullptr) {
            embi_style_ref(old); /* kept for the compare below (the restyle releases the slot's reference) */
        }
        e->own_change = own ? EMBI_OWN_SELF : EMBI_OWN_NONE;
        rs = embi_style_enter_element(e, ds, root, e->init, imap, imap, true, 0, ident);
        e->own_change = EMBI_OWN_ALL;
        rmap = embi_style_map_of(rs, imap);
        changed = rs != old || rmap != romap;
        rcustom = changed && custom_only(old, rs, romap, rmap, &rmask, &rreset);
        ds->custom_widened += rcustom && rreset ? 1u : 0u;
        rold = old; /* (released once the frame holds its map, romap) */
    }
    bool all = (fl & (EMBI_IVD_DESC | EMBI_IVD_KIDSDEEP)) != 0;
    bool kinval = all || (fl & (EMBI_IVD_KIDS | EMBI_IVD_KIDSDEEP)) != 0;
    bool kids = changed || kinval;
    if (!kids && (fl & EMBI_IVD_SUB) == 0) {
        embi_style_unref(e, rold);
        return;
    }
    w->n = 0;
    w->nlit = 0;
    w->nbloom = 0;
    w->ncover = 0;
    push_frame(w, root, rs, rmap, romap, true, embi_style_mix(0, rootanc), kids, all, kinval, rcustom,
               rmask, rreset);
    embi_style_unref(e, rold);
    while (w->n > 0) {
        pframe *top = &w->st[w->n - 1];
        embi_node *c = top->next;
        while (c != nullptr && c->type != EMBI_NODE_ELEMENT) {
            c = c->next;
        }
        if (c == nullptr) {
            pop_frame(w);
            continue;
        }
        top->next = c->next;
        embi_element *ce = (embi_element *)c;
        if (top->cmode && (c->flags & EMBI_NF_STYLE_PATH) == 0 && !top->sib_force && !top->sib_deep && !top->next_force &&
            ce->style != nullptr) {
            ds->custom_skipped++; /* unmarked, and nothing below it fails to follow the change */
            continue;
        }
        uint16_t cf = embi_inval_get(ds, ce);
        bool nforce = top->next_force, ndeep = top->next_deep;
        top->next_force = top->next_deep = false;
        bool call = top->kids_all || top->sib_deep || ndeep || (cf & (EMBI_IVD_DESC | EMBI_IVD_KIDSDEEP)) != 0;
        /* WPTASAN: own: the element's own inputs may have changed (not only its parent's style, nor only its animations) */
        bool cown = top->kids_inval || top->sib_force || top->sib_deep || nforce ||
                    (cf & (EMBI_IVD_SELF | EMBI_IVD_DESC | EMBI_IVD_CUST)) != 0 || ce->style == nullptr;
        /* The only change of its inputs is the custom properties its style attribute declares: its rules match as they did
         * and its parent's style is as it was (embi_style_enter_own_custom). */
        const bool cownc = (cf & (EMBI_IVD_SELF | EMBI_IVD_DESC | EMBI_IVD_ANIM | EMBI_IVD_CUST)) == EMBI_IVD_CUST &&
                           !top->kids_inval && !top->sib_force && !top->sib_deep && !nforce && !top->kids_force;
        bool cforce = cown || top->kids_force || (cf & EMBI_IVD_ANIM) != 0;
        if ((cf & (EMBI_IVD_NEXT | EMBI_IVD_NEXTDEEP)) != 0) {
            top->next_force = true;
            top->next_deep = (cf & EMBI_IVD_NEXTDEEP) != 0;
        }
        if ((cf & (EMBI_IVD_SIB | EMBI_IVD_SIBDEEP)) != 0) {
            top->sib_force = true;
            if ((cf & EMBI_IVD_SIBDEEP) != 0) {
                top->sib_deep = true;
            }
        }
        if (!cforce && cf == 0) {
            continue;
        }
        const embi_style *parent = top->style;
        bool lit = false; /* the frames are lit and cident, anc are known */
        uint64_t anc = 0, cident = 0, canc = 0;
        const embi_style *cs = (const embi_style *)ce->style;
        const embi_custom_map *pmap = top->map, *comap = embi_style_map_of(cs, top->omap), *cmap = comap;
        bool cchanged = false, ccustom = false, csout = false, creset = false;
        uint64_t cmask = 0;
        const embi_style *cold = nullptr;
        /* Only custom properties of the parent changed for el (properties it does not read changed too, unless it takes one
         * with inherit): its values stay when it reads none of the changed names. */
        const bool ckept = cforce && !cown && top->kids_custom && (cf & EMBI_IVD_ANIM) == 0 &&
                           !(top->kids_reset && cs != nullptr && (cs->flags & EMBI_STYLEF_INHERIT_RESET) != 0);
        if (ckept && embi_style_custom_follows(e, ds, ce, top->cmask)) {
            /* Only custom properties of the parent changed, and the element's style passes them on and reads none of the
             * changed ones: it stays, and its map is the parent's new one. Its children see the same change. */
            ds->custom_followed++;
            cmap = pmap;
            cchanged = cmap != comap;
            ccustom = cchanged;
            cmask = top->cmask;
        } else if (cforce) {
            const embi_style *old = cs;
            if (old != nullptr) {
                embi_style_ref(old); /* kept for the compare below (the restyle releases the slot's reference) */
            }
            e->own_change = cown ? EMBI_OWN_SELF : EMBI_OWN_NONE;
            /* Restyled only because some custom properties of the parent changed, and it reads none of them: its values
             * stay, and its children see the same change. */
            const embi_style *kept =
                ckept ? embi_style_enter_custom_only(e, ds, ce, parent, pmap, top->omap, top->cmask) : nullptr;
            if (kept == nullptr) {
                anc_up(w);
                top = &w->st[w->n - 1];
                lit = true;
                anc = top->child_anc;
                cident = embi_style_identities(ds, ce, &canc);
                ds->lit++;
            }
            bool sout = false;
            if (kept == nullptr) {
                e->state_out_parent = top->sout;
                cs = cownc ? embi_style_enter_own_custom(e, ds, ce, parent, pmap, top->omap) : nullptr;
                if (cs == nullptr) {
                    cs = embi_style_enter_element(e, ds, ce, parent, pmap, top->omap, false, anc, cident);
                }
                e->state_out_parent = false;
                sout = e->state_out_el;
            } else {
                cs = kept;
            }
            csout = sout;
            e->own_change = EMBI_OWN_ALL;
            cmap = embi_style_map_of(cs, pmap);
            cchanged = cs != old || cmap != comap;
            if (kept != nullptr) {
                ccustom = cchanged;
                cmask = top->cmask;
            } else {
                ccustom = cchanged && custom_only(old, cs, comap, cmap, &cmask, &creset);
                ds->custom_widened += ccustom && creset ? 1u : 0u;
            }
            cold = old; /* (released once the frame holds its map, comap) */
        } else {
            cmap = embi_style_map_of(cs, pmap); /* (the parent's map stayed: it is comap) */
        }
        bool ckinval = call || (cf & (EMBI_IVD_KIDS | EMBI_IVD_KIDSDEEP)) != 0;
        bool ckids = cchanged || ckinval;
        if (!ckids && (cf & EMBI_IVD_SUB) == 0) {
            embi_style_unref(e, cold);
            continue; /* restyled, nothing changed for its children and nothing below is marked */
        }
        push_frame(w, ce, cs, cmap, comap, lit, lit ? embi_style_mix(anc, canc) : 0, ckids, call,
                   ckinval, ccustom, cmask, creset);
        w->st[w->n - 1].sout = csout;
        embi_style_unref(e, cold);
    }
}

void embi_style_partial_pass(embi_style_engine *e, embi_docstate *ds, embi_document *doc)
{
    e->pass_no++;
    /* the sharing slots of the last passes stay; the other caches are of this pass */
    embi_style_share_pass(e, ds);
    embi_style_match_cache_clear(e);
    embi_sel_ctx_init(&e->selctx, nullptr, e->hooks.state != nullptr ? &e->hooks : nullptr);
    embi_bloom_clear(&e->bloom);
    pwalk w;
    w.e = e;
    w.ds = ds;
    w.n = 0;
    w.nlit = 0;
    w.nbloom = 0;
    w.ncover = 0;
    w.marked = nullptr;
    w.nmarked = w.capmarked = 0;
    w.under = nullptr;
    w.nunder = w.capunder = 0;
    /* the stack and the lists of the last pass, else new ones (a pass that runs while another holds them makes its own) */
    if (e->pw_st != nullptr) {
        w.st = e->pw_st;
        w.cap = e->pw_cap;
        e->pw_st = nullptr;
        w.marked = e->pw_marked;
        w.capmarked = e->pw_capmarked;
        w.under = e->pw_under;
        w.capunder = e->pw_capunder;
        e->pw_marked = e->pw_under = nullptr;
        e->pw_capmarked = e->pw_capunder = 0;
    } else {
        w.cap = 64u;
        w.st = embi_alloc(sizeof(pframe) * w.cap);
    }
    e->bloom_fill = light_up_cb;
    e->bloom_fill_user = &w;
    /* the marked elements are looked at (their ancestors are marked too: EMBI_IVD_SUB) */
    uint64_t mk = 0, mv = 0;
    for (embi_hashmap_iter it = embi_hashmap_iter_begin(&ds->dmap); embi_hashmap_iter_next(&it, &mk, &mv);) {
        path_mark(&w, (embi_node *)(uintptr_t)mk);
    }
    for (embi_node *c = doc->base.first_child; c != nullptr; c = c->next) {
        if (c->type == EMBI_NODE_ELEMENT) {
            walk_root(&w, (embi_element *)c);
        }
    }
    e->bloom_fill = nullptr;
    e->bloom_fill_user = nullptr;
    embi_style_cswap_clear(e); /* the old styles it holds can go */
    for (uint32_t i = 0; i < w.nmarked; i++) {
        w.marked[i]->flags &= (uint8_t)~EMBI_NF_STYLE_PATH;
    }
    if (e->pw_st == nullptr) {
        e->pw_st = w.st;
        e->pw_cap = w.cap;
        e->pw_marked = w.marked;
        e->pw_capmarked = w.capmarked;
        e->pw_under = w.under;
        e->pw_capunder = w.capunder;
    } else {
        embi_free(w.st, sizeof(pframe) * w.cap);
        if (w.marked != nullptr) {
            embi_free(w.marked, sizeof(embi_node *) * w.capmarked);
        }
        if (w.under != nullptr) {
            embi_free(w.under, sizeof(embi_node *) * w.capunder);
        }
    }
    embi_sel_ctx_free(&e->selctx);
    /* rem is the root's computed font size: when it moved, every length that uses it must be recomputed. */
    double rpx = embi_style_root_font_px(doc);
    double want = rpx > 0 && rpx != 16.0 ? rpx : 16.0;
    if (want != ds->root_px) {
        ds->full = true;
    }
}

void embi_style_partial_free(embi_style_engine *e)
{
    if (e->pw_st != nullptr) {
        embi_free(e->pw_st, sizeof(pframe) * e->pw_cap);
        e->pw_st = nullptr;
        e->pw_cap = 0;
    }
    if (e->pw_marked != nullptr) {
        embi_free(e->pw_marked, sizeof(embi_node *) * e->pw_capmarked);
    }
    if (e->pw_under != nullptr) {
        embi_free(e->pw_under, sizeof(embi_node *) * e->pw_capunder);
    }
    e->pw_marked = e->pw_under = nullptr;
    e->pw_capmarked = e->pw_capunder = 0;
}

void embi_style_verify_pass(embi_style_engine *e, embi_docstate *ds, embi_document *doc)
{
    uint32_t saved = ds->restyled, saved_custom = ds->restyled_custom, saved_lit = ds->lit, saved_swaps = ds->swaps,
             saved_hits = ds->swap_hits, saved_followed = ds->custom_followed, saved_skipped = ds->custom_skipped,
             saved_widened = ds->custom_widened;
    ds->verifying = true;
    embi_style_full_resolve(e, ds, doc);
    ds->verifying = false;
    ds->restyled = saved;
    ds->restyled_custom = saved_custom;
    ds->lit = saved_lit;
    ds->swaps = saved_swaps;
    ds->swap_hits = saved_hits;
    ds->custom_followed = saved_followed;
    ds->custom_skipped = saved_skipped;
    ds->custom_widened = saved_widened;
}

/* ------------------------------------------------------------------ the public API */

void embi_style_track(embi_style_engine *e, embi_document *doc, bool on)
{
    embi_docstate *ds = embi_style_ds_find(e, doc);
    if (ds == nullptr || ds->track == on) {
        return;
    }
    ds->track = on;
    drop_tracking(e, ds);
    if (!on) {
        embi_style_release_grave(e, doc);
    }
    ds->lost = true; /* the consumer starts from a full build */
    ds->from_epoch = ds->epoch;
}

void embi_style_grave_put(embi_style_engine *e, embi_docstate *ds, const embi_style *s)
{
    const uint32_t h = (uint32_t)((((uint64_t)(uintptr_t)s >> 4) * 0x9e3779b97f4a7c15ull) >> 56) & (EMBI_GRAVE_RECENT - 1u);
    const uint32_t i = ds->grave_recent[h];
    if (i != 0 && i <= ds->grave.len && ds->grave.data[i - 1] == s) {
        embi_style_unref(e, s); /* (the grave holds a reference of its own: the style stays) */
        ds->grave_dups++;
        return;
    }
    embi_vec_push(&ds->grave, s);
    ds->grave_recent[h] = ds->grave.len;
}

void embi_style_release_grave(embi_style_engine *e, embi_document *doc)
{
    embi_docstate *ds = embi_style_ds_find(e, doc);
    if (ds == nullptr) {
        return;
    }
    for (uint32_t i = 0; i < ds->grave.len; i++) {
        embi_style_unref(e, ds->grave.data[i]);
    }
    embi_vec_clear(&ds->grave);
}

uint32_t embi_style_release_grave_unreferenced(embi_style_engine *e, embi_document *doc,
                                               bool (*referenced)(void *user, const embi_style *s), void *user)
{
    embi_docstate *ds = embi_style_ds_find(e, doc);
    if (ds == nullptr) {
        return 0;
    }
    uint32_t kept = 0;
    for (uint32_t i = 0; i < ds->grave.len; i++) {
        const embi_style *s = ds->grave.data[i];
        if (referenced(user, s)) {
            ds->grave.data[kept++] = s;
        } else {
            embi_style_unref(e, s);
        }
    }
    ds->grave.len = kept;
    return kept;
}

uint32_t embi_style_grave_count(const embi_style_engine *e, const embi_document *doc)
{
    embi_docstate *ds = embi_style_ds_find((embi_style_engine *)(uintptr_t)e, (embi_document *)(uintptr_t)doc);
    return ds != nullptr ? ds->grave.len : 0;
}

const embi_style *embi_style_grave_at(const embi_style_engine *e, const embi_document *doc, uint32_t i)
{
    embi_docstate *ds = embi_style_ds_find((embi_style_engine *)(uintptr_t)e, (embi_document *)(uintptr_t)doc);
    return ds != nullptr && i < ds->grave.len ? ds->grave.data[i] : nullptr;
}

bool embi_style_kept_for_layout(const embi_style_engine *e, const embi_document *doc, const embi_style *s)
{
    embi_docstate *ds = embi_style_ds_find((embi_style_engine *)(uintptr_t)e, (embi_document *)(uintptr_t)doc);
    if (ds == nullptr || s == nullptr) {
        return false;
    }
    for (uint32_t i = 0; i < ds->chg.len; i++) {
        if (ds->chg.data[i].old == s) {
            return true;
        }
    }
    for (uint32_t i = 0; i < ds->grave.len; i++) {
        if (ds->grave.data[i] == s) {
            return true;
        }
    }
    return false;
}

uint32_t embi_style_restyled_count(const embi_style_engine *e, const embi_document *doc)
{
    embi_docstate *ds = embi_style_ds_find((embi_style_engine *)(uintptr_t)e, (embi_document *)(uintptr_t)doc);
    return ds != nullptr ? ds->restyled : 0;
}

void embi_style_restyle_stats_get(const embi_style_engine *e, const embi_document *doc, embi_style_restyle_stats *out)
{
    memset(out, 0, sizeof *out);
    embi_docstate *ds = embi_style_ds_find((embi_style_engine *)(uintptr_t)e, (embi_document *)(uintptr_t)doc);
    if (ds == nullptr) {
        return;
    }
    out->last_restyled = ds->restyled;
    out->last_custom_only = ds->restyled_custom;
    out->last_lit = ds->lit;
    out->last_custom_followed = ds->custom_followed;
    out->last_custom_skipped = ds->custom_skipped;
    out->last_custom_widened = ds->custom_widened;
    out->last_cover_hits = ds->cover_hits;
    out->last_cover_builds = ds->cover_builds;
    out->last_own_custom = ds->restyled_own;
    out->last_swaps = ds->swaps;
    out->last_swap_hits = ds->swap_hits;
    out->total_restyled = ds->total_restyled;
    out->partial_passes = ds->partial_passes;
    out->full_passes = ds->full_passes;
    out->skipped = ds->skipped_resolves;
    out->last_layout = ds->cls_layout;
    out->last_paint = ds->cls_paint;
    out->last_refresh = ds->cls_refresh;
}

/* The class of a change from style a to style b, and whether it changes colors only (colors_only), as take_delta tells them.
 * A list whose rows change together moves many elements between the same two shared styles: the answer is kept for the
 * pairs of one delta (both styles are held until it is taken). */
typedef struct cls_memo {
    const embi_style *a, *b;
    uint8_t cls;
    bool colors, only_color;
} cls_memo;
enum { CLS_MEMO = 64 };

static void classify_pair(cls_memo *memo, const embi_style *a, const embi_style *b, uint8_t *cls, bool *colors, bool *only_color)
{
    const uint32_t h = (uint32_t)((((uintptr_t)a >> 4) * 31u + ((uintptr_t)b >> 4)) & (CLS_MEMO - 1u));
    cls_memo *m = &memo[h];
    if (m->a != a || m->b != b) {
        m->a = a;
        m->b = b;
        m->cls = embi_style_classify(a, b);
        m->only_color = false;
        m->colors = m->cls == EMBI_SCH_PAINT && colors_only(a, b, &m->only_color);
    }
    *cls = m->cls;
    *colors = m->colors;
    *only_color = m->only_color;
}

void embi_style_take_delta(embi_style_engine *e, embi_document *doc, embi_style_delta *out)
{
    memset(out, 0, sizeof *out);
    embi_docstate *ds = embi_style_ds_find(e, doc);
    if (ds == nullptr) {
        out->lost = true;
        return;
    }
    embi_style_resolve_document(e, doc);
    out->from_epoch = ds->from_epoch;
    out->to_epoch = ds->epoch;
    ds->from_epoch = ds->epoch;
    ds->cls_layout = ds->cls_paint = ds->cls_refresh = 0;
    if (!ds->track || ds->lost) {
        out->lost = true;
        ds->lost = false;
        drop_tracking(e, ds);
        return;
    }
    embi_vec_clear(&ds->outc);
    embi_vec_clear(&ds->outo);
    cls_memo memo[CLS_MEMO];
    memset(memo, 0, sizeof memo);
    for (uint32_t i = 0; i < ds->chg.len; i++) {
        embi_style_chg *c = &ds->chg.data[i];
        if (c->el == nullptr || c->old == nullptr) {
            continue;
        }
        const embi_style *cur = (const embi_style *)c->el->style;
        if (cur == nullptr || (cur == c->old && !c->pseudo)) {
            embi_style_unref(e, c->old);
            c->old = nullptr;
            continue;
        }
        uint8_t cls = EMBI_SCH_NONE;
        bool colors = false, only_color = false;
        if (cur != c->old) {
            classify_pair(memo, c->old, cur, &cls, &colors, &only_color);
        }
        if (c->pseudo > cls) {
            cls = c->pseudo; /* CF1: was EMBI_SCH_LAYOUT for any pseudo-element change */
        }
        if (cls != EMBI_SCH_PAINT || c->pseudo != 0) {
            colors = only_color = false;
        }
        embi_style_change ch = {c->el, c->old, cls, c->pseudo != 0, colors, colors && only_color};
        embi_vec_push(&ds->outc, ch);
        embi_style_grave_put(e, ds, c->old); /* the reference moves to the grave */
        c->old = nullptr;
        if (cls == EMBI_SCH_LAYOUT) {
            ds->cls_layout++;
        } else if (cls == EMBI_SCH_PAINT) {
            ds->cls_paint++;
        } else {
            ds->cls_refresh++;
        }
    }
    embi_vec_clear(&ds->chg);
    embi_hashmap_clear(&ds->cmap);
    embi_hashmap_iter it = embi_hashmap_iter_begin(&ds->omap);
    uint64_t k = 0, v = 0;
    while (embi_hashmap_iter_next(&it, &k, &v)) {
        embi_style_origin o = {(embi_element *)(uintptr_t)k, (uint8_t)v};
        embi_vec_push(&ds->outo, o);
    }
    embi_hashmap_clear(&ds->omap);
    out->changes = ds->outc.data;
    out->nchanges = ds->outc.len;
    out->origins = ds->outo.data;
    out->norigins = ds->outo.len;
}
