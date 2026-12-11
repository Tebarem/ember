/*
 * The items of painted inline svg subtrees, kept by content (embi_svg_icache, svg.h). An icon set paints a handful of small
 * svg subtrees on every row and every repaint: the walk reads their attributes, parses and flattens their paths and builds
 * the items again each time. The cache keys a subtree by what the walk reads: its nodes (names, attributes, text), the
 * computed style of each element, its box size and the environment's scale and viewport. A hit appends the items it kept,
 * with the transforms, clips, stops and paths they name, as the walk would have made them.
 *
 * Where the subtree is painted enters the list through one door: every transform entry the walk makes is the matrix the box
 * is painted under times a matrix of the subtree's own (svg_em_xform). The cache keeps those calls, not their results, and
 * makes them again under the new matrix (the same product, the same sharing of an equal last entry), so a kept subtree is
 * exact wherever it is painted.
 *
 * Only what the cache can make again exactly is kept. A walk that resolves a reference (use, url(#id), href: what it names
 * may live anywhere in the document), that paints text, images, foreignObject content, effects or groups other than plain
 * opacity groups, that makes a transform entry another way, or that names a table entry made before it other than the
 * clip it was given and the transform entry its calls shared, is not kept. Neither is a subtree with an element whose
 * painting may read what is outside the subtree (image, text, use, foreignObject and anything unknown).
 *
 * The styles of a kept subtree are retained by its entry: a style address is not reused while an entry names it, so equal
 * addresses are the same computed values.
 *
 * What the entries hold (their arrays, the paths they hold a reference to, the styles they retain) is kept under a byte
 * budget: the least recently used entries go first. A subtree is kept only on its second miss, so one whose key is new on
 * every paint (a style that is made again each time) is walked and never evicts what does hit. The first misses are
 * remembered 4 to a set, so up to 4 subtrees whose keys share a set are all kept.
 */
#include "svg/svg_int.h"

#include "dom/dstr.h"
#include "paint/dl.h"

#include <string.h>

enum { IC_SETS = 64, IC_WAYS = 4, IC_MAX_NODES = 256, IC_MAX_ITEMS = 1024, IC_MAX_CALLS = 256 };
/* The first-miss table: 4 ways in each of 64 sets. */
enum { IC_SEEN_SETS = 64, IC_SEEN_WAYS = 4 };
/* What the entries may hold in all. */
#define IC_BYTES_MAX ((size_t)1 << 20)
/* What a retained style counts for: its record (the value blocks it points to are shared with other styles). */
#define IC_STYLE_BYTES ((size_t)128)

/* The references of a kept item or clip: a transform is 1 + the call that gave it (a group marker's is 0); a clip is 0 (none), 1 (the clip the walk
 * was given) or 2 + the index of a clip the walk made. */
typedef struct ic_ent {
    uint64_t key;
    float bw, bh, scale, vw, vh;
    uint32_t nstyles, nitems, ncalls, nclips, nstops, npaths;
    const embi_style **styles; /* retained */
    embi_ditem *items;
    float (*calls)[6];
    embi_dclip *clips;
    embi_dstop *stops;
    embi_dpath *paths; /* one reference each */
    size_t bytes; /* what the entry holds: its arrays, its paths, and the styles it alone may keep alive (counted whole) */
    uint32_t stamp;
    bool used;
} ic_ent;

typedef struct ic_call {
    float m[6];
    uint32_t res;
} ic_call;
typedef EMBI_VEC(ic_call) ic_calls;

struct embi_svg_icache {
    ic_ent ent[IC_SETS][IC_WAYS];
    uint32_t clock;
    size_t bytes;              /* of all the entries */
    uint64_t seen[IC_SEEN_SETS][IC_SEEN_WAYS]; /* the keys of subtrees that missed once, by key % IC_SEEN_SETS */
    uint8_t seen_next[IC_SEEN_SETS];           /* the way of each set that the next first miss takes */
    embi_style_engine *se; /* the engine of the retained styles */
    embi_svg_icache_stats st;
    EMBI_VEC(const embi_style *) sty; /* scratch: the styles of the subtree being looked up */
    ic_calls cap;                      /* scratch: the transform calls of the walk being kept */
    EMBI_VEC(uint32_t) res;            /* scratch: the entries a replay's calls gave */
};

