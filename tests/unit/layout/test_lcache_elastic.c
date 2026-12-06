/*
 * The shortcuts that make the layout of a resized dock cheaper, each checked against an independent reference (the document
 * cloned into a new DOM, resolved by a new style engine and laid out from nothing with the layout cache off) and against a
 * twin document laid out with the shortcut off, after every layout, with the library's own verification on as well:
 *   - the elastic entries of the layout cache (lcache.c elastic_get): a flex row whose items fit in it, at its fill width
 *     or at a set width, is given back at another width (embi_lay_doc.lc_elastic), and a box sized to fit at its
 *     max-content width is given back at another available width that fits it (lc_fit_free);
 *   - the automatic minimum of a column flex item with a specified height, measured only when its line shrinks (flex.c
 *     min_can_wait: flex_min_lazy, and flex_min_exact for the measures a shrinking line made after all).
 * Then the cases where the shortcuts must not be taken: percentage sizes inside the resized track, content keywords, an
 * aspect ratio, text that wraps at the new width, a percentage flex-basis, positioned boxes against the resized box, a
 * scrollbar that comes and goes, auto-fill and auto-fit grids, a container query, and contain: size (which may be kept).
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

static float g_sb;

static embi_lay_doc *state(lh *h)
{
    uint64_t v = 0;
    EMB_CHECK(embi_hashmap_get(h->eng->docs, (uint64_t)(uintptr_t)h->doc, &v));
    return (embi_lay_doc *)(uintptr_t)v;
}

static bool same_dump(embi_layout_engine *ea, embi_document *da_doc, embi_layout_engine *eb, embi_document *db_doc,
                      const char *what, const char *against)
{
    embi_sb da = {0}, db = {0};
    embi_layout_dump(ea, da_doc, &da);
    embi_layout_dump(eb, db_doc, &db);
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
        printf("  after %s the layout differs from %s at dump line %u\n", what, against, line);
    }
    embi_sb_free(&da);
    embi_sb_free(&db);
    return same;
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
    bool same = same_dump(a->eng, a->doc, eng, doc, what, "an uncached one");
    embi_layout_engine_destroy(eng);
    embi_style_forget_document(style, doc);
    embi_document_free(doc);
    embi_css_sheet_unref(sheet);
    embi_style_engine_destroy(style);
    return same;
}

static uint32_t g_fail0;

static lh make(const char *page, float sb)
{
    g_sb = sb;
    embi_incr_set_verify(2);
    g_fail0 = embi_incr_verify_failures();
    embi_layout_config cfg = {nullptr, nullptr, sb};
    return lh_make_cfg(page, strlen(page), "", &cfg);
}

static void done(lh *h)
{
    EMB_CHECK(embi_incr_verify_failures() == g_fail0);
    embi_incr_set_verify(0);
    lh_free(h);
}

static void drag(lh *h, int lw)
{
    char st[48];
    SDL_snprintf(st, sizeof st, "--lw:%dpx", lw);
    set_attr(h, embi_document_element(h->doc), "style", st);
}

/* What a run of the shortcuts did. */
typedef struct counts {
    uint32_t elastic, fit, misses;
} counts;

/* A page dragged through widths, with a twin whose layouts run with the elastic entries off: after each layout both equal
 * the reference, and each other. Returns the sum of the elastic hits of the runs after the first (*per gets each run's). */
