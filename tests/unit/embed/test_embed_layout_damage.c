/*
 * The damage of a frame whose layout ran: for a big view the list on screen is compared with the new one (a change in
 * one place damages that place only), also after a layout that freed the shaped runs the list on screen names (the compare
 * reads the content hashes the items took when they were made, not the runs); a small view, a resize, a scale change and a
 * flag set by hand redraw everything. The views need a GPU device: without one the tests skip.
 */
#include "emb_test.h"

#include <SDL3/SDL_gpu.h>
#include <SDL3/SDL_init.h>
#include <SDL3/SDL_stdinc.h>

#include <ember/ember_script.h>

#include "embed/embed_int.h"
#include "embed/script_int.h"
#include "style/style.h"

#include <string.h>

static emb_view *open_view(emb_runtime *rt, SDL_GPUDevice *dev, uint32_t w, uint32_t h)
{
    emb_view_desc d;
    memset(&d, 0, sizeof d);
    d.size = sizeof d;
    d.mode = EMB_VIEW_OFFSCREEN;
    d.width = w;
    d.height = h;
    d.scale = 1.0f;
    d.device = dev;
    return emb_view_create(rt, &d);
}

#define OPEN_OR_SKIP(v, rt, g, w, h)                                                                       \
    do {                                                                                                   \
        (rt) = emb_runtime_create(nullptr);                                                                \
        EMB_REQUIRE((rt) != nullptr);                                                                      \
        (g) = embi_gpu_create(nullptr, false);                                                             \
        if ((g) == nullptr) {                                                                              \
            emb_test_cur_skip = "no GPU device";                                                           \
            emb_runtime_destroy(rt);                                                                       \
            return;                                                                                        \
        }                                                                                                  \
        (v) = open_view((rt), embi_gpu_device(g), (w), (h));                                               \
        EMB_REQUIRE((v) != nullptr);                                                                       \
    } while (0)

static void close_all(emb_view *v, embi_gpu *g, emb_runtime *rt)
{
    emb_view_destroy(v);
    embi_gpu_destroy(g);
    emb_runtime_destroy(rt);
}

static void on_result(void *user, bool ok, const char *text, size_t len)
{
    (void)user;
    (void)ok;
    (void)text;
    (void)len;
}

static void run(emb_view *v, const char *js)
{
    (void)emb_view_eval(v, js, strlen(js), on_result, nullptr);
}

/* A red box at the top left and a blue box far below it, whose width a script changes (a layout, one item moves). */
static const char k_page[] = "<!doctype html><body style=\"margin:0\">"
                             "<div style=\"width:100px;height:40px;background:#c00\"></div>"
                             "<div id=b style=\"margin-top:700px;width:100px;height:40px;background:#00c\"></div>"
                             "<div style=\"margin-top:20px;width:100px;height:40px;background:#0a0\"></div>";

static void load(emb_view *v, const char *html)
{
    EMB_REQUIRE(emb_view_load_html(v, html, strlen(html), "http://127.0.0.1/ld.html"));
    (void)embi_view_update(v);
    (void)embi_view_update(v);
}

/* Changes the blue box's width and updates; true when a frame was made. */
static bool widen(emb_view *v, int w)
{
    char js[128];
    SDL_snprintf(js, sizeof js, "document.getElementById('b').style.width='%dpx'", w);
    run(v, js);
    const uint64_t serial = embi_doc_layout_serial(v->doc);
    const bool changed = embi_view_update(v);
    EMB_CHECK(embi_doc_layout_serial(v->doc) != serial); /* the layout ran: it is the path under test */
    return changed;
}

