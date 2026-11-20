/*
 * Stacking contexts that come or go in place without a build of the whole list (src/paint/incr.c restack_inplace): a
 * position: relative, z-index: auto row that starts or stops being a context (an opacity or a transform) paints the same items
 * in the same order either way, so only the runs of those rows are built again into their new grouping, with the contexts of
 * the other dirty elements, and the rest of the list is copied. The list must equal a full build after every step, item for
 * item and in the context table; the counters must say what was built and copied; the damage must cover the diff of the lists.
 * Rows whose order changes (a z-index, a context with a z-index inside) keep to the build of the list.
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

static embi_paint_cfg cfg800(void)
{
    embi_paint_cfg cfg = {nullptr, nullptr, 0xFF1A73E8u, 800.0f, 600.0f, 1.0f};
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

/* The damage of the last paint of p: 0 when it is given, covers the rects of the items that differ between the two lists (the
 * exact diff: the merged one also holds pixels that did not change) and lies inside lim (nullptr: anywhere), 1 when it is not
 * given, 2 when it misses a part of the diff, 3 when it reaches out of lim. */
static int pair_damage(const embi_paint_cache *c, const pair *p, const float *lim)
{
    const float (*r)[4] = nullptr;
    uint32_t n = 0;
    if (!embi_paint_cache_damage(c, &p->l[p->cur ^ 1], &r, &n)) {
        return 1;
    }
    embi_damage full, got;
    embi_damage_init(&full);
    embi_damage_init(&got);
    embi_damage_compute_exact(&full, &p->l[p->cur ^ 1], &p->l[p->cur], 1.0f, 800u, 600u);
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

static uint32_t count_kind(const embi_dl *d, uint8_t k)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < d->items.len; i++) {
        n += d->items.data[i].kind == k ? 1u : 0u;
    }
    return n;
}

static uint32_t count_clipped(const embi_dl *d)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < d->items.len; i++) {
        n += d->items.data[i].clip != 0 ? 1u : 0u;
    }
    return n;
}

static uint32_t popcount(uint32_t m)
{
    uint32_t n = 0;
    for (; m != 0; m &= m - 1u) {
        n++;
    }
    return n;
}

enum { N = 10 };
enum { F_CTX = 1, F_KID = 2, F_SCROLL = 4 };

/* A list of N rows, position: relative and z-index auto, with text runs, a gradient, a border and a clip each (the clip: an
 * inline block with overflow hidden); the odd rows hold a positioned child (z-index auto) between two runs of text. F_CTX: the
 * list is a stacking context (z-index 0), else the rows are in the root context. F_KID: row 7 holds a child with a z-index.
 * F_SCROLL: the list is in a scroll container. */
static void rows_page(char *buf, size_t cap, int fl)
{
    const bool ctx = (fl & F_CTX) != 0, kid = (fl & F_KID) != 0;
    int len = snprintf(buf, cap,
                       "<style>body{font:14px sans-serif} #list{position:relative;width:420px%s}"
                       " .row{position:relative;height:24px;border:1px solid #888;border-bottom-color:#c80;"
                       "background-image:linear-gradient(#fff,#cce)}"
                       " .row.o{opacity:.5} .row.t{transform:translateX(3px)} .row.c{color:#c00} .row.k{border-left-color:#0a0}"
                       " .row.z{z-index:1} .row.d{text-decoration:underline}"
                       " .clip{display:inline-block;width:40px;height:12px;overflow:hidden;background-color:#efe}"
                       " .pc{position:relative;color:#00c;background-color:#ffd} .zk{position:relative;z-index:1}"
                       " #list.g{opacity:.9} #list.p{perspective:500px} #list.f{filter:blur(0.5px)} #list.bg{background-color:#fafafa}"
                       " .row.st{position:static} .row.fx{background-image:linear-gradient(#fff,#eee);background-attachment:fixed}"
                       " .tk{display:inline-block;transform:translateX(1px);background-color:#fdd} .io{opacity:.6;color:#060}"
                       " .pc.po{opacity:.7} #list.i{isolation:isolate} #list.m{mix-blend-mode:multiply} #sc{overflow:auto;height:150px;width:460px}"
                       " #big{height:200px;background-color:#ddd}</style>%s<div id=list>",
                       ctx ? ";z-index:0" : "", (fl & F_SCROLL) != 0 ? "<div id=sc>" : "");
    for (int i = 0; i < N; i++) {
        len += snprintf(buf + len, cap - (size_t)len, "<div id=r%d class=row>row %d <span class=clip>clipped text %d long</span>", i,
                        i, i);
        if (i % 2 == 1) {
            len += snprintf(buf + len, cap - (size_t)len, " <span id=p%d class=pc>pos %d</span> tail", i, i);
        }
        if (i == 3) {
            len += snprintf(buf + len, cap - (size_t)len, " <span class=tk>moved</span> <span class=io>faded</span>");
        }
        if (kid && i == 7) {
            len += snprintf(buf + len, cap - (size_t)len, " <span id=zk class=zk>z</span>");
        }
        len += snprintf(buf + len, cap - (size_t)len, "</div>");
    }
    (void)snprintf(buf + len, cap - (size_t)len, "</div>%s<div id=big>big</div>", (fl & F_SCROLL) != 0 ? "</div>" : "");
}

/* The rows of mask get the class "row extra"; the others keep theirs. */
static void rows_set(ph *h, uint32_t mask, const char *extra)
{
    for (int i = 0; i < N; i++) {
        if ((mask >> i) & 1u) {
            char id[16], cls[64];
            (void)snprintf(id, sizeof id, "r%d", i);
            (void)snprintf(cls, sizeof cls, "row%s%s", extra[0] != '\0' ? " " : "", extra);
            set_class(h, id, cls);
        }
    }
}

typedef struct step_want {
    uint32_t came, went; /* contexts that came and went in place */
    uint32_t rebuilt;    /* units built again: the runs that came or went and the dirty contexts */
    bool other;          /* no context came or went: the change is left to the paths for changed contexts */
} step_want;

/* Lays out and paints the change made: it must be a restack in place (no list built whole, the items of the rest copied), with
 * the counts of w, equal to a full build, with a damage that covers the diff and lies inside lim. */
static void restack_step(ph *h, embi_paint_cache *c, pair *p, step_want w, const float *lim)
{
    (void)embi_layout_document(h->eng, h->doc);
    embi_paint_work w0, w1;
    embi_paint_cache_work(c, &w0);
    pair_paint(h, c, p, true);
    embi_paint_cache_work(c, &w1);
    EMB_REQUIRE(equals_full(h, &p->l[p->cur]));
    EMB_CHECK(embi_paint_cache_last_incremental(c));
    EMB_CHECK_EQ_INT((int)(w1.full - w0.full), 0);
    EMB_CHECK_EQ_INT((int)(w1.restacks - w0.restacks), w.came + w.went > 0 ? 1 : 0);
    if (w.other) {
        EMB_CHECK_EQ_INT((int)(w1.came + w1.went), 0);
        EMB_CHECK_EQ_INT(pair_damage(c, p, lim), 0);
        return;
    }
    EMB_CHECK_EQ_INT((int)(w1.batches - w0.batches), 1);
    EMB_CHECK_EQ_INT((int)w1.came, (int)w.came);
    EMB_CHECK_EQ_INT((int)w1.went, (int)w.went);
    EMB_CHECK_EQ_INT((int)w1.rebuilt, (int)w.rebuilt);
    EMB_CHECK_EQ_INT((int)(w1.painted + w1.copied), (int)p->l[p->cur].items.len);
    EMB_CHECK(w1.copied > 0);  /* the rows that did not change and the block after the list */
    EMB_CHECK(w1.painted > 0); /* the runs built again */
    EMB_CHECK_EQ_INT(pair_damage(c, p, lim), 0);
}

