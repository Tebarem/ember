/*
 * Out-of-flow children that come back (src/layout/adopt.c): a list of absolutely positioned rows built again as new elements
 * on every frame keeps the boxes of the rows that equal the ones they replace, and the layouts the cache holds of them. When
 * every new row takes the old row at its place the update leaves the fragments alone (EMBI_LU_PAINT).
 *
 * Every layout here is compared with an independent reference: the document cloned into a new DOM, resolved by a new style
 * engine and laid out from nothing with the cache off; and the library's own verification runs after each update (counting
 * mode). The counters say what was taken: embi_lay_doc.adopted (the rows the last update took back) and adopt_total.
 */
#include "layout_harness.h"

#include <stdio.h>

static embi_str S(const char *s)
{
    return (embi_str){s, (uint32_t)strlen(s)};
}

static embi_element *by_id(lh *h, const char *id)
{
    embi_element *el = embi_get_element_by_id(h->doc, S(id));
    EMB_CHECK(el != nullptr);
    return el;
}

static void set_attr(lh *h, embi_element *el, const char *name, const char *value)
{
    EMB_REQUIRE(embi_el_set_attribute(el, S(name), embi_dstr_from_utf8(h->doc->slab, S(value))) == EMBI_DOM_OK);
}

static embi_element *add_child(lh *h, embi_node *host, const char *tag, const char *cls, const char *style, const char *text)
{
    embi_element *ne = nullptr;
    if (embi_dom_create_element(h->doc, S(tag), &ne) != EMBI_DOM_OK) {
        EMB_CHECK(false);
        return nullptr;
    }
    if (cls != nullptr) {
        set_attr(h, ne, "class", cls);
    }
    if (style != nullptr) {
        set_attr(h, ne, "style", style);
    }
    if (text != nullptr) {
        embi_node *t = &embi_new_text(h->doc, embi_dstr_from_utf8(h->doc->slab, S(text)))->base;
        EMB_CHECK(embi_append_child(&ne->base, t) == EMBI_DOM_OK);
    }
    EMB_CHECK(embi_append_child(host, &ne->base) == EMBI_DOM_OK);
    return ne;
}

static embi_lay_doc *state(lh *h)
{
    uint64_t v = 0;
    EMB_CHECK(embi_hashmap_get(h->eng->docs, (uint64_t)(uintptr_t)h->doc, &v));
    return (embi_lay_doc *)(uintptr_t)v;
}

/* The layout of a document equals the layout of its clone, built from nothing with the cache off. */
static bool matches_uncached(lh *a, const char *html, const char *what)
{
    embi_element *root = embi_document_element(a->doc);
    if (root == nullptr) {
        return false;
    }
    embi_style_engine *style = embi_style_engine_create(embi_tshim_fonts(a->text), nullptr, nullptr);
    embi_document *doc = embi_document_new(true);
    embi_node *copy = embi_import_node(doc, &root->base, true);
    EMB_CHECK(copy != nullptr && embi_append_child(&doc->base, copy) == EMBI_DOM_OK);
    char *all = lh_join_styles(html, strlen(html), "");
    embi_css_hooks hooks = {nullptr, embi_prop_decl_ok, nullptr};
    embi_css_parse_opts opts = {nullptr, &hooks, EMBI_STR("")};
    embi_css_sheet *sheet = embi_css_sheet_parse((embi_str){all, (uint32_t)strlen(all)}, &opts);
    SDL_free(all);
    embi_css_sheet *sheets[1] = {sheet};
    embi_document_set_author_sheets(style, doc, sheets, 1);
    embi_style_resolve_document(style, doc);
    embi_layout_engine *eng = embi_layout_engine_create(a->text, style, nullptr);
    bool was = embi_lay_cache_enabled();
    embi_lay_set_cache_enabled(false);
    (void)embi_layout_document(eng, doc);
    embi_lay_set_cache_enabled(was);

    embi_sb da = {0}, db = {0};
    embi_layout_dump(a->eng, a->doc, &da);
    embi_layout_dump(eng, doc, &db);
    embi_sb_cstr(&da);
    embi_sb_cstr(&db);
    bool same = da.len == db.len && memcmp(da.data, db.data, da.len) == 0;
    if (!same) {
        uint32_t line = 1;
        const char *pa = da.data, *pb = db.data;
        while (*pa != '\0' && *pa == *pb) {
            line += *pa == '\n' ? 1u : 0u;
            pa++;
            pb++;
        }
        printf("  after %s the layout differs from an uncached one at dump line %u\n", what, line);
    }
    embi_sb_free(&da);
    embi_sb_free(&db);
    embi_layout_engine_destroy(eng);
    embi_style_forget_document(style, doc);
    embi_document_free(doc);
    embi_css_sheet_unref(sheet);
    embi_style_engine_destroy(style);
    return same;
}

