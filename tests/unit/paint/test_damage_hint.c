/*
 * The damage of two lists with the runs a build copied from the old one as a hint (embi_damage_compute_hinted): an item of a run
 * that is the same as its old item takes the old hash and is matched without being hashed or aligned (the counter hinted says
 * how many). Every damage is compared with the compare without the hint (embi_damage_compute_kept): the same rects and the same
 * hashes kept for the next compare, and it covers the exact damage (embi_damage_compute_exact). Then pages built by the paint
 * cache keeping parts across layouts, where the runs come from the build (embi_paint_cache_copied_runs), with the changes that
 * must not be taken as equal: a clip, a transform, a scroll offset, a stacking order, an image's content, a box moved without
 * changing size.
 */
#include "paint_harness.h"

#include "base/base.h"
#include "dom/dstr.h"
#include "layout/box.h"
#include "layout/fragment.h"
#include "paint/damage.h"
#include "paint/paint_int.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { VW = 800, VH = 600 };

static embi_str S(const char *s)
{
    return (embi_str){s, (uint32_t)strlen(s)};
}

/* A fill at (x, y, w, h) in transform xf under clip. */
static embi_ditem fill_at(float x, float y, float w, float h, uint32_t rgba, uint32_t xf, uint32_t clip)
{
    embi_ditem it;
    memset(&it, 0, sizeof it);
    it.kind = EMBI_DI_FILL;
    it.rect[0] = x;
    it.rect[1] = y;
    it.rect[2] = w;
    it.rect[3] = h;
    for (int q = 0; q < 4; q++) {
        it.colors[q] = rgba;
    }
    it.xform = xf;
    it.clip = clip;
    return it;
}

static uint32_t clip_at(embi_dl *d, float x, float y, float w, float h, uint32_t parent)
{
    embi_dclip k = {{x, y, w, h}, {0, 0, 0, 0}, 0, parent};
    embi_vec_push(&d->clips, k);
    return d->clips.len - 1;
}

static uint32_t xform_at(embi_dl *d, float tx, float ty)
{
    embi_dxform x = {{1, 0, 0, 1, tx, ty}, 0};
    embi_vec_push(&d->xforms, x);
    return d->xforms.len - 1;
}

/* A grid of n fills, 30 x 20 each, from index 0, the first a page background. */
static void grid(embi_dl *d, uint32_t n, uint32_t xf, uint32_t clip)
{
    embi_vec_push(&d->items, fill_at(0, 0, VW, VH, PH_WHITE, 0, 0));
    for (uint32_t i = 1; i < n; i++) {
        const float x = (float)(i % 20u) * 38.0f + 4.0f, y = (float)(i / 20u) * 26.0f + 4.0f;
        embi_vec_push(&d->items, fill_at(x, y, 30, 20, 0xFF000000u | (i * 0x010203u), xf, clip));
    }
}

static bool covers_exact(const embi_damage *dmg, const embi_damage *ex)
{
    if (dmg->full) {
        return true;
    }
    for (uint32_t i = 0; i < ex->rects.len; i++) {
        if (!embi_drect_covered(&ex->rects.data[i], dmg->rects.data, dmg->rects.len)) {
            return false;
        }
    }
    return true;
}

static int cmp_drect(const void *x, const void *y)
{
    return memcmp(x, y, sizeof(embi_drect));
}

/* Whether a and b damage the same rects (in any order) and keep the same hashes. */
static bool same_damage(const embi_damage *a, const embi_damage *b)
{
    enum { MAXR = 64 };
    if (a->full != b->full || a->any != b->any || a->area != b->area || a->rects.len != b->rects.len ||
        a->rects.len > MAXR || a->item_hash.len != b->item_hash.len || a->hash_valid != b->hash_valid) {
        return false;
    }
    embi_drect ra[MAXR], rb[MAXR];
    const uint32_t n = a->rects.len;
    if (n > 0) {
        memcpy(ra, a->rects.data, n * sizeof ra[0]);
        memcpy(rb, b->rects.data, n * sizeof rb[0]);
        qsort(ra, n, sizeof ra[0], cmp_drect);
        qsort(rb, n, sizeof rb[0], cmp_drect);
    }
    return (n == 0 || memcmp(ra, rb, n * sizeof ra[0]) == 0) &&
           (a->item_hash.len == 0 ||
            memcmp(a->item_hash.data, b->item_hash.data, a->item_hash.len * sizeof *a->item_hash.data) == 0);
}