static counts drag_twins(const char *page, float sb, const int *lws, size_t n, counts *per)
{
    counts sum = {0, 0, 0};
    lh h = make(page, sb);
    lh t = make(page, sb);
    for (size_t i = 0; i < n; i++) {
        char what[64];
        SDL_snprintf(what, sizeof what, "the drag to %dpx", lws[i]);
        drag(&h, lws[i]);
        (void)embi_layout_document(h.eng, h.doc);
        const embi_lay_doc *ld = state(&h);
        counts c = {ld->lc_elastic, ld->lc_fit_free, ld->lc_misses};
        EMB_CHECK(embi_lay_lc_consistent(ld));
        EMB_CHECK(matches_uncached(&h, page, what));
        drag(&t, lws[i]);
        embi_lay_lc_set_elastic(false);
        (void)embi_layout_document(t.eng, t.doc);
        embi_lay_lc_set_elastic(true);
        EMB_CHECK(state(&t)->lc_elastic == 0 && state(&t)->lc_fit_free == 0);
        EMB_CHECK(same_dump(h.eng, h.doc, t.eng, t.doc, what, "the layout without elastic entries"));
        if (i > 0) {
            sum.elastic += c.elastic;
            sum.fit += c.fit;
            sum.misses += state(&t)->lc_misses - c.misses; /* (the misses the shortcut saved) */
        }
        if (per != nullptr) {
            per[i] = c;
        }
    }
    done(&t);
    done(&h);
    return sum;
}

#define N(a) (sizeof(a) / sizeof((a)[0]))

static const int k_lws[] = {300, 340, 280, 360, 300, 420, 260};

/* ------------------------------------------------------------------ the shortcuts taken */

/* A flex row at the fill width of a block whose width the drag sets, its items inflexible and narrower than it: its layout
 * is given back at each new width, with its own width, its overflow and its children as a layout at that width gives. */
EMB_TEST(a_flex_row_at_its_fill_width_is_given_back_at_another_width)
{
    static const char *page =
        "<style>:root{--lw:300px} body{margin:0;font-size:13px;display:flex;flex-direction:column;align-items:flex-start} #c{width:var(--lw)} "
        ".row{display:flex;gap:4px;padding:2px 5px 2px 3px;border:1px solid;border-right-width:3px;margin:0 7px 0 2px;"
        "align-items:center} .row>b{width:20px;height:12px} .row>i{padding:0 3px}</style>"
        "<div id=c><div class=row><span>one</span><b></b><i>two words</i><span>x</span></div>"
        "<div class=row style='margin-left:auto;width:auto'><span>auto margin</span></div>"
        "<div class=row><div class=row><span>inner</span></div><b></b></div></div>";
    const counts c = drag_twins(page, 0.0f, k_lws, N(k_lws), nullptr);
    printf("  elastic hits %u, misses saved %u\n", c.elastic, c.misses);
    EMB_CHECK(c.elastic >= 2 * (N(k_lws) - 2)); /* (the run back at 300px gets the entries of the first) */
    EMB_CHECK(c.misses > 0);
}

/* Flex rows at a set width: grid items stretched in tracks the drag resizes, and the stretched items of a flex column. */
EMB_TEST(a_flex_row_at_a_set_width_is_given_back_at_another_width)
{
    static const char *page =
        "<style>:root{--lw:300px} body{margin:0;font-size:13px;display:flex;flex-direction:column;align-items:flex-start} "
        "#g{display:grid;width:900px;grid-template-columns:var(--lw) 4px minmax(0,1fr)} "
        ".row{display:flex;gap:2px;padding:1px 4px;border-left:2px solid} "
        "#col{display:flex;flex-direction:column;width:var(--lw)}</style>"
        "<div id=g><div class=row><span>left</span><span>tab</span></div><div></div>"
        "<div class=row><span>right</span><span>tab</span><span>tool</span></div></div>"
        "<div id=col><div class=row><span>in a column</span></div><div class=row><b>x</b></div></div>";
    const counts c = drag_twins(page, 0.0f, k_lws, N(k_lws), nullptr);
    printf("  elastic hits %u, misses saved %u\n", c.elastic, c.misses);
    EMB_CHECK(c.elastic >= 4 * (N(k_lws) - 2));
}

/* Boxes sized to fit, at their max-content width, below a box the drag resizes (floats, an inline-block, the items of a
 * flex column aligned at the start): their layouts hold at every available width that fits them. */
