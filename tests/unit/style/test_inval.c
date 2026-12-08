/*
 * Invalidation and partial restyle (W6b): a DOM change restyles only the elements its selectors can reach, the change set
 * names what changed and how, and the result always equals a full resolve (checked by the verification of the engine,
 * which these tests run in counting mode, and by a fuzz of random mutations).
 */
#include "emb_test.h"

#include "base/base.h"
#include "css/css.h"
#include "css/props.h"
#include "dom/dom.h"
#include "html/parser.h"
#include "style/inval.h"
#include "style/style.h"

#include <stdlib.h>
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
    return f;
}

static void destroy(fx *f)
{
    embi_style_forget_document(f->eng, f->doc);
    embi_document_free(f->doc);
    embi_style_engine_destroy(f->eng);
    embi_css_sheet_unref(f->sheet);
}

static embi_element *by_id(fx *f, const char *id)
{
    embi_element *el = embi_get_element_by_id(f->doc, S(id));
    EMB_CHECK(el != nullptr);
    return el;
}

static void set_attr(fx *f, embi_element *el, const char *name, const char *value)
{
    EMB_REQUIRE(embi_el_set_attribute(el, S(name), embi_dstr_from_utf8(f->doc->slab, S(value))) == EMBI_DOM_OK);
}

static const char *k_page =
    "<html><body><div id=top><ul id=list>"
    "<li id=a>one</li><li id=b>two</li><li id=c class=x>three</li><li id=d>four</li><li id=e>five</li>"
    "</ul><p id=para>text <span id=sp>span</span></p></div></body></html>";

static const char *k_css =
    ".hot{color:red} .wide{width:300px} .hot + li{background-color:#eee} #list .deep{margin-left:3px}"
    "li:nth-child(odd){padding-top:2px} [data-k=v]{border-top-width:1px}";

static uint64_t total(fx *f)
{
    embi_style_restyle_stats st;
    embi_style_restyle_stats_get(f->eng, f->doc, &st);
    return st.total_restyled;
}

EMB_TEST(class_change_restyles_only_the_reachable_elements)
{
    embi_incr_set_verify(2);
    fx f = make(k_page, k_css);
    embi_style_resolve_document(f.eng, f.doc);
    uint64_t t0 = total(&f);
    EMB_CHECK(t0 > 5);
    set_attr(&f, by_id(&f, "b"), "class", "hot"); /* b itself, and the li after it through the sibling rule */
    embi_style_resolve_document(f.eng, f.doc);
    uint64_t d = total(&f) - t0;
    EMB_CHECK(d >= 1 && d <= 3);
    EMB_CHECK(embi_incr_verify_failures() == 0);
    destroy(&f);
    embi_incr_set_verify(0);
}

EMB_TEST(text_and_neutral_attribute_changes_restyle_nothing)
{
    embi_incr_set_verify(2);
    fx f = make(k_page, k_css);
    embi_style_resolve_document(f.eng, f.doc);
    uint64_t t0 = total(&f);
    set_attr(&f, by_id(&f, "para"), "title", "hello");
    embi_style_resolve_document(f.eng, f.doc);
    EMB_CHECK(total(&f) == t0);
    set_attr(&f, by_id(&f, "para"), "data-q", "1"); /* no rule reads it */
    embi_style_resolve_document(f.eng, f.doc);
    EMB_CHECK(total(&f) == t0);
    embi_node *t = by_id(&f, "a")->base.first_child;
    EMB_REQUIRE(t != nullptr);
    embi_chardata_set(embi_as_chardata(t), embi_dstr_from_utf8(f.doc->slab, S("uno")));
    embi_style_resolve_document(f.eng, f.doc);
    EMB_CHECK(total(&f) == t0);
    EMB_CHECK(embi_incr_verify_failures() == 0);
    destroy(&f);
    embi_incr_set_verify(0);
}

EMB_TEST(attribute_selector_reaches_the_element)
{
    embi_incr_set_verify(2);
    fx f = make(k_page, k_css);
    embi_style_resolve_document(f.eng, f.doc);
    uint64_t t0 = total(&f);
    set_attr(&f, by_id(&f, "d"), "data-k", "v");
    embi_style_resolve_document(f.eng, f.doc);
    uint64_t d = total(&f) - t0;
    EMB_CHECK(d >= 1 && d <= 2);
    EMB_CHECK(embi_incr_verify_failures() == 0);
    destroy(&f);
    embi_incr_set_verify(0);
}

static const embi_style_change *find_change(const embi_style_delta *d, const embi_element *el)
{
    for (uint32_t i = 0; i < d->nchanges; i++) {
        if (d->changes[i].el == el) {
            return &d->changes[i];
        }
    }
    return nullptr;
}

EMB_TEST(change_set_classifies_paint_and_layout)
{
    embi_incr_set_verify(2);
    fx f = make(k_page, k_css);
    embi_style_track(f.eng, f.doc, true);
    embi_style_resolve_document(f.eng, f.doc);
    embi_style_delta d;
    embi_style_take_delta(f.eng, f.doc, &d);
    EMB_CHECK(d.lost); /* the first take of a document starts from a full build */
    embi_style_release_grave(f.eng, f.doc);

    embi_element *para = by_id(&f, "para");
    set_attr(&f, para, "class", "hot"); /* color only: a paint change (and the span below inherits it) */
    embi_style_resolve_document(f.eng, f.doc);
    embi_style_take_delta(f.eng, f.doc, &d);
    EMB_CHECK(!d.lost);
    const embi_style_change *c = find_change(&d, para);
    EMB_REQUIRE(c != nullptr);
    EMB_CHECK(c->cls == EMBI_SCH_PAINT);
    c = find_change(&d, by_id(&f, "sp"));
    EMB_REQUIRE(c != nullptr);
    EMB_CHECK(c->cls == EMBI_SCH_PAINT);
    embi_style_release_grave(f.eng, f.doc);

    set_attr(&f, para, "class", "hot wide"); /* a width: layout */
    embi_style_resolve_document(f.eng, f.doc);
    embi_style_take_delta(f.eng, f.doc, &d);
    c = find_change(&d, para);
    EMB_REQUIRE(c != nullptr);
    EMB_CHECK(c->cls == EMBI_SCH_LAYOUT);
    embi_style_release_grave(f.eng, f.doc);

    embi_style_resolve_document(f.eng, f.doc); /* nothing changed */
    embi_style_take_delta(f.eng, f.doc, &d);
    EMB_CHECK(!d.lost && d.nchanges == 0 && d.norigins == 0);
    EMB_CHECK(embi_incr_verify_failures() == 0);
    destroy(&f);
    embi_incr_set_verify(0);
}

EMB_TEST(text_change_is_an_origin_not_a_style_change)
{
    fx f = make(k_page, k_css);
    embi_style_track(f.eng, f.doc, true);
    embi_style_resolve_document(f.eng, f.doc);
    embi_style_delta d;
    embi_style_take_delta(f.eng, f.doc, &d);
    embi_style_release_grave(f.eng, f.doc);
    embi_element *a = by_id(&f, "a");
    embi_chardata_set(embi_as_chardata(a->base.first_child), embi_dstr_from_utf8(f.doc->slab, S("uno")));
    embi_style_resolve_document(f.eng, f.doc);
    embi_style_take_delta(f.eng, f.doc, &d);
    EMB_CHECK(!d.lost && d.nchanges == 0);
    EMB_REQUIRE(d.norigins == 1);
    EMB_CHECK(d.origins[0].el == a && (d.origins[0].bits & EMBI_ORIG_TEXT) != 0);
    destroy(&f);
}

/* ---- the fuzz: random mutations, every resolve compared with a full one by the verification of the engine ---- */

static uint32_t rng_state;

static uint32_t rnd(uint32_t n)
{
    rng_state = rng_state * 1664525u + 1013904223u;
    return (rng_state >> 8) % n;
}

static void collect(embi_node *top, embi_element **out, uint32_t *n, uint32_t cap)
{
    for (embi_node *x = top; x != nullptr; x = embi_next_in_tree(top, x)) {
        if (embi_is_element(x) && *n < cap) {
            out[(*n)++] = embi_as_element(x);
        }
    }
}

/* html, head and body stay: the fuzz removes and fills the rest. */
static bool keep(fx *f, const embi_element *el)
{
    embi_element *root = embi_document_element(f->doc);
    return el == root || el->base.parent == &root->base;
}

/* the richer selectors the first fuzz lacks: :has, ~, :not, :empty, nth-child with an of-type and pseudo-elements, attr() */
static const char *k_page2 =
    "<html><body><div id=top><ul id=list>"
    "<li id=a>one</li><li id=b>two</li><li id=c class=x>three</li><li id=d>four</li><li id=e></li>"
    "</ul><p id=para class=x data-x=g>text <span id=sp>span</span><b id=bb>b</b></p><div id=em></div>"
    "<div id=w2 class=w data-w=40>w</div></div></body></html>";

static const char *k_css2 =
    ".hot{color:red} .wide{width:300px} .hot + li{background-color:#eee} .hot ~ b{font-weight:bold} #list .deep{margin-left:3px}"
    "li:nth-child(odd){padding-top:2px} li:nth-last-child(2){margin-top:3px} [data-k=v]{border-top-width:1px}"
    "div:has(> .x){padding:3px} ul:has(li.hot + li){margin-top:5px} li:not(.hot):not(.x){color:#333} div:empty{height:5px}"
    "li:empty{height:9px} p.x::before{content:attr(data-x)} li::after{content:'.'} .w{width:attr(data-w px)} .deep > li{color:blue}";

static void fuzz_partial(const char *page, const char *css, uint32_t seed)
{
    embi_incr_set_verify(2);
    fx f = make(page, css);
    embi_style_track(f.eng, f.doc, true);
    embi_style_resolve_document(f.eng, f.doc);
    static const char *classes[] = {"", "hot", "wide", "x", "deep", "hot deep", "wide x"};
    static const char *styles[] = {"", "color:blue", "width:12px", "display:none", "margin-top:4px;color:green"};
    rng_state = seed;
    for (int it = 0; it < 1000; it++) {
        embi_element *els[256];
        uint32_t n = 0;
        collect(&embi_document_element(f.doc)->base, els, &n, 256);
        embi_element *el = els[rnd(n)];
        switch (rnd(7)) {
        case 0:
            set_attr(&f, el, "class", classes[rnd(7)]);
            break;
        case 1:
            set_attr(&f, el, "style", styles[rnd(5)]);
            break;
        case 2:
            if (!keep(&f, el)) {
                (void)embi_remove_child(el->base.parent, &el->base);
            }
            break;
        case 3: {
            embi_element *ne = nullptr;
            if (n < 200 && embi_dom_create_element(f.doc, S("li"), &ne) == EMBI_DOM_OK) {
                if (rnd(2) == 0) {
                    set_attr(&f, ne, "class", classes[rnd(7)]);
                }
                (void)embi_append_child(&el->base, &ne->base);
            }
            break;
        }
        case 4:
            set_attr(&f, el, rnd(3) == 0 ? "data-w" : (rnd(2) == 0 ? "data-x" : "data-k"), rnd(2) == 0 ? "v" : "w");
            break;
        case 5:
            if (el->base.first_child != nullptr && el->base.first_child->type == EMBI_NODE_TEXT) {
                embi_chardata_set(embi_as_chardata(el->base.first_child), embi_dstr_from_utf8(f.doc->slab, S("zz")));
            }
            break;
        default:
            set_attr(&f, el, "title", rnd(2) == 0 ? "t" : "u");
            break;
        }
        embi_style_resolve_document(f.eng, f.doc);
        embi_style_delta d;
        embi_style_take_delta(f.eng, f.doc, &d);
        embi_style_release_grave(f.eng, f.doc);
    }
    EMB_CHECK(embi_incr_verify_failures() == 0);
    embi_style_restyle_stats st;
    embi_style_restyle_stats_get(f.eng, f.doc, &st);
    EMB_CHECK(st.partial_passes > 500); /* the partial path ran, not a full pass every time */
    destroy(&f);
    embi_incr_set_verify(0);
}

EMB_TEST(fuzz_partial_restyle_equals_full)
{
    fuzz_partial(k_page, k_css, 12345);
}

EMB_TEST(fuzz_partial_restyle_with_rich_selectors)
{
    fuzz_partial(k_page2, k_css2, 987);
}

/* attr() in a rule makes every attribute matter: a change must restyle the element even when no selector names it. */
EMB_TEST(attr_function_makes_any_attribute_matter)
{
    embi_incr_set_verify(2);
    fx f = make(k_page2, k_css2);
    embi_style_resolve_document(f.eng, f.doc);
    uint64_t t0 = total(&f);
    set_attr(&f, by_id(&f, "w2"), "data-w", "90");
    embi_style_resolve_document(f.eng, f.doc);
    EMB_CHECK(total(&f) > t0);
    EMB_CHECK(embi_incr_verify_failures() == 0);
    destroy(&f);
    embi_incr_set_verify(0);
}

/* A restyle that recomputes declarations with var() and gets the same substituted text must not grow the engine arena: the
 * value is looked up, not parsed again (an animation restyles every frame; parsing each time grew the viewer ~5 MB/s). */
static const char *k_vpage =
    "<html><body><div id=box><p id=v1>one</p><p id=v2>two</p><p id=v3>three</p></div></body></html>";
static const char *k_vcss =
    ":root{--c:#3366ff;--w:10px} p{color:var(--c);width:calc(var(--w) * 2);margin:var(--w) 0;"
    "background-image:linear-gradient(var(--c), blue);box-shadow:0 0 var(--w) var(--c)} .hot{padding-top:1px}";

EMB_TEST(var_restyle_does_not_grow_the_engine_arena)
{
    fx f = make(k_vpage, k_vcss);
    embi_style_resolve_document(f.eng, f.doc);
    const char *ids[3] = {"v1", "v2", "v3"};
    for (int i = 0; i < 4; i++) { /* warm up: both class states seen once */
        set_attr(&f, by_id(&f, ids[i % 3]), "class", (i & 1) ? "" : "hot");
        embi_style_resolve_document(f.eng, f.doc);
    }
    embi_style_stats a;
    embi_style_engine_stats(f.eng, &a);
    uint64_t t0 = total(&f);
    for (int i = 0; i < 3000; i++) {
        set_attr(&f, by_id(&f, ids[i % 3]), "class", ((i / 3) & 1) ? "" : "hot");
        embi_style_resolve_document(f.eng, f.doc);
    }
    embi_style_stats b;
    embi_style_engine_stats(f.eng, &b);
    EMB_CHECK(total(&f) - t0 >= 2900); /* the changes really restyled their elements */
    EMB_CHECK(b.arena_bytes == a.arena_bytes);
    destroy(&f);
}

/* ------------------------------------------------------------------ CF1 */

/* A page with a list, rows with a marked span, and filler paragraphs: the restyles of the tests below are counted against
 * its size. */
static char *row_page(uint32_t fill)
{
    embi_sb sb = {0};
    embi_sb_append(&sb, S("<html><body><div id=top><ul id=list><li id=a><span class=x id=ax>a</span><span id=ay>y</span></li>"
                          "<li id=b><span class=x id=bx>b</span><span id=by>y</span></li></ul><div id=box>"));
    for (uint32_t i = 0; i < fill; i++) {
        char buf[96];
        int len = SDL_snprintf(buf, sizeof buf, "<p class=%s>filler %u</p>", (i & 1) ? "item" : "other", i);
        embi_sb_append(&sb, (embi_str){buf, (uint32_t)len});
    }
    embi_sb_append(&sb, S("</div></div></body></html>"));
    embi_sb_cstr(&sb);
    char *out = SDL_strdup(sb.data);
    embi_sb_free(&sb);
    return out;
}

/* The selector state hook of the tests: the hovered element and its ancestors are :hover. */
static embi_element *g_hovered;

static bool hover_state(void *user, embi_element *el, embi_sel_pc pc)
{
    (void)user;
    if (pc != EMBI_PC_HOVER) {
        return false;
    }
    for (const embi_node *n = g_hovered != nullptr ? &g_hovered->base : nullptr; n != nullptr; n = n->parent) {
        if (n == &el->base) {
            return true;
        }
    }
    return false;
}

/* Marks the :hover flips between the old and the new hovered element, as the input layer does. */
static void flip_hover(fx *f, embi_element *was, embi_element *now)
{
    embi_element *chain[2] = {was, now};
    for (int k = 0; k < 2; k++) {
        for (embi_node *n = chain[k] != nullptr ? &chain[k]->base : nullptr; n != nullptr; n = n->parent) {
            if (!embi_is_element(n)) {
                continue;
            }
            bool in_other = false;
            for (embi_node *m = chain[1 - k] != nullptr ? &chain[1 - k]->base : nullptr; m != nullptr; m = m->parent) {
                in_other = in_other || m == n;
            }
            if (!in_other) {
                EMB_CHECK(embi_style_mark_user_state(f->eng, embi_as_element(n), EMBI_PC_HOVER));
            }
        }
    }
    g_hovered = now;
}

/* A :hover flip restyles the elements whose state flipped and what the rules reading :hover reach from them, not the
 * document; the result equals a full restyle (the engine's verification, counting mode). */