/* The damage from prev to cur with the runs, and without them, each after a compare that kept the hashes of prev (as a view
 * does frame after frame). Returns the items matched through the runs; *same is whether the two damages are the same, *covers
 * whether the hinted one covers the exact damage. */
static uint32_t hint_vs_slow(const embi_dl *prev, const embi_dl *cur, const embi_damage_run *runs, uint32_t nruns, bool *same,
                             bool *covers)
{
    embi_damage h, s, ex;
    embi_damage_init(&h);
    embi_damage_init(&s);
    embi_damage_init(&ex);
    embi_damage_compute_kept(&h, prev, prev, 1.0f, VW, VH, false);
    embi_damage_compute_kept(&s, prev, prev, 1.0f, VW, VH, false);
    embi_damage_compute_hinted(&h, prev, cur, 1.0f, VW, VH, false, runs, nruns);
    embi_damage_compute_kept(&s, prev, cur, 1.0f, VW, VH, false);
    embi_damage_compute_exact(&ex, prev, cur, 1.0f, VW, VH);
    *same = same_damage(&h, &s);
    *covers = covers_exact(&h, &ex);
    if (!*same) {
        SDL_Log("  hinted: %u rects area %llu changed %u; without: %u rects area %llu changed %u", h.rects.len,
                (unsigned long long)h.area, h.changed, s.rects.len, (unsigned long long)s.area, s.changed);
    }
    const uint32_t n = h.hinted;
    EMB_CHECK(s.hinted == 0u);
    embi_damage_free(&h);
    embi_damage_free(&s);
    embi_damage_free(&ex);
    return n;
}

/* The runs say which items were copied: those that are the same are matched through them, an item inserted between two runs and
 * one changed inside a run are damaged, as without the runs. */
EMB_TEST(runs_match_copied_items_without_hashing_them)
{
    embi_dl a, b;
    embi_dl_init(&a);
    embi_dl_init(&b);
    grid(&a, 120, 0, 0);
    /* b: a's items 0..49, a new item, a's 50..119 with item 80 recolored */
    for (uint32_t i = 0; i < 50; i++) {
        embi_vec_push(&b.items, a.items.data[i]);
    }
    embi_vec_push(&b.items, fill_at(300, 500, 60, 40, PH_RED, 0, 0));
    for (uint32_t i = 50; i < 120; i++) {
        embi_vec_push(&b.items, a.items.data[i]);
    }
    b.items.data[81].colors[0] = PH_BLUE;
    const embi_damage_run runs[] = {{0, 0, 50}, {51, 50, 70}};
    bool same = false, covers = false;
    const uint32_t n = hint_vs_slow(&a, &b, runs, 2, &same, &covers);
    SDL_Log("120 items, one inserted, one changed: %u matched through the runs", n);
    EMB_CHECK(n == 119u && same && covers);
    /* no runs: nothing is matched through them, and the damage is the same */
    EMB_CHECK(hint_vs_slow(&a, &b, nullptr, 0, &same, &covers) == 0u && same && covers);
    embi_dl_free(&a);
    embi_dl_free(&b);
}

/* Runs that are wrong (another item than the one they name, items that moved), cross each other or leave a list are a hint
 * only: every pair is checked, and the damage is the one without them. */
