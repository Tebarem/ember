/*
 * The cascade (W2d, CSS Cascade 5): gathering the matching declarations of every origin, sorting
 * them by origin and importance, layer, specificity and order of appearance, choosing the winner
 * of each longhand, and computing the custom properties. The element's style is then built from
 * the computed groups (embi_style_finish_groups).
 */
#include "style_int.h"

#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ candidates */

static void push_cand(embi_sctx *sc, const embi_cand *c)
{
    if (sc->ncands == sc->capcands) {
        uint32_t cap = sc->capcands == 0 ? 64u : sc->capcands * 2u;
        sc->cands = embi_realloc(sc->cands, sizeof(embi_cand) * sc->capcands,
                                 sizeof(embi_cand) * cap);
        sc->capcands = cap;
    }
    sc->cands[sc->ncands++] = *c;
}

/* Adds one candidate per declaration. layer is the normal layer key; important declarations use
 * its reverse. */
void embi_style_push_decls(embi_sctx *sc, const embi_pdecl *decls, uint32_t n, uint8_t origin,
                           uint16_t layer, embi_sel_spec spec, uint64_t order, bool attr)
{
    for (uint32_t i = 0; i < n; i++) {
        const embi_pdecl *d = &decls[i];
        embi_cand c;
        memset(&c, 0, sizeof c);
        c.important = (d->flags & EMBI_PD_IMPORTANT) != 0;
        c.origin = origin;
        if (c.important) {
            c.oset = origin == EMBI_ORIGIN_UA ? 6 : origin == EMBI_ORIGIN_USER ? 5 : 4;
            c.layer = (uint16_t)(0xFFFFu - layer);
        } else {
            c.oset = origin == EMBI_ORIGIN_UA ? 1 : origin == EMBI_ORIGIN_USER ? 2 : 3;
            c.layer = layer;
        }
        c.attr = attr;
        c.spec = spec;
        c.order = order + i;
        c.d = d;
        push_cand(sc, &c);
    }
}

typedef struct gather_ctx {
    embi_sctx *sc;
    const embi_sset *set;
    embi_element *el;
    embi_sel_pseudo pe;
    const embi_bloom *anc;
    embi_sel_ctx *selctx;
} gather_ctx;

/* Whether the ancestor filter anc turns sel down for el: an ancestor compound of sel names a type, an id or a class that no
 * ancestor of el has. The ancestors' names, ids and classes are in the sharing key (their identities), so sel then fails for
 * every element that takes el's sharing slot, whatever the positions and states it reads: el's slot need not check it again.
 * (The filter is not used in quirks mode, where classes and ids match without case.) */
static bool bloom_turns_down(const embi_sel_complex *sel, const embi_element *el, const embi_bloom *anc)
{
    if (anc == nullptr || sel->nreq == 0 || el->base.doc == nullptr || el->base.doc->quirks == EMBI_QUIRKS_FULL) {
        return false;
    }
    for (uint32_t k = 0; k < sel->nreq; k++) {
        if (!embi_bloom_test(anc, sel->req[k])) {
            return true;
        }
    }
    return false;
}

