/*
 * The sharing cache across restyle passes (src/style/resolve.c embi_style_share_pass): a page that replaces a list of
 * elements with new ones equal to them on every frame (a virtual list built again) restyles the new elements from the slots
 * the old ones stored in an earlier pass, without a cascade. Every resolve here is compared with a full restyle by the
 * engine's verification (counting mode), over generated lists: classes, attributes, inline styles, :nth-child and sibling
 * combinators, :hover on an ancestor and on the elements, custom properties read by var() and passed through, inherited
 * values and generated content, with the lists built again equal, or changed in one of those, between the passes. The
 * counter of the shortcut (embi_style_stats.share_xhits) says it was taken. After each pass the per-element mask of the stored
 * pseudo-element styles (embi_docstate.pmask, which restyles and releases look up instead of each kind) names exactly the
 * styles stored, all of elements in the document. The identity of an element in the sharing key holds only the attributes a
 * rule that can match it reads (the cascades a pass costs, embi_style_stats.share_misses, say what was shared), and the
 * restyle asks the state hook nothing below an element that contains no element in a state (the calls are counted).
 */
#include "emb_test.h"

#include "base/base.h"
#include "css/css.h"
#include "css/props.h"
#include "dom/dom.h"
#include "html/parser.h"
#include "style/inval.h"
#include "style/style.h"
#include "style/style_int.h"

#include <stdio.h>
#include <string.h>

static embi_str S(const char *s)
{
    return (embi_str){s, (uint32_t)strlen(s)};
}

typedef struct fx {
    embi_style_engine *eng;
    embi_document *doc;
    embi_css_sheet *sheet;
} fx;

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

static embi_element *add(fx *f, embi_element *parent, const char *tag, const char *cls, const char *text)
{
    embi_element *el = nullptr;
    if (embi_dom_create_element(f->doc, S(tag), &el) != EMBI_DOM_OK) {
        EMB_CHECK(false);
        return nullptr;
    }
    if (cls != nullptr) {
        set_attr(f, el, "class", cls);
    }
    if (text != nullptr) {
        EMB_CHECK(embi_append_child(&el->base, &embi_new_text(f->doc, embi_dstr_from_utf8(f->doc->slab, S(text)))->base) ==
                  EMBI_DOM_OK);
    }
    if (parent != nullptr) {
        EMB_CHECK(embi_append_child(&parent->base, &el->base) == EMBI_DOM_OK);
    }
    return el;
}

static uint32_t rng_state;

static uint32_t rnd(uint32_t n)
{
    rng_state = rng_state * 1664525u + 1013904223u;
    return (rng_state >> 8) % n;
}

/* The hovered element and its ancestors are :hover. */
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

static bool g_idle_hook; /* no element is in a user-action state (the input layer's answer) */

static bool idle_state(void *user)
{
    (void)user;
    return g_idle_hook && g_hovered == nullptr;
}

static void flip_hover(fx *f, embi_element *now)
{
    embi_element *chain[2] = {g_hovered, now};
    for (int k = 0; k < 2; k++) {
        for (embi_node *n = chain[k] != nullptr ? &chain[k]->base : nullptr; n != nullptr; n = n->parent) {
            if (embi_is_element(n)) {
                (void)embi_style_mark_user_state(f->eng, embi_as_element(n), EMBI_PC_HOVER);
            }
        }
    }
    g_hovered = now;
}

/* One row of the list, as the row spec says: its classes, its inline style, its attributes, its text and its children. */
typedef struct row_spec {
    uint8_t cls, top, attr, text, kids, depth;
} row_spec;

static const char *k_row_cls[] = {"row", "row sel", "row hid", "row sel hid", "row k"};
static const char *k_kid_cls[] = {"eye", "arrow", "ico", "n"};