/* Lays out and paints the change made: the restack in place must not take it (a list built whole); the list equals a full build,
 * and the damage, when given, covers the diff. */
static void guard_step(ph *h, embi_paint_cache *c, pair *p)
{
    (void)embi_layout_document(h->eng, h->doc);
    embi_paint_work w0, w1;
    embi_paint_cache_work(c, &w0);
    pair_paint(h, c, p, true);
    embi_paint_cache_work(c, &w1);
    EMB_REQUIRE(equals_full(h, &p->l[p->cur]));
    EMB_CHECK_EQ_INT((int)(w1.full - w0.full), 1);
    EMB_CHECK_EQ_INT((int)(w1.restacks - w0.restacks), 0);
    EMB_CHECK_EQ_INT((int)(w1.came + w1.went), 0);
    const int d = pair_damage(c, p, nullptr);
    EMB_CHECK(d == 0 || d == 1);
}

typedef struct fixture {
    ph h;
    embi_paint_cache *c;
    pair p;
    uint32_t fails0;
    float in_list[4];
} fixture;

static void fx_open_html(fixture *x, const char *page)
{
    embi_incr_set_verify(2);
    x->fails0 = embi_incr_verify_failures();
    x->h = ph_make(page, "");
    x->c = embi_paint_cache_create();
    pair_open(&x->p);
    pair_paint(&x->h, x->c, &x->p, false);
    box_of(&x->h, "list", 8.0f, x->in_list);
    x->in_list[2] += 3.0f; /* the move of a transform */
}

static void fx_open(fixture *x, int fl)
{
    static char page[8192];
    rows_page(page, sizeof page, fl);
    fx_open_html(x, page);
}

static void fx_close(fixture *x)
{
    EMB_CHECK(embi_incr_verify_failures() == x->fails0);
    embi_incr_set_verify(0);
    pair_free(&x->p);
    embi_paint_cache_free(x->c);
    ph_free(&x->h);
}

/* Rows become contexts and stop being ones, one row with and one without a positioned child, then many at once, by an opacity
 * (a group) and by a transform: every paint builds the runs of those rows only, copies the rest, and equals a full build. The
 * restacked rows paint text runs, a gradient, borders and a clip. */
EMB_TEST(z_auto_rows_become_contexts_and_stop_in_place)
{
    fixture x;
    fx_open(&x, F_CTX);
    const embi_dl *l = &x.p.l[x.p.cur];
    EMB_REQUIRE(count_kind(l, EMBI_DI_TEXT) >= 2u * N && count_kind(l, EMBI_DI_GRADIENT) >= N && count_kind(l, EMBI_DI_BORDER) >= N);
    EMB_REQUIRE(count_clipped(l) >= N);
    const uint32_t ctxs0 = l->ctxs.len;
    /* row 4 (no positioned child), row 5 (one), alone */
    static const char *const how[] = {"o", "t", "o t"};
    for (int k = 0; k < 3; k++) {
        for (int r = 4; r <= 5; r++) {
            rows_set(&x.h, 1u << r, how[k]);
            restack_step(&x.h, x.c, &x.p, (step_want){1, 0, 1, false}, x.in_list);
            EMB_CHECK_EQ_INT((int)x.p.l[x.p.cur].ctxs.len, (int)ctxs0 + 1);
            const uint32_t layers = count_kind(&x.p.l[x.p.cur], EMBI_DI_LAYER_BEGIN);
            rows_set(&x.h, 1u << r, "");
            restack_step(&x.h, x.c, &x.p, (step_want){0, 1, 1, false}, x.in_list);
            EMB_CHECK_EQ_INT((int)x.p.l[x.p.cur].ctxs.len, (int)ctxs0);
            /* an opacity groups the row; a transform alone does not */
            EMB_CHECK_EQ_INT((int)count_kind(&x.p.l[x.p.cur], EMBI_DI_LAYER_BEGIN) + (how[k][0] == 'o' ? 1 : 0), (int)layers);
        }
    }
    /* the first, the last, and every row: they come and go together */
    static const uint32_t masks[] = {0x1u | (1u << (N - 1)), 0x2AAu, (1u << N) - 1u};
    for (int m = 0; m < 3; m++) {
        const uint32_t n = popcount(masks[m]);
        rows_set(&x.h, masks[m], "o");
        restack_step(&x.h, x.c, &x.p, (step_want){n, 0, n, false}, x.in_list);
        EMB_CHECK_EQ_INT((int)x.p.l[x.p.cur].ctxs.len, (int)(ctxs0 + n));
        /* some go while the others stay, and their items change (a ctx built again) */
        const uint32_t half = masks[m] & 0x1Fu;
        if (half != 0 && half != masks[m]) {
            rows_set(&x.h, half, "");
            rows_set(&x.h, masks[m] & ~0x1Fu, "o c");
            restack_step(&x.h, x.c, &x.p, (step_want){0, popcount(half), n, false}, x.in_list);
            rows_set(&x.h, masks[m] & ~0x1Fu, "");
            restack_step(&x.h, x.c, &x.p, (step_want){0, n - popcount(half), n - popcount(half), false}, x.in_list);
        } else {
            rows_set(&x.h, masks[m], "");
            restack_step(&x.h, x.c, &x.p, (step_want){0, n, n, false}, x.in_list);
        }
        EMB_CHECK_EQ_INT((int)x.p.l[x.p.cur].ctxs.len, (int)ctxs0);
    }
    fx_close(&x);
}

/* A context in the middle comes while a sibling's items change: the sibling a context of its own (it is built with the run that
 * came, in one pass), or a plain row (its items are the list's: the list is built again, with the run inside it). */
