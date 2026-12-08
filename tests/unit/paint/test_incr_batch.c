/*
 * The incremental display list when many stacking contexts are dirty at once (src/paint/incr.c rebuild_batch): they are built
 * in one pass and the rest of the list is copied, with the indices into the tables and the item, context and record indices
 * rebased. The list must equal a full build after every step, the damage must be the changed contexts' (and cover the diff of
 * the lists), and the counters must say that only the dirty contexts were painted.
 */
#include "paint_harness.h"

#include "paint/damage.h"
#include "paint/paint_int.h"
#include "paint/scroll.h"

#include <stdio.h>

static embi_str S(const char *s)
{
    return (embi_str){s, (uint32_t)strlen(s)};
}

static void set_class(ph *h, const char *id, const char *cls)
{
    embi_element *el = ph_id(h, id);
    EMB_REQUIRE(el != nullptr);
    EMB_REQUIRE(embi_el_set_attribute(el, S("class"), embi_dstr_from_utf8(h->doc->slab, S(cls))) == EMBI_DOM_OK);
}

static bool image_size(void *user, embi_str url, float *w, float *h, bool *has_ratio)
{
    (void)user;
    if ((url.len == 6 && memcmp(url.ptr, "ok.png", 6) == 0) || (url.len == 7 && memcmp(url.ptr, "ok2.png", 7) == 0)) {
        *w = 10.0f;
        *h = 10.0f;
        *has_ratio = true;
        return true;
    }
    return false;
}

static embi_paint_cfg cfg800(void)
{
    embi_paint_cfg cfg = {nullptr, image_size, 0xFF1A73E8u, 800.0f, 600.0f, 1.0f};
    return cfg;
}

static bool equals_full(ph *h, const embi_dl *got)
{
    embi_paint_cfg cfg = cfg800();
    embi_dl fresh;
    embi_dl_init(&fresh);
    embi_paint_document(&fresh, h->eng, h->doc, &cfg);
    const bool eq = embi_dl_equal(got, &fresh);
    if (!eq) {
        SDL_Log("  items got=%u fresh=%u ctxs got=%u fresh=%u", got->items.len, fresh.items.len, got->ctxs.len, fresh.ctxs.len);
    }
    embi_dl_free(&fresh);
    return eq;
}

/* Two lists that take turns, so that the cache gives the damage of each paint from the other. */
typedef struct pair {
    embi_dl l[2];
    int cur;
} pair;

static void pair_open(pair *p)
{
    memset(p, 0, sizeof *p);
    embi_dl_init(&p->l[0]);
    embi_dl_init(&p->l[1]);
}

static void pair_paint(ph *h, embi_paint_cache *c, pair *p, bool allow)
{
    embi_paint_cfg cfg = cfg800();
    p->cur ^= 1;
    embi_paint_document_incr(c, &p->l[p->cur], h->eng, h->doc, &cfg, allow);
}

static void pair_free(pair *p)
{
    embi_dl_free(&p->l[0]);
    embi_dl_free(&p->l[1]);
}

/* The damage of the last paint of p: 0 when it is given, covers the full diff of the two lists and lies inside lim (nullptr:
 * anywhere), 1 when it is not given, 2 when it misses a part of the diff, 3 when it reaches out of lim. *n is its rects. */
static int pair_damage(const embi_paint_cache *c, const pair *p, const float *lim, uint32_t *nr)
{
    const float (*r)[4] = nullptr;
    uint32_t n = 0;
    if (!embi_paint_cache_damage(c, &p->l[p->cur ^ 1], &r, &n)) {
        return 1;
    }
    if (nr != nullptr) {
        *nr = n;
    }
    embi_damage full, got;
    embi_damage_init(&full);
    embi_damage_init(&got);
    embi_damage_compute(&full, &p->l[p->cur ^ 1], &p->l[p->cur], 1.0f, 800u, 600u, false);
    embi_damage_set_page_rects(&got, r, n, 1.0f, 800u, 600u);
    int res = 0;
    if (full.full && !got.full) {
        res = 2;
    } else if (full.any && !full.full && !got.full) {
        for (uint32_t i = 0; i < full.rects.len && res == 0; i++) {
            if (!embi_drect_covered(&full.rects.data[i], got.rects.data, got.rects.len)) {
                res = 2;
            }
        }
    }
    for (uint32_t i = 0; i < n && res == 0 && lim != nullptr; i++) {
        if (r[i][0] < lim[0] || r[i][1] < lim[1] || r[i][2] > lim[2] || r[i][3] > lim[3]) {
            SDL_Log("  damage %g,%g %g,%g out of %g,%g %g,%g", (double)r[i][0], (double)r[i][1], (double)r[i][2], (double)r[i][3],
                    (double)lim[0], (double)lim[1], (double)lim[2], (double)lim[3]);
            res = 3;
        }
    }
    embi_damage_free(&full);
    embi_damage_free(&got);
    return res;
}