static embi_element *make_row(fx *f, embi_element *list, const row_spec *r, uint32_t i)
{
    embi_element *row = add(f, list, "div", k_row_cls[r->cls % 5u], nullptr);
    char buf[64];
    SDL_snprintf(buf, sizeof buf, "top:%upx%s", (unsigned)r->top * 20u, r->depth % 3u == 2u ? ";--d:2" : "");
    set_attr(f, row, "style", buf);
    SDL_snprintf(buf, sizeof buf, "%u", (unsigned)(r->attr % 4u));
    set_attr(f, row, "data-k", buf);
    SDL_snprintf(buf, sizeof buf, "e%u", i);
    set_attr(f, row, "data-id", buf);
    for (uint32_t k = 0; k < 1u + r->kids % 4u; k++) {
        SDL_snprintf(buf, sizeof buf, "name %u", (unsigned)r->text);
        embi_element *kid = add(f, row, k == 3u ? "b" : "span", k_kid_cls[k], k == 3u ? buf : nullptr);
        if (k == 1u) {
            SDL_snprintf(buf, sizeof buf, "margin-left:%upx", (unsigned)(r->depth % 3u) * 14u);
            set_attr(f, kid, "style", buf);
            (void)add(f, kid, "i", nullptr, "v");
        }
    }
    return row;
}

static void build_list(fx *f, embi_element *list, const row_spec *rows, uint32_t n)
{
    while (list->base.first_child != nullptr) {
        EMB_REQUIRE(embi_remove_child(&list->base, list->base.first_child) == EMBI_DOM_OK);
    }
    for (uint32_t i = 0; i < n; i++) {
        (void)make_row(f, list, &rows[i], i);
    }
}

static const char *k_page = "<html style='--c:red;--w:10px;--t:\"a\"'><body><div id=pane><div id=list></div></div>"
                            "<p id=after>p</p>"
                            "</body></html>";

static const char *k_css =
    "#pane{color:rgb(1,2,3);font-size:13px} #pane.big{font-size:17px;color:green}"
    ".row{position:absolute;left:0;right:0;height:20px;display:flex} .row.sel{background-color:var(--c)}"
    ".row.hid{opacity:.5} .row:nth-child(odd){padding-left:1px} .row:nth-child(3n) .n{font-weight:bold}"
    ".row + .row.sel{border-top-width:1px} .row.sel ~ .row .eye{width:var(--w)} [data-k='2']{margin-top:2px}"
    "[data-k='3'] > .n{text-decoration-line:underline} .row .arrow{width:14px} .row .ico::before{content:'*'}"
    ".row.k .ico::after{content:var(--t)} .n{flex:1;min-width:0}"
    "[data-k='3'] .ico{display:list-item} .row:hover + .row .eye{margin-top:1px} .row .arrow{padding-left:var(--z, 0px)}"
    " .row:hover{color:blue} #pane:hover .row .n{color:navy}"
    ".row .eye{margin-left:calc(var(--d, 0) * 3px)} .row:first-child .ico{padding-top:1px} .row:last-child{height:21px}"
    ".row:empty{display:none} .row:not(.sel) .arrow i{font-style:italic} .row::selection{color:teal}";

/* Whether ds->pmask names exactly the pseudo-element styles ds->pseudo holds, and those only of elements in the document; *n
 * gets the number of styles. */
static bool pmask_exact(fx *f, uint32_t *n)
{
    embi_docstate *ds = embi_style_ds_find(f->eng, f->doc);
    if (ds == nullptr) {
        return false;
    }
    embi_hashmap live;
    embi_hashmap_init(&live);
    embi_node *root = &f->doc->base;
    for (embi_node *x = root; x != nullptr; x = embi_next_in_tree(root, x)) {
        if (x->type == EMBI_NODE_ELEMENT) {
            (void)embi_hashmap_put(&live, (uint64_t)(uintptr_t)x, 1);
        }
    }
    bool ok = true;
    uint64_t k = 0, v = 0, m = 0;
    *n = 0;
    for (embi_hashmap_iter it = embi_hashmap_iter_begin(&ds->pseudo); embi_hashmap_iter_next(&it, &k, &v);) {
        const uint64_t el = k >> 4;
        ok = ok && embi_hashmap_get(&ds->pmask, el, &m) && (m & (1u << (k & 15u))) != 0 && embi_hashmap_get(&live, el, &v);
        (*n)++;
    }
    for (embi_hashmap_iter it = embi_hashmap_iter_begin(&ds->pmask); embi_hashmap_iter_next(&it, &k, &m);) {
        ok = ok && m != 0;
        for (uint64_t b = m; b != 0; b &= b - 1) {
            ok = ok && embi_hashmap_get(&ds->pseudo, k << 4 | (uint64_t)__builtin_ctzll(b), &v);
        }
    }
    embi_hashmap_free(&live);
    return ok;
}

