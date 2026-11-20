/*
 * What the style engine keeps for layout between updates of a document:
 *   - whether the node tree is nested deeper than a limit (embi_style_document_deeper_than: layout runs a deep page on a
 *     thread with a big stack). The answer follows the DOM: an insertion is measured where it lands, a removal from a deep
 *     tree makes the next question walk the tree, and nothing else walks it (embi_style_document_depth_walks counts walks).
 *     Every answer is checked against a walk of the tree made here.
 *   - the values key of a style (embi_style_values_key): a style made from another with only another custom map has that
 *     style's key and serial, and a style with other values has another key.
 */
#include "emb_test.h"

#include "base/base.h"
#include "css/css.h"
#include "css/props.h"
#include "dom/dom.h"
#include "html/parser.h"
#include "style/style.h"

#include <stdio.h>
#include <string.h>

typedef struct fx {
    embi_style_engine *eng;
    embi_document *doc;
    embi_css_sheet *sheet;
} fx;

static embi_str S(const char *s)
{
    return (embi_str){s, (uint32_t)strlen(s)};
}

static fx make(const char *html, const char *css)
{
    fx f;
    memset(&f, 0, sizeof f);
    f.doc = embi_document_new(true);
    embi_html_parser *p = embi_html_parser_new(f.doc, nullptr);
    embi_html_parser_write(p, html, strlen(html));
    embi_html_parser_end(p);
    embi_html_parser_destroy(p);
    f.eng = embi_style_engine_create(nullptr, nullptr, nullptr);
    embi_css_hooks hooks = {nullptr, embi_prop_decl_ok, nullptr};
    embi_css_parse_opts opts = {nullptr, &hooks, EMBI_STR("")};
    f.sheet = embi_css_sheet_parse(S(css), &opts);
    embi_css_sheet *sheets[1] = {f.sheet};
    embi_document_set_author_sheets(f.eng, f.doc, sheets, 1);
    embi_style_resolve_document(f.eng, f.doc);
    return f;
}

static void destroy(fx *f)
{
    embi_style_forget_document(f->eng, f->doc);
    embi_document_free(f->doc);
    embi_style_engine_destroy(f->eng);
    embi_css_sheet_unref(f->sheet);
}

static embi_element *by_id(embi_document *doc, const char *id)
{
    embi_element *el = embi_get_element_by_id(doc, S(id));
    EMB_CHECK(el != nullptr);
    return el;
}

static void set_attr(embi_document *doc, embi_element *el, const char *name, const char *value)
{
    EMB_REQUIRE(embi_el_set_attribute(el, S(name), embi_dstr_from_utf8(doc->slab, S(value))) == EMBI_DOM_OK);
}

static embi_element *new_el(embi_document *doc, const char *tag)
{
    embi_element *el = nullptr;
    EMB_CHECK(embi_dom_create_element(doc, S(tag), &el) == EMBI_DOM_OK);
    return el;
}

/* A chain of n nested divs (the last holding a text node when text is set); returns its top, and the bottom in *bottom. */
static embi_element *chain(embi_document *doc, uint32_t n, bool text, embi_element **bottom)
{
    embi_element *top = new_el(doc, "div"), *at = top;
    for (uint32_t i = 1; i < n; i++) {
        embi_element *k = new_el(doc, "div");
        EMB_CHECK(embi_append_child(&at->base, &k->base) == EMBI_DOM_OK);
        at = k;
    }
    if (text) {
        embi_node *t = &embi_new_text_utf8(doc, S("x"))->base;
        EMB_CHECK(embi_append_child(&at->base, t) == EMBI_DOM_OK);
    }
    if (bottom != nullptr) {
        *bottom = at;
    }
    return top;
}

/* The depth of the deepest node under the document element (which is at depth 1), by a recursive walk. */
static uint32_t depth_of(const embi_node *n, uint32_t d)
{
    uint32_t m = d;
    for (const embi_node *k = n->first_child; k != nullptr; k = k->next) {
        uint32_t x = depth_of(k, d + 1u);
        m = x > m ? x : m;
    }
    return m;
}

static uint32_t tree_depth(embi_document *doc)
{
    const embi_element *root = embi_document_element(doc);
    return root != nullptr ? depth_of(&root->base, 1) : 0u;
}

/* The engine's answer for limit, checked against the walk here. */
static bool deeper(fx *f, uint32_t limit)
{
    embi_style_resolve_document(f->eng, f->doc);
    bool d = embi_style_document_deeper_than(f->eng, f->doc, limit);
    EMB_CHECK(d == (tree_depth(f->doc) > limit));
    return d;
}

/* html (1), body (2), #a (3) .. #e (7): the tree is 7 deep, 8 with the text. */
static const char *k_page = "<div id=a><div id=b><div id=c><div id=d><div id=e>t</div></div></div></div></div>";

/* The first question walks the tree; the next ones, with no change or with insertions that keep it within the limit, do
 * not. */
