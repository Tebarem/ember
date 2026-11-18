/*
 * The compositor path without a view or a GPU, on a fake clock: running transform and opacity animations are sampled
 * without a restyle and the display list on screen is updated in place. Every step is compared with a full build; the
 * readers that do not resolve styles (hit testing, geometry) see the live values; the cases that need a restyle (an
 * opacity that crosses 1, a cancelled transition, a removed or hidden element) fall back.
 */
#include "frame_rig.h"

#include "dom/dom.h"
#include <math.h>
#include "embed/doc.h"
#include "layout/layout.h"
#include "paint/paint.h"
#include "style/style.h"

#define FOCUS_RGBA 0xFFE8731Au
#define VW 300.0f
#define VH 200.0f

typedef struct sim {
    rig r;
    embi_dl dl;
    uint32_t len;
    uint32_t patched; /* frames that were updated in place */
} sim;

static embi_animator *anim_of(sim *s)
{
    return embi_doc_animator(s->r.d);
}

static void sim_open(sim *s, const char *html)
{
    memset(s, 0, sizeof *s);
    embi_incr_set_verify(1); /* every in-place update is checked against a full build by the engine itself */
    rig_setup(&s->r);
    embi_doc_set_viewport(s->r.d, VW, VH, 1.0f, false);
    rig_load(&s->r, html);
    rig_ms(16);
    (void)rig_frame(&s->r);
    embi_dl_init(&s->dl);
    (void)embi_doc_paint_ex(s->r.d, &s->dl, VW, VH, FOCUS_RGBA, true, false);
    s->len = s->dl.items.len;
}

static void sim_close(sim *s)
{
    embi_dl_free(&s->dl);
    rig_teardown(&s->r);
    embi_incr_set_verify(0);
}

/* One frame as the view does it: the animator step, the update, then the in-place update of the list when only compositor
 * animations moved, else the cached paint. */
static bool sim_frame(sim *s, uint64_t ms)
{
    embi_doc *d = s->r.d;
    rig_ms(ms);
    embi_doc_frame(d);
    embi_doc_times tm;
    memset(&tm, 0, sizeof tm);
    (void)embi_doc_update(d, &tm);
    bool patched = false;
    if (embi_doc_comp_pending(d)) {
        const float(*rects)[4] = nullptr;
        uint32_t nr = 0;
        double t = 0.0;
        if (embi_doc_paint_anim(d, &s->dl, &s->len, VW, VH, FOCUS_RGBA, &rects, &nr, &t) != 0) {
            embi_doc_updates_done(d);
            patched = true;
            s->patched++;
        } else {
            embi_doc_flush_anim(d);
            (void)embi_doc_update(d, &tm);
        }
    }
    if (!patched) {
        (void)embi_doc_paint_ex(d, &s->dl, VW, VH, FOCUS_RGBA, true, true);
        s->len = s->dl.items.len;
    }
    embi_doc_frame_end(d);
    return patched;
}

static bool equals_full_build(sim *s)
{
    embi_dl fresh;
    embi_dl_init(&fresh);
    (void)embi_doc_paint(s->r.d, &fresh, VW, VH, FOCUS_RGBA);
    embi_dl cur = s->dl;
    cur.items.len = s->len;
    const bool same = embi_dl_equal(&cur, &fresh);
    embi_dl_free(&fresh);
    return same;
}

static bool has_layer(sim *s)
{
    for (uint32_t i = 0; i < s->len; i++) {
        if (s->dl.items.data[i].kind == EMBI_DI_LAYER_BEGIN) {
            return true;
        }
    }
    return false;
}

static uint64_t restyled(sim *s)
{
    embi_style_restyle_stats rs;
    embi_style_restyle_stats_get(embi_doc_style_engine(s->r.d), embi_doc_dom(s->r.d), &rs);
    return rs.total_restyled;
}

static uint64_t layouts(sim *s)
{
    embi_layout_incr_stats li;
    embi_layout_incr_stats_get(embi_doc_layout_engine(s->r.d), embi_doc_dom(s->r.d), &li);
    return li.n_paint + li.n_surgery + li.n_full + li.n_partial;
}

static embi_element *by_id(sim *s, const char *id)
{
    return embi_get_element_by_id(embi_doc_dom(s->r.d), (embi_str){id, (uint32_t)strlen(id)});
}

static double num(sim *s, const char *js)
{
    (void)rig_js(&s->r, js);
    return SDL_atof(s->r.res);
}