EMB_TEST(hover_flip_restyles_what_the_rules_reach)
{
    embi_incr_set_verify(2);
    uint32_t base_fail = embi_incr_verify_failures();
    char *page = row_page(40);
    fx f = make(page, "li:hover .x{color:red} li:hover{padding-top:3px} #box p:hover{color:blue}");
    embi_sel_hooks hooks = {nullptr, hover_state};
    embi_style_set_sel_hooks(f.eng, &hooks);
    g_hovered = nullptr;
    embi_style_resolve_document(f.eng, f.doc);
    uint64_t t0 = total(&f);
    flip_hover(&f, nullptr, by_id(&f, "by"));
    embi_style_resolve_document(f.eng, f.doc);
    uint64_t d = total(&f) - t0;
    EMB_CHECK(d >= 2 && d <= 12); /* by and its ancestors, and the .x spans; not the 40 paragraphs */
    EMB_CHECK(embi_style_get(f.eng, by_id(&f, "bx"), EMBI_PE_NONE) != embi_style_get(f.eng, by_id(&f, "ax"), EMBI_PE_NONE));
    t0 = total(&f);
    flip_hover(&f, by_id(&f, "by"), by_id(&f, "ay"));
    embi_style_resolve_document(f.eng, f.doc);
    d = total(&f) - t0;
    EMB_CHECK(d >= 2 && d <= 12);
    flip_hover(&f, by_id(&f, "ay"), nullptr);
    embi_style_resolve_document(f.eng, f.doc);
    EMB_CHECK(!embi_style_mark_user_state(f.eng, by_id(&f, "ay"), EMBI_PC_CHECKED)); /* not a user-action state */
    EMB_CHECK(embi_incr_verify_failures() == base_fail);
    destroy(&f);
    SDL_free(page);
    g_hovered = nullptr;
    embi_incr_set_verify(0);
}

/* A class change of an ancestor restyles the descendants that a rule reaching them can select (here the .item
 * paragraphs), not every descendant. */
EMB_TEST(descendant_rules_restyle_only_the_elements_they_can_select)
{
    embi_incr_set_verify(2);
    uint32_t base_fail = embi_incr_verify_failures();
    char *page = row_page(60);
    fx f = make(page, ".on .item{color:red} .on > ul li{padding-top:1px}");
    embi_style_resolve_document(f.eng, f.doc);
    uint64_t t0 = total(&f);
    set_attr(&f, by_id(&f, "top"), "class", "on");
    embi_style_resolve_document(f.eng, f.doc);
    uint64_t d = total(&f) - t0;
    EMB_CHECK(d >= 30 && d <= 40); /* top, the 30 .item paragraphs, the two li (and what their change reaches) */
    set_attr(&f, by_id(&f, "top"), "class", "");
    embi_style_resolve_document(f.eng, f.doc);
    EMB_CHECK(embi_incr_verify_failures() == base_fail);
    destroy(&f);
    SDL_free(page);
    embi_incr_set_verify(0);
}

/* A splitter drag sets custom properties on the root element. An element that reads none of the changed names takes its
 * parent's new custom properties without a cascade; the ones that read them, directly or through a custom property defined
 * from them (--x below), are restyled; a full resolve gives the same styles (the verification of the engine). */
static const char *k_cpage =
    "<html><body><div id=shell class=shell><div id=left class=panel><p id=p1>a</p><p id=p2 class=uses>b</p></div>"
    "<div id=right class=panel><div id=inner class=derive><span id=s1 class=usesx>c</span><span id=s2>d</span></div>"
    "<ul id=list><li>one</li><li class=uses>two</li><li>three</li></ul></div></div></body></html>";
static const char *k_ccss =
    ":root{--lw:100px;--rw:50px;--c:red} .shell{display:grid;grid-template-columns:var(--lw) 1fr var(--rw)} "
    ".panel{color:var(--c)} .uses{width:var(--lw)} .derive{--x:calc(var(--rw) + 1px)} .usesx{margin-left:var(--x)} "
    "p{padding:1px} li + li{margin-top:2px} .hot{--c:blue} li::before{content:'-';margin-left:var(--rw)} "
    "*::before,*::after{box-sizing:border-box} p::after{content:var(--icon, none)}";

static uint32_t drag_resolve(fx *f)
{
    embi_style_resolve_document(f->eng, f->doc);
    embi_style_restyle_stats st;
    embi_style_restyle_stats_get(f->eng, f->doc, &st);
    embi_style_delta d;
    embi_style_take_delta(f->eng, f->doc, &d);
    embi_style_release_grave(f->eng, f->doc);
    return st.last_custom_only + st.last_custom_followed + st.last_custom_skipped;
}

EMB_TEST(custom_property_drag_restyles_only_the_readers)
{
    embi_incr_set_verify(2);
    uint32_t base_fail = embi_incr_verify_failures();
    fx f = make(k_cpage, k_ccss);
    embi_style_track(f.eng, f.doc, true);
    (void)drag_resolve(&f);
    embi_element *root = embi_document_element(f.doc);
    char st[64];
    uint32_t custom_only = 0;
    for (int i = 0; i < 12; i++) {
        SDL_snprintf(st, sizeof st, "--lw:%dpx;--rw:%dpx", 100 + i, i % 2 == 0 ? 50 : 60);
        set_attr(&f, root, "style", st);
        custom_only += drag_resolve(&f);
    }
    EMB_CHECK(custom_only >= 12u * 5u); /* body, the panels, the paragraph and the items that read nothing, every step */
    /* A custom property a pseudo-element's content reads: the paragraphs' ::after appear, though the paragraphs themselves
     * read nothing that changed (their pseudo-elements are computed again), and go again. */
    set_attr(&f, root, "style", "--lw:120px;--icon:'*'");
    EMB_CHECK(drag_resolve(&f) > 0);
    EMB_CHECK(embi_style_generated(f.eng, by_id(&f, "p1"), EMBI_PE_AFTER) != nullptr);
    set_attr(&f, root, "style", "--lw:121px");
    (void)drag_resolve(&f);
    EMB_CHECK(embi_style_generated(f.eng, by_id(&f, "p1"), EMBI_PE_AFTER) == nullptr);
    set_attr(&f, by_id(&f, "right"), "class", "panel hot"); /* a name the panel's children read: they are restyled too */
    (void)drag_resolve(&f);
    EMB_CHECK(embi_incr_verify_failures() == base_fail);
    destroy(&f);
    embi_incr_set_verify(0);
}

/* Random custom property and class changes on random elements, each resolve checked against a full one. */
EMB_TEST(fuzz_custom_property_changes_equal_full)
{
    embi_incr_set_verify(2);
    uint32_t base_fail = embi_incr_verify_failures();
    fx f = make(k_cpage, k_ccss);
    embi_style_track(f.eng, f.doc, true);
    (void)drag_resolve(&f);
    static const char *styles[] = {"", "--lw:3px", "--rw:7px", "--c:blue", "--x:2px", "--lw:9px;--c:green",
                                   "--rw:var(--lw)", "--x:var(--c)", "width:var(--rw)", "--lw:4px;--rw:5px"};
    static const char *classes[] = {"", "uses", "usesx", "derive", "panel", "shell", "hot", "panel hot", "derive usesx"};
    rng_state = 4242;
    uint32_t custom_only = 0;
    for (int it = 0; it < 800; it++) {
        embi_element *els[64];
        uint32_t n = 0;
        collect(&embi_document_element(f.doc)->base, els, &n, 64);
        embi_element *el = rnd(3) == 0 ? embi_document_element(f.doc) : els[rnd(n)];
        if (rnd(3) == 0) {
            set_attr(&f, el, "class", classes[rnd(sizeof classes / sizeof classes[0])]);
        } else {
            set_attr(&f, el, "style", styles[rnd(sizeof styles / sizeof styles[0])]);
        }
        custom_only += drag_resolve(&f);
    }
    EMB_CHECK(custom_only > 0);
    EMB_CHECK(embi_incr_verify_failures() == base_fail);
    destroy(&f);
    embi_incr_set_verify(0);
}

/* A drag over new values of a custom property (a splitter's --left, set on the shell on every move) makes a new custom
 * property map for the shell and for each descendant that declares custom properties of its own. A map goes with the
 * last style that holds it, so the live maps and the engine's memory stay bounded however many values the drag passes. */
static const char *k_cmpage =
    "<html><body><div id=ws class=ws><div class=row><div class=panel><p class=uses>a</p><p>b</p></div><div class=split>"
    "</div><div class=panel><div class=derive><span class=usesx>c</span></div></div></div></div></body></html>";
static const char *k_cmcss =
    ":root{--c0:#100;--c1:#110;--c2:#120;--c3:#130;--c4:#140;--c5:#150;--c6:#160;--c7:#170;--c8:#180;--c9:#190;"
    "--d0:1px;--d1:2px;--d2:3px;--d3:4px;--d4:5px;--d5:6px;--d6:7px;--d7:8px;--d8:9px;--d9:10px;"
    "--f0:a;--f1:b;--f2:c;--f3:d;--f4:e;--f5:f;--f6:g;--f7:h;--f8:i;--f9:j} "
    ".row{display:grid;grid-template-columns:var(--left, 260px) 4px minmax(0, 1fr)} .panel{color:var(--c3)} "
    ".uses{width:var(--left)} .derive{--x:calc(var(--left) + 1px)} .usesx{margin-left:var(--x)} .split{width:4px}";

EMB_TEST(custom_property_drag_frees_the_maps_it_leaves)
{
    embi_incr_set_verify(2);
    uint32_t base_fail = embi_incr_verify_failures();
    fx f = make(k_cmpage, k_cmcss);
    embi_style_track(f.eng, f.doc, true);
    (void)drag_resolve(&f);
    embi_element *ws = by_id(&f, "ws");
    char st[64];
    for (int i = 0; i < 8; i++) {
        SDL_snprintf(st, sizeof st, "--left:%dpx", 200 + i);
        set_attr(&f, ws, "style", st);
        (void)drag_resolve(&f);
    }
    embi_style_stats a;
    embi_style_engine_stats(f.eng, &a);
    const int n = 400;
    for (int i = 0; i < n; i++) {
        SDL_snprintf(st, sizeof st, "--left:%dpx", 300 + i); /* a new value every move */
        set_attr(&f, ws, "style", st);
        (void)drag_resolve(&f);
    }
    embi_style_stats b;
    embi_style_engine_stats(f.eng, &b);
    SDL_Log("custom maps %u -> %u, map bytes %llu -> %llu, arena %llu -> %llu (%.0f bytes per value)", a.custom_maps,
            b.custom_maps, (unsigned long long)a.bytes, (unsigned long long)b.bytes, (unsigned long long)a.arena_bytes,
            (unsigned long long)b.arena_bytes, (double)(b.arena_bytes - a.arena_bytes) / n);
    EMB_CHECK(b.custom_maps <= a.custom_maps);
    EMB_CHECK(b.bytes <= a.bytes + 1024);
    EMB_CHECK(embi_incr_verify_failures() == base_fail);
    destroy(&f);
    embi_incr_set_verify(0);
}

/* VARMEM: everything a new value of the dragged property makes goes again once no style holds it: the shell's style
 * attribute, the custom property maps and their token lists, the value of every declaration that reads the property
 * through var() (a grid track list, a length, a calc() through a derived property), and the values a style attribute of
 * its own declares (a length, and an em length computed from it). So the engine's memory stops growing however many
 * values the drag passes: the arena not at all, the rest within the slack of its caches. */
static const char *k_mpage =
    "<html><body><div id=ws class=ws><div class=row><div class=panel><p class=uses>a</p><p id=inl>b</p></div>"
    "<div class=split></div><div class=panel><div class=derive><span class=usesx>c</span></div></div></div></div>"
    "</body></html>";

static size_t drag_bytes(fx *f, size_t *arena)
{
    embi_style_stats s;
    embi_style_engine_stats(f->eng, &s);
    *arena = s.arena_bytes;
    return s.arena_bytes + s.value_bytes + s.bytes;
}

static void drag_move(fx *f, embi_element *ws, embi_element *inl, int i)
{
    char st[96];
    SDL_snprintf(st, sizeof st, "--left:%dpx", 300 + i);
    set_attr(f, ws, "style", st);
    SDL_snprintf(st, sizeof st, "width:%dpx;margin-left:%d.5em", 100 + i, i);
    set_attr(f, inl, "style", st);
    (void)drag_resolve(f);
}

/* The memory the engine keeps once its sharing cache lets go (a change of the selector hooks clears the caches, and the next
 * resolve restyles in full): the cache keeps its slots across passes, each with the style and the map of the parent it was
 * filled under, and a new value of the shell's style attribute is a new key, so during the drag it holds up to its 512 slots'
 * worth on top. */
static size_t drag_kept(fx *f, uint32_t *maps)
{
    embi_style_set_sel_hooks(f->eng, nullptr);
    (void)drag_resolve(f);
    embi_style_stats s;
    embi_style_engine_stats(f->eng, &s);
    *maps = s.custom_maps;
    size_t arena = 0;
    return drag_bytes(f, &arena);
}

EMB_TEST(custom_property_drag_keeps_the_engine_memory_bounded)
{
    embi_incr_set_verify(2);
    uint32_t base_fail = embi_incr_verify_failures();
    fx f = make(k_mpage, k_cmcss);
    embi_style_track(f.eng, f.doc, true);
    (void)drag_resolve(&f);
    embi_element *ws = by_id(&f, "ws");
    embi_element *inl = by_id(&f, "inl");
    uint32_t maps1 = 0, maps2 = 0;
    const int n = 400;
    size_t arena0 = 0, arena1 = 0, arena2 = 0, kept1 = 0, kept2 = 0;
    for (int i = 0; i < 2 * n; i++) {
        if (i == 64) {
            (void)drag_bytes(&f, &arena0); /* past the first sweep of the style attribute cache */
        }
        drag_move(&f, ws, inl, i);
        size_t arena = 0;
        (void)drag_bytes(&f, &arena);
        if (i == n - 1) {
            arena1 = arena;
            kept1 = drag_kept(&f, &maps1);
        }
        arena2 = arena;
    }
    kept2 = drag_kept(&f, &maps2);
    SDL_Log("arena %llu -> %llu -> %llu (%.0f bytes per value), kept %llu -> %llu, custom maps kept %u -> %u",
            (unsigned long long)arena0, (unsigned long long)arena1, (unsigned long long)arena2,
            (double)(arena2 - arena0) / (2 * n - 64), (unsigned long long)kept1, (unsigned long long)kept2, maps1, maps2);
    EMB_CHECK(arena1 == arena0); /* 7 KB per value before VARMEM */
    EMB_CHECK(arena2 == arena0);
    EMB_CHECK(kept2 <= kept1 + 1024);
    EMB_CHECK(maps2 == maps1);
    EMB_CHECK(embi_incr_verify_failures() == base_fail);
    destroy(&f);
    embi_incr_set_verify(0);
}

/* VARMEM: with the arenas' poison on, a value given back while a style still points at it reads as poison. No style of the
 * drag does, and the restyles never read one. */
static uint32_t poisoned_styles(fx *f, embi_node *n)
{
    uint32_t bad = 0;
    for (embi_node *k = n->first_child; k != nullptr; k = k->next) {
        if (embi_is_element(k)) {
            bad += embi_style_debug_poisoned(embi_style_get(f->eng, (embi_element *)k, EMBI_PE_NONE));
            bad += poisoned_styles(f, k);
        }
    }
    return bad;
}

EMB_TEST(custom_property_drag_never_frees_a_value_a_style_holds)
{
    embi_arena_debug_poison(true);
    embi_incr_set_verify(2);
    uint32_t base_fail = embi_incr_verify_failures();
    fx f = make(k_mpage, k_cmcss);
    embi_style_track(f.eng, f.doc, true);
    (void)drag_resolve(&f);
    embi_element *ws = by_id(&f, "ws");
    embi_element *inl = by_id(&f, "inl");
    for (int i = 0; i < 120; i++) {
        drag_move(&f, ws, inl, i % 3 == 2 ? i - 2 : i); /* some values come back */
        EMB_CHECK_EQ_INT((int)poisoned_styles(&f, &f.doc->base), 0);
    }
    EMB_CHECK_EQ_INT((int)embi_style_debug_poison_reads(f.eng), 0);
    EMB_CHECK(embi_incr_verify_failures() == base_fail);
    destroy(&f);
    embi_incr_set_verify(0);
    embi_arena_debug_poison(false);
}

/* A restyle that computes the same custom properties again gives the same custom property map, so a child that only
 * inherits keeps its style object. */
EMB_TEST(equal_custom_properties_keep_the_style_objects)
{
    embi_incr_set_verify(2);
    uint32_t base_fail = embi_incr_verify_failures();
    fx f = make("<html><body><div id=c class=c><p id=t class=t>x</p></div></body></html>",
                ".c{--k:red;--pad:2px} .c .t{color:var(--k)} .flag{border-top:2px solid}");
    embi_style_resolve_document(f.eng, f.doc);
    const void *ts = by_id(&f, "t")->style;
    set_attr(&f, by_id(&f, "c"), "class", "c flag"); /* the parent's own style changes, its custom properties do not */
    embi_style_resolve_document(f.eng, f.doc);
    EMB_CHECK(by_id(&f, "c")->style != nullptr);
    EMB_CHECK(by_id(&f, "t")->style == ts);
    EMB_CHECK(embi_incr_verify_failures() == base_fail);
    destroy(&f);
    embi_incr_set_verify(0);
}

/* Setting an attribute to the value it has changes nothing: no restyle, no origin for layout. */
EMB_TEST(same_value_attribute_set_restyles_nothing)
{
    fx f = make(k_page, k_css);
    embi_style_track(f.eng, f.doc, true);
    embi_style_resolve_document(f.eng, f.doc);
    embi_style_delta d;
    embi_style_take_delta(f.eng, f.doc, &d);
    embi_style_release_grave(f.eng, f.doc);
    uint64_t t0 = total(&f);
    set_attr(&f, by_id(&f, "c"), "class", "x");
    set_attr(&f, by_id(&f, "c"), "id", "c");
    embi_style_resolve_document(f.eng, f.doc);
    EMB_CHECK(total(&f) == t0);
    embi_style_take_delta(f.eng, f.doc, &d);
    EMB_CHECK(!d.lost && d.nchanges == 0 && d.norigins == 0);
    embi_style_release_grave(f.eng, f.doc);
    set_attr(&f, by_id(&f, "c"), "class", "hot"); /* a real change still restyles */
    embi_style_resolve_document(f.eng, f.doc);
    EMB_CHECK(total(&f) > t0);
    destroy(&f);
}

