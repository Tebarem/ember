/*
 * Display lists built after layouts that copy the parts of the list before whose boxes the layouts kept
 * (embi_paint_cache_keep_next, src/paint/incr.c keep_build). Every list must equal a full build (embi_dl_equal), and the
 * counters say how much was copied.
 */
#include "paint_harness.h"

#include "dom/dstr.h"
#include "layout/box.h"
#include "layout/fragment.h"

#include <stdio.h>
#include <string.h>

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

static const embi_paint_cfg k_cfg = {nullptr, nullptr, 0xFF1A73E8u, 800.0f, 600.0f, 1.0f};

/* Lays out, lets the cache keep parts and builds the whole list (no incremental patch). */
static void keep_paint(ph *h, embi_paint_cache *c, embi_dl *out, bool keep)
{
    (void)embi_layout_document(h->eng, h->doc);
    embi_paint_cache_keep_next(c, keep);
    embi_paint_document_incr(c, out, h->eng, h->doc, &k_cfg, false);
}

/* Whether got equals a full build of the document (embi_paint_document: no cache, and the layout's records untouched). */
static bool equals_full(ph *h, const embi_dl *got)
{
    embi_dl fresh;
    embi_dl_init(&fresh);
    embi_paint_document(&fresh, h->eng, h->doc, &k_cfg);
    bool eq = embi_dl_equal(got, &fresh);
    if (!eq) {
        SDL_Log("  items got=%u fresh=%u clips %u/%u xforms %u/%u", got->items.len, fresh.items.len, got->clips.len,
                fresh.clips.len, got->xforms.len, fresh.xforms.len);
    }
    embi_dl_free(&fresh);
    return eq;
}

static const embi_frag *frag_of(const embi_frag *f, const embi_element *el)
{
    for (const embi_frag *k = embi_frag_first(f); k != nullptr; k = k->next) {
        if (k->kind == EMBI_FK_BOX && k->box != nullptr && k->box->el == el && k->box->pe == 0 && k->inl == 0) {
            return k;
        }
        if (k->kind != EMBI_FK_TEXT) {
            const embi_frag *r = frag_of(k, el);
            if (r != nullptr) {
                return r;
            }
        }
    }
    return nullptr;
}

static void rows_page(char *buf, size_t cap, int n, bool controls)
{
    size_t k = 0;
    k += (size_t)snprintf(buf + k, cap - k,
                          "<style>.row{height:14px;background:#eef;border-bottom:1px solid #ccc;padding-left:3px}"
                          ".w{width:300px} .tall{height:30px} .red{background:#f00} .pos{position:relative;left:2px}"
                          ".abs{position:absolute;right:0;top:0;width:40px;height:10px;background:#0f0}"
                          "#sc{overflow:auto;height:80px} .ib{display:inline-block;width:12px;height:8px;background:#00f}"
                          "#side{position:absolute;left:600px;top:10px;width:150px;background:#ffe}"
                          "#grid{display:grid;grid-template-columns:var(--c,100px) 1fr} #list{display:flex;flex-direction:column}</style>"
                          "<div id=side>side <b>bold</b><div id=sabs class=abs></div></div><div id=list>");
    for (int i = 0; i < n; i++) {
        k += (size_t)snprintf(buf + k, cap - k, "<div id=r%d class=row>row %d <span class=ib></span> <i id=t%d>text %d</i></div>",
                              i, i, i, i);
    }
    k += (size_t)snprintf(buf + k, cap - k, "</div><div id=sc>");
    for (int i = 0; i < 12; i++) {
        k += (size_t)snprintf(buf + k, cap - k, "<div id=s%d class=row>scrolled %d</div>", i, i);
    }
    k += (size_t)snprintf(buf + k, cap - k,
                          "</div><div id=grid><div id=g1 class=row>left</div><div id=g2 class=row>right</div></div>"
                          "<div id=pr class=pos>positioned <div class=abs></div></div>");
    if (controls) {
        (void)snprintf(buf + k, cap - k, "<div id=form><input id=in value=typed> <button>press</button> <input type=checkbox checked></div>");
    }
}

/* A box beside the list moves: the rows of the list are copied, the rest is walked. */
EMB_TEST(a_moved_box_keeps_the_rest)
{
    char page[16384];
    rows_page(page, sizeof page, 40, false);
    ph h = ph_make(page, "");
    embi_paint_cache *c = embi_paint_cache_create();
    embi_paint_cache_keep_next(c, true); /* the builds note their parts from now on */
    embi_dl out;
    embi_dl_init(&out);
    keep_paint(&h, c, &out, false);
    embi_paint_keep_stats st0;
    embi_paint_cache_keep_stats(c, &st0);
    EMB_CHECK_EQ_INT((int)st0.builds, 0);
    /* row 35 grows: everything above it and the side box stay */
    /* the box in the side panel moves: the rows of the list stay */
    set_attr(&h, "sabs", "style", "top:30px");
    keep_paint(&h, c, &out, true);
    EMB_CHECK(equals_full(&h, &out));
    embi_paint_keep_stats st;
    embi_paint_cache_keep_stats(c, &st);
    SDL_Log("moved box: parts %u items %u painted %u missed %u of %u", st.parts, st.items, st.painted, st.missed,
            out.items.len);
    EMB_CHECK_EQ_INT((int)st.builds, 1);
    EMB_CHECK(st.parts >= 35u);
    EMB_CHECK(st.items * 2u > out.items.len);
    EMB_CHECK_EQ_INT((int)(st.items + st.painted), (int)out.items.len);
    /* the same change back, and a call without the caller's leave: a full build */
    set_attr(&h, "sabs", "style", "top:0");
    keep_paint(&h, c, &out, false);
    EMB_CHECK(equals_full(&h, &out));
    embi_paint_cache_keep_stats(c, &st);
    EMB_CHECK_EQ_INT((int)st.builds, 1);
    embi_dl_free(&out);
    embi_paint_cache_free(c);
    ph_free(&h);
}

/* Without a change the whole list is copied from its parts. */
EMB_TEST(an_unchanged_layout_copies_everything_it_can)
{
    char page[16384];
    rows_page(page, sizeof page, 20, false);
    ph h = ph_make(page, "");
    embi_paint_cache *c = embi_paint_cache_create();
    embi_paint_cache_keep_next(c, true); /* the builds note their parts from now on */
    embi_dl out;
    embi_dl_init(&out);
    keep_paint(&h, c, &out, false);
    keep_paint(&h, c, &out, true);
    EMB_CHECK(equals_full(&h, &out));
    embi_paint_keep_stats st;
    embi_paint_cache_keep_stats(c, &st);
    EMB_CHECK_EQ_INT((int)st.builds, 1);
    EMB_CHECK_EQ_INT((int)st.missed, 0);
    EMB_CHECK(st.items * 10u > out.items.len * 8u);
    embi_dl_free(&out);
    embi_paint_cache_free(c);
    ph_free(&h);
}

/* Generated changes: sizes, positions, new and removed rows, text, scroll offsets between layouts, a grid track. Every
 * list equals a full build and the library's own check (verify mode 2: counted, not fatal) finds nothing. */
/* Generated changes on page (with form controls when controls: their text comes from the cache's control text, which a list
 * built elsewhere does not share, so then only the library's own check against a fresh build of the same cache runs). */
static void generated(bool controls)
{
    embi_incr_set_verify(2);
    uint32_t fails0 = embi_incr_verify_failures();
    char page[16384];
    rows_page(page, sizeof page, 30, controls);
    ph h = ph_make(page, "");
    embi_paint_cache *c = embi_paint_cache_create();
    embi_paint_cache_keep_next(c, true); /* the builds note their parts from now on */
    embi_dl out;
    embi_dl_init(&out);
    keep_paint(&h, c, &out, false);
    static const char *const cls[] = {"row", "row w", "row tall", "row red", "row pos", "row w tall", "row pos red"};
    uint32_t rng = 7u, copied = 0u, added = 0u;
    for (int step = 0; step < 400; step++) {
        rng = rng * 1664525u + 1013904223u;
        uint32_t r = (rng >> 8) % 10u, i = (rng >> 16) % 30u;
        char id[16];
        if (r < 4) {
            snprintf(id, sizeof id, "r%u", i);
            set_attr(&h, id, "class", cls[(rng >> 4) % 7u]);
        } else if (r < 5) {
            snprintf(id, sizeof id, "t%u", i);
            char txt[24];
            snprintf(txt, sizeof txt, "text %u", (rng >> 3) % 97u);
            (void)embi_text_content_set(&ph_id(&h, id)->base, embi_dstr_from_utf8(h.doc->slab, S(txt)));
        } else if (r < 6) {
            snprintf(id, sizeof id, "r%u", i);
            embi_element *row = ph_id(&h, id), *nd = nullptr;
            if (embi_dom_create_element(h.doc, S("div"), &nd) == EMBI_DOM_OK) {
                (void)embi_append_child(&nd->base, &embi_new_text_utf8(h.doc, S("added"))->base);
                (void)embi_pre_insert(&ph_id(&h, "list")->base, &nd->base, &row->base);
                added++;
            }
        } else if (r < 7 && added > 0) {
            embi_node *n = ph_id(&h, "list")->base.first_child;
            while (n != nullptr && (n->type != EMBI_NODE_ELEMENT || embi_el_id((embi_element *)n) != 0)) {
                n = n->next;
            }
            if (n != nullptr) {
                (void)embi_remove_child(&ph_id(&h, "list")->base, n);
                added--;
            }
        } else if (r < 8) {
            embi_frag *f = (embi_frag *)frag_of(embi_layout_root(h.eng, h.doc), ph_id(&h, "sc"));
            if (f != nullptr) {
                embi_layout_frag_set_scroll(h.eng, h.doc, f, 0.0f, (float)((rng >> 5) % 90u) + ((rng & 8u) != 0 ? 0.375f : 0.0f));
            }
        } else if (r < 9) {
            char v[32];
            snprintf(v, sizeof v, "--c:%upx", 60u + (rng >> 6) % 120u);
            set_attr(&h, "grid", "style", v);
        } else {
            set_attr(&h, "sabs", "style", (rng & 64u) != 0 ? "top:30px" : "top:0");
        }
        keep_paint(&h, c, &out, true);
        if (!controls && !equals_full(&h, &out)) {
            SDL_Log("  differs after step %d (r=%u i=%u)", step, r, i);
            EMB_REQUIRE(false);
        }
        embi_paint_keep_stats st;
        embi_paint_cache_keep_stats(c, &st);
        copied += st.parts > 0 ? 1u : 0u;
    }
    embi_paint_keep_stats st;
    embi_paint_cache_keep_stats(c, &st);
    SDL_Log("generated: %llu kept builds, %llu refused, %u with parts copied", (unsigned long long)st.builds,
            (unsigned long long)st.refused, copied);
    EMB_CHECK_EQ_INT((int)(embi_incr_verify_failures() - fails0), 0);
    EMB_CHECK(st.builds > 300u);
    EMB_CHECK(copied > 300u);
    embi_incr_set_verify(0);
    embi_dl_free(&out);
    embi_paint_cache_free(c);
    ph_free(&h);
}

