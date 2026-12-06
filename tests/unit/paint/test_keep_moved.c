/*
 * Display lists built after layouts that copy parts whose box moved or whose fragment the layout cache gave back
 * (embi_paint_cache_keep_next, src/paint/incr.c embi_pkeep_copy): a part that holds nothing is copied to where its box is now
 * when the box moved by whole device pixels and every edge it may snap stays on the positive side of the device origin; a part
 * that holds items, one that moved by a fraction of a pixel, and one with edges at or across negative device coordinates (a
 * negative position, a scroll offset) are walked. A step 6 unit that the layout cache gave back with another fragment is
 * copied when its children are the ones its part noted. Every list must equal a full build (embi_dl_equal), and the counters
 * say which parts took the copy.
 */
#include "paint_harness.h"

#include "dom/dstr.h"
#include "layout/box.h"
#include "layout/fragment.h"
#include "layout/layout_int.h"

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

static embi_paint_cfg g_cfg = {nullptr, nullptr, 0xFF1A73E8u, 800.0f, 600.0f, 1.0f};

static void keep_paint(ph *h, embi_paint_cache *c, embi_dl *out, bool keep)
{
    (void)embi_layout_document(h->eng, h->doc);
    embi_paint_cache_keep_next(c, keep);
    embi_paint_document_incr(c, out, h->eng, h->doc, &g_cfg, false);
}

static bool equals_full(ph *h, const embi_dl *got)
{
    embi_dl fresh;
    embi_dl_init(&fresh);
    embi_paint_document(&fresh, h->eng, h->doc, &g_cfg);
    bool eq = embi_dl_equal(got, &fresh);
    if (!eq) {
        SDL_Log("  items got=%u fresh=%u clips %u/%u xforms %u/%u", got->items.len, fresh.items.len, got->clips.len,
                fresh.clips.len, got->xforms.len, fresh.xforms.len);
    }
    embi_dl_free(&fresh);
    return eq;
}

/* Boxes below a box whose height the test sets: the block after it (#w) and what it holds move down when it changes, and are
 * not laid out again. Each .e and its plain span paint nothing (no background, border or text), .f and the span .bg paint a
 * background; #t2 is 0.4 px high with a background, which snaps to nothing or to one pixel depending on where it lands (it
 * starts at y 128 with #lead 100 px high: nothing there, one pixel 0.3 px further down). */
#define K_STYLE                                                                                       \
    "<style>body{margin:0} #lead{height:100px;background:#888} #w{width:200px}"                       \
    ".e{height:10px;margin-top:4px} .e span{display:block;width:8px;height:4px} .e .bg{background:#00f}" \
    "#t2{height:0.4px;width:8px;background:#f00} .f{height:10px;margin-top:4px;background:#0a0}"      \
    ".u{position:relative;height:8px;margin-top:2px} #sc{overflow:auto;height:300px} #tall{height:900px}</style>"
#define K_BOXES                                                                                       \
    "<div id=lead></div><div id=w><div class=e><span></span></div>"                                   \
    "<div class=e><span></span><span class=bg></span></div><div id=t2></div><div class=f></div>"      \
    "<div class=e></div><div class=u><div class=e></div></div></div>"

static const char k_page[] = K_STYLE K_BOXES "<p>after the boxes</p>";
/* The same boxes in a scroll container, with room to scroll below them. */
static const char k_scrolled[] = K_STYLE "<div id=sc>" K_BOXES "<div id=tall></div></div><p>after the boxes</p>";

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

/* Scrolls #sc of the scrolled page to y. */
static void scroll_to(ph *h, float y)
{
    embi_frag *f = (embi_frag *)frag_of(embi_layout_root(h->eng, h->doc), ph_id(h, "sc"));
    EMB_REQUIRE(f != nullptr);
    embi_layout_frag_set_scroll(h->eng, h->doc, f, 0.0f, y);
}

typedef struct moved_run {
    embi_paint_keep_stats st;
    bool equal;
} moved_run;

/* Builds page (with the extra css; #sc scrolled to scroll when it is not negative) with #lead h0 high, then keeps the parts
 * across a layout with #lead h1 high. */