static uint32_t g_fail0; /* the library's verification failures before the test */

static lh make(const char *page)
{
    embi_incr_set_verify(2);
    g_fail0 = embi_incr_verify_failures();
    return lh_make_cfg(page, strlen(page), "", nullptr);
}

static void done(lh *h)
{
    EMB_CHECK(embi_incr_verify_failures() == g_fail0);
    embi_incr_set_verify(0);
    lh_free(h);
}

static uint8_t last_kind(lh *h)
{
    embi_layout_incr_stats st;
    embi_layout_incr_stats_get(h->eng, h->doc, &st);
    return st.last_kind;
}

/* ------------------------------------------------------------------ the page */

/* A tree view whose left column width a splitter drag sets (a custom property on the root): absolutely positioned rows in a
 * relatively positioned spacer of a scroll container. A row holds a name, an svg icon, a child whose width is a percentage
 * of the row's, and, as its spec says, a scroll container or generated content in the counters. */
static const char *k_page =
    "<style>:root{--lw:220px} html,body{margin:0} body{font-size:13px} "
    "main{display:grid;grid-template-columns:var(--lw) minmax(0,1fr);height:400px} "
    ".dock{display:flex;flex-direction:column;min-height:0} .tabs{display:flex;gap:4px} .tabs .sp{flex:1} "
    "#tree{position:relative;overflow:auto;flex:1;min-height:0} #spacer{position:relative;height:600px} "
    ".row{position:absolute;left:0;right:0;height:20px;display:flex;gap:3px;align-items:center} "
    ".row .n{flex:1;min-width:0;overflow:hidden;white-space:nowrap} .row .pc{width:30%;flex:none} "
    ".row.hi{height:26px} .row:nth-child(3n) .n{font-weight:bold} .wide .row .n{letter-spacing:1px} "
    ".sc{overflow:auto;height:14px;width:30px;flex:none} "
    ".sc i{display:block;height:40px} .tb{flex:none;border-spacing:0} .tb td{padding:0 2px} "
    ".ctr{counter-increment:c} .ctr::before{content:counter(c)}</style>"
    "<main><section class=dock><div class=tabs><span>Tree</span><span class=sp></span><span>+</span></div>"
    "<div id=tree><div id=spacer></div></div></section><section class=dock>right</section></main>";

static const char *g_page; /* the page relayout compares (k_page unless a test says otherwise) */

/* (a row's table: its first cell spans span columns) */

typedef struct row_spec {
    uint32_t name, svgw;
    bool hi, scroll, ctr;
    uint32_t span; /* 0: no table */
    uint32_t pad;  /* a padding in the row's inline style (0: none) */
} row_spec;

static embi_element *g_rows[32];