static void gather_visit(void *user, uint64_t payload)
{
    gather_ctx *g = user;
    const embi_sentry *en = &g->set->e[payload];
    /* An entry whose subject is another pseudo-element can never match this one: rejected before
     * the match (and it cannot make the element unsafe, since it never applies to it). */
    if (en->sel->pseudo != g->pe) {
        return;
    }
    bool m = embi_sel_match(en->sel, g->el, g->pe, g->selctx, g->anc);
    if (!m && (en->state || en->unsafe) && g->sc->eng != nullptr && g->anc == &g->sc->eng->bloom &&
        bloom_turns_down(en->sel, g->el, g->anc)) {
        /* (it fails for every element of el's sharing key: nothing to keep with the slot, and nothing to look at again) */
        g->sc->eng->uent_bloom_skips++;
        if (en->unsafe) {
            g->sc->unsafe = true;
        }
        return;
    }
    if (en->state && !en->unsafe) {
        /* The outcome of a rule that reads another element's user-action state is kept with the sharing slot like that of a
         * position-dependent one: an element that takes the slot matches it again. */
        embi_sctx *sc = g->sc;
        if (g->pe == EMBI_PE_NONE && sc->nuent < EMBI_SHARE_UENTS) {
            sc->uent[sc->nuent] = en;
            sc->umatch[sc->nuent] = m;
            sc->nuent++;
        } else {
            sc->stateful = true;
        }
    }
    if (en->unsafe) {
        embi_sctx *sc = g->sc;
        sc->unsafe = true;
        /* the outcomes of the element's own position-dependent entries, which the sharing cache checks again (resolve.c) */
        if (g->pe == EMBI_PE_NONE && sc->nuent < EMBI_SHARE_UENTS) {
            sc->uent[sc->nuent] = en;
            sc->umatch[sc->nuent] = m;
            sc->nuent++;
        } else {
            sc->uover = true;
        }
    }
    if (!m) {
        return;
    }
    embi_style_push_decls(g->sc, en->decls, en->ndecls, en->origin, en->layer, en->sel->spec,
                          en->order, false);
}

void embi_style_gather(embi_sctx *sc, const embi_sset *set, embi_element *el, embi_sel_pseudo pe,
                       const embi_bloom *anc, embi_sel_ctx *selctx)
{
    gather_ctx g = {.sc = sc, .set = set, .el = el, .pe = pe, .anc = anc, .selctx = selctx};
    embi_sel_index_candidates(pe != EMBI_PE_NONE ? &set->pindex : &set->index, el, gather_visit, &g);
}

/* Sorts by the cascade order (ascending: the last candidate of a property wins). Insertion sort:
 * the lists are short. */
void embi_style_cands_sort(embi_sctx *sc)
{
    for (uint32_t i = 1; i < sc->ncands; i++) {
        embi_cand key = sc->cands[i];
        uint32_t j = i;
        while (j > 0) {
            const embi_cand *a = &sc->cands[j - 1];
            bool greater;
            if (a->oset != key.oset) {
                greater = a->oset > key.oset;
            } else if (a->attr != key.attr) {
                greater = a->attr > key.attr;
            } else if (a->layer != key.layer) {
                greater = a->layer > key.layer;
            } else {
                int c = embi_sel_spec_cmp(a->spec, key.spec);
                greater = c != 0 ? c > 0 : a->order > key.order;
            }
            if (!greater) {
                break;
            }
            sc->cands[j] = sc->cands[j - 1];
            j--;
        }
        sc->cands[j] = key;
    }
}

/* Copies an attribute value out as UTF-8 into a fresh buffer (free with embi_free). */
embi_str embi_style_attr_utf8(const embi_dstr *d, size_t *cap_out, char **buf_out)
{
    size_t cap = (size_t)d->len * 3 + 1;
    char *buf = embi_alloc(cap);
    size_t w = embi_dstr_to_utf8(*d, buf, cap);
    *cap_out = cap;
    *buf_out = buf;
    return (embi_str){buf, (uint32_t)w};
}

/* ------------------------------------------------------------------ style attributes (VARMEM) */

static void attr_unlink(embi_style_engine *e, embi_attrrec *r)
{
    if (r->prev != nullptr) {
        r->prev->next = r->next;
    } else {
        e->attr_list = r->next;
    }
    if (r->next != nullptr) {
        r->next->prev = r->prev;
    }
}

/* The record goes: its block with the last group that points into it, the blocks it pinned likewise. */
static void attr_free(embi_style_engine *e, embi_attrrec *r)
{
    (void)embi_hashmap_remove_if(&e->attrs, r->key, (uint64_t)(uintptr_t)r);
    attr_unlink(e, r);
    embi_style_vblock_drop(e, r->b);
    for (uint32_t i = 0; i < r->xp.len; i++) {
        embi_style_vblock_unpin(e, r->xp.data[i]);
    }
    embi_vec_free(&r->xp);
    e->nattrs--;
    e->attr_bytes -= sizeof *r;
    embi_free(r, sizeof *r);
}