EMB_TEST(generated_layout_changes_equal_a_full_build)
{
    generated(false);
}

EMB_TEST(generated_layout_changes_with_form_controls)
{
    generated(true);
}

/* A change of the root font size moves every rem length: the list is built in full. */
EMB_TEST(a_new_root_font_size_builds_in_full)
{
    char page[16384];
    rows_page(page, sizeof page, 10, false);
    ph h = ph_make(page, "");
    embi_paint_cache *c = embi_paint_cache_create();
    embi_paint_cache_keep_next(c, true); /* the builds note their parts from now on */
    embi_dl out;
    embi_dl_init(&out);
    keep_paint(&h, c, &out, false);
    embi_element *html = embi_document_element(h.doc);
    EMB_REQUIRE(html != nullptr);
    EMB_REQUIRE(embi_el_set_attribute(html, S("style"), embi_dstr_from_utf8(h.doc->slab, S("font-size:20px"))) == EMBI_DOM_OK);
    keep_paint(&h, c, &out, true);
    EMB_CHECK(equals_full(&h, &out));
    embi_paint_keep_stats st;
    embi_paint_cache_keep_stats(c, &st);
    EMB_CHECK_EQ_INT((int)st.builds, 0);
    EMB_CHECK_EQ_INT((int)st.refused, 1);
    embi_dl_free(&out);
    embi_paint_cache_free(c);
    ph_free(&h);
}

/* A record that someone else cleared after the last paint does not say what changed since that paint: the list is built in
 * full. */
EMB_TEST(a_record_cleared_by_someone_else_is_not_used)
{
    char page[16384];
    rows_page(page, sizeof page, 10, false);
    ph h = ph_make(page, "");
    embi_paint_cache *c = embi_paint_cache_create();
    embi_paint_cache_keep_next(c, true);
    embi_dl out;
    embi_dl_init(&out);
    keep_paint(&h, c, &out, false);
    set_attr(&h, "sabs", "style", "top:30px");
    (void)embi_layout_document(h.eng, h.doc);
    (void)embi_layout_changes_clear(h.eng, h.doc);
    keep_paint(&h, c, &out, true);
    EMB_CHECK(equals_full(&h, &out));
    embi_paint_keep_stats st;
    embi_paint_cache_keep_stats(c, &st);
    EMB_CHECK_EQ_INT((int)st.builds, 0);
    EMB_CHECK_EQ_INT((int)st.refused, 1);
    embi_dl_free(&out);
    embi_paint_cache_free(c);
    ph_free(&h);
}

/* ------------------------------------------------------------------ fragments their parent set again in place */

/* The keep stats of the last build, after a layout and a build that may keep parts. */
static embi_paint_keep_stats keep_once(ph *h, embi_paint_cache *c, embi_dl *out)
{
    keep_paint(h, c, out, true);
    embi_paint_keep_stats st;
    embi_paint_cache_keep_stats(c, &st);
    return st;
}

/* Rows the layout cache gives back when their parent is laid out again (a flex column: plain blocks in block flow are laid
 * out again with it, incr.c). */
static const char *k_rows = "<div id=rows style=display:flex;flex-direction:column><div class=r>row a</div><div class=r>row b"
                            "</div><div class=r>row c</div><div class=r>row d</div></div>";

/* A row flex container stretches its items to the height of their line. When one item grows, the others, which the layout
 * cache gives back, are stretched in place without being laid out (flex.c): their boxes are not in the layout's record, but
 * their backgrounds must take the new height. The rows beside the container are still copied. */
EMB_TEST(a_flex_item_stretched_in_place_is_painted_again)
{
    char page[2048];
    snprintf(page, sizeof page,
             "<style>html,body{margin:0} #fx{display:flex;gap:3px;background:#ffe} #fx>div{background:#cfc;padding:2px}"
             ".r{height:12px;background:#eef}</style>"
             "%s<div id=fx><div id=x1>one</div><div id=x2>two two</div><div id=x3>three</div></div>",
             k_rows);
    ph h = ph_make(page, "");
    embi_paint_cache *c = embi_paint_cache_create();
    embi_paint_cache_keep_next(c, true);
    embi_dl out;
    embi_dl_init(&out);
    keep_paint(&h, c, &out, false);
    const embi_frag *x1 = frag_of(embi_layout_root(h.eng, h.doc), ph_id(&h, "x1"));
    EMB_REQUIRE(x1 != nullptr);
    const float h0 = x1->h;
    set_attr(&h, "x2", "style", "height:42px");
    embi_paint_keep_stats st = keep_once(&h, c, &out);
    x1 = frag_of(embi_layout_root(h.eng, h.doc), ph_id(&h, "x1"));
    SDL_Log("flex stretch: x1 %g -> %g, parts %u items %u painted %u reshaped %u", h0, x1->h, st.parts, st.items, st.painted,
            st.reshaped);
    EMB_CHECK(x1->h > h0 + 10.0f);
    EMB_CHECK(equals_full(&h, &out));
    EMB_CHECK_EQ_INT((int)st.builds, 1);
    EMB_CHECK(st.reshaped >= 2u); /* x1 and x3 */
    EMB_CHECK(st.parts >= 4u);    /* the rows */
    /* and back: the items shrink in place */
    set_attr(&h, "x2", "style", "");
    st = keep_once(&h, c, &out);
    EMB_CHECK(equals_full(&h, &out));
    EMB_CHECK(st.reshaped >= 2u);
    embi_dl_free(&out);
    embi_paint_cache_free(c);
    ph_free(&h);
}

/* A grid stretches the items of a row to its height; an item whose measuring layout is reused only gets the new height
 * (grid.c). */
EMB_TEST(a_grid_item_stretched_in_place_is_painted_again)
{
    char page[2048];
    snprintf(page, sizeof page,
             "<style>html,body{margin:0} #gr{display:grid;grid-template-columns:100px 100px;gap:2px;background:#eff}"
             "#gr>div{background:#fcc;padding:2px;border:1px solid #933} .r{height:12px;background:#eef}</style>"
             "%s<div id=gr><div id=g1>g1</div><div id=g2>g2</div><div id=g3>g3</div><div id=g4>g4</div></div>",
             k_rows);
    ph h = ph_make(page, "");
    embi_paint_cache *c = embi_paint_cache_create();
    embi_paint_cache_keep_next(c, true);
    embi_dl out;
    embi_dl_init(&out);
    keep_paint(&h, c, &out, false);
    const float h0 = frag_of(embi_layout_root(h.eng, h.doc), ph_id(&h, "g1"))->h;
    set_attr(&h, "g2", "style", "height:40px");
    embi_paint_keep_stats st = keep_once(&h, c, &out);
    const float h1 = frag_of(embi_layout_root(h.eng, h.doc), ph_id(&h, "g1"))->h;
    SDL_Log("grid stretch: g1 %g -> %g, parts %u items %u painted %u reshaped %u", h0, h1, st.parts, st.items, st.painted,
            st.reshaped);
    EMB_CHECK(h1 > h0 + 10.0f);
    EMB_CHECK(equals_full(&h, &out));
    EMB_CHECK(st.reshaped >= 1u); /* g1 */
    EMB_CHECK(st.parts >= 4u);
    set_attr(&h, "g2", "style", "");
    st = keep_once(&h, c, &out);
    EMB_CHECK(equals_full(&h, &out));
    embi_dl_free(&out);
    embi_paint_cache_free(c);
    ph_free(&h);
}

/* An item stretched in place is painted again, but what it holds is where it was: the blocks inside it are copied. Items of
 * a second flex line move down and are painted again. */
EMB_TEST(a_stretched_item_keeps_its_content)
{
    char page[4096];
    snprintf(page, sizeof page,
             "<style>html,body{margin:0} #fx{display:flex;flex-wrap:wrap;width:300px;gap:2px} #fx>div{background:#cfc;width:90px}"
             ".in{height:6px;margin:1px;background:#36c} .r{height:12px;background:#eef}</style>"
             "%s<div id=fx><div id=x1><div class=in></div><div class=in></div></div><div id=x2>two</div><div id=x3>three</div>"
             "<div id=x4><div class=in></div>four</div><div id=x5>five</div></div>",
             k_rows);
    ph h = ph_make(page, "");
    embi_paint_cache *c = embi_paint_cache_create();
    embi_paint_cache_keep_next(c, true);
    embi_dl out;
    embi_dl_init(&out);
    keep_paint(&h, c, &out, false);
    set_attr(&h, "x2", "style", "height:50px");
    embi_paint_keep_stats st = keep_once(&h, c, &out);
    SDL_Log("stretched content: parts %u items %u painted %u reshaped %u", st.parts, st.items, st.painted, st.reshaped);
    EMB_CHECK(equals_full(&h, &out));
    EMB_CHECK(st.reshaped >= 2u);
    EMB_CHECK(st.parts >= 6u); /* the two blocks inside x1, and the rows */
    set_attr(&h, "x2", "style", "height:30px");
    st = keep_once(&h, c, &out);
    EMB_CHECK(equals_full(&h, &out));
    embi_dl_free(&out);
    embi_paint_cache_free(c);
    ph_free(&h);
}

