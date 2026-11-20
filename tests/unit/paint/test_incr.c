/*
 * The incremental display list (W6b, src/paint/incr.c): after a paint-only update the stacking contexts that hold the
 * changed elements are built again and spliced into the cached list. The result must equal a full build (embi_dl_equal).
 */
#include "paint_harness.h"

#include "paint/damage.h"

#include <stdio.h>

static embi_str S(const char *s)
{
    return (embi_str){s, (uint32_t)strlen(s)};
}

static void set_class(ph *h, const char *id, const char *cls)
{
    embi_element *el = ph_id(h, id);
    EMB_REQUIRE(el != nullptr);
    EMB_REQUIRE(embi_el_set_attribute(el, S("class"), embi_dstr_from_utf8(h->doc->slab, S(cls))) == EMBI_DOM_OK);
}

static const char *k_page =
    "<style>"
    ".r{color:red} .g{color:green;background-color:#cfc} .b{background-color:#00f} .h{opacity:.5} .h2{opacity:.8}"
    ".t{transform:rotate(3deg)} .t2{transform:rotate(10deg)} .o{outline:2px solid #f0f}"
    "div{padding:4px} .z{position:relative;z-index:2;background-color:#eee} .n{position:relative;z-index:-1;background-color:#ddd}"
    "</style>"
    "<div id=root><div id=a>alpha<div id=a1 class=z>inner z <span id=sp>span</span></div></div>"
    "<div id=b class=h>half <div id=b1 class=t>rotated</div><div id=b2>plain</div></div>"
    "<div id=c><div id=c1 class=n>negative</div><div id=c2 class=z>top</div> text <b id=bold>bold</b></div></div>";

static void paint_both(ph *h, embi_paint_cache *c, embi_dl *out, bool allow)
{
    embi_paint_cfg cfg = {nullptr, nullptr, 0xFF1A73E8u, 800.0f, 600.0f, 1.0f};
    embi_paint_document_incr(c, out, h->eng, h->doc, &cfg, allow);
}

/* Prints the first item where two lists differ (called when they do). */
static void report_first_diff(const embi_dl *got, const embi_dl *fresh)
{
    SDL_Log("  items got=%u fresh=%u ctxs got=%u fresh=%u", got->items.len, fresh->items.len, got->ctxs.len, fresh->ctxs.len);
    uint32_t n = got->items.len > fresh->items.len ? got->items.len : fresh->items.len;
    for (uint32_t i = 0; i < n; i++) {
        const embi_ditem *x = i < got->items.len ? &got->items.data[i] : nullptr;
        const embi_ditem *y = i < fresh->items.len ? &fresh->items.data[i] : nullptr;
        bool same = x != nullptr && y != nullptr && x->kind == y->kind && memcmp(x->rect, y->rect, sizeof x->rect) == 0 &&
                    memcmp(x->colors, y->colors, sizeof x->colors) == 0 && x->clip == y->clip && x->xform == y->xform &&
                    x->aux == y->aux;
        if (!same) {
            SDL_Log("  first differing item %u: kind %d vs %d, rect0 %g vs %g", i, x ? (int)x->kind : -1, y ? (int)y->kind : -1,
                    x ? (double)x->rect[0] : 0.0, y ? (double)y->rect[0] : 0.0);
            return;
        }
    }
}

static bool equals_full(ph *h, const embi_dl *got)
{
    embi_paint_cfg cfg = {nullptr, nullptr, 0xFF1A73E8u, 800.0f, 600.0f, 1.0f};
    embi_dl fresh;
    embi_dl_init(&fresh);
    embi_paint_document(&fresh, h->eng, h->doc, &cfg);
    bool eq = embi_dl_equal(got, &fresh);
    if (!eq) {
        report_first_diff(got, &fresh);
    }
    embi_dl_free(&fresh);
    return eq;
}

EMB_TEST(paint_only_change_rebuilds_one_context)
{
    ph h = ph_make(k_page, "");
    embi_paint_cache *c = embi_paint_cache_create();
    embi_dl out;
    embi_dl_init(&out);
    paint_both(&h, c, &out, false);
    EMB_CHECK(!embi_paint_cache_last_incremental(c));
    EMB_CHECK(equals_full(&h, &out));

    /* only the colors of a context root change: its own records are repeated, no context is built */
    set_class(&h, "a1", "z g");
    (void)embi_layout_document(h.eng, h.doc);
    paint_both(&h, c, &out, true);
    EMB_CHECK(embi_paint_cache_last_incremental(c));
    EMB_CHECK(embi_paint_cache_rebuilt(c) == 0);
    EMB_CHECK(embi_paint_cache_last_patch(c, nullptr));
    EMB_CHECK(equals_full(&h, &out));

    set_class(&h, "a1", "z g o"); /* an outline: more than the colors of the context root change, so its context is built */
    (void)embi_layout_document(h.eng, h.doc);
    paint_both(&h, c, &out, true);
    EMB_CHECK(embi_paint_cache_last_incremental(c));
    EMB_CHECK(embi_paint_cache_rebuilt(c) == 1);
    EMB_CHECK(equals_full(&h, &out));

    set_class(&h, "b", "h2"); /* opacity .5 to .8: the layer of #b */
    (void)embi_layout_document(h.eng, h.doc);
    paint_both(&h, c, &out, true);
    EMB_CHECK(embi_paint_cache_last_incremental(c));
    EMB_CHECK(equals_full(&h, &out));

    set_class(&h, "b1", "t2"); /* a transform angle */
    (void)embi_layout_document(h.eng, h.doc);
    paint_both(&h, c, &out, true);
    EMB_CHECK(embi_paint_cache_last_incremental(c));
    EMB_CHECK(equals_full(&h, &out));

    /* a layout change: the cache builds the list again */
    set_class(&h, "b2", "z");
    (void)embi_layout_document(h.eng, h.doc);
    paint_both(&h, c, &out, true);
    EMB_CHECK(equals_full(&h, &out));
    embi_dl_free(&out);
    embi_paint_cache_free(c);
    ph_free(&h);
}

/* Directed cases: each step is a class change on one element; the list after it must equal a full build, and the steps
 * that only change paint must have been incremental. */
typedef struct pstep {
    const char *id, *cls;
    bool incremental; /* the cache must have taken the incremental path */
} pstep;

static void run_steps(const char *page, const pstep *steps, size_t n)
{
    ph h = ph_make(page, "");
    embi_paint_cache *c = embi_paint_cache_create();
    embi_dl out;
    embi_dl_init(&out);
    paint_both(&h, c, &out, false);
    EMB_CHECK(equals_full(&h, &out));
    for (size_t i = 0; i < n; i++) {
        set_class(&h, steps[i].id, steps[i].cls);
        (void)embi_layout_document(h.eng, h.doc);
        paint_both(&h, c, &out, true);
        if (steps[i].incremental && !embi_paint_cache_last_incremental(c)) {
            SDL_Log("  step %u (#%s class=[%s]) was expected to be incremental", (unsigned)i, steps[i].id, steps[i].cls);
            EMB_CHECK(false);
        }
        if (!equals_full(&h, &out)) {
            SDL_Log("  step %u (#%s class=[%s]) differs from a full build", (unsigned)i, steps[i].id, steps[i].cls);
            EMB_CHECK(false);
            break;
        }
    }
    embi_dl_free(&out);
    embi_paint_cache_free(c);
    ph_free(&h);
}

EMB_TEST(nested_stacking_contexts)
{
    static const char *page =
        "<style>div{padding:4px} .z{position:relative;z-index:1;background-color:#eee} .y{position:relative;z-index:3;background-color:#ccd}"
        ".r{color:red;background-color:#fcc} .g{background-color:#cfc} .h{opacity:.6}</style>"
        "<div id=o class=z>outer<div id=m class=y>middle<div id=i class=z>inner <span id=s>s</span></div></div>"
        "<div id=sib class=y>sibling</div></div><div id=after>after</div>";
    static const pstep steps[] = {
        {"i", "z r", true}, {"m", "y g", true}, {"o", "z r", true}, {"s", "r", true}, {"i", "z", true},
        {"m", "y h", false}, {"i", "z g", true}, {"sib", "y r", true}, {"o", "z h", false}, {"after", "g", true},
    };
    run_steps(page, steps, sizeof steps / sizeof steps[0]);
}