/* The same list built again on every pass (equal elements), with a change of one kind between some passes. */
static void run(uint32_t seed, bool hover, bool *took)
{
    embi_incr_set_verify(2);
    uint32_t fail0 = embi_incr_verify_failures();
    fx f = make(k_page, k_css);
    embi_sel_hooks hooks = {nullptr, hover_state};
    g_hovered = nullptr;
    g_idle_hook = true;
    if (hover) {
        embi_style_set_sel_hooks(f.eng, &hooks);
        embi_style_set_state_idle(f.eng, idle_state);
    }
    embi_style_track(f.eng, f.doc, true);
    embi_element *list = by_id(&f, "list");
    embi_element *pane = by_id(&f, "pane");
    embi_element *root = embi_document_element(f.doc);
    rng_state = seed;
    row_spec rows[24];
    uint32_t n = 12u + rnd(12);
    for (uint32_t i = 0; i < n; i++) {
        rows[i] = (row_spec){(uint8_t)rnd(5), (uint8_t)i, (uint8_t)rnd(4), (uint8_t)rnd(3), (uint8_t)rnd(4), (uint8_t)rnd(3)};
    }
    build_list(&f, list, rows, n);
    embi_style_resolve_document(f.eng, f.doc);
    embi_style_stats s0;
    embi_style_engine_stats(f.eng, &s0);
    uint32_t npseudo = 0, nmax = 0;
    for (int it = 0; it < 120; it++) {
        uint32_t i = rnd(n);
        switch (rnd(12)) {
        case 0:
            rows[i].cls = (uint8_t)rnd(5); /* a class */
            break;
        case 1:
            rows[i].attr = (uint8_t)rnd(4); /* an attribute */
            break;
        case 2:
            rows[i].depth = (uint8_t)rnd(3); /* an inline style, a custom property on the row */
            break;
        case 3:
            rows[i].text = (uint8_t)rnd(3); /* a text */
            break;
        case 4:
            rows[i].kids = (uint8_t)rnd(4); /* the children, and so :last-child and :nth-child of theirs */
            break;
        case 5: {
            /* a row in or out: the positions of the rows after it change (structural selectors) */
            if (n < 24u && rnd(2) == 0) {
                memmove(&rows[i + 1u], &rows[i], (n - i) * sizeof rows[0]);
                n++;
            } else if (n > 2u) {
                memmove(&rows[i], &rows[i + 1u], (n - i - 1u) * sizeof rows[0]);
                n--;
            }
            for (uint32_t k = 0; k < n; k++) {
                rows[k].top = (uint8_t)k;
            }
            break;
        }
        case 6:
            /* an inherited value of the parent of the list's parent */
            set_attr(&f, pane, "class", rnd(2) == 0 ? "big" : "");
            break;
        case 7: {
            /* custom properties the rows read (--c, --w after a selected row, --t in generated content, --z with a
             * fallback when there is none) */
            char st[96];
            SDL_snprintf(st, sizeof st, "--c:%s;--w:%upx;--t:\"%s\"%s", rnd(2) == 0 ? "red" : "blue", 10u + rnd(3),
                         rnd(2) == 0 ? "a" : "b", rnd(2) == 0 ? ";--z:3px" : "");
            set_attr(&f, root, "style", st);
            break;
        }
        case 8:
            if (hover) {
                /* :hover on a row, on the pane (a rule reading an ancestor's state), or none */
                uint32_t w = rnd(3);
                embi_element *now = w == 0 ? nullptr : w == 1 ? pane : nullptr;
                if (w == 2 && list->base.first_child != nullptr) {
                    now = embi_as_element(list->base.first_child);
                }
                flip_hover(&f, now);
            }
            break;
        default:
            break; /* built again equal */
        }
        build_list(&f, list, rows, n);
        if (hover && g_hovered != nullptr && g_hovered != pane) {
            /* the hovered row was replaced: the new one at its place is hovered */
            flip_hover(&f, list->base.first_child != nullptr ? embi_as_element(list->base.first_child) : nullptr);
        }
        embi_style_resolve_document(f.eng, f.doc);
        if (rnd(4) == 0 && list->base.first_child != nullptr) {
            /* a pseudo-element no restyle generates, computed when asked (a stored style the mask names too); it stays
             * through a restyle of the row in place (which replaces the generated kinds only), and goes when the row is
             * given a style without a cascade */
            embi_element *r0 = embi_as_element(list->base.first_child);
            (void)embi_style_get(f.eng, r0, EMBI_PE_SELECTION);
            EMB_CHECK(pmask_exact(&f, &npseudo));
            set_attr(&f, r0, "data-k", rnd(2) == 0 ? "2" : "3");
            embi_style_resolve_document(f.eng, f.doc);
            EMB_CHECK(pmask_exact(&f, &npseudo));
            nmax = npseudo > nmax ? npseudo : nmax;
            if (rnd(2) == 0 && r0->style != nullptr) {
                embi_style_ref(r0->style);
                embi_style_install(f.eng, r0, r0->style);
            }
        }
        EMB_CHECK(pmask_exact(&f, &npseudo));
        nmax = npseudo > nmax ? npseudo : nmax;
        embi_style_delta d;
        embi_style_take_delta(f.eng, f.doc, &d);
        embi_style_release_grave(f.eng, f.doc);
    }
    EMB_CHECK(nmax > 0u);
    embi_style_stats s1;
    embi_style_engine_stats(f.eng, &s1);
    printf("  seed %u%s: %llu elements from slots of earlier passes, %llu from this pass, %llu cascades\n", seed,
           hover ? " (hover)" : "", (unsigned long long)(s1.share_xhits - s0.share_xhits),
           (unsigned long long)(s1.share_hits - s0.share_hits - (s1.share_xhits - s0.share_xhits)),
           (unsigned long long)(s1.share_misses - s0.share_misses));
    *took = s1.share_xhits - s0.share_xhits > 1000u;
    EMB_CHECK(embi_incr_verify_failures() == fail0);
    g_hovered = nullptr;
    destroy(&f);
    embi_incr_set_verify(0);
}