EMB_TEST(a_box_sized_to_fit_at_its_max_content_width_is_given_back_at_another_available_width)
{
    static const char *page =
        "<style>:root{--lw:300px} body{margin:0;font-size:13px;display:flex;flex-direction:column;align-items:flex-start} #c{width:var(--lw)} "
        ".f{float:left;padding:2px;border:1px solid} .ib{display:inline-block;margin-left:3px} "
        "#col{display:flex;flex-direction:column;align-items:flex-start;width:var(--lw)}</style>"
        "<div id=c><div class=f>a float<div>with lines</div></div><div class=f style='display:flex'><span>flex</span>"
        "<span>float</span></div><span class=ib><b>inline block</b></span></div>"
        "<div id=col><div>start item</div><div style='display:grid;grid-template-columns:auto auto'><span>a</span>"
        "<span>b</span></div></div>";
    const counts c = drag_twins(page, 0.0f, k_lws, N(k_lws), nullptr);
    printf("  given back at another available width %u, misses saved %u\n", c.fit, c.misses);
    EMB_CHECK(c.fit >= 3 * (N(k_lws) - 2));
}

/* The rows of a list positioned against a box whose width follows the drag (left: 0; right: 0), as the editor's hierarchy
 * lays them out from the final pass: each row's layout is given back at the new width. */
EMB_TEST(positioned_rows_of_a_resized_list_are_given_back_at_another_width)
{
    static const char *page =
        "<style>:root{--lw:300px} body{margin:0;font-size:13px;display:flex;flex-direction:column;align-items:flex-start} #c{width:var(--lw);position:relative;height:200px} "
        ".r{position:absolute;left:0;right:0;height:20px;display:flex;align-items:center;gap:4px;padding-left:6px}"
        "</style><div id=c><div class=r style='top:0'><b>v</b><span>row one</span></div>"
        "<div class=r style='top:20px'><b>v</b><span>row two</span></div>"
        "<div class=r style='top:40px'><b>v</b><span>row three</span></div></div>";
    const counts c = drag_twins(page, 0.0f, k_lws, N(k_lws), nullptr);
    printf("  elastic hits %u\n", c.elastic);
    EMB_CHECK(c.elastic >= 3 * (N(k_lws) - 2));
}

/* The automatic minimum of column items with a specified height: not measured while the column grows them, measured once
 * it shrinks them (the items with tall content keep their height, the others shrink to their content), equal to the
 * layout that measures it first. */
EMB_TEST(the_automatic_minimum_of_a_column_item_is_measured_when_its_line_shrinks)
{
    static const char *page =
        "<style>:root{--lw:300px} body{margin:0;font-size:13px} "
        "#col{display:flex;flex-direction:column;height:var(--lw);width:120px} #col>div{height:40px;border:1px solid} "
        "#col>.big{height:30px;line-height:20px} #col>.mx{max-height:25px}</style>"
        "<div id=col><div>short</div><div class=big>tall content that wraps over lines</div><div>x</div>"
        "<div class=mx>max</div><div style='flex:none'>fixed</div><div style='flex-basis:50px'>basis</div></div>";
    static const int hs[] = {300, 260, 120, 60, 200, 100, 300};
    lh h = make(page, 0.0f);
    lh t = make(page, 0.0f);
    uint32_t lazy = 0, exact = 0, lazy_grow = 0, exact_grow = 0;
    for (size_t i = 0; i < N(hs); i++) {
        char what[64];
        SDL_snprintf(what, sizeof what, "the column at %dpx", hs[i]);
        const uint32_t l0 = state(&h)->flex_min_lazy, e0 = state(&h)->flex_min_exact;
        drag(&h, hs[i]);
        (void)embi_layout_document(h.eng, h.doc);
        const uint32_t dl = state(&h)->flex_min_lazy - l0, de = state(&h)->flex_min_exact - e0;
        EMB_CHECK(matches_uncached(&h, page, what));
        drag(&t, hs[i]);
        embi_lay_flex_set_min_lazy(false);
        const uint32_t tl0 = state(&t)->flex_min_lazy;
        (void)embi_layout_document(t.eng, t.doc);
        EMB_CHECK(state(&t)->flex_min_lazy == tl0);
        embi_lay_flex_set_min_lazy(true);
        EMB_CHECK(same_dump(h.eng, h.doc, t.eng, t.doc, what, "the layout that measures the minimum first"));
        lazy += dl;
        exact += de;
        if (hs[i] >= 260) {
            lazy_grow += dl;
            exact_grow += de;
        }
    }
    printf("  minimums not measured first %u, measured by a shrinking line %u\n", lazy, exact);
    EMB_CHECK(lazy_grow > 0);
    EMB_CHECK(exact_grow == 0);
    EMB_CHECK(exact > 0 && exact < lazy);
    done(&t);
    done(&h);
}