EMB_TEST(a_layout_in_a_big_view_damages_what_changed)
{
    emb_view *v = nullptr;
    embi_gpu *g = nullptr;
    emb_runtime *rt = nullptr;
    OPEN_OR_SKIP(v, rt, g, 1200, 900);
    load(v, k_page);
    EMB_CHECK(v->prev_diff && !v->hard_full && !v->layout_ff); /* the first frames are over: the list on screen can be compared */
    EMB_CHECK(widen(v, 160));
    EMB_CHECK(v->damage.any && !v->damage.full);
    EMB_CHECK((double)v->damage.area < 0.05 * 1200.0 * 900.0);
    EMB_REQUIRE(v->damage.rects.len >= 1);
    for (uint32_t i = 0; i < v->damage.rects.len; i++) {
        EMB_CHECK(v->damage.rects.data[i].y0 >= 700); /* nothing above the changed box is damaged */
        EMB_CHECK(v->damage.rects.data[i].x1 <= 200);
    }
    EMB_CHECK(!v->layout_ff && !v->hard_full && v->prev_diff); /* the flags are spent by the frame */
    close_all(v, g, rt);
}

EMB_TEST(a_layout_in_a_small_view_redraws_everything)
{
    emb_view *v = nullptr;
    embi_gpu *g = nullptr;
    emb_runtime *rt = nullptr;
    OPEN_OR_SKIP(v, rt, g, 400, 300); /* under the floor */
    load(v, "<!doctype html><body style=\"margin:0\"><div style=\"width:100px;height:40px;background:#c00\"></div>"
            "<div id=b style=\"margin-top:100px;width:100px;height:40px;background:#00c\"></div>");
    EMB_CHECK(widen(v, 160));
    EMB_CHECK(v->damage.full);
    close_all(v, g, rt);
}

EMB_TEST(the_floor_of_one_million_pixels_decides_the_compare)
{
    emb_view *v = nullptr;
    embi_gpu *g = nullptr;
    emb_runtime *rt = nullptr;
    OPEN_OR_SKIP(v, rt, g, 1000, 999); /* 999000 px: under */
    load(v, k_page);
    EMB_CHECK(widen(v, 160));
    EMB_CHECK(v->damage.full);
    emb_view_resize(v, 1000, 1000); /* 1000000 px: at the floor */
    (void)embi_view_update(v);
    (void)embi_view_update(v);
    EMB_CHECK(widen(v, 170));
    EMB_CHECK(!v->damage.full);
    close_all(v, g, rt);
}

EMB_TEST(a_resize_a_scale_change_and_a_hand_set_flag_redraw_everything_after_a_layout)
{
    emb_view *v = nullptr;
    embi_gpu *g = nullptr;
    emb_runtime *rt = nullptr;
    OPEN_OR_SKIP(v, rt, g, 1200, 900);
    load(v, k_page);
    EMB_CHECK(widen(v, 160) && !v->damage.full); /* the baseline: a compare */
    emb_view_resize(v, 1200, 880);
    (void)widen(v, 170);
    EMB_CHECK(v->damage.full);
    EMB_CHECK(widen(v, 180) && !v->damage.full); /* the next one compares again */
    emb_view_set_scale(v, 2.0f);
    (void)widen(v, 190);
    EMB_CHECK(v->damage.full);
    EMB_CHECK(widen(v, 200) && !v->damage.full);
    /* a layout that ran, then a scale change before the frame: the frame redraws everything */
    run(v, "document.getElementById('b').style.width='230px'");
    embi_view_layout(v);
    emb_view_set_scale(v, 1.5f);
    (void)embi_view_update(v);
    EMB_CHECK(v->damage.full);
    EMB_CHECK(widen(v, 235) && !v->damage.full);
    /* a force_full set by the caller (not by a layout) asks for the whole view even when a layout runs in the same frame */
    v->force_full = true;
    v->paint_dirty = true;
    (void)widen(v, 210);
    EMB_CHECK(v->damage.full);
    EMB_CHECK(widen(v, 220) && !v->damage.full);
    close_all(v, g, rt);
}