/* The walk in progress on this thread whose transform calls are kept (nullptr: none), and the references it resolved. */
static thread_local ic_calls *g_cap;
static thread_local uint64_t g_refs;

void svg_icache_note_ref(void)
{
    g_refs++;
}

void svg_icache_note_xform(const float m[6], uint32_t res)
{
    if (g_cap != nullptr) {
        ic_call k;
        memcpy(k.m, m, sizeof k.m);
        k.res = res;
        embi_vec_push(g_cap, k);
    }
}

embi_svg_icache *embi_svg_icache_create(void)
{
    return embi_calloc(1, sizeof(embi_svg_icache));
}

static void ent_clear(embi_svg_icache *c, ic_ent *e)
{
    if (!e->used) {
        return;
    }
    for (uint32_t i = 0; i < e->nstyles; i++) {
        embi_style_release(c->se, e->styles[i]);
    }
    for (uint32_t i = 0; i < e->npaths; i++) {
        embi_dpath_release(&e->paths[i]);
    }
    embi_free(e->styles, (size_t)e->nstyles * sizeof *e->styles);
    embi_free(e->items, (size_t)e->nitems * sizeof *e->items);
    embi_free(e->calls, (size_t)e->ncalls * sizeof *e->calls);
    embi_free(e->clips, (size_t)e->nclips * sizeof *e->clips);
    embi_free(e->stops, (size_t)e->nstops * sizeof *e->stops);
    embi_free(e->paths, (size_t)e->npaths * sizeof *e->paths);
    c->bytes -= e->bytes;
    memset(e, 0, sizeof *e);
    c->st.entries--;
}

void embi_svg_icache_clear(embi_svg_icache *c)
{
    if (c == nullptr) {
        return;
    }
    for (uint32_t s = 0; s < IC_SETS; s++) {
        for (uint32_t w = 0; w < IC_WAYS; w++) {
            ent_clear(c, &c->ent[s][w]);
        }
    }
}

void embi_svg_icache_free(embi_svg_icache *c)
{
    if (c == nullptr) {
        return;
    }
    embi_svg_icache_clear(c);
    embi_vec_free(&c->sty);
    embi_vec_free(&c->cap);
    embi_vec_free(&c->res);
    embi_free(c, sizeof *c);
}

void embi_svg_icache_get_stats(const embi_svg_icache *c, embi_svg_icache_stats *out)
{
    *out = c->st;
    out->bytes = c->bytes;
}

static uint64_t mix(uint64_t h, uint64_t v)
{
    return embi_hash64(h ^ (v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2)));
}

static uint64_t mix_dstr(uint64_t h, const embi_dstr *s)
{
    const size_t n = (size_t)s->len * (s->wide ? 2u : 1u);
    return mix(h, embi_hash_bytes(s->ptr, n, (uint64_t)s->len << 1 | (s->wide ? 1u : 0u)));
}

/* The elements whose painting reads nothing but the subtree's nodes and styles (what they refer to is found through
 * svg_ref_element, which the walk counts). */
static bool tag_ok(const embi_element *el)
{
    switch (svg_tag(el)) {
    case TG_SVG:
    case TG_G:
    case TG_DEFS:
    case TG_SYMBOL:
    case TG_A:
    case TG_PATH:
    case TG_RECT:
    case TG_CIRCLE:
    case TG_ELLIPSE:
    case TG_LINE:
    case TG_POLYLINE:
    case TG_POLYGON:
    case TG_LGRAD:
    case TG_RGRAD:
    case TG_PATTERN:
    case TG_CLIPPATH:
    case TG_MASK:
    case TG_MARKER:
        return true;
    default:
        break;
    }
    /* title, desc, metadata and stop are read only as the children of what refers to them */
    const embi_atom n = el->base.name; /* static atoms: one id per text */
    return el->base.extra == EMBI_NS_SVG &&
           (n == EMBI_ATOM_title || n == EMBI_ATOM_desc || n == EMBI_ATOM_stop || n == EMBI_ATOM_metadata);
}

/* The content key of the subtree of svg: false when the subtree cannot be kept. The styles of its elements are left in
 * c->sty, in tree order. */
