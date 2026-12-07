/*
 * Style resolution over the tree (W2d): the walk, style sharing, pseudo-element styles, and the
 * accessors used by layout and tests.
 *
 * Sharing. The cache is keyed by the element's identity (tag, namespace, id, classes and every
 * attribute), its parent's style and the identities of its ancestors. Those inputs decide every
 * match of a rule that is position-independent (embi_style_sel_unsafe is false), and the candidate
 * set is itself a function of the identity, so an entry is stored only when every candidate
 * gathered for its element was position-independent. A hit returns the cached style without
 * matching or cascading. Each entry holds one reference on its style. The whole cache is cleared
 * whenever an input outside the key changes (sheets, environment, root font size, detachment).
 *
 * The walk is iterative: the tree depth is limited by the heap, not by the C stack.
 */
#include "style_int.h"
#include "inval.h"

#include <stdatomic.h>

#include <string.h>

/* The per-document state of the engine, or nullptr when the document is not attached. */
embi_docstate *embi_style_ds_find(embi_style_engine *e, embi_document *doc)
{
    embi_docstate *last = e->ds_last;
    if (last != nullptr && last->doc == doc) {
        return last; /* the painter and the animation layer ask for the same document thousands of times a frame */
    }
    uint64_t v = 0;
    if (embi_hashmap_get(&e->docs, (uint64_t)(uintptr_t)doc, &v)) {
        e->ds_last = (embi_docstate *)(uintptr_t)v;
        return e->ds_last;
    }
    return nullptr;
}

uint64_t embi_style_mix(uint64_t h, uint64_t v)
{
    return embi_hash64(h ^ (v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2)));
}

/* The identity of an element for style sharing: its name, namespace and prefix and the attributes that can change its style
 * (embi_inval_attr_reach: the class list and the id are attributes, their texts are in; one that no rule that can match
 * the element reads, as a data-* attribute no selector names or a title on an element other than the abbr a selector of the
 * UA sheet names it on, is not). *anc (when not nullptr): the identity as an ancestor, with only the
 * attributes that can change what rules match below the element (which can all change its own style). Without ds, every
 * attribute is in both. */
static uint64_t identities(embi_element *el, embi_docstate *ds, uint64_t *anc)
{
    /* (the atoms are 32 bits: two of them make one word of a mix. An attribute's name, prefix, namespace and the encoding of
     * its text seed the hash of its text; the hashes of the attributes go through a step that is a bijection of the state
     * for each of them, and the end through the full mix) */
    const uint64_t h0 = embi_style_mix(0x1d3u ^ ((uint64_t)el->base.extra << 32), ((uint64_t)el->base.name << 32) | el->prefix);
    const uint32_t na = embi_el_attr_count(el);
    uint64_t h = h0, ha = h0;
    uint32_t nself = 0, nbelow = 0;
    for (uint32_t i = 0; i < na; i++) {
        const embi_attr *a = embi_el_attr_at(el, i);
        uint32_t reach = EMBI_REACH_SELF | EMBI_REACH_BELOW;
        if (ds != nullptr && !(a->ns == EMBI_NS_NULL && (a->name == EMBI_ATOM_class || a->name == EMBI_ATOM_id))) {
            reach = embi_inval_attr_reach(ds, el, a->name);
        }
        if (reach == 0) {
            continue;
        }
        const uint64_t seed = embi_style_mix(((uint64_t)a->name << 32) | a->prefix,
                                             ((uint64_t)a->ns_uri << 32) | ((uint64_t)a->ns << 1) | (a->value.wide ? 1u : 0u));
        const uint64_t v = embi_hash_bytes(a->value.ptr, (size_t)a->value.len * (a->value.wide ? 2u : 1u), seed);
        h = (((h << 27) | (h >> 37)) ^ v) * 0x8ebc6af09c88c6e3ull + 0x2d358dccaa6c78a5ull;
        nself++;
        if ((reach & EMBI_REACH_BELOW) != 0) {
            ha = (((ha << 27) | (ha >> 37)) ^ v) * 0x8ebc6af09c88c6e3ull + 0x2d358dccaa6c78a5ull;
            nbelow++;
        }
    }
    h = nself != 0 ? embi_hash64(h ^ nself) : h0;
    if (anc != nullptr) {
        /* (the identity of the element without its other attributes) */
        *anc = nbelow == nself ? h : nbelow == 0 ? h0 : embi_hash64(ha ^ nbelow);
    }
    return h;
}

uint64_t embi_style_identity_hash(embi_element *el)
{
    return identities(el, nullptr, nullptr);
}

uint64_t embi_style_identities(embi_docstate *ds, embi_element *el, uint64_t *anc)
{
    return identities(el, ds, anc);
}

/* ------------------------------------------------------------------ sctx setup */

static const embi_sset *empty_set(void)
{
    static const embi_sset empty;
    return &empty;
}

void embi_style_sc_setup(embi_style_engine *e, const embi_docstate *ds, const embi_style *parent, const embi_custom_map *pcustom,
                         bool is_root)
{
    embi_sctx *sc = &e->sc;
    sc->eng = e;
    sc->parent = parent;
    sc->init = e->init;
    sc->pcustom = pcustom;
    sc->ccustom = nullptr;
    sc->custom_ready = false;
    sc->root_px = ds != nullptr && ds->root_px > 0 ? ds->root_px : 16.0;
    sc->is_root = is_root;
    sc->ncands = 0;
    sc->ncw = 0;
    sc->unsafe = false;
    sc->stateful = false;
    sc->nuent = 0;
    sc->uover = false;
    sc->sflags = 0;
    sc->vrefs = 0;
    sc->vval = 0;
    sc->attr_custom = false;
    sc->custom_passthrough = false;
    sc->custom_decl = false;
    sc->nsets = 3;
    embi_style_ua_ensure(e);
    sc->sets[0] = &e->ua;
    sc->sets[1] = &e->user;
    sc->sets[2] = ds != nullptr ? &ds->author : empty_set();
}

/* Gathers every candidate of an element for the given pseudo-element (EMBI_PE_NONE for the
 * element itself). */
void embi_style_gather_all(embi_style_engine *e, embi_sctx *sc, embi_element *el, embi_sel_pseudo pe,
                           const embi_bloom *anc)
{
    if (anc == &e->bloom && e->bloom_fill != nullptr) {
        e->bloom_fill(e->bloom_fill_user); /* (a partial pass puts the ancestors in the bloom when it is first read) */
    }
    sc->el = el;
    for (uint32_t s = 0; s < sc->nsets; s++) {
        if (sc->sets[s]->n == 0) {
            continue;
        }
        if (pe != EMBI_PE_NONE && (sc->sets[s]->pe_mask & (1u << pe)) == 0) {
            continue;
        }
        embi_style_gather(sc, sc->sets[s], el, pe, anc, &e->selctx);
    }
}

/* ------------------------------------------------------------------ element styles */

void embi_style_mark_dirty(embi_style_engine *e, embi_document *doc)
{
    embi_docstate *ds = doc != nullptr ? embi_style_ds_find(e, doc) : nullptr;
    if (ds != nullptr) {
        ds->dirty = true;
        ds->full = true; /* W6b: a change the engine cannot see restyles every element */
    }
}

/* True when no element is in a user-action state: every rule that reads one reads it as false. */
static bool states_idle(embi_style_engine *e)
{
    return e->hooks.state == nullptr || (e->state_idle != nullptr && e->state_idle(e->hooks.user));
}

/* Whether the element answers a user-action state (hover, active, focus, focus-visible, focus-within) through the selector
 * state hook: it is hovered, pressed or focused, or contains one of those. The sharing key does not carry the state, so such
 * an element is neither looked up in the sharing cache nor stored in it. The states of its ancestors are not in the key
 * either: a slot whose gather looked at a rule that reads another element's state (embi_share_slot.stateful) is only taken
 * while no element is in one (states_idle). */
static bool state_relevant(embi_style_engine *e, embi_element *el, bool idle)
{
    if (idle) {
        return false;
    }
    return e->hooks.state(e->hooks.user, el, EMBI_PC_HOVER) || e->hooks.state(e->hooks.user, el, EMBI_PC_ACTIVE) ||
           e->hooks.state(e->hooks.user, el, EMBI_PC_FOCUS) || e->hooks.state(e->hooks.user, el, EMBI_PC_FOCUS_VISIBLE) ||
           e->hooks.state(e->hooks.user, el, EMBI_PC_FOCUS_WITHIN);
}

static void el_set_style(embi_style_engine *e, embi_element *el, const embi_style *owned)
{
    const embi_style *old = el->style;
    el->style = (void *)owned;
    embi_style_unref(e, old);
}

static void pseudo_store(embi_style_engine *e, embi_docstate *ds, embi_element *el,
                         embi_sel_pseudo pe, const embi_style *owned)
{
    uint64_t key = ((uint64_t)(uintptr_t)el << 4) | pe;
    uint64_t old = 0;
    if (embi_hashmap_get(&ds->pseudo, key, &old)) {
        embi_style_unref(e, (const embi_style *)(uintptr_t)old);
    }
    embi_hashmap_put(&ds->pseudo, key, (uint64_t)(uintptr_t)owned);
}

/* The pseudo-elements ds->pseudo holds an entry of for el (ds->pmask). */
static uint32_t pmask_of(const embi_docstate *ds, const embi_element *el)
{
    uint64_t m = 0;
    return embi_hashmap_len(&ds->pmask) > 0 && embi_hashmap_get(&ds->pmask, (uint64_t)(uintptr_t)el, &m) ? (uint32_t)m : 0u;
}

/* Sets el's entry of ds->pmask to m (was: the one it had). */
static void pmask_set(embi_docstate *ds, const embi_element *el, uint32_t was, uint32_t m)
{
    if (m == was) {
        return;
    }
    if (m != 0) {
        (void)embi_hashmap_put(&ds->pmask, (uint64_t)(uintptr_t)el, m);
    } else {
        (void)embi_hashmap_remove(&ds->pmask, (uint64_t)(uintptr_t)el);
    }
}

static bool cand_same(const embi_cand *a, const embi_cand *b)
{
    return a->d == b->d && a->oset == b->oset && a->important == b->important && a->origin == b->origin && a->layer == b->layer &&
           a->attr == b->attr && a->order == b->order && memcmp(&a->spec, &b->spec, sizeof a->spec) == 0;
}

bool embi_style_parent_equiv(const embi_style *a, const embi_style *b, uint64_t pmask)
{
    if (a == b) {
        return true;
    }
    if (a == nullptr || b == nullptr || a->ihash != b->ihash || a->custom != b->custom) {
        return false;
    }
    for (uint64_t m = embi_layout_get()->inherited_mask | pmask; m != 0; m &= m - 1) {
        uint32_t g = (uint32_t)__builtin_ctzll(m);
        if (a->groups[g] != b->groups[g]) {
            return false;
        }
    }
    return true;
}

static uint64_t mcache_tag(const embi_element *el)
{
    return ((uint64_t)el->base.name << 32) ^ ((uint64_t)el->base.extra << 16) ^ el->prefix;
}

/* The key of the matched-declarations cache: the candidates in cascade order, what every cascade reads of the parent (its
 * inherited groups and custom map) and what else the cascade of an element (or of its pseudo-element pe) reads that is not in
 * them. */
static uint64_t mcache_hash(const embi_sctx *sc, const embi_element *el, uint8_t pe)
{
    uint64_t h = embi_style_mix(0x6d63u, sc->parent->ihash);
    h = embi_style_mix(h, (uint64_t)(uintptr_t)sc->pcustom);
    h = embi_style_mix(h, el->base.name);
    h = embi_style_mix(h, el->base.extra);
    h = embi_style_mix(h, el->prefix);
    h = embi_style_mix(h, pe);
    uint64_t rb = 0;
    memcpy(&rb, &sc->root_px, sizeof rb);
    h = embi_style_mix(h, rb);
    for (uint32_t i = 0; i < sc->ncands; i++) {
        const embi_cand *c = &sc->cands[i];
        h = embi_style_mix(h, (uint64_t)(uintptr_t)c->d);
        h = embi_style_mix(h, c->order);
        h = embi_style_mix(h, (uint64_t)c->oset | ((uint64_t)c->layer << 8) | ((uint64_t)c->attr << 24) | ((uint64_t)c->important << 25));
    }
    return h;
}

