/*
 * The record of what the layout runs of a document changed since the paint module last looked (layout.h,
 * embi_layout_changes). Paint keeps the items of the boxes that are not in it across a layout.
 *
 * What puts a box in the record:
 *   - a layout of the box (embi_lay_box past the layout cache: lay_box_dispatch). A box the cache gives back is not laid out:
 *     its fragment is the entry's, the one the last layout of the box made, and the entry's subtree is as that layout left
 *     it (the final pass of every run is put back before the next one reads an entry, lcache.c). A box that a surgery built
 *     again is a new box: it is laid out;
 *   - a change of a fragment in place by the final pass of a run (relative offsets, out-of-flow boxes appended to their
 *     containing block, the overflow they add). The pass logs a fragment before it first changes it (lcache.c, the undo log),
 *     and the next run puts the logged ones back first. Both places keep a copy of the fragment's record (or of its side
 *     record) the first time they see it after a clear, which is the record it had then; when the record is read, the copies
 *     are compared with the fragments as they are now (but for the links to the parent and the next sibling, which the placing
 *     by a parent sets: see below), and the box of one that differs goes in;
 *   - a change of an element's style that is more than custom properties, or of its children, text or attributes (the style
 *     engine's change set, taken by the layout's plan): the element's box and every box below it, since the style of a box is
 *     inherited by the text and anonymous boxes below it. A surgery builds the boxes of most of them again, which are then laid
 *     out; a paint-only change keeps the boxes, whose styles are refreshed in place, and only this tells paint about it. A change
 *     of only the geometry an element gives its content puts in only the boxes that hold the element's style (change_stays_own):
 *     a box below whose style changed with it is listed in the change set as its element's own change, and one whose layout
 *     changed is laid out again or changed in place. A change of only an element's children does the same: a child
 *     inserted has boxes built, which are laid out, and a kept child is in the record when it is laid out again or changed in
 *     place (one only placed again is not: see below). Under a ::first-line or a ::first-letter (of the element or one above
 *     it), whose line may pass into the element's first in-flow block and change what paint styles from it, the whole
 *     subtree goes in;
 * Every box above one in the record is put in it too, so a box that is not in it has nothing below it that is. The record
 * keeps why a box is in it (CHG_LAID, CHG_OTHER): embi_layout_change_of tells a box that was only laid out (EMBI_LCH_LAID)
 * from one whose style, element or fragment changed otherwise.
 *
 * What does not put a box in the record: the layout of a parent placing a child that the layout cache gave back. It moves the
 * child's fragment and may set its size, margins and flags (flex.c and grid.c stretch an item whose content does not read
 * its height without laying it out again; position.c sets the height an absolutely positioned box fills; every container
 * sets the margins of its children), and the cache may give back another fragment of the box (another of its layouts, from an
 * earlier run). The fragments below such a box are those its layout made, as that layout left them. Paint finds the parts it
 * keeps by box, with the fragment each had, and compares the record of each part's own fragment (embi_pshape), so the record
 * leaves these out: the flex and grid items of a container laid out again would be in it on every move of a drag.
 *
 * A layout that does not keep the fragments (the tree built again, or the layout cache dropped) makes the whole record "all":
 * then nothing is known until the next clear. So does a record that grows past its bound.
 *
 * Scroll offsets set between layouts are not in the record: paint compares the offsets of the scroll containers it keeps.
 */
#include "layout/layout_int.h"

#include <string.h>

typedef struct embi_lay_chg embi_lay_chg;

enum { CHG_MAX_BOXES = 1u << 18, CHG_MAX_SNAPS = 1u << 16 };

/* Why a box is in the record, next to the EMBI_LCH_* bits of the map: laid out (CHG_LAID), or changed some other way (a
 * style, element or attribute change, a fragment changed in place: CHG_OTHER). embi_layout_change_of reports EMBI_LCH_LAID for
 * a box that was only laid out. */
enum { CHG_LAID = 16, CHG_OTHER = 32 };

typedef struct chg_snap {
    embi_frag *f;
    const embi_box *box;
    bool ext;
    uint8_t n; /* the bytes of the record kept (the tier of the fragment), 0 for a side record */
    union {
        unsigned char b[sizeof(embi_frag)];
        embi_fext x;
    } u;
} chg_snap;