EMB_TEST(new_elements_equal_to_the_ones_they_replace_take_their_styles_as_a_full_restyle_gives)
{
    for (uint32_t seed = 1; seed <= 6; seed++) {
        bool took = false;
        run(seed * 7919u, false, &took);
        EMB_CHECK(took);
    }
}

EMB_TEST(the_styles_taken_from_earlier_passes_follow_hover_states)
{
    for (uint32_t seed = 1; seed <= 6; seed++) {
        bool took = false;
        run(seed * 104729u, true, &took);
        EMB_CHECK(took);
    }
}

/* The cascades of a list built again equal: those its rows cost within one pass (the elements that share a slot with an
 * element of another row whose position-dependent rules or parent differ) and none more. */
static uint64_t rebuild_misses(fx *f, embi_element *list, const row_spec *rows, uint32_t n, uint64_t *xhits)
{
    embi_style_stats s0, s1;
    embi_style_engine_stats(f->eng, &s0);
    build_list(f, list, rows, n);
    embi_style_resolve_document(f->eng, f->doc);
    embi_style_engine_stats(f->eng, &s1);
    *xhits = s1.share_xhits - s0.share_xhits;
    return s1.share_misses - s0.share_misses;
}

/* A list built again equal costs no more cascades than within a pass once the first pass has stored its slots, also when the
 * root's custom properties change between the passes (the rows read none of the names that changed). An element that reads
 * the changed name is cascaded again. */
