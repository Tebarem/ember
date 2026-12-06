/*
 * The layout cache across layout runs (src/layout/lcache.c): while the box tree is kept, an entry made by an earlier run
 * gives its result back to a later one. The final pass of a run (position.c) moves relatively positioned fragments, appends
 * the absolutely positioned boxes to their containing blocks and grows the overflow above them, in place: the cache puts
 * those fragments back as the layout left them before the next run reads an entry, and keeps the out-of-flow records an
 * entry made, so a panel holding positioned boxes is given back as a whole by the next drag of a splitter. The absolutely
 * positioned boxes are laid out with the cache as well, so a list of absolutely positioned rows costs the rows that changed.
 *
 * Every layout here is compared with an independent reference: the document cloned into a new DOM, resolved by a new style
 * engine and laid out from nothing with the cache off. The library's own verification (a scratch build without the cache
 * after each update, fragment by fragment) runs as well. The counters say what was laid out: the fragments a run allocated
 * (embi_layout_boxes_laid_out) and the boxes given back from an earlier run (embi_layout_prof.reused_xrun).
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

static embi_element *add_child(lh *h, embi_element *host, const char *tag, const char *cls, const char *style,
                               const char *text)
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
    EMB_CHECK(embi_append_child(&host->base, &ne->base) == EMBI_DOM_OK);
    return ne;
}

static void remove_children(embi_element *el)
{
    while (el->base.first_child != nullptr) {
        EMB_REQUIRE(embi_remove_child(&el->base, el->base.first_child) == EMBI_DOM_OK);
    }
}

static float g_sb; /* the scrollbar thickness of the document under test and of its reference */

