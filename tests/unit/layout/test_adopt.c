/*
 * Out-of-flow children that come back (src/layout/adopt.c): a list of absolutely positioned rows built again as new elements
 * on every frame keeps the boxes of the rows that equal the ones they replace, and the layouts the cache holds of them. When
 * every new row takes the old row at its place the update leaves the fragments alone (EMBI_LU_PAINT).
 *
 * Every layout here is compared with an independent reference: the document cloned into a new DOM, resolved by a new style
 * engine and laid out from nothing with the cache off; and the library's own verification runs after each update (counting
 * mode). The counters say what was taken: embi_lay_doc.adopted (the rows the last update took back) and adopt_total, and
 * oof_fast_kids those of them taken without a build (embi_lay_oof_fast: from the recipes of the old rows), which the tests
 * compare with the same frames built and compared box by box (embi_lay_set_oof_fast_enabled).
 */
#include "layout_harness.h"
#include "style/style_int.h"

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
    const char *tail; /* a text after the row's name (nullptr: none) */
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
        char st[64], nm[160], w[16];
        if (r->pad != 0) {
            SDL_snprintf(st, sizeof st, "top:%upx;padding-left:%upx", i * 20u, r->pad);
        } else {
            SDL_snprintf(st, sizeof st, "top:%upx", i * 20u);
        }
        const char *cls = r->ctr ? (r->hi ? "row hi ctr" : "row ctr") : (r->hi ? "row hi" : "row");
        embi_element *row = add_child(h, &sp->base, "div", cls, st, nullptr);
        SDL_snprintf(nm, sizeof nm, "Row %u%s", r->name, r->tail != nullptr ? r->tail : "");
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
        rows[i] = (row_spec){i, 12, false, false, false, 0, 0, nullptr};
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

static uint64_t g_fast_kids; /* the rows the last random_frames took without a build */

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
    g_fast_kids = state(&h)->oof_fast_kids;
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

/* The same random frames with the rows taken without a build (embi_lay_oof_fast) and with every row built and compared box by
 * box: each frame's layout equals the full one's either way, and the same rows are taken. */