/* Drops the records that neither this resolve pass nor the last one used. Run when their number has doubled since the last
 * sweep, so a drag that sets a new style attribute on every move keeps a bounded number, at O(1) a record. A record the
 * running cascade gathered was used in this pass, so no candidate points into a dropped one. */
static void attr_sweep(embi_style_engine *e)
{
    embi_attrrec *r = e->attr_list;
    while (r != nullptr) {
        embi_attrrec *next = r->next;
        if (r->pass + 1u < e->pass_no) {
            attr_free(e, r);
        }
        r = next;
    }
    e->attr_sweep = e->nattrs * 2u > EMBI_STYLE_ATTR_SWEEP_MIN ? e->nattrs * 2u : EMBI_STYLE_ATTR_SWEEP_MIN;
}

void embi_style_attrs_free(embi_style_engine *e)
{
    while (e->attr_list != nullptr) {
        attr_free(e, e->attr_list);
    }
    embi_hashmap_free(&e->attrs);
}

/* A new record for the style attribute text: the text, its tokens, its declarations and their values in a block of its
 * own, which groups that take its values pin. */
static embi_attrrec *attr_parse(embi_style_engine *e, embi_str text, uint64_t key)
{
    embi_attrrec *r = embi_calloc(1, sizeof *r);
    r->key = key;
    r->b = embi_style_vblock_open_var(e, 1024u > text.len * 16u ? 1024u : (size_t)text.len * 16u);
    embi_arena *a = embi_style_vblock_arena(r->b);
    embi_str kept = embi_style_copy_str(a, text);
    embi_css_slice cvs = embi_css_parse_cvs(a, kept);
    embi_css_items items = embi_css_consume_declarations(a, cvs);
    embi_css_decl *ds = embi_arena_alloc(a, sizeof(embi_css_decl) * (items.n + 1), 8);
    uint32_t k = 0;
    for (uint32_t i = 0; i < items.n; i++) {
        const embi_css_item *it = &items.p[i];
        if (it->kind != EMBI_CSS_ITEM_DECL) {
            continue;
        }
        ds[k].name = embi_atom_intern(it->name.ptr, it->name.len);
        ds[k].important = it->important;
        ds[k].value = it->prelude;
        ds[k].prop = 0;
        ds[k].order = it->start;
        k++;
    }
    uint32_t cnt = 0;
    r->r.d = embi_style_preparse_attr(e, r, ds, k, &cnt);
    r->r.n = cnt;
    r->r.text = kept;
    embi_style_vblock_seal(e, r->b);
    r->next = e->attr_list;
    if (r->next != nullptr) {
        r->next->prev = r;
    }
    e->attr_list = r;
    e->nattrs++;
    e->attr_bytes += sizeof *r;
    return r;
}

/* The declarations of a style attribute value: a record kept by its text (e->attrs), which the next sweep drops when neither
 * this resolve pass nor the last one used it. */
static const embi_pdecl *attr_decls(embi_style_engine *e, const embi_dstr *value, uint32_t *n_out)
{
    size_t cap = 0;
    char *buf = nullptr;
    embi_str text = embi_style_attr_utf8(value, &cap, &buf);
    uint64_t key = embi_hash_bytes(text.ptr, text.len, 0x5374u);
    uint64_t found = 0;
    embi_attrrec *rec = nullptr;
    if (embi_hashmap_get(&e->attrs, key, &found) &&
        ((const embi_attrrec *)(uintptr_t)found)->r.text.len == text.len &&
        memcmp(((const embi_attrrec *)(uintptr_t)found)->r.text.ptr, text.ptr, text.len) == 0) {
        rec = (embi_attrrec *)(uintptr_t)found;
    } else {
        if (e->nattrs >= e->attr_sweep) {
            attr_sweep(e);
        }
        rec = attr_parse(e, text, key);
        if (found == 0) {
            embi_hashmap_put(&e->attrs, key, (uint64_t)(uintptr_t)rec);
        }
    }
    rec->pass = e->pass_no;
    embi_free(buf, cap);
    *n_out = rec->r.n;
    return rec->r.d;
}