EMB_TEST(a_context_in_the_middle_comes_while_a_sibling_changes)
{
    fixture x;
    fx_open(&x, F_CTX);
    rows_set(&x.h, 1u << 6, "o");
    restack_step(&x.h, x.c, &x.p, (step_want){1, 0, 1, false}, x.in_list);
    /* the sibling a context: its items change (a color and a border) as row 5 comes, and as it goes */
    rows_set(&x.h, 1u << 5, "o");
    rows_set(&x.h, 1u << 6, "o c k");
    restack_step(&x.h, x.c, &x.p, (step_want){1, 0, 2, false}, x.in_list);
    rows_set(&x.h, 1u << 5, "o c");
    rows_set(&x.h, 1u << 6, "o d");
    restack_step(&x.h, x.c, &x.p, (step_want){0, 0, 2, true}, x.in_list); /* both stay contexts */
    /* row 5 stays a context while its transform comes and its opacity goes: a context in both lists is not restacked in place */
    rows_set(&x.h, 1u << 5, "t");
    guard_step(&x.h, x.c, &x.p);
    rows_set(&x.h, 1u << 5, "");
    rows_set(&x.h, 1u << 6, "o");
    restack_step(&x.h, x.c, &x.p, (step_want){0, 1, 2, false}, x.in_list);
    /* the sibling a plain row: its items are the list's, which is built again with the run of row 5 inside it */
    rows_set(&x.h, 1u << 6, "");
    restack_step(&x.h, x.c, &x.p, (step_want){0, 1, 1, false}, x.in_list);
    rows_set(&x.h, 1u << 5, "o");
    rows_set(&x.h, 1u << 4, "c");
    restack_step(&x.h, x.c, &x.p, (step_want){0, 0, 1, false}, x.in_list);
    rows_set(&x.h, 1u << 5, "");
    rows_set(&x.h, 1u << 4, "");
    restack_step(&x.h, x.c, &x.p, (step_want){0, 0, 1, false}, x.in_list);
    /* a context before the run that goes and one after it, both staying, one of them changing */
    rows_set(&x.h, (1u << 2) | (1u << 6) | (1u << 8), "o");
    restack_step(&x.h, x.c, &x.p, (step_want){3, 0, 3, false}, x.in_list);
    /* row 3, which holds an inline group and a context, comes and goes after row 2, a context that stays */
    for (int k = 0; k < 2; k++) {
        rows_set(&x.h, 1u << 3, k == 0 ? "o" : "");
        restack_step(&x.h, x.c, &x.p, (step_want){k == 0 ? 1u : 0u, k == 0 ? 0u : 1u, 1, false}, x.in_list);
    }
    /* the list around them changes its own paint: it is built with the contexts that came, as the restack left them */
    set_class(&x.h, "list", "bg");
    restack_step(&x.h, x.c, &x.p, (step_want){0, 0, 1, true}, x.in_list);
    rows_set(&x.h, 1u << 6, "");
    rows_set(&x.h, 1u << 8, "o c");
    restack_step(&x.h, x.c, &x.p, (step_want){0, 1, 2, false}, x.in_list);
    rows_set(&x.h, 1u << 6, "t");
    rows_set(&x.h, 1u << 2, "o c");
    restack_step(&x.h, x.c, &x.p, (step_want){1, 0, 2, false}, x.in_list);
    rows_set(&x.h, (1u << 2) | (1u << 6) | (1u << 8), "");
    restack_step(&x.h, x.c, &x.p, (step_want){0, 3, 3, false}, x.in_list);
    set_class(&x.h, "list", "");
    restack_step(&x.h, x.c, &x.p, (step_want){0, 0, 1, true}, x.in_list);
    fx_close(&x);
}

/* The rows in the root context: they come and go in place alone (the damage is the root's, the whole page), but a plain row
 * that changes with them dirties the root context, and the list is built whole. */
EMB_TEST(rows_of_the_root_context)
{
    fixture x;
    fx_open(&x, 0);
    for (int k = 0; k < 2; k++) {
        rows_set(&x.h, 0x3F0u, "o");
        restack_step(&x.h, x.c, &x.p, (step_want){6, 0, 6, false}, nullptr);
        rows_set(&x.h, 0x3F0u, "");
        restack_step(&x.h, x.c, &x.p, (step_want){0, 6, 6, false}, nullptr);
    }
    rows_set(&x.h, 1u << 3, "o");
    rows_set(&x.h, 1u << 2, "c");
    guard_step(&x.h, x.c, &x.p);
    rows_set(&x.h, 1u << 3, "");
    rows_set(&x.h, 1u << 2, "");
    guard_step(&x.h, x.c, &x.p);
    fx_close(&x);
}

/* Rows whose paint order changes keep to the build of the list: a row with z-index 1 (it paints after the z-index auto rows),
 * and a row with a z-index child (as a context, the child paints in the row's lists; as a unit, in the list's). */
EMB_TEST(rows_whose_order_changes_are_not_restacked_in_place)
{
    fixture x;
    fx_open(&x, F_CTX | F_KID);
    for (int k = 0; k < 2; k++) {
        rows_set(&x.h, 1u << 3, "z");
        guard_step(&x.h, x.c, &x.p);
        rows_set(&x.h, 1u << 3, "");
        guard_step(&x.h, x.c, &x.p);
        rows_set(&x.h, 1u << 7, "o");
        guard_step(&x.h, x.c, &x.p);
        rows_set(&x.h, 1u << 7, "");
        guard_step(&x.h, x.c, &x.p);
    }
    /* with z-index 1 and an opacity: a context both ways (no restack), the opacity comes and goes */
    rows_set(&x.h, 1u << 2, "z");
    guard_step(&x.h, x.c, &x.p);
    rows_set(&x.h, 1u << 2, "z o");
    (void)embi_layout_document(x.h.eng, x.h.doc);
    embi_paint_work w0, w1;
    embi_paint_cache_work(x.c, &w0);
    pair_paint(&x.h, x.c, &x.p, true);
    embi_paint_cache_work(x.c, &w1);
    EMB_REQUIRE(equals_full(&x.h, &x.p.l[x.p.cur]));
    EMB_CHECK_EQ_INT((int)(w1.restacks - w0.restacks), 0);
    /* the list a group (the rows' contexts fold into it or not) or under a perspective: the list is built */
    static const char *const lc[] = {"g", "p", "f", "m"};
    for (int k = 0; k < 4; k++) {
        set_class(&x.h, "list", lc[k]);
        (void)embi_layout_document(x.h.eng, x.h.doc);
        pair_paint(&x.h, x.c, &x.p, true);
        EMB_REQUIRE(equals_full(&x.h, &x.p.l[x.p.cur]));
        rows_set(&x.h, 1u << 4, "o");
        guard_step(&x.h, x.c, &x.p);
        rows_set(&x.h, 1u << 4, "");
        guard_step(&x.h, x.c, &x.p);
        set_class(&x.h, "list", "");
        (void)embi_layout_document(x.h.eng, x.h.doc);
        pair_paint(&x.h, x.c, &x.p, true);
        EMB_REQUIRE(equals_full(&x.h, &x.p.l[x.p.cur]));
    }
    /* a row and its positioned child come together, and go (one run inside the other): the list is built */
    for (int k = 0; k < 2; k++) {
        rows_set(&x.h, 1u << 1, k == 0 ? "o" : "");
        set_class(&x.h, "p1", k == 0 ? "pc po" : "pc");
        guard_step(&x.h, x.c, &x.p);
    }
    /* an isolated list is no group the rows fold into: they restack in place */
    set_class(&x.h, "list", "i");
    (void)embi_layout_document(x.h.eng, x.h.doc);
    pair_paint(&x.h, x.c, &x.p, true);
    EMB_REQUIRE(equals_full(&x.h, &x.p.l[x.p.cur]));
    for (int k = 0; k < 2; k++) {
        rows_set(&x.h, 1u << 4, k == 0 ? "o" : "");
        restack_step(&x.h, x.c, &x.p, (step_want){k == 0 ? 1u : 0u, k == 0 ? 0u : 1u, 1, false}, x.in_list);
    }
    set_class(&x.h, "list", "");
    guard_step(&x.h, x.c, &x.p);
    /* a row that is not positioned: as a context it paints with the positioned ones, after the blocks of the list */
    rows_set(&x.h, 1u << 4, "st");
    guard_step(&x.h, x.c, &x.p);
    for (int k = 0; k < 2; k++) {
        rows_set(&x.h, 1u << 4, k == 0 ? "st o" : "st");
        guard_step(&x.h, x.c, &x.p);
    }
    rows_set(&x.h, 1u << 4, "");
    guard_step(&x.h, x.c, &x.p);
    /* a row comes in place with a fixed background (it follows the scroll offsets): the damage is left to the diff when the list
     * was not rigid before; it goes with it, and the damage is given */
    for (int k = 0; k < 2; k++) {
        rows_set(&x.h, 1u << 8, k == 0 ? "fx o" : "");
        (void)embi_layout_document(x.h.eng, x.h.doc);
        embi_paint_work w2, w3;
        embi_paint_cache_work(x.c, &w2);
        pair_paint(&x.h, x.c, &x.p, true);
        embi_paint_cache_work(x.c, &w3);
        EMB_REQUIRE(equals_full(&x.h, &x.p.l[x.p.cur]));
        EMB_CHECK_EQ_INT((int)(w3.full - w2.full), 0);
        EMB_CHECK_EQ_INT((int)(w3.came + w3.went), 1);
        EMB_CHECK_EQ_INT(pair_damage(x.c, &x.p, nullptr), k == 0 ? 1 : 0);
    }
    /* a row restacked in place next to one with a z-index child */
    rows_set(&x.h, 1u << 2, "");
    guard_step(&x.h, x.c, &x.p);
    rows_set(&x.h, 1u << 6, "o");
    restack_step(&x.h, x.c, &x.p, (step_want){1, 0, 1, false}, x.in_list);
    rows_set(&x.h, 1u << 6, "");
    restack_step(&x.h, x.c, &x.p, (step_want){0, 1, 1, false}, x.in_list);
    fx_close(&x);
}