static embi_layout_prof prof(lh *h)
{
    embi_layout_prof p;
    embi_layout_prof_get(h->eng, &p);
    return p;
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
    embi_layout_config cfg = {nullptr, nullptr, g_sb};
    embi_layout_engine *eng = embi_layout_engine_create(a->text, style, &cfg);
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
        printf("  after %s the cached layout differs from an uncached one at dump line %u\n", what, line);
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
static uint32_t g_open;  /* documents of the test not yet freed */

static lh make(const char *page, float sb)
{
    g_sb = sb;
    if (g_open++ == 0) {
        embi_incr_set_verify(2);
        g_fail0 = embi_incr_verify_failures();
    }
    embi_layout_config cfg = {nullptr, nullptr, sb};
    return lh_make_cfg(page, strlen(page), "", &cfg);
}

static void done(lh *h)
{
    EMB_CHECK(embi_incr_verify_failures() == g_fail0);
    if (--g_open == 0) {
        embi_incr_set_verify(0);
    }
    lh_free(h);
}

/* Lays the document out again, checks it against the reference, and gives the fragments that run allocated. */
static uint32_t relayout(lh *h, const char *page, const char *what)
{
    (void)embi_layout_document(h->eng, h->doc);
    EMB_CHECK(matches_uncached(h, page, what));
    return embi_layout_boxes_laid_out(h->eng, h->doc);
}

static void drag(lh *h, int lw)
{
    char st[48];
    SDL_snprintf(st, sizeof st, "--lw:%dpx", lw);
    set_attr(h, embi_document_element(h->doc), "style", st);
}

/* ------------------------------------------------------------------ pages */

/* An editor shell whose left column width is a custom property on the root, which a splitter drag sets. The left dock holds a
 * tree of absolutely positioned rows in a relatively positioned spacer (the rows are what a frame of the drag replaces); the
 * right dock, whose width the drag does not change, holds relatively positioned rows with absolutely positioned badges, a
 * sticky header and a scroll container; the bottom dock holds another list of absolutely positioned rows. */
static char g_dock[16384];

static const char *dock_page(uint32_t right_rows, uint32_t bottom_rows)
{
    int n = SDL_snprintf(
        g_dock, sizeof g_dock, "%s",
        "<style>:root{--lw:200px} html,body{height:100%;margin:0} body{font-size:13px;display:flex;flex-direction:column} "
        "main{flex:1;min-height:0;display:grid;grid-template-columns:var(--lw) 4px minmax(0,1fr) 260px;"
        "grid-template-rows:minmax(0,1fr) 140px} "
        ".dock{display:flex;flex-direction:column;overflow:hidden;min-width:0;min-height:0} "
        ".tabs{display:flex;gap:4px} .tabs span{flex:none} .tabs .sp{flex:1} "
        ".tree{position:relative;overflow:auto;flex:1;min-height:0} .spacer{position:relative} "
        ".row{position:absolute;left:0;right:0;height:20px;display:flex;align-items:center;gap:3px} "
        ".row .n{flex:1;min-width:0;overflow:hidden;white-space:nowrap} "
        ".prop{display:flex;position:relative;top:1px;gap:4px;padding:1px 4px} .prop .n{flex:1} "
        ".badge{position:absolute;top:1px;right:2px;font-size:9px} "
        ".head{position:sticky;top:0;background:#333} "
        "#bottom{grid-column:1/5;display:grid;grid-template-columns:150px minmax(0,1fr);min-height:0} "
        "#view{flex:1;position:relative}</style>"
        "<main><section class=dock id=left><div class=tabs><span>Hierarchy</span><span class=sp></span><span>+</span></div>"
        "<div class=tree id=tree><div class=spacer id=spacer style='height:600px'></div></div></section>"
        "<div id=split></div>"
        "<section class=dock id=mid><div class=tabs><span>Scene</span><span>Game</span></div>"
        "<div id=view><b class=badge>60 fps</b></div></section>"
        "<section class=dock id=right><div class=tabs><span>Inspector</span></div><div class=tree id=rtree>"
        "<div class=head>Transform</div>");
    for (uint32_t i = 0; i < right_rows; i++) {
        n += SDL_snprintf(g_dock + n, sizeof g_dock - (size_t)n,
                          "<div class=prop><span class=n>Property %u</span><span>%u.5</span><i class=badge>%u</i></div>",
                          i, i * 3u, i);
    }
    n += SDL_snprintf(g_dock + n, sizeof g_dock - (size_t)n, "%s",
                      "</div></section><section id=bottom><div class=tree><div>Assets</div><div>Scripts</div></div>"
                      "<div class=tree id=acontent><div class=spacer style='height:900px'>");
    for (uint32_t i = 0; i < bottom_rows; i++) {
        n += SDL_snprintf(g_dock + n, sizeof g_dock - (size_t)n,
                          "<div class=row style='top:%upx'><span class=n>asset_%u.png</span><span>%u KB</span></div>",
                          i * 20u, i, i * 7u);
    }
    (void)SDL_snprintf(g_dock + n, sizeof g_dock - (size_t)n, "%s", "</div></div></section></main>");
    return g_dock;
}

/* The rows of the left tree, as the editor's tree view writes them: all replaced, absolutely positioned at their offsets. */
static void put_rows(lh *h, uint32_t count, uint32_t first)
{
    embi_element *sp = by_id(h, "spacer");
    remove_children(sp);
    for (uint32_t i = 0; i < count; i++) {
        char st[48], name[48];
        SDL_snprintf(st, sizeof st, "top:%upx", i * 20u);
        SDL_snprintf(name, sizeof name, "Node %u", first + i);
        embi_element *row = add_child(h, sp, "div", "row", st, nullptr);
        (void)add_child(h, row, "span", "n", nullptr, name);
        (void)add_child(h, row, "i", nullptr, nullptr, "o");
    }
}

/* ------------------------------------------------------------------ tests */

/* A drag changes the left column: the right and bottom docks keep their sizes, and although they hold relatively and
 * absolutely positioned boxes (which the final pass of every run moves in place), the next run gets them back whole. */
EMB_TEST(a_drag_gives_back_the_docks_with_positioned_boxes_from_the_last_run)
{
    const char *page = dock_page(40, 30);
    lh h = make(page, 0.0f);
    put_rows(&h, 20, 0);
    uint32_t full = relayout(&h, page, "the first rows");
    printf("  rows build: %u fragments\n", full);
    uint64_t x0 = prof(&h).reused_xrun;
    uint32_t most = 0;
    for (int i = 0; i < 16; i++) {
        drag(&h, 180 + i * 9);
        char what[48];
        SDL_snprintf(what, sizeof what, "a drag to %dpx", 180 + i * 9);
        uint32_t n = relayout(&h, page, what);
        if (i >= 2 && n > most) {
            most = n;
        }
    }
    printf("  a drag lays out at most %u fragments\n", most);
    /* the left dock's 20 rows are 7 fragments each and the boxes above and beside them about 100 more; the right dock alone
     * is 40 rows of 8 fragments and the bottom one 30 rows of 7: neither is laid out again */
    EMB_CHECK(most <= 20u * 7u + 120u);
    EMB_CHECK(prof(&h).reused_xrun > x0);
    done(&h);
}

/* A frame of the drag replaces the rows of the tree: the run lays out the new rows and the boxes above them, and gives back
 * everything else, the absolutely positioned rows of the bottom dock included. */
EMB_TEST(rows_replaced_in_a_positioned_tree_cost_the_new_rows)
{
    const char *page = dock_page(40, 30);
    lh h = make(page, 0.0f);
    put_rows(&h, 30, 0);
    (void)relayout(&h, page, "the first rows");
    put_rows(&h, 30, 100);
    (void)relayout(&h, page, "30 rows replaced");
    put_rows(&h, 30, 200);
    uint32_t n30 = relayout(&h, page, "30 rows replaced again");
    put_rows(&h, 10, 300);
    (void)relayout(&h, page, "10 rows");
    put_rows(&h, 10, 400);
    uint32_t n10 = relayout(&h, page, "10 rows replaced");
    printf("  30 new rows: %u fragments, 10 new rows: %u\n", n30, n10);
    /* a row is 7 fragments (the row, its two items, their lines and texts); about 25 more are the boxes above them */
    EMB_CHECK(n30 <= 30u * 7u + 40u);
    EMB_CHECK(n10 <= 10u * 7u + 40u);
    EMB_CHECK(n30 >= n10 + 20u * 6u); /* the cost follows the rows */
    /* a drag and a frame, alternately, as the editor does */
    for (int i = 0; i < 6; i++) {
        drag(&h, 220 + i * 5);
        (void)relayout(&h, page, "a drag between frames");
        put_rows(&h, 10, 500u + (uint32_t)i * 10u);
        uint32_t n = relayout(&h, page, "the rows of the frame");
        EMB_CHECK(n <= 10u * 7u + 40u);
    }
    done(&h);
}

/* The width of the left column goes up and down over the same few values: every box whose constraints come back finds its
 * entry of an earlier run (a box of a flex or grid container has many: the measures and the final layout, at each width). */
EMB_TEST(widths_that_come_back_are_given_back)
{
    const char *page = dock_page(10, 10);
    lh h = make(page, 0.0f);
    put_rows(&h, 12, 0);
    (void)relayout(&h, page, "the first rows");
    static const int widths[] = {200, 230, 260, 290};
    for (int i = 0; i < 8; i++) {
        drag(&h, widths[i % 4]);
        (void)relayout(&h, page, "a drag over four widths");
    }
    uint32_t most = 0;
    for (int i = 0; i < 8; i++) {
        drag(&h, widths[i % 4]);
        uint32_t n = relayout(&h, page, "a drag over four widths again");
        most = n > most ? n : most;
    }
    printf("  a width seen before lays out at most %u fragments\n", most);
    EMB_CHECK(most <= 16u); /* the boxes whose entries the change of the root's style removed */
    done(&h);
}

/* Width changes that leave the inside of a box as it was and width changes that do not, next to each other in grid and flex
 * containers whose width follows the drag: wrapping text, a percentage child, an fr track whose items have min-content
 * sizes, auto tracks (measured at every width), a min-content box and an aspect-ratio child. */
static const char *k_widths =
    "<style>:root{--lw:300px} html,body{margin:0} body{font-size:13px;display:flex;flex-direction:column} "
    "main{display:grid;grid-template-columns:var(--lw) 4px minmax(0,1fr) 120px} "
    "#left{display:flex;flex-direction:column;gap:2px;min-width:0} "
    ".g1{display:grid;grid-template-columns:80px minmax(0,1fr) 40px} "
    ".g2{display:grid;grid-template-columns:1fr 2fr} "
    ".g3{display:grid;grid-template-columns:auto auto 1fr} "
    ".f1{display:flex;gap:3px} .f1>*{flex:1 1 0;min-width:0} .f2{display:flex;flex-wrap:wrap;gap:4px} "
    ".pct{width:40%;background:red} .mc{width:min-content} .ar{width:50%;aspect-ratio:2/1} "
    ".fixed{width:70px} .rel{position:relative;left:3px} .ab{position:absolute;right:0;top:0} .box{position:relative}</style>"
    "<main><div id=left>"
    "<div class=g1><span>Name</span><span id=t1>a run of words that wraps when the column is narrow enough to need it</span>"
    "<span>x</span></div>"
    "<div class=g2><span>unbreakable_identifier_that_sets_a_min_content</span><span class=rel>short</span></div>"
    "<div class=g3><span>auto</span><span id=a2>auto track text</span><span>rest of the row</span></div>"
    "<div class=f1><span>one</span><span>two words</span><span class=fixed>fixed</span></div>"
    "<div class=f2><span>wrapping</span><span>flex</span><span>items</span><span>that</span><span>move</span></div>"
    "<div class=pct>percent</div><div class=mc>min content box</div><div class='ar box'><i class=ab>r</i></div>"
    "<div class=fixed>a fixed box with text that wraps inside it</div>"
    "</div><div></div><div>middle</div><div>right</div></main>";

EMB_TEST(width_changes_inside_grid_and_flex_equal_a_full_layout)
{
    lh h = make(k_widths, 0.0f);
    EMB_CHECK(matches_uncached(&h, k_widths, "the first build"));
    static const int widths[] = {300, 120, 300, 90, 200, 300, 60, 120, 450, 300, 200, 90};
    uint64_t x0 = prof(&h).reused_xrun;
    for (uint32_t i = 0; i < sizeof widths / sizeof widths[0]; i++) {
        char what[48];
        SDL_snprintf(what, sizeof what, "the left column at %dpx", widths[i]);
        drag(&h, widths[i]);
        (void)relayout(&h, k_widths, what);
    }
    EMB_CHECK(prof(&h).reused_xrun > x0);
    lh g = make(k_widths, 12.0f);
    for (uint32_t i = 0; i < sizeof widths / sizeof widths[0]; i++) {
        drag(&g, widths[i]);
        (void)relayout(&g, k_widths, "a drag with scrollbars");
    }
    done(&g);
    done(&h);
}

/* The sticky header of the right dock: an entry above a sticky box is only reused by its own run (the final pass leaves the
 * sticky data on it), so a drag with the right dock scrolled lays the dock out again and gets the same result. */
EMB_TEST(a_sticky_box_below_an_entry_is_laid_out_again)
{
    const char *page = dock_page(40, 4);
    lh h = make(page, 0.0f);
    (void)relayout(&h, page, "the first build");
    embi_box *rt = (embi_box *)by_id(&h, "rtree")->box;
    EMB_REQUIRE(rt != nullptr && rt->frag != nullptr);
    embi_layout_frag_set_scroll(h.eng, h.doc, rt->frag, 0.0f, 120.0f);
    for (int i = 0; i < 6; i++) {
        drag(&h, 200 + i * 13);
        (void)relayout(&h, page, "a drag with the sticky header scrolled");
        const embi_box *b = (const embi_box *)by_id(&h, "rtree")->box;
        EMB_CHECK(b->frag != nullptr && embi_frag_sy(b->frag) == 120.0f);
    }
    done(&h);
}

/* The calls that find nothing to do (the reads of a script between two changes) do not walk the fragments for their scroll
 * offsets again: the offsets found by the first are kept while no layout rebuilt the fragments and no offset was set. */
EMB_TEST(layout_calls_without_changes_find_the_scroll_offsets_once)
{
    const char *page = dock_page(40, 30);
    lh h = make(page, 0.0f);
    put_rows(&h, 30, 0);
    (void)relayout(&h, page, "the first rows");
    embi_lay_doc *ld = state(&h);
    embi_frag *tf = ((embi_box *)by_id(&h, "tree")->box)->frag;
    embi_layout_frag_set_scroll(h.eng, h.doc, tf, 0.0f, 50.0f);
    uint32_t w0 = ld->keep_walks;
    for (int i = 0; i < 8; i++) {
        (void)embi_layout_document(h.eng, h.doc);
    }
    EMB_CHECK(ld->keep_walks == w0 + 1u);
    EMB_CHECK(ld->last_kind == EMBI_LU_NONE);
    /* an offset set between two calls is found by the next one, and a layout keeps it */
    tf = ((embi_box *)by_id(&h, "tree")->box)->frag;
    embi_layout_frag_set_scroll(h.eng, h.doc, tf, 0.0f, 80.0f);
    (void)embi_layout_document(h.eng, h.doc);
    EMB_CHECK(ld->keep_walks == w0 + 2u);
    drag(&h, 230);
    (void)relayout(&h, page, "a drag with the tree scrolled");
    tf = ((embi_box *)by_id(&h, "tree")->box)->frag;
    EMB_CHECK(embi_frag_sy(tf) == 80.0f);
    /* the layout rebuilt the fragments and kept the offsets it gave them: the next call finds them without a walk */
    EMB_CHECK(ld->keep_given > 0u);
    (void)embi_layout_document(h.eng, h.doc);
    EMB_CHECK(ld->keep_walks == w0 + 2u);
    /* fewer rows: the offset is clamped to the shorter tree; more rows again: it stays where it was clamped */
    set_attr(&h, by_id(&h, "spacer"), "style", "height:120px");
    put_rows(&h, 4, 0);
    (void)relayout(&h, page, "a short tree");
    float clamped = embi_frag_sy(((embi_box *)by_id(&h, "tree")->box)->frag);
    EMB_CHECK(clamped < 80.0f);
    /* the offsets kept are the clamped ones the layout gave (the verification compares them with a walk's) */
    uint32_t w1 = ld->keep_walks;
    (void)embi_layout_document(h.eng, h.doc);
    EMB_CHECK(ld->keep_walks == w1);
    /* an offset set after the layout: the next call walks again, and finds both */
    embi_frag *rf = ((embi_box *)by_id(&h, "rtree")->box)->frag;
    embi_layout_frag_set_scroll(h.eng, h.doc, rf, 0.0f, 30.0f);
    (void)embi_layout_document(h.eng, h.doc);
    EMB_CHECK(ld->keep_walks == w1 + 1u);
    drag(&h, 260);
    (void)relayout(&h, page, "a drag with both trees scrolled");
    EMB_CHECK(embi_frag_sy(((embi_box *)by_id(&h, "rtree")->box)->frag) == 30.0f);
    EMB_CHECK(embi_frag_sy(((embi_box *)by_id(&h, "tree")->box)->frag) == clamped);
    (void)embi_layout_document(h.eng, h.doc);
    EMB_CHECK(ld->keep_walks == w1 + 1u);
    /* back to no offset on the right: the layout gives it none, and keeps that */
    rf = ((embi_box *)by_id(&h, "rtree")->box)->frag;
    embi_layout_frag_set_scroll(h.eng, h.doc, rf, 0.0f, 0.0f);
    drag(&h, 240);
    (void)relayout(&h, page, "a drag with the left tree scrolled");
    EMB_CHECK(embi_frag_sy(((embi_box *)by_id(&h, "rtree")->box)->frag) == 0.0f);
    (void)embi_layout_document(h.eng, h.doc);
    EMB_CHECK(ld->keep_walks == w1 + 2u);
    set_attr(&h, by_id(&h, "spacer"), "style", "height:600px");
    put_rows(&h, 30, 0);
    (void)relayout(&h, page, "a tall tree again");
    EMB_CHECK(embi_frag_sy(((embi_box *)by_id(&h, "tree")->box)->frag) == clamped);
    done(&h);
}

/* The out-of-flow records of earlier runs are kept within a budget: an entry whose run's records are gone is not reused
 * when it made records, and the layout is the same. An entry given back takes its records into the run that gives it back, so
 * the docks that every run gives back keep theirs with the last run's records alone: what a width of two runs before lays
 * out again is the left dock's chain of boxes above its rows (the rows hold no out-of-flow box of their own). */
EMB_TEST(entries_whose_records_are_gone_are_laid_out_again)
{
    const char *page = dock_page(30, 30);
    embi_lay_lc_set_seg_budget(1); /* only the last run's records */
    lh h = make(page, 0.0f);
    put_rows(&h, 20, 0);
    (void)relayout(&h, page, "the first rows");
    static const int widths[] = {200, 230, 200, 230, 260, 200};
    uint32_t small = 0; /* the fragments of the drags back to a width of two runs before */
    for (uint32_t i = 0; i < sizeof widths / sizeof widths[0]; i++) {
        drag(&h, widths[i]);
        uint32_t n = relayout(&h, page, "a drag with a small record budget");
        small += i == 2 || i == 3 || i == 5 ? n : 0u;
        EMB_CHECK(state(&h)->lcseg.len == 1u);
    }
    embi_lay_lc_set_seg_budget(0);
    lh g = make(page, 0.0f);
    put_rows(&g, 20, 0);
    (void)relayout(&g, page, "the first rows");
    uint32_t big = 0;
    for (uint32_t i = 0; i < sizeof widths / sizeof widths[0]; i++) {
        drag(&g, widths[i]);
        uint32_t n = relayout(&g, page, "a drag");
        big += i == 2 || i == 3 || i == 5 ? n : 0u;
    }
    printf("  a drag with the records of one run: %u fragments, of all runs: %u\n", small, big);
    EMB_CHECK(state(&g)->lcseg.len > 1u);
    /* a width seen two runs before finds the entries above the positioned rows only while their records are kept */
    EMB_CHECK(big < small);
    EMB_CHECK(small <= big + 3u * 60u);
    done(&g);
    done(&h);
}

/* Positioned boxes inside the lines of a dock the drag does not resize: a relatively positioned inline box (its fragments
 * and the line around them are made by the inline layout, which no entry of their own puts back), an absolutely positioned
 * box whose containing block is that inline box (appended to the inline box's fragment), and an inline-block containing
 * block whose absolutely positioned child overflows the line, and the cells of a table (which the cache does not keep on
 * their own), one relatively positioned and one the containing block of an absolutely positioned box. The final pass changes those fragments in place on every run;
 * the next run must start from them as the layout left them. */
static const char *k_inline =
    "<style>:root{--lw:200px} html,body{height:100%;margin:0} body{font-size:13px;display:flex;flex-direction:column} "
    "main{flex:1;min-height:0;display:grid;grid-template-columns:var(--lw) 4px minmax(0,1fr) 240px} "
    "#right{display:flex;flex-direction:column;min-width:0;gap:2px} "
    ".ri{position:relative;top:3px;left:2px} .ib{display:inline-block;position:relative;left:4px;width:50px} "
    ".ab{position:absolute;right:-30px;top:-6px} .ab2{position:absolute;left:0;bottom:-12px} p{margin:0} "
    ".rc{position:relative}</style>"
    "<main><div id=left><p>left text that wraps as the column changes its width during the drag</p></div><div></div>"
    "<div id=mid>middle</div><div id=right>"
    "<p>text <span class=ri>relative inline <b class=ab>abs</b></span> more text</p>"
    "<p>an <span class=ib>inline block <i class=ab2>under</i></span> in a line</p>"
    "<p><span class=ri>one</span> <span class=ri>two <b class=ab>x</b></span> three</p>"
    "<div class=ri>a relative block <span class=ri>and inline <b class=ab>y</b></span></div>"
    "<table><tr><td class=rc>cell <b class=ab>z</b></td><td class=ri>moved cell</td></tr></table>"
    "</div></main>";

EMB_TEST(positioned_boxes_in_lines_of_a_panel_given_back)
{
    lh h = make(k_inline, 0.0f);
    EMB_CHECK(matches_uncached(&h, k_inline, "the first build"));
    uint64_t x0 = prof(&h).reused_xrun;
    for (int i = 0; i < 10; i++) {
        char what[48];
        SDL_snprintf(what, sizeof what, "a drag to %dpx", 150 + (i % 4) * 30);
        drag(&h, 150 + (i % 4) * 30);
        (void)relayout(&h, k_inline, what);
    }
    EMB_CHECK(prof(&h).reused_xrun > x0);
    done(&h);
}

/* ------------------------------------------------------------------ the cost of a hit, and what the cache keeps */

static size_t arena_bytes(const embi_lay_doc *ld)
{
    size_t t = 0;
    for (const embi_arena_block *b = ld->fa.first; b != nullptr; b = b->next) {
        t += b->used;
    }
    return t;
}

static void boxes_below(const embi_box *b, uint32_t *n, uint32_t *scroll)
{
    *n += embi_box_is_text(b) ? 0u : 1u;
    *scroll += (b->flags & EMBI_BF_SCROLL) != 0 ? 1u : 0u;
    for (const embi_box *k = embi_box_first(b); k != nullptr; k = k->next) {
        boxes_below(k, n, scroll);
    }
}

static uint32_t frags_below(const embi_frag *f)
{
    uint32_t n = 1;
    for (const embi_frag *c = embi_frag_first(f); c != nullptr; c = c->next) {
        n += frags_below(c);
    }
    return n;
}

/* A grid whose first column the drag resizes, next to a panel of 60 flex rows of three items each: every row and item is a
 * box the cache keeps on its own, so the panel's tree holds about 240 fragments that other entries made. A drag gives the
 * panel back (its measure and its final layout); a hit writes back only the records that changed since its tree was last
 * written back, and nothing in the panel was placed for another layout since the last run. */
static char g_deep[16384];

static const char *deep_page(void)
{
    int n = SDL_snprintf(g_deep, sizeof g_deep, "%s",
                         "<style>:root{--lw:200px} html,body{height:100%;margin:0} body{font-size:13px;display:flex;flex-direction:column} "
                         "main{flex:1;min-height:0;display:grid;grid-template-columns:var(--lw) 4px 300px} "
                         ".row{display:flex;gap:4px} .row .n{flex:1;min-width:0} .row b{flex:none}</style>"
                         "<main><div id=left><p>left text that wraps as the column changes its width</p></div><div></div>"
                         "<div id=panel>");
    for (uint32_t i = 0; i < 60; i++) {
        n += SDL_snprintf(g_deep + n, sizeof g_deep - (size_t)n,
                          "<div class=row><span class=n>Property %u</span><b>%u</b><i>v</i></div>", i, i * 3u);
    }
    (void)SDL_snprintf(g_deep + n, sizeof g_deep - (size_t)n, "%s", "</div></main>");
    return g_deep;
}

EMB_TEST(a_hit_writes_back_what_changed_not_its_tree)
{
    const char *page = deep_page();
    lh h = make(page, 0.0f);
    (void)relayout(&h, page, "the first build");
    const embi_lay_doc *ld = state(&h);
    uint32_t most = 0, visits = 0, xhits = 0;
    for (int i = 0; i < 10; i++) {
        drag(&h, 180 + i * 9);
        (void)relayout(&h, page, "a drag");
        if (i >= 1) {
            most = ld->lc_rput > most ? ld->lc_rput : most;
            visits = ld->lc_rvisit > visits ? ld->lc_rvisit : visits;
            xhits += ld->lc_xhits;
        }
    }
    uint32_t panel = frags_below(((const embi_box *)by_id(&h, "panel")->box)->frag);
    printf("  a drag visits at most %u references and writes back %u records; the panel given back holds %u fragments\n",
           visits, most, panel);
    EMB_CHECK(xhits >= 9u);
    EMB_CHECK(panel > 300u);
    EMB_CHECK(most <= 24u);
    EMB_CHECK(visits <= 24u);
    done(&h);
}

/* A long drag over ever new widths, with the rows replaced between some of its frames: the entries the slots of a box no
 * longer have room for end, and the fragments only they held are reused, so the cache and the arena stay bounded and no
 * run drops the whole cache (each drag gives back layouts of the runs before). Then a drag over three widths, and over three
 * others: the entries of the first three are used by no run for a while and are removed by their age. */
EMB_TEST(a_long_drag_keeps_a_bounded_cache_without_dropping_it)
{
    const char *page = dock_page(20, 20);
    embi_lay_lc_set_compact_min(2000);
    lh h = make(page, 0.0f);
    put_rows(&h, 20, 0);
    (void)relayout(&h, page, "the first rows");
    const embi_lay_doc *ld = state(&h);
    uint32_t c0 = ld->lc_compacts, f0 = ld->lc_freed;
    uint32_t most_states = 0, most_refs = 0, most_ents = 0, drops = 0;
    size_t most_bytes = 0, base = 0;
    for (uint32_t i = 0; i < 160; i++) {
        if (i % 5u == 4u) {
            put_rows(&h, 20, 1000u + i * 20u);
            (void)embi_layout_document(h.eng, h.doc);
        }
        drag(&h, 150 + (int)((i * 37u) % 240u));
        if (i % 16u == 0u) {
            (void)relayout(&h, page, "a long drag");
        } else {
            (void)embi_layout_document(h.eng, h.doc);
        }
        drops += ld->lc_xhits == 0 ? 1u : 0u;
        if (i == 20) {
            base = arena_bytes(ld);
        }
        if (i >= 20) {
            most_states = ld->lcs.len > most_states ? ld->lcs.len : most_states;
            most_refs = ld->lcref.len > most_refs ? ld->lcref.len : most_refs;
            most_ents = ld->lcv.len > most_ents ? ld->lcv.len : most_ents;
            size_t b = arena_bytes(ld);
            most_bytes = b > most_bytes ? b : most_bytes;
        }
    }
    printf("  160 drags: %u compactions, %u fragments reused, %u drops; at most %u box states, %u references, %u entries, "
           "%u arena bytes (%u at run 20)\n",
           ld->lc_compacts - c0, ld->lc_freed - f0, drops, most_states, most_refs, most_ents, (unsigned)most_bytes,
           (unsigned)base);
    EMB_CHECK(drops == 0u);
    EMB_CHECK(ld->lc_compacts - c0 >= 3u);
    EMB_CHECK(ld->lc_freed > f0);
    /* (the arena grows between the compactions by the fragments of the entries that ended, and the reclaim gives them back) */
    EMB_CHECK(most_bytes <= 2u * base);
    uint32_t e0 = ld->lc_evicted;
    static const int w3[] = {200, 230, 260, 300, 330, 360};
    for (uint32_t i = 0; i < 40; i++) {
        drag(&h, w3[(i < 12 ? 0 : 3) + i % 3]);
        (void)embi_layout_document(h.eng, h.doc);
        drops += ld->lc_xhits == 0 ? 1u : 0u;
    }
    (void)relayout(&h, page, "a drag over three widths");
    printf("  then %u entries removed for their age, %u drops\n", ld->lc_evicted - e0, drops);
    EMB_CHECK(ld->lc_evicted > e0);
    EMB_CHECK(drops == 0u);
    embi_lay_lc_set_compact_min(0);
    done(&h);
}

/* A long drag that replaces the rows of the docks every few frames: the entries of the rows that went, and the slots of
 * the entries that ended, leave the entries array when it is compacted (with the box states and references), and the
 * out-of-flow records of a run go once no entry indexes them; each run keeps its records in arrays of their size. So what
 * the cache holds after many frames is about what it held after a few, not what the drag made in all. */
EMB_TEST(the_cache_keeps_its_live_entries_not_what_a_long_drag_made)
{
    const char *page = dock_page(20, 20);
    embi_lay_lc_set_compact_min(2000);
    lh h = make(page, 0.0f);
    put_rows(&h, 20, 0);
    (void)relayout(&h, page, "the first rows");
    const embi_lay_doc *ld = state(&h);
    uint32_t ents_early = 0, ents_late = 0, segs = 0;
    size_t mem_early = 0, mem_late = 0;
    bool exact = true;
    for (uint32_t i = 0; i < 240; i++) {
        if (i % 3u == 2u) {
            put_rows(&h, 20, 1000u + i * 20u);
            (void)embi_layout_document(h.eng, h.doc);
        }
        drag(&h, 150 + (int)((i * 37u) % 240u));
        if (i % 40u == 0u) {
            (void)relayout(&h, page, "a long drag with new rows");
        } else {
            (void)embi_layout_document(h.eng, h.doc);
        }
        embi_lc_mem m;
        embi_lay_lc_mem(ld, &m);
        if (i >= 20 && i < 60) {
            ents_early = ld->lcv.len > ents_early ? ld->lcv.len : ents_early;
            mem_early = m.total > mem_early ? m.total : mem_early;
        } else if (i >= 60) {
            ents_late = ld->lcv.len > ents_late ? ld->lcv.len : ents_late;
            mem_late = m.total > mem_late ? m.total : mem_late;
            segs = ld->lcseg.len > segs ? ld->lcseg.len : segs;
        }
        for (uint32_t s = 0; s < ld->lcseg.len; s++) {
            const struct embi_lc_seg *g = &ld->lcseg.data[s];
            exact = exact && g->idx_bytes == (size_t)g->n * sizeof *g->idx && g->pool_bytes == (size_t)g->npool * g->pool_rec;
        }
    }
    printf("  entries: at most %u in frames 20 to 60, %u after; cache bytes %u and %u; at most %u runs of records\n",
           ents_early, ents_late, (unsigned)mem_early, (unsigned)mem_late, segs);
    EMB_CHECK(ents_late <= ents_early + ents_early / 2u);
    EMB_CHECK(mem_late <= mem_early + mem_early / 2u);
    EMB_CHECK(segs <= 3u * 8u);
    EMB_CHECK(exact);
    embi_lay_lc_set_compact_min(0);
    done(&h);
}

/* Only the overflow: auto scroll containers have gutter flags a layout sets: an entry keeps theirs, not one per box. The
 * out-of-flow records of a run are kept once each, with their order as indices (a box given back several times in a run
 * makes the same records each time). */
EMB_TEST(an_entry_keeps_the_gutters_of_its_scroll_containers_and_a_run_its_records_once)
{
    const char *page = dock_page(40, 30);
    lh h = make(page, 12.0f);
    put_rows(&h, 20, 0);
    (void)relayout(&h, page, "the first rows");
    for (int i = 0; i < 4; i++) {
        drag(&h, 200 + i * 11);
        (void)relayout(&h, page, "a drag with scrollbars");
    }
    const embi_lay_doc *ld = state(&h);
    /* (the box states are kept once, a reference giving those of its subtree: the gutter states are compared with the
     * scroll containers and the boxes of the tree, for each entry) */
    uint32_t nscroll = 0, nboxes = 0;
    boxes_below(ld->root_box, &nboxes, &nscroll);
    printf("  box states %u, gutter states %u, entries %u; the tree has %u boxes, %u scroll containers\n", ld->lcs.len,
           ld->lcg.len, ld->lcv.len, nboxes, nscroll);
    EMB_CHECK(ld->lcg.len > 0u);
    EMB_CHECK(ld->lcg.len <= ld->lcv.len * nscroll);
    EMB_CHECK(ld->lcg.len * 20u < ld->lcv.len * nboxes);
    EMB_REQUIRE(ld->lcseg.len > 0u);
    const struct embi_lc_seg *g = &ld->lcseg.data[ld->lcseg.len - 1];
    printf("  the last run's records: %u in order, %u distinct\n", g->n, g->npool);
    EMB_CHECK(g->npool > 0u && g->npool * 4u <= g->n * 3u);
    done(&h);
}

/* A scroll offset set between two runs on a scroll container inside a dock the drag gives back: the entries whose trees
 * hold that fragment write it back on their next hit, and the offset is set again after the layout. */
static const char *k_scroll =
    "<style>:root{--lw:200px} html,body{height:100%;margin:0} body{font-size:13px;display:flex;flex-direction:column} "
    "main{flex:1;min-height:0;display:grid;grid-template-columns:var(--lw) 4px minmax(0,1fr) 240px} "
    "#right{display:flex;flex-direction:column;min-height:0;min-width:0} #list{overflow:auto;height:120px} "
    ".r{position:relative;left:1px;display:flex;gap:4px} .r .n{flex:1} .r:nth-child(3n){z-index:2} #op{opacity:1}</style>"
    "<main><div id=left><p>left text that wraps as the column changes its width during the drag</p></div><div></div>"
    "<div id=mid>middle</div><div id=right><div id=op>a box whose opacity crosses 1</div><div id=list>"
    "<div class=r><span class=n>row 1</span><span>a</span></div><div class=r><span class=n>row 2</span><span>b</span></div>"
    "<div class=r><span class=n>row 3</span><span>c</span></div><div class=r><span class=n>row 4</span><span>d</span></div>"
    "<div class=r><span class=n>row 5</span><span>e</span></div><div class=r><span class=n>row 6</span><span>f</span></div>"
    "<div class=r><span class=n>row 7</span><span>g</span></div><div class=r><span class=n>row 8</span><span>h</span></div>"
    "<div class=r><span class=n>row 9</span><span>i</span></div><div class=r><span class=n>row 10</span><span>j</span></div>"
    "<div class=r><span class=n>row 11</span><span>k</span></div><div class=r><span class=n>row 12</span><span>l</span></div>"
    "<div class=r><span class=n>row 13</span><span>m</span></div><div class=r><span class=n>row 14</span><span>n</span></div>"
    "<div class=r><span class=n>row 15</span><span>o</span></div><div class=r><span class=n>row 16</span><span>p</span></div>"
    "<div class=r><span class=n>row 17</span><span>q</span></div><div class=r><span class=n>row 18</span><span>r</span></div>"
    "<div class=r><span class=n>row 19</span><span>s</span></div><div class=r><span class=n>row 20</span><span>t</span></div>"
    "<div class=r><span class=n>row 21</span><span>u</span></div><div class=r><span class=n>row 22</span><span>v</span></div>"
    "</div></div></main>";

EMB_TEST(a_scroll_offset_set_between_drags_inside_a_dock_given_back)
{
    lh h = make(k_scroll, 0.0f);
    (void)embi_layout_document(h.eng, h.doc);
    EMB_CHECK(matches_uncached(&h, k_scroll, "the first build"));
    uint64_t x0 = prof(&h).reused_xrun;
    static const float offs[] = {40.0f, 40.0f, 75.0f, 10.0f, 10.0f, 120.0f};
    for (int i = 0; i < 6; i++) {
        embi_frag *lf = ((embi_box *)by_id(&h, "list")->box)->frag;
        EMB_REQUIRE(lf != nullptr);
        embi_layout_frag_set_scroll(h.eng, h.doc, lf, 0.0f, offs[i]);
        drag(&h, 160 + (i % 3) * 25);
        (void)relayout(&h, k_scroll, "a drag after a scroll");
        lf = ((embi_box *)by_id(&h, "list")->box)->frag;
        EMB_CHECK(lf != nullptr && embi_frag_sy(lf) > 0.0f);
    }
    EMB_CHECK(prof(&h).reused_xrun > x0);
    done(&h);
}

/* A box of a dock given back becomes a stacking context and stops being one between drags (its opacity crosses 1: the
 * update changes its fragment's flags in place, embi_lay_restack): the next run puts the flags back as the layout left them
 * before the final pass sets them again. */
EMB_TEST(stacking_flags_changed_between_drags_in_a_dock_given_back)
{
    lh h = make(k_scroll, 0.0f);
    (void)relayout(&h, k_scroll, "the first build");
    for (int i = 0; i < 6; i++) {
        set_attr(&h, by_id(&h, "op"), "style", i % 2 == 0 ? "opacity:0.5" : "opacity:1");
        (void)embi_layout_document(h.eng, h.doc);
        const embi_frag *of = ((const embi_box *)by_id(&h, "op")->box)->frag;
        EMB_CHECK(of != nullptr && ((of->flags & EMBI_FF_STACKING) != 0) == (i % 2 == 0));
        drag(&h, 170 + i * 7);
        (void)relayout(&h, k_scroll, "a drag after a stacking change");
        of = ((const embi_box *)by_id(&h, "op")->box)->frag;
        EMB_CHECK(of != nullptr && ((of->flags & EMBI_FF_STACKING) != 0) == (i % 2 == 0));
    }
    done(&h);
}

/* The final pass keeps the earlier record of each box and line fragment it changes once, however many times it changes it
 * (the containing block of 30 positioned rows, and the fragments above it, grow with each row). */
EMB_TEST(the_final_pass_keeps_each_fragment_once)
{
    const char *page = dock_page(4, 30);
    lh h = make(page, 0.0f);
    put_rows(&h, 30, 0);
    (void)relayout(&h, page, "the first rows");
    drag(&h, 230);
    (void)relayout(&h, page, "a drag");
    EMB_CHECK(state(&h)->ulog.len > 0u && state(&h)->ulog.len <= 120u);
    printf("  the final pass kept %u records\n", state(&h)->ulog.len);
    done(&h);
}

/* ------------------------------------------------------------------ forced sizes, multi-column flows */

/* A grid item stretched to the definite row of a scroll container's grid fills it, also when the grid is inside a flex
 * item whose height is soft (a column flex container's item): the soft height is a qualifier of that item's layout, not of
 * the grid item's, so the item's overflow ends at its padding box. In normal flow and in an absolutely positioned box,
 * before and after a change of the box's width (which gives the inner layouts back from the cache or lays them out
 * again). */
static const char *k_stretch =
    "<style>html,body{margin:0} body{font-size:13px} #root{width:700px;height:500px;position:relative}"
    ".abs{position:absolute;top:5px;left:7px;width:60px;height:30px} .w50{width:50%}"
    ".fc{display:flex;flex-direction:column} .gr{display:grid;grid-template-columns:200px 1fr} .sc{overflow:auto;height:70px}"
    "</style><div id=root><div class=fc><div><div class=\"gr sc\"><div id=i1 class=fc></div></div></div></div>"
    "<div id=box class=abs><span class=fc><div><div class=\"gr sc\"><div id=i2 class=fc></div></div></div></span></div></div>";

static bool fills_row(lh *h, const char *id)
{
    const embi_frag *f = ((const embi_box *)by_id(h, id)->box)->frag;
    if (f == nullptr) {
        return false;
    }
    float ov[4];
    embi_frag_ov(f, ov);
    return f->w == 200.0f && f->h == 70.0f && ov[0] == 0.0f && ov[1] == 0.0f && ov[2] == 200.0f && ov[3] == 70.0f;
}

EMB_TEST(a_stretched_grid_item_inside_a_soft_flex_item_fills_its_row)
{
    lh h = make(k_stretch, 0.0f);
    (void)relayout(&h, k_stretch, "the first build");
    EMB_CHECK(fills_row(&h, "i1"));
    EMB_CHECK(fills_row(&h, "i2"));
    static const char *cls[] = {"abs w50", "abs", "abs w50"};
    for (int i = 0; i < 3; i++) {
        set_attr(&h, by_id(&h, "box"), "class", cls[i]);
        (void)relayout(&h, k_stretch, "a width change of the positioned box");
        EMB_CHECK(fills_row(&h, "i1"));
        EMB_CHECK(fills_row(&h, "i2"));
    }
    done(&h);
}

/* A replaced grid item keeps its max-width when the grid is laid out for the flex base size of a flex item with a ratio
 * (flex.c natural_width): ignoring min-width and max-width there is for the flex item itself (section 9.2 step 3 E), not
 * for the boxes inside it. */
static const char *k_nomm =
    "<style>html,body{margin:0} .fx{display:flex;align-items:flex-start} .gr{display:grid} #fi{aspect-ratio:2/1}</style>"
    "<div class=fx><div id=fi><div class=gr><canvas id=cv style=\"max-width:100px\"></canvas></div></div></div>";

EMB_TEST(a_replaced_grid_item_in_a_flex_item_keeps_its_max_width)
{
    lh h = make(k_nomm, 0.0f);
    (void)relayout(&h, k_nomm, "the first build");
    const embi_frag *fi = ((const embi_box *)by_id(&h, "fi")->box)->frag;
    const embi_frag *cv = ((const embi_box *)by_id(&h, "cv")->box)->frag;
    EMB_CHECK(fi != nullptr && fi->w == 100.0f);
    EMB_CHECK(cv != nullptr && cv->w == 100.0f);
    done(&h);
}

/* Every fragment's parent is the fragment whose children hold it. */
static bool links_hold(const embi_frag *f)
{
    if (f->kind == EMBI_FK_TEXT) {
        return true;
    }
    for (const embi_frag *c = embi_frag_first(f); c != nullptr; c = c->next) {
        if (c->parent != f || !links_hold(c)) {
            return false;
        }
    }
    return true;
}

/* A multi-column container cuts the one-column flow of its children in place (multicol.c): the boxes of that flow are
 * not given back from the cache, since their fragments are moved and relinked into the columns after their layouts.
 * A relatively positioned paragraph with padding inside a multi-column paragraph, next to a positioned box whose section
 * then gets a z-index. */
static const char *k_cols =
    "<style>html,body{margin:0} body{font-size:13px} #root{width:700px;height:500px;position:relative;overflow:hidden}"
    ".abs{position:absolute;top:5px;left:7px;width:60px;height:30px} .cols{column-count:2;column-gap:5px}"
    ".rel{position:relative;top:2px;left:3px} .p{padding:4px}</style><div id=root></div>";

EMB_TEST(boxes_moved_into_columns_keep_their_parents)
{
    lh h = make(k_cols, 0.0f);
    embi_element *root = by_id(&h, "root");
    embi_element *a = add_child(&h, root, "div", "abs", nullptr, nullptr);
    embi_element *s5 = add_child(&h, a, "section", nullptr, nullptr, nullptr);
    embi_element *c30 = add_child(&h, root, "p", "cols", nullptr, nullptr);
    embi_element *p32 = add_child(&h, c30, "p", nullptr, nullptr, nullptr);
    (void)add_child(&h, p32, "div", nullptr, nullptr, nullptr);
    (void)add_child(&h, p32, "section", nullptr, nullptr, nullptr);
    (void)relayout(&h, k_cols, "the first build");
    EMB_CHECK(links_hold(embi_layout_root(h.eng, h.doc)));
    set_attr(&h, p32, "class", "rel p p");
    (void)relayout(&h, k_cols, "padding on the paragraph in the columns");
    EMB_CHECK(links_hold(embi_layout_root(h.eng, h.doc)));
    set_attr(&h, s5, "style", "z-index:5");
    (void)relayout(&h, k_cols, "a z-index on the section");
    EMB_CHECK(links_hold(embi_layout_root(h.eng, h.doc)));
    done(&h);
}

/* A grid item holding a multi-column box whose one child is cut into the columns at a narrow width and fits one line at
 * a wide one. A drag between the two gives the grid item back from the earlier run of the same width: the child is cut
 * again (EMBI_TF_SPLIT, which the hit gives back with the fragment pointer). Then the child becomes a stacking context
 * (an update that may change a fragment's flags in place, embi_lay_restack): a box cut into columns has a fragment per
 * column, so it is laid out again instead. */
static const char *k_cut =
    "<style>:root{--lw:100px} html,body{height:100%;margin:0} body{font-size:13px;display:flex;flex-direction:column}"
    "main{flex:1;min-height:0;display:grid;grid-template-columns:var(--lw) 1fr} .mc{column-count:2;column-gap:4px}</style>"
    "<main><div id=mcw><div class=mc><div id=cut>alpha beta gamma delta</div></div></div><div>right</div></main>";

/* The rectangles of an element's box (one per column it crosses). */
static uint32_t rects_of(lh *h, const char *id)
{
    embi_rectf r[8];
    return embi_layout_client_rects(h->eng, by_id(h, id), r, 8);
}

EMB_TEST(a_box_cut_into_columns_given_back_is_cut_again)
{
    lh h = make(k_cut, 0.0f);
    (void)relayout(&h, k_cut, "the first build");
    const embi_box *cb = by_id(&h, "cut")->box;
    EMB_CHECK((cb->tflags & EMBI_TF_SPLIT) != 0);
    uint64_t x0 = prof(&h).reused_xrun;
    static const int lw[] = {600, 100, 600, 100};
    for (int i = 0; i < 4; i++) {
        drag(&h, lw[i]);
        (void)relayout(&h, k_cut, "a drag");
        EMB_CHECK(((cb->tflags & EMBI_TF_SPLIT) != 0) == (lw[i] == 100));
        EMB_CHECK(rects_of(&h, "cut") == (lw[i] == 100 ? 2u : 1u));
    }
    EMB_CHECK(prof(&h).reused_xrun > x0);
    static const char *st[] = {"opacity:0.5", "opacity:1", "transform:translate(2px,3px)", "position:relative;z-index:1", ""};
    for (int i = 0; i < 5; i++) {
        set_attr(&h, by_id(&h, "cut"), "style", st[i]);
        (void)relayout(&h, k_cut, "a stacking change of the cut box");
        EMB_CHECK((cb->tflags & EMBI_TF_SPLIT) != 0);
        EMB_CHECK(rects_of(&h, "cut") == 2u);
    }
    done(&h);
}

/* A drag with a frame between the moves that replaces the rows of a dock, with the default thresholds: the cache compacts
 * its arrays when they hold about twice what was live after the last compaction, so once in several runs, holds a bounded
 * amount however long the drag goes on, and lays out what an uncached layout does. */
EMB_TEST(compactions_come_once_in_several_runs_and_keep_the_cache_bounded)
{
    const char *page = dock_page(30, 20);
    lh h = make(page, 0.0f);
    put_rows(&h, 30, 0);
    (void)relayout(&h, page, "the first rows");
    const embi_lay_doc *ld = state(&h);
    uint32_t c0 = ld->lc_compacts, r0 = ld->lc_run, drops = 0;
    size_t early = 0, late = 0;
    for (uint32_t i = 0; i < 240; i++) {
        drag(&h, 150 + (int)((i * 37u) % 240u));
        uint32_t nf = ld->n_full;
        if (i % 60u == 0u) {
            (void)relayout(&h, page, "a move of the drag");
        } else {
            (void)embi_layout_document(h.eng, h.doc);
        }
        /* (the box tree is built again now and then, which frees the boxes of the rows that went: incr.c) */
        drops += ld->n_full == nf && ld->lc_xhits == 0 ? 1u : 0u;
        put_rows(&h, 30, 1000u + i * 30u);
        if (i % 60u == 30u) {
            (void)relayout(&h, page, "a frame of the drag");
        } else {
            (void)embi_layout_document(h.eng, h.doc);
        }
        embi_lc_mem m;
        embi_lay_lc_mem(ld, &m);
        if (i >= 40 && i < 80) {
            early = m.total > early ? m.total : early;
        } else if (i >= 80) {
            late = m.total > late ? m.total : late;
        }
    }
    (void)relayout(&h, page, "the end of the drag");
    uint32_t runs = ld->lc_run - r0, comps = ld->lc_compacts - c0;
    printf("  %u runs, %u compactions, %u drops; cache bytes at most %u in moves 40 to 80, %u after\n", runs, comps, drops,
           (unsigned)early, (unsigned)late);
    EMB_CHECK(comps >= 4u);
    EMB_CHECK(comps * 4u <= runs);
    EMB_CHECK(drops == 0u);
    EMB_CHECK(ld->lc_compact_drops == 0u);
    EMB_CHECK(late <= early + early / 4u);
    done(&h);
}

/* The rows of a tree view: absolutely positioned boxes, the only children of a block that is not their containing block (the
 * scroll container above it is), in a dock of a grid. Rows put in and taken out between runs leave that block's box in the
 * tree, and the entries of the boxes above it with it: a run lays out the rows (all built again) and nothing above them,
 * although the out-of-flow boxes of the grid and of the dock changed. A row at its static position, and one far below the
 * others that grows the scroll container's overflow, come and go as well. */
static const char *k_host =
    "<style>:root{--lw:220px} html,body{margin:0} body{font-size:13px} "
    "main{display:grid;grid-template-columns:var(--lw) minmax(0,1fr);height:400px} "
    ".dock{display:flex;flex-direction:column;min-height:0} .tabs{display:flex;gap:4px} .tabs .sp{flex:1} "
    "#tree{position:relative;overflow:auto;flex:1;min-height:0} #spacer{height:300px;padding-top:7px;text-indent:30px} "
    "#ah{position:absolute;top:10px;left:10px;width:100px;height:50px} #ah>div{position:absolute;right:0} "
    ".row{position:absolute;left:0;right:0;height:20px;display:flex;gap:3px} .row .n{flex:1;min-width:0} "
    ".st{position:absolute;width:50px}</style>"
    "<main><section class=dock><div class=tabs><span>Tree</span><span class=sp></span><span>+</span></div>"
    "<div id=tree><div id=spacer></div></div></section><section class=dock style='position:relative'>right"
    "<div id=ah><div>x</div><div style='top:20px'>y</div></div></section></main>";

/* A row before the row before (at the end with nullptr), at top px, or at its static position when top is negative. */
static embi_element *host_row(lh *h, embi_element *before, int top, uint32_t name)
{
    embi_element *sp = by_id(h, "spacer");
    embi_element *row = add_child(h, sp, "div", top < 0 ? "st" : "row", nullptr, nullptr);
    if (top >= 0) {
        char st[32];
        SDL_snprintf(st, sizeof st, "top:%dpx", top);
        set_attr(h, row, "style", st);
    }
    char nm[32];
    SDL_snprintf(nm, sizeof nm, "Row %u", name);
    (void)add_child(h, row, "span", "n", nullptr, nm);
    (void)add_child(h, row, "i", nullptr, nullptr, "o");
    if (before != nullptr) {
        embi_detach(&row->base);
        EMB_CHECK(embi_pre_insert(&sp->base, &row->base, &before->base) == EMBI_DOM_OK);
    }
    return row;
}

static float scroll_height(lh *h, const char *id)
{
    float w = 0.0f, sh = 0.0f;
    EMB_CHECK(embi_layout_scroll_size(h->eng, by_id(h, id), &w, &sh));
    return sh;
}

/* The box fragments in f's tree of the boxes whose parent is parent. */
static uint32_t frags_of_children(const embi_frag *f, const embi_box *parent)
{
    uint32_t n = f->kind == EMBI_FK_BOX && f->box != nullptr && f->box->parent == parent ? 1u : 0u;
    for (const embi_frag *k = embi_frag_first(f); k != nullptr; k = k->next) {
        n += frags_of_children(k, parent);
    }
    return n;
}

/* Lays the page out again (as relayout) and checks that the run laid out no box but the rows: the misses of the cache are at
 * most the boxes below the spacer; and that the tree holds a fragment of each row there is, and none of a row that went. */
static void rows_only(lh *h, const char *what)
{
    (void)relayout(h, k_host, what);
    const embi_box *sp = (const embi_box *)by_id(h, "spacer")->box;
    uint32_t n = 0, scroll = 0, rows = 0;
    boxes_below(sp, &n, &scroll);
    for (const embi_box *k = embi_box_first(sp); k != nullptr; k = k->next) {
        rows++;
    }
    const embi_lay_doc *ld = state(h);
    uint32_t frags = frags_of_children(((const embi_box *)by_id(h, "tree")->box)->frag, sp);
    if (ld->lc_misses + 1u > n || frags != rows) {
        printf("  after %s: %u misses, %u boxes below the spacer; %u rows, %u fragments of rows\n", what, ld->lc_misses,
               n - 1u, rows, frags);
    }
    EMB_CHECK(ld->lc_misses + 1u <= n);
    EMB_CHECK(frags == rows);
}

EMB_TEST(rows_put_in_and_taken_out_of_a_block_of_positioned_boxes_cost_the_rows_alone)
{
    lh h = make(k_host, 0.0f);
    embi_element *sp = by_id(&h, "spacer");
    embi_element *rows[24];
    for (uint32_t i = 0; i < 24; i++) {
        rows[i] = host_row(&h, nullptr, (int)i * 20, i);
    }
    (void)relayout(&h, k_host, "the first rows");
    float sh0 = scroll_height(&h, "tree");
    embi_lc_mem m0, m1;
    embi_lay_lc_mem(state(&h), &m0);
    (void)host_row(&h, rows[5], 105, 100);
    rows_only(&h, "a row put in");
    /* the entries of the boxes the rows had before end: the cache holds those of the new row besides */
    embi_lay_lc_mem(state(&h), &m1);
    printf("  entries %u, then %u with a row put in\n", m0.entries, m1.entries);
    EMB_CHECK(m1.entries <= m0.entries + 8u);
    EMB_REQUIRE(embi_remove_child(&sp->base, &rows[10]->base) == EMBI_DOM_OK);
    rows_only(&h, "a row taken out");
    embi_element *st = host_row(&h, rows[0], -1, 101);
    rows_only(&h, "a row at its static position put in");
    embi_element *far = host_row(&h, nullptr, 2000, 102);
    rows_only(&h, "a row far below put in");
    float sh1 = scroll_height(&h, "tree");
    EMB_REQUIRE(embi_remove_child(&sp->base, &far->base) == EMBI_DOM_OK);
    rows_only(&h, "the row far below taken out");
    float sh2 = scroll_height(&h, "tree");
    EMB_REQUIRE(embi_remove_child(&sp->base, &st->base) == EMBI_DOM_OK);
    rows_only(&h, "the row at its static position taken out");
    printf("  scroll height %.0f, %.0f with the far row, %.0f after\n", (double)sh0, (double)sh1, (double)sh2);
    EMB_CHECK(sh1 >= 2020.0f);
    EMB_CHECK(sh2 == sh0);
    /* with a move of the column between the changes, as a drag does */
    for (uint32_t i = 0; i < 8; i++) {
        drag(&h, 200 + (int)i * 7);
        (void)relayout(&h, k_host, "a move");
        embi_element *r = host_row(&h, i % 2u == 0u ? rows[1] : nullptr, i % 3u == 0u ? -1 : (int)i * 30, 200u + i);
        rows_only(&h, "a row put in after a move");
        if (i % 2u == 1u) {
            EMB_REQUIRE(embi_remove_child(&sp->base, &r->base) == EMBI_DOM_OK);
            rows_only(&h, "a row taken out after a move");
        }
    }
    /* the block holding an in-flow box as well is not such a block: built and laid out again with the boxes above it */
    embi_element *flow = add_child(&h, sp, "p", nullptr, nullptr, "in flow");
    (void)relayout(&h, k_host, "an in-flow child put in");
    EMB_REQUIRE(embi_remove_child(&sp->base, &flow->base) == EMBI_DOM_OK);
    (void)relayout(&h, k_host, "the in-flow child taken out");
    (void)host_row(&h, nullptr, 40, 300);
    rows_only(&h, "a row put in again");
    /* a row put in flow by its own style (the block keeps its box, not being such a block for that layout), then put back
     * out of flow as another row comes */
    set_attr(&h, rows[2], "style", "position:static");
    (void)relayout(&h, k_host, "a row put in flow");
    set_attr(&h, rows[2], "style", "top:40px");
    (void)host_row(&h, rows[6], 77, 302);
    (void)relayout(&h, k_host, "the row out of flow again, and a row put in");
    /* an inline-level box at its static position (which the text indent moves) is not such a child either */
    embi_element *in = add_child(&h, sp, "span", nullptr, "position:absolute;top:auto", "inline");
    (void)relayout(&h, k_host, "an inline-level positioned box put in");
    EMB_REQUIRE(embi_remove_child(&sp->base, &in->base) == EMBI_DOM_OK);
    (void)relayout(&h, k_host, "the inline-level positioned box taken out");
    /* the block's own style changes with its children: it is built again */
    set_attr(&h, sp, "style", "padding-top:31px");
    (void)host_row(&h, nullptr, -1, 301);
    (void)relayout(&h, k_host, "a row put in with a new padding");
    /* a block of positioned boxes that is positioned itself */
    embi_element *ah = by_id(&h, "ah");
    (void)add_child(&h, ah, "div", nullptr, "bottom:0", "z");
    (void)relayout(&h, k_host, "a box put in a positioned block of positioned boxes");
    EMB_REQUIRE(embi_remove_child(&ah->base, ah->base.first_child) == EMBI_DOM_OK);
    (void)relayout(&h, k_host, "a box taken out of it");
    done(&h);
}

/* Flex items whose own width stays while their container's changes: the layout of such an item at its set width reads only
 * that width, so its key leaves out the available width and the containing block's size, and the entry made at another
 * container width is given back. Inside the items of a set width and inside those whose width follows the container's:
 * wrapping text, a percentage child, auto and min-content tracks and an aspect-ratio child; items that read the container's
 * size through a percentage height, minimum or maximum height, padding or margin, next to them. */
#define K_FREE_CONTENT                                                                                                    \
    "<p>a run of words that wraps inside the box when the box is narrow enough</p><div class=pct>percent</div>"         \
    "<div class=g><span>auto</span><span>min content words</span><span>rest</span></div><div class=ar></div>"
static const char *k_free =
    "<style>:root{--lw:400px} html,body{margin:0} body{font-size:13px;display:flex;flex-direction:column} p{margin:0} "
    ".fx{display:flex;width:var(--lw)} .a{flex:none;width:160px} .ic{flex:none;width:18px;display:flex} "
    "#b{flex:1;min-width:0} "
    "#m2{display:flex;align-items:flex-start;width:var(--lw);height:calc(var(--lw) / 2)} "
    "#hp{flex:none;width:60px;height:50%} #mh{flex:none;width:60px;max-height:20%;overflow:hidden} "
    "#mn{flex:none;width:60px;min-height:calc(30% + 4px)} #pp{flex:none;width:60px;padding-left:5%;box-sizing:border-box} "
    "#pm{flex:none;width:60px;margin-right:4%} "
    ".g{display:grid;grid-template-columns:auto min-content 1fr} .pct{width:40%} .ar{width:50%;aspect-ratio:2/1} "
    "#g2{display:grid;grid-template-columns:150px minmax(0,1fr);width:var(--lw)}</style>"
    "<div class=fx><div class=a>" K_FREE_CONTENT "</div><div class=a>" K_FREE_CONTENT "</div><div id=b>" K_FREE_CONTENT
    "</div></div>"
    "<div class=fx><span class=ic><i>a</i></span><span class=ic><i>b</i></span><span class=ic><i>c</i></span>"
    "<span class=ic><i>d</i></span><span>name</span></div>"
    "<div id=m2><div id=hp><div style='height:50%'>h</div></div><div id=mh>" K_FREE_CONTENT "</div><div id=mn>min</div>"
    "<div id=pp>padded text that wraps</div><div id=pm>margin</div></div>"
    "<div id=g2><div>" K_FREE_CONTENT "</div><div>" K_FREE_CONTENT "</div></div>";

EMB_TEST(items_of_an_unchanged_width_in_a_container_that_changed_are_given_back)
{
    /* the same drag of two copies of the page, the second with keys that hold every size of the constraint space (the
     * elastic entries, which give some of the same layouts back at other widths, are off in both: test_lcache_elastic.c) */
    embi_lay_lc_set_elastic(false);
    lh h = make(k_free, 0.0f);
    lh g = make(k_free, 0.0f);
    static const int widths[] = {400, 520, 300, 460, 380, 600, 330, 350};
    uint32_t fewer = UINT32_MAX;
    for (uint32_t i = 0; i < sizeof widths / sizeof widths[0]; i++) {
        char what[48];
        SDL_snprintf(what, sizeof what, "the container at %dpx", widths[i]);
        drag(&h, widths[i]);
        (void)relayout(&h, k_free, what);
        drag(&g, widths[i]);
        embi_lay_lc_set_size_free(false);
        (void)embi_layout_document(g.eng, g.doc);
        embi_lay_lc_set_size_free(true);
        uint32_t mh = state(&h)->lc_misses, mg = state(&g)->lc_misses;
        if (i > 0) {
            fewer = mg >= mh && mg - mh < fewer ? mg - mh : mg < mh ? 0u : fewer;
        }
    }
    printf("  a width change misses at least %u boxes fewer than with keys holding every size\n", fewer);
    /* the four icons and the two items of a set width at least */
    EMB_CHECK(fewer != UINT32_MAX && fewer >= 6u);
    embi_lay_lc_set_elastic(true);
    done(&g);
    done(&h);
}

/* A line clamp that leaves a block of positioned boxes out (CSS Overflow 4: the positioned boxes whose containing block is
 * outside what it leaves out are still laid out) records that block's children one by one, in the entries of the boxes
 * above it: once it has, children of such a block put in and taken out end those entries (the block does not keep its
 * box). In the first clamp the block is the first of the content (laid out, then left out past the clamp point); in the
 * second it is inside a positioned box the clamp leaves out. */
static const char *k_clamp =
    "<style>html,body{margin:0} body{font-size:13px} #root{position:relative;width:300px} "
    ".lc{display:-webkit-box;-webkit-line-clamp:2;-webkit-box-orient:vertical;overflow:hidden;width:80px} "
    ".abs{position:absolute;top:5px;left:7px;width:60px;height:30px} .abs2{position:absolute;right:3px;bottom:3px} "
    ".rel{position:relative} .fix{position:fixed;top:2px;left:2px;width:9px;height:9px}</style>"
    "<div id=root><div class=lc><div id=h1><div class=abs id=a1></div><div class=abs2 id=a2></div></div>"
    "lorem ipsum dolor sit amet consectetur adipiscing elit sed do eiusmod tempor</div>"
    "<div class=lc>first<p>second</p><p>third</p><div class=rel id=pr><div id=h2><div class=abs></div>"
    "<div class=fix></div></div></div></div></div>";

/* The box fragments of the children of the box of id in the whole fragment tree. */
static uint32_t laid_out_children(lh *h, const char *id)
{
    const embi_frag *top = state(h)->root_box->frag;
    while (top != nullptr && top->parent != nullptr) {
        top = top->parent;
    }
    return top != nullptr ? frags_of_children(top, (const embi_box *)by_id(h, id)->box) : 0u;
}

EMB_TEST(a_block_of_positioned_boxes_a_line_clamp_leaves_out_is_recorded_as_one)
{
    lh h = make(k_clamp, 0.0f);
    (void)relayout(&h, k_clamp, "the first layout");
    const void *b1 = by_id(&h, "h1")->box;
    EMB_REQUIRE(embi_remove_child(&by_id(&h, "h1")->base, &by_id(&h, "a2")->base) == EMBI_DOM_OK);
    (void)relayout(&h, k_clamp, "a positioned box taken out of the block a clamp leaves out");
    set_attr(&h, by_id(&h, "a1"), "class", "abs2");
    (void)relayout(&h, k_clamp, "the class of the other changed");
    (void)add_child(&h, by_id(&h, "h1"), "div", "abs2", nullptr, nullptr);
    (void)relayout(&h, k_clamp, "a positioned box put in");
    EMB_CHECK(by_id(&h, "h1")->box != b1);
    EMB_CHECK(laid_out_children(&h, "h1") == 2u);
    (void)add_child(&h, by_id(&h, "h2"), "div", "abs2", nullptr, nullptr);
    (void)relayout(&h, k_clamp, "a positioned box put in the block inside the positioned box");
    (void)add_child(&h, by_id(&h, "h2"), "div", "fix", "left:20px", nullptr);
    (void)relayout(&h, k_clamp, "a fixed box put in there");
    printf("  laid out: %u children of the first block, %u of the second\n", laid_out_children(&h, "h1"),
           laid_out_children(&h, "h2"));
    done(&h);
}

/* An inline-level positioned box (inline before it was blockified) gets the static position the lines give it, which the
 * text indent moves: a block holding one is not a block of positioned boxes, whose children all get the content start. */
static const char *k_inl_abs =
    "<style>html,body{margin:0} body{font-size:13px} .c{position:relative;width:200px;height:40px} "
    "#ti{text-indent:30px} #ta{text-indent:50px} #tb{text-indent:30px}</style>"
    "<div class=c id=ti><span style='position:absolute' id=s1>a</span></div>"
    "<div class=c id=ta><span style='position:absolute' id=s2>b</span><span style='position:absolute;top:9px'>c</span></div>"
    "<div class=c id=tb><div style='position:absolute' id=d1>d</div></div>";

static float x_of(lh *h, const char *id)
{
    const embi_box *b = (const embi_box *)by_id(h, id)->box;
    return b != nullptr && b->frag != nullptr ? b->frag->x : -1.0f;
}

EMB_TEST(an_inline_level_positioned_box_keeps_the_static_position_of_its_line)
{
    lh h = make(k_inl_abs, 0.0f);
    (void)relayout(&h, k_inl_abs, "the first layout");
    const float x1 = x_of(&h, "s1"), x2 = x_of(&h, "s2"), x3 = x_of(&h, "d1");
    printf("  static x: %.1f after the text indent, %.1f after another, %.1f block-level\n", (double)x1, (double)x2,
           (double)x3);
    EMB_CHECK(x1 == 30.0f);
    EMB_CHECK(x2 >= 50.0f);
    EMB_CHECK(x3 == 0.0f);
    (void)add_child(&h, by_id(&h, "ta"), "span", nullptr, "position:absolute;top:20px", "e");
    (void)relayout(&h, k_inl_abs, "an inline-level positioned box put in");
    EMB_CHECK(x_of(&h, "s2") == x2);
    done(&h);
}

/* A page of nested boxes of many kinds (flex, grid, positioned, scroll containers with scrollbars) changed at random,
 * the same way each time: classes, a moved column, boxes put in and taken out. The boxes whose layout changed get their
 * slots back with new ranges at the ends of the arrays, before the ranges of entries with higher indices that stayed, so
 * an order of the entries could not move them; a compaction moves them in the order of their offsets and keeps the cache,
 * each entry keeps its own ranges (its box states, the gutter flags of its scroll containers, its references), and what the
 * cache gives back is what an uncached layout makes. How often the random changes give that order depends on the widths of
 * the texts, so on the system's fonts (once in 160 changes with one set, three times with another); a column of boxes without
 * text, changed in place, gives it on every system. */
static const char *k_mix =
    "<style>:root{--lw:200px} html,body{margin:0} body{font-size:13px} #root{width:700px;height:500px;position:relative}"
    ".b{display:block} .fx{display:flex;gap:3px} .fc{display:flex;flex-direction:column} "
    ".gr{display:grid;grid-template-columns:var(--lw) 1fr} .rel{position:relative;top:2px;left:3px} "
    ".abs{position:absolute;top:5px;left:7px;width:60px;height:30px} .sc{overflow:auto;height:70px} "
    ".wv{width:var(--lw)} .w80{width:80px} .p{padding:4px} .bd{border:2px solid} .flex1{flex:1;min-width:0} "
    ".nw{white-space:nowrap} .tall{height:150px} .wide{width:300px}</style><div id=root></div>";
static const char *k_mix_cls[] = {"b", "fx", "fc", "gr", "rel", "abs", "sc", "wv", "w80", "p", "bd", "flex1", "nw", "tall",
                                  "wide", "sc fx", "gr wv", "fc sc"};
static const char *k_mix_txt[] = {"hello", "lorem ipsum dolor sit amet consectetur", "a b c d e f g h i j k l m n o p", "x"};

static uint32_t g_mix_rs = 2463534242u;

static uint32_t mix_rand(uint32_t n)
{
    g_mix_rs ^= g_mix_rs << 13;
    g_mix_rs ^= g_mix_rs >> 17;
    g_mix_rs ^= g_mix_rs << 5;
    return g_mix_rs % n;
}

static void mix_build(lh *h, embi_element *at, int depth)
{
    const uint32_t nc = sizeof k_mix_cls / sizeof k_mix_cls[0], nt = sizeof k_mix_txt / sizeof k_mix_txt[0];
    embi_element *e = add_child(h, at, "div", k_mix_cls[mix_rand(nc)], nullptr,
                                mix_rand(2) == 0 ? k_mix_txt[mix_rand(nt)] : nullptr);
    for (uint32_t k = depth > 0 ? mix_rand(4) : 0u; k > 0; k--) {
        mix_build(h, e, depth - 1);
    }
}

/* The elements below #root (at most cap), in tree order. */
static uint32_t mix_elements(lh *h, embi_element **out, uint32_t cap)
{
    embi_node *root = &by_id(h, "root")->base;
    uint32_t n = 0;
    for (embi_node *x = embi_next_in_tree(root, root); x != nullptr && n < cap; x = embi_next_in_tree(root, x)) {
        if (embi_is_element(x)) {
            out[n++] = embi_as_element(x);
        }
    }
    return n;
}

EMB_TEST(compactions_keep_the_cache_whatever_the_order_of_the_ranges)
{
    lh h = make(k_mix, 12.0f);
    for (int i = 0; i < 6; i++) {
        mix_build(&h, by_id(&h, "root"), 3);
    }
    (void)relayout(&h, k_mix, "the first layout");
    const embi_lay_doc *ld = state(&h);
    embi_lay_lc_set_compact_min(40u);
    const uint32_t c0 = ld->lc_compacts, d0 = ld->lc_compact_drops, u0 = ld->lc_compact_unordered;
    uint32_t gut = 0;
    embi_element *els[512];
    for (uint32_t step = 0; step < 160; step++) {
        const uint32_t n = mix_elements(&h, els, 512);
        const uint32_t op = mix_rand(5);
        if (op == 0 && n > 0) {
            set_attr(&h, els[mix_rand(n)], "class", k_mix_cls[mix_rand(sizeof k_mix_cls / sizeof k_mix_cls[0])]);
        } else if (op == 1) {
            drag(&h, 120 + (int)mix_rand(6) * 40);
        } else if (op == 2 && n > 0 && n < 400) {
            mix_build(&h, els[mix_rand(n)], 2);
        } else if (op == 3 && n > 8) {
            embi_element *x = els[mix_rand(n)];
            EMB_REQUIRE(embi_remove_child(x->base.parent, &x->base) == EMBI_DOM_OK);
        } else {
            mix_build(&h, by_id(&h, "root"), 2);
        }
        (void)relayout(&h, k_mix, "a change");
        EMB_CHECK(embi_lay_lc_consistent(ld));
        gut = ld->lcg.len > gut ? ld->lcg.len : gut;
    }
    const uint32_t cn = ld->lc_compacts - c0, un = ld->lc_compact_unordered - u0, dn = ld->lc_compact_drops - d0;
    done(&h);
    /* The same order of the ranges made on purpose, with no text (so no font plays a part): the items of a column change their
     * height in place one after the other, so each keeps its box and its slots, and the slots of the first ones, which are the
     * oldest entries, get new ranges after those of the items that stayed. */
    static const char *k_col = "<style>html,body{margin:0} #col{display:flex;flex-direction:column;width:400px}"
                               ".it{display:flex;gap:2px;height:12px} .it>div{width:30px} .sc{overflow:auto;height:10px}"
                               ".sc>div{height:40px}</style><div id=col></div>";
    lh c = make(k_col, 12.0f);
    embi_element *col = by_id(&c, "col"), *items[24];
    for (uint32_t i = 0; i < 24; i++) {
        items[i] = add_child(&c, col, "div", "it", nullptr, nullptr);
        (void)add_child(&c, items[i], "div", nullptr, nullptr, nullptr);
        embi_element *sc = add_child(&c, items[i], "div", "sc", nullptr, nullptr);
        (void)add_child(&c, sc, "div", nullptr, nullptr, nullptr);
    }
    (void)relayout(&c, k_col, "the column");
    const embi_lay_doc *cd = state(&c);
    const uint32_t cu0 = cd->lc_compact_unordered, cc0 = cd->lc_compacts, cd0 = cd->lc_compact_drops;
    for (uint32_t step = 0; step < 200; step++) {
        char st[32];
        SDL_snprintf(st, sizeof st, "height:%upx", 14u + step % 5u);
        set_attr(&c, items[step % 6u], "style", st);
        set_attr(&c, items[(step + 3u) % 6u], "style", st);
        (void)relayout(&c, k_col, "an item's height");
        EMB_CHECK(embi_lay_lc_consistent(cd));
    }
    embi_lay_lc_set_compact_min(0u);
    printf("  %u compactions, %u of them over ranges the order of the entries could not move, %u drops; gutter states up "
           "to %u; in a column changed in place: %u compactions, %u of them\n",
           cn, un, dn, gut, cd->lc_compacts - cc0, cd->lc_compact_unordered - cu0);
    EMB_CHECK(cd->lc_compact_unordered - cu0 >= 3u);
    EMB_CHECK(cd->lc_compact_drops == cd0 && dn == 0u);
    EMB_CHECK(gut > 0u);
    done(&c);
}

/* A long drag over ever new widths fills the boxes' chains with the entries of earlier widths, which a lookup and a store walk
 * for every box laid out: they read the entries' digests (lck) and an entry itself only when its digest is the key's. Each
 * layout equals an uncached one; a lookup that missed would have missed reading every entry in full (the verification); the
 * copies of the digests stay the entries' through the compactions; going back to earlier widths gives their entries back. */
EMB_TEST(lookups_walk_the_digests_of_long_chains)
{
    const char *page = dock_page(30, 20);
    lh h = make(page, 0.0f);
    put_rows(&h, 24, 0);
    (void)relayout(&h, page, "the first rows");
    embi_lay_lc_set_compact_min(200u);
    const embi_lay_doc *ld = state(&h);
    const uint64_t s0 = ld->lc_lead_steps, f0 = ld->lc_lead_full;
    const uint32_t c0 = ld->lc_compacts;
    char what[48];
    for (int i = 0; i < 40; i++) {
        drag(&h, 150 + i * 3);
        if (i % 3 == 0) {
            put_rows(&h, 24, (uint32_t)i);
        }
        SDL_snprintf(what, sizeof what, "the left column at %dpx", 150 + i * 3);
        (void)relayout(&h, page, what);
        EMB_CHECK(embi_lay_lc_consistent(ld));
    }
    const uint64_t steps = ld->lc_lead_steps - s0, full = ld->lc_lead_full - f0;
    uint64_t x0 = prof(&h).reused_xrun;
    for (int i = 0; i < 6; i++) {
        drag(&h, 150 + i * 6); /* (widths of the drag before) */
        (void)relayout(&h, page, "back to an earlier width");
        EMB_CHECK(embi_lay_lc_consistent(ld));
    }
    embi_lc_mem mem;
    embi_lay_lc_mem(ld, &mem);
    printf("  40 widths: %llu entries walked by their digests, %llu read in full; %u compactions; %u entries (their digests "
           "%u bytes), the entries' arrays %zu bytes\n",
           (unsigned long long)steps, (unsigned long long)full, ld->lc_compacts - c0, ld->lcv.len, ld->lcv.len * 16u, mem.ents);
    EMB_CHECK(steps > 2u * full); /* (a hit reads its entry in full: the others are skipped by their digests) */
    EMB_CHECK(ld->lc_compacts - c0 > 0u);
    EMB_CHECK(prof(&h).reused_xrun > x0);
    embi_lay_lc_set_compact_min(0u);
    done(&h);
}

/* The chain of the left dock's box: its entries and those of them that hold a layout. */
static void left_chain(lh *h, uint32_t *len, uint32_t *live)
{
    embi_lay_lc_chain(state(h), (const embi_box *)by_id(h, "left")->box, len, live);
}

/* New entries pushed while the boxes' chains are long make the entries' arrays and their digests grow (moved in memory) in the
 * middle of a chain; a change below the dock then ends every entry of its long chain, the digests with them. Each layout equals
 * an uncached one, the digests stay the entries' copies, and no ended entry is given back when the drag comes back to its
 * widths (the verification reads every chain in full after a lookup by the digests missed). */
EMB_TEST(the_digests_follow_their_entries_through_growth_and_kills)
{
    const char *page = dock_page(30, 20);
    lh h = make(page, 0.0f);
    put_rows(&h, 24, 0);
    (void)relayout(&h, page, "the first rows");
    embi_lay_lc_set_compact_min(1000000u); /* (no compaction: the chains and the arrays only grow) */
    const embi_lay_doc *ld = state(&h);
    uint32_t grew = 0, len = 0, live = 0;
    char what[48];
    for (int i = 0; i < 40; i++) {
        uint32_t cap0 = ld->lck.cap, len0 = 0;
        left_chain(&h, &len0, &live);
        drag(&h, 150 + i * 3);
        SDL_snprintf(what, sizeof what, "the left column at %dpx", 150 + i * 3);
        (void)relayout(&h, page, what);
        EMB_CHECK(embi_lay_lc_consistent(ld));
        EMB_CHECK(ld->lck.len == ld->lcv.len);
        left_chain(&h, &len, &live);
        grew += ld->lck.cap > cap0 && len0 > 0u && len > len0 ? 1u : 0u;
    }
    EMB_CHECK(grew > 0u); /* (the arrays moved while a chain was extended) */
    uint32_t live0 = live;
    EMB_CHECK(len >= 8u && live0 >= 8u);
    /* a change below the dock: the entries of its chain end, their digests with them */
    set_attr(&h, by_id(&h, "spacer"), "style", "height:610px");
    (void)relayout(&h, page, "the spacer taller");
    EMB_CHECK(embi_lay_lc_consistent(ld));
    uint32_t len1 = 0, live1 = 0;
    left_chain(&h, &len1, &live1);
    EMB_CHECK(len1 >= len && live1 < live0);
    /* back to earlier widths: the ended entries are not given back, the layouts are made again */
    for (int i = 0; i < 6; i++) {
        drag(&h, 150 + i * 9);
        (void)relayout(&h, page, "an earlier width after the change");
        EMB_CHECK(embi_lay_lc_consistent(ld));
    }
    embi_lay_lc_set_compact_min(0u);
    done(&h);
}

/* The offsets a call keeps for the next one are checked against a walk of the fragments on every call that takes them (the
 * verification); each case below ends with calls that take them. */
static void calls_take_the_offsets(lh *h, uint32_t walks)
{
    for (int i = 0; i < 3; i++) {
        (void)embi_layout_document(h->eng, h->doc);
    }
    EMB_CHECK(state(h)->keep_walks == walks);
}

/* A scroll container taken out of the document and put back: it comes back without its offset (as with a walk of the
 * fragments), the offsets of the others stay, and the calls in between take the kept ones. */
EMB_TEST(a_scroller_taken_out_and_put_back_comes_back_without_its_offset)
{
    const char *page = dock_page(40, 30);
    lh h = make(page, 0.0f);
    put_rows(&h, 30, 0);
    (void)relayout(&h, page, "the first rows");
    embi_lay_doc *ld = state(&h);
    embi_element *rtree = by_id(&h, "rtree"), *right = by_id(&h, "right");
    embi_layout_frag_set_scroll(h.eng, h.doc, ((embi_box *)rtree->box)->frag, 0.0f, 60.0f);
    embi_layout_frag_set_scroll(h.eng, h.doc, ((embi_box *)by_id(&h, "tree")->box)->frag, 0.0f, 40.0f);
    (void)embi_layout_document(h.eng, h.doc);
    calls_take_the_offsets(&h, ld->keep_walks);
    EMB_REQUIRE(embi_remove_child(&right->base, &rtree->base) == EMBI_DOM_OK);
    (void)relayout(&h, page, "the inspector's tree taken out");
    calls_take_the_offsets(&h, ld->keep_walks);
    EMB_CHECK(embi_frag_sy(((embi_box *)by_id(&h, "tree")->box)->frag) == 40.0f);
    EMB_REQUIRE(embi_append_child(&right->base, &rtree->base) == EMBI_DOM_OK);
    (void)relayout(&h, page, "the inspector's tree put back");
    calls_take_the_offsets(&h, ld->keep_walks);
    EMB_CHECK(embi_frag_sy(((embi_box *)rtree->box)->frag) == 0.0f);
    EMB_CHECK(embi_frag_sy(((embi_box *)by_id(&h, "tree")->box)->frag) == 40.0f);
    done(&h);
}

/* A scroll container that becomes overflow:visible and then a scroll container again: every layout keeps what it gave, the
 * calls after it take that, and what they take is what a walk of the fragments finds. */
EMB_TEST(a_scroller_made_visible_keeps_the_offsets_a_walk_finds)
{
    const char *page = dock_page(40, 30);
    lh h = make(page, 0.0f);
    put_rows(&h, 30, 0);
    (void)relayout(&h, page, "the first rows");
    embi_lay_doc *ld = state(&h);
    embi_element *rtree = by_id(&h, "rtree");
    embi_layout_frag_set_scroll(h.eng, h.doc, ((embi_box *)rtree->box)->frag, 0.0f, 60.0f);
    (void)embi_layout_document(h.eng, h.doc);
    set_attr(&h, rtree, "style", "overflow:visible");
    (void)relayout(&h, page, "the inspector's tree made visible");
    calls_take_the_offsets(&h, ld->keep_walks);
    set_attr(&h, rtree, "style", "");
    (void)relayout(&h, page, "the inspector's tree a scroll container again");
    calls_take_the_offsets(&h, ld->keep_walks);
    const float sy = embi_frag_sy(((embi_box *)rtree->box)->frag);
    EMB_CHECK(sy >= 0.0f && sy <= 60.0f);
    drag(&h, 240);
    (void)relayout(&h, page, "a drag after");
    calls_take_the_offsets(&h, ld->keep_walks);
    EMB_CHECK(embi_frag_sy(((embi_box *)rtree->box)->frag) == sy);
    done(&h);
}

/* An update that does not rebuild the fragments (paint only, or nothing) leaves the kept offsets standing: the calls after it
 * take them without a walk, and the offsets are still there. */
EMB_TEST(a_paint_only_update_keeps_the_offsets_kept)
{
    const char *page = dock_page(40, 30);
    lh h = make(page, 0.0f);
    put_rows(&h, 30, 0);
    (void)relayout(&h, page, "the first rows");
    embi_lay_doc *ld = state(&h);
    embi_element *rtree = by_id(&h, "rtree");
    embi_layout_frag_set_scroll(h.eng, h.doc, ((embi_box *)rtree->box)->frag, 0.0f, 60.0f);
    (void)embi_layout_document(h.eng, h.doc);
    const uint32_t w0 = ld->keep_walks;
    calls_take_the_offsets(&h, w0);
    embi_element *head = embi_as_element(rtree->base.first_child);
    set_attr(&h, head, "style", "color:#f00");
    (void)relayout(&h, page, "the inspector's header recolored");
    EMB_CHECK(ld->last_kind == EMBI_LU_PAINT);
    calls_take_the_offsets(&h, w0);
    EMB_CHECK(ld->last_kind == EMBI_LU_NONE);
    EMB_CHECK(embi_frag_sy(((embi_box *)rtree->box)->frag) == 60.0f);
    done(&h);
}

EMB_TEST_MAIN()