EMB_TEST(wrong_crossing_or_outside_runs_give_the_damage_without_them)
{
    embi_dl a, b;
    embi_dl_init(&a);
    embi_dl_init(&b);
    grid(&a, 80, 0, 0);
    grid(&b, 80, 0, 0);
    for (uint32_t i = 40; i < 80; i++) {
        b.items.data[i].rect[0] += 2.0f; /* moved */
    }
    bool same = false, covers = false;
    /* off by one */
    const embi_damage_run shifted[] = {{0, 1, 79}};
    uint32_t n = hint_vs_slow(&a, &b, shifted, 1, &same, &covers);
    EMB_CHECK(n == 0u && same && covers);
    /* the moved items named as copied */
    const embi_damage_run all[] = {{0, 0, 80}};
    n = hint_vs_slow(&a, &b, all, 1, &same, &covers);
    EMB_CHECK(n == 40u && same && covers);
    /* a run that crosses the one before it, and one past the end of a list: not taken */
    const embi_damage_run bad[] = {{0, 0, 30}, {20, 20, 10}, {30, 10, 5}, {60, 70, 20}, {40, 40, 10}};
    n = hint_vs_slow(&a, &b, bad, 5, &same, &covers);
    EMB_CHECK(n == 30u && same && covers);
    embi_dl_free(&a);
    embi_dl_free(&b);
}

/* An item whose clip changed is the same where the clip does not cut it (the clip of a panel that grew around it), and not
 * where the clip cuts it now or did before; one whose transform moved is not the same. */
EMB_TEST(a_clip_that_cuts_or_a_new_transform_is_not_taken_as_the_same)
{
    embi_dl a, b;
    embi_dl_init(&a);
    embi_dl_init(&b);
    const uint32_t ka = clip_at(&a, 0, 0, 400, 300, 0);
    const uint32_t kb = clip_at(&b, 0, 0, 500, 300, 0); /* grew to the right: cuts none of the items */
    grid(&a, 60, 0, ka);
    grid(&b, 60, 0, kb);
    const embi_damage_run all[] = {{0, 0, 60}};
    bool same = false, covers = false;
    uint32_t n = hint_vs_slow(&a, &b, all, 1, &same, &covers);
    /* the items right of x 400 were cut away before: not the same */
    uint32_t cut = 0;
    for (uint32_t i = 1; i < 60; i++) {
        cut += a.items.data[i].rect[0] + a.items.data[i].rect[2] + 2.0f > 400.0f ? 1u : 0u;
    }
    SDL_Log("a clip grown by 100 px: %u of 60 items matched through the run (%u reach the old edge)", n, cut);
    EMB_CHECK(n == 60u - cut && same && covers);
    /* the clip shrinks to cut the first row's items in half */
    b.clips.data[kb].rect[2] = 200.0f;
    b.clips.data[kb].rect[3] = 14.0f;
    n = hint_vs_slow(&a, &b, all, 1, &same, &covers);
    EMB_CHECK(n < 30u && same && covers);
    /* a transform moves the items under it by a px */
    embi_dl c, e;
    embi_dl_init(&c);
    embi_dl_init(&e);
    const uint32_t xc = xform_at(&c, 0, 0), xe = xform_at(&e, 1, 0);
    grid(&c, 40, xc, 0);
    grid(&e, 40, xe, 0);
    n = hint_vs_slow(&c, &e, (const embi_damage_run[]){{0, 0, 40}}, 1, &same, &covers);
    EMB_CHECK(n == 1u && same && covers); /* the background only */
    /* the transform back where it was: the same */
    e.xforms.data[xe].m[4] = 0.0f;
    n = hint_vs_slow(&c, &e, (const embi_damage_run[]){{0, 0, 40}}, 1, &same, &covers);
    EMB_CHECK(n == 40u && same && covers);
    embi_dl_free(&a);
    embi_dl_free(&b);
    embi_dl_free(&c);
    embi_dl_free(&e);
}