/* A ::before whose color changes is a paint change of its element (its boxes keep their place); one whose content
 * changes is a layout change. */
EMB_TEST(pseudo_element_changes_are_classified)
{
    embi_incr_set_verify(2);
    fx f = make("<html><body><p id=p class=t>x</p></body></html>",
                ".t::before{content:'>';color:red} .t.on::before{color:blue} .t.wide::before{content:'>>'}");
    embi_style_track(f.eng, f.doc, true);
    embi_style_resolve_document(f.eng, f.doc);
    embi_style_delta d;
    embi_style_take_delta(f.eng, f.doc, &d);
    embi_style_release_grave(f.eng, f.doc);
    embi_element *p = by_id(&f, "p");
    set_attr(&f, p, "class", "t on");
    embi_style_resolve_document(f.eng, f.doc);
    embi_style_take_delta(f.eng, f.doc, &d);
    const embi_style_change *c = find_change(&d, p);
    EMB_REQUIRE(c != nullptr);
    EMB_CHECK(c->pseudo && c->cls == EMBI_SCH_PAINT);
    embi_style_release_grave(f.eng, f.doc);
    set_attr(&f, p, "class", "t wide");
    embi_style_resolve_document(f.eng, f.doc);
    embi_style_take_delta(f.eng, f.doc, &d);
    c = find_change(&d, p);
    EMB_REQUIRE(c != nullptr);
    EMB_CHECK(c->pseudo && c->cls == EMBI_SCH_LAYOUT);
    embi_style_release_grave(f.eng, f.doc);
    set_attr(&f, p, "class", "");
    embi_style_resolve_document(f.eng, f.doc);
    embi_style_take_delta(f.eng, f.doc, &d);
    c = find_change(&d, p);
    EMB_REQUIRE(c != nullptr);
    EMB_CHECK(c->pseudo && c->cls == EMBI_SCH_LAYOUT); /* the ::before goes away */
    embi_style_release_grave(f.eng, f.doc);
    EMB_CHECK(embi_incr_verify_failures() == 0);
    destroy(&f);
    embi_incr_set_verify(0);
}

/* :nth-child(An+B of S) and :nth-last-child with a user-action pseudo-class in S, at any depth of S: a hover flip on one
 * li changes which sibling matches, also a sibling whose own state did not flip and the descendants of the siblings. */
EMB_TEST(nth_of_a_user_state_restyles_the_siblings)
{
    embi_incr_set_verify(2);
    uint32_t base_fail = embi_incr_verify_failures();
    fx f = make("<html><body><ul id=u><li id=a><b id=ab>a</b></li><li id=b><b id=bb>b</b></li><li id=c><b id=cb>c</b></li>"
                "</ul></body></html>",
                "li:nth-child(1 of :hover){color:red} li:nth-child(2 of :not(:hover)){font-weight:bold}"
                " li:nth-last-child(1 of :is(.z, :not(:is(:hover)))) b{text-decoration:underline}");
    embi_sel_hooks hooks = {nullptr, hover_state};
    embi_style_set_sel_hooks(f.eng, &hooks);
    g_hovered = nullptr;
    embi_style_resolve_document(f.eng, f.doc);
    const char *ids[] = {"a", "b", "a", "c", nullptr};
    embi_element *was = nullptr;
    for (int i = 0; i < 5; i++) {
        embi_element *now = ids[i] != nullptr ? by_id(&f, ids[i]) : nullptr;
        flip_hover(&f, was, now);
        was = now;
        embi_style_resolve_document(f.eng, f.doc);
        EMB_CHECK(embi_incr_verify_failures() == base_fail);
    }
    destroy(&f);
    g_hovered = nullptr;
    embi_incr_set_verify(0);
}

/* ---- CF1 descendant feature filters: an ancestor's class, id or attribute change restyles only the descendants whose
 * id, class or tag a rule reaching them names; each case below would leave a stale style (a verification failure)
 * if the filter skipped an element it must restyle ---- */

typedef struct mut {
    const char *id, *attr, *value;
} mut;

static void filter_case(const char *page, const char *css, const mut *muts)
{
    embi_incr_set_verify(2);
    uint32_t base_fail = embi_incr_verify_failures();
    fx f = make(page, css);
    embi_style_resolve_document(f.eng, f.doc);
    for (const mut *m = muts; m->id != nullptr; m++) {
        set_attr(&f, by_id(&f, m->id), m->attr, m->value);
        embi_style_resolve_document(f.eng, f.doc);
        if (embi_incr_verify_failures() != base_fail) {
            SDL_Log("stale style after %s.%s=\"%s\" under \"%s\"", m->id, m->attr, m->value, css);
            EMB_CHECK(embi_incr_verify_failures() == base_fail);
            break;
        }
    }
    destroy(&f);
    embi_incr_set_verify(0);
}

static const char *k_fpage =
    "<!doctype html><html><body><div id=s1></div><div id=r><p id=pb class=b>b<span id=sb class=c>c</span></p>"
    "<p id=pc class=c>c</p><p id=pn>n<span id=sn>s</span><i id=in class=y>i</i></p>"
    "<ul id=u><li id=l1>1</li><li id=l2 class=c>2</li><li id=l3 class=c>3</li><li id=l4>4</li></ul></div>"
    "<div id=s2 class=b><p id=q><span id=qc class=c>c</span></p></div></body></html>";

static const mut k_toggle_r[] = {{"r", "class", "a"}, {"r", "class", "a b"}, {"r", "class", "b"}, {"r", "class", "a"},
                                 {"r", "class", ""}, {nullptr, nullptr, nullptr}};

EMB_TEST(feature_filter_is_and_not_subjects)
{
    filter_case(k_fpage, ".a :is(.b,.c){color:red}", k_toggle_r);
    filter_case(k_fpage, ".a :is(.b,#sn){color:red}", k_toggle_r);
    filter_case(k_fpage, ".a :not(.b){color:red}", k_toggle_r);
    filter_case(k_fpage, ".a span:not(.c){color:red}", k_toggle_r);
    filter_case(k_fpage, ".a:not(.b) .c{color:red} .a:not(.b) i{color:blue}", k_toggle_r);
    filter_case(k_fpage, ":not(.a) .c{color:red}", k_toggle_r);
}

EMB_TEST(feature_filter_sibling_then_descendant)
{
    static const mut m[] = {{"s1", "class", "a"}, {"r", "class", "b"}, {"s1", "class", ""}, {"s1", "class", "a"},
                            {"r", "class", ""}, {"s1", "class", ""}, {nullptr, nullptr, nullptr}};
    filter_case(k_fpage, ".a + .b .c{color:red} .a ~ .b span{color:blue}", m);
    filter_case(k_fpage, ".a + .b .c{color:red}", k_toggle_r);
}

EMB_TEST(feature_filter_attribute_and_id_ancestors)
{
    static const mut m[] = {{"r", "data-x", ""}, {"r", "data-x", "1"}, {"u", "data-x", "1"}, {"r", "id", "r2"},
                            {nullptr, nullptr, nullptr}};
    filter_case(k_fpage, "[data-x] .y{color:red} [data-x=\"1\"] li{color:blue} #r2 .c{color:green}", m);
    static const mut m2[] = {{"r", "id", "zz"}, {"zz", "id", "r"}, {nullptr, nullptr, nullptr}};
    filter_case(k_fpage, "#zz span{color:red} #r .c{color:blue}", m2);
}

EMB_TEST(feature_filter_nested_rules)
{
    filter_case(k_fpage, ".a { & .c{color:red} & > p{color:blue} }", k_toggle_r);
    filter_case(k_fpage, ".c { .a & {color:red} }", k_toggle_r);
}

EMB_TEST(feature_filter_nth_of_and_type_only_subjects)
{
    static const mut m[] = {{"r", "class", "a"}, {"l1", "class", "c"}, {"l2", "class", ""}, {"l4", "class", "c"},
                            {"r", "class", ""}, {"l3", "class", ""}, {"r", "class", "a"}, {nullptr, nullptr, nullptr}};
    filter_case(k_fpage, ".a li:nth-child(2 of .c){color:red} .a :nth-last-child(1 of .c){color:blue}", m);
    filter_case(k_fpage, ".a span{color:red} .a > *{padding-top:1px} .a li + li{color:blue}", k_toggle_r);
}

/* More rules than the filter holds: past its cap it restyles every descendant, which must still be right. */
EMB_TEST(feature_filter_past_its_cap)
{
    filter_case(k_fpage,
                ".a .f1{color:red} .a .f2{color:red} .a .f3{color:red} .a .f4{color:red} .a .f5{color:red}"
                " .a .f6{color:red} .a .f7{color:red} .a .c{color:blue}",
                k_toggle_r);
}

/* Quirks mode matches class selectors ASCII case-insensitively, so a filter that compared classes exactly would skip
 * an element the rule selects; in no-quirks mode the same rules must not match, and the result is still compared. */
EMB_TEST(feature_filter_quirks_mode_class_case)
{
    static const char *quirks =
        "<html><body><div id=r><p id=p class=Item>x<span id=s class=iTEM>y</span></p><b id=b class=item>b</b></div>"
        "</body></html>";
    static const mut m[] = {{"r", "class", "On"}, {"r", "class", ""}, {"r", "class", "ON"}, {"r", "class", "on"},
                            {nullptr, nullptr, nullptr}};
    filter_case(quirks, ".on .ITEM{color:red} .ON .item{padding-top:1px}", m);
    filter_case(quirks, ".On .Item{color:red}", m);
    static const char *noquirks =
        "<!doctype html><html><body><div id=r><p id=p class=Item>x<span id=s class=iTEM>y</span></p>"
        "<b id=b class=item>b</b></div></body></html>";
    filter_case(noquirks, ".on .ITEM{color:red} .ON .item{padding-top:1px}", m);
}

/* ------------------------------------------------------------------ custom property changes cost their readers */

/* The text of the custom property name of an element as getComputedStyle gives it ("" when it has none). */
static void ctext(fx *f, const char *id, const char *name, char *out, size_t cap)
{
    embi_sb sb = {0};
    out[0] = 0;
    if (embi_style_element_custom_text(by_id(f, id), embi_atom_intern(name, (uint32_t)strlen(name)), &sb)) {
        SDL_snprintf(out, cap, "%.*s", (int)sb.len, sb.data);
    }
    embi_sb_free(&sb);
}

/* The computed value of a property of an element. */
static void vtext(fx *f, const char *id, embi_prop_id prop, char *out, size_t cap)
{
    embi_sb sb = {0};
    out[0] = 0;
    if (embi_style_value_text(by_id(f, id)->style, prop, &sb)) {
        SDL_snprintf(out, cap, "%.*s", (int)sb.len, sb.data);
    }
    embi_sb_free(&sb);
}

static embi_style_restyle_stats rstats(fx *f)
{
    embi_style_restyle_stats st;
    embi_style_restyle_stats_get(f->eng, f->doc, &st);
    return st;
}

/* Every element's custom properties (of the names given) and computed values (of the properties given), in document order:
 * what the elements show getComputedStyle. */
static void snapshot(fx *f, const char *const *names, uint32_t nn, const embi_prop_id *props, uint32_t np, embi_sb *out)
{
    out->len = 0;
    embi_node *top = &embi_document_element(f->doc)->base;
    for (embi_node *n = top; n != nullptr; n = embi_next_in_tree(top, n)) {
        if (n->type != EMBI_NODE_ELEMENT) {
            continue;
        }
        embi_element *el = (embi_element *)n;
        for (uint32_t i = 0; i < nn; i++) {
            embi_sb_append(out, EMBI_STR("|"));
            (void)embi_style_element_custom_text(el, embi_atom_intern(names[i], (uint32_t)strlen(names[i])), out);
        }
        for (uint32_t i = 0; i < np; i++) {
            embi_sb_append(out, EMBI_STR("|"));
            (void)embi_style_value_text(el->style, props[i], out);
        }
        embi_sb_append(out, EMBI_STR("\n"));
    }
}

/* The snapshot after the partial resolve equals the one a full resolve of the same document gives. */
static bool equals_full(fx *f, const char *const *names, uint32_t nn, const embi_prop_id *props, uint32_t np)
{
    embi_sb a = {0}, b = {0};
    embi_style_resolve_document(f->eng, f->doc);
    snapshot(f, names, nn, props, np, &a);
    embi_style_mark_dirty(f->eng, f->doc);
    embi_style_resolve_document(f->eng, f->doc);
    snapshot(f, names, nn, props, np, &b);
    bool same = a.len == b.len && memcmp(a.data, b.data, a.len) == 0;
    embi_sb_free(&a);
    embi_sb_free(&b);
    return same;
}

/* 8 sections of 12 nested divs, each div with a span and a b: about 300 elements under #top. The divs r0..r3 read --w. */
static char *deep_page(void)
{
    embi_sb sb = {0};
    embi_sb_append(&sb, EMBI_STR("<html><body><div id=top>"));
    for (int s = 0; s < 8; s++) {
        embi_sb_append(&sb, EMBI_STR("<section>"));
        for (int d = 0; d < 12; d++) {
            char buf[96];
            const int r = s * 12 + d == 5 ? 0 : s * 12 + d == 30 ? 1 : s * 12 + d == 59 ? 2 : s * 12 + d == 95 ? 3 : -1;
            if (r >= 0) {
                SDL_snprintf(buf, sizeof buf, "<div id=r%d class=r>", r);
            } else {
                SDL_snprintf(buf, sizeof buf, "<div id=d%d_%d>", s, d);
            }
            embi_sb_append(&sb, (embi_str){buf, (uint32_t)strlen(buf)});
            embi_sb_append(&sb, EMBI_STR("<span>s</span><b>b</b>"));
        }
        for (int d = 0; d < 12; d++) {
            embi_sb_append(&sb, EMBI_STR("</div>"));
        }
        embi_sb_append(&sb, EMBI_STR("</section>"));
    }
    embi_sb_append(&sb, EMBI_STR("</div></body></html>"));
    char *page = SDL_malloc(sb.len + 1);
    memcpy(page, sb.data, sb.len);
    page[sb.len] = 0;
    embi_sb_free(&sb);
    return page;
}

/* A change of a custom property on an ancestor of a deep tree restyles the k elements that read it, and looks only at them
 * and their ancestors: the other elements keep their styles, and getComputedStyle shows them the new value. */
EMB_TEST(custom_change_restyles_its_readers_and_looks_at_their_ancestors_only)
{
    embi_incr_set_verify(2);
    uint32_t base_fail = embi_incr_verify_failures();
    char *page = deep_page();
    fx f = make(page, "#top{--w:5px;--c:red} .r{width:var(--w)} span{color:var(--c)} b{padding-left:1px}");
    embi_style_resolve_document(f.eng, f.doc);
    const void *s70 = by_id(&f, "d5_10")->style;
    char v[64];
    for (int i = 0; i < 3; i++) {
        char st[32];
        SDL_snprintf(st, sizeof st, "--w:%dpx", 10 + i);
        set_attr(&f, by_id(&f, "top"), "style", st);
        embi_style_resolve_document(f.eng, f.doc);
        embi_style_restyle_stats rs = rstats(&f);
        /* #top (its style attribute), the 4 readers, and the children of the readers (their parent's values changed: they
         * are restyled in full, and come out the same) */
        EMB_CHECK_EQ_INT(rs.last_restyled, 1 + 4 + 10);
        EMB_CHECK(rs.last_custom_followed <= 4u * 13u); /* the readers' ancestors, looked at on the way */
        EMB_CHECK(rs.last_custom_skipped >= 8u);        /* subtrees not entered */
        EMB_CHECK(rs.last_restyled + rs.last_custom_followed < 80u);
        vtext(&f, "r2", EMBI_PROP_width, v, sizeof v);
        char want[16];
        SDL_snprintf(want, sizeof want, "%dpx", 10 + i);
        EMB_CHECK(strcmp(v, want) == 0);
        ctext(&f, "d5_10", "--w", v, sizeof v); /* deep, not a reader, not looked at */
        EMB_CHECK(strcmp(v, want) == 0);
        EMB_CHECK(by_id(&f, "d5_10")->style == s70);
    }
    /* every span reads --c */
    set_attr(&f, by_id(&f, "top"), "style", "--c:blue");
    embi_style_resolve_document(f.eng, f.doc);
    /* --w went back too: the readers of both, and the children of the --w readers that do not read --c */
    EMB_CHECK_EQ_INT(rstats(&f).last_restyled, 1 + 4 + 96 + 6);
    static const char *const names[] = {"--w", "--c"};
    static const embi_prop_id props[] = {EMBI_PROP_width, EMBI_PROP_color};
    set_attr(&f, by_id(&f, "top"), "style", "--w:3px");
    EMB_CHECK(equals_full(&f, names, 2, props, 2));
    EMB_CHECK(embi_incr_verify_failures() == base_fail);
    destroy(&f);
    SDL_free(page);
    embi_incr_set_verify(0);
}

/* What reads custom properties sees the values a full restyle gives after every change: var() with fallbacks, nested
 * references and cycles, custom properties defined from others, registered (typed) properties, generated content, and
 * elements whose styles are shared or matched from the cache under parents with other custom properties. */
