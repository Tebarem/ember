/*
 * The row sizing of a grid without the measuring layouts it does not read (src/layout/grid.c row_skip): an item whose rows
 * are all fixed (a fixed minimum and a fixed or flexible maximum against a definite height), or whose row is the one auto
 * row that stretches to a definite height while the item's minimum contribution is its own edges, is not laid out at an
 * auto height to size the rows; it is laid out once, in its area.
 *
 * The oracle is the layout without the shortcut (embi_lay_set_grid_row_skip_enabled(false)) and the layout from nothing
 * without the shortcut and with the cache off: on generated pages (fixed, fr, minmax, auto, min-content, max-content,
 * fit-content and percentage rows, items that are blocks, flex and grid containers, text, scroll containers with classic
 * scrollbars of 8 to 18 pixels, items with an aspect ratio, size containment, percentage and calc heights, wrappers of a
 * definite height, absolutely positioned children of the grid, baseline-aligned items, spans, gaps and column flow), the
 * geometry of every fragment (exact floats) and the client and scroll sizes of every element are the same. The counter
 * embi_lay_doc.grid_row_skips says the shortcut was taken.
 */
#include "layout_harness.h"

#include <stdio.h>

static embi_str S(const char *s)
{
    return (embi_str){s, (uint32_t)strlen(s)};
}

static embi_lay_doc *state(lh *h)
{
    uint64_t v = 0;
    EMB_CHECK(embi_hashmap_get(h->eng->docs, (uint64_t)(uintptr_t)h->doc, &v));
    return (embi_lay_doc *)(uintptr_t)v;
}

/* ------------------------------------------------------------------ dumps */

/* The fragments of a document (exact floats) and the client and scroll sizes of every element, in tree order: what two
 * documents built from one page are compared by. */
static void dump_shape_of(const embi_frag *f, float ox, float oy, embi_sb *sb)
{
    char line[160];
    float fx = ox + f->x, fy = oy + f->y;
    int n = SDL_snprintf(line, sizeof line, "%d %a %a %a %a\n", (int)f->kind, (double)fx, (double)fy, (double)f->w,
                         (double)f->h);
    if (n > 0) {
        embi_sb_append(sb, (embi_str){line, (uint32_t)((size_t)n < sizeof line ? (size_t)n : sizeof line - 1)});
    }
    for (const embi_frag *k = embi_frag_first(f); k != nullptr; k = k->next) {
        dump_shape_of(k, fx, fy, sb);
    }
}

static void dump_shape(const embi_layout_engine *eng, embi_document *doc, embi_sb *sb)
{
    const embi_frag *root = embi_layout_root(eng, doc);
    if (root != nullptr) {
        dump_shape_of(root, 0, 0, sb);
    }
    embi_element *top = embi_document_element(doc);
    for (embi_node *n = top != nullptr ? &top->base : nullptr; n != nullptr; n = embi_next_in_tree(&top->base, n)) {
        if (n->type != EMBI_NODE_ELEMENT) {
            continue;
        }
        /* (the elements with an id: the root's and the body's client sizes are the viewport's in a document in quirks mode,
         * which the parsed page is and its clone is not) */
        const embi_attr *ia = embi_el_get_attribute((embi_element *)n, S("id"));
        if (ia == nullptr) {
            continue;
        }
        embi_sb id = {0};
        embi_dstr_append_utf8(&id, ia->value);
        float cw = 0, ch = 0, sw = 0, sh = 0;
        bool c = embi_layout_client_size(eng, (embi_element *)n, &cw, &ch);
        bool s = embi_layout_scroll_size(eng, (embi_element *)n, &sw, &sh);
        char line[160];
        int k = SDL_snprintf(line, sizeof line, "el %.*s %d %a %a %d %a %a\n", (int)(id.len < 16 ? id.len : 16),
                             id.data != nullptr ? id.data : "", c, (double)cw, (double)ch, s, (double)sw, (double)sh);
        embi_sb_free(&id);
        if (k > 0) {
            embi_sb_append(sb, (embi_str){line, (uint32_t)((size_t)k < sizeof line ? (size_t)k : sizeof line - 1)});
        }
    }
}

