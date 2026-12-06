/*
 * The DOM's quiet paths for trees no one can see yet: a new fragment filled without notifications
 * (embi_fragment_append_new), a fragment no one refers to that empties into its new parent, insertions into a tree out
 * of the document, changes under no held node (no MutationObserver registration can match), and attribute sets by a
 * plain name (embi_el_set_attribute_plain). Each is checked with its counter, against the full path's result, and in
 * the cases where it must not be taken.
 */
#include "emb_test.h"

#include "dom/dom.h"
#include "dom/internal.h"
#include "dom/mutation.h"

#include <string.h>

#define S(lit) EMBI_STR(lit)

static embi_element *mk(embi_document *d, const char *name)
{
    embi_element *el = nullptr;
    (void)embi_dom_create_element(d, (embi_str){name, (uint32_t)strlen(name)}, &el);
    return el;
}

typedef struct seen {
    int children_of_frag, children, inserted;
    embi_node *last_inserted;
} seen;

static void on_children(void *ctx, embi_node *parent, embi_node *fa, embi_node *la, embi_node *fr, embi_node *lr)
{
    (void)fa;
    (void)la;
    (void)fr;
    (void)lr;
    seen *s = ctx;
    s->children++;
    if (parent->type == EMBI_NODE_FRAGMENT) {
        s->children_of_frag++;
    }
}

static void on_inserted(void *ctx, embi_node *node)
{
    seen *s = ctx;
    s->inserted++;
    s->last_inserted = node;
}

static void watch(embi_document *d, seen *s)
{
    embi_observer o = {0};
    o.ctx = s;
    o.children_changed = on_children;
    o.node_inserted = on_inserted;
    embi_document_observe(d, &o);
}

/* A plain markup of the children of n, for comparisons: <name a="v">...</name>, text, <!--comment-->. */
static void put(char *out, size_t cap, size_t *w, const char *p, size_t n)
{
    for (size_t i = 0; i < n && *w + 1 < cap; i++) {
        out[(*w)++] = p[i];
    }
    out[*w] = '\0';
}

static void put_dstr(char *out, size_t cap, size_t *w, embi_dstr v)
{
    char buf[128];
    size_t n = embi_dstr_to_utf8(v, buf, sizeof buf);
    put(out, cap, w, buf, n < sizeof buf ? n : sizeof buf - 1);
}

static void markup_into(const embi_node *n, char *out, size_t cap, size_t *w)
{
    for (const embi_node *c = n->first_child; c; c = c->next) {
        if (c->type == EMBI_NODE_ELEMENT) {
            embi_str nm = embi_dom_atom_str(c->name);
            put(out, cap, w, "<", 1);
            put(out, cap, w, nm.ptr, nm.len);
            const embi_element *el = (const embi_element *)c;
            for (uint32_t i = 0; i < embi_el_attr_count(el); i++) {
                const embi_attr *a = embi_el_attr_at(el, i);
                embi_str an = embi_dom_atom_str(a->name);
                put(out, cap, w, " ", 1);
                put(out, cap, w, an.ptr, an.len);
                put(out, cap, w, "=\"", 2);
                put_dstr(out, cap, w, a->value);
                put(out, cap, w, "\"", 1);
            }
            put(out, cap, w, ">", 1);
            markup_into(c, out, cap, w);
            put(out, cap, w, "</", 2);
            put(out, cap, w, nm.ptr, nm.len);
            put(out, cap, w, ">", 1);
        } else if (c->type == EMBI_NODE_TEXT) {
            put_dstr(out, cap, w, ((const embi_chardata *)c)->data);
        } else if (c->type == EMBI_NODE_COMMENT) {
            put(out, cap, w, "<!--", 4);
            put_dstr(out, cap, w, ((const embi_chardata *)c)->data);
            put(out, cap, w, "-->", 3);
        }
    }
}

static void markup(const embi_node *n, char *out, size_t cap)
{
    size_t w = 0;
    out[0] = '\0';
    markup_into(n, out, cap, &w);
}

/* body > div#root in a new document */
static embi_element *page(embi_document *d)
{
    embi_element *html = mk(d, "html");
    (void)embi_append_child(&d->base, &html->base);
    embi_element *root = mk(d, "div");
    (void)embi_append_child(&html->base, &root->base);
    return root;
}