static bool subtree_key(embi_svg_icache *c, const embi_element *svg, uint64_t *out)
{
    c->sty.len = 0;
    uint64_t h = 0x5356474943414348ull;
    const embi_node *root = &svg->base, *n = root;
    uint32_t count = 0;
    while (n != nullptr) {
        if (++count > IC_MAX_NODES) {
            return false;
        }
        h = mix(h, n->type);
        if (n->type == EMBI_NODE_ELEMENT) {
            const embi_element *el = (const embi_element *)n;
            if (!tag_ok(el)) {
                return false;
            }
            h = mix(h, (uint64_t)n->name << 16 | n->extra);
            h = mix(h, (uint64_t)(uintptr_t)el->style);
            embi_vec_push(&c->sty, (const embi_style *)el->style);
            const embi_attrs *a = el->attrs;
            if (a != nullptr) {
                if (a->content != nullptr) {
                    return false; /* a template's contents */
                }
                h = mix(h, a->len);
                for (uint32_t i = 0; i < a->len; i++) {
                    const embi_attr *t = &a->entries[i];
                    h = mix(h, (uint64_t)t->name << 32 | (uint64_t)t->prefix);
                    h = mix(h, (uint64_t)t->ns_uri << 8 | t->ns);
                    h = mix_dstr(h, &t->value);
                }
            }
        } else if (n->type == EMBI_NODE_TEXT) {
            h = mix_dstr(h, &((const embi_chardata *)n)->data);
        }
        /* the next node in tree order, with the structure in the key */
        if (n->first_child != nullptr) {
            h = mix(h, 0xD0);
            n = n->first_child;
            continue;
        }
        while (n != root && n->next == nullptr) {
            h = mix(h, 0xC0);
            n = n->parent;
        }
        n = n == root ? nullptr : n->next;
    }
    *out = h;
    return true;
}

/* The matrix the walk paints the box under (api.c base_matrix). */
static void base_of(const embi_dl *dl, uint32_t xform, const float box[4], float out[6])
{
    float t[6] = {1, 0, 0, 1, box[0], box[1]};
    if (xform > 0 && xform < dl->xforms.len) {
        m_mul(dl->xforms.data[xform].m, t, out);
    } else {
        memcpy(out, t, sizeof t);
    }
}

static ic_ent *find(embi_svg_icache *c, uint64_t key, const float box[4], const embi_svg_env *env)
{
    ic_ent *set = c->ent[key % IC_SETS];
    for (uint32_t w = 0; w < IC_WAYS; w++) {
        ic_ent *e = &set[w];
        if (e->used && e->key == key && e->bw == box[2] && e->bh == box[3] && e->scale == env->dev_scale && e->vw == env->vw &&
            e->vh == env->vh && e->nstyles == c->sty.len &&
            (e->nstyles == 0 || memcmp(e->styles, c->sty.data, (size_t)e->nstyles * sizeof *e->styles) == 0)) {
            return e;
        }
    }
    return nullptr;
}

/* A group marker: it names no transform (its xform is 0 whatever the walk's place), and an end marker no clip either. */
static bool is_layer(const embi_ditem *it)
{
    return it->kind == EMBI_DI_LAYER_BEGIN || it->kind == EMBI_DI_LAYER_END;
}