/* The border box of id grown by g, as x0, y0, x1, y1. */
static void box_of(ph *h, const char *id, float g, float out[4])
{
    embi_rectf r;
    EMB_REQUIRE(embi_layout_border_box(h->eng, ph_id(h, id), &r));
    out[0] = r.x - g;
    out[1] = r.y - g;
    out[2] = r.x + r.w + g;
    out[3] = r.y + r.h + g;
}

/* A page of n rows that are stacking contexts, the first thing of the page and the last: every third has a nested context, every
 * fourth a z-index above the others (it paints after them), every fifth a scroll container and a clip. .d gives a row a
 * gradient, a shadow and another text color (more items and entries), .d2 the same with other colors, .t a decoration, .g a
 * gradient, .s a shadow, .e an image, .w an outline width that paints nothing (no outline style). */
static void batch_page(char *buf, size_t cap, int n, bool nn)
{
    int len = snprintf(buf, cap,
                       "<style>body{font:14px sans-serif} .row{position:relative;z-index:1;height:24px;width:300px;"
                       "background-color:#eee}"
                       " .row.d{background-image:linear-gradient(#fff,#cfc);box-shadow:0 1px 2px #888;color:#080}"
                       " .row.d2{background-image:linear-gradient(#ffc,#ccf);box-shadow:0 1px 2px #484;color:#008}"
                       " .row.t{text-decoration:line-through}"
                       " .row.g{background-image:linear-gradient(#fff,#cfc)} .row.s{box-shadow:0 1px 2px #888}"
                       " .row.e{background-image:url(ok.png);background-size:10px 10px}"
                       " .row.e2{background-image:url(ok2.png);background-size:10px 10px}"
                       " .row.w{outline-width:6px}"
                       " .row.up{z-index:3}"
                       " .in{position:relative;z-index:2;opacity:.8;background-color:#fcf;border:2px solid #c0c}"
                       " .row.v{visibility:hidden} .row.f{filter:blur(1px)}"
                       " .sc{overflow:auto;height:20px;width:120px;display:inline-block;vertical-align:top}"
                       " .sc div{height:60px;overflow:hidden} .lbl{position:relative;z-index:1} .lbl.c{color:#c00}"
                       " .lbl.k{background-image:linear-gradient(#fff,#ccc)} .nn{opacity:.5;display:inline-block} .row.n .nn{background-color:#ff0}"
                       " .row.fx{background-image:linear-gradient(#fff,#eee);background-attachment:fixed}"
                       " #list{position:relative;z-index:0} #list.g{background-image:linear-gradient(#eee,#fff)}"
                       " #mid{height:40px;background-color:#ccf}</style>");
    for (int i = 0; i < n; i++) {
        len += snprintf(buf + len, cap - (size_t)len, "%s<div id=r%d class=\"row%s\">%srow %d ", i == 0 ? "<div id=list>" : "", i,
                        i % 4 == 3 ? " up" : "", nn ? "<span class=nn>n</span> " : "", i);
        if (i % 3 == 0) {
            len += snprintf(buf + len, cap - (size_t)len, "<span class=in>in %d</span>", i);
        }
        if (i % 5 == 1) {
            len += snprintf(buf + len, cap - (size_t)len, "<div id=s%d class=sc><div><span id=t%d class=lbl>scrolled %d</span></div></div>",
                            i, i, i);
        }
        len += snprintf(buf + len, cap - (size_t)len, "</div>");
        if (i == n / 2) {
            len += snprintf(buf + len, cap - (size_t)len, "<div id=mid>between</div>");
        }
    }
    (void)snprintf(buf + len, cap - (size_t)len, "</div>");
}

/* The class of the rows whose bit is set in mask: base, or base with extra. */
static void rows_set(ph *h, int n, uint32_t mask, const char *extra)
{
    for (int i = 0; i < n; i++) {
        if ((mask >> i) & 1u) {
            char id[16], cls[64];
            (void)snprintf(id, sizeof id, "r%d", i);
            (void)snprintf(cls, sizeof cls, "row%s%s%s", i % 4 == 3 ? " up" : "", extra[0] != '\0' ? " " : "", extra);
            set_class(h, id, cls);
        }
    }
}

static uint32_t popcount(uint32_t m)
{
    uint32_t n = 0;
    for (; m != 0; m &= m - 1u) {
        n++;
    }
    return n;
}

/* One step: the rows of mask get extra; the paint must be a batch of as many contexts, equal to a full build, with the damage
 * of the rows (inside lim) unless they came out as they were. */