struct embi_lay_chg {
    bool all;
    uint64_t serial;
    embi_hashmap boxes;   /* embi_box * -> EMBI_LCH_SELF | EMBI_LCH_BELOW, with CHG_LAID | CHG_OTHER for a SELF one */
    embi_hashmap snapped; /* fragment address (+1 for its side record) -> 1: a copy is kept in snaps */
    EMBI_VEC(chg_snap) snaps;
    embi_layout_changes_stats st;
};

static embi_lay_chg *chg_of(embi_lay_doc *ld)
{
    if (ld->chg == nullptr) {
        ld->chg = embi_calloc(1, sizeof *ld->chg);
        embi_hashmap_init(&ld->chg->boxes);
        embi_hashmap_init(&ld->chg->snapped);
        ld->chg->all = true; /* nothing is known before the first clear */
        ld->chg->st.all = true;
    }
    return ld->chg;
}

static void chg_empty(embi_lay_chg *r)
{
    embi_hashmap_clear(&r->boxes);
    embi_hashmap_clear(&r->snapped);
    embi_vec_clear(&r->snaps);
    memset(&r->st, 0, sizeof r->st);
    r->st.all = r->all;
}

static void set_all(embi_lay_chg *r)
{
    if (!r->all) {
        r->all = true;
        chg_empty(r);
    }
}

void embi_lay_chg_all(embi_lay_doc *ld)
{
    set_all(chg_of(ld));
}

void embi_lay_chg_free(embi_lay_doc *ld)
{
    embi_lay_chg *r = ld->chg;
    if (r == nullptr) {
        return;
    }
    embi_hashmap_free(&r->boxes);
    embi_hashmap_free(&r->snapped);
    embi_vec_free(&r->snaps);
    embi_free(r, sizeof *r);
    ld->chg = nullptr;
}

static uint64_t box_key(const embi_box *b)
{
    return (uint64_t)(uintptr_t)b;
}

static uint32_t bits_of(const embi_lay_chg *r, const embi_box *b)
{
    uint64_t v = 0;
    return embi_hashmap_get(&r->boxes, box_key(b), &v) ? (uint32_t)v : 0u;
}

/* Puts b in the record for the reason why (CHG_LAID or CHG_OTHER), and the boxes above it as BELOW. */
static void mark(embi_lay_chg *r, const embi_box *b, uint32_t why)
{
    if (r->all || b == nullptr) {
        return;
    }
    bool added = false;
    uint64_t *v = embi_hashmap_ref(&r->boxes, box_key(b), 0, &added);
    const bool was = (*v & EMBI_LCH_SELF) != 0;
    *v |= EMBI_LCH_SELF | why;
    if (was) {
        return;
    }
    for (const embi_box *p = b->parent; p != nullptr; p = p->parent) {
        v = embi_hashmap_ref(&r->boxes, box_key(p), 0, &added);
        if ((*v & EMBI_LCH_BELOW) != 0) {
            break; /* the boxes above it are marked already */
        }
        *v |= EMBI_LCH_BELOW;
    }
    if (embi_hashmap_len(&r->boxes) > CHG_MAX_BOXES) {
        set_all(r);
    }
}

void embi_lay_chg_laid(embi_lay_doc *ld, const embi_box *b)
{
    embi_lay_chg *r = ld->chg;
    if (r == nullptr || r->all) {
        return;
    }
    r->st.laid++;
    mark(r, b, CHG_LAID);
}

/* The bytes of the record of fragment f (its tier). */
static uint8_t rec_bytes(const embi_frag *f)
{
    if (f->kind == EMBI_FK_TEXT) {
        return (uint8_t)EMBI_FSZ_TEXT;
    }
    if (f->kind == EMBI_FK_LINE) {
        return (uint8_t)EMBI_FSZ_LINE;
    }
    return (uint8_t)(f->inl != 0 ? EMBI_FSZ_INLINE : EMBI_FSZ_FULL);
}

/* Copies the record of f into out with the fields that are the layout cache's bookkeeping, not layout, cleared, and the links
 * that the layout of the parent sets when it places the fragment (parent, next sibling): a fragment the cache gave back is
 * linked into the new fragment of a parent laid out again, which is the placing the record leaves out (see above). */
static void rec_copy(const embi_frag *f, uint8_t n, unsigned char *out)
{
    memcpy(out, f, n);
    embi_frag *g = (embi_frag *)(void *)out;
    g->parent = nullptr;
    g->next = nullptr;
    if (f->kind != EMBI_FK_TEXT) {
        g->logged = 0;
        g->lcmark = 0;
    }
}