/* Builds the rows of the spec again (new elements), the i-th at top 20 * i, in the order of order[] (nullptr: in order). */
static void build(lh *h, const row_spec *rows, uint32_t n, const uint32_t *order)
{
    embi_element *sp = by_id(h, "spacer");
    while (sp->base.first_child != nullptr) {
        EMB_REQUIRE(embi_remove_child(&sp->base, sp->base.first_child) == EMBI_DOM_OK);
    }
    for (uint32_t k = 0; k < n; k++) {
        uint32_t i = order != nullptr ? order[k] : k;
        const row_spec *r = &rows[i];
        char st[64], nm[32], w[16];
        if (r->pad != 0) {
            SDL_snprintf(st, sizeof st, "top:%upx;padding-left:%upx", i * 20u, r->pad);
        } else {
            SDL_snprintf(st, sizeof st, "top:%upx", i * 20u);
        }
        const char *cls = r->ctr ? (r->hi ? "row hi ctr" : "row ctr") : (r->hi ? "row hi" : "row");
        embi_element *row = add_child(h, &sp->base, "div", cls, st, nullptr);
        SDL_snprintf(nm, sizeof nm, "Row %u", r->name);
        (void)add_child(h, &row->base, "span", "n", nullptr, nm);
        embi_element *svg = nullptr;
        EMB_REQUIRE(embi_dom_create_element_ns(h->doc, true, S("http://www.w3.org/2000/svg"), S("svg"), &svg) == EMBI_DOM_OK);
        SDL_snprintf(w, sizeof w, "%u", r->svgw);
        set_attr(h, svg, "width", w);
        set_attr(h, svg, "height", "12");
        EMB_CHECK(embi_append_child(&row->base, &svg->base) == EMBI_DOM_OK);
        (void)add_child(h, &row->base, "div", "pc", nullptr, "pc");
        if (r->span != 0) {
            embi_element *tb = add_child(h, &row->base, "table", "tb", nullptr, nullptr);
            embi_element *tr = add_child(h, &tb->base, "tr", nullptr, nullptr, nullptr);
            char cs[16];
            SDL_snprintf(cs, sizeof cs, "%u", r->span);
            set_attr(h, add_child(h, &tr->base, "td", nullptr, nullptr, "wide cell"), "colspan", cs);
            (void)add_child(h, &tr->base, "td", nullptr, nullptr, "b");
            tr = add_child(h, &tb->base, "tr", nullptr, nullptr, nullptr);
            (void)add_child(h, &tr->base, "td", nullptr, nullptr, "c");
            (void)add_child(h, &tr->base, "td", nullptr, nullptr, "d");
            (void)add_child(h, &tr->base, "td", nullptr, nullptr, "e");
        }
        if (r->scroll) {
            embi_element *sc = add_child(h, &row->base, "div", "sc", nullptr, nullptr);
            (void)add_child(h, &sc->base, "i", nullptr, nullptr, "s");
        }
        g_rows[i] = row;
    }
}

/* Lays the page out again, checks it against the reference, and gives the rows the update took back. */
static uint32_t relayout(lh *h, const char *what)
{
    (void)embi_layout_document(h->eng, h->doc);
    EMB_CHECK(matches_uncached(h, g_page, what));
    return state(h)->adopted;
}

static void drag(lh *h, int lw)
{
    char st[48];
    SDL_snprintf(st, sizeof st, "--lw:%dpx", lw);
    set_attr(h, embi_document_element(h->doc), "style", st);
}

static void init_rows(row_spec *rows, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) {
        rows[i] = (row_spec){i, 12, false, false, false, 0, 0};
    }
}

EMB_TEST(rows_built_again_equal_take_the_old_rows_and_the_update_keeps_the_fragments)
{
    g_page = k_page;
    lh h = make(k_page);
    row_spec rows[12];
    init_rows(rows, 12);
    build(&h, rows, 12, nullptr);
    (void)relayout(&h, "the first rows");
    /* the rows the first layout built have no digest: the first rows built by an update are kept with one */
    build(&h, rows, 12, nullptr);
    (void)relayout(&h, "the rows built again");
    uint64_t total0 = state(&h)->adopt_total;
    for (int k = 0; k < 3; k++) {
        build(&h, rows, 12, nullptr);
        EMB_CHECK_EQ_INT(relayout(&h, "the rows built again equal"), 12);
        EMB_CHECK(state(&h)->adopt_same);
        EMB_CHECK_EQ_INT(last_kind(&h), EMBI_LU_PAINT);
    }
    EMB_CHECK_EQ_INT((long long)(state(&h)->adopt_total - total0), 36);
    /* each new element points to the old box, which points back to it */
    for (uint32_t i = 0; i < 12; i++) {
        const embi_box *b = (const embi_box *)g_rows[i]->box;
        EMB_CHECK(b != nullptr && b->el == g_rows[i] && b->frag != nullptr);
    }
    done(&h);
}

