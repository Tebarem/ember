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
 */
#include "layout_int.h"

#include <string.h>

/* The largest child (in boxes) that is compared; a bigger one is built and laid out as a new child. */
#define ADOPT_MAX_BOXES 1024u

static bool g_adopt_on = true;

void embi_lay_set_adopt_enabled(bool on)
{
    g_adopt_on = on;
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

void embi_lay_adopt_forget(embi_lay_doc *ld, const embi_box *b)
{
    if (embi_hashmap_len(&ld->adopt_fa) == 0) {
        return;
    }
    (void)embi_hashmap_remove(&ld->adopt_fa, (uint64_t)(uintptr_t)b);
    (void)embi_hashmap_remove(&ld->adopt_fb, (uint64_t)(uintptr_t)b);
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
}

void embi_lay_adopt_free(embi_lay_doc *ld)
{
    embi_hashmap_free(&ld->adopt_fa);
    embi_hashmap_free(&ld->adopt_fb);
}

size_t embi_lay_adopt_bytes(const embi_lay_doc *ld)
{
    return ((size_t)ld->adopt_fa.cap + ld->adopt_fb.cap) * sizeof(embi_hash_slot);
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

embi_box *embi_lay_oof_adopt(embi_lay_doc *ld, embi_box *olds, embi_box *news)
{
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