static const char *k_rpage =
    "<html><body><div id=top class=top>"
    "<div id=a class=pa><p id=pa><span id=sa class=w>a</span><i id=ia>i</i></p></div>"
    "<div id=b class=pb><p id=pb><span id=sb class=w>b</span><i id=ib>i</i></p></div>"
    "<div id=f class=fb>f</div><div id=n class=nest><em id=ne>n</em></div><div id=cy class=cyc>c</div>"
    "<div id=t class=typed>t</div><p id=g class=gen>g</p><i id=x1>x</i><div id=y1>y</div>"
    "<i id=m1>m</i><section><div><span class=w>s</span></div></section><i id=m2 class=x>x</i>"
    "<section><div><span class=w>s</span></div></section></div></body></html>";
static const char *k_rcss =
    "@property --len{syntax:'<length>';inherits:true;initial-value:1px}"
    ".top{--w:4px;--k:7px;--len:2em} .pa{--w:1px} .pb{--w:2px} .w{width:var(--w)}"
    ".fb{width:var(--missing, var(--k, 9px))} .nest{--y:calc(var(--k) + 1px)} .nest em{margin-left:var(--y)}"
    ".cyc{--p:var(--q);--q:var(--p);padding-left:var(--p, 3px)} .typed{margin-top:var(--len)}"
    ".gen::after{content:var(--icon, none)} .on + div{padding-top:6px} section{--w:1px} .x + section{--w:2px}";

EMB_TEST(custom_readers_see_what_a_full_restyle_gives)
{
    embi_incr_set_verify(2);
    uint32_t base_fail = embi_incr_verify_failures();
    fx f = make(k_rpage, k_rcss);
    embi_style_resolve_document(f.eng, f.doc);
    static const char *const names[] = {"--w", "--k", "--y", "--p", "--len", "--icon"};
    static const embi_prop_id props[] = {EMBI_PROP_width, EMBI_PROP_margin_left, EMBI_PROP_padding_left,
                                         EMBI_PROP_margin_top};
    char v[64];
    vtext(&f, "sa", EMBI_PROP_width, v, sizeof v);
    EMB_CHECK(strcmp(v, "1px") == 0);
    vtext(&f, "sb", EMBI_PROP_width, v, sizeof v);
    EMB_CHECK(strcmp(v, "2px") == 0); /* (the spans match the same rules under parents of the same values) */
    ctext(&f, "ia", "--w", v, sizeof v);
    EMB_CHECK(strcmp(v, "1px") == 0);
    ctext(&f, "ib", "--w", v, sizeof v);
    EMB_CHECK(strcmp(v, "2px") == 0);
    EMB_CHECK(by_id(&f, "ia")->style == by_id(&f, "ib")->style); /* one style: the map is the parent's */
    static const char *steps[] = {"--k:11px", "--k:12px;--icon:'*'", "--w:6px", "--len:3em;--k:1px", "--icon:none",
                                  "--q:5px", "--p:8px", ""};
    for (uint32_t i = 0; i < sizeof steps / sizeof steps[0]; i++) {
        set_attr(&f, by_id(&f, "top"), "style", steps[i]);
        EMB_CHECK(equals_full(&f, names, 6, props, 4));
        if (i == 1) {
            EMB_CHECK(embi_style_generated(f.eng, by_id(&f, "g"), EMBI_PE_AFTER) != nullptr);
            vtext(&f, "ne", EMBI_PROP_margin_left, v, sizeof v);
            EMB_CHECK(strcmp(v, "13px") == 0);
            vtext(&f, "f", EMBI_PROP_width, v, sizeof v);
            EMB_CHECK(strcmp(v, "12px") == 0);
        }
        if (i == 3) {
            vtext(&f, "t", EMBI_PROP_margin_top, v, sizeof v);
            EMB_CHECK(strcmp(v, "48px") == 0);
        }
    }
    set_attr(&f, by_id(&f, "x1"), "class", "on"); /* the next sibling is restyled for it, in a frame of a change of --k */
    set_attr(&f, by_id(&f, "top"), "style", "--k:2px");
    embi_style_resolve_document(f.eng, f.doc);
    vtext(&f, "y1", EMBI_PROP_padding_top, v, sizeof v);
    EMB_CHECK(strcmp(v, "6px") == 0);
    /* the spans after #m1 and #m2 have the same identity and ancestors, and parents of the same style, but not the same
     * custom properties: neither cache gives one the other's style */
    for (int i = 0; i < 2; i++) {
        embi_node *sec = by_id(&f, i == 0 ? "m1" : "m2")->base.next;
        EMB_REQUIRE(sec != nullptr && sec->first_child != nullptr && sec->first_child->first_child != nullptr);
        embi_sb sb = {0};
        EMB_CHECK(embi_style_value_text(((embi_element *)sec->first_child->first_child)->style, EMBI_PROP_width, &sb));
        EMB_CHECK(sb.len == 3 && memcmp(sb.data, i == 0 ? "1px" : "2px", 3) == 0);
        embi_sb_free(&sb);
    }
    set_attr(&f, by_id(&f, "pa"), "style", "--w:30px"); /* a parent of a reader and a follower */
    embi_style_resolve_document(f.eng, f.doc);
    ctext(&f, "ia", "--w", v, sizeof v);
    EMB_CHECK(strcmp(v, "30px") == 0);
    vtext(&f, "sa", EMBI_PROP_width, v, sizeof v);
    EMB_CHECK(strcmp(v, "30px") == 0);
    EMB_CHECK(equals_full(&f, names, 6, props, 4));
    EMB_CHECK(embi_incr_verify_failures() == base_fail);
    destroy(&f);
    embi_incr_set_verify(0);
}

/* A registered property that does not inherit makes every map an element's own: the changes restyle as they did and give
 * what a full restyle gives. */
EMB_TEST(non_inherited_registered_properties_give_what_a_full_restyle_gives)
{
    embi_incr_set_verify(2);
    uint32_t base_fail = embi_incr_verify_failures();
    fx f = make(k_rpage, "@property --own{syntax:'<length>';inherits:false;initial-value:5px}"
                         ".top{--w:4px;--own:6px} .w{width:var(--w)} .pa{padding-left:var(--own)} .fb{width:var(--own)}");
    embi_style_resolve_document(f.eng, f.doc);
    static const char *const names[] = {"--w", "--own"};
    static const embi_prop_id props[] = {EMBI_PROP_width, EMBI_PROP_padding_left};
    char v[64];
    ctext(&f, "a", "--own", v, sizeof v);
    EMB_CHECK(strcmp(v, "5px") == 0); /* the initial value: it does not inherit */
    set_attr(&f, by_id(&f, "top"), "style", "--w:8px;--own:9px");
    EMB_CHECK(equals_full(&f, names, 2, props, 2));
    ctext(&f, "top", "--own", v, sizeof v);
    EMB_CHECK(strcmp(v, "9px") == 0);
    vtext(&f, "sa", EMBI_PROP_width, v, sizeof v);
    EMB_CHECK(strcmp(v, "8px") == 0);
    EMB_CHECK(embi_incr_verify_failures() == base_fail);
    destroy(&f);
    embi_incr_set_verify(0);
}

/* More non-inherited registered properties than an element declares or inherits: each is reset to its initial value on
 * every element, so the map being built holds all of them. */
EMB_TEST(many_non_inherited_registered_properties_fit_the_map_being_built)
{
    enum { nregs = 250 };
    const size_t cap = nregs * 80 + 64;
    char *css = malloc(cap);
    EMB_REQUIRE(css != nullptr);
    size_t k = 0;
    for (int i = 0; i < nregs; i++) {
        k += (size_t)SDL_snprintf(css + k, cap - k, "@property --r%d{syntax:'<length>';inherits:false;initial-value:%dpx}", i, i);
    }
    (void)SDL_snprintf(css + k, cap - k, ".top{--r7:70px}");
    fx f = make(k_rpage, css);
    embi_style_resolve_document(f.eng, f.doc);
    char v[64];
    ctext(&f, "a", "--r249", v, sizeof v);
    EMB_CHECK(strcmp(v, "249px") == 0);
    ctext(&f, "top", "--r7", v, sizeof v);
    EMB_CHECK(strcmp(v, "70px") == 0);
    ctext(&f, "a", "--r7", v, sizeof v);
    EMB_CHECK(strcmp(v, "7px") == 0); /* the initial value: it does not inherit */
    destroy(&f);
    free(css);
}

/* A class change that makes an element read the changed name, and one that makes another stop reading it, in the same
 * frame as the change of the name. */
EMB_TEST(reader_that_comes_or_goes_with_a_class_change_in_the_same_frame)
{
    embi_incr_set_verify(2);
    uint32_t base_fail = embi_incr_verify_failures();
    char *page = deep_page();
    fx f = make(page, "#top{--w:5px} .r{width:var(--w)} .q{width:var(--w)}");
    embi_style_resolve_document(f.eng, f.doc);
    char v[64];
    set_attr(&f, by_id(&f, "d3_7"), "class", "q"); /* starts reading --w */
    set_attr(&f, by_id(&f, "r1"), "class", "");     /* stops */
    set_attr(&f, by_id(&f, "top"), "style", "--w:21px");
    embi_style_resolve_document(f.eng, f.doc);
    vtext(&f, "d3_7", EMBI_PROP_width, v, sizeof v);
    EMB_CHECK(strcmp(v, "21px") == 0);
    vtext(&f, "r1", EMBI_PROP_width, v, sizeof v);
    EMB_CHECK(strcmp(v, "auto") == 0);
    set_attr(&f, by_id(&f, "top"), "style", "--w:22px"); /* the new reader is looked at, the old one is not */
    embi_style_resolve_document(f.eng, f.doc);
    EMB_CHECK_EQ_INT(rstats(&f).last_restyled, 1 + 4 + 10); /* (and the readers' children: 3 or 2 each) */
    vtext(&f, "d3_7", EMBI_PROP_width, v, sizeof v);
    EMB_CHECK(strcmp(v, "22px") == 0);
    static const char *const names[] = {"--w"};
    static const embi_prop_id props[] = {EMBI_PROP_width};
    set_attr(&f, by_id(&f, "d3_7"), "class", "");
    set_attr(&f, by_id(&f, "r1"), "class", "r");
    set_attr(&f, by_id(&f, "top"), "style", "--w:23px");
    EMB_CHECK(equals_full(&f, names, 1, props, 1));
    vtext(&f, "r1", EMBI_PROP_width, v, sizeof v);
    EMB_CHECK(strcmp(v, "23px") == 0);
    EMB_CHECK(embi_incr_verify_failures() == base_fail);
    destroy(&f);
    SDL_free(page);
    embi_incr_set_verify(0);
}

static void no_value_steps(bool verify)
{
    embi_incr_set_verify(verify ? 2 : 0);
    uint32_t base_fail = embi_incr_verify_failures();
    fx f = make("<html id=h><body id=bd><div id=d class=a><span id=s></span><i id=i></i></div>"
                "<p id=p class=pp><b id=pb></b></p></body></html>",
                ".a{--a:10px} .b{--b:var(--a)} .w{width:var(--b)} .pp{--a:4px}");
    embi_style_resolve_document(f.eng, f.doc);
    static const char *const names[] = {"--a", "--b", "--c"};
    static const embi_prop_id props[] = {EMBI_PROP_width};
    static const struct {
        const char *host, *decl, *el, *cls, *a, *b;
    } steps[] = {
        {"h", "--c:var(--a)", "s", "b", "10px", "10px"},   /* the root's map: --c is guaranteed-invalid, no entry */
        {"h", "--c:var(--nope)", "s", "b w", "10px", "10px"},
        {"bd", "--c:var(--zz)", "pb", "b", "4px", "4px"},   /* the same below the root */
        {"bd", "--c:var(--a)", "i", "b w", "10px", "10px"}, /* --a is not defined on body either */
        {"h", "", "s", "", "10px", ""},
    };
    char v[64];
    for (uint32_t i = 0; i < sizeof steps / sizeof steps[0]; i++) {
        set_attr(&f, by_id(&f, steps[i].host), "style", steps[i].decl);
        set_attr(&f, by_id(&f, steps[i].el), "class", steps[i].cls);
        embi_style_resolve_document(f.eng, f.doc);
        ctext(&f, steps[i].el, "--a", v, sizeof v);
        EMB_CHECK(strcmp(v, steps[i].a) == 0);
        ctext(&f, steps[i].el, "--b", v, sizeof v);
        EMB_CHECK(strcmp(v, steps[i].b) == 0);
        EMB_CHECK(equals_full(&f, names, 3, props, 1));
    }
    vtext(&f, "i", EMBI_PROP_width, v, sizeof v);
    EMB_CHECK(strcmp(v, "10px") == 0);
    EMB_CHECK(embi_incr_verify_failures() == base_fail);
    destroy(&f);
    embi_incr_set_verify(0);
}

/* A change of an ancestor's custom properties that changes no value (a declaration that computes to nothing, so the map is
 * another object with the same entries), in the same frame as an own change below an element that declares custom
 * properties: that element keeps its declarations, and what is restyled below it sees them (without the verification,
 * which would mend the partial pass's result, and with it). */
EMB_TEST(custom_change_of_no_value_keeps_the_declarations_below)
{
    no_value_steps(false);
    no_value_steps(true);
}

/* The elements' style objects, in document order. */
static uint32_t style_ptrs(fx *f, const void **out, uint32_t cap)
{
    uint32_t n = 0;
    embi_node *top = &embi_document_element(f->doc)->base;
    for (embi_node *c = top; c != nullptr && n < cap; c = embi_next_in_tree(top, c)) {
        if (c->type == EMBI_NODE_ELEMENT) {
            out[n++] = ((embi_element *)c)->style;
        }
    }
    return n;
}

/* An ancestor's style attribute set again with one value changed: the entries of the others are new tokens of the same text
 * (at other offsets).
 * The elements below that hold maps of their own (they declare custom properties, or a registered property that does not
 * inherit makes every map an element's own) take the new tokens as a full restyle does: the partial restyle gives the style
 * objects a full restyle gives (what a layout compares), not only equal values. */
EMB_TEST(custom_tokens_of_the_same_text_reach_the_maps_below)
{
    for (int reg = 0; reg < 2; reg++) {
        fx f = make("<html><body><div id=top style='--b:2px;--a:1px;--t:\"s\"'><div id=d class=d><p id=p class=w>p</p>"
                    "<i id=i>i</i></div><section id=s><span id=sp class=w>s</span></section></div></body></html>",
                    reg != 0 ? "@property --own{syntax:'<length>';inherits:false;initial-value:1px}"
                               ".d{--q:var(--a)} .w{width:var(--b)} #s{--z:3px}"
                             : ".d{--q:var(--a)} .w{width:var(--b)} #s{--z:3px}");
        embi_style_resolve_document(f.eng, f.doc);
        /* (--b's text gets longer or shorter: the tokens of --a and --t come at other offsets, so they are other objects) */
        static const char *const vals[] = {"--b:30px;--a:1px;--t:\"s\"", "--b:300px;--a:1px;--t:\"s\";--c:1px",
                                           "--b:4px;--a:1px;--t:\"s\""};
        for (uint32_t k = 0; k < 3; k++) {
            set_attr(&f, by_id(&f, "top"), "style", vals[k]);
            embi_style_resolve_document(f.eng, f.doc);
            const void *a[32], *b[32];
            uint32_t na = style_ptrs(&f, a, 32);
            embi_style_mark_dirty(f.eng, f.doc);
            embi_style_resolve_document(f.eng, f.doc);
            uint32_t nb = style_ptrs(&f, b, 32);
            EMB_CHECK_EQ_INT(na, nb);
            uint32_t same = 0;
            for (uint32_t i = 0; i < na && i < nb; i++) {
                same += a[i] == b[i] ? 1u : 0u;
            }
            EMB_CHECK_EQ_INT(same, na);
        }
        char v[64];
        ctext(&f, "i", "--q", v, sizeof v);
        EMB_CHECK(strcmp(v, "1px") == 0);
        vtext(&f, "sp", EMBI_PROP_width, v, sizeof v);
        EMB_CHECK(strcmp(v, "4px") == 0);
        destroy(&f);
    }
}

/* The instances of an SVG use element are styled under its style: it keeps its custom map, which follows the changes of its
 * ancestors' custom properties, and so do the styles computed under it. */
EMB_TEST(svg_use_instances_see_the_new_custom_properties)
{
    embi_incr_set_verify(2);
    uint32_t base_fail = embi_incr_verify_failures();
    fx f = make("<html><body><div id=top><svg><defs><g id=sym><g id=inner><rect id=rr class=rc></rect></g></g></defs>"
                "<g id=host><use id=u href='#sym'></use></g></svg></div></body></html>",
                "#top{--w:3px} .rc{stroke-width:var(--w)}");
    embi_style_resolve_document(f.eng, f.doc);
    embi_atom w = embi_atom_intern("--w", 3);
    for (int i = 0; i < 2; i++) {
        char st[32], want[16];
        SDL_snprintf(st, sizeof st, "--w:%dpx", 7 + i);
        SDL_snprintf(want, sizeof want, "%dpx", 7 + i);
        set_attr(&f, by_id(&f, "top"), "style", st);
        embi_style_resolve_document(f.eng, f.doc);
        const embi_style *g = embi_style_compute_under(f.eng, by_id(&f, "inner"), by_id(&f, "u")->style);
        EMB_REQUIRE(g != nullptr);
        const embi_style *r = embi_style_compute_under(f.eng, by_id(&f, "rr"), g);
        EMB_REQUIRE(r != nullptr);
        embi_sb sb = {0};
        EMB_CHECK(embi_style_custom_text(r, w, &sb) && sb.len == strlen(want) && memcmp(sb.data, want, sb.len) == 0);
        sb.len = 0;
        EMB_CHECK(embi_style_value_text(r, EMBI_PROP_stroke_width, &sb) && sb.len == strlen(want) &&
                  memcmp(sb.data, want, sb.len) == 0);
        embi_sb_free(&sb);
        embi_style_release(f.eng, r);
        embi_style_release(f.eng, g);
    }
    EMB_CHECK(embi_incr_verify_failures() == base_fail);
    destroy(&f);
    embi_incr_set_verify(0);
}