EMB_TEST(opacity_crossing_one)
{
    static const char *page =
        "<style>div{padding:6px} .h{opacity:.5} .f{opacity:1} .o0{opacity:0} .g{background-color:#cfc} .r{color:red}</style>"
        "<div id=a class=g>plain<div id=b class=r>child<div id=c>grand</div></div></div><div id=d>tail</div>";
    /* Layers (opacity below 1, transforms) and the root context make the cache build the whole list: only equality is asserted.
     * the layer appears when opacity drops below 1 and disappears when it comes back to 1 (a stacking context either way) */
    static const pstep steps[] = {
        {"a", "g h", false}, {"a", "g", false}, {"b", "r h", false}, {"b", "r f", false}, {"b", "r o0", false},
        {"a", "g h", false}, {"b", "r", false}, {"a", "g f", false}, {"c", "h", false}, {"a", "h", false}, {"c", "", false}, {"a", "", false},
    };
    run_steps(page, steps, sizeof steps / sizeof steps[0]);
}

EMB_TEST(transform_on_a_layer)
{
    static const char *page =
        "<style>div{padding:6px} .t{transform:rotate(5deg)} .s{transform:scale(1.2)} .h{opacity:.7} .g{background-color:#cfc}"
        ".z{position:relative;z-index:1;background-color:#eee} .o{overflow:hidden;height:30px}</style>"
        "<div id=a>a<div id=b class=z>b<div id=c>c</div></div><div id=d class=o>clipped text that is long<div id=e>e</div></div></div>";
    static const pstep steps[] = {
        {"b", "z t", false}, {"b", "z t h", false}, {"c", "t", false}, {"b", "z s", false}, {"d", "o t", false},
        {"e", "g", true}, {"d", "o", false}, {"b", "z", false}, {"c", "", false}, {"a", "t h", false}, {"a", "", false},
    };
    run_steps(page, steps, sizeof steps / sizeof steps[0]);
}

/* The scroll container of each item's transform (the list names them by index, which embi_dl_equal does not compare): the same
 * container, with the same transforms and parent, as a full build gives. */
static bool same_container(const embi_dl *g, uint32_t a, const embi_dl *f, uint32_t b)
{
    if (a == 0 || b == 0) {
        return a == b;
    }
    if (a > g->scrolls.len || b > f->scrolls.len) {
        return false;
    }
    const embi_dscroll *x = &g->scrolls.data[a - 1u], *y = &f->scrolls.data[b - 1u];
    if (x->key != y->key || x->xform >= g->xforms.len || y->xform >= f->xforms.len || x->outer >= g->xforms.len ||
        y->outer >= f->xforms.len || memcmp(g->xforms.data[x->xform].m, f->xforms.data[y->xform].m, sizeof(float) * 6) != 0 ||
        memcmp(g->xforms.data[x->outer].m, f->xforms.data[y->outer].m, sizeof(float) * 6) != 0) {
        return false;
    }
    return x->parent == 0 ? y->parent == 0 : (y->parent != 0 && g->scrolls.data[x->parent - 1u].key == f->scrolls.data[y->parent - 1u].key);
}

static bool scroll_links_equal_full(ph *h, const embi_dl *got)
{
    embi_paint_cfg cfg = {nullptr, nullptr, 0xFF1A73E8u, 800.0f, 600.0f, 1.0f};
    embi_dl fresh;
    embi_dl_init(&fresh);
    embi_paint_document(&fresh, h->eng, h->doc, &cfg);
    bool ok = got->items.len == fresh.items.len;
    uint32_t inside = 0;
    for (uint32_t i = 0; ok && i < fresh.items.len; i++) {
        const uint32_t xa = got->items.data[i].xform, xb = fresh.items.data[i].xform;
        ok = xa < got->xforms.len && xb < fresh.xforms.len &&
             same_container(got, got->xforms.data[xa].scroll, &fresh, fresh.xforms.data[xb].scroll);
        inside += fresh.xforms.data[xb].scroll != 0 ? 1u : 0u;
    }
    EMB_CHECK(inside > 0); /* the page has items under a scroll container */
    embi_dl_free(&fresh);
    return ok;
}

/* A context built again in the size it was takes the table entries of its last build over: a transform that moves every frame does
 * not make the tables grow, and the list stays what a full build gives (clips, gradient stops, runs and shadows move with it). */
EMB_TEST(same_size_rebuild_keeps_the_tables)
{
    static const char *page =
        "<style>div{padding:4px} .t{transform:rotate(3deg)} .t2{transform:rotate(11deg)} .t3{transform:translateX(7.3px)}"
        ".z{position:relative;z-index:2;background-color:#eee} .k{overflow:hidden;border-radius:9px;height:30px;background:#cfc}"
        ".gr{background:linear-gradient(#f00,#00f 40%,#0f0);height:20px} .sh{box-shadow:2px 3px 5px #333;height:12px}"
        ".w{opacity:.6} .c1{background:#fcc} .c2{background:#ccf}</style>"
        "<div id=a>before</div><div id=ctx class=\"z t\">own text"
        "<div class=k>clipped <span>inline text</span><div class=t>turned</div><div id=kid class=k style=\"height:12px\">nested clip</div></div>"
        "<div class=gr></div><div class=sh>shadowed</div><div id=in class=\"z w\">nested layer</div></div><div>after</div>";
    static const char *steps[] = {"z t2", "z t3", "z t", "z t2", "z t3", "z t"};
    ph h = ph_make(page, "");
    embi_paint_cache *c = embi_paint_cache_create();
    embi_dl out;
    embi_dl_init(&out);
    paint_both(&h, c, &out, false);
    EMB_CHECK(equals_full(&h, &out));
    uint32_t clips = 0, xf = 0, stops = 0, runs = 0, shadows = 0, scrolls = 0;
    for (int i = 0; i < 24; i++) {
        set_class(&h, "ctx", steps[i % 6]);
        (void)embi_layout_document(h.eng, h.doc);
        paint_both(&h, c, &out, true);
        EMB_CHECK(embi_paint_cache_last_incremental(c));
        EMB_CHECK(embi_paint_cache_rebuilt(c) >= 1);
        if (!equals_full(&h, &out)) {
            SDL_Log("  step %d differs from a full build", i);
            EMB_REQUIRE(false);
        }
        EMB_CHECK(scroll_links_equal_full(&h, &out));
        /* a repaint of a record of the rebuilt context alone: the records name the entries where they are now */
        set_class(&h, "kid", (i & 1) != 0 ? "k c1" : "k c2");
        (void)embi_layout_document(h.eng, h.doc);
        paint_both(&h, c, &out, true);
        EMB_CHECK(embi_paint_cache_last_incremental(c));
        if (!equals_full(&h, &out)) {
            SDL_Log("  repaint after step %d differs from a full build", i);
            EMB_REQUIRE(false);
        }
        if (i == 1) { /* the first change may have made the entries of a build that was not the same size */
            clips = out.clips.len;
            xf = out.xforms.len;
            stops = out.stops.len;
            runs = out.runs.len;
            shadows = out.shadows.len;
            scrolls = out.scrolls.len;
        } else if (i > 1) {
            EMB_CHECK(out.clips.len == clips);
            EMB_CHECK(out.xforms.len == xf);
            EMB_CHECK(out.stops.len == stops);
            EMB_CHECK(out.runs.len == runs);
            EMB_CHECK(out.shadows.len == shadows);
            EMB_CHECK(out.scrolls.len == scrolls);
        }
    }
    EMB_CHECK(clips > 1 && xf > 1 && stops > 0 && runs > 0 && shadows > 0 && scrolls > 0); /* the page makes entries in every table */
    embi_dl_free(&out);
    embi_paint_cache_free(c);
    ph_free(&h);
}

/* A change of the color of an element alone repeats what the element paints itself only when that reads the color (a border,
 * shadow, outline, background or gradient that takes currentcolor, a control); what does not read it stays as it is. Either way
 * the list is what a full build gives. */
