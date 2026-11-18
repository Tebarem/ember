/*
 * Paint-only animations without a restyle, on a fake clock and without a view: running transitions and animations of colors
 * (color, background-color, the border and outline colors) are sampled by the animator and given to the element's style slot as
 * an overlay, with no cascade; the layout sees a paint-only change and the painter repaints the element's own records in
 * place. Every step is compared with a full build (and the engine's own verification is on): the list, the computed styles
 * the script reads, the events, the end of the transition. The cases the shortcut cannot take (an inherited color with element
 * children, a child that takes a property from its parent with `inherit`, a child that came during the animation) restyle.
 */
#include "frame_rig.h"

#include "dom/dom.h"
#include "embed/doc.h"
#include "layout/layout.h"
#include "paint/paint.h"
#include "style/style.h"

#include <math.h>

#define FOCUS_RGBA 0xFFE8731Au
#define VW 300.0f
#define VH 200.0f

typedef struct sim {
    rig r;
    embi_dl dl;
    uint32_t len;
    uint32_t anim_patches;  /* frames the compositor update repainted in place (with the elements whose paint changed) */
    uint32_t plain_patches; /* frames the dirty elements were repainted in place */
    uint32_t rebuilds;      /* frames that built or rebuilt contexts */
    uint32_t base_fail;     /* the engine's verification failures before the test */
} sim;

static embi_animator *anim_of(sim *s)
{
    return embi_doc_animator(s->r.d);
}

static void sim_open(sim *s, const char *html)
{
    memset(s, 0, sizeof *s);
    s->base_fail = embi_incr_verify_failures();
    embi_incr_set_verify(1); /* every in-place update and every restyle is checked against a full computation by the engine */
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
    EMB_CHECK_EQ_INT((int)(embi_incr_verify_failures() - s->base_fail), 0);
    embi_dl_free(&s->dl);
    rig_teardown(&s->r);
    embi_incr_set_verify(0);
}

/* One frame as the view does it: the animator step, the update, then the repaint in place where it can be done, else the
 * cached incremental paint. */