/* An image item copied with the same table index but another URL is not the same. */
EMB_TEST(an_image_with_another_url_is_not_taken_as_the_same)
{
    embi_dl a, b;
    embi_dl_init(&a);
    embi_dl_init(&b);
    embi_pst pa, pb;
    memset(&pa, 0, sizeof pa);
    memset(&pb, 0, sizeof pb);
    pa.d = &a;
    pb.d = &b;
    grid(&a, 20, 0, 0);
    grid(&b, 20, 0, 0);
    embi_ditem ia = fill_at(100, 300, 64, 64, PH_WHITE, 0, 0), ib = ia;
    ia.kind = ib.kind = EMBI_DI_IMAGE;
    ia.aux = embi_pb_url(&pa, S("one.png"));
    ib.aux = embi_pb_url(&pb, S("two.png"));
    embi_vec_push(&a.items, ia);
    embi_vec_push(&b.items, ib);
    bool same = false, covers = false;
    uint32_t n = hint_vs_slow(&a, &b, (const embi_damage_run[]){{0, 0, 21}}, 1, &same, &covers);
    EMB_CHECK(n == 20u && same && covers);
    /* the same URL at another index of the table is the same */
    embi_dl c;
    embi_dl_init(&c);
    embi_pst pc;
    memset(&pc, 0, sizeof pc);
    pc.d = &c;
    grid(&c, 20, 0, 0);
    (void)embi_pb_url(&pc, S("other.png"));
    embi_ditem ic = ia;
    ic.aux = embi_pb_url(&pc, S("one.png"));
    embi_vec_push(&c.items, ic);
    n = hint_vs_slow(&a, &c, (const embi_damage_run[]){{0, 0, 21}}, 1, &same, &covers);
    EMB_CHECK(ic.aux != ia.aux && n == 21u && same && covers);
    embi_dl_free(&a);
    embi_dl_free(&b);
    embi_dl_free(&c);
}

/* ------------------------------------------------------------------ pages kept across layouts */

static const embi_paint_cfg k_cfg = {nullptr, nullptr, 0xFF1A73E8u, (float)VW, (float)VH, 1.0f};

static void set_attr(ph *h, const char *id, const char *name, const char *v)
{
    embi_element *el = ph_id(h, id);
    EMB_REQUIRE(el != nullptr);
    EMB_REQUIRE(embi_el_set_attribute(el, S(name), embi_dstr_from_utf8(h->doc->slab, S(v))) == EMBI_DOM_OK);
}

static bool equals_full(ph *h, const embi_dl *got)
{
    embi_dl fresh;
    embi_dl_init(&fresh);
    embi_paint_document(&fresh, h->eng, h->doc, &k_cfg);
    const bool eq = embi_dl_equal(got, &fresh);
    embi_dl_free(&fresh);
    return eq;
}

static const embi_frag *frag_of(const embi_frag *f, const embi_element *el)
{
    for (const embi_frag *k = embi_frag_first(f); k != nullptr; k = k->next) {
        if (k->kind == EMBI_FK_BOX && k->box != nullptr && k->box->el == el && k->box->pe == 0 && k->inl == 0) {
            return k;
        }
        if (k->kind != EMBI_FK_TEXT) {
            const embi_frag *r = frag_of(k, el);
            if (r != nullptr) {
                return r;
            }
        }
    }
    return nullptr;
}

/* Two panels side by side with a splitter between them (the left one's width moves), rows of text, borders and icons, a
 * clipping scroller, a transformed box, two overlapping positioned boxes and a gradient. */
