/*
 * Compositor animations: a running transform or opacity transition or animation moves the stacking contexts of the display
 * list on screen in place. No restyle of the elements, no layout and no build run in those frames; the list is the one a full
 * build gives; computed styles, hit testing and the events stay right.
 */
#include "input_rig.h"

#include "anim/frame.h"
#include "base/clock.h"
#include "embed/frames.h"
#include "embed/frame.h"
#include "dom/dom.h"
#include "layout/box.h"
#include "layout/layout.h"
#include "paint/paint.h"
#include "style/style.h"

#include <math.h>
#include <SDL3/SDL_timer.h>

#define FOCUS_RGBA 0xFFE8731Au /* the focus ring color of the view (view.c) */

static const char *k_boxes =
    "<style>body{margin:0} .b{position:absolute;left:10px;width:60px;height:30px;background:#36c;color:#fff;"
    "transform:translateX(0);opacity:1;transition:transform 4s linear,opacity 4s linear}"
    "#a{top:10px} #b{top:60px} #c{top:110px} .go .b{transform:translateX(150px);opacity:.5}</style>"
    "<div class=b id=a>a</div><div class=b id=b>b</div><div class=b id=c>c</div>";

typedef struct counters {
    uint64_t restyled, paint, surgery, full, builds;
} counters;

static void counters_get(emb_view *v, counters *c)
{
    embi_style_restyle_stats rs;
    embi_layout_incr_stats li;
    embi_style_restyle_stats_get(embi_doc_style_engine(v->doc), embi_doc_dom(v->doc), &rs);
    embi_layout_incr_stats_get(embi_doc_layout_engine(v->doc), embi_doc_dom(v->doc), &li);
    c->restyled = rs.total_restyled;
    c->paint = li.n_paint;
    c->surgery = li.n_surgery;
    c->full = li.n_full;
    c->builds = li.tree_builds;
}

/* Waits ms: moves the fake clock when a test runs on it (timing that a slow machine cannot stretch), sleeps otherwise. */
static void wait_ms(uint32_t ms)
{
    if (embi_clock_is_fake()) {
        embi_clock_advance_fake((uint64_t)ms * 1000000ull);
    } else {
        SDL_Delay(ms);
    }
}

static void frame_after(emb_view *v, uint32_t ms)
{
    wait_ms(ms);
    (void)embi_view_update(v);
}

/* A frame the way a host makes it: the update and the draw (a frame whose picture was drawn is not changed any more). */
static void render_after(emb_view *v, uint32_t ms)
{
    wait_ms(ms);
    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(v->dev);
    EMB_REQUIRE(cmd != nullptr);
    (void)emb_view_render(v, cmd);
    SDL_GPUFence *fence = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
    if (fence != nullptr) {
        SDL_WaitForGPUFences(v->dev, true, &fence, 1);
        SDL_ReleaseGPUFence(v->dev, fence);
    }
}

/* The page of the list on screen equals the list a full build gives now. */
static bool list_is_full_build(emb_view *v)
{
    embi_dl fresh;
    memset(&fresh, 0, sizeof fresh);
    embi_dl_init(&fresh);
    (void)embi_doc_paint(v->doc, &fresh, (float)v->css_w, (float)v->css_h, FOCUS_RGBA);
    embi_dl cur = v->dl[v->cur];
    cur.items.len = v->content_len[v->cur];
    const bool same = embi_dl_equal(&cur, &fresh);
    embi_dl_free(&fresh);
    return same;
}

static bool has_layer(emb_view *v)
{
    const embi_dl *l = &v->dl[v->cur];
    for (uint32_t i = 0; i < v->content_len[v->cur]; i++) {
        if (l->items.data[i].kind == EMBI_DI_LAYER_BEGIN) {
            return true;
        }
    }
    return false;
}

static emb_view *open_page(emb_runtime *rt, embi_gpu **g, const char *html)
{
    embi_incr_set_verify(1); /* every in-place update is compared with a full build by the engine itself */
    embi_clock_set_fake(false, 0); /* (the real clock, whatever a test that stopped early left) */
    emb_view *v = rig_open(rt, g, html);
    if (v != nullptr) {
        for (int i = 0; i < 6; i++) {
            frame_after(v, 3);
        }
    }
    return v;
}