/* The list in a scroll container that is scrolled: the runs built again are in the scroll's space, as they were. */
EMB_TEST(rows_in_a_scrolled_container_restack_in_place)
{
    fixture x;
    fx_open(&x, F_CTX | F_SCROLL);
    embi_element *sc = ph_id(&x.h, "sc");
    EMB_REQUIRE(sc != nullptr && sc->box != nullptr);
    EMB_REQUIRE(embi_paint_scroll_by(x.h.eng, x.h.doc, ((embi_box *)sc->box)->frag, 0.0f, 37.0f, false, 800.0f, 600.0f));
    (void)embi_layout_document(x.h.eng, x.h.doc);
    pair_paint(&x.h, x.c, &x.p, true);
    EMB_REQUIRE(equals_full(&x.h, &x.p.l[x.p.cur]));
    for (int k = 0; k < 2; k++) {
        /* row 3 holds a context with a transform: made again in the scroll's space */
        rows_set(&x.h, 0x0F8u, k == 0 ? "o" : "t");
        restack_step(&x.h, x.c, &x.p, (step_want){5, 0, 5, false}, nullptr);
        rows_set(&x.h, 0x0F8u, "");
        restack_step(&x.h, x.c, &x.p, (step_want){0, 5, 5, false}, nullptr);
    }
    fx_close(&x);
}

/* A list (classes list_cls) of n rows, position: relative and z-index auto, with a gradient and a border; row i holds text and
 * content[i]. */
static void mini_page(char *buf, size_t cap, const char *list_cls, int n, const char *const *content)
{
    int len = snprintf(buf, cap,
                       "<style>body{font:14px sans-serif} #list{position:relative;width:420px} #list.ctx{z-index:0}"
                       " #list.g{opacity:.9} #list.t{transform:translateX(2px)}"
                       " .row{position:relative;min-height:24px;border:1px solid #888;background-image:linear-gradient(#fff,#cce)}"
                       " .o{opacity:.5} .t{transform:translateX(3px)} .c{color:#c00} .row.tb{display:table}"
                       " .pc{position:relative;color:#00c;background-color:#ffd} .fxd{position:fixed;right:0;bottom:0;background-color:#fcc}"
                       " .ab{position:absolute;left:2px;top:2px;background-color:#cfc}"
                       " .tc{border-collapse:collapse;border:2px solid #333} .tc td{border:1px solid #f00}"
                       " .ts{border-spacing:3px} .ts td{background-color:#ddd} #big{height:200px;background-color:#ddd}"
                       " .row.pfr::before{content:'F';position:fixed;right:30px;top:30px;background-color:#ff0}"
                       " .fpb::before{content:'F';position:fixed;right:5px;top:5px;background-color:#f0f}"
                       " .pf::before{content:'F';position:fixed;right:20px;bottom:20px;background-color:#0f0}</style>"
                       "<div id=list class='%s'>",
                       list_cls);
    for (int i = 0; i < n; i++) {
        len += snprintf(buf + len, cap - (size_t)len, "<div id=r%d class=row>row %d <span>plain</span> %s</div>", i, i, content[i]);
    }
    (void)snprintf(buf + len, cap - (size_t)len, "</div><div id=big>big</div>");
}

/* Lays out and paints the change made, by whatever path: the list equals a full build. */
static void any_step(ph *h, embi_paint_cache *c, pair *p)
{
    (void)embi_layout_document(h->eng, h->doc);
    pair_paint(h, c, p, true);
    EMB_REQUIRE(equals_full(h, &p->l[p->cur]));
}

/* A row whose subtree in the DOM holds a box laid out outside the row (a fixed box inside a span, whose fragment hangs off the
 * root, and a fixed box with an absolute box inside it) does not come or go in place: the run of the row would not paint it. The plain rows next to them
 * still do. In the root context and in a list that is a context. */
EMB_TEST(a_row_with_a_box_laid_out_outside_it_is_not_restacked_in_place)
{
    static const char *const content[] = {"text only", "<span>in <span class=fxd>fixed</span></span> tail", "text only",
                                          "<span class=fxd>fixed <span class=ab>abs</span></span> tail", "text only"};
    static const char *const lists[] = {"ctx", ""};
    for (int l = 0; l < 2; l++) {
        static char page[8192];
        mini_page(page, sizeof page, lists[l], 5, content);
        fixture x;
        fx_open_html(&x, page);
        rows_set(&x.h, 1u << 0, "o");
        restack_step(&x.h, x.c, &x.p, (step_want){1, 0, 1, false}, nullptr);
        rows_set(&x.h, 1u << 0, "");
        restack_step(&x.h, x.c, &x.p, (step_want){0, 1, 1, false}, nullptr);
        for (int r = 1; r <= 3; r += 2) {
            rows_set(&x.h, 1u << r, "o");
            guard_step(&x.h, x.c, &x.p);
            rows_set(&x.h, 1u << r, "");
            guard_step(&x.h, x.c, &x.p);
        }
        fx_close(&x);
    }
}

/* A row that comes in place ends its run where the next unit starts: the items between them that no record holds (the
 * backgrounds and borders of a table that follows) are the next unit's, and the restack does not take them. A row before a
 * row that is a table; a row moved before a block with a table of positioned rows and cells. */
EMB_TEST(a_restack_does_not_take_the_items_of_the_next_unit)
{
    static const char *const plain[] = {"text only", "text only", "text only"};
    static const char *const lists[] = {"", "ctx"};
    for (int l = 0; l < 2; l++) {
        static char page[8192];
        mini_page(page, sizeof page, lists[l], 3, plain);
        fixture x;
        fx_open_html(&x, page);
        rows_set(&x.h, 1u << 1, "tb");
        any_step(&x.h, x.c, &x.p);
        rows_set(&x.h, 1u << 0, "o");
        guard_step(&x.h, x.c, &x.p);
        /* as it goes, its run is the context's, which ends where the context did */
        rows_set(&x.h, 1u << 0, "");
        restack_step(&x.h, x.c, &x.p, (step_want){0, 1, 1, false}, nullptr);
        fx_close(&x);
    }
    static const char *const table[] = {"<table class=ts><tr class=pc><td class=pc>a<td>b</table>", "text only"};
    static char page[8192];
    mini_page(page, sizeof page, "ctx", 2, table);
    fixture x;
    fx_open_html(&x, page);
    embi_element *r0 = ph_id(&x.h, "r0"), *r1 = ph_id(&x.h, "r1");
    EMB_REQUIRE(r0 != nullptr && r1 != nullptr);
    EMB_REQUIRE(embi_el_set_attribute(r0, S("style"), embi_dstr_from_utf8(x.h.doc->slab, S("position:static"))) == EMBI_DOM_OK);
    any_step(&x.h, x.c, &x.p);
    EMB_REQUIRE(embi_pre_insert(r0->base.parent, &r1->base, &r0->base) == EMBI_DOM_OK);
    any_step(&x.h, x.c, &x.p);
    rows_set(&x.h, 1u << 1, "t");
    guard_step(&x.h, x.c, &x.p);
    fx_close(&x);
}