static bool decls_custom_only(const embi_pdecl *decls, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) {
        if ((decls[i].flags & EMBI_PD_CUSTOM) == 0) {
            return false;
        }
    }
    return n > 0;
}

bool embi_style_attr_custom_only(embi_style_engine *e, const embi_dstr *value)
{
    if (value->len == 0) {
        return false;
    }
    uint32_t n = 0;
    const embi_pdecl *decls = attr_decls(e, value, &n);
    return decls_custom_only(decls, n);
}

void embi_style_gather_attr(embi_style_engine *e, embi_sctx *sc, embi_element *el)
{
    sc->attr_custom = false;
    const embi_attr *attr = embi_el_get_attribute(el, EMBI_STR("style"));
    if (attr == nullptr || attr->value.len == 0) {
        return;
    }
    uint32_t n = 0;
    const embi_pdecl *decls = attr_decls(e, &attr->value, &n);
    sc->attr_custom = decls_custom_only(decls, n);
    /* Author origin, unlayered, above every author rule by specificity. */
    embi_sel_spec spec = {UINT32_MAX, UINT32_MAX, UINT32_MAX};
    embi_style_push_decls(sc, decls, n, EMBI_ORIGIN_AUTHOR, EMBI_LAYER_UNLAYERED, spec,
                          UINT64_MAX - 0x100000u, true);
}

/* ------------------------------------------------------------------ custom properties */

static const embi_sreg *find_reg(const embi_sctx *sc, embi_atom name)
{
    const embi_sreg *found = nullptr;
    for (uint32_t s = 0; s < sc->nsets; s++) {
        const embi_sset *set = sc->sets[s];
        for (uint32_t i = 0; i < set->nregs; i++) {
            if (set->regs[i].name == name) {
                found = &set->regs[i];
            }
        }
    }
    return found;
}

typedef enum custom_result {
    CUST_VALUE,
    CUST_INITIAL,
    CUST_INHERIT,
    CUST_INVALID,
} custom_result;

static embi_css_slice trim_slice(embi_css_slice s)
{
    uint32_t a = 0;
    uint32_t b = s.n;
    while (a < b && s.p[a].tok.type == EMBI_CSS_WS) {
        a++;
    }
    while (b > a && s.p[b - 1].tok.type == EMBI_CSS_WS) {
        b--;
    }
    return embi_css_slice_make(s.p + a, b - a);
}

static custom_result custom_value(embi_sctx *sc, const embi_pdecl *d, const embi_sreg *reg,
                                  embi_css_slice *out)
{
    embi_css_slice raw = trim_slice(d->raw);
    if (raw.n == 1 && raw.p[0].tok.type == EMBI_CSS_IDENT) {
        embi_str kw = raw.p[0].tok.value;
        if (embi_str_ieq(kw, EMBI_STR("initial"))) {
            return CUST_INITIAL;
        }
        if (embi_str_ieq(kw, EMBI_STR("inherit"))) {
            return CUST_INHERIT;
        }
        if (embi_str_ieq(kw, EMBI_STR("unset"))) {
            return (reg == nullptr || reg->inherits) ? CUST_INHERIT : CUST_INITIAL;
        }
    }
    embi_str name = embi_atom_str(d->name);
    embi_var_env venv = {.user = sc, .lookup = embi_style_var_lookup, .max_tokens = 0};
    embi_css_slice sub;
    /* The substitution and the validation are scratch (VARMEM): the map keeps a canonical copy of the tokens. */
    if (!embi_css_substitute_vars(&sc->eng->vscratch, &venv, name, raw, &sub)) {
        return CUST_INVALID;
    }
    if (reg != nullptr) {
        embi_value tmp;
        if (!embi_css_registered_parse(&sc->eng->vscratch, reg->syntax, sub, &tmp)) {
            return CUST_INVALID;
        }
    }
    *out = sub;
    return CUST_VALUE;
}