EMB_TEST(a_layout_that_freed_runs_damages_what_changed)
{
    emb_view *v = nullptr;
    embi_gpu *g = nullptr;
    emb_runtime *rt = nullptr;
    OPEN_OR_SKIP(v, rt, g, 1200, 900);
    load(v, "<!doctype html><body style=\"margin:0\"><div id=big style=\"white-space:pre\"></div><ul id=list></ul>"
            "<div style=\"margin-top:700px;width:100px;height:40px;background:#00c\"></div>");
    static const char *const k_steps[] = {
        "var l=document.getElementById('list'); for (var i=0;i<3;i++){var li=document.createElement('li'); li.textContent='row '+i; l.appendChild(li);} window.p=l.offsetHeight;",
        "var l=document.getElementById('list'); while (l.firstChild) l.removeChild(l.firstChild); window.p=l.offsetHeight;",
        "var st=document.createElement('style'); st.textContent='li { color: #333 }'; document.head.appendChild(st); window.p=document.body.offsetHeight;",
        "document.getElementById('big').textContent='abcdefghijklmnopqrstuvwxyz'.repeat(2000); window.p=document.body.offsetHeight;",
        "document.getElementById('big').textContent=''; window.p=document.body.offsetHeight;",
    };
    /* the library's own check: the damage of each compare covers the exact damage of the two lists */
    embi_incr_set_verify(2);
    const uint32_t fails0 = embi_incr_verify_failures();
    uint32_t freed = 0;
    for (size_t i = 0; i < sizeof k_steps / sizeof k_steps[0]; i++) {
        const uint64_t epoch = embi_doc_run_epoch(v->doc);
        run(v, k_steps[i]);
        (void)embi_view_update(v);
        if (embi_doc_run_epoch(v->doc) != epoch) {
            freed++;
            EMB_CHECK(!v->damage.full); /* the list on screen names freed runs, and is compared all the same */
        }
        EMB_CHECK(v->prev_runs == embi_doc_run_epoch(v->doc));
    }
    EMB_CHECK(freed >= 1);
    EMB_CHECK_EQ_INT((int)(embi_incr_verify_failures() - fails0), 0);
    embi_incr_set_verify(0);
    close_all(v, g, rt);
}

/* A layout that already ran (embi_view_layout cleared have_prev) and then a read of geometry from a script that rebuilds the tree
 * and frees runs before the frame: the list on screen names freed runs and is compared all the same. */
EMB_TEST(runs_freed_after_the_layout_of_the_frame_damage_what_changed)
{
    emb_view *v = nullptr;
    embi_gpu *g = nullptr;
    emb_runtime *rt = nullptr;
    OPEN_OR_SKIP(v, rt, g, 1200, 900);
    load(v, "<!doctype html><body style=\"margin:0\"><div id=big style=\"white-space:pre\"></div><ul id=list><li>a<li>b<li>c</ul>"
            "<div id=b style=\"margin-top:700px;width:100px;height:40px;background:#00c\"></div>");
    for (int round = 0; round < 3; round++) {
        const uint64_t epoch = embi_doc_run_epoch(v->doc);
        run(v, "document.getElementById('b').style.width='150px'");
        embi_view_layout(v); /* the layout of the frame: have_prev is cleared */
        EMB_CHECK(!v->have_prev);
        run(v, "var l=document.getElementById('list'); while (l.firstChild) l.removeChild(l.firstChild);"
               "var st=document.createElement('style'); st.textContent='li { color: #333 }'; document.head.appendChild(st);"
               "window.p = document.body.offsetHeight;");
        (void)embi_view_update(v);
        if (embi_doc_run_epoch(v->doc) != epoch) {
            EMB_CHECK(!v->damage.full);
            EMB_CHECK(v->prev_diff && v->prev_runs == embi_doc_run_epoch(v->doc));
            close_all(v, g, rt);
            return;
        }
        run(v, "var l=document.getElementById('list'); for (var i=0;i<3;i++){var li=document.createElement('li'); li.textContent='x'+i; l.appendChild(li);}");
        (void)embi_view_update(v);
    }
    EMB_CHECK(false); /* no round freed runs: the case was not reached */
    close_all(v, g, rt);
}

int main(void)
{
    const bool video = SDL_Init(SDL_INIT_VIDEO);
    const int rc = emb_test_run_all();
    if (video) {
        SDL_Quit();
    }
    return rc;
}