static void batch_step(ph *h, embi_paint_cache *c, pair *p, int n, uint32_t mask, const char *extra, const float *lim)
{
    rows_set(h, n, mask, extra);
    (void)embi_layout_document(h->eng, h->doc);
    embi_paint_work w0, w1;
    embi_paint_cache_work(c, &w0);
    pair_paint(h, c, p, true);
    embi_paint_cache_work(c, &w1);
    embi_paint_info info;
    embi_paint_cache_info_take(c, &info);
    EMB_REQUIRE(equals_full(h, &p->l[p->cur]));
    EMB_CHECK(embi_paint_cache_last_incremental(c));
    EMB_CHECK_EQ_INT((int)info.mode, EMBI_PM_REBUILD);
    EMB_CHECK_EQ_INT((int)w1.rebuilt, (int)popcount(mask));
    EMB_CHECK_EQ_INT((int)(w1.batches - w0.batches), 1);
    EMB_CHECK_EQ_INT((int)(w1.full - w0.full), 0); /* no list was built whole */
    const uint32_t len = p->l[p->cur].items.len;
    EMB_CHECK_EQ_INT((int)(w1.painted + w1.copied), (int)len);
    EMB_CHECK(w1.copied > 0); /* the rows between and the block in the middle are copied */
    EMB_CHECK_EQ_INT(pair_damage(c, p, lim, nullptr), 0);
}

/* The number of items of kind k in d. */
static uint32_t count_kind(const embi_dl *d, uint8_t k)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < d->items.len; i++) {
        n += d->items.data[i].kind == k ? 1u : 0u;
    }
    return n;
}

/* Scrolls the scroll container id by dy and moves the last list of p in place: it must be moved, and equal a full build. */
static void scroll_step(ph *h, embi_paint_cache *c, pair *p, const char *id, float dy)
{
    embi_element *el = ph_id(h, id);
    EMB_REQUIRE(el != nullptr && el->box != nullptr);
    embi_frag *f = ((embi_box *)el->box)->frag;
    EMB_REQUIRE(embi_paint_scroll_by(h->eng, h->doc, f, 0.0f, dy, false, 800.0f, 600.0f));
    embi_paint_cfg cfg = cfg800();
    embi_scroll_damage dmg;
    embi_dl *l = &p->l[p->cur];
    EMB_CHECK_EQ_INT(embi_paint_document_scroll(c, l, l->items.len, h->eng, h->doc, &cfg, &dmg), 2);
    EMB_REQUIRE(equals_full(h, l));
}

/* Many rows change at once, at the start, in the middle and at the end of the list, with nested contexts, z-index siblings,
 * scroll containers, clips, gradients, shadows, text and an image: each paint builds the dirty rows only, copies the rest, and
 * equals a full build; the damage is the rows'. */
EMB_TEST(many_dirty_contexts_are_built_in_one_pass_and_the_rest_is_copied)
{
    embi_incr_set_verify(2);
    const uint32_t fails0 = embi_incr_verify_failures();
    static char page[16384];
    enum { N = 16 };
    batch_page(page, sizeof page, N, false);
    ph h = ph_make(page, "");
    embi_paint_cache *c = embi_paint_cache_create();
    pair p;
    pair_open(&p);
    pair_paint(&h, c, &p, false);
    EMB_REQUIRE(count_kind(&p.l[p.cur], EMBI_DI_LAYER_BEGIN) > 0); /* the nested contexts are groups */
    float all[4], mid[4], last[4], first[4];
    box_of(&h, "r0", 0.0f, first);
    box_of(&h, "r15", 0.0f, last);
    box_of(&h, "mid", 0.0f, mid);
    all[0] = first[0] - 12.0f;
    all[1] = first[1] - 12.0f;
    all[2] = last[2] + 12.0f;
    all[3] = last[3] + 12.0f;
    /* every row */
    batch_step(&h, c, &p, N, 0xFFFFu, "g s", all);
    batch_step(&h, c, &p, N, 0xFFFFu, "", all);
    /* the first, the last and some in between; the block in the middle is never damaged */
    const uint32_t ends = 0x8000u | 0x1u | 0x2u | 0x10u | 0x20u | 0x100u | 0x400u | 0x800u | 0x4000u;
    batch_step(&h, c, &p, N, ends, "d", all);
    batch_step(&h, c, &p, N, ends, "e", all);
    batch_step(&h, c, &p, N, ends, "", all);
    /* the middle only: neither the first rows nor the last are damaged */
    const uint32_t middle = 0x0FF0u | 0x1000u;
    float in_mid[4];
    box_of(&h, "r4", 12.0f, in_mid);
    float r12[4];
    box_of(&h, "r12", 12.0f, r12);
    in_mid[2] = r12[2];
    in_mid[3] = r12[3];
    batch_step(&h, c, &p, N, middle, "t", in_mid);
    batch_step(&h, c, &p, N, middle, "d", in_mid);
    /* the scroll containers of rows the batch built and of rows it copied scroll in place over the list it made */
    scroll_step(&h, c, &p, "s6", 13.0f);
    scroll_step(&h, c, &p, "s1", 9.0f);
    scroll_step(&h, c, &p, "s11", 21.0f);
    batch_step(&h, c, &p, N, middle, "", in_mid);
    scroll_step(&h, c, &p, "s6", -5.0f);
    scroll_step(&h, c, &p, "s11", -3.0f);
    (void)mid;
    EMB_CHECK(embi_incr_verify_failures() == fails0);
    embi_incr_set_verify(0);
    pair_free(&p);
    embi_paint_cache_free(c);
    ph_free(&h);
}