/* Generated size, margin, padding, display, font and position changes on a page of flex and grid containers (whose items are
 * stretched in place), a table, a multi-column container, absolutely and relatively positioned boxes, floats and inline
 * blocks. Every list built with kept parts equals a full build. */
EMB_TEST(generated_changes_of_containers_equal_a_full_build)
{
    embi_incr_set_verify(2);
    const uint32_t fails0 = embi_incr_verify_failures();
    static const char *const page =
        "<style>html,body{margin:0} .b{height:20px;background:#eef;border-bottom:1px solid #99c}"
        ".rel{position:relative;top:3px;left:2px;background:#fde} #c1{position:relative;height:80px;background:#efe;margin:4px}"
        ".sa{position:absolute;width:30px;height:10px;background:#f80} .sb{position:absolute;right:0;bottom:0;width:20px;"
        "height:10px;background:#08f} .sf{position:absolute;top:2px;bottom:2px;right:30px;width:8px;background:#0a0}"
        ".fl{float:left;width:40px;height:20px;background:#ccc} #fx{display:flex;gap:3px;background:#ffe}"
        "#fx>div{background:#cfc;padding:2px} #fw{display:flex;flex-wrap:wrap;width:260px;background:#fef}"
        "#fw>div{background:#ddf;width:80px;border:1px solid #66a} #gr{display:grid;grid-template-columns:1fr 1fr;gap:2px;"
        "background:#eff} #gr>div{background:#fcc} .ib{display:inline-block;width:30px;height:12px;background:#a0a}"
        "#mc{column-count:2;column-gap:10px;width:300px} td{background:#dde;padding:1px 3px} .in{height:5px;background:#369}</style>"
        "<div id=top class=b>top</div>"
        "<div id=c1><div id=in1 class=b>in1</div><div id=sa1 class=sa>sa</div><div id=in2 class=b>in2 <span class=rel id=r1>rel"
        "</span></div><div id=sa2 class=sa>sa2</div><div class=sb>sb</div><div id=sf class=sf></div></div>"
        "<div id=fl class=b><div class=fl id=f1></div><div class=fl></div>float text <span class=ib></span> "
        "<span class=ib id=ib2></span> more</div>"
        "<div id=fx><div id=x1>one<div class=in></div></div><div id=x2>two two</div><div id=x3 class=rel>three</div></div>"
        "<div id=fw><div id=w1>w1</div><div id=w2>w2 w2</div><div id=w3><div class=in></div>w3</div><div id=w4>w4</div></div>"
        "<div id=gr><div id=g1>g1</div><div id=g2>g2</div><div id=g3>g3<div class=in></div></div></div>"
        "<div id=mc><p id=m1>col one text that is longer to flow into columns and more words here</p><p id=m2>more text</p></div>"
        "<table><tr><td id=t1>a</td><td id=t2>b b</td></tr><tr><td>c</td><td id=t3>d</td></tr></table>"
        "<div id=last class=b>last</div>";
    ph h = ph_make(page, "");
    embi_paint_cache *c = embi_paint_cache_create();
    embi_paint_cache_keep_next(c, true);
    embi_dl out;
    embi_dl_init(&out);
    keep_paint(&h, c, &out, false);
    static const char *const ids[] = {"top", "in1", "in2", "sa1", "sa2", "sf", "fl", "f1", "ib2", "x1", "x2", "x3", "w1", "w2",
                                      "w3", "w4", "g1", "g2", "g3", "m1", "m2", "t1", "t2", "t3", "last", "r1", "c1"};
    const uint32_t nids = sizeof ids / sizeof ids[0];
    uint32_t rng = 77u, bad = 0u, reshaped = 0u, copied = 0u;
    for (int step = 0; step < 700; step++) {
        rng = rng * 1664525u + 1013904223u;
        const char *id = ids[(rng >> 8) % nids];
        char v[64];
        switch ((rng >> 16) % 8u) {
        case 0:
            snprintf(v, sizeof v, "height:%upx", 10u + (rng >> 4) % 40u);
            break;
        case 1:
            snprintf(v, sizeof v, "width:%upx", 20u + (rng >> 4) % 200u);
            break;
        case 2:
            snprintf(v, sizeof v, "margin-top:%upx", (rng >> 4) % 20u);
            break;
        case 3:
            snprintf(v, sizeof v, "padding:%upx", (rng >> 4) % 12u);
            break;
        case 4:
            snprintf(v, sizeof v, "top:%upx;left:%upx", (rng >> 4) % 20u, (rng >> 9) % 20u);
            break;
        case 5:
            snprintf(v, sizeof v, "display:%s", (rng & 16u) != 0 ? "none" : "block");
            break;
        case 6:
            snprintf(v, sizeof v, "font-size:%upx", 8u + (rng >> 4) % 14u);
            break;
        default:
            snprintf(v, sizeof v, "position:%s;top:%upx", (rng & 16u) != 0 ? "relative" : "static", (rng >> 4) % 9u);
            break;
        }
        set_attr(&h, id, "style", v);
        embi_paint_keep_stats st = keep_once(&h, c, &out);
        reshaped += st.reshaped;
        copied += st.parts > 0 ? 1u : 0u;
        if (!equals_full(&h, &out)) {
            if (bad < 4u) {
                SDL_Log("  differs after step %d (%s: %s)", step, id, v);
            }
            bad++;
        }
    }
    embi_paint_keep_stats st;
    embi_paint_cache_keep_stats(c, &st);
    SDL_Log("generated containers: %llu kept builds, %llu refused, %u with parts copied, %u parts reshaped, %u differ",
            (unsigned long long)st.builds, (unsigned long long)st.refused, copied, reshaped, bad);
    EMB_CHECK_EQ_INT((int)bad, 0);
    EMB_CHECK_EQ_INT((int)(embi_incr_verify_failures() - fails0), 0);
    EMB_CHECK(st.builds > 600u);
    EMB_CHECK(copied > 400u);
    EMB_CHECK(reshaped > 20u);
    embi_incr_set_verify(0);
    embi_dl_free(&out);
    embi_paint_cache_free(c);
    ph_free(&h);
}

/* ------------------------------------------------------------------ containers laid out again around kept content */

/* A page of rows, then box (styled by style: a grid of fixed rows, whose children the layout cache gives back) above a block
 * top in a flex column of fixed height (box takes what top leaves: a new height of top lays box out again without restyling
 * it or moving it), then container. */
static void around_page(char *buf, size_t cap, const char *style, const char *container)
{
    size_t k = (size_t)snprintf(buf, cap,
                                "<style>html,body{margin:0} .r{height:12px;background:#eef} .c{display:grid;grid-auto-rows:15px;"
                                "width:300px;background:#ffe} .c>div{height:14px;flex:none;background:#eef;border-bottom:1px solid "
                                "#99c} #wrap{display:flex;flex-direction:column;height:120px} #top{height:20px;flex:none;background:#ccc}"
                                "#box{flex:1 1 0;min-height:0}%s</style>%s<div id=wrap><div id=box class=c>",
                                style, k_rows);
    for (int i = 0; i < 10; i++) {
        /* the fourth is a step 6 unit (positioned), whose clip is box's */
        k += (size_t)snprintf(buf + k, cap - k, "<div%s>inner %d <b>b</b></div>", i == 3 ? " style=position:relative;left:2px" : "",
                              i);
    }
    (void)snprintf(buf + k, cap - k, "</div><div id=top></div></div>%s", container);
}

/* A scroll container that shrinks is laid out again (a new fragment), while its content stays: the parts inside it are still
 * copied, under the new container's scroll entry. */
EMB_TEST(a_resized_scroll_container_keeps_its_content)
{
    char page[4096];
    around_page(page, sizeof page, "#box{overflow:auto}", "");
    ph h = ph_make(page, "");
    embi_paint_cache *c = embi_paint_cache_create();
    embi_paint_cache_keep_next(c, true);
    embi_dl out;
    embi_dl_init(&out);
    keep_paint(&h, c, &out, false);
    embi_frag *f = (embi_frag *)frag_of(embi_layout_root(h.eng, h.doc), ph_id(&h, "box"));
    EMB_REQUIRE(f != nullptr);
    embi_layout_frag_set_scroll(h.eng, h.doc, f, 0.0f, 7.5f);
    keep_paint(&h, c, &out, true); /* the list before has the offset */
    set_attr(&h, "top", "style", "height:40px");
    embi_paint_keep_stats st = keep_once(&h, c, &out);
    SDL_Log("resized scroll container: parts %u items %u painted %u rescrolled %u empties %u", st.parts, st.items, st.painted,
            st.rescrolled, st.empties);
    EMB_CHECK(equals_full(&h, &out));
    EMB_CHECK_EQ_INT((int)st.builds, 2);
    EMB_CHECK(st.rescrolled >= 1u);
    EMB_CHECK(st.parts >= 10u + 4u); /* its rows and the rows above it */
    /* and scrolled again, then smaller */
    f = (embi_frag *)frag_of(embi_layout_root(h.eng, h.doc), ph_id(&h, "box"));
    EMB_REQUIRE(f != nullptr);
    embi_layout_frag_set_scroll(h.eng, h.doc, f, 0.0f, 31.25f);
    keep_paint(&h, c, &out, true);
    set_attr(&h, "top", "style", "height:10.5px");
    st = keep_once(&h, c, &out);
    EMB_CHECK(equals_full(&h, &out));
    EMB_CHECK(st.parts >= 10u + 4u);
    embi_dl_free(&out);
    embi_paint_cache_free(c);
    ph_free(&h);
}

/* A box that clips its content (overflow: hidden or clip, a border radius) changes size: its clip changes, while the parts
 * inside it, which name the new clip, are copied. Every list equals a full build. */
