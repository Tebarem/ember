/*
 * The item cache of inline svg subtrees (src/svg/icache.c): a subtree painted again with the same content gets the items
 * the walk made the first time, placed for where it is painted now, and the list equals the one a walk makes.
 */
#include "unit/paint/paint_harness.h"

#include "paint/paint.h"
#include "svg/svg.h"

static embi_str S(const char *s)
{
    return (embi_str){s, (uint32_t)strlen(s)};
}

/* subtrees the cache keeps */
#define K_KEPT                                                                                                             \
    "<svg id=i1 width=24 height=24 viewBox=\"0 0 24 24\" fill=none stroke=#ccc stroke-width=2>"                            \
    "<path d=\"M20.84 4.61a5.5 5.5 0 0 0-7.78 0L12 5.67l-1.06-1.06a5.5 5.5 0 0 0-7.78 7.78z\"/></svg>"                     \
    "<svg id=i2 width=32 height=32><g transform=\"translate(2 3) scale(1.5)\" opacity=.5><rect width=10 height=10 fill=#f80 />" \
    "<circle cx=12 cy=12 r=4 fill=green stroke=#000 stroke-dasharray=2 /></g>"                                            \
    "<polyline points=\"0,0 10,5 20,0\" stroke=black fill=none /></svg>"                                                   \
    "<svg id=i3 width=20 height=20 viewBox=\"0 0 10 10\" preserveAspectRatio=\"xMidYMid slice\">"                          \
    "<g transform=rotate(30,5,5)><ellipse cx=5 cy=5 rx=4 ry=2 fill=#08f /></g><line x2=10 y2=10 stroke=red /></svg>"     "<svg id=i4 width=16 height=16 overflow=visible><rect x=-2 width=20 height=4 fill=red /></svg>"
/* subtrees it walks every time */
#define K_WALKED                                                                                                           \
    "<svg id=t width=40 height=20><text y=15>hi</text></svg>"                                                              \
    "<svg id=u width=20 height=20><rect id=r0 width=5 height=5 /><use href=#r0 x=10 /></svg>"                             \
    "<svg id=r width=32 height=32><defs><linearGradient id=g x2=1><stop offset=0 stop-color=red />"                       \
    "<stop offset=1 stop-color=blue /></linearGradient><clipPath id=cp><circle cx=16 cy=16 r=12 /></clipPath></defs>"     \
    "<rect width=10 height=10 fill=url(#g) /><circle cx=12 cy=12 r=4 fill=green clip-path=url(#cp) /></svg>"
static const char *k_icons = K_KEPT K_WALKED;
static const char *k_kept = K_KEPT;

static void env_of(ph *h, embi_svg_env *env)
{
    memset(env, 0, sizeof *env);
    env->se = embi_layout_style_engine(h->eng);
    env->dev_scale = 1.0f;
    env->vw = 800.0f;
    env->vh = 600.0f;
}

static embi_svg_icache_stats stats(const embi_svg_icache *c)
{
    embi_svg_icache_stats s;
    embi_svg_icache_get_stats(c, &s);
    return s;
}

/* Gives d a transform and a clip to paint under, after some entries of its own, so that the indices the subtree's items
 * name are not those of the first paint. */
static void place(embi_dl *d, float tx, float ty, uint32_t *xf, uint32_t *clip)
{
    embi_dxform a = {{1, 0, 0, 1, 3, 4}, 0};
    embi_vec_push(&d->xforms, a);
    embi_dxform x = {{2, 0, 0, 2, tx, ty}, 0};
    embi_vec_push(&d->xforms, x);
    *xf = d->xforms.len - 1;
    embi_dclip k = {{0, 0, 400, 300}, {0, 0, 0, 0}, 0, 0};
    embi_vec_push(&d->clips, k);
    *clip = d->clips.len - 1;
}