/* Appends the kept items of e to dl as the walk would have made them under the matrix base. */
static void replay(embi_svg_icache *c, const ic_ent *e, embi_dl *dl, const float base[6], uint32_t clip0)
{
    embi_vec_reserve(&c->res, e->ncalls);
    for (uint32_t k = 0; k < e->ncalls; k++) {
        /* svg_em_xform */
        embi_dxform x;
        m_mul(base, e->calls[k], x.m);
        x.scroll = dl->cur_scroll;
        const embi_dxform *l = dl->xforms.len > 0 ? &dl->xforms.data[dl->xforms.len - 1u] : nullptr;
        if (l != nullptr && dl->xforms.len - 1u >= dl->xf_keep && memcmp(l->m, x.m, sizeof x.m) == 0 && l->scroll == x.scroll) {
            c->res.data[k] = dl->xforms.len - 1u;
        } else {
            embi_vec_push(&dl->xforms, x);
            c->res.data[k] = dl->xforms.len - 1u;
        }
    }
    const uint32_t *res = c->res.data;
    const uint32_t c0 = dl->clips.len, s0 = dl->stops.len, p0 = dl->paths.len, i0 = dl->items.len;
    for (uint32_t k = 0; k < e->nclips; k++) {
        embi_dclip cl = e->clips[k];
        cl.xform = res[cl.xform - 1u];
        cl.parent = cl.parent == 0 ? 0 : cl.parent == 1 ? clip0 : c0 + cl.parent - 2u;
        embi_vec_push(&dl->clips, cl);
    }
    for (uint32_t k = 0; k < e->nstops; k++) {
        embi_vec_push(&dl->stops, e->stops[k]);
    }
    for (uint32_t k = 0; k < e->npaths; k++) {
        (void)embi_dl_add_path_ref(dl, &e->paths[k]);
    }
    embi_vec_reserve(&dl->items, i0 + e->nitems);
    for (uint32_t k = 0; k < e->nitems; k++) {
        embi_ditem it = e->items[k];
        if (!is_layer(&it)) {
            it.xform = res[it.xform - 1u];
        }
        it.clip = it.clip == 0 ? 0 : it.clip == 1 ? clip0 : c0 + it.clip - 2u;
        if (it.kind == EMBI_DI_PATH) {
            it.aux += p0;
            if (it.styles[0] != 0) {
                it.aux2 += s0;
            }
        } else {
            it.aux += i0;
        }
        dl->items.data[dl->items.len++] = it;
    }
}

/* The lengths of the tables of a list. */
typedef struct ic_mark {
    uint32_t items, xforms, clips, stops, paths, runs, own_runs, urls, urltext, shadows, fx, fx_items, planes, cpaths, curves,
        scrolls, ctxs;
    bool rigid;
} ic_mark;

static ic_mark mark_of(const embi_dl *d)
{
    return (ic_mark){d->items.len,    d->xforms.len, d->clips.len,   d->stops.len,   d->paths.len,  d->runs.len,
                     d->own_runs.len, d->urls.len,   d->urltext.len, d->shadows.len, d->fx.len,     d->fx_items,
                     d->planes.len,   d->cpaths.len, d->curves.len,  d->scrolls.len, d->ctxs.len,   d->scroll_rigid};
}

/* The reference of transform entry v to keep: 1 + the first call that gave it. Index 0 (the identity) is no exception: a call
 * gives it back when it asks for the identity at the start of a list, and that is not the identity elsewhere. False when no
 * call gave v (the walk is not kept). */
static bool xf_ref(const ic_calls *cap, uint32_t v, uint32_t *out)
{
    for (uint32_t k = 0; k < cap->len; k++) {
        if (cap->data[k].res == v) {
            *out = k + 1u;
            return true;
        }
    }
    return false;
}

/* The reference of clip v to keep: 1 for the clip the walk was given (also when that is 0, no clip: the same subtree may be
 * painted under a clip later), 0 for no clip under a given clip, 2 + the index of a clip the walk made. False otherwise. */
static bool clip_ref(uint32_t v, uint32_t clip0, const ic_mark *m, const embi_dl *d, uint32_t *out)
{
    if (v == clip0) {
        *out = 1;
        return true;
    }
    if (v == 0) {
        *out = 0;
        return true;
    }
    if (v >= m->clips && v < d->clips.len) {
        *out = v - m->clips + 2u;
        return true;
    }
    return false;
}

/* Whether what the walk made since m can be made again by replay: the tables it may not touch are as they were, every
 * transform entry it made came from a kept call and calls that gave the same entry asked for the same matrix (so a replay
 * gives them one entry too), and the items and clips name only what the walk made, the clip it was given and the entries
 * of its calls. */