EMB_TEST(color_only_change_repaints_what_reads_it)
{
    static const char *page =
        "<style>div{padding:6px;margin:3px} .cr{color:#c00} .cb{color:#00c} .cg{color:#0a0}"
        "#plain{background-color:#fed} #brd{border:3px solid} #brdx{border:3px solid #444} #shd{box-shadow:3px 3px 4px}"
        "#shdx{box-shadow:3px 3px 4px #888} #out{outline:2px solid} #outx{outline:2px solid #080} #bgc{background-color:currentcolor}"
        "#grd{background:linear-gradient(currentcolor,#fff)} #grdx{background:linear-gradient(#f00,#fff)}"
        "#inh{border:2px dashed currentcolor;border-top-color:#222} #rad{border:2px solid;border-radius:8px}</style>"
        "<div id=plain>plain</div><div id=brd>border</div><div id=brdx>border fixed</div><div id=shd>shadow</div>"
        "<div id=shdx>shadow fixed</div><div id=out>outline</div><div id=outx>outline fixed</div><div id=bgc>bg current</div>"
        "<div id=grd>gradient current</div><div id=grdx>gradient fixed</div><div id=inh>mixed</div><div id=rad>rounded</div>";
    static const char *ids[] = {"plain", "brd", "brdx", "shd", "shdx", "out", "outx", "bgc", "grd", "grdx", "inh", "rad"};
    static const char *cls[] = {"cr", "cb", "cg", "", "cb", "cr"};
    ph h = ph_make(page, "");
    embi_paint_cache *c = embi_paint_cache_create();
    embi_dl out;
    embi_dl_init(&out);
    paint_both(&h, c, &out, false);
    EMB_CHECK(equals_full(&h, &out));
    for (size_t i = 0; i < sizeof ids / sizeof ids[0]; i++) {
        for (size_t k = 0; k < sizeof cls / sizeof cls[0]; k++) {
            set_class(&h, ids[i], cls[k]);
            (void)embi_layout_document(h.eng, h.doc);
            paint_both(&h, c, &out, true);
            EMB_CHECK(embi_paint_cache_last_incremental(c));
            if (!equals_full(&h, &out)) {
                SDL_Log("  #%s class=[%s] differs from a full build", ids[i], cls[k]);
                EMB_REQUIRE(false);
            }
        }
    }
    embi_dl_free(&out);
    embi_paint_cache_free(c);
    ph_free(&h);
}

/* What the layout tells the painter of a paint-only change: nonzero when only colors changed, with bit 1 when the only property is
 * the color of the element. */
EMB_TEST(layout_names_color_only_changes)
{
    static const char *page =
        "<style>.cr{color:#c00} .bg{background-color:#cfc} .both{color:#c00;background-color:#cfc} .w{width:90px}</style>"
        "<div id=a>a</div><div id=b>b</div><div id=c>c</div><div id=d>d</div>";
    ph h = ph_make(page, "");
    embi_paint_cache *c = embi_paint_cache_create();
    embi_dl out;
    embi_dl_init(&out);
    paint_both(&h, c, &out, false);
    static const struct {
        const char *id, *cls;
        unsigned want; /* 0: not colors only, 1: colors, 3: the color alone */
    } steps[] = {{"a", "cr", 3}, {"b", "bg", 1}, {"c", "both", 1}, {"d", "w", 0}, {"a", "", 3}, {"b", "", 1}};
    for (size_t i = 0; i < sizeof steps / sizeof steps[0]; i++) {
        set_class(&h, steps[i].id, steps[i].cls);
        (void)embi_layout_document(h.eng, h.doc);
        uint64_t serial = 0;
        embi_element *const *els = nullptr;
        uint32_t n = 0;
        const bool ok = embi_layout_paint_dirty(h.eng, h.doc, &serial, &els, &n);
        const uint8_t *col = embi_layout_paint_dirty_colors(h.eng, h.doc);
        if (steps[i].want == 0) {
            EMB_CHECK(!ok || n == 0 || (col != nullptr && col[0] == 0));
        } else {
            EMB_REQUIRE(ok && n >= 1 && col != nullptr);
            unsigned got = 0;
            for (uint32_t k = 0; k < n; k++) {
                if (els[k] == ph_id(&h, steps[i].id)) {
                    got = col[k];
                }
            }
            if (got != steps[i].want) {
                SDL_Log("  step %u (#%s class=[%s]): got %u want %u", (unsigned)i, steps[i].id, steps[i].cls, got, steps[i].want);
            }
            EMB_CHECK(got == steps[i].want);
        }
        paint_both(&h, c, &out, true);
    }
    embi_dl_free(&out);
    embi_paint_cache_free(c);
    ph_free(&h);
}

EMB_TEST(fuzz_incremental_paint_equals_full)
{
    /* the library's own verification is off: the comparison with a full build here is the independent one */
    embi_incr_set_verify(0);
    ph h = ph_make(k_page, "");
    embi_paint_cache *c = embi_paint_cache_create();
    embi_dl out;
    embi_dl_init(&out);
    paint_both(&h, c, &out, false);
    static const char *ids[] = {"root", "a", "a1", "sp", "b", "b1", "b2", "c", "c1", "c2", "bold"};
    static const char *cls[] = {"", "r", "g", "b", "h", "h2", "t", "t2", "o", "z", "n", "z r", "n g", "t o", "h r b", "z h2"};
    uint32_t rng = 99;
    uint32_t incr = 0;
    for (int it = 0; it < 1000; it++) {
        rng = rng * 1664525u + 1013904223u;
        const char *id = ids[(rng >> 8) % 11u];
        rng = rng * 1664525u + 1013904223u;
        const char *cl = cls[(rng >> 8) % 16u];
        set_class(&h, id, cl);
        (void)embi_layout_document(h.eng, h.doc);
        paint_both(&h, c, &out, true);
        incr += embi_paint_cache_last_incremental(c) ? 1u : 0u;
        if (!equals_full(&h, &out)) {
            embi_layout_incr_stats st;
            embi_layout_incr_stats_get(h.eng, h.doc, &st);
            SDL_Log("  paint differs after step %d: #%s class=[%s] incremental=%d layout kind=%u partial=%d rebuilt ctxs=%u", it,
                    id, cl, (int)embi_paint_cache_last_incremental(c), st.last_kind, (int)st.partial,
                    embi_paint_cache_rebuilt(c));
            EMB_REQUIRE(false);
        }
    }
    EMB_CHECK(embi_incr_verify_failures() == 0);
    EMB_CHECK(incr > 100);
    embi_dl_free(&out);
    embi_paint_cache_free(c);
    ph_free(&h);
}

/* R4c: a page with an inline SVG icon keeps incremental paint; the copy of the list shares the path references. */
#if EMBER_SVG
EMB_TEST(svg_paths_stay_incremental)
{
    const char *page =
        "<style>.h{opacity:.5} .h2{opacity:.8} .z{position:relative;z-index:2}</style>"
        "<div id=a><svg width=24 height=24 viewBox=\"0 0 24 24\"><path d=\"M2 2 L22 2 L12 22 Z\" fill=\"#f00\" stroke=\"#00f\" stroke-width=\"2\"/></svg></div>"
        "<div id=b class=\"h z\">half</div>";
    {
        ph warm = ph_make(page, "");
        ph_free(&warm);
    }
    size_t live0 = embi_mem_live();
    ph h = ph_make(page, "");
    {
        embi_paint_cache *c = embi_paint_cache_create();
        embi_dl out;
        embi_dl_init(&out);
        paint_both(&h, c, &out, false);
        EMB_CHECK(out.paths.len == 2); /* the fill and the stroke item: one path entry each, one shared path */
        EMB_CHECK(equals_full(&h, &out));
        set_class(&h, "b", "h2 z");
        (void)embi_layout_document(h.eng, h.doc);
        paint_both(&h, c, &out, true);
        EMB_CHECK(embi_paint_cache_last_incremental(c));
        EMB_CHECK(out.paths.len >= 2);
        EMB_CHECK(equals_full(&h, &out));
        embi_dl_free(&out);
        embi_paint_cache_free(c);
    }
    ph_free(&h);
    EMB_CHECK(embi_mem_live() == live0); /* no path leaked by the shared references */
}
#endif

