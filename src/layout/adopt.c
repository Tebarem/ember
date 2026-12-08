/*
 * Out-of-flow children that come back (box.c embi_lay_rebuild_oof). A page that rebuilds a list of absolutely positioned
 * rows on every frame (a virtual list: the rows in view are made again as new elements and put in place of the old ones)
 * replaces each row with one that equals it. The host of out-of-flow boxes keeps its box and the layouts above it
 * (embi_lay_oof_host); this keeps the rows too: a new child whose element subtree equals an old child's in everything the
 * box build and layout read takes the old child's boxes, and with them the layouts the cache holds of them (lcache.c),
 * instead of boxes of its own that are laid out from nothing.
 *
 * The proof of equality has two parts.
 *   - The DOM. Layout reads the styles of the boxes and, besides, the element tree itself: attributes (lang, the span of a
 *     table cell, the type of a button, an image's sources), element names and the text of text nodes. The old elements may
 *     already be freed when the new ones come (a detached subtree goes when its last script reference does), so they are
 *     never read here: when a child is built by this path, a 128-bit digest of its element subtree is kept with its box
 *     (two independent 64-bit hashes over the node types, element names and namespaces, every attribute's name, namespace
 *     and value, the text of character data, and the shape of the tree). A new child is a candidate for an old one only
 *     when its digest, computed now, is the old one's. Any update that builds boxes inside a child again, or changes the
 *     layouts the cache holds of it, forgets the digests of the boxes above (embi_lay_lc_dirty), so a digest always
 *     describes the DOM the box subtree was built from.
 *   - The boxes. The new child's boxes are built as usual and compared with the old child's, box by box in tree order:
 *     kind, flags (those the build sets), table role, pseudo-element, style (by address: computed styles are interned) and
 *     text length, the natural size of replaced boxes, and the elements, which must correspond one to one (the old
 *     element pointers are compared, never followed). The build is a function of the DOM subtree, the styles and the
 *     context of the host, which both children share, so equal boxes are what a build gives the new child.
 *   - The DOM above. The one thing layout reads from the elements above the child rather than from styles is the lang
 *     attribute (embi_lay_lang: shaping and case mapping); the digest covers the nearest one above the child as well, so
 *     a lang that changed on the host or an ancestor since the old child was built keeps the old child from being taken
 *     (dir reaches layout through the styles, which the boxes compare).
 * Children that hold a form control, a replaced element other than an svg root (an image or a frame has state outside
 * the DOM), a foreignObject, or a box in the counters (a list marker, counter() or quotes in generated content: its text
 * depends on the boxes before the child) are not taken, nor one whose fragments ever got a scroll offset (it lives in the
 * fragment, not in the DOM: embi_lay_adopt_scrolled forgets the digest).
 *
 * Taking the old child: each old box gets its new element (and a text box the new text, the same bytes), each new element
 * points to its old box, and the old child takes the new one's place among the host's children. The layout cache keeps
 * the entries of the old boxes; those of the old children nothing took end (embi_lay_lc_kill_subtree).
 *
 * Without a build (embi_lay_oof_fast). The build is a function of its inputs: the DOM subtree, the styles it reads, the
 * context of the host and a few settings. A child taken or built here keeps, beside its digest, a recipe of how its boxes
 * came from those inputs: for each element in tree order whether the build made it a box (and which), left it out by its
 * style (display: none) or never looked at it (below a display: none or an svg root, or, in a build without SVG support,
 * an SVG element); for each box its element and, for a text box, the text node and offset its bytes are in. A recipe is
 * only kept for a child whose build read nothing but the
 * elements, their styles and the DOM (embi_lay_build_plain: no counter, list item, display: contents, generated or image
 * content, pseudo-element box, form control, foreignObject). When the host's own box is what its build gives it
 * (embi_lay_oof_fast_host) and every element child of the host has the digest of an old child with a recipe, and each
 * element of the new child that the build makes a box of has the style of that box (and no pseudo-element style), and each
 * it leaves out by its style still has display: none, the build would give the old child's boxes again: the new elements
 * and texts go into the old boxes as the recipe says, and nothing is built or compared box by box.
 */
#ifndef EMBER_SVG
#error "EMBER_SVG must be defined to 0 or 1 (CMakeLists.txt adds it for every target)"
#endif
#include "layout_int.h"

#include <string.h>

/* The largest child (in boxes) that is compared; a bigger one is built and laid out as a new child. */
#define ADOPT_MAX_BOXES 1024u

static bool g_adopt_on = true;
static bool g_fast_on = true;

void embi_lay_set_adopt_enabled(bool on)
{
    g_adopt_on = on;
}

void embi_lay_set_oof_fast_enabled(bool on)
{
    g_fast_on = on;
}

bool embi_lay_adopt_enabled(void)
{
    return g_adopt_on;
}

typedef struct adopt_fp {
    uint64_t a, b;
} adopt_fp;

/* The two halves of the digest are two independent streams of the words fed in order, with their own constants and their
 * own way of taking a word in. Neither step can be brought back to a fixed state by a word: the first is a bijection of the
 * state for each word (a rotation, the word, an odd multiplier), and the second keeps the old state beside the multiply-fold
 * (as embi_hash_bytes) it adds, so a word that zeroes the fold's operand leaves the state rotated, not reset. The page
 * chooses the words (texts, attribute values), and the digest alone answers for the elements being equal. Inline: a digest
 * is taken of every new child on every rebuild of a list, word by word. */