static bool same_sb(const embi_sb *a, const embi_sb *b, const char *what)
{
    bool same = a->len == b->len && (a->len == 0 || memcmp(a->data, b->data, a->len) == 0);
    if (!same) {
        uint32_t line = 1, i = 0;
        while (i < a->len && i < b->len && a->data[i] == b->data[i]) {
            line += a->data[i] == '\n' ? 1u : 0u;
            i++;
        }
        uint32_t sa = i, sb = i;
        while (sa > 0 && a->data[sa - 1] != '\n') {
            sa--;
        }
        while (sb > 0 && b->data[sb - 1] != '\n') {
            sb--;
        }
        uint32_t ea = sa, eb = sb;
        while (ea < a->len && a->data[ea] != '\n') {
            ea++;
        }
        while (eb < b->len && b->data[eb] != '\n') {
            eb++;
        }
        printf("  %s: the dumps differ at line %u: [%.*s] [%.*s]\n", what, line, (int)(ea - sa), a->data + sa,
               (int)(eb - sb), b->data + sb);
    }
    return same;
}

/* The layout of h's document equals the layout of its clone without the shortcut and with the cache off (css: the page's
 * author CSS). */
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
    embi_lay_set_grid_row_skip_enabled(false);
    (void)embi_layout_document(eng, doc);
    embi_lay_set_grid_row_skip_enabled(true);
    embi_lay_set_cache_enabled(was);
    embi_sb da = {0}, db = {0};
    dump_shape(a->eng, a->doc, &da);
    dump_shape(eng, doc, &db);
    bool same = same_sb(&da, &db, what);
    embi_sb_free(&da);
    embi_sb_free(&db);
    embi_layout_engine_destroy(eng);
    embi_style_forget_document(style, doc);
    embi_document_free(doc);
    embi_css_sheet_unref(sheet);
    embi_style_engine_destroy(style);
    return same;
}

/* ------------------------------------------------------------------ generated pages */

static uint32_t g_rng;

static uint32_t rnd(uint32_t n)
{
    g_rng = g_rng * 1664525u + 1013904223u;
    return (g_rng >> 8) % n;
}

typedef struct page {
    char buf[8192];
    size_t len;
} page;

static void put(page *p, const char *fmt, ...) SDL_PRINTF_VARARG_FUNC(2);
static void put(page *p, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = SDL_vsnprintf(p->buf + p->len, sizeof p->buf - p->len, fmt, ap);
    va_end(ap);
    if (n > 0) {
        p->len += (size_t)n < sizeof p->buf - p->len ? (size_t)n : sizeof p->buf - p->len - 1;
    }
}

static const char *pick(const char *const *v, uint32_t n)
{
    return v[rnd(n)];
}

#define PICK(v) pick((v), (uint32_t)(sizeof(v) / sizeof((v)[0])))

static const char *const k_tracks[] = {"40px",       "auto",        "1fr",         "2fr",
                                       "minmax(0,1fr)", "minmax(20px,1fr)", "min-content", "max-content",
                                       "minmax(min-content,1fr)", "minmax(10px,auto)", "fit-content(50px)", "25%",
                                       "minmax(0,auto)", "minmax(30px,60px)", "fit-content(20px)", "minmax(20%,1fr)",
                                       "minmax(10px,max-content)", "minmax(10px,min-content)", "calc(10px + 5%)"};
static const char *const k_heights[] = {"auto", "auto", "120px", "30px", "300px", "200px", "50%", "calc(40px + 10%)"};
static const char *const k_align[] = {"normal", "normal", "stretch", "start", "center", "space-between", "end"};
static const char *const k_self[] = {"normal", "normal", "normal", "stretch", "start", "end", "center", "baseline",
                                     "last baseline", "safe center", "unsafe end"};
static const char *const k_minh[] = {"", "", "min-height:0;", "min-height:0;", "min-height:12px;", "min-height:auto;",
                                     "min-height:0;max-height:20px;", "min-height:min-content;", "min-height:10%;"};
static const char *const k_ovf[] = {"", "", "", "overflow:auto;", "overflow:hidden;", "overflow:scroll;",
                                    "overflow-y:auto;", "overflow:auto;", "overflow-x:auto;", "overflow:clip;"};