/* Only the transform and clip tables have an entry at index 0 that no item names (the sentinel); the others start at 0 like any
 * table. A context that made the first gradient stops, runs and shadows of the list (their ranges start at index 0) is built again
 * over them like any other: the tables do not grow with it. */
EMB_TEST(a_context_whose_entries_start_at_index_zero_is_rebuilt_in_place)
{
    static const char *page =
        "<style>div{padding:4px} .t{transform:rotate(3deg)} .t2{transform:rotate(11deg)}"
        ".z{position:relative;z-index:2;background-color:#eee}"
        ".gr{background:linear-gradient(#f00,#00f 40%,#0f0);height:20px} .sh{box-shadow:2px 3px 5px #333;height:12px}</style>"
        "<div id=ctx class=\"z t\">own text<div class=gr></div><div class=sh>shadowed</div></div><div>after</div>";
    static const char *steps[] = {"z t2", "z t", "z t2", "z t"};
    ph h = ph_make(page, "");
    embi_paint_cache *c = embi_paint_cache_create();
    embi_dl out;
    embi_dl_init(&out);
    paint_both(&h, c, &out, false);
    EMB_CHECK(equals_full(&h, &out));
    /* the context is the first to make stops, runs and shadows: it is the one the page's tables start with */
    const uint32_t stops = out.stops.len, runs = out.runs.len, shadows = out.shadows.len;
    EMB_REQUIRE(stops > 0 && runs > 0 && shadows > 0);
    for (int i = 0; i < 4; i++) {
        set_class(&h, "ctx", steps[i]);
        (void)embi_layout_document(h.eng, h.doc);
        paint_both(&h, c, &out, true);
        EMB_CHECK(embi_paint_cache_last_incremental(c));
        EMB_CHECK(embi_paint_cache_rebuilt(c) >= 1);
        EMB_REQUIRE(equals_full(&h, &out));
        /* from the first rebuild on: the same size, over the entries it had */
        EMB_CHECK_EQ_INT((int)out.stops.len, (int)stops);
        EMB_CHECK_EQ_INT((int)out.runs.len, (int)runs);
        EMB_CHECK_EQ_INT((int)out.shadows.len, (int)shadows);
    }
    embi_dl_free(&out);
    embi_paint_cache_free(c);
    ph_free(&h);
}

/* Two stacking children of a context that swap their paint order, then a repaint of each: the records and the index of them stay
 * right whichever way the build goes (a change of z-index is not a context rebuild in the same size today, so this guards the
 * result and not the branch of the in-place write that keeps the index only when the records are the same ones). */
EMB_TEST(a_swap_of_the_paint_order_keeps_later_repaints_equal_to_a_full_build)
{
    static const char *page =
        "<style>div{padding:4px} .z{position:relative;z-index:2;background-color:#eee} .p{position:absolute;left:10px;width:80px;height:30px}"
        "#c1{top:10px;background-color:#fcc;z-index:1} #c2{top:20px;background-color:#ccf;z-index:2}"
        ".sw #c1{z-index:3} .r{background-color:#f00} .g{background-color:#0a0}</style>"
        "<div id=ctx class=z style=\"height:80px\">root text<div id=c1 class=p>one</div><div id=c2 class=p>two</div></div>";
    ph h = ph_make(page, "");
    embi_paint_cache *c = embi_paint_cache_create();
    embi_dl out;
    embi_dl_init(&out);
    paint_both(&h, c, &out, false);
    EMB_CHECK(equals_full(&h, &out));
    static const char *ctx_cls[] = {"z sw", "z", "z sw", "z"};
    static const char *const cc[] = {"p r", "p g"};
    for (int i = 0; i < 4; i++) {
        set_class(&h, "ctx", ctx_cls[i]);
        (void)embi_layout_document(h.eng, h.doc);
        paint_both(&h, c, &out, true);
        EMB_REQUIRE(equals_full(&h, &out));
        set_class(&h, "c1", cc[i & 1]);
        (void)embi_layout_document(h.eng, h.doc);
        paint_both(&h, c, &out, true);
        EMB_REQUIRE(equals_full(&h, &out));
        set_class(&h, "c2", cc[(i + 1) & 1]);
        (void)embi_layout_document(h.eng, h.doc);
        paint_both(&h, c, &out, true);
        EMB_REQUIRE(equals_full(&h, &out));
    }
    embi_dl_free(&out);
    embi_paint_cache_free(c);
    ph_free(&h);
}

/* Two lists that take turns: each paint goes into the one that is not on screen, so the cache gives the damage from the other. */
typedef struct pair {
    embi_dl l[2];
    int cur;
} pair;

static void pair_open(pair *p)
{
    memset(p, 0, sizeof *p);
    embi_dl_init(&p->l[0]);
    embi_dl_init(&p->l[1]);
}

static void pair_paint(ph *h, embi_paint_cache *c, pair *p, bool allow)
{
    p->cur ^= 1;
    paint_both(h, c, &p->l[p->cur], allow);
}

static void pair_free(pair *p)
{
    embi_dl_free(&p->l[0]);
    embi_dl_free(&p->l[1]);
}

/* The damage the cache gives for the last paint of p: 0 when it is there, covers the full diff of the two lists and lies inside
 * lim (page px; nullptr: anywhere), 1 when it is not given, 2 when it misses a part of the diff, 3 when it reaches out of lim. */
static int pair_damage(const embi_paint_cache *c, const pair *p, const float *lim)
{
    const float (*r)[4] = nullptr;
    uint32_t n = 0;
    if (!embi_paint_cache_damage(c, &p->l[p->cur ^ 1], &r, &n)) {
        return 1;
    }
    embi_damage full, got;
    embi_damage_init(&full);
    embi_damage_init(&got);
    embi_damage_compute(&full, &p->l[p->cur ^ 1], &p->l[p->cur], 1.0f, 800u, 600u, false);
    embi_damage_set_page_rects(&got, r, n, 1.0f, 800u, 600u);
    int res = 0;
    if (full.full && !got.full) {
        res = 2; /* the diff redraws the whole view: so must the damage */
    } else if (full.any && !full.full && !got.full) {
        for (uint32_t i = 0; i < full.rects.len && res == 0; i++) {
            if (!embi_drect_covered(&full.rects.data[i], got.rects.data, got.rects.len)) {
                res = 2;
            }
        }
    }
    for (uint32_t i = 0; i < n && res == 0 && lim != nullptr; i++) {
        if (r[i][0] < lim[0] || r[i][1] < lim[1] || r[i][2] > lim[2] || r[i][3] > lim[3]) {
            SDL_Log("  damage %g,%g %g,%g out of %g,%g %g,%g", (double)r[i][0], (double)r[i][1], (double)r[i][2], (double)r[i][3],
                    (double)lim[0], (double)lim[1], (double)lim[2], (double)lim[3]);
            res = 3;
        }
    }
    embi_damage_free(&full);
    embi_damage_free(&got);
    return res;
}

/* A page of rows that are stacking contexts of their own: a header, n rows and a footer under them. */
static void rows_page(char *buf, size_t cap, int n)
{
    int len = snprintf(buf, cap,
                       "<style>ul{margin:0;padding:0} li{list-style:none;position:relative;z-index:1;height:20px;background-color:#eee}"
                       " li.done{background-color:#cfc;text-decoration:line-through} li.done span{color:#080}"
                       " li.dc{text-decoration-color:#f00}"
                       " #head{height:20px} #foot{height:150px;background-color:#ccf}</style>"
                       "<div id=head>header</div><ul id=list>");
    for (int i = 0; i < n; i++) {
        len += snprintf(buf + len, cap - (size_t)len, "<li id=r%d>row <span>%d</span></li>", i, i);
    }
    (void)snprintf(buf + len, cap - (size_t)len, "</ul><div id=foot>footer</div>");
}

static void rows_class(ph *h, int from, int to, const char *cls)
{
    for (int i = from; i < to; i++) {
        char id[16];
        (void)snprintf(id, sizeof id, "r%d", i);
        set_class(h, id, cls);
    }
}