static bool mcache_match(const embi_mcache_slot *m, const embi_sctx *sc, const embi_element *el, uint8_t pe, uint64_t hash)
{
    if (m->s == nullptr || m->hash != hash || m->n != sc->ncands || m->root_px != sc->root_px || m->pe != pe ||
        m->tag != mcache_tag(el) || m->pcustom != sc->pcustom) {
        return false;
    }
    for (uint32_t i = 0; i < m->n; i++) {
        if (!cand_same(&m->c[i], &sc->cands[i])) {
            return false;
        }
    }
    return embi_style_parent_equiv(m->parent, sc->parent, m->pmask);
}

/* Sorts the gathered candidates (at most EMBI_MCACHE_MAXC, sc->parent set) and looks them up in the matched-declarations cache.
 * Returns the style (a new reference) or nullptr; *slot and *hash are what mcache_put takes. */
static embi_style *mcache_find(embi_style_engine *e, embi_sctx *sc, const embi_element *el, uint8_t pe, uint32_t *slot,
                               uint64_t *hash)
{
    embi_style_cands_sort(sc);
    *hash = mcache_hash(sc, el, pe);
    *slot = (uint32_t)(*hash & (EMBI_MCACHE_SLOTS - 1u));
    const embi_mcache_slot *m = &e->mcache[*slot];
    if (!mcache_match(m, sc, el, pe, *hash)) {
        return nullptr;
    }
    embi_style_ref(m->s);
    e->mcache_hits++;
    return (embi_style *)(uintptr_t)m->s;
}

/* The key of a slot compares the candidates' declarations and the parent's map by address. A style attribute's declarations
 * live in a block of their own (VARMEM: freed with the attribute's record and the last group that pins it), and a map goes
 * with the last style that holds it; the slot pins the one and holds the other, so neither address is another's while the
 * slot is kept. pin false: lets them go. */
static void mcache_keep(embi_style_engine *e, const embi_mcache_slot *m, bool pin)
{
    for (uint32_t i = 0; i < m->n; i++) {
        embi_style_vblock *b = m->c[i].attr ? embi_style_vblock_var_of(e, m->c[i].d) : nullptr;
        if (b != nullptr && pin) {
            embi_style_vblock_pin(b);
        } else if (b != nullptr) {
            embi_style_vblock_unpin(e, b);
        }
    }
    if (pin) {
        embi_style_custom_ref(m->pcustom);
    } else {
        embi_style_custom_unref(e, m->pcustom);
    }
}

void embi_style_mcache_slot_drop(embi_style_engine *e, embi_mcache_slot *m)
{
    if (m->s == nullptr) {
        return;
    }
    const embi_style *s = m->s, *par = m->parent;
    mcache_keep(e, m, false);
    m->s = nullptr;
    m->parent = nullptr;
    m->pcustom = nullptr;
    m->n = 0;
    embi_style_unref(e, s);
    embi_style_unref(e, par);
}

/* Stores the style the cascade of the candidates gave (sc->pread and sc->vrefs as the cascade left them). */
static void mcache_put(embi_style_engine *e, const embi_sctx *sc, const embi_element *el, uint8_t pe, uint32_t slot, uint64_t hash,
                       const embi_style *s)
{
    embi_mcache_slot *m = &e->mcache[slot];
    embi_style_ref(s);
    embi_style_ref(sc->parent);
    if (m->s != nullptr) {
        embi_style_mcache_slot_drop(e, m);
    } else {
        e->mcache_filled[e->nmcache_filled++] = (uint8_t)slot;
    }
    e->mcache_used = true;
    m->s = s;
    m->parent = sc->parent;
    m->pcustom = sc->pcustom;
    m->pmask = sc->pread & ~embi_layout_get()->inherited_mask;
    m->vread = sc->vrefs != 0;
    m->hash = hash;
    m->root_px = sc->root_px;
    m->tag = mcache_tag(el);
    m->pe = pe;
    m->n = sc->ncands;
    memcpy(m->c, sc->cands, sizeof(embi_cand) * sc->ncands);
    mcache_keep(e, m, true);
    e->mcache_misses++;
}

/* The style of a generated pseudo-element of el, or nullptr when it is not generated (el_map: el's custom map). The bloom
 * must hold el's ancestors only. Returns an owned style. *live: a change of the custom properties alone could change the
 * result (it is generated, or rules matched and their values read var()). *shared (when not nullptr) is cleared when the result
 * depends on more than el's identity, its ancestors' identities and its style: its place among its siblings, an attribute or
 * the sibling index read by a value, or another element's user-action state. */
static const embi_style *compute_pseudo(embi_style_engine *e, embi_docstate *ds, embi_element *el,
                                        const embi_style *el_style, const embi_custom_map *el_map, embi_sel_pseudo pe, bool *live,
                                        bool *shared)
{
    embi_style_sc_setup(e, ds, el_style, el_map, false);
    embi_sctx *sc = &e->sc;
    embi_style_gather_all(e, sc, el, pe, &e->bloom);
    *live = false;
    if (shared != nullptr && (sc->unsafe || sc->stateful)) {
        *shared = false;
    }
    if (sc->ncands == 0) {
        return nullptr;
    }
    /* The matched-declarations cache: the marker of each row of a list whose rows differ only in values a marker does not read
     * is one cascade. */
    uint32_t mslot = 0;
    uint64_t mh = 0;
    bool mshare = sc->ncands <= EMBI_MCACHE_MAXC && el_style != nullptr && !ds->verifying;
    embi_style *s = mshare ? mcache_find(e, sc, el, (uint8_t)pe, &mslot, &mh) : nullptr;
    bool vread = s != nullptr && e->mcache[mslot].vread;
    if (s == nullptr) {
        sc->unsafe = false;
        s = embi_style_cascade_finish(e, sc);
        vread = sc->vrefs != 0;
        if (sc->unsafe) {
            if (shared != nullptr) {
                *shared = false;
            }
        } else if (mshare) {
            mcache_put(e, sc, el, (uint8_t)pe, mslot, mh, s);
        }
    }
    if (pe == EMBI_PE_BEFORE || pe == EMBI_PE_AFTER) {
        const embi_value *content = embi_style_value(s, EMBI_PROP_content);
        bool none = content == nullptr ||
                    (content->kind == EMBI_V_KEYWORD &&
                     (content->kw == EMBI_KW_none || content->kw == EMBI_KW_normal));
        if (none) {
            *live = vread; /* content: var(--icon) may not stay none */
            embi_style_unref(e, s);
            return nullptr;
        }
    }
    *live = true;
    ds->pe_seen |= 1u << pe; /* a style of this pseudo-element may be stored for some element (generate_pseudos) */
    return s;
}

/* Whether the computed style makes a scroll container whose scrollbars the ::-webkit-scrollbar styles apply to: auto or scroll
 * overflow on an axis, and no scrollbar-width or scrollbar-color of its own (the standard properties win over the WebKit
 * pseudo-elements, as in Chromium). */
static bool shows_scrollbars(const embi_style *style)
{
    const embi_value *sw = embi_style_value(style, EMBI_PROP_scrollbar_width);
    if (sw != nullptr && sw->kind == EMBI_V_KEYWORD && sw->kw != EMBI_KW_auto) {
        return false;
    }
    const embi_value *sc = embi_style_value(style, EMBI_PROP_scrollbar_color);
    if (sc != nullptr && sc->kind != EMBI_V_KEYWORD) {
        return false;
    }
    static const embi_prop_id axes[2] = {EMBI_PROP_overflow_x, EMBI_PROP_overflow_y};
    for (int i = 0; i < 2; i++) {
        const embi_value *v = embi_style_value(style, axes[i]);
        if (v != nullptr && v->kind == EMBI_V_KEYWORD && (v->kw == EMBI_KW_auto || v->kw == EMBI_KW_scroll)) {
            return true;
        }
    }
    return false;
}

/* ------------------------------------------------------------------ custom property changes */

/* The map of a style with EMBI_STYLEF_CUSTOM_DECL under a parent whose map is now pc, when the names whose entries changed in
 * the parent's map are in the bloom changed and none of the style's vrefs is: the entries of those names come from pc, the
 * others stay (the element declares none of the changed names, and its declarations read none of them). */
static const embi_custom_map *custom_merge(embi_style_engine *e, const embi_custom_map *old, const embi_custom_map *pc,
                                           uint64_t changed)
{
    uint32_t nx = old != nullptr ? old->n : 0, ny = pc != nullptr ? pc->n : 0, i = 0, j = 0, n = 0;
    uint32_t cap = nx + ny;
    embi_cust_entry stack[160];
    stack[0] = (embi_cust_entry){}; /* (no entry is read when none is kept, but some compilers cannot tell) */
    embi_cust_entry *out = cap <= 160 ? stack : embi_alloc(sizeof(embi_cust_entry) * cap);
    uint64_t sum = old != nullptr ? old->sum : 0; /* (old's, with the parts of the entries that change) */
    while (i < nx || j < ny) {
        if (j >= ny || (i < nx && old->e[i].name < pc->e[j].name)) {
            if ((embi_style_vbit(old->e[i].name) & changed) == 0) {
                out[n++] = old->e[i];
            } else {
                sum -= embi_style_cust_part(&old->e[i]);
            }
            i++;
        } else if (i >= nx || pc->e[j].name < old->e[i].name) {
            if ((embi_style_vbit(pc->e[j].name) & changed) != 0) {
                out[n++] = pc->e[j];
                sum += embi_style_cust_part(&pc->e[j]);
            }
            j++;
        } else {
            if ((embi_style_vbit(pc->e[j].name) & changed) != 0) {
                out[n++] = pc->e[j];
                sum += embi_style_cust_part(&pc->e[j]) - embi_style_cust_part(&old->e[i]);
            } else {
                out[n++] = old->e[i];
            }
            i++;
            j++;
        }
    }
    const embi_custom_map *res = embi_style_custom_intern_sum(e, out, n, sum); /* (the entries of two interned maps) */
    if (out != stack) {
        embi_free(out, sizeof(embi_cust_entry) * cap);
    }
    return res;
}

static uint32_t cswap_slot(const embi_style *old, const embi_custom_map *pc)
{
    return (uint32_t)(embi_hash64((uint64_t)(uintptr_t)old ^ ((uint64_t)(uintptr_t)pc << 1)) & (EMBI_CSWAP_SLOTS - 1u));
}

void embi_style_cswap_clear(embi_style_engine *e)
{
    if (e->ncswap == 0) {
        return;
    }
    for (uint32_t i = 0; i < e->ncswap; i++) {
        embi_cswap_slot *z = &e->cswap[e->cswap_used[i]];
        const embi_style *a = z->old, *b = z->nw;
        const embi_custom_map *pm = z->pcustom;
        z->old = z->nw = nullptr;
        z->pcustom = nullptr;
        embi_style_unref(e, a);
        embi_style_unref(e, b);
        embi_style_custom_unref(e, pm);
    }
    e->ncswap = 0;
}

/* The style s with the map map: a new reference to s itself when it holds it, else to the style with s's groups and that map.
 * Kept for the pass (embi_style_cswap_clear): an answer depends on s and map alone. */
static const embi_style *swap_memo(embi_style_engine *e, embi_docstate *ds, const embi_style *s, const embi_custom_map *map,
                                   const embi_custom_map *(*make)(embi_style_engine *, const embi_style *, const embi_custom_map *,
                                                                  uint64_t),
                                   uint64_t changed)
{
    if (s->custom == map && make == nullptr) {
        embi_style_ref(s);
        return s;
    }
    const uint32_t slot = cswap_slot(s, map);
    embi_cswap_slot *z = &e->cswap[slot];
    ds->swaps++;
    if (z->old == s && z->pcustom == map) {
        ds->swap_hits++;
        embi_style_ref(z->nw);
        return z->nw;
    }
    const embi_custom_map *nc = make != nullptr ? make(e, s, map, changed) : map;
    const embi_style *style = embi_style_intern_swap(e, s, nc);
    embi_style_custom_ref(map); /* (the key holds its map: a freed one's address may be another map's) */
    if (z->old != nullptr) {
        embi_style_unref(e, z->old);
        embi_style_unref(e, z->nw);
        embi_style_custom_unref(e, z->pcustom);
    } else {
        e->cswap_used[e->ncswap++] = (uint16_t)slot;
    }
    embi_style_ref(s);
    embi_style_ref(style);
    z->old = s;
    z->pcustom = map;
    z->nw = style;
    return style;
}

static const embi_custom_map *decl_merge(embi_style_engine *e, const embi_style *old, const embi_custom_map *pc, uint64_t changed)
{
    return custom_merge(e, old->custom, pc, changed);
}