static const char *const k_disp[] = {"block", "block", "flex", "flex", "grid", "inline-block", "flow-root", "table",
                                     "flex;flex-direction:column", "grid;grid-template-rows:fit-content(40px) 1fr"};
static const char *const k_hgt[] = {"", "", "", "height:25px;", "height:50%;", "height:0;", "aspect-ratio:2;",
                                    "aspect-ratio:1/2;", "height:calc(100% - 3px);", "aspect-ratio:1;width:30px;",
                                    "contain:size;", "height:120%;", "contain:size;height:calc(50% + 4px);"};
static const char *const k_edges[] = {"", "", "padding:3px;", "border:2px solid;", "padding:1px 2px 5px;border-top:3px solid;",
                                      "margin:4px;", "margin-top:auto;", "padding:0.3px;"};

static void gen_content(page *p, uint32_t depth)
{
    switch (rnd(depth > 1 ? 3u : 8u)) {
    case 0:
        break;
    case 1: {
        uint32_t w = 1 + rnd(18);
        for (uint32_t i = 0; i < w; i++) {
            put(p, "%s ", rnd(3) == 0 ? "wide-word" : "w");
        }
        break;
    }
    case 2:
        put(p, "<div style='height:%upx'></div>", 5 + rnd(80));
        break;
    case 3:
        put(p, "<div style='display:flex;flex-direction:%s;min-height:0'><div style='height:%upx;flex:none'>a</div>"
               "<div style='flex:1;min-height:0;overflow:auto'><div style='height:%upx'></div></div></div>",
            rnd(2) ? "column" : "row", 4 + rnd(30), 10 + rnd(90));
        break;
    case 4:
        put(p, "<div style='display:grid;grid-template-rows:%s %s;height:%s'><div>in</div><div style='%s'>%s</div></div>",
            PICK(k_tracks), PICK(k_tracks), PICK(k_heights), PICK(k_minh), rnd(2) ? "deep text here" : "");
        break;
    case 5:
        put(p, "<span style='display:inline-block;width:%upx;height:%upx'></span> tail", 5 + rnd(60), 5 + rnd(40));
        break;
    case 6:
        put(p, "<div style='display:grid;grid-template-rows:%s calc(10px + 5%%);height:%s'><div>in</div>"
               "<div style='%s'>%s</div></div>",
            PICK(k_tracks), rnd(2) ? "50%" : "calc(100% - 4px)", PICK(k_minh), rnd(2) ? "more text" : "");
        break;
    default:
        put(p, "<div style='height:%s;%s'><div style='height:%s;%s'>", rnd(2) ? "70%" : "40px", PICK(k_ovf),
            rnd(2) ? "200%" : "15px", rnd(2) ? "aspect-ratio:3" : "");
        gen_content(p, depth + 1);
        put(p, "</div></div>");
        break;
    }
}