/* lang reaches the shaping of the rows from the elements above them (embi_lay_lang), not through their styles: rows equal
 * to the old ones are not taken when the lang above them changed, whether the rows are built again in the same frame or
 * the host is built again for its own attribute. */
EMB_TEST(rows_under_a_lang_that_changed_are_not_taken)
{
    g_page = k_page;
    lh h = make(k_page);
    row_spec rows[12];
    init_rows(rows, 12);
    build(&h, rows, 12, nullptr);
    (void)relayout(&h, "the first rows");
    build(&h, rows, 12, nullptr);
    (void)relayout(&h, "the rows built again");
    build(&h, rows, 12, nullptr);
    EMB_CHECK_EQ_INT(relayout(&h, "the rows built again equal"), 12);
    embi_element *sp = by_id(&h, "spacer");
    /* the host's lang changes and the rows are built again equal in the same frame */
    set_attr(&h, sp, "lang", "tr");
    build(&h, rows, 12, nullptr);
    EMB_CHECK_EQ_INT(relayout(&h, "lang on the host, rows built again"), 0);
    EMB_CHECK(last_kind(&h) != EMBI_LU_PAINT);
    build(&h, rows, 12, nullptr);
    EMB_CHECK_EQ_INT(relayout(&h, "equal rows under the new lang"), 12);
    /* the host's lang changes alone: the host is built again, its rows are the same elements */
    set_attr(&h, sp, "lang", "en");
    EMB_CHECK_EQ_INT(relayout(&h, "lang on the host alone"), 0);
    EMB_CHECK(last_kind(&h) != EMBI_LU_PAINT);
    build(&h, rows, 12, nullptr);
    EMB_CHECK_EQ_INT(relayout(&h, "equal rows after the host's lang"), 12);
    /* the host's lang goes: the rows have none above them */
    EMB_CHECK(embi_el_remove_attribute(sp, S("lang")));
    build(&h, rows, 12, nullptr);
    EMB_CHECK_EQ_INT(relayout(&h, "the host's lang removed, rows built again"), 0);
    build(&h, rows, 12, nullptr);
    EMB_CHECK_EQ_INT(relayout(&h, "equal rows without a lang"), 12);
    /* a lang on an ancestor of the host (built again after the rows, from nothing: their boxes have no digest then) */
    set_attr(&h, by_id(&h, "tree"), "lang", "ja");
    build(&h, rows, 12, nullptr);
    EMB_CHECK_EQ_INT(relayout(&h, "lang on an ancestor, rows built again"), 0);
    build(&h, rows, 12, nullptr);
    (void)relayout(&h, "rows under the ancestor's lang");
    build(&h, rows, 12, nullptr);
    EMB_CHECK_EQ_INT(relayout(&h, "equal rows under the ancestor's lang"), 12);
    /* the host gets the lang the rows already had from the ancestor: what they read is the same, they are taken */
    set_attr(&h, sp, "lang", "ja");
    build(&h, rows, 12, nullptr);
    EMB_CHECK_EQ_INT(relayout(&h, "the same lang on the host, rows built again"), 12);
    done(&h);
}