/* The copy of s with its custom map in place when its element's parent has the map pmap (embi_style_map_of), for the code
 * that reads the map of a style it is given; a new reference (nullptr for nullptr). */
static const embi_style *twin_of(embi_style_engine *e, embi_docstate *ds, const embi_style *s, const embi_custom_map *pmap)
{
    if (s == nullptr) {
        return nullptr;
    }
    if ((s->flags & EMBI_STYLEF_CUSTOM_PASS) == 0) {
        embi_style_ref(s);
        return s;
    }
    return swap_memo(e, ds, s, pmap, nullptr, 0);
}

/* The style an element (or pseudo-element) whose style is old takes when only custom properties of its parent changed: the
 * parent's map is now pc, and the names whose entries changed are in the bloom changed. Its values stay when it passes the
 * parent's map on (EMBI_STYLEF_CUSTOM_PASS) or computes its own declarations over it (EMBI_STYLEF_CUSTOM_DECL) and reads
 * none of the changed names: the result is old itself when it holds no map (its map follows the parent's), else old's groups
 * with the new map; a new reference. nullptr when that does not apply (the caller computes the style in full). */
static const embi_style *custom_swap(embi_style_engine *e, embi_docstate *ds, const embi_style *old, const embi_custom_map *pc,
                                     uint64_t changed)
{
    if (old == nullptr || (old->flags & (EMBI_STYLEF_CUSTOM_PASS | EMBI_STYLEF_CUSTOM_DECL)) == 0 ||
        (old->vrefs & changed) != 0) {
        return nullptr;
    }
    if ((old->flags & EMBI_STYLEF_CUSTOM_PASS) != 0) {
        if (old->custom == nullptr) {
            embi_style_ref(old);
            return old;
        }
        return swap_memo(e, ds, old, pc, nullptr, 0);
    }
    return swap_memo(e, ds, old, pc, decl_merge, changed);
}

/* No animation and no transition is declared (the groups of those properties are the initial style's). */
static bool anim_plain(const embi_style_engine *e, const embi_style *s)
{
    static const embi_prop_id props[] = {EMBI_PROP_animation_name, EMBI_PROP_transition_duration,
                                         EMBI_PROP_transition_delay, EMBI_PROP_transition_property};
    const embi_layout *L = embi_layout_get();
    for (uint32_t i = 0; i < sizeof props / sizeof props[0]; i++) {
        uint16_t g = L->gid[props[i]];
        if (g == EMBI_STYLE_NO_GROUP || e->init == nullptr || s->groups[g] != e->init->groups[g]) {
            return false;
        }
    }
    return true;
}

bool embi_style_anim_plain(const embi_style_engine *e, const embi_style *s)
{
    return s != nullptr && anim_plain(e, s);
}

/* An SVG use element: its style is the parent of the styles of its instances (embi_style_compute_under), so it holds its
 * custom map. */
static bool svg_use(const embi_element *el)
{
    return el->base.extra == EMBI_NS_SVG && el->base.name == EMBI_ATOM_use;
}

/* The animation layer has no state for el (nothing animates or transitions on it). */
static bool anim_idle(const embi_style_engine *e, const embi_element *el)
{
    return e->anim.idle != nullptr && e->anim.idle(e->anim.user, el);
}

/* The style declares transitions and no animation (animation-name is none). */
static bool anim_transitions_only(const embi_style_engine *e, const embi_style *s)
{
    return e->init != nullptr && embi_style_value(s, EMBI_PROP_animation_name) == embi_style_value(e->init, EMBI_PROP_animation_name);
}

/* The names the pseudo-elements of el (EMBI_NF_PSEUDO_LIVE) read of el's custom map, when a change of the others leaves them
 * as they are: each one a change of custom properties could change (ds->pmatch) is generated, and its style passes el's map
 * on (EMBI_STYLEF_CUSTOM_PASS) without holding it. All ones otherwise: one whose rules matched but which is not generated
 * may be generated by a value that reads var() (content: var(--icon)), and a style that holds a map would keep the old one. */
static uint64_t pseudo_sens(const embi_docstate *ds, const embi_element *el)
{
    uint64_t live = 0;
    if (!embi_hashmap_get(&ds->pmatch, (uint64_t)(uintptr_t)el, &live)) {
        return ~0ull;
    }
    uint64_t m = 0;
    for (uint64_t b = live; b != 0; b &= b - 1) {
        const uint32_t pe = (uint32_t)__builtin_ctzll(b);
        uint64_t v = 0;
        if (!embi_hashmap_get(&ds->pseudo, ((uint64_t)(uintptr_t)el << 4) | pe, &v) || v == 0) {
            return ~0ull;
        }
        const embi_style *ps = (const embi_style *)(uintptr_t)v;
        if ((ps->flags & EMBI_STYLEF_CUSTOM_PASS) == 0 || ps->custom != nullptr) {
            return ~0ull;
        }
        m |= ps->vrefs;
    }
    return m;
}

/* The names of the parent's custom properties a change of which el, whose style is s, does not follow without a restyle (a
 * bloom, embi_style_vbit; all ones: any). It follows a change of the others when its style passes the parent's map on and
 * reads none of them: what it computes stays. So do its pseudo-elements when they pass its map on (pseudo_sens), and its
 * animations when it has none and no transition running (the animation layer has no state for it): a transition starts only
 * where a computed value changes, and none does (custom properties are not transitioned). */
static uint64_t custom_sens(const embi_style_engine *e, const embi_docstate *ds, const embi_element *el, const embi_style *s)
{
    if (s == nullptr || (s->flags & EMBI_STYLEF_CUSTOM_PASS) == 0 || svg_use(el) ||
        (e->anim.apply != nullptr && !(anim_idle(e, el) && (anim_plain(e, s) || anim_transitions_only(e, s))))) {
        return ~0ull;
    }
    uint64_t m = s->vrefs;
    if ((el->base.flags & EMBI_NF_PSEUDO_LIVE) != 0) {
        m |= pseudo_sens(ds, el);
    }
    return m;
}

bool embi_style_custom_follows(const embi_style_engine *e, const embi_docstate *ds, const embi_element *el, uint64_t changed)
{
    /* All ones follows no change, not even one that names nothing (the parent's map is another object with the same
     * entries): a style that holds its own map would lose it. */
    const uint64_t sens = custom_sens(e, ds, el, el->style);
    return sens != ~0ull && (sens & changed) == 0;
}

/* An entry of ds->csens with the bloom bits came, went or changed (bits: the old and the new bloom). */
static void csens_moved(embi_docstate *ds, uint64_t bits)
{
    if ((bits & ds->cover_masks) != 0) {
        ds->csens_epoch++; /* (an entry that meets no memo's mask is in no cover the memos keep) */
    }
}

/* Keeps el's entry of ds->csens with its style (after a restyle or an install). An element whose animation state comes or
 * goes is restyled (or installed) then, and one marked for its animations is looked at whatever its entry says. */
static void sens_note(const embi_style_engine *e, embi_docstate *ds, embi_element *el)
{
    const uint64_t m = el->style != nullptr ? custom_sens(e, ds, el, el->style) : 0;
    if (m != 0) {
        bool added = false;
        uint64_t *slot = embi_hashmap_ref(&ds->csens, (uint64_t)(uintptr_t)el, m, &added);
        if (added) {
            csens_moved(ds, m);
        } else if (*slot != m) {
            csens_moved(ds, *slot | m);
            *slot = m;
        }
        el->base.flags |= EMBI_NF_CUSTOM_SENS;
    } else if ((el->base.flags & EMBI_NF_CUSTOM_SENS) != 0) {
        uint64_t was = 0;
        (void)embi_hashmap_take(&ds->csens, (uint64_t)(uintptr_t)el, &was);
        csens_moved(ds, was);
        el->base.flags &= (uint8_t)~EMBI_NF_CUSTOM_SENS;
    }
}

/* ------------------------------------------------------------------ own custom property changes */

/* What embi_style_enter_own_custom needs of an element's last cascade (ds->ownc): which declarations other than custom
 * property ones it took, and the names their values looked up. */
typedef struct embi_style_ownc {
    uint64_t chash; /* (ownc_hash) */
    uint64_t vval;  /* (embi_sctx.vval) */
} embi_style_ownc;

/* A hash of the candidates of the cascade in sc that are not custom property declarations, in cascade order (sorted). */
static uint64_t ownc_hash(const embi_sctx *sc)
{
    uint64_t h = 0x6f776e63u;
    for (uint32_t i = 0; i < sc->ncands; i++) {
        const embi_cand *c = &sc->cands[i];
        if ((c->d->flags & EMBI_PD_CUSTOM) != 0) {
            continue;
        }
        h = embi_hash64(h ^ (uint64_t)(uintptr_t)c->d);
        h = embi_hash64(h ^ ((uint64_t)c->layer << 24) ^ ((uint64_t)c->origin << 16) ^ ((uint64_t)c->oset << 8) ^
                        ((uint64_t)c->important << 2) ^ ((uint64_t)c->attr << 1));
    }
    return h;
}

static void ownc_drop(embi_docstate *ds, const embi_element *el)
{
    uint64_t v = 0;
    if (embi_hashmap_len(&ds->ownc) > 0 && embi_hashmap_take(&ds->ownc, (uint64_t)(uintptr_t)el, &v)) {
        embi_free((embi_style_ownc *)(uintptr_t)v, sizeof(embi_style_ownc));
    }
}

/* After a cascade of el (sc) that gave style: el's record when its style attribute declares custom properties alone and its
 * style its own map (EMBI_STYLEF_CUSTOM_DECL), else none. */
static void ownc_note(embi_docstate *ds, const embi_element *el, const embi_sctx *sc, const embi_style *style, bool value_unsafe)
{
    if (!sc->attr_custom || value_unsafe || (style->flags & EMBI_STYLEF_CUSTOM_DECL) == 0) {
        ownc_drop(ds, el);
        return;
    }
    bool added = false;
    uint64_t *slot = embi_hashmap_ref(&ds->ownc, (uint64_t)(uintptr_t)el, 0, &added);
    if (added) {
        *slot = (uint64_t)(uintptr_t)embi_alloc(sizeof(embi_style_ownc));
    }
    embi_style_ownc *r = (embi_style_ownc *)(uintptr_t)*slot;
    r->chash = ownc_hash(sc);
    r->vval = sc->vval;
}

void embi_style_ownc_free(embi_docstate *ds)
{
    uint64_t k = 0;
    uint64_t v = 0;
    for (embi_hashmap_iter it = embi_hashmap_iter_begin(&ds->ownc); embi_hashmap_iter_next(&it, &k, &v);) {
        embi_free((embi_style_ownc *)(uintptr_t)v, sizeof(embi_style_ownc));
    }
    embi_hashmap_free(&ds->ownc);
}

/* A bloom (embi_style_vbit) of the names whose entries differ between two interned maps (their token lists canonical). */
static uint64_t map_diff(const embi_custom_map *a, const embi_custom_map *b)
{
    if (a == b) {
        return 0;
    }
    uint32_t na = a != nullptr ? a->n : 0, nb = b != nullptr ? b->n : 0, i = 0, j = 0;
    uint64_t m = 0;
    while (i < na || j < nb) {
        if (j >= nb || (i < na && a->e[i].name < b->e[j].name)) {
            m |= embi_style_vbit(a->e[i++].name);
        } else if (i >= na || b->e[j].name < a->e[i].name) {
            m |= embi_style_vbit(b->e[j++].name);
        } else {
            if (a->e[i].val.p != b->e[j].val.p || a->e[i].val.n != b->e[j].val.n) {
                m |= embi_style_vbit(a->e[i].name);
            }
            i++;
            j++;
        }
    }
    return m;
}

const embi_custom_map *embi_style_el_map(const embi_element *el)
{
    while (el != nullptr && el->style != nullptr) {
        const embi_style *s = el->style;
        if ((s->flags & EMBI_STYLEF_CUSTOM_PASS) == 0) {
            return s->custom;
        }
        const embi_node *p = el->base.parent;
        el = p != nullptr && p->type == EMBI_NODE_ELEMENT ? (const embi_element *)p : nullptr;
    }
    return nullptr;
}

