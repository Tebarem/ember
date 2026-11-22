/*
 * The record of what the layout runs changed since paint last looked (lchange.c, embi_layout_changes): generated layouts
 * with changed, kept and moved boxes. After every update the fragment trees before and after are compared: every box
 * whose fragments differ must be in the record, and every box above one in it too, but for what paint finds on its own:
 *   - a box only moved by its parent: the parent is in the record;
 *   - a box placed again by the layout of its parent without being laid out (another size, margins or flags: a stretched flex
 *     or grid item), or given back by the layout cache with another fragment (another layout of it, kept from an earlier run):
 *     paint compares the size of a part it keeps and finds the parts by fragment. Then the nearest block-level fragment above
 *     it must be new or its box in the record, so that no part paint can keep holds it, unless the box is absolutely
 *     positioned (painted on its own).
 */
#include "layout_harness.h"

#include "dom/dstr.h"
#include "layout/layout_int.h"

#include <stdio.h>

typedef struct fsnap {
    const embi_frag *f;
    const embi_box *box;
    uint8_t n;
    bool has_x;
    uint64_t kids; /* the list of its children (pointers) */
    unsigned char b[sizeof(embi_frag)];
    embi_fext x;
} fsnap;

typedef struct snapv {
    fsnap *v;
    uint32_t n, cap;
} snapv;

static uint8_t tier(const embi_frag *f)
{
    if (f->kind == EMBI_FK_TEXT) {
        return (uint8_t)EMBI_FSZ_TEXT;
    }
    if (f->kind == EMBI_FK_LINE) {
        return (uint8_t)EMBI_FSZ_LINE;
    }
    return (uint8_t)(f->inl != 0 ? EMBI_FSZ_INLINE : EMBI_FSZ_FULL);
}

/* The record of f as layout reads it, without the links to other fragments and the cache's bookkeeping. Its list of
 * children is kept apart: a box whose list changed must be in the record, but its own fields may be unchanged (a child
 * laid out again and put in the old one's place). */
static void rec_of(const embi_frag *f, fsnap *s, bool pos)
{
    memset(s, 0, sizeof *s);
    s->f = f;
    s->box = f->box;
    s->n = tier(f);
    memcpy(s->b, f, s->n);
    embi_frag *g = (embi_frag *)(void *)s->b;
    g->parent = nullptr;
    g->next = nullptr;
    if (f->kind != EMBI_FK_TEXT) {
        g->first = nullptr; /* the list of children is compared on its own */
        g->last = nullptr;
    }
    for (const embi_frag *k = embi_frag_first(f); k != nullptr; k = k->next) {
        s->kids = (s->kids ^ (uint64_t)(uintptr_t)k) * 0x100000001B3ull;
    }
    if (!pos) {
        g->x = 0;
        g->y = 0;
    }
    if (f->kind != EMBI_FK_TEXT) {
        g->logged = 0;
        g->lcmark = 0;
    }
    const embi_fext *x = embi_frag_ext(f);
    if (x != nullptr) {
        s->has_x = true;
        s->x = *x;
        g->met = nullptr; /* it points into the side record */
    }
}

/* Clears in s what the layout of a parent may set again on a child it places without laying it out. */
static void unplace(fsnap *s)
{
    embi_frag *g = (embi_frag *)(void *)s->b;
    g->w = 0;
    g->h = 0;
    g->flags = 0;
    if (s->n >= EMBI_FSZ_INLINE) {
        g->met = nullptr;
    }
    memset(&s->x.m, 0, sizeof s->x.m);
}

static void walk(snapv *sv, const embi_frag *f)
{
    for (const embi_frag *k = embi_frag_first(f); k != nullptr; k = k->next) {
        if (sv->n == sv->cap) {
            uint32_t nc = sv->cap != 0 ? sv->cap * 2u : 256u;
            sv->v = SDL_realloc(sv->v, (size_t)nc * sizeof *sv->v);
            sv->cap = nc;
        }
        rec_of(k, &sv->v[sv->n++], true);
        walk(sv, k);
    }
}

static void take(lh *h, snapv *sv)
{
    sv->n = 0;
    walk(sv, embi_layout_root(h->eng, h->doc));
}

static const fsnap *find(const snapv *sv, const embi_frag *f)
{
    for (uint32_t i = 0; i < sv->n; i++) {
        if (sv->v[i].f == f) {
            return &sv->v[i];
        }
    }
    return nullptr;
}

static uint32_t count_box(const snapv *sv, const embi_box *b)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < sv->n; i++) {
        n += sv->v[i].box == b ? 1u : 0u;
    }
    return n;
}