/* Builds root > [p.a > "t", i, !c] through a new fragment, quietly or not. */
static void fill(embi_document *d, embi_element *root, bool quiet)
{
    embi_node *frag = embi_new_fragment(d);
    embi_element *p = mk(d, "p");
    embi_el_set_attribute_plain(p, S("class"), embi_dstr_from_utf8(d->slab, S("a")));
    embi_node *t = &embi_new_text(d, embi_dstr_from_utf8(d->slab, S("t")))->base;
    (void)embi_append_child(&p->base, t);
    embi_node *c = &embi_new_comment(d, embi_dstr_from_utf8(d->slab, S("c")))->base;
    embi_node *kids[3] = {&p->base, &mk(d, "i")->base, c};
    for (int k = 0; k < 3; k++) {
        if (quiet) {
            EMB_CHECK(embi_fragment_append_new(frag, kids[k]) == EMBI_DOM_OK);
        } else {
            EMB_CHECK(embi_append_child(frag, kids[k]) == EMBI_DOM_OK);
        }
    }
    EMB_CHECK(embi_append_child(&root->base, frag) == EMBI_DOM_OK);
    EMB_CHECK(frag->first_child == nullptr);
    embi_destroy_if_unowned(frag);
}

EMB_TEST(dom_quiet_fragment_fill_equals_append_child)
{
    char a[256], b[256];
    embi_document *d = embi_document_new(true);
    embi_element *root = page(d);
    seen s = {0};
    watch(d, &s);
    uint64_t q0 = embi_dom_quiet_appends(), m0 = embi_dom_unreported_fragment_moves();
    fill(d, root, false);
    markup(&root->base, a, sizeof a);
    seen loud = s;
    EMB_CHECK_EQ_INT((int)(embi_dom_quiet_appends() - q0), 0);
    /* the fragment has no wrapper and is not held: it empties into root unreported, in both cases */
    EMB_CHECK_EQ_INT((int)(embi_dom_unreported_fragment_moves() - m0), 1);
    while (root->base.first_child) {
        embi_detach(root->base.first_child);
    }
    s = (seen){0};
    q0 = embi_dom_quiet_appends();
    fill(d, root, true);
    markup(&root->base, b, sizeof b);
    EMB_CHECK_EQ_INT((int)(embi_dom_quiet_appends() - q0), 3);
    EMB_CHECK_EQ_STR(a, b);
    EMB_CHECK_EQ_STR(a, "<p class=\"a\">t</p><i></i><!--c-->");
    /* the quiet fill reports nothing about the fragment, the full one three appends to it */
    EMB_CHECK_EQ_INT(loud.children_of_frag, 3);
    EMB_CHECK_EQ_INT(s.children_of_frag, 0);
    /* both report the text put into p and the insertion into root, with each root of the run */
    EMB_CHECK_EQ_INT(s.children, 2);
    EMB_CHECK_EQ_INT(s.inserted, 3);
    EMB_CHECK_EQ_INT(loud.inserted, 3);
    EMB_CHECK(root->base.first_child->flags & EMBI_NF_CONNECTED);
    EMB_CHECK(root->base.first_child->first_child->flags & EMBI_NF_CONNECTED);
    embi_document_free(d);
}

EMB_TEST(dom_quiet_fragment_fill_not_taken)
{
    /* A node with a parent, a node of another document, a fragment or a doctype, or a parent that is not a fragment:
     * the full steps (moves, adoption, errors). */
    embi_document *d = embi_document_new(true);
    embi_document *other = embi_document_new(true);
    embi_element *root = page(d);
    embi_node *frag = embi_new_fragment(d);
    uint64_t q0 = embi_dom_quiet_appends();
    embi_element *kept = mk(d, "b");
    (void)embi_append_child(&root->base, &kept->base);
    EMB_CHECK(embi_fragment_append_new(frag, &kept->base) == EMBI_DOM_OK);
    EMB_CHECK(kept->base.parent == frag && root->base.first_child == nullptr);
    embi_element *alien = mk(other, "em");
    EMB_CHECK(embi_fragment_append_new(frag, &alien->base) == EMBI_DOM_OK);
    EMB_CHECK(alien->base.doc == d && alien->base.parent == frag);
    embi_node *inner = embi_new_fragment(d);
    (void)embi_append_child(inner, &mk(d, "u")->base);
    EMB_CHECK(embi_fragment_append_new(frag, inner) == EMBI_DOM_OK);
    EMB_CHECK(frag->last_child->type == EMBI_NODE_ELEMENT && inner->first_child == nullptr);
    embi_destroy_if_unowned(inner);
    embi_doctype *dt = nullptr;
    (void)embi_dom_create_doctype(d, S("html"), S(""), S(""), &dt);
    EMB_CHECK(embi_fragment_append_new(frag, &dt->base) == EMBI_DOM_ERR_HIERARCHY);
    embi_destroy_if_unowned(&dt->base);
    embi_element *notfrag = mk(d, "div");
    embi_element *x = mk(d, "s");
    EMB_CHECK(embi_fragment_append_new(&notfrag->base, &x->base) == EMBI_DOM_OK);
    EMB_CHECK_EQ_INT((int)(embi_dom_quiet_appends() - q0), 0);
    char m[128];
    markup(frag, m, sizeof m);
    EMB_CHECK_EQ_STR(m, "<b></b><em></em><u></u>");
    embi_destroy_if_unowned(frag);
    embi_destroy_if_unowned(&notfrag->base);
    embi_document_free(d);
    embi_document_free(other);
}