static bool keepable(const ic_calls *cap, const ic_mark *m, const embi_dl *d, uint32_t clip0)
{
    const ic_mark n = mark_of(d);
    if (n.runs != m->runs || n.own_runs != m->own_runs || n.urls != m->urls || n.urltext != m->urltext ||
        n.shadows != m->shadows || n.fx != m->fx || n.fx_items != m->fx_items || n.planes != m->planes || n.cpaths != m->cpaths ||
        n.curves != m->curves || n.scrolls != m->scrolls || n.ctxs != m->ctxs || n.rigid != m->rigid || n.items < m->items ||
        n.items - m->items > IC_MAX_ITEMS || n.xforms < m->xforms || n.clips < m->clips || n.stops < m->stops ||
        n.paths < m->paths || cap->len > IC_MAX_CALLS) {
        return false;
    }
    for (uint32_t k = 0; k < cap->len; k++) {
        for (uint32_t j = 0; j < k; j++) {
            if (cap->data[j].res == cap->data[k].res && memcmp(cap->data[j].m, cap->data[k].m, sizeof cap->data[k].m) != 0) {
                return false;
            }
        }
    }
    uint32_t r;
    for (uint32_t v = m->xforms; v < n.xforms; v++) {
        if (!xf_ref(cap, v, &r)) {
            return false;
        }
    }
    for (uint32_t k = m->clips; k < n.clips; k++) {
        const embi_dclip *cl = &d->clips.data[k];
        if (!xf_ref(cap, cl->xform, &r) || !clip_ref(cl->parent, clip0, m, d, &r) || (cl->parent >= m->clips && cl->parent >= k)) {
            return false;
        }
    }
    for (uint32_t i = m->items; i < n.items; i++) {
        const embi_ditem *it = &d->items.data[i];
        if ((is_layer(it) ? it->xform != 0 : !xf_ref(cap, it->xform, &r)) ||
            (it->kind == EMBI_DI_LAYER_END ? it->clip != 0 : !clip_ref(it->clip, clip0, m, d, &r))) {
            return false;
        }
        if (it->kind == EMBI_DI_PATH) {
            if (it->aux < m->paths || it->aux >= n.paths ||
                (it->styles[0] != 0 && (it->aux2 < m->stops || it->aux2 + it->aux3 > n.stops))) {
                return false;
            }
        } else if (it->kind == EMBI_DI_LAYER_BEGIN || it->kind == EMBI_DI_LAYER_END) {
            if ((it->kind == EMBI_DI_LAYER_BEGIN && it->sub != 0) || it->aux < m->items || it->aux >= n.items) {
                return false;
            }
        } else {
            return false;
        }
    }
    return true;
}

/* Drops the least recently used entry of the whole cache. */
static void evict_lru(embi_svg_icache *c)
{
    ic_ent *old = nullptr;
    for (uint32_t s = 0; s < IC_SETS; s++) {
        for (uint32_t w = 0; w < IC_WAYS; w++) {
            ic_ent *e = &c->ent[s][w];
            if (e->used && (old == nullptr || e->stamp < old->stamp)) {
                old = e;
            }
        }
    }
    if (old != nullptr) {
        ent_clear(c, old);
    }
}