EMB_TEST(an_equal_list_built_again_costs_no_cascade)
{
    embi_incr_set_verify(2);
    uint32_t fail0 = embi_incr_verify_failures();
    fx f = make(k_page, k_css);
    embi_style_track(f.eng, f.doc, true);
    embi_element *list = by_id(&f, "list");
    embi_element *root = embi_document_element(f.doc);
    row_spec rows[16];
    for (uint32_t i = 0; i < 16; i++) {
        rows[i] = (row_spec){0, (uint8_t)i, (uint8_t)(i % 2u), (uint8_t)(i % 3u), 3, (uint8_t)(i % 2u)};
    }
    build_list(&f, list, rows, 16);
    embi_style_resolve_document(f.eng, f.doc);
    uint64_t x = 0;
    (void)rebuild_misses(&f, list, rows, 16, &x);
    const uint64_t within = rebuild_misses(&f, list, rows, 16, &x);
    printf("  an equal list of 16 rows (80 elements): %llu cascades, %llu styles from earlier passes\n",
           (unsigned long long)within, (unsigned long long)x);
    EMB_CHECK(within < 40u && x >= 40u);
    for (int it = 0; it < 4; it++) {
        char st[48];
        SDL_snprintf(st, sizeof st, "--c:red;--w:10px;--other:%dpx", it);
        set_attr(&f, root, "style", st);
        embi_style_resolve_document(f.eng, f.doc);
        EMB_CHECK_EQ_INT((long long)rebuild_misses(&f, list, rows, 16, &x), (long long)within);
        EMB_CHECK(x >= 40u);
    }
    /* --w is read by the eyes after a selected row: with a new --w in the same pass as the new rows, those are cascaded again
     * (their slots hold the old map). The first row is the selected one, so that every later eye reads --w and keeps its slot
     * from pass to pass: an eye before the selected row would share the slot of the eyes after it (the same key, the other
     * outcome of the sibling rule), and both would be cascaded on every pass whatever --w is. */
    rows[0].cls = 1;
    (void)rebuild_misses(&f, list, rows, 16, &x);
    const uint64_t sel = rebuild_misses(&f, list, rows, 16, &x);
    set_attr(&f, root, "style", "--c:red;--w:12px");
    EMB_CHECK(rebuild_misses(&f, list, rows, 16, &x) > sel);
    EMB_CHECK_EQ_INT((long long)rebuild_misses(&f, list, rows, 16, &x), (long long)sel);
    EMB_CHECK(embi_incr_verify_failures() == fail0);
    destroy(&f);
    embi_incr_set_verify(0);
}

/* ------------------------------------------------------------------ what an element's identity holds */

/* Puts 16 rows (a div with attribute attr set to a value of its own, and a span in it) in a list resolved before, and resolves
 * them in one pass: gives the cascades of the pass. Every style is checked against a full restyle (counting mode); *pdiff
 * gets whether the rows' styles (or, with pe, their pseudo-element styles) differ from row to row. */
static const char *g_row_tag = "div";

static uint64_t row_cascades(const char *css, const char *attr, const char *fmt, embi_sel_pseudo pe, bool *pdiff)
{
    embi_incr_set_verify(2);
    const uint32_t fail0 = embi_incr_verify_failures();
    fx f = make("<div id=list></div>", css);
    embi_style_track(f.eng, f.doc, true);
    embi_style_resolve_document(f.eng, f.doc);
    embi_element *list = by_id(&f, "list");
    embi_element *rows[16];
    for (uint32_t i = 0; i < 16; i++) {
        rows[i] = add(&f, list, g_row_tag, "r", nullptr);
        char v[48];
        SDL_snprintf(v, sizeof v, fmt, i);
        set_attr(&f, rows[i], attr, v);
        (void)add(&f, rows[i], "span", "n", "x");
    }
    embi_style_stats s0, s1;
    embi_style_engine_stats(f.eng, &s0);
    embi_style_resolve_document(f.eng, f.doc);
    embi_style_engine_stats(f.eng, &s1);
    *pdiff = false;
    for (uint32_t i = 1; i < 16; i++) {
        const embi_style *a = pe == EMBI_PE_NONE ? rows[i - 1]->style : embi_style_get(f.eng, rows[i - 1], pe);
        const embi_style *b = pe == EMBI_PE_NONE ? rows[i]->style : embi_style_get(f.eng, rows[i], pe);
        *pdiff = *pdiff || a != b;
    }
    EMB_CHECK(embi_incr_verify_failures() == fail0);
    destroy(&f);
    embi_incr_set_verify(0);
    return s1.share_misses - s0.share_misses;
}

/* An attribute that nothing reads (a title, a data-* attribute no selector names) is not part of an element's identity for
 * sharing: rows that differ in it alone share one cascade within a pass. One that a selector names, the style attribute and
 * any attribute while a declaration reads attr() are: rows that differ in it are cascaded each, and get their own styles. */