static void panels_page(char *buf, size_t cap)
{
    size_t k = 0;
    k += (size_t)snprintf(
        buf + k, cap - k,
        "<style>body{margin:0} #top{display:flex;height:560px}"
        "#left{width:var(--w,240px);border:2px solid #888;overflow:hidden;flex:none}"
        "#split{width:4px;background:#444;flex:none} #right{flex:1;border:2px solid #888;overflow:hidden;min-width:0}"
        ".row{height:16px;border-bottom:1px solid #ccc;padding-left:4px;white-space:nowrap} .fw{width:200px}"
        ".ic{display:inline-block;width:10px;height:10px;background:#36c;margin-right:3px}"
        "#sc{overflow:auto;height:90px;width:90%%} #clip{overflow:hidden;width:200px;height:40px} #clip.n{width:60px}"
        "#tr{width:80px;height:20px;background:#c63} #tr.t{transform:translateX(3px)} #tr.r{transform:rotate(2deg)}"
        "#st{position:relative;height:60px} .p{position:absolute;top:0;width:60px;height:40px}"
        "#p1{left:0;background:#0a0;z-index:1} #p2{left:30px;background:#a00;z-index:2} #p1.up{z-index:3}"
        "#gr{height:20px;background:linear-gradient(90deg,#fff,#00f)} #gr.g{background:linear-gradient(90deg,#fff,#f00)}"
        "#mv{position:relative;left:0;width:50px;height:12px;background:#999} #mv.m{left:7px}</style>"
        "<div id=top><div id=left><div id=inner style='width:200px'>");
    for (int i = 0; i < 14; i++) {
        k += (size_t)snprintf(buf + k, cap - k, "<div class='row fw'><span class=ic></span>file %d</div>", i);
    }
    k += (size_t)snprintf(buf + k, cap - k, "</div><div id=clip><div class=row>clipped content that runs on</div></div>"
                                            "</div><div id=split></div><div id=right><div id=sc>");
    for (int i = 0; i < 12; i++) {
        k += (size_t)snprintf(buf + k, cap - k, "<div class=row>scrolled line %d</div>", i);
    }
    k += (size_t)snprintf(buf + k, cap - k,
                          "</div><div id=tr></div><div id=st><div id=p1 class=p></div><div id=p2 class=p></div></div>"
                          "<div id=gr></div><div id=mv></div>");
    for (int i = 0; i < 10; i++) {
        k += (size_t)snprintf(buf + k, cap - k, "<div class=row><span class=ic></span>line %d of the right panel</div>", i);
    }
    (void)snprintf(buf + k, cap - k, "</div></div>");
}

/* The view's way: two lists, the one on screen and the one built, swapped after each frame, one damage kept across frames. */
typedef struct pview {
    embi_dl dl[2];
    uint32_t cur;
    embi_damage h, s; /* with the runs, and without them */
    uint32_t hinted, frames, differ;
} pview;

/* Builds the next list keeping parts, and checks it and its damage. */
static void pview_frame(ph *h, embi_paint_cache *c, pview *v, const char *what)
{
    (void)embi_layout_document(h->eng, h->doc);
    embi_paint_cache_keep_next(c, true);
    const uint32_t next = 1u - v->cur;
    embi_dl *prev = &v->dl[v->cur], *out = &v->dl[next];
    embi_paint_document_incr(c, out, h->eng, h->doc, &k_cfg, false);
    if (!equals_full(h, out)) {
        EMB_CHECK(false);
        SDL_Log("%s: the list differs from a full build", what);
    }
    const embi_damage_run *runs = nullptr;
    uint32_t nruns = 0;
    const bool have = embi_paint_cache_copied_runs(c, &runs, &nruns);
    embi_damage_compute_hinted(&v->h, prev, out, 1.0f, VW, VH, false, have ? runs : nullptr, nruns);
    embi_damage_compute_kept(&v->s, prev, out, 1.0f, VW, VH, false);
    embi_damage ex;
    embi_damage_init(&ex);
    embi_damage_compute_exact(&ex, prev, out, 1.0f, VW, VH);
    if (!covers_exact(&v->h, &ex)) {
        EMB_CHECK(false);
        SDL_Log("%s: the damage with the runs misses a changed px", what);
    }
    /* the hashes kept for the next compare are those of the new list, as without the runs */
    EMB_CHECK(v->h.hash_valid == v->s.hash_valid && v->h.item_hash.len == v->s.item_hash.len &&
              (v->h.item_hash.len == 0 ||
               memcmp(v->h.item_hash.data, v->s.item_hash.data, v->h.item_hash.len * sizeof *v->h.item_hash.data) == 0));
    if (!same_damage(&v->h, &v->s)) {
        v->differ++;
        SDL_Log("%s: with the runs %u rects %llu px, without %u rects %llu px", what, v->h.rects.len,
                (unsigned long long)v->h.area, v->s.rects.len, (unsigned long long)v->s.area);
    }
    EMB_CHECK(!v->h.full || v->s.full);
    EMB_CHECK(v->h.area <= v->s.area + v->s.area / 8u);
    v->hinted += v->h.hinted;
    v->frames++;
    embi_damage_free(&ex);
    v->cur = next;
}

