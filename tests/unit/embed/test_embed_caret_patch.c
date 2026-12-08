/*
 * A caret blink in a focused text field is a patch of the control's items, not a full build, and the damage is the
 * caret's rectangle (the field's own box at most), not the view.
 */
#include "input_rig.h"

#include "style/style.h"

#include <SDL3/SDL_timer.h>

EMB_TEST(caret_blink_is_a_patch_with_a_small_damage)
{
    emb_runtime *rt = emb_runtime_create(nullptr);
    EMB_REQUIRE(rt != nullptr);
    embi_gpu *g = nullptr;
    emb_view *v = nullptr;
    OPEN_HTML_OR_SKIP(v, rt, g,
                      "<style>body{margin:0}input{position:absolute;left:10px;top:10px;width:120px}</style>"
                      "<input id=i value='hello'><p style='position:absolute;top:100px'>below</p>");
    emb_view_focus(v, true);
    emb_view_mouse_move(v, 250.0f, 150.0f, 0); /* the input state of the view exists from the first event */
    EMB_CHECK(strcmp(run(v, "document.getElementById('i').focus(); true"), "true") == 0);
    for (int i = 0; i < 4; i++) {
        (void)embi_view_update(v);
    }
    uint32_t patched = 0;
    for (int blink = 0; blink < 3; blink++) {
        SDL_Delay(520); /* the caret phase follows the real clock: 500 ms */
        bool changed = embi_view_update(v);
        uint32_t items = 0;
        if (!changed) {
            continue;
        }
        EMB_CHECK(embi_doc_last_paint_patch(v->doc, &items));
        EMB_CHECK(items <= 4);
        EMB_CHECK(!v->damage.full);
        /* the damage is inside the field (120 x ~20 css px, with the 1 px pad), far from the whole 300 x 200 view */
        EMB_CHECK(v->damage.area > 0 && v->damage.area <= 130u * 30u);
        patched++;
    }
    EMB_CHECK(patched >= 2);
    rig_close(v, g, rt);
}

EMB_TEST(a_caret_blink_in_a_field_inside_an_opacity_group_still_changes_the_picture)
{
    embi_incr_set_verify(1); /* every update is compared with a full build by the engine itself */
    /* the field's items sit in a group: the blink patches the caret's item in place, never lost */
    emb_runtime *rt = emb_runtime_create(nullptr);
    EMB_REQUIRE(rt != nullptr);
    embi_gpu *g = nullptr;
    emb_view *v = nullptr;
    OPEN_HTML_OR_SKIP(v, rt, g,
                      "<style>body{margin:0}input{margin:10px;width:120px}</style>"
                      "<div style='opacity:.9'><input id=i value='hello'></div>");
    emb_view_focus(v, true);
    emb_view_mouse_move(v, 250.0f, 150.0f, 0);
    EMB_CHECK(strcmp(run(v, "document.getElementById('i').focus(); true"), "true") == 0);
    for (int i = 0; i < 4; i++) {
        (void)embi_view_update(v);
    }
    uint32_t changed_n = 0;
    for (int blink = 0; blink < 3; blink++) {
        SDL_Delay(520);
        uint32_t items = 0;
        if (embi_view_update(v)) {
            changed_n++;
            /* the caret's own item is the one edit: a patch with none would leave the caret as it was */
            EMB_CHECK(embi_doc_last_paint_patch(v->doc, &items));
            EMB_CHECK(items == 1);
            EMB_CHECK(v->damage.area > 0);
        }
    }
    EMB_CHECK(changed_n >= 2);
    rig_close(v, g, rt);
}

EMB_TEST(a_caret_blink_in_a_field_in_a_blend_isolated_context_still_changes_the_picture)
{
    /* a group wraps the context's items and their records go: the blink is built by context, never lost */
    emb_runtime *rt = emb_runtime_create(nullptr);
    EMB_REQUIRE(rt != nullptr);
    embi_gpu *g = nullptr;
    emb_view *v = nullptr;
    OPEN_HTML_OR_SKIP(v, rt, g,
                      "<style>body{margin:0}input{display:block;margin:10px;width:120px}</style>"
                      "<div style='position:relative;z-index:1'><input id=i value='hello'>"
                      "<div style='mix-blend-mode:multiply'>x</div></div>");
    emb_view_focus(v, true);
    emb_view_mouse_move(v, 250.0f, 150.0f, 0);
    EMB_CHECK(strcmp(run(v, "document.getElementById('i').focus(); true"), "true") == 0);
    for (int i = 0; i < 4; i++) {
        (void)embi_view_update(v);
    }
    uint32_t changed_n = 0;
    for (int blink = 0; blink < 3; blink++) {
        SDL_Delay(520);
        uint32_t items = 0;
        if (embi_view_update(v)) {
            changed_n++;
            EMB_CHECK(!embi_doc_last_paint_patch(v->doc, &items)); /* a patch with no edit would leave the caret as it was */
            EMB_CHECK(v->damage.area > 0);
        }
    }
    EMB_CHECK(changed_n >= 2);
    rig_close(v, g, rt);
}