#define OPEN_OR_SKIP(v, rt, g, html)                                                                       \
    do {                                                                                                   \
        (v) = open_page((rt), &(g), (html));                                                               \
        if ((v) == nullptr) {                                                                              \
            emb_test_cur_skip = "no GPU device";                                                           \
            if ((g) != nullptr) {                                                                          \
                embi_gpu_destroy(g);                                                                       \
            }                                                                                              \
            emb_runtime_destroy(rt);                                                                       \
            return;                                                                                        \
        }                                                                                                  \
    } while (0)

/* Starts the transitions (the restyle that creates them) and takes the first frames, which restyle. */
static void start_transitions(emb_view *v)
{
    EMB_CHECK(strcmp(run(v, "document.body.className = 'go'; true"), "true") == 0);
    for (int i = 0; i < 3; i++) {
        frame_after(v, 20);
    }
}

EMB_TEST(running_transform_and_opacity_transitions_update_the_list_without_a_restyle)
{
    emb_runtime *rt = emb_runtime_create(nullptr);
    EMB_REQUIRE(rt != nullptr);
    embi_gpu *g = nullptr;
    emb_view *v = nullptr;
    OPEN_OR_SKIP(v, rt, g, k_boxes);
    start_transitions(v);
    counters c0, c1;
    counters_get(v, &c0);
    const uint32_t patches0 = embi_doc_comp_patches(v->doc);
    const uint64_t samples0 = embi_animator_comp_samples(embi_doc_animator(v->doc));
    uint32_t changed = 0;
    for (int i = 0; i < 8; i++) {
        SDL_Delay(25);
        if (embi_view_update(v)) {
            changed++;
        }
    }
    counters_get(v, &c1);
    EMB_CHECK(changed >= 6);
    EMB_CHECK_EQ_INT((int)(c1.restyled - c0.restyled), 0);
    EMB_CHECK_EQ_INT((int)(c1.paint - c0.paint), 0);
    EMB_CHECK_EQ_INT((int)(c1.surgery - c0.surgery), 0);
    EMB_CHECK_EQ_INT((int)(c1.full - c0.full), 0);
    EMB_CHECK_EQ_INT((int)(c1.builds - c0.builds), 0);
    EMB_CHECK(embi_doc_comp_patches(v->doc) - patches0 >= 6);
    EMB_CHECK(embi_animator_comp_samples(embi_doc_animator(v->doc)) - samples0 >= 6u * 3u);
    EMB_CHECK(!v->damage.full);
    EMB_CHECK(v->damage.area > 0);
    rig_close(v, g, rt);
}

EMB_TEST(the_updated_list_equals_a_full_build_at_every_frame)
{
    emb_runtime *rt = emb_runtime_create(nullptr);
    EMB_REQUIRE(rt != nullptr);
    embi_gpu *g = nullptr;
    emb_view *v = nullptr;
    OPEN_OR_SKIP(v, rt, g, k_boxes);
    EMB_CHECK(list_is_full_build(v));
    start_transitions(v);
    const uint32_t patches0 = embi_doc_comp_patches(v->doc);
    for (int i = 0; i < 10; i++) {
        frame_after(v, 20 + (uint32_t)i * 7u);
        EMB_CHECK(list_is_full_build(v));
    }
    EMB_CHECK(embi_doc_comp_patches(v->doc) - patches0 >= 6);
    EMB_CHECK(has_layer(v));
    rig_close(v, g, rt);
}

EMB_TEST(get_computed_style_gives_the_animated_value_in_the_middle_of_a_transition)
{
    emb_runtime *rt = emb_runtime_create(nullptr);
    EMB_REQUIRE(rt != nullptr);
    embi_gpu *g = nullptr;
    emb_view *v = nullptr;
    OPEN_OR_SKIP(v, rt, g, k_boxes);
    start_transitions(v);
    for (int i = 0; i < 4; i++) {
        frame_after(v, 40);
    }
    EMB_CHECK(embi_animator_comp_samples(embi_doc_animator(v->doc)) > 0);
    EMB_CHECK_EQ_STR(run(v, "var cs = getComputedStyle(document.getElementById('a')); var o = parseFloat(cs.opacity);"
                            "var tx = parseFloat(cs.transform.replace('translateX(', ''));"
                            " (o < 1 && o > 0.5 && tx > 0 && tx < 150) ? 'mid' : cs.opacity + ' ' + cs.transform"),
                     "mid");
    /* the value read is the one the next frame continues from: later frames move on and stay equal to a full build */
    double o0 = 0;
    {
        const char *s = run(v, "getComputedStyle(document.getElementById('a')).opacity");
        o0 = SDL_atof(s);
    }
    frame_after(v, 60);
    EMB_CHECK(list_is_full_build(v));
    const char *s = run(v, "getComputedStyle(document.getElementById('a')).opacity");
    EMB_CHECK(SDL_atof(s) < o0);
    rig_close(v, g, rt);
}