static const char *k_page =
    "<style>body{margin:0} .b{position:absolute;left:10px;width:60px;height:30px;background:#36c;"
    "transform:translateX(0);opacity:1;transition:transform 1s linear,opacity 1s linear}"
    "#a{top:10px} #b{top:60px} #c{top:110px} .go .b{transform:translateX(100px);opacity:.5}</style>"
    "<div class=b id=a>a</div><div class=b id=b>b</div><div class=b id=c>c</div>";

static void flip(sim *s, const char *cls)
{
    char js[128];
    SDL_snprintf(js, sizeof js, "document.body.className='%s'; true", cls);
    (void)rig_js(&s->r, js);
}

EMB_TEST(transitions_update_the_list_without_a_restyle_a_layout_or_a_build)
{
    sim s;
    sim_open(&s, k_page);
    flip(&s, "go");
    (void)sim_frame(&s, 16); /* the restyle that starts the transitions */
    (void)sim_frame(&s, 16); /* the opacity leaves 1: a restyle */
    const uint64_t r0 = restyled(&s), l0 = layouts(&s);
    const uint64_t samples0 = embi_animator_comp_samples(anim_of(&s));
    for (int i = 0; i < 10; i++) {
        EMB_CHECK(sim_frame(&s, 50));
        EMB_CHECK(equals_full_build(&s));
    }
    EMB_CHECK_EQ_INT((int)(restyled(&s) - r0), 0);
    EMB_CHECK_EQ_INT((int)(layouts(&s) - l0), 0);
    EMB_CHECK(embi_animator_comp_samples(anim_of(&s)) - samples0 >= 30u);
    EMB_CHECK(has_layer(&s));
    sim_close(&s);
}

EMB_TEST(keyframe_animations_and_web_animations_take_the_path_too)
{
    sim s;
    sim_open(&s, "<style>body{margin:0} #a,#b{position:absolute;left:10px;width:60px;height:30px;background:#c33}"
                 "#a{top:10px;animation:k 2s linear infinite alternate} #b{top:60px}"
                 "@keyframes k{from{transform:translateX(0);opacity:.9}to{transform:translateX(120px) rotate(20deg);opacity:.4}}"
                 "</style><div id=a>a</div><div id=b>b</div>");
    (void)rig_js(&s.r, "window.w = document.getElementById('b').animate([{transform:'translateX(0) scale(1)'},"
                       "{transform:'translateX(150px) scale(1.5)'}], {duration: 3000, iterations: Infinity}); true");
    (void)sim_frame(&s, 16);
    (void)sim_frame(&s, 16);
    const uint64_t r0 = restyled(&s);
    uint32_t in_place = 0;
    for (int i = 0; i < 12; i++) {
        if (sim_frame(&s, 70)) {
            in_place++;
        }
        EMB_CHECK(equals_full_build(&s));
    }
    EMB_CHECK(in_place >= 10);
    EMB_CHECK_EQ_INT((int)(restyled(&s) - r0), 0);
    sim_close(&s);
}

EMB_TEST(an_opacity_that_crosses_one_is_restyled_by_the_animator_and_the_list_follows)
{
    sim s;
    sim_open(&s, "<style>body{margin:0} #a{position:absolute;left:10px;top:10px;width:60px;height:30px;background:#36c;"
                 "opacity:1;transition:opacity 1s linear} .go #a{opacity:.5}</style><div id=a>a</div>");
    EMB_CHECK(!has_layer(&s));
    flip(&s, "go");
    (void)sim_frame(&s, 16);
    (void)sim_frame(&s, 100); /* the sample is below 1: the element had no group, so it is restyled */
    EMB_CHECK(equals_full_build(&s));
    EMB_CHECK(has_layer(&s));
    EMB_CHECK(sim_frame(&s, 100)); /* now it is a group, and the opacity moves in place */
    EMB_CHECK(equals_full_build(&s));
    /* and back: the opacity reaches 1 and the group goes */
    flip(&s, "");
    for (int i = 0; i < 25; i++) {
        (void)sim_frame(&s, 50);
        EMB_CHECK(equals_full_build(&s));
    }
    EMB_CHECK(!has_layer(&s));
    sim_close(&s);
}

/* An opacity that reaches exactly 1 and leaves it again changes the group and the stacking context of the element: the
 * animator restyles it in those frames, it does not sample it. */