/* The damage of a restack is checked (EMBER_VERIFY_INCREMENTAL) against the rects of the items that differ, not against their
 * merged rects: rows in the root context with a collapsed table, whose diff has more rects than are merged one by one (they
 * become one bounding box, which holds pixels that did not change); and a row inside a list with an opacity whose group (the
 * list's) shrinks as the row stops being a group of its own (the end of the list's group moves; its other rows did not change).
 * fx_close finds no failure of the verification. */
EMB_TEST(the_damage_of_a_restack_is_checked_against_the_items_that_differ)
{
    static const char *const many[] = {"text only", "<table class=tc><tr><td>a<td>b</table> tail", "text only", "text only",
                                       "text only"};
    static char page[8192];
    mini_page(page, sizeof page, "", 5, many);
    fixture x;
    fx_open_html(&x, page);
    rows_set(&x.h, (1u << 1) | (1u << 4), "o");
    restack_step(&x.h, x.c, &x.p, (step_want){2, 0, 2, false}, nullptr);
    rows_set(&x.h, (1u << 1) | (1u << 4), "");
    restack_step(&x.h, x.c, &x.p, (step_want){0, 2, 2, false}, nullptr);
    fx_close(&x);

    static const char *const plain[] = {"text only", "text only", "text only", "text only"};
    mini_page(page, sizeof page, "g t", 4, plain);
    fx_open_html(&x, page);
    rows_set(&x.h, 1u << 3, "o t");
    any_step(&x.h, x.c, &x.p);
    rows_set(&x.h, 1u << 3, "c t");
    any_step(&x.h, x.c, &x.p);
    EMB_CHECK_EQ_INT(pair_damage(x.c, &x.p, nullptr), 0);
    rows_set(&x.h, 1u << 3, "o t");
    any_step(&x.h, x.c, &x.p);
    EMB_CHECK_EQ_INT(pair_damage(x.c, &x.p, nullptr), 0);
    fx_close(&x);
}

/* Sets the inline style of id. */
static void set_style(ph *h, const char *id, const char *style)
{
    embi_element *el = ph_id(h, id);
    EMB_REQUIRE(el != nullptr);
    EMB_REQUIRE(embi_el_set_attribute(el, S("style"), embi_dstr_from_utf8(h->doc->slab, S(style))) == EMBI_DOM_OK);
}

/* A row whose fragments hold the paint of an ancestor (the marker of a list item around the rows, set in the first line of the
 * first row) does not come or go in place: its run holds an item that is the ancestor's, which the context of the row would
 * take with it. The list a list item, then the body. */
EMB_TEST(a_row_that_paints_the_marker_of_an_ancestor_is_not_restacked_in_place)
{
    static const char *const plain[] = {"text only", "text only", "text only"};
    static const char *const holder[] = {"list", "body"};
    for (int k = 0; k < 2; k++) {
        static char page[8192], with_body[8300];
        mini_page(page, sizeof page, "", 3, plain);
        (void)snprintf(with_body, sizeof with_body, "<body id=body>%s", page);
        fixture x;
        fx_open_html(&x, with_body);
        set_style(&x.h, holder[k], "display:list-item;margin-left:30px");
        any_step(&x.h, x.c, &x.p);
        rows_set(&x.h, 1u << 0, "o");
        guard_step(&x.h, x.c, &x.p);
        rows_set(&x.h, 1u << 0, "");
        guard_step(&x.h, x.c, &x.p);
        /* a row whose first line holds no marker still does */
        rows_set(&x.h, 1u << 1, "o");
        restack_step(&x.h, x.c, &x.p, (step_want){1, 0, 1, false}, nullptr);
        rows_set(&x.h, 1u << 1, "");
        restack_step(&x.h, x.c, &x.p, (step_want){0, 1, 1, false}, nullptr);
        fx_close(&x);
    }
}

/* A row whose subtree generates a fixed pseudo-element (its own ::before, the ::before of a block inside it, of a span inside it)
 * does not come or go in place: the fragment of the pseudo-element hangs off the root, and the run of the row would not paint it.
 * In the root context and in a list that is a context. */
EMB_TEST(a_row_with_a_fixed_pseudo_element_is_not_restacked_in_place)
{
    static const char *const content[] = {"text only", "<div class=fpb>fp</div>", "<span class=pf>pf</span> tail", "text only"};
    static const char *const lists[] = {"", "ctx"};
    for (int l = 0; l < 2; l++) {
        static char page[8192];
        mini_page(page, sizeof page, lists[l], 4, content);
        fixture x;
        fx_open_html(&x, page);
        rows_set(&x.h, 1u << 3, "pfr");
        any_step(&x.h, x.c, &x.p);
        for (int r = 1; r <= 3; r++) {
            rows_set(&x.h, 1u << r, r == 3 ? "pfr o" : "o");
            guard_step(&x.h, x.c, &x.p);
            rows_set(&x.h, 1u << r, r == 3 ? "pfr" : "");
            guard_step(&x.h, x.c, &x.p);
        }
        /* the plain row next to them still does */
        rows_set(&x.h, 1u << 0, "o");
        restack_step(&x.h, x.c, &x.p, (step_want){1, 0, 1, false}, nullptr);
        rows_set(&x.h, 1u << 0, "");
        restack_step(&x.h, x.c, &x.p, (step_want){0, 1, 1, false}, nullptr);
        fx_close(&x);
    }
}

/* A row restacked in place while another element changes: the context that the change dirties is found from every box the
 * element generated, not from its own fragment only. Row 1 holds a block with a fixed ::before, whose fragment is in the root
 * context: as the color of row 1 comes back (its pseudo-element changes) and row 2 comes as a context, the root context is
 * dirty, and the restack in place does not take the step. */
EMB_TEST(a_restack_finds_the_contexts_of_every_box_of_a_changed_element)
{
    static const char *const content[] = {"text only", "<div class=fpb>fp</div>", "text only"};
    static char page[8192];
    mini_page(page, sizeof page, "ctx", 3, content);
    fixture x;
    fx_open_html(&x, page);
    rows_set(&x.h, 1u << 1, "c");
    any_step(&x.h, x.c, &x.p);
    rows_set(&x.h, 1u << 1, "");
    rows_set(&x.h, 1u << 2, "o");
    (void)embi_layout_document(x.h.eng, x.h.doc);
    embi_paint_work w0, w1;
    embi_paint_cache_work(x.c, &w0);
    pair_paint(&x.h, x.c, &x.p, true);
    embi_paint_cache_work(x.c, &w1);
    EMB_REQUIRE(equals_full(&x.h, &x.p.l[x.p.cur]));
    EMB_CHECK_EQ_INT((int)(w1.restacks - w0.restacks), 0);
    EMB_CHECK_EQ_INT((int)(w1.came + w1.went), 0);
    EMB_CHECK_EQ_INT(pair_damage(x.c, &x.p, nullptr), 0);
    rows_set(&x.h, 1u << 2, "");
    any_step(&x.h, x.c, &x.p);
    fx_close(&x);
}

