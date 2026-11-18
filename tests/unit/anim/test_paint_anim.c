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

/* The number a script expression gives. */
static double num_of(sim *s, const char *js)
{
    (void)rig_js(&s->r, js);
    return SDL_strtod(s->r.res, nullptr);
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

/* The rows of a to-do list: each fades, slides and changes its background in one transition, and holds a round check box that
 * gets a gradient (a rounded background makes clip entries of its own) and a translucent glyph (a group of one item that
 * folds into it). */
static const char *k_rows =
    "<style>body{margin:0;font:14px sans-serif} ul{margin:0;padding:0;list-style:none}"
    "li{position:relative;height:30px;transition:opacity 300ms linear,transform 300ms ease-out,background-color 300ms linear}"
    ".go li{opacity:.5;transform:translateX(12.3px);background-color:rgb(230,230,250)}"
    ".c{position:absolute;left:4.5px;top:5.25px;width:20px;height:20px;border-radius:50%;border:1px solid #888}"
    ".go .c{background:radial-gradient(circle,#5c5 40%,transparent 41%)}"
    ".x{position:absolute;right:4px;top:5px;opacity:.5} label{margin-left:30px}</style>"
    "<ul><li id=a><span class=c></span><label>one</label><span class=x>x</span></li>"
    "<li id=b><span class=c></span><label>two</label><span class=x>x</span></li>"
    "<li id=c><span class=c></span><label>three</label><span class=x>x</span></li></ul>";

/* Runs frames of ms each, every one compared with a full build: the frames the compositor update took, and the most items it
 * painted again in one. */
static void comp_run(sim *s, int frames, uint64_t ms, uint32_t *comp, uint32_t *items_max)
{
    *comp = 0;
    *items_max = 0;
    for (int i = 0; i < frames; i++) {
        const uint32_t a0 = s->anim_patches;
        sim_frame(s, ms);
        uint32_t mode = 0, why = 0, rebuilt = 0, items = 0;
        embi_doc_paint_info_take(s->r.d, &mode, &why, &rebuilt, &items);
        if (s->anim_patches != a0) {
            (*comp)++;
            *items_max = items > *items_max ? items : *items_max;
        }
        EMB_CHECK(equals_full_build(s));
    }
}

EMB_TEST(rows_that_fade_slide_and_change_color_go_through_the_compositor_together)
{
    sim s;
    sim_open(&s, k_rows);
    flip(&s, "go");
    sim_frame(&s, 16); /* the restyle that starts the transitions */
    EMB_CHECK(equals_full_build(&s));
    const uint64_t r0 = restyled(&s);
    uint32_t comp = 0, items_max = 0;
    comp_run(&s, 10, 20, &comp, &items_max);
    /* every frame moves the matrices and the opacities in place and repaints the rows' backgrounds alone */
    EMB_CHECK_EQ_INT((int)comp, 10);
    EMB_CHECK(items_max > 0 && items_max <= 6);
    EMB_CHECK_EQ_INT((int)(restyled(&s) - r0), 0);
    /* the computed style mid-animation is the animated one */
    const double bg_a = num_of(&s, "parseFloat(getComputedStyle(document.getElementById('b')).backgroundColor.split(',')[3])");
    EMB_CHECK(bg_a > 0.0 && bg_a < 1.0);
    const double op = num_of(&s, "parseFloat(getComputedStyle(document.getElementById('b')).opacity)");
    EMB_CHECK(op > 0.5 && op < 1.0);
    const double tx = num_of(&s, "parseFloat(getComputedStyle(document.getElementById('b')).transform.replace(/^[^0-9.-]+/, ''))");
    EMB_CHECK(tx > 0.0 && tx < 12.3);
    /* the run ends, and the rows come back: every frame stays exact */
    comp_run(&s, 12, 20, &comp, &items_max);
    flip(&s, "");
    sim_frame(&s, 16);
    EMB_CHECK(equals_full_build(&s));
    comp_run(&s, 18, 20, &comp, &items_max);
    EMB_CHECK(comp >= 8);
    sim_close(&s);
}

/* A box that slides by fractions of a pixel: what its context paints snaps to the grid of its own space while its transform
 * animates, not to the device grid, so the compositor moves it with no repaint at all; after the end it snaps to the device
 * grid again. */
EMB_TEST(a_box_under_an_animating_translation_is_moved_without_a_repaint)
{
    sim s;
    sim_open(&s, "<style>body{margin:0} #a{position:absolute;left:10.4px;top:10.3px;width:60.2px;height:30px;background:#36c;"
                 "transition:transform 1s linear} #k{margin:3.3px;height:10px;background:#c63} .go #a{transform:translateX(10.3px)}"
                 "</style><div id=a><div id=k></div></div>");
    flip(&s, "go");
    sim_frame(&s, 16);
    sim_frame(&s, 16);
    const uint64_t r0 = restyled(&s);
    uint32_t comp = 0, items_max = 0;
    comp_run(&s, 12, 50, &comp, &items_max);
    EMB_CHECK_EQ_INT((int)comp, 12);
    EMB_CHECK_EQ_INT((int)items_max, 0);
    EMB_CHECK_EQ_INT((int)(restyled(&s) - r0), 0);
    /* mid-animation the child's background starts on the grid of the context's own space */
    bool own = false;
    for (uint32_t i = 0; i < s.len; i++) {
        const embi_ditem *it = &s.dl.items.data[i];
        if (it->kind == EMBI_DI_FILL && it->colors[0] == 0xFFCC6633u) {
            EMB_CHECK(fabsf(it->rect[0] - roundf(it->rect[0])) < 1e-3f);
            EMB_CHECK(fabsf(it->rect[1] - roundf(it->rect[1])) < 1e-3f);
            own = true;
        }
    }
    EMB_CHECK(own);
    for (int i = 0; i < 60 && embi_animator_wants_frame(anim_of(&s)); i++) {
        sim_frame(&s, 50);
        EMB_CHECK(equals_full_build(&s));
    }
    sim_frame(&s, 16);
    EMB_CHECK(equals_full_build(&s));
    /* snapped again: the child's background starts on the device grid */
    bool found = false;
    for (uint32_t i = 0; i < s.len; i++) {
        const embi_ditem *it = &s.dl.items.data[i];
        if (it->kind == EMBI_DI_FILL && it->colors[0] == 0xFFCC6633u) {
            const float x = it->rect[0] + (it->xform != 0 ? s.dl.xforms.data[it->xform].m[4] : 0.0f);
            EMB_CHECK(fabsf(x - roundf(x)) < 1e-3f);
            found = true;
        }
    }
    EMB_CHECK(found);
    sim_close(&s);
}

/* A rotation that starts at 0deg is a translation on its first frame and not on the next: what the context paints snaps on
 * the first and not on the next, so that frame is not left to the compositor, and every frame is the list a full build gives. */
EMB_TEST(a_rotation_from_zero_is_painted_again_when_its_matrix_stops_being_a_translation)
{
    sim s;
    sim_open(&s, "<style>body{margin:0} #a{position:absolute;left:10.4px;top:10.3px;width:60.2px;height:30.6px;background:#36c;"
                 "transform:rotate(0deg);transition:transform 1s linear} #k{margin:3.3px;height:10.4px;background:#c63}"
                 ".go #a{transform:rotate(20deg)}</style><div id=a><div id=k></div></div>");
    flip(&s, "go");
    sim_frame(&s, 16);
    EMB_CHECK(equals_full_build(&s));
    for (int i = 0; i < 8; i++) {
        sim_frame(&s, 30);
        EMB_CHECK(equals_full_build(&s));
    }
    sim_close(&s);
}

/* A transform that starts from none: the element is a stacking context with a matrix for the whole transition (the style's
 * flag), so the frames after the start are not restyled when the value is checked against the context the list has. */
EMB_TEST(a_transform_from_none_is_not_restyled_after_its_start)
{
    sim s;
    sim_open(&s, "<style>body{margin:0} li{height:20px;transition:transform 300ms ease-out} .go li{transform:translateX(12px)}"
                 "</style><ul><li>a</li><li>b</li><li>c</li></ul>");
    flip(&s, "go");
    sim_frame(&s, 16);
    const uint64_t r0 = restyled(&s);
    uint32_t comp = 0, items_max = 0;
    comp_run(&s, 10, 20, &comp, &items_max);
    EMB_CHECK_EQ_INT((int)comp, 10);
    EMB_CHECK_EQ_INT((int)(restyled(&s) - r0), 0);
    sim_close(&s);
}

/* A background that comes from transparent inside an opacity group adds an item to the group: the group keeps two items or more
 * and closes as it did, so the element is repainted in place in every frame, the first one included. */
EMB_TEST(a_background_that_appears_in_a_kept_group_is_repainted_in_place)
{
    sim s;
    sim_open(&s, "<style>body{margin:0;font:14px sans-serif} #g{opacity:.6} .b{height:20px;transition:background-color 1s linear}"
                 ".go #a{background-color:rgb(200,100,0)}</style><div id=g><div class=b id=a>a</div><div class=b>b</div></div>");
    const uint32_t n0 = s.dl.items.len;
    flip(&s, "go");
    sim_frame(&s, 16); /* the restyle that starts the transition: the background is still transparent */
    EMB_CHECK_EQ_INT((int)s.len, (int)n0);
    uint32_t patched = 0;
    for (int i = 0; i < 8; i++) {
        sim_frame(&s, 50);
        EMB_CHECK(equals_full_build(&s));
        uint32_t items = 0;
        patched += embi_doc_last_paint_patch(s.r.d, &items) ? 1u : 0u;
    }
    EMB_CHECK_EQ_INT((int)s.len, (int)n0 + 1); /* the background came */
    EMB_CHECK_EQ_INT((int)patched, 8);
    sim_close(&s);
}

/* The paint of a frame: its mode (EMBI_PM_*) and the contexts it built again. */
static uint32_t frame_mode(sim *s, uint32_t *rebuilt)
{
    uint32_t mode = 0, why = 0, items = 0;
    embi_doc_paint_info_take(s->r.d, &mode, &why, rebuilt, &items);
    return mode;
}

/* A stacking context inside one whose transform animates (a transition in its delay: the element is a context with a matrix,
 * and nothing moves it yet) is built again alone (its opacity changes): it snaps in the space of the animated context like the
 * rest of what that one paints, not to the device grid under the fractional translation. */
EMB_TEST(a_context_rebuilt_inside_an_animated_one_snaps_in_its_space)
{
    sim s;
    sim_open(&s, "<style>body{margin:0} #a{position:absolute;left:10.4px;top:10.3px;width:80px;height:40px;background:#36c;"
                 "transform:translateX(2.3px);transition:transform 1s linear 5s} .go #a{transform:translateX(10.3px)}"
                 "#n{position:relative;z-index:1;left:.3px;top:.4px;width:20.5px;height:10.5px;background:#c63}"
                 "#n.sh{opacity:.5}</style><div id=a><div id=n></div></div>");
    flip(&s, "go");
    sim_frame(&s, 16);
    sim_frame(&s, 16);
    for (int i = 0; i < 3; i++) {
        sim_frame(&s, 50);
        EMB_CHECK(equals_full_build(&s));
    }
    (void)rig_js(&s.r, "document.getElementById('n').className = 'sh'; true");
    sim_frame(&s, 50);
    uint32_t rebuilt = 0;
    const uint32_t mode = frame_mode(&s, &rebuilt);
    EMB_CHECK_EQ_INT((int)mode, EMBI_PM_REBUILD);
    EMB_CHECK_EQ_INT((int)rebuilt, 1); /* #n's context alone */
    EMB_CHECK(equals_full_build(&s));
    bool own = false;
    for (uint32_t i = 0; i < s.len; i++) {
        const embi_ditem *it = &s.dl.items.data[i];
        if (it->kind == EMBI_DI_FILL && (it->colors[0] & 0x00FFFFFFu) == 0x00CC6633u) {
            EMB_CHECK(fabsf(it->rect[0] - roundf(it->rect[0])) < 1e-3f); /* on the grid of #a's own space */
            own = true;
        }
    }
    EMB_CHECK(own);
    sim_close(&s);
}

/* The left edge of element id's border box in the viewport. */
static double left_of(sim *s, const char *id)
{
    char js[160];
    SDL_snprintf(js, sizeof js, "document.getElementById('%s').getBoundingClientRect().left", id);
    return num_of(s, js);
}

/* A box translated by the translate property is transformed but does not contain fixed descendants; a transform that comes
 * makes it their containing block: the fixed child moves to it, as a full layout places it. */
EMB_TEST(a_transform_on_a_translated_box_contains_its_fixed_child)
{
    sim s;
    sim_open(&s, "<style>body{margin:0} #a{position:absolute;left:40px;top:30px;width:100px;height:60px;background:#36c;"
                 "translate:10px} .go #a{transform:scale(1.1)}"
                 "#f{position:fixed;left:5px;top:5px;width:10px;height:10px;background:#c63}</style><div id=a><div id=f></div></div>");
    EMB_CHECK(left_of(&s, "f") < 10.0);
    flip(&s, "go");
    sim_frame(&s, 16);
    EMB_CHECK(equals_full_build(&s));
    EMB_CHECK(left_of(&s, "f") > 40.0);
    flip(&s, "");
    sim_frame(&s, 16);
    EMB_CHECK(equals_full_build(&s));
    EMB_CHECK(left_of(&s, "f") < 10.0);
    sim_close(&s);
}

/* A rotated box whose transform transitions from none: the transition's flag makes it the containing block of its fixed child
 * from the first frame, and every frame is the list a full build gives. */
EMB_TEST(a_transform_transition_from_none_on_a_rotated_box_contains_its_fixed_child)
{
    sim s;
    sim_open(&s, "<style>body{margin:0} #a{position:absolute;left:40px;top:30px;width:100px;height:60px;background:#36c;"
                 "rotate:4deg;transition:transform 200ms linear} .go #a{transform:translateX(30px)}"
                 "#f{position:fixed;left:5px;top:5px;width:10px;height:10px;background:#c63}</style><div id=a><div id=f></div></div>");
    EMB_CHECK(left_of(&s, "f") < 10.0);
    flip(&s, "go");
    for (int i = 0; i < 16; i++) {
        sim_frame(&s, 20);
        EMB_CHECK(equals_full_build(&s));
        EMB_CHECK(left_of(&s, "f") > 30.0);
    }
    sim_close(&s);
}

/* A box with no transform that starts a transform animation contains its fixed descendant while the animation runs, and stops
 * containing it when the animation ends. */
EMB_TEST(a_transform_animation_from_none_contains_a_fixed_descendant_while_it_runs)
{
    sim s;
    sim_open(&s, "<style>body{margin:0} @keyframes mv{from{transform:translateX(0)}to{transform:translateX(20px)}}"
                 "#a{position:absolute;left:40px;top:30px;width:100px;height:60px;background:#36c} .go #a{animation:mv 200ms linear}"
                 "#f{position:fixed;left:5px;top:5px;width:10px;height:10px;background:#c63}</style>"
                 "<div id=a><div><div id=f></div></div></div>");
    EMB_CHECK(left_of(&s, "f") < 10.0);
    flip(&s, "go");
    for (int i = 0; i < 8; i++) {
        sim_frame(&s, 20);
        EMB_CHECK(equals_full_build(&s));
        EMB_CHECK(left_of(&s, "f") > 40.0);
    }
    for (int i = 0; i < 10; i++) {
        sim_frame(&s, 20);
        EMB_CHECK(equals_full_build(&s));
    }
    EMB_CHECK(left_of(&s, "f") < 10.0);
    sim_close(&s);
}

/* A preserve-3d or perspective context whose opacity crosses 1 stays a context with the same z-index, but its nested contexts
 * stop or start being 3D planes (a group flattens them): the layout reports a full repaint (no dirty list), and the list is the
 * one a full build gives, set and transitioned alike. */
static void planes_run(const char *a_style, bool set)
{
    char html[640];
    SDL_snprintf(html, sizeof html,
                 "<style>body{margin:0} #a{position:absolute;left:40px;top:30px;width:100px;height:60px;background:#36c;%s}"
                 ".go #a{opacity:.5} #k{width:40px;height:30px;background:#c63;transform:translateZ(20px) rotateX(20deg)}"
                 "</style><div id=a><div id=k></div></div>",
                 a_style);
    sim s;
    sim_open(&s, html);
    sim_frame(&s, 16);
    EMB_CHECK(equals_full_build(&s));
    const char *steps[] = {"go", "", "go", ""};
    for (int k = 0; k < 4; k++) {
        flip(&s, steps[k]);
        for (int i = 0; i < 8; i++) {
            sim_frame(&s, 20);
            uint32_t mode = 0, why = 0, rebuilt = 0, items = 0;
            embi_doc_paint_info_take(s.r.d, &mode, &why, &rebuilt, &items);
            if (set && i == 0) {
                EMB_CHECK_EQ_INT((int)mode, EMBI_PM_FULL);
                EMB_CHECK((why & (1u << EMBI_PW_NO_DIRTY_LIST)) != 0);
            }
            EMB_CHECK(equals_full_build(&s));
        }
    }
    sim_close(&s);
}

EMB_TEST(opacity_crossing_one_on_a_preserve_3d_context_rebuilds_its_planes)
{
    planes_run("transform:rotateY(10deg);transform-style:preserve-3d;transition:opacity 100ms linear", false);
    planes_run("transform:rotateY(10deg);transform-style:preserve-3d", true);
    planes_run("perspective:200px;transition:opacity 100ms linear", false);
    planes_run("perspective:200px", true);
    planes_run("perspective:200px;position:relative;z-index:1", true);
}

/* A clip inside a context whose transform animates (overflow:clip, rounded) is in the space of that context, so the compositor
 * moves it with the matrix; a scroll container inside (overflow:hidden or auto) makes a content transform of its own, so its
 * frames are painted again. Every frame is the list a full build gives. */
static const char *k_clip =
    "<style>body{margin:0} #a{position:absolute;left:10.4px;top:10.3px;width:80px;height:60px;background:#36c;"
    "transition:transform 1s linear} .go #a{transform:translateX(10.3px)}"
    "#k{margin:3.3px;width:40.5px;height:20.5px;border-radius:4px;overflow:%s} #i{width:90px;height:50px;background:#c63}</style>"
    "<div id=a><div id=k><div id=i></div></div></div>";

/* The frames of the run the compositor took, the refusals of the run, and whether the list clips. */
static uint32_t clip_run(const char *overflow, uint32_t *why_all, bool *clips)
{
    char html[640];
    SDL_snprintf(html, sizeof html, k_clip, overflow);
    sim s;
    sim_open(&s, html);
    flip(&s, "go");
    sim_frame(&s, 16);
    sim_frame(&s, 16);
    EMB_CHECK(equals_full_build(&s));
    *why_all = 0;
    const uint32_t a0 = s.anim_patches;
    for (int i = 0; i < 10; i++) {
        sim_frame(&s, 50);
        uint32_t mode = 0, why = 0, rebuilt = 0, items = 0;
        embi_doc_paint_info_take(s.r.d, &mode, &why, &rebuilt, &items);
        *why_all |= why;
        EMB_CHECK(equals_full_build(&s));
    }
    *clips = s.dl.clips.len > 1;
    const uint32_t comp = s.anim_patches - a0;
    sim_close(&s);
    return comp;
}

EMB_TEST(a_clip_inside_an_animated_context_moves_with_it_and_a_scroll_container_is_painted_again)
{
    uint32_t why = 0;
    bool clips = false;
    EMB_CHECK_EQ_INT((int)clip_run("clip", &why, &clips), 10);
    EMB_CHECK(clips);
    const char *scrollers[] = {"hidden", "auto"};
    for (int k = 0; k < 2; k++) {
        EMB_CHECK_EQ_INT((int)clip_run(scrollers[k], &why, &clips), 0);
        EMB_CHECK((why & (1u << EMBI_PW_ANIM_ITEMS)) != 0);
        EMB_CHECK(clips);
    }
}

/* A list whose rows all toggle a class that starts transitions of their opacity, transform and background (a to-do list
 * that marks every item done). The restyle that starts them computes one overlay for the rows that start the same values
 * and builds the transition specs once for the rows that declare the same ones; the children, with no transition, keep
 * their base styles. One row declares another duration: its specs and its values are its own. Every frame equals a full
 * build, the engine's verification (which computes each style without the sharing caches) is on, and the computed styles
 * the script reads mid-run are the animated ones. */
static const char *k_list =
    "<style>body{margin:0} ul{margin:0;padding:0;list-style:none} li{height:16px;background-color:rgb(0,0,0);"
    "transition:opacity .5s linear,transform .5s linear,background-color .5s linear}"
    "li.done{opacity:.5;transform:translateX(10px);background-color:rgb(200,0,0)} li span{color:rgb(0,0,0)}</style>"
    "<ul id=l><li><span>a</span><span>b</span></li><li><span>a</span><span>b</span></li><li><span>a</span><span>b</span></li>"
    "<li><span>a</span><span>b</span></li><li><span>a</span><span>b</span></li><li><span>a</span><span>b</span></li>"
    "<li><span>a</span><span>b</span></li><li><span>a</span><span>b</span></li>"
    "<li id=slow style='transition-duration:1s'><span>a</span><span>b</span></li><li id=last><span>a</span><span>b</span></li>"
    "</ul>";

static void toggle_rows(sim *s)
{
    (void)rig_js(&s->r, "for (const li of document.querySelectorAll('li')) li.classList.toggle('done'); true");
}

static double row_opacity(sim *s, const char *id)
{
    char js[160];
    SDL_snprintf(js, sizeof js, "parseFloat(getComputedStyle(document.getElementById('%s')).opacity)", id);
    return num_of(s, js);
}

EMB_TEST(rows_that_start_the_same_transitions_share_the_work_and_stay_exact)
{
    sim s;
    sim_open(&s, k_list);
    embi_animator_counts c0, c1;
    embi_animator_get_counts(anim_of(&s), &c0);
    toggle_rows(&s);
    sim_frame(&s, 16); /* the restyle that starts the transitions */
    EMB_CHECK(equals_full_build(&s));
    embi_animator_get_counts(anim_of(&s), &c1);
    /* 10 rows: the first of the eight alike before the slow one makes the overlay, the next seven take it (the slow row
     * starts its own values only once time has passed, and the last row follows the slow one) */
    EMB_CHECK(c1.overlay_reused - c0.overlay_reused >= 7);
    /* the specs: built for the first row, again for the slow one and the row after it */
    EMB_CHECK(c1.specs_reused - c0.specs_reused >= 7);
    EMB_CHECK(c1.plain - c0.plain >= 20); /* the 20 spans */
    /* the style of each row is the overlay of its own base */
    (void)rig_js(&s.r, "getComputedStyle(document.getElementById('slow')).transitionDuration");
    EMB_CHECK(strcmp(s.r.res, "1s, 1s, 1s") == 0 || strcmp(s.r.res, "1s") == 0);
    (void)rig_js(&s.r, "getComputedStyle(document.getElementById('last')).transitionDuration");
    EMB_CHECK(strcmp(s.r.res, "0.5s, 0.5s, 0.5s") == 0);
    for (int i = 0; i < 8; i++) {
        sim_frame(&s, 31);
        EMB_CHECK(equals_full_build(&s));
    }
    /* about a quarter of a second in: the rows are half way, the slow one a quarter of the way */
    const double fast = row_opacity(&s, "last"), slow = row_opacity(&s, "slow");
    EMB_CHECK(fast > 0.65 && fast < 0.85);
    EMB_CHECK(slow > 0.82 && slow < 0.95);
    double c[3];
    EMB_REQUIRE(rgb_of(&s, "last", "backgroundColor", c));
    EMB_CHECK(c[0] > 60.0 && c[0] < 140.0);
    /* back again mid-run: the restyle reverses every row from where it is, and the rows alike share again */
    embi_animator_get_counts(anim_of(&s), &c0);
    toggle_rows(&s);
    sim_frame(&s, 16);
    EMB_CHECK(equals_full_build(&s));
    embi_animator_get_counts(anim_of(&s), &c1);
    EMB_CHECK(c1.overlay_reused - c0.overlay_reused >= 7);
    const double back = row_opacity(&s, "last"), back_slow = row_opacity(&s, "slow");
    EMB_CHECK(back > 0.6 && back < 0.85);
    EMB_CHECK(back_slow > 0.8 && back_slow < 0.95);
    for (int i = 0; i < 40; i++) {
        sim_frame(&s, 31);
        EMB_CHECK(equals_full_build(&s));
    }
    EMB_CHECK(fabs(row_opacity(&s, "last") - 1.0) < 1e-6);
    EMB_CHECK(fabs(row_opacity(&s, "slow") - 1.0) < 1e-6);
    sim_close(&s);
}

/* The x of the translation of element id's computed transform (a translateX() text), or 0 for none. */
static double translate_x(sim *s, const char *id)
{
    char js[256];
    SDL_snprintf(js, sizeof js,
                 "(function(){const t=getComputedStyle(document.getElementById('%s')).transform;"
                 "return t==='none'?0:parseFloat(t.replace(/^[^0-9.-]+/, ''));})()",
                 id);
    return num_of(s, js);
}

static void toggle_ids(sim *s, const char *ids)
{
    char js[256];
    SDL_snprintf(js, sizeof js, "for (const id of '%s'.split(' ')) document.getElementById(id).classList.toggle('done'); true", ids);
    (void)rig_js(&s->r, js);
}

/* Rows with the same base style whose transitions started at different times: a restyle of every row (here the reversal)
 * samples different values for them, which differ only in a transform; each row gets its own, and the rows that started
 * together share one. */
EMB_TEST(rows_with_the_same_base_and_other_sampled_values_keep_their_own_overlays)
{
    sim s;
    sim_open(&s,
             "<style>body{margin:0} ul{margin:0;padding:0} li{height:16px;transition:transform .4s linear}"
             " li.done{transform:translateX(40px)}</style><ul><li id=a>a</li><li id=b>b</li><li id=c>c</li><li id=d>d</li></ul>");
    toggle_ids(&s, "a b");
    sim_frame(&s, 16);
    for (int i = 0; i < 4; i++) {
        sim_frame(&s, 25);
        EMB_CHECK(equals_full_build(&s));
    }
    toggle_ids(&s, "c d");
    sim_frame(&s, 16);
    for (int i = 0; i < 4; i++) {
        sim_frame(&s, 25);
        EMB_CHECK(equals_full_build(&s));
    }
    embi_animator_counts c0, c1;
    embi_animator_get_counts(anim_of(&s), &c0);
    toggle_ids(&s, "a b c d"); /* every row reverses from where it is */
    sim_frame(&s, 16);
    EMB_CHECK(equals_full_build(&s));
    embi_animator_get_counts(anim_of(&s), &c1);
    EMB_CHECK(c1.overlay_reused - c0.overlay_reused >= 2); /* b takes a's overlay, d takes c's */
    const double xa = translate_x(&s, "a"), xb = translate_x(&s, "b"), xc = translate_x(&s, "c"), xd = translate_x(&s, "d");
    EMB_CHECK(fabs(xa - xb) < 1e-3 && fabs(xc - xd) < 1e-3);
    EMB_CHECK(xa > xc + 5.0);
    EMB_CHECK(xc > 1.0);
    for (int i = 0; i < 30; i++) {
        sim_frame(&s, 25);
        EMB_CHECK(equals_full_build(&s));
    }
    EMB_CHECK(fabs(translate_x(&s, "a")) < 1e-6 && fabs(translate_x(&s, "d")) < 1e-6);
    sim_close(&s);
}

/* Two rows alike whose styles come from one sharing slot, one of them in a color transition: its ::before inherits the animated
 * color, and the other row's ::before is its own (the slot's pseudo-elements were made for another final style). */
EMB_TEST(a_row_that_shares_the_style_of_an_animated_row_has_its_own_pseudo_elements)
{
    sim s;
    sim_open(&s,
             "<style>body{margin:0} ul{margin:0;padding:0} li{height:16px;color:rgb(0,0,0);transition:color .4s linear}"
             " li.on{color:rgb(200,0,0)} li::before{content:'x'} ul.x li{padding-left:1px}</style>"
             "<ul id=u><li>a</li><li>b</li></ul>");
    /* the second row turns red and ends its transition */
    (void)rig_js(&s.r, "document.querySelectorAll('li')[1].classList.add('on'); true");
    sim_frame(&s, 16);
    for (int i = 0; i < 24; i++) {
        sim_frame(&s, 25);
    }
    /* the first row starts the same transition, and a change of the list restyles both rows in the same pass */
    (void)rig_js(&s.r, "document.querySelectorAll('li')[0].classList.add('on'); document.getElementById('u').className='x'; true");
    sim_frame(&s, 16);
    EMB_CHECK(equals_full_build(&s));
    (void)rig_js(&s.r, "getComputedStyle(document.querySelectorAll('li')[1], '::before').color");
    EMB_CHECK(strcmp(s.r.res, "rgb(200, 0, 0)") == 0);
    (void)rig_js(&s.r, "getComputedStyle(document.querySelectorAll('li')[0], '::before').color");
    EMB_CHECK(strcmp(s.r.res, "rgb(200, 0, 0)") != 0);
    for (int i = 0; i < 24; i++) {
        sim_frame(&s, 25);
        EMB_CHECK(equals_full_build(&s));
    }
    sim_close(&s);
}

/* Two rows whose transforms moved along other axes go back to the same base at once: the sampled values differ only in the
 * transform function, and each row keeps its own. */
EMB_TEST(rows_that_differ_only_in_the_transform_function_keep_their_own_overlays)
{
    sim s;
    sim_open(&s,
             "<style>body{margin:0} ul{margin:0;padding:0} li{height:16px;transition:transform .4s linear}"
             " li.x{transform:translateX(20px)} li.y{transform:translateY(20px)}</style>"
             "<ul><li id=a>a</li><li id=b>b</li></ul>");
    (void)rig_js(&s.r, "document.getElementById('a').className='x'; document.getElementById('b').className='y'; true");
    sim_frame(&s, 16);
    for (int i = 0; i < 4; i++) {
        sim_frame(&s, 25);
    }
    (void)rig_js(&s.r, "document.getElementById('a').className=''; document.getElementById('b').className=''; true");
    sim_frame(&s, 16);
    EMB_CHECK(equals_full_build(&s));
    (void)rig_js(&s.r, "getComputedStyle(document.getElementById('a')).transform");
    EMB_CHECK(SDL_strstr(s.r.res, "translateX") != nullptr);
    (void)rig_js(&s.r, "getComputedStyle(document.getElementById('b')).transform");
    EMB_CHECK(SDL_strstr(s.r.res, "translateY") != nullptr);
    for (int i = 0; i < 20; i++) {
        sim_frame(&s, 25);
        EMB_CHECK(equals_full_build(&s));
    }
    sim_close(&s);
}

/* Rows alike but for their direction transition a logical property: the specs of a right-to-left row map it to another
 * physical side, so the specs built for the row before are not its own. */
EMB_TEST(rows_of_another_direction_build_their_own_transition_specs)
{
    sim s;
    sim_open(&s,
             "<style>body{margin:0} ul{margin:0;padding:0} li{height:16px;transition:margin-inline-start .4s linear}"
             " li.on{margin-inline-start:40px}</style>"
             "<ul><li id=a>a</li><li id=b dir=rtl>b</li></ul>");
    (void)rig_js(&s.r, "for (const li of document.querySelectorAll('li')) li.className='on'; true");
    sim_frame(&s, 16);
    for (int i = 0; i < 4; i++) {
        sim_frame(&s, 25);
        EMB_CHECK(equals_full_build(&s));
    }
    const double ml = num_of(&s, "parseFloat(getComputedStyle(document.getElementById('a')).marginLeft)");
    const double mr = num_of(&s, "parseFloat(getComputedStyle(document.getElementById('b')).marginRight)");
    EMB_CHECK(ml > 5.0 && ml < 35.0);
    EMB_CHECK(mr > 5.0 && mr < 35.0);
    for (int i = 0; i < 20; i++) {
        sim_frame(&s, 25);
        EMB_CHECK(equals_full_build(&s));
    }
    sim_close(&s);
}

EMB_TEST_MAIN()
