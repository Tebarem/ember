/*
 * Repaint below the stacking context (src/paint/incr.c): an element whose paint changed is painted again alone and its
 * items are patched in place in the master list and in the list that was handed out, and the control text is shaped once
 * and kept. Whatever the path, the list must equal a full build.
 */
#include "paint_harness.h"

#include "base/base.h"
#include "paint/damage.h"
#include "layout/box.h"
#include "layout/fragment.h"
#include "paint/scroll.h"

#include <stdio.h>

static embi_str S(const char *s)
{
    return (embi_str){s, (uint32_t)strlen(s)};
}

static embi_paint_cfg cfg800(void)
{
    embi_paint_cfg c = {nullptr, nullptr, 0xFF1A73E8u, 800.0f, 600.0f, 1.0f};
    return c;
}

static void set_class(ph *h, const char *id, const char *cls)
{
    embi_element *el = ph_id(h, id);
    EMB_REQUIRE(el != nullptr);
    EMB_REQUIRE(embi_el_set_attribute(el, S("class"), embi_dstr_from_utf8(h->doc->slab, S(cls))) == EMBI_DOM_OK);
}

/* The text of a control is shaped by the cache in the cached builds and by the build itself in a plain one: those runs are
 * different objects, so a text item is compared by its kind, rect, colors, range and the contents of the clip and transform it
 * names, and not by the identity of its run (the run index and the glyphs behind it). Every other item compares as exactly as
 * embi_dl_equal does for its fields. */
static bool table_same(const void *ta, uint32_t na, uint32_t ia, const void *tb, uint32_t nb, uint32_t ib, size_t sz)
{
    if (ia >= na || ib >= nb) {
        return ia >= na && ib >= nb;
    }
    return memcmp((const char *)ta + (size_t)ia * sz, (const char *)tb + (size_t)ib * sz, sz) == 0;
}

static bool same_loose(const embi_dl *a, uint32_t alen, const embi_dl *b)
{
    if (alen != b->items.len || a->ctxs.len != b->ctxs.len) {
        return false;
    }
    for (uint32_t i = 0; i < alen; i++) {
        const embi_ditem *x = &a->items.data[i], *y = &b->items.data[i];
        if (x->kind != y->kind || memcmp(x->rect, y->rect, sizeof x->rect) != 0 || memcmp(x->colors, y->colors, sizeof x->colors) != 0 ||
            x->aux2 != y->aux2 || x->aux3 != y->aux3 || (x->kind != EMBI_DI_TEXT && x->aux != y->aux) ||
            !table_same(a->clips.data, a->clips.len, x->clip, b->clips.data, b->clips.len, y->clip, sizeof a->clips.data[0]) ||
            !table_same(a->xforms.data, a->xforms.len, x->xform, b->xforms.data, b->xforms.len, y->xform, sizeof a->xforms.data[0])) {
            return false;
        }
    }
    return true;
}

static bool equals_full(ph *h, const embi_dl *got, uint32_t len)
{
    embi_paint_cfg cfg = cfg800();
    embi_dl fresh;
    embi_dl_init(&fresh);
    embi_paint_document(&fresh, h->eng, h->doc, &cfg);
    /* got may carry items after its page (the caller's scrollbars): compare the page */
    embi_dl page = *got; /* (a view of got: not initialised, which would allocate its sentinels, and not freed) */
    page.items.len = len;
    bool eq = fresh.own_runs.len > 0 ? same_loose(&page, len, &fresh) : embi_dl_equal(&page, &fresh);
    embi_dl_free(&fresh);
    return eq;
}

/* The rects of the last patch (copied: the cache owns them). */
static float g_rects[256][4];
static uint32_t g_nrects;

/* The path a frame took: the elements patched in place, the stacking contexts built again, or the whole list. */
enum { P_PATCH = 1, P_CTX = 2, P_FULL = 3 };

static const char *path_name(int p)
{
    return p == P_PATCH ? "patch" : (p == P_CTX ? "context rebuild" : (p == P_FULL ? "full build" : "?"));
}

/* One frame the way the view makes it: the patch when it can, the incremental build otherwise. Returns the path taken. */
static int frame_path(ph *h, embi_paint_cache *c, embi_dl *list, uint32_t *len, uint32_t *patch_items)
{
    embi_paint_cfg cfg = cfg800();
    const float (*rects)[4] = nullptr;
    uint32_t n = 0;
    (void)embi_layout_document(h->eng, h->doc);
    g_nrects = 0;
    if (embi_paint_document_patch(c, list, len, h->eng, h->doc, &cfg, &rects, &n) != 0) {
        EMB_CHECK(embi_paint_cache_last_patch(c, patch_items));
        g_nrects = n < 256 ? n : 256;
        if (g_nrects > 0) {
            memcpy(g_rects, rects, (size_t)g_nrects * sizeof g_rects[0]);
        }
        return P_PATCH;
    }
    embi_paint_document_incr(c, list, h->eng, h->doc, &cfg, true);
    *len = list->items.len;
    return embi_paint_cache_last_incremental(c) ? P_CTX : P_FULL;
}

static bool frame(ph *h, embi_paint_cache *c, embi_dl *list, uint32_t *len, uint32_t *patch_items)
{
    return frame_path(h, c, list, len, patch_items) == P_PATCH;
}

/* A page, its cache and the list on screen, and the frames made on them: each asserts the path taken and the list. */
typedef struct rig {
    ph h;
    embi_paint_cache *c;
    embi_dl list;
    uint32_t len, items;
    uint32_t step;
} rig;

static void rig_open(rig *r, const char *html)
{
    memset(r, 0, sizeof *r);
    r->h = ph_make(html, "");
    r->c = embi_paint_cache_create();
    embi_dl_init(&r->list);
    embi_paint_cfg cfg = cfg800();
    embi_paint_document_incr(r->c, &r->list, r->h.eng, r->h.doc, &cfg, false);
    r->len = r->list.items.len;
}

static void rig_close(rig *r)
{
    embi_dl_free(&r->list);
    embi_paint_cache_free(r->c);
    ph_free(&r->h);
}

/* Makes the frame and checks the path it took (a context rebuild must not be a full build, and the other way round) and that
 * the list equals a full build. Returns false at the first failure. */
static bool expect_path(rig *r, int want, const char *what)
{
    const int got = frame_path(&r->h, r->c, &r->list, &r->len, &r->items);
    const unsigned n = r->step++;
    if (got != want) {
        SDL_Log("  step %u (%s): took the %s, expected the %s", n, what, path_name(got), path_name(want));
        EMB_CHECK(false);
        return false;
    }
    if (!equals_full(&r->h, &r->list, r->len)) {
        SDL_Log("  step %u (%s) differs from a full build", n, what);
        EMB_CHECK(false);
        return false;
    }
    return true;
}

static char *buttons_page(uint32_t n)
{
    size_t cap = 256u + (size_t)n * 64u;
    char *s = SDL_malloc(cap);
    size_t o = (size_t)snprintf(s, cap,
                                "<style>button{display:block;margin:0;border:0;padding:2px;height:20px;background-color:#ddd}"
                                ".h{background-color:#8cf} .w{border:3px solid #f00} .s{box-shadow:0 2px 4px #000}</style><div>");
    for (uint32_t i = 0; i < n; i++) {
        o += (size_t)snprintf(s + o, cap - o, "<button id=b%u>b%u</button>", i, i);
    }
    snprintf(s + o, cap - o, "</div>");
    return s;
}