/* ------------------------------------------------------------------ the shortcuts not taken */

/* Rows like the first test's, each with one item that reads the row's size or its own content in a way the row's width
 * changes: none of them is given back at another width, and every layout equals the reference. */
EMB_TEST(rows_whose_items_read_the_width_are_not_given_back_at_another_width)
{
    static const char *const items[] = {
        "<span style='width:30%'>pct width</span>",
        "<span style='height:50%'>pct height</span>",
        "<span style='width:min-content'>min content</span>",
        "<span style='width:max-content'>max content</span>",
        "<span style='width:fit-content'>fit content</span>",
        "<span style='min-width:10%'>pct min</span>",
        "<span style='max-width:calc(50% - 2px)'>calc max</span>",
        "<span style='aspect-ratio:2/1'>ratio</span>",
        "<span style='flex-basis:30%'>pct basis</span>",
        "<span style='flex-grow:1'>grows</span>",
        "<span style='margin-left:auto'>auto margin</span>",
        "<span style='padding-left:5%'>pct padding</span>",
        "<span style='width:10cqw'>container unit</span>",
        "<span style='display:table'>table</span>",
        "<img style='width:20px;height:10px'>",
    };
    for (size_t i = 0; i < N(items); i++) {
        char page[640];
        SDL_snprintf(page, sizeof page,
                     "<style>:root{--lw:300px} body{margin:0;font-size:13px;display:flex;flex-direction:column;align-items:flex-start;height:300px} #c{width:var(--lw);height:50px}"
                     " .row{display:flex;gap:4px;height:30px}</style><div id=c><div class=row><span>one</span>%s</div>"
                     "</div>",
                     items[i]);
        const counts c = drag_twins(page, 0.0f, k_lws, N(k_lws), nullptr);
        if (c.elastic != 0) {
            printf("  given back with %s\n", items[i]);
        }
        EMB_CHECK(c.elastic == 0);
    }
}

/* Rows of their own that read the width: a percentage width, a content keyword, an aspect ratio, a justify-content that
 * moves the items, a percentage gap, rtl, a wrapping row and a column, a scroll container, a container. */
EMB_TEST(rows_that_read_their_width_are_not_given_back_at_another_width)
{
    static const char *const rows[] = {
        "width:80%",          "width:max-content",       "min-width:50%",        "max-width:90%",
        "aspect-ratio:8/1",   "justify-content:center",  "justify-content:end", "column-gap:2%",
        "direction:rtl",      "flex-wrap:wrap",          "flex-direction:column", "overflow:auto",
        "container-type:inline-size", "flex-direction:row-reverse", "margin-left:5%", "padding-right:3%",
    };
    for (size_t i = 0; i < N(rows); i++) {
        char page[640];
        SDL_snprintf(page, sizeof page,
                     "<style>:root{--lw:300px} body{margin:0;font-size:13px;display:flex;flex-direction:column;align-items:flex-start} #c{width:var(--lw)} "
                     ".row{display:flex;gap:4px;height:30px;%s}</style><div id=c><div class=row><span>one</span>"
                     "<span>two</span></div></div>",
                     rows[i]);
        const counts c = drag_twins(page, 10.0f, k_lws, N(k_lws), nullptr);
        if (c.elastic != 0) {
            printf("  given back with %s\n", rows[i]);
        }
        EMB_CHECK(c.elastic == 0);
    }
}

/* Text that fits at one width and wraps at the next: the row is not given back at the narrow width (its items would
 * shrink), and is again once it fits. */