/* The animation layer's restyle of el (W6c): old is the slot, base the style the cascade gave (owned, taken), parent the
 * parent's style; pmap is the parent's custom map and pomap the one it had before the pass. The layer reads the custom map of
 * the styles it is given and keeps some of them, so it is given each with its map in place (twin_of), unless it reads none:
 * el has no animation state and its base style declares no animation and no transition (the hook gives the base back then,
 * having read its animation groups alone). A result that is the twin of the base or of the slot is the base or the slot again
 * when el has no state after the call; with state, the layer holds the twin as the element's base and the slot keeps it. */
static const embi_style *anim_apply(embi_style_engine *e, embi_docstate *ds, embi_element *el, const embi_style *old,
                                    const embi_style *base, const embi_style *parent, const embi_custom_map *pmap,
                                    const embi_custom_map *pomap, bool is_root)
{
    const embi_style *ap = is_root ? e->init : parent;
    uint32_t fl = base->flags | (old != nullptr ? old->flags : 0u) | (ap != nullptr ? ap->flags : 0u);
    if ((fl & EMBI_STYLEF_CUSTOM_PASS) == 0 || (anim_plain(e, base) && anim_idle(e, el))) {
        return e->anim.apply(e->anim.user, e, el, old, base, ap, is_root);
    }
    const embi_style *bt = twin_of(e, ds, base, pmap);
    const embi_style *ot = twin_of(e, ds, old, pomap);
    const embi_style *pt = twin_of(e, ds, ap, pmap);
    const embi_style *r = e->anim.apply(e->anim.user, e, el, ot, bt, pt, is_root);
    if (anim_idle(e, el)) {
        if (r == bt && bt != base) {
            embi_style_unref(e, r);
            embi_style_ref(base);
            r = base;
        } else if (r == ot && ot != old) {
            embi_style_unref(e, r);
            embi_style_ref(old);
            r = old;
        }
    }
    embi_style_unref(e, base);
    embi_style_unref(e, ot);
    embi_style_unref(e, pt);
    return r;
}

/* Drops what a sharing slot keeps of its element's pseudo-elements. */
static void share_pseudos_drop(embi_style_engine *e, embi_share_slot *z)
{
    if (z->pfinal != nullptr) {
        embi_style_unref(e, z->pfinal);
        z->pfinal = nullptr;
    }
    for (uint32_t k = 0; k < z->npst; k++) {
        embi_style_unref(e, z->pst[k]);
    }
    z->npst = 0;
    z->pok = false;
    z->pgen = z->plive = 0;
}

/* custom_only: the element's restyle only took its parent's new custom properties (embi_style_enter_custom_only), so the
 * same rules match its pseudo-elements: only those generated, or not generated by values that read var() (content:
 * var(--icon) can make a ::before appear), are computed again (ds->pmatch).
 *
 * Sharing. from: the sharing-cache slot el's style came from, whose element (from->pel, styled earlier in this pass) had the
 * same identity, ancestors and inputs. When that element's final style is el's (from->pfinal) and its pseudo-elements depended
 * on nothing else (from->pok), el's are the same styles. own: the slot el's style was stored in, which learns el's
 * pseudo-elements for the elements after it. fresh: el had no style before this restyle (so no pseudo-element style is
 * stored for it). */
static void generate_pseudos(embi_style_engine *e, embi_docstate *ds, embi_element *el, const embi_style *style,
                             const embi_custom_map *el_map, bool custom_only, uint64_t changed, const embi_share_slot *from,
                             embi_share_slot *own, bool fresh)
{
    uint64_t was = 0;
    if (custom_only && ((el->base.flags & EMBI_NF_PSEUDO_LIVE) == 0 ||
                        !embi_hashmap_get(&ds->pmatch, (uint64_t)(uintptr_t)el, &was))) {
        return; /* none is generated, and the custom properties cannot change that */
    }
    if (from != nullptr && (custom_only || !from->pok || from->pfinal != style)) {
        from = nullptr;
    }
    if (from != nullptr && from->pgen == 0 && (fresh || embi_hashmap_len(&ds->pseudo) == 0 || pmask_of(ds, el) == 0)) {
        /* The element that stored the slot generated none, and el has none stored: what the walk below does then. */
        e->pseudo_shared++;
        if (from->plive != 0) {
            embi_hashmap_put(&ds->pmatch, (uint64_t)(uintptr_t)el, from->plive);
            el->base.flags |= EMBI_NF_PSEUDO_LIVE;
        } else if ((el->base.flags & EMBI_NF_PSEUDO_LIVE) != 0) {
            (void)embi_hashmap_remove(&ds->pmatch, (uint64_t)(uintptr_t)el);
            el->base.flags &= (uint8_t)~EMBI_NF_PSEUDO_LIVE;
        }
        return;
    }
    uint32_t live = 0; /* (ds->pmatch) */
    uint32_t gen_mask = 0;
    const embi_style *got[EMBI_SHARE_PSEUDOS]; /* the generated ones' styles (the slot own keeps them) */
    uint8_t gpe[EMBI_SHARE_PSEUDOS];
    uint32_t ngot = 0;
    bool shared = true;
    static const embi_sel_pseudo gen_list[] = {EMBI_PE_BEFORE,          EMBI_PE_AFTER,        EMBI_PE_MARKER,
                                               EMBI_PE_FIRST_LETTER,    EMBI_PE_FIRST_LINE,   EMBI_PE_SLIDER_TRACK,
                                               EMBI_PE_SLIDER_THUMB,    EMBI_PE_SCROLLBAR,    EMBI_PE_SCROLLBAR_THUMB,
                                               EMBI_PE_SCROLLBAR_TRACK, EMBI_PE_SCROLLBAR_CORNER};
    embi_style_ua_ensure(e);
    uint32_t any = e->ua.pe_mask | e->user.pe_mask | ds->author.pe_mask;
    /* The old entries to replace: those ds->pmask names (none for an element styled for the first time). */
    const uint32_t pm = fresh || embi_hashmap_len(&ds->pseudo) == 0 ? 0u : pmask_of(ds, el);
    uint32_t listed = 0; /* (the kinds of gen_list) */
    for (uint32_t i = 0; i < sizeof gen_list / sizeof gen_list[0]; i++) {
        embi_sel_pseudo pe = gen_list[i];
        listed |= 1u << pe;
        uint64_t key = ((uint64_t)(uintptr_t)el << 4) | pe;
        uint64_t old = 0;
        bool had = (pm & (1u << pe)) != 0 && embi_hashmap_get(&ds->pseudo, key, &old);
        const embi_style *ps = nullptr;
        if (from != nullptr) {
            for (uint32_t k = 0; k < from->npst && (from->pgen & (1u << pe)) != 0; k++) {
                if (from->ppe[k] == pe) {
                    ps = from->pst[k];
                    embi_style_ref(ps);
                }
            }
        } else if (custom_only && had && (ps = custom_swap(e, ds, (const embi_style *)(uintptr_t)old, el_map, changed)) != nullptr) {
            /* generated before, and its values read none of the changed names: they stay, and its map follows el's */
        } else if ((any & (1u << pe)) != 0 && (!custom_only || (was & (1u << pe)) != 0)) {
            bool gen = true;
            if (pe == EMBI_PE_MARKER) {
                const embi_value *disp = embi_style_value(style, EMBI_PROP_display);
                gen = disp != nullptr && disp->kind == EMBI_V_KEYWORD &&
                      (disp->kw == EMBI_KW_list_item || disp->kw == EMBI_KW__internal_inline_list_item ||
                       disp->kw == EMBI_KW__internal_flow_root_list_item ||
                       disp->kw == EMBI_KW__internal_inline_flow_root_list_item);
            }
            if (pe == EMBI_PE_SLIDER_TRACK || pe == EMBI_PE_SLIDER_THUMB) {
                gen = el->base.name == EMBI_ATOM_input; /* the parts of a range input */
            } else if (pe >= EMBI_PE_SCROLLBAR && pe <= EMBI_PE_SCROLLBAR_CORNER) {
                gen = shows_scrollbars(style); /* the scrollbars of a scroll container */
            }
            if (gen) {
                bool m = false;
                if (custom_only && e->bloom_fill != nullptr) {
                    e->bloom_fill(e->bloom_fill_user); /* the gather below reads the ancestors */
                }
                ps = compute_pseudo(e, ds, el, style, el_map, pe, &m, &shared);
                live |= m ? 1u << pe : 0u;
            }
        }
        gen_mask |= ps != nullptr ? 1u << pe : 0u;
        /* W6b: a pseudo-element style that is not the same object as before is a change (boxes hold the pointer). The
         * verifying pass compares by content: an equal style that is another object is a refresh (the boxes take it). */
        if (had || ps != nullptr) {
            const embi_style *o = had ? (const embi_style *)(uintptr_t)old : nullptr;
            if (o != ps) {
                if (ds->verifying) {
                    if (o == nullptr || ps == nullptr || embi_style_diff(o, ps) != 0) {
                        ds->pseudo_differs = true;
                    }
                    ds->pseudo_changed = true;
                    ds->pseudo_cls = ds->pseudo_cls > EMBI_SCH_REFRESH ? ds->pseudo_cls : (uint8_t)EMBI_SCH_REFRESH;
                } else {
                    ds->pseudo_changed = true;
                    /* CF1: a ::before, ::after or ::marker that stays generated and whose layout properties stay is a
                     * paint change (its boxes take the new style in place); anything else is a layout change */
                    uint8_t k = EMBI_SCH_LAYOUT;
                    if (o != nullptr && ps != nullptr &&
                        (pe == EMBI_PE_BEFORE || pe == EMBI_PE_AFTER || pe == EMBI_PE_MARKER)) {
                        k = embi_style_classify(o, ps);
                        k = k < EMBI_SCH_REFRESH ? (uint8_t)EMBI_SCH_REFRESH : k;
                    } else if (o != nullptr && ps != nullptr && pe >= EMBI_PE_SLIDER_TRACK) {
                        /* the parts of a range and the scrollbars have no boxes: the painter reads their styles, so a change
                         * of what only paint reads repaints the element and any other one lays it out again */
                        k = embi_style_classify(o, ps);
                        k = k < EMBI_SCH_PAINT ? (uint8_t)EMBI_SCH_PAINT : k;
                    }
                    ds->pseudo_cls = k > ds->pseudo_cls ? k : ds->pseudo_cls;
                }
            }
        }
        if (had && (const embi_style *)(uintptr_t)old == ps) {
            /* the same style stays stored: drop the reference the lookup above took */
            embi_style_unref(e, ps);
            if (ngot < EMBI_SHARE_PSEUDOS) {
                got[ngot] = ps;
                gpe[ngot] = (uint8_t)pe;
            }
            ngot++;
            continue;
        }
        if (had) {
            if (ds->track && (const embi_style *)(uintptr_t)old != ps) {
                /* layout caches may be keyed by the old pseudo style's address, and its boxes hold it: it joins the grave
                 * (the verifying pass's too) */
                embi_style_grave_put(e, ds, (const embi_style *)(uintptr_t)old);
            } else {
                embi_style_unref(e, (const embi_style *)(uintptr_t)old);
            }
            embi_hashmap_remove(&ds->pseudo, key);
        }
        if (ps != nullptr) {
            if (ngot < EMBI_SHARE_PSEUDOS) {
                got[ngot] = ps;
                gpe[ngot] = (uint8_t)pe;
            }
            ngot++;
            pseudo_store(e, ds, el, pe, ps);
        }
    }
    pmask_set(ds, el, pm, (pm & ~listed) | gen_mask); /* (the entries of gen_list's kinds are now those of gen_mask) */
    if (from != nullptr) {
        live = from->plive;
        e->pseudo_shared++;
    }
    if (!custom_only) {
        if (live != 0) {
            embi_hashmap_put(&ds->pmatch, (uint64_t)(uintptr_t)el, live);
            el->base.flags |= EMBI_NF_PSEUDO_LIVE;
        } else if ((el->base.flags & EMBI_NF_PSEUDO_LIVE) != 0) {
            (void)embi_hashmap_remove(&ds->pmatch, (uint64_t)(uintptr_t)el);
            el->base.flags &= (uint8_t)~EMBI_NF_PSEUDO_LIVE;
        }
    }
    if (own != nullptr && own->pel == el && !custom_only) {
        share_pseudos_drop(e, own);
        embi_style_ref(style);
        own->pfinal = style;
        own->pok = shared && ngot <= EMBI_SHARE_PSEUDOS;
        own->pgen = gen_mask;
        own->plive = live;
        for (uint32_t k = 0; own->pok && k < ngot; k++) {
            embi_style_ref(got[k]);
            own->pst[k] = got[k];
            own->ppe[k] = gpe[k];
            own->npst = (uint8_t)(k + 1u);
        }
    }
}