EMB_TEST(hover_on_one_of_1000_buttons_patches_a_few_items)
{
    char *page = buttons_page(1000);
    ph h = ph_make(page, "");
    SDL_free(page);
    embi_paint_cache *c = embi_paint_cache_create();
    embi_dl list;
    embi_dl_init(&list);
    embi_paint_cfg cfg = cfg800();
    embi_paint_document_incr(c, &list, h.eng, h.doc, &cfg, false);
    uint32_t len = list.items.len;
    EMB_CHECK(len > 1000);
    EMB_CHECK(equals_full(&h, &list, len));

    uint32_t items = 0;
    set_class(&h, "b500", "h");
    EMB_CHECK(frame(&h, c, &list, &len, &items));
    EMB_CHECK(items <= 8);
    EMB_CHECK(equals_full(&h, &list, len));

    set_class(&h, "b500", "");
    set_class(&h, "b7", "h");
    EMB_CHECK(frame(&h, c, &list, &len, &items));
    EMB_CHECK(items <= 16);
    EMB_CHECK(equals_full(&h, &list, len));
    embi_dl_free(&list);
    embi_paint_cache_free(c);
    ph_free(&h);
}

EMB_TEST(a_patch_follows_a_change_of_the_item_count)
{
    char *page = buttons_page(40);
    ph h = ph_make(page, "");
    SDL_free(page);
    embi_paint_cache *c = embi_paint_cache_create();
    embi_dl list;
    embi_dl_init(&list);
    embi_paint_cfg cfg = cfg800();
    embi_paint_document_incr(c, &list, h.eng, h.doc, &cfg, false);
    uint32_t len = list.items.len, items = 0;

    /* a border appears (a box with a border width is a layout change: the build comes whole), then a shadow (a paint change that
     * adds an item) and goes again; each list equals a full build whatever path made it */
    const char *steps[] = {"w", "", "s", "h s", "", "h"};
    for (size_t i = 0; i < sizeof steps / sizeof steps[0]; i++) {
        set_class(&h, "b20", steps[i]);
        bool patched = frame(&h, c, &list, &len, &items);
        /* a border width is a layout change: a full build. Everything else here is paint only and is patched (a shadow adds an
         * item, so the patch splices) */
        const bool want_patch = i >= 2;
        if (patched != want_patch || (!want_patch && embi_paint_cache_last_incremental(c))) {
            SDL_Log("  step %u [%s] took the wrong path (patched=%d)", (unsigned)i, steps[i], (int)patched);
            EMB_CHECK(false);
        }
        if (!equals_full(&h, &list, len)) {
            SDL_Log("  step %u [%s] differs from a full build", (unsigned)i, steps[i]);
            EMB_CHECK(false);
            break;
        }
    }
    embi_dl_free(&list);
    embi_paint_cache_free(c);
    ph_free(&h);
}

static const char *k_controls =
    "<style>body{margin:0} input,textarea,select{display:block;margin:2px;width:200px} textarea{height:60px} .f{background-color:#ffd}"
    "</style><input id=i1 value='hello world'><input id=i2 value='x' placeholder=p><textarea id=t1>line one\nline two</textarea>"
    "<select id=s1><option>one<option selected>two<option>three</select><button id=bt>go</button>";

EMB_TEST(controls_keep_the_cache_and_their_text_is_shaped_once)
{
    ph h = ph_make(k_controls, "");
    embi_paint_cache *c = embi_paint_cache_create();
    embi_dl list;
    embi_dl_init(&list);
    embi_paint_cfg cfg = cfg800();
    embi_paint_document_incr(c, &list, h.eng, h.doc, &cfg, false);
    uint32_t len = list.items.len, items = 0;
    EMB_CHECK(list.own_runs.len == 0); /* the control text is the cache's: the list owns no runs */
    EMB_CHECK(embi_paint_cache_controls(c) > 0);
    EMB_CHECK(equals_full(&h, &list, len));

    for (int i = 0; i < 4; i++) {
        set_class(&h, i < 2 ? "i1" : "t1", i % 2 == 0 ? "f" : "x");
        bool patched = frame(&h, c, &list, &len, &items);
        EMB_CHECK(equals_full(&h, &list, len));
        EMB_CHECK(list.own_runs.len == 0);
        EMB_CHECK(patched);
    }
    EMB_CHECK(embi_paint_cache_count(c, false) == 1); /* one full build, the others were not */

    /* a touch repaints the controls alone */
    embi_paint_cache_touch(c, EMBI_TOUCH_CONTROLS);
    EMB_CHECK(frame(&h, c, &list, &len, &items));
    EMB_CHECK(equals_full(&h, &list, len));
    embi_dl_free(&list);
    embi_paint_cache_free(c);
    ph_free(&h);
}

EMB_TEST(the_cache_and_the_control_text_leave_nothing_behind)
{
    size_t base = 0;
    for (int round = 0; round < 4; round++) {
        if (round == 1) {
            base = embi_mem_live(); /* the first round warms the process-wide caches (fonts) */
        }
        ph h = ph_make(k_controls, "");
        embi_paint_cache *c = embi_paint_cache_create();
        embi_dl list;
        embi_dl_init(&list);
        embi_paint_cfg cfg = cfg800();
        embi_paint_document_incr(c, &list, h.eng, h.doc, &cfg, false);
        uint32_t len = list.items.len, items = 0;
        for (int i = 0; i < 6; i++) {
            set_class(&h, "i2", i % 2 == 0 ? "f" : "");
            (void)frame(&h, c, &list, &len, &items);
        }
        embi_paint_cache_touch(c, EMBI_TOUCH_FOCUSED);
        (void)frame(&h, c, &list, &len, &items);
        embi_dl_free(&list);
        embi_paint_cache_free(c);
        ph_free(&h);
    }
    EMB_CHECK(embi_mem_live() == base);
}

/* A copy of the page part of a list with the tables the damage compare reads. */
static void copy_list(embi_dl *dst, const embi_dl *src, uint32_t len)
{
    embi_dl_init(dst);
    embi_vec_reserve(&dst->items, len);
    if (len > 0) {
        memcpy(dst->items.data, src->items.data, (size_t)len * sizeof(embi_ditem));
    }
    dst->items.len = len;
    embi_vec_reserve(&dst->clips, src->clips.len);
    if (src->clips.len > 0) { /* (an empty table may have no array) */
        memcpy(dst->clips.data, src->clips.data, (size_t)src->clips.len * sizeof src->clips.data[0]);
    }
    dst->clips.len = src->clips.len;
    embi_vec_reserve(&dst->xforms, src->xforms.len);
    if (src->xforms.len > 0) {
        memcpy(dst->xforms.data, src->xforms.data, (size_t)src->xforms.len * sizeof src->xforms.data[0]);
    }
    dst->xforms.len = src->xforms.len;
    embi_vec_reserve(&dst->shadows, src->shadows.len);
    if (src->shadows.len > 0) {
        memcpy(dst->shadows.data, src->shadows.data, (size_t)src->shadows.len * sizeof src->shadows.data[0]);
    }
    dst->shadows.len = src->shadows.len;
    embi_vec_reserve(&dst->stops, src->stops.len);
    if (src->stops.len > 0) {
        memcpy(dst->stops.data, src->stops.data, (size_t)src->stops.len * sizeof src->stops.data[0]);
    }
    dst->stops.len = src->stops.len;
    embi_vec_reserve(&dst->runs, src->runs.len);
    if (src->runs.len > 0) {
        memcpy(dst->runs.data, src->runs.data, (size_t)src->runs.len * sizeof src->runs.data[0]);
    }
    dst->runs.len = src->runs.len;
    embi_vec_reserve(&dst->ctxs, src->ctxs.len);
    if (src->ctxs.len > 0) {
        memcpy(dst->ctxs.data, src->ctxs.data, (size_t)src->ctxs.len * sizeof src->ctxs.data[0]);
    }
    dst->ctxs.len = src->ctxs.len;
}