static moved_run moved_in(const char *page, const char *css, float scroll, const char *h0, const char *h1)
{
    moved_run r;
    memset(&r, 0, sizeof r);
    ph h = ph_make(page, css);
    embi_paint_cache *c = embi_paint_cache_create();
    embi_paint_cache_keep_next(c, true);
    embi_dl out;
    embi_dl_init(&out);
    char v[64];
    snprintf(v, sizeof v, "height:%s", h0);
    set_attr(&h, "lead", "style", v);
    keep_paint(&h, c, &out, false);
    if (scroll >= 0.0f) {
        scroll_to(&h, scroll);
    }
    keep_paint(&h, c, &out, true); /* the parts are noted */
    snprintf(v, sizeof v, "height:%s", h1);
    set_attr(&h, "lead", "style", v);
    keep_paint(&h, c, &out, true);
    r.equal = equals_full(&h, &out);
    embi_paint_cache_keep_stats(c, &r.st);
    SDL_Log("lead %s -> %s: parts %u (moved %u) items %u painted %u missed %u", h0, h1, r.st.parts, r.st.moved, r.st.items,
            r.st.painted, r.st.missed);
    embi_dl_free(&out);
    embi_paint_cache_free(c);
    ph_free(&h);
    return r;
}

static moved_run moved(const char *h0, const char *h1)
{
    return moved_in(k_page, "", -1.0f, h0, h1);
}

/* The boxes below #lead move by 3 px: the parts that hold nothing are copied where they are now, the ones with a background
 * (.bg) are walked again. */
EMB_TEST(empty_parts_moved_by_whole_pixels_are_copied)
{
    moved_run r = moved("100px", "103px");
    EMB_CHECK(r.equal);
    EMB_CHECK(r.st.moved >= 2u);
    EMB_CHECK(r.st.missed >= 1u); /* .bg holds an item: not copied */
    /* and back */
    r = moved("103px", "100px");
    EMB_CHECK(r.equal);
    EMB_CHECK(r.st.moved >= 2u);
}

/* A move by a fraction of a pixel changes where edges snap (#t2 paints at one place and not at another): nothing that moved
 * is copied. */
EMB_TEST(parts_moved_by_a_fraction_of_a_pixel_are_walked)
{
    moved_run r = moved("100px", "100.3px");
    EMB_CHECK(r.equal);
    EMB_CHECK_EQ_INT((int)r.st.moved, 0);
    r = moved("100.3px", "100.6px");
    EMB_CHECK(r.equal);
    EMB_CHECK_EQ_INT((int)r.st.moved, 0);
    r = moved("100.5px", "101px");
    EMB_CHECK(r.equal);
    EMB_CHECK_EQ_INT((int)r.st.moved, 0);
}

/* At a device scale of 2 a move of half a CSS pixel is a whole device pixel: the empty parts are copied; a quarter is not. */
EMB_TEST(the_device_grid_decides_at_scale_two)
{
    g_cfg.scale = 2.0f;
    moved_run r = moved("100px", "100.5px");
    EMB_CHECK(r.equal);
    EMB_CHECK(r.st.moved >= 2u);
    r = moved("100px", "100.25px");
    EMB_CHECK(r.equal);
    EMB_CHECK_EQ_INT((int)r.st.moved, 0);
    g_cfg.scale = 1.0f;
}

/* Device scales whose pixel is not a binary fraction of a CSS pixel: a move is copied only when it is a whole number of
 * device pixels exactly (4 px at 1.25, 2 px at 1.5), not when it only rounds to one in float (0.8 px at 1.25). */