/* Rows rebuilt that paint what they painted (an outline width without an outline style): the list is the same, and nothing is
 * damaged. */
EMB_TEST(rows_built_again_as_they_were_damage_nothing)
{
    embi_incr_set_verify(2);
    const uint32_t fails0 = embi_incr_verify_failures();
    static char page[16384];
    enum { N = 12 };
    batch_page(page, sizeof page, N, false);
    ph h = ph_make(page, "");
    embi_paint_cache *c = embi_paint_cache_create();
    pair p;
    pair_open(&p);
    pair_paint(&h, c, &p, false);
    for (int it = 0; it < 2; it++) {
        rows_set(&h, N, 0xFFFu, it == 0 ? "w" : "");
        (void)embi_layout_document(h.eng, h.doc);
        pair_paint(&h, c, &p, true);
        embi_paint_info info;
        embi_paint_cache_info_take(c, &info);
        EMB_REQUIRE(equals_full(&h, &p.l[p.cur]));
        EMB_CHECK_EQ_INT((int)info.mode, EMBI_PM_REBUILD);
        EMB_CHECK_EQ_INT((int)info.rebuilt, N);
        uint32_t n = 99;
        EMB_CHECK_EQ_INT(pair_damage(c, &p, nullptr, &n), 0);
        EMB_CHECK_EQ_INT((int)n, 0);
    }
    /* one row that changes among them: its damage only */
    rows_set(&h, N, 0xFFFu & ~0x20u, "w");
    rows_set(&h, N, 0x20u, "d");
    (void)embi_layout_document(h.eng, h.doc);
    pair_paint(&h, c, &p, true);
    EMB_REQUIRE(equals_full(&h, &p.l[p.cur]));
    float r5[4];
    box_of(&h, "r5", 12.0f, r5);
    uint32_t n = 0;
    EMB_CHECK_EQ_INT(pair_damage(c, &p, r5, &n), 0);
    EMB_CHECK(n > 0);
    EMB_CHECK(embi_incr_verify_failures() == fails0);
    embi_incr_set_verify(0);
    pair_free(&p);
    embi_paint_cache_free(c);
    ph_free(&h);
}

/* Rows that change back and forth between two looks that make as many table entries (other colors): they write their entries
 * over their old ones, so the tables do not grow, and the list is never built whole for it. */
EMB_TEST(a_batch_writes_the_entries_of_its_rows_over_their_old_ones)
{
    static char page[16384];
    enum { N = 12 };
    batch_page(page, sizeof page, N, false);
    ph h = ph_make(page, "");
    embi_paint_cache *c = embi_paint_cache_create();
    pair p;
    pair_open(&p);
    rows_set(&h, N, 0xFFFu, "d2 w");
    (void)embi_layout_document(h.eng, h.doc);
    pair_paint(&h, c, &p, false);
    uint32_t lens[6] = {0};
    embi_paint_work w0;
    embi_paint_cache_work(c, &w0);
    for (int it = 0; it < 8; it++) {
        rows_set(&h, N, 0xFFFu, (it & 1) == 0 ? "d" : "d2 w");
        (void)embi_layout_document(h.eng, h.doc);
        pair_paint(&h, c, &p, true);
        EMB_REQUIRE(equals_full(&h, &p.l[p.cur]));
        const embi_dl *d = &p.l[p.cur];
        const uint32_t now[6] = {d->xforms.len, d->clips.len, d->stops.len, d->runs.len, d->shadows.len, d->scrolls.len};
        if (it >= 1) {
            for (int t = 0; t < 6; t++) {
                EMB_CHECK_EQ_INT((int)now[t], (int)lens[t]);
            }
        }
        memcpy(lens, now, sizeof now);
    }
    embi_paint_work w1;
    embi_paint_cache_work(c, &w1);
    EMB_CHECK_EQ_INT((int)(w1.full - w0.full), 0);
    EMB_CHECK_EQ_INT((int)(w1.batches - w0.batches), 8);
    pair_free(&p);
    embi_paint_cache_free(c);
    ph_free(&h);
}

/* In one frame some rows gain items and entries and others lose theirs: the items, contexts and records after each move by
 * what the rows before added, and the entries of the rows that came out another size are added after the tables. */