EMB_TEST(an_animation_that_touches_opacity_one_is_restyled_at_the_crossing)
{
    sim s;
    sim_open(&s, "<style>body{margin:0} #a{position:absolute;left:10px;top:10px;width:60px;height:30px;background:#36c;"
                 "animation:k 2s linear infinite} @keyframes k{0%{opacity:.4;transform:translateX(0)}"
                 "40%{opacity:1.6;transform:translateX(80px)}60%{opacity:1.6;transform:translateX(100px)}"
                 "100%{opacity:.4;transform:translateX(0)}}</style><div id=a>a</div>");
    (void)sim_frame(&s, 16);
    (void)sim_frame(&s, 16);
    uint32_t marked_frames = 0, in_place = 0;
    for (int i = 0; i < 24; i++) {
        if (sim_frame(&s, 100)) {
            in_place++;
        }
        marked_frames += embi_animator_marked(anim_of(&s)) > 0 ? 1u : 0u;
        EMB_CHECK(equals_full_build(&s));
    }
    EMB_CHECK(in_place >= 15);
    EMB_CHECK(marked_frames >= 2 && marked_frames <= 8); /* the frames around 1 s and 3 s (the group leaves and comes back) */
    sim_close(&s);
}

EMB_TEST(computed_style_gives_the_animated_value_and_geometry_follows_the_live_transform)
{
    sim s;
    sim_open(&s, k_page);
    flip(&s, "go");
    (void)sim_frame(&s, 16);
    for (int i = 0; i < 5; i++) {
        (void)sim_frame(&s, 100);
    }
    EMB_CHECK(embi_animator_stale(anim_of(&s))); /* the style slots still hold the last restyle */
    /* no script has read a style: the hit test and the geometry of the layout engine see the live transform */
    embi_layout_engine *le = embi_doc_layout_engine(s.r.d);
    embi_document *dom = embi_doc_dom(s.r.d);
    embi_element *a = by_id(&s, "a");
    EMB_REQUIRE(a != nullptr);
    EMB_CHECK(embi_layout_hit_test(le, dom, 100.0f, 20.0f) == a); /* the box is at about 10 + 52 .. 122 */
    EMB_CHECK(embi_layout_hit_test(le, dom, 15.0f, 20.0f) != a);
    embi_rectf bx;
    EMB_REQUIRE(embi_layout_border_box_xf(le, a, &bx));
    EMB_CHECK(bx.x > 55.0f && bx.x < 70.0f);
    EMB_CHECK(embi_animator_stale(anim_of(&s)));
    /* the script read: the same value, from the style */
    const double tx = num(&s, "var m = getComputedStyle(document.getElementById('a')).transform;"
                              "parseFloat(m.replace('translateX(', ''))");
    EMB_CHECK(tx > 45.0 && tx < 60.0);
    EMB_CHECK(fabs((double)bx.x - 10.0 - tx) < 0.01);
    const double op = num(&s, "parseFloat(getComputedStyle(document.getElementById('a')).opacity)");
    EMB_CHECK(op > 0.7 && op < 0.8);
    const double left = num(&s, "document.getElementById('a').getBoundingClientRect().left");
    EMB_CHECK(fabs(left - 10.0 - tx) < 0.01);
    sim_close(&s);
}

EMB_TEST(transitionend_still_fires_and_the_end_state_is_right)
{
    sim s;
    sim_open(&s, k_page);
    (void)rig_js(&s.r, "window.ev = []; document.addEventListener('transitionend', function (e) { ev.push(e.propertyName); }); true");
    flip(&s, "go");
    for (int i = 0; i < 30; i++) {
        (void)sim_frame(&s, 50);
        EMB_CHECK(equals_full_build(&s));
    }
    EMB_CHECK(s.patched > 10);
    (void)rig_js(&s.r, "ev.sort().join(',')");
    EMB_CHECK_EQ_STR(s.r.res, "opacity,opacity,opacity,transform,transform,transform");
    EMB_CHECK_EQ_STR((rig_js(&s.r, "var cs = getComputedStyle(document.getElementById('a')); cs.opacity + ' ' + cs.transform"), s.r.res),
                     "0.5 translateX(100px)");
    sim_close(&s);
}

EMB_TEST(cancelling_a_transition_midway_restyles_and_the_list_follows)
{
    sim s;
    sim_open(&s, k_page);
    flip(&s, "go");
    (void)sim_frame(&s, 16);
    for (int i = 0; i < 6; i++) {
        (void)sim_frame(&s, 50);
    }
    EMB_CHECK(embi_animator_comp_pending(anim_of(&s)) || s.patched > 0);
    flip(&s, ""); /* the property changes again: the transitions reverse */
    for (int i = 0; i < 30; i++) {
        (void)sim_frame(&s, 50);
        EMB_CHECK(equals_full_build(&s));
    }
    EMB_CHECK_EQ_STR((rig_js(&s.r, "var cs = getComputedStyle(document.getElementById('a')); cs.opacity + ' ' + cs.transform"), s.r.res),
                     "1 translateX(0px)");
    /* a style change of the animated property itself, with no transition any more */
    (void)rig_js(&s.r, "document.getElementById('b').style.transition = 'none'; document.getElementById('b').style.transform = "
                       "'translateX(77px)'; true");
    (void)sim_frame(&s, 16);
    EMB_CHECK(equals_full_build(&s));
    sim_close(&s);
}