/* Paints each of the svgs twice, at two places, through the cache into one list and by a walk into another. */
static bool paint_twice(ph *h, embi_svg_icache *c, const char *const *ids, int n)
{
    embi_svg_env env;
    env_of(h, &env);
    embi_dl got, ref;
    embi_dl_init(&got);
    embi_dl_init(&ref);
    for (int round = 0; round < 2; round++) {
        for (int i = 0; i < n; i++) {
            const embi_element *el = ph_id(h, ids[i]);
            if (el == nullptr) {
                return false;
            }
            const float box[4] = {10.0f + 50.0f * (float)i + 7.0f * (float)round, 20.0f + 3.0f * (float)round, 24, 24};
            uint32_t xf, clip;
            place(&got, 5.0f * (float)round, 1.0f, &xf, &clip);
            place(&ref, 5.0f * (float)round, 1.0f, &xf, &clip);
            embi_svg_paint_cached(c, &env, &got, el, box, xf, clip);
            embi_svg_paint(&env, &ref, el, box, xf, clip);
        }
    }
    const bool eq = embi_dl_equal(&got, &ref) && got.items.len == ref.items.len && got.xforms.len == ref.xforms.len &&
                    got.clips.len == ref.clips.len && got.paths.len == ref.paths.len;
    embi_dl_free(&got);
    embi_dl_free(&ref);
    return eq;
}

EMB_TEST(icons_painted_again_hit_and_equal_a_walk)
{
    ph h = ph_make(k_icons, "");
    embi_svg_icache *c = embi_svg_icache_create();
    const char *ids[] = {"i1", "i2", "i3", "i4"};
    /* a subtree is kept on its second miss */
    EMB_CHECK(paint_twice(&h, c, ids, 4));
    embi_svg_icache_stats s = stats(c);
    EMB_CHECK(s.misses == 8 && s.stores == 4 && s.hits == 0 && s.uncached == 0 && s.entries == 4 && s.bytes > 0);
    /* then it hits, at other places too, and the lists still equal a walk's */
    EMB_CHECK(paint_twice(&h, c, ids, 4));
    s = stats(c);
    EMB_CHECK(s.misses == 8 && s.hits == 8);
    embi_svg_icache_free(c);
    ph_free(&h);
}

EMB_TEST(subtrees_that_read_outside_themselves_are_walked)
{
    ph h = ph_make(k_icons, "");
    embi_svg_icache *c = embi_svg_icache_create();
    const char *ids[] = {"t", "u", "r"};
    EMB_CHECK(paint_twice(&h, c, ids, 3));
    embi_svg_icache_stats s = stats(c);
    /* text and use are never keyed; a paint server or clip path is read through a reference (which may lead out of the
     * subtree), so what such a subtree made is not kept */
    EMB_CHECK(s.uncached == 4 && s.misses == 2 && s.hits == 0 && s.stores == 0 && s.entries == 0);
    embi_svg_icache_free(c);
    ph_free(&h);
}

/* A first miss of el painted at (0, 0) in a list of its own: the next miss keeps it. */
static void miss_once(embi_svg_icache *c, const embi_svg_env *env, const embi_element *el)
{
    embi_dl d;
    embi_dl_init(&d);
    const float box[4] = {0, 0, 24, 24};
    embi_svg_paint_cached(c, env, &d, el, box, 0, 0);
    embi_dl_free(&d);
}

/* Paints svg el at box (x, y) under transform xf and clip into got through the cache and into ref by a walk. */
static void paint_at(embi_svg_icache *c, const embi_svg_env *env, embi_dl *got, embi_dl *ref, const embi_element *el, float x,
                     float y, uint32_t xf, uint32_t clip)
{
    const float box[4] = {x, y, 24, 24};
    embi_svg_paint_cached(c, env, got, el, box, xf, clip);
    embi_svg_paint(env, ref, el, box, xf, clip);
}

static uint32_t push_clip(embi_dl *d, float x, float y, float w, float h)
{
    embi_dclip k = {{x, y, w, h}, {3, 3, 3, 3}, 0, 0};
    embi_vec_push(&d->clips, k);
    return d->clips.len - 1;
}

/* A subtree kept from a paint under no clip, then painted inside a clip (a toolbar icon, then the same icon in an overflow
 * hidden box): the items it gets are under that clip, as a walk's are. */