EMB_TEST(a_row_whose_text_wraps_at_the_new_width_is_not_given_back)
{
    static const char *page = "<style>:root{--lw:400px} body{margin:0;font-size:13px;display:flex;flex-direction:column;align-items:flex-start} #c{width:var(--lw)} "
                              ".row{display:flex;gap:4px}</style><div id=c><div class=row><span>one</span>"
                              "<span>words that wrap when the row is narrow</span></div></div>";
    static const int lws[] = {400, 420, 120, 90, 430, 450};
    counts per[N(lws)];
    (void)drag_twins(page, 0.0f, lws, N(lws), per);
    EMB_CHECK(per[1].elastic > 0); /* it fits (the measure and the layout) */
    EMB_CHECK(per[2].elastic == 0); /* it wraps */
    EMB_CHECK(per[3].elastic == 0);
    EMB_CHECK(per[5].elastic > 0); /* (and per[4], from the entry of 400px) */
}

/* Positioned boxes: a row with a child positioned against it (its static position and insets read the row's width), and
 * a positioned row whose text wraps when its containing block narrows. */
EMB_TEST(positioned_boxes_against_a_resized_box_are_not_given_back)
{
    static const char *page =
        "<style>:root{--lw:300px} body{margin:0;font-size:13px;display:flex;flex-direction:column;align-items:flex-start} #c{width:var(--lw);position:relative;height:100px} "
        ".row{display:flex;gap:4px;position:relative;height:20px} .a{position:absolute;right:0;top:0} "
        ".p{position:absolute;left:0;right:0;top:40px;display:flex}</style>"
        "<div id=c><div class=row><span>one</span><b class=a>abs</b></div>"
        "<div class=p><span>a positioned row of words that wrap</span></div></div>";
    static const int lws[] = {300, 340, 120, 100, 300};
    counts per[N(lws)];
    (void)drag_twins(page, 0.0f, lws, N(lws), per);
    EMB_CHECK(per[1].elastic == 1); /* only the positioned row, while it fits */
    EMB_CHECK(per[1].fit == 1);     /* (the box positioned in the row, sized to fit: its layout holds) */
    EMB_CHECK(per[2].elastic == 0);
    EMB_CHECK(per[3].elastic == 0);
}

/* A scroll container whose vertical scrollbar appears when the drag narrows it (its text wraps over more lines) and goes
 * when it widens: the rows inside follow the width the scrollbar leaves, equal to the reference. */
EMB_TEST(a_scrollbar_that_appears_and_goes_gives_its_rows_the_width_it_leaves)
{
    static const char *page =
        "<style>:root{--lw:300px} body{margin:0;font-size:13px;display:flex;flex-direction:column;align-items:flex-start} #s{width:var(--lw);height:60px;overflow:auto} "
        ".row{display:flex;gap:4px;height:14px}</style><div id=s><div class=row><span>row</span></div>"
        "<div>words words words words words words words words</div><div class=row><span>row two</span></div></div>";
    static const int lws[] = {400, 420, 100, 90, 400, 120, 430};
    counts per[N(lws)];
    lh h = make(page, 10.0f);
    bool seen_bar = false, seen_none = false;
    for (size_t i = 0; i < N(lws); i++) {
        drag(&h, lws[i]);
        (void)embi_layout_document(h.eng, h.doc);
        const embi_box *s = (const embi_box *)by_id(&h, "s")->box;
        EMB_REQUIRE(s != nullptr);
        if ((s->flags2 & EMBI_BF2_VGUT) != 0) {
            seen_bar = true;
        } else {
            seen_none = true;
        }
    }
    done(&h);
    EMB_CHECK(seen_bar && seen_none);
    const counts c = drag_twins(page, 10.0f, lws, N(lws), per);
    printf("  elastic hits %u\n", c.elastic);
}