EMB_TEST(a_row_that_changed_is_built_and_laid_out_the_others_are_taken)
{
    g_page = k_page;
    lh h = make(k_page);
    row_spec rows[12];
    init_rows(rows, 12);
    rows[9].scroll = true;
    build(&h, rows, 12, nullptr);
    (void)relayout(&h, "the first rows");
    build(&h, rows, 12, nullptr);
    (void)relayout(&h, "the rows built again");

    build(&h, rows, 12, nullptr);
    EMB_CHECK_EQ_INT(relayout(&h, "the rows built again equal"), 12);
    EMB_CHECK_EQ_INT(last_kind(&h), EMBI_LU_PAINT);

    rows[3].name = 100; /* a text */
    build(&h, rows, 12, nullptr);
    EMB_CHECK_EQ_INT(relayout(&h, "a text changed"), 11);

    rows[4].hi = true; /* a class */
    build(&h, rows, 12, nullptr);
    EMB_CHECK_EQ_INT(relayout(&h, "a class changed"), 11);

    rows[7].pad = 3; /* an inline style */
    build(&h, rows, 12, nullptr);
    EMB_CHECK_EQ_INT(relayout(&h, "an inline style changed"), 11);

    rows[5].svgw = 20; /* the natural size of a replaced box */
    build(&h, rows, 12, nullptr);
    EMB_CHECK_EQ_INT(relayout(&h, "an svg size changed"), 11);

    rows[6].span = 1;
    build(&h, rows, 12, nullptr);
    EMB_CHECK_EQ_INT(relayout(&h, "a table put in a row"), 11);
    rows[6].span = 2; /* an attribute the layout reads that is in no style */
    build(&h, rows, 12, nullptr);
    EMB_CHECK_EQ_INT(relayout(&h, "a cell's colspan changed"), 11);
    /* the same attribute of a kept row changed in place (the row's table is built again): the row's digest is forgotten,
     * so a new row with the markup the row had before does not take its boxes */
    build(&h, rows, 12, nullptr);
    EMB_CHECK_EQ_INT(relayout(&h, "the rows built again equal"), 12);
    embi_element *tb = embi_as_element(g_rows[6]->base.last_child);
    embi_element *td = embi_as_element(tb->base.first_child->first_child);
    EMB_REQUIRE(td->base.name == EMBI_ATOM_td);
    set_attr(&h, td, "colspan", "1");
    (void)relayout(&h, "a colspan changed in place");
    build(&h, rows, 12, nullptr);
    EMB_CHECK_EQ_INT(relayout(&h, "the rows built again as before"), 11);

    /* a scroll offset lives in the fragment: the row whose scroll container was scrolled is built again */
    build(&h, rows, 12, nullptr);
    (void)relayout(&h, "the rows built again equal");
    embi_element *sc = embi_as_element(g_rows[9]->base.last_child);
    EMB_REQUIRE(sc != nullptr && sc->box != nullptr);
    lh_scroll(&h, ((const embi_box *)sc->box)->frag, 0.0f, 5.0f);
    build(&h, rows, 12, nullptr);
    EMB_CHECK_EQ_INT(relayout(&h, "a row's scroll container scrolled"), 11);

    /* The width constraint. A drag changes the grid of the rows' column: the grid is built again, the rows with it (none is
     * taken, and the rows it builds have no digest: they are taken from the second frame after). */
    for (int lw = 230; lw <= 260; lw += 10) {
        drag(&h, lw);
        build(&h, rows, 12, nullptr);
        EMB_CHECK_EQ_INT(relayout(&h, "a drag"), 0);
        EMB_CHECK_EQ_INT(last_kind(&h), EMBI_LU_SURGERY);
    }
    build(&h, rows, 12, nullptr);
    EMB_CHECK_EQ_INT(relayout(&h, "the rows built again equal"), 0);
    build(&h, rows, 12, nullptr);
    EMB_CHECK_EQ_INT(relayout(&h, "the rows built again equal"), 12);
    /* A resize of the column in place lays the kept rows out at the new width; the rows built again in the next frame take
     * them with their layouts at that width (the percentage child with them), and the fragments stand. */
    embi_element *dock = embi_as_element(by_id(&h, "tree")->base.parent);
    for (int w = 150; w <= 190; w += 20) {
        char st[32];
        SDL_snprintf(st, sizeof st, "width:%dpx", w);
        set_attr(&h, dock, "style", st);
        EMB_CHECK_EQ_INT(relayout(&h, "the column resized"), 0);
        EMB_CHECK_EQ_INT(last_kind(&h), EMBI_LU_SURGERY);
        build(&h, rows, 12, nullptr);
        EMB_CHECK_EQ_INT(relayout(&h, "the rows built again after a resize"), 12);
        EMB_CHECK_EQ_INT(last_kind(&h), EMBI_LU_PAINT);
    }

    /* an ancestor's class changes the rows' styles, not their elements: none is taken, the layout is the full one's */
    set_attr(&h, by_id(&h, "tree"), "class", "wide");
    build(&h, rows, 12, nullptr);
    EMB_CHECK_EQ_INT(relayout(&h, "an ancestor's class changed"), 0);
    build(&h, rows, 12, nullptr);
    EMB_CHECK_EQ_INT(relayout(&h, "the rows built again equal"), 12);
    EMB_CHECK_EQ_INT(last_kind(&h), EMBI_LU_PAINT);

    /* generated content in the counters: the tree is built again (a surgery does not keep the counters right) */
    rows[10].ctr = true;
    build(&h, rows, 12, nullptr);
    (void)relayout(&h, "a row with a counter");
    EMB_CHECK_EQ_INT(last_kind(&h), EMBI_LU_FULL);
    done(&h);
}