EMB_TEST(the_damage_of_a_patch_covers_the_difference_of_the_lists)
{
    char *page = buttons_page(30);
    ph h = ph_make(page, "");
    SDL_free(page);
    embi_paint_cache *c = embi_paint_cache_create();
    embi_dl list, before;
    embi_dl_init(&list);
    embi_paint_cfg cfg = cfg800();
    embi_paint_document_incr(c, &list, h.eng, h.doc, &cfg, false);
    uint32_t len = list.items.len, items = 0;
    const char *steps[] = {"h", "", "s", "h s", "h"};
    for (size_t i = 0; i < sizeof steps / sizeof steps[0]; i++) {
        copy_list(&before, &list, len);
        set_class(&h, "b10", steps[i]);
        EMB_CHECK(frame(&h, c, &list, &len, &items));
        embi_dl page_after = list;
        page_after.items.len = len;
        embi_damage full, patch;
        embi_damage_init(&full);
        embi_damage_init(&patch);
        embi_damage_compute(&full, &before, &page_after, 1.0f, 800, 600, false);
        embi_damage_set_page_rects(&patch, g_rects, g_nrects, 1.0f, 800, 600);
        EMB_CHECK(!patch.full);
        EMB_CHECK(full.any);
        for (uint32_t k = 0; k < full.rects.len && !patch.full; k++) {
            const embi_drect *a = &full.rects.data[k];
            EMB_CHECK(embi_drect_covered(a, patch.rects.data, patch.rects.len));
        }
        embi_damage_free(&full);
        embi_damage_free(&patch);
        embi_dl_free(&before);
    }
    embi_dl_free(&list);
    embi_paint_cache_free(c);
    ph_free(&h);
}

static const char *k_misc =
    "<style>body{margin:0} div{margin:0;padding:2px} .o{opacity:.5} .d{text-decoration:underline} .r{color:#f00} .b{background-color:#9cf}"
    ".v{visibility:hidden} .g{background-image:linear-gradient(#f00,#00f)} .n{width:60px}</style>"
    "<div id=a>plain <span id=sp>span</span></div>"
    "<div id=o class=o><p id=op>inside a group</p></div>"
    "<div id=d>decorated <span id=dsp>child</span></div>"
    "<div id=w class=n>this text is long enough to wrap onto several lines in a narrow box</div>"
    "<div id=x1>one</div><div id=x2>two</div><div id=vis><span id=vc>visible child</span></div>"
    "<div id=gr class=g>gradient</div>";

/* A context rebuild takes its damage from what it rebuilt: the rectangles cover everything the lists differ in. */
EMB_TEST(the_damage_of_a_context_rebuild_covers_the_difference_of_the_lists)
{
    ph h = ph_make(k_misc, "");
    embi_paint_cache *c = embi_paint_cache_create();
    embi_dl lists[2], before;
    embi_dl_init(&lists[0]);
    embi_dl_init(&lists[1]);
    embi_paint_cfg cfg = cfg800();
    uint32_t cur = 0;
    embi_paint_document_incr(c, &lists[cur], h.eng, h.doc, &cfg, false);
    const char *ids[] = {"op", "op", "d", "dsp", "d"};
    const char *steps[] = {"r", "", "d", "r", ""};
    uint32_t checked = 0;
    for (size_t i = 0; i < sizeof steps / sizeof steps[0]; i++) {
        copy_list(&before, &lists[cur], lists[cur].items.len);
        set_class(&h, ids[i], steps[i]);
        (void)embi_layout_document(h.eng, h.doc);
        const uint32_t next = cur ^ 1u;
        embi_paint_document_incr(c, &lists[next], h.eng, h.doc, &cfg, true);
        const float (*rects)[4] = nullptr;
        uint32_t n = 0;
        if (embi_paint_cache_last_incremental(c) && embi_paint_cache_damage(c, &lists[cur], &rects, &n)) {
            embi_damage full, mine;
            embi_damage_init(&full);
            embi_damage_init(&mine);
            embi_damage_compute(&full, &before, &lists[next], 1.0f, 800, 600, false);
            embi_damage_set_page_rects(&mine, rects, n, 1.0f, 800, 600);
            EMB_CHECK(full.any);
            for (uint32_t k = 0; k < full.rects.len && !mine.full; k++) {
                EMB_CHECK(embi_drect_covered(&full.rects.data[k], mine.rects.data, mine.rects.len));
            }
            embi_damage_free(&full);
            embi_damage_free(&mine);
            checked++;
        }
        embi_dl_free(&before);
        cur = next;
    }
    EMB_CHECK(checked >= 3);
    embi_dl_free(&lists[0]);
    embi_dl_free(&lists[1]);
    embi_paint_cache_free(c);
    ph_free(&h);
}

/* Rows that are stacking contexts (a transform) get an opacity group and move, all at once: they are built in one pass, and the
 * damage is still what the rows covered before and cover after. A transform written otherwise with the same matrix builds the
 * rows again as they were: no damage at all. */
EMB_TEST(rows_built_in_one_pass_keep_the_damage_of_their_contexts)
{
    ph h = ph_make("<style>body{margin:0;font:14px sans-serif} ul{margin:0;padding:0;list-style:none}"
                   "ul{width:150px} li{height:20px;background:#eef;transform:translateX(0)} .m li{opacity:.5;transform:translateY(100px)}"
                   ".q li{transform:translate(0px,0px)}</style><ul id=u><li>a</li><li>b</li><li>c</li><li>d</li><li>e</li>"
                   "<li>f</li><li>g</li><li>h</li><li>i</li><li>j</li><li>k</li><li>l</li></ul><p>after</p>",
                   "");
    embi_paint_cache *c = embi_paint_cache_create();
    embi_dl lists[2], before;
    embi_dl_init(&lists[0]);
    embi_dl_init(&lists[1]);
    embi_paint_cfg cfg = cfg800();
    uint32_t cur = 0;
    embi_paint_document_incr(c, &lists[cur], h.eng, h.doc, &cfg, false);
    const char *steps[] = {"m", "", "q"};
    const uint32_t modes[] = {EMBI_PM_REBUILD, EMBI_PM_REBUILD, EMBI_PM_REBUILD};
    for (size_t i = 0; i < sizeof steps / sizeof steps[0]; i++) {
        copy_list(&before, &lists[cur], lists[cur].items.len);
        set_class(&h, "u", steps[i]);
        (void)embi_layout_document(h.eng, h.doc);
        const uint32_t next = cur ^ 1u;
        embi_paint_document_incr(c, &lists[next], h.eng, h.doc, &cfg, true);
        embi_paint_info info;
        memset(&info, 0, sizeof info);
        embi_paint_cache_info_take(c, &info);
        EMB_CHECK_EQ_INT((int)info.mode, (int)modes[i]);
        const float (*rects)[4] = nullptr;
        uint32_t n = 0;
        EMB_CHECK(embi_paint_cache_damage(c, &lists[cur], &rects, &n));
        embi_damage full, mine;
        embi_damage_init(&full);
        embi_damage_init(&mine);
        embi_damage_compute(&full, &before, &lists[next], 1.0f, 800, 600, false);
        embi_damage_set_page_rects(&mine, rects, n, 1.0f, 800, 600);
        EMB_CHECK(full.any == (i < 2));
        EMB_CHECK(!mine.full);
        if (i == 2) {
            EMB_CHECK_EQ_INT((int)n, 0); /* rebuilt as they were: nothing to draw again */
        } else {
            EMB_CHECK(n > 0);
        }
        for (uint32_t k = 0; k < full.rects.len && !mine.full; k++) {
            EMB_CHECK(embi_drect_covered(&full.rects.data[k], mine.rects.data, mine.rects.len));
        }
        embi_damage_free(&full);
        embi_damage_free(&mine);
        embi_dl_free(&before);
        cur = next;
    }
    embi_dl_free(&lists[0]);
    embi_dl_free(&lists[1]);
    embi_paint_cache_free(c);
    ph_free(&h);
}