EMB_TEST(a_subtree_kept_without_a_clip_is_clipped_where_it_is_painted_under_one)
{
    ph h = ph_make(k_icons, "");
    const char *ids[] = {"i1", "i2", "i3", "i4"};
    for (int i = 0; i < 4; i++) {
        embi_svg_icache *c = embi_svg_icache_create();
        embi_svg_env env;
        env_of(&h, &env);
        const embi_element *el = ph_id(&h, ids[i]);
        EMB_REQUIRE(el != nullptr);
        embi_dl got, ref;
        embi_dl_init(&got);
        embi_dl_init(&ref);
        miss_once(c, &env, el);
        paint_at(c, &env, &got, &ref, el, 5, 5, 0, 0); /* kept */
        const uint32_t kg = push_clip(&got, 20, 20, 30, 30), kr = push_clip(&ref, 20, 20, 30, 30);
        EMB_CHECK(kg == kr);
        paint_at(c, &env, &got, &ref, el, 30, 30, 0, kg);
        paint_at(c, &env, &got, &ref, el, 60, 30, 0, 0);
        EMB_CHECK(stats(c).stores == 1 && stats(c).hits == 2);
        EMB_CHECK(embi_dl_equal(&got, &ref) && got.clips.len == ref.clips.len);
        embi_dl_free(&got);
        embi_dl_free(&ref);
        embi_svg_icache_free(c);
        /* and the other way: kept under a clip, painted under none */
        c = embi_svg_icache_create();
        embi_dl_init(&got);
        embi_dl_init(&ref);
        miss_once(c, &env, el);
        const uint32_t kg2 = push_clip(&got, 20, 20, 30, 30);
        (void)push_clip(&ref, 20, 20, 30, 30);
        paint_at(c, &env, &got, &ref, el, 30, 30, 0, kg2); /* kept */
        paint_at(c, &env, &got, &ref, el, 60, 30, 0, 0);
        EMB_CHECK(stats(c).stores == 1 && stats(c).hits == 1);
        EMB_CHECK(embi_dl_equal(&got, &ref) && got.clips.len == ref.clips.len);
        embi_dl_free(&got);
        embi_dl_free(&ref);
        embi_svg_icache_free(c);
    }
    ph_free(&h);
}

/* A subtree kept from a paint at the origin of a new list (where the walk's identity transforms are the list's own index 0),
 * then painted elsewhere and under a transform: its items move with it, as a walk's do. */
EMB_TEST(a_subtree_kept_at_the_origin_moves_where_it_is_painted)
{
    ph h = ph_make(k_icons, "");
    const char *ids[] = {"i1", "i2", "i3", "i4"};
    for (int i = 0; i < 4; i++) {
        embi_svg_icache *c = embi_svg_icache_create();
        embi_svg_env env;
        env_of(&h, &env);
        const embi_element *el = ph_id(&h, ids[i]);
        EMB_REQUIRE(el != nullptr);
        embi_dl got, ref;
        embi_dl_init(&got);
        embi_dl_init(&ref);
        miss_once(c, &env, el);
        paint_at(c, &env, &got, &ref, el, 0, 0, 0, 0); /* kept: the first entries of a new list */
        paint_at(c, &env, &got, &ref, el, 50, 60, 0, 0);
        embi_dxform x = {{1, 0, 0, 1, 7, 9}, 0};
        embi_vec_push(&got.xforms, x);
        embi_vec_push(&ref.xforms, x);
        paint_at(c, &env, &got, &ref, el, 0, 0, got.xforms.len - 1, 0);
        paint_at(c, &env, &got, &ref, el, 0, 0, 0, 0); /* at the origin again, after other entries */
        EMB_CHECK(stats(c).stores == 1 && stats(c).hits == 3);
        EMB_CHECK(embi_dl_equal(&got, &ref) && got.xforms.len == ref.xforms.len);
        embi_dl_free(&got);
        embi_dl_free(&ref);
        embi_svg_icache_free(c);
    }
    ph_free(&h);
}