static void toggle_rows(ph *h, int from, int to, bool on)
{
    rows_class(h, from, to, on ? "done" : "");
}

/* Most rows of a list change together: their contexts are built in one pass and the rest of the list is copied, instead of
 * splicing them one by one. The damage is still the rows' (none on the header or the footer) and covers the diff. A few rows
 * that change are rebuilt in place. */
EMB_TEST(many_rows_that_change_together_are_built_in_one_pass_with_their_damage)
{
    embi_incr_set_verify(2);
    const uint32_t fails0 = embi_incr_verify_failures();
    static char page[8192];
    rows_page(page, sizeof page, 20);
    ph h = ph_make(page, "");
    embi_paint_cache *c = embi_paint_cache_create();
    pair p;
    pair_open(&p);
    pair_paint(&h, c, &p, false);
    embi_paint_info info;
    embi_paint_cache_info_take(c, &info);
    embi_rectf r0, r2, r4, r19;
    EMB_REQUIRE(embi_layout_border_box(h.eng, ph_id(&h, "r0"), &r0) && embi_layout_border_box(h.eng, ph_id(&h, "r2"), &r2) &&
                embi_layout_border_box(h.eng, ph_id(&h, "r4"), &r4) && embi_layout_border_box(h.eng, ph_id(&h, "r19"), &r19));
    /* the rows, with the pad of their text: not the header or the footer */
    const float rows[4] = {-1.0f, r0.y - 10.0f, 801.0f, r19.y + r19.h + 10.0f};
    for (int it = 0; it < 4; it++) {
        toggle_rows(&h, 0, 20, (it & 1) == 0);
        (void)embi_layout_document(h.eng, h.doc);
        pair_paint(&h, c, &p, true);
        embi_paint_cache_info_take(c, &info);
        EMB_CHECK(embi_paint_cache_last_incremental(c));
        EMB_CHECK_EQ_INT((int)info.mode, EMBI_PM_REBUILD);
        EMB_CHECK_EQ_INT((int)info.patch_items, 0); /* the spans of the rows are built with them, not patched first */
        EMB_REQUIRE(equals_full(&h, &p.l[p.cur]));
        EMB_CHECK_EQ_INT(pair_damage(c, &p, rows), 0);
    }
    /* the color of the decoration only: the rows come out with as many items as they had, and are damaged all the same */
    for (int it = 0; it < 2; it++) {
        rows_class(&h, 0, 20, (it & 1) == 0 ? "done dc" : "done");
        (void)embi_layout_document(h.eng, h.doc);
        pair_paint(&h, c, &p, true);
        embi_paint_cache_info_take(c, &info);
        EMB_CHECK(embi_paint_cache_last_incremental(c));
        EMB_CHECK_EQ_INT((int)info.mode, EMBI_PM_REBUILD);
        EMB_REQUIRE(equals_full(&h, &p.l[p.cur]));
        EMB_CHECK_EQ_INT(pair_damage(c, &p, rows), 0);
    }
    toggle_rows(&h, 0, 20, false);
    (void)embi_layout_document(h.eng, h.doc);
    pair_paint(&h, c, &p, true);
    EMB_REQUIRE(equals_full(&h, &p.l[p.cur]));
    /* three rows: rebuilt in place */
    const float some[4] = {-1.0f, r2.y - 10.0f, 801.0f, r4.y + r4.h + 10.0f};
    for (int it = 0; it < 2; it++) {
        toggle_rows(&h, 2, 5, (it & 1) == 0);
        (void)embi_layout_document(h.eng, h.doc);
        pair_paint(&h, c, &p, true);
        embi_paint_cache_info_take(c, &info);
        EMB_CHECK(embi_paint_cache_last_incremental(c));
        EMB_CHECK_EQ_INT((int)info.mode, EMBI_PM_REBUILD);
        EMB_CHECK_EQ_INT((int)embi_paint_cache_rebuilt(c), 3);
        EMB_REQUIRE(equals_full(&h, &p.l[p.cur]));
        EMB_CHECK_EQ_INT(pair_damage(c, &p, some), 0);
    }
    EMB_CHECK(embi_incr_verify_failures() == fails0);
    embi_incr_set_verify(0);
    pair_free(&p);
    embi_paint_cache_free(c);
    ph_free(&h);
}

/* Sets the class of id, lays out and paints into the other list of p: the paint must equal a full build and, when incr, be
 * incremental with a damage that covers the diff and lies inside lim. */
static void restack_step(ph *h, embi_paint_cache *c, pair *p, const char *id, const char *cls, const float *lim, bool incr)
{
    set_class(h, id, cls);
    (void)embi_layout_document(h->eng, h->doc);
    pair_paint(h, c, p, true);
    EMB_REQUIRE(equals_full(h, &p->l[p->cur]));
    if (incr) {
        EMB_CHECK(embi_paint_cache_last_incremental(c));
        EMB_CHECK_EQ_INT(pair_damage(c, p, lim), 0);
    }
}

/* The rectangle of the border box of id, grown by g on each side (and by mx more on the right, for a move). */
static void box_lim(ph *h, const char *id, float g, float mx, float out[4])
{
    embi_rectf r;
    EMB_REQUIRE(embi_layout_border_box(h->eng, ph_id(h, id), &r));
    out[0] = r.x - g;
    out[1] = r.y - g;
    out[2] = r.x + r.w + g + mx;
    out[3] = r.y + r.h + g;
}

/* An element starts or stops being a stacking context in place (an opacity below 1 or a transform comes or goes): the list is
 * built again, and the damage is the element's, not the page's. A child with an opacity of its own folds into a group of one
 * item, and is not recorded: it is damaged by the context around it (#wrap here, as a row of a list is), and an inline group
 * that is cut over two lines is damaged whole. */
EMB_TEST(a_context_that_comes_or_goes_in_place_damages_only_its_subtree)
{
    embi_incr_set_verify(2);
    const uint32_t fails0 = embi_incr_verify_failures();
    static const char *page =
        "<style>div{padding:4px;width:120px} .o{opacity:.5} .t{transform:translateX(6px)} .far{transform:translateX(300px)}"
        " .r{color:#f00}"
        " #wrap{position:relative;z-index:0} #big{height:300px;background-color:#ddd} #s{opacity:.8}"
        " #w{background-color:#ff0} .g{opacity:.7}</style>"
        "<div id=q>plain text<div id=qc style=\"margin-left:40px\">child</div></div>"
        "<div id=wrap><div id=a>a text <span id=s>inner</span> <span id=w class=g>wrapped over two lines</span></div>"
        "<div id=b>b text</div></div><div id=big>big</div>";
    ph h = ph_make(page, "");
    embi_paint_cache *c = embi_paint_cache_create();
    pair p;
    pair_open(&p);
    pair_paint(&h, c, &p, false);
    float in_q[4], in_wrap[4];
    box_lim(&h, "q", 8.0f, 6.0f, in_q);       /* with the pad of its text and its move; its child is inside */
    box_lim(&h, "wrap", 8.0f, 6.0f, in_wrap); /* not #q above it nor #big under it */
    static const char *steps[] = {"o", "", "t", "", "o t", "t", ""};
    for (int i = 0; i < 7; i++) {
        restack_step(&h, c, &p, "q", steps[i], in_q, true);
    }
    /* far from where it was: what its child painted there is damaged too */
    float far_q[4];
    box_lim(&h, "q", 8.0f, 300.0f, far_q);
    restack_step(&h, c, &p, "q", "far", far_q, true);
    restack_step(&h, c, &p, "q", "", far_q, true);
    for (int i = 0; i < 7; i++) {
        restack_step(&h, c, &p, "a", steps[i], in_wrap, true);
    }
    /* the inline group cut over two lines goes and comes (a layout: a full build), and its block restacks with and without it */
    restack_step(&h, c, &p, "w", "", in_wrap, false);
    restack_step(&h, c, &p, "a", "t", in_wrap, true);
    restack_step(&h, c, &p, "a", "", in_wrap, true);
    restack_step(&h, c, &p, "w", "g", in_wrap, false);
    restack_step(&h, c, &p, "a", "o", in_wrap, true);
    restack_step(&h, c, &p, "a", "", in_wrap, true);
    /* a restack and a paint change in another context in one update: the damage has both, and the context of the other whole
     * (the diff of the lists may pair it with the context that came) */
    set_class(&h, "b", "r");
    restack_step(&h, c, &p, "q", "o", nullptr, true);
    EMB_CHECK(embi_incr_verify_failures() == fails0);
    embi_incr_set_verify(0);
    pair_free(&p);
    embi_paint_cache_free(c);
    ph_free(&h);
}