static const char *k_hover_page =
    "<style>body{margin:0} #a,#b{position:absolute;left:10px;width:80px;height:30px;background-color:#ddd;border:0}"
    "#a{top:10px} #b{top:60px} #a:hover,#b:hover{background-color:#8cf}"
    "#c{position:absolute;left:150px;top:10px;width:20px;height:20px} #f{position:absolute;left:150px;top:60px;width:40px;"
    "height:40px;border:0}</style><button id=a>a</button><button id=b>b</button><canvas id=c width=20 height=20></canvas>"
    "<iframe id=f srcdoc=\"<body style='margin:0;background:#0f0'>\"></iframe>";

/* Lets the frame settle: loads and timers that follow a change are done, so that the next frame has one reason to paint only. */
static void settle(emb_view *v)
{
    for (int i = 0; i < 12; i++) {
        (void)embi_view_update(v);
        SDL_Delay(3);
    }
}

/* A hover onto #a is a patch; then a hover onto #b together with the change that the script makes is not (the reason to paint
 * is not a paint property), and the hover back is a patch again. */
static void other_reason_blocks_the_patch(const char *js)
{
    emb_runtime *rt = emb_runtime_create(nullptr);
    EMB_REQUIRE(rt != nullptr);
    embi_gpu *g = nullptr;
    emb_view *v = nullptr;
    OPEN_HTML_OR_SKIP(v, rt, g, k_hover_page);
    settle(v);
    uint32_t items = 0;
    emb_view_mouse_move(v, 20.0f, 20.0f, 0); /* onto #a */
    EMB_CHECK(embi_view_update(v));
    EMB_CHECK(embi_doc_last_paint_patch(v->doc, &items));
    EMB_CHECK(items > 0 && items <= 4);
    EMB_CHECK(!v->damage.full);

    emb_view_mouse_move(v, 20.0f, 70.0f, 0); /* onto #b */
    EMB_CHECK(strcmp(run(v, js), "!throw") != 0);
    EMB_CHECK(v->paint_dirty);
    EMB_CHECK(v->paint_other); /* the script's change is a reason that is not a restyle */
    EMB_CHECK(embi_view_update(v));
    EMB_CHECK(!embi_doc_last_paint_patch(v->doc, &items));
    EMB_CHECK(!v->paint_other); /* the frame took it */

    settle(v);
    emb_view_mouse_move(v, 20.0f, 20.0f, 0); /* back onto #a */
    EMB_CHECK(embi_view_update(v));
    EMB_CHECK(embi_doc_last_paint_patch(v->doc, &items));
    rig_close(v, g, rt);
}

#if EMBER_CANVAS
/* (without canvas support getContext returns null, so the script throws and nothing draws) */
EMB_TEST(a_hover_is_a_patch_unless_a_canvas_draws_in_the_frame)
{
    other_reason_blocks_the_patch("var x = document.getElementById('c').getContext('2d'); x.fillStyle = '#f00'; "
                                  "x.fillRect(0, 0, 10, 10); true");
}
#endif

EMB_TEST(a_hover_is_a_patch_unless_an_iframe_is_inserted_in_the_frame)
{
    other_reason_blocks_the_patch("var f = document.createElement('iframe'); f.srcdoc = '<p>two</p>'; "
                                  "f.style.cssText = 'position:absolute;left:200px;top:100px;width:30px;height:30px'; "
                                  "document.body.appendChild(f); true");
}

EMB_TEST(a_hover_is_a_patch_unless_an_iframe_navigates_in_the_frame)
{
    other_reason_blocks_the_patch("document.getElementById('f').srcdoc = '<body style=\"background:#f00\">'; true");
}

EMB_TEST(a_hover_is_a_patch_unless_an_iframe_is_removed_in_the_frame)
{
    other_reason_blocks_the_patch("var f = document.getElementById('f'); f.parentNode.removeChild(f); true");
}

EMB_TEST(a_hover_is_a_patch_unless_the_color_scheme_changes_in_the_frame)
{
    emb_runtime *rt = emb_runtime_create(nullptr);
    EMB_REQUIRE(rt != nullptr);
    embi_gpu *g = nullptr;
    emb_view *v = nullptr;
    OPEN_HTML_OR_SKIP(v, rt, g, k_hover_page);
    settle(v);
    uint32_t items = 0;
    emb_view_mouse_move(v, 20.0f, 20.0f, 0);
    EMB_CHECK(embi_view_update(v));
    EMB_CHECK(embi_doc_last_paint_patch(v->doc, &items));
    emb_view_mouse_move(v, 20.0f, 70.0f, 0);
    emb_view_set_color_scheme(v, EMB_SCHEME_DARK);
    EMB_CHECK(embi_view_update(v));
    EMB_CHECK(!embi_doc_last_paint_patch(v->doc, &items));
    rig_close(v, g, rt);
}

/* The GPU tests use the video subsystem, which is initialized once around the run (as the other GPU tests do). */
int main(void)
{
    const bool video = SDL_Init(SDL_INIT_VIDEO);
    const int rc = emb_test_run_all();
    if (video) {
        SDL_Quit();
    }
    return rc;
}