/* The same subtree under another computed style (its container's class changed, its own nodes did not) is not a hit. */
EMB_TEST(a_subtree_under_another_style_misses)
{
    ph h = ph_make("<div id=d class=a><svg id=s width=24 height=24><rect width=20 height=20 /></svg></div>",
                   ".a rect{fill:red} .b rect{fill:blue}");
    embi_svg_icache *c = embi_svg_icache_create();
    embi_svg_env env;
    env_of(&h, &env);
    const embi_element *el = ph_id(&h, "s");
    embi_element *d = ph_id(&h, "d");
    EMB_REQUIRE(el != nullptr && d != nullptr);
    embi_dl got, ref;
    embi_dl_init(&got);
    embi_dl_init(&ref);
    paint_at(c, &env, &got, &ref, el, 0, 0, 0, 0);
    paint_at(c, &env, &got, &ref, el, 0, 0, 0, 0); /* kept */
    EMB_CHECK(stats(c).stores == 1);
    EMB_REQUIRE(embi_el_set_attribute(d, S("class"), embi_dstr_from_utf8(h.doc->slab, S("b"))) == EMBI_DOM_OK);
    embi_style_resolve_document(h.style, h.doc);
    embi_dl_reset(&got);
    embi_dl_reset(&ref);
    paint_at(c, &env, &got, &ref, el, 0, 0, 0, 0);
    EMB_CHECK(stats(c).misses == 3 && stats(c).hits == 0);
    EMB_CHECK(embi_dl_equal(&got, &ref));
    EMB_CHECK(ph_fill_of(&got, PH_BLUE) < 0); /* a path item, not a fill: check the color on the path */
    bool blue = false;
    for (uint32_t i = 0; i < got.items.len; i++) {
        blue = blue || (got.items.data[i].kind == EMBI_DI_PATH && got.items.data[i].colors[0] == PH_BLUE);
    }
    EMB_CHECK(blue);
    embi_dl_free(&got);
    embi_dl_free(&ref);
    embi_svg_icache_free(c);
    ph_free(&h);
}

EMB_TEST(changed_content_size_or_scale_misses)
{
    ph h = ph_make(k_icons, "");
    embi_svg_icache *c = embi_svg_icache_create();
    embi_svg_env env;
    env_of(&h, &env);
    embi_element *el = ph_id(&h, "i1");
    EMB_REQUIRE(el != nullptr);
    embi_dl got, ref;
    embi_dl_init(&got);
    embi_dl_init(&ref);
    const float box[4] = {0, 0, 24, 24}, wide[4] = {0, 0, 30, 24};
    embi_svg_paint_cached(c, &env, &got, el, box, 0, 0);
    embi_svg_paint_cached(c, &env, &got, el, wide, 0, 0); /* another size */
    env.dev_scale = 2.0f;
    embi_svg_paint_cached(c, &env, &got, el, box, 0, 0); /* another tolerance */
    env.dev_scale = 1.0f;
    embi_svg_icache_stats s = stats(c);
    EMB_CHECK(s.misses == 3 && s.hits == 0);
    /* an attribute of a child changes: a miss, and the items are the new path's */
    embi_element *path = (embi_element *)el->base.first_child;
    EMB_REQUIRE(path != nullptr);
    EMB_REQUIRE(embi_el_set_attribute(path, S("d"), embi_dstr_from_utf8(h.doc->slab, S("M0 0 L20 0 L20 20 z"))) == EMBI_DOM_OK);
    embi_dl_reset(&got);
    embi_svg_paint_cached(c, &env, &got, el, box, 0, 0);
    embi_svg_paint(&env, &ref, el, box, 0, 0);
    s = stats(c);
    EMB_CHECK(s.misses == 4 && s.hits == 0);
    EMB_CHECK(embi_dl_equal(&got, &ref));
    for (int i = 0; i < 2; i++) { /* kept on the second miss, then a hit */
        embi_dl_reset(&got);
        embi_svg_paint_cached(c, &env, &got, el, box, 0, 0);
        EMB_CHECK(embi_dl_equal(&got, &ref));
    }
    EMB_CHECK(stats(c).misses == 5 && stats(c).hits == 1);
    embi_dl_free(&got);
    embi_dl_free(&ref);
    embi_svg_icache_free(c);
    ph_free(&h);
}