typedef struct mstep {
    const char *id, *cls;
    int want; /* P_PATCH, P_CTX or P_FULL */
} mstep;

/* The misc page (or another) with the class of one element set per step: every step has its path asserted and its list
 * compared with a full build. */
static void run_page(const char *page, const mstep *st, size_t n)
{
    rig r;
    rig_open(&r, page);
    for (size_t i = 0; i < n; i++) {
        set_class(&r.h, st[i].id, st[i].cls);
        char what[96];
        snprintf(what, sizeof what, "#%s class=[%s]", st[i].id, st[i].cls);
        if (!expect_path(&r, st[i].want, what)) {
            break;
        }
    }
    rig_close(&r);
}

static void run_misc(const mstep *st, size_t n)
{
    run_page(k_misc, st, n);
}

EMB_TEST(an_element_inside_an_opacity_group_is_built_by_context)
{
    /* what is inside a group is not recorded: the paint of its children goes through the context rebuild; the element that
     * makes the group is built with the whole list (its context goes or comes in place: the damage is its subtree's), and an
     * element whose entry in the unrecorded set is left over after the group went is patched */
    const mstep st[] = {{"op", "r", P_CTX}, {"op", "", P_CTX}, {"o", "", P_CTX}, {"op", "r", P_PATCH}, {"o", "o", P_CTX}};
    run_misc(st, sizeof st / sizeof st[0]);
}

EMB_TEST(a_context_rebuilt_inside_an_opacity_group_keeps_its_records_grouped)
{
    /* the descendant is recorded inside the group of #o and gets a decoration that can spread to its child, so its change is
     * built by the nearest context (#c, a context of its own below the group): the records it makes must carry the same flags
     * as a full build gives them (verified by the engine) */
    embi_incr_set_verify(1);
    const char *page = "<style>body{margin:0} .r{color:#f00;text-decoration:underline}</style><div id=o style='opacity:.5'>"
                       "<div id=c style='position:relative;z-index:0;top:3px'><p id=d>hover <b>me</b></p><p>other</p></div><p>sibling</p>"
                       "</div>";
    rig r;
    rig_open(&r, page);
    set_class(&r.h, "d", "r");
    EMB_CHECK(expect_path(&r, P_CTX, "descendant in a context below a group"));
    set_class(&r.h, "d", "");
    EMB_CHECK(expect_path(&r, P_CTX, "and back"));
    rig_close(&r);
    embi_incr_set_verify(0);
}

EMB_TEST(text_decoration_on_an_element_with_a_child_is_built_by_context)
{
    const mstep st[] = {{"d", "d", P_CTX}, {"d", "", P_CTX}, {"d", "d r", P_CTX}, {"dsp", "r", P_FULL}, {"d", "", P_CTX}};
    run_misc(st, sizeof st / sizeof st[0]);
}

EMB_TEST(text_decoration_on_a_leaf_element_is_patched_in_place)
{
    /* a decoration that cannot spread to a child (the element has only text) is patched; one that can is built by context */
    const mstep st[] = {{"x1", "d", P_PATCH}, {"x1", "d r", P_PATCH}, {"x1", "r", P_PATCH}, {"x1", "", P_PATCH}};
    run_misc(st, sizeof st / sizeof st[0]);
}

EMB_TEST(visibility_and_several_elements_in_one_frame)
{
    /* an element with two records (a box and its wrapped text lines) and several elements changed in a frame. Hiding #vis
     * leaves #vc in the set of unrecorded elements for good (until the next full build): a later color change of #vc costs a
     * context rebuild where a patch would have done, and is right either way */
    const mstep st[] = {{"w", "n r", P_PATCH}, {"w", "n b", P_PATCH}, {"x1", "b", P_PATCH}, {"vis", "v", P_CTX}, {"vis", "", P_CTX},
                        {"vc", "r", P_CTX},  {"gr", "g r", P_PATCH}, {"gr", "g", P_PATCH}, {"a", "r", P_PATCH}};
    run_misc(st, sizeof st / sizeof st[0]);

    rig r;
    rig_open(&r, k_misc);
    set_class(&r.h, "x1", "b");
    set_class(&r.h, "x2", "r");
    set_class(&r.h, "w", "n r");
    EMB_CHECK(expect_path(&r, P_PATCH, "three elements in one frame"));
    EMB_CHECK(r.items > 0 && r.items < 30);
    rig_close(&r);
}

EMB_TEST(two_lists_alternate_between_full_builds_and_patches)
{
    /* after a full build the view builds into the list that is not on screen, and patches the one on screen otherwise */
    char *page = buttons_page(20);
    ph h = ph_make(page, "");
    SDL_free(page);
    embi_paint_cache *c = embi_paint_cache_create();
    embi_dl l[2];
    embi_dl_init(&l[0]);
    embi_dl_init(&l[1]);
    embi_paint_cfg cfg = cfg800();
    uint32_t len[2] = {0, 0}, items = 0;
    uint32_t cur = 0;
    embi_paint_document_incr(c, &l[0], h.eng, h.doc, &cfg, false);
    len[0] = l[0].items.len;
    const char *cls[] = {"h", "", "s", "h", "", "h s", ""};
    for (size_t i = 0; i < sizeof cls / sizeof cls[0]; i++) {
        set_class(&h, "b3", cls[i]);
        if (i == 2 || i == 5) {
            (void)embi_layout_document(h.eng, h.doc);
            uint32_t nx = 1u - cur;
            embi_paint_document_incr(c, &l[nx], h.eng, h.doc, &cfg, false);
            len[nx] = l[nx].items.len;
            cur = nx;
        } else {
            (void)frame(&h, c, &l[cur], &len[cur], &items);
        }
        if (!equals_full(&h, &l[cur], len[cur])) {
            SDL_Log("  step %u [%s] differs from a full build", (unsigned)i, cls[i]);
            EMB_CHECK(false);
            break;
        }
    }
    embi_dl_free(&l[0]);
    embi_dl_free(&l[1]);
    embi_paint_cache_free(c);
    ph_free(&h);
}

EMB_TEST(a_list_with_a_tail_after_its_page_keeps_the_tail_through_a_patch)
{
    char *page = buttons_page(20);
    ph h = ph_make(page, "");
    SDL_free(page);
    embi_paint_cache *c = embi_paint_cache_create();
    embi_dl list;
    embi_dl_init(&list);
    embi_paint_cfg cfg = cfg800();
    embi_paint_document_incr(c, &list, h.eng, h.doc, &cfg, false);
    uint32_t len = list.items.len, items = 0;
    /* the caller's scrollbars follow the page */
    embi_ditem tail[3];
    for (int i = 0; i < 3; i++) {
        tail[i] = list.items.data[i];
        tail[i].rect[0] += (float)i + 0.5f;
        embi_vec_push(&list.items, tail[i]);
    }
    const char *cls[] = {"s", "h s", "", "h"};
    for (size_t i = 0; i < sizeof cls / sizeof cls[0]; i++) {
        set_class(&h, "b5", cls[i]);
        EMB_CHECK(frame(&h, c, &list, &len, &items));
        EMB_CHECK(list.items.len == len + 3);
        EMB_CHECK(memcmp(list.items.data + len, tail, sizeof tail) == 0);
        EMB_CHECK(equals_full(&h, &list, len));
    }
    embi_dl_free(&list);
    embi_paint_cache_free(c);
    ph_free(&h);
}