void embi_lay_chg_keep(embi_lay_doc *ld, embi_frag *f, bool ext)
{
    embi_lay_chg *r = ld->chg;
    if (r == nullptr || r->all || f == nullptr) {
        return;
    }
    const embi_box *b = f->box;
    if (b != nullptr && (bits_of(r, b) & EMBI_LCH_SELF) != 0) {
        return; /* in the record already (a fragment this run made) */
    }
    bool added = false;
    (void)embi_hashmap_ref(&r->snapped, (uint64_t)(uintptr_t)f + (ext ? 1u : 0u), 1, &added);
    if (!added) {
        return; /* the first copy since the clear is the one to compare with */
    }
    if (r->snaps.len >= CHG_MAX_SNAPS) {
        set_all(r);
        return;
    }
    chg_snap s;
    memset(&s, 0, sizeof s);
    s.f = f;
    s.box = b;
    s.ext = ext;
    if (ext) {
        const embi_fext *x = embi_frag_ext(f);
        if (x == nullptr) {
            mark(r, b, CHG_OTHER);
            return;
        }
        s.u.x = *x;
    } else {
        s.n = rec_bytes(f);
        rec_copy(f, s.n, s.u.b);
    }
    embi_vec_push(&r->snaps, s);
    r->st.snaps++;
}

/* Compares the kept copies with the fragments as they are: the boxes of those that differ go in the record. */
static void resolve(embi_lay_chg *r)
{
    for (uint32_t i = 0; i < r->snaps.len && !r->all; i++) {
        const chg_snap *s = &r->snaps.data[i];
        const embi_frag *f = s->f;
        if (s->box == nullptr || (bits_of(r, s->box) & EMBI_LCH_SELF) != 0) {
            continue;
        }
        bool differ = f->box != s->box;
        if (!differ && s->ext) {
            const embi_fext *x = embi_frag_ext(f);
            differ = x == nullptr || memcmp(x, &s->u.x, sizeof *x) != 0;
        } else if (!differ) {
            unsigned char now[sizeof(embi_frag)];
            uint8_t n = rec_bytes(f);
            differ = n != s->n;
            if (!differ) {
                rec_copy(f, n, now);
                differ = memcmp(now, s->u.b, n) != 0;
            }
        }
        if (differ) {
            r->st.differ++;
            mark(r, s->box, CHG_OTHER);
        }
    }
    embi_hashmap_clear(&r->snapped);
    embi_vec_clear(&r->snaps);
}

static bool kw_is(const embi_style *s, embi_prop_id p, uint16_t kw)
{
    const embi_value *v = embi_style_value(s, p);
    return v != nullptr && v->kind == EMBI_V_KEYWORD && v->kw == kw;
}

/* Whether the paint of a box below b may read the style or fragment of b or of a box above it: a size query container (the cq
 * units of paint) or a box that sets text decorations (painted on the text below it). A container's size does not depend on
 * its content and the decorations read the lines of the text's own block, so this is a margin: such boxes keep the subtree. */
static bool reads_above(const embi_box *b)
{
    for (; b != nullptr; b = b->parent) {
        if (b->el != nullptr && b->pe == 0 && b->style != nullptr &&
            (!kw_is(b->style, EMBI_PROP_text_decoration_line, EMBI_KW_none) ||
             !kw_is(b->style, EMBI_PROP_container_type, EMBI_KW_normal))) {
            return true;
        }
    }
    return false;
}

/* The box of el (or of the nearest element above it that has one) and every box below it; with own_only, of the boxes below
 * only those that hold el's style: el's own (its pseudo-elements, its marker wherever it sits) and the anonymous boxes whose
 * nearest box of an element is el's (incr.c refresh_walk). */
static void mark_element(embi_lay_chg *r, const embi_element *el, bool own_only)
{
    const embi_box *top = nullptr;
    for (const embi_node *n = el != nullptr ? &el->base : nullptr; n != nullptr && top == nullptr; n = n->parent) {
        if (n->type == EMBI_NODE_ELEMENT) {
            top = (const embi_box *)((const embi_element *)n)->box;
        }
    }
    if (top == nullptr) {
        return;
    }
    own_only = own_only && top->el == el && !reads_above(top);
    const embi_box *b = top;
    while (b != nullptr && !r->all) {
        bool own = !own_only || b == top || b->el == el;
        if (!own && b->el == nullptr) {
            const embi_box *a = b->parent;
            while (a != top && a->el == nullptr) {
                a = a->parent;
            }
            own = a->el == el;
        }
        if (own) {
            const uint32_t v = bits_of(r, b);
            r->st.styled += (v & EMBI_LCH_SELF) == 0 ? 1u : 0u;
            if ((v & CHG_OTHER) == 0) {
                mark(r, b, CHG_OTHER);
            }
        }
        if (!embi_box_is_text(b) && b->first != nullptr) {
            b = b->first;
            continue;
        }
        while (b != nullptr && b != top && b->next == nullptr) {
            b = b->parent;
        }
        b = b == nullptr || b == top ? nullptr : b->next;
    }
}

