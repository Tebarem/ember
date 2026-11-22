/*
 * Edge cases of the incremental paint and layout: each test is a small page and one or two changes after which the incremental
 * list must equal a full build (and the engine's own verify must not fail), or the damage must cover the diff of the lists.
 *  - an empty sticky context that starts where a patch inserts items keeps its place (src/paint/incr.c ctx_after_record);
 *  - the exact damage pairs the changed groups of a context by content (src/paint/damage.c pair_by_content);
 *  - the root element taken out of the document and put back gets a full layout (src/style/inval.c);
 *  - the boxes a layout makes outside the tree (ellipses, hyphens) follow the style of their element (src/layout/incr.c);
 *  - the text runs of form controls are shared with the cache, so they equal a full build by content.
 */
#include "paint_harness.h"

#include "paint/damage.h"
#include "paint/paint_int.h"

#include <stdio.h>

static embi_str S(const char *s)
{
    return (embi_str){s, (uint32_t)strlen(s)};
}

static void set_attr(ph *h, const char *id, const char *name, const char *v)
{
    embi_element *el = ph_id(h, id);
    EMB_REQUIRE(el != nullptr);
    EMB_REQUIRE(embi_el_set_attribute(el, S(name), embi_dstr_from_utf8(h->doc->slab, S(v))) == EMBI_DOM_OK);
}

static embi_paint_cfg cfg800(void)
{
    embi_paint_cfg cfg = {nullptr, nullptr, 0xFF1A73E8u, 800.0f, 600.0f, 1.0f};
    return cfg;
}

static bool equals_full(ph *h, const embi_dl *got)
{
    embi_paint_cfg cfg = cfg800();
    embi_dl fresh;
    embi_dl_init(&fresh);
    embi_paint_document(&fresh, h->eng, h->doc, &cfg);
    const bool eq = embi_dl_equal(got, &fresh);
    if (!eq) {
        SDL_Log("  items got=%u fresh=%u ctxs got=%u fresh=%u", got->items.len, fresh.items.len, got->ctxs.len, fresh.ctxs.len);
    }
    embi_dl_free(&fresh);
    return eq;
}

/* Two lists that take turns, so that the cache gives the damage of each paint from the other. */
typedef struct fixture {
    ph h;
    embi_paint_cache *c;
    embi_dl l[2];
    int cur;
    uint32_t fails0;
} fixture;

static void fx_paint(fixture *x, bool allow)
{
    embi_paint_cfg cfg = cfg800();
    x->cur ^= 1;
    embi_paint_document_incr(x->c, &x->l[x->cur], x->h.eng, x->h.doc, &cfg, allow);
}

static void fx_open(fixture *x, const char *page)
{
    memset(x, 0, sizeof *x);
    embi_incr_set_verify(2);
    x->fails0 = embi_incr_verify_failures();
    x->h = ph_make(page, "");
    x->c = embi_paint_cache_create();
    embi_dl_init(&x->l[0]);
    embi_dl_init(&x->l[1]);
    fx_paint(x, false);
}

/* Lays out the change made and paints it incrementally. */
static void fx_step(fixture *x)
{
    (void)embi_layout_document(x->h.eng, x->h.doc);
    fx_paint(x, true);
}

static void fx_close(fixture *x)
{
    EMB_CHECK(embi_incr_verify_failures() == x->fails0);
    embi_incr_set_verify(0);
    embi_dl_free(&x->l[0]);
    embi_dl_free(&x->l[1]);
    embi_paint_cache_free(x->c);
    ph_free(&x->h);
}

/* Whether the damage of the last paint covers the exact diff of the two lists. */
static bool fx_damage_covers(const fixture *x)
{
    const float (*r)[4] = nullptr;
    uint32_t n = 0;
    if (!embi_paint_cache_damage(x->c, &x->l[x->cur ^ 1], &r, &n)) {
        return true; /* not given: the whole viewport */
    }
    embi_damage full, got;
    embi_damage_init(&full);
    embi_damage_init(&got);
    embi_damage_compute_exact(&full, &x->l[x->cur ^ 1], &x->l[x->cur], 1.0f, 800u, 600u);
    embi_damage_set_page_rects(&got, r, n, 1.0f, 800u, 600u);
    bool ok = !(full.full && !got.full);
    for (uint32_t i = 0; ok && full.any && !full.full && !got.full && i < full.rects.len; i++) {
        if (!embi_drect_covered(&full.rects.data[i], got.rects.data, got.rects.len)) {
            SDL_Log("  missed %d,%d %d,%d", (int)full.rects.data[i].x0, (int)full.rects.data[i].y0, (int)full.rects.data[i].x1,
                    (int)full.rects.data[i].y1);
            ok = false;
        }
    }
    embi_damage_free(&full);
    embi_damage_free(&got);
    return ok;
}