EMB_TEST(rows_that_grow_and_rows_that_shrink_in_one_frame)
{
    embi_incr_set_verify(2);
    const uint32_t fails0 = embi_incr_verify_failures();
    static char page[16384];
    enum { N = 14 };
    batch_page(page, sizeof page, N, false);
    ph h = ph_make(page, "");
    embi_paint_cache *c = embi_paint_cache_create();
    pair p;
    pair_open(&p);
    pair_paint(&h, c, &p, false);
    const uint32_t odd = 0x2AAAu, even = 0x1555u;
    rows_set(&h, N, odd, "g s");
    (void)embi_layout_document(h.eng, h.doc);
    pair_paint(&h, c, &p, true);
    EMB_REQUIRE(equals_full(&h, &p.l[p.cur]));
    for (int it = 0; it < 4; it++) {
        /* the rows that had the gradient and the shadow lose them, the others get them (or an image) */
        rows_set(&h, N, (it & 1) == 0 ? odd : even, "");
        rows_set(&h, N, (it & 1) == 0 ? even : odd, it == 2 ? "e s" : "g s");
        (void)embi_layout_document(h.eng, h.doc);
        embi_paint_work w;
        pair_paint(&h, c, &p, true);
        embi_paint_cache_work(c, &w);
        embi_paint_info info;
        embi_paint_cache_info_take(c, &info);
        EMB_REQUIRE(equals_full(&h, &p.l[p.cur]));
        EMB_CHECK_EQ_INT((int)info.mode, EMBI_PM_REBUILD);
        EMB_CHECK_EQ_INT((int)w.rebuilt, N);
        EMB_CHECK_EQ_INT(pair_damage(c, &p, nullptr, nullptr), 0);
    }
    /* then a few rows alone, built one by one over the list the batch made */
    rows_set(&h, N, 0x3u, "e");
    (void)embi_layout_document(h.eng, h.doc);
    pair_paint(&h, c, &p, true);
    EMB_REQUIRE(equals_full(&h, &p.l[p.cur]));
    EMB_CHECK_EQ_INT(pair_damage(c, &p, nullptr, nullptr), 0);
    EMB_CHECK(embi_incr_verify_failures() == fails0);
    embi_incr_set_verify(0);
    pair_free(&p);
    embi_paint_cache_free(c);
    ph_free(&h);
}

/* Rows whose parent has a perspective are not built again without it: many of them that change at once build the whole list
 * (no batch), which equals a full build. */
EMB_TEST(rows_under_a_perspective_are_not_built_in_a_batch)
{
    embi_incr_set_verify(2);
    const uint32_t fails0 = embi_incr_verify_failures();
    static char page[16384];
    enum { N = 12 };
    batch_page(page, sizeof page, N, false);
    ph h = ph_make(page, " #list{perspective:400px} .row{transform:translateX(2px)}");
    embi_paint_cache *c = embi_paint_cache_create();
    pair p;
    pair_open(&p);
    pair_paint(&h, c, &p, false);
    embi_paint_work w0, w1;
    embi_paint_cache_work(c, &w0);
    rows_set(&h, N, 0xFFFu, "d");
    (void)embi_layout_document(h.eng, h.doc);
    pair_paint(&h, c, &p, true);
    embi_paint_cache_work(c, &w1);
    EMB_REQUIRE(equals_full(&h, &p.l[p.cur]));
    EMB_CHECK(embi_paint_cache_last_incremental(c));
    EMB_CHECK_EQ_INT((int)(w1.batches - w0.batches), 0);
    EMB_CHECK_EQ_INT((int)(w1.full - w0.full), 1);
    EMB_CHECK_EQ_INT((int)w1.copied, 0);
    EMB_CHECK(embi_incr_verify_failures() == fails0);
    embi_incr_set_verify(0);
    pair_free(&p);
    embi_paint_cache_free(c);
    ph_free(&h);
}

/* The bounds the cache keeps for a context and for a record follow what moves them: a context that holds the rows built alone,
 * a row built alone in place, with another size or with a context more, a batch, a patch of a color and of a shadow, the
 * restack of the rows (they stop and start being contexts) and a scroll. The verification compares every bounds kept with
 * the items after each paint. */