/* Whether every box above b is in the record (as BELOW at least). */
static bool above_in(const embi_layout_changes *ch, const embi_box *b)
{
    for (const embi_box *a = b->parent; a != nullptr; a = a->parent) {
        if ((embi_layout_change_of(ch, a) & (EMBI_LCH_SELF | EMBI_LCH_BELOW)) == 0) {
            return false;
        }
    }
    return true;
}

/* Whether fragment f is in no part of the walk that paint may copy from the list before: f's box is absolutely positioned
 * (painted on its own), or the nearest block-level fragment above it is new (not in old) or its box is in the record. */
static bool held_apart(const embi_layout_changes *ch, const snapv *old, const embi_frag *f)
{
    if (f->box != nullptr && (f->box->flags & EMBI_BF_ABSPOS) != 0) {
        return true;
    }
    const embi_frag *a = f->parent;
    while (a != nullptr && !(a->kind == EMBI_FK_BOX && a->inl == 0)) {
        a = a->parent;
    }
    return a == nullptr || a->box == nullptr || find(old, a) == nullptr ||
           (embi_layout_change_of(ch, a->box) & (EMBI_LCH_SELF | EMBI_LCH_BELOW)) != 0;
}

typedef struct tally {
    uint32_t boxes, kept, moved, changed, relinked, missed;
    uint32_t placed;  /* boxes placed again (size, margins or flags) by their parent without being laid out */
    uint32_t renewed; /* boxes with a fragment that the tree before did not have, out of the record */
    uint32_t kept_out; /* kept boxes that the record leaves out (what paint can keep) */
} tally;

/* Checks the record against the fragment trees before (old) and after (now). */
static void check(lh *h, const snapv *old, const snapv *now, tally *t, int step)
{
    uint64_t serial = 0;
    const embi_layout_changes *ch = embi_layout_changes_get(h->eng, h->doc, &serial);
    if (ch == nullptr) {
        return; /* everything may have changed: nothing to check */
    }
    for (uint32_t i = 0; i < now->n; i++) {
        const fsnap *s = &now->v[i];
        const embi_box *b = s->box;
        if (b == nullptr) {
            continue;
        }
        t->boxes++;
        const fsnap *o = find(old, s->f);
        uint32_t v = embi_layout_change_of(ch, b);
        if (o == nullptr && (v & EMBI_LCH_SELF) == 0) {
            /* another fragment of a box the layout did not lay out: paint does not find a part for it */
            t->renewed++;
            if (!held_apart(ch, old, s->f)) {
                t->missed++;
                SDL_Log("step %d: a box of <%s> has another fragment, inside a part paint may keep", step,
                        b->el != nullptr ? embi_atom_str(b->el->base.name).ptr : "anon");
            }
            continue;
        }
        bool same = o != nullptr && o->box == b && count_box(old, b) == count_box(now, b);
        bool moved = false, placed = false;
        if (same) {
            fsnap a, c;
            rec_of(s->f, &c, false);
            a = *o;
            embi_frag *g = (embi_frag *)(void *)a.b;
            moved = g->x != ((const embi_frag *)(const void *)s->b)->x || g->y != ((const embi_frag *)(const void *)s->b)->y;
            g->x = 0;
            g->y = 0;
            same = a.n == c.n && memcmp(a.b, c.b, a.n) == 0 && a.has_x == c.has_x &&
                   (!a.has_x || memcmp(&a.x, &c.x, sizeof a.x) == 0);
            if (!same && a.n == c.n && a.has_x == c.has_x && o->kids == s->kids) {
                /* what the layout of a parent sets on a child it places: the size, the flags, the margins (the metrics) */
                unplace(&a);
                unplace(&c);
                placed = memcmp(a.b, c.b, a.n) == 0 && (!a.has_x || memcmp(&a.x, &c.x, sizeof a.x) == 0);
            }
        }
        if (same && !moved && o->kids != s->kids) {
            t->relinked++;
            if ((v & (EMBI_LCH_SELF | EMBI_LCH_BELOW)) == 0) {
                t->missed++;
                SDL_Log("step %d: the children of a box of <%s> changed but it is not in the record", step,
                        b->el != nullptr ? embi_atom_str(b->el->base.name).ptr : "anon");
            }
            continue;
        }
        if (same && !moved) {
            t->kept++;
            t->kept_out += (v & EMBI_LCH_SELF) == 0 ? 1u : 0u;
            continue;
        }
        bool ok;
        if (same) {
            t->moved++;
            ok = (v & (EMBI_LCH_SELF | EMBI_LCH_MOVED)) != 0;
        } else if (placed) {
            t->placed++;
            ok = (v & EMBI_LCH_SELF) != 0 || held_apart(ch, old, s->f);
        } else {
            t->changed++;
            ok = (v & EMBI_LCH_SELF) != 0;
        }
        if (ok) {
            ok = above_in(ch, b); /* the boxes above it are in the record */
        }
        if (!ok) {
            t->missed++;
            if (t->missed < 5 && o != nullptr) {
                fsnap c2;
                rec_of(s->f, &c2, true);
                for (uint32_t q = 0; q < c2.n; q++) {
                    if (c2.b[q] != o->b[q]) {
                        SDL_Log("  byte %u differs", q);
                        break;
                    }
                }
            }
            if (t->missed < 5) {
                SDL_Log("step %d: box kind %u tr %u of <%s> %s but not in the record (%u)", step, b->kind, b->tr,
                        b->el != nullptr ? embi_atom_str(b->el->base.name).ptr : "anon", same ? "moved" : "changed", v);
            }
        }
    }
}