static inline uint64_t fp_fold(uint64_t a, uint64_t b)
{
#if defined(__SIZEOF_INT128__)
    unsigned __int128 p = (unsigned __int128)a * b;
    return (uint64_t)p ^ (uint64_t)(p >> 64);
#else
    uint64_t ha = a >> 32, la = (uint32_t)a, hb = b >> 32, lb = (uint32_t)b;
    uint64_t rh = ha * hb, rm0 = ha * lb, rm1 = hb * la, rl = la * lb;
    uint64_t t = rl + (rm0 << 32), c = t < rl;
    uint64_t lo = t + (rm1 << 32);
    c += lo < t;
    return lo ^ (rh + (rm0 >> 32) + (rm1 >> 32) + c);
#endif
}

static inline void fp_mix(adopt_fp *h, uint64_t v)
{
    h->a = (((h->a << 27) | (h->a >> 37)) ^ v) * 0x8ebc6af09c88c6e3ull + 0x2d358dccaa6c78a5ull;
    h->b = fp_fold(h->b + (v ^ 0x589965cc75374cc3ull), 0xe7037ed1a0b428dbull) ^ ((h->b << 23) | (h->b >> 41));
}

static void fp_bytes(adopt_fp *h, const void *p, size_t n, bool wide)
{
    fp_mix(h, ((uint64_t)n << 1) | (wide ? 1u : 0u));
    const unsigned char *s = p;
    if (n >= 32u) {
        /* A long text (an svg path, a name) goes in by two lanes, its words taken in turn: the steps of each lane depend on
         * that lane's alone, so the two run side by side. The second lane starts from another state and goes into the first
         * at the end, both halves. */
        adopt_fp g = {h->a ^ 0x452821e638d01377ull, h->b ^ 0xbe5466cf34e90c6cull};
        for (; n >= 16u; s += 16, n -= 16u) {
            uint64_t w0, w1;
            memcpy(&w0, s, 8);
            memcpy(&w1, s + 8, 8);
            fp_mix(h, w0);
            fp_mix(&g, w1);
        }
        fp_mix(h, g.a);
        fp_mix(h, g.b);
    }
    for (; n >= 8u; s += 8, n -= 8u) {
        uint64_t w;
        memcpy(&w, s, 8);
        fp_mix(h, w);
    }
    if (n != 0) {
        uint64_t w = 0;
        memcpy(&w, s, n);
        fp_mix(h, w); /* (the length is in: the zero bytes after the tail are not ambiguous) */
    }
}

static void fp_dstr(adopt_fp *h, embi_dstr d)
{
    fp_bytes(h, d.ptr, d.wide ? (size_t)d.len * 2u : d.len, d.wide);
}

/* The digest of the element subtree of top: every node in tree order with the steps between them. */
static adopt_fp dom_fp(const embi_element *top)
{
    adopt_fp h = {0x6a09e667f3bcc908ull, 0xbb67ae8584caa73bull};
    const embi_node *root = &top->base;
    const embi_node *n = root;
    for (;;) {
        fp_mix(&h, 0x100u | n->type);
        if (n->type == EMBI_NODE_ELEMENT) {
            const embi_element *el = (const embi_element *)n;
            fp_mix(&h, ((uint64_t)n->extra << 32) | n->name);
            fp_mix(&h, ((uint64_t)el->prefix << 32) | (el->attrs != nullptr ? el->attrs->ns_uri : 0u));
            uint32_t na = embi_el_attr_count(el);
            fp_mix(&h, na);
            for (uint32_t i = 0; i < na; i++) {
                const embi_attr *a = embi_el_attr_at(el, i);
                fp_mix(&h, ((uint64_t)a->name << 32) | a->prefix);
                fp_mix(&h, ((uint64_t)a->ns_uri << 8) | a->ns);
                fp_dstr(&h, a->value);
            }
        } else if (n->type == EMBI_NODE_TEXT || n->type == EMBI_NODE_COMMENT || n->type == EMBI_NODE_PI) {
            fp_mix(&h, n->name);
            fp_dstr(&h, ((const embi_chardata *)n)->data);
        } else {
            fp_mix(&h, n->name);
        }
        if (n->first_child != nullptr) {
            fp_mix(&h, 0xD0u);
            n = n->first_child;
            continue;
        }
        while (n != root && n->next == nullptr) {
            fp_mix(&h, 0xE0u);
            n = n->parent;
        }
        if (n == root) {
            return h;
        }
        n = n->next;
    }
}

/* The nearest lang attribute above el (of its parent and the parent's ancestors), as embi_lay_lang finds it; nullptr when
 * there is none. */
static const embi_attr *lang_above(const embi_element *el)
{
    const embi_atom la = embi_atom_intern("lang", 4);
    for (const embi_node *p = el->base.parent; p != nullptr && embi_is_element(p); p = p->parent) {
        const embi_attr *a = embi_el_find_attr((const embi_element *)p, EMBI_NS_NULL, 0, la);
        if (a != nullptr) {
            return a;
        }
    }
    return nullptr;
}

static bool fp_get(const embi_lay_doc *ld, const embi_box *b, adopt_fp *out)
{
    return embi_hashmap_get(&ld->adopt_fa, (uint64_t)(uintptr_t)b, &out->a) &&
           embi_hashmap_get(&ld->adopt_fb, (uint64_t)(uintptr_t)b, &out->b);
}