typedef embi_cust_entry cust_tmp; /* name and value */

static void cust_upsert(cust_tmp *t, uint32_t *n, embi_atom name, embi_css_slice v)
{
    for (uint32_t i = 0; i < *n; i++) {
        if (t[i].name == name) {
            t[i].val = v;
            return;
        }
    }
    t[*n].name = name;
    t[*n].val = v;
    (*n)++;
}

static void cust_remove(cust_tmp *t, uint32_t *n, embi_atom name)
{
    for (uint32_t i = 0; i < *n; i++) {
        if (t[i].name == name) {
            t[i] = t[*n - 1];
            (*n)--;
            return;
        }
    }
}

static bool cust_has(const cust_tmp *t, uint32_t n, embi_atom name)
{
    for (uint32_t i = 0; i < n; i++) {
        if (t[i].name == name) {
            return true;
        }
    }
    return false;
}

static int cust_cmp(const void *a, const void *b)
{
    const cust_tmp *x = a;
    const cust_tmp *y = b;
    return x->name < y->name ? -1 : x->name > y->name ? 1 : 0;
}

/* Computes the element's custom properties into sc->ccustom. Registered properties (@property)
 * validate their values and fall back to the initial value when they do not inherit. */
static void build_custom(embi_sctx *sc)
{
    embi_style_engine *e = sc->eng;
    sc->ncw = 0;
    sc->custom_ready = false;
    for (uint32_t i = 0; i < sc->ncands; i++) {
        const embi_pdecl *d = sc->cands[i].d;
        if ((d->flags & EMBI_PD_CUSTOM) == 0) {
            continue;
        }
        uint32_t k = 0;
        while (k < sc->ncw && sc->cw[k].name != d->name) {
            k++;
        }
        if (k == sc->ncw) {
            if (sc->ncw == sc->capcw) {
                uint32_t cap = sc->capcw == 0 ? 8u : sc->capcw * 2u;
                sc->cw = embi_realloc(sc->cw, sizeof(embi_cust_win) * sc->capcw,
                                      sizeof(embi_cust_win) * cap);
                sc->capcw = cap;
            }
            sc->cw[sc->ncw].name = d->name;
            sc->ncw++;
        }
        sc->cw[k].d = d; /* the last declaration in cascade order wins */
        sc->cw[k].order = i;
    }

    bool non_inherit_regs = false;
    for (uint32_t s = 0; s < sc->nsets; s++) {
        for (uint32_t i = 0; i < sc->sets[s]->nregs; i++) {
            if (!sc->sets[s]->regs[i].inherits) {
                non_inherit_regs = true;
            }
        }
    }
    sc->custom_passthrough = sc->ncw == 0 && !non_inherit_regs;
    sc->custom_decl = sc->ncw > 0 && !non_inherit_regs;
    if (sc->custom_passthrough) {
        sc->ccustom = sc->pcustom;
        sc->custom_ready = true;
        return;
    }

    embi_arena_pos smark = embi_arena_mark(&e->vscratch);
    uint32_t pn = sc->pcustom != nullptr ? sc->pcustom->n : 0;
    /* (the parent's entries, the declared ones and the registered resets below: every upsert may add one) */
    uint32_t cap = pn + sc->ncw;
    for (uint32_t s = 0; s < sc->nsets; s++) {
        cap += sc->sets[s]->nregs;
    }
    cust_tmp stack[192];
    cust_tmp *tmp = cap <= 192 ? stack : embi_alloc(sizeof(cust_tmp) * cap);
    uint32_t n = 0;
    for (uint32_t i = 0; i < pn; i++) {
        tmp[n].name = sc->pcustom->e[i].name;
        tmp[n].val = sc->pcustom->e[i].val;
        n++;
    }

    for (uint32_t i = 0; i < sc->ncw; i++) {
        const embi_pdecl *d = sc->cw[i].d;
        embi_atom name = sc->cw[i].name;
        const embi_sreg *reg = find_reg(sc, name);
        embi_css_slice val;
        custom_result r = custom_value(sc, d, reg, &val);
        bool inherits = reg == nullptr || reg->inherits;
        switch (r) {
        case CUST_VALUE:
            cust_upsert(tmp, &n, name, val);
            break;
        case CUST_INITIAL:
            if (reg != nullptr && reg->has_initial) {
                cust_upsert(tmp, &n, name, reg->initial);
            } else {
                cust_remove(tmp, &n, name);
            }
            break;
        case CUST_INHERIT:
            if (!inherits) {
                if (reg->has_initial) {
                    cust_upsert(tmp, &n, name, reg->initial);
                } else {
                    cust_remove(tmp, &n, name);
                }
            } else if (!cust_has(tmp, n, name)) {
                cust_remove(tmp, &n, name);
            }
            break;
        case CUST_INVALID:
            if (!inherits) {
                if (reg->has_initial) {
                    cust_upsert(tmp, &n, name, reg->initial);
                } else {
                    cust_remove(tmp, &n, name);
                }
            } else if (!cust_has(tmp, n, name) && reg != nullptr && reg->has_initial) {
                cust_upsert(tmp, &n, name, reg->initial);
            }
            break;
        }
    }

    /* Registered properties that do not inherit are reset to their initial value on every element
     * that does not set them. */
    for (uint32_t s = 0; s < sc->nsets; s++) {
        for (uint32_t i = 0; i < sc->sets[s]->nregs; i++) {
            const embi_sreg *reg = &sc->sets[s]->regs[i];
            if (reg->inherits) {
                continue;
            }
            bool declared = false;
            for (uint32_t k = 0; k < sc->ncw && !declared; k++) {
                declared = sc->cw[k].name == reg->name;
            }
            if (declared) {
                continue;
            }
            if (reg->has_initial) {
                cust_upsert(tmp, &n, reg->name, reg->initial);
            } else {
                cust_remove(tmp, &n, reg->name);
            }
        }
    }

    if (n <= 256) {
        /* (the parent's entries come first and in order, and the element declares a few more: an insertion sort) */
        for (uint32_t i = 1; i < n; i++) {
            if (tmp[i].name < tmp[i - 1].name) {
                const cust_tmp x = tmp[i];
                uint32_t j = i;
                while (j > 0 && tmp[j - 1].name > x.name) {
                    tmp[j] = tmp[j - 1];
                    j--;
                }
                tmp[j] = x;
            }
        }
    } else {
        qsort(tmp, n, sizeof(cust_tmp), cust_cmp);
    }
    /* CF1: the same map as the last restyle when nothing changed. The entries passed on from the parent's map are its own. */
    sc->ccustom = embi_style_custom_intern_ref(e, tmp, n, sc->pcustom);
    if (tmp != stack) {
        embi_free(tmp, sizeof(cust_tmp) * cap);
    }
    embi_arena_reset_to(&e->vscratch, smark); /* the substitutions (custom_value) */
    sc->custom_ready = true;
}