static embi_str S(const char *s)
{
    return (embi_str){s, (uint32_t)strlen(s)};
}

static void set_class(lh *h, embi_element *el, const char *cls)
{
    EMB_REQUIRE(embi_el_set_attribute(el, S("class"), embi_dstr_from_utf8(h->doc->slab, S(cls))) == EMBI_DOM_OK);
}

static const char *k_css =
    ".w{width:120px} .h{height:37px} .p{padding:3px 5px} .rel{position:relative;left:4px;top:2px} .abs{position:absolute;"
    "left:10px;top:20px;width:50px} .none{display:none} .col{color:#c00;background:#eef} .flex{display:flex;gap:2px}"
    ".grid{display:grid;grid-template-columns:30px 1fr} .ib{display:inline-block;width:20px;height:8px} .ov{overflow:auto;"
    "height:30px} .big{font-size:20px} .op{opacity:.5} .tab{display:table} .cell{display:table-cell}"
    "#host{position:relative} div{margin:1px}";

static uint32_t rnd(uint32_t *s)
{
    *s = *s * 1664525u + 1013904223u;
    return *s >> 8;
}

EMB_TEST(layout_changes_cover_every_changed_box)
{
    char html[8192];
    size_t n = 0;
    n += (size_t)snprintf(html + n, sizeof html - n, "<div id=host>");
    for (int i = 0; i < 24; i++) {
        n += (size_t)snprintf(html + n, sizeof html - n, "<div id=e%d>t%d <span id=s%d>span %d</span><div id=k%d>kid %d</div></div>",
                              i, i, i, i, i, i);
    }
    n += (size_t)snprintf(html + n, sizeof html - n, "</div>");
    lh h = lh_make(html, k_css);
    static const char *const cls[] = {"",    "w",   "h",  "p",    "rel", "abs", "none", "col", "flex", "grid",
                                      "ib",  "ov",  "big", "op",  "tab", "w h", "rel col", "flex w", "cell", "abs h"};
    snapv old = {0}, now = {0};
    tally t = {0};
    uint32_t seed = 12345u, nonall = 0;
    (void)embi_layout_changes_clear(h.eng, h.doc);
    take(&h, &old);
    for (int step = 0; step < 300; step++) {
        int ops = 1 + (int)(rnd(&seed) % 3u);
        for (int o = 0; o < ops; o++) {
            char id[16];
            uint32_t r = rnd(&seed) % 10u;
            uint32_t i = rnd(&seed) % 24u;
            if (r < 6) {
                snprintf(id, sizeof id, "%c%u", (rnd(&seed) & 1u) != 0 ? 'e' : 'k', i);
                embi_element *el = lh_id(&h, id);
                if (el != nullptr) {
                    set_class(&h, el, cls[rnd(&seed) % (sizeof cls / sizeof cls[0])]);
                }
            } else if (r < 7) {
                snprintf(id, sizeof id, "s%u", i);
                embi_element *el = lh_id(&h, id);
                if (el != nullptr) {
                    char txt[32];
                    snprintf(txt, sizeof txt, "text %u", rnd(&seed) % 1000u);
                    (void)embi_text_content_set(&el->base, embi_dstr_from_utf8(h.doc->slab, S(txt)));
                }
            } else if (r < 8) {
                snprintf(id, sizeof id, "e%u", i);
                embi_element *el = lh_id(&h, id);
                embi_element *nd = nullptr;
                if (el != nullptr && embi_dom_create_element(h.doc, S("p"), &nd) == EMBI_DOM_OK) {
                    (void)embi_append_child(&nd->base, &embi_new_text_utf8(h.doc, S("new row"))->base);
                    (void)embi_append_child(&el->base, &nd->base);
                }
            } else if (r < 9) {
                snprintf(id, sizeof id, "e%u", i);
                embi_element *el = lh_id(&h, id);
                if (el != nullptr && el->base.last_child != nullptr && el->base.last_child->type == EMBI_NODE_ELEMENT &&
                    el->base.last_child->name != embi_el_id(el)) {
                    embi_node *last = el->base.last_child;
                    embi_element *le = (embi_element *)last;
                    if (embi_el_id(le) == 0) {
                        (void)embi_remove_child(&el->base, last); /* only the rows added above */
                    }
                }
            } else {
                /* a scroll offset set between layouts: not in the record (paint compares the offsets it keeps) */
            }
        }
        lh_relayout(&h);
        take(&h, &now);
        uint64_t serial = 0;
        if (embi_layout_changes_get(h.eng, h.doc, &serial) != nullptr) {
            nonall++;
        }
        check(&h, &old, &now, &t, step);
        if ((rnd(&seed) % 4u) != 0) {
            /* most steps start a new record (a paint); the others let two layouts add up */
            (void)embi_layout_changes_clear(h.eng, h.doc);
            snapv tmp = old;
            old = now;
            now = tmp;
        }
    }
    SDL_Log("layout changes: %u boxes checked, %u kept, %u moved, %u placed, %u renewed, %u changed, %u with other children, %u "
            "steps with a record, %u missed; %u kept boxes not in the record",
            t.boxes, t.kept, t.moved, t.placed, t.renewed, t.changed, t.relinked, nonall, t.missed, t.kept_out);
    EMB_CHECK_EQ_INT((int)t.missed, 0);
    EMB_CHECK(nonall > 150);
    EMB_CHECK(t.kept > 1000);
    EMB_CHECK(t.changed > 100);
    EMB_CHECK(t.kept_out * 5u > t.kept * 4u); /* the record is not everything: most kept boxes are out of it */
    SDL_free(old.v);
    SDL_free(now.v);
    lh_free(&h);
}