/* A grid with random tracks and items. Every element has an id. */
static void gen_page(page *p, uint32_t seed)
{
    g_rng = seed * 2654435761u + 17u;
    p->len = 0;
    uint32_t sw = rnd(4) == 0 ? 0u : 8u + rnd(11), sh = rnd(4) == 0 ? 0u : 8u + rnd(11);
    put(p, "<style>body{font-size:13px} ::-webkit-scrollbar{width:%upx;height:%upx}</style><body>", sw, sh);
    bool wrap = rnd(3) == 0; /* (a wrapper of a definite height: percentages of the grid's height resolve) */
    if (wrap) {
        put(p, "<div id=w style='height:%upx;display:%s'>", 60 + rnd(300), rnd(2) ? "block" : "flex;flex-direction:column");
    }
    uint32_t nr = 1 + rnd(3), nc = 1 + rnd(3);
    char rows[200] = "", cols[200] = "";
    size_t rl = 0, cl = 0;
    for (uint32_t i = 0; i < nr; i++) {
        rl += (size_t)SDL_snprintf(rows + rl, sizeof rows - rl, "%s ", PICK(k_tracks));
    }
    for (uint32_t i = 0; i < nc; i++) {
        cl += (size_t)SDL_snprintf(cols + cl, sizeof cols - cl, "%s ", PICK(k_tracks));
    }
    bool none = rnd(4) == 0; /* implicit rows only */
    put(p, "<div id=g style='display:grid;%s%s;grid-template-columns:%s;height:%s;align-content:%s;row-gap:%upx;"
           "column-gap:%upx;width:%upx;position:relative;%s%s%s'>",
        none ? "grid-auto-rows:" : "grid-template-rows:", none ? PICK(k_tracks) : rows, cols, PICK(k_heights),
        PICK(k_align), rnd(3) * 4, rnd(3) * 3, 120 + rnd(300), rnd(3) == 0 ? "padding:5px;border:1px solid;" : "",
        rnd(4) == 0 ? "align-items:start;" : "", rnd(4) == 0 ? "grid-auto-flow:column;" : "");
    uint32_t ni = 1 + rnd(6);
    for (uint32_t i = 0; i < ni; i++) {
        char place[96] = "";
        if (rnd(2) == 0) {
            SDL_snprintf(place, sizeof place, "grid-row:%u / span %u;grid-column:%u / span %u;", 1 + rnd(nr),
                         1 + rnd(2), 1 + rnd(nc), 1 + rnd(2));
        }
        if (rnd(6) == 0) {
            put(p, "<div id=a%u style='position:absolute;%stop:%upx;left:%upx;%s'>", i, place, rnd(30), rnd(30),
                rnd(2) ? "height:30px;width:40px" : "");
            gen_content(p, 1);
            put(p, "</div>");
            continue;
        }
        put(p, "<div id=i%u style='display:%s;%s%s%s%s%salign-self:%s'>", i, PICK(k_disp), place, PICK(k_minh),
            PICK(k_ovf), PICK(k_hgt), PICK(k_edges), PICK(k_self));
        gen_content(p, 1);
        if (rnd(3) == 0) {
            put(p, "<div id=k%u style='%s'>", i, PICK(k_minh));
            gen_content(p, 2);
            put(p, "</div>");
        }
        put(p, "</div>");
    }
    put(p, "</div>%s<div id=after>after</div></body>", wrap ? "</div>" : "");
}

typedef struct run {
    embi_sb dump;
    uint64_t skips;
} run;

static run run_page(const char *html, bool skip)
{
    embi_lay_set_grid_row_skip_enabled(skip);
    lh h = lh_make(html, "");
    run r = {{0}, state(&h)->grid_row_skips};
    dump_shape(h.eng, h.doc, &r.dump);
    lh_free(&h);
    embi_lay_set_grid_row_skip_enabled(true);
    return r;
}

/* Every generated page lays out the same with the shortcut, without it, and from nothing with the cache off; the shortcut
 * is taken by both of its rules on some of them. */
EMB_TEST(generated_grids_lay_out_the_same_with_and_without_the_row_skip)
{
    page *p = SDL_malloc(sizeof *p);
    EMB_REQUIRE(p != nullptr);
    uint32_t pages = 0, skipped_pages = 0, bad = 0;
    uint64_t skips = 0;
    for (uint32_t seed = 1; seed <= 6000; seed++) {
        gen_page(p, seed);
        run on = run_page(p->buf, true);
        run off = run_page(p->buf, false);
        EMB_CHECK_EQ_INT((long long)off.skips, 0);
        char what[64];
        SDL_snprintf(what, sizeof what, "seed %u, with and without the skip", seed);
        if (!same_sb(&on.dump, &off.dump, what)) {
            bad++;
            if (bad < 4) {
                printf("  page: %s\n", p->buf);
            }
        }
        lh h = lh_make(p->buf, "");
        SDL_snprintf(what, sizeof what, "seed %u, against the uncached layout", seed);
        if (!matches_uncached(&h, p->buf, what)) {
            bad++;
        }
        lh_free(&h);
        pages++;
        skipped_pages += on.skips > 0 ? 1u : 0u;
        skips += on.skips;
        embi_sb_free(&on.dump);
        embi_sb_free(&off.dump);
    }
    printf("  %u pages, %u with items whose measuring layout was skipped (%llu items)\n", pages, skipped_pages,
           (unsigned long long)skips);
    EMB_CHECK_EQ_INT(bad, 0);
    EMB_CHECK(skipped_pages > pages / 10u);
    SDL_free(p);
}