EMB_TEST(cache_keeps_a_bounded_number_of_subtrees)
{
    ph h = ph_make(k_icons, "");
    embi_svg_icache *c = embi_svg_icache_create();
    embi_svg_env env;
    env_of(&h, &env);
    embi_element *el = ph_id(&h, "i1");
    embi_element *path = (embi_element *)el->base.first_child;
    EMB_REQUIRE(path != nullptr);
    embi_dl got, ref;
    embi_dl_init(&got);
    embi_dl_init(&ref);
    const float box[4] = {0, 0, 24, 24};
    char d[64];
    for (int i = 0; i < 400; i++) {
        SDL_snprintf(d, sizeof d, "M0 0 L%d 5 L3 9 z", i + 1);
        EMB_REQUIRE(embi_el_set_attribute(path, S("d"), embi_dstr_from_utf8(h.doc->slab, S(d))) == EMBI_DOM_OK);
        for (int k = 0; k < 2; k++) {
            embi_svg_paint_cached(c, &env, &got, el, box, 0, 0);
            embi_svg_paint(&env, &ref, el, box, 0, 0);
        }
    }
    embi_svg_icache_stats s = stats(c);
    EMB_CHECK(s.misses == 800 && s.stores == 400 && s.entries <= 256 && s.entries > 0);
    EMB_CHECK(embi_dl_equal(&got, &ref));
    embi_svg_icache_clear(c);
    EMB_CHECK(stats(c).entries == 0 && stats(c).bytes == 0);
    embi_dl_free(&got);
    embi_dl_free(&ref);
    embi_svg_icache_free(c);
    ph_free(&h);
}

/* Many large subtrees (a path of many segments, in as many colors): the entries stay within the byte budget, and what is painted
 * still equals a walk. */
EMB_TEST(cache_keeps_its_entries_within_a_byte_budget)
{
    char *dd = SDL_malloc(64 * 1024);
    EMB_REQUIRE(dd != nullptr);
    size_t n = (size_t)SDL_snprintf(dd, 64 * 1024, "<svg id=big width=24 height=24><path d=\"M0 0");
    for (int i = 0; i < 1500 && n < 60 * 1024; i++) {
        n += (size_t)SDL_snprintf(dd + n, 64 * 1024 - n, " Q%d %d %d %d", i % 23, (i * 7) % 19, (i * 3) % 24, (i * 5) % 24);
    }
    SDL_snprintf(dd + n, 64 * 1024 - n, "\" fill=#123 /></svg>");
    ph h = ph_make(dd, "");
    SDL_free(dd);
    embi_svg_icache *c = embi_svg_icache_create();
    embi_svg_env env;
    env_of(&h, &env);
    const embi_element *el = ph_id(&h, "big");
    EMB_REQUIRE(el != nullptr);
    embi_element *path = (embi_element *)el->base.first_child;
    EMB_REQUIRE(path != nullptr);
    char col[16];
    embi_dl got, ref;
    embi_dl_init(&got);
    embi_dl_init(&ref);
    size_t most = 0;
    for (int i = 0; i < 120; i++) {
        const float box[4] = {0, 0, 24, 24};
        SDL_snprintf(col, sizeof col, "#%06x", 0x010203 * (i + 1));
        EMB_REQUIRE(embi_el_set_attribute(path, S("fill"), embi_dstr_from_utf8(h.doc->slab, S(col))) == EMBI_DOM_OK);
        for (int k = 0; k < 3; k++) {
            embi_svg_paint_cached(c, &env, &got, el, box, 0, 0);
            embi_svg_paint(&env, &ref, el, box, 0, 0);
        }
        most = stats(c).bytes > most ? stats(c).bytes : most;
    }
    embi_svg_icache_stats s = stats(c);
    EMB_CHECK(s.stores == 120 && s.hits == 120 && most <= ((size_t)1 << 20) && s.entries > 4 && s.entries < 120);
    EMB_CHECK(embi_dl_equal(&got, &ref));
    embi_dl_free(&got);
    embi_dl_free(&ref);
    embi_svg_icache_free(c);
    ph_free(&h);
}

/* A subtree whose key is new on every paint (its content changes each time) is never kept, and does not push out a subtree
 * that hits. */