EMB_TEST(random_frames_take_the_same_rows_without_a_build_as_with_one)
{
    for (uint32_t seed = 11; seed <= 14; seed++) {
        const uint64_t on = random_frames(seed * 2246822519u);
        const uint64_t fast = g_fast_kids;
        embi_lay_set_oof_fast_enabled(false);
        const uint64_t off = random_frames(seed * 2246822519u);
        EMB_CHECK_EQ_INT((long long)g_fast_kids, 0);
        embi_lay_set_oof_fast_enabled(true);
        printf("  seed %u: %llu rows taken, %llu of them without a build\n", seed, (unsigned long long)on,
               (unsigned long long)fast);
        EMB_CHECK_EQ_INT((long long)on, (long long)off);
        EMB_CHECK(fast > 100u);
    }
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

/* ------------------------------------------------------------------ the grave's table across walks */

/* The page of the walks: the rows of k_list (their generated content is what boxes hold of the grave), and elements beside
 * them whose classes change (their generated boxes take the colour of their element and of the section around them). */
static const char *k_grave =
    "<style>:root{--lw:220px} html,body{margin:0} body{font-size:13px} "
    "main{display:flex} #tree{position:relative;overflow:auto;width:var(--lw);flex:none;height:300px} "
    "#spacer{position:relative;height:900px} "
    ".row{position:absolute;left:0;right:0;height:20px;display:flex;gap:3px;align-items:center} .row.hi{height:26px} "
    ".row .n{flex:1;min-width:0} .row .n::after{content:'>'} .row .pc{width:30%;flex:none} "
    ".sc{overflow:auto;height:14px;width:30px;flex:none} .sc i{display:block;height:40px} "
    "#side{flex:1} .w{color:#123} .w.b{color:#456} .t::before{content:'*'} .t::after{content:'.'} "
    ".t.a{color:red} .t.b{color:blue} .t.c{font-weight:bold}</style>"
    "<main><div id=tree><div id=spacer></div></div><div id=side class=w>"
    "<p id=t0 class=t>zero</p><p id=t1 class=t>one</p><p id=t2 class=t>two</p><p id=t3 class=t>three</p>"
    "<p id=t4 class=t>four</p><p id=t5 class=t>five</p><p id=t6 class=t>six</p><p id=t7 class=t>seven</p>"
    "<span>after</span></div></main>";

/* The test holds one reference on every style it saw (a box's before an update, or the grave's when a walk starts): no
 * address is taken by another style while the test runs, and a style released while a box holds it is still there to be
 * seen, its count down to the test's one. */
static embi_hashmap g_mine;
static const embi_style **g_pre; /* the grave when the last walk started */
static uint32_t g_npre, g_pre_cap, g_hooks;

static void keep_style(const embi_style *s)
{
    if (s != nullptr && embi_hashmap_put(&g_mine, (uint64_t)(uintptr_t)s, 1)) {
        embi_style_ref(s);
    }
}

static void grave_walk_starts(void *user)
{
    lh *h = user;
    g_hooks++;
    uint32_t n = embi_style_grave_count(h->style, h->doc);
    if (n > g_pre_cap) {
        g_pre = SDL_realloc(g_pre, (size_t)n * sizeof *g_pre);
        g_pre_cap = n;
    }
    for (uint32_t i = 0; i < n; i++) {
        g_pre[i] = embi_style_grave_at(h->style, h->doc, i);
        keep_style(g_pre[i]);
    }
    g_npre = n;
}

/* Calls fn on b, its siblings after it and everything below them, as the walk visits them (no children of a text box). */
static void each_box(const embi_box *b, void (*fn)(const embi_box *b, void *u), void *u)
{
    for (; b != nullptr; b = b->next) {
        fn(b, u);
        each_box(embi_box_is_text(b) ? nullptr : b->first, fn, u);
    }
}

static void keep_box_style(const embi_box *b, void *u)
{
    (void)u;
    keep_style(b->style);
}

/* The styles the walk looks up: a box's whose element does not hold it (a generated or anonymous box, or a box whose element
 * has another style now). */
static void note_held(const embi_box *b, void *u)
{
    if (b->style != nullptr && (b->pe != 0 || b->el == nullptr || b->el->style != b->style)) {
        (void)embi_hashmap_put(u, (uint64_t)(uintptr_t)b->style, 1);
    }
}

typedef struct grave_check {
    uint32_t bad;           /* boxes whose style only the test holds, and walks whose grave is not the expected one */
    char first[160];        /* what the first of them was */
    uint32_t walks, kept, released;
    uint32_t held_then_released; /* styles a walk kept that a later walk released */
    uint32_t back, back_held;    /* styles a walk released that came back to the grave in a later walk (and were kept) */
    uint32_t grew, shrank;       /* walks whose table was larger, or smaller, than the last walk's */
    uint32_t after_full;         /* walks after a full build whose table was the one of the walks before it */
    uint32_t wrapped;            /* walks that made the table again because the stamps ran out */
    uint32_t last_cap, last_gen;
    uint64_t last_full;
    embi_hashmap last_kept, ever_released;
} grave_check;

static void flag(grave_check *gc, const char *what, const char *why)
{
    if (gc->bad++ == 0) {
        SDL_snprintf(gc->first, sizeof gc->first, "after %s: %s", what, why);
    }
}

static void count_box(const embi_box *b, void *u)
{
    grave_check *gc = u;
    const embi_style *s = b->style;
    if (s == nullptr) {
        return;
    }
    uint64_t v = 0;
    uint32_t mine = embi_hashmap_get(&g_mine, (uint64_t)(uintptr_t)s, &v) ? 1u : 0u;
    if (s->refs <= mine) {
        gc->bad++; /* (a style a box holds that nothing but the test does: the walk released it) */
        if (gc->bad == 1u) {
            SDL_snprintf(gc->first, sizeof gc->first, "a box holds a released style");
        }
    }
}

/* After an update: every style a box holds is held by something besides the test; and when the update walked, the grave is
 * what a walk with a table of its own leaves: the first entry of each style of the grave before it that a box holds, in
 * their order. */
static void check_grave(lh *h, grave_check *gc, uint64_t walks0, uint32_t hooks0, const char *what)
{
    const embi_lay_doc *ld = state(h);
    each_box(ld->root_box, count_box, gc);
    const uint64_t walked = ld->grave_walks - walks0;
    if (walked != (uint64_t)(g_hooks - hooks0) || walked > 1u) {
        flag(gc, what, "the walks and the calls at their start differ");
        return;
    }
    if (walked == 0u) {
        return;
    }
    gc->walks++;
    embi_hashmap held, seen;
    embi_hashmap_init(&held);
    embi_hashmap_init(&seen);
    each_box(ld->root_box, note_held, &held);
    const uint32_t n = embi_style_grave_count(h->style, h->doc);
    uint32_t k = 0;
    uint64_t v = 0;
    for (uint32_t i = 0; i < g_npre; i++) {
        const uint64_t key = (uint64_t)(uintptr_t)g_pre[i];
        if (embi_hashmap_get(&gc->ever_released, key, &v)) {
            gc->back++;
        }
        if (embi_hashmap_get(&held, key, &v) && embi_hashmap_put(&seen, key, 1)) {
            if (k >= n || embi_style_grave_at(h->style, h->doc, k) != g_pre[i]) {
                flag(gc, what, "a style a box holds left the grave, or the grave is out of order");
            }
            k++;
        }
    }
    if (k != n) {
        flag(gc, what, "the grave keeps a style no box holds, or one twice");
    }
    gc->kept += n;
    gc->released += g_npre - n;
    for (uint32_t i = 0; i < g_npre; i++) {
        const uint64_t key = (uint64_t)(uintptr_t)g_pre[i];
        if (embi_hashmap_get(&seen, key, &v)) {
            if (embi_hashmap_get(&gc->ever_released, key, &v)) {
                gc->back_held++;
            }
        } else {
            if (embi_hashmap_get(&gc->last_kept, key, &v)) {
                gc->held_then_released++;
            }
            (void)embi_hashmap_put(&gc->ever_released, key, 1);
        }
    }
    embi_hashmap_clear(&gc->last_kept);
    for (uint32_t i = 0; i < n; i++) {
        (void)embi_hashmap_put(&gc->last_kept, (uint64_t)(uintptr_t)embi_style_grave_at(h->style, h->doc, i), 1);
    }
    if (gc->last_cap != 0u) {
        gc->grew += ld->grave_cap > gc->last_cap ? 1u : 0u;
        gc->shrank += ld->grave_cap < gc->last_cap ? 1u : 0u;
        gc->after_full += ld->n_full != gc->last_full && ld->grave_cap == gc->last_cap && ld->grave_gen > 1u ? 1u : 0u;
        gc->wrapped += gc->last_gen == UINT32_MAX && ld->grave_gen == 1u && ld->grave_cap == gc->last_cap ? 1u : 0u;
    }
    gc->last_cap = ld->grave_cap;
    gc->last_gen = ld->grave_gen;
    gc->last_full = ld->n_full;
    embi_hashmap_free(&held);
    embi_hashmap_free(&seen);
}

/* The table of the walks stays with the document from one walk to the next, its slots stamped with the walk that filled
 * them. Over many updates that each walk (a slack of one), with rows built again (their generated boxes hold the old rows'
 * styles while the rows are taken back, and let them go when the rows are built new), rows put in and taken out (the grave
 * grows past the table and shrinks below it), classes going back and forth (the same styles come back to the grave), full
 * builds (the grave is emptied, the table kept) and the stamps running out, then many walks of a few new styles at a table
 * size that stays (every slot ends up with a key of an earlier walk; a lookup that took such a slot for a full one would
 * never end): after each update every style a box holds is alive, and each walk leaves the grave a walk with a table of its
 * own would. */
EMB_TEST(the_grave_table_kept_across_walks_releases_only_the_styles_no_box_holds)
{
    g_page = k_grave;
    lh h = make(k_grave);
    embi_hashmap_init(&g_mine);
    g_npre = 0;
    g_hooks = 0;
    grave_check gc;
    SDL_memset(&gc, 0, sizeof gc);
    embi_hashmap_init(&gc.last_kept);
    embi_hashmap_init(&gc.ever_released);
    embi_lay_set_grave_test(1, grave_walk_starts, &h);
    g_rng = 7u;
    row_spec rows[32];
    init_rows(rows, 32);
    uint32_t nrows = 12;
    build(&h, rows, nrows, nullptr);
    (void)embi_layout_document(h.eng, h.doc);
    build(&h, rows, nrows, nullptr);
    (void)embi_layout_document(h.eng, h.doc);
    static const char *const k_cls[4] = {"t", "t a", "t b", "t a c"};
    uint32_t tcls[8] = {0};
    bool wide = false;
    char what[64];
    const int frames = 600;
    for (int f = 0; f < frames; f++) {
        embi_lay_doc *ld = state(&h);
        each_box(ld->root_box, keep_box_style, nullptr);
        switch (rnd(12)) {
        case 0:
            nrows = 2u + rnd(31); /* (the grave grows past the table or shrinks below it) */
            build(&h, rows, nrows, nullptr);
            break;
        case 1: {
            /* (that row is built new: its old boxes go, and the styles they held) */
            uint32_t r = rnd(nrows);
            rows[r].hi = !rows[r].hi;
            build(&h, rows, nrows, nullptr);
            break;
        }
        case 2: {
            uint32_t r = rnd(nrows);
            rows[r].scroll = !rows[r].scroll;
            build(&h, rows, nrows, nullptr);
            break;
        }
        case 3:
        case 4: {
            uint32_t k = 1u + rnd(8);
            for (uint32_t i = 0; i < k; i++) {
                uint32_t t = rnd(8);
                char id[8];
                SDL_snprintf(id, sizeof id, "t%u", t);
                tcls[t] = (tcls[t] + 1u + rnd(3)) % 4u;
                set_attr(&h, by_id(&h, id), "class", k_cls[tcls[t]]);
            }
            break;
        }
        case 5:
            wide = !wide;
            set_attr(&h, by_id(&h, "side"), "class", wide ? "w b" : "w");
            break;
        case 6:
            drag(&h, 150 + (int)rnd(120));
            break;
        case 7:
            drag(&h, 150 + (int)rnd(120));
            build(&h, rows, nrows, nullptr);
            break;
        case 8:
            if (rnd(4) == 0) {
                ld->force_full = true; /* (the grave is emptied; the table stays for the next walk) */
            }
            build(&h, rows, nrows, nullptr);
            break;
        default:
            build(&h, rows, nrows, nullptr); /* (the rows are taken back: their generated boxes hold the old styles) */
            break;
        }
        if (f >= frames / 2 && f < frames / 2 + 60 && f % 2 == 0) {
            /* (this walk stamps its slots with the last stamp there is, and the walk after it makes the table again) */
            ld->grave_gen = UINT32_MAX - 1u;
        }
        const uint64_t walks0 = ld->grave_walks;
        const uint32_t hooks0 = g_hooks;
        (void)embi_layout_document(h.eng, h.doc);
        SDL_snprintf(what, sizeof what, "frame %d", f);
        check_grave(&h, &gc, walks0, hooks0, what);
        if (f % 50 == 49) {
            EMB_CHECK(matches_uncached(&h, k_grave, what));
        }
    }
    /* Walks of a few new styles each (an element's colour, and its generated boxes'), at a table size that stays: the slots
     * of the earlier walks keep their keys, and every slot has had one long before the end. */
    const uint32_t walks_mid = gc.walks;
    uint32_t cap = 0, same_cap = 0;
    for (int f = 0; f < 120; f++) {
        each_box(state(&h)->root_box, keep_box_style, nullptr);
        char st[48];
        SDL_snprintf(st, sizeof st, "color:rgb(%d,%d,0)", f, 255 - f);
        set_attr(&h, by_id(&h, f % 2 != 0 ? "t1" : "t0"), "style", st);
        const uint64_t walks0 = state(&h)->grave_walks;
        const uint32_t hooks0 = g_hooks;
        (void)embi_layout_document(h.eng, h.doc);
        SDL_snprintf(what, sizeof what, "the colour of frame %d", f);
        check_grave(&h, &gc, walks0, hooks0, what);
        same_cap += state(&h)->grave_cap == cap ? 1u : 0u;
        cap = state(&h)->grave_cap;
    }
    EMB_CHECK(matches_uncached(&h, k_grave, "the colours"));
    printf("  %u walks of new colours, %u of them at the table size of the walk before\n", gc.walks - walks_mid, same_cap);
    EMB_CHECK(gc.walks - walks_mid >= 100u && same_cap >= 100u);
    printf("  %u walks: %u entries kept, %u released; %u styles kept by a walk and released by a later one, %u released "
           "that came back to the grave (%u of them kept); the table larger %u times, smaller %u times, kept across a full "
           "build %u times, made again for its stamps %u times; %u styles held by the test\n",
           gc.walks, gc.kept, gc.released, gc.held_then_released, gc.back, gc.back_held, gc.grew, gc.shrank, gc.after_full,
           gc.wrapped, embi_hashmap_len(&g_mine));
    if (gc.bad != 0u) {
        printf("  %u failures, the first %s\n", gc.bad, gc.first);
    }
    EMB_CHECK_EQ_INT(gc.bad, 0);
    EMB_CHECK(gc.walks >= 300u && gc.kept > 0u && gc.released > 0u && gc.held_then_released > 0u);
    EMB_CHECK(gc.back > 0u && gc.grew > 0u && gc.shrank > 0u && gc.after_full > 0u && gc.wrapped > 0u);
    embi_lay_set_grave_test(0, nullptr, nullptr);
    embi_hashmap_iter it = embi_hashmap_iter_begin(&g_mine);
    uint64_t key = 0, val = 0;
    while (embi_hashmap_iter_next(&it, &key, &val)) {
        embi_style_unref(h.style, (const embi_style *)(uintptr_t)key);
    }
    embi_hashmap_free(&g_mine);
    embi_hashmap_free(&gc.last_kept);
    embi_hashmap_free(&gc.ever_released);
    SDL_free(g_pre);
    g_pre = nullptr;
    g_pre_cap = 0;
    done(&h);
}

/* ------------------------------------------------------------------ rows taken without a build */

/* The page of k_page with rules that change what the build of a row gives while its DOM stays: a child left out by its
 * style, and generated content. */
static const char *k_fast =
    "<style>:root{--lw:220px} html,body{margin:0} body{font-size:13px} "
    "main{display:grid;grid-template-columns:var(--lw) minmax(0,1fr);height:400px} "
    ".dock{display:flex;flex-direction:column;min-height:0} .tabs{display:flex;gap:4px} .tabs .sp{flex:1} "
    "#tree{position:relative;overflow:auto;flex:1;min-height:0} #spacer{position:relative;height:600px} "
    ".row{position:absolute;left:0;right:0;height:20px;display:flex;gap:3px;align-items:center} "
    ".row .n{flex:1;min-width:0;overflow:hidden;white-space:nowrap} .row .pc{width:30%;flex:none} "
    ".row.hi{height:26px} .row:nth-child(3n) .n{font-weight:bold} .wide .row .n{letter-spacing:1px} "
    ".sc{overflow:auto;height:14px;width:30px;flex:none} "
    ".sc i{display:block;height:40px} .tb{flex:none;border-spacing:0} .tb td{padding:0 2px} "
    ".ctr{counter-increment:c} .ctr::before{content:counter(c)} "
    ".nopc .row .pc{display:none} .ps .row .n::after{content:'>'}</style>"
    "<main><section class=dock><div class=tabs><span>Tree</span><span class=sp></span><span>+</span></div>"
    "<div id=tree><div id=spacer></div></div></section><section class=dock>right</section></main>";

static bool node_under(const embi_node *n, const embi_node *top)
{
    for (; n != nullptr; n = n->parent) {
        if (n == top) {
            return true;
        }
    }
    return false;
}

/* Whether p points into a text node of top's subtree. */
static bool text_under(const embi_node *top, const char *p)
{
    for (const embi_node *x = top; x != nullptr; x = embi_next_in_tree(top, x)) {
        if (x->type == EMBI_NODE_TEXT) {
            const embi_dstr d = ((const embi_chardata *)x)->data;
            if (!d.wide && d.len > 0 && p >= (const char *)d.ptr && p < (const char *)d.ptr + d.len) {
                return true;
            }
        }
    }
    return false;
}

/* Counts the boxes of b's subtree whose element is outside the row (bad) and the text boxes whose bytes are the row's own
 * text (own). */
static void row_boxes(const embi_box *b, const embi_element *row, uint32_t *bad, uint32_t *own)
{
    for (; b != nullptr; b = b->next) {
        if (b->el != nullptr && !node_under(&b->el->base, &row->base)) {
            (*bad)++;
        }
        if (embi_box_is_text(b)) {
            *own += b->text != nullptr && text_under(&row->base, b->text) ? 1u : 0u;
        } else {
            row_boxes(b->first, row, bad, own);
        }
    }
}

/* Every row of the last build holds its boxes: they point to its elements, and its text boxes into its texts. */
static bool rows_hold_their_boxes(uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) {
        const embi_box *b = (const embi_box *)g_rows[i]->box;
        uint32_t bad = 0, own = 0;
        if (b == nullptr || b->el != g_rows[i]) {
            return false;
        }
        row_boxes(b->first, g_rows[i], &bad, &own);
        if (bad != 0 || own == 0) {
            printf("  row %u: %u boxes of other elements, %u text boxes of its texts\n", i, bad, own);
            return false;
        }
    }
    return true;
}