EMB_TEST(removing_an_element_midway_leaves_nothing_stale)
{
    sim s;
    sim_open(&s, k_page);
    (void)rig_js(&s.r, "window.w = document.getElementById('c').animate([{transform:'translateX(0)'},{transform:'translateX(90px)'}],"
                       "{duration: 4000}); true");
    flip(&s, "go");
    (void)sim_frame(&s, 16);
    (void)sim_frame(&s, 16);
    for (int i = 0; i < 4; i++) {
        (void)sim_frame(&s, 50);
    }
    EMB_CHECK(s.patched > 0);
    (void)rig_js(&s.r, "document.getElementById('c').remove(); document.getElementById('a').remove(); true");
    (void)sim_frame(&s, 16);
    for (int i = 0; i < 6; i++) {
        (void)sim_frame(&s, 50);
        EMB_CHECK(equals_full_build(&s));
    }
    /* b still moves in place; the removed elements are not held for a flush */
    const uint32_t before = s.patched;
    for (int i = 0; i < 4; i++) {
        EMB_CHECK(sim_frame(&s, 50));
    }
    EMB_CHECK_EQ_INT((int)(s.patched - before), 4);
    (void)rig_js(&s.r, "document.getElementById('b').remove(); true");
    for (int i = 0; i < 3; i++) {
        (void)sim_frame(&s, 50);
    }
    EMB_CHECK(!embi_animator_stale(anim_of(&s)));
    EMB_CHECK(!embi_animator_comp_pending(anim_of(&s)));
    sim_close(&s);
}

EMB_TEST(display_none_midway_drops_the_element_and_the_list_follows)
{
    sim s;
    sim_open(&s, k_page);
    flip(&s, "go");
    (void)sim_frame(&s, 16);
    for (int i = 0; i < 6; i++) {
        (void)sim_frame(&s, 50);
        EMB_CHECK(equals_full_build(&s));
    }
    (void)rig_js(&s.r, "document.getElementById('a').style.display = 'none'; true");
    for (int i = 0; i < 4; i++) {
        (void)sim_frame(&s, 50);
        EMB_CHECK(equals_full_build(&s));
    }
    embi_layout_engine *le = embi_doc_layout_engine(s.r.d);
    EMB_CHECK(embi_layout_hit_test(le, embi_doc_dom(s.r.d), 100.0f, 20.0f) != by_id(&s, "a"));
    (void)rig_js(&s.r, "document.getElementById('a').style.display = ''; true");
    for (int i = 0; i < 4; i++) {
        (void)sim_frame(&s, 50);
        EMB_CHECK(equals_full_build(&s));
    }
    sim_close(&s);
}

EMB_TEST(a_nested_animated_element_under_an_animated_parent_stays_right)
{
    sim s;
    sim_open(&s, "<style>body{margin:0} #p{position:absolute;left:10px;top:10px;width:120px;height:80px;background:#ddd;"
                 "transform:translate(0,0);transition:transform 2s linear}"
                 " #k{position:absolute;left:10px;top:10px;width:40px;height:20px;background:#36c;opacity:1;"
                 "transform:translateX(0);transition:transform 2s linear,opacity 2s linear}"
                 " .go #p{transform:translate(40px,10px) rotate(10deg)} .go #k{transform:translateX(30px);opacity:.4}</style>"
                 "<div id=p><div id=k>k</div></div>");
    flip(&s, "go");
    (void)sim_frame(&s, 16);
    (void)sim_frame(&s, 16);
    const uint64_t r0 = restyled(&s);
    for (int i = 0; i < 12; i++) {
        EMB_CHECK(sim_frame(&s, 60));
        EMB_CHECK(equals_full_build(&s));
    }
    EMB_CHECK_EQ_INT((int)(restyled(&s) - r0), 0);
    /* the child is hit where both transforms put it */
    embi_layout_engine *le = embi_doc_layout_engine(s.r.d);
    embi_document *dom = embi_doc_dom(s.r.d);
    bool found = false;
    for (float x = 0.0f; x < 200.0f && !found; x += 2.0f) {
        for (float y = 0.0f; y < 120.0f && !found; y += 2.0f) {
            found = embi_layout_hit_test(le, dom, x, y) == by_id(&s, "k");
        }
    }
    EMB_CHECK(found);
    sim_close(&s);
}

EMB_TEST_MAIN()