EMB_TEST(the_device_grid_decides_at_scales_one_and_a_quarter_and_one_and_a_half)
{
    g_cfg.scale = 1.25f;
    moved_run r = moved("100px", "104px");
    EMB_CHECK(r.equal);
    EMB_CHECK(r.st.moved >= 2u);
    r = moved("100px", "100.8px");
    EMB_CHECK(r.equal);
    EMB_CHECK_EQ_INT((int)r.st.moved, 0);
    r = moved("100px", "101px");
    EMB_CHECK(r.equal);
    EMB_CHECK_EQ_INT((int)r.st.moved, 0);
    g_cfg.scale = 1.5f;
    r = moved("100px", "102px");
    EMB_CHECK(r.equal);
    EMB_CHECK(r.st.moved >= 2u);
    r = moved("100px", "100.5px");
    EMB_CHECK(r.equal);
    EMB_CHECK_EQ_INT((int)r.st.moved, 0);
    /* from the origin (the first .e at #lead's bottom): 0.8f * 1.25f is 1 in float, not in double */
    g_cfg.scale = 1.25f;
    r = moved_in(k_page, ".e{margin-top:0}", -1.0f, "0px", "0.8px");
    EMB_CHECK(r.equal);
    EMB_CHECK_EQ_INT((int)r.st.moved, 0);
    g_cfg.scale = 1.0f;
}

/* A part that holds nothing whose box stays below the origin but holds a box drawn above it (pulled up by a negative margin):
 * with #lead 2.5 px high, #t3 spans 0.5..0.9 and snaps to nothing; with #lead 1.5 px high it spans -0.5..-0.1 and snaps to a
 * pixel. The part of .pp, empty before the move, must be walked: its overflow reaches above the origin. */
EMB_TEST(a_box_drawn_above_its_part_s_origin_counts_where_edges_snap)
{
    static const char page[] = "<style>body{margin:0} #lead{height:2.5px} .pp{padding-top:1px;width:40px}"
                               "#t3{margin-top:-3px;height:0.4px;width:8px;background:#f00}</style>"
                               "<div id=lead></div><div class=pp><div id=t3></div></div><p>after</p>";
    moved_run r = moved_in(page, "", -1.0f, "2.5px", "1.5px");
    EMB_CHECK(r.equal);
    r = moved_in(page, "", -1.0f, "1.5px", "2.5px");
    EMB_CHECK(r.equal);
    r = moved_in(page, "", -1.0f, "12.5px", "14.5px");
    EMB_CHECK(r.equal);
    EMB_CHECK(r.st.moved >= 1u); /* away from the origin the part is copied */
    /* the same with nothing painted (.pp and #t4 hold nothing at all): .pp at 1.5 and 0.5 px is below the origin, but #t4 above
     * it, so nothing is copied moved; at 12.5 and 14.5 px .pp is (the page has nothing after it to move) */
    static const char bare[] = "<style>body{margin:0} #lead{height:2.5px} .pp{padding-top:1px;width:40px}"
                               "#t4{margin-top:-3px;height:2px;width:8px}</style>"
                               "<div id=lead></div><div class=pp><div id=t4></div></div>";
    r = moved_in(bare, "", -1.0f, "1.5px", "0.5px");
    EMB_CHECK(r.equal);
    EMB_CHECK_EQ_INT((int)r.st.moved, 0);
    r = moved_in(bare, "", -1.0f, "12.5px", "14.5px");
    EMB_CHECK(r.equal);
    EMB_CHECK(r.st.moved >= 1u);
}

/* Boxes at negative coordinates round their halves the other way (away from zero), so nothing there is copied moved; nor is a
 * part whose edges a move takes across zero. #w starts 400 px up (all of it negative), or 140 px up (#t2 lands at lead - 112:
 * at 111.5 it spans -0.5..-0.1 and snaps to one pixel, at 112.5 it spans 0.5..0.9 and snaps to nothing). */
EMB_TEST(negative_and_zero_crossing_positions_are_walked)
{
    moved_run r = moved_in(k_page, "#w{margin-top:-400px}", -1.0f, "100px", "103px");
    EMB_CHECK(r.equal);
    EMB_CHECK_EQ_INT((int)r.st.moved, 0);
    r = moved_in(k_page, "#w{margin-top:-400px}", -1.0f, "103px", "100px");
    EMB_CHECK(r.equal);
    EMB_CHECK_EQ_INT((int)r.st.moved, 0);
    r = moved_in(k_page, "#w{margin-top:-140px}", -1.0f, "112.5px", "111.5px");
    EMB_CHECK(r.equal);
    r = moved_in(k_page, "#w{margin-top:-140px}", -1.0f, "111.5px", "112.5px");
    EMB_CHECK(r.equal);
    r = moved_in(k_page, "#w{margin-top:-140px}", -1.0f, "130px", "150px");
    EMB_CHECK(r.equal);
}