static void fp_put(embi_lay_doc *ld, const embi_box *b, adopt_fp f)
{
    if (!embi_hashmap_put(&ld->adopt_fa, (uint64_t)(uintptr_t)b, f.a) ||
        !embi_hashmap_put(&ld->adopt_fb, (uint64_t)(uintptr_t)b, f.b)) {
        embi_lay_adopt_forget(ld, b); /* (out of memory: the child just has no digest) */
    }
}

/* ------------------------------------------------------------------ recipes */

enum { RC_NONE = 0xFFFFu, /* (ek: left out by its style; bel: no element; btn: the bytes are the box's own) */
       RC_SKIP = 0xFFFEu, /* (ek: never looked at) */
       RC_MAX = 1024u };

typedef struct adopt_rc {
    uint16_t ne, nb, nt; /* the elements, boxes and text nodes of the child */
    uint16_t depth;      /* the deepest element below the child's */
    uint32_t text_max;   /* embi_lay_text_max when it was made */
    bool xf, sticky;     /* what the build sets in the document state for these boxes */
    uint16_t *ek;        /* [ne] the index of the element's box, RC_NONE, RC_SKIP */
    uint16_t *bel;       /* [nb] the index of the box's element, RC_NONE */
    uint16_t *btn;       /* [nb] the index of the text node a text box's bytes are in, RC_NONE */
    uint32_t *boff;      /* [nb] ... and their offset in it */
} adopt_rc;

static size_t rc_size(uint32_t ne, uint32_t nb)
{
    return sizeof(adopt_rc) + sizeof(uint32_t) * nb + sizeof(uint16_t) * (ne + 2u * nb);
}

static void rc_drop(embi_lay_doc *ld, const embi_box *b)
{
    uint64_t v = 0;
    if (embi_hashmap_len(&ld->adopt_rc) == 0 || !embi_hashmap_get(&ld->adopt_rc, (uint64_t)(uintptr_t)b, &v)) {
        return;
    }
    adopt_rc *r = (adopt_rc *)(uintptr_t)v;
    const size_t n = rc_size(r->ne, r->nb);
    ld->adopt_rc_bytes -= n;
    embi_free(r, n);
    (void)embi_hashmap_remove(&ld->adopt_rc, (uint64_t)(uintptr_t)b);
}

static void rc_clear(embi_lay_doc *ld)
{
    uint64_t k = 0, v = 0;
    for (embi_hashmap_iter it = embi_hashmap_iter_begin(&ld->adopt_rc); embi_hashmap_iter_next(&it, &k, &v);) {
        adopt_rc *r = (adopt_rc *)(uintptr_t)v;
        embi_free(r, rc_size(r->ne, r->nb));
    }
    embi_hashmap_clear(&ld->adopt_rc);
    ld->adopt_rc_bytes = 0;
}

void embi_lay_adopt_forget(embi_lay_doc *ld, const embi_box *b)
{
    if (embi_hashmap_len(&ld->adopt_fa) == 0) {
        return;
    }
    (void)embi_hashmap_remove(&ld->adopt_fa, (uint64_t)(uintptr_t)b);
    (void)embi_hashmap_remove(&ld->adopt_fb, (uint64_t)(uintptr_t)b);
    rc_drop(ld, b);
}

void embi_lay_adopt_forget_up(embi_lay_doc *ld, const embi_box *b)
{
    if (embi_hashmap_len(&ld->adopt_fa) == 0) {
        return;
    }
    for (; b != nullptr; b = b->parent) {
        embi_lay_adopt_forget(ld, b);
    }
}

void embi_lay_adopt_scrolled(embi_lay_doc *ld, const embi_frag *f, float sx, float sy)
{
    if ((sx != 0.0f || sy != 0.0f) && f != nullptr && f->box != nullptr) {
        embi_lay_adopt_forget_up(ld, f->box);
    }
}

void embi_lay_adopt_clear(embi_lay_doc *ld)
{
    embi_hashmap_clear(&ld->adopt_fa);
    embi_hashmap_clear(&ld->adopt_fb);
    rc_clear(ld);
}

static void scratch_free(embi_lay_doc *ld);

void embi_lay_adopt_free(embi_lay_doc *ld)
{
    rc_clear(ld);
    scratch_free(ld);
    embi_hashmap_free(&ld->adopt_fa);
    embi_hashmap_free(&ld->adopt_fb);
    embi_hashmap_free(&ld->adopt_rc);
}

size_t embi_lay_adopt_bytes(const embi_lay_doc *ld)
{
    return ((size_t)ld->adopt_fa.cap + ld->adopt_fb.cap + ld->adopt_rc.cap) * sizeof(embi_hash_slot) + ld->adopt_rc_bytes;
}

/* The flags the box build sets (the others are what layouts found out about the box and its content: EMBI_BF2_LSTRIM is
 * set by the inline layout from the boxes around a text and their styles, which are equal here, and a new box has not been
 * laid out yet). */
#define ADOPT_F2 (EMBI_BF2_CONTROL | EMBI_BF2_BUTTON | EMBI_BF2_NOSTART | EMBI_BF2_NOEND | EMBI_BF2_CTR | EMBI_BF2_CHROME | \
                  EMBI_BF2_NOSIZE | EMBI_BF2_SVGFO | EMBI_BF2_CALCSIZE)
#define ADOPT_TF (EMBI_TF_CLAMP | EMBI_TF_MC | EMBI_TF_CTLBASE)