EMB_TEST(hit_testing_finds_the_element_at_its_animated_position)
{
    emb_runtime *rt = emb_runtime_create(nullptr);
    EMB_REQUIRE(rt != nullptr);
    embi_gpu *g = nullptr;
    emb_view *v = nullptr;
    OPEN_OR_SKIP(v, rt, g,
                 "<style>body{margin:0} #a{position:absolute;left:10px;top:10px;width:60px;height:30px;background:#36c;"
                 "transform:translateX(0);transition:transform 1200ms linear} .go #a{transform:translateX(250px)}</style>"
                 "<div id=a>a</div>");
    rig_log(v, "'mouseover'");
    EMB_CHECK(strcmp(run(v, "document.body.className = 'go'; true"), "true") == 0);
    for (int i = 0; i < 3; i++) {
        frame_after(v, 20);
    }
    for (int i = 0; i < 4; i++) {
        frame_after(v, 80);
    }
    EMB_CHECK(embi_animator_comp_samples(embi_doc_animator(v->doc)) > 0);
    /* the style of the box still holds the transform of its last restyle: the hit test reads the live one. The box started
     * at 10..70, so a hit on it further right is the moved box. */
    EMB_CHECK(embi_animator_stale(embi_doc_animator(v->doc)));
    embi_layout_engine *le = embi_doc_layout_engine(v->doc);
    embi_document *dom = embi_doc_dom(v->doc);
    embi_element *a = embi_get_element_by_id(dom, EMBI_STR("a"));
    EMB_REQUIRE(a != nullptr);
    float found = -1.0f;
    for (float x = 100.0f; x < 295.0f && found < 0.0f; x += 5.0f) {
        if (embi_layout_hit_test(le, dom, x, 20.0f) == a) {
            found = x;
        }
    }
    EMB_CHECK(found > 0.0f);
    EMB_CHECK(embi_layout_hit_test(le, dom, 15.0f, 20.0f) != a);
    if (found > 0.0f) {
        emb_view_mouse_move(v, found, 20.0f, 0);
        frame_after(v, 5);
        EMB_CHECK(strstr(run(v, "log.join(' ')"), "mouseover:a") != nullptr);
    }
    rig_close(v, g, rt);
}

EMB_TEST(an_opacity_that_leaves_one_makes_its_group_and_the_list_stays_right)
{
    emb_runtime *rt = emb_runtime_create(nullptr);
    EMB_REQUIRE(rt != nullptr);
    embi_gpu *g = nullptr;
    emb_view *v = nullptr;
    OPEN_OR_SKIP(v, rt, g,
                 "<style>body{margin:0} #a{position:absolute;left:10px;top:10px;width:60px;height:30px;background:#36c;"
                 "opacity:1;transition:opacity 600ms linear} .go #a{opacity:.5}</style><div id=a>a</div>");
    EMB_CHECK(!has_layer(v));
    EMB_CHECK(strcmp(run(v, "document.body.className = 'go'; true"), "true") == 0);
    bool saw_layer = false;
    for (int i = 0; i < 12; i++) {
        frame_after(v, 20);
        EMB_CHECK(list_is_full_build(v));
        saw_layer = saw_layer || has_layer(v);
    }
    EMB_CHECK(saw_layer);
    /* and back to 1: the group goes away */
    EMB_CHECK(strcmp(run(v, "document.body.className = ''; true"), "true") == 0);
    for (int i = 0; i < 40; i++) {
        frame_after(v, 20);
        EMB_CHECK(list_is_full_build(v));
    }
    /* the end of the transition leaves the group in place (the value is live); the style catches up at the next read */
    EMB_CHECK_EQ_STR(run(v, "getComputedStyle(document.getElementById('a')).opacity"), "1");
    frame_after(v, 5);
    EMB_CHECK(list_is_full_build(v));
    EMB_CHECK(!has_layer(v));
    rig_close(v, g, rt);
}