EMB_TEST(the_bounds_kept_for_contexts_and_records_follow_the_changes)
{
    embi_incr_set_verify(2);
    const uint32_t fails0 = embi_incr_verify_failures();
    static char page[16384];
    enum { N = 12 };
    batch_page(page, sizeof page, N, true);
    ph h = ph_make(page, " .row.flat{position:static} .row.c2{background-color:#fee} .row.s2{box-shadow:0 6px 9px #888}");
    embi_paint_cache *c = embi_paint_cache_create();
    pair p;
    pair_open(&p);
    pair_paint(&h, c, &p, false);
    set_class(&h, "list", "g");
    static const char *const steps[] = {"s", "s2", "w s2", "g", "", "c2", "flat", "flat s", "flat s2", "flat c2", "flat g",
                                        "", "n", "", "g c2", "c2", "s", "s2", "",
                                        "s", "flat s", "flat s2", "flat s", "flat", "s2", "s", "s2", ""};
    const uint32_t masks[] = {0x8u, 0x8u, 0x8u, 0xFFFu, 0xFFFu, 0x8u, 0xFFFu, 0x8u, 0x8u, 0x8u, 0xFFFu,
                              0xFFFu, 0x20u, 0x20u, 0x3u, 0xFFFu, 0xFFFu, 0x10u, 0xFFFu,
                              0xFFFu, 0xFFFu, 0x8u, 0x8u, 0xFFFu, 0x10u, 0x10u, 0x10u, 0xFFFu};
    for (size_t i = 0; i < sizeof steps / sizeof steps[0]; i++) {
        rows_set(&h, N, masks[i], steps[i]);
        (void)embi_layout_document(h.eng, h.doc);
        pair_paint(&h, c, &p, true);
        EMB_REQUIRE(equals_full(&h, &p.l[p.cur]));
        const int dmg = pair_damage(c, &p, nullptr, nullptr);
        EMB_CHECK(dmg == 0 || dmg == 1);
        if (i == 4) {
            scroll_step(&h, c, &p, "s1", 11.0f);
        }
    }
    EMB_CHECK(embi_incr_verify_failures() == fails0);
    embi_incr_set_verify(0);
    pair_free(&p);
    embi_paint_cache_free(c);
    ph_free(&h);
}

/* Rows that turn empty (hidden) and back are built in a batch or with the list, and the list equals a full build; rows that
 * make filters are not built in a batch: the list is built whole, and its damage is the diff's. Rows that get a fixed
 * background are built in a batch, and their damage is left to the diff too. */
EMB_TEST(rows_that_turn_empty_or_make_filters)
{
    embi_incr_set_verify(2);
    const uint32_t fails0 = embi_incr_verify_failures();
    static char page[16384];
    enum { N = 12 };
    batch_page(page, sizeof page, N, false);
    ph h = ph_make(page, "");
    embi_paint_cache *c = embi_paint_cache_create();
    pair p;
    pair_open(&p);
    pair_paint(&h, c, &p, false);
    static const char *const steps[] = {"v", "", "f", "", "fx", ""};
    for (size_t i = 0; i < sizeof steps / sizeof steps[0]; i++) {
        embi_paint_work w0, w1;
        embi_paint_cache_work(c, &w0);
        rows_set(&h, N, 0xFFFu, steps[i]);
        (void)embi_layout_document(h.eng, h.doc);
        pair_paint(&h, c, &p, true);
        embi_paint_cache_work(c, &w1);
        EMB_REQUIRE(equals_full(&h, &p.l[p.cur]));
        const int dmg = pair_damage(c, &p, nullptr, nullptr);
        if (strcmp(steps[i], "f") == 0) {
            EMB_CHECK_EQ_INT((int)(w1.batches - w0.batches), 0);
            EMB_CHECK(count_kind(&p.l[p.cur], EMBI_DI_LAYER_BEGIN) > 0);
        }
        if (strcmp(steps[i], "fx") == 0) {
            /* a fixed background follows the scroll offsets: built in a batch, its damage is left to the diff */
            EMB_CHECK_EQ_INT((int)(w1.batches - w0.batches), 1);
            EMB_CHECK(p.l[p.cur].scroll_rigid);
            EMB_CHECK_EQ_INT(dmg, 1);
        } else {
            EMB_CHECK(dmg == 0 || dmg == 1);
        }
    }
    EMB_CHECK(embi_incr_verify_failures() == fails0);
    embi_incr_set_verify(0);
    pair_free(&p);
    embi_paint_cache_free(c);
    ph_free(&h);
}

/* What a batch leaves (the records of the rows and of their elements, the bounds the cache keeps, the entries of the scroll
 * containers and of the clips inside them) serves the changes after it: a context that holds the rows and was built alone, a
 * batch that adds a group to each row (the items after it move), a color patched inside a scroll container, a
 * context in a scroll container built alone, and scrolls. Every list equals a full build, and the bounds kept are checked. */