typedef struct adopt_pairs {
    EMBI_VEC(embi_box *) ob; /* the old boxes, in tree order */
    EMBI_VEC(embi_box *) nb; /* the new ones */
    EMBI_VEC(const embi_element *) oe; /* the elements of the old boxes, each once ... */
    EMBI_VEC(embi_element *) ne;       /* ... and the new elements they stand for */
} adopt_pairs;

/* Whether the element of an old box corresponds to the element of the new one (each old element to one new element). */
static bool same_el(adopt_pairs *p, const embi_element *o, embi_element *n)
{
    if ((o == nullptr) != (n == nullptr)) {
        return false;
    }
    if (o == nullptr) {
        return true;
    }
    /* the boxes of an element come together in tree order: look from the newest element back */
    for (uint32_t i = p->oe.len; i-- > 0;) {
        if (p->oe.data[i] == o) {
            return p->ne.data[i] == n;
        }
        if (p->ne.data[i] == n) {
            return false;
        }
    }
    embi_vec_push(&p->oe, o);
    embi_vec_push(&p->ne, n);
    return true;
}

static bool same_f(float a, float b)
{
    return memcmp(&a, &b, sizeof a) == 0;
}

/* A box this path does not take: its layout or its paint reads state that is not in the DOM subtree or the styles. (A scroll
 * container is taken: a child any of whose fragments gets a scroll offset loses its digest, embi_lay_adopt_scrolled.) */
static bool refused(const embi_box *b)
{
    /* (the text of a marker, counter() and quotes depends on the boxes before the child: EMBI_BF2_CTR) */
    if ((b->flags2 & (EMBI_BF2_CONTROL | EMBI_BF2_BUTTON | EMBI_BF2_CHROME | EMBI_BF2_SVGFO | EMBI_BF2_CTR)) != 0 ||
        b->kind == EMBI_BK_MARKER) {
        return true;
    }
    if (b->kind == EMBI_BK_REPLACED || (b->flags & EMBI_BF_REPLACED) != 0) {
        const embi_element *el = b->el;
        return el == nullptr || el->base.extra != EMBI_NS_SVG || el->base.name != EMBI_ATOM_svg || b->pe != 0;
    }
    return false;
}

/* Compares the old child's boxes with the new child's, collecting the pairs. */
static bool boxes_equal(embi_box *ot, embi_box *nt, adopt_pairs *p)
{
    embi_box *o = ot, *n = nt;
    for (;;) {
        if (p->ob.len >= ADOPT_MAX_BOXES || o->kind != n->kind || o->pe != n->pe || o->tr != n->tr || o->style != n->style ||
            ((o->flags ^ n->flags) & (uint16_t)~EMBI_BF_INTR) != 0 || ((o->flags2 ^ n->flags2) & ADOPT_F2) != 0 ||
            ((o->tflags ^ n->tflags) & ADOPT_TF) != 0 || refused(n) || !same_el(p, o->el, n->el)) {
            return false;
        }
        embi_vec_push(&p->ob, o);
        embi_vec_push(&p->nb, n);
        if (embi_box_is_text(n)) {
            if (o->text_len != n->text_len) {
                return false;
            }
        } else {
            if ((n->kind == EMBI_BK_REPLACED || (n->flags & EMBI_BF_REPLACED) != 0) &&
                (!same_f(o->rw, n->rw) || !same_f(o->rh, n->rh))) {
                return false;
            }
            if ((o->first == nullptr) != (n->first == nullptr)) {
                return false;
            }
            if (n->first != nullptr) {
                o = o->first;
                n = n->first;
                continue;
            }
        }
        while (n != nt && n->next == nullptr) {
            if (o->next != nullptr || o == ot) {
                return false;
            }
            o = o->parent;
            n = n->parent;
        }
        if (n == nt) {
            return o == ot;
        }
        if (o == ot || o->next == nullptr) {
            return false;
        }
        o = o->next;
        n = n->next;
    }
}

/* Every element of the new child that has a box points to one of its own boxes (an inline split around a block points to
 * the block, which is another element's box: such a child is not taken). */
static bool slots_own(const embi_element *top)
{
    const embi_node *root = &top->base;
    for (const embi_node *x = root; x != nullptr; x = embi_next_in_tree(root, x)) {
        if (x->type == EMBI_NODE_ELEMENT) {
            const embi_box *b = ((const embi_element *)x)->box;
            if (b != nullptr && b->el != (const embi_element *)x) {
                return false;
            }
        }
    }
    return true;
}

/* The old child takes the new child's elements: the pairs are those of boxes_equal. */
static void take(adopt_pairs *p)
{
    for (uint32_t i = 0; i < p->ob.len; i++) {
        embi_box *o = p->ob.data[i], *n = p->nb.data[i];
        if (n->el != nullptr && n->el->box == n) {
            n->el->box = o;
        }
        o->el = n->el;
        if (embi_box_is_text(n)) {
            o->text = n->text; /* the same bytes: the old ones may point into a text node that is gone */
        }
    }
}

static void pairs_clear(adopt_pairs *p)
{
    embi_vec_clear(&p->ob);
    embi_vec_clear(&p->nb);
    embi_vec_clear(&p->oe);
    embi_vec_clear(&p->ne);
}

static void pairs_free(adopt_pairs *p)
{
    embi_vec_free(&p->ob);
    embi_vec_free(&p->nb);
    embi_vec_free(&p->oe);
    embi_vec_free(&p->ne);
}