/* ------------------------------------------------------------------ winners */

/* Records each candidate's longhands as winners of their targets. only_wm_dir restricts the pass
 * to writing-mode and direction, which the logical mapping depends on. */
static void stamp_pass(embi_sctx *sc, bool only_wm_dir)
{
    for (uint32_t i = 0; i < sc->ncands; i++) {
        uint16_t ids[EMBI_PROP_COUNT];
        uint32_t n = embi_style_origs(sc->cands[i].d, ids, EMBI_PROP_COUNT);
        for (uint32_t k = 0; k < n; k++) {
            uint16_t o = ids[k];
            uint16_t t;
            if (only_wm_dir) {
                if (o != EMBI_PROP_writing_mode && o != EMBI_PROP_direction) {
                    continue;
                }
                t = o;
            } else {
                t = embi_style_target(sc, o);
            }
            if (sc->win_gen[t] != sc->gen) {
                sc->win_gen[t] = sc->gen;
                sc->targets[sc->ntargets++] = t;
            }
            sc->win[t].cand = (int32_t)i;
            sc->win[t].orig = o;
        }
    }
}

/* EMBI_STYLEF_CUSTOM_PASS: the element's custom map is its parent's as it is, and only the var()s that looked names up
 * (sc->vrefs) read it. (Its other inputs, sc->unsafe ones too, change with a mark of its own, which takes the full
 * restyle.) */