EMB_TEST(a_resized_clip_keeps_its_content)
{
    static const char *const styles[] = {"#box{overflow:hidden}", "#box{overflow:hidden;border-radius:9px}", "#box{overflow:clip}"};
    for (uint32_t s = 0; s < sizeof styles / sizeof styles[0]; s++) {
        char page[4096];
        around_page(page, sizeof page, styles[s], "");
        ph h = ph_make(page, "");
        embi_paint_cache *c = embi_paint_cache_create();
        embi_paint_cache_keep_next(c, true);
        embi_dl out;
        embi_dl_init(&out);
        keep_paint(&h, c, &out, false);
        static const char *const sizes[] = {"height:40px", "height:5px", "height:41.5px", ""};
        for (uint32_t i = 0; i < sizeof sizes / sizeof sizes[0]; i++) {
            set_attr(&h, "top", "style", sizes[i]);
            embi_paint_keep_stats st = keep_once(&h, c, &out);
            if (i == 0) {
                SDL_Log("resized clip (%s): parts %u items %u painted %u", styles[s], st.parts, st.items, st.painted);
            }
            EMB_CHECK(equals_full(&h, &out));
            EMB_CHECK_EQ_INT((int)st.builds, (int)i + 1);
            EMB_CHECK(st.parts >= 10u + 4u); /* its rows and the rows above it */
        }
        embi_dl_free(&out);
        embi_paint_cache_free(c);
        ph_free(&h);
    }
}

/* Generated moves by whole and fractional pixels, transforms, clips, scroll containers and (when cached) SVG images and form
 * controls. Every list equals a full build (without the cached ones: like the control text, see generated, an SVG image is
 * drawn from the cache's own state) and the library's own check finds nothing. */
static void generated_around(bool cached)
{
    embi_incr_set_verify(2);
    const uint32_t fails0 = embi_incr_verify_failures();
    char page[8192];
    char tail[2048];
    snprintf(tail, sizeof tail,
             "<div id=tf class=c style=transform:rotate(2deg)><div>t1</div><div>t2%s</div></div>"
             "<div id=cl class=c style=overflow:hidden;height:30px><div>c1</div><div>c2</div><div>c3</div></div>"
             "<div id=side style=position:absolute;left:500px;top:4px;width:80px;background:#fde>side</div>%s",
             cached ? " <svg id=sv width=40 height=14><rect id=sr width=10 height=10 fill=red /><circle cx=20 cy=7 r=5 "
                      "fill=blue /></svg>"
                    : "",
             cached ? "<div class=c><div><input id=in value=typed> <button>press</button></div><div><input type=checkbox "
                        "checked> <select><option>one</option></select></div></div>"
                      : "");
    around_page(page, sizeof page, "#box{overflow:auto}", tail);
    ph h = ph_make(page, "");
    embi_paint_cache *c = embi_paint_cache_create();
    embi_paint_cache_keep_next(c, true);
    embi_dl out;
    embi_dl_init(&out);
    keep_paint(&h, c, &out, false);
    uint32_t rng = 11u, copied = 0u, empties = 0u, rescrolled = 0u;
    for (int step = 0; step < 300; step++) {
        rng = rng * 1664525u + 1013904223u;
        const uint32_t r = (rng >> 8) % (cached ? 8u : 6u), q = (rng >> 12) % 64u;
        char v[96];
        switch (r) {
        case 0: /* everything below the rows moves, by whole or fractional pixels */
            snprintf(v, sizeof v, "display:flex;flex-direction:column;margin-top:%u.%upx", q % 9u, (q & 1u) != 0 ? 5u : 0u);
            set_attr(&h, "rows", "style", v);
            break;
        case 1:
            snprintf(v, sizeof v, "transform:rotate(%udeg) translate(%u.25px,0.5px)", q % 7u, q % 3u);
            set_attr(&h, "tf", "style", v);
            break;
        case 2:
            snprintf(v, sizeof v, "overflow:hidden;height:%u.%upx", 20u + q % 30u, (q & 2u) != 0 ? 5u : 0u);
            set_attr(&h, "cl", "style", v);
            break;
        case 3:
            snprintf(v, sizeof v, "height:%upx", q % 50u);
            set_attr(&h, "top", "style", v);
            break;
        case 4: {
            embi_frag *f = (embi_frag *)frag_of(embi_layout_root(h.eng, h.doc), ph_id(&h, "box"));
            if (f != nullptr) {
                embi_layout_frag_set_scroll(h.eng, h.doc, f, 0.0f, (float)(q % 40u) + ((q & 4u) != 0 ? 0.375f : 0.0f));
            }
            break;
        }
        case 6:
            snprintf(v, sizeof v, "%u", 4u + q % 12u);
            set_attr(&h, "sr", "width", v);
            break;
        case 7:
            snprintf(v, sizeof v, "%u", 30u + q % 20u);
            set_attr(&h, "sv", "width", v);
            break;
        default: /* 5 */
            snprintf(v, sizeof v, "position:absolute;left:500px;top:%u.%upx;width:80px;background:#fde", q % 20u,
                     (q & 8u) != 0 ? 25u : 0u);
            set_attr(&h, "side", "style", v);
            break;
        }
        embi_paint_keep_stats st = keep_once(&h, c, &out);
        if (!cached && !equals_full(&h, &out)) {
            SDL_Log("  differs after step %d (r=%u: %s)", step, r, v);
            EMB_REQUIRE(false);
        }
        copied += st.parts > 0 ? 1u : 0u;
        empties += st.empties;
        rescrolled += st.rescrolled;
    }
    embi_paint_keep_stats st;
    embi_paint_cache_keep_stats(c, &st);
    SDL_Log("generated around: %llu kept builds, %llu refused, %u with parts copied, %u empty parts, %u rescrolled",
            (unsigned long long)st.builds, (unsigned long long)st.refused, copied, empties, rescrolled);
    EMB_CHECK_EQ_INT((int)(embi_incr_verify_failures() - fails0), 0);
    EMB_CHECK(st.builds > 200u);
    EMB_CHECK(copied > 200u);
    EMB_CHECK(empties > 0u);
    EMB_CHECK(rescrolled > 0u);
    embi_incr_set_verify(0);
    embi_dl_free(&out);
    embi_paint_cache_free(c);
    ph_free(&h);
}

EMB_TEST(generated_moves_transforms_clips_and_svg_equal_a_full_build)
{
    generated_around(false);
}

EMB_TEST(generated_moves_with_svg_and_form_controls)
{
    generated_around(true);
}

/* ------------------------------------------------------------------ the control text cache across kept builds */

static void new_input(ph *h, embi_node *parent, const char *value, embi_element **out)
{
    embi_element *el = nullptr;
    *out = nullptr;
    EMB_REQUIRE(embi_dom_create_element(h->doc, S("input"), &el) == EMBI_DOM_OK);
    EMB_REQUIRE(embi_el_set_attribute(el, S("value"), embi_dstr_from_utf8(h->doc->slab, S(value))) == EMBI_DOM_OK);
    EMB_REQUIRE(embi_append_child(parent, &el->base) == EMBI_DOM_OK);
    *out = el;
}

/* A control that leaves the document while only builds that keep parts run: its text goes from the cache (the cache stays
 * bounded), while the text of a control whose items are copied stays (the copied items draw its runs). */
EMB_TEST(control_text_is_bounded_across_kept_builds)
{
    embi_incr_set_verify(2);
    const uint32_t fails0 = embi_incr_verify_failures();
    ph h = ph_make("<style>.row{height:14px;background:#eef} #side{position:absolute;left:600px;top:10px;width:150px;"
                   "background:#ffe} #keep,#list{display:flex;flex-direction:column}</style><div id=side>s</div>"
                   "<div id=keep><div><input id=stay value=stays></div></div><div id=list><div class=row>a</div>"
                   "<div class=row>b</div></div>",
                   "");
    embi_paint_cache *c = embi_paint_cache_create();
    embi_paint_cache_keep_next(c, true);
    embi_dl out;
    embi_dl_init(&out);
    keep_paint(&h, c, &out, false);
    EMB_CHECK_EQ_INT((int)embi_paint_cache_controls(c), 1);
    embi_element *list = ph_id(&h, "list");
    uint32_t most = 0, kept_parts = 0;
    for (int i = 0; i < 200; i++) {
        embi_element *inp = nullptr;
        new_input(&h, &list->base, (i & 1) != 0 ? "hello" : "world", &inp);
        EMB_REQUIRE(inp != nullptr);
        embi_paint_keep_stats st = keep_once(&h, c, &out);
        kept_parts += st.parts;
        most = embi_paint_cache_controls(c) > most ? embi_paint_cache_controls(c) : most;
        EMB_REQUIRE(embi_remove_child(&list->base, &inp->base) == EMBI_DOM_OK);
        set_attr(&h, "side", "style", (i & 1) != 0 ? "top:30px" : "top:0");
        st = keep_once(&h, c, &out);
        kept_parts += st.parts;
        most = embi_paint_cache_controls(c) > most ? embi_paint_cache_controls(c) : most;
    }
    embi_paint_keep_stats st;
    embi_paint_cache_keep_stats(c, &st);
    SDL_Log("control text: at most %u entries, %u at the end, %llu kept builds, %u parts copied (last: missed %u reshaped %u)",
            most, embi_paint_cache_controls(c), (unsigned long long)st.builds, kept_parts, st.missed, st.reshaped);
    EMB_CHECK_EQ_INT((int)st.builds, 400);
    EMB_CHECK(kept_parts > 400u);
    EMB_CHECK(most <= 3u);
    EMB_CHECK_EQ_INT((int)embi_paint_cache_controls(c), 1); /* the input that stays, whose items were copied */
    EMB_CHECK_EQ_INT((int)(embi_incr_verify_failures() - fails0), 0);
    embi_incr_set_verify(0);
    embi_dl_free(&out);
    embi_paint_cache_free(c);
    ph_free(&h);
}

/* The text items of d: their count, and the position and size of each in out (up to cap). */
static uint32_t text_items(const embi_dl *d, float (*out)[4], uint32_t cap)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < d->items.len; i++) {
        if (d->items.data[i].kind == EMBI_DI_TEXT) {
            if (n < cap) {
                memcpy(out[n], d->items.data[i].rect, sizeof out[n]);
            }
            n++;
        }
    }
    return n;
}