/* ------------------------------------------------------------------ the rules, one by one */

typedef struct pair {
    lh on, off;
} pair;

static pair make_pair(const char *html)
{
    pair r;
    embi_lay_set_grid_row_skip_enabled(false);
    r.off = lh_make(html, "");
    embi_lay_set_grid_row_skip_enabled(true);
    r.on = lh_make(html, "");
    return r;
}

static bool pair_same(pair *r, const char *what)
{
    embi_sb a = {0}, b = {0};
    embi_lay_set_grid_row_skip_enabled(false);
    lh_relayout(&r->off);
    embi_lay_set_grid_row_skip_enabled(true);
    lh_relayout(&r->on);
    dump_shape(r->on.eng, r->on.doc, &a);
    dump_shape(r->off.eng, r->off.doc, &b);
    bool same = same_sb(&a, &b, what);
    embi_sb_free(&a);
    embi_sb_free(&b);
    return same;
}

static void pair_free(pair *r)
{
    lh_free(&r->on);
    lh_free(&r->off);
}

static void set_style(lh *h, const char *id, const char *style)
{
    embi_element *el = lh_id(h, id);
    EMB_REQUIRE(el != nullptr);
    EMB_REQUIRE(embi_el_set_attribute(el, S("style"), embi_dstr_from_utf8(h->doc->slab, S(style))) == EMBI_DOM_OK);
    embi_style_resolve_document(h->style, h->doc);
}

static float height_of(lh *h, const char *id)
{
    embi_rectf r = {0};
    embi_element *el = lh_id(h, id);
    EMB_CHECK(el != nullptr && embi_layout_border_box(h->eng, el, &r));
    return r.h;
}

/* The page of the editor: a body grid of a bar, a flexible middle and a status line, a workspace grid whose columns a drag
 * sets, and docks that clip and do not grow with their content. Every row is fixed or flexible against the definite height,
 * or the one auto row stretched: no item is measured for its height. A drag lays out the workspace again; the docks'
 * contents change size. */
static const char *k_editor =
    "<style>:root{--lw:220px} html,body{margin:0;height:100%} "
    "body{display:grid;grid-template-rows:34px minmax(0,1fr) 22px;height:400px} "
    ".ws{display:grid;grid-template-columns:var(--lw) 4px minmax(0,1fr);min-height:0} "
    ".main{display:grid;grid-template-rows:minmax(0,1fr) 120px;min-height:0} "
    ".top{display:grid;grid-template-columns:1fr 1fr;min-height:0} "
    ".dock{display:flex;flex-direction:column;min-height:0;overflow:hidden;border:1px solid;padding:2px} "
    ".tree{flex:1;overflow:auto;position:relative} .tabs{flex:none;height:22px} .row{position:absolute;left:0;right:0}"
    "</style>"
    "<body><div id=bar>bar</div>"
    "<div class=ws id=ws><div class=dock id=left><div class=tabs>t</div><div class=tree id=tree>"
    "<div class=row style='top:0'>one</div><div class=row style='top:20px'>two</div>"
    "<div id=tall style='height:900px'></div></div></div>"
    "<div id=split></div>"
    "<div class=main><div class=top><div class=dock id=d1>a b c</div><div class=dock id=d2>x</div></div>"
    "<div class=dock id=log>log</div></div></div>"
    "<div id=status>status</div></body>";