static const char rows_css[] = "<style>body{font:14px sans-serif} #list{position:relative;width:420px}"
                               " .row{position:relative;min-height:24px;border:1px solid #888}"
                               " .o{opacity:.5} .d{text-decoration:underline} .c{color:#c00} .sh{box-shadow:2px 2px 3px #444}"
                               " .sk{position:sticky;top:0} .pc{position:relative;color:#00c;background-color:#ffd}</style>";

/* A sticky span is a context with no items of its own (its line paints its text), and it starts where the record of its row
 * ends. A box shadow added to the next row inserts items there: the empty context stays before them, as in a full build. */
EMB_TEST(an_empty_sticky_context_keeps_its_place_when_items_are_inserted_after_it)
{
    static char page[2048];
    (void)snprintf(page, sizeof page,
                   "%s<div id=list><div id=r0 class=row>row 0 <span class=sk>sticky</span> tail</div>"
                   "<div id=r1 class=row>row 1</div><div id=r2 class=row>row 2</div></div>",
                   rows_css);
    fixture x;
    fx_open(&x, page);
    set_attr(&x.h, "r1", "class", "row sh");
    fx_step(&x);
    EMB_CHECK(embi_paint_cache_last_incremental(x.c));
    EMB_CHECK(equals_full(&x.h, &x.l[x.cur]));
    set_attr(&x.h, "r1", "class", "row");
    fx_step(&x);
    EMB_CHECK(equals_full(&x.h, &x.l[x.cur]));
    fx_close(&x);
}

/* A sticky block that holds a relative span is two contexts of the row; when the row's decoration changes while the row before
 * stops being a group, the groups of the root context change in number. The exact diff pairs them by their items, so it gives
 * the rows that changed only, which the damage of the paint covers. */
EMB_TEST(the_exact_damage_pairs_the_changed_groups_of_a_context_by_content)
{
    static char page[2048];
    (void)snprintf(page, sizeof page,
                   "%s<div id=list><div id=r0 class='row o'>row 0 text</div><div id=r1 class=row>row 1 "
                   "<div style='position:sticky;top:0;background:#cfc'>stk <span class=pc>in</span></div></div></div>",
                   rows_css);
    fixture x;
    fx_open(&x, page);
    set_attr(&x.h, "r1", "class", "row d");
    set_attr(&x.h, "r0", "class", "row");
    fx_step(&x);
    EMB_CHECK(equals_full(&x.h, &x.l[x.cur]));
    EMB_CHECK(fx_damage_covers(&x));
    fx_close(&x);
}

/* The root element taken out of the document and put back: its style is resolved again, and the boxes kept from before would
 * hold the old one, so the layout starts over. */
EMB_TEST(the_root_element_put_back_into_the_document_is_laid_out_again)
{
    static char page[2048];
    (void)snprintf(page, sizeof page,
                   "<html id=r0 class=row>%s<div id=list><div id=r1 class=row>row 1</div>"
                   "<div id=r2 class=row>row 2</div></div>",
                   rows_css);
    fixture x;
    fx_open(&x, page);
    for (int k = 0; k < 2; k++) {
        embi_element *html = ph_id(&x.h, "r0");
        EMB_REQUIRE(html != nullptr);
        embi_node *par = html->base.parent, *next = html->base.next;
        EMB_REQUIRE(par != nullptr && par->type == EMBI_NODE_DOCUMENT);
        embi_remove_child(par, &html->base);
        embi_pre_insert(par, &html->base, next);
        fx_step(&x);
        EMB_CHECK(equals_full(&x.h, &x.l[x.cur]));
        set_attr(&x.h, "r1", "class", k == 0 ? "row o" : "row");
        fx_step(&x);
        EMB_CHECK(equals_full(&x.h, &x.l[x.cur]));
    }
    fx_close(&x);
}

/* The ellipsis of a line clamp and of text-overflow, and the hyphen of a soft hyphen, are boxes the layout makes outside the
 * tree, with the style of their element. A change of paint only keeps the layout: they take the new style (the old one is
 * freed), and paint with their element, so an underline that the full build draws over them is drawn the same. */