EMB_TEST(transitionend_still_fires_after_frames_without_a_restyle)
{
    emb_runtime *rt = emb_runtime_create(nullptr);
    EMB_REQUIRE(rt != nullptr);
    embi_gpu *g = nullptr;
    emb_view *v = nullptr;
    OPEN_OR_SKIP(v, rt, g,
                 "<style>body{margin:0} #a{position:absolute;left:10px;top:10px;width:60px;height:30px;background:#36c;"
                 "opacity:1;transform:translateX(0);transition:transform 1500ms linear,opacity 1500ms linear}"
                 " .go #a{opacity:.5;transform:translateX(100px)}</style><div id=a>a</div>");
    (void)run(v, "window.ev = []; ['transitionrun','transitionstart','transitionend'].forEach(function (t) {"
                 "document.addEventListener(t, function (e) { ev.push(t + ':' + e.propertyName); }); }); true");
    EMB_CHECK(strcmp(run(v, "document.body.className = 'go'; true"), "true") == 0);
    const uint32_t patches0 = embi_doc_comp_patches(v->doc);
    /* Step frames until both transitionend events have arrived, with a cap; the count is read every few frames. Real sleeps
     * can run long on a slow host, so the transitions are long enough that the frames still cover them. */
    bool ended = false;
    for (int i = 0; i < 400 && !ended; i++) {
        frame_after(v, 20);
        if (i % 4 == 3) {
            ended = strcmp(run(v, "ev.filter(function (e) { return e.indexOf('transitionend') === 0; }).length"), "2") == 0;
        }
    }
    EMB_CHECK(embi_doc_comp_patches(v->doc) - patches0 >= 3);
    const char *ev = run(v, "ev.filter(function (e) { return e.indexOf('transitionend') === 0; }).sort().join(' ')");
    EMB_CHECK_EQ_STR(ev, "transitionend:opacity transitionend:transform");
    EMB_CHECK_EQ_STR(run(v, "var cs = getComputedStyle(document.getElementById('a')); cs.opacity + ' ' + cs.transform"),
                     "0.5 translateX(100px)");
    frame_after(v, 5); /* the read restyled the element: the frame paints what it gave */
    EMB_CHECK(list_is_full_build(v));
    rig_close(v, g, rt);
}

EMB_TEST(a_nested_animated_element_under_an_animated_parent_stays_right)
{
    emb_runtime *rt = emb_runtime_create(nullptr);
    EMB_REQUIRE(rt != nullptr);
    embi_gpu *g = nullptr;
    emb_view *v = nullptr;
    OPEN_OR_SKIP(v, rt, g,
                 "<style>body{margin:0} #p{position:absolute;left:10px;top:10px;width:120px;height:80px;background:#ddd;"
                 "transform:translate(0,0);transition:transform 4s linear}"
                 " #k{position:absolute;left:10px;top:10px;width:40px;height:20px;background:#36c;opacity:1;"
                 "transform:translateX(0);transition:transform 4s linear,opacity 4s linear}"
                 " .go #p{transform:translate(40px,10px) rotate(10deg)} .go #k{transform:translateX(30px);opacity:.4}</style>"
                 "<div id=p><div id=k>k</div></div>");
    EMB_CHECK(strcmp(run(v, "document.body.className = 'go'; true"), "true") == 0);
    for (int i = 0; i < 3; i++) {
        frame_after(v, 20);
    }
    counters c0, c1;
    counters_get(v, &c0);
    const uint32_t patches0 = embi_doc_comp_patches(v->doc);
    for (int i = 0; i < 8; i++) {
        frame_after(v, 20 + (uint32_t)i * 5u);
        EMB_CHECK(list_is_full_build(v));
    }
    counters_get(v, &c1);
    EMB_CHECK(embi_doc_comp_patches(v->doc) - patches0 >= 5);
    EMB_CHECK_EQ_INT((int)(c1.restyled - c0.restyled), 0);
    EMB_CHECK_EQ_INT((int)(c1.builds - c0.builds), 0);
    rig_close(v, g, rt);
}