EMB_TEST(attributes_nothing_reads_do_not_keep_elements_from_sharing_a_style)
{
    static const char *plain = ".r{color:red;display:flex} .n{color:blue}";
    bool diff = false;
    uint64_t n = row_cascades(plain, "title", "a/long/path/to/row/%u", EMBI_PE_NONE, &diff);
    printf("  rows that differ in a title: %llu cascades\n", (unsigned long long)n);
    EMB_CHECK(n <= 3u && !diff);
    /* (a selector of the UA sheet names the title of an abbr: abbrs that differ in it are cascaded each) */
    g_row_tag = "abbr";
    n = row_cascades(plain, "title", "a/long/path/to/row/%u", EMBI_PE_NONE, &diff);
    g_row_tag = "div";
    printf("  abbrs that differ in a title: %llu cascades\n", (unsigned long long)n);
    EMB_CHECK(n >= 16u);
    n = row_cascades(plain, "data-path", "row-%u", EMBI_PE_NONE, &diff);
    printf("  rows that differ in a data-* attribute no selector names: %llu cascades\n", (unsigned long long)n);
    EMB_CHECK(n <= 3u && !diff);
    /* named by a selector: on the row, and above an element it matches */
    n = row_cascades(".r{color:red} [data-path='row-3']{color:green} .n{color:blue}", "data-path", "row-%u", EMBI_PE_NONE,
                     &diff);
    printf("  a data-* attribute a selector names: %llu cascades\n", (unsigned long long)n);
    EMB_CHECK(n >= 16u && diff);
    n = row_cascades(".r{color:red} [title='a/long/path/to/row/5'] .n{color:green}", "title", "a/long/path/to/row/%u",
                     EMBI_PE_NONE, &diff);
    printf("  a title a selector names above the spans: %llu cascades\n", (unsigned long long)n);
    EMB_CHECK(n >= 16u);
    /* the style attribute */
    n = row_cascades(plain, "style", "padding-left:%upx", EMBI_PE_NONE, &diff);
    printf("  rows that differ in their style attribute: %llu cascades\n", (unsigned long long)n);
    EMB_CHECK(n >= 16u && diff);
    /* attr() reads the attribute of the element whose declaration uses it */
    n = row_cascades(".r{color:red;width:attr(data-path px)}", "data-path", "%u", EMBI_PE_NONE, &diff);
    printf("  a data-* attribute attr() reads: %llu cascades\n", (unsigned long long)n);
    EMB_CHECK(n >= 16u && diff);
}

/* ------------------------------------------------------------------ the state hook */

static uint32_t g_state_calls;

static bool counting_state(void *user, embi_element *el, embi_sel_pc pc)
{
    g_state_calls++;
    return hover_state(user, el, pc);
}

/* While an element is in a user-action state, the restyle asks whether each restyled element is or contains one (the
 * sharing cache is not used for those): below an element that contains none, it does not ask again. The styles equal a full
 * restyle's when the hovered element is outside the list, in a row, and moves between rows. */