static bool custom_pass(const embi_sctx *sc)
{
    return !sc->is_root && sc->parent != nullptr && sc->custom_passthrough;
}

/* EMBI_STYLEF_CUSTOM_DECL: the element's map is the parent's with its own declarations computed over it. */
static bool custom_decl(const embi_sctx *sc)
{
    return !sc->is_root && sc->parent != nullptr && sc->custom_decl;
}

/* The vrefs a style stores: the names its var()s looked up, and for EMBI_STYLEF_CUSTOM_DECL the names it declares. */
static uint64_t style_vrefs(const embi_sctx *sc)
{
    if ((sc->sflags & EMBI_STYLEF_CUSTOM_PASS) != 0) {
        return sc->vrefs;
    }
    if ((sc->sflags & EMBI_STYLEF_CUSTOM_DECL) == 0) {
        return 0;
    }
    uint64_t v = sc->vrefs;
    for (uint32_t i = 0; i < sc->ncw; i++) {
        v |= embi_style_vbit(sc->cw[i].name);
    }
    return v;
}

/* Builds the element's style from the computed values. Clean groups are shared with the parent
 * (inherited groups) or with the initial style (reset groups). */
embi_style *embi_style_finish_groups(embi_style_engine *e, embi_sctx *sc)
{
    const embi_layout *L = embi_layout_get();
    const embi_style_group *groups[EMBI_STYLE_MAX_GROUPS];
    for (uint32_t g = 0; g < L->ngroups; g++) {
        const embi_style *base = L->inherited[g] && sc->parent != nullptr ? sc->parent : sc->init;
        const embi_style_group *bg = base != nullptr ? base->groups[g] : nullptr;
        uint32_t n = L->n[g];
        bool differs = false;
        if ((sc->dirty & (1ull << g)) != 0 && bg != nullptr && bg->n == n) {
            /* A group whose written values all equal its base is the base group. */
            for (uint32_t s = 0; s < n && !differs; s++) {
                uint16_t p = L->props[g][s];
                differs = sc->ovr_gen[p] == sc->gen && sc->ovr[p] != bg->vals[s];
            }
        }
        if ((sc->dirty & (1ull << g)) != 0 && (differs || bg == nullptr || bg->n != n)) {
            const embi_value *vals[512];
            uint64_t xh = 0;
            if (bg != nullptr && bg->n == n) {
                /* The base group differs from the element only in the slots the cascade set. */
                memcpy(vals, bg->vals, sizeof(void *) * n);
                xh = bg->xh;
                for (uint32_t s = 0; s < n; s++) {
                    uint16_t p = L->props[g][s];
                    if (sc->ovr_gen[p] == sc->gen && sc->ovr[p] != vals[s]) {
                        xh ^= embi_style_slot_mix(s, vals[s]) ^ embi_style_slot_mix(s, sc->ovr[p]);
                        vals[s] = sc->ovr[p];
                    }
                }
            } else {
                for (uint32_t s = 0; s < n; s++) {
                    uint16_t p = L->props[g][s];
                    if (sc->ovr_gen[p] == sc->gen) {
                        vals[s] = sc->ovr[p];
                    } else {
                        vals[s] = L->inherited[g] ? embi_style_parent_value(sc, p)
                                                  : embi_style_initial_value(sc, p);
                    }
                    xh ^= embi_style_slot_mix(s, vals[s]);
                }
            }
            groups[g] = embi_style_group_intern_xh(e, g, vals, xh);
        } else {
            embi_style_group *shared = (embi_style_group *)bg;
            shared->refs++;
            groups[g] = shared;
        }
    }
    /* A style that passes the parent's map on holds none (embi_style_map_of): it is the same object under any parent map. */
    const embi_custom_map *custom = (sc->sflags & EMBI_STYLEF_CUSTOM_PASS) != 0 ? nullptr : sc->ccustom;
    return embi_style_intern_flags(e, groups, custom, sc->sflags, style_vrefs(sc));
}