EMB_TEST(the_boxes_a_layout_makes_outside_the_tree_follow_the_style_of_their_element)
{
    static char page[4096];
    (void)snprintf(page, sizeof page,
                   "%s<div id=list>"
                   "<div id=r0 class=row><div id=q0 class=pc style='-webkit-line-clamp:2;display:-webkit-box;"
                   "-webkit-box-orient:vertical;overflow:hidden;width:200px'>long long long long long long long long long "
                   "long long long long long long long long long long long long long long long text</div></div>"
                   "<div id=r1 class=row><div id=q1 class=pc style='white-space:nowrap;overflow:hidden;text-overflow:ellipsis;"
                   "width:120px'>a line much too long to fit in its box</div></div>"
                   "<div id=r2 class=row><div id=q2 class=pc style='width:60px;hyphens:manual'>extra&shy;ordinarily&shy;long "
                   "words&shy;here</div></div></div>",
                   rows_css);
    fixture x;
    fx_open(&x, page);
    static const char *const ids[] = {"q0", "q1", "q2"};
    static const char *const cls[] = {"pc c", "pc d", "pc c d", "pc"};
    for (int k = 0; k < 4; k++) {
        for (int i = 0; i < 3; i++) {
            set_attr(&x.h, ids[i], "class", cls[(k + i) % 4]);
        }
        fx_step(&x);
        EMB_CHECK(equals_full(&x.h, &x.l[x.cur]));
        /* one element alone */
        set_attr(&x.h, ids[k % 3], "class", cls[(k + 1) % 4]);
        fx_step(&x);
        EMB_CHECK(equals_full(&x.h, &x.l[x.cur]));
    }
    fx_close(&x);
}

/* Equal to a full build with the text runs of controls compared by their advance: the cache shapes the text of a control once
 * and shares it (embi_ctlc); a plain full build shapes it again. */
static bool equals_full_controls(ph *h, const embi_dl *got)
{
    embi_paint_cfg cfg = cfg800();
    embi_dl fresh;
    embi_dl_init(&fresh);
    embi_paint_document(&fresh, h->eng, h->doc, &cfg);
    bool eq = embi_dl_equal(got, &fresh);
    if (!eq && got->items.len == fresh.items.len && got->runs.len > 0) {
        embi_dl a = *got;
        const void **runs = SDL_malloc(sizeof *runs * got->runs.len);
        memcpy(runs, got->runs.data, sizeof *runs * got->runs.len);
        uint32_t swapped = 0;
        for (uint32_t i = 0; i < got->items.len; i++) {
            const embi_ditem *p = &got->items.data[i], *q = &fresh.items.data[i];
            if (p->kind != EMBI_DI_TEXT || q->kind != EMBI_DI_TEXT || p->aux >= got->runs.len || q->aux >= fresh.runs.len) {
                continue;
            }
            const embi_lay_shaped *r1 = got->runs.data[p->aux], *r2 = fresh.runs.data[q->aux];
            if (r1 != r2 && r1 != nullptr && r2 != nullptr && embi_tshim_advance(r1) == embi_tshim_advance(r2)) {
                runs[p->aux] = r2;
                swapped++;
            }
        }
        a.runs.data = runs;
        eq = swapped > 0 && embi_dl_equal(&a, &fresh);
        SDL_free(runs);
    }
    embi_dl_free(&fresh);
    return eq;
}

/* A row with an input, a button and a progress bar changes color: the incremental list equals the engine's own reference (the
 * verify, which shares the control text of the cache) and a full build, control text compared by content. */
EMB_TEST(a_row_of_form_controls_equals_a_full_build)
{
    static char page[2048];
    (void)snprintf(page, sizeof page,
                   "%s<div id=list><div id=r0 class=row>row 0 <input class=pc value=x> <button class=pc>b</button> "
                   "<progress value=3 max=10 class=pc></progress></div><div id=r1 class=row>row 1 <input value=y>"
                   "<textarea>t</textarea><select><option>o</select></div></div>",
                   rows_css);
    fixture x;
    fx_open(&x, page);
    static const char *const cls[] = {"row c", "row c d", "row o", "row"};
    for (int k = 0; k < 4; k++) {
        set_attr(&x.h, k % 2 == 0 ? "r0" : "r1", "class", cls[k]);
        fx_step(&x);
        EMB_CHECK(equals_full_controls(&x.h, &x.l[x.cur]));
    }
    fx_close(&x);
}

EMB_TEST_MAIN()
