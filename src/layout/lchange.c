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
 *     are compared with the fragments as they are now, and the box of one that differs goes in;
 *   - a change of an element's style that is more than custom properties, or of its children, text or attributes (the style
 *     engine's change set, taken by the layout's plan): the element's box and every box below it, since the style of a box is
 *     inherited by the text and anonymous boxes below it. A surgery builds the boxes of most of them again, which are then laid
 *     out; a paint-only change keeps the boxes, whose styles are refreshed in place, and only this tells paint about it.
 * Every box above one in the record is put in it too, so a box that is not in it has nothing below it that is.
 *
 * What does not put a box in the record: the layout of a parent placing a child that the layout cache gave back. It moves the
 * child's fragment and may set its size, margins and flags (flex.c and grid.c stretch an item whose content does not read
 * its height without laying it out again; position.c sets the height an absolutely positioned box fills; every container
 * sets the margins of its children), and the cache may give back another fragment of the box (another of its layouts, from an
 * earlier run). The fragments below such a box are those its layout made, as that layout left them. Paint finds the parts it
 * keeps by fragment and compares the record of each part's own fragment (embi_pshape), so the record leaves these out: the
 * flex and grid items of a container laid out again would be in it on every move of a drag.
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
    embi_hashmap boxes;   /* embi_box * -> EMBI_LCH_SELF | EMBI_LCH_BELOW */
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

/* Puts b in the record, and the boxes above it as BELOW. */
static void mark(embi_lay_chg *r, const embi_box *b)
{
    if (r->all || b == nullptr) {
        return;
    }
    bool added = false;
    uint64_t *v = embi_hashmap_ref(&r->boxes, box_key(b), 0, &added);
    if ((*v & EMBI_LCH_SELF) != 0) {
        return;
    }
    *v |= EMBI_LCH_SELF;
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
    mark(r, b);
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

/* Copies the record of f into out with the fields that are the layout cache's bookkeeping, not layout, cleared. */
static void rec_copy(const embi_frag *f, uint8_t n, unsigned char *out)
{
    memcpy(out, f, n);
    if (f->kind != EMBI_FK_TEXT) {
        embi_frag *g = (embi_frag *)(void *)out;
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
            mark(r, b);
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
            mark(r, s->box);
        }
    }
    embi_hashmap_clear(&r->snapped);
    embi_vec_clear(&r->snaps);
}

/* The box of el (or of the nearest element above it that has one) and every box below it. */
static void mark_element(embi_lay_chg *r, const embi_element *el)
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
    const embi_box *b = top;
    while (b != nullptr && !r->all) {
        if ((bits_of(r, b) & EMBI_LCH_SELF) == 0) {
            r->st.styled++;
            mark(r, b);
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

void embi_lay_chg_delta(embi_lay_doc *ld, const embi_style_delta *d)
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
            mark_element(r, d->changes[i].el);
        }
    }
    for (uint32_t i = 0; i < d->norigins && !r->all; i++) {
        mark_element(r, d->origins[i].el);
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
    uint32_t v = bits_of(ch, b);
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