/* A control's text from the control text cache: a field that wraps (a textarea) breaks its lines again when its width
 * changes, one that does not (an input) keeps them. The text items equal those of a build with a new cache. */
EMB_TEST(a_resized_control_breaks_its_lines_as_a_new_cache_does)
{
    ph h = ph_make("<textarea id=ta style=\"width:220px;height:90px;font-size:12px\">one two three four five six seven eight "
                   "nine ten eleven twelve thirteen</textarea><input id=in style=\"width:220px\" value=\"a single line of "
                   "text that does not wrap\">",
                   "");
    embi_paint_cache *c = embi_paint_cache_create();
    embi_dl out;
    embi_dl_init(&out);
    keep_paint(&h, c, &out, false);
    float a0[64][4];
    const uint32_t n0 = text_items(&out, a0, 64);
    static const char *const widths[] = {"width:70px", "width:130px", "width:221.5px"};
    for (uint32_t w = 0; w < sizeof widths / sizeof widths[0]; w++) {
        char v[96];
        snprintf(v, sizeof v, "%s;height:90px;font-size:12px", widths[w]);
        set_attr(&h, "ta", "style", v);
        set_attr(&h, "in", "style", widths[w]);
        keep_paint(&h, c, &out, false);
        embi_paint_cache *c2 = embi_paint_cache_create();
        embi_dl fresh;
        embi_dl_init(&fresh);
        keep_paint(&h, c2, &fresh, false);
        float a[64][4], b[64][4];
        const uint32_t n = text_items(&out, a, 64), m = text_items(&fresh, b, 64);
        SDL_Log("resized controls (%s): %u text items (%u before), %u with a new cache", widths[w], n, n0, m);
        EMB_CHECK_EQ_INT((int)n, (int)m);
        EMB_CHECK(n <= 64u && memcmp(a, b, sizeof a[0] * (n < m ? n : m)) == 0);
        if (w == 0) {
            EMB_CHECK(n > n0); /* the textarea's lines broke again */
        }
        embi_dl_free(&fresh);
        embi_paint_cache_free(c2);
    }
    embi_dl_free(&out);
    embi_paint_cache_free(c);
    ph_free(&h);
}

/* ------------------------------------------------------------------ walks below kept boxes left out */

/* Whether got equals a full build and notes in the list what the full build notes on its way: the scroll containers and
 * whether a scroll must build the list again (a sticky box). */
static bool equals_full_scrolls(ph *h, const embi_dl *got)
{
    embi_dl fresh;
    embi_dl_init(&fresh);
    embi_paint_document(&fresh, h->eng, h->doc, &k_cfg);
    bool eq = embi_dl_equal(got, &fresh) && got->scrolls.len == fresh.scrolls.len && got->scroll_rigid == fresh.scroll_rigid;
    if (!eq) {
        SDL_Log("  items got=%u fresh=%u scrolls %u/%u rigid %d/%d", got->items.len, fresh.items.len, got->scrolls.len,
                fresh.scrolls.len, (int)got->scroll_rigid, (int)fresh.scroll_rigid);
    }
    embi_dl_free(&fresh);
    return eq;
}

/* A stacking context without a group of its own gets one when a blend is inside it: the group's begin goes in before the
 * context's items after they were painted (composite.c, embi_pb_isolate_from), and the records of its content go. The parts
 * recorded in it are not kept, so a later build paints its rows again; the rows of another column are still copied, and
 * every list equals a full build. */
EMB_TEST(parts_in_a_context_isolated_for_a_blend_are_not_copied)
{
    ph h = ph_make("<style>html,body{margin:0} #s>div{height:12px;border-bottom:1px solid #ccd} #s span{background:#fdd}"
                   "</style><div id=s style=will-change:transform;display:flex;flex-direction:column>"
                   "<div>row a <span>x</span> y</div><div>row b <span>x</span> y</div><div>row c <span>x</span> y</div>"
                   "<div>row d <span>x</span> y</div><div id=e style=mix-blend-mode:multiply>row e <span>x</span> y</div>"
                   "<div>row f <span>x</span> y</div></div><div style=display:flex;flex-direction:column>"
                   "<div>row u <span>x</span> y</div><div>row v <span>x</span> y</div></div><div id=t style=height:4px>t</div>",
                   "");
    embi_paint_cache *c = embi_paint_cache_create();
    embi_paint_cache_keep_next(c, true);
    embi_dl out;
    embi_dl_init(&out);
    keep_paint(&h, c, &out, false);
    uint32_t copied = 0, bad = 0;
    static const char *const ts[] = {"height:5px", "height:6px", "height:7px"};
    for (uint32_t i = 0; i < sizeof ts / sizeof ts[0]; i++) {
        set_attr(&h, "t", "style", ts[i]);
        embi_paint_keep_stats st = keep_once(&h, c, &out);
        copied += st.parts;
        if (!equals_full_scrolls(&h, &out)) {
            bad++;
        }
    }
    EMB_CHECK_EQ_INT((int)bad, 0);
    EMB_CHECK(copied > 0u);
    embi_dl_free(&out);
    embi_paint_cache_free(c);
    ph_free(&h);
}

/* Changes that make a context appear below a box whose walk found none, while the layout keeps the fragments: the box is in
 * the layout's record (not kept), and its walk is not left out. Each step's list equals a full build. */
EMB_TEST(a_context_that_appears_below_a_bare_box_is_found)
{
    ph h = ph_make("<style>html,body{margin:0} #s>div{height:12px;border-bottom:1px solid #ccd}</style>"
                   "<div id=s><div id=a>a</div><div id=b>b</div><div id=c style=isolation:isolate>c "
                   "<span id=g style=position:relative;z-index:3>g</span></div><div id=d>d</div><div id=e>e</div>"
                   "<div id=f>f</div></div><div id=t>t</div>",
                   "");
    embi_paint_cache *c = embi_paint_cache_create();
    embi_paint_cache_keep_next(c, true);
    embi_dl out;
    embi_dl_init(&out);
    keep_paint(&h, c, &out, false);
    static const struct {
        const char *id, *style;
    } steps[] = {{"t", "height:5px"},
                 {"c", ""},
                 {"c", "isolation:isolate"},
                 {"t", "height:6px"},
                 {"c", "opacity:.5"},
                 {"c", ""},
                 {"g", "position:relative"},
                 {"t", "height:7px"},
                 {"g", "position:relative;z-index:3"},
                 {"a", "position:relative"},
                 {"a", "position:relative;z-index:1"},
                 {"t", "height:8px"},
                 {"c", "contain:paint"},
                 {"c", ""}};
    uint32_t bad = 0;
    for (uint32_t i = 0; i < sizeof steps / sizeof steps[0]; i++) {
        set_attr(&h, steps[i].id, "style", steps[i].style);
        (void)keep_once(&h, c, &out);
        if (!equals_full_scrolls(&h, &out)) {
            SDL_Log("  differs after %s: '%s'", steps[i].id, steps[i].style);
            bad++;
        }
    }
    EMB_CHECK_EQ_INT((int)bad, 0);
    embi_dl_free(&out);
    embi_paint_cache_free(c);
    ph_free(&h);
}

/* Generated changes on a page of sections of rows, where a kept section is not walked again for its contexts and units when
 * the build before found none below it (paint.c, bare_skip): z-index contexts, positioned and sticky boxes, opacity groups,
 * scroll and clip containers come and go deep in the sections, rows and sections become contexts or units and stop being
 * ones by changes of their paint only (in a flex column and in block flow, where the layout keeps a section's fragment),
 * and sections move and change size. Every list equals a full build, with the same scroll containers and sticky state, and
 * the walks are left out often. */