EMB_TEST(dom_quiet_fragment_move_reported_when_seen)
{
    /* A fragment that is held (an observer's target) reports what it gives away. */
    embi_document *d = embi_document_new(true);
    embi_element *root = page(d);
    seen s = {0};
    watch(d, &s);
    embi_node *frag = embi_new_fragment(d);
    (void)embi_append_child(frag, &mk(d, "a")->base);
    embi_mo mo = {0};
    embi_mo_opts o = {0};
    o.child_list = true;
    (void)embi_mo_observe(&mo, d, frag, &o);
    uint64_t m0 = embi_dom_unreported_fragment_moves();
    s = (seen){0};
    (void)embi_append_child(&root->base, frag);
    EMB_CHECK_EQ_INT(s.children_of_frag, 1);
    EMB_CHECK_EQ_INT((int)(embi_dom_unreported_fragment_moves() - m0), 0);
    (void)embi_mo_disconnect(&mo);
    embi_document_free(d);
}

EMB_TEST(dom_quiet_inserts_out_of_the_document_reported_on_connection)
{
    embi_document *d = embi_document_new(true);
    embi_element *root = page(d);
    seen s = {0};
    watch(d, &s);
    uint64_t u0 = embi_dom_unreported_inserts();
    embi_element *top = mk(d, "section");
    embi_element *mid = mk(d, "p");
    (void)embi_append_child(&top->base, &mid->base);
    (void)embi_append_child(&mid->base, &mk(d, "b")->base);
    EMB_CHECK_EQ_INT(s.inserted, 0);
    EMB_CHECK_EQ_INT((int)(embi_dom_unreported_inserts() - u0), 2);
    /* the tree goes in: its root is reported, and the observer walks it */
    (void)embi_append_child(&root->base, &top->base);
    EMB_CHECK_EQ_INT(s.inserted, 1);
    EMB_CHECK(s.last_inserted == &top->base);
    /* an insertion into a connected tree is reported at once */
    (void)embi_append_child(&mid->base, &mk(d, "u")->base);
    EMB_CHECK_EQ_INT(s.inserted, 2);
    EMB_CHECK_EQ_INT((int)(embi_dom_unreported_inserts() - u0), 2);
    embi_document_free(d);
}