static void sim_frame(sim *s, uint64_t ms)
{
    embi_doc *d = s->r.d;
    rig_ms(ms);
    embi_doc_frame(d);
    embi_doc_times tm;
    memset(&tm, 0, sizeof tm);
    const bool laid = embi_doc_update(d, &tm);
    bool pending = embi_doc_take_paint_pending(d);
    bool done = false;
    if (!laid && embi_doc_comp_pending(d)) {
        const float(*rects)[4] = nullptr;
        uint32_t nr = 0;
        double t = 0.0;
        if (embi_doc_paint_anim(d, &s->dl, &s->len, VW, VH, FOCUS_RGBA, &rects, &nr, &t) != 0) {
            embi_doc_updates_done(d);
            s->anim_patches++;
            done = true;
        } else {
            embi_doc_flush_anim(d);
            (void)embi_doc_update(d, &tm);
            pending = embi_doc_take_paint_pending(d) || pending;
        }
    } else if (!laid && pending) {
        const float(*rects)[4] = nullptr;
        uint32_t nr = 0;
        double t = 0.0;
        if (embi_doc_paint_patch(d, &s->dl, &s->len, VW, VH, FOCUS_RGBA, &rects, &nr, &t) != 0) {
            s->plain_patches++;
            done = true;
        }
    }
    if (!done && (laid || pending || embi_doc_comp_pending(d))) {
        (void)embi_doc_paint_ex(d, &s->dl, VW, VH, FOCUS_RGBA, true, !laid);
        s->len = s->dl.items.len;
        s->rebuilds++;
    }
    embi_doc_frame_end(d);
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

static uint64_t restyled(sim *s)
{
    embi_style_restyle_stats rs;
    embi_style_restyle_stats_get(embi_doc_style_engine(s->r.d), embi_doc_dom(s->r.d), &rs);
    return rs.total_restyled;
}

static void flip(sim *s, const char *cls)
{
    char js[128];
    SDL_snprintf(js, sizeof js, "document.body.className='%s'; true", cls);
    (void)rig_js(&s->r, js);
}

/* The three channels of the computed color of element id's property prop, from its rgb() text. */
static bool rgb_of(sim *s, const char *id, const char *prop, double c[3])
{
    char js[256];
    SDL_snprintf(js, sizeof js, "getComputedStyle(document.getElementById('%s')).%s", id, prop);
    (void)rig_js(&s->r, js);
    const char *p = SDL_strchr(s->r.res, '(');
    if (p == nullptr) {
        return false;
    }
    char *end = nullptr;
    for (int i = 0; i < 3; i++) {
        c[i] = SDL_strtod(p + 1, &end);
        p = end;
    }
    return true;
}

static const char *k_bg =
    "<style>body{margin:0} .b{position:absolute;left:10px;width:60px;height:30px;background:rgb(0,0,0);"
    "transition:background-color 1s linear} #a{top:10px} #b{top:60px;background:rgb(0,0,200)}"
    ".go #a{background:rgb(200,100,0)}</style><div class=b id=a>a</div><div class=b id=b>b</div>";

EMB_TEST(a_background_transition_updates_the_list_without_a_restyle)
{
    sim s;
    sim_open(&s, k_bg);
    flip(&s, "go");
    sim_frame(&s, 16); /* the restyle that starts the transition */
    sim_frame(&s, 16);
    const uint64_t r0 = restyled(&s);
    const uint64_t samples0 = embi_animator_comp_samples(anim_of(&s));
    for (int i = 0; i < 12; i++) {
        sim_frame(&s, 50);
        EMB_CHECK(equals_full_build(&s));
    }
    EMB_CHECK_EQ_INT((int)(restyled(&s) - r0), 0);
    EMB_CHECK(embi_animator_comp_samples(anim_of(&s)) - samples0 >= 12u);
    EMB_CHECK(s.plain_patches >= 10);
    /* the computed color the script reads is the animated one: the transition is a third of a second from its start */
    double c[3];
    EMB_REQUIRE(rgb_of(&s, "a", "backgroundColor", c));
    EMB_CHECK(c[0] > 100.0 && c[0] < 160.0);
    EMB_CHECK(fabs(c[1] - c[0] / 2.0) < 2.0);
    EMB_CHECK_EQ_INT((int)c[2], 0);
    sim_close(&s);
}

EMB_TEST(the_end_installs_the_base_style_fires_the_events_and_leaves_the_list_right)
{
    sim s;
    sim_open(&s, k_bg);
    (void)rig_js(&s.r, "window.ev = []; ['transitionrun','transitionstart','transitionend'].forEach(function (t) {"
                       "document.addEventListener(t, function (e) { ev.push(t.slice(10) + ':' + e.propertyName + ':' + "
                       "e.elapsedTime); }); }); true");
    flip(&s, "go");
    sim_frame(&s, 16);
    sim_frame(&s, 16);
    const uint64_t r0 = restyled(&s);
    uint32_t frames = 0;
    while (embi_animator_wants_frame(anim_of(&s)) && frames < 40) {
        sim_frame(&s, 50);
        EMB_CHECK(equals_full_build(&s));
        frames++;
    }
    EMB_CHECK(frames >= 15 && frames < 40);
    EMB_CHECK_EQ_INT((int)(restyled(&s) - r0), 0); /* neither the events nor the end restyle */
    (void)rig_js(&s.r, "ev.join(' ')");
    EMB_CHECK_EQ_STR(s.r.res, "run:background-color:0 start:background-color:0 end:background-color:1");
    double c[3];
    EMB_REQUIRE(rgb_of(&s, "a", "backgroundColor", c));
    EMB_CHECK_EQ_INT((int)c[0], 200);
    EMB_CHECK_EQ_INT((int)c[1], 100);
    EMB_CHECK_EQ_INT((int)c[2], 0);
    /* the slot is the base style again: a later paint-only change is an ordinary one */
    (void)rig_js(&s.r, "document.getElementById('b').style.transition = 'none'; document.getElementById('b').style.background = "
                       "'rgb(5,6,7)'; true");
    sim_frame(&s, 16);
    EMB_CHECK(equals_full_build(&s));
    sim_close(&s);
}

EMB_TEST(the_color_of_a_text_leaf_repaints_its_text_alone)
{
    sim s;
    sim_open(&s, "<style>body{margin:0;font:16px sans-serif} .t{position:absolute;left:10px;color:rgb(10,20,30);"
                 "transition:color 1s linear} #a{top:10px} #b{top:50px} .go .t{color:rgb(210,120,30)}</style>"
                 "<div class=t id=a>animated</div><div class=t id=b>other</div>");
    flip(&s, "go");
    sim_frame(&s, 16);
    sim_frame(&s, 16);
    const uint64_t r0 = restyled(&s);
    for (int i = 0; i < 12; i++) {
        sim_frame(&s, 50);
        EMB_CHECK(equals_full_build(&s));
        uint32_t items = 0;
        if (s.plain_patches > 0) {
            EMB_CHECK(embi_doc_last_paint_patch(s.r.d, &items));
            EMB_CHECK(items <= 4); /* the text of the two leaves, not a context */
        }
    }
    EMB_CHECK_EQ_INT((int)(restyled(&s) - r0), 0);
    EMB_CHECK(s.plain_patches >= 10);
    double c[3];
    EMB_REQUIRE(rgb_of(&s, "a", "color", c));
    EMB_CHECK(c[0] > 100.0 && c[0] < 160.0);
    sim_close(&s);
}

/* An inherited color is read by the children: with an element child the element is restyled (its children with it), and the
 * child's computed color follows the parent's at every frame. */
EMB_TEST(an_inherited_color_with_an_element_child_is_restyled_and_the_child_follows)
{
    sim s;
    sim_open(&s, "<style>body{margin:0;font:16px sans-serif} #a{position:absolute;left:10px;top:10px;color:rgb(0,0,0);"
                 "transition:color 1s linear} .go #a{color:rgb(200,100,0)}</style><div id=a>text <b id=k>child</b></div>");
    flip(&s, "go");
    sim_frame(&s, 16);
    sim_frame(&s, 16);
    const uint64_t r0 = restyled(&s);
    for (int i = 0; i < 10; i++) {
        sim_frame(&s, 50);
        EMB_CHECK(equals_full_build(&s));
        double pc[3], kc[3];
        EMB_REQUIRE(rgb_of(&s, "a", "color", pc));
        EMB_REQUIRE(rgb_of(&s, "k", "color", kc));
        EMB_CHECK(fabs(pc[0] - kc[0]) < 0.5);
        EMB_CHECK(fabs(pc[1] - kc[1]) < 0.5);
    }
    EMB_CHECK(restyled(&s) - r0 >= 10u);
    sim_close(&s);
}

/* The same page with the child's own color: the child inherits nothing, but the shortcut still waits for a restyle that says so
 * (an element child is enough). */
EMB_TEST(a_child_that_takes_the_background_with_inherit_follows_its_parent)
{
    sim s;
    sim_open(&s, "<style>body{margin:0} #a{position:absolute;left:10px;top:10px;width:80px;height:40px;"
                 "background:rgb(0,0,0);transition:background-color 1s linear} #k{width:30px;height:20px;background:inherit}"
                 ".go #a{background:rgb(200,100,0)}</style><div id=a><div id=k></div></div>");
    flip(&s, "go");
    sim_frame(&s, 16);
    sim_frame(&s, 16);
    for (int i = 0; i < 10; i++) {
        sim_frame(&s, 50);
        EMB_CHECK(equals_full_build(&s));
        double pc[3], kc[3];
        EMB_REQUIRE(rgb_of(&s, "a", "backgroundColor", pc));
        EMB_REQUIRE(rgb_of(&s, "k", "backgroundColor", kc));
        EMB_CHECK(fabs(pc[0] - kc[0]) < 0.5);
        EMB_CHECK(fabs(pc[1] - kc[1]) < 0.5);
    }
    sim_close(&s);
}

/* A parent whose children take nothing from it needs no restyle of them: the background of a box with children animates
 * through the slot alone. */
EMB_TEST(a_background_of_an_element_with_children_is_not_restyled)
{
    sim s;
    sim_open(&s, "<style>body{margin:0} #a{position:absolute;left:10px;top:10px;width:120px;height:60px;"
                 "background:rgb(0,0,0);transition:background-color 1s linear} #k{margin:5px;height:20px;background:#36c}"
                 ".go #a{background:rgb(200,100,0)}</style><div id=a><div id=k>x</div><p id=p>y</p></div>");
    flip(&s, "go");
    sim_frame(&s, 16);
    sim_frame(&s, 16);
    const uint64_t r0 = restyled(&s);
    for (int i = 0; i < 10; i++) {
        sim_frame(&s, 50);
        EMB_CHECK(equals_full_build(&s));
    }
    EMB_CHECK_EQ_INT((int)(restyled(&s) - r0), 0);
    EMB_CHECK(s.plain_patches >= 8);
    sim_close(&s);
}

/* The element also moves and fades: every frame equals a full build, whichever path carries it. */
EMB_TEST(an_element_that_moves_fades_and_changes_color_stays_exact)
{
    sim s;
    sim_open(&s, "<style>body{margin:0} #a{position:absolute;left:10px;top:10px;width:60px;height:30px;background:rgb(0,0,0);"
                 "opacity:1;transform:translateX(0);transition:background-color 1s linear,transform 1s linear,opacity 1s linear}"
                 ".go #a{background:rgb(200,100,0);transform:translateX(100px);opacity:.5}"
                 "#b{position:absolute;left:10px;top:60px;width:60px;height:30px;background:#36c;transform:translateX(0);"
                 "transition:transform 1s linear} .go #b{transform:translateX(100px)}</style><div id=a>a</div><div id=b>b</div>");
    flip(&s, "go");
    sim_frame(&s, 16);
    sim_frame(&s, 16);
    for (int i = 0; i < 24; i++) {
        sim_frame(&s, 50);
        EMB_CHECK(equals_full_build(&s));
    }
    EMB_CHECK_EQ_STR((rig_js(&s.r, "var cs = getComputedStyle(document.getElementById('a')); cs.opacity + ' ' + cs.transform + ' ' + "
                                   "cs.backgroundColor"),
                      s.r.res),
                     "0.5 translateX(100px) rgb(200, 100, 0)");
    sim_close(&s);
}

EMB_TEST(an_element_in_an_opacity_group_repaints_its_color_in_place)
{
    sim s;
    sim_open(&s, "<style>body{margin:0} #a{position:absolute;left:10px;top:10px;width:60px;height:30px;background:rgb(0,0,0);"
                 "opacity:.5;border:4px solid rgb(0,0,0);transition:background-color 1s linear,border-color 1s linear}"
                 ".go #a{background:rgb(200,100,0);border-color:rgb(0,200,100)}</style><div id=a>a</div>");
    flip(&s, "go");
    sim_frame(&s, 16);
    sim_frame(&s, 16);
    const uint64_t r0 = restyled(&s);
    for (int i = 0; i < 12; i++) {
        sim_frame(&s, 50);
        EMB_CHECK(equals_full_build(&s));
    }
    EMB_CHECK_EQ_INT((int)(restyled(&s) - r0), 0);
    EMB_CHECK(s.plain_patches >= 10);
    sim_close(&s);
}

EMB_TEST(border_outline_and_keyframe_colors_take_the_path_too)
{
    sim s;
    sim_open(&s, "<style>body{margin:0} #a{position:absolute;left:10px;top:10px;width:60px;height:30px;border:3px solid #c33;"
                 "animation:k 2s linear infinite alternate} #b{position:absolute;left:10px;top:70px;width:60px;height:30px;"
                 "outline:3px solid #36c;transition:outline-color 1s linear} .go #b{outline-color:#3c3}"
                 "@keyframes k{from{border-color:rgb(200,0,0);background-color:rgb(250,250,0)}"
                 "to{border-color:rgb(0,0,200);background-color:rgb(0,250,250)}}</style><div id=a>a</div><div id=b>b</div>");
    flip(&s, "go");
    sim_frame(&s, 16);
    sim_frame(&s, 16);
    const uint64_t r0 = restyled(&s);
    for (int i = 0; i < 14; i++) {
        sim_frame(&s, 70);
        EMB_CHECK(equals_full_build(&s));
    }
    EMB_CHECK_EQ_INT((int)(restyled(&s) - r0), 0);
    EMB_CHECK(s.plain_patches >= 12);
    sim_close(&s);
}

EMB_TEST(reversing_a_transition_midway_and_removing_the_element_leave_the_list_right)
{
    sim s;
    sim_open(&s, k_bg);
    flip(&s, "go");
    sim_frame(&s, 16);
    for (int i = 0; i < 6; i++) {
        sim_frame(&s, 50);
    }
    flip(&s, ""); /* the property changes again: the transition reverses */
    for (int i = 0; i < 30; i++) {
        sim_frame(&s, 50);
        EMB_CHECK(equals_full_build(&s));
    }
    double c[3];
    EMB_REQUIRE(rgb_of(&s, "a", "backgroundColor", c));
    EMB_CHECK_EQ_INT((int)c[0], 0);
    flip(&s, "go");
    for (int i = 0; i < 4; i++) {
        sim_frame(&s, 50);
    }
    (void)rig_js(&s.r, "document.getElementById('a').remove(); true");
    for (int i = 0; i < 4; i++) {
        sim_frame(&s, 50);
        EMB_CHECK(equals_full_build(&s));
    }
    sim_close(&s);
}

/* An element that comes into a text leaf while its color moves inherits the animated color: the leaf is restyled from then on. */
EMB_TEST(a_child_added_during_a_color_transition_gets_the_animated_color)
{
    sim s;
    sim_open(&s, "<style>body{margin:0;font:16px sans-serif} #a{position:absolute;left:10px;top:10px;color:rgb(0,0,0);"
                 "transition:color 1s linear} .go #a{color:rgb(200,100,0)}</style><div id=a>text</div>");
    flip(&s, "go");
    sim_frame(&s, 16);
    for (int i = 0; i < 4; i++) {
        sim_frame(&s, 50);
    }
    (void)rig_js(&s.r, "var k = document.createElement('b'); k.id = 'k'; k.textContent = 'new'; "
                       "document.getElementById('a').appendChild(k); true");
    for (int i = 0; i < 8; i++) {
        sim_frame(&s, 50);
        EMB_CHECK(equals_full_build(&s));
        double pc[3], kc[3];
        EMB_REQUIRE(rgb_of(&s, "a", "color", pc));
        EMB_REQUIRE(rgb_of(&s, "k", "color", kc));
        EMB_CHECK(fabs(pc[0] - kc[0]) < 0.5);
        EMB_CHECK(fabs(pc[1] - kc[1]) < 0.5);
    }
    sim_close(&s);
}

EMB_TEST(a_script_that_reads_the_style_mid_transition_gets_the_animated_value_and_changes_nothing)
{
    sim s;
    sim_open(&s, k_bg);
    flip(&s, "go");
    sim_frame(&s, 16);
    sim_frame(&s, 16);
    for (int i = 0; i < 6; i++) {
        sim_frame(&s, 50);
        double c[3];
        EMB_REQUIRE(rgb_of(&s, "a", "backgroundColor", c));
        EMB_CHECK(c[0] > 0.0 && c[0] < 200.0);
        EMB_CHECK(equals_full_build(&s));
    }
    sim_close(&s);
}

/* The computed color of the pseudo-element of an element, from its rgb() text. */
static bool pseudo_rgb(sim *s, const char *id, const char *pe, double c[3])
{
    char js[256];
    SDL_snprintf(js, sizeof js, "getComputedStyle(document.getElementById('%s'), '%s').color", id, pe);
    (void)rig_js(&s->r, js);
    const char *p = SDL_strchr(s->r.res, '(');
    if (p == nullptr) {
        return false;
    }
    char *end = nullptr;
    for (int i = 0; i < 3; i++) {
        c[i] = SDL_strtod(p + 1, &end);
        p = end;
    }
    return true;
}

static void check_pseudo_follows(const char *pe, const char *rule)
{
    sim s;
    char html[512];
    SDL_snprintf(html, sizeof html,
                 "<style>body{margin:0;font:16px sans-serif} #a{position:absolute;left:10px;top:10px;width:200px;"
                 "color:rgb(0,0,0);transition:color 1s linear} .go #a{color:rgb(200,100,0)} %s</style>"
                 "<p id=a>some text that is long enough to have a first line</p>",
                 rule);
    sim_open(&s, html);
    flip(&s, "go");
    sim_frame(&s, 16);
    sim_frame(&s, 16);
    for (int i = 0; i < 8; i++) {
        sim_frame(&s, 50);
        EMB_CHECK(equals_full_build(&s));
        double pc[3], fc[3];
        EMB_REQUIRE(rgb_of(&s, "a", "color", pc));
        EMB_REQUIRE(pseudo_rgb(&s, "a", pe, fc));
        EMB_CHECK(fabs(pc[0] - fc[0]) < 0.5);
        EMB_CHECK(fabs(pc[1] - fc[1]) < 0.5);
    }
    sim_close(&s);
}

EMB_TEST(a_first_line_follows_a_color_transition_of_its_element)
{
    check_pseudo_follows("::first-line", "#a::first-line{font-weight:bold}");
}

EMB_TEST(a_first_letter_follows_a_color_transition_of_its_element)
{
    check_pseudo_follows("::first-letter", "#a::first-letter{font-size:2em}");
}

/* The style of a pseudo-element no restyle generates is computed when asked for and kept. The overlay of the animated element
 * takes it away, so that the next ask takes the sampled color of the element and not the one it saw before. */
EMB_TEST(a_selection_asked_for_mid_transition_follows_the_color)
{
    static const char *const page =
        "<style>body{margin:0} #a{position:absolute;left:10px;top:10px;width:60px;height:30px;color:rgb(0,0,0);"
        "transition:color 1s linear} .go #a{color:rgb(200,100,0)} #a::selection{background-color:rgb(1,2,3)} #a::placeholder{background-color:rgb(1,2,3)}</style><p id=a>a</p>";
    static const embi_sel_pseudo lazy[] = {EMBI_PE_SELECTION, EMBI_PE_PLACEHOLDER};
    for (unsigned k = 0; k < sizeof lazy / sizeof lazy[0]; k++) {
        sim s;
        sim_open(&s, page);
        embi_style_engine *se = embi_doc_style_engine(s.r.d);
        embi_element *a = embi_get_element_by_id(embi_doc_dom(s.r.d), (embi_str){"a", 1});
        EMB_REQUIRE(a != nullptr);
        flip(&s, "go");
        sim_frame(&s, 16);
        sim_frame(&s, 16);
        const uint64_t r0 = restyled(&s);
        for (int i = 0; i < 8; i++) {
            sim_frame(&s, 50);
            const embi_style *ps = embi_style_get(se, a, lazy[k]);
            EMB_REQUIRE(ps != nullptr);
            const embi_value *pc = embi_style_value(ps, EMBI_PROP_color);
            const embi_value *ec = embi_style_value(a->style, EMBI_PROP_color);
            EMB_REQUIRE(pc != nullptr && ec != nullptr);
            EMB_CHECK(embi_value_identical(pc, ec));
        }
        EMB_CHECK_EQ_INT((int)(restyled(&s) - r0), 0); /* and the path is still the one without a restyle */
        sim_close(&s);
    }
}

EMB_TEST(a_child_inserted_in_the_middle_during_a_background_transition_is_restyled)
{
    sim s;
    sim_open(&s, "<style>body{margin:0} #a{position:absolute;left:10px;top:10px;width:100px;height:60px;background:rgb(0,0,0);"
                 "transition:background-color 1s linear} .go #a{background:rgb(200,100,0)} .inh{background:inherit}</style>"
                 "<div id=a><i id=i1>x</i><i id=i2>y</i></div>");
    flip(&s, "go");
    sim_frame(&s, 16);
    sim_frame(&s, 16);
    for (int i = 0; i < 3; i++) {
        sim_frame(&s, 50);
    }
    (void)rig_js(&s.r, "var k = document.createElement('b'); k.id = 'k'; k.className = 'inh'; k.textContent = 'new'; "
                       "var a = document.getElementById('a'); a.insertBefore(k, document.getElementById('i2')); true");
    for (int i = 0; i < 8; i++) {
        sim_frame(&s, 50);
        EMB_CHECK(equals_full_build(&s));
        double pc[3], kc[3];
        EMB_REQUIRE(rgb_of(&s, "a", "backgroundColor", pc));
        EMB_REQUIRE(rgb_of(&s, "k", "backgroundColor", kc));
        EMB_CHECK(fabs(pc[0] - kc[0]) < 0.5);
        EMB_CHECK(fabs(pc[1] - kc[1]) < 0.5);
    }
    sim_close(&s);
}

EMB_TEST(a_child_that_switches_to_inherit_mid_transition_follows_its_parent)
{
    sim s;
    sim_open(&s, "<style>body{margin:0} #a{position:absolute;left:10px;top:10px;width:100px;height:60px;background:rgb(0,0,0);"
                 "transition:background-color 1s linear} .go #a{background:rgb(200,100,0)} .inh{background:inherit}</style>"
                 "<div id=a><i id=k>x</i></div>");
    flip(&s, "go");
    sim_frame(&s, 16);
    sim_frame(&s, 16);
    for (int i = 0; i < 3; i++) {
        sim_frame(&s, 50);
    }
    (void)rig_js(&s.r, "document.getElementById('k').className = 'inh'; true");
    for (int i = 0; i < 8; i++) {
        sim_frame(&s, 50);
        EMB_CHECK(equals_full_build(&s));
        double pc[3], kc[3];
        EMB_REQUIRE(rgb_of(&s, "a", "backgroundColor", pc));
        EMB_REQUIRE(rgb_of(&s, "k", "backgroundColor", kc));
        EMB_CHECK(fabs(pc[0] - kc[0]) < 0.5);
        EMB_CHECK(fabs(pc[1] - kc[1]) < 0.5);
    }
    sim_close(&s);
}

EMB_TEST(the_opacity_group_ends_with_the_opacity_transition_not_the_color_one)
{
    sim s;
    sim_open(&s, "<style>body{margin:0} #a{position:absolute;left:10px;top:10px;width:60px;height:30px;background:rgb(0,0,0);"
                 "opacity:.5;transition:opacity .2s linear,background-color 1s linear}"
                 ".go #a{opacity:1;background:rgb(200,100,0)}</style><div id=a>a</div>");
    flip(&s, "go");
    sim_frame(&s, 16);
    sim_frame(&s, 16);
    sim_frame(&s, 50);
    const embi_element *a = embi_get_element_by_id(embi_doc_dom(s.r.d), (embi_str){"a", 1});
    EMB_REQUIRE(a != nullptr && a->style != nullptr);
    EMB_CHECK(embi_style_opacity_anim(a->style));
    for (int i = 0; i < 6; i++) {
        sim_frame(&s, 100);
    }
    EMB_CHECK(!embi_style_opacity_anim(a->style));
    EMB_CHECK(equals_full_build(&s));
    sim_close(&s);
}

EMB_TEST(a_border_of_currentcolor_follows_the_color_animation)
{
    sim s;
    sim_open(&s, "<style>body{margin:0} #a{position:absolute;left:10px;top:10px;width:60px;height:30px;color:rgb(0,0,0);"
                 "border:4px solid currentColor;transition:color 1s linear} .go #a{color:rgb(200,100,0)}</style><div id=a>a</div>");
    flip(&s, "go");
    sim_frame(&s, 16);
    sim_frame(&s, 16);
    const uint64_t r0 = restyled(&s);
    for (int i = 0; i < 8; i++) {
        sim_frame(&s, 50);
        EMB_CHECK(equals_full_build(&s));
    }
    EMB_CHECK_EQ_INT((int)(restyled(&s) - r0), 0);
    sim_close(&s);
}

EMB_TEST(a_color_animation_on_a_transformed_stacking_context_root_is_exact)
{
    sim s;
    sim_open(&s, "<style>body{margin:0} #a{position:absolute;left:10px;top:10px;width:60px;height:30px;background:rgb(0,0,0);"
                 "transform:rotate(5deg);transition:background-color 1s linear}"
                 "#b{position:absolute;left:10px;top:70px;width:60px;height:30px;color:rgb(0,0,0);z-index:1;"
                 "transition:color 1s linear} .go #a{background:rgb(200,100,0)} .go #b{color:rgb(0,100,200)}</style>"
                 "<div id=a>a</div><div id=b>b</div>");
    flip(&s, "go");
    sim_frame(&s, 16);
    sim_frame(&s, 16);
    for (int i = 0; i < 10; i++) {
        sim_frame(&s, 50);
        EMB_CHECK(equals_full_build(&s));
    }
    sim_close(&s);
}

EMB_TEST_MAIN()