/* A row that holds an SVG changes while the next row comes as a context, so that the list is built again over the tables of the
 * list (a scratch build that moves its entries into them): the transforms that the SVG makes in that build are its own, not the
 * equal ones that the list held, which the unit built with it moves its own over. A color (the list built again in a batch with
 * the row that came) and an underline (the list built again with the run that came in place). */
EMB_TEST(an_svg_built_over_the_tables_of_the_list_makes_its_own_transforms)
{
    static const char *const content[] = {"<svg width=60 height=20><rect width=10 height=10 /></svg>", "text only", "text only"};
    static char page[8192];
    mini_page(page, sizeof page, "ctx", 3, content);
    fixture x;
    fx_open_html(&x, page);
    rows_set(&x.h, 1u << 0, "c");
    rows_set(&x.h, 1u << 1, "t");
    (void)embi_layout_document(x.h.eng, x.h.doc);
    embi_paint_work w0, w1;
    embi_paint_cache_work(x.c, &w0);
    pair_paint(&x.h, x.c, &x.p, true);
    embi_paint_cache_work(x.c, &w1);
    EMB_REQUIRE(equals_full(&x.h, &x.p.l[x.p.cur]));
    EMB_CHECK(embi_paint_cache_last_incremental(x.c));
    EMB_CHECK_EQ_INT((int)(w1.full - w0.full), 0);
    EMB_CHECK_EQ_INT((int)(w1.batches - w0.batches), 1);
    EMB_CHECK_EQ_INT(pair_damage(x.c, &x.p, nullptr), 0);
    rows_set(&x.h, 1u << 0, "");
    rows_set(&x.h, 1u << 1, "");
    any_step(&x.h, x.c, &x.p);
    rows_set(&x.h, 1u << 0, "d");
    rows_set(&x.h, 1u << 1, "t");
    restack_step(&x.h, x.c, &x.p, (step_want){1, 0, 1, false}, nullptr);
    rows_set(&x.h, 1u << 0, "");
    rows_set(&x.h, 1u << 1, "");
    restack_step(&x.h, x.c, &x.p, (step_want){0, 1, 1, false}, nullptr);
    fx_close(&x);
}

/* The body is a context of its own and its background (the canvas's) changes as a row comes as a context: a restack in place
 * would build the body's context, not the root's, which paints the canvas fill from the body, and the damage of the restack
 * would not hold the canvas. The list is built, and its damage is the diff's. */
EMB_TEST(a_restack_with_a_changed_body_builds_the_list)
{
    static const char *const plain[] = {"text only", "text only", "text only"};
    static char page[8192], with_body[8300];
    mini_page(page, sizeof page, "", 3, plain);
    (void)snprintf(with_body, sizeof with_body, "<body id=body style='position:relative;z-index:0'>%s", page);
    fixture x;
    fx_open_html(&x, with_body);
    static const char *const bg[] = {"position:relative;z-index:0;background-color:#fee", "position:relative;z-index:0"};
    for (int k = 0; k < 2; k++) {
        set_style(&x.h, "body", bg[k]);
        rows_set(&x.h, 1u << 1, k == 0 ? "o" : "");
        (void)embi_layout_document(x.h.eng, x.h.doc);
        embi_paint_work w0, w1;
        embi_paint_cache_work(x.c, &w0);
        pair_paint(&x.h, x.c, &x.p, true);
        embi_paint_cache_work(x.c, &w1);
        EMB_REQUIRE(equals_full(&x.h, &x.p.l[x.p.cur]));
        EMB_CHECK_EQ_INT((int)(w1.came + w1.went), 0);
        const int d = pair_damage(x.c, &x.p, nullptr);
        EMB_CHECK(d == 0 || d == 1);
    }
    fx_close(&x);
}

/* A row and a flex box inside it come and go as contexts in turns, so that the transform entries each leaves unnamed become
 * the home it writes in later: the row's home holds the box's. Each entry is in one home only (the later one takes it), so
 * neither writes its entries over the other's live ones. */
EMB_TEST(a_context_and_one_inside_it_do_not_share_the_entries_they_reuse)
{
    static const char *const content[] = {"text only", "text only",
                                          "<div id=q2 class=pc style='display:flex'><i style='order:2'>b</i><i style='order:1' class=pc>a</i></div>",
                                          "text only"};
    static char page[8192];
    mini_page(page, sizeof page, "", 4, content);
    fixture x;
    fx_open_html(&x, page);
    for (int rep = 0; rep < 2; rep++) {
        rows_set(&x.h, 1u << 2, "t");
        set_class(&x.h, "q2", "pc t");
        any_step(&x.h, x.c, &x.p);
        rows_set(&x.h, 1u << 2, "");
        any_step(&x.h, x.c, &x.p);
        set_class(&x.h, "q2", "pc");
        any_step(&x.h, x.c, &x.p);
        rows_set(&x.h, 1u << 2, "t");
        any_step(&x.h, x.c, &x.p);
        set_class(&x.h, "q2", "pc t");
        any_step(&x.h, x.c, &x.p);
        set_class(&x.h, "q2", "pc");
        rows_set(&x.h, 1u << 2, "");
        any_step(&x.h, x.c, &x.p);
    }
    fx_close(&x);
}

/* A scroll container whose content fits has no offset to show, and the list holds none for it. The scroll API clamps the
 * offset to the range, so it stays 0; an offset set on the fragment in the same frame as a restack (as a layout that kept its
 * fragments could) is not missed: the list is built. And a container that scrolls, scrolled by the API as a row comes. */
EMB_TEST(an_offset_set_in_the_frame_of_a_restack_is_painted)
{
    static const char *const plain[] = {"text only", "text only", "text only"};
    static char page[8192], with_sc[8400];
    mini_page(page, sizeof page, "ctx", 3, plain);
    /* the list and the block after it inside a scroll container: tall enough for the list alone, or not for both */
    const char *at = strstr(page, "<div id=list");
    EMB_REQUIRE(at != nullptr);
    for (int tall = 0; tall < 2; tall++) {
        (void)snprintf(with_sc, sizeof with_sc, "%.*s<div id=sc style='overflow:auto;width:460px;height:%s'>%s</div>",
                       (int)(at - page), page, tall == 0 ? "400px" : "150px", at);
        fixture x;
        fx_open_html(&x, with_sc);
        embi_element *sc = ph_id(&x.h, "sc");
        EMB_REQUIRE(sc != nullptr && sc->box != nullptr);
        embi_frag *sf = ((embi_box *)sc->box)->frag;
        EMB_REQUIRE(sf != nullptr);
        EMB_CHECK_EQ_INT(x.p.l[x.p.cur].scrolls.len > 0 ? 1 : 0, tall);
        for (int k = 0; k < 2; k++) {
            rows_set(&x.h, 1u << 1, k == 0 ? "o" : "");
            (void)embi_layout_document(x.h.eng, x.h.doc);
            if (tall == 0) {
                if (k == 0) {
                    EMB_CHECK(!embi_paint_scroll_by(x.h.eng, x.h.doc, sf, 0.0f, 20.0f, false, 800.0f, 600.0f));
                }
                embi_layout_frag_set_scroll(x.h.eng, x.h.doc, sf, 0.0f, k == 0 ? 20.0f : 0.0f);
            } else {
                EMB_CHECK(embi_paint_scroll_by(x.h.eng, x.h.doc, sf, 0.0f, k == 0 ? 20.0f : -20.0f, false, 800.0f, 600.0f));
            }
            pair_paint(&x.h, x.c, &x.p, true);
            EMB_REQUIRE(equals_full(&x.h, &x.p.l[x.p.cur]));
        }
        fx_close(&x);
    }
}