static uint64_t fast_now(lh *h)
{
    return state(h)->oof_fast_kids;
}

/* Builds the rows again and lays them out; checks the layout and the rows taken without a build (fast of them). */
static void frame(lh *h, const row_spec *rows, uint32_t n, const uint32_t *order, const char *what, uint32_t fast)
{
    const uint64_t f0 = fast_now(h);
    build(h, rows, n, order);
    (void)relayout(h, what);
    if (fast_now(h) - f0 != fast) {
        printf("  %s: %llu rows taken without a build, %u expected\n", what, (unsigned long long)(fast_now(h) - f0), fast);
        EMB_CHECK(false);
    }
}

/* Builds the rows again until they are all taken without a build, in at most three frames (rows a build of their host's
 * parent made have no digest; those the next frame builds get one and their recipes); gives the frames it took (0: never). */
static int until_fast(lh *h, const row_spec *rows, uint32_t n, const char *what)
{
    for (int f = 1; f <= 3; f++) {
        const uint64_t f0 = fast_now(h);
        build(h, rows, n, nullptr);
        (void)relayout(h, what);
        if (fast_now(h) - f0 == n) {
            return f;
        }
    }
    printf("  %s: the rows are not taken without a build\n", what);
    return 0;
}

EMB_TEST(rows_built_again_equal_are_taken_without_a_build)
{
    g_page = k_fast;
    lh h = make(k_fast);
    row_spec rows[12];
    init_rows(rows, 12);
    rows[4].hi = true;
    rows[5].pad = 4;
    rows[8].scroll = true;
    frame(&h, rows, 12, nullptr, "the first rows", 0);
    frame(&h, rows, 12, nullptr, "the rows built again", 0);
    /* (the rows the update took by building them got their recipes) */
    frame(&h, rows, 12, nullptr, "the rows built again equal", 12);
    const embi_lay_doc *ld = state(&h);
    const uint64_t hosts0 = ld->oof_fast, total0 = ld->adopt_total;
    for (int k = 0; k < 4; k++) {
        frame(&h, rows, 12, nullptr, "the rows built again equal", 12);
        EMB_CHECK_EQ_INT(state(&h)->adopted, 12);
        EMB_CHECK(state(&h)->adopt_same);
        EMB_CHECK_EQ_INT(last_kind(&h), EMBI_LU_PAINT);
        EMB_CHECK(rows_hold_their_boxes(12));
    }
    ld = state(&h);
    EMB_CHECK_EQ_INT((long long)(ld->oof_fast - hosts0), 4);
    EMB_CHECK_EQ_INT((long long)(ld->adopt_total - total0), 48);
    printf("  %u recipes, %zu bytes\n", embi_hashmap_len(&ld->adopt_rc), ld->adopt_rc_bytes);
    EMB_CHECK(embi_hashmap_len(&ld->adopt_rc) == 12u && ld->adopt_rc_bytes > 0u);
    /* the same frame with the path off: the rows are built and compared, and the same are taken */
    embi_lay_set_oof_fast_enabled(false);
    frame(&h, rows, 12, nullptr, "the rows built again with the path off", 0);
    EMB_CHECK_EQ_INT(state(&h)->adopted, 12);
    EMB_CHECK_EQ_INT(last_kind(&h), EMBI_LU_PAINT);
    embi_lay_set_oof_fast_enabled(true);
    frame(&h, rows, 12, nullptr, "the rows built again with the path on", 12);
    /* rows in another order are taken from their digests (not at their place); the update lays them out */
    uint32_t swap[12];
    for (uint32_t i = 0; i < 12; i++) {
        swap[i] = i < 2u ? 1u - i : i;
    }
    frame(&h, rows, 12, swap, "the first two rows swapped", 12);
    EMB_CHECK(!state(&h)->adopt_same);
    EMB_CHECK_EQ_INT(last_kind(&h), EMBI_LU_SURGERY);
    EMB_CHECK(rows_hold_their_boxes(12));
    /* fewer rows: the ones left end with what the cache holds of them */
    frame(&h, rows, 12, nullptr, "the rows in order", 12);
    frame(&h, rows, 9, nullptr, "three rows fewer", 9);
    EMB_CHECK(rows_hold_their_boxes(9));
    EMB_CHECK_EQ_INT(embi_hashmap_len(&state(&h)->adopt_rc), 9);
    done(&h);
}