/* The animation layer reads the custom properties of the styles it is given: it gets them with their maps (an element with
 * a transition declared, and one with animation state), and none of the elements that declare neither is handed to it for a
 * change of custom properties alone. */
typedef struct anim_probe {
    const embi_element *watch;
    const embi_element *busy; /* has "animation state" */
    uint32_t calls, watch_calls;
    char base[32], old[32], parent[32];
} anim_probe;
static anim_probe g_probe;

static void probe_text(const embi_style *s, char *out, size_t cap)
{
    embi_sb sb = {0};
    out[0] = 0;
    if (s != nullptr && embi_style_custom_text(s, embi_atom_intern("--w", 3), &sb)) {
        SDL_snprintf(out, cap, "%.*s", (int)sb.len, sb.data);
    }
    embi_sb_free(&sb);
}

static const embi_style *probe_apply(void *user, embi_style_engine *e, embi_element *el, const embi_style *old_slot,
                                     const embi_style *base, const embi_style *parent, bool is_root)
{
    (void)user;
    (void)e;
    (void)is_root;
    g_probe.calls++;
    if (el == g_probe.watch || el == g_probe.busy) {
        g_probe.watch_calls++;
        probe_text(base, g_probe.base, sizeof g_probe.base);
        probe_text(old_slot, g_probe.old, sizeof g_probe.old);
        probe_text(parent, g_probe.parent, sizeof g_probe.parent);
    }
    return base;
}

static bool probe_idle(void *user, const embi_element *el)
{
    (void)user;
    return el != g_probe.busy;
}

EMB_TEST(animation_layer_gets_styles_with_their_custom_properties)
{
    fx f = make("<html><body><div id=top><div id=mid><p id=tr class=tr>t</p><p id=busy>b</p><p id=plain>p</p></div></div>"
                "</body></html>",
                /* (an animation: an element that declares transitions alone and has no animation state follows a change
                 * of custom properties it does not read without asking the layer, see below) */
                "#top{--w:3px} .tr{transition:color 1s;animation:k 1s} @keyframes k{from{color:red}}");
    memset(&g_probe, 0, sizeof g_probe);
    embi_style_anim_hooks h = {.user = nullptr, .apply = probe_apply, .idle = probe_idle};
    embi_style_set_anim_hooks(f.eng, &h);
    embi_style_resolve_document(f.eng, f.doc);
    g_probe.watch = by_id(&f, "tr");
    set_attr(&f, by_id(&f, "top"), "style", "--w:9px");
    g_probe.calls = g_probe.watch_calls = 0;
    embi_style_resolve_document(f.eng, f.doc);
    EMB_CHECK_EQ_INT(g_probe.watch_calls, 1);
    EMB_CHECK(strcmp(g_probe.base, "9px") == 0);
    EMB_CHECK(strcmp(g_probe.old, "3px") == 0);
    EMB_CHECK(strcmp(g_probe.parent, "9px") == 0);
    EMB_CHECK_EQ_INT(g_probe.calls, 2); /* #top (its own change) and .tr: not #mid, #busy's siblings or #plain */
    /* an element with animation state */
    g_probe.watch = nullptr;
    g_probe.busy = by_id(&f, "busy");
    set_attr(&f, by_id(&f, "busy"), "style", "color:red"); /* restyled once with state: it is looked at from now on */
    embi_style_resolve_document(f.eng, f.doc);
    set_attr(&f, by_id(&f, "top"), "style", "--w:10px");
    g_probe.watch_calls = 0;
    embi_style_resolve_document(f.eng, f.doc);
    EMB_CHECK_EQ_INT(g_probe.watch_calls, 1);
    EMB_CHECK(strcmp(g_probe.base, "10px") == 0);
    EMB_CHECK(strcmp(g_probe.old, "9px") == 0);
    char v[64];
    probe_text(by_id(&f, "busy")->style, v, sizeof v); /* with state, the slot keeps the style with its map */
    EMB_CHECK(strcmp(v, "10px") == 0);
    probe_text(by_id(&f, "tr")->style, v, sizeof v); /* without, the slot holds the style that has none */
    EMB_CHECK(v[0] == 0);
    ctext(&f, "tr", "--w", v, sizeof v);
    EMB_CHECK(strcmp(v, "10px") == 0);
    embi_style_set_anim_hooks(f.eng, nullptr);
    destroy(&f);
    memset(&g_probe, 0, sizeof g_probe);
}

/* ------------------------------------------------------------------ sharing between the rows of a list */

static const char *k_spage = "<html><body><div id=list></div></body></html>";
static const char *k_scss =
    ".row{position:absolute} .eye{color:gray} .row .name{color:red} .row.sel .name{color:blue}"
    "[data-k=\"2\"] .name{border-top-width:3px;border-top-style:solid} .row:hover .eye{color:green}"
    ".name:lang(fr){color:purple} .hot{padding-left:2px}";

/* Appends n rows (no ids) to #list, as a page rebuilds a list: each has its own data-* and aria-* attributes and inline top. The
 * row sel gets the class sel, the row k2 data-k=2, the row fr lang=fr; row 3 has data-g=b, the others data-g=a. */
static void add_rows(fx *f, uint32_t n, uint32_t first, uint32_t sel, uint32_t k2, uint32_t fr)
{
    embi_sb sb = {0};
    for (uint32_t i = first; i < first + n; i++) {
        char buf[256];
        int len = SDL_snprintf(buf, sizeof buf,
                               "<div class=\"row%s\" data-id=%u data-k=%u data-g=%s aria-label=r%u style=\"top:%upx\"%s><span class=eye>"
                               "</span><span class=name>x</span></div>",
                               i == sel ? " sel" : "", i, i == k2 ? 2u : 1u, i == 3 ? "b" : "a", i, i * 20u,
                               i == fr ? " lang=fr" : "");
        embi_sb_append(&sb, (embi_str){buf, (uint32_t)len});
    }
    embi_element *list = by_id(f, "list");
    embi_html_parser_config cfg = {.scripting = true};
    embi_node *frag = embi_html_parse_fragment(list, (embi_str){sb.data, (uint32_t)sb.len}, &cfg);
    EMB_REQUIRE(frag != nullptr);
    EMB_REQUIRE(embi_append_child(&list->base, frag) == EMBI_DOM_OK);
    embi_destroy_detached(frag);
    embi_sb_free(&sb);
}

/* The span k (0: eye, 1: name) of row i of #list. */
static embi_element *row_span(fx *f, uint32_t i, uint32_t k)
{
    embi_node *r = by_id(f, "list")->base.first_child;
    for (uint32_t j = 0; j < i && r != nullptr; j++) {
        r = r->next;
    }
    EMB_CHECK(r != nullptr && r->first_child != nullptr);
    return (embi_element *)(k == 0 ? r->first_child : r->first_child->next);
}

static void stext(const embi_element *el, embi_prop_id prop, char *out, size_t cap)
{
    embi_sb sb = {0};
    out[0] = 0;
    if (embi_style_value_text(el->style, prop, &sb)) {
        SDL_snprintf(out, cap, "%.*s", (int)sb.len, sb.data);
    }
    embi_sb_free(&sb);
}

static uint64_t share_hits(fx *f)
{
    embi_style_stats st;
    embi_style_engine_stats(f->eng, &st);
    return st.share_hits;
}

/* Rows that differ only in attributes no rule reads (data-*, aria-*, the inline top) are the same ancestor for the sharing
 * cache: their spans share styles. A row whose attribute a selector reads ([data-k=2]) or whose class differs does not. And
 * while an element is hovered, a span whose rules read the state of its row (.row:hover .eye) shares with the spans of rows
 * in the same state only. Every result is the one a full cascade gives (the engine's verification, counting mode). */
EMB_TEST(rows_that_differ_in_attributes_no_rule_reads_share_their_children_styles)
{
    embi_incr_set_verify(2);
    uint32_t base_fail = embi_incr_verify_failures();
    fx f = make(k_spage, k_scss);
    embi_sel_hooks hooks = {nullptr, hover_state};
    embi_style_set_sel_hooks(f.eng, &hooks);
    g_hovered = nullptr;
    embi_style_resolve_document(f.eng, f.doc);
    uint64_t h0 = share_hits(&f);
    add_rows(&f, 20, 0, 5, 7, 9);
    embi_style_resolve_document(f.eng, f.doc);
    /* 17 plain rows: the eye and the name of the first are cascaded, the 16 others of each share (rows 5, 7 and 9 stand
     * apart: a class, an attribute a selector reads, an attribute :lang reads) */
    EMB_CHECK_EQ_INT(share_hits(&f) - h0, 32);
    char a[64], b[64];
    stext(row_span(&f, 5, 1), EMBI_PROP_color, a, sizeof a);
    stext(row_span(&f, 3, 1), EMBI_PROP_color, b, sizeof b);
    EMB_CHECK(strcmp(a, b) != 0);
    stext(row_span(&f, 7, 1), EMBI_PROP_border_top_width, a, sizeof a);
    stext(row_span(&f, 8, 1), EMBI_PROP_border_top_width, b, sizeof b);
    EMB_CHECK(strcmp(a, "3px") == 0 && strcmp(b, "0px") == 0);
    stext(row_span(&f, 9, 1), EMBI_PROP_color, a, sizeof a);
    stext(row_span(&f, 8, 1), EMBI_PROP_color, b, sizeof b);
    EMB_CHECK(strcmp(a, b) != 0);
    EMB_CHECK(embi_incr_verify_failures() == base_fail);

    /* a class change of the names of rows 10 to 19: the rows are only passed through, and lit for the names' cascades (their
     * identity as ancestors is taken then); the first name is cascaded, the 9 others share */
    for (uint32_t i = 10; i < 20; i++) {
        set_attr(&f, row_span(&f, i, 1), "class", "name hot");
    }
    h0 = share_hits(&f);
    embi_style_resolve_document(f.eng, f.doc);
    EMB_CHECK_EQ_INT(share_hits(&f) - h0, 9);
    EMB_CHECK(embi_incr_verify_failures() == base_fail);

    /* a second batch while the name of its row 25 is hovered (row 25 is :hover): no element is idle */
    add_rows(&f, 20, 20, 999, 999, 999);
    flip_hover(&f, nullptr, row_span(&f, 25, 1));
    h0 = share_hits(&f);
    embi_style_resolve_document(f.eng, f.doc);
    /* at least: the eyes of 18 new rows share (the first is cascaded, row 25's matches .row:hover .eye), the names of 18 too
     * (the first is cascaded, row 25's is hovered itself) */
    EMB_CHECK(share_hits(&f) - h0 >= 36);
    stext(row_span(&f, 25, 0), EMBI_PROP_color, a, sizeof a);
    stext(row_span(&f, 24, 0), EMBI_PROP_color, b, sizeof b);
    EMB_CHECK(strcmp(a, b) != 0);
    stext(row_span(&f, 3, 0), EMBI_PROP_color, a, sizeof a);
    EMB_CHECK(strcmp(a, b) == 0);
    EMB_CHECK(embi_incr_verify_failures() == base_fail);

    /* new sheets name data-g: a full restyle, in which row 3 stands apart and the other rows still share */
    flip_hover(&f, row_span(&f, 25, 1), nullptr);
    embi_css_hooks ch = {nullptr, embi_prop_decl_ok, nullptr};
    embi_css_parse_opts opts = {nullptr, &ch, EMBI_STR("")};
    embi_css_sheet *two = embi_css_sheet_parse(S("[data-g=b] .name{color:orange}"), &opts);
    embi_css_sheet *sheets[2] = {f.sheet, two};
    embi_document_set_author_sheets(f.eng, f.doc, sheets, 2);
    h0 = share_hits(&f);
    embi_style_resolve_document(f.eng, f.doc);
    EMB_CHECK(share_hits(&f) - h0 >= 60);
    stext(row_span(&f, 3, 1), EMBI_PROP_color, a, sizeof a);
    stext(row_span(&f, 4, 1), EMBI_PROP_color, b, sizeof b);
    EMB_CHECK(strcmp(a, b) != 0);
    stext(row_span(&f, 6, 1), EMBI_PROP_color, a, sizeof a);
    EMB_CHECK(strcmp(a, b) == 0);
    g_hovered = nullptr;
    embi_style_set_sel_hooks(f.eng, nullptr);
    destroy(&f);
    embi_css_sheet_unref(two);
    embi_incr_set_verify(0);
}

/* Zebra rows: the spans of odd and even rows have the same identity and ancestors but parents of other inherited values, so
 * other keys of the same set of the sharing cache; the set holds both, and every span but the first of each kind shares. The
 * count is the same in every run (the set does not depend on addresses): checked over engines whose styles live elsewhere. */
EMB_TEST(zebra_rows_share_with_both_parents_and_count_the_same_every_time)
{
    embi_sb sb = {0};
    embi_sb_append(&sb, EMBI_STR("<html><body><div id=list>"));
    for (int i = 0; i < 24; i++) {
        embi_sb_append(&sb, EMBI_STR("<div class=row><span class=eye>e</span><span class=name>n</span></div>"));
    }
    embi_sb_append(&sb, EMBI_STR("</div></body></html>"));
    char *page = SDL_malloc(sb.len + 1);
    memcpy(page, sb.data, sb.len);
    page[sb.len] = 0;
    embi_sb_free(&sb);
    uint64_t first = 0;
    void *pad[4] = {nullptr};
    for (int run = 0; run < 4; run++) {
        pad[run] = SDL_malloc(4096u << run); /* the next engine's styles live elsewhere */
        fx f = make(page, ".row:nth-child(odd){color:red} .eye{padding-left:1px} .name{padding-left:2px}");
        embi_style_resolve_document(f.eng, f.doc);
        const uint64_t h = share_hits(&f);
        /* 48 spans: the eye and the name of an odd and of an even row are cascaded, the 44 others share */
        EMB_CHECK_EQ_INT(h, 44);
        if (run == 0) {
            first = h;
        }
        EMB_CHECK_EQ_INT(h, first);
        char a[64], b[64];
        stext(row_span(&f, 0, 1), EMBI_PROP_color, a, sizeof a);
        stext(row_span(&f, 1, 1), EMBI_PROP_color, b, sizeof b);
        EMB_CHECK(strcmp(a, b) != 0);
        destroy(&f);
    }
    for (int run = 0; run < 4; run++) {
        SDL_free(pad[run]);
    }
    SDL_free(page);
}

/* The set of a key is the element's identity and its ancestors': the spans of rows of six inherited colours (by position, so
 * the rows look the same as ancestors), in turn, are six keys of one set, which holds four: the keys take the ways in turn and
 * each evicts one the next rows need, so none shares. With four colours, every span after the first four shares. */
EMB_TEST(a_sharing_set_holds_four_parents_of_one_identity)
{
    static const uint32_t want[2] = {0, 32};
    for (int k = 0; k < 2; k++) {
        const int nc = k == 0 ? 6 : 4;
        embi_sb sb = {0};
        embi_sb_append(&sb, EMBI_STR("<html><body><div id=list>"));
        for (int i = 0; i < 36; i++) {
            embi_sb_append(&sb, EMBI_STR("<div class=row><span class=eye>e</span></div>"));
        }
        embi_sb_append(&sb, EMBI_STR("</div></body></html>"));
        char *page = SDL_malloc(sb.len + 1);
        memcpy(page, sb.data, sb.len);
        page[sb.len] = 0;
        embi_sb_free(&sb);
        char css[512];
        int o = 0;
        for (int c = 0; c < nc; c++) {
            o += SDL_snprintf(css + o, sizeof css - (size_t)o, ".row:nth-child(%dn+%d){color:#%d00}", nc, c + 1, c + 1);
        }
        SDL_snprintf(css + o, sizeof css - (size_t)o, ".eye{padding-left:1px}");
        fx f = make(page, css);
        embi_style_resolve_document(f.eng, f.doc);
        EMB_CHECK_EQ_INT(share_hits(&f), want[k]); /* (the rows match by position: they do not share) */
        char a[64], b[64];
        stext(row_span(&f, 1, 0), EMBI_PROP_color, a, sizeof a);
        stext(row_span(&f, 1 + nc, 0), EMBI_PROP_color, b, sizeof b);
        EMB_CHECK(strlen(a) > 0 && strcmp(a, b) == 0);
        stext(row_span(&f, 2, 0), EMBI_PROP_color, b, sizeof b);
        EMB_CHECK(strcmp(a, b) != 0);
        destroy(&f);
        SDL_free(page);
    }
}

/* ------------------------------------------------------------------ the grave holds each old style once */

static char *grave_page(uint32_t rows)
{
    embi_sb sb = {0};
    embi_sb_append(&sb, S("<html><body><div id=list>"));
    for (uint32_t i = 0; i < rows; i++) {
        char buf[64];
        int len = SDL_snprintf(buf, sizeof buf, "<div id=r%u class=r>row %u</div>", i, i);
        embi_sb_append(&sb, (embi_str){buf, (uint32_t)len});
    }
    embi_sb_append(&sb, S("</div><p id=solo class=r>solo</p></body></html>"));
    embi_sb_cstr(&sb);
    char *out = SDL_strdup(sb.data);
    embi_sb_free(&sb);
    return out;
}

static embi_element *grave_row(fx *f, uint32_t i)
{
    char id[16];
    SDL_snprintf(id, sizeof id, "r%u", i);
    return by_id(f, id);
}