EMB_TEST(dom_quiet_changes_under_no_held_node_match_no_observer)
{
    /* An observer on one subtree: changes in a detached tree with no held node skip the registrations and queue
     * nothing; the same changes under the observed node, or in a subtree removed from it (transient registrations),
     * queue their records. */
    embi_document *d = embi_document_new(true);
    embi_element *root = page(d);
    embi_element *watched = mk(d, "div");
    (void)embi_append_child(&root->base, &watched->base);
    embi_mo mo = {0};
    embi_mo_opts o = {0};
    o.child_list = true;
    o.attributes = true;
    o.subtree = true;
    (void)embi_mo_observe(&mo, d, &watched->base, &o);
    embi_element *loose = mk(d, "p");
    uint64_t k0 = embi_mut_unheld_skips();
    embi_el_set_attribute_plain(loose, S("class"), embi_dstr_from_utf8(d->slab, S("x")));
    (void)embi_append_child(&loose->base, &mk(d, "b")->base);
    embi_detach(loose->base.first_child);
    EMB_CHECK(embi_mut_unheld_skips() - k0 >= 3u);
    embi_mrec *recs = nullptr;
    EMB_CHECK_EQ_INT((int)embi_mo_take_records(&mo, &recs), 0);
    /* now under the observed node */
    (void)embi_append_child(&watched->base, &loose->base);
    k0 = embi_mut_unheld_skips();
    embi_el_set_attribute_plain(loose, S("class"), embi_dstr_from_utf8(d->slab, S("y")));
    (void)embi_append_child(&loose->base, &mk(d, "b")->base);
    EMB_CHECK_EQ_INT((int)(embi_mut_unheld_skips() - k0), 0);
    uint32_t n = embi_mo_take_records(&mo, &recs);
    EMB_CHECK_EQ_INT((int)n, 3); /* the insertion of loose, its class, its child */
    embi_mrec_free_all(recs, n);
    /* taken out: the transient registration still sees its subtree */
    embi_detach(&loose->base);
    k0 = embi_mut_unheld_skips();
    embi_el_set_attribute_plain(loose, S("class"), embi_dstr_from_utf8(d->slab, S("z")));
    EMB_CHECK_EQ_INT((int)(embi_mut_unheld_skips() - k0), 0);
    n = embi_mo_take_records(&mo, &recs);
    EMB_CHECK_EQ_INT((int)n, 2); /* the removal and the class */
    EMB_CHECK(n == 2 && recs[1].type == EMBI_MR_ATTRIBUTES && recs[1].target == &loose->base);
    embi_mrec_free_all(recs, n);
    (void)embi_mo_disconnect(&mo);
    embi_document_free(d);
}

EMB_TEST(dom_quiet_plain_attribute_sets_equal_set_attribute)
{
    /* The names the bindings write take the short way; any other name the full one; the attributes read back the same
     * as embi_el_set_attribute's, on an HTML element and on an SVG one. */
    static const char *const names[] = {"class", "style", "data-x", "aria-hidden", "x1", "Data-Y",
                                        "data-Z", "1a", "a:b", "xlink:href", "-a", ""};
    static const bool plain[] = {true, true, true, true, true, false, false, false, false, false, false, false};
    embi_document *d = embi_document_new(true);
    embi_element *html = page(d);
    embi_element *svg = nullptr;
    (void)embi_dom_create_element_ns(d, true, S("http://www.w3.org/2000/svg"), S("svg"), &svg);
    embi_element *els[2] = {mk(d, "div"), svg};
    embi_element *twins[2] = {mk(d, "div"), nullptr};
    (void)embi_dom_create_element_ns(d, true, S("http://www.w3.org/2000/svg"), S("svg"), &twins[1]);
    (void)html;
    for (int k = 0; k < 2; k++) {
        for (uint32_t i = 0; i < sizeof names / sizeof names[0]; i++) {
            embi_str nm = {names[i], (uint32_t)strlen(names[i])};
            for (int round = 0; round < 2; round++) {
                const char *v = round ? "second" : "first";
                embi_dstr dv = embi_dstr_from_utf8(d->slab, (embi_str){v, (uint32_t)strlen(v)});
                uint64_t p0 = embi_dom_plain_attr_sets();
                embi_el_set_attribute_plain(els[k], nm, dv);
                EMB_CHECK_EQ_INT((int)(embi_dom_plain_attr_sets() - p0), plain[i] ? 1 : 0);
                (void)embi_el_set_attribute(twins[k], nm, dv);
            }
        }
        EMB_CHECK_EQ_INT((int)embi_el_attr_count(els[k]), (int)embi_el_attr_count(twins[k]));
        for (uint32_t i = 0; i < embi_el_attr_count(els[k]) && i < embi_el_attr_count(twins[k]); i++) {
            const embi_attr *a = embi_el_attr_at(els[k], i);
            const embi_attr *b = embi_el_attr_at(twins[k], i);
            EMB_CHECK(a->name == b->name && a->prefix == b->prefix && a->ns == b->ns);
            EMB_CHECK(embi_dstr_eq(a->value, b->value));
        }
    }
    embi_destroy_if_unowned(&els[0]->base);
    embi_destroy_if_unowned(&twins[0]->base);
    embi_destroy_if_unowned(&svg->base);
    embi_destroy_if_unowned(&twins[1]->base);
    embi_document_free(d);
}

EMB_TEST_MAIN()