/* Contexts that change their paint order against the others: a z-index that passes a sibling's, and a positioned child that goes
 * into a context that comes (it paints before a later sibling context it painted after). A diff of the lists cannot keep both in
 * place, and damages one whole: the damage the paint gives must cover that too, or be left to the diff. */
EMB_TEST(contexts_that_change_their_paint_order_keep_the_damage_whole)
{
    embi_incr_set_verify(2);
    const uint32_t fails0 = embi_incr_verify_failures();
    static const char *page =
        "<style>div{padding:4px;width:120px} .pz{position:relative} #x{z-index:1;background-color:#fdd}"
        " #y{z-index:2;top:-10px;background-color:#dfd} #x.up{z-index:3} .o{opacity:.5}"
        " #d{position:relative;z-index:1;background-color:#ddf} #w{position:relative;z-index:0;background-color:#eef;top:-14px}"
        " #big{height:200px;background-color:#ddd}</style>"
        "<div id=x class=pz>x box</div><div id=y class=pz>y box</div>"
        "<div id=n>n text <div id=d>d</div></div><div id=w>w</div><div id=big>big</div>";
    ph h = ph_make(page, "");
    embi_paint_cache *c = embi_paint_cache_create();
    pair p;
    pair_open(&p);
    pair_paint(&h, c, &p, false);
    static const char *const ids[] = {"x", "x", "n", "n", "x", "n", "x", "n"};
    static const char *const cls[] = {"pz up", "pz", "o", "", "pz up", "o", "pz", ""};
    for (int i = 0; i < 8; i++) {
        set_class(&h, ids[i], cls[i]);
        (void)embi_layout_document(h.eng, h.doc);
        pair_paint(&h, c, &p, true);
        EMB_REQUIRE(equals_full(&h, &p.l[p.cur]));
        /* a z-index is a layout change: the list is built in full. A context that comes or goes in place restacks, and its
         * move against the others leaves the damage to the diff of the lists. */
        EMB_CHECK(embi_paint_cache_last_incremental(c) == (ids[i][0] == 'n'));
        EMB_CHECK_EQ_INT(pair_damage(c, &p, nullptr), 1);
    }
    EMB_CHECK(embi_incr_verify_failures() == fails0);
    embi_incr_set_verify(0);
    pair_free(&p);
    embi_paint_cache_free(c);
    ph_free(&h);
}

/* Whether the full diff of the two lists of p redraws the whole view. */
static bool pair_diff_full(const pair *p)
{
    embi_damage full;
    embi_damage_init(&full);
    embi_damage_compute(&full, &p->l[p->cur ^ 1], &p->l[p->cur], 1.0f, 800u, 600u, false);
    const bool f = full.full;
    embi_damage_free(&full);
    return f;
}

/* One class change and a paint: the list equals a full build, the call took the path inc says (built from the cache or not),
 * pair_damage gives dmg, and, when full is set, the full diff of the lists redraws the whole view. */
static void change_step(ph *h, embi_paint_cache *c, pair *p, const char *id, const char *cls, bool inc, int dmg, bool full)
{
    set_class(h, id, cls);
    (void)embi_layout_document(h->eng, h->doc);
    pair_paint(h, c, p, true);
    EMB_REQUIRE(equals_full(h, &p->l[p->cur]));
    EMB_CHECK(embi_paint_cache_last_incremental(c) == inc);
    EMB_CHECK_EQ_INT(pair_damage(c, p, nullptr), dmg);
    if (full) {
        EMB_CHECK(pair_diff_full(p));
    }
}

/* A change that makes a filter group (a blur spreads beyond the items it blurs), a 3D plane (its items are in the plane's own
 * space) or a part that follows the scroll offsets: the bounds of the items do not tell the damage, and it is left to the diff
 * of the lists, which redraws the whole view for filters and planes. A filter, a backdrop and a blend mode come with a layout
 * change, and the list is built in full. A plane comes with a restack (a transform under a perspective, a preserve-3d context
 * that stops being flattened by its opacity) or with a context built again (a transform with a perspective of its own), and a
 * fixed background with a context built again: the call builds the list, and leaves its damage to the diff. A list that has a
 * plane is built in full; one that follows the offsets keeps its damage once it did. */
EMB_TEST(a_change_that_makes_a_filter_a_plane_or_a_scroll_dependence_leaves_the_damage_to_the_diff)
{
    embi_incr_set_verify(2);
    const uint32_t fails0 = embi_incr_verify_failures();
    embi_paint_cache *c = embi_paint_cache_create();
    pair p;
    pair_open(&p);
    {
        ph h = ph_make("<div id=f>blurred text</div><div id=big>big</div>",
                       " div{padding:4px;width:120px} #big{height:200px;background-color:#ddd}"
                       " .blur{filter:blur(4px)} .bd{backdrop-filter:blur(3px)} .mb{mix-blend-mode:multiply}");
        pair_paint(&h, c, &p, false);
        static const char *const cls[] = {"blur", "", "bd", "", "mb", ""};
        for (int i = 0; i < 6; i++) {
            change_step(&h, c, &p, "f", cls[i], false, 1, true);
        }
        ph_free(&h);
    }
    {
        ph h = ph_make("<div id=p><div id=k>turned</div></div><div id=big>big</div>",
                       " div{padding:4px;width:120px} #big{height:200px;background-color:#ddd}"
                       " #p{perspective:300px} #k{background-color:#cfc} #k.t{transform:rotateY(30deg)}");
        pair_paint(&h, c, &p, false);
        change_step(&h, c, &p, "k", "t", true, 1, true);
        EMB_CHECK(p.l[p.cur].planes.len > 0);
        change_step(&h, c, &p, "k", "", false, 1, true);
        ph_free(&h);
    }
    {
        ph h = ph_make("<div id=p><div id=k>turned</div></div><div id=big>big</div>",
                       " div{padding:4px;width:120px} #big{height:200px;background-color:#ddd}"
                       " #p{transform-style:preserve-3d} #p.o{opacity:.5} #k{transform:rotateY(30deg);background-color:#cfc}");
        pair_paint(&h, c, &p, false);
        change_step(&h, c, &p, "p", "o", false, 1, true);
        EMB_CHECK(p.l[p.cur].planes.len == 0);
        change_step(&h, c, &p, "p", "", true, 1, true);
        EMB_CHECK(p.l[p.cur].planes.len > 0);
        ph_free(&h);
    }
    {
        ph h = ph_make("<div id=k>turned</div><div id=big>big</div>",
                       " div{padding:4px;width:120px} #big{height:200px;background-color:#ddd}"
                       " #k{transform:translateX(2px);background-color:#cfc} #k.r{transform:rotateY(30deg)}"
                       " #k.z{transform:perspective(100px) rotateY(30deg)}");
        pair_paint(&h, c, &p, false);
        change_step(&h, c, &p, "k", "r", true, 0, false); /* flat: the damage is the context's */
        change_step(&h, c, &p, "k", "z", true, 1, true);
        EMB_CHECK(p.l[p.cur].planes.len > 0);
        change_step(&h, c, &p, "k", "", false, 1, true);
        ph_free(&h);
    }
    {
        ph h = ph_make("<div id=p><div id=k>k</div></div><div id=big>big</div>",
                       " div{padding:4px;width:120px} #big{height:200px;background-color:#ddd}"
                       " #k{position:relative;z-index:1;background-color:#cfc}"
                       " #k.g{background-image:linear-gradient(#f00,#00f);background-attachment:fixed}");
        pair_paint(&h, c, &p, false);
        change_step(&h, c, &p, "k", "g", true, 1, false);
        EMB_CHECK(p.l[p.cur].scroll_rigid);
        change_step(&h, c, &p, "k", "", true, 0, false);
        ph_free(&h);
    }
    EMB_CHECK(embi_incr_verify_failures() == fails0);
    embi_incr_set_verify(0);
    pair_free(&p);
    embi_paint_cache_free(c);
}