EMB_TEST(kept_builds_damage_what_changed_with_their_runs)
{
    static char page[16384];
    panels_page(page, sizeof page);
    ph h = ph_make_cfg(page, "", &k_cfg);
    embi_paint_cache *c = embi_paint_cache_create();
    pview v;
    memset(&v, 0, sizeof v);
    embi_dl_init(&v.dl[0]);
    embi_dl_init(&v.dl[1]);
    embi_damage_init(&v.h);
    embi_damage_init(&v.s);
    embi_paint_cache_keep_next(c, true);
    (void)embi_layout_document(h.eng, h.doc);
    embi_paint_document_incr(c, &v.dl[0], h.eng, h.doc, &k_cfg, false);
    embi_damage_compute_kept(&v.h, nullptr, &v.dl[0], 1.0f, VW, VH, true);
    embi_damage_compute_kept(&v.s, nullptr, &v.dl[0], 1.0f, VW, VH, true);
    pview_frame(&h, c, &v, "nothing changed");
    EMB_CHECK(!v.h.any);
    /* the drag: the splitter moves a few px each frame */
    char w[64];
    for (int i = 1; i <= 8; i++) {
        snprintf(w, sizeof w, "--w:%dpx", 240 + i * 3);
        set_attr(&h, "left", "style", w);
        pview_frame(&h, c, &v, w);
        EMB_CHECK(v.h.any);
    }
    const uint32_t drag_hinted = v.hinted;
    /* the changes that must not be taken as equal, each then undone */
    static const struct {
        const char *id, *on, *off, *what;
    } steps[] = {
        {"clip", "n", "", "a clip that cuts its content"},
        {"tr", "t", "", "a transform"},
        {"tr", "r", "", "another transform"},
        {"p1", "p up", "p", "a stacking order"},
        {"gr", "g", "", "an image's content (a gradient)"},
        {"mv", "m", "", "a box moved without changing size"},
    };
    for (size_t i = 0; i < sizeof steps / sizeof steps[0]; i++) {
        set_attr(&h, steps[i].id, "class", steps[i].on);
        pview_frame(&h, c, &v, steps[i].what);
        EMB_CHECK(v.h.any);
        set_attr(&h, steps[i].id, "class", steps[i].off);
        pview_frame(&h, c, &v, steps[i].what);
        EMB_CHECK(v.h.any);
    }
    /* a scroll offset */
    embi_frag *sf = (embi_frag *)(uintptr_t)frag_of(embi_layout_root(h.eng, h.doc), ph_id(&h, "sc"));
    EMB_REQUIRE(sf != nullptr);
    embi_layout_frag_set_scroll(h.eng, h.doc, sf, 0.0f, 13.0f);
    pview_frame(&h, c, &v, "a scroll offset");
    EMB_CHECK(v.h.any);
    SDL_Log("%u kept builds: %u items matched through the runs (%u in the drag), %u damages other than without the runs",
            v.frames, v.hinted, drag_hinted, v.differ);
    EMB_CHECK(drag_hinted >= 8u * 20u && v.differ == 0u);
    embi_damage_free(&v.h);
    embi_damage_free(&v.s);
    embi_dl_free(&v.dl[0]);
    embi_dl_free(&v.dl[1]);
    embi_paint_cache_free(c);
    ph_free(&h);
}

EMB_TEST_MAIN()
