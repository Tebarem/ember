/*
 * The shortcuts that make a splitter drag cheaper, each checked against an independent reference (the document cloned into
 * a new DOM, resolved by a new style engine and laid out from nothing with the layout cache off) after every layout, with
 * the library's own verification on as well (a scratch build without the cache after each update):
 *   - a stretched item of a single-line flex column is measured at its stretched width (flex.c pre_stretch), counted by
 *     embi_lay_doc.flex_pre;
 *   - the layout cache keeps one entry per key and per gutters the scroll containers below started from (lcache.c
 *     slot_for), so a box measured before and after the final layout of a run is given back by the next run;
 *   - the fragments of a grid or flex item are cleared only when the item is laid out, not when the cache gives it back
 *     (block.c embi_lay_clear_before), but for the out-of-flow subtrees a cached layout does not hold;
 *   - the style summaries layout keeps by style values key outlive the update that made them (position.c);
 *   - the depth of the DOM, which decides whether a page is laid out on the thread with a big stack, follows insertions
 *     and removals (the style engine's embi_style_document_deeper_than).
 * The pages are generated: flex columns and grids whose widths follow the drag, with percentage children, intrinsic
 * sizes (min-content, max-content, fit-content), absolutely positioned children and scroll containers.
 */
#include "layout_harness.h"

#include <stdarg.h>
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