/* What the build reads besides the DOM of the rows changes (their styles through an ancestor, a child left out or brought
 * back by its style, a pseudo-element, a text beside the rows, the size and place of the host): the rows are built (and
 * taken or not by comparing their boxes), and the layout equals the full one. */
EMB_TEST(rows_are_built_when_what_their_build_reads_changed)
{
    g_page = k_fast;
    lh h = make(k_fast);
    row_spec rows[12];
    init_rows(rows, 12);
    embi_element *tree = by_id(&h, "tree");
    frame(&h, rows, 12, nullptr, "the first rows", 0);
    frame(&h, rows, 12, nullptr, "the rows built again", 0);
    frame(&h, rows, 12, nullptr, "the rows built again equal", 12);

    /* a style of a row's element changes through an ancestor's class (an inherited value of the name) */
    set_attr(&h, tree, "class", "wide");
    frame(&h, rows, 12, nullptr, "an ancestor's class changed", 0);
    EMB_CHECK_EQ_INT(state(&h)->adopted, 0);
    frame(&h, rows, 12, nullptr, "equal rows under the class", 12);
    /* an inherited value of the host changes: the host is not what it was */
    set_attr(&h, tree, "style", "font-size:15px");
    frame(&h, rows, 12, nullptr, "an inherited value of the host's parent changed", 0);
    EMB_CHECK(until_fast(&h, rows, 12, "equal rows under the new size") != 0);
    EMB_CHECK(embi_el_remove_attribute(tree, S("style")));
    frame(&h, rows, 12, nullptr, "the size back", 0);
    EMB_CHECK(until_fast(&h, rows, 12, "equal rows under the size") != 0);

    /* a child of each row left out by its style, then brought back */
    set_attr(&h, tree, "class", "nopc");
    frame(&h, rows, 12, nullptr, "the percentage children left out", 0);
    frame(&h, rows, 12, nullptr, "equal rows without them", 12);
    EMB_CHECK(rows_hold_their_boxes(12));
    set_attr(&h, tree, "class", "");
    frame(&h, rows, 12, nullptr, "the percentage children back", 0);
    frame(&h, rows, 12, nullptr, "equal rows with them", 12);

    /* generated content after the names: none is taken without a build while it is there (the build makes its boxes) */
    set_attr(&h, tree, "class", "ps");
    frame(&h, rows, 12, nullptr, "generated content after the names", 0);
    frame(&h, rows, 12, nullptr, "equal rows with generated content", 0);
    EMB_CHECK_EQ_INT(state(&h)->adopted, 12);
    set_attr(&h, tree, "class", "");
    frame(&h, rows, 12, nullptr, "the generated content gone", 0);
    frame(&h, rows, 12, nullptr, "equal rows again", 12);

    /* a text beside the rows in the host */
    embi_element *sp = by_id(&h, "spacer");
    build(&h, rows, 12, nullptr);
    EMB_CHECK(embi_append_child(&sp->base, &embi_new_text(h.doc, embi_dstr_from_utf8(h.doc->slab, S("text")))->base) ==
              EMBI_DOM_OK);
    const uint64_t f0 = fast_now(&h);
    (void)relayout(&h, "a text in the host");
    EMB_CHECK(fast_now(&h) == f0);
    frame(&h, rows, 12, nullptr, "the text gone", 0);
    EMB_CHECK(until_fast(&h, rows, 12, "equal rows without the text") != 0);

    /* the host's own style changes in the frame of the rows (its box is not what it was) */
    set_attr(&h, sp, "style", "height:700px");
    frame(&h, rows, 12, nullptr, "the host's height changed", 0);
    EMB_CHECK(until_fast(&h, rows, 12, "equal rows in the taller host") != 0);

    /* a sibling before the host moves it, and another item of the column's container changes, in the frame of the rows */
    embi_element *bar = nullptr;
    EMB_REQUIRE(embi_dom_create_element(h.doc, S("div"), &bar) == EMBI_DOM_OK);
    set_attr(&h, bar, "style", "height:7px");
    EMB_CHECK(embi_pre_insert(&tree->base, &bar->base, &sp->base) == EMBI_DOM_OK);
    (void)add_child(&h, tree->base.parent->first_child, "span", nullptr, nullptr, "new tab");
    build(&h, rows, 12, nullptr);
    (void)relayout(&h, "a sibling before the host and a new tab");
    EMB_CHECK(until_fast(&h, rows, 12, "equal rows below the sibling") != 0);

    /* the column resized in place, then the rows built again: taken without a build, laid out at the new width */
    embi_element *dock = embi_as_element(tree->base.parent);
    for (int w = 150; w <= 190; w += 20) {
        char st[32];
        SDL_snprintf(st, sizeof st, "width:%dpx", w);
        set_attr(&h, dock, "style", st);
        (void)relayout(&h, "the column resized");
        frame(&h, rows, 12, nullptr, "equal rows after a resize", 12);
        EMB_CHECK_EQ_INT(last_kind(&h), EMBI_LU_PAINT);
    }
    /* a drag in the frame of the rows: the grid builds the column again, the rows with it */
    drag(&h, 240);
    frame(&h, rows, 12, nullptr, "a drag", 0);
    frame(&h, rows, 12, nullptr, "equal rows after the drag", 0);
    frame(&h, rows, 12, nullptr, "equal rows after the drag", 12);
    done(&h);
}