/* ------------------------------------------------------------------ taking children back without a build */

/* The pseudo-elements the build makes boxes of (box.c). */
#define BUILT_PSEUDOS ((1u << EMBI_PE_BEFORE) | (1u << EMBI_PE_AFTER) | (1u << EMBI_PE_MARKER) | (1u << EMBI_PE_FIRST_LETTER))

typedef struct adopt_take {
    embi_box *o;
    const adopt_rc *r;
    uint32_t e0, t0, b0; /* where the child's elements, texts and old boxes start in the scratch lists */
} adopt_take;

/* The lists the recipes are made and read with (kept with the document state between updates). */
typedef struct adopt_scratch {
    EMBI_VEC(embi_box *) b;
    EMBI_VEC(embi_element *) e;
    EMBI_VEC(const embi_chardata *) t;
    EMBI_VEC(adopt_take) k;
    EMBI_VEC(embi_box *) olds;
    EMBI_VEC(uint8_t) used;
    EMBI_VEC(uint32_t) onext;
} adopt_scratch;

static adopt_scratch *scratch(embi_lay_doc *ld)
{
    if (ld->adopt_scr == nullptr) {
        ld->adopt_scr = embi_calloc(1, sizeof(adopt_scratch));
    }
    adopt_scratch *s = ld->adopt_scr;
    embi_vec_clear(&s->b);
    embi_vec_clear(&s->e);
    embi_vec_clear(&s->t);
    embi_vec_clear(&s->k);
    embi_vec_clear(&s->olds);
    embi_vec_clear(&s->used);
    embi_vec_clear(&s->onext);
    return s;
}

static void scratch_free(embi_lay_doc *ld)
{
    adopt_scratch *s = ld->adopt_scr;
    if (s == nullptr) {
        return;
    }
    embi_vec_free(&s->b);
    embi_vec_free(&s->e);
    embi_vec_free(&s->t);
    embi_vec_free(&s->k);
    embi_vec_free(&s->olds);
    embi_vec_free(&s->used);
    embi_vec_free(&s->onext);
    embi_free(s, sizeof *s);
    ld->adopt_scr = nullptr;
}

/* Appends the boxes of the subtree of top in tree order (false past RC_MAX of them). */
static bool boxes_of(adopt_scratch *s, embi_box *top)
{
    const uint32_t b0 = s->b.len;
    for (embi_box *b = top;;) {
        if (s->b.len - b0 >= RC_MAX) {
            return false;
        }
        embi_vec_push(&s->b, b);
        if (!embi_box_is_text(b) && b->first != nullptr) {
            b = b->first;
            continue;
        }
        while (b != top && b->next == nullptr) {
            b = b->parent;
        }
        if (b == top) {
            return true;
        }
        b = b->next;
    }
}

/* Appends the elements and the text nodes of the subtree of top in tree order (false past RC_MAX of either). */
static bool dom_of(adopt_scratch *s, embi_element *top)
{
    const uint32_t e0 = s->e.len, t0 = s->t.len;
    const embi_node *root = &top->base;
    for (embi_node *x = &top->base; x != nullptr; x = embi_next_in_tree(root, x)) {
        if (x->type == EMBI_NODE_ELEMENT) {
            if (s->e.len - e0 >= RC_MAX) {
                return false;
            }
            embi_vec_push(&s->e, (embi_element *)x);
        } else if (x->type == EMBI_NODE_TEXT) {
            if (s->t.len - t0 >= RC_MAX) {
                return false;
            }
            embi_vec_push(&s->t, (const embi_chardata *)x);
        }
    }
    return true;
}

static uint16_t index_of_el(embi_element *const *list, uint32_t n, const embi_element *el, uint32_t from)
{
    for (uint32_t i = from < n ? from : 0; i < n; i++) {
        if (list[i] == el) {
            return (uint16_t)i;
        }
    }
    for (uint32_t i = 0; i < from && i < n; i++) {
        if (list[i] == el) {
            return (uint16_t)i;
        }
    }
    return RC_NONE;
}

/* Makes the recipe of top, a child of a host just built or taken (its boxes are those of its element's subtree), or
 * leaves it without one when its build read more than the recipe holds. */