/* Whether every style of want[0..n) is in the grave, and the grave holds no style twice. */
static bool grave_is_set_of(fx *f, const embi_style *const *want, uint32_t n)
{
    const uint32_t g = embi_style_grave_count(f->eng, f->doc);
    for (uint32_t i = 0; i < g; i++) {
        for (uint32_t j = i + 1; j < g; j++) {
            if (embi_style_grave_at(f->eng, f->doc, i) == embi_style_grave_at(f->eng, f->doc, j)) {
                return false;
            }
        }
    }
    for (uint32_t k = 0; k < n; k++) {
        bool found = false;
        for (uint32_t i = 0; i < g && !found; i++) {
            found = embi_style_grave_at(f->eng, f->doc, i) == want[k];
        }
        if (!found) {
            return false;
        }
    }
    return true;
}

/* Whether two of the styles share a slot of the grave's table of recent puts (embi_style_grave_put): a style put between two
 * puts of another of its slot is kept twice, as the table only remembers the last put of each slot. */
static bool recent_slots_collide(const embi_style *const *s, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) {
        for (uint32_t j = i + 1; j < n; j++) {
            const uint32_t a = (uint32_t)((((uint64_t)(uintptr_t)s[i] >> 4) * 0x9e3779b97f4a7c15ull) >> 56) &
                               (EMBI_GRAVE_RECENT - 1u);
            const uint32_t b = (uint32_t)((((uint64_t)(uintptr_t)s[j] >> 4) * 0x9e3779b97f4a7c15ull) >> 56) &
                               (EMBI_GRAVE_RECENT - 1u);
            if (s[i] != s[j] && a == b) {
                return true;
            }
        }
    }
    return false;
}

static bool grave_keeps(void *user, const embi_style *s)
{
    const embi_style *const *two = user;
    return s == two[0] || s == two[1];
}

/* Rows that share one style (divs: no marker of their own) and are restyled together, or taken out together, give the grave that style once (a list made
 * again on every frame gives it the same few styles each time): the grave holds the distinct old styles the changes name,
 * each alive for the layout until the grave is released, as it held them when every change put its own reference there.
 * Styles that differ are all kept; an entry the grave moved (a release of the others) is found again or put once more. */
EMB_TEST(the_grave_takes_a_shared_old_style_once)
{
    enum { ROWS = 40 };
    embi_incr_set_verify(0); /* (the verifying pass puts its own old styles in the grave: the counts are of one pass) */
    char *page = grave_page(ROWS);
    fx f = make(page, ".r{color:red} .r.on{color:blue} .r.on.w{color:green}");
    embi_style_track(f.eng, f.doc, true);
    embi_style_resolve_document(f.eng, f.doc);
    embi_style_delta d;
    embi_style_take_delta(f.eng, f.doc, &d);
    embi_style_release_grave(f.eng, f.doc);
    embi_docstate *ds = embi_style_ds_find(f.eng, f.doc);
    EMB_REQUIRE(ds != nullptr);

    /* a class change of every row: one old style, named by every change */
    const embi_style *red = grave_row(&f, 0)->style;
    uint64_t dups0 = ds->grave_dups;
    for (uint32_t i = 0; i < ROWS; i++) {
        set_attr(&f, grave_row(&f, i), "class", "r on");
    }
    embi_style_resolve_document(f.eng, f.doc);
    embi_style_take_delta(f.eng, f.doc, &d);
    EMB_CHECK_EQ_INT(d.nchanges, ROWS);
    for (uint32_t i = 0; i < d.nchanges; i++) {
        EMB_CHECK(d.changes[i].old_style == red && embi_style_kept_for_layout(f.eng, f.doc, d.changes[i].old_style));
    }
    EMB_CHECK_EQ_INT(embi_style_grave_count(f.eng, f.doc), 1);
    EMB_CHECK(grave_is_set_of(&f, &red, 1));
    EMB_CHECK_EQ_INT((long long)(ds->grave_dups - dups0), ROWS - 1);

    /* the rows taken out (their styles leave with them) and new ones put in, without a release in between */
    const embi_style *blue = grave_row(&f, 0)->style;
    embi_element *list = by_id(&f, "list");
    dups0 = ds->grave_dups;
    while (list->base.first_child != nullptr) {
        (void)embi_remove_child(&list->base, list->base.first_child);
    }
    for (uint32_t i = 0; i < ROWS; i++) {
        embi_element *ne = nullptr;
        EMB_REQUIRE(embi_dom_create_element(f.doc, S("div"), &ne) == EMBI_DOM_OK);
        set_attr(&f, ne, "class", "r on");
        (void)embi_append_child(&list->base, &ne->base);
    }
    embi_style_resolve_document(f.eng, f.doc);
    embi_style_take_delta(f.eng, f.doc, &d);
    const embi_style *both[2] = {red, blue};
    EMB_CHECK_EQ_INT(embi_style_grave_count(f.eng, f.doc), 2);
    EMB_CHECK(grave_is_set_of(&f, both, 2));
    EMB_CHECK_EQ_INT((long long)(ds->grave_dups - dups0), ROWS - 1);
    EMB_CHECK(embi_style_kept_for_layout(f.eng, f.doc, red) && embi_style_kept_for_layout(f.eng, f.doc, blue));
    embi_style_release_grave(f.eng, f.doc);
    EMB_CHECK_EQ_INT(embi_style_grave_count(f.eng, f.doc), 0);

    /* rows of distinct styles: every old style is kept, none is taken for another */
    const embi_style *olds[ROWS];
    uint32_t n = 0;
    for (embi_node *c = list->base.first_child; c != nullptr; c = c->next) {
        char st[48];
        SDL_snprintf(st, sizeof st, "margin-left:%upx", n + 1u);
        set_attr(&f, embi_as_element(c), "style", st);
        n++;
    }
    embi_style_resolve_document(f.eng, f.doc);
    embi_style_take_delta(f.eng, f.doc, &d);
    embi_style_release_grave(f.eng, f.doc);
    n = 0;
    for (embi_node *c = list->base.first_child; c != nullptr; c = c->next) {
        olds[n++] = embi_as_element(c)->style;
        set_attr(&f, embi_as_element(c), "class", "r on w");
    }
    EMB_REQUIRE(n == ROWS);
    dups0 = ds->grave_dups;
    embi_style_resolve_document(f.eng, f.doc);
    embi_style_take_delta(f.eng, f.doc, &d);
    EMB_CHECK_EQ_INT(d.nchanges, ROWS);
    EMB_CHECK_EQ_INT(embi_style_grave_count(f.eng, f.doc), ROWS);
    EMB_CHECK(grave_is_set_of(&f, olds, ROWS));
    EMB_CHECK(ds->grave_dups == dups0);

    /* the grave keeps two of them and moves them down (as a walk of the layout does): a style whose entry moved is put once
     * more, then found */
    const embi_style *two[2] = {olds[ROWS - 2], olds[ROWS - 1]};
    EMB_CHECK_EQ_INT(embi_style_release_grave_unreferenced(f.eng, f.doc, grave_keeps, two), 2);
    EMB_CHECK(grave_is_set_of(&f, two, 2));
    embi_style_ref(two[1]);
    embi_style_grave_put(f.eng, ds, two[1]);
    EMB_CHECK_EQ_INT(embi_style_grave_count(f.eng, f.doc), 3);
    embi_style_ref(two[1]);
    embi_style_grave_put(f.eng, ds, two[1]);
    EMB_CHECK_EQ_INT(embi_style_grave_count(f.eng, f.doc), 3);
    EMB_CHECK(embi_style_kept_for_layout(f.eng, f.doc, two[0]) && embi_style_kept_for_layout(f.eng, f.doc, two[1]));
    embi_style_release_grave(f.eng, f.doc);
    destroy(&f);
    SDL_free(page);
}

/* ------------------------------------------------------------------ entries the ancestor filter turns down */

static char *filter_page(bool standards)
{
    embi_sb sb = {0};
    if (standards) {
        embi_sb_append(&sb, S("<!DOCTYPE html>"));
    }
    embi_sb_append(&sb, S("<html><body><div id=app><div id=list>"));
    for (int i = 0; i < 30; i++) {
        embi_sb_append(&sb, S("<div class=row><span class=eye>e</span><span class=name>n</span></div>"));
    }
    embi_sb_append(&sb, S("</div></div></body></html>"));
    embi_sb_cstr(&sb);
    char *out = SDL_strdup(sb.data);
    embi_sb_free(&sb);
    return out;
}

/* Position-dependent and state rules whose ancestors are not there (a panel class no ancestor has, a dock that is not
 * hovered and not there) fail for every element of the same sharing key: the names' slots keep nothing to check again, and
 * every name after the first shares without matching them. A rule whose ancestors are there is kept and checked (the eyes
 * of every third row). When an ancestor takes the class, the rule applies by position, as a full restyle gives it. In quirks
 * mode the filter is not used, and nothing is left out. */
EMB_TEST(entries_the_ancestor_filter_turns_down_are_not_checked_again)
{
    static const char *css = ".panel .row:nth-child(odd) .name{color:red} .dock:hover .name{color:blue} "
                             "#list .row:nth-child(3n) .eye{color:green} .name{padding-left:2px}";
    embi_incr_set_verify(2);
    uint32_t base_fail = embi_incr_verify_failures();
    char *page = filter_page(true);
    fx f = make(page, css);
    embi_sel_hooks hooks = {nullptr, hover_state};
    embi_style_set_sel_hooks(f.eng, &hooks);
    g_hovered = nullptr;
    uint64_t sk0 = f.eng->uent_bloom_skips, h0 = share_hits(&f);
    embi_style_resolve_document(f.eng, f.doc);
    EMB_CHECK(f.eng->uent_bloom_skips - sk0 >= 2u); /* (the first name's two entries, at least) */
    /* every name but the first shares; the eyes share within the rows the third-row rule keeps apart */
    EMB_CHECK(share_hits(&f) - h0 >= 29u + 26u);
    char a[64], b[64];
    stext(row_span(&f, 0, 1), EMBI_PROP_color, a, sizeof a);
    stext(row_span(&f, 1, 1), EMBI_PROP_color, b, sizeof b);
    EMB_CHECK(strcmp(a, b) == 0);
    stext(row_span(&f, 2, 0), EMBI_PROP_color, a, sizeof a);
    stext(row_span(&f, 3, 0), EMBI_PROP_color, b, sizeof b);
    EMB_CHECK(strcmp(a, b) != 0); /* (the third row's eye is green) */
    EMB_CHECK(embi_incr_verify_failures() == base_fail);

    /* the ancestor takes the class: the odd names are red, the even ones not (and the restyle equals a full one) */
    set_attr(&f, by_id(&f, "app"), "class", "panel");
    embi_style_resolve_document(f.eng, f.doc);
    stext(row_span(&f, 0, 1), EMBI_PROP_color, a, sizeof a);
    stext(row_span(&f, 1, 1), EMBI_PROP_color, b, sizeof b);
    EMB_CHECK(strcmp(a, b) != 0);
    stext(row_span(&f, 2, 1), EMBI_PROP_color, b, sizeof b);
    EMB_CHECK(strcmp(a, b) == 0);
    EMB_CHECK(embi_incr_verify_failures() == base_fail);

    /* a dock around the list that the hover reaches: still what a full restyle gives */
    embi_element *list = by_id(&f, "list");
    set_attr(&f, list, "class", "dock");
    embi_style_resolve_document(f.eng, f.doc);
    stext(row_span(&f, 1, 1), EMBI_PROP_color, a, sizeof a);
    flip_hover(&f, nullptr, list);
    embi_style_resolve_document(f.eng, f.doc);
    stext(row_span(&f, 1, 1), EMBI_PROP_color, b, sizeof b);
    EMB_CHECK(strlen(b) > 0 && strcmp(a, b) != 0); /* (blue under the hovered dock) */
    flip_hover(&f, list, nullptr);
    embi_style_resolve_document(f.eng, f.doc);
    EMB_CHECK(embi_incr_verify_failures() == base_fail);
    g_hovered = nullptr;
    embi_style_set_sel_hooks(f.eng, nullptr);
    destroy(&f);
    SDL_free(page);

    /* a rule on the rows themselves by position (no ancestor to filter on): kept with each slot and checked, odd and even
     * rows differ */
    page = filter_page(true);
    f = make(page, ".row:nth-child(odd){color:red}");
    embi_style_resolve_document(f.eng, f.doc);
    embi_node *r0 = by_id(&f, "list")->base.first_child;
    stext(embi_as_element(r0), EMBI_PROP_color, a, sizeof a);
    stext(embi_as_element(r0->next), EMBI_PROP_color, b, sizeof b);
    EMB_CHECK(strcmp(a, b) != 0);
    stext(embi_as_element(r0->next->next), EMBI_PROP_color, b, sizeof b);
    EMB_CHECK(strcmp(a, b) == 0);
    EMB_CHECK(embi_incr_verify_failures() == base_fail);
    destroy(&f);
    SDL_free(page);

    /* quirks mode: classes match without case and the filter is not read; nothing is left out */
    page = filter_page(false);
    f = make(page, css);
    sk0 = f.eng->uent_bloom_skips;
    embi_style_resolve_document(f.eng, f.doc);
    EMB_CHECK(f.eng->uent_bloom_skips == sk0);
    destroy(&f);
    SDL_free(page);
    embi_incr_set_verify(0);
}

/* Every element's style is the one a cascade of its own gives: the engine's verifying pass (which neither reads nor stores
 * sharing slots) compares them all, in counting mode. */
static bool same_as_own_cascades(fx *f)
{
    const uint32_t f0 = embi_incr_verify_failures();
    embi_style_verify_pass(f->eng, embi_style_ds_find(f->eng, f->doc), f->doc);
    return embi_incr_verify_failures() == f0;
}

static char *combinator_page(bool standards)
{
    embi_sb sb = {0};
    if (standards) {
        embi_sb_append(&sb, S("<!DOCTYPE html>"));
    }
    embi_sb_append(&sb, S("<html><body><div id=app class=shell><section id=list class=list>"));
    for (int i = 0; i < 30; i++) {
        embi_sb_append(&sb, i % 3 == 1 ? S("<div class='row odd'><span class=eye>e</span><span class=name>n</span></div>")
                                       : S("<div class=row><span class=eye>e</span><span class=name>n</span></div>"));
    }
    embi_sb_append(&sb, S("</section></div></body></html>"));
    embi_sb_cstr(&sb);
    char *out = SDL_strdup(sb.data);
    embi_sb_free(&sb);
    return out;
}

/* Position-dependent rules whose ancestor parts go through a child combinator (with an id and a type), a descendant one mixed
 * with sibling ones, and :is(), :where() and :has(): those whose ancestors are not there are left out of the slots, the others
 * kept; every style equals a cascade of its own, before and after an element that :has() reads comes in and goes. */
EMB_TEST(entries_turned_down_through_any_combinator_equal_their_own_cascades)
{
    static const char *css = "#nope > section.list > .row:nth-child(odd) > .name{color:red} "
                             "#app > section.list > .row:nth-child(3n) > .name{color:green} "
                             "div#app > section > .row:nth-child(4n+1) .eye{color:blue} "
                             "p#app > section > .row:nth-child(4n+2) .eye{color:red} "
                             ".shell .odd + .row:nth-child(even) .name{border-left-width:3px} "
                             ".nope .odd ~ .row:nth-child(even) .name{color:purple} "
                             ":is(.shell, .dock) .row:nth-child(5n) .name{padding-top:1px} "
                             ":where(#nope, #app) .row:nth-child(7n) .eye{padding-top:2px} "
                             ":is(.gone .list) .row:nth-child(even) .eye{padding-left:3px} "
                             "#app:has(.flag) .row:nth-child(odd) .eye{margin-top:1px} "
                             ".name{padding-left:2px}";
    embi_incr_set_verify(2);
    const uint32_t base_fail = embi_incr_verify_failures();
    char *page = combinator_page(true);
    fx f = make(page, css);
    const uint64_t sk0 = f.eng->uent_bloom_skips;
    embi_style_resolve_document(f.eng, f.doc);
    EMB_CHECK(f.eng->uent_bloom_skips > sk0);
    EMB_CHECK(same_as_own_cascades(&f));
    char a[64], b[64];
    stext(row_span(&f, 2, 1), EMBI_PROP_color, a, sizeof a); /* (the third row's name: green) */
    stext(row_span(&f, 3, 1), EMBI_PROP_color, b, sizeof b);
    EMB_CHECK(strcmp(a, b) != 0);
    stext(row_span(&f, 0, 0), EMBI_PROP_color, a, sizeof a); /* (the first row's eye: blue) */
    stext(row_span(&f, 1, 0), EMBI_PROP_color, b, sizeof b);
    EMB_CHECK(strcmp(a, b) != 0);
    stext(row_span(&f, 0, 0), EMBI_PROP_margin_top, a, sizeof a);
    stext(row_span(&f, 1, 0), EMBI_PROP_margin_top, b, sizeof b);
    EMB_CHECK(strcmp(a, b) == 0); /* (no flag yet) */

    /* a flag comes into the app: :has() holds, the odd rows' eyes move; then it goes */
    embi_element *flag = nullptr;
    EMB_REQUIRE(embi_dom_create_element(f.doc, S("i"), &flag) == EMBI_DOM_OK);
    set_attr(&f, flag, "class", "flag");
    EMB_REQUIRE(embi_append_child(&by_id(&f, "app")->base, &flag->base) == EMBI_DOM_OK);
    embi_style_resolve_document(f.eng, f.doc);
    EMB_CHECK(same_as_own_cascades(&f));
    stext(row_span(&f, 0, 0), EMBI_PROP_margin_top, a, sizeof a);
    stext(row_span(&f, 1, 0), EMBI_PROP_margin_top, b, sizeof b);
    EMB_CHECK(strcmp(a, b) != 0);
    EMB_REQUIRE(embi_remove_child(&by_id(&f, "app")->base, &flag->base) == EMBI_DOM_OK);
    embi_style_resolve_document(f.eng, f.doc);
    EMB_CHECK(same_as_own_cascades(&f));
    stext(row_span(&f, 0, 0), EMBI_PROP_margin_top, a, sizeof a);
    stext(row_span(&f, 1, 0), EMBI_PROP_margin_top, b, sizeof b);
    EMB_CHECK(strcmp(a, b) == 0);
    embi_destroy_detached(&flag->base);
    EMB_CHECK(embi_incr_verify_failures() == base_fail);
    destroy(&f);
    SDL_free(page);
    embi_incr_set_verify(0);
}