/* Flex and grid items that their container stretches in place, without laying them out again, when a sibling changes the
 * size of their line or row (flex.c, grid.c), and absolutely positioned boxes that fill their containing block: such a box
 * may be out of the record with another size, but only when its parent is in it (paint compares the size of what it keeps). */
EMB_TEST(layout_changes_cover_stretched_items)
{
    char html[8192];
    size_t n = 0;
    for (int i = 0; i < 8; i++) {
        n += (size_t)snprintf(html + n, sizeof html - n,
                              "<div id=f%d class=fx><div id=fa%d>one</div><div id=fb%d>two two</div><div id=fc%d>three</div></div>"
                              "<div id=g%d class=gr><div id=ga%d>g1</div><div id=gb%d>g2 g2</div><div id=gc%d>g3</div></div>"
                              "<div id=c%d class=cb><div id=ca%d class=fill>fill</div><div id=cb%d>in flow</div></div>",
                              i, i, i, i, i, i, i, i, i, i, i);
    }
    lh h = lh_make(html, ".fx{display:flex;gap:3px} .fx>div{padding:2px} .gr{display:grid;grid-template-columns:1fr 1fr} "
                         ".cb{position:relative} .fill{position:absolute;top:0;bottom:0;left:0;width:20px} .h1{height:40px} "
                         ".h2{height:13px} .w{width:70px} .m{margin-top:6px} .pd{padding:5px} .big{font-size:22px} .row{flex-wrap:wrap}");
    static const char *const cls[] = {"", "h1", "h2", "w", "m", "pd", "big", "h1 w", "h2 m"};
    static const char *const ids[] = {"fa", "fb", "fc", "ga", "gb", "gc", "cb", "f"};
    snapv old = {0}, now = {0};
    tally t = {0};
    uint32_t seed = 4242u;
    (void)embi_layout_changes_clear(h.eng, h.doc);
    take(&h, &old);
    for (int step = 0; step < 400; step++) {
        char id[16];
        const char *k = ids[rnd(&seed) % (sizeof ids / sizeof ids[0])];
        snprintf(id, sizeof id, "%s%u", k, rnd(&seed) % 8u);
        embi_element *el = lh_id(&h, id);
        if (el != nullptr) {
            if (k[1] == 0) {
                set_class(&h, el, (rnd(&seed) & 1u) != 0 ? "fx row" : "fx");
            } else {
                set_class(&h, el, cls[rnd(&seed) % (sizeof cls / sizeof cls[0])]);
            }
        }
        lh_relayout(&h);
        take(&h, &now);
        check(&h, &old, &now, &t, step);
        (void)embi_layout_changes_clear(h.eng, h.doc);
        snapv tmp = old;
        old = now;
        now = tmp;
    }
    SDL_Log("stretched items: %u boxes checked, %u kept, %u moved, %u placed, %u renewed, %u changed, %u missed", t.boxes, t.kept,
            t.moved, t.placed, t.renewed, t.changed, t.missed);
    EMB_CHECK_EQ_INT((int)t.missed, 0);
    EMB_CHECK(t.placed > 20u); /* the case this test is for happens */
    EMB_CHECK(t.kept > 1000u);
    SDL_free(old.v);
    SDL_free(now.v);
    lh_free(&h);
}