static void store(embi_svg_icache *c, uint64_t key, const float box[4], const embi_svg_env *env, const ic_mark *m,
                  const embi_dl *d, uint32_t clip0)
{
    /* the least recently used way of the set */
    ic_ent *set = c->ent[key % IC_SETS], *e = &set[0];
    for (uint32_t w = 1; w < IC_WAYS && e->used; w++) {
        if (!set[w].used || set[w].stamp < e->stamp) {
            e = &set[w];
        }
    }
    ent_clear(c, e);
    const ic_calls *cap = &c->cap;
    size_t bytes = (IC_STYLE_BYTES + sizeof *e->styles) * c->sty.len +
                   sizeof *e->items * (d->items.len - m->items) + sizeof *e->calls * cap->len +
                   sizeof *e->clips * (d->clips.len - m->clips) + sizeof *e->stops * (d->stops.len - m->stops);
    for (uint32_t k = m->paths; k < d->paths.len; k++) {
        bytes += sizeof(embi_dpath) + (d->paths.data[k].path != nullptr ? svgp_bytes(d->paths.data[k].path) : 0u);
    }
    if (bytes > IC_BYTES_MAX / 4u) {
        return; /* one subtree would take too much of the budget */
    }
    while (c->bytes + bytes > IC_BYTES_MAX) {
        evict_lru(c);
    }
    e->key = key;
    e->bw = box[2];
    e->bh = box[3];
    e->scale = env->dev_scale;
    e->vw = env->vw;
    e->vh = env->vh;
    e->nstyles = c->sty.len;
    e->nitems = d->items.len - m->items;
    e->ncalls = cap->len;
    e->nclips = d->clips.len - m->clips;
    e->nstops = d->stops.len - m->stops;
    e->npaths = d->paths.len - m->paths;
    e->styles = embi_alloc((size_t)e->nstyles * sizeof *e->styles);
    e->items = embi_alloc((size_t)e->nitems * sizeof *e->items);
    e->calls = embi_alloc((size_t)e->ncalls * sizeof *e->calls);
    e->clips = embi_alloc((size_t)e->nclips * sizeof *e->clips);
    e->stops = embi_alloc((size_t)e->nstops * sizeof *e->stops);
    e->paths = embi_alloc((size_t)e->npaths * sizeof *e->paths);
    for (uint32_t k = 0; k < e->nstyles; k++) {
        e->styles[k] = c->sty.data[k];
        embi_style_retain(e->styles[k]);
    }
    for (uint32_t k = 0; k < e->ncalls; k++) {
        memcpy(e->calls[k], cap->data[k].m, sizeof e->calls[k]);
    }
    for (uint32_t k = 0; k < e->nclips; k++) {
        embi_dclip cl = d->clips.data[m->clips + k];
        (void)xf_ref(cap, cl.xform, &cl.xform);
        (void)clip_ref(cl.parent, clip0, m, d, &cl.parent);
        e->clips[k] = cl;
    }
    for (uint32_t k = 0; k < e->nstops; k++) {
        e->stops[k] = d->stops.data[m->stops + k];
    }
    for (uint32_t k = 0; k < e->npaths; k++) {
        e->paths[k] = d->paths.data[m->paths + k];
        embi_dpath_retain(&e->paths[k]);
    }
    for (uint32_t k = 0; k < e->nitems; k++) {
        embi_ditem it = d->items.data[m->items + k];
        if (!is_layer(&it)) {
            (void)xf_ref(cap, it.xform, &it.xform);
        }
        if (it.kind != EMBI_DI_LAYER_END) {
            (void)clip_ref(it.clip, clip0, m, d, &it.clip);
        }
        if (it.kind == EMBI_DI_PATH) {
            it.aux -= m->paths;
            if (it.styles[0] != 0) {
                it.aux2 -= m->stops;
            }
        } else {
            it.aux -= m->items;
        }
        e->items[k] = it;
    }
    e->bytes = bytes;
    c->bytes += bytes;
    e->stamp = ++c->clock;
    e->used = true;
    c->st.entries++;
    c->st.stores++;
}

void embi_svg_paint_cached(embi_svg_icache *c, const embi_svg_env *env, embi_dl *dl, const embi_element *svg, const float box[4],
                           uint32_t xform, uint32_t clip)
{
    if (c == nullptr || dl == nullptr || svg == nullptr || !(box[2] > 0) || !(box[3] > 0) || g_cap != nullptr) {
        embi_svg_paint(env, dl, svg, box, xform, clip);
        return;
    }
    if (env->se != c->se) {
        embi_svg_icache_clear(c); /* the retained styles are another engine's */
        c->se = env->se;
    }
    uint64_t key = 0;
    if (c->se == nullptr || !subtree_key(c, svg, &key)) {
        c->st.uncached++;
        embi_svg_paint(env, dl, svg, box, xform, clip);
        return;
    }
    float base[6];
    base_of(dl, xform, box, base);
    ic_ent *e = find(c, key, box, env);
    if (e != nullptr) {
        e->stamp = ++c->clock;
        replay(c, e, dl, base, clip);
        c->st.hits++;
        return;
    }
    c->st.misses++;
    uint64_t *seen = c->seen[key % IC_SEEN_SETS], *way = nullptr;
    for (uint32_t w = 0; w < IC_SEEN_WAYS && way == nullptr; w++) {
        if (seen[w] == key) {
            way = &seen[w];
        }
    }
    if (way == nullptr) {
        uint8_t *next = &c->seen_next[key % IC_SEEN_SETS];
        seen[*next] = key; /* the first miss: kept on the next one */
        *next = (uint8_t)((*next + 1u) % IC_SEEN_WAYS);
        embi_svg_paint(env, dl, svg, box, xform, clip);
        return;
    }
    *way = 0; /* the second miss: the way is free again */
    const ic_mark m = mark_of(dl);
    const uint64_t refs0 = g_refs;
    c->cap.len = 0;
    g_cap = &c->cap;
    embi_svg_paint(env, dl, svg, box, xform, clip);
    g_cap = nullptr;
    if (g_refs == refs0 && keepable(&c->cap, &m, dl, clip)) {
        store(c, key, box, env, &m, dl, clip);
    }
}