/* Computes the style of one element (the bloom holds its ancestors) and stores it in the element's
 * style slot. anc is the ancestor identity chain. Returns the borrowed style (owned by the slot). */
static const embi_style *enter_tail(embi_style_engine *e, embi_docstate *ds, embi_element *el, const embi_style *parent,
                                    const embi_custom_map *pmap, const embi_custom_map *pomap, bool is_root,
                                    const embi_style *style, bool custom_only, uint64_t changed, const embi_share_slot *from,
                                    embi_share_slot *own);

/* Whether the position-dependent entries a sharing slot's element looked at give el the same outcomes. In a partial pass the
 * bloom takes the ancestors it does not hold yet first (e->bloom_fill): it is what makes a selector whose ancestors are not
 * there fail fast. */
static bool share_uents_same(embi_style_engine *e, const embi_share_slot *z, embi_element *el)
{
    if (z->nuent > 0 && e->bloom_fill != nullptr) {
        e->bloom_fill(e->bloom_fill_user);
    }
    for (uint32_t i = 0; i < z->nuent; i++) {
        if (embi_sel_match(z->uent[i]->sel, el, EMBI_PE_NONE, &e->selctx, &e->bloom) != z->umatch[i]) {
            return false;
        }
    }
    return true;
}

/* The names (embi_style_vbit) whose entries differ between two maps. */
static uint64_t map_diff_bits(const embi_custom_map *x, const embi_custom_map *y)
{
    uint32_t nx = x != nullptr ? x->n : 0, ny = y != nullptr ? y->n : 0, i = 0, j = 0;
    uint64_t m = 0;
    while (i < nx || j < ny) {
        if (j >= ny || (i < nx && x->e[i].name < y->e[j].name)) {
            m |= embi_style_vbit(x->e[i++].name);
        } else if (i >= nx || y->e[j].name < x->e[i].name) {
            m |= embi_style_vbit(y->e[j++].name);
        } else {
            if (x->e[i].val.p != y->e[j].val.p || x->e[i].val.n != y->e[j].val.n) {
                m |= embi_style_vbit(x->e[i].name); /* (values are canonical: equal tokens are one copy) */
            }
            i++;
            j++;
        }
    }
    return m;
}

/* Whether the slot's style is the cascade's under the parent map pmap: the slot's map, or one that differs from it only
 * in names a style that passes the map on (EMBI_STYLEF_CUSTOM_PASS: it holds no map and nothing but its var()s, whose names
 * are in vrefs, reads the parent's) never looks up. */
static bool share_map_same(embi_style_engine *e, const embi_share_slot *z, const embi_custom_map *pmap)
{
    if (z->pcustom == pmap) {
        return true;
    }
    if ((z->s->flags & EMBI_STYLEF_CUSTOM_PASS) == 0) {
        return false;
    }
    if (e->mdiff_x != z->pcustom || e->mdiff_y != pmap) {
        e->mdiff_x = z->pcustom;
        e->mdiff_y = pmap;
        e->mdiff = map_diff_bits(z->pcustom, pmap);
    }
    return (e->mdiff & z->s->vrefs) == 0;
}

/* Whether the pseudo-element styles the slot keeps are those of an element whose style is the slot's under the parent map
 * pmap (share_map_same holds): the slot's element computed them under its map, so under another one each must pass the map
 * on and read none of the names that differ, and no pseudo-element left ungenerated may have read the map (plive). */
static bool share_pseudos_same(embi_style_engine *e, const embi_share_slot *z, const embi_custom_map *pmap)
{
    if (z->pcustom == pmap) {
        return true;
    }
    if ((z->plive & ~z->pgen) != 0) {
        return false;
    }
    for (uint32_t k = 0; k < z->npst; k++) {
        if ((z->pst[k]->flags & EMBI_STYLEF_CUSTOM_PASS) == 0 || (e->mdiff & z->pst[k]->vrefs) != 0) {
            return false; /* (e->mdiff: the maps share_map_same compared) */
        }
    }
    return true;
}

static void share_slot_drop(embi_style_engine *e, embi_share_slot *z)
{
    e->cache_key[z - e->cache] = 0;
    if (z->s != nullptr) {
        embi_style_unref(e, z->s);
        embi_style_unref(e, z->parent);
    }
    embi_style_custom_unref(e, z->pcustom);
    share_pseudos_drop(e, z);
    memset(z, 0, sizeof *z);
}

void embi_style_share_clear(embi_style_engine *e)
{
    e->share_ds = nullptr;
    if (!e->share_used) {
        return; /* nothing stored since the last clear */
    }
    for (uint32_t i = 0; i < e->nshare_filled; i++) {
        share_slot_drop(e, &e->cache[e->share_filled[i]]);
    }
    e->nshare_filled = 0;
    e->share_used = false;
}

/* A slot is the same input in a later pass: its key holds the element's identity and its ancestors', the slot holds the
 * parent style and map (a reference on each), the outcomes of the position-dependent entries and the styles of
 * the pseudo-elements, a stateful slot stored while no element was in a user-action state is taken only while none is, and
 * whatever else a cascade reads (the sheets, the environment, the hooks) clears the cache when it changes
 * (embi_style_cache_clear). */
void embi_style_share_pass(embi_style_engine *e, const embi_docstate *ds)
{
    if (e->share_ds != (const void *)ds || e->share_root_px != ds->root_px) {
        embi_style_share_clear(e);
    }
    e->share_ds = ds;
    e->share_root_px = ds->root_px;
}

const embi_style *embi_style_enter_element(embi_style_engine *e, embi_docstate *ds, embi_element *el,
                                           const embi_style *parent, const embi_custom_map *pmap, const embi_custom_map *pomap,
                                           bool is_root, uint64_t anc, uint64_t ident)
{
    /* The parent enters the key by what every cascade reads of it (its inherited groups and its custom map); the slot's parent
     * and pmask decide the rest. */
    const uint64_t ia = embi_style_mix(ident, anc);
    uint64_t key = embi_style_mix(ia, parent != nullptr ? parent->ihash : 0);
    /* The set comes from the element's and its ancestors' identities (atoms and attribute texts), not from the parts of the
     * key that hash addresses: which elements share, and so the counters, do not depend on where the styles live. */
    const uint32_t set = (uint32_t)(ia & (EMBI_STYLE_CACHE_SLOTS / EMBI_STYLE_CACHE_WAYS - 1u)) * EMBI_STYLE_CACHE_WAYS;
    uint32_t slot = UINT32_MAX;
    for (uint32_t w = 0; w < EMBI_STYLE_CACHE_WAYS; w++) {
        if (e->cache_key[set + w] == key && e->cache[set + w].s != nullptr) {
            slot = set + w;
            break;
        }
    }
    const embi_style *style = nullptr;
    const bool idle = states_idle(e);
    const bool relevant = !is_root && !e->state_out_parent && state_relevant(e, el, idle);
    e->state_out_el = !is_root && !relevant; /* (relevant: el is or contains an element in a state; the parent contains it) */
    /* The verifying pass (EMBER_VERIFY_INCREMENTAL) is the reference: every element gets a cascade of its own, so the sharing
     * caches are checked along with the partial restyle. */
    const bool fresh = ds->verifying;
    const embi_share_slot *from = nullptr;
    embi_share_slot *own = nullptr;

    const embi_share_slot *hz = slot != UINT32_MAX ? &e->cache[slot] : nullptr;
    if (!fresh && !is_root && !relevant && hz != nullptr &&
        (!hz->stateful || (idle && hz->sidle)) && share_map_same(e, hz, pmap) &&
        embi_style_parent_equiv(hz->parent, parent, hz->pmask) && share_uents_same(e, hz, el)) {
        style = hz->s;
        embi_style_ref(style);
        ownc_drop(ds, el); /* (no cascade to take the record from) */
        e->cache_hits++;
        e->cache_xhits += hz->pass != e->pass_no ? 1u : 0u;
        from = share_pseudos_same(e, hz, pmap) ? hz : nullptr;
    } else {
        if (!is_root && !fresh) {
            e->cache_misses++;
        }
        embi_style_sc_setup(e, ds, parent, pmap, is_root);
        embi_sctx *sc = &e->sc;
        embi_style_gather_all(e, sc, el, EMBI_PE_NONE, &e->bloom);
        embi_style_gather_hints(e, sc, el);
        embi_style_gather_attr(e, sc, el);
        /* Candidates that are position-dependent make the element unsafe for the identity cache above unless their outcomes are
         * kept with the slot (sc->uent), but the declarations that matched it decide its style whatever the selectors that matched
         * them read. */
        const bool gather_unsafe = sc->unsafe;
        bool value_unsafe = false;
        uint64_t pmask = 0; /* the groups of the parent the cascade read, beyond the inherited ones */
        uint32_t mslot = 0;
        uint64_t mh = 0;
        bool mshare = !fresh && !is_root && !relevant && sc->ncands <= EMBI_MCACHE_MAXC && sc->parent != nullptr;
        embi_style *owned = mshare ? mcache_find(e, sc, el, EMBI_PE_NONE, &mslot, &mh) : nullptr;
        if (owned != nullptr) {
            pmask = e->mcache[mslot].pmask;
            ownc_drop(ds, el);
        } else {
            sc->unsafe = false;
            owned = embi_style_cascade_finish(e, sc);
            pmask = sc->pread & ~embi_layout_get()->inherited_mask;
            value_unsafe = sc->unsafe;
            if (!fresh) {
                ownc_note(ds, el, sc, owned, value_unsafe);
            }
            sc->unsafe = gather_unsafe || value_unsafe;
            if (mshare && !value_unsafe) {
                mcache_put(e, sc, el, EMBI_PE_NONE, mslot, mh, owned);
            }
        }
        style = owned;
        if (!fresh && !value_unsafe && !(gather_unsafe && sc->uover) && !is_root && !relevant) {
            /* The slot takes its own references: the one of the key, else the set's next in turn (a clear empties every slot,
             * so the turns reach the empty ones of a set first). */
            if (slot == UINT32_MAX) {
                uint8_t *nx = &e->share_next[set / EMBI_STYLE_CACHE_WAYS];
                slot = set + *nx;
                *nx = (uint8_t)((*nx + 1u) % EMBI_STYLE_CACHE_WAYS);
            }
            embi_share_slot *z = &e->cache[slot];
            if (z->s == nullptr && z->pfinal == nullptr) {
                e->share_filled[e->nshare_filled++] = (uint16_t)slot; /* (a slot is listed once: it is never emptied but by a clear) */
            }
            embi_style_custom_ref(pmap); /* (the key holds its map: a freed one's address may be another map's) */
            share_slot_drop(e, z);
            e->share_used = true;
            embi_style_ref(owned);
            embi_style_ref(parent);
            z->key = key;
            e->cache_key[slot] = key;
            z->s = owned;
            z->parent = parent;
            z->pcustom = pmap;
            z->pmask = pmask;
            z->stateful = sc->stateful;
            z->sidle = idle;
            z->pass = e->pass_no;
            z->nuent = sc->nuent;
            memcpy(z->uent, sc->uent, sizeof(z->uent[0]) * sc->nuent);
            memcpy(z->umatch, sc->umatch, sizeof(z->umatch[0]) * sc->nuent);
            z->pel = el;
            own = z;
        }
    }
    return enter_tail(e, ds, el, parent, pmap, pomap, is_root, style, false, 0, from, own);
}

/* The rest of an element's restyle once its base style is known (owned): the animations, the change record, the slot and
 * the pseudo-elements. */