EMB_TEST(typed_text_in_a_control_and_a_removed_control_keep_the_text_cache_right)
{
    ph h = ph_make(k_controls, "");
    embi_paint_cache *c = embi_paint_cache_create();
    embi_dl list;
    embi_dl_init(&list);
    embi_paint_cfg cfg = cfg800();
    embi_paint_document_incr(c, &list, h.eng, h.doc, &cfg, false);
    uint32_t len = list.items.len, items = 0;
    const char *vals[] = {"hello w", "hello world, a longer text", "", "x"};
    for (size_t i = 0; i < sizeof vals / sizeof vals[0]; i++) {
        embi_element *el = ph_id(&h, "i1");
        EMB_REQUIRE(el != nullptr);
        EMB_REQUIRE(embi_el_set_attribute(el, S("value"), embi_dstr_from_utf8(h.doc->slab, S(vals[i]))) == EMBI_DOM_OK);
        embi_paint_cache_touch(c, EMBI_TOUCH_CONTROLS);
        (void)frame(&h, c, &list, &len, &items);
        EMB_CHECK(list.own_runs.len == 0);
        EMB_CHECK(equals_full(&h, &list, len));
    }
    /* a control that leaves the document: the next full build drops its cached text */
    uint32_t before = embi_paint_cache_controls(c);
    embi_element *gone = ph_id(&h, "t1");
    EMB_REQUIRE(gone != nullptr);
    EMB_REQUIRE(embi_remove_child(gone->base.parent, &gone->base) == EMBI_DOM_OK);
    (void)frame(&h, c, &list, &len, &items);
    EMB_CHECK(embi_paint_cache_controls(c) < before);
    EMB_CHECK(equals_full(&h, &list, len));
    embi_dl_free(&list);
    embi_paint_cache_free(c);
    ph_free(&h);
}

/* The state of one form control, given to the paint through the engine's control hook (a focus, a caret phase, a value). */
static const char *g_cid;
static embi_paint_ctl g_cst;
static char g_ctext[64];

static bool ctl_hook(void *user, const embi_element *el, void *out)
{
    (void)user;
    if (g_cid == nullptr) {
        return false;
    }
    const embi_attr *a = embi_el_get_attribute((embi_element *)(uintptr_t)el, (embi_str){"id", 2});
    if (a == nullptr || !embi_dstr_eq_utf8(a->value, (embi_str){g_cid, (uint32_t)strlen(g_cid)})) {
        return false;
    }
    *(embi_paint_ctl *)out = g_cst;
    return true;
}

static void ctl_set(rig *r, const char *id, const char *text, bool focused, bool caret_on)
{
    g_cid = id;
    memset(&g_cst, 0, sizeof g_cst);
    g_cst.kind = EMBI_PCTL_TEXT;
    snprintf(g_ctext, sizeof g_ctext, "%s", text);
    g_cst.text = g_ctext;
    g_cst.text_len = (uint32_t)strlen(g_ctext);
    g_cst.sel_a = g_cst.sel_b = g_cst.caret = g_cst.text_len;
    g_cst.focused = focused;
    g_cst.caret_on = caret_on;
    embi_layout_set_control_hook(r->h.eng, ctl_hook, nullptr);
}

/* A page with a control that is focused and shows its caret: the list is built with that state. */
static void ctl_open(rig *r, const char *html, const char *id, const char *text)
{
    rig_open(r, html);
    ctl_set(r, id, text, true, true);
    embi_paint_cfg cfg = cfg800();
    (void)embi_layout_document(r->h.eng, r->h.doc);
    embi_paint_document_incr(r->c, &r->list, r->h.eng, r->h.doc, &cfg, false);
    r->len = r->list.items.len;
}

EMB_TEST(a_focused_control_that_is_patched_follows_its_caret_and_its_value)
{
    rig r;
    ctl_open(&r, "<style>body{margin:0} input{display:block;width:200px}</style><input id=m value=ab><p>below</p>", "m", "ab");
    ctl_set(&r, "m", "ab", true, false);
    embi_paint_cache_touch(r.c, EMBI_TOUCH_FOCUSED);
    EMB_CHECK(expect_path(&r, P_PATCH, "caret off"));
    EMB_CHECK(r.items > 0 && r.items <= 4);
    ctl_set(&r, "m", "ab", true, true);
    embi_paint_cache_touch(r.c, EMBI_TOUCH_FOCUSED);
    EMB_CHECK(expect_path(&r, P_PATCH, "caret on"));
    ctl_set(&r, "m", "abc", true, true);
    embi_paint_cache_touch(r.c, EMBI_TOUCH_CONTROLS);
    EMB_CHECK(expect_path(&r, P_PATCH, "typed text"));
    rig_close(&r);
}

/* A control with no record to repaint (with an opacity of its own) is built again by its context when the caller says it
 * changed: a patch with no edit would leave its caret and text as they were. Inside an opacity group that keeps two items or
 * more (grouped) its record is repeated in place, also when the caret or the focus ring comes or goes. */
static void unrecorded_control(const char *html, const char *id, bool grouped)
{
    const int path = grouped ? P_PATCH : P_CTX;
    rig r;
    ctl_open(&r, html, id, "ab");
    ctl_set(&r, id, "ab", true, false);
    embi_paint_cache_touch(r.c, EMBI_TOUCH_FOCUSED);
    EMB_CHECK(expect_path(&r, path, "caret off"));
    ctl_set(&r, id, "ab", true, true);
    embi_paint_cache_touch(r.c, EMBI_TOUCH_FOCUSED);
    EMB_CHECK(expect_path(&r, path, "caret on"));
    ctl_set(&r, id, "abcd", true, true);
    embi_paint_cache_touch(r.c, EMBI_TOUCH_CONTROLS);
    EMB_CHECK(expect_path(&r, path, "typed text"));
    ctl_set(&r, id, "abcd", false, false);
    embi_paint_cache_touch(r.c, EMBI_TOUCH_CONTROLS);
    EMB_CHECK(expect_path(&r, path, "focus lost"));
    rig_close(&r);
}

EMB_TEST(a_control_inside_an_opacity_group_is_patched_on_a_tick)
{
    embi_incr_set_verify(1); /* every update is compared with a full build by the engine itself */
    unrecorded_control("<style>body{margin:0} input{display:block;width:200px}</style><div style='opacity:.9'><input id=u value=ab></div>"
                       "<input id=v value=cd>",
                       "u", true); /* the group is recorded and keeps the field and #v's items around the edit */
}

EMB_TEST(a_control_with_an_opacity_of_its_own_is_built_by_context_on_a_tick)
{
    unrecorded_control("<style>body{margin:0} input{display:block;width:200px}</style><input id=u value=ab style='opacity:.6'>"
                       "<input id=v value=cd>",
                       "u", false);
}

EMB_TEST(a_control_with_a_filter_is_rebuilt_in_full_on_a_tick)
{
    /* a filter group keeps the list from being edited at all */
    rig r;
    ctl_open(&r, "<style>body{margin:0} input{display:block;width:200px}</style><input id=u value=ab style='filter:grayscale(50%)'>", "u",
             "ab");
    ctl_set(&r, "u", "ab", true, false);
    embi_paint_cache_touch(r.c, EMBI_TOUCH_FOCUSED);
    EMB_CHECK(expect_path(&r, P_FULL, "caret off"));
    rig_close(&r);
}