EMB_TEST(the_depth_is_walked_once_while_insertions_keep_it_within)
{
    fx f = make(k_page, "div{display:block}");
    EMB_CHECK(tree_depth(f.doc) == 8);
    EMB_CHECK(!deeper(&f, 16));
    EMB_CHECK(embi_style_document_depth_walks(f.eng, f.doc) == 1);
    EMB_CHECK(!deeper(&f, 16));
    /* a chain of 7 under #e: its text at depth 15; then a span with a text under its last div: depth 16, not deeper */
    embi_element *bottom = nullptr;
    embi_element *c = chain(f.doc, 7, true, &bottom);
    EMB_CHECK(embi_append_child(&by_id(f.doc, "e")->base, &c->base) == EMBI_DOM_OK);
    EMB_CHECK(tree_depth(f.doc) == 15);
    EMB_CHECK(!deeper(&f, 16));
    embi_element *one = new_el(f.doc, "span");
    EMB_CHECK(embi_append_child(&one->base, &embi_new_text_utf8(f.doc, S("y"))->base) == EMBI_DOM_OK);
    EMB_CHECK(embi_append_child(&bottom->base, &one->base) == EMBI_DOM_OK);
    EMB_CHECK(tree_depth(f.doc) == 16);
    EMB_CHECK(!deeper(&f, 16));
    EMB_CHECK(embi_style_document_depth_walks(f.eng, f.doc) == 1);
    destroy(&f);
}

/* An insertion that crosses the limit is measured where it lands: by a node of its own, by its text, or by a subtree built
 * while detached and inserted whole. None of them walks the tree. */
EMB_TEST(an_insertion_that_crosses_the_limit_is_seen_without_a_walk)
{
    for (int how = 0; how < 3; how++) {
        fx f = make(k_page, "div{display:block}");
        EMB_CHECK(!deeper(&f, 10));
        embi_element *e = by_id(f.doc, "e");
        if (how == 0) {
            embi_element *c = chain(f.doc, 4, false, nullptr); /* 8 + 3: the last div at depth 11 */
            EMB_CHECK(embi_append_child(&e->base, &c->base) == EMBI_DOM_OK);
        } else if (how == 1) {
            embi_element *c = chain(f.doc, 3, true, nullptr); /* the text at depth 11 */
            EMB_CHECK(embi_append_child(&e->base, &c->base) == EMBI_DOM_OK);
        } else {
            /* built in a detached element, then inserted as a whole: the chain reaches depth 11 only then */
            embi_element *holder = new_el(f.doc, "section");
            embi_element *c = chain(f.doc, 5, false, nullptr);
            EMB_CHECK(embi_append_child(&holder->base, &c->base) == EMBI_DOM_OK);
            EMB_CHECK(!deeper(&f, 10));
            EMB_CHECK(embi_append_child(&by_id(f.doc, "c")->base, &holder->base) == EMBI_DOM_OK);
        }
        EMB_CHECK(tree_depth(f.doc) == 11);
        EMB_CHECK(deeper(&f, 10));
        EMB_CHECK(embi_style_document_depth_walks(f.eng, f.doc) == 1);
        destroy(&f);
    }
}

/* A removal from a deep tree leaves the answer unknown: the next question walks the tree once, whether the removal made it
 * shallow or not. A removal from a shallow tree changes nothing, and neither does another limit's question but one walk. */
EMB_TEST(a_removal_from_a_deep_tree_walks_it_again)
{
    fx f = make(k_page, "div{display:block}");
    embi_element *c = chain(f.doc, 12, false, nullptr);
    embi_element *c2 = chain(f.doc, 12, false, nullptr);
    EMB_CHECK(embi_append_child(&by_id(f.doc, "e")->base, &c->base) == EMBI_DOM_OK);
    EMB_CHECK(embi_append_child(&by_id(f.doc, "d")->base, &c2->base) == EMBI_DOM_OK);
    EMB_CHECK(deeper(&f, 16));
    EMB_CHECK(embi_style_document_depth_walks(f.eng, f.doc) == 1);
    /* one deep chain goes: still deep (the other is 6 + 12 = 18 deep) */
    EMB_CHECK(embi_remove_child(&by_id(f.doc, "e")->base, &c->base) == EMBI_DOM_OK);
    EMB_CHECK(deeper(&f, 16));
    EMB_CHECK(embi_style_document_depth_walks(f.eng, f.doc) == 2);
    EMB_CHECK(deeper(&f, 16));
    EMB_CHECK(embi_style_document_depth_walks(f.eng, f.doc) == 2);
    /* the other goes: shallow again */
    EMB_CHECK(embi_remove_child(&by_id(f.doc, "d")->base, &c2->base) == EMBI_DOM_OK);
    EMB_CHECK(!deeper(&f, 16));
    EMB_CHECK(embi_style_document_depth_walks(f.eng, f.doc) == 3);
    /* a removal from the shallow tree, then a limit the tree crosses */
    embi_element *e = by_id(f.doc, "e");
    EMB_CHECK(embi_remove_child(&by_id(f.doc, "d")->base, &e->base) == EMBI_DOM_OK);
    EMB_CHECK(!deeper(&f, 16));
    EMB_CHECK(embi_style_document_depth_walks(f.eng, f.doc) == 3);
    EMB_CHECK(deeper(&f, 4));
    EMB_CHECK(embi_style_document_depth_walks(f.eng, f.doc) == 4);
    EMB_CHECK(deeper(&f, 4));
    EMB_CHECK(embi_style_document_depth_walks(f.eng, f.doc) == 4);
    embi_destroy_detached(&c->base);
    embi_destroy_detached(&c2->base);
    embi_destroy_detached(&e->base);
    destroy(&f);
}