static const embi_style *enter_tail(embi_style_engine *e, embi_docstate *ds, embi_element *el, const embi_style *parent,
                                    const embi_custom_map *pmap, const embi_custom_map *pomap, bool is_root,
                                    const embi_style *style, bool custom_only, uint64_t changed, const embi_share_slot *from,
                                    embi_share_slot *own)
{
    ds->restyled++;
    if (embi_arena_debug_poison_on()) {
        /* WPTASAN test hook: the styles this restyle reads (the old slot, the parent) must not point into memory given back */
        uint32_t k = embi_style_debug_poisoned((const embi_style *)el->style) + embi_style_debug_poisoned(parent);
        e->debug_poison_reads += k;
        embi_arena_debug_poison_note(k);
    }
    if (e->anim.apply != nullptr && !(custom_only && anim_plain(e, style))) {
        /* W6c: the animations overlay their values on the base style; the children and pseudo-elements see the result. An
         * element without animation state whose style declares no animation and no transition keeps its base style, so the
         * restyle that only takes the parent's custom properties does not ask. */
        style = anim_apply(e, ds, el, (const embi_style *)el->style, style, parent, pmap, pomap, is_root);
    }
    if ((style->flags & EMBI_STYLEF_CUSTOM_PASS) != 0 && style->custom != pmap && svg_use(el)) {
        const embi_style *t = twin_of(e, ds, style, pmap);
        embi_style_unref(e, style);
        style = t;
    }
    const bool fresh = el->style == nullptr;
    embi_style_note_change(ds, el, (const embi_style *)el->style, style);
    el_set_style(e, el, style);
    ds->pseudo_changed = false;
    ds->pseudo_differs = false;
    ds->pseudo_cls = 0;
    generate_pseudos(e, ds, el, style, embi_style_map_of(style, pmap), custom_only, changed, from, own, fresh);
    if (ds->pseudo_changed) {
        embi_style_note_pseudo(ds, el, ds->pseudo_cls, ds->pseudo_differs);
    }
    if (!(custom_only && (style->flags & EMBI_STYLEF_CUSTOM_PASS) == 0 && (el->base.flags & EMBI_NF_CUSTOM_SENS) != 0)) {
        sens_note(e, ds, el); /* (else its entry stays all ones: custom_sens of a style that holds its own map) */
    }
    return style;
}

const embi_style *embi_style_enter_custom_only(embi_style_engine *e, embi_docstate *ds, embi_element *el,
                                               const embi_style *parent, const embi_custom_map *pmap,
                                               const embi_custom_map *pomap, uint64_t changed)
{
    const embi_style *old = (const embi_style *)el->style;
    if (old == nullptr || parent == nullptr || (old->flags & (EMBI_STYLEF_CUSTOM_PASS | EMBI_STYLEF_CUSTOM_DECL)) == 0 ||
        (old->vrefs & changed) != 0) {
        return nullptr;
    }
    /* With animations about, the slot must hold the element's base style (an animated element's slot holds the animated
     * values): the hook says whether it has any animation state. */
    if (e->anim.apply != nullptr && (e->anim.idle == nullptr || !e->anim.idle(e->anim.user, el))) {
        return nullptr;
    }
    const embi_style *style = custom_swap(e, ds, old, pmap, changed);
    if (style == nullptr) {
        return nullptr;
    }
    ds->restyled_custom++;
    return enter_tail(e, ds, el, parent, pmap, pomap, false, style, true, changed, nullptr, nullptr);
}

const embi_style *embi_style_enter_own_custom(embi_style_engine *e, embi_docstate *ds, embi_element *el,
                                              const embi_style *parent, const embi_custom_map *pmap,
                                              const embi_custom_map *pomap)
{
    const embi_style *old = (const embi_style *)el->style;
    uint64_t rv = 0;
    if (old == nullptr || parent == nullptr || ds->verifying || (old->flags & EMBI_STYLEF_CUSTOM_DECL) == 0 ||
        embi_hashmap_len(&ds->ownc) == 0 || !embi_hashmap_get(&ds->ownc, (uint64_t)(uintptr_t)el, &rv)) {
        return nullptr;
    }
    /* the slot must hold the base style, and the restyle must not start or stop a transition (embi_style_enter_custom_only) */
    if (e->anim.apply != nullptr && (!anim_idle(e, el) || !anim_plain(e, old))) {
        return nullptr;
    }
    const embi_style_ownc *r = (const embi_style_ownc *)(uintptr_t)rv;
    const bool idle = states_idle(e);
    const bool relevant = !e->state_out_parent && state_relevant(e, el, idle);
    embi_style_sc_setup(e, ds, parent, pmap, false);
    embi_sctx *sc = &e->sc;
    embi_style_gather_all(e, sc, el, EMBI_PE_NONE, &e->bloom);
    embi_style_gather_hints(e, sc, el);
    embi_style_gather_attr(e, sc, el);
    embi_style_cascade_custom(e, sc);
    if (!sc->attr_custom || !sc->custom_decl || sc->custom_passthrough || ownc_hash(sc) != r->chash) {
        embi_style_custom_release(e, sc->ccustom); /* (no style took the map) */
        return nullptr; /* (the walk restyles el in full, which takes the cascade again) */
    }
    const uint64_t changed = map_diff(old->custom, sc->ccustom);
    if ((changed & r->vval) != 0) {
        embi_style_custom_release(e, sc->ccustom);
        return nullptr; /* its values read a name whose entry changed */
    }
    /* The vrefs of the full cascade (style_vrefs): the names the custom properties and the values looked up, and those
     * declared. */
    uint64_t vrefs = sc->vrefs | r->vval;
    for (uint32_t i = 0; i < sc->ncw; i++) {
        vrefs |= embi_style_vbit(sc->cw[i].name);
    }
    e->state_out_el = !relevant;
    const embi_style *style = embi_style_intern_swap_v(e, old, sc->ccustom, vrefs);
    ds->restyled_own++;
    return enter_tail(e, ds, el, parent, pmap, pomap, false, style, true, changed, nullptr, nullptr);
}

static void clear_pseudos(embi_style_engine *e, embi_docstate *ds)
{
    uint64_t k = 0;
    uint64_t v = 0;
    for (embi_hashmap_iter pi = embi_hashmap_iter_begin(&ds->pmatch); embi_hashmap_iter_next(&pi, &k, &v);) {
        ((embi_element *)(uintptr_t)k)->base.flags &= (uint8_t)~EMBI_NF_PSEUDO_LIVE;
    }
    embi_hashmap_clear(&ds->pmatch);
    embi_hashmap_iter it = embi_hashmap_iter_begin(&ds->pseudo);
    while (embi_hashmap_iter_next(&it, &k, &v)) {
        embi_style_unref(e, (const embi_style *)(uintptr_t)v);
    }
    embi_hashmap_clear(&ds->pseudo);
    embi_hashmap_clear(&ds->pmask);
}

typedef struct resolve_frame {
    embi_element *el;
    const embi_style *style;
    const embi_custom_map *map, *omap; /* the element's custom map, and the one it had before the pass (a reference: the
                                        * element's old style, which may have held it, is released by its restyle) */
    uint64_t child_anc;   /* the ancestor chain of this element's children */
    embi_node *next;      /* the next child to visit */
} resolve_frame;

/* The verifying pass (EMBER_VERIFY_INCREMENTAL): the custom map an element had after the partial pass, omap, must be the one
 * the full pass gives it, map (a style that passes its parent's map on holds none, so the styles alone do not show it). */
static void verify_map(const embi_docstate *ds, const embi_element *el, bool had, const embi_custom_map *omap,
                       const embi_custom_map *map)
{
    if (ds->verifying && had && !embi_style_maps_same(omap, map)) {
        char msg[160];
        embi_str n = embi_atom_str(el->base.name);
        SDL_snprintf(msg, sizeof msg, "<%.*s> custom properties differ between the partial and the full restyle",
                     (int)(n.len < 40 ? n.len : 40), n.ptr);
        embi_incr_verify_fail(msg);
    }
}

/* Resolves the subtree of one top-level element with an explicit, heap-allocated stack. */
static void resolve_subtree(embi_style_engine *e, embi_docstate *ds, embi_element *root)
{
    uint32_t cap = 64u;
    uint32_t n = 0;
    resolve_frame *st = embi_alloc(sizeof(resolve_frame) * cap);
    uint64_t rootanc = 0;
    uint64_t ident = embi_style_identities(ds, root, &rootanc);
    const embi_custom_map *imap = e->init != nullptr ? e->init->custom : nullptr;
    const embi_custom_map *romap = embi_style_map_of(root->style, imap);
    embi_style_custom_ref(romap);
    const bool rhad = root->style != nullptr;
    const embi_style *rs = embi_style_enter_element(e, ds, root, e->init, imap, imap, true, 0, ident);
    embi_bloom_push(&e->bloom, root);
    st[n].el = root;
    st[n].style = rs;
    st[n].map = embi_style_map_of(rs, imap);
    st[n].omap = romap;
    verify_map(ds, root, rhad, romap, st[n].map);
    st[n].child_anc = embi_style_mix(0, rootanc);
    st[n].next = root->base.first_child;
    n++;
    while (n > 0) {
        resolve_frame *top = &st[n - 1];
        embi_node *c = top->next;
        while (c != nullptr && c->type != EMBI_NODE_ELEMENT) {
            c = c->next;
        }
        if (c == nullptr) {
            embi_bloom_pop(&e->bloom, top->el);
            embi_style_custom_unref(e, top->omap);
            n--;
            continue;
        }
        top->next = c->next;
        embi_element *ce = (embi_element *)c;
        const embi_style *parent = top->style;
        uint64_t anc = top->child_anc;
        uint64_t canc = 0;
        uint64_t cident = embi_style_identities(ds, ce, &canc);
        const embi_custom_map *pmap = top->map, *comap = embi_style_map_of(ce->style, top->omap);
        embi_style_custom_ref(comap);
        const bool had = ce->style != nullptr;
        const embi_style *cs = embi_style_enter_element(e, ds, ce, parent, pmap, top->omap, false, anc, cident);
        if (n == cap) {
            uint32_t ncap = cap * 2u;
            st = embi_realloc(st, sizeof(resolve_frame) * cap, sizeof(resolve_frame) * ncap);
            cap = ncap;
        }
        st[n].el = ce;
        st[n].style = cs;
        st[n].map = embi_style_map_of(cs, pmap);
        st[n].omap = comap;
        verify_map(ds, ce, had, comap, st[n].map);
        st[n].child_anc = ce->base.first_child != nullptr ? embi_style_mix(anc, canc) : 0;
        st[n].next = ce->base.first_child;
        n++;
        embi_bloom_push(&e->bloom, ce);
    }
    embi_free(st, sizeof(resolve_frame) * cap);
}

/* One full pass over the document's top-level elements. */
static void resolve_pass(embi_style_engine *e, embi_docstate *ds, embi_document *doc)
{
    e->pass_no++;
    e->own_change = EMBI_OWN_ALL;
    /* (the verifying pass neither reads nor stores sharing slots: those of the partial passes stay, so the next partial pass
     * takes them as it would without the verification) */
    if (ds->verifying) {
        embi_style_match_cache_clear(e);
    } else {
        embi_style_cache_clear(e);
    }
    embi_sel_ctx_init(&e->selctx, nullptr, e->hooks.state != nullptr ? &e->hooks : nullptr);
    embi_bloom_clear(&e->bloom);
    for (embi_node *c = doc->base.first_child; c != nullptr; c = c->next) {
        if (c->type == EMBI_NODE_ELEMENT) {
            resolve_subtree(e, ds, (embi_element *)c);
        }
    }
    embi_style_cswap_clear(e); /* the styles it holds can go */
    embi_sel_ctx_free(&e->selctx);
}

/* The computed font size of the first top-level element, in px (16 when there is none). */
static double root_font_px(embi_node *first)
{
    for (embi_node *c = first; c != nullptr; c = c->next) {
        if (c->type == EMBI_NODE_ELEMENT) {
            const embi_value *fs = embi_style_value(
                (const embi_style *)((embi_element *)c)->style, EMBI_PROP_font_size);
            if (fs != nullptr && fs->kind == EMBI_V_LENGTH && fs->unit == EMBI_U_PX) {
                return fs->num;
            }
            return 16.0;
        }
    }
    return 16.0;
}

/* Epochs are unique across documents and engines, so a document that is forgotten and attached again
 * never repeats the epoch an older layout state remembers. */
static _Atomic uint64_t g_epoch;

/* The full procedure: the first pass resolves against a 16px rem, a second one against the root's font size when it
 * differs. */
void embi_style_full_resolve(embi_style_engine *e, embi_docstate *ds, embi_document *doc)
{
    /* rem is the root element's computed font size. The root's own font-size is computed against
     * the initial 16px, so the first pass yields that size; a second pass resolves every other
     * length against it when the root's size differs from 16px. */
    ds->root_px = 16.0;
    resolve_pass(e, ds, doc);
    double rpx = root_font_px(doc->base.first_child);
    if (rpx > 0 && rpx != 16.0) {
        ds->root_px = rpx;
        resolve_pass(e, ds, doc);
    }
}

double embi_style_root_font_px(embi_document *doc)
{
    return root_font_px(doc->base.first_child);
}