/* Whether every clip and scroll container of d comes after its parent (the order the frame and a scroll read them in). */
static bool parents_first(const embi_dl *d)
{
    for (uint32_t i = 1; i < d->clips.len; i++) {
        if (d->clips.data[i].parent >= i) {
            SDL_Log("  clip %u has parent %u", i, d->clips.data[i].parent);
            return false;
        }
    }
    for (uint32_t i = 0; i < d->scrolls.len; i++) {
        if (d->scrolls.data[i].parent > i) {
            SDL_Log("  scroll %u has parent %u", i, d->scrolls.data[i].parent - 1u);
            return false;
        }
    }
    return true;
}

/* A page of rows, each with boxes nested four deep, that toggle classes from a seeded sequence: a context (opacity, transform,
 * z-index), a clip with radii, a scroll container, a shadow, a gradient, a border. Classes flip in waves over every P-th row and
 * one at a time, rows are removed, put back and moved, and the scroll containers are scrolled, so that contexts come and go
 * and are built again with other numbers of clips and scroll containers than they made before. Every list must keep each
 * clip and scroll container after its parent (the order the frame and a scroll read them in), and equal a full build (but for
 * the rounding of what a scroll moved), also after an outer scroll container is scrolled (which moves the content of the ones
 * inside it). The seeds are ones where a build of a part once placed entries below their parents. */
enum { NR = 12, NLV = 5, NTK = 13 };
static const char *const nest_tk[NTK] = {"o", "t", "t2", "z", "cl", "sh", "gr", "sc", "bd", "tsh", "pe", "pb2", "pa2"};
static const char *const nest_lv[NLV] = {"r", "a", "b", "c", "d"};

static uint64_t nest_rng;

static uint32_t nest_rnd(void)
{
    nest_rng = nest_rng * 6364136223846793005ull + 1442695040888963407ull;
    return (uint32_t)(nest_rng >> 33);
}

static uint32_t nest_rn(uint32_t n)
{
    return nest_rnd() % n;
}

static void nest_page(char *buf, size_t cap)
{
    int len = snprintf(
        buf, cap,
        "<style>body{font:12px sans-serif;margin:0} #list{position:relative;width:420px}"
        " .row{position:relative;min-height:20px;border:1px solid #888;background-image:linear-gradient(#fff,#cce)}"
        " .n{position:relative;margin:2px 2px 2px 4px;padding:1px;border:1px solid #aaa;min-height:6px;background-color:#fafafa}"
        " .o{opacity:.5} .t{transform:translateX(3px)} .t2{transform:scale(1.02)} .z{z-index:0}"
        " .cl{overflow:hidden;border-radius:5px;height:16px} .sh{box-shadow:2px 2px 3px #444}"
        " .gr{background-image:linear-gradient(red,blue 40%%,green)} .sc{overflow:auto;height:14px;width:120px}"
        " .pe::before{content:'';display:block;height:7px;position:relative;opacity:.8;background:#fdd}"
        " .pe::after{content:'';display:block;height:7px;position:relative;transform:translateX(1px);background:#dfd}"
        " .pb2::before{box-shadow:1px 1px 2px #000;background-image:linear-gradient(red,blue 30%%,green)}"
        " .pa2::after{box-shadow:1px 1px 2px #333;background-image:linear-gradient(red,blue)}"
        " .bd{border:3px solid #a00;border-radius:3px} .tsh{text-shadow:1px 1px red;text-decoration:underline}</style>"
        "<div id=list>");
    for (int i = 0; i < NR; i++) {
        len += snprintf(buf + len, cap - (size_t)len,
                        "<div id=r%d class=row>row %d <span>p</span><div id=a%d class=n>a <span>t</span><div id=b%d class=n>b text"
                        "<div id=c%d class=n>c<div style='height:40px;width:200px;background:#eee'>pad</div></div></div>"
                        "<div id=d%d class=n>d more</div></div></div>",
                        i, i, i, i, i, i);
    }
    (void)snprintf(buf + len, cap - (size_t)len, "</div><div id=big>big</div>");
}

static uint32_t nest_mask[NR][NLV];

static void nest_apply(ph *h, int i, int lv)
{
    char id[16], cls[128];
    (void)snprintf(id, sizeof id, "%s%d", nest_lv[lv], i);
    if (ph_id(h, id) == nullptr) {
        return; /* in a row that is out of the document */
    }
    int n = snprintf(cls, sizeof cls, "%s", lv == 0 ? "row" : "n");
    for (int k = 0; k < NTK; k++) {
        if ((nest_mask[i][lv] >> k) & 1u) {
            n += snprintf(cls + n, sizeof cls - (size_t)n, " %s", nest_tk[k]);
        }
    }
    set_class(h, id, cls);
}

/* Whether got equals a full build, but for the rounding of the transforms that a scroll moved (embi_dl_equal_scrolled). */
static bool equals_full_scrolled(ph *h, const embi_dl *got)
{
    embi_paint_cfg cfg = cfg800();
    embi_dl fresh;
    embi_dl_init(&fresh);
    embi_paint_document(&fresh, h->eng, h->doc, &cfg);
    const bool eq = embi_dl_equal_scrolled(got, &fresh);
    embi_dl_free(&fresh);
    return eq;
}

/* Lays out and paints the change made, by whatever path. */
static void nest_step(ph *h, embi_paint_cache *c, pair *p)
{
    (void)embi_layout_document(h->eng, h->doc);
    pair_paint(h, c, p, true);
    EMB_REQUIRE(equals_full_scrolled(h, &p->l[p->cur]));
}

/* Scrolls f towards the offset y (clamped to its range, as a user scroll is) and paints it by what the cache does for a scroll.
 * check: the document has no change waiting for a layout, so the list can be compared with a full build. */
static void nest_scroll(ph *h, embi_paint_cache *c, pair *p, embi_frag *f, float y, bool check)
{
    if (!embi_paint_scroll_by(h->eng, h->doc, f, 0.0f, y - embi_frag_sy(f), false, 800.0f, 600.0f)) {
        return;
    }
    embi_paint_cfg cfg = cfg800();
    embi_scroll_damage dmg;
    embi_dl *cur = &p->l[p->cur];
    if (embi_paint_document_scroll(c, cur, cur->items.len, h->eng, h->doc, &cfg, &dmg) == 0) {
        nest_step(h, c, p);
    } else if (check) {
        EMB_REQUIRE(equals_full_scrolled(h, &p->l[p->cur]));
    }
}