EMB_TEST(what_a_batch_leaves_serves_the_changes_after_it)
{
    embi_incr_set_verify(2);
    const uint32_t fails0 = embi_incr_verify_failures();
    static char page[16384];
    enum { N = 12 };
    batch_page(page, sizeof page, N, true);
    ph h = ph_make(page, "");
    embi_paint_cache *c = embi_paint_cache_create();
    pair p;
    pair_open(&p);
    pair_paint(&h, c, &p, false);
    for (int it = 0; it < 2; it++) {
        set_class(&h, "list", it == 0 ? "g" : "");
        (void)embi_layout_document(h.eng, h.doc);
        pair_paint(&h, c, &p, true);
        EMB_REQUIRE(equals_full(&h, &p.l[p.cur]));
        const uint32_t items0 = p.l[p.cur].items.len;
        embi_paint_work w0, w1;
        embi_paint_cache_work(c, &w0);
        rows_set(&h, N, 0x1FFu, "n"); /* nine rows: the diff of the lists stays exact */
        (void)embi_layout_document(h.eng, h.doc);
        pair_paint(&h, c, &p, true);
        embi_paint_cache_work(c, &w1);
        EMB_REQUIRE(equals_full(&h, &p.l[p.cur]));
        EMB_CHECK_EQ_INT((int)(w1.batches - w0.batches), 1);
        EMB_CHECK(p.l[p.cur].items.len > items0);
        EMB_CHECK_EQ_INT(pair_damage(c, &p, nullptr, nullptr), 0);
        static const char *const ids[] = {"t1", "t6", "t11"};
        for (int k = 0; k < 3; k++) {
            set_class(&h, ids[k], "lbl c");
            (void)embi_layout_document(h.eng, h.doc);
            pair_paint(&h, c, &p, true);
            EMB_REQUIRE(equals_full(&h, &p.l[p.cur]));
            EMB_CHECK_EQ_INT(pair_damage(c, &p, nullptr, nullptr), 0);
            set_class(&h, ids[k], "lbl c k");
            (void)embi_layout_document(h.eng, h.doc);
            pair_paint(&h, c, &p, true);
            EMB_REQUIRE(equals_full(&h, &p.l[p.cur]));
            EMB_CHECK_EQ_INT(pair_damage(c, &p, nullptr, nullptr), 0);
        }
        scroll_step(&h, c, &p, "s6", 7.0f);
        for (int k = 0; k < 3; k++) {
            set_class(&h, ids[k], "lbl");
        }
        (void)embi_layout_document(h.eng, h.doc);
        pair_paint(&h, c, &p, true);
        EMB_REQUIRE(equals_full(&h, &p.l[p.cur]));
        EMB_CHECK_EQ_INT(pair_damage(c, &p, nullptr, nullptr), 0);
        rows_set(&h, N, 0x1FFu, "");
        (void)embi_layout_document(h.eng, h.doc);
        pair_paint(&h, c, &p, true);
        EMB_REQUIRE(equals_full(&h, &p.l[p.cur]));
        EMB_CHECK_EQ_INT(pair_damage(c, &p, nullptr, nullptr), 0);
        scroll_step(&h, c, &p, "s6", -7.0f);
    }
    EMB_CHECK(embi_incr_verify_failures() == fails0);
    embi_incr_set_verify(0);
    pair_free(&p);
    embi_paint_cache_free(c);
    ph_free(&h);
}

/* The rows scroll in a scroll container of their own right after a batch (the bounds the batch kept for them, clipped by the
 * container, are no longer those of their items), then one row and then many change: the damage of each paint covers the diff
 * of the lists, and the bounds kept are those of the items (the verification checks both). */
EMB_TEST(a_scroll_after_a_batch_leaves_no_stale_bounds)
{
    embi_incr_set_verify(2);
    const uint32_t fails0 = embi_incr_verify_failures();
    static char page[16384];
    enum { N = 12 };
    batch_page(page, sizeof page, N, false);
    ph h = ph_make(page, " #list{overflow:auto;height:150px}");
    embi_paint_cache *c = embi_paint_cache_create();
    pair p;
    pair_open(&p);
    pair_paint(&h, c, &p, false);
    for (int it = 0; it < 3; it++) {
        rows_set(&h, N, 0xFFFu, (it & 1) == 0 ? "g" : "");
        (void)embi_layout_document(h.eng, h.doc);
        pair_paint(&h, c, &p, true);
        EMB_REQUIRE(equals_full(&h, &p.l[p.cur]));
        EMB_CHECK_EQ_INT(pair_damage(c, &p, nullptr, nullptr), 0);
        scroll_step(&h, c, &p, "list", 17.0f);
        rows_set(&h, N, 0x40u, "s");
        (void)embi_layout_document(h.eng, h.doc);
        pair_paint(&h, c, &p, true);
        EMB_REQUIRE(equals_full(&h, &p.l[p.cur]));
        EMB_CHECK_EQ_INT(pair_damage(c, &p, nullptr, nullptr), 0);
        rows_set(&h, N, 0x40u, (it & 1) == 0 ? "g" : "");
        (void)embi_layout_document(h.eng, h.doc);
        pair_paint(&h, c, &p, true);
        EMB_REQUIRE(equals_full(&h, &p.l[p.cur]));
        EMB_CHECK_EQ_INT(pair_damage(c, &p, nullptr, nullptr), 0);
    }
    EMB_CHECK(embi_incr_verify_failures() == fails0);
    embi_incr_set_verify(0);
    pair_free(&p);
    embi_paint_cache_free(c);
    ph_free(&h);
}