/* In a scroll container the edges snap with its scroll offset added (a translation): scrolled 7.5 px everything stays below
 * the origin and the empty parts are copied; scrolled 130.5 px, #t2 (at lead + 28 in it) is at 0.5 px with #lead 103 px
 * high and snaps to nothing, and at -2.5 px with #lead 100 px high, where it snaps to a pixel: its part, empty before the
 * move, must be walked, though its box is below the container's origin at both places. */
EMB_TEST(a_scroll_offset_is_part_of_where_edges_snap)
{
    moved_run r = moved_in(k_scrolled, "", 7.5f, "100px", "103px");
    EMB_CHECK(r.equal);
    EMB_CHECK(r.st.moved >= 2u);
    r = moved_in(k_scrolled, "", 130.5f, "103px", "100px");
    EMB_CHECK(r.equal);
    r = moved_in(k_scrolled, "", 130.5f, "100px", "103px");
    EMB_CHECK(r.equal);
    /* the same with a whole offset and #t2 at -2.5 or 0.5 px: 131 px scrolled, #lead 100.5 or 103.5 px high */
    r = moved_in(k_scrolled, "", 131.0f, "103.5px", "100.5px");
    EMB_CHECK(r.equal);
    r = moved_in(k_scrolled, "", 131.0f, "100.5px", "103.5px");
    EMB_CHECK(r.equal);
    /* scrolled 170 px the empty parts (at about 160 px in the container) are above its origin: walked */
    r = moved_in(k_scrolled, "", 170.0f, "100px", "103px");
    EMB_CHECK(r.equal);
    EMB_CHECK_EQ_INT((int)r.st.moved, 0);
    g_cfg.scale = 1.5f;
    r = moved_in(k_scrolled, "", 87.0f, "102px", "100px");
    EMB_CHECK(r.equal);
    g_cfg.scale = 1.0f;
}

/* Generated heights over many layouts of page (with css; #sc scrolled to scroll when it is not negative), whole and fractional,
 * with #t2 0.4 or 0.6 px high: every list equals a full build. Returns the parts copied moved. */
static uint32_t generated(const char *page, const char *css, float scroll, int steps, uint32_t seed)
{
    ph h = ph_make(page, css);
    embi_paint_cache *c = embi_paint_cache_create();
    embi_paint_cache_keep_next(c, true);
    embi_dl out;
    embi_dl_init(&out);
    keep_paint(&h, c, &out, false);
    if (scroll >= 0.0f) {
        scroll_to(&h, scroll);
    }
    uint32_t rng = seed, moved_parts = 0u;
    for (int step = 0; step < steps; step++) {
        rng = rng * 1664525u + 1013904223u;
        const uint32_t px = 90u + (rng >> 8) % 40u, q = (rng >> 4) % 10u;
        char v[64];
        snprintf(v, sizeof v, "height:%u.%upx", px, q);
        set_attr(&h, "lead", "style", v);
        if ((rng & 0x100u) != 0) {
            set_attr(&h, "t2", "style", (rng & 0x200u) != 0 ? "height:0.6px" : "height:0.4px");
        }
        keep_paint(&h, c, &out, true);
        if (!equals_full(&h, &out)) {
            SDL_Log("  differs after step %d (%s; css '%s', scroll %.2f, scale %.2f)", step, v, css, (double)scroll,
                    (double)g_cfg.scale);
            EMB_CHECK(false);
            break;
        }
        embi_paint_keep_stats st;
        embi_paint_cache_keep_stats(c, &st);
        moved_parts += st.moved;
    }
    embi_dl_free(&out);
    embi_paint_cache_free(c);
    ph_free(&h);
    return moved_parts;
}