EMB_TEST(rows_in_another_order_or_fewer_rows_are_taken_and_laid_out_again)
{
    g_page = k_page;
    lh h = make(k_page);
    row_spec rows[12];
    init_rows(rows, 12);
    build(&h, rows, 12, nullptr);
    (void)relayout(&h, "the first rows");
    build(&h, rows, 12, nullptr);
    (void)relayout(&h, "the rows built again");

    uint32_t rev[12];
    for (uint32_t i = 0; i < 12; i++) {
        rev[i] = 11u - i;
    }
    /* each row's elements equal an old row's; the rows whose name is bold in one place and not in the other (the third
     * children) differ in style and are not taken: those of rows 1, 4, 7 and 10 are */
    build(&h, rows, 12, rev);
    EMB_CHECK_EQ_INT(relayout(&h, "the rows in reverse order"), 4);
    EMB_CHECK(!state(&h)->adopt_same);
    EMB_CHECK_EQ_INT(last_kind(&h), EMBI_LU_SURGERY);

    /* in order again, ten rows: rows 1, 4 and 7 have the style they had in reverse order */
    build(&h, rows, 10, nullptr);
    EMB_CHECK_EQ_INT(relayout(&h, "two rows fewer"), 3);
    EMB_CHECK_EQ_INT(last_kind(&h), EMBI_LU_SURGERY);

    build(&h, rows, 12, nullptr);
    EMB_CHECK_EQ_INT(relayout(&h, "two rows more"), 10);
    build(&h, rows, 12, nullptr);
    EMB_CHECK_EQ_INT(relayout(&h, "the rows built again equal"), 12);
    EMB_CHECK_EQ_INT(last_kind(&h), EMBI_LU_PAINT);

    /* the first two rows swapped (their styles stay: neither is a third child): every row is taken, not at its place */
    uint32_t swap[12];
    for (uint32_t i = 0; i < 12; i++) {
        swap[i] = i < 2u ? 1u - i : i;
    }
    build(&h, rows, 12, swap);
    EMB_CHECK_EQ_INT(relayout(&h, "the first two rows swapped"), 12);
    EMB_CHECK(!state(&h)->adopt_same);
    EMB_CHECK_EQ_INT(last_kind(&h), EMBI_LU_SURGERY);

    /* the column of the rows resized in the same update as the rows built again: the column is built again, the rows with
     * it */
    build(&h, rows, 12, nullptr);
    (void)relayout(&h, "the rows in order again");
    embi_element *dock = embi_as_element(by_id(&h, "tree")->base.parent);
    for (int w = 180; w <= 200; w += 20) {
        char st[32];
        SDL_snprintf(st, sizeof st, "width:%dpx", w);
        set_attr(&h, dock, "style", st);
        build(&h, rows, 12, nullptr);
        EMB_CHECK_EQ_INT(relayout(&h, "the column resized"), 0);
        EMB_CHECK_EQ_INT(last_kind(&h), EMBI_LU_SURGERY);
    }
    done(&h);
}