/* Gives the element a style without a cascade: the one the animation layer knows is the element's (its base, once nothing
 * overlays it). The change is recorded as a restyle's is; the children inherit nothing that differs. Takes the owned
 * reference. */
void embi_style_install(embi_style_engine *e, embi_element *el, const embi_style *owned)
{
    embi_docstate *ds = embi_style_ds_find(e, el->base.doc);
    if (ds == nullptr || el->style == nullptr || ds->verifying) {
        embi_style_release(e, owned);
        return;
    }
    embi_style_note_change(ds, el, (const embi_style *)el->style, owned);
    el_set_style(e, el, owned);
    sens_note(e, ds, el);
    ds->dirty = true;
    /* The pseudo-element styles embi_style_get computed on demand (the ones no restyle generates) took the old style as their
     * parent: they are computed again on the next ask. */
    static const embi_sel_pseudo lazy[] = {EMBI_PE_PLACEHOLDER, EMBI_PE_SELECTION, EMBI_PE_BACKDROP, EMBI_PE_FILE_SELECTOR_BUTTON};
    const uint32_t pm = embi_hashmap_len(&ds->pseudo) > 0 ? pmask_of(ds, el) : 0u;
    if (pm != 0) {
        uint32_t gone = 0;
        for (uint32_t i = 0; i < sizeof lazy / sizeof lazy[0]; i++) {
            const uint64_t key = ((uint64_t)(uintptr_t)el << 4) | lazy[i];
            uint64_t v = 0;
            if ((pm & (1u << lazy[i])) != 0 && embi_hashmap_get(&ds->pseudo, key, &v)) {
                gone |= 1u << lazy[i];
                embi_hashmap_remove(&ds->pseudo, key);
                if (ds->track) {
                    embi_style_grave_put(e, ds, (const embi_style *)(uintptr_t)v); /* layout caches may be keyed by its address */
                } else {
                    embi_style_unref(e, (const embi_style *)(uintptr_t)v);
                }
            }
        }
        pmask_set(ds, el, pm, pm & ~gone);
    }
}

void embi_style_resolve_document(embi_style_engine *e, embi_document *doc)
{
    embi_docstate *ds = embi_style_ds_find(e, doc);
    if (ds == nullptr) {
        return;
    }
    if (e->anim.flush != nullptr && !e->keep_live) {
        e->anim.flush(e->anim.user); /* the elements the animation layer sampled without a restyle are restyled now */
    }
    if (!ds->dirty && ds->resolved) {
        return;
    }
    ds->restyled = 0;
    ds->restyled_custom = 0;
    ds->lit = 0;
    ds->swaps = 0;
    ds->swap_hits = 0;
    ds->custom_followed = 0;
    ds->custom_skipped = 0;
    ds->custom_widened = 0;
    ds->cover_hits = 0;
    ds->cover_builds = 0;
    ds->restyled_own = 0;
    bool partial = false;
    if (ds->resolved && !ds->full) {
        /* W6b: only the marked paths. The pass leaves ds->full set when it needs the full procedure (the rem base moved). */
        embi_style_partial_pass(e, ds, doc);
        partial = !ds->full;
    }
    if (!partial) {
        embi_style_full_resolve(e, ds, doc);
        ds->full_passes++;
    } else {
        ds->partial_passes++;
        if (ds->restyled == 0) {
            ds->skipped_resolves++;
        }
        if (embi_incr_verify_mode() != 0) {
            embi_style_verify_pass(e, ds, doc);
        }
    }
    ds->dirty = false;
    ds->full = false;
    ds->resolved = true;
    if (ds->dmap.cap > 64u && ds->dmap.len * 8u < ds->dmap.cap) {
        /* (the next pass walks and clears the whole table: one that a load or a large change grew goes back to a small one) */
        embi_hashmap_free(&ds->dmap);
        embi_hashmap_init(&ds->dmap);
    } else {
        embi_hashmap_clear(&ds->dmap);
    }
    ds->total_restyled += ds->restyled;
    ds->epoch = atomic_fetch_add(&g_epoch, 1) + 1;
}

uint64_t embi_style_document_epoch(embi_style_engine *e, embi_document *doc)
{
    embi_docstate *ds = embi_style_ds_find(e, doc);
    return ds != nullptr ? ds->epoch : 0;
}

/* ------------------------------------------------------------------ on-demand pseudo styles */

const embi_style *embi_style_generated(embi_style_engine *e, embi_element *el, embi_sel_pseudo pe)
{
    if (pe == EMBI_PE_NONE) {
        return el->style;
    }
    if (el->style == nullptr) {
        return nullptr;
    }
    embi_docstate *ds = embi_style_ds_find(e, el->base.doc);
    uint64_t v = 0;
    /* only the pseudo-elements some style was ever stored for (ds->pe_seen) can have one */
    if (ds != nullptr && (ds->pe_seen & (1u << pe)) != 0 && embi_hashmap_len(&ds->pseudo) > 0 &&
        embi_hashmap_get(&ds->pseudo, ((uint64_t)(uintptr_t)el << 4) | pe, &v)) {
        return (const embi_style *)(uintptr_t)v;
    }
    return nullptr;
}

uint32_t embi_style_generated_kinds(embi_style_engine *e, embi_element *el)
{
    if (el->style == nullptr) {
        return 0;
    }
    const embi_docstate *ds = embi_style_ds_find(e, el->base.doc);
    return ds != nullptr && embi_hashmap_len(&ds->pseudo) > 0 ? pmask_of(ds, el) & ds->pe_seen : 0u;
}

static const embi_css_rule *cstyle_in(const embi_sset *set, embi_atom name)
{
    for (uint32_t i = set->ncstyles; i > 0; i--) {
        if (set->cstyles[i - 1]->name == name) {
            return set->cstyles[i - 1];
        }
    }
    return nullptr;
}

const embi_css_rule *embi_style_counter_style(embi_style_engine *e, const embi_document *doc, embi_atom name)
{
    embi_docstate *ds = embi_style_ds_find(e, (embi_document *)(uintptr_t)doc);
    const embi_css_rule *r = ds != nullptr ? cstyle_in(&ds->author, name) : nullptr;
    if (r == nullptr) {
        r = cstyle_in(&e->user, name);
    }
    if (r == nullptr) {
        embi_style_ua_ensure(e);
        r = cstyle_in(&e->ua, name);
    }
    return r;
}

bool embi_style_has_generated(embi_style_engine *e, const embi_document *doc)
{
    embi_docstate *ds = embi_style_ds_find(e, (embi_document *)(uintptr_t)doc);
    return ds == nullptr || embi_hashmap_len(&ds->pseudo) > 0;
}

/* The style of the pseudo-element pe of el computed now, with el's ancestors in the bloom and the state hooks given
 * (nullptr: none). Owned by the caller; nullptr when the pseudo-element has no style. */
static const embi_style *compute_pseudo_chain(embi_style_engine *e, embi_docstate *ds, embi_element *el, embi_sel_pseudo pe,
                                              const embi_sel_hooks *hooks)
{
    embi_bloom_clear(&e->bloom);
    embi_sel_ctx_init(&e->selctx, nullptr, hooks);
    uint32_t depth = 0;
    for (embi_node *p = el->base.parent; p != nullptr; p = p->parent) {
        if (p->type == EMBI_NODE_ELEMENT) {
            depth++;
        }
    }
    embi_element **chain = depth > 0 ? embi_alloc(sizeof(embi_element *) * depth) : nullptr;
    uint32_t k = 0;
    for (embi_node *p = el->base.parent; p != nullptr; p = p->parent) {
        if (p->type == EMBI_NODE_ELEMENT) {
            chain[k++] = (embi_element *)p;
        }
    }
    for (uint32_t i = depth; i > 0; i--) {
        embi_bloom_push(&e->bloom, chain[i - 1]);
    }
    bool live = false;
    const embi_style *ps = compute_pseudo(e, ds, el, el->style, embi_style_el_map(el), pe, &live, nullptr);
    for (uint32_t i = 0; i < depth; i++) {
        embi_bloom_pop(&e->bloom, chain[i]);
    }
    if (depth > 0) {
        embi_free(chain, sizeof(embi_element *) * depth);
    }
    embi_sel_ctx_free(&e->selctx);
    return ps;
}

bool embi_style_uses_pseudo(embi_style_engine *e, const embi_document *doc, embi_sel_pseudo pe)
{
    embi_docstate *ds = embi_style_ds_find(e, (embi_document *)(uintptr_t)doc);
    embi_style_ua_ensure(e);
    uint32_t any = e->ua.pe_mask | e->user.pe_mask | (ds != nullptr ? ds->author.pe_mask : 0u);
    return pe < 32 && (any & (1u << pe)) != 0;
}

const embi_style *embi_style_get(embi_style_engine *e, embi_element *el, embi_sel_pseudo pe)
{
    if (pe == EMBI_PE_NONE) {
        return el->style;
    }
    if (el->style == nullptr) {
        return nullptr;
    }
    embi_document *doc = el->base.doc;
    embi_docstate *ds = embi_style_ds_find(e, doc);
    uint64_t key = ((uint64_t)(uintptr_t)el << 4) | pe;
    uint64_t v = 0;
    if (ds != nullptr && embi_hashmap_get(&ds->pseudo, key, &v)) {
        return (const embi_style *)(uintptr_t)v;
    }
    if (ds == nullptr) {
        return nullptr; /* the document is not attached: nothing owns a new style */
    }
    /* Not generated during the walk: compute it now, with the element's ancestors in the bloom. */
    const embi_style *ps = compute_pseudo_chain(e, ds, el, pe, e->hooks.state != nullptr ? &e->hooks : nullptr);
    if (ps != nullptr) {
        embi_hashmap_put(&ds->pseudo, key, (uint64_t)(uintptr_t)ps);
        ds->pe_seen |= 1u << pe;
        const uint32_t pm = pmask_of(ds, el);
        pmask_set(ds, el, pm, pm | 1u << pe);
    }
    return ps;
}

/* The selector state of a hovered pseudo-element: el answers :hover whatever the pointer says, the rest is the hook's. */
typedef struct hover_hooks {
    embi_sel_hooks h;
    const embi_sel_hooks *base;
    const embi_element *target;
} hover_hooks;

static bool hover_state(void *user, embi_element *el, embi_sel_pc pc)
{
    hover_hooks *hh = user;
    if (pc == EMBI_PC_HOVER && el == hh->target) {
        return true;
    }
    if (hh->base != nullptr && hh->base->state != nullptr) {
        return hh->base->state(hh->base->user, el, pc);
    }
    return false;
}

/* Never call this during a style walk (a restyle or a resolve): the selector matching it runs shares the engine's bloom filter and
 * selector context (e->bloom, e->selctx) with the walk and would overwrite what the walk has set up. Paint-time use only. */
const embi_style *embi_style_pseudo_hovered(embi_style_engine *e, embi_element *el, embi_sel_pseudo pe)
{
    if (pe == EMBI_PE_NONE || el->style == nullptr) {
        return nullptr;
    }
    embi_docstate *ds = embi_style_ds_find(e, el->base.doc);
    if (ds == nullptr) {
        return nullptr;
    }
    hover_hooks hh = {{nullptr, hover_state}, e->hooks.state != nullptr ? &e->hooks : nullptr, el};
    hh.h.user = &hh;
    return compute_pseudo_chain(e, ds, el, pe, &hh.h);
}

void embi_style_pseudo_release(embi_style_engine *e, const embi_style *s)
{
    if (s != nullptr) {
        embi_style_unref(e, s);
    }
}

/* ------------------------------------------------------------------ releasing styles */

/* Past this many styles in the grave the layout starts from a full build instead (release_gone). */
#define RELEASE_GRAVE_LIMIT 60000u

/* A style of an element leaving the document. While a layout consumes the changes, the element's boxes keep the style's
 * address until the next layout, which compares it with the new elements' styles (layout/adopt.c): the style joins the grave
 * (that layout releases it), so no other style takes its address before. Past the limit the change set is lost and the
 * layout builds everything again (it compares no old box then). */
static void release_gone(embi_style_engine *e, embi_docstate *ds, const embi_style *s)
{
    if (ds->track && !ds->lost) {
        if (ds->grave.len < RELEASE_GRAVE_LIMIT) {
            embi_style_grave_put(e, ds, s);
            return;
        }
        ds->lost = true;
    }
    embi_style_unref(e, s);
}