EMB_TEST(generated_moves_equal_a_full_build)
{
    const uint32_t n = generated(k_page, "", -1.0f, 200, 11u);
    SDL_Log("generated moves: %u parts copied moved", n);
    EMB_CHECK(n > 100u);
}

/* The same over negative and zero-crossing positions, scroll offsets that put the boxes on either side of the origin, and
 * device scales of 1, 1.25, 1.5 and 2. Where everything is negative nothing is copied moved. */
EMB_TEST(generated_moves_at_every_side_of_the_origin_and_scale_equal_a_full_build)
{
    static const float scales[] = {1.0f, 1.25f, 1.5f, 2.0f};
    for (uint32_t i = 0; i < 4u; i++) {
        g_cfg.scale = scales[i];
        const uint32_t plain = generated(k_page, "", -1.0f, 40, 3u + i);
        const uint32_t cross = generated(k_page, "#w{margin-top:-140px}", -1.0f, 40, 5u + i);
        const uint32_t neg = generated(k_page, "#w{margin-top:-400px}", -1.0f, 40, 7u + i);
        const uint32_t sc_low = generated(k_scrolled, "", 7.5f, 40, 9u + i);
        const uint32_t sc_high = generated(k_scrolled, "", 130.5f, 40, 13u + i);
        SDL_Log("scale %.2f: copied moved: plain %u, across zero %u, negative %u, scrolled 7.5 %u, scrolled 130.5 %u",
                (double)scales[i], plain, cross, neg, sc_low, sc_high);
        EMB_CHECK_EQ_INT((int)neg, 0);
    }
    g_cfg.scale = 1.0f;
}


/* Step 6 units whose boxes the layouts did not lay out but whose fragments the layout cache gave back from an earlier layout of
 * them: absolutely positioned rows (a virtual list) in a container whose width the panel beside it sets. The width goes 300,
 * 340, 300 px: at 300 again the rows' layouts at that width come back (other fragments than the parts of the 340 px build
 * hold), with the same children where they were, and their parts are copied (counted in other). A row with a background is
 * painted again; a row whose child changes as the width comes back is in the layout's record (below its box) and is painted
 * again too. */
static void unit_rows_page(char *buf, size_t cap, int n)
{
    size_t k = 0;
    k += (size_t)snprintf(buf + k, cap - k,
                          "<style>html,body{margin:0} #wrap{display:flex;width:700px} #side{width:var(--w,300px);flex:none}"
                          "#dock{flex:1;min-width:0;height:300px;overflow:auto;position:relative}"
                          "#sp{position:relative;height:%dpx} .row{position:absolute;left:0;right:0;height:20px;display:flex;"
                          "align-items:center;gap:4px;padding-right:6px;white-space:nowrap} .eye{width:18px;height:20px;flex:none}"
                          ".ico{width:12px;height:12px;flex:none;background:#79c} .name{overflow:hidden;text-overflow:ellipsis}"
                          ".sel{background:#235}</style><div id=wrap><div id=dock><div id=sp>",
                          n * 20);
    for (int i = 0; i < n; i++) {
        k += (size_t)snprintf(buf + k, cap - k,
                              "<div id=r%d class=row style=top:%dpx><span class=eye></span><span class=ico></span>"
                              "<span id=n%d class=name>item %d</span></div>",
                              i, i * 20, i, i);
    }
    (void)snprintf(buf + k, cap - k, "</div></div><div id=side>side</div></div><div id=after>after</div>");
}

/* With elastic layout-cache entries (lcache.c) the rows are given back at the new width and recorded as laid, so the copies
 * of other fragments are counted only with them off; the lists equal a full build either way. */