EMB_TEST(the_editor_grids_size_their_rows_without_measuring_the_items)
{
    pair r = make_pair(k_editor);
    const uint64_t s0 = state(&r.on)->grid_row_skips;
    EMB_CHECK(s0 > 0);
    EMB_CHECK(pair_same(&r, "the first layout"));
    for (int i = 0; i < 12; i++) {
        char css[64];
        SDL_snprintf(css, sizeof css, "--lw:%dpx", 150 + i * 13);
        embi_element *root = embi_document_element(r.on.doc);
        EMB_REQUIRE(root != nullptr);
        EMB_REQUIRE(embi_el_set_attribute(root, S("style"), embi_dstr_from_utf8(r.on.doc->slab, S(css))) == EMBI_DOM_OK);
        embi_style_resolve_document(r.on.style, r.on.doc);
        root = embi_document_element(r.off.doc);
        EMB_REQUIRE(root != nullptr);
        EMB_REQUIRE(embi_el_set_attribute(root, S("style"), embi_dstr_from_utf8(r.off.doc->slab, S(css))) == EMBI_DOM_OK);
        embi_style_resolve_document(r.off.style, r.off.doc);
        if (i == 6) {
            /* a dock's content grows past it: the dock still does not grow (its minimum is its edges) */
            set_style(&r.on, "d1", "height:auto");
            set_style(&r.off, "d1", "height:auto");
        }
        char what[48];
        SDL_snprintf(what, sizeof what, "drag step %d", i);
        EMB_CHECK(pair_same(&r, what));
        EMB_CHECK(matches_uncached(&r.on, k_editor, what));
    }
    EMB_CHECK(state(&r.on)->grid_row_skips > s0);
    EMB_CHECK_EQ_INT((long long)state(&r.off)->grid_row_skips, 0);
    pair_free(&r);
}

/* Items that change size in a grid whose rows the shortcut sizes: a fixed row, a flexible row against the definite height,
 * and the one stretched auto row. The rows keep their size; the items are laid out in them again. */
EMB_TEST(items_that_change_size_in_skipped_rows_lay_out_as_without_the_skip)
{
    static const char *pages[] = {
        "<style>#g{display:grid;grid-template-rows:30px minmax(0,1fr) 2fr;height:300px;width:200px}</style>"
        "<div id=g><div id=a>a</div><div id=b style='min-height:0'>b</div><div id=c>c</div></div>",
        "<style>#g{display:grid;grid-template-columns:1fr 1fr;height:150px;width:200px}</style>"
        "<div id=g><div id=a style='min-height:0;padding:3px'>a</div><div id=b style='overflow:auto'>b</div></div>",
        "<style>#g{display:grid;grid-template-rows:auto;grid-template-columns:1fr 2fr;height:150px;width:200px;row-gap:4px}</style>"
        "<div id=g><div id=a style='min-height:0;display:flex'>a</div><div id=b style='overflow:hidden;display:grid'>"
        "b</div><div id=c style='position:absolute;top:3px'>c</div></div>",
    };
    static const char *grow[] = {"height:500px", "min-height:0;height:20px", "padding:40px 0", "min-height:0;font-size:60px",
                                 "overflow:auto;height:700px"};
    for (uint32_t pi = 0; pi < sizeof pages / sizeof pages[0]; pi++) {
        pair r = make_pair(pages[pi]);
        const uint64_t s0 = state(&r.on)->grid_row_skips;
        EMB_CHECK(s0 > 0);
        for (uint32_t gi = 0; gi < sizeof grow / sizeof grow[0]; gi++) {
            const char *id = gi % 2 == 0 ? "a" : "b";
            set_style(&r.on, id, grow[gi]);
            set_style(&r.off, id, grow[gi]);
            char what[64];
            SDL_snprintf(what, sizeof what, "page %u, change %u", pi, gi);
            EMB_CHECK(pair_same(&r, what));
            EMB_CHECK(matches_uncached(&r.on, pages[pi], what));
        }
        pair_free(&r);
    }
}

/* What the shortcut does not take: a row whose size an item's height decides. Each grid here has an item whose measuring
 * layout counts (an auto minimum on a visible item, a min-content or auto row with another, an item aligned to the
 * baseline, an indefinite height, a replaced element, a spanned intrinsic track); the counter stays at zero for it and the
 * layout is what it was. */