/* Rows with images built again together, again and again (their shadows change, their images do not; every other row has
 * another one, so that the rows make entries of their own): the batch names the url entries their last build made, so the url table does not grow, and
 * the list is never built whole for it. */
EMB_TEST(rows_with_images_built_in_a_batch_do_not_grow_the_urls)
{
    static char page[16384];
    enum { N = 12 };
    batch_page(page, sizeof page, N, false);
    ph h = ph_make(page, "");
    embi_paint_cache *c = embi_paint_cache_create();
    pair p;
    pair_open(&p);
    rows_set(&h, N, 0x555u, "e");
    rows_set(&h, N, 0xAAAu, "e2");
    (void)embi_layout_document(h.eng, h.doc);
    pair_paint(&h, c, &p, false);
    const uint32_t urls0 = p.l[p.cur].urls.len, text0 = p.l[p.cur].urltext.len;
    EMB_REQUIRE(urls0 >= 2u * 4u); /* an offset and a length per entry; a row repeating the url before it shares its entry */
    embi_paint_work w0, w1;
    embi_paint_cache_work(c, &w0);
    for (int it = 0; it < 40; it++) {
        rows_set(&h, N, 0x555u, (it & 1) == 0 ? "e s" : "e");
        rows_set(&h, N, 0xAAAu, (it & 1) == 0 ? "e2 s" : "e2");
        (void)embi_layout_document(h.eng, h.doc);
        pair_paint(&h, c, &p, true);
        EMB_REQUIRE(equals_full(&h, &p.l[p.cur]));
        EMB_CHECK_EQ_INT((int)p.l[p.cur].urls.len, (int)urls0);
        EMB_CHECK_EQ_INT((int)p.l[p.cur].urltext.len, (int)text0);
    }
    embi_paint_cache_work(c, &w1);
    EMB_CHECK_EQ_INT((int)(w1.batches - w0.batches), 40);
    EMB_CHECK_EQ_INT((int)(w1.full - w0.full), 0);
    /* an image that changes adds its entry */
    rows_set(&h, N, 0x555u, "e2 s");
    rows_set(&h, N, 0xAAAu, "e s");
    (void)embi_layout_document(h.eng, h.doc);
    pair_paint(&h, c, &p, true);
    EMB_REQUIRE(equals_full(&h, &p.l[p.cur]));
    EMB_CHECK(p.l[p.cur].urls.len > urls0);
    pair_free(&p);
    embi_paint_cache_free(c);
    ph_free(&h);
}

#if EMBER_SVG
/* Rows with a shape built again together (their shadows change, their shapes do not): the batch names the paths their last
 * build made, so the path table does not grow. */
EMB_TEST(rows_with_shapes_built_in_a_batch_do_not_grow_the_paths)
{
    static char page[16384];
    enum { N = 12 };
    int len = snprintf(page, sizeof page, "<style>body{font:14px sans-serif} .row{position:relative;z-index:1;height:24px;width:300px}"
                                          " .row.s{box-shadow:0 1px 2px #888}</style><div id=list>");
    for (int i = 0; i < N; i++) {
        len += snprintf(page + len, sizeof page - (size_t)len,
                        "<div id=r%d class=row>row %d <svg width=20 height=20><path id=p%d d=\"%s\" fill=\"#c00\"/></svg></div>", i, i,
                        i, (i & 1) == 0 ? "M0 0L20 0L20 20Z" : "M0 0L10 20L20 0Z");
    }
    (void)snprintf(page + len, sizeof page - (size_t)len, "</div>");
    ph h = ph_make(page, "");
    embi_paint_cache *c = embi_paint_cache_create();
    pair p;
    pair_open(&p);
    (void)embi_layout_document(h.eng, h.doc);
    pair_paint(&h, c, &p, false);
    const uint32_t paths0 = p.l[p.cur].paths.len;
    EMB_REQUIRE(paths0 >= N);
    embi_paint_work w0, w1;
    embi_paint_cache_work(c, &w0);
    for (int it = 0; it < 40; it++) {
        rows_set(&h, N, 0xFFFu, (it & 1) == 0 ? "s" : "");
        (void)embi_layout_document(h.eng, h.doc);
        pair_paint(&h, c, &p, true);
        EMB_REQUIRE(equals_full(&h, &p.l[p.cur]));
        EMB_CHECK_EQ_INT((int)p.l[p.cur].paths.len, (int)paths0);
    }
    embi_paint_cache_work(c, &w1);
    EMB_CHECK_EQ_INT((int)(w1.batches - w0.batches), 40);
    EMB_CHECK_EQ_INT((int)(w1.full - w0.full), 0);
    pair_free(&p);
    embi_paint_cache_free(c);
    ph_free(&h);
}
#endif

EMB_TEST_MAIN()