/* A change of one box puts it and the boxes above it in the record, and leaves its siblings out. */
EMB_TEST(layout_changes_kept_moved_and_changed)
{
    lh h = lh_make("<div id=a><div id=a1>one</div><div id=a2>two</div></div><div id=b><div id=b1>three</div></div>", "");
    (void)embi_layout_changes_clear(h.eng, h.doc);
    uint64_t serial = 0;
    /* nothing changed: an empty record */
    lh_relayout(&h);
    const embi_layout_changes *ch = embi_layout_changes_get(h.eng, h.doc, &serial);
    EMB_REQUIRE(ch != nullptr);
    embi_layout_changes_stats st;
    embi_layout_changes_stats_get(h.eng, h.doc, &st);
    EMB_CHECK_EQ_INT((int)st.boxes, 0);
    /* a1 grows: a1 laid out, a2 moved, b moved, b1 kept */
    set_class(&h, lh_id(&h, "a1"), "x");
    embi_element *a1 = lh_id(&h, "a1");
    EMB_REQUIRE(embi_el_set_attribute(a1, S("style"), embi_dstr_from_utf8(h.doc->slab, S("height:50px"))) == EMBI_DOM_OK);
    lh_relayout(&h);
    ch = embi_layout_changes_get(h.eng, h.doc, &serial);
    EMB_REQUIRE(ch != nullptr);
    const embi_box *ba1 = lh_id(&h, "a1")->box, *ba2 = lh_id(&h, "a2")->box, *bb = lh_id(&h, "b")->box,
                   *bb1 = lh_id(&h, "b1")->box, *ba = lh_id(&h, "a")->box;
    EMB_CHECK((embi_layout_change_of(ch, ba1) & EMBI_LCH_SELF) != 0);
    EMB_CHECK((embi_layout_change_of(ch, ba) & (EMBI_LCH_SELF | EMBI_LCH_BELOW)) != 0);
    EMB_CHECK((embi_layout_change_of(ch, ba2) & EMBI_LCH_SELF) == 0);
    EMB_CHECK((embi_layout_change_of(ch, bb) & EMBI_LCH_SELF) == 0);
    EMB_CHECK_EQ_INT((int)embi_layout_change_of(ch, bb1), EMBI_LCH_KEPT);
    uint64_t s2 = embi_layout_changes_clear(h.eng, h.doc);
    EMB_CHECK(s2 == serial + 1u);
    lh_free(&h);
}

static bool self_of(lh *h, const char *id)
{
    uint64_t serial = 0;
    const embi_layout_changes *ch = embi_layout_changes_get(h->eng, h->doc, &serial);
    const embi_element *el = lh_id(h, id);
    EMB_CHECK(ch != nullptr && el != nullptr && el->box != nullptr);
    return ch == nullptr || el == nullptr || el->box == nullptr ||
           (embi_layout_change_of(ch, (const embi_box *)el->box) & EMBI_LCH_SELF) != 0;
}

/* One change of the class of id, laid out, checked against the fragments before (check); returns the boxes the style change
 * put in the record. */
static uint32_t restyle_step(lh *h, const char *id, const char *cls, snapv *old, snapv *now, tally *t, int step)
{
    (void)embi_layout_changes_clear(h->eng, h->doc);
    take(h, old);
    set_class(h, lh_id(h, id), cls);
    lh_relayout(h);
    take(h, now);
    check(h, old, now, t, step);
    embi_layout_changes_stats st;
    embi_layout_changes_stats_get(h->eng, h->doc, &st);
    EMB_CHECK(!st.all);
    return st.styled;
}

/* A change of only the geometry an element gives its content puts in the record the boxes that hold its style, not the boxes
 * below (lchange.c change_stays_own): a box below whose style changes with it (a custom property it reads, an inherited
 * value) is in the change set as its own element's change, and one whose layout changes is laid out again. A box below whose
 * computed style stays (its own color over an inherited one, a custom property it does not read) may stay out. Decorations,
 * ::first-line and query containers above keep the whole subtree in. */