/* Rows in the counters (an element after them shows the count): none is taken without a build while they are, and the
 * layout equals the full one's as rows come and go. */
EMB_TEST(rows_in_the_counters_are_not_taken_without_a_build)
{
    static const char *page =
        "<style>html,body{margin:0} body{font-size:13px} #tree{position:relative;width:240px;height:300px;overflow:auto} "
        "#spacer{position:relative;height:600px} "
        ".row{position:absolute;left:0;right:0;height:20px;display:flex;gap:3px;align-items:center} "
        ".row .pc{width:30%;flex:none} .cnt .row{counter-increment:c} #tail::before{content:counter(c)}</style>"
        "<div id=tree><div id=spacer></div><p id=tail>rows</p></div>";
    g_page = page;
    lh h = make(page);
    row_spec rows[12];
    init_rows(rows, 12);
    for (int f = 0; f < 3; f++) {
        build(&h, rows, 12, nullptr);
        (void)relayout(&h, "rows outside the counters");
    }
    set_attr(&h, by_id(&h, "tree"), "class", "cnt");
    const uint64_t f0 = fast_now(&h);
    for (int f = 0; f < 3; f++) {
        build(&h, rows, 12, nullptr);
        (void)relayout(&h, "rows in the counters");
    }
    build(&h, rows, 9, nullptr);
    (void)relayout(&h, "fewer rows in the counters");
    build(&h, rows, 12, nullptr);
    (void)relayout(&h, "more rows in the counters");
    EMB_CHECK(fast_now(&h) == f0);
    done(&h);
}