/* The cascade and computation of one element. The caller gathered the candidates (and the
 * presentational hints and style attribute). Returns the element's style, owned by the caller. */
void embi_style_cascade_custom(embi_style_engine *e, embi_sctx *sc)
{
    (void)e;
    sc->gen++;
    sc->pread = 0;
    sc->dirty = 0;
    sc->ntargets = 0;
    sc->inh_reset = false;
    sc->dark = false;
    sc->wm = EMBI_KW_horizontal_tb;
    sc->dir = EMBI_KW_ltr;
    embi_style_cands_sort(sc);
    build_custom(sc);
}

embi_style *embi_style_cascade_finish(embi_style_engine *e, embi_sctx *sc)
{
    embi_arena_pos vmark = embi_arena_mark(&e->vscratch);
    embi_style_cascade_custom(e, sc);
    /* (the names the values look up, apart from those the custom properties did: embi_style_enter_own_custom) */
    const uint64_t vcustom = sc->vrefs;
    sc->vrefs = 0;

    /* Pass A: writing mode and direction. */
    stamp_pass(sc, true);
    embi_style_compute_target(sc, EMBI_PROP_writing_mode);
    embi_style_compute_target(sc, EMBI_PROP_direction);
    {
        const embi_value *wm = embi_style_elem_value(sc, EMBI_PROP_writing_mode);
        const embi_value *dir = embi_style_elem_value(sc, EMBI_PROP_direction);
        if (wm->kind == EMBI_V_KEYWORD) {
            sc->wm = wm->kw;
        }
        if (dir->kind == EMBI_V_KEYWORD) {
            sc->dir = dir->kw;
        }
    }

    /* Pass B: every longhand, logical ones mapped to their physical property. The last candidate
     * in cascade order wins. */
    stamp_pass(sc, false);

    /* Font size and the used color scheme come before any value that depends on them. */
    embi_style_compute_target(sc, EMBI_PROP_font_size);
    /* The face the font-relative units (ex, cap, ch, ic) are measured in is the one these pick. */
    embi_style_compute_target(sc, EMBI_PROP_font_family);
    embi_style_compute_target(sc, EMBI_PROP_font_weight);
    embi_style_compute_target(sc, EMBI_PROP_font_style);
    embi_style_compute_target(sc, EMBI_PROP_font_stretch);
    embi_style_compute_target(sc, EMBI_PROP_color_scheme);
    sc->dark = embi_style_scheme_dark(sc, embi_style_elem_value(sc, EMBI_PROP_color_scheme));

    for (uint32_t i = 0; i < sc->ntargets; i++) {
        embi_style_compute_target(sc, sc->targets[i]);
    }

    embi_style_fix_display(sc);
    embi_style_fix_widths(sc);
    embi_style_fix_text_align(sc);
    sc->vval = sc->vrefs;
    sc->vrefs |= vcustom;
    sc->sflags = (custom_pass(sc) ? EMBI_STYLEF_CUSTOM_PASS : 0u) | (custom_decl(sc) ? EMBI_STYLEF_CUSTOM_DECL : 0u) |
                 (sc->inh_reset ? EMBI_STYLEF_INHERIT_RESET : 0u);
    embi_style *s = embi_style_finish_groups(e, sc);
    /* VARMEM: the groups pin the blocks of the values they took; the rest go. */
    embi_style_vblock_release_holds(e);
    embi_arena_reset_to(&e->vscratch, vmark);
    return s;
}