EMB_TEST(an_intersection_observer_sees_a_translate_that_crosses_the_viewport_edge)
{
    emb_runtime *rt = emb_runtime_create(nullptr);
    EMB_REQUIRE(rt != nullptr);
    embi_gpu *g = nullptr;
    emb_view *v = nullptr;
    OPEN_OR_SKIP(v, rt, g,
                 "<style>body{margin:0} #a{position:absolute;left:10px;top:10px;width:40px;height:30px;background:#36c;"
                 "transform:translateX(0);transition:transform 1000ms linear} .go #a{transform:translateX(600px)}</style>"
                 "<div id=a>a</div>");
    embi_clock_set_fake(true, embi_clock_ns()); /* the frames below take 40 ms each, however slow the machine */
    (void)run(v, "window.io = []; new IntersectionObserver(function (es) { es.forEach(function (e) {"
                 "io.push(e.isIntersecting ? 'in' : 'out'); }); }).observe(document.getElementById('a')); true");
    for (int i = 0; i < 4; i++) {
        frame_after(v, 10);
    }
    EMB_CHECK_EQ_STR(run(v, "io.join(',')"), "in");
    EMB_CHECK(strcmp(run(v, "document.body.className = 'go'; true"), "true") == 0);
    for (int i = 0; i < 3; i++) {
        frame_after(v, 20);
    }
    const uint32_t patches0 = embi_doc_comp_patches(v->doc);
    /* the box passes the right edge (300px) at about 480 ms: only frames, and no script reads a style */
    for (int i = 0; i < 16; i++) {
        frame_after(v, 40);
    }
    EMB_CHECK(embi_doc_comp_patches(v->doc) - patches0 >= 8);
    EMB_CHECK_EQ_STR(run(v, "io.join(',')"), "in,out");
    embi_clock_set_fake(false, 0);
    rig_close(v, g, rt);
}

EMB_TEST(an_animated_iframe_falls_back_to_a_restyle_and_its_content_box_follows_the_live_transform)
{
    emb_runtime *rt = emb_runtime_create(nullptr);
    EMB_REQUIRE(rt != nullptr);
    embi_gpu *g = nullptr;
    emb_view *v = nullptr;
    OPEN_OR_SKIP(v, rt, g,
                 "<style>body{margin:0} #f{position:absolute;left:10px;top:10px;width:100px;height:60px;border:0;"
                 "transform:translateX(0);transition:transform 1000ms linear} .go #f{transform:translateX(150px)}</style>"
                 "<iframe id=f srcdoc=\"<body style='margin:0;background:#0f0'>\"></iframe>");
    embi_clock_set_fake(true, embi_clock_ns()); /* the frames below take the time they wait, however slow the machine */
    for (int i = 0; i < 12; i++) {
        render_after(v, 5);
    }
    emb_view *kid = embi_frames_child(v, 0);
    EMB_REQUIRE(kid != nullptr);
    float lx = 0, ly = 0;
    EMB_CHECK(embi_frames_map(kid, 100.0f, 30.0f, &lx, &ly));
    EMB_CHECK(fabsf(lx - 90.0f) < 0.01f);
    EMB_CHECK(strcmp(run(v, "document.body.className = 'go'; true"), "true") == 0);
    for (int i = 0; i < 3; i++) {
        render_after(v, 20);
    }
    const uint32_t patches0 = embi_doc_comp_patches(v->doc);
    counters c0, c1;
    counters_get(v, &c0);
    float prev = 90.0f;
    for (int i = 0; i < 6; i++) {
        wait_ms(40);
        /* the animation is sampled and nothing has read a style yet: the geometry the frames take from the box (where the
         * iframe's content is, what a click on it reaches) is the live transform's, not the style's */
        embi_doc_frame(v->doc);
        EMB_CHECK(embi_doc_comp_pending(v->doc));
        EMB_CHECK(embi_frames_map(kid, 100.0f, 30.0f, &lx, &ly));
        EMB_CHECK(lx < prev - 1.0f);
        prev = lx;
        /* restyling the sampled elements changes nothing the geometry said: it was the sampled value, not the style's */
        embi_doc_flush_anim(v->doc);
        embi_view_layout(v);
        float lx2 = 0, ly2 = 0;
        EMB_CHECK(embi_frames_map(kid, 100.0f, 30.0f, &lx2, &ly2));
        EMB_CHECK(fabsf(lx - lx2) < 0.01f);
        render_after(v, 0);
    }
    counters_get(v, &c1);
    /* The iframe's content is clipped to its box: a context with a clip of its own is not moved in place, so the frame is
     * restyled and painted as usual (the list is never left with the clip where the box was). */
    EMB_CHECK_EQ_INT((int)(embi_doc_comp_patches(v->doc) - patches0), 0);
    EMB_CHECK(c1.restyled - c0.restyled >= 6u);
    /* after the frames the style agrees with what the geometry gave */
    EMB_CHECK(embi_frames_map(kid, 100.0f, 30.0f, &lx, &ly));
    const double tx = SDL_atof(run(v, "parseFloat(getComputedStyle(document.getElementById('f')).transform.replace('translateX(', ''))"));
    EMB_CHECK(tx > 30.0 && tx < 200.0);
    EMB_CHECK(fabs((double)lx - (90.0 - tx)) < 0.01);
    float hx = 0, hy = 0;
    EMB_CHECK(embi_frames_at(v, 10.0f + (float)tx + 50.0f, 40.0f, &hx, &hy) == kid);
    EMB_CHECK(embi_frames_at(v, 15.0f, 40.0f, &hx, &hy) == nullptr);
    embi_clock_set_fake(false, 0);
    rig_close(v, g, rt);
}