/* ------------------------------------------------------------------ a font that arrives late */

static bool g_font_ready;
static embi_style_engine *g_font_eng;

/* Serves Ahem (1em advances) for every @font-face source once g_font_ready, and says it has not arrived before. */
static bool load_late(void *user, embi_str base, embi_str url, uint8_t **data, size_t *len)
{
    (void)user;
    (void)base;
    (void)url;
    if (!g_font_ready) {
        embi_style_font_defer(g_font_eng);
        return false;
    }
    size_t n = 0;
    void *buf = SDL_LoadFile(EMBER_SOURCE_DIR "/tests/wpt/fonts/Ahem.ttf", &n);
    if (buf == nullptr) {
        return false;
    }
    *data = buf;
    *len = n;
    return true;
}

/* The layout equals the one a full build gives with the cache off. */
static bool matches_full(lh *h, const char *what)
{
    embi_sb a = {0}, b = {0};
    embi_layout_dump(h->eng, h->doc, &a);
    const bool was = embi_lay_cache_enabled();
    embi_lay_set_cache_enabled(false);
    state(h)->force_full = true;
    (void)embi_layout_document(h->eng, h->doc);
    embi_lay_set_cache_enabled(was);
    embi_layout_dump(h->eng, h->doc, &b);
    const bool same = a.len == b.len && memcmp(a.data, b.data, a.len) == 0;
    if (!same) {
        printf("  after %s the layout differs from a full one\n", what);
    }
    embi_sb_free(&a);
    embi_sb_free(&b);
    return same;
}