EMB_TEST(the_state_hook_is_not_asked_below_an_element_that_contains_no_state)
{
    embi_incr_set_verify(2);
    const uint32_t fail0 = embi_incr_verify_failures();
    fx f = make(k_page, k_css);
    embi_sel_hooks hooks = {nullptr, counting_state};
    embi_style_set_sel_hooks(f.eng, &hooks);
    embi_style_set_state_idle(f.eng, idle_state);
    g_idle_hook = true;
    g_hovered = nullptr;
    embi_style_track(f.eng, f.doc, true);
    embi_element *list = by_id(&f, "list");
    row_spec rows[16];
    for (uint32_t i = 0; i < 16; i++) {
        rows[i] = (row_spec){0, (uint8_t)i, 0, (uint8_t)(i % 3u), 3, 0};
    }
    build_list(&f, list, rows, 16);
    embi_style_resolve_document(f.eng, f.doc);
    /* the hovered element is the paragraph after the list */
    flip_hover(&f, by_id(&f, "after"));
    embi_style_resolve_document(f.eng, f.doc);
    uint32_t nel = 0;
    for (int it = 0; it < 4; it++) {
        build_list(&f, list, rows, 16);
        nel = 0;
        for (embi_node *x = &list->base; x != nullptr; x = embi_next_in_tree(&list->base, x)) {
            nel += x->type == EMBI_NODE_ELEMENT && x != &list->base ? 1u : 0u;
        }
        g_state_calls = 0;
        embi_incr_set_verify(0); /* (the full restyle that checks a pass asks for every element) */
        embi_style_resolve_document(f.eng, f.doc);
        embi_incr_set_verify(2);
        printf("  %u elements restyled with a state outside the list: the hook asked %u times\n", nel, g_state_calls);
        /* (five states for each row, none below it; the cascades of the rows read :hover in their rules) */
        EMB_CHECK(g_state_calls < nel);
    }
    /* the hovered element in a row, then in another, the list built again each time */
    for (int it = 0; it < 6; it++) {
        build_list(&f, list, rows, 16);
        embi_element *row = embi_as_element(list->base.first_child);
        for (int k = 0; k < it * 2 && row->base.next != nullptr; k++) {
            row = embi_as_element(row->base.next);
        }
        flip_hover(&f, it % 3 == 2 ? row : embi_as_element(row->base.first_child));
        embi_style_resolve_document(f.eng, f.doc);
        EMB_CHECK(pmask_exact(&f, &nel));
    }
    flip_hover(&f, nullptr);
    embi_style_resolve_document(f.eng, f.doc);
    EMB_CHECK(embi_incr_verify_failures() == fail0);
    g_hovered = nullptr;
    destroy(&f);
    embi_incr_set_verify(0);
}

/* ------------------------------------------------------------------ generated content and the sharing cache */

/* An element restyled in place to a style a sibling stored in the cache, whose element generates no pseudo-element, drops the
 * generated content it had (its stored pseudo-element styles go); one restyled to a stored style that generates keeps or
 * gains it. */
EMB_TEST(an_element_restyled_to_a_shared_style_without_generated_content_drops_its_own)
{
    embi_incr_set_verify(2);
    const uint32_t fail0 = embi_incr_verify_failures();
    fx f = make("<div id=l><span class=x>a</span><span class=y>b</span><span class=x>c</span></div>",
                ".x{color:red} .y{color:red} .x::before{content:'>'} .x::after{content:'<'}");
    embi_style_track(f.eng, f.doc, true);
    embi_style_resolve_document(f.eng, f.doc);
    embi_element *l = by_id(&f, "l");
    embi_element *a = embi_as_element(l->base.first_child);
    embi_element *c = embi_as_element(l->base.last_child);
    EMB_CHECK(embi_style_generated(f.eng, a, EMBI_PE_BEFORE) != nullptr);
    EMB_CHECK(embi_style_generated(f.eng, a, EMBI_PE_AFTER) != nullptr);
    uint32_t n = 0;
    for (int it = 0; it < 4; it++) {
        set_attr(&f, a, "class", "y");
        set_attr(&f, c, "class", "y");
        embi_style_resolve_document(f.eng, f.doc);
        EMB_CHECK(embi_style_generated(f.eng, a, EMBI_PE_BEFORE) == nullptr);
        EMB_CHECK(embi_style_generated(f.eng, a, EMBI_PE_AFTER) == nullptr);
        EMB_CHECK(embi_style_generated(f.eng, c, EMBI_PE_BEFORE) == nullptr);
        EMB_CHECK(embi_style_generated_kinds(f.eng, a) == 0);
        EMB_CHECK(pmask_exact(&f, &n));
        set_attr(&f, a, "class", "x");
        set_attr(&f, c, "class", "x");
        embi_style_resolve_document(f.eng, f.doc);
        EMB_CHECK(embi_style_generated(f.eng, a, EMBI_PE_BEFORE) != nullptr);
        EMB_CHECK(embi_style_generated(f.eng, c, EMBI_PE_AFTER) != nullptr);
        EMB_CHECK(pmask_exact(&f, &n));
    }
    EMB_CHECK(embi_incr_verify_failures() == fail0);
    destroy(&f);
    embi_incr_set_verify(0);
}

EMB_TEST_MAIN()
