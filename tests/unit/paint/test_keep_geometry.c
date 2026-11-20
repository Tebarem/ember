/*
 * Display lists kept across a change of only the geometry an element gives its content: the layout's record then holds the
 * element's own boxes, not the boxes below it (src/layout/lchange.c change_stays_own). Every list must equal a full build
 * (embi_dl_equal): a box below whose paint changed with the element (a custom property it reads, an inherited value, the
 * decorations or the query container of a box above it) is not copied from the list before.
 */
#include "paint_harness.h"

#include "dom/dstr.h"

#include <stdio.h>

static embi_str S(const char *s)
{
    return (embi_str){s, (uint32_t)strlen(s)};
}

static const embi_paint_cfg k_cfg = {nullptr, nullptr, 0xFF1A73E8u, 800.0f, 600.0f, 1.0f};

static void keep_paint(ph *h, embi_paint_cache *c, embi_dl *out, bool keep)
{
    (void)embi_layout_document(h->eng, h->doc);
    embi_paint_cache_keep_next(c, keep);
    embi_paint_document_incr(c, out, h->eng, h->doc, &k_cfg, false);
}

static bool equals_full(ph *h, const embi_dl *got)
{
    embi_dl fresh;
    embi_dl_init(&fresh);
    embi_paint_document(&fresh, h->eng, h->doc, &k_cfg);
    bool eq = embi_dl_equal(got, &fresh);
    if (!eq) {
        SDL_Log("  items got=%u fresh=%u", got->items.len, fresh.items.len);
    }
    embi_dl_free(&fresh);
    return eq;
}

static const char *k_page =
    "<style>body{display:flex;flex-direction:column;align-items:start}"
    "#e{display:grid;grid-template-columns:var(--l,100px) 100px;color:var(--c,black)} #e.m{padding-right:20px;--k:#c00}"
    "#e.mc{padding-right:20px;--c:green} #e.cl{padding-right:20px;color:green} #e.l{--l:140px} #e.p{padding-right:30px;--k:#0c0}"
    "#d1{color:var(--k,black)} #d2{color:blue} #d3{background:var(--k,white)} #d4{background:#eee}"
    "#f{display:grid;grid-template-columns:100px;text-decoration:underline;text-decoration-inset:20%} #f.m{padding-right:60px}"
    "#g{display:grid;grid-template-columns:100px;container-type:inline-size;width:200px} #g.m{width:320px}"
    "#gi{background:linear-gradient(red,red) no-repeat;background-size:10cqw 6px}"
    "#fl{display:grid;grid-template-columns:100px} #fl::first-line{color:red} #fl.m{padding-right:40px}</style>"
    "<div id=e><div id=d1>one</div><div id=d2>two</div><div id=d3>three</div><div id=d4>four <i>it</i></div></div>"
    "<div id=f><div id=fi>under</div></div><div id=g><div id=gi>query</div></div><div id=fl><div id=fli>first</div></div>";

/* Each change, then back: the list equals a full build, and some parts are copied. */
EMB_TEST(a_geometry_change_copies_only_what_kept_its_paint)
{
    ph h = ph_make(k_page, "");
    embi_paint_cache *c = embi_paint_cache_create();
    embi_paint_cache_keep_next(c, true);
    embi_dl out;
    embi_dl_init(&out);
    keep_paint(&h, c, &out, false);
    static const struct {
        const char *id, *cls;
    } steps[] = {{"e", "m"}, {"e", ""}, {"e", "mc"}, {"e", ""}, {"e", "cl"}, {"e", ""}, {"e", "l"}, {"e", ""}, {"e", "p"},
                 {"e", ""},  {"f", "m"}, {"f", ""},  {"g", "m"}, {"g", ""},  {"fl", "m"}, {"fl", ""}};
    uint32_t copied = 0, builds = 0;
    for (size_t i = 0; i < sizeof steps / sizeof steps[0]; i++) {
        embi_element *el = ph_id(&h, steps[i].id);
        EMB_REQUIRE(el != nullptr);
        EMB_REQUIRE(embi_el_set_attribute(el, S("class"), embi_dstr_from_utf8(h.doc->slab, S(steps[i].cls))) == EMBI_DOM_OK);
        keep_paint(&h, c, &out, true);
        if (!equals_full(&h, &out)) {
            EMB_CHECK(false);
            SDL_Log("step %u (#%s class '%s'): the list differs from a full build", (unsigned)i, steps[i].id, steps[i].cls);
        }
        embi_paint_keep_stats st;
        embi_paint_cache_keep_stats(c, &st);
        copied += st.parts;
        builds = (uint32_t)st.builds;
    }
    SDL_Log("geometry changes: %u kept builds, %u parts copied", builds, copied);
    EMB_CHECK(builds >= 12u);
    EMB_CHECK(copied >= 30u);
    embi_dl_free(&out);
    embi_paint_cache_free(c);
    ph_free(&h);
}

EMB_TEST_MAIN()