EMB_TEST(rows_that_read_an_item_height_measure_the_item)
{
    static const char *pages[] = {
        /* the one auto row, but the item's minimum is its content */
        "<div style='display:grid;height:100px;width:200px'><div>tall<br>tall<br>tall<br>tall<br>tall<br>tall<br>tall</div></div>",
        /* auto rows but more than one */
        "<div style='display:grid;grid-template-rows:auto auto;height:100px;width:200px'><div style='min-height:0'>a</div>"
        "<div style='min-height:0'>b</div></div>",
        /* min-content row */
        "<div style='display:grid;grid-template-rows:min-content;height:100px;width:200px'><div style='min-height:0'>a</div></div>",
        /* an fr row against an indefinite height */
        "<div style='display:grid;grid-template-rows:1fr;width:200px'><div style='min-height:0'>a</div></div>",
        /* baseline alignment */
        "<div style='display:grid;grid-template-rows:30px;height:100px;width:200px'><div style='align-self:baseline'>a</div></div>",
        /* align-content start: the auto row does not stretch */
        "<div style='display:grid;height:100px;width:200px;align-content:start'><div style='min-height:0'>a</div></div>",
        /* a replaced item */
        "<div style='display:grid;height:100px;width:200px'><svg width=30 height=200 style='min-height:0'></svg></div>",
        /* an item with an explicit minimum above its edges */
        "<div style='display:grid;height:100px;width:200px'><div style='min-height:5px'>a</div></div>",
        /* a subgrid in the columns (it measures against this grid's columns) */
        "<div style='display:grid;grid-template-columns:50px 70px;height:100px;width:200px'><div style='display:grid;"
        "grid-template-columns:subgrid;grid-column:span 2;min-height:0'><div>a</div><div>b b b b b b</div></div></div>",
        /* a minmax with an auto maximum */
        "<div style='display:grid;grid-template-rows:minmax(10px,auto);height:100px;width:200px'><div style='min-height:0'>"
        "a</div></div>",
    };
    for (uint32_t i = 0; i < sizeof pages / sizeof pages[0]; i++) {
        pair r = make_pair(pages[i]);
        char what[32];
        SDL_snprintf(what, sizeof what, "page %u", i);
        if (state(&r.on)->grid_row_skips != 0) {
            printf("  page %u took the shortcut\n", i);
        }
        EMB_CHECK_EQ_INT((long long)state(&r.on)->grid_row_skips, 0);
        EMB_CHECK(pair_same(&r, what));
        pair_free(&r);
    }
}

/* The one auto row that stretches ends at the definite height whatever the items' heights, and at its base size when the
 * items' minimum contributions are larger than the height (grid_track.c finish_definite). */
EMB_TEST(the_one_stretched_auto_row_ends_at_the_space_or_at_its_base_size)
{
    pair r = make_pair("<div id=g style='display:grid;grid-template-columns:1fr 1fr;height:100px;width:200px'>"
                       "<div id=a style='min-height:0'>a<br>b<br>c<br>d<br>e<br>f<br>g<br>h<br>i<br>j</div>"
                       "<div id=b style='min-height:0;height:20px'>b</div></div>");
    EMB_CHECK(state(&r.on)->grid_row_skips >= 2u);
    EMB_CHECK(pair_same(&r, "row at the space"));
    /* two items in the one row: each is stretched to the row's height, which is the grid's */
    EMB_CHECK(height_of(&r.on, "a") == 100.0f);
    EMB_CHECK(height_of(&r.on, "b") == 20.0f);
    /* an item whose minimum is larger than the space: the row takes it, not the space */
    set_style(&r.on, "b", "min-height:0;padding-top:130px;height:0");
    set_style(&r.off, "b", "min-height:0;padding-top:130px;height:0");
    EMB_CHECK(pair_same(&r, "row at its base size"));
    EMB_CHECK(height_of(&r.on, "a") == 130.0f);
    /* the minimum contribution is the item's margin box: its edges and its margins */
    set_style(&r.on, "b", "min-height:0;padding-top:60px;height:0;margin:70px 0 5px");
    set_style(&r.off, "b", "min-height:0;padding-top:60px;height:0;margin:70px 0 5px");
    EMB_CHECK(pair_same(&r, "row at the item's margin box"));
    EMB_CHECK(height_of(&r.on, "a") == 135.0f);
    pair_free(&r);
}

/* The scrollbar gutters of a scroll container item in a skipped row (it was measured before, and its gutters came from the
 * measuring layout): the final layout finds them from its own content. */