EMB_TEST(the_entries_of_a_restack_stay_after_their_parents)
{
    static const uint32_t seeds[] = {41236, 41237, 41238, 41239, 41240, 41241, 41334, 41335, 41336, 41337, 41338, 41339};
    const uint32_t toks = 0x6Fu; /* o t t2 z sh gr flip; the clips, scroll containers and borders are set at the start */
    for (size_t s = 0; s < sizeof seeds / sizeof seeds[0]; s++) {
        nest_rng = seeds[s] * 0x9E3779B97F4A7C15ull + 7u;
        for (int i = 0; i < 5; i++) {
            (void)nest_rnd();
        }
        static char page[32768];
        nest_page(page, sizeof page);
        fixture x;
        fx_open_html(&x, page);
        embi_element *list = ph_id(&x.h, "list");
        embi_element *rows[NR];
        for (int i = 0; i < NR; i++) {
            char id[16];
            (void)snprintf(id, sizeof id, "r%d", i);
            rows[i] = ph_id(&x.h, id);
            EMB_REQUIRE(rows[i] != nullptr);
        }
        memset(nest_mask, 0, sizeof nest_mask);
        for (int i = 0; i < NR; i++) {
            for (int l = 0; l < NLV; l++) {
                if (nest_rn(3) == 0) {
                    nest_mask[i][l] = nest_rnd() & 0x1FFu;
                    nest_apply(&x.h, i, l);
                }
            }
        }
        (void)embi_layout_document(x.h.eng, x.h.doc);
        pair_paint(&x.h, x.c, &x.p, false);
        for (int st = 0; st < 40; st++) {
            bool chg[NR][NLV];
            memset(chg, 0, sizeof chg);
            if (nest_rn(4) != 0) {
                uint32_t t;
                do {
                    t = nest_rn(NTK);
                } while (((toks >> t) & 1u) == 0);
                const uint32_t lv = nest_rn(NLV), per = 1u + nest_rn(5), ph0 = nest_rn(per);
                const bool all = nest_rn(4) == 0;
                for (uint32_t i = 0; i < NR; i++) {
                    if (all || i % per == ph0) {
                        nest_mask[i][lv] ^= 1u << t;
                        chg[i][lv] = true;
                    }
                }
            }
            const uint32_t nr = nest_rn(4);
            for (uint32_t k = 0; k < nr; k++) {
                const uint32_t i = nest_rn(NR), lv = nest_rn(NLV);
                uint32_t t;
                do {
                    t = nest_rn(NTK);
                } while (((toks >> t) & 1u) == 0);
                if (nest_rn(5) == 0) {
                    nest_mask[i][lv] = nest_rnd() & toks;
                } else {
                    nest_mask[i][lv] ^= 1u << t;
                }
                chg[i][lv] = true;
            }
            bool dom = false; /* a row was taken out, put back or moved: the scroll below comes before the layout of that */
            if (nest_rn(3) == 0) {
                const uint32_t o = nest_rn(3), i = nest_rn(NR);
                embi_node *ri = &rows[i]->base;
                if (o == 0) {
                    if (ri->parent != nullptr) {
                        dom = embi_remove_child(ri->parent, ri) == EMBI_DOM_OK;
                    }
                } else if (o == 1) {
                    if (ri->parent == nullptr) {
                        dom = embi_pre_insert(&list->base, ri, nullptr) == EMBI_DOM_OK;
                    }
                } else {
                    const uint32_t j = nest_rn(NR);
                    embi_node *rj = &rows[j]->base;
                    if (j != i && ri->parent != nullptr && rj->parent == ri->parent) {
                        dom = embi_pre_insert(ri->parent, ri, rj) == EMBI_DOM_OK;
                    }
                }
            }
            if (nest_rn(3) == 0) {
                static const float ys[] = {0.0f, 5.0f, 12.0f, 30.0f, 60.0f};
                const uint32_t i = nest_rn(NR), lv = nest_rn(NLV);
                if ((nest_mask[i][lv] >> 7) & 1u) {
                    char id[16];
                    (void)snprintf(id, sizeof id, "%s%u", nest_lv[lv], i);
                    embi_element *sc = ph_id(&x.h, id);
                    const float y = ys[nest_rn(5)];
                    if (sc != nullptr && sc->box != nullptr && ((embi_box *)sc->box)->frag != nullptr) {
                        nest_scroll(&x.h, x.c, &x.p, ((embi_box *)sc->box)->frag, y, !dom);
                    }
                }
            }
            for (int i = 0; i < NR; i++) {
                for (int l = 0; l < NLV; l++) {
                    if (chg[i][l]) {
                        nest_apply(&x.h, i, l);
                    }
                }
            }
            nest_step(&x.h, x.c, &x.p);
            EMB_CHECK(embi_incr_verify_failures() == x.fails0); /* the verify of the build checks the order too */
            EMB_REQUIRE(parents_first(&x.p.l[x.p.cur]));
        }
        /* the outer container of each nested pair scrolls: the content of the inner one moves with it */
        for (uint32_t q = 0; q < x.p.l[x.p.cur].scrolls.len; q++) {
            const uint32_t par = x.p.l[x.p.cur].scrolls.data[q].parent;
            if (par != 0) {
                nest_scroll(&x.h, x.c, &x.p, (embi_frag *)(uintptr_t)x.p.l[x.p.cur].scrolls.data[par - 1u].key,
                            (float)(q % 3u + 1u) * 4.0f, true);
                EMB_REQUIRE(parents_first(&x.p.l[x.p.cur]));
            }
        }
        fx_close(&x);
    }
}

/* A scaled row holds a scroll container with a context inside: a scroll moves the transforms of the list by the change of the
 * offset (embi_dl_scroll_retarget), which a full build composes another way, so the two can differ in the last bits. A restack
 * of other rows copies the moved entries; the verify of the build (EMBER_VERIFY_INCREMENTAL) compares the moved translations
 * but for that rounding and reports nothing, and the list equals a full build so compared. */
EMB_TEST(a_restack_after_a_scroll_keeps_the_moved_transforms)
{
    static const char *const content[6] = {
        ("<div id=s0 style='overflow:auto;height:40px;width:200px;transform:scale(1.02)'><div style='height:500px'>"
         "<div style='position:relative;opacity:.7;transform:scale(1.04);background-color:#cfc'>in</div></div></div>"),
        "", "", "", "", ""};
    static char page[8192];
    mini_page(page, sizeof page, "ctx", 6, content);
    fixture x;
    fx_open_html(&x, page);
    embi_element *sc = ph_id(&x.h, "s0");
    EMB_REQUIRE(sc != nullptr && sc->box != nullptr);
    embi_frag *f = ((embi_box *)sc->box)->frag;
    uint32_t restacks = 0;
    for (int k = 0; k < 24; k++) {
        if (embi_paint_scroll_by(x.h.eng, x.h.doc, f, 0.0f, k % 2 == 0 ? 13.0f + (float)k : -7.0f, false, 800.0f, 600.0f)) {
            embi_paint_cfg cfg = cfg800();
            embi_scroll_damage dmg;
            embi_dl *cur = &x.p.l[x.p.cur];
            EMB_REQUIRE(embi_paint_document_scroll(x.c, cur, cur->items.len, x.h.eng, x.h.doc, &cfg, &dmg) != 0);
            EMB_REQUIRE(equals_full_scrolled(&x.h, cur));
        }
        rows_set(&x.h, 0x3Cu, k % 2 == 0 ? "o" : "");
        embi_paint_work w0, w1;
        embi_paint_cache_work(x.c, &w0);
        nest_step(&x.h, x.c, &x.p);
        embi_paint_cache_work(x.c, &w1);
        restacks += (uint32_t)(w1.restacks - w0.restacks);
        EMB_CHECK(embi_incr_verify_failures() == x.fails0);
    }
    EMB_CHECK(restacks > 0);
    fx_close(&x);
}

EMB_TEST_MAIN()