EMB_TEST(a_content_attribute_handler_still_hears_a_transitionend)
{
    emb_runtime *rt = emb_runtime_create(nullptr);
    EMB_REQUIRE(rt != nullptr);
    embi_gpu *g = nullptr;
    emb_view *v = nullptr;
    OPEN_OR_SKIP(v, rt, g,
                 "<style>body{margin:0} #a{position:absolute;left:10px;top:10px;width:60px;height:30px;background:#36c;"
                 "opacity:1;transition:opacity 200ms linear} .go #a{opacity:.5}</style>"
                 "<div id=a ontransitionend=\"window.ended = (window.ended || 0) + 1\">a</div>");
    EMB_CHECK(strcmp(run(v, "document.body.className = 'go'; true"), "true") == 0);
    for (int i = 0; i < 25; i++) {
        frame_after(v, 20);
    }
    EMB_CHECK_EQ_STR(run(v, "String(window.ended)"), "1");
    rig_close(v, g, rt);
}

EMB_TEST(a_restyle_of_another_element_does_not_restyle_the_sampled_ones)
{
    emb_runtime *rt = emb_runtime_create(nullptr);
    EMB_REQUIRE(rt != nullptr);
    embi_gpu *g = nullptr;
    emb_view *v = nullptr;
    OPEN_OR_SKIP(v, rt, g,
                 "<style>body{margin:0} .b{position:absolute;left:10px;width:60px;height:30px;background:#36c;"
                 "transform:translateX(0);opacity:1;transition:transform 4s linear,opacity 4s linear}"
                 "#a{top:50px} #b{top:90px} #c{top:130px} .go .b{transform:translateX(150px);opacity:.5}"
                 "#bar{position:absolute;left:10px;top:10px;height:12px;width:100px;background:#c33;"
                 "animation:grow 2s linear infinite alternate} @keyframes grow{from{width:100px}to{width:280px}}</style>"
                 "<div id=bar></div><div class=b id=a>a</div><div class=b id=b>b</div><div class=b id=c>c</div>");
    start_transitions(v);
    counters c0, c1;
    counters_get(v, &c0);
    const uint64_t samples0 = embi_animator_comp_samples(embi_doc_animator(v->doc));
    for (int i = 0; i < 10; i++) {
        frame_after(v, 20 + (uint32_t)i * 3u);
        EMB_CHECK(list_is_full_build(v));
    }
    counters_get(v, &c1);
    /* the bar is restyled and laid out in each frame; the three boxes move on without a restyle (they would add 30) */
    EMB_CHECK(c1.surgery - c0.surgery >= 8);
    EMB_CHECK(c1.restyled - c0.restyled <= 12u);
    EMB_CHECK(embi_animator_comp_samples(embi_doc_animator(v->doc)) - samples0 >= 3u * 8u);
    EMB_CHECK(embi_animator_stale(embi_doc_animator(v->doc)));
    /* a read of their style brings them up to date */
    const double tx = SDL_atof(run(v, "parseFloat(getComputedStyle(document.getElementById('b')).transform.replace('translateX(', ''))"));
    EMB_CHECK(tx > 0.0 && tx < 150.0);
    EMB_CHECK(!embi_animator_stale(embi_doc_animator(v->doc)));
    frame_after(v, 5);
    EMB_CHECK(list_is_full_build(v));
    rig_close(v, g, rt);
}