/* Grids whose number of columns follows the width (auto-fill and auto-fit), with rows in their items. */
EMB_TEST(auto_fill_and_auto_fit_grids_are_not_given_back_at_another_width)
{
    static const char *page =
        "<style>:root{--lw:300px} body{margin:0;font-size:13px;display:flex;flex-direction:column;align-items:flex-start} #c{width:var(--lw)} "
        ".g{display:grid;grid-template-columns:repeat(auto-fill,60px)} "
        ".h{display:grid;grid-template-columns:repeat(auto-fit,minmax(50px,1fr));justify-items:start}</style>"
        "<div id=c><div class=g><span>a</span><span>b</span><span>c</span><span>d</span><span>e</span></div>"
        "<div class=h><span>a</span><span>b</span><span>c</span></div></div>";
    const counts c = drag_twins(page, 0.0f, k_lws, N(k_lws), nullptr);
    printf("  elastic hits %u, given back at another available width %u\n", c.elastic, c.fit);
    EMB_CHECK(c.elastic == 0);
}

/* A container query on the dock: its rows change style when the dock crosses the query's width, and use container
 * units; the dock itself, a query container, is never given back at another width. */
EMB_TEST(a_container_query_on_the_dock_equals_the_reference)
{
    static const char *page =
        "<style>:root{--lw:300px} body{margin:0;font-size:13px;display:flex;flex-direction:column;align-items:flex-start} "
        ".dock{width:var(--lw);container-type:inline-size;display:flex} "
        ".row{display:flex;gap:4px} .row>b{padding-left:4cqw} "
        "@container (min-width:330px){.row>span{padding:0 20px}}</style>"
        "<div class=dock><div class=row><span>one</span><b>u</b></div></div>";
    const counts c = drag_twins(page, 0.0f, k_lws, N(k_lws), nullptr);
    printf("  elastic hits %u\n", c.elastic);
    EMB_CHECK(c.elastic == 0);
}

/* contain: size on a row (its size does not depend on its content): it may be given back; the layouts equal the
 * reference either way. */
EMB_TEST(a_row_with_contain_size_equals_the_reference)
{
    static const char *page = "<style>:root{--lw:300px} body{margin:0;font-size:13px;display:flex;flex-direction:column;align-items:flex-start} #c{width:var(--lw)} "
                              ".row{display:flex;gap:4px;contain:size;height:20px}</style>"
                              "<div id=c><div class=row><span>one</span><span>two</span></div></div>";
    const counts c = drag_twins(page, 0.0f, k_lws, N(k_lws), nullptr);
    printf("  elastic hits %u\n", c.elastic);
}

/* Column items whose minimum must be measured first: an aspect ratio, a scroll container below, a table, calc-size() on
 * the min-height, an auto height; the minimum is measured with the item prepared, as before. */
EMB_TEST(column_items_whose_minimum_cannot_wait_are_measured_first)
{
    static const char *const items[] = {
        "<div style='height:40px;aspect-ratio:2/1'>ratio</div>",
        "<div style='height:40px'><div style='overflow:auto;height:30px'>scroll</div></div>",
        "<div style='height:40px;display:table'>table</div>",
        "<div style='height:40px;min-height:calc-size(auto, size)'>calc-size</div>",
        "<div>auto height</div>",
        "<div style='height:40px;flex-basis:10px'>small basis</div>",
    };
    for (size_t i = 0; i < N(items); i++) {
        char page[512];
        SDL_snprintf(page, sizeof page,
                     "<style>:root{--lw:300px} body{margin:0;font-size:13px} "
                     "#col{display:flex;flex-direction:column;height:var(--lw);width:120px}</style><div id=col>%s</div>",
                     items[i]);
        lh h = make(page, 10.0f);
        const uint32_t l0 = state(&h)->flex_min_lazy;
        static const int hs[] = {300, 20, 200};
        for (size_t j = 0; j < N(hs); j++) {
            drag(&h, hs[j]);
            (void)embi_layout_document(h.eng, h.doc);
            EMB_CHECK(matches_uncached(&h, page, items[i]));
        }
        if (state(&h)->flex_min_lazy != l0) {
            printf("  not measured first: %s\n", items[i]);
        }
        EMB_CHECK(state(&h)->flex_min_lazy == l0);
        done(&h);
    }
}

EMB_TEST_MAIN()