EMB_TEST(a_failed_patch_leaves_the_touch_and_the_control_text_for_the_build_that_follows)
{
    rig r;
    ctl_open(&r,
             "<style>body{margin:0} .r{color:#f00} input{display:block;width:200px}</style><div id=g style='opacity:.5'><p id=gp>in a "
             "group</p></div><input id=m value=ab><p id=pp>plain</p>",
             "m", "ab");
    /* the value of the control changed and a child of the group got a color: the patch cannot do the second, and gives the
     * whole frame to the build that follows, which must still repaint the control (its touch) */
    ctl_set(&r, "m", "abXY", true, true);
    embi_paint_cache_touch(r.c, EMBI_TOUCH_CONTROLS);
    set_class(&r.h, "gp", "r");
    EMB_CHECK(expect_path(&r, P_CTX, "group child and a control value"));
    /* the lists that come after are right and patched again: the failed attempt left nothing behind */
    ctl_set(&r, "m", "ab", true, false);
    embi_paint_cache_touch(r.c, EMBI_TOUCH_CONTROLS);
    EMB_CHECK(expect_path(&r, P_PATCH, "the value back"));
    set_class(&r.h, "pp", "r");
    EMB_CHECK(expect_path(&r, P_PATCH, "a plain element"));
    ctl_set(&r, "m", "ab", true, true);
    embi_paint_cache_touch(r.c, EMBI_TOUCH_FOCUSED);
    EMB_CHECK(expect_path(&r, P_PATCH, "the caret"));
    rig_close(&r);
}

EMB_TEST(a_table_cell_is_built_by_context)
{
    const char *page = "<style>body{margin:0} td{padding:2px} .b{background-color:#9cf} .r{color:#f00}</style>"
                       "<table><tr><td id=c1>one</td><td id=c2>two</td></tr></table><div id=after>after</div>";
    const mstep st[] = {{"c1", "b", P_CTX}, {"c2", "r", P_CTX}, {"c1", "", P_CTX}, {"after", "r", P_PATCH}};
    run_page(page, st, sizeof st / sizeof st[0]);
}

EMB_TEST(a_shape_inside_an_svg_is_never_patched_with_a_stale_picture)
{
    const char *page = "<style>body{margin:0} .f{fill:#f00} .s{stroke:#0a0;stroke-width:3}</style>"
                       "<svg id=sv width=40 height=40 viewBox='0 0 40 40'><path id=pa d='M4 4 L36 4 L20 36 Z' fill='#00f'/>"
                       "<circle id=ci cx=20 cy=20 r=6 fill='#ff0'/></svg><div id=after>after</div>";
    /* a shape has no box of its own: a change of its style is a change of the svg's content, which the layout takes (the
     * fragments are made again), so the list is built in full and never patched with a stale picture */
    const mstep st[] = {{"pa", "f", P_FULL}, {"ci", "s", P_FULL}, {"pa", "", P_FULL}};
    run_page(page, st, sizeof st / sizeof st[0]);
}

EMB_TEST(the_generated_content_of_an_element_follows_its_hover)
{
    const char *page = "<style>body{margin:0} .x::before{content:'pre '} .x::after{content:' post'} .x.h::before{color:#f00}"
                       ".x.h::after{color:#00f;background-color:#ff0} .x{display:block}</style>"
                       "<div id=px class=x>middle</div><div id=py class=x>other</div>";
    const mstep st[] = {{"px", "x h", P_PATCH}, {"px", "x", P_PATCH}, {"py", "x h", P_PATCH}, {"py", "x", P_PATCH}};
    run_page(page, st, sizeof st / sizeof st[0]);
}

/* How many entries the list names in each side table. */
typedef struct tcount {
    uint32_t clips, xforms, stops, shadows, runs, paths, items;
} tcount;

static tcount tcount_of(const embi_dl *l)
{
    return (tcount){l->clips.len, l->xforms.len, l->stops.len, l->shadows.len, l->runs.len, l->paths.len, l->items.len};
}

EMB_TEST(the_side_tables_do_not_grow_with_the_hover_of_an_element_that_keeps_its_gradient_shadow_and_path)
{
    const char *page =
        "<style>body{margin:0} div{margin:0} #gb{width:120px;height:30px;background-image:linear-gradient(#f00,#00f);"
        "box-shadow:0 2px 6px #333;border-radius:6px;color:#000} #gb.h{color:#fff;background-color:#ddd}"
        "#sv{display:block;color:#080} #sv.h{color:#f80}</style>"
        "<div id=gb>text</div>"
        "<svg id=sv width=40 height=40 viewBox='0 0 40 40'><path d='M4 4 L36 4 L20 36 Z' fill='currentColor' stroke='#00f' "
        "stroke-width='2'/></svg>";
    rig r;
    rig_open(&r, page);
    tcount base = tcount_of(&r.list);
    EMB_CHECK(base.stops > 0 && base.shadows > 0);
    /* without SVG support the svg has no box, so the list has no path */
#if EMBER_SVG
    EMB_CHECK(base.paths > 0);
#endif
    for (int i = 0; i < 20; i++) {
        const bool on = i % 2 == 0;
        set_class(&r.h, "gb", on ? "h" : "");
        if (!expect_path(&r, P_PATCH, "the gradient box")) {
            break;
        }
        set_class(&r.h, "sv", on ? "h" : "");
        if (!expect_path(&r, P_PATCH, "the svg")) {
            break;
        }
    }
    const tcount now = tcount_of(&r.list);
    EMB_CHECK_EQ_INT(now.clips, base.clips);
    EMB_CHECK_EQ_INT(now.xforms, base.xforms);
    EMB_CHECK_EQ_INT(now.stops, base.stops);
    EMB_CHECK_EQ_INT(now.shadows, base.shadows);
    EMB_CHECK_EQ_INT(now.paths, base.paths);
    EMB_CHECK_EQ_INT(now.runs, base.runs);
    EMB_CHECK_EQ_INT(now.items, base.items);
    rig_close(&r);
}

EMB_TEST(a_clip_or_a_first_line_that_changes_is_never_patched_with_the_old_picture)
{
    /* The record of a call remembers what made it unsafe to repeat alone (a ::first-line gives the text of the block its color,
     * which the block's own call does not paint). Changing a clip or a first-line is a layout change in the engine today, so
     * these steps are built in full and must never be patched with the old picture; the flag is kept on the record in case a
     * style change of them becomes paint only. */
    const char *page = "<style>body{margin:0} #ab{position:absolute;left:100px;top:0;width:50px;height:50px;background-color:#00f;"
                       "clip:rect(0,20px,20px,0)} #ab.n{clip:auto} #fl{margin:60px 0 0 0;width:200px}"
                       "#fl.l::first-line{color:#f00;font-weight:bold} #fl.m::first-line{color:#00f;font-weight:bold} .r{color:#0a0}</style>"
                       "<div id=ab>abs</div><p id=fl class=l>a first line of a paragraph that goes on and on and on and on and on "
                       "and on to wrap over several lines of text in this narrow block</p><div id=after>after</div>";
    const mstep st[] = {{"ab", "n", P_FULL}, {"ab", "", P_FULL}, {"after", "r", P_PATCH}, {"fl", "l m", P_FULL}, {"fl", "l", P_FULL},
                        {"after", "", P_PATCH}};
    run_page(page, st, sizeof st / sizeof st[0]);
}

EMB_TEST(a_repeat_that_makes_a_scroll_container_leaves_the_tables_as_they_were)
{
    /* a control repainted by a touch makes its scrolling parts; the patch keeps what it can and cuts the rest back, so the
     * master and the list stay the same size and the patches go on */
    rig r;
    ctl_open(&r,
             "<style>body{margin:0} textarea{display:block;width:120px;height:40px} button{display:block} .h{color:#f00}</style>"
             "<textarea id=ta>one\ntwo\nthree\nfour\nfive\nsix\nseven\neight</textarea><button id=bt>go</button>",
             "ta", "one\ntwo\nthree\nfour\nfive\nsix\nseven\neight");
    for (int i = 0; i < 4; i++) {
        ctl_set(&r, "ta", "one\ntwo\nthree\nfour\nfive\nsix\nseven\neight", true, i % 2 == 0);
        embi_paint_cache_touch(r.c, EMBI_TOUCH_CONTROLS);
        const int path = frame_path(&r.h, r.c, &r.list, &r.len, &r.items);
        EMB_CHECK(path == P_PATCH || path == P_CTX);
        EMB_CHECK(equals_full(&r.h, &r.list, r.len));
        set_class(&r.h, "bt", i % 2 == 0 ? "h" : "");
        EMB_CHECK(expect_path(&r, P_PATCH, "a button after a touch of the textarea"));
    }
    rig_close(&r);
}