/* Many random insertions and removals, each followed by the question: every answer is the walk's (checked in deeper), and
 * the walks are no more than the removals from a deep tree plus one. */
EMB_TEST(random_insertions_and_removals_keep_the_answer)
{
    fx f = make(k_page, "div{display:block}");
    uint64_t r = 0x9e3779b97f4a7c15ull;
    embi_element *kept[64];
    uint32_t nk = 0;
    uint32_t deep_removals = 0;
    for (int step = 0; step < 400; step++) {
        r = r * 6364136223846793005ull + 1442695040888963407ull;
        const uint32_t x = (uint32_t)(r >> 33);
        if (nk == 0 || (x % 3u) != 0u) {
            /* insert a chain of 1..9 under a random inserted chain's bottom or under #a .. #e */
            embi_element *bottom = nullptr;
            embi_element *c = chain(f.doc, 1u + (x >> 4) % 9u, ((x >> 8) & 1u) != 0, &bottom);
            embi_element *at = nk != 0 && ((x >> 9) & 1u) != 0 ? kept[(x >> 10) % nk] : by_id(f.doc, (const char *[]){"a", "b", "c", "d", "e"}[(x >> 12) % 5u]);
            EMB_CHECK(embi_append_child(&at->base, &c->base) == EMBI_DOM_OK);
            if (nk < 64) {
                kept[nk++] = bottom;
            }
        } else {
            /* remove a random inserted chain's bottom element (and what was put under it) */
            uint32_t i = (x >> 4) % nk;
            embi_element *el = kept[i];
            bool was_deep = embi_style_document_deeper_than(f.eng, f.doc, 12);
            if (el->base.parent != nullptr) {
                EMB_CHECK(embi_remove_child(el->base.parent, &el->base) == EMBI_DOM_OK);
                deep_removals += was_deep ? 1u : 0u;
            }
            /* the chains below it go with it */
            uint32_t w = 0;
            for (uint32_t j = 0; j < nk; j++) {
                const embi_node *p = &kept[j]->base;
                while (p != nullptr && p != &el->base) {
                    p = p->parent;
                }
                if (p == nullptr) {
                    kept[w++] = kept[j];
                }
            }
            nk = w;
            if (el->base.parent == nullptr) {
                embi_destroy_detached(&el->base);
            }
        }
        (void)deeper(&f, 12);
    }
    EMB_CHECK(embi_style_document_depth_walks(f.eng, f.doc) <= deep_removals + 1u);
    destroy(&f);
}

/* A restyle that changes only the custom properties an element declares over its parent's makes it a new style with the old
 * one's values: its values key is the first style's, with the same serial, however many such restyles follow. Another
 * value makes another key with a new serial. */
EMB_TEST(a_custom_only_restyle_keeps_the_values_key)
{
    fx f = make("<div id=p style='--x:1'><span id=c>t</span><span id=d>u</span></div>",
                "#c{--y:1;color:red} #d{color:red} #c.blue{color:blue}");
    embi_element *c = by_id(f.doc, "c");
    const embi_style *s1 = embi_style_get(f.eng, c, EMBI_PE_NONE);
    uint32_t ser1 = 0;
    EMB_REQUIRE(s1 != nullptr);
    EMB_CHECK(embi_style_values_key(s1, &ser1) == s1);
    uint64_t made = embi_style_serial_now();
    EMB_CHECK(made >= ser1);
    for (int i = 2; i < 6; i++) {
        char v[16];
        (void)snprintf(v, sizeof v, "--x:%d", i);
        set_attr(f.doc, by_id(f.doc, "p"), "style", v);
        embi_style_resolve_document(f.eng, f.doc);
        const embi_style *s = embi_style_get(f.eng, c, EMBI_PE_NONE);
        uint32_t ser = 0;
        EMB_CHECK(s != s1);
        EMB_CHECK(embi_style_values_key(s, &ser) == s1);
        EMB_CHECK(ser == ser1);
    }
    /* another value: another key, made after the first */
    set_attr(f.doc, c, "class", "blue");
    embi_style_resolve_document(f.eng, f.doc);
    const embi_style *s4 = embi_style_get(f.eng, c, EMBI_PE_NONE);
    uint32_t ser4 = 0;
    EMB_CHECK(embi_style_values_key(s4, &ser4) != s1);
    EMB_CHECK(ser4 != ser1);
    EMB_CHECK(embi_style_serial_now() > made);
    destroy(&f);
}

EMB_TEST_MAIN()