/* Whether el or an element above it has a ::first-line or a ::first-letter (or se is not known): the first line of a block
 * passes into its first in-flow block, so a change of the children of el can move what is on such a line, which paint styles
 * from the block above (a margin: layout lays such lines out again). */
static bool first_line_above(embi_style_engine *se, const embi_element *el)
{
    if (se == nullptr) {
        return true;
    }
    for (const embi_node *n = el != nullptr ? &el->base : nullptr; n != nullptr; n = n->parent) {
        if (n->type != EMBI_NODE_ELEMENT) {
            continue;
        }
        embi_element *e = (embi_element *)(uintptr_t)n;
        if (embi_style_generated(se, e, EMBI_PE_FIRST_LINE) != nullptr ||
            embi_style_generated(se, e, EMBI_PE_FIRST_LETTER) != nullptr) {
            return true;
        }
    }
    return false;
}

/* The properties whose change reaches the boxes below an element only through their layout: the sizes, spacing and placement
 * the element gives its content. The layout of a box below that changes is in the record (laid out again, or its fragment
 * changed in place: the kept copies), and paint reads none of them from the style of a box above the one it paints. */
static bool geometry_prop(embi_prop_id p)
{
    switch (p) {
    case EMBI_PROP_width: case EMBI_PROP_height: case EMBI_PROP_min_width: case EMBI_PROP_min_height:
    case EMBI_PROP_max_width: case EMBI_PROP_max_height: case EMBI_PROP_box_sizing: case EMBI_PROP_aspect_ratio:
    case EMBI_PROP_margin_top: case EMBI_PROP_margin_right: case EMBI_PROP_margin_bottom: case EMBI_PROP_margin_left:
    case EMBI_PROP_padding_top: case EMBI_PROP_padding_right: case EMBI_PROP_padding_bottom: case EMBI_PROP_padding_left:
    case EMBI_PROP_grid_template_columns: case EMBI_PROP_grid_template_rows: case EMBI_PROP_grid_template_areas:
    case EMBI_PROP_grid_auto_columns: case EMBI_PROP_grid_auto_rows: case EMBI_PROP_grid_auto_flow:
    case EMBI_PROP_grid_row_start: case EMBI_PROP_grid_row_end: case EMBI_PROP_grid_column_start:
    case EMBI_PROP_grid_column_end: case EMBI_PROP_column_gap: case EMBI_PROP_row_gap:
    case EMBI_PROP_flex_basis: case EMBI_PROP_flex_grow: case EMBI_PROP_flex_shrink: case EMBI_PROP_flex_direction:
    case EMBI_PROP_flex_wrap: case EMBI_PROP_justify_content: case EMBI_PROP_justify_items: case EMBI_PROP_justify_self:
    case EMBI_PROP_align_content: case EMBI_PROP_align_items: case EMBI_PROP_align_self:
        return true;
    default:
        return false;
    }
}

/* Whether the change of ch reaches no box below the element but through the style the boxes below hold (the style delta then
 * lists the element of each box whose style changed: embi_style_note_change) or through their layout (in the record). Paint
 * reads the style of a box above the one it paints for the decorations a box propagates to the text inside it, for the
 * ::first-line of a block and for the size of a query container (cq units): an element with any of them keeps the whole
 * subtree in the record, as does a change of anything but the element's geometry (geometry_prop). */
static bool change_stays_own(embi_style_engine *se, const embi_style_change *ch)
{
    const embi_style *os = ch->old_style, *ns = (const embi_style *)ch->el->style;
    if (ch->cls != EMBI_SCH_LAYOUT || ch->pseudo || os == nullptr || ns == nullptr || se == nullptr) {
        return false;
    }
    enum { CAP = 8 };
    embi_prop_id ids[CAP];
    const uint32_t n = embi_style_diff_props(os, ns, ids, CAP);
    if (n == 0 || n == CAP) {
        return false;
    }
    for (uint32_t i = 0; i < n; i++) {
        if (!geometry_prop(ids[i])) {
            return false;
        }
    }
    const embi_style *ss[2] = {os, ns};
    for (int i = 0; i < 2; i++) {
        if (!kw_is(ss[i], EMBI_PROP_text_decoration_line, EMBI_KW_none) ||
            !kw_is(ss[i], EMBI_PROP_container_type, EMBI_KW_normal)) {
            return false;
        }
    }
    return embi_style_generated(se, ch->el, EMBI_PE_FIRST_LINE) == nullptr &&
           embi_style_generated(se, ch->el, EMBI_PE_FIRST_LETTER) == nullptr;
}