/* Random frames: rows changed, put in, taken out, scrolled, reordered, and the column dragged; each frame's layout equals
 * the full one's, and with the path off the same frames give the same layouts. */
static uint32_t g_rng;

static uint32_t rnd(uint32_t n)
{
    g_rng = g_rng * 1664525u + 1013904223u;
    return (g_rng >> 8) % n;
}

static uint64_t random_frames(uint32_t seed)
{
    g_page = k_page;
    lh h = make(k_page);
    g_rng = seed;
    row_spec rows[24];
    uint32_t n = 16;
    init_rows(rows, 24);
    build(&h, rows, n, nullptr);
    (void)relayout(&h, "the first rows");
    char what[64];
    for (int it = 0; it < 60; it++) {
        uint32_t i = rnd(n);
        uint32_t order[24];
        const uint32_t *ord = nullptr;
        switch (rnd(10)) {
        case 0:
            rows[i].name = rnd(4);
            break;
        case 1:
            rows[i].hi = !rows[i].hi;
            break;
        case 2:
            rows[i].svgw = 10u + rnd(3);
            break;
        case 3:
            rows[i].scroll = !rows[i].scroll;
            break;
        case 4:
            rows[i].ctr = rnd(4) == 0; /* (a frame with a counter builds the tree again) */
            break;
        case 5:
            n = n < 24u && rnd(2) == 0 ? n + 1u : n > 4u ? n - 1u : n;
            break;
        case 6:
            drag(&h, 200 + (int)rnd(80));
            break;
        case 7:
            for (uint32_t k = 0; k < n; k++) {
                order[k] = k;
            }
            for (uint32_t k = n; k > 1u; k--) {
                uint32_t j = rnd(k), t = order[k - 1u];
                order[k - 1u] = order[j];
                order[j] = t;
            }
            ord = order;
            break;
        case 8:
            if (rows[i].scroll && g_rows[i] != nullptr && g_rows[i]->base.last_child != nullptr) {
                embi_element *sc = embi_as_element(g_rows[i]->base.last_child);
                if (sc->box != nullptr && ((const embi_box *)sc->box)->frag != nullptr) {
                    lh_scroll(&h, ((const embi_box *)sc->box)->frag, 0.0f, (float)rnd(20));
                }
            }
            break;
        default:
            break;
        }
        build(&h, rows, n, ord);
        SDL_snprintf(what, sizeof what, "frame %d of seed %u", it, seed);
        (void)relayout(&h, what);
        for (uint32_t k = 0; k < 24u; k++) {
            rows[k].ctr = false;
        }
    }
    uint64_t taken = state(&h)->adopt_total;
    done(&h);
    return taken;
}

EMB_TEST(random_frames_of_rows_built_again_equal_full_layouts)
{
    for (uint32_t seed = 1; seed <= 5; seed++) {
        uint64_t taken = random_frames(seed * 2654435761u);
        printf("  seed %u: %llu rows taken\n", seed, (unsigned long long)taken);
        EMB_CHECK(taken > 200u);
    }
    embi_lay_set_adopt_enabled(false);
    EMB_CHECK_EQ_INT((long long)random_frames(7u), 0);
    embi_lay_set_adopt_enabled(true);
}

/* The rows of a list without counters whose names have generated content, in a tree whose width the drag sets. */
static const char *k_list =
    "<style>:root{--lw:220px} html,body{margin:0} body{font-size:13px} "
    "main{display:flex} #tree{position:relative;overflow:auto;width:var(--lw);flex:none;height:300px} "
    "#spacer{position:relative;height:600px} "
    ".row{position:absolute;left:0;right:0;height:20px;display:flex;gap:3px;align-items:center} .row.hi{height:26px} "
    ".row .n{flex:1;min-width:0} .row .n::after{content:'>'} .row .pc{width:30%;flex:none} "
    ".sc{overflow:auto;height:14px;width:30px;flex:none} .sc i{display:block;height:40px}</style>"
    "<main><div id=tree><div id=spacer></div></div><div>right</div></main>";