EMB_TEST(a_subtree_that_misses_every_time_does_not_churn_the_cache)
{
    ph h = ph_make(k_icons, "");
    embi_svg_icache *c = embi_svg_icache_create();
    embi_svg_env env;
    env_of(&h, &env);
    const embi_element *keep = ph_id(&h, "i2");
    embi_element *el = ph_id(&h, "i1");
    embi_element *path = (embi_element *)el->base.first_child;
    EMB_REQUIRE(keep != nullptr && path != nullptr);
    embi_dl got, ref;
    embi_dl_init(&got);
    embi_dl_init(&ref);
    const float box[4] = {0, 0, 24, 24};
    char d[64];
    for (int i = 0; i < 2000; i++) {
        embi_svg_paint_cached(c, &env, &got, keep, box, 0, 0);
        embi_svg_paint(&env, &ref, keep, box, 0, 0);
        SDL_snprintf(d, sizeof d, "M0 0 L%d 5 L3 9 z", i + 1);
        EMB_REQUIRE(embi_el_set_attribute(path, S("d"), embi_dstr_from_utf8(h.doc->slab, S(d))) == EMBI_DOM_OK);
        embi_svg_paint_cached(c, &env, &got, el, box, 0, 0);
        embi_svg_paint(&env, &ref, el, box, 0, 0);
        if (got.items.len > 4096) {
            EMB_CHECK(embi_dl_equal(&got, &ref));
            embi_dl_reset(&got);
            embi_dl_reset(&ref);
        }
    }
    embi_svg_icache_stats s = stats(c);
    EMB_CHECK(s.stores == 1 && s.entries == 1 && s.hits == 1998 && s.misses == 2002);
    EMB_CHECK(embi_dl_equal(&got, &ref));
    embi_dl_free(&got);
    embi_dl_free(&ref);
    embi_svg_icache_free(c);
    ph_free(&h);
}

/* A marker drawn from another svg: what the subtree made depends on an element outside it, so it is not kept, and a change
 * of the marker shows the next time the subtree is painted. */
EMB_TEST(a_subtree_that_draws_a_marker_from_elsewhere_is_not_kept)
{
    ph h = ph_make("<svg width=0 height=0><defs><marker id=m markerWidth=6 markerHeight=6><rect id=mr width=4 height=4 "
                   "fill=red /></marker></defs></svg><svg id=p width=40 height=40><path d=\"M2 2 L30 30\" stroke=#000 "
                   "marker-end=url(#m) /></svg>",
                   "");
    embi_svg_icache *c = embi_svg_icache_create();
    embi_svg_env env;
    env_of(&h, &env);
    const embi_element *el = ph_id(&h, "p");
    embi_element *mr = ph_id(&h, "mr");
    EMB_REQUIRE(el != nullptr && mr != nullptr);
    embi_dl got, ref;
    embi_dl_init(&got);
    embi_dl_init(&ref);
    const float box[4] = {0, 0, 40, 40};
    embi_svg_paint_cached(c, &env, &got, el, box, 0, 0);
    EMB_CHECK(stats(c).misses == 1 && stats(c).stores == 0);
    EMB_REQUIRE(embi_el_set_attribute(mr, S("width"), embi_dstr_from_utf8(h.doc->slab, S("6"))) == EMBI_DOM_OK);
    embi_dl_reset(&got);
    embi_svg_paint_cached(c, &env, &got, el, box, 0, 0);
    embi_svg_paint(&env, &ref, el, box, 0, 0);
    EMB_CHECK(stats(c).hits == 0 && embi_dl_equal(&got, &ref));
    embi_dl_free(&got);
    embi_dl_free(&ref);
    embi_svg_icache_free(c);
    ph_free(&h);
}

/* The paint cache keeps the svg item cache across builds: a second full build takes the icons from it, and equals a paint
 * made after it. */
EMB_TEST(full_builds_with_kept_svg_items_equal_a_paint)
{
    ph h = ph_make(k_kept, "");
    embi_paint_cache *pc = embi_paint_cache_create();
    embi_paint_cfg cfg = {nullptr, nullptr, 0xFF1A73E8u, 800.0f, 600.0f, 1.0f};
    embi_dl out;
    embi_dl_init(&out);
    for (int i = 0; i < 2; i++) {
        embi_paint_document_incr(pc, &out, h.eng, h.doc, &cfg, false);
        embi_dl fresh;
        embi_dl_init(&fresh);
        embi_paint_document(&fresh, h.eng, h.doc, &cfg);
        EMB_CHECK(fresh.items.len > 0 && embi_dl_equal(&out, &fresh));
        embi_dl_free(&fresh);
    }
    embi_dl_free(&out);
    embi_paint_cache_free(pc);
    ph_free(&h);
}

EMB_TEST_MAIN()