static void rc_record(embi_lctx *c, adopt_scratch *s, embi_box *top)
{
    embi_lay_doc *ld = c->ld;
    rc_drop(ld, top);
    embi_element *te = top->el;
    if (te == nullptr || top->pe != 0 || te->box != top) {
        return;
    }
    embi_vec_clear(&s->b);
    embi_vec_clear(&s->e);
    embi_vec_clear(&s->t);
    if (!boxes_of(s, top) || !dom_of(s, te)) {
        return;
    }
    const uint32_t ne = s->e.len, nb = s->b.len;
    const size_t sz = rc_size(ne, nb);
    adopt_rc *r = embi_alloc(sz);
    r->boff = (uint32_t *)(void *)(r + 1);
    r->ek = (uint16_t *)(void *)(r->boff + nb);
    r->bel = r->ek + ne;
    r->btn = r->bel + nb;
    r->ne = (uint16_t)ne;
    r->nb = (uint16_t)nb;
    r->nt = (uint16_t)s->t.len;
    r->depth = 0;
    r->text_max = embi_lay_text_max();
    r->xf = r->sticky = false;
    embi_element *const *els = s->e.data;
    bool ok = true;
    for (uint32_t i = 0; ok && i < ne; i++) {
        embi_element *el = s->e.data[i];
#if !EMBER_SVG
        if (el->base.extra == EMBI_NS_SVG) {
            /* without SVG support the build makes no box of an SVG element, whatever its style, and never looks below
             * it (box.c build_element_body); the namespace is in the digest */
            r->ek[i] = RC_SKIP;
            ok = el->box == nullptr;
            continue;
        }
#endif
        if (embi_lay_build_fo(el)) {
            ok = false;
            break;
        }
        uint32_t d = 0;
        for (const embi_node *p = &el->base; p != &te->base; p = p->parent) {
            d++;
        }
        r->depth = d > r->depth ? (uint16_t)d : r->depth;
        if (i > 0) {
            /* below an element the build left out, or below an svg root (only its foreignObjects are looked for): never
             * looked at */
            const uint16_t pi = index_of_el(els, i, (const embi_element *)el->base.parent, i - 1u);
            if (pi == RC_NONE) {
                ok = false;
                break;
            }
            const uint16_t pk = r->ek[pi];
            if (pk == RC_NONE || pk == RC_SKIP || s->b.data[pk]->kind == EMBI_BK_REPLACED) {
                r->ek[i] = RC_SKIP;
                ok = el->box == nullptr;
                continue;
            }
        }
        const int plain = embi_lay_build_plain(c, el);
        if (plain < 0) {
            ok = false;
        } else if (plain == 1) {
            r->ek[i] = RC_NONE;
            ok = el->box == nullptr;
        } else {
            const embi_box *eb = el->box;
            uint16_t bi = RC_NONE;
            for (uint32_t m = 0; eb != nullptr && m < nb; m++) {
                if (s->b.data[m] == eb) {
                    bi = (uint16_t)m;
                    break;
                }
            }
            ok = bi != RC_NONE && eb->el == el && eb->style == el->style;
            r->ek[i] = bi;
        }
    }
    uint32_t hint = 0;
    for (uint32_t m = 0; ok && m < nb; m++) {
        const embi_box *b = s->b.data[m];
        r->bel[m] = RC_NONE;
        r->btn[m] = RC_NONE;
        r->boff[m] = 0;
        if (refused(b)) {
            ok = false;
            break;
        }
        if (b->el != nullptr) {
            r->bel[m] = index_of_el(els, ne, b->el, hint);
            if (r->bel[m] == RC_NONE) {
                ok = false;
                break;
            }
            hint = r->bel[m];
        }
        if (embi_box_is_text(b)) {
            const uintptr_t tp = (uintptr_t)b->text;
            for (uint32_t t = 0; tp != 0 && t < s->t.len; t++) {
                const embi_dstr d = s->t.data[t]->data;
                const uintptr_t p0 = (uintptr_t)d.ptr;
                if (!d.wide && d.len > 0 && tp >= p0 && tp < p0 + d.len) {
                    r->btn[m] = (uint16_t)t; /* the build pointed it at the DOM text */
                    r->boff[m] = (uint32_t)(tp - p0);
                    break;
                }
            }
        } else if (b->style != nullptr) {
            const embi_lay_ssum *sm = embi_lay_ssum_of(c, b->style);
            r->xf = r->xf || sm->xf;
            r->sticky = r->sticky || sm->pos == EMBI_KW_sticky;
        }
    }
    if (!ok || !embi_hashmap_put(&ld->adopt_rc, (uint64_t)(uintptr_t)top, (uint64_t)(uintptr_t)r)) {
        embi_free(r, sz);
        return;
    }
    ld->adopt_rc_bytes += sz;
}

/* Whether the old child o, with the recipe r, is what a build of the new child k gives (the digests are equal): appends
 * the lists the taking reads. */
static bool fast_child(embi_lctx *c, adopt_scratch *s, embi_element *k, embi_box *o, const adopt_rc *r)
{
    if (r->text_max != embi_lay_text_max() || (uint64_t)c->bdepth + r->depth + 4u >= c->max_depth) {
        return false;
    }
    const uint32_t e0 = s->e.len, t0 = s->t.len, b0 = s->b.len;
    if (!dom_of(s, k) || s->e.len - e0 != r->ne || s->t.len - t0 != r->nt || !boxes_of(s, o) || s->b.len - b0 != r->nb) {
        return false;
    }
    embi_element *const *ke = s->e.data + e0;
    embi_box *const *ob = s->b.data + b0;
    for (uint32_t i = 0; i < r->ne; i++) {
        const uint16_t x = r->ek[i];
        embi_element *el = ke[i];
        if (x == RC_SKIP) {
            continue;
        }
        if (x == RC_NONE) {
            if (el->style == nullptr || embi_lay_ssum_of(c, el->style)->disp != EMBI_KW_none) {
                return false;
            }
            continue;
        }
        if (el->style != ob[x]->style || (!c->no_pseudo && (embi_style_generated_kinds(c->style, el) & BUILT_PSEUDOS) != 0)) {
            return false;
        }
    }
    embi_vec_push(&s->k, ((adopt_take){o, r, e0, t0, b0}));
    return true;
}

static bool fp_eq(const embi_lay_doc *ld, const embi_box *o, adopt_fp f)
{
    adopt_fp of;
    return fp_get(ld, o, &of) && of.a == f.a && of.b == f.b;
}