static size_t arena_used(const embi_arena *a)
{
    size_t n = 0;
    for (const embi_arena_block *b = a->first; b != nullptr; b = b->next) {
        n += b->used;
    }
    return n;
}

/* The list made again on every frame of a drag, for many frames: each frame moves the splitter (a layout of the rows at the
 * new width) and builds the rows again (they take the old rows back). The new rows' boxes go back to the box arena
 * (embi_lay_box_recycle) and the next build takes its boxes from them, so the arena grows by the copies of the generated
 * texts alone; the grave keeps one entry per style a box still holds (the rows' generated content) and is walked every few
 * frames; nothing builds the tree again. Each layout equals an uncached one. */
EMB_TEST(a_list_built_again_on_every_frame_reuses_its_boxes_and_never_builds_the_tree_again)
{
    g_page = k_list;
    lh h = make(k_list);
    row_spec rows[16];
    init_rows(rows, 16);
    rows[3].hi = true;
    rows[5].scroll = true;
    build(&h, rows, 16, nullptr);
    (void)relayout(&h, "the first rows");
    build(&h, rows, 16, nullptr);
    (void)relayout(&h, "the rows built again");
    const embi_lay_doc *ld = state(&h);
    const uint64_t full0 = ld->n_full, rec0 = ld->boxes_recycled, reu0 = ld->boxes_reused, walks0 = ld->grave_walks,
                   skips0 = ld->grave_skips, place0 = ld->adopt_in_place;
    size_t ba0 = 0;
    uint32_t grave_max = 0;
    char what[64];
    const int frames = 300;
    for (int f = 0; f < frames; f++) {
        drag(&h, 200 + f % 37);
        SDL_snprintf(what, sizeof what, "the move of frame %d", f);
        (void)relayout(&h, what);
        build(&h, rows, 16, nullptr);
        SDL_snprintf(what, sizeof what, "the rows of frame %d", f);
        EMB_CHECK_EQ_INT(relayout(&h, what), 16);
        ld = state(&h);
        if (f == 10) {
            ba0 = arena_used(&ld->ba);
        }
        uint32_t g = embi_style_grave_count(h.style, h.doc);
        grave_max = g > grave_max ? g : grave_max;
    }
    ld = state(&h);
    const size_t ba1 = arena_used(&ld->ba);
    printf("  %d frames: %llu boxes given back, %llu built from them; box arena %zu bytes at frame 10, %zu at the end; "
           "grave up to %u entries, %llu walks and %llu skipped; %llu rows taken at their place\n",
           frames, (unsigned long long)(ld->boxes_recycled - rec0), (unsigned long long)(ld->boxes_reused - reu0), ba0, ba1,
           grave_max, (unsigned long long)(ld->grave_walks - walks0), (unsigned long long)(ld->grave_skips - skips0),
           (unsigned long long)(ld->adopt_in_place - place0));
    EMB_CHECK(ld->n_full == full0);
    EMB_CHECK(ld->boxes_recycled - rec0 >= (uint64_t)frames * 16u * 4u); /* (a row has at least four boxes) */
    /* (the boxes of the last frame's new rows are still on the free lists) */
    EMB_CHECK(ld->boxes_reused - reu0 <= ld->boxes_recycled - rec0 &&
              ld->boxes_recycled - rec0 - (ld->boxes_reused - reu0) <= 16u * 16u);
    /* (the one thing a build leaves in the arena is the copy of a generated text, here a byte per row per frame: the arena
     * grows by that alone) */
    EMB_CHECK(ba1 <= ba0 + (size_t)(frames - 10) * 16u);
    EMB_CHECK_EQ_INT((long long)(ld->adopt_in_place - place0), (long long)frames * 16);
    EMB_CHECK(ld->grave_walks - walks0 > 0u && ld->grave_skips - skips0 > ld->grave_walks - walks0);
    EMB_CHECK(grave_max < 2048u);
    done(&h);
}

EMB_TEST_MAIN()