/* A context whose parent has a perspective is painted with it by the walk that paints the parent: a change of its transform
 * builds the list again (a plane may come), not the context alone. */
EMB_TEST(a_context_under_a_perspective_is_not_built_again_alone)
{
    embi_incr_set_verify(2);
    const uint32_t fails0 = embi_incr_verify_failures();
    embi_paint_cache *c = embi_paint_cache_create();
    pair p;
    pair_open(&p);
    ph h = ph_make("<div id=p><div id=k>turned</div><div id=q>plain</div></div><div id=big>big</div>",
                   " div{padding:4px;width:120px} #big{height:200px;background-color:#ddd}"
                   " #p{perspective:300px} #k{transform:translateX(2px);background-color:#cfc} #k.r{transform:rotateY(30deg)}"
                   " #k.z{transform:translateZ(20px)} #q{position:relative;z-index:1} #q.c{background-color:#fcc}");
    pair_paint(&h, c, &p, false);
    change_step(&h, c, &p, "k", "r", false, 1, true);
    change_step(&h, c, &p, "k", "", false, 1, true);
    change_step(&h, c, &p, "k", "z", false, 1, false);
    change_step(&h, c, &p, "k", "", false, 1, false);
    ph_free(&h);
    EMB_CHECK(embi_incr_verify_failures() == fails0);
    embi_incr_set_verify(0);
    pair_free(&p);
    embi_paint_cache_free(c);
}

/* A color change in a context under a perspective, which a patch can replace: the records of the context name the transform
 * the walk of the parent made (with the perspective in it), so the patch paints with the perspective, and the list equals a
 * full build. A rotation about Y makes a plane, and the list is built in full; a 2D transform under the perspective (no plane)
 * is patched, with the damage of the element. */
EMB_TEST(a_color_patched_under_a_perspective_keeps_the_perspective)
{
    embi_incr_set_verify(2);
    const uint32_t fails0 = embi_incr_verify_failures();
    embi_paint_cache *c = embi_paint_cache_create();
    pair p;
    pair_open(&p);
    {
        ph h = ph_make("<div id=p><div id=k><span id=s>turned</span></div></div><div id=big>big</div>",
                       " div{padding:4px;width:120px} #big{height:200px;background-color:#ddd}"
                       " #p{perspective:300px} #k{transform:rotateY(30deg);background-color:#cfc} #s.c{color:#c00}");
        pair_paint(&h, c, &p, false);
        EMB_CHECK(p.l[p.cur].planes.len > 0);
        for (int i = 0; i < 2; i++) {
            set_class(&h, "s", i == 0 ? "c" : "");
            (void)embi_layout_document(h.eng, h.doc);
            pair_paint(&h, c, &p, true);
            EMB_REQUIRE(equals_full(&h, &p.l[p.cur]));
            EMB_CHECK(p.l[p.cur].planes.len > 0);
        }
        ph_free(&h);
    }
    {
        ph h = ph_make("<div id=p><div id=k><span id=s>turned</span></div></div><div id=big>big</div>",
                       " div{padding:4px;width:120px} #big{height:200px;background-color:#ddd}"
                       " #p{perspective:300px} #k{transform:rotate(10deg) translateX(20px);background-color:#cfc}"
                       " #s.c{color:#c00}");
        pair_paint(&h, c, &p, false);
        EMB_CHECK(p.l[p.cur].planes.len == 0);
        float lim[4];
        box_lim(&h, "k", 30.0f, 0.0f, lim);
        for (int i = 0; i < 2; i++) {
            set_class(&h, "s", i == 0 ? "c" : "");
            (void)embi_layout_document(h.eng, h.doc);
            pair_paint(&h, c, &p, true);
            embi_paint_info info;
            embi_paint_cache_info_take(c, &info);
            EMB_REQUIRE(equals_full(&h, &p.l[p.cur]));
            EMB_CHECK(embi_paint_cache_last_incremental(c));
            EMB_CHECK_EQ_INT((int)info.mode, EMBI_PM_PATCH);
            EMB_CHECK_EQ_INT(pair_damage(c, &p, lim), 0);
        }
        ph_free(&h);
    }
    EMB_CHECK(embi_incr_verify_failures() == fails0);
    embi_incr_set_verify(0);
    pair_free(&p);
    embi_paint_cache_free(c);
}

/* Most rows of a list change their transforms at once under a perspective: their contexts are built with the whole list, which
 * now has planes, and the damage is left to the diff of the lists (a full redraw), not taken from the rows' bounds. A few rows
 * are not built again alone, without the perspective of the list. */
EMB_TEST(rows_that_get_planes_together_leave_the_damage_to_the_diff)
{
    embi_incr_set_verify(2);
    const uint32_t fails0 = embi_incr_verify_failures();
    static char page[8192];
    rows_page(page, sizeof page, 20);
    ph h = ph_make(page, " ul{perspective:300px} li{transform:translateX(1px)} li.fx{transform:rotateY(20deg)}");
    embi_paint_cache *c = embi_paint_cache_create();
    pair p;
    pair_open(&p);
    pair_paint(&h, c, &p, false);
    rows_class(&h, 0, 20, "fx");
    (void)embi_layout_document(h.eng, h.doc);
    pair_paint(&h, c, &p, true);
    EMB_REQUIRE(equals_full(&h, &p.l[p.cur]));
    EMB_CHECK(embi_paint_cache_last_incremental(c));
    EMB_CHECK(p.l[p.cur].planes.len > 0);
    EMB_CHECK(pair_diff_full(&p));
    EMB_CHECK_EQ_INT(pair_damage(c, &p, nullptr), 1);
    rows_class(&h, 0, 20, "");
    (void)embi_layout_document(h.eng, h.doc);
    pair_paint(&h, c, &p, true);
    EMB_REQUIRE(equals_full(&h, &p.l[p.cur]));
    EMB_CHECK(!embi_paint_cache_last_incremental(c));
    EMB_CHECK_EQ_INT(pair_damage(c, &p, nullptr), 1);
    rows_class(&h, 0, 3, "fx");
    (void)embi_layout_document(h.eng, h.doc);
    pair_paint(&h, c, &p, true);
    EMB_REQUIRE(equals_full(&h, &p.l[p.cur]));
    EMB_CHECK(!embi_paint_cache_last_incremental(c));
    EMB_CHECK(embi_incr_verify_failures() == fails0);
    embi_incr_set_verify(0);
    pair_free(&p);
    embi_paint_cache_free(c);
    ph_free(&h);
}

/* Two updates before a paint, the first of them restacks: the layout keeps no dirty list from then on, so the paint changes of
 * the second are not known, and the paint does not take its damage from the elements. It builds the list as a full build. */
EMB_TEST(an_update_after_a_restack_that_was_not_painted_is_not_taken_for_the_damage)
{
    embi_incr_set_verify(2);
    const uint32_t fails0 = embi_incr_verify_failures();
    static const char *page =
        "<style>div{padding:4px;height:20px} .o{opacity:.5} .r{color:#f00;background-color:#fee}</style>"
        "<div id=a>a text</div><div id=b>b text</div><div id=c>c text</div>";
    ph h = ph_make(page, "");
    embi_paint_cache *c = embi_paint_cache_create();
    pair p;
    pair_open(&p);
    pair_paint(&h, c, &p, false);
    for (int i = 0; i < 2; i++) {
        set_class(&h, "a", i == 0 ? "o" : "");
        (void)embi_layout_document(h.eng, h.doc);
        set_class(&h, "c", i == 0 ? "r" : "");
        set_class(&h, "b", i == 0 ? "o" : "");
        (void)embi_layout_document(h.eng, h.doc);
        pair_paint(&h, c, &p, true);
        EMB_REQUIRE(equals_full(&h, &p.l[p.cur]));
        EMB_CHECK_EQ_INT(pair_damage(c, &p, nullptr), 1);
        EMB_CHECK(!embi_paint_cache_last_incremental(c));
    }
    /* the second update only paints: still not known */
    for (int i = 0; i < 2; i++) {
        set_class(&h, "a", i == 0 ? "o" : "");
        (void)embi_layout_document(h.eng, h.doc);
        set_class(&h, "c", i == 0 ? "r" : "");
        (void)embi_layout_document(h.eng, h.doc);
        pair_paint(&h, c, &p, true);
        EMB_REQUIRE(equals_full(&h, &p.l[p.cur]));
        /* a full build: no damage of its own */
        EMB_CHECK(!embi_paint_cache_last_incremental(c));
        EMB_CHECK_EQ_INT(pair_damage(c, &p, nullptr), 1);
    }
    EMB_CHECK(embi_incr_verify_failures() == fails0);
    embi_incr_set_verify(0);
    pair_free(&p);
    embi_paint_cache_free(c);
    ph_free(&h);
}