/* The rows' font arrives after they were taken without a build for a few frames: the embedder flushes the text of the
 * layout (embi_layout_flush_text, a full build) in the frame it arrives in, and the frames after it take the rows the build
 * made, laid out with the font. */
static void late_font(void)
{
    static const char *page =
        "<style>@font-face{font-family:late;src:url(late.ttf)} html,body{margin:0} body{font-size:13px} "
        "#tree{position:relative;width:240px;height:300px;overflow:auto} #spacer{position:relative;height:600px} "
        ".row{position:absolute;left:0;right:0;height:20px;display:flex;gap:3px;align-items:center} "
        ".row .n{font-family:late,monospace} .row .pc{width:30%;flex:none}</style>"
        "<div id=tree><div id=spacer></div></div>";
    embi_incr_set_verify(2);
    g_fail0 = embi_incr_verify_failures();
    g_font_ready = false;
    lh h;
    memset(&h, 0, sizeof h);
    h.text = embi_tshim_create();
    embi_style_callbacks cb = {nullptr, load_late};
    h.style = embi_style_engine_create(embi_tshim_fonts(h.text), nullptr, &cb);
    g_font_eng = h.style;
    h.doc = embi_document_new(true);
    embi_html_parser *p = embi_html_parser_new(h.doc, nullptr);
    embi_html_parser_write(p, page, strlen(page));
    embi_html_parser_end(p);
    embi_html_parser_destroy(p);
    char *all = lh_join_styles(page, strlen(page), "");
    embi_css_hooks hooks = {nullptr, embi_prop_decl_ok, nullptr};
    embi_css_parse_opts opts = {nullptr, &hooks, EMBI_STR("")};
    h.sheet = embi_css_sheet_parse((embi_str){all, (uint32_t)strlen(all)}, &opts);
    SDL_free(all);
    embi_css_sheet *sheets[1] = {h.sheet};
    embi_document_set_author_sheets(h.style, h.doc, sheets, 1);
    embi_style_resolve_document(h.style, h.doc);
    h.eng = embi_layout_engine_create(h.text, h.style, nullptr);
    (void)embi_layout_document(h.eng, h.doc);

    row_spec rows[10];
    init_rows(rows, 10);
    for (int f = 0; f < 4; f++) {
        build(&h, rows, 10, nullptr);
        (void)embi_layout_document(h.eng, h.doc);
    }
    EMB_CHECK(state(&h)->oof_fast_kids >= 10u);
    const embi_box *n0 = (const embi_box *)embi_as_element(g_rows[0]->base.first_child)->box;
    EMB_REQUIRE(n0 != nullptr && n0->frag != nullptr);
    const float w0 = n0->frag->w;
    /* the font arrives: the sheets register their faces again (the document is restyled), in the frame of the rows */
    g_font_ready = true;
    embi_document_set_author_sheets(h.style, h.doc, sheets, 1);
    embi_layout_flush_text(h.eng, h.doc);
    embi_style_resolve_document(h.style, h.doc);
    build(&h, rows, 10, nullptr);
    (void)embi_layout_document(h.eng, h.doc);
    const embi_box *n1 = (const embi_box *)embi_as_element(g_rows[0]->base.first_child)->box;
    EMB_REQUIRE(n1 != nullptr && n1->frag != nullptr);
    printf("  the first name %.1fpx wide before the font, %.1fpx after\n", (double)w0, (double)n1->frag->w);
    EMB_CHECK(n1->frag->w != w0);
    const uint64_t f0 = state(&h)->oof_fast_kids;
    for (int f = 0; f < 3; f++) {
        build(&h, rows, 10, nullptr);
        (void)embi_layout_document(h.eng, h.doc);
    }
    EMB_CHECK(state(&h)->oof_fast_kids > f0);
    EMB_CHECK(matches_full(&h, "the font arrived"));
    done(&h);
}