/* The ::before box of the box b of an element, or nullptr. */
static const embi_box *before_box(const embi_box *b)
{
    for (const embi_box *k = b->first; k != nullptr; k = k->next) {
        if (k->pe == EMBI_PE_BEFORE && k->el == b->el) {
            return k;
        }
    }
    return nullptr;
}

EMB_TEST(the_styles_a_verifying_restyle_replaces_stay_alive_until_the_boxes_take_the_new_ones)
{
    emb_runtime *rt = emb_runtime_create(nullptr);
    EMB_REQUIRE(rt != nullptr);
    embi_gpu *g = nullptr;
    emb_view *v = nullptr;
    /* An animation that ended and fills forwards: its values overlay the bar's style, and no frame samples it again. The
     * bar's ::before inherits the animated color. */
    OPEN_OR_SKIP(v, rt, g,
                 "<style>body{margin:0} #bar{position:absolute;left:10px;top:10px;height:12px;width:100px;background:#c33;"
                 "animation:grow 30ms linear forwards} @keyframes grow{from{width:100px;color:#000}to{width:280px;color:#fff}}"
                 "#bar::before{content:'';display:block;height:4px;background:#000}"
                 "#x{position:absolute;left:10px;top:40px;width:40px;height:20px;background:#3c6} #x.y{background:#c36}</style>"
                 "<div id=bar></div><div id=x></div>");
    for (int i = 0; i < 6; i++) {
        frame_after(v, 20);
    }
    embi_style_engine *se = embi_doc_style_engine(v->doc);
    embi_document *dom = embi_doc_dom(v->doc);
    embi_element *bar = embi_get_element_by_id(dom, EMBI_STR("bar"));
    EMB_REQUIRE(bar != nullptr && bar->box != nullptr);
    const embi_box *bb = bar->box;
    const embi_box *pb = before_box(bb);
    EMB_REQUIRE(pb != nullptr);
    const embi_style *held = bb->style, *pheld = pb->style;
    EMB_REQUIRE(held == bar->style);
    EMB_REQUIRE(pheld == embi_style_generated(se, bar, EMBI_PE_BEFORE));
    /* Between two frames, a restyle of another element that a read of its style forces: the partial pass restyles that
     * element only, and the verifying full pass after it (EMBER_VERIFY_INCREMENTAL) applies the bar's animation again, which
     * gives it an equal style that is another object, and so to its ::before. The boxes hold the old ones until the next
     * layout: the change set must keep them alive. */
    EMB_CHECK(strcmp(run(v, "document.getElementById('x').className = 'y'; "
                            "getComputedStyle(document.getElementById('x')).backgroundColor"),
                     "rgb(204, 51, 102)") == 0);
    const embi_style *now = bar->style, *pnow = embi_style_generated(se, bar, EMBI_PE_BEFORE);
    EMB_REQUIRE(now != held && pnow != pheld); /* (else the test sees nothing) */
    EMB_CHECK(embi_style_kept_for_layout(se, dom, held));
    EMB_CHECK(embi_style_kept_for_layout(se, dom, pheld));
    /* The next layout reads the boxes above the changed ones (what paint keeps, lchange.c) and gives the bar's boxes the new
     * styles in place: the change is no more than a refresh. */
    counters c0, c1;
    counters_get(v, &c0);
    frame_after(v, 5);
    counters_get(v, &c1);
    EMB_REQUIRE(bar->style == now && embi_style_generated(se, bar, EMBI_PE_BEFORE) == pnow); /* (no restyle of the bar) */
    bb = bar->box;
    EMB_REQUIRE(bb != nullptr);
    EMB_CHECK(bb->style == now);
    pb = before_box(bb);
    EMB_CHECK(pb != nullptr && pb->style == pnow);
    EMB_CHECK(c1.full == c0.full);
    EMB_CHECK(list_is_full_build(v));
    rig_close(v, g, rt);
}

RIG_MAIN()