void embi_lay_chg_delta(embi_lay_doc *ld, embi_style_engine *se, const embi_style_delta *d)
{
    embi_lay_chg *r = ld->chg;
    if (r == nullptr || r->all) {
        return;
    }
    if (d->lost) {
        set_all(r);
        return;
    }
    for (uint32_t i = 0; i < d->nchanges && !r->all; i++) {
        if (d->changes[i].cls > EMBI_SCH_REFRESH) {
            mark_element(r, d->changes[i].el, change_stays_own(se, &d->changes[i]));
        }
    }
    for (uint32_t i = 0; i < d->norigins && !r->all; i++) {
        const embi_style_origin *o = &d->origins[i];
        mark_element(r, o->el, o->bits == EMBI_ORIG_STRUCT && !first_line_above(se, o->el));
    }
}

static embi_lay_doc *doc_of(embi_layout_engine *e, const embi_document *doc)
{
    uint64_t v = 0;
    return e != nullptr && embi_hashmap_get(e->docs, (uint64_t)(uintptr_t)doc, &v) ? (embi_lay_doc *)(uintptr_t)v : nullptr;
}

const embi_layout_changes *embi_layout_changes_get(embi_layout_engine *e, const embi_document *doc, uint64_t *serial)
{
    embi_lay_doc *ld = doc_of(e, doc);
    *serial = 0;
    if (ld == nullptr || ld->chg == nullptr) {
        return nullptr;
    }
    embi_lay_chg *r = ld->chg;
    *serial = r->serial;
    if (r->all) {
        return nullptr;
    }
    resolve(r);
    return r->all ? nullptr : r;
}

static bool laid_by_parent(const embi_box *b)
{
    return b->kind == EMBI_BK_INLINE || b->kind == EMBI_BK_TEXT || b->kind == EMBI_BK_MARKER || b->kind == EMBI_BK_BR ||
           (b->tr != EMBI_TR_NONE && b->tr != EMBI_TR_TABLE);
}

uint32_t embi_layout_change_of(const embi_layout_changes *ch, const embi_box *b)
{
    if (ch == nullptr) {
        return EMBI_LCH_SELF;
    }
    const uint32_t m = bits_of(ch, b);
    uint32_t v = m & (EMBI_LCH_SELF | EMBI_LCH_BELOW);
    if ((m & (CHG_LAID | CHG_OTHER)) == CHG_LAID) {
        v |= EMBI_LCH_LAID;
    }
    /* The boxes whose fragments the layout of a box above them makes (the inline content of a formatting context, the parts of
     * a table) are not laid out on their own: they changed when that box was laid out. */
    for (const embi_box *a = b; (v & EMBI_LCH_SELF) == 0 && a->parent != nullptr && laid_by_parent(a); a = a->parent) {
        v |= bits_of(ch, a->parent) & EMBI_LCH_SELF;
    }
    if (v == 0 && b->parent != nullptr && (bits_of(ch, b->parent) & EMBI_LCH_SELF) != 0) {
        v = EMBI_LCH_MOVED;
    }
    return v;
}

uint64_t embi_layout_changes_clear(embi_layout_engine *e, const embi_document *doc)
{
    embi_lay_doc *ld = doc_of(e, doc);
    if (ld == nullptr) {
        return 0;
    }
    embi_lay_chg *r = chg_of(ld);
    r->all = false;
    chg_empty(r);
    r->serial++;
    return r->serial;
}

void embi_layout_changes_stats_get(embi_layout_engine *e, const embi_document *doc, embi_layout_changes_stats *out)
{
    memset(out, 0, sizeof *out);
    embi_lay_doc *ld = doc_of(e, doc);
    if (ld == nullptr || ld->chg == nullptr) {
        out->all = true;
        return;
    }
    *out = ld->chg->st;
    out->all = ld->chg->all;
    out->boxes = ld->chg->all ? 0u : embi_hashmap_len(&ld->chg->boxes);
}