static void rows_given_back(bool elastic)
{
    embi_lay_lc_set_elastic(elastic);
    char page[8192];
    unit_rows_page(page, sizeof page, 8);
    ph h = ph_make(page, "");
    set_attr(&h, "r3", "class", "row sel");
    embi_paint_cache *c = embi_paint_cache_create();
    embi_paint_cache_keep_next(c, true);
    embi_dl out;
    embi_dl_init(&out);
    keep_paint(&h, c, &out, false);
    static const char *const widths[] = {"--w:340px", "--w:300px", "--w:340px", "--w:300px", "--w:320px", "--w:300px",
                                         "--w:320px", "--w:340px"};
    uint32_t other = 0u;
    for (uint32_t i = 0; i < 8u; i++) {
        set_attr(&h, "side", "style", widths[i]);
        keep_paint(&h, c, &out, true);
        embi_paint_keep_stats st;
        embi_paint_cache_keep_stats(c, &st);
        SDL_Log("side %s: parts %u items %u painted %u laid %u other %u reshaped %u missed %u", widths[i], st.parts, st.items,
                st.painted, st.laid, st.other, st.reshaped, st.missed);
        other += st.other;
        EMB_CHECK(equals_full(&h, &out));
    }
    if (!elastic) {
        EMB_CHECK(other >= 7u);
    }
    /* a row's child that changes as the width comes back: that row is painted again */
    set_attr(&h, "n5", "style", "padding-left:2px");
    set_attr(&h, "side", "style", "--w:300px");
    keep_paint(&h, c, &out, true);
    EMB_CHECK(equals_full(&h, &out));
    set_attr(&h, "n5", "style", "");
    set_attr(&h, "side", "style", "--w:340px");
    keep_paint(&h, c, &out, true);
    EMB_CHECK(equals_full(&h, &out));
    set_attr(&h, "side", "style", "--w:300px");
    keep_paint(&h, c, &out, true);
    EMB_CHECK(equals_full(&h, &out));
    embi_dl_free(&out);
    embi_paint_cache_free(c);
    ph_free(&h);
    embi_lay_lc_set_elastic(true);
}

EMB_TEST(a_unit_the_layout_cache_gave_back_is_copied)
{
    rows_given_back(false);
}

EMB_TEST(rows_given_back_at_another_width_equal_a_full_build)
{
    rows_given_back(true);
}

/* Generated widths from a few values (so that the layout cache gives earlier layouts back), with rows' children and classes
 * changed in between: every list equals a full build. */
static void generated_units(bool elastic)
{
    embi_lay_lc_set_elastic(elastic);
    char page[8192];
    unit_rows_page(page, sizeof page, 8);
    ph h = ph_make(page, "");
    embi_paint_cache *c = embi_paint_cache_create();
    embi_paint_cache_keep_next(c, true);
    embi_dl out;
    embi_dl_init(&out);
    keep_paint(&h, c, &out, false);
    uint32_t rng = 29u, other = 0u;
    for (int step = 0; step < 120; step++) {
        rng = rng * 1664525u + 1013904223u;
        char v[64];
        snprintf(v, sizeof v, "--w:%upx", 290u + 10u * ((rng >> 8) % 4u));
        set_attr(&h, "side", "style", v);
        if ((rng & 0x30u) == 0x10u) {
            char id[16];
            snprintf(id, sizeof id, "n%u", (rng >> 12) % 8u);
            set_attr(&h, id, "style", (rng & 0x40u) != 0 ? "padding-left:2px" : "");
        } else if ((rng & 0x30u) == 0x20u) {
            char id[16];
            snprintf(id, sizeof id, "r%u", (rng >> 12) % 8u);
            set_attr(&h, id, "class", (rng & 0x40u) != 0 ? "row sel" : "row");
        }
        keep_paint(&h, c, &out, true);
        if (!equals_full(&h, &out)) {
            SDL_Log("  differs after step %d (%s)", step, v);
            EMB_CHECK(false);
            break;
        }
        embi_paint_keep_stats st;
        embi_paint_cache_keep_stats(c, &st);
        other += st.other;
    }
    SDL_Log("generated widths: %u units copied with another fragment", other);
    if (!elastic) {
        EMB_CHECK(other > 20u);
    }
    embi_dl_free(&out);
    embi_paint_cache_free(c);
    ph_free(&h);
    embi_lay_lc_set_elastic(true);
}

EMB_TEST(generated_units_the_layout_cache_gives_back_equal_a_full_build)
{
    generated_units(false);
}

EMB_TEST(generated_units_given_back_at_other_widths_equal_a_full_build)
{
    generated_units(true);
}

EMB_TEST_MAIN()