EMB_TEST(generated_contexts_below_kept_boxes_equal_a_full_build)
{
    embi_incr_set_verify(2);
    const uint32_t fails0 = embi_incr_verify_failures();
    enum { NS = 10, NR = 8 };
    char page[16384];
    size_t k = (size_t)snprintf(page, sizeof page,
                                "<style>html,body{margin:0} .s{background:#eef;margin:2px} .s>div{height:12px;"
                                "border-bottom:1px solid #ccd} .s>div>span{background:#fdd}</style><div id=all "
                                "style=display:flex;flex-direction:column>");
    for (int g = 0; g < NS; g++) {
        if (g == NS / 2) {
            /* the second half in block flow, where a section stays when only a row's paint changes */
            k += (size_t)snprintf(page + k, sizeof page - k, "</div><div id=blk>");
        }
        k += (size_t)snprintf(page + k, sizeof page - k, "<div id=s%d class=s>", g);
        for (int j = 0; j < NR; j++) {
            k += (size_t)snprintf(page + k, sizeof page - k, "<div id=d%d_%d>row %d <span id=p%d_%d>x</span> y</div>", g, j, j,
                                  g, j);
        }
        k += (size_t)snprintf(page + k, sizeof page - k, "</div>");
    }
    (void)snprintf(page + k, sizeof page - k, "</div>");
    ph h = ph_make(page, "");
    set_attr(&h, "p1_3", "style", "position:relative;z-index:2");
    set_attr(&h, "p2_5", "style", "opacity:.5");
    set_attr(&h, "s3", "style", "overflow:auto;height:40px");
    set_attr(&h, "p3_6", "style", "position:sticky;top:0");
    embi_paint_cache *c = embi_paint_cache_create();
    embi_paint_cache_keep_next(c, true);
    embi_dl out;
    embi_dl_init(&out);
    keep_paint(&h, c, &out, false);
    static const char *const span_styles[] = {"",
                                              "position:relative;z-index:3",
                                              "position:relative;top:1px",
                                              "position:sticky;top:0",
                                              "opacity:.5",
                                              "display:inline-block;overflow:auto;width:8px;height:8px",
                                              "display:none",
                                              "position:absolute;z-index:-1;left:300px"};
    static const char *const row_styles[] = {"", "height:20px", "overflow:hidden;height:8px", "position:relative;z-index:1",
                                             "isolation:isolate"};
    /* Paint-only changes of rows and sections that make or drop a context or a step 6 unit while the layout keeps the
     * fragments: the walk below a section found nothing the build before, and must look again when its box was not kept. */
    static const char *const ctx_styles[] = {"",
                                             "opacity:.4",
                                             "transform:scale(1.1)",
                                             "position:sticky;top:0",
                                             "contain:paint",
                                             "isolation:isolate",
                                             "will-change:transform",
                                             "filter:blur(1px)",
                                             "mix-blend-mode:multiply",
                                             "position:relative;z-index:-1",
                                             "opacity:.4;transform:scale(1.1)",
                                             ""};
    static char was[3][NS][NR][96]; /* the style each element has: sections, rows, spans */
    memset(was, 0, sizeof was);
    snprintf(was[2][1][3], sizeof was[2][1][3], "position:relative;z-index:2");
    snprintf(was[2][2][5], sizeof was[2][2][5], "opacity:.5");
    snprintf(was[0][3][0], sizeof was[0][3][0], "overflow:auto;height:40px");
    snprintf(was[2][3][6], sizeof was[2][3][6], "position:sticky;top:0");
    uint32_t rng = 5u, bad = 0u, bare = 0u, copied = 0u;
    for (int step = 0; step < 600; step++) {
        rng = rng * 1664525u + 1013904223u;
        const uint32_t r = (rng >> 8) % 8u, q = (rng >> 20) % 64u;
        uint32_t g = (rng >> 12) % NS, j = (rng >> 16) % NR;
        char id[24], v[96];
        switch (r) {
        case 0:
            snprintf(id, sizeof id, "s%u", g);
            snprintf(v, sizeof v, "padding-top:%upx%s", q % 9u, g == 3u ? ";overflow:auto;height:40px" : "");
            break;
        case 1:
            snprintf(id, sizeof id, "p%u_%u", g, j);
            snprintf(v, sizeof v, "%s", span_styles[q % (sizeof span_styles / sizeof span_styles[0])]);
            break;
        case 2:
            snprintf(id, sizeof id, "d%u_%u", g, j);
            snprintf(v, sizeof v, "%s", row_styles[q % (sizeof row_styles / sizeof row_styles[0])]);
            break;
        case 3:
            snprintf(id, sizeof id, "s%u", g);
            snprintf(v, sizeof v, "%s", (q & 1u) != 0 ? "overflow:auto;height:50px" : "margin-left:4px");
            break;
        case 4:
            snprintf(id, sizeof id, "d%u_%u", g, j);
            snprintf(v, sizeof v, "%s", ctx_styles[q % (sizeof ctx_styles / sizeof ctx_styles[0])]);
            break;
        case 5:
            snprintf(id, sizeof id, "s%u", g);
            snprintf(v, sizeof v, "%s%s", ctx_styles[q % (sizeof ctx_styles / sizeof ctx_styles[0])],
                     g == 3u ? ";overflow:auto;height:40px" : "");
            break;
        case 6: {
            /* a z-index given to or taken from a box that stays positioned: a context with a z-index appears or goes while
             * the box keeps its place */
            const char *cur = (q & 1u) != 0 ? was[2][g][j] : was[1][g][j];
            snprintf(id, sizeof id, "%s%u_%u", (q & 1u) != 0 ? "p" : "d", g, j);
            const bool plain = strcmp(cur, "position:relative") == 0;
            snprintf(v, sizeof v, "%s", plain ? "position:relative;z-index:2" : "position:relative");
            break;
        }
        default:
            /* the third row of a section in block flow made a context or not, while the span in it may have a z-index: the
             * span's context then belongs to the row's, or to the page's, and the section's walk finds it */
            j = 2u;
            g = NS / 2u + g % (NS - NS / 2u);
            snprintf(id, sizeof id, "d%u_%u", g, j);
            snprintf(v, sizeof v, "%s", was[1][g][j][0] == 0 ? "isolation:isolate" : "");
            break;
        }
        char *prev = (r == 1u || (r == 6u && (q & 1u) != 0)) ? was[2][g][j]
                     : (r == 2u || r == 4u || r >= 6u)          ? was[1][g][j]
                                                                : was[0][g][0];
        char before[96];
        snprintf(before, sizeof before, "%s", prev);
        snprintf(prev, 96, "%s", v);
        set_attr(&h, id, "style", v);
        if ((q & 7u) == 0u) {
            embi_frag *f = (embi_frag *)frag_of(embi_layout_root(h.eng, h.doc), ph_id(&h, "s3"));
            if (f != nullptr && (f->flags & EMBI_FF_SCROLL) != 0) { /* only a scroll container scrolls */
                embi_layout_frag_set_scroll(h.eng, h.doc, f, 0.0f, (float)(q % 30u));
            }
        }
        embi_paint_keep_stats st = keep_once(&h, c, &out);
        bare += st.bare;
        copied += st.parts > 0 ? 1u : 0u;
        if (!equals_full_scrolls(&h, &out)) {
            if (bad < 12u) {
                SDL_Log("  differs after step %d (%s: '%s', was '%s')", step, id, v, before);
            }
            bad++;
        }
    }
    embi_paint_keep_stats st;
    embi_paint_cache_keep_stats(c, &st);
    SDL_Log("generated contexts: %llu kept builds, %llu refused, %u with parts copied, %u walks left out, %u differ",
            (unsigned long long)st.builds, (unsigned long long)st.refused, copied, bare, bad);
    EMB_CHECK_EQ_INT((int)bad, 0);
    EMB_CHECK_EQ_INT((int)(embi_incr_verify_failures() - fails0), 0);
    EMB_CHECK(st.builds > 500u);
    EMB_CHECK(bare > 1000u);
    embi_incr_set_verify(0);
    embi_dl_free(&out);
    embi_paint_cache_free(c);
    ph_free(&h);
}

/* ------------------------------------------------------------------ step 6 units laid out again with the same children */

/* A virtual list: absolutely positioned rows in a container whose width a drag of the panel beside it changes. Every row is laid
 * out again to the new width, but its children (sized by their content) are the fragments the layout cache gives back, where
 * they were. */
static void unit_rows_page(char *buf, size_t cap, int n)
{
    size_t k = 0;
    k += (size_t)snprintf(buf + k, cap - k,
                          "<style>html,body{margin:0} #wrap{display:flex;width:700px} #side{width:var(--w,300px);flex:none}"
                          "#dock{flex:1;min-width:0;height:300px;overflow:auto;position:relative}"
                          "#sp{position:relative;height:%dpx} .row{position:absolute;left:0;right:0;height:20px;display:flex;"
                          "align-items:center;gap:4px;padding-right:6px;white-space:nowrap} .eye{width:18px;height:20px;flex:none}"
                          ".ico{width:12px;height:12px;flex:none;background:#79c} .name{overflow:hidden;text-overflow:ellipsis}"
                          ".sel{background:#235} .bd{border-bottom:1px solid #444} .hid{visibility:hidden} .out{outline:1px solid red}"
                          ".end{justify-content:flex-end}"
                          "</style><div id=wrap><div id=dock><div id=sp>",
                          n * 20);
    for (int i = 0; i < n; i++) {
        k += (size_t)snprintf(buf + k, cap - k,
                              "<div id=r%d class=row style=top:%dpx><span class=eye></span><span class=ico></span>"
                              "<span id=n%d class=name>item %d</span></div>",
                              i, i * 20, i, i);
    }
    (void)snprintf(buf + k, cap - k, "</div></div><div id=side>side</div></div><div id=after>after</div>");
}

/* A row that paints nothing itself is copied whole (EMBI_LCH_LAID): its own record takes the new width. One with a background,
 * a border or an outline is painted again, as is one whose children changed. */
EMB_TEST(a_unit_laid_out_again_with_the_same_children_is_copied)
{
    embi_incr_set_verify(2);
    const uint32_t fails0 = embi_incr_verify_failures();
    char page[16384];
    unit_rows_page(page, sizeof page, 12);
    ph h = ph_make(page, "");
    set_attr(&h, "r3", "class", "row sel");
    set_attr(&h, "r5", "class", "row bd");
    set_attr(&h, "r7", "class", "row out");
    embi_paint_cache *c = embi_paint_cache_create();
    embi_paint_cache_keep_next(c, true);
    embi_dl out;
    embi_dl_init(&out);
    keep_paint(&h, c, &out, false);
    set_attr(&h, "side", "style", "--w:340px");
    embi_paint_keep_stats st = keep_once(&h, c, &out);
    SDL_Log("rows laid out again: parts %u items %u painted %u laid %u reshaped %u", st.parts, st.items, st.painted, st.laid,
            st.reshaped);
    EMB_CHECK(equals_full(&h, &out));
    EMB_CHECK_EQ_INT((int)st.builds, 1);
    EMB_CHECK_EQ_INT((int)st.laid, 9); /* all but r3, r5 and r7 */
    /* one row's child laid out again with the width: that row is painted again (a text that changed is shaped again, which
     * frees the runs the list names: that build is a full one) */
    set_attr(&h, "n4", "style", "padding-left:2px");
    set_attr(&h, "side", "style", "--w:330px");
    st = keep_once(&h, c, &out);
    EMB_CHECK(equals_full(&h, &out));
    EMB_CHECK_EQ_INT((int)st.laid, 8);
    /* a row that is hidden makes no record of its own: painted again; one that lost its background is copied */
    set_attr(&h, "r3", "class", "row hid");
    set_attr(&h, "r5", "class", "row");
    (void)keep_once(&h, c, &out);
    set_attr(&h, "side", "style", "--w:310px");
    st = keep_once(&h, c, &out);
    EMB_CHECK(equals_full(&h, &out));
    EMB_CHECK_EQ_INT((int)st.laid, 10);
    EMB_CHECK_EQ_INT((int)(embi_incr_verify_failures() - fails0), 0);
    embi_incr_set_verify(0);
    embi_dl_free(&out);
    embi_paint_cache_free(c);
    ph_free(&h);
}