EMB_TEST(a_scroll_container_that_is_hovered_is_patched_or_built_by_context)
{
    const char *page =
        "<style>body{margin:0} #sc{overflow:auto;width:120px;height:60px;box-shadow:0 2px 6px #000;background-color:#eee;"
        "border:2px solid #888;border-radius:4px} #sc.h{background-color:#cdf;border-color:#00f} #in{height:200px;background-color:#fed}"
        " #in.h{background-color:#dfe} #after.h{color:#f00} #sl{overflow:scroll;width:100px;height:50px;"
        "background:linear-gradient(#f00,#00f) local;box-shadow:inset 0 0 5px #000,0 3px 8px #333} #sl.h{background-color:#ff0;"
        "box-shadow:inset 0 0 5px #00f,0 3px 8px #333}</style><div id=sc><div id=in>content</div></div>"
        "<div id=sl><div style='height:300px'>local</div></div><div id=after>after</div>";
    const mstep st[] = {{"sc", "h", P_PATCH}, {"sc", "", P_PATCH}, {"in", "h", P_PATCH}, {"in", "", P_PATCH}, {"sl", "h", P_PATCH},
                        {"sl", "", P_PATCH}, {"after", "h", P_PATCH}};
    run_page(page, st, sizeof st / sizeof st[0]);
}

/* The scroll container fragment of the element with the given id (the first one in the tree). */
static embi_frag *scroller_of(const ph *h, const char *id)
{
    embi_element *el = ph_id((ph *)(uintptr_t)h, id);
    embi_frag *stack[64];
    uint32_t n = 0;
    stack[n++] = (embi_frag *)(uintptr_t)embi_layout_root(h->eng, h->doc);
    while (n > 0) {
        embi_frag *f = stack[--n];
        if (f->kind == EMBI_FK_BOX && f->box != nullptr && f->box->el == el && (f->flags & EMBI_FF_SCROLL) != 0) {
            return f;
        }
        for (embi_frag *k = (embi_frag *)(uintptr_t)embi_frag_first(f); k != nullptr && n < 64; k = k->next) {
            stack[n++] = k;
        }
    }
    return nullptr;
}

EMB_TEST(a_scrolled_container_is_patched_at_its_offset)
{
    rig r;
    rig_open(&r,
             "<style>body{margin:0} #sl{overflow:scroll;width:100px;height:50px;background:linear-gradient(#f00,#00f) local;"
             "box-shadow:0 3px 8px #333} #sl.h{background-color:#ff0} #in{height:300px} #in.h{color:#f00}</style>"
             "<div id=sl><div id=in>local</div></div>");
    embi_frag *f = scroller_of(&r.h, "sl");
    EMB_REQUIRE(f != nullptr);
    embi_paint_cfg cfg = cfg800();
    EMB_CHECK(embi_paint_scroll_by(r.h.eng, r.h.doc, f, 0.0f, 37.0f, false, 800.0f, 600.0f));
    (void)embi_layout_document(r.h.eng, r.h.doc);
    embi_paint_document_incr(r.c, &r.list, r.h.eng, r.h.doc, &cfg, true); /* the list for the offset */
    r.len = r.list.items.len;
    const mstep st[] = {{"sl", "h", P_PATCH}, {"in", "h", P_PATCH}, {"sl", "", P_PATCH}, {"in", "", P_PATCH}};
    for (size_t i = 0; i < sizeof st / sizeof st[0]; i++) {
        set_class(&r.h, st[i].id, st[i].cls);
        if (!expect_path(&r, st[i].want, "a scrolled container and its content")) {
            break;
        }
    }
    rig_close(&r);
}

/* A focused control in a context whose content a group wraps (a blend, a backdrop filter): its items have no record. */
static void isolated_control(const char *html)
{
    rig r;
    ctl_open(&r, html, "m", "ab");
    ctl_set(&r, "m", "ab", true, false);
    embi_paint_cache_touch(r.c, EMBI_TOUCH_FOCUSED);
    /* A group that wraps the context's items counts in the list's filtered-item total, which keeps the list from being edited
     * at all (the master is not usable for a patch or a context rebuild), so the frame is a full build. The records the group
     * drops are marked unrecorded as well, in case that rule is relaxed. */
    const int caret_path = frame_path(&r.h, r.c, &r.list, &r.len, &r.items);
    EMB_CHECK(caret_path == P_FULL);
    EMB_CHECK(equals_full(&r.h, &r.list, r.len));
    ctl_set(&r, "m", "abcd", true, true);
    embi_paint_cache_touch(r.c, EMBI_TOUCH_CONTROLS);
    const int text_path = frame_path(&r.h, r.c, &r.list, &r.len, &r.items);
    EMB_CHECK(text_path == P_FULL);
    EMB_CHECK(equals_full(&r.h, &r.list, r.len));
    rig_close(&r);
}

EMB_TEST(a_control_in_a_blend_isolated_context_is_never_patched_with_no_edit)
{
    isolated_control("<style>body{margin:0} input{display:block;width:200px}</style><div style='position:relative;z-index:1'>"
                     "<input id=m value=ab><div style='mix-blend-mode:multiply'>x</div></div>");
}

EMB_TEST(a_control_in_a_backdrop_filter_context_is_never_patched_with_no_edit)
{
    isolated_control("<style>body{margin:0} input{display:block;width:200px}</style><div style='position:relative;z-index:1;"
                     "isolation:isolate'><input id=m value=ab><div style='backdrop-filter:blur(2px);height:10px'>x</div></div>");
}

EMB_TEST(a_background_attachment_set_by_a_hover_keeps_the_scroll_of_the_list_rigid)
{
    rig r;
    rig_open(&r,
             "<style>body{margin:0} #sl{overflow:scroll;width:100px;height:50px;background:linear-gradient(#f00,#00f)}"
             "#sl.s{background-attachment:local} #in{height:300px}</style><div id=sl><div id=in>content</div></div>");
    set_class(&r.h, "sl", "s");
    const int path = frame_path(&r.h, r.c, &r.list, &r.len, &r.items);
    EMB_CHECK(path == P_PATCH || path == P_CTX);
    EMB_CHECK(equals_full(&r.h, &r.list, r.len));
    /* then a pure scroll: the list must be made again, not moved (the background scrolls with the content) */
    embi_frag *f = scroller_of(&r.h, "sl");
    EMB_REQUIRE(f != nullptr);
    embi_paint_cfg cfg = cfg800();
    EMB_CHECK(embi_paint_scroll_by(r.h.eng, r.h.doc, f, 0.0f, 20.0f, false, 800.0f, 600.0f));
    (void)embi_layout_document(r.h.eng, r.h.doc);
    embi_scroll_damage dmg;
    const int sr = embi_paint_document_scroll(r.c, &r.list, r.len, r.h.eng, r.h.doc, &cfg, &dmg);
    if (sr == 0) {
        embi_paint_document_incr(r.c, &r.list, r.h.eng, r.h.doc, &cfg, true);
        r.len = r.list.items.len;
    } else {
        r.len = r.list.items.len;
    }
    EMB_CHECK(sr != 2); /* a rigid list is not retargeted */
    EMB_CHECK(equals_full(&r.h, &r.list, r.len));
    rig_close(&r);
}