/* Releases the styles of one element and of its pseudo-elements. Returns whether it had a style. */
static bool release_element(embi_style_engine *e, embi_docstate *ds, embi_element *el)
{
    embi_style_purge_element(ds, el);
    if ((el->base.flags & EMBI_NF_PSEUDO_LIVE) != 0) {
        (void)embi_hashmap_remove(&ds->pmatch, (uint64_t)(uintptr_t)el); /* (an entry is there exactly with the flag) */
    }
    /* (an element without a style has no pseudo-element style stored) */
    const uint32_t pm = el->style != nullptr && embi_hashmap_len(&ds->pseudo) > 0 ? pmask_of(ds, el) : 0u;
    if (e->anim.gone != nullptr) {
        e->anim.gone(e->anim.user, el);
    }
    /* W6b: a detached element has no box; the slot would point into the layout's arena. */
    el->box = nullptr;
    bool had = el->style != nullptr;
    if (had) {
        release_gone(e, ds, (const embi_style *)el->style);
        el->style = nullptr;
    }
    if ((el->base.flags & EMBI_NF_CUSTOM_SENS) != 0) {
        uint64_t was = 0;
        (void)embi_hashmap_take(&ds->csens, (uint64_t)(uintptr_t)el, &was);
        csens_moved(ds, was);
    }
    ownc_drop(ds, el);
    el->base.flags &= (uint8_t)~(EMBI_NF_PSEUDO_LIVE | EMBI_NF_CUSTOM_SENS);
    if (pm != 0) {
        (void)embi_hashmap_remove(&ds->pmask, (uint64_t)(uintptr_t)el);
    }
    for (uint32_t m = pm; m != 0; m &= m - 1) {
        uint32_t pe = (uint32_t)__builtin_ctz(m);
        uint64_t key = ((uint64_t)(uintptr_t)el << 4) | pe;
        uint64_t v = 0;
        if (embi_hashmap_get(&ds->pseudo, key, &v)) {
            embi_hashmap_remove(&ds->pseudo, key);
            release_gone(e, ds, (const embi_style *)(uintptr_t)v);
            had = true;
        }
    }
    return had;
}

void embi_style_release_subtree(embi_style_engine *e, embi_docstate *ds, embi_node *root)
{
    if (ds == nullptr || root == nullptr) {
        return;
    }
    /* (a sharing slot may name a released element, embi_share_slot.pel, which it only compares) */
    for (embi_node *n = root; n != nullptr; n = embi_next_in_tree(root, n)) {
        if (n->type == EMBI_NODE_ELEMENT) {
            (void)release_element(e, ds, (embi_element *)n);
        }
    }
}

void embi_style_forget_document_walk(embi_style_engine *e, embi_document *doc)
{
    embi_docstate *ds = embi_style_ds_find(e, doc);
    if (ds == nullptr) {
        return;
    }
    clear_pseudos(e, ds);
    for (embi_node *n = embi_next_in_tree(&doc->base, &doc->base); n != nullptr;
         n = embi_next_in_tree(&doc->base, n)) {
        if (n->type == EMBI_NODE_ELEMENT) {
            embi_element *el = (embi_element *)n;
            if (el->style != nullptr) {
                embi_style_unref(e, (const embi_style *)el->style);
                el->style = nullptr;
            }
        }
    }
}

/* ------------------------------------------------------------------ serialization */

static void serialize_tokens(embi_sb *sb, embi_css_slice s);

static void serialize_cv(embi_sb *sb, const embi_css_cv *c)
{
    const embi_css_token *t = &c->tok;
    switch (t->type) {
    case EMBI_CSS_WS:
        embi_sb_append_char(sb, ' ');
        return;
    case EMBI_CSS_IDENT:
        embi_sb_append(sb, t->value);
        return;
    case EMBI_CSS_FUNCTION:
        embi_sb_append(sb, t->value);
        embi_sb_append_char(sb, '(');
        serialize_tokens(sb, embi_css_slice_make(c->kids, c->nkids));
        embi_sb_append_char(sb, ')');
        return;
    case EMBI_CSS_AT_KEYWORD:
        embi_sb_append_char(sb, '@');
        embi_sb_append(sb, t->value);
        return;
    case EMBI_CSS_HASH:
        embi_sb_append_char(sb, '#');
        embi_sb_append(sb, t->value);
        return;
    case EMBI_CSS_STRING:
        embi_sb_append_char(sb, '"');
        embi_sb_append(sb, t->value);
        embi_sb_append_char(sb, '"');
        return;
    case EMBI_CSS_URL:
        embi_sb_append(sb, EMBI_STR("url("));
        embi_sb_append(sb, t->value);
        embi_sb_append_char(sb, ')');
        return;
    case EMBI_CSS_NUMBER:
        embi_sb_append(sb, t->repr);
        return;
    case EMBI_CSS_PERCENTAGE:
        embi_sb_append(sb, t->repr);
        embi_sb_append_char(sb, '%');
        return;
    case EMBI_CSS_DIMENSION:
        /* repr is the number's source text; value is the unit (css.h). */
        embi_sb_append(sb, t->repr);
        embi_sb_append(sb, t->value);
        return;
    case EMBI_CSS_DELIM:
        embi_sb_append_cp(sb, t->cp);
        return;
    case EMBI_CSS_COMMA:
        embi_sb_append_char(sb, ',');
        return;
    case EMBI_CSS_COLON:
        embi_sb_append_char(sb, ':');
        return;
    case EMBI_CSS_SEMICOLON:
        embi_sb_append_char(sb, ';');
        return;
    case EMBI_CSS_LPAREN:
    case EMBI_CSS_LBRACKET:
    case EMBI_CSS_LBRACE: {
        char open = t->type == EMBI_CSS_LPAREN ? '(' : t->type == EMBI_CSS_LBRACKET ? '[' : '{';
        char close = t->type == EMBI_CSS_LPAREN ? ')' : t->type == EMBI_CSS_LBRACKET ? ']' : '}';
        embi_sb_append_char(sb, open);
        serialize_tokens(sb, embi_css_slice_make(c->kids, c->nkids));
        embi_sb_append_char(sb, close);
        return;
    }
    default:
        embi_sb_append(sb, t->value);
        return;
    }
}

static void serialize_tokens(embi_sb *sb, embi_css_slice s)
{
    for (uint32_t i = 0; i < s.n; i++) {
        serialize_cv(sb, &s.p[i]);
    }
}

void embi_style_value_serialize(embi_sb *sb, const embi_value *v)
{
    embi_value_serialize(sb, v);
}

/* ------------------------------------------------------------------ accessors */

uint32_t embi_style_group_of(embi_prop_id prop)
{
    const embi_layout *L = embi_layout_get();
    if (prop == 0 || prop >= EMBI_PROP_COUNT) {
        return UINT32_MAX;
    }
    return L->gid[prop] == EMBI_STYLE_NO_GROUP ? UINT32_MAX : L->gid[prop];
}

/* The stored (physical) property a style reads for prop: logical ones map through the style's
 * writing mode and direction. Returns 0 for shorthands and unknown ids. */
static uint16_t stored_prop(const embi_style *s, embi_prop_id prop)
{
    if (prop == 0 || prop >= EMBI_PROP_COUNT || embi_prop_is_shorthand(prop)) {
        return 0;
    }
    if (embi_prop_is_logical(prop)) {
        uint16_t wm = EMBI_KW_horizontal_tb;
        uint16_t dir = EMBI_KW_ltr;
        const embi_value *wv = embi_style_value(s, EMBI_PROP_writing_mode);
        const embi_value *dv = embi_style_value(s, EMBI_PROP_direction);
        if (wv != nullptr && wv->kind == EMBI_V_KEYWORD) {
            wm = wv->kw;
        }
        if (dv != nullptr && dv->kind == EMBI_V_KEYWORD) {
            dir = dv->kw;
        }
        return (uint16_t)embi_prop_to_physical(prop, wm, dir);
    }
    return (uint16_t)prop;
}

const embi_value *embi_style_value_slow(const embi_style *s, embi_prop_id prop)
{
    if (s == nullptr) {
        return nullptr;
    }
    const embi_layout *L = embi_layout_get();
    /* W3p: a stored (physical) property has a group; shorthands and logical properties have none, so the
     * common case is two table reads and the mapping through the writing mode stays on the slow path. */
    if (prop < EMBI_PROP_COUNT && L->gid[prop] != EMBI_STYLE_NO_GROUP) {
        return s->groups[L->gid[prop]]->vals[L->slot[prop]];
    }
    uint16_t p = stored_prop(s, prop);
    if (p == 0) {
        return nullptr;
    }
    uint16_t g = L->gid[p];
    if (g == EMBI_STYLE_NO_GROUP) {
        return nullptr;
    }
    return s->groups[g]->vals[L->slot[p]];
}

const void *embi_style_group_key(const embi_style *s, embi_prop_id prop)
{
    const embi_layout *L = embi_layout_get();
    if (s == nullptr || prop >= EMBI_PROP_COUNT || L->gid[prop] == EMBI_STYLE_NO_GROUP) {
        return nullptr;
    }
    return s->groups[L->gid[prop]];
}

const void *embi_style_custom_key(const embi_style *s)
{
    return s != nullptr ? s->custom : nullptr;
}

bool embi_style_value_text(const embi_style *s, embi_prop_id prop, embi_sb *sb)
{
    const embi_value *v = embi_style_value(s, prop);
    if (v == nullptr) {
        return false;
    }
    embi_value_serialize(sb, v);
    return true;
}

bool embi_style_map_text(const embi_custom_map *m, embi_atom name, embi_sb *sb)
{
    if (m == nullptr) {
        return false;
    }
    for (uint32_t i = 0; i < m->n; i++) {
        if (m->e[i].name == name) {
            serialize_tokens(sb, m->e[i].val);
            return true;
        }
    }
    return false;
}

bool embi_style_custom_text(const embi_style *s, embi_atom name, embi_sb *sb)
{
    return s != nullptr && embi_style_map_text(s->custom, name, sb);
}

bool embi_style_element_custom_text(const embi_element *el, embi_atom name, embi_sb *sb)
{
    return embi_style_map_text(embi_style_el_map(el), name, sb);
}

/* ------------------------------------------------------------------ R4c: a style under another parent */

const embi_style *embi_style_compute_under(embi_style_engine *e, embi_element *el, const embi_style *parent)
{
    embi_docstate *ds = embi_style_ds_find(e, el->base.doc);
    if (ds == nullptr || parent == nullptr) {
        return nullptr;
    }
    embi_bloom_clear(&e->bloom);
    embi_sel_ctx_init(&e->selctx, nullptr, e->hooks.state != nullptr ? &e->hooks : nullptr);
    uint32_t depth = 0;
    for (embi_node *p = el->base.parent; p != nullptr; p = p->parent) {
        if (p->type == EMBI_NODE_ELEMENT) {
            depth++;
        }
    }
    embi_element **chain = depth > 0 ? embi_alloc(sizeof(embi_element *) * depth) : nullptr;
    uint32_t k = 0;
    for (embi_node *p = el->base.parent; p != nullptr; p = p->parent) {
        if (p->type == EMBI_NODE_ELEMENT) {
            chain[k++] = (embi_element *)p;
        }
    }
    for (uint32_t i = depth; i > 0; i--) {
        embi_bloom_push(&e->bloom, chain[i - 1]);
    }
    /* parent holds its custom map: it is an element's style that does (an SVG use element's), or a style this gave */
    embi_style_sc_setup(e, ds, parent, parent->custom, false);
    embi_sctx *sc = &e->sc;
    embi_style_gather_all(e, sc, el, EMBI_PE_NONE, &e->bloom);
    embi_style_gather_hints(e, sc, el);
    embi_style_gather_attr(e, sc, el);
    const embi_style *owned = embi_style_cascade_finish(e, sc);
    if ((owned->flags & EMBI_STYLEF_CUSTOM_PASS) != 0 && owned->custom != parent->custom) {
        /* the result is the parent of the instance's children in turn: it holds its map too */
        const embi_style *t = embi_style_intern_swap(e, owned, parent->custom);
        embi_style_unref(e, owned);
        owned = t;
    }
    for (uint32_t i = 0; i < depth; i++) {
        embi_bloom_pop(&e->bloom, chain[i]);
    }
    if (depth > 0) {
        embi_free(chain, sizeof(embi_element *) * depth);
    }
    embi_sel_ctx_free(&e->selctx);
    return owned;
}

void embi_style_release(embi_style_engine *e, const embi_style *s)
{
    if (s != nullptr) {
        embi_style_unref(e, s);
    }
}