int embi_lay_oof_fast(embi_lctx *c, embi_element *el, embi_box *old)
{
    embi_lay_doc *ld = c->ld;
    if (!g_adopt_on || !g_fast_on || embi_hashmap_len(&ld->adopt_rc) == 0 || old->first == nullptr ||
        !embi_lay_oof_fast_host(c, el, old)) {
        return EMBI_OOF_NONE;
    }
    adopt_scratch *s = scratch(ld);
    for (embi_box *k = old->first; k != nullptr; k = k->next) {
        embi_vec_push(&s->olds, k);
        embi_vec_push(&s->used, (uint8_t)0);
    }
    embi_hashmap byfp; /* (as in embi_lay_oof_adopt: made at the first child the old child at its place does not match) */
    embi_hashmap_init(&byfp);
    bool indexed = false;
    const embi_attr *lang = nullptr;
    bool lang_known = false;
    uint32_t nnew = 0, in_place = 0;
    bool same = true, ok = true;
    for (embi_node *n = el->base.first_child; ok && n != nullptr; n = n->next) {
        if (n->type == EMBI_NODE_TEXT) {
            ok = false; /* (the build makes text boxes of it, or drops it with the run it is in) */
            break;
        }
        if (n->type != EMBI_NODE_ELEMENT) {
            continue;
        }
        embi_element *k = (embi_element *)n;
        if (k->style == nullptr) {
            ok = false;
            break;
        }
        adopt_fp f = dom_fp(k);
        if (!lang_known) {
            lang_known = true;
            lang = lang_above(k);
        }
        fp_mix(&f, lang != nullptr ? 0xA1u : 0xA0u);
        if (lang != nullptr) {
            fp_dstr(&f, lang->value);
        }
        uint32_t oi = UINT32_MAX;
        if (nnew < s->olds.len && s->used.data[nnew] == 0 && fp_eq(ld, s->olds.data[nnew], f)) {
            oi = nnew;
            in_place++;
        } else {
            if (!indexed) {
                indexed = true;
                for (uint32_t i = 0; i < s->olds.len; i++) {
                    uint64_t chain = 0;
                    adopt_fp of;
                    bool has = fp_get(ld, s->olds.data[i], &of);
                    embi_vec_push(&s->onext, has && embi_hashmap_get(&byfp, of.a, &chain) ? (uint32_t)chain : 0u);
                    if (has) {
                        (void)embi_hashmap_put(&byfp, of.a, i + 1u);
                    }
                }
            }
            uint64_t v = 0;
            bool any = embi_hashmap_len(&byfp) != 0 && embi_hashmap_get(&byfp, f.a, &v);
            for (uint32_t i = any ? (uint32_t)v : 0u; i != 0; i = s->onext.data[i - 1u]) {
                if (s->used.data[i - 1u] == 0 && i - 1u != nnew && fp_eq(ld, s->olds.data[i - 1u], f)) {
                    oi = i - 1u;
                    break;
                }
            }
        }
        uint64_t rv = 0;
        if (oi == UINT32_MAX || !embi_hashmap_get(&ld->adopt_rc, (uint64_t)(uintptr_t)s->olds.data[oi], &rv) ||
            !embi_lay_oof_child(s->olds.data[oi]) ||
            !fast_child(c, s, k, s->olds.data[oi], (const adopt_rc *)(uintptr_t)rv)) {
            ok = false;
            break;
        }
        s->used.data[oi] = 1;
        same = same && oi == nnew;
        nnew++;
    }
    embi_hashmap_free(&byfp);
    if (!ok || nnew == 0 || !embi_lay_rebuild_pre(c, el, old)) {
        return EMBI_OOF_NONE;
    }
    /* Taking: the elements and texts of each new child go into the old child's boxes, and the old children nothing took end
     * (as embi_lay_oof_adopt leaves them). */
    embi_box *head = nullptr, *tail = nullptr;
    uint64_t nboxes = 0;
    for (uint32_t j = 0; j < s->k.len; j++) {
        const adopt_take *t = &s->k.data[j];
        const adopt_rc *r = t->r;
        embi_element *const *ke = s->e.data + t->e0;
        const embi_chardata *const *kt = s->t.data + t->t0;
        embi_box *const *ob = s->b.data + t->b0;
        for (uint32_t i = 0; i < r->ne; i++) {
            ke[i]->box = r->ek[i] < RC_SKIP ? ob[r->ek[i]] : nullptr;
        }
        for (uint32_t m = 0; m < r->nb; m++) {
            embi_box *b = ob[m];
            b->el = r->bel[m] != RC_NONE ? ke[r->bel[m]] : nullptr;
            if (r->btn[m] != RC_NONE) {
                b->text = (const char *)kt[r->btn[m]]->data.ptr + r->boff[m];
            }
        }
        ld->has_xf = ld->has_xf || r->xf;
        ld->has_sticky = ld->has_sticky || r->sticky;
        nboxes += r->nb;
        if (tail == nullptr) {
            head = t->o;
        } else {
            tail->next = t->o;
        }
        tail = t->o;
    }
    tail->next = nullptr;
    for (uint32_t i = 0; i < s->olds.len; i++) {
        if (s->used.data[i] == 0) {
            embi_lay_lc_kill_subtree(ld, s->olds.data[i]);
            embi_lay_adopt_forget(ld, s->olds.data[i]);
        }
    }
    old->first = head;
    ld->adopted = nnew;
    ld->adopted_boxes += nboxes;
    ld->adopt_in_place += in_place;
    ld->adopt_total += nnew;
    ld->adopt_same = same && nnew == s->olds.len;
    ld->oof_fast++;
    ld->oof_fast_kids += nnew;
    return ld->adopt_same ? EMBI_OOF_SAME : EMBI_OOF_KEPT;
}