EMB_TEST(layout_changes_of_geometry_keep_out_the_boxes_below)
{
    static const char *css =
        "body{display:flex;flex-direction:column} #e{display:grid;grid-template-columns:100px 1fr;color:var(--c,black)} #e.m{margin-top:7px;--k:red}"
        "#e.mc{margin-top:7px;--c:green} #e.g{grid-template-columns:140px 1fr} #e.cl{margin-top:7px;color:green}"
        "#d1{color:var(--k,black)} #d2{color:blue} #d3{background:var(--k,white)}"
        "#f{text-decoration:underline} #f.m{margin-top:5px} #g{container-type:inline-size;width:300px}"
        "#gi{box-shadow:0 0 0 2cqw red} #g.m{margin-top:5px} #fl::first-line{color:red} #fl.m{margin-top:5px}"
        "#d5{color:var(--c,black)}";
    lh h = lh_make("<div id=e><div id=d1>one</div><div id=d2>two</div><div id=d3>three</div><div id=d4>four <i>it</i></div>"
                   "<div id=d5>five</div></div>"
                   "<div id=f><div id=fi>under</div><div id=fj>more</div></div>"
                   "<div id=g><div id=gi>query</div><div id=gj>more</div></div>"
                   "<div id=fl><div id=fli>first</div><div id=flj>more</div></div>",
                   css);
    snapv old = {0}, now = {0};
    tally t = {0};
    /* margin and a custom property only: e's boxes, and d1 and d3 that read the property */
    uint32_t styled = restyle_step(&h, "e", "m", &old, &now, &t, 0);
    SDL_Log("geometry and a custom property: %u boxes styled", styled);
    EMB_CHECK(self_of(&h, "e") && self_of(&h, "d1") && self_of(&h, "d3"));
    EMB_CHECK(!self_of(&h, "d2") && !self_of(&h, "d4") && !self_of(&h, "d5"));
    EMB_CHECK(styled <= 6u);
    /* back, then margin and an inherited color through a custom property: the inherited change keeps the subtree in */
    (void)restyle_step(&h, "e", "", &old, &now, &t, 1);
    styled = restyle_step(&h, "e", "mc", &old, &now, &t, 2);
    SDL_Log("geometry and an inherited color: %u boxes styled", styled);
    EMB_CHECK(self_of(&h, "d4") && self_of(&h, "d5") && self_of(&h, "d2"));
    /* the same with a color set on e: d4 inherits it */
    (void)restyle_step(&h, "e", "", &old, &now, &t, 3);
    styled = restyle_step(&h, "e", "cl", &old, &now, &t, 4);
    EMB_CHECK(self_of(&h, "d4"));
    EMB_CHECK(styled >= 10u);
    /* grid columns only: e's boxes styled, the items laid out again */
    (void)restyle_step(&h, "e", "", &old, &now, &t, 5);
    styled = restyle_step(&h, "e", "g", &old, &now, &t, 6);
    SDL_Log("grid columns: %u boxes styled", styled);
    EMB_CHECK(styled <= 2u);
    EMB_CHECK(self_of(&h, "d1") && self_of(&h, "d2"));
    /* decorations, a query container and ::first-line: the whole subtree */
    static const char *const whole[] = {"f", "g", "fl"};
    static const char *const kept[] = {"fj", "gj", "flj"};
    for (int i = 0; i < 3; i++) {
        styled = restyle_step(&h, whole[i], "m", &old, &now, &t, 7 + i);
        SDL_Log("%s: %u boxes styled", whole[i], styled);
        EMB_CHECK(styled >= 5u);
        EMB_CHECK(self_of(&h, kept[i]));
    }
    EMB_CHECK_EQ_INT((int)t.missed, 0);
    SDL_free(old.v);
    SDL_free(now.v);
    lh_free(&h);
}

static uint32_t change_of_id(lh *h, const char *id)
{
    uint64_t serial = 0;
    const embi_layout_changes *ch = embi_layout_changes_get(h->eng, h->doc, &serial);
    const embi_element *el = lh_id(h, id);
    EMB_CHECK(ch != nullptr && el != nullptr && el->box != nullptr);
    return ch == nullptr || el == nullptr || el->box == nullptr ? 0xFFu : embi_layout_change_of(ch, (const embi_box *)el->box);
}

/* Whether the box of id, when it is still the box it was (kept), is in the record without EMBI_LCH_LAID: a change of its style
 * or of its element was noted. A box the change built again is new: laid out, reported LAID (and counted in *rebuilt). */
static bool noted_unless_new(lh *h, const char *id, const embi_box *before, uint32_t *rebuilt)
{
    const embi_element *el = lh_id(h, id);
    if (el == nullptr || (const embi_box *)el->box != before) {
        (*rebuilt)++;
        return true;
    }
    return (change_of_id(h, id) & (EMBI_LCH_SELF | EMBI_LCH_LAID)) == EMBI_LCH_SELF;
}