EMB_TEST(rows_taken_without_a_build_are_laid_out_with_a_font_that_arrives_late)
{
    late_font();
}

/* Rows of long names (their texts go into the digest by two lanes of words): a row whose name differs in one letter far into
 * it, in a word of either lane, is built and laid out, not taken; the others are taken; the layout equals the full one. */
EMB_TEST(a_row_whose_long_name_differs_in_one_letter_is_built)
{
    g_page = k_fast;
    lh h = make(k_fast);
    row_spec rows[8];
    init_rows(rows, 8);
    char base[96], far1[96], far2[96];
    SDL_memset(base, 'i', 80);
    base[0] = ' ';
    base[80] = 0;
    SDL_memcpy(far1, base, sizeof base);
    SDL_memcpy(far2, base, sizeof base);
    far1[56] = 'W'; /* (two letters eight bytes apart: one is in a word of each lane) */
    far2[64] = 'W';
    for (uint32_t i = 0; i < 8; i++) {
        rows[i].tail = base;
    }
    EMB_CHECK(until_fast(&h, rows, 8, "long names") > 0);
    const char *changed[2] = {far1, far2};
    for (int k = 0; k < 2; k++) {
        rows[3].tail = changed[k];
        const uint64_t f0 = fast_now(&h);
        build(&h, rows, 8, nullptr);
        (void)relayout(&h, k == 0 ? "a letter far into a long name" : "a letter eight further into it");
        EMB_CHECK(fast_now(&h) - f0 < 8u); /* (the row whose name changed is not taken without a build) */
        rows[3].tail = base;
        EMB_CHECK(until_fast(&h, rows, 8, "the long name back") > 0);
    }
    done(&h);
}

/* Names of 32, 33 and 47 bytes ("Row 3" and a tail): two steps of the lanes and nothing after them, one byte, or a word and
 * seven bytes. A letter changed in a word of either lane, in the word after the lanes or in the last bytes builds the row
 * (it is not taken), the rows back to the names they had are taken again, and every layout equals the full one. */
EMB_TEST(names_at_the_ends_of_the_lanes_that_differ_in_one_letter_are_built)
{
    g_page = k_fast;
    lh h = make(k_fast);
    row_spec rows[8];
    init_rows(rows, 8);
    static const uint32_t lens[3] = {32u, 33u, 47u};
    static const uint32_t at[] = {5u, 7u, 8u, 15u, 16u, 23u, 24u, 31u, 32u, 39u, 40u, 46u};
    char base[64], one[64], what[64];
    for (int l = 0; l < 3; l++) {
        const uint32_t n = lens[l] - 5u; /* (the tail after "Row 3") */
        SDL_memset(base, 'i', n);
        base[n] = 0;
        for (uint32_t i = 0; i < 8; i++) {
            rows[i].tail = base;
        }
        EMB_CHECK(until_fast(&h, rows, 8, "names at the end of the lanes") > 0);
        for (uint32_t k = 0; k < sizeof at / sizeof at[0]; k++) {
            if (at[k] >= lens[l]) {
                continue;
            }
            SDL_memcpy(one, base, n + 1u);
            one[at[k] - 5u] = 'W';
            rows[3].tail = one;
            const uint64_t f0 = fast_now(&h);
            build(&h, rows, 8, nullptr);
            SDL_snprintf(what, sizeof what, "a %u-byte name changed at byte %u", lens[l], at[k]);
            (void)relayout(&h, what);
            EMB_CHECK(fast_now(&h) - f0 < 8u); /* (the row whose name changed is not taken without a build) */
            rows[3].tail = base;
            EMB_CHECK(until_fast(&h, rows, 8, "the name back") > 0);
        }
    }
    done(&h);
}

EMB_TEST_MAIN()