/* Generated changes of such a list: the container's width, the rows' classes, texts and places, rows replaced by equal new
 * elements (which the box tree may adopt: a kept box then holds another element), added and removed. Every list equals a full
 * build and the library's own check (records with their elements and border boxes) finds nothing. */
EMB_TEST(generated_changes_of_laid_units_equal_a_full_build)
{
    embi_incr_set_verify(2);
    const uint32_t fails0 = embi_incr_verify_failures();
    char page[16384];
    unit_rows_page(page, sizeof page, 16);
    ph h = ph_make(page, "");
    embi_paint_cache *c = embi_paint_cache_create();
    embi_paint_cache_keep_next(c, true);
    embi_dl out;
    embi_dl_init(&out);
    keep_paint(&h, c, &out, false);
    static const char *const cls[] = {"row", "row", "row", "row sel", "row bd", "row hid", "row out", "row end"};
    uint32_t rng = 99u, laid = 0u, added = 0u;
    for (int step = 0; step < 400; step++) {
        const int ops = 1 + (int)((rng >> 12) % 2u);
        for (int op = 0; op < ops; op++) {
            rng = rng * 1664525u + 1013904223u;
            const uint32_t r = (rng >> 8) % 10u, i = (rng >> 16) % 16u;
            char id[16], v[48];
            if (r < 4) {
                snprintf(v, sizeof v, "--w:%upx", 200u + (rng >> 4) % 200u);
                set_attr(&h, "side", "style", v);
            } else if (r < 6) {
                snprintf(id, sizeof id, "r%u", i);
                set_attr(&h, id, "class", cls[(rng >> 5) % 8u]);
            } else if (r < 7) {
                snprintf(id, sizeof id, "n%u", i);
                snprintf(v, sizeof v, "item %u", (rng >> 3) % 50u);
                (void)embi_text_content_set(&ph_id(&h, id)->base, embi_dstr_from_utf8(h.doc->slab, S(v)));
            } else if (r < 8) {
                snprintf(id, sizeof id, "r%u", i);
                snprintf(v, sizeof v, "top:%upx", ((rng >> 6) % 20u) * 20u);
                set_attr(&h, id, "style", v);
            } else if (r < 9) {
                /* row i replaced by a new element equal to it, which takes its children */
                snprintf(id, sizeof id, "r%u", i);
                embi_element *old = ph_id(&h, id), *nd = nullptr;
                embi_node *par = old->base.parent;
                EMB_REQUIRE(embi_dom_create_element(h.doc, S("div"), &nd) == EMBI_DOM_OK);
                for (uint32_t a = 0; a < embi_el_attr_count(old); a++) {
                    const embi_attr *at = embi_el_attr_at(old, a);
                    (void)embi_el_set_attribute(nd, embi_atom_str(at->name), at->value);
                }
                while (old->base.first_child != nullptr) {
                    (void)embi_append_child(&nd->base, old->base.first_child);
                }
                (void)embi_pre_insert(par, &nd->base, &old->base);
                (void)embi_remove_child(par, &old->base);
            } else if (added < 4 && (rng & 1u) != 0) {
                embi_element *nd = nullptr;
                EMB_REQUIRE(embi_dom_create_element(h.doc, S("div"), &nd) == EMBI_DOM_OK);
                (void)embi_el_set_attribute(nd, S("class"), embi_dstr_from_utf8(h.doc->slab, S("row")));
                (void)embi_append_child(&nd->base, &embi_new_text_utf8(h.doc, S("added"))->base);
                (void)embi_append_child(&ph_id(&h, "sp")->base, &nd->base);
                added++;
            } else if (added > 0) {
                embi_node *last = ph_id(&h, "sp")->base.last_child;
                (void)embi_remove_child(&ph_id(&h, "sp")->base, last);
                added--;
            }
        }
        keep_paint(&h, c, &out, true);
        if (!equals_full(&h, &out)) {
            SDL_Log("  differs after step %d", step);
            EMB_REQUIRE(false);
        }
        embi_paint_keep_stats st;
        embi_paint_cache_keep_stats(c, &st);
        laid += st.laid;
    }
    SDL_Log("generated laid units: %u copied whole after their layout", laid);
    EMB_CHECK_EQ_INT((int)(embi_incr_verify_failures() - fails0), 0);
    EMB_CHECK(laid > 200u);
    embi_incr_set_verify(0);
    embi_dl_free(&out);
    embi_paint_cache_free(c);
    ph_free(&h);
}

/* Replaces the element of id by a new div with the class cls and the same style attribute, given the id again. */
static void replace_by(ph *h, const char *id, const char *cls)
{
    embi_element *old = ph_id(h, id), *nd = nullptr;
    EMB_REQUIRE(old != nullptr);
    embi_node *par = old->base.parent;
    EMB_REQUIRE(embi_dom_create_element(h->doc, S("div"), &nd) == EMBI_DOM_OK);
    for (uint32_t a = 0; a < embi_el_attr_count(old); a++) {
        const embi_attr *at = embi_el_attr_at(old, a);
        (void)embi_el_set_attribute(nd, embi_atom_str(at->name), at->value);
    }
    EMB_REQUIRE(embi_el_set_attribute(nd, S("class"), embi_dstr_from_utf8(h->doc->slab, S(cls))) == EMBI_DOM_OK);
    (void)embi_pre_insert(par, &nd->base, &old->base);
    (void)embi_remove_child(par, &old->base);
}

/* Childless rows: a row replaced by another element in one change has a new box, laid out and so reported EMBI_LCH_LAID. A part
 * is found by box address, so a whole copy holds only while the box tree never builds a box at the address of one that paint
 * saw (it recycles only the boxes nothing saw: an adoption's unused ones). Should it, the part found would be another box's,
 * whose own painting (a background) or records (none for a hidden box) differ from the new box's: the checks of the old part
 * (its size-free bit, its one record of its own) refuse those, and these cases then test them. */
EMB_TEST(a_new_box_at_the_address_of_a_dropped_one_is_painted_again)
{
    static const struct {
        const char *before, *after, *what;
    } cases[] = {
        {"dot bg", "dot", "a background before, none now"},
        {"dot", "dot bg", "no background before, one now"},
        {"dot hid", "dot", "hidden before (no record of its own), shown now"},
    };
    uint32_t reused = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        embi_incr_set_verify(2);
        const uint32_t fails0 = embi_incr_verify_failures();
        char page[4096];
        size_t n = (size_t)snprintf(page, sizeof page,
                                    "<style>html,body{margin:0} #dock{position:relative;width:300px;height:200px}"
                                    ".dot{position:absolute;left:0;right:0;height:10px} .bg{background:#79c}"
                                    ".hid{visibility:hidden}</style><div id=dock>");
        for (int r = 0; r < 6; r++) {
            n += (size_t)snprintf(page + n, sizeof page - n, "<div id=d%d class=\"%s\" style=top:%dpx></div>", r,
                                  r == 2 ? cases[i].before : "dot", r * 20);
        }
        (void)snprintf(page + n, sizeof page - n, "</div>");
        ph h = ph_make(page, "");
        embi_paint_cache *c = embi_paint_cache_create();
        embi_paint_cache_keep_next(c, true);
        embi_dl out;
        embi_dl_init(&out);
        keep_paint(&h, c, &out, false);
        const embi_box *was = (const embi_box *)ph_id(&h, "d2")->box;
        replace_by(&h, "d2", cases[i].after);
        embi_paint_keep_stats st = keep_once(&h, c, &out);
        const bool same = (const embi_box *)ph_id(&h, "d2")->box == was;
        reused += same ? 1u : 0u;
        SDL_Log("%s: box at the same address %d, laid %u", cases[i].what, (int)same, st.laid);
        EMB_CHECK(equals_full(&h, &out));
        EMB_CHECK_EQ_INT((int)(embi_incr_verify_failures() - fails0), 0);
        embi_incr_set_verify(0);
        embi_dl_free(&out);
        embi_paint_cache_free(c);
        ph_free(&h);
    }
    /* none today: a change of the box tree that recycles dropped boxes makes the cases above the ones that test the checks */
    EMB_CHECK_EQ_INT((int)reused, 0);
}

/* Rows that paint something of their own whose look depends on their size (a background placed in percent, a gradient, corners
 * rounded in percent, a shadow, an outline, a border) are painted again when only their width changes; a row whose text wraps
 * differently is too (its child was laid out again). The others are copied whole. */
EMB_TEST(units_that_paint_by_their_size_are_painted_again)
{
    embi_incr_set_verify(2);
    const uint32_t fails0 = embi_incr_verify_failures();
    static const char *const looks[] = {
        "background:url(data:image/gif;base64,R0lGODlhAQABAAAAACw=) no-repeat 50% 0",
        "background:linear-gradient(90deg,#000,#fff)",
        "border-radius:50%;background:#333",
        "box-shadow:2px 2px 4px #000",
        "outline:1px solid red",
        "border-right:2px solid #444",
        "white-space:normal",
    };
    const int nl = (int)(sizeof looks / sizeof looks[0]);
    char page[16384], css[1024];
    size_t n = 0;
    for (int r = 0; r < nl; r++) {
        n += (size_t)snprintf(css + n, sizeof css - n, "#r%d{%s} ", r, looks[r]);
    }
    unit_rows_page(page, sizeof page, nl + 4);
    ph h = ph_make(page, css);
    embi_paint_cache *c = embi_paint_cache_create();
    embi_paint_cache_keep_next(c, true);
    embi_dl out;
    embi_dl_init(&out);
    char nid[16];
    snprintf(nid, sizeof nid, "n%d", nl - 1);
    (void)embi_text_content_set(&ph_id(&h, nid)->base,
                                embi_dstr_from_utf8(h.doc->slab, S("a name that wraps at some widths and not at others")));
    keep_paint(&h, c, &out, false);
    for (int w = 0; w < 4; w++) {
        char v[32];
        snprintf(v, sizeof v, "--w:%dpx", 240 + w * 37);
        set_attr(&h, "side", "style", v); /* the rows' width: 700px less it */
        embi_paint_keep_stats st = keep_once(&h, c, &out);
        SDL_Log("side %s: painted %u laid %u", v, st.painted, st.laid);
        EMB_CHECK(equals_full(&h, &out));
        EMB_CHECK_EQ_INT((int)st.laid, 4); /* the four plain rows */
    }
    EMB_CHECK_EQ_INT((int)(embi_incr_verify_failures() - fails0), 0);
    embi_incr_set_verify(0);
    embi_dl_free(&out);
    embi_paint_cache_free(c);
    ph_free(&h);
}