static embi_layout_prof prof(lh *h)
{
    embi_layout_prof p;
    embi_layout_prof_get(h->eng, &p);
    return p;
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

static uint32_t g_xhits; /* the entries of an earlier run the layouts gave back */

static void relayout(lh *h, const char *page, const char *what)
{
    (void)embi_layout_document(h->eng, h->doc);
    g_xhits += state(h)->lc_xhits;
    EMB_CHECK(matches_uncached(h, page, what));
}

static void drag(lh *h, int lw)
{
    char st[48];
    SDL_snprintf(st, sizeof st, "--lw:%dpx", lw);
    set_attr(h, embi_document_element(h->doc), "style", st);
}

/* ------------------------------------------------------------------ generated pages */

static uint64_t g_rng;

static uint32_t rnd(uint32_t n)
{
    g_rng = g_rng * 6364136223846793005ull + 1442695040888963407ull;
    return (uint32_t)(g_rng >> 33) % n;
}

static char g_page[32768];
static int g_len;

static void put(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    g_len += SDL_vsnprintf(g_page + g_len, sizeof g_page - (size_t)g_len, fmt, ap);
    va_end(ap);
}

/* One item of a flex column or a grid: a mix of what reads the width it is given. */
static void item(int depth)
{
    static const char *const widths[] = {"", "width:min-content;", "width:max-content;", "width:fit-content;",
                                         "width:60%;", "max-width:70%;", "min-width:40%;", "width:calc(50% + 10px);"};
    static const char *const selves[] = {"", "", "", "align-self:center;", "align-self:start;", "align-self:stretch;"};
    switch (rnd(depth < 2 ? 9u : 6u)) {
    case 0:
        put("<div style='%s%s'>item text that wraps when narrow %u</div>", selves[rnd(6)], widths[rnd(8)], rnd(100));
        break;
    case 1: /* a percentage child */
        put("<div style='%s'><div style='%spadding:2px'>pct %u</div></div>", selves[rnd(6)], widths[4 + rnd(4)], rnd(100));
        break;
    case 2: /* positioned children (out of flow: a cached layout of the item does not hold them) */
        put("<div style='position:relative;%sheight:%upx'><b style='position:absolute;left:0;right:%upx;top:2px'>abs</b>"
            "<i style='position:absolute;right:0;width:30%%;bottom:0'>r</i>text</div>",
            selves[rnd(6)], 20u + rnd(20), rnd(30));
        break;
    case 3: /* a scroll container whose rows are wider than it: its gutters depend on where its layout starts */
        put("<div style='overflow:auto;%smax-height:%upx'><div style='width:%upx'>wide row</div><div>a</div><div>b</div>"
            "<div>c</div></div>",
            selves[rnd(3)], 30u + rnd(40), 150u + rnd(200));
        break;
    case 4: /* a row of intrinsic sizes */
        put("<div style='display:flex;gap:3px'><span style='flex:none'>tab</span><span style='flex:1;min-width:0'>grow "
            "%u</span><span style='%s'>end</span></div>",
            rnd(100), widths[rnd(4)]);
        break;
    case 5: /* an aspect ratio, which keeps the measuring layout */
        put("<div style='aspect-ratio:%u/1;%s'>r</div>", 2u + rnd(4), selves[rnd(6)]);
        break;
    case 6: /* a nested column */
        put("<div style='display:flex;flex-direction:column;%s'>", selves[rnd(6)]);
        for (uint32_t i = 0, n = 1u + rnd(3); i < n; i++) {
            item(depth + 1);
        }
        put("</div>");
        break;
    case 7: /* a nested grid with an auto row and a stretched item */
        put("<div style='display:grid;grid-template-columns:%s;gap:2px'>",
            (const char *[]){"1fr 1fr", "minmax(0,1fr) auto", "min-content 1fr", "40% 1fr"}[rnd(4)]);
        for (uint32_t i = 0, n = 2u + rnd(3); i < n; i++) {
            item(depth + 1);
        }
        put("</div>");
        break;
    default: /* a wrapping flex column (its items are not stretched to one line) */
        put("<div style='display:flex;flex-direction:column;flex-wrap:wrap;max-height:60px'>");
        for (uint32_t i = 0, n = 2u + rnd(3); i < n; i++) {
            item(depth + 1);
        }
        put("</div>");
        break;
    }
}

/* A shell whose left column width is a custom property on the root: a flex column dock on the left, a grid in the middle,
 * a dock of constant width on the right and a bottom area across, all with generated items. */
static const char *gen_page(uint64_t seed)
{
    g_rng = seed * 0x9e3779b97f4a7c15ull + 1u;
    g_len = 0;
    put("<style>:root{--lw:200px} html,body{height:100%%;margin:0} body{font-size:13px;display:flex;flex-direction:column} main{flex:1;min-height:0;display:grid;"
        "grid-template-rows:20px minmax(0,1fr) %s;grid-template-columns:var(--lw) 4px minmax(0,1fr) 150px} "
        ".dock{display:flex;flex-direction:column;min-width:0;min-height:0;%s} #top{grid-column:1/5} "
        "#bottom{grid-column:1/5;display:grid;grid-template-columns:120px minmax(0,1fr)}</style>",
        (const char *[]){"auto", "90px", "minmax(40px,auto)"}[rnd(3)], rnd(2) != 0 ? "overflow:hidden;" : "");
    put("<main><div id=top>top</div>");
    const char *ids[4] = {"left", "split", "mid", "right"};
    for (int col = 0; col < 4; col++) {
        if (col == 1) {
            put("<div id=split></div>");
            continue;
        }
        const bool grid = col == 2 && rnd(2) != 0;
        if (grid) {
            put("<div id=mid style='display:grid;grid-template-rows:auto minmax(0,1fr);min-width:0'>");
        } else {
            put("<section class=dock id=%s>", ids[col]);
        }
        for (uint32_t i = 0, n = 2u + rnd(4); i < n; i++) {
            item(0);
        }
        put(grid ? "</div>" : "</section>");
    }
    put("<div id=bottom><section class=dock>");
    item(0);
    put("</section><div class=dock style='overflow:auto'>");
    for (uint32_t i = 0, n = 1u + rnd(3); i < n; i++) {
        item(1);
    }
    put("</div></div></main>");
    return g_page;
}

/* ------------------------------------------------------------------ tests */

/* Many generated pages, each dragged through widths that grow, shrink and come back: every layout equals the reference,
 * and the stretched items of single-line columns were measured at their stretched width. */
EMB_TEST(generated_docks_dragged_equal_a_full_layout)
{
    static const int lws[] = {200, 230, 170, 260, 230, 199, 200, 120};
    uint32_t pre = 0, reused = 0;
    for (uint64_t seed = 1; seed <= 40; seed++) {
        const char *page = gen_page(seed);
        char *copy = SDL_strdup(page);
        lh h = make(copy, (seed & 1u) != 0 ? 10.0f : 0.0f);
        const uint32_t x0 = g_xhits, pre0 = state(&h)->flex_pre;
        for (size_t i = 0; i < sizeof lws / sizeof lws[0]; i++) {
            char what[64];
            SDL_snprintf(what, sizeof what, "page %u, width %d", (unsigned)seed, lws[i]);
            drag(&h, lws[i]);
            relayout(&h, copy, what);
        }
        pre += state(&h)->flex_pre - pre0;
        reused += g_xhits - x0;
        done(&h);
        SDL_free(copy);
    }
    printf("  stretched items measured at their width %u, boxes given back from an earlier run %u\n", pre, reused);
    EMB_CHECK(pre > 100);
    EMB_CHECK(reused > 100);
}

/* The editor's bottom dock: a scroll container whose rows are wider than it sits in a dock of constant width, in an auto
 * grid row that measures it before the final layout and again after it in the same run (the tracks are sized twice). Its
 * measuring layouts start from other gutters each time; with an entry for each, a drag of the splitter gives its layouts
 * back, run after run. */
static const char *k_bottom =
    "<style>:root{--lw:200px} html,body{height:100%;margin:0} body{font-size:13px;display:flex;flex-direction:column} main{flex:1;min-height:0;display:grid;"
    "grid-template-rows:minmax(0,1fr) auto;grid-template-columns:var(--lw) minmax(0,1fr)} "
    "#left{min-width:0} #right{min-width:0;display:grid;grid-template-rows:auto minmax(0,1fr)} "
    "#bottom{grid-column:1/3;display:flex;flex-direction:column} "
    "#body{display:grid;grid-template-columns:190px minmax(0,1fr)} "
    "#tree{overflow:auto;max-height:80px} .w{width:200px;height:18px}</style>"
    "<main><div id=left>left column text that wraps</div><div id=right><div>tabs</div><div>view</div></div>"
    "<section id=bottom><div>bar</div><div id=body><div id=tree><div class=w>a</div><div class=w>b</div>"
    "<div class=w>c</div><div class=w>d</div><div class=w>e</div></div><div>main</div></div></section></main>";

EMB_TEST(a_dock_whose_scroll_container_starts_from_other_gutters_is_given_back)
{
    lh h = make(k_bottom, 10.0f);
    drag(&h, 210);
    relayout(&h, k_bottom, "the first drag");
    drag(&h, 220);
    relayout(&h, k_bottom, "the second drag");
    embi_box *tree = (embi_box *)by_id(&h, "tree")->box;
    EMB_REQUIRE(tree != nullptr);
    /* the scroll container shows both scrollbars (its rows are wider than it, and the horizontal bar makes it overflow) */
    EMB_CHECK((tree->flags2 & (EMBI_BF2_VGUT | EMBI_BF2_HGUT)) == (EMBI_BF2_VGUT | EMBI_BF2_HGUT));
    for (int lw = 230; lw < 300; lw += 7) {
        const embi_frag *ft = tree->frag;
        uint32_t misses0 = 0;
        drag(&h, lw);
        (void)embi_layout_document(h.eng, h.doc);
        misses0 = state(&h)->lc_misses;
        EMB_CHECK(matches_uncached(&h, k_bottom, "a drag"));
        /* the scroll container's layouts are given back: the same fragment */
        EMB_CHECK(tree->frag == ft);
        EMB_CHECK(misses0 > 0);
    }
    done(&h);
}

/* Grid and flex items that the cache gives back hold absolutely positioned boxes, which the final pass places after the
 * layout: their fragments are cleared before the item is given back (and every other box gets its fragment back). The
 * items are measured several times a run, at widths that come back across runs. */
static const char *k_abs =
    "<style>:root{--lw:200px} html,body{height:100%;margin:0} body{font-size:13px;display:flex;flex-direction:column} main{flex:1;min-height:0;display:grid;"
    "grid-template-columns:var(--lw) minmax(0,1fr) 120px;grid-template-rows:auto minmax(0,1fr)} "
    ".c{display:flex;flex-direction:column;min-width:0} .p{position:relative;height:24px} "
    ".a{position:absolute;left:0;right:0;top:2px} .q{position:absolute;right:2px;width:40%;bottom:0} "
    ".g{display:grid;grid-template-columns:auto 1fr} .r{position:relative}</style>"
    "<main><div class=c><div class=p><b class=a>one</b><i class=q>x</i></div><div class=g><div class=r>k<b class=a>a</b></div>"
    "<div class=r>value text<i class=q>q</i></div></div></div>"
    "<div class=c><div class=g><div class=r>k<b class=a>wide absolute</b></div><div>v</div></div><div class=p>"
    "<b class=a>two</b></div></div>"
    "<div class=c><div class=p><b class=a>constant</b></div><div class=g><div class=r>k<b class=a>z</b></div><div>v</div>"
    "</div></div>"
    "<div style='grid-column:1/4' class=g><div class=r>bottom<b class=a>abs</b></div><div class=p><i class=q>w</i></div>"
    "</div></main>";

EMB_TEST(items_given_back_with_positioned_boxes_inside_equal_a_full_layout)
{
    static const int lws[] = {200, 240, 200, 240, 180, 300, 200};
    lh h = make(k_abs, 0.0f);
    const uint32_t x0 = g_xhits;
    for (size_t i = 0; i < sizeof lws / sizeof lws[0]; i++) {
        char what[48];
        SDL_snprintf(what, sizeof what, "width %d", lws[i]);
        drag(&h, lws[i]);
        relayout(&h, k_abs, what);
    }
    printf("  boxes given back from an earlier run %u\n", g_xhits - x0);
    EMB_CHECK(g_xhits - x0 > 20);
    done(&h);
}

/* A restyle that changes only custom properties makes new styles with the old values (the drag's custom property on the
 * root reaches every element that declares one): layout keeps the style summaries of those values across updates, and the
 * layouts equal the reference, also when the values do change (a class that changes the display of a dock, a position
 * and an overflow, which the summaries hold). */
EMB_TEST(style_summaries_kept_across_restyles_equal_a_full_layout)
{
    static const char *page =
        "<style>:root{--lw:200px} html,body{height:100%;margin:0} body{font-size:13px;display:flex;flex-direction:column} main{flex:1;min-height:0;display:grid;"
        "grid-template-columns:var(--lw) minmax(0,1fr)} .d{--k:1;display:flex;flex-direction:column;min-width:0} "
        ".d.b{display:block;position:relative;overflow:auto} .d.b .x{position:absolute;right:0} "
        ".x{--k2:2}</style>"
        "<main><div class=d id=a><span class=x>one</span><span>two</span></div><div class=d id=b><span class=x>three</span>"
        "<span style='--z:1'>four</span></div></main>";
    lh h = make(page, 10.0f);
    for (int i = 0; i < 12; i++) {
        char what[48];
        SDL_snprintf(what, sizeof what, "step %d", i);
        drag(&h, 150 + 13 * i);
        if (i % 3 == 1) {
            set_attr(&h, by_id(&h, (i & 1) != 0 ? "a" : "b"), "class", (i % 2) != 0 ? "d b" : "d");
        }
        relayout(&h, page, what);
    }
    done(&h);
}

/* A page whose DOM crosses the inline depth limit by an insertion is laid out on the thread with a big stack, and back
 * within it after the removal, on the caller's; the layouts equal the reference either way. */
EMB_TEST(the_depth_limit_crossed_by_insertions_and_removals_picks_the_thread)
{
    static const char *page = "<style>div{padding-left:1px}</style><div id=a><div id=b>text</div></div>";
    lh h = make(page, 0.0f);
    EMB_CHECK(prof(&h).threaded == 0);
    embi_element *top = nullptr, *at = nullptr;
    for (uint32_t i = 0; i < EMBI_LAY_INLINE_DEPTH + 4u; i++) {
        embi_element *k = nullptr;
        EMB_REQUIRE(embi_dom_create_element(h.doc, S(i % 2 != 0 ? "span" : "div"), &k) == EMBI_DOM_OK);
        if (top == nullptr) {
            top = k;
        } else {
            EMB_REQUIRE(embi_append_child(&at->base, &k->base) == EMBI_DOM_OK);
        }
        at = k;
    }
    embi_node *t = &embi_new_text_utf8(h.doc, S("deep"))->base;
    EMB_REQUIRE(embi_append_child(&at->base, t) == EMBI_DOM_OK);
    relayout(&h, page, "no change");
    EMB_CHECK(prof(&h).threaded == 0);
    EMB_REQUIRE(embi_append_child(&by_id(&h, "b")->base, &top->base) == EMBI_DOM_OK);
    relayout(&h, page, "the deep insertion");
    const uint64_t n1 = prof(&h).threaded;
    EMB_CHECK(n1 >= 1);
    EMB_REQUIRE(embi_remove_child(&by_id(&h, "b")->base, &top->base) == EMBI_DOM_OK);
    relayout(&h, page, "the removal");
    EMB_CHECK(prof(&h).threaded == n1);
    embi_destroy_detached(&top->base);
    done(&h);
}

/* Blocks laid out under containing blocks of several heights in one run (a column of flex items and a grid, which measure
 * their items before they lay them out at their final heights, and whose heights the drag sets). A block of a set height or
 * of an auto one reads nothing of that height, so its key leaves it out and the entry of the measure is given back to the
 * final layout; next to them, blocks that read it (a percentage height, minimum or maximum height, stretch, calc-size(), a
 * table, a float sized to fit, an aspect-ratio, a positioned box against them) and their children; and boxes of the kinds
 * the key keeps the height for (sized to fit, of an intrinsic or calc-size() width, flex, grid, table, button) over children
 * that read it. */
#define K_CBH_KIDS                                                                                                        \
    "<div class=set>set<div class=pc>pc</div><div class=fl>float words</div></div>"                                    \
    "<div>auto words that wrap in the column<div class=pc>pc</div><div class=mn>mn</div></div>"                       \
    "<div class=pc>pc<div class=set>set</div><div class=pc>pc in pc</div></div><div class=mn>mn</div>"                 \
    "<div class=mx>mx words that wrap and wrap again in the column</div><div class=st>st</div>"                         \
    "<div class=cs>cs</div><div class=tb><div>cell</div></div><div class=ar>ar</div>"                                  \
    "<div class=pos>pos<div class=ab>ab</div></div><button>b</button>"                                                 \
    "<div class=fl><div class=pa>p</div></div><span class=ib><div class=pa>p</div></span>"                            \
    "<div class=mc><div class=pa>p</div></div><div class=cw><div class=pa>p</div></div>"                              \
    "<div class=fx><div class=pc>pc</div><div class=pa>p</div></div><div class=gx><div class=pc>pc</div></div>"       \
    "<div class=ta><div class=pc>pc</div></div><button><div class=pc>pc</div></button>"
static const char *k_cbh =
    "<style>:root{--lw:300px} html,body{margin:0} body{font-size:13px} p{margin:0} "
    "#col{display:flex;flex-direction:column;height:var(--lw);width:240px} #col>div{flex:auto} "
    "#g{display:grid;height:var(--lw);width:240px;grid-template-rows:auto 1fr} "
    "#sc{overflow:auto} .set{height:30px} .pc{height:20%} .mn{min-height:15%} .mx{max-height:10%;overflow:hidden} "
    ".st{height:stretch} .cs{height:calc-size(auto, size + 4px)} .tb{display:table;height:12%} .fl{float:left} "
    ".ar{width:40px;aspect-ratio:2/1} .pos{position:relative;height:25px} .ab{position:absolute;top:10%;bottom:20%} "
    ".pa{height:30%;aspect-ratio:1} .ib{display:inline-block} .mc{width:min-content} .cw{width:calc-size(auto, size)} "
    ".fx{display:flex} .gx{display:grid} .ta{display:table}</style>"
    "<div id=col><div id=sc>" K_CBH_KIDS "</div><div>" K_CBH_KIDS "</div><div class=set>" K_CBH_KIDS "</div></div>"
    "<div id=g><div>" K_CBH_KIDS "</div><div>" K_CBH_KIDS "</div></div>";

EMB_TEST(blocks_that_do_not_read_the_containing_block_height_are_given_back_at_another_one)
{
    /* the same drag of two copies of the page, the second with keys that hold the containing block's height */
    lh h = make(k_cbh, 0.0f);
    lh g = make(k_cbh, 0.0f);
    static const int heights[] = {300, 360, 240, 300, 420, 360, 200, 300};
    uint32_t fewer = UINT32_MAX;
    const uint64_t k0 = state(&h)->lc_cbh_keys;
    for (uint32_t i = 0; i < sizeof heights / sizeof heights[0]; i++) {
        char what[48];
        SDL_snprintf(what, sizeof what, "the column at %dpx", heights[i]);
        drag(&h, heights[i]);
        relayout(&h, k_cbh, what);
        drag(&g, heights[i]);
        embi_lay_lc_set_cbh_free(false);
        relayout(&g, k_cbh, what);
        embi_lay_lc_set_cbh_free(true);
        uint32_t mh = state(&h)->lc_misses, mg = state(&g)->lc_misses;
        if (i > 0) {
            fewer = mg >= mh && mg - mh < fewer ? mg - mh : mg < mh ? 0u : fewer;
        }
    }
    printf("  a height change misses at least %u boxes fewer than with keys holding the height (%llu keys without it)\n",
           fewer, (unsigned long long)(state(&h)->lc_cbh_keys - k0));
    EMB_CHECK(state(&h)->lc_cbh_keys > k0);
    EMB_CHECK(fewer != UINT32_MAX && fewer >= 3u);
    done(&g);
    done(&h);
}

EMB_TEST_MAIN()