/* An ancestor that takes and loses the classes the rules name, pass after pass, while the sharing slots are warm: each pass
 * gives the styles a cascade of its own gives, in standards and in quirks mode (where the filter is not read). */
EMB_TEST(ancestors_flipping_classes_between_warm_passes_equal_their_own_cascades)
{
    static const char *css = ".panel .row:nth-child(odd) .name{color:red} .gone .row:nth-child(3n) .eye{color:green} "
                             ".panel.wide > .row:nth-child(even) > .eye{color:blue} .name{padding-left:2px}";
    embi_incr_set_verify(2);
    const uint32_t base_fail = embi_incr_verify_failures();
    for (int mode = 0; mode < 2; mode++) {
        char *page = filter_page(mode == 0);
        fx f = make(page, css);
        const uint64_t sk0 = f.eng->uent_bloom_skips;
        embi_style_resolve_document(f.eng, f.doc);
        EMB_CHECK(same_as_own_cascades(&f));
        static const char *const classes[] = {"panel", "", "panel wide", "wide", "panel", "gone panel", ""};
        for (uint32_t k = 0; k < sizeof classes / sizeof classes[0]; k++) {
            set_attr(&f, by_id(&f, "list"), "class", classes[k]);
            embi_style_resolve_document(f.eng, f.doc);
            EMB_CHECK(same_as_own_cascades(&f));
            char a[64], b[64];
            stext(row_span(&f, 0, 1), EMBI_PROP_color, a, sizeof a);
            stext(row_span(&f, 1, 1), EMBI_PROP_color, b, sizeof b);
            const bool panel = strstr(classes[k], "panel") != nullptr;
            EMB_CHECK((strcmp(a, b) != 0) == panel); /* (the odd names red under a panel) */
        }
        if (mode == 0) {
            EMB_CHECK(f.eng->uent_bloom_skips > sk0);
        } else {
            EMB_CHECK(f.eng->uent_bloom_skips == sk0); /* (quirks mode: the filter is not read) */
        }
        destroy(&f);
        SDL_free(page);
    }
    EMB_CHECK(embi_incr_verify_failures() == base_fail);
    embi_incr_set_verify(0);
}

/* Rows with a ::before taken out of the document: their element styles and their pseudo-element styles join the grave, each
 * once, and stay alive for the layout until it is released; distinct pseudo-element styles are all kept. The styles of the
 * rows that stay are what cascades of their own give. */
EMB_TEST(the_grave_takes_the_pseudo_element_styles_of_rows_taken_out_once)
{
    enum { ROWS = 12 };
    embi_incr_set_verify(0); /* (the verifying pass puts its own old styles in the grave: the counts are of one pass) */
    char *page = grave_page(ROWS);
    embi_sb css = {0};
    embi_sb_append(&css, S(".r::before{content:'x';color:red} "));
    for (uint32_t i = ROWS / 2; i < ROWS; i++) {
        char buf[64];
        int len = SDL_snprintf(buf, sizeof buf, "#r%u::before{content:'%u'} ", i, i);
        embi_sb_append(&css, (embi_str){buf, (uint32_t)len});
    }
    embi_sb_cstr(&css);
    fx f = make(page, css.data);
    embi_style_track(f.eng, f.doc, true);
    embi_style_resolve_document(f.eng, f.doc);
    embi_style_delta d;
    embi_style_take_delta(f.eng, f.doc, &d);
    embi_style_release_grave(f.eng, f.doc);
    embi_docstate *ds = embi_style_ds_find(f.eng, f.doc);
    EMB_REQUIRE(ds != nullptr);
    const embi_style *el0 = grave_row(&f, 0)->style;
    const embi_style *ps0 = embi_style_generated(f.eng, grave_row(&f, 0), EMBI_PE_BEFORE);
    EMB_REQUIRE(ps0 != nullptr);
    EMB_CHECK(embi_style_generated(f.eng, grave_row(&f, 1), EMBI_PE_BEFORE) == ps0); /* (the first half share it) */
    const embi_style *want[2 + ROWS / 2];
    uint32_t nw = 0;
    want[nw++] = el0;
    want[nw++] = ps0;
    for (uint32_t i = ROWS / 2; i < ROWS; i++) {
        want[nw] = embi_style_generated(f.eng, grave_row(&f, i), EMBI_PE_BEFORE);
        EMB_REQUIRE(want[nw] != nullptr && want[nw] != ps0);
        EMB_CHECK(grave_row(&f, i)->style == el0);
        nw++;
    }
    /* every row taken out: the shared element style and the shared ::before once each, the others once each */
    const uint64_t dups0 = ds->grave_dups;
    embi_element *list = by_id(&f, "list");
    while (list->base.first_child != nullptr) {
        EMB_REQUIRE(embi_remove_child(&list->base, list->base.first_child) == EMBI_DOM_OK);
    }
    embi_style_resolve_document(f.eng, f.doc);
    embi_style_take_delta(f.eng, f.doc, &d);
    if (!recent_slots_collide(want, nw)) {
        EMB_CHECK_EQ_INT(embi_style_grave_count(f.eng, f.doc), nw);
        EMB_CHECK(grave_is_set_of(&f, want, nw));
        EMB_CHECK_EQ_INT((long long)(ds->grave_dups - dups0), (ROWS - 1) + (ROWS / 2 - 1));
    } else {
        /* (two of the styles share a slot of the grave's recent table, so the one put between the other's puts is kept
         * again: every put is still either kept or counted, and nothing else is kept) */
        const uint32_t g = embi_style_grave_count(f.eng, f.doc);
        EMB_CHECK_EQ_INT((long long)g + (long long)(ds->grave_dups - dups0), (long long)nw + (ROWS - 1) + (ROWS / 2 - 1));
        for (uint32_t i = 0; i < g; i++) {
            bool in = false;
            for (uint32_t k = 0; k < nw && !in; k++) {
                in = embi_style_grave_at(f.eng, f.doc, i) == want[k];
            }
            EMB_CHECK(in);
        }
        for (uint32_t k = 0; k < nw; k++) {
            bool in = false;
            for (uint32_t i = 0; i < g && !in; i++) {
                in = embi_style_grave_at(f.eng, f.doc, i) == want[k];
            }
            EMB_CHECK(in);
        }
    }
    for (uint32_t k = 0; k < nw; k++) {
        EMB_CHECK(embi_style_kept_for_layout(f.eng, f.doc, want[k]));
    }
    embi_style_release_grave(f.eng, f.doc);
    EMB_CHECK_EQ_INT(embi_style_grave_count(f.eng, f.doc), 0);
    embi_incr_set_verify(2);
    EMB_CHECK(same_as_own_cascades(&f));
    embi_incr_set_verify(0);
    embi_style_release_grave(f.eng, f.doc);
    destroy(&f);
    embi_sb_free(&css);
    SDL_free(page);
}

/* ------------------------------------------------------------------ the shortcuts of a custom property drag */

/* A splitter drag: the element whose style attribute sets --left and --right (custom properties and nothing else) takes its
 * old values with the new map (no cascade of its values: last_own_custom), the elements whose values read --left are
 * restyled, and the others keep their styles; every step equals a full restyle, and the styles are the very objects a full
 * restyle interns (the same values, map and vrefs). */
static const char *k_dpage =
    "<html><body><main id=w class=ws style='--left:260px;--right:300px'>"
    "<div id=row class=row><section id=dh class=dock><p id=p1>a</p><input id=r1 type=range style='--pct:10%'>"
    "<input id=r2 type=range style='--pct:20%'></section><div id=sp>s</div><i id=gc class=gi>g</i>"
    "<section id=ds class=dock><span id=tr class=tr>t</span></section></div>"
    "<div id=via class=via><b id=vb>v</b></div><div id=sh class=sh>h</div><div id=ps class=ps>p</div>"
    "<div id=calc class=calc>c</div><div id=own class=own><b id=ob class=uses>o</b></div>"
    "<div id=deep><div><div><span id=leaf>x</span></div></div></div></main></body></html>";
static const char *k_dcss =
    ".ws{display:grid;grid-template-columns:minmax(0,1fr) 4px var(--right,320px)}"
    ".row{display:grid;grid-template-columns:var(--left,260px) 4px minmax(0,1fr)}"
    ".gi{display:grid;grid-template-columns:inherit} .tr{transition:color 1s}"
    ".via{--half:calc(var(--left) / 2)} .via b{width:var(--half)} .sh{margin:0 var(--left)}"
    ".ps::before{content:'';width:var(--left)} .dock::after{content:'d'} .calc{padding-left:calc(var(--left) + 1px)}"
    ".own{--left:5px} .uses{width:var(--left)} input{width:var(--pct)} .reads{padding-left:var(--left)}";

static const char *const k_dnames[] = {"--left", "--half", "--pct", "--right"};
static const embi_prop_id k_dprops[] = {EMBI_PROP_width, EMBI_PROP_margin_left, EMBI_PROP_padding_left,
                                        EMBI_PROP_grid_template_columns};

static void dstep(fx *f, const char *style)
{
    set_attr(f, by_id(f, "w"), "style", style);
    embi_style_resolve_document(f->eng, f->doc);
}

/* The styles of the element ids, then a full restyle: each element has the same style object again. */
static bool same_objects_as_full(fx *f, const char *const *ids, uint32_t n)
{
    const void *was[16];
    for (uint32_t i = 0; i < n; i++) {
        was[i] = by_id(f, ids[i])->style;
    }
    embi_style_mark_dirty(f->eng, f->doc);
    embi_style_resolve_document(f->eng, f->doc);
    bool same = true;
    for (uint32_t i = 0; i < n; i++) {
        same = same && by_id(f, ids[i])->style == was[i];
    }
    return same;
}

EMB_TEST(own_custom_change_takes_the_old_values_with_the_new_map)
{
    embi_incr_set_verify(2);
    uint32_t base_fail = embi_incr_verify_failures();
    fx f = make(k_dpage, k_dcss);
    embi_style_track(f.eng, f.doc, true);
    (void)drag_resolve(&f);
    static const char *const kept[] = {"dh", "sp", "ds", "tr", "p1", "ob", "leaf", "own", "deep"};
    char v[96], want[96];
    for (int i = 1; i <= 6; i++) {
        const void *before[9];
        for (uint32_t k = 0; k < 9; k++) {
            before[k] = by_id(&f, kept[k])->style;
        }
        char st[64];
        SDL_snprintf(st, sizeof st, "--left:%dpx;--right:300px", 260 + 2 * i);
        set_attr(&f, by_id(&f, "w"), "style", st);
        (void)drag_resolve(&f);
        embi_style_restyle_stats rs = rstats(&f);
        EMB_CHECK_EQ_INT(rs.last_own_custom, 1);
        EMB_CHECK(rs.last_custom_widened >= 1u); /* the row: its grid columns changed, its children follow */
        /* restyled: #w (map), #row, #gc (inherit), #vb (via --half), #via (its map), #sh, #ps (its ::before), #calc, the
         * inputs (their maps) */
        EMB_CHECK(rs.last_restyled <= 11u);
        for (uint32_t k = 0; k < 9; k++) {
            EMB_CHECK(by_id(&f, kept[k])->style == before[k]); /* their values and maps stay (they follow) */
        }
        vtext(&f, "row", EMBI_PROP_grid_template_columns, v, sizeof v);
        SDL_snprintf(want, sizeof want, "%dpx 4px minmax(0px, 1fr)", 260 + 2 * i);
        EMB_CHECK_EQ_STR(v, want);
        vtext(&f, "gc", EMBI_PROP_grid_template_columns, v, sizeof v);
        EMB_CHECK_EQ_STR(v, want);
        vtext(&f, "vb", EMBI_PROP_width, v, sizeof v);
        SDL_snprintf(want, sizeof want, "%dpx", 130 + i);
        EMB_CHECK_EQ_STR(v, want);
        vtext(&f, "sh", EMBI_PROP_margin_left, v, sizeof v);
        SDL_snprintf(want, sizeof want, "%dpx", 260 + 2 * i);
        EMB_CHECK_EQ_STR(v, want);
        ctext(&f, "leaf", "--left", v, sizeof v); /* getComputedStyle(leaf).getPropertyValue('--left') */
        EMB_CHECK_EQ_STR(v, want);
        ctext(&f, "r2", "--left", v, sizeof v);
        EMB_CHECK_EQ_STR(v, want);
        ctext(&f, "r2", "--pct", v, sizeof v);
        EMB_CHECK_EQ_STR(v, "20%");
        vtext(&f, "calc", EMBI_PROP_padding_left, v, sizeof v);
        SDL_snprintf(want, sizeof want, "%dpx", 261 + 2 * i);
        EMB_CHECK_EQ_STR(v, want);
        vtext(&f, "ob", EMBI_PROP_width, v, sizeof v); /* its parent's own value */
        EMB_CHECK_EQ_STR(v, "5px");
        const embi_style *pb = embi_style_generated(f.eng, by_id(&f, "ps"), EMBI_PE_BEFORE);
        EMB_REQUIRE(pb != nullptr);
        embi_sb sb = {0};
        EMB_CHECK(embi_style_value_text(pb, EMBI_PROP_width, &sb));
        SDL_snprintf(want, sizeof want, "%dpx", 260 + 2 * i);
        EMB_CHECK(sb.len == strlen(want) && memcmp(sb.data, want, sb.len) == 0);
        embi_sb_free(&sb);
    }
    static const char *const ids[] = {"w", "row", "r1", "r2", "via", "vb", "leaf", "ps"};
    EMB_CHECK(same_objects_as_full(&f, ids, 8));
    EMB_CHECK(equals_full(&f, k_dnames, 4, k_dprops, 4));
    EMB_CHECK(embi_incr_verify_failures() == base_fail);
    destroy(&f);
    embi_incr_set_verify(0);
}

/* Where the own-custom restyle must not be taken: a declaration other than a custom property's in the old or the new style
 * attribute, a value of the element that reads a changed name, a selector that reads the style attribute, another change of
 * the element in the same frame, and a registered property that does not inherit. Each step equals a full restyle. */
EMB_TEST(own_custom_change_is_not_taken_where_the_values_could_change)
{
    embi_incr_set_verify(2);
    uint32_t base_fail = embi_incr_verify_failures();
    fx f = make(k_dpage, k_dcss);
    embi_style_resolve_document(f.eng, f.doc);
    char v[96];
    dstep(&f, "--left:270px;--right:300px");
    EMB_CHECK_EQ_INT(rstats(&f).last_own_custom, 1);
    dstep(&f, "--left:271px;--right:300px;padding-left:3px"); /* a declaration of another property comes */
    EMB_CHECK_EQ_INT(rstats(&f).last_own_custom, 0);
    vtext(&f, "w", EMBI_PROP_padding_left, v, sizeof v);
    EMB_CHECK_EQ_STR(v, "3px");
    dstep(&f, "--left:272px;--right:300px"); /* and goes */
    EMB_CHECK_EQ_INT(rstats(&f).last_own_custom, 0);
    vtext(&f, "w", EMBI_PROP_padding_left, v, sizeof v);
    EMB_CHECK_EQ_STR(v, "0px");
    dstep(&f, "--left:273px;--right:300px");
    EMB_CHECK_EQ_INT(rstats(&f).last_own_custom, 1);
    /* the element's own value reads --left (a class change in the same frame, then a change of --left alone) */
    set_attr(&f, by_id(&f, "w"), "class", "ws reads");
    dstep(&f, "--left:274px;--right:300px");
    EMB_CHECK_EQ_INT(rstats(&f).last_own_custom, 0);
    vtext(&f, "w", EMBI_PROP_padding_left, v, sizeof v);
    EMB_CHECK_EQ_STR(v, "274px");
    dstep(&f, "--left:275px;--right:300px");
    EMB_CHECK_EQ_INT(rstats(&f).last_own_custom, 0);
    vtext(&f, "w", EMBI_PROP_padding_left, v, sizeof v);
    EMB_CHECK_EQ_STR(v, "275px");
    /* a value of its own reads --right, which does not change: the restyle is taken; then --right changes */
    set_attr(&f, by_id(&f, "w"), "class", "ws");
    dstep(&f, "--left:276px;--right:300px");
    dstep(&f, "--left:277px;--right:300px");
    EMB_CHECK_EQ_INT(rstats(&f).last_own_custom, 1);
    dstep(&f, "--left:277px;--right:310px");
    EMB_CHECK_EQ_INT(rstats(&f).last_own_custom, 0);
    vtext(&f, "w", EMBI_PROP_grid_template_columns, v, sizeof v);
    EMB_CHECK_EQ_STR(v, "minmax(0px, 1fr) 4px 310px");
    /* a custom property name comes and one goes */
    dstep(&f, "--left:278px;--right:310px;--extra:1");
    EMB_CHECK(equals_full(&f, k_dnames, 4, k_dprops, 4));
    dstep(&f, "--left:279px");
    vtext(&f, "w", EMBI_PROP_grid_template_columns, v, sizeof v);
    EMB_CHECK_EQ_STR(v, "minmax(0px, 1fr) 4px 320px");
    EMB_CHECK(equals_full(&f, k_dnames, 4, k_dprops, 4));
    EMB_CHECK(embi_incr_verify_failures() == base_fail);
    destroy(&f);

    /* a selector that reads the style attribute */
    f = make(k_dpage, "main[style*='--left:9']{padding-left:7px} .row{grid-template-columns:var(--left) 1fr}");
    embi_style_resolve_document(f.eng, f.doc);
    dstep(&f, "--left:9px");
    EMB_CHECK_EQ_INT(rstats(&f).last_own_custom, 0);
    vtext(&f, "w", EMBI_PROP_padding_left, v, sizeof v);
    EMB_CHECK_EQ_STR(v, "7px");
    dstep(&f, "--left:10px");
    EMB_CHECK_EQ_INT(rstats(&f).last_own_custom, 0);
    vtext(&f, "w", EMBI_PROP_padding_left, v, sizeof v);
    EMB_CHECK_EQ_STR(v, "0px");
    destroy(&f);

    /* a registered property that does not inherit: the descendants see its initial value */
    f = make(k_dpage, "@property --left{syntax:'<length>';inherits:false;initial-value:1px}"
                      ".row{display:grid;grid-template-columns:var(--left) 1fr} .uses{width:var(--left)}");
    embi_style_resolve_document(f.eng, f.doc);
    dstep(&f, "--left:30px");
    EMB_CHECK_EQ_INT(rstats(&f).last_own_custom, 0);
    vtext(&f, "row", EMBI_PROP_grid_template_columns, v, sizeof v);
    EMB_CHECK_EQ_STR(v, "1px 1fr");
    ctext(&f, "w", "--left", v, sizeof v);
    EMB_CHECK_EQ_STR(v, "30px");
    EMB_CHECK(equals_full(&f, k_dnames, 4, k_dprops, 4));
    EMB_CHECK(embi_incr_verify_failures() == base_fail);
    destroy(&f);
    embi_incr_set_verify(0);
}