EMB_TEST(scroll_container_items_in_skipped_rows_keep_their_gutters)
{
    static const char *page_html =
        "<style>::-webkit-scrollbar{width:10px;height:10px} .s{overflow:auto;min-height:0}</style>"
        "<div id=g style='display:grid;grid-template-rows:40px minmax(0,1fr);grid-template-columns:100px 1fr;height:200px;"
        "width:300px'><div class=s id=a><div style='height:300px;width:150px'></div></div><div class=s id=b>"
        "<div id=bb style='height:10px'></div></div><div class=s id=c style='grid-column:span 2'>"
        "<div style='height:30px;width:500px'></div></div></div>";
    pair r = make_pair(page_html);
    EMB_CHECK(state(&r.on)->grid_row_skips > 0);
    EMB_CHECK(pair_same(&r, "the first layout"));
    EMB_CHECK(matches_uncached(&r.on, page_html, "the first layout"));
    set_style(&r.on, "bb", "height:400px");
    set_style(&r.off, "bb", "height:400px");
    EMB_CHECK(pair_same(&r, "b overflows"));
    EMB_CHECK(matches_uncached(&r.on, page_html, "b overflows"));
    set_style(&r.on, "bb", "height:4px");
    set_style(&r.off, "bb", "height:4px");
    EMB_CHECK(pair_same(&r, "b fits again"));
    EMB_CHECK(matches_uncached(&r.on, page_html, "b fits again"));
    pair_free(&r);
}

/* Scroll containers in skipped rows whose final layout once depended on what their measuring layout had left behind (an
 * overflow: auto box starts from the scrollbar gutters its last layout needed): a box whose height follows its width
 * (aspect-ratio) and its gutter, and a flex item of a size container whose content asks for more room than it has. */
EMB_TEST(scroll_containers_in_skipped_rows_lay_out_as_when_measured)
{
    static const char *pages[] = {
        "<style>::-webkit-scrollbar{width:10px;height:0px}</style><body style='margin:0'><div id=g style='display:grid;"
        "width:140px;grid-template-rows:100px;grid-template-columns:1fr'><div id=i0 style='overflow:auto;aspect-ratio:1/2;"
        "align-self:center'><div style='height:10px'></div></div></div></body>",
        "<style>::-webkit-scrollbar{width:10px;height:0px}</style><body style='margin:0'><div id=g style='display:grid;"
        "width:140px;grid-template-rows:100px;grid-template-columns:1fr'><div id=i0 style='overflow:auto;aspect-ratio:1/2;"
        "align-self:start'><div style='height:10px'></div></div></div></body>",
        "<style>::-webkit-scrollbar{width:10px;height:0px}</style><body style='margin:0'><div id=g style='display:grid;"
        "width:140px;grid-template-rows:100px;grid-template-columns:auto'><div id=i0 style='overflow:auto;aspect-ratio:1/2;"
        "align-self:center'><div style='height:10px'></div></div></div></body>",
        "<style>body{font-size:13px} ::-webkit-scrollbar{width:10px;height:10px}</style><body><div id=g style='display:grid;"
        "height:30px;grid-template-rows:minmax(0,1fr);grid-template-columns:minmax(10px,max-content) minmax(20%,1fr) "
        "minmax(10px,min-content);grid-auto-flow:column'><div id=i0 style='display:flex;min-height:min-content;overflow:auto;"
        "height:calc(100% - 3px);contain:size;align-self:safe center'><div id=k0 style='display:grid;grid-template-rows:"
        "fit-content(50px) calc(10px + 5%);height:50%'><div>in</div><div style='min-height:min-content'></div></div></div>"
        "</div></body>",
    };
    for (uint32_t i = 0; i < sizeof pages / sizeof pages[0]; i++) {
        pair r = make_pair(pages[i]);
        char what[32];
        SDL_snprintf(what, sizeof what, "page %u", i);
        EMB_CHECK(state(&r.on)->grid_row_skips > 0);
        EMB_CHECK(pair_same(&r, what));
        EMB_CHECK(matches_uncached(&r.on, pages[i], what));
        pair_free(&r);
    }
}

EMB_TEST_MAIN()