/* ------------------------------------------------------------------ units copied under a clip that changed */

/* Units (the rows of unit_rows_page: absolutely positioned, kept or only laid out again) under clips that change while
 * the units do not: #dock, between the rows and their stacking context, clips them (overflow auto, hidden or clip, or
 * contain: paint) and is resized, moved, rounded, given another overflow-clip-margin, scrolled; #wrap clips around it
 * (nested clips: only the outer one changes); clipped boxes inserted before them; rows with the legacy clip property. A
 * copied part names the clip it was given, which the copy maps to the clip of the walk now (clip_fits, map_clip): every
 * list equals a full build and the library's check of records finds nothing. (A build that keeps parts starts under the
 * viewport's clip, so every part is given a clip: one given none before and one now is not a case a page can make.) */
EMB_TEST(units_under_a_changed_clip_equal_a_full_build)
{
    static const struct {
        const char *name, *css;
        const char *id[4], *style[4];
        float scroll; /* a scroll of #dock before the changes */
    } cases[] = {
        {"auto, resized", "", {"side", "dock", "dock", "side"}, {"--w:340px", "height:200px", "height:260px", "--w:280px"}, 0},
        {"auto, scrolled and resized", "#sp{height:600px}", {"side", "dock", "side", "dock"},
         {"--w:330px", "height:150px", "--w:310px", "height:280px"}, 37.5f},
        {"hidden, resized and moved", "#dock{overflow:hidden}", {"side", "wrap", "dock", "wrap"},
         {"--w:350px", "margin-top:13px", "height:120px", "margin-left:9px"}, 0},
        {"hidden, rounded", "#dock{overflow:hidden}", {"dock", "side", "dock", "side"},
         {"border-radius:24px", "--w:320px", "border-radius:6px 30px", "--w:360px"}, 0},
        {"clip with a margin", "#dock{overflow:clip}", {"dock", "side", "dock", "side"},
         {"overflow-clip-margin:12px", "--w:330px", "overflow-clip-margin:3px", "--w:290px"}, 0},
        {"contain: paint", "#dock{overflow:visible;contain:paint}", {"side", "dock", "side", "dock"},
         {"--w:340px", "height:140px", "--w:300px", "contain:none"}, 0},
        {"nested, the outer one changes", "#wrap{overflow:hidden;height:280px}", {"wrap", "wrap", "side", "wrap"},
         {"height:150px", "height:220px;border-radius:12px", "--w:345px", "height:90px;width:600px"}, 0},
        {"a clip inserted before them", "", {"+", "side", "+", "dock"},
         {"position:absolute;left:720px;top:2px;width:40px;height:10px;overflow:hidden", "--w:330px",
          "position:absolute;left:760px;top:2px;width:30px;height:8px;overflow:clip;border-radius:2px", "height:180px"}, 0},
        {"rows with the legacy clip", "#dock{overflow:hidden} .row{clip:rect(2px,120px,18px,4px)}", {"dock", "side", "wrap", "side"},
         {"height:150px", "--w:330px", "margin-top:7px", "--w:300px"}, 0},
    };
    uint32_t copied_all = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        embi_incr_set_verify(2);
        const uint32_t fails0 = embi_incr_verify_failures();
        char page[16384];
        unit_rows_page(page, sizeof page, 12);
        ph h = ph_make(page, cases[i].css);
        set_attr(&h, "r3", "class", "row sel");
        set_attr(&h, "r6", "class", "row out");
        embi_paint_cache *c = embi_paint_cache_create();
        embi_paint_cache_keep_next(c, true);
        embi_dl out;
        embi_dl_init(&out);
        keep_paint(&h, c, &out, false);
        if (cases[i].scroll > 0.0f) {
            embi_frag *f = (embi_frag *)frag_of(embi_layout_root(h.eng, h.doc), ph_id(&h, "dock"));
            EMB_REQUIRE(f != nullptr);
            embi_layout_frag_set_scroll(h.eng, h.doc, f, 0.0f, cases[i].scroll);
            keep_paint(&h, c, &out, true);
            EMB_CHECK(equals_full_scrolls(&h, &out));
        }
        uint32_t copied = 0;
        for (int s = 0; s < 4; s++) {
            if (strcmp(cases[i].id[s], "+") == 0) {
                /* a clipped box before the rows, out of their way */
                embi_element *nd = nullptr;
                EMB_REQUIRE(embi_dom_create_element(h.doc, S("div"), &nd) == EMBI_DOM_OK);
                (void)embi_el_set_attribute(nd, S("style"), embi_dstr_from_utf8(h.doc->slab, S(cases[i].style[s])));
                (void)embi_append_child(&nd->base, &embi_new_text_utf8(h.doc, S("before"))->base);
                embi_node *wrap = &ph_id(&h, "wrap")->base;
                (void)embi_pre_insert(wrap->parent, &nd->base, wrap);
            } else {
                set_attr(&h, cases[i].id[s], "style", cases[i].style[s]);
            }
            embi_paint_keep_stats st = keep_once(&h, c, &out);
            copied += st.items;
            if (!equals_full_scrolls(&h, &out)) {
                SDL_Log("  %s: differs after step %d (#%s %s)", cases[i].name, s, cases[i].id[s], cases[i].style[s]);
                EMB_CHECK(false);
            }
        }
        SDL_Log("%s: %u items copied", cases[i].name, copied);
        copied_all += copied;
        EMB_CHECK_EQ_INT((int)(embi_incr_verify_failures() - fails0), 0);
        embi_incr_set_verify(0);
        embi_dl_free(&out);
        embi_paint_cache_free(c);
        ph_free(&h);
    }
    EMB_CHECK(copied_all > 0u);
}

/* The entries of the list's scroll containers whose box makes more than one (with dups) or exactly one. */
static uint32_t scroll_boxes(const embi_dl *dl, bool dups)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < dl->scrolls.len; i++) {
        const embi_frag *a = (const embi_frag *)(uintptr_t)dl->scrolls.data[i].key;
        if (dl->scrolls.data[i].root || a->box == nullptr) {
            continue;
        }
        uint32_t same = 0;
        for (uint32_t j = 0; j < dl->scrolls.len; j++) {
            const embi_frag *b = (const embi_frag *)(uintptr_t)dl->scrolls.data[j].key;
            same += !dl->scrolls.data[j].root && b->box == a->box ? 1u : 0u;
        }
        n += (same > 1u) == dups ? 1u : 0u;
    }
    return n;
}

/* Many scroll containers laid out again at once in place, each a new fragment (some scrolled): each one's entry in the list
 * before is found by its box and takes the new fragment (rescrolled, once a container), and the parts inside them are copied
 * under it. Every list equals a full build. */
EMB_TEST(many_resized_scroll_containers_are_each_found_by_their_box)
{
    enum { N = 24 };
    char page[16384];
    size_t k = (size_t)snprintf(page, sizeof page,
                                "<style>html,body{margin:0} #col{display:grid;grid-template-columns:repeat(6,100px);"
                                "grid-auto-rows:60px} .s{overflow:auto;display:grid;grid-auto-rows:15px;height:var(--h,20px);"
                                "align-self:start} .s>div{height:14px;background:#eef;border-bottom:1px solid #99c} "
                                ".h{display:inline-block;overflow:hidden;width:40px;white-space:nowrap}</style><div id=col>");
    for (int i = 0; i < N; i++) {
        k += (size_t)snprintf(page + k, sizeof page - k,
                              "<div id=s%d class=s><div>a %d <span class=h>a name too long %d</span></div><div>b %d</div>"
                              "<div>c</div></div>",
                              i, i, i, i);
    }
    (void)snprintf(page + k, sizeof page - k, "</div>");
    ph h = ph_make(page, "");
    embi_paint_cache *c = embi_paint_cache_create();
    embi_paint_cache_keep_next(c, true);
    embi_dl out;
    embi_dl_init(&out);
    keep_paint(&h, c, &out, false);
    for (int i = 0; i < N; i += 5) {
        char id[8];
        snprintf(id, sizeof id, "s%d", i);
        embi_frag *f = (embi_frag *)frag_of(embi_layout_root(h.eng, h.doc), ph_id(&h, id));
        EMB_REQUIRE(f != nullptr);
        embi_layout_frag_set_scroll(h.eng, h.doc, f, 0.0f, 3.5f + (float)i);
    }
    keep_paint(&h, c, &out, true);
    EMB_CHECK_EQ_INT((int)scroll_boxes(&out, false), 2 * N); /* each container and its name */
    EMB_CHECK_EQ_INT((int)scroll_boxes(&out, true), 0);
    static const char *const sizes[] = {"--h:31.5px", "--h:12px", "--h:40px", ""};
    for (uint32_t s = 0; s < sizeof sizes / sizeof sizes[0]; s++) {
        set_attr(&h, "col", "style", sizes[s]);
        embi_paint_keep_stats st = keep_once(&h, c, &out);
        if (s == 0) {
            SDL_Log("many resized scroll containers: parts %u items %u painted %u rescrolled %u", st.parts, st.items, st.painted,
                    st.rescrolled);
        }
        EMB_CHECK(equals_full(&h, &out));
        EMB_CHECK_EQ_INT((int)st.builds, (int)s + 2);
        EMB_CHECK_EQ_INT((int)st.rescrolled, N); /* the containers, not their names, which were kept */
        EMB_CHECK(st.parts >= 3u * N); /* every row of every container */
    }
    embi_dl_free(&out);
    embi_paint_cache_free(c);
    ph_free(&h);
}

EMB_TEST_MAIN()