/* The children of an element whose non-inherited values changed with a custom property (the grid columns of the row)
 * follow the change of the custom property alone, but those that take a value of it with inherit, and every child when
 * the display changes (the children's display depends on it). */
EMB_TEST(children_of_a_restyled_reader_follow_but_those_that_inherit_its_values)
{
    embi_incr_set_verify(2);
    uint32_t base_fail = embi_incr_verify_failures();
    fx f = make("<html><body><div id=top style='--c:10px;--d:grid'><div id=row class=row><span id=a>a</span>"
                "<i id=b class=gi>b</i><p id=c>c</p></div></div></body></html>",
                ".row{display:var(--d);grid-template-columns:var(--c) 1fr} .gi{grid-template-columns:inherit}");
    embi_style_resolve_document(f.eng, f.doc);
    char v[64];
    const void *sa = by_id(&f, "a")->style, *sc = by_id(&f, "c")->style;
    set_attr(&f, by_id(&f, "top"), "style", "--c:12px;--d:grid");
    embi_style_resolve_document(f.eng, f.doc);
    EMB_CHECK(rstats(&f).last_custom_widened >= 1u);
    EMB_CHECK(by_id(&f, "a")->style == sa);
    EMB_CHECK(by_id(&f, "c")->style == sc);
    vtext(&f, "b", EMBI_PROP_grid_template_columns, v, sizeof v);
    EMB_CHECK_EQ_STR(v, "12px 1fr");
    vtext(&f, "a", EMBI_PROP_display, v, sizeof v); /* a grid item: blockified */
    EMB_CHECK_EQ_STR(v, "block");
    set_attr(&f, by_id(&f, "top"), "style", "--c:13px;--d:block"); /* the display changes: the children are restyled */
    embi_style_resolve_document(f.eng, f.doc);
    vtext(&f, "a", EMBI_PROP_display, v, sizeof v);
    EMB_CHECK_EQ_STR(v, "inline");
    static const char *const names[] = {"--c", "--d"};
    static const embi_prop_id props[] = {EMBI_PROP_display, EMBI_PROP_grid_template_columns};
    EMB_CHECK(equals_full(&f, names, 2, props, 2));
    EMB_CHECK(embi_incr_verify_failures() == base_fail);
    destroy(&f);
    embi_incr_set_verify(0);
}

/* An element with generated pseudo-elements whose values read no changed name follows a change of custom properties
 * alone (no restyle); one whose pseudo-element reads the changed name is restyled, and its pseudo-element too. */
EMB_TEST(elements_with_pseudo_elements_that_read_nothing_follow_a_custom_change)
{
    embi_incr_set_verify(2);
    uint32_t base_fail = embi_incr_verify_failures();
    fx f = make("<html><body><div id=top style='--w:4px'><p id=a class=g>a</p><p id=b class=r>b</p>"
                "<div id=sc class=sc>s</div></div></body></html>",
                ".g::after{content:'x';color:red} .r::before{content:'';width:var(--w)} .sc{overflow:auto;height:10px}");
    embi_style_resolve_document(f.eng, f.doc);
    const void *sa = by_id(&f, "a")->style, *ssc = by_id(&f, "sc")->style, *sb = by_id(&f, "b")->style;
    const embi_style *pa = embi_style_generated(f.eng, by_id(&f, "a"), EMBI_PE_AFTER);
    set_attr(&f, by_id(&f, "top"), "style", "--w:6px");
    embi_style_resolve_document(f.eng, f.doc);
    EMB_CHECK(by_id(&f, "a")->style == sa);
    EMB_CHECK(by_id(&f, "sc")->style == ssc); /* a scroll container: its scrollbar parts pass the map on */
    EMB_CHECK(by_id(&f, "b")->style == sb);   /* its own values read nothing, its ::before does: computed again */
    EMB_CHECK(embi_style_generated(f.eng, by_id(&f, "a"), EMBI_PE_AFTER) == pa);
    const embi_style *pb = embi_style_generated(f.eng, by_id(&f, "b"), EMBI_PE_BEFORE);
    EMB_REQUIRE(pb != nullptr);
    embi_sb s = {0};
    EMB_CHECK(embi_style_value_text(pb, EMBI_PROP_width, &s));
    EMB_CHECK(s.len == 3 && memcmp(s.data, "6px", 3) == 0);
    embi_sb_free(&s);
    char v[32];
    ctext(&f, "a", "--w", v, sizeof v);
    EMB_CHECK_EQ_STR(v, "6px");
    EMB_CHECK(embi_incr_verify_failures() == base_fail);
    destroy(&f);
    embi_incr_set_verify(0);
}

/* An element that declares transitions (and no animation) and has no animation state follows a change of custom properties
 * it does not read: the animation layer is not asked. One that declares an animation, or has animation state, is restyled
 * and the layer gets its new base style. */
EMB_TEST(idle_transition_elements_follow_a_custom_change_and_animated_ones_do_not)
{
    fx f = make("<html><body><div id=top style='--w:3px'><p id=tr class=tr>t</p><p id=an class=an>a</p>"
                "<p id=busy class=tr>b</p></div></body></html>",
                ".tr{transition:color 1s} .an{animation:k 1s} @keyframes k{from{color:red}}");
    memset(&g_probe, 0, sizeof g_probe);
    embi_style_anim_hooks h = {.user = nullptr, .apply = probe_apply, .idle = probe_idle};
    embi_style_set_anim_hooks(f.eng, &h);
    embi_style_resolve_document(f.eng, f.doc);
    const void *str = by_id(&f, "tr")->style, *sbusy = by_id(&f, "busy")->style;
    g_probe.watch = by_id(&f, "an");
    g_probe.calls = g_probe.watch_calls = 0;
    set_attr(&f, by_id(&f, "top"), "style", "--w:9px");
    embi_style_resolve_document(f.eng, f.doc);
    EMB_CHECK(by_id(&f, "tr")->style == str); /* followed: the layer is not asked */
    EMB_CHECK(by_id(&f, "busy")->style == sbusy);
    EMB_CHECK_EQ_INT(g_probe.watch_calls, 1); /* #an: an animation is declared */
    EMB_CHECK(strcmp(g_probe.base, "9px") == 0);
    EMB_CHECK_EQ_INT(g_probe.calls, 1);
    /* #busy gets animation state (the layer restyles an element whose state comes): from now on it is restyled too */
    g_probe.watch = nullptr;
    g_probe.busy = by_id(&f, "busy");
    set_attr(&f, by_id(&f, "busy"), "style", "color:red");
    embi_style_resolve_document(f.eng, f.doc);
    g_probe.calls = g_probe.watch_calls = 0;
    set_attr(&f, by_id(&f, "top"), "style", "--w:10px");
    embi_style_resolve_document(f.eng, f.doc);
    EMB_CHECK(by_id(&f, "tr")->style == str);
    EMB_CHECK_EQ_INT(g_probe.watch_calls, 1);
    EMB_CHECK(strcmp(g_probe.base, "10px") == 0);
    EMB_CHECK_EQ_INT(g_probe.calls, 2); /* #busy and #an */
    char v[32];
    ctext(&f, "tr", "--w", v, sizeof v);
    EMB_CHECK_EQ_STR(v, "10px");
    embi_style_set_anim_hooks(f.eng, nullptr);
    destroy(&f);
    memset(&g_probe, 0, sizeof g_probe);
}

/* The marks below a change of custom properties come from the last pass's while nothing they depend on changed (a reader
 * that comes or goes makes them again), and the readers see the new values either way. */
EMB_TEST(custom_change_cover_is_kept_between_passes_until_a_reader_comes_or_goes)
{
    embi_incr_set_verify(2);
    uint32_t base_fail = embi_incr_verify_failures();
    char *page = deep_page();
    fx f = make(page, "#top{--w:5px} .r{width:var(--w)} b{padding-left:1px}");
    embi_style_resolve_document(f.eng, f.doc);
    char v[32], want[32];
    set_attr(&f, by_id(&f, "top"), "style", "--w:6px");
    embi_style_resolve_document(f.eng, f.doc);
    for (int i = 0; i < 3; i++) {
        SDL_snprintf(want, sizeof want, "%dpx", 7 + i);
        char st[32];
        SDL_snprintf(st, sizeof st, "--w:%s", want);
        set_attr(&f, by_id(&f, "top"), "style", st);
        embi_style_resolve_document(f.eng, f.doc);
        embi_style_restyle_stats rs = rstats(&f);
        EMB_CHECK_EQ_INT(rs.last_cover_hits, 1);
        EMB_CHECK_EQ_INT(rs.last_cover_builds, 0);
        vtext(&f, "r3", EMBI_PROP_width, v, sizeof v);
        EMB_CHECK_EQ_STR(v, want);
    }
    /* a reader comes deep in the first section */
    embi_element *ne = nullptr;
    EMB_REQUIRE(embi_dom_create_element(f.doc, S("div"), &ne) == EMBI_DOM_OK);
    set_attr(&f, ne, "class", "r");
    set_attr(&f, ne, "id", "new");
    EMB_REQUIRE(embi_append_child(&by_id(&f, "d0_9")->base, &ne->base) == EMBI_DOM_OK);
    embi_style_resolve_document(f.eng, f.doc);
    set_attr(&f, by_id(&f, "top"), "style", "--w:20px");
    embi_style_resolve_document(f.eng, f.doc);
    EMB_CHECK_EQ_INT(rstats(&f).last_cover_builds, 1);
    vtext(&f, "new", EMBI_PROP_width, v, sizeof v);
    EMB_CHECK_EQ_STR(v, "20px");
    set_attr(&f, by_id(&f, "top"), "style", "--w:21px");
    embi_style_resolve_document(f.eng, f.doc);
    EMB_CHECK_EQ_INT(rstats(&f).last_cover_hits, 1);
    vtext(&f, "new", EMBI_PROP_width, v, sizeof v);
    EMB_CHECK_EQ_STR(v, "21px");
    /* a reader goes */
    embi_element *r2 = by_id(&f, "r2");
    EMB_REQUIRE(embi_remove_child(r2->base.parent, &r2->base) == EMBI_DOM_OK);
    embi_style_resolve_document(f.eng, f.doc);
    set_attr(&f, by_id(&f, "top"), "style", "--w:22px");
    embi_style_resolve_document(f.eng, f.doc);
    EMB_CHECK_EQ_INT(rstats(&f).last_cover_builds, 1);
    vtext(&f, "r3", EMBI_PROP_width, v, sizeof v);
    EMB_CHECK_EQ_STR(v, "22px");
    static const char *const names[] = {"--w"};
    static const embi_prop_id props[] = {EMBI_PROP_width};
    EMB_CHECK(equals_full(&f, names, 1, props, 1));
    EMB_CHECK(embi_incr_verify_failures() == base_fail);
    embi_destroy_detached(&r2->base);
    destroy(&f);
    SDL_free(page);
    embi_incr_set_verify(0);
}

/* The marks of a style attribute change: one that declares custom properties alone before and after marks the element for
 * the own-custom restyle only (EMBI_IVD_CUST), any other declaration marks it for a restyle. The own-custom restyle keeps
 * the names its values read of its parent's map in its vrefs (a later change of one of them restyles it), and is not taken
 * when the parent's style changed in the same frame (an inherited value may have changed). */
EMB_TEST(own_custom_restyle_keeps_what_the_values_read_and_waits_for_the_parent)
{
    /* (no verifying pass: it restyles every element in full after each pass, so the styles the shortcut leaves for the next
     * pass would not be the ones the next pass starts from) */
    /* the parent's name: one whose bit (embi_style_vbit) is not that of --left, so that the vrefs tell them apart */
    char pn[8] = "--p0", css[240];
    const uint64_t lbit = embi_style_vbit(embi_atom_intern("--left", 6));
    while (pn[3] < '9' && embi_style_vbit(embi_atom_intern(pn, 4)) == lbit) {
        pn[3]++;
    }
    EMB_REQUIRE(embi_style_vbit(embi_atom_intern(pn, 4)) != lbit);
    const char *const names[] = {pn, "--left"};
    static const embi_prop_id props[] = {EMBI_PROP_padding_left, EMBI_PROP_color, EMBI_PROP_grid_template_columns};
    SDL_snprintf(css, sizeof css,
                 ".ws{padding-left:var(%s)} .row{display:grid;grid-template-columns:var(--left) 1fr}"
                 ".red{color:rgb(255, 0, 0)} .p5{%s:5px} .p7{%s:7px}",
                 pn, pn, pn);
    fx f = make("<html><body><div id=top class=p5><main id=w class=ws style='--left:260px'>"
                "<div id=row class=row>a</div></main></div></body></html>",
                css);
    embi_style_resolve_document(f.eng, f.doc);
    char v[96];
    /* the marks */
    set_attr(&f, by_id(&f, "w"), "style", "--left:261px");
    const embi_docstate *ds = embi_style_ds_find(f.eng, f.doc);
    EMB_REQUIRE(ds != nullptr);
    EMB_CHECK_EQ_INT(embi_inval_get(ds, by_id(&f, "w")) & (EMBI_IVD_CUST | EMBI_IVD_SELF), EMBI_IVD_CUST);
    embi_style_resolve_document(f.eng, f.doc);
    EMB_CHECK_EQ_INT(rstats(&f).last_own_custom, 1);
    set_attr(&f, by_id(&f, "w"), "style", "--left:262px;color:rgb(0, 0, 255)");
    EMB_CHECK_EQ_INT(embi_inval_get(ds, by_id(&f, "w")) & (EMBI_IVD_CUST | EMBI_IVD_SELF), EMBI_IVD_SELF);
    embi_style_resolve_document(f.eng, f.doc);
    EMB_CHECK_EQ_INT(rstats(&f).last_own_custom, 0);
    set_attr(&f, by_id(&f, "w"), "style", "--left:263px");
    embi_style_resolve_document(f.eng, f.doc);
    set_attr(&f, by_id(&f, "w"), "style", "--left:264px");
    embi_style_resolve_document(f.eng, f.doc);
    EMB_CHECK_EQ_INT(rstats(&f).last_own_custom, 1);
    static const char *const ids[] = {"w", "row"};
    EMB_CHECK(same_objects_as_full(&f, ids, 2)); /* (the vrefs too) */
    /* the parent's name that a value of #w reads changes (a class of the parent sets it; the parent's other values stay):
     * #w is restyled in full (its padding follows) */
    set_attr(&f, by_id(&f, "w"), "style", "--left:265px");
    embi_style_resolve_document(f.eng, f.doc);
    EMB_CHECK_EQ_INT(rstats(&f).last_own_custom, 1);
    set_attr(&f, by_id(&f, "top"), "class", "p7");
    embi_style_resolve_document(f.eng, f.doc);
    EMB_CHECK_EQ_INT(rstats(&f).last_custom_only, 0); /* #w is not given its old values with the new map */
    vtext(&f, "w", EMBI_PROP_padding_left, v, sizeof v);
    EMB_CHECK_EQ_STR(v, "7px");
    EMB_CHECK(equals_full(&f, names, 2, props, 3));
    /* the parent's color and #w's --left change in one frame: #w takes the new color */
    set_attr(&f, by_id(&f, "top"), "class", "p7 red");
    set_attr(&f, by_id(&f, "w"), "style", "--left:266px");
    embi_style_resolve_document(f.eng, f.doc);
    EMB_CHECK_EQ_INT(rstats(&f).last_own_custom, 0);
    vtext(&f, "w", EMBI_PROP_color, v, sizeof v);
    EMB_CHECK_EQ_STR(v, "rgb(255, 0, 0)");
    vtext(&f, "row", EMBI_PROP_grid_template_columns, v, sizeof v);
    EMB_CHECK_EQ_STR(v, "266px 1fr");
    EMB_CHECK(equals_full(&f, names, 2, props, 3));
    destroy(&f);
}

EMB_TEST_MAIN()