/* A box in the record only because it was laid out is told apart (EMBI_LCH_LAID); a box restyled, or whose element's children
 * changed, is not, laid out or not. */
EMB_TEST(layout_changes_tell_a_box_only_laid_out)
{
    lh h = lh_make("<div id=p><div id=a><div id=a1>one</div></div><div id=b>two <i>it</i></div></div>"
                   "<div id=s><div id=s1>x</div><div id=s2>two</div></div>",
                   "#p{width:200px} #p.w{width:260px} #b.c{color:red} #b.cw{color:red;width:150px} #s{float:left}"
                   "#s1{background:#eee} #s1.c{color:blue}");
    uint32_t rebuilt = 0;
    /* p's width: p restyled, a and b laid out again to the new width */
    (void)embi_layout_changes_clear(h.eng, h.doc);
    const embi_box *bp = (const embi_box *)lh_id(&h, "p")->box;
    set_class(&h, lh_id(&h, "p"), "w");
    lh_relayout(&h);
    EMB_CHECK(noted_unless_new(&h, "p", bp, &rebuilt));
    EMB_CHECK_EQ_INT((int)(change_of_id(&h, "a") & (EMBI_LCH_SELF | EMBI_LCH_LAID)), EMBI_LCH_SELF | EMBI_LCH_LAID);
    EMB_CHECK_EQ_INT((int)(change_of_id(&h, "a1") & (EMBI_LCH_SELF | EMBI_LCH_LAID)), EMBI_LCH_SELF | EMBI_LCH_LAID);
    /* b's color: restyled only */
    (void)embi_layout_changes_clear(h.eng, h.doc);
    const embi_box *bb = (const embi_box *)lh_id(&h, "b")->box;
    set_class(&h, lh_id(&h, "b"), "c");
    lh_relayout(&h);
    EMB_CHECK(noted_unless_new(&h, "b", bb, &rebuilt));
    EMB_CHECK_EQ_INT((int)change_of_id(&h, "a"), EMBI_LCH_KEPT);
    /* b's width with its color: laid out and restyled */
    (void)embi_layout_changes_clear(h.eng, h.doc);
    bb = (const embi_box *)lh_id(&h, "b")->box;
    set_class(&h, lh_id(&h, "b"), "cw");
    lh_relayout(&h);
    EMB_CHECK(noted_unless_new(&h, "b", bb, &rebuilt));
    /* a child appended to a: a laid out with other children, not only laid out */
    (void)embi_layout_changes_clear(h.eng, h.doc);
    const embi_box *ba = (const embi_box *)lh_id(&h, "a")->box;
    embi_element *nd = nullptr;
    EMB_REQUIRE(embi_dom_create_element(h.doc, S("p"), &nd) == EMBI_DOM_OK);
    (void)embi_append_child(&nd->base, &embi_new_text_utf8(h.doc, S("new"))->base);
    (void)embi_append_child(&lh_id(&h, "a")->base, &nd->base);
    lh_relayout(&h);
    EMB_CHECK(noted_unless_new(&h, "a", ba, &rebuilt));
    /* s1's color while the float above it widens (its other child's text grew): s1 laid out again to the new width and
     * restyled in place (a paint-only change keeps the box) */
    (void)embi_layout_changes_clear(h.eng, h.doc);
    const embi_box *bs1 = (const embi_box *)lh_id(&h, "s1")->box;
    (void)embi_text_content_set(&lh_id(&h, "s2")->base, embi_dstr_from_utf8(h.doc->slab, S("a much longer text")));
    set_class(&h, lh_id(&h, "s1"), "c");
    lh_relayout(&h);
    const bool kept = (const embi_box *)lh_id(&h, "s1")->box == bs1;
    EMB_CHECK(noted_unless_new(&h, "s1", bs1, &rebuilt));
    SDL_Log("only laid out: %u of 5 changed boxes built again (the last one kept: %d)", rebuilt, (int)kept);
    EMB_CHECK(kept);
    lh_free(&h);
}

/* Children inserted into an element put in the record the boxes that hold its style, not the boxes of the children it kept
 * (they are in it when laid out again); under a ::first-line or ::first-letter, whose line passes into the first in-flow block,
 * the whole subtree. */