/* Whether the old child o (not taken yet, digest f) is what the new child n builds: then o takes n's place. */
static bool try_take(embi_lay_doc *ld, adopt_pairs *p, embi_box *o, embi_box *n, adopt_fp f)
{
    adopt_fp of;
    if (!fp_get(ld, o, &of) || of.a != f.a || of.b != f.b) {
        return false;
    }
    pairs_clear(p);
    if (!boxes_equal(o, n, p) || !slots_own(n->el)) {
        return false;
    }
    take(p);
    /* nothing saw the new boxes (this plan built them, and no layout, cache or record knows them): they go back to the box
     * arena, so a list built again on every frame does not grow it */
    for (uint32_t k = 0; k < p->nb.len; k++) {
        embi_lay_box_recycle(ld, p->nb.data[k]);
    }
    ld->adopted++;
    ld->adopted_boxes += p->ob.len;
    return true;
}

embi_box *embi_lay_oof_adopt(embi_lctx *c, embi_box *olds, embi_box *news)
{
    embi_lay_doc *ld = c->ld;
    ld->adopted = 0;
    /* the old children (the new list relinks those it takes) */
    EMBI_VEC(embi_box *) all = {0};
    EMBI_VEC(uint8_t) used = {0};
    for (embi_box *k = olds; k != nullptr; k = k->next) {
        embi_vec_push(&all, k);
        embi_vec_push(&used, (uint8_t)0);
    }
    /* The old children with a digest by its first half (equal children chain through onext), made at the first new child
     * the old child at its place does not match: a list made again as it was never needs it. */
    EMBI_VEC(uint32_t) onext = {0};
    embi_hashmap byfp;
    embi_hashmap_init(&byfp);
    bool indexed = false;
    adopt_pairs p;
    memset(&p, 0, sizeof p);
    embi_box *head = nullptr, *tail = nullptr;
    uint32_t nnew = 0;
    bool same = true; /* each new child took the old child at its place */
    const embi_node *lparent = nullptr; /* the children share their parent: its lang is looked up once */
    const embi_attr *lang = nullptr;
    for (embi_box *n = news, *nx = nullptr; n != nullptr; n = nx, nnew++) {
        nx = n->next;
        embi_box *put = n;
        if (g_adopt_on && n->el != nullptr) {
            adopt_fp f = dom_fp(n->el);
            const embi_node *up = n->el->base.parent;
            if (up != lparent) {
                lparent = up;
                lang = lang_above(n->el);
            }
            fp_mix(&f, lang != nullptr ? 0xA1u : 0xA0u);
            if (lang != nullptr) {
                fp_dstr(&f, lang->value);
            }
            if (nnew < all.len && used.data[nnew] == 0 && try_take(ld, &p, all.data[nnew], n, f)) {
                used.data[nnew] = 1;
                put = all.data[nnew];
                ld->adopt_in_place++;
            } else {
                if (!indexed) {
                    indexed = true;
                    for (uint32_t i = 0; i < all.len; i++) {
                        uint64_t chain = 0;
                        adopt_fp of;
                        bool has = fp_get(ld, all.data[i], &of);
                        embi_vec_push(&onext, has && embi_hashmap_get(&byfp, of.a, &chain) ? (uint32_t)chain : 0u);
                        if (has) {
                            (void)embi_hashmap_put(&byfp, of.a, i + 1u);
                        }
                    }
                }
                uint64_t v = 0;
                bool any = embi_hashmap_len(&byfp) != 0 && embi_hashmap_get(&byfp, f.a, &v);
                for (uint32_t i = any ? (uint32_t)v : 0u; i != 0; i = onext.data[i - 1u]) {
                    if (used.data[i - 1u] == 0 && i - 1u != nnew && try_take(ld, &p, all.data[i - 1u], n, f)) {
                        used.data[i - 1u] = 1;
                        put = all.data[i - 1u];
                        break;
                    }
                }
            }
            if (put == n) {
                fp_put(ld, n, f);
            }
        }
        same = same && put != n && put == (nnew < all.len ? all.data[nnew] : nullptr);
        if (tail == nullptr) {
            head = put;
        } else {
            tail->next = put;
        }
        tail = put;
    }
    if (tail != nullptr) {
        tail->next = nullptr;
    }
    /* the children with a digest get their recipes (embi_lay_oof_fast) */
    if (g_adopt_on && g_fast_on) {
        adopt_scratch *s = scratch(ld);
        for (embi_box *k = head; k != nullptr; k = k->next) {
            adopt_fp f;
            if (fp_get(ld, k, &f)) {
                rc_record(c, s, k);
            }
        }
    }
    /* the old children nothing took end, with what the cache holds of them */
    for (uint32_t i = 0; i < all.len; i++) {
        if (used.data[i] == 0) {
            embi_lay_lc_kill_subtree(ld, all.data[i]);
            embi_lay_adopt_forget(ld, all.data[i]);
        }
    }
    ld->adopt_same = same && nnew == all.len;
    ld->adopt_total += ld->adopted;
    pairs_free(&p);
    embi_vec_free(&all);
    embi_vec_free(&onext);
    embi_vec_free(&used);
    embi_hashmap_free(&byfp);
    return head;
}