/* An element with two records in the opacity group of an ancestor (its background, and its text with a shadow), where the
 * repeat of the first record planned (the text, which loses its shadow) keeps the group at two items and the second (the
 * background, which goes) would leave it one: the element is built again with its context, and none of its edits is made.
 * The edits of the record that could be planned go with the group sizes they noted, so a later element of the group counts
 * the group as it is. */
EMB_TEST(an_element_whose_second_record_cannot_be_planned_keeps_none_of_its_edits)
{
    embi_incr_set_verify(2);
    const uint32_t fails0 = embi_incr_verify_failures();
    static const char *page =
        "<style>div{padding:4px} #g{opacity:.5} .s{text-shadow:1px 1px #000;background-color:#fcc} .r{color:#f00}</style>"
        "<div id=g><div id=e class=s>two records</div></div><div id=f>after</div>";
    ph h = ph_make(page, "");
    embi_paint_cache *c = embi_paint_cache_create();
    embi_dl out;
    embi_dl_init(&out);
    paint_both(&h, c, &out, false);
    embi_paint_info info;
    embi_paint_cache_info_take(c, &info);
    for (int i = 0; i < 4; i++) {
        set_class(&h, "e", (i & 1) == 0 ? "" : "s");
        (void)embi_layout_document(h.eng, h.doc);
        paint_both(&h, c, &out, true);
        embi_paint_cache_info_take(c, &info);
        EMB_REQUIRE(equals_full(&h, &out));
        EMB_CHECK(embi_paint_cache_last_incremental(c));
        if ((i & 1) == 0) {
            /* the group goes from three items to one: built again with the context, and nothing patched */
            EMB_CHECK_EQ_INT((int)info.mode, EMBI_PM_REBUILD);
            EMB_CHECK_EQ_INT((int)info.rebuilt, 1);
            EMB_CHECK_EQ_INT((int)info.patch_items, 0);
        }
    }
    /* the same change with an element after it in the group that is repainted alone: only its own edit is made */
    set_class(&h, "e", "s");
    (void)embi_layout_document(h.eng, h.doc);
    paint_both(&h, c, &out, true);
    EMB_REQUIRE(equals_full(&h, &out));
    set_class(&h, "e", "");
    set_class(&h, "f", "r");
    (void)embi_layout_document(h.eng, h.doc);
    paint_both(&h, c, &out, true);
    embi_paint_cache_info_take(c, &info);
    EMB_REQUIRE(equals_full(&h, &out));
    EMB_CHECK(embi_paint_cache_last_incremental(c));
    EMB_CHECK_EQ_INT((int)info.rebuilt, 1);
    EMB_CHECK_EQ_INT((int)info.patch_items, 1);
    EMB_CHECK(embi_incr_verify_failures() == fails0);
    embi_incr_set_verify(0);
    embi_dl_free(&out);
    embi_paint_cache_free(c);
    ph_free(&h);
}

/* The cache keeps the content hash of each text item it painted for the layout it painted (the hash walks the glyphs of the
 * text): text that changes is laid out again, and its items get the hashes of their new text, not those of runs that were at
 * the same place before. The lists equal full builds, which hash every item. */
EMB_TEST(text_that_changes_gets_the_hash_of_its_new_text)
{
    embi_incr_set_verify(2);
    const uint32_t fails0 = embi_incr_verify_failures();
    ph h = ph_make("<p id=a>first text</p><p id=b>other words</p><div id=k>kept line</div>", " p{margin:2px}");
    embi_paint_cache *c = embi_paint_cache_create();
    pair p;
    pair_open(&p);
    pair_paint(&h, c, &p, false);
    static const char *const texts[] = {"first test", "first text", "frist text", "first text", "lines of other text"};
    for (int i = 0; i < 10; i++) {
        const char *t = texts[i % 5];
        embi_element *el = ph_id(&h, (i & 1) == 0 ? "a" : "b");
        EMB_REQUIRE(embi_text_content_set(&el->base, embi_dstr_from_utf8(h.doc->slab, S(t))) == EMBI_DOM_OK);
        (void)embi_layout_document(h.eng, h.doc);
        pair_paint(&h, c, &p, true);
        EMB_REQUIRE(equals_full(&h, &p.l[p.cur]));
        /* and a paint-only change after it, which builds from the cache over the same layout */
        set_class(&h, "k", (i & 1) == 0 ? "x" : "");
        (void)embi_layout_document(h.eng, h.doc);
        pair_paint(&h, c, &p, true);
        EMB_REQUIRE(equals_full(&h, &p.l[p.cur]));
    }
    EMB_CHECK(embi_incr_verify_failures() == fails0);
    embi_incr_set_verify(0);
    pair_free(&p);
    embi_paint_cache_free(c);
    ph_free(&h);
}

/* A focused text field whose caret blinks on every state query: the phase follows the clock, so two builds made one after the
 * other may show it in either phase. */
static bool blink_hook(void *user, const embi_element *el, void *out)
{
    const embi_attr *a = embi_el_get_attribute((embi_element *)(uintptr_t)el, (embi_str){"id", 2});
    if (a == nullptr || !embi_dstr_eq_utf8(a->value, (embi_str){"in", 2})) {
        return false;
    }
    uint32_t *calls = user;
    embi_paint_ctl *c = out;
    memset(c, 0, sizeof *c);
    c->kind = EMBI_PCTL_TEXT;
    c->focused = true;
    c->caret_on = (((*calls)++ / 2u) & 1u) != 0; /* a build asks twice (the chrome, then the content) */
    c->text = "abc";
    c->text_len = 3;
    c->caret = 3;
    c->sel_a = c->sel_b = 3;
    c->hot = -1;
    return true;
}

/* EMBER_VERIFY_INCREMENTAL compares each list with a fresh build: the fresh build paints each control in the blink phase the
 * list shows it in, so a blink between the two builds is no mismatch, full build or not. */
EMB_TEST(the_verify_build_paints_the_caret_in_the_phase_of_the_list)
{
    embi_incr_set_verify(2);
    const uint32_t fails0 = embi_incr_verify_failures();
    ph h = ph_make("<div>a field <input id=in value=abc> and text</div><div id=x>x</div>", "");
    uint32_t calls = 0;
    embi_layout_set_control_hook(h.eng, blink_hook, &calls);
    embi_paint_cache *c = embi_paint_cache_create();
    embi_paint_cfg cfg = {nullptr, nullptr, 0xFF1A73E8u, 800.0f, 600.0f, 1.0f};
    embi_dl out;
    embi_dl_init(&out);
    for (int i = 0; i < 4; i++) {
        embi_paint_document_incr(c, &out, h.eng, h.doc, &cfg, false);
        set_class(&h, "x", (i & 1) == 0 ? "r" : "g");
        embi_style_resolve_document(h.style, h.doc);
        (void)embi_layout_document(h.eng, h.doc);
        embi_paint_document_incr(c, &out, h.eng, h.doc, &cfg, true);
    }
    EMB_CHECK(calls >= 8);
    EMB_CHECK(embi_incr_verify_failures() == fails0);
    embi_incr_set_verify(0);
    embi_dl_free(&out);
    embi_paint_cache_free(c);
    ph_free(&h);
}

EMB_TEST_MAIN()