EMB_TEST(layout_changes_of_children_keep_out_the_other_children)
{
    lh h = lh_make("<div id=q><div id=q1><div id=q11>x <b>bold</b></div><div id=q12>y</div></div></div>"
                   "<div id=r><div id=r1><div id=r11>x <b>bold</b></div><div id=r12>y</div></div></div>",
                   "#q::first-line{color:red}");
    snapv old = {0}, now = {0};
    tally t = {0};
    const char *const par[] = {"r1", "q1"};
    uint32_t styled[2] = {0, 0};
    for (int i = 0; i < 2; i++) {
        (void)embi_layout_changes_clear(h.eng, h.doc);
        take(&h, &old);
        embi_element *nd = nullptr;
        EMB_REQUIRE(embi_dom_create_element(h.doc, S("p"), &nd) == EMBI_DOM_OK);
        (void)embi_append_child(&nd->base, &embi_new_text_utf8(h.doc, S("new"))->base);
        (void)embi_append_child(&lh_id(&h, par[i])->base, &nd->base);
        lh_relayout(&h);
        take(&h, &now);
        check(&h, &old, &now, &t, i);
        embi_layout_changes_stats st;
        embi_layout_changes_stats_get(h.eng, h.doc, &st);
        EMB_CHECK(!st.all);
        styled[i] = st.styled;
        EMB_CHECK(self_of(&h, par[i]));
    }
    SDL_Log("children inserted: %u boxes styled, %u under a ::first-line", styled[0], styled[1]);
    EMB_CHECK(styled[0] <= 2u);
    EMB_CHECK(styled[1] >= 4u);
    EMB_CHECK(self_of(&h, "q11"));
    EMB_CHECK_EQ_INT((int)t.missed, 0);
    SDL_free(old.v);
    SDL_free(now.v);
    lh_free(&h);
}

/* A child that the layout cache gives back to a parent laid out again is linked into the parent's new fragment: that is the
 * placing the record leaves out, also for a child whose fragment the final pass changes in place (a relative offset, the
 * out-of-flow box appended to it) and whose record is compared at the end. Its own change is still in the record. */
EMB_TEST(layout_changes_leave_out_a_kept_child_linked_into_a_new_parent)
{
    lh h = lh_make("<div id=p><div id=c><div id=c1>text</div></div>"
                   "<div id=e><div id=e1>more</div><div id=e2>abs</div></div><div id=d>one</div></div>",
                   "#p{width:300px;display:flex;flex-direction:column} #c{position:relative;top:2px} #e{position:relative} #e2{position:absolute;top:0;right:0}"
                   " #c.t{top:5px}");
    snapv old = {0}, now = {0};
    tally t = {0};
    uint32_t snaps = 0;
    (void)embi_layout_changes_clear(h.eng, h.doc);
    take(&h, &old);
    for (int step = 0; step < 12; step++) {
        char css[32];
        snprintf(css, sizeof css, "height:%dpx", 10 + 3 * step);
        const embi_box *bc = (const embi_box *)lh_id(&h, "c")->box, *be = (const embi_box *)lh_id(&h, "e")->box;
        EMB_REQUIRE(embi_el_set_attribute(lh_id(&h, "d"), S("style"), embi_dstr_from_utf8(h.doc->slab, S(css))) == EMBI_DOM_OK);
        if (step == 7) {
            set_class(&h, lh_id(&h, "c"), "t"); /* c's own offset: c in the record */
        }
        lh_relayout(&h);
        take(&h, &now);
        check(&h, &old, &now, &t, step);
        embi_layout_changes_stats st;
        embi_layout_changes_stats_get(h.eng, h.doc, &st);
        EMB_CHECK(!st.all);
        snaps += st.snaps;
        EMB_CHECK(self_of(&h, "p"));
        if (step == 7) {
            EMB_CHECK(self_of(&h, "c"));
        } else {
            /* the same boxes, not in the record: their children are not either */
            EMB_CHECK((const embi_box *)lh_id(&h, "c")->box == bc);
            EMB_CHECK((const embi_box *)lh_id(&h, "e")->box == be);
            EMB_CHECK_EQ_INT((int)change_of_id(&h, "c"), EMBI_LCH_MOVED);
            EMB_CHECK_EQ_INT((int)change_of_id(&h, "e"), EMBI_LCH_MOVED);
            EMB_CHECK_EQ_INT((int)change_of_id(&h, "c1"), EMBI_LCH_KEPT);
            EMB_CHECK_EQ_INT((int)change_of_id(&h, "e1"), EMBI_LCH_KEPT);
        }
        (void)embi_layout_changes_clear(h.eng, h.doc);
        snapv tmp = old;
        old = now;
        now = tmp;
    }
    SDL_Log("kept children of a new parent: %u fragments compared, %u boxes checked, %u kept, %u moved, %u missed", snaps,
            t.boxes, t.kept, t.moved, t.missed);
    EMB_CHECK(snaps >= 24u); /* the children were compared (the final pass changed them in place) */
    EMB_CHECK_EQ_INT((int)t.missed, 0);
    SDL_free(old.v);
    SDL_free(now.v);
    lh_free(&h);
}

EMB_TEST_MAIN()