EMB_TEST(a_hover_in_a_scroller_inside_a_scrolled_scroller_and_after_a_retarget_is_patched)
{
    rig r;
    rig_open(&r,
             "<style>body{margin:0} #o{overflow:scroll;width:200px;height:100px;box-shadow:0 2px 4px #000} #i{overflow:scroll;"
             "width:150px;height:60px;margin-top:20px;background-color:#eee} #i.h{background-color:#cdf} #o.h{border-color:#f00}"
             " #ib{height:200px;width:100px} #ib.h{color:#f00} #ob{height:400px}</style>"
             "<div id=o><div id=i><div id=ib>deep</div></div><div id=ob>tall</div></div>");
    embi_paint_cfg cfg = cfg800();
    embi_frag *fo = scroller_of(&r.h, "o");
    embi_frag *fi = scroller_of(&r.h, "i");
    EMB_REQUIRE(fo != nullptr && fi != nullptr);
    EMB_CHECK(embi_paint_scroll_by(r.h.eng, r.h.doc, fo, 0.0f, 30.0f, false, 800.0f, 600.0f));
    EMB_CHECK(embi_paint_scroll_by(r.h.eng, r.h.doc, fi, 0.0f, 25.0f, false, 800.0f, 600.0f));
    (void)embi_layout_document(r.h.eng, r.h.doc);
    embi_paint_document_incr(r.c, &r.list, r.h.eng, r.h.doc, &cfg, true);
    r.len = r.list.items.len;
    EMB_CHECK(equals_full(&r.h, &r.list, r.len));
    const mstep st[] = {{"i", "h", P_PATCH}, {"ib", "h", P_PATCH}, {"i", "", P_PATCH}, {"ib", "", P_PATCH}};
    for (size_t k = 0; k < sizeof st / sizeof st[0]; k++) {
        set_class(&r.h, st[k].id, st[k].cls);
        if (!expect_path(&r, st[k].want, "nested scrolled scrollers")) {
            break;
        }
    }
    /* a scroll that retargets the list, then a hover on what moved */
    EMB_CHECK(embi_paint_scroll_by(r.h.eng, r.h.doc, fi, 0.0f, 10.0f, false, 800.0f, 600.0f));
    (void)embi_layout_document(r.h.eng, r.h.doc);
    embi_scroll_damage dmg;
    const int sr = embi_paint_document_scroll(r.c, &r.list, r.len, r.h.eng, r.h.doc, &cfg, &dmg);
    EMB_CHECK(sr == 2);
    r.len = r.list.items.len;
    EMB_CHECK(equals_full(&r.h, &r.list, r.len));
    set_class(&r.h, "i", "h");
    EMB_CHECK(expect_path(&r, P_PATCH, "a hover after the retarget"));
    set_class(&r.h, "ib", "h");
    EMB_CHECK(expect_path(&r, P_PATCH, "the content after the retarget"));
    rig_close(&r);
}

EMB_TEST(the_coverage_check_is_exact_when_rects_overlap)
{
    /* two copies of one rect have the area of a rect twice as big: a sum of areas would call the gap covered */
    const embi_drect have[] = {{0, 0, 10, 10}, {0, 0, 10, 10}};
    const embi_drect want_gap = {0, 0, 10, 20};
    EMB_CHECK(!embi_drect_covered(&want_gap, have, 2));
    const embi_drect inside = {2, 2, 8, 8};
    EMB_CHECK(embi_drect_covered(&inside, have, 2));
    /* an L of two overlapping rects covers a rect across their join and leaves the corner open */
    const embi_drect l[] = {{0, 0, 10, 4}, {0, 0, 4, 10}, {2, 2, 6, 6}};
    const embi_drect join = {0, 0, 6, 6}, corner = {0, 0, 10, 10};
    EMB_CHECK(embi_drect_covered(&join, l, 3));
    EMB_CHECK(!embi_drect_covered(&corner, l, 3));
}

/* A change of the color of an element alone does not repeat the box it paints when nothing the box paints reads the color: the
 * counter of the skips says so, so that a build that never skips (and repeats every box) fails here and not only in its speed.
 * An element whose border, outline, shadow or background takes currentcolor repeats it. */
EMB_TEST(a_color_only_change_skips_the_box_that_does_not_read_it)
{
    static const char *const page =
        "<style>div{padding:6px;margin:3px} .cr{color:#c00} .cb{color:#00c}"
        "#plain{background-color:#fed} #brd{border:3px solid} #shd{box-shadow:3px 3px 4px} #bgc{background-color:currentcolor}</style>"
        "<div id=plain>plain text</div><div id=brd>border</div><div id=shd>shadow</div><div id=bgc>background</div>";
    static const struct {
        const char *id;
        bool skips; /* the box record is left as it is */
    } els[] = {{"plain", true}, {"brd", false}, {"shd", false}, {"bgc", false}};
    rig r;
    rig_open(&r, page);
    for (size_t i = 0; i < sizeof els / sizeof els[0]; i++) {
        for (int k = 0; k < 4; k++) {
            const uint64_t before = embi_paint_cache_color_skips(r.c);
            set_class(&r.h, els[i].id, (k & 1) == 0 ? "cr" : "cb");
            if (!expect_path(&r, P_PATCH, els[i].id)) {
                break;
            }
            const uint64_t skipped = embi_paint_cache_color_skips(r.c) - before;
            if (els[i].skips ? skipped == 0 : skipped != 0) {
                SDL_Log("  #%s: %u box records skipped", els[i].id, (unsigned)skipped);
            }
            EMB_CHECK(els[i].skips ? skipped >= 1 : skipped == 0);
        }
    }
    rig_close(&r);
}

/* The text of a control is shaped by the cache and a plain build shapes its own, so the lists are compared by what they draw (see
 * same_loose). A control whose color changes is repainted whole: its box is not skipped, and the text is as a full build has it. */
EMB_TEST(a_color_only_change_of_an_input_repaints_the_control_and_its_text)
{
    static const char *const page =
        "<style>div{margin:3px} .cr{color:#c00} .cb{color:#00c} input{width:120px;border:0;background-color:#eef;outline:0}</style>"
        "<div>before</div><input id=i value=\"typed text\"><input id=e><div>after</div>";
    rig r;
    rig_open(&r, page);
    for (int k = 0; k < 6; k++) {
        const uint64_t before = embi_paint_cache_color_skips(r.c);
        set_class(&r.h, "i", (k & 1) == 0 ? "cr" : "cb");
        const int got = frame_path(&r.h, r.c, &r.list, &r.len, &r.items);
        EMB_CHECK(got != P_FULL);
        EMB_CHECK(r.list.own_runs.len == 0); /* the control text stays the cache's */
        EMB_CHECK(equals_full(&r.h, &r.list, r.len));
        EMB_CHECK_EQ_INT((int)(embi_paint_cache_color_skips(r.c) - before), 0);
    }
    /* and the other control, with no value, and back to no class */
    set_class(&r.h, "e", "cr");
    EMB_CHECK(frame_path(&r.h, r.c, &r.list, &r.len, &r.items) != P_FULL);
    EMB_CHECK(equals_full(&r.h, &r.list, r.len));
    set_class(&r.h, "i", "");
    set_class(&r.h, "e", "");
    EMB_CHECK(frame_path(&r.h, r.c, &r.list, &r.len, &r.items) != P_FULL);
    EMB_CHECK(equals_full(&r.h, &r.list, r.len));
    rig_close(&r);
}

EMB_TEST_MAIN()
