/*
 * Binding runtime (W5a): contexts, wrappers and their lifetime, scopes and the embedder hooks.
 * Conversions and value helpers are in bind_conv.c. See bind.h for the contracts.
 */
#include "bindings/bind.h"
#include "bindings/impl_input.h"
#include "bindings/observers.h"
#include "bindings/gen/types.h"
#include "js/heap.h"
#include "bindings/impl.h"
#include "js/js.h"
#include "js/object.h"
#include "js/ops.h"
#include "js/runtime.h"
#include "layout/layout.h"
#include "style/style.h"

#include <SDL3/SDL_timer.h>
#include <stdatomic.h>
#include <stdint.h>

/* ------------------------------------------------------------------ the context of a realm */

embi_bind_ctx *embi_bind_ctx_of(embi_js_realm *r)
{
    if (!r || !r->global || r->global->klass != &embi_gen_class_Window) {
        return nullptr;
    }
    embi_bind_obj *bo = r->global->internal;
    return bo ? bo->ctx : nullptr;
}

embi_js_realm *embi_bind_realm(const embi_bind_ctx *c)
{
    return c->realm;
}

embi_document *embi_bind_document(const embi_bind_ctx *c)
{
    return c->doc;
}

embi_js_runtime *embi_bind_runtime(const embi_bind_ctx *c)
{
    return c->rt;
}

void embi_bind_set_host(embi_bind_ctx *c, const embi_bind_host *h)
{
    if (h) {
        c->host = *h;
    } else {
        SDL_memset(&c->host, 0, sizeof c->host);
    }
}

void embi_bind_viewport(embi_bind_ctx *c, double *w, double *h, double *dpr)
{
    double vw = 1024, vh = 768, d = 1;
    if (c->host.viewport) {
        c->host.viewport(c->host.user, &vw, &vh, &d);
    }
    if (w) {
        *w = vw;
    }
    if (h) {
        *h = vh;
    }
    if (dpr) {
        *dpr = d;
    }
}

embi_str embi_bind_language(embi_bind_ctx *c)
{
    if (c->host.language) {
        embi_str s = c->host.language(c->host.user);
        if (s.len) {
            return s;
        }
    }
    return EMBI_STR("en-US");
}

embi_str embi_bind_url(embi_bind_ctx *c)
{
    if (c->host.url) {
        embi_str s = c->host.url(c->host.user);
        if (s.len) {
            return s;
        }
    }
    return EMBI_STR("about:blank");
}

double embi_bind_now_ms(embi_bind_ctx *c)
{
    if (c->host.now_ms) {
        return c->host.now_ms(c->host.user);
    }
    return (double)SDL_GetTicksNS() / 1e6;
}

embi_layout_engine *embi_bind_layout(embi_bind_ctx *c)
{
    if (c->host.sync_sheets != nullptr) {
        c->host.sync_sheets(c->host.user);
    }
    return c->host.layout;
}

embi_style_engine *embi_bind_style(embi_bind_ctx *c)
{
    if (c->host.sync_sheets != nullptr) {
        c->host.sync_sheets(c->host.user);
    }
    return c->host.style;
}

void embi_bind_log(embi_bind_ctx *c, int level, embi_str text)
{
    if (c->host.log) {
        c->host.log(c->host.user, level, text);
    }
    char *z = embi_alloc((size_t)text.len + 1);
    if (text.len) {
        SDL_memcpy(z, text.ptr, text.len);
    }
    z[text.len] = '\0';
    switch (level) {
    case EMBI_BIND_LOG_WARN:
        embi_log_warn("%s", z);
        break;
    case EMBI_BIND_LOG_ERROR:
        embi_log_error("%s", z);
        break;
    case EMBI_BIND_LOG_DEBUG:
        embi_log_debug("%s", z);
        break;
    default:
        embi_log_info("%s", z);
        break;
    }
    embi_free(z, (size_t)text.len + 1);
}

/* ------------------------------------------------------------------ scratch memory */

char *embi_bind_alloc(embi_bind_ctx *c, size_t n)
{
    return embi_arena_alloc(&c->arena, n ? n : 1, 8);
}

embi_js_value embi_bind_pin(embi_bind_ctx *c, embi_js_value v)
{
    if (c->npins == c->cap_pins) {
        uint32_t cap = c->cap_pins ? c->cap_pins * 2 : 8;
        embi_js_value *p = embi_realloc(c->pins, c->cap_pins * sizeof *p, cap * sizeof *p);
        c->pins = p;
        c->cap_pins = cap;
    }
    c->pins[c->npins++] = v;
    return v;
}

embi_bind_scope embi_bind_enter(embi_bind_ctx *c)
{
    embi_bind_scope sc;
    sc.c = c;
    /* A scope the embedder opens (no script of this realm is running): what it stores before it calls into the engine
     * (an event's payload, a callback's arguments) must reach this runtime's write barrier, not that of the document
     * whose script ran last on the thread. Inside a script the runtime is entered and the target is right already. */
    if (c->rt->nest == 0) {
        embi_js_wb_activate(c->rt);
    }
    sc.arena = embi_arena_mark(&c->arena);
    sc.pins = c->npins;
    sc.prev_site = c->site;
    sc.early = EMBI_JS_UNDEFINED;
    return sc;
}

embi_js_value embi_bind_leave(embi_bind_scope sc, embi_js_value v)
{
    if (sc.c) {
        embi_arena_reset_to(&sc.c->arena, sc.arena);
        sc.c->npins = sc.pins;
        sc.c->site = sc.prev_site;
    }
    return v;
}

embi_js_value embi_bind_end(const embi_bind_scope *sc, embi_js_value v)
{
    if (sc->c) {
        embi_arena_reset_to(&sc->c->arena, sc->arena);
        sc->c->npins = sc->pins;
        sc->c->site = sc->prev_site;
    }
    return v;
}

embi_js_value embi_bind_num(double v)
{
    return embi_js_number(v);
}

embi_bind_ctx *embi_bind_begin(embi_js_realm *r, embi_js_value this_v, const embi_bind_member *m,
                               unsigned how, embi_bind_scope *sc, embi_bind_obj **bo)
{
    embi_bind_ctx *c = embi_bind_ctx_of(r);
    if (!c) {
        sc->c = nullptr;
        sc->early = embi_js_throw_type_error(r->rt, "Illegal invocation");
        return nullptr;
    }
    *sc = embi_bind_enter(c);
    c->site = m;
    unsigned self = how & 7u;
    if (self == EMBI_SELF_NONE) {
        return c;
    }
    if ((how & EMBI_SELF_GLOBAL) && embi_js_is_nullish(this_v)) {
        this_v = embi_js_from_object(r->global);
    }
    embi_bind_obj *o = nullptr;
    if (!embi_bind_this(c, this_v, m->iface, &o)) {
        sc->early = embi_bind_end(sc, EMBI_JS_EXCEPTION);
        return nullptr;
    }
    *bo = o;
    if (self == EMBI_SELF_OBJ ? embi_bind_stale(o) : o->ptr == nullptr) {
        sc->early = embi_bind_end(sc, EMBI_JS_UNDEFINED);
        return nullptr;
    }
    return c;
}

embi_js_value embi_bind_ctor_needs_new(embi_js_realm *r, const embi_bind_member *site)
{
    return embi_js_throw_type_error(r->rt,
                                    "Failed to construct '%s': Please use the 'new' operator, this DOM object constructor cannot be called as a function.",
                                    embi_bind_names[site->iface]);
}

embi_js_value embi_bind_illegal_ctor(embi_js_realm *r, embi_js_value this_v, int argc,
                                     const embi_js_value *argv, int magic, embi_js_value new_target)
{
    (void)this_v;
    (void)argc;
    (void)argv;
    (void)magic;
    (void)new_target;
    return embi_js_throw_type_error(r->rt, "Illegal constructor");
}

void embi_bind_install_members(embi_bind_ctx *c, embi_js_object *proto, embi_js_object *ctor,
                               const embi_bind_member *rows, size_t n)
{
    embi_js_realm *r = c->realm;
    embi_js_runtime *rt = c->rt;
    for (size_t i = 0; i < n; i++) {
        const embi_bind_member *m = &rows[i];
        bool unforge = (m->flags & EMBI_MF_UNFORGEABLE) != 0;
        switch (m->kind) {
        case EMBI_MEMBER_OP:
        case EMBI_MEMBER_SOP: {
            embi_js_object *f = embi_js_native_function_new_data(r, m->name, m->len, m->fn, 0, (void *)m);
            uint8_t attrs = EMBI_JS_ATTR_ENUMERABLE;
            if (!unforge) {
                attrs |= EMBI_JS_ATTR_WRITABLE | EMBI_JS_ATTR_CONFIGURABLE;
            }
            embi_js_define_raw(rt, m->kind == EMBI_MEMBER_SOP ? ctor : proto, embi_js_key_c(rt, m->name),
                               embi_js_from_object(f), attrs);
            break;
        }
        case EMBI_MEMBER_ATTR:
            embi_js_define_getset_data(r, proto, m->name, m->fn, m->set, 0,
                                       unforge ? EMBI_JS_ATTR_ENUMERABLE
                                               : (EMBI_JS_ATTR_ENUMERABLE | EMBI_JS_ATTR_CONFIGURABLE),
                                       (void *)m);
            break;
        case EMBI_MEMBER_CONST:
            embi_js_define_raw(rt, proto, embi_js_key_c(rt, m->name), embi_js_number(m->num), EMBI_JS_ATTR_ENUMERABLE);
            embi_js_define_raw(rt, ctor, embi_js_key_c(rt, m->name), embi_js_number(m->num), EMBI_JS_ATTR_ENUMERABLE);
            break;
        case EMBI_MEMBER_ITER:
            embi_bind_install_iterable(c, proto, m->data);
            break;
        case EMBI_MEMBER_ARRAY_ITER:
            embi_bind_install_array_iterable(c, proto, (m->flags & EMBI_MF_SYMBOL_ONLY) != 0);
            break;
        default: /* EMBI_MEMBER_CSSPROPS */
            for (int k = 0; k < embi_css_prop_count; k++) {
                embi_bind_define_css_prop(c, proto, embi_css_prop_names[k], embi_css_prop_camel[k], k, m->fn, m->set);
            }
            break;
        }
    }
}

embi_js_object *embi_bind_install_iface(embi_bind_ctx *c, int id)
{
    if (!embi_js_is_empty(c->protos[id])) {
        return embi_js_as_object(c->protos[id]);
    }
    const embi_bind_iface *d = embi_bind_ifaces[id];
    embi_js_realm *r = c->realm;
    embi_js_runtime *rt = c->rt;
    const char *name = embi_bind_names[id];
    uint16_t parent_id = embi_bind_parent[id];
    embi_js_value parent;
    if (parent_id != EMBI_IF_NONE) {
        parent = embi_js_from_object(embi_bind_install_iface(c, parent_id));
    } else if (d->flags & EMBI_IFACE_ERROR) {
        parent = rt->protos[EMBI_JS_PROTO_ERROR];
    } else {
        parent = rt->protos[EMBI_JS_PROTO_OBJECT];
    }
    embi_js_value parent_iface = parent_id != EMBI_IF_NONE ? parent : EMBI_JS_UNDEFINED;
    if (d->flags & EMBI_IFACE_GLOBAL) {
        /* Window.prototype -> WindowProperties -> EventTarget.prototype */
        parent = embi_js_from_object(embi_js_object_new(rt, parent));
    }
    embi_js_object *proto = embi_js_object_new(rt, parent);
    c->protos[id] = embi_js_from_object(proto);
    embi_js_object *ctor_obj =
        embi_js_native_constructor_new(r, name, d->ctor_len, d->ctor ? d->ctor : embi_bind_illegal_ctor, 0);
    embi_js_define_raw(rt, ctor_obj, embi_js_key_c(rt, "prototype"), embi_js_from_object(proto), 0);
    embi_js_define_raw(rt, proto, embi_js_key_c(rt, "constructor"), embi_js_from_object(ctor_obj),
                       EMBI_JS_ATTR_WRITABLE | EMBI_JS_ATTR_CONFIGURABLE);
    embi_bind_install_members(c, proto, ctor_obj, d->members, d->nmembers);
    embi_bind_finish_iface(c, proto, ctor_obj, name, parent_iface);
    if (!embi_bind_testing[id]) {
        embi_js_define_raw(rt, r->global, embi_js_key_c(rt, name), embi_js_from_object(ctor_obj),
                           EMBI_JS_ATTR_WRITABLE | EMBI_JS_ATTR_CONFIGURABLE);
    }
    return proto;
}

embi_js_object *embi_bind_install_ns(embi_bind_ctx *c, int k)
{
    embi_js_runtime *rt = c->rt;
    const embi_bind_iface *d = embi_bind_nsdescs[k];
    /* WebIDL namespace object: its [[Prototype]] is an empty object whose [[Prototype]] is %Object.prototype% (as in the
     * console namespace tests of WPT). */
    embi_js_object *ns = embi_js_object_new(rt, embi_js_from_object(embi_js_object_new_plain(rt)));
    embi_bind_install_members(c, ns, nullptr, d->members, d->nmembers);
    return ns;
}

/* ------------------------------------------------------------------ wrappers */

static embi_bind_obj *bo_new(embi_bind_ctx *c, uint16_t iface, void *ptr)
{
    embi_bind_obj *bo = embi_calloc(1, sizeof *bo);
    bo->ctx = c;
    bo->iface = iface;
    bo->ptr = ptr;
    bo->widx = UINT32_MAX;
    return bo;
}

static embi_js_value wrap_done(embi_bind_ctx *c, embi_bind_obj *bo)
{
    embi_js_object *o = bo->obj;
    EMBI_JS_WB_STRUCT(o);
    if (embi_bind_ifaces[bo->iface] && embi_bind_ifaces[bo->iface]->nunforge) {
        embi_bind_install_members(c, o, nullptr, embi_bind_ifaces[bo->iface]->unforge,
                                  embi_bind_ifaces[bo->iface]->nunforge);
    }
    return embi_js_from_object(o);
}

static embi_js_value wrap_obj(embi_bind_ctx *c, embi_bind_obj *bo)
{
    embi_js_object *o =
        embi_js_object_new_class(c->rt, c->protos[bo->iface], embi_bind_classes[bo->iface]);
    o->internal = bo;
    bo->obj = o;
    return wrap_done(c, bo);
}

/* Node wrappers and views come and go in numbers (a list rebuilt on each frame makes its rows' wrappers and their
 * style and classList views, and drops the last frame's): their record lives in their object's cell, after the object
 * (in_cell), so making one allocates nothing more and its death frees nothing. Only the wrapper refers to such a record
 * once it is dead: the record goes when its cell is swept, after the finalizer. Records that other C structures keep
 * (events, ports, the global's) stay separate. */
/* 96 bytes: with the 96 of the object, the cell is one of the 192-byte class */
static_assert(sizeof(void *) != 8 || sizeof(embi_bind_obj) == 96,
              "the record grew: check the cell size of node wrappers");

static embi_bind_obj *bo_new_in_cell(embi_bind_ctx *c, uint16_t iface, void *ptr)
{
    embi_js_object *o = embi_js_object_new_class_inline(c->rt, c->protos[iface], embi_bind_classes[iface],
                                                        sizeof(embi_bind_obj));
    embi_bind_obj *bo = o->internal;
    bo->obj = o;
    bo->ctx = c;
    bo->iface = iface;
    bo->ptr = ptr;
    bo->widx = UINT32_MAX;
    bo->lidx = 0;
    bo->in_cell = true;
    return bo;
}

embi_js_value embi_bind_obj_value(const embi_bind_obj *bo)
{
    return embi_js_from_object(bo->obj);
}

/* Interfaces of recent element names: entry (ns, local) holds local << 24 | ns << 16 | iface, in the slot of the low
 * bits of local. embi_bind_iface_for_tag reads the name's text under the atom table's lock; a page that makes the same
 * few kinds of element again and again finds them here. One atomic word per entry, so threads that wrap nodes at the
 * same time see either a whole entry or another one. The entries are keyed by atom id, so they are dropped when the
 * atom table's generation moves (embi_atom_shutdown, which runs while no other thread uses atoms). */
#define TAG_IFACE_SLOTS 256u
static _Atomic uint64_t g_tag_iface[TAG_IFACE_SLOTS];
static _Atomic uint64_t g_tag_iface_misses;
static _Atomic uint32_t g_tag_iface_gen;

uint16_t embi_bind_iface_for_tag_cached(uint8_t ns, embi_atom local)
{
    const uint32_t gen = embi_atom_generation();
    if (atomic_load_explicit(&g_tag_iface_gen, memory_order_relaxed) != gen) {
        for (uint32_t i = 0; i < TAG_IFACE_SLOTS; i++) {
            atomic_store_explicit(&g_tag_iface[i], 0u, memory_order_relaxed);
        }
        atomic_store_explicit(&g_tag_iface_gen, gen, memory_order_relaxed);
    }
    _Atomic uint64_t *slot = &g_tag_iface[local % TAG_IFACE_SLOTS];
    const uint64_t key = (uint64_t)local << 24 | (uint64_t)ns << 16;
    const uint64_t e = atomic_load_explicit(slot, memory_order_relaxed);
    if (e != 0 && (e & ~(uint64_t)0xffffu) == key) {
        return (uint16_t)e;
    }
    atomic_fetch_add_explicit(&g_tag_iface_misses, 1u, memory_order_relaxed);
    const uint16_t iface = embi_bind_iface_for_tag(ns, local);
    atomic_store_explicit(slot, key | iface, memory_order_relaxed);
    return iface;
}

uint64_t embi_bind_tag_iface_misses(void)
{
    return atomic_load_explicit(&g_tag_iface_misses, memory_order_relaxed);
}

/* The most derived interface of a node. */
static uint16_t iface_of_node(const embi_node *n)
{
    switch (n->type) {
    case EMBI_NODE_ELEMENT:
        return embi_bind_iface_for_tag_cached((uint8_t)n->extra, n->name);
    case EMBI_NODE_ATTR:
        return EMBI_IF_Attr;
    case EMBI_NODE_TEXT:
        return (n->flags & EMBI_NF_CDATA) ? EMBI_IF_CDATASection : EMBI_IF_Text;
    case EMBI_NODE_COMMENT:
        return EMBI_IF_Comment;
    case EMBI_NODE_PI:
        return EMBI_IF_ProcessingInstruction;
    case EMBI_NODE_DOCUMENT:
        return ((const embi_document *)n)->xml_class ? EMBI_IF_XMLDocument : EMBI_IF_Document;
    case EMBI_NODE_DOCTYPE:
        return EMBI_IF_DocumentType;
    case EMBI_NODE_FRAGMENT:
        return EMBI_IF_DocumentFragment;
    default:
        return EMBI_IF_Node;
    }
}

static void list_wrapped(embi_bind_ctx *c, embi_bind_obj *bo)
{
    if (c->nwrapped == c->cap_wrapped) {
        uint32_t cap = c->cap_wrapped ? c->cap_wrapped * 2 : 64;
        embi_bind_obj **p = embi_realloc(c->wrapped, c->cap_wrapped * sizeof *p, cap * sizeof *p);
        c->wrapped = p;
        c->cap_wrapped = cap;
    }
    bo->widx = c->nwrapped;
    c->wrapped[c->nwrapped++] = bo;
}

/* bo->lidx: 0, or the place of the record in ctx->rcon, ctx->sdet (LIDX_S) or ctx->sclean (LIDX_S | LIDX_CLEAN): its
 * index plus one, with the list's bits. */
#define LIDX_S 0x80000000u
#define LIDX_CLEAN 0x40000000u
#define LIDX_INDEX 0x3fffffffu

/* The lists, by their bits: unsigned constants, since an enum is an int on the MSVC ABI (whatever its values), which
 * -Wsign-compare rejects next to the uint32_t lidx. */
#define RL_RCON 0u
#define RL_SDET LIDX_S
#define RL_SCLEAN (LIDX_S | LIDX_CLEAN)

static void rl_push(embi_bind_reclist *l, embi_bind_obj *bo)
{
    if (l->len == l->cap) {
        uint32_t cap = l->cap ? l->cap * 2 : 64;
        l->data = embi_realloc(l->data, l->cap * sizeof *l->data, cap * sizeof *l->data);
        l->cap = cap;
    }
    l->data[l->len++] = bo;
}

static void rl_free(embi_bind_reclist *l)
{
    embi_free(l->data, l->cap * sizeof *l->data);
    *l = (embi_bind_reclist){0};
}

static embi_bind_reclist *rl_list(embi_bind_ctx *c, uint32_t bits)
{
    return bits == RL_SCLEAN ? &c->sclean : bits == RL_SDET ? &c->sdet : &c->rcon;
}

static void rl_add(embi_bind_ctx *c, embi_bind_obj *bo, uint32_t which)
{
    embi_bind_reclist *l = rl_list(c, which);
    rl_push(l, bo);
    bo->lidx = l->len | which;
}

/* Takes the record out of its list: the last entry fills its place. */
static void rl_drop(embi_bind_ctx *c, embi_bind_obj *bo)
{
    embi_bind_reclist *l = rl_list(c, bo->lidx & ~LIDX_INDEX);
    const uint32_t i = (bo->lidx & LIDX_INDEX) - 1u;
    embi_bind_obj *last = l->data[--l->len];
    l->data[i] = last;
    last->lidx = (last->lidx & ~LIDX_INDEX) | (i + 1u);
    bo->lidx = 0;
}

static void rl_clear(embi_bind_reclist *l)
{
    for (uint32_t i = 0; i < l->len; i++) {
        l->data[i]->lidx = 0;
    }
    l->len = 0;
}

static bool gc_rooted(const embi_node *n);
static void clean_touch(embi_bind_ctx *c, embi_node *n);
static void cset_clear(embi_bind_ctx *c);
static void clean_move(embi_bind_ctx *c, embi_node *r, uint32_t from, uint32_t to);

/* Removes the record from the list, keeping the records of the last collection's survivors before young_from: a hole
 * among them is filled with the last of them, and its place with the last record. */
static void unlist_wrapped(embi_bind_ctx *c, embi_bind_obj *bo)
{
    if (bo->lidx != 0) {
        rl_drop(c, bo);
    }
    uint32_t hole = bo->widx;
    if (hole == UINT32_MAX) {
        return;
    }
    uint32_t last = --c->nwrapped;
    if (hole < c->young_from) {
        uint32_t lo = --c->young_from;
        if (hole != lo) {
            embi_bind_obj *m = c->wrapped[lo];
            c->wrapped[hole] = m;
            m->widx = hole;
        }
        hole = lo;
    }
    if (hole != last) {
        embi_bind_obj *l = c->wrapped[last];
        c->wrapped[hole] = l;
        l->widx = hole;
    }
    bo->widx = UINT32_MAX;
}

static embi_node *life_root(embi_node *n);

/* Unlinks, in the tree of the node (template contents included), every wrapper that a collection found dead and whose
 * finalizer has not run yet (its page waits for the lazy sweep). The finalizers then leave the nodes alone: the tree is
 * not freed under the wrapper made for it now, and that wrapper owns it from here on. */
static void unlink_dead_wrappers(embi_js_runtime *rt, embi_node *r)
{
    for (embi_node *x = r; x; x = embi_next_in_tree(r, x)) {
        embi_bind_obj *w = x->wrapper;
        if (w && embi_js_cell_dead(rt, &w->obj->hdr)) {
            x->wrapper = nullptr;
            w->ptr = nullptr;
            if (w->ctx) {
                unlist_wrapped(w->ctx, w);
            }
        }
        if (x->type == EMBI_NODE_ELEMENT) {
            embi_element *el = (embi_element *)x;
            if (el->attrs && el->attrs->content) {
                unlink_dead_wrappers(rt, el->attrs->content);
            }
        }
    }
}

embi_js_value embi_bind_node_value(embi_bind_ctx *c, embi_node *n)
{
    if (!n) {
        return EMBI_JS_NULL;
    }
    if (n->wrapper) {
        embi_bind_obj *w = n->wrapper;
        if (!embi_js_cell_dead(c->rt, &w->obj->hdr)) {
            return embi_js_from_object(w->obj);
        }
        /* The wrapper died in the last collection (no script can reach it) and waits for the sweep: the node gets a new
         * one, and its tree stops being freed with the old ones. */
        unlink_dead_wrappers(c->rt, life_root(n));
        c->dead_relinks++;
    }
    embi_bind_obj *bo = bo_new_in_cell(c, iface_of_node(n), n);
    bo->is_node = true;
    embi_js_value v = wrap_done(c, bo);
    n->wrapper = bo;
    list_wrapped(c, bo);
    if (gc_rooted(n)) {
        rl_add(c, bo, RL_RCON);
    } else if (c->clen != 0) {
        clean_touch(c, n); /* a young wrapper in its tree */
    }
    return v;
}

embi_js_value embi_bind_other_value(embi_bind_ctx *c, uint16_t iface, void *ptr, void *owned,
                                    uint32_t owned_size)
{
    embi_bind_obj *bo = bo_new(c, iface, ptr);
    bo->owned = owned;
    bo->owned_size = owned_size;
    return wrap_obj(c, bo);
}

embi_js_value embi_bind_view_new(embi_bind_ctx *c, uint16_t iface, embi_bind_obj *owner,
                                 uint32_t aux, void *owned, uint32_t owned_size)
{
    embi_bind_obj *bo = bo_new_in_cell(c, iface, owner);
    bo->owner = owner;
    bo->aux = aux;
    bo->owned = owned;
    bo->owned_size = owned_size;
    return wrap_done(c, bo);
}

embi_bind_obj *embi_bind_obj_of(embi_js_value v)
{
    if (!embi_js_is_object(v)) {
        return nullptr;
    }
    embi_js_object *o = embi_js_as_object(v);
    if (o->klass->trace != embi_bind_trace) {
        return nullptr;
    }
    return o->internal;
}

/* True when interface want is have or one of its ancestors. */
bool embi_bind_iface_is(uint16_t have, int want)
{
    for (uint16_t i = have; i != EMBI_IF_NONE && i < EMBI_IF_COUNT; i = embi_bind_parent[i]) {
        if (i == want) {
            return true;
        }
    }
    return false;
}

bool embi_bind_this(embi_bind_ctx *c, embi_js_value this_v, int iface, embi_bind_obj **out)
{
    embi_bind_obj *bo = embi_bind_obj_of(this_v);
    if (!bo || !embi_bind_iface_is(bo->iface, iface)) {
        embi_js_throw_type_error(c->rt, "Illegal invocation");
        return false;
    }
    *out = bo;
    return true;
}

embi_js_value *embi_bind_same(embi_bind_obj *bo, uint32_t slot)
{
    if (slot >= bo->nsame) {
        /* Room for a few more: an element wrapper often gets its style, classList and dataset one after another. */
        uint32_t n = (slot + 4u) & ~3u;
        embi_js_value *p = embi_calloc(n, sizeof *p);
        for (uint32_t i = 0; i < bo->nsame; i++) {
            p[i] = bo->same[i];
        }
        if (bo->same) {
            embi_free(bo->same, bo->nsame * sizeof *p);
        }
        bo->same = p;
        bo->nsame = n;
    }
    return &bo->same[slot];
}

void embi_bind_set_ref(embi_bind_obj *bo, embi_js_value v)
{
    bo->ref = v;
    EMBI_JS_WB_STRUCT(bo->obj);
}

void embi_bind_set_listeners(embi_bind_obj *bo, embi_js_value v)
{
    bo->listeners = v;
    EMBI_JS_WB_STRUCT(bo->obj);
}

/* ------------------------------------------------------------------ GC: roots, trace, finalize */

/* The node that decides how long a tree lives: the root of n's tree, following a template
 * contents fragment to its template element (the template owns its contents). */
static embi_node *life_root(embi_node *n)
{
    for (;;) {
        embi_node *r = n;
        while (r->parent) {
            r = r->parent;
        }
        if (r->type == EMBI_NODE_FRAGMENT && ((embi_fragment *)r)->host) {
            n = ((embi_fragment *)r)->host;
            continue;
        }
        return r;
    }
}

static bool node_rooted(const embi_node *n)
{
    return (n->flags & EMBI_NF_CONNECTED) || n->type == EMBI_NODE_DOCUMENT;
}

/* True for a node whose lifetime is not tied to the page document: a connected node of the page document lives as long
 * as the document, but the nodes of a script-made document live only while the document is reachable. */
static bool gc_rooted(const embi_node *n)
{
    return node_rooted(n) && !n->doc->script_made;
}

/* The root of the tree whose wrappers live and die together (the ephemeron rule, tree_mark): life_root(n), except
 * that the template contents of a template whose tree is gc-rooted make a tree of their own. The rule keeps a detached
 * tree from being freed under a live wrapper; contents owned by such a template are not freed with wrappers, and each
 * template's contents stay a small tree to walk (root_young_wrapped), not the document. */
static embi_node *group_root(embi_node *n)
{
    embi_node *r = n;
    while (r->parent) {
        r = r->parent;
    }
    if (r->type == EMBI_NODE_FRAGMENT && ((embi_fragment *)r)->host) {
        embi_node *g = group_root(((embi_fragment *)r)->host);
        return gc_rooted(g) ? r : g;
    }
    return r;
}

/* The script-made document that holds the memory of n (the node document, or for template contents the document of the
 * template), or nullptr. */
static embi_document *owner_xdoc(embi_node *n)
{
    embi_document *d = n->doc;
    if (d->script_made) {
        return d;
    }
    if (d->inert) {
        embi_document *r = life_root(n)->doc;
        if (r && r->script_made) {
            return r;
        }
    }
    return nullptr;
}

struct embi_bind_group_ent {
    embi_node *root;
    embi_bind_obj *bo;
};
typedef struct embi_bind_group_ent group_ent;

/* Puts the entries of each root next to each other: tree_mark and root_young_wrapped take a tree as a run of entries.
 * The runs keep the order in which their roots first come, and each run the order of its entries (a sort by root would
 * give the same runs in another order). Linear: a table maps each root to its run, a count gives each run its place,
 * and the entries move there. The tables stay on the context for the next collection. */
static void group_runs(embi_bind_ctx *c)
{
    const uint32_t n = c->ngroups;
    if (n < 2) {
        return;
    }
    uint32_t slots = 64;
    while (slots < 2u * n) {
        slots *= 2u;
    }
    /* keys[slots] | run of slot[slots] | run of entry[n] | start of run[n + 1] | moved entries[n] */
    const size_t need = (size_t)slots * (sizeof(embi_node *) + sizeof(uint32_t)) + (size_t)n * sizeof(uint32_t) +
                        ((size_t)n + 1u) * sizeof(uint32_t) + (size_t)n * sizeof(group_ent) + 16u;
    if (c->group_scratch_bytes < need) {
        embi_free(c->group_scratch, c->group_scratch_bytes);
        c->group_scratch_bytes = need + need / 2u;
        c->group_scratch = embi_alloc(c->group_scratch_bytes);
    }
    group_ent *moved = c->group_scratch; /* first: the strictest alignment */
    embi_node **keys = (embi_node **)(moved + n);
    uint32_t *slot_run = (uint32_t *)(keys + slots);
    uint32_t *ent_run = slot_run + slots;
    uint32_t *start = ent_run + n;
    SDL_memset(keys, 0, (size_t)slots * sizeof *keys);
    group_ent *g = c->groups;
    uint32_t runs = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint64_t h = ((uint64_t)(uintptr_t)g[i].root >> 4) * 0x9E3779B97F4A7C15ull;
        uint32_t k = (uint32_t)(h >> 32) & (slots - 1u);
        while (keys[k] != nullptr && keys[k] != g[i].root) {
            k = (k + 1u) & (slots - 1u);
        }
        if (keys[k] == nullptr) {
            keys[k] = g[i].root;
            slot_run[k] = runs;
            start[runs] = 0;
            runs++;
        }
        ent_run[i] = slot_run[k];
        start[ent_run[i]]++;
    }
    if (runs == n) {
        return; /* every root once: already runs */
    }
    uint32_t at = 0;
    for (uint32_t r = 0; r < runs; r++) {
        uint32_t len = start[r];
        start[r] = at;
        at += len;
    }
    for (uint32_t i = 0; i < n; i++) {
        moved[start[ent_run[i]]++] = g[i];
    }
    SDL_memcpy(g, moved, (size_t)n * sizeof *g);
}

static bool obj_marked(const embi_bind_obj *bo)
{
    return embi_js_as_cell(embi_js_from_object(bo->obj))->mark != 0;
}

/* Ephemeron rule of the wrappers of detached trees: once one wrapper of a tree is marked, every
 * wrapper of the tree is. Returns true when it marked something.
 *
 * The root pass of the collection (bind_root) lists the wrappers of detached nodes with the root of
 * their tree, once: nothing changes the trees or the wrappers while marking runs. The first call
 * groups the list by root (group_runs), so each tree is a run of entries. A tree whose wrappers got marked leaves
 * the list, so later calls of the fixed point look only at the trees nothing has reached yet. */
static bool tree_mark(embi_js_tracer *t, void *data)
{
    embi_bind_ctx *c = data;
    group_ent *g = c->groups;
    uint32_t n = c->ngroups;
    if (!c->groups_sorted) {
        group_runs(c);
        c->groups_sorted = true;
        c->group_sorts++;
    }
    bool any = false;
    uint32_t keep = 0;
    uint32_t i = 0;
    while (i < n) {
        uint32_t j = i;
        bool marked = false;
        while (j < n && g[j].root == g[i].root) {
            marked = marked || obj_marked(g[j].bo);
            j++;
        }
        if (marked) {
            for (uint32_t k = i; k < j; k++) {
                if (!obj_marked(g[k].bo)) {
                    embi_js_mark_value(t, embi_js_from_object(g[k].bo->obj));
                    any = true;
                }
            }
        } else {
            if (keep != i) {
                SDL_memmove(&g[keep], &g[i], (size_t)(j - i) * sizeof *g);
            }
            keep += j - i;
        }
        i = j;
    }
    c->ngroups = keep;
    return any;
}

/* Makes the young record bo old: it moves to wrapped[young_from], and young_from past it. */
static void promote(embi_bind_ctx *c, embi_bind_obj *bo)
{
    const uint32_t i = bo->widx;
    const uint32_t lo = c->young_from;
    if (i != lo) {
        embi_bind_obj *m = c->wrapped[lo];
        c->wrapped[i] = m;
        m->widx = i;
        c->wrapped[lo] = bo;
        bo->widx = lo;
    }
    c->young_from = lo + 1u;
    if (bo->lidx != 0) {
        rl_drop(c, bo); /* from rcon */
    }
    if (bo->ptr != nullptr && !gc_rooted(bo->ptr)) {
        rl_add(c, bo, RL_SDET);
    }
}

/* Moves the records of wrapped[young_from..nwrapped) whose wrappers become old in this collection before the others,
 * and young_from past them: the records before young_from are the old wrappers', the ones after it the young ones' (or
 * dead ones'), which the young root pass of a minor collection reads through ctx->rcon (root_young_wrapped). After a
 * young pass, the marked young records are the ones it traced (ctx->ysurv); otherwise every record is read, and the
 * lists are made again. */
static void young_partition(embi_bind_ctx *c)
{
    if (!c->roots_listed_all) {
        for (uint32_t k = 0; k < c->ysurv.len; k++) {
            embi_bind_obj *bo = c->ysurv.data[k];
            if (bo->widx != UINT32_MAX && bo->widx >= c->young_from && embi_js_gc_promotes(c->rt, &bo->obj->hdr)) {
                promote(c, bo);
            }
        }
        c->ysurv.len = 0;
        return;
    }
    c->ysurv.len = 0;
    rl_clear(&c->sdet);
    rl_clear(&c->sclean);
    rl_clear(&c->rcon);
    cset_clear(c);
    c->young_from = 0;
    for (uint32_t i = 0; i < c->nwrapped; i++) {
        embi_bind_obj *bo = c->wrapped[i];
        if (!obj_marked(bo)) {
            continue;
        }
        if (embi_js_gc_promotes(c->rt, &bo->obj->hdr)) {
            promote(c, bo);
        } else if (bo->ptr != nullptr && gc_rooted(bo->ptr)) {
            rl_add(c, bo, RL_RCON);
        }
    }
}

/* The grouping tables (c->groups, c->group_scratch) up to this size stay on the context after a major collection. */
#define GROUP_KEEP_BYTES ((size_t)16u << 10)

/* Runs after the marking reached its fixed point and before the sweep: a script-made document none of whose node
 * wrappers got marked is unreachable from script. Its wrappers stop referring to its nodes (they are finalized by the
 * sweep) and the document is freed. A document that has a MutationObserver registration stays until the context goes
 * (the observer records hold plain node pointers). */
static void tree_clear(void *data)
{
    embi_bind_ctx *c = data;
    /* Runs once per collection, after the marking. Every record listed now has a wrapper that this collection marked or
     * found dead; a dead one stays listed until the lazy sweep finalizes it, which may be after later minor collections
     * (they carry unswept pages over), and is never marked again (gc.c dead_unswept). The marked wrappers that are old
     * once the collection ends (all of them after a major one; after a minor one, those it reached for the second time:
     * gc.c age_survivors) join the records before young_from; the young ones and the records listed from here on
     * follow. */
    young_partition(c);
    c->young_hook = false;
    /* The grouping tables are rebuilt by every collection. Minor collections reuse them; a major one, rare and the one
     * a heap shrinks after, leaves only small ones. */
    const bool major = embi_js_gc_major_clearing(c->rt);
    if (major && c->group_scratch_bytes > GROUP_KEEP_BYTES) {
        embi_free(c->group_scratch, c->group_scratch_bytes);
        c->group_scratch = nullptr;
        c->group_scratch_bytes = 0;
    }
    if (major && c->cap_groups * sizeof *c->groups > GROUP_KEEP_BYTES) {
        embi_free(c->groups, c->cap_groups * sizeof *c->groups);
        c->groups = nullptr;
        c->cap_groups = 0;
        c->ngroups = 0;
        c->groups_sorted = false;
    }
    if (major && c->wcap * sizeof *c->wset > GROUP_KEEP_BYTES) {
        embi_free(c->wset, c->wcap * sizeof *c->wset);
        c->wset = nullptr;
        c->wcap = 0;
        c->wlen = 0;
    }
    if (major && c->ccap * sizeof *c->cset > GROUP_KEEP_BYTES) {
        embi_free(c->cset, c->ccap * sizeof *c->cset);
        c->cset = nullptr;
        c->ccap = 0;
        c->clen = 0;
    }
    if (c->nxdocs == 0) {
        return;
    }
    for (uint32_t i = 0; i < c->nwrapped; i++) {
        embi_bind_obj *bo = c->wrapped[i];
        embi_document *x = bo->ptr ? owner_xdoc(bo->ptr) : nullptr;
        if (x) {
            x->xfresh = false;
            if (obj_marked(bo)) {
                x->xseen = c->epoch;
            }
        }
    }
    bool any = false;
    for (uint32_t i = 0; i < c->nxdocs; i++) {
        embi_document *x = c->xdocs[i];
        if (x->xfresh || x->xseen == c->epoch || x->mut != nullptr) {
            continue;
        }
        any = true;
        x->xseen = UINT32_MAX; /* dying */
    }
    if (!any) {
        return;
    }
    for (uint32_t i = 0; i < c->nwrapped; i++) {
        embi_bind_obj *bo = c->wrapped[i];
        embi_document *x = bo->ptr ? owner_xdoc(bo->ptr) : nullptr;
        if (x && x->xseen == UINT32_MAX) {
            if (((embi_node *)bo->ptr)->wrapper == bo) {
                ((embi_node *)bo->ptr)->wrapper = nullptr;
            }
            bo->ptr = nullptr;
        }
    }
    embi_impl_trav_drop_dying(c);
    uint32_t keep = 0;
    for (uint32_t i = 0; i < c->nxdocs; i++) {
        embi_document *x = c->xdocs[i];
        if (x->xseen == UINT32_MAX) {
            embi_document_unobserve(x, c);
            embi_document_free(x);
        } else {
            c->xdocs[keep++] = x;
        }
    }
    c->nxdocs = keep;
}

static void group_add(embi_bind_ctx *c, embi_node *root, embi_bind_obj *bo)
{
    if (c->ngroups == c->cap_groups) {
        uint32_t cap = c->cap_groups ? c->cap_groups * 2 : 64;
        c->groups = embi_realloc(c->groups, c->cap_groups * sizeof *c->groups, cap * sizeof *c->groups);
        c->cap_groups = cap;
    }
    c->groups[c->ngroups++] = (group_ent){root, bo};
}

/* Marks the wrappers of connected nodes among wrapped[from..to), and lists the others with the root of their tree for
 * tree_mark. */
static void root_wrapped(embi_js_tracer *t, embi_bind_ctx *c, uint32_t from, uint32_t to)
{
    for (uint32_t i = from; i < to; i++) {
        embi_bind_obj *bo = c->wrapped[i];
        if (!bo->ptr) {
            continue;
        }
        if (gc_rooted(bo->ptr)) {
            embi_js_mark_value(t, embi_js_from_object(bo->obj));
            continue;
        }
        group_add(c, group_root(bo->ptr), bo);
    }
}

/* The set of tree roots of a minor collection (ctx->wset). */
static uint32_t wset_slot(const embi_bind_ctx *c, const embi_node *r)
{
    uint64_t h = ((uint64_t)(uintptr_t)r >> 6) * 0x9E3779B97F4A7C15ull;
    return (uint32_t)(h >> 32) & (c->wcap - 1u);
}

/* Empties the set, with room for `want` roots. */
static void wset_reset(embi_bind_ctx *c, uint32_t want)
{
    uint32_t cap = 64;
    while (cap / 2u < want) {
        cap *= 2u;
    }
    if (cap > c->wcap) {
        embi_free(c->wset, c->wcap * sizeof *c->wset);
        c->wset = embi_calloc(cap, sizeof *c->wset);
        c->wcap = cap;
    } else if (c->wlen != 0) {
        SDL_memset(c->wset, 0, c->wcap * sizeof *c->wset);
    }
    c->wlen = 0;
}

static bool wset_has(const embi_bind_ctx *c, const embi_node *r)
{
    for (uint32_t k = wset_slot(c, r);; k = (k + 1u) & (c->wcap - 1u)) {
        if (c->wset[k] == r) {
            return true;
        }
        if (c->wset[k] == nullptr) {
            return false;
        }
    }
}

/* Adds r; false when it was there. */
static bool wset_add(embi_bind_ctx *c, embi_node *r)
{
    if (2u * (c->wlen + 1u) > c->wcap) {
        embi_node **old = c->wset;
        const uint32_t ocap = c->wcap;
        c->wcap = ocap * 2u;
        c->wset = embi_calloc(c->wcap, sizeof *c->wset);
        for (uint32_t i = 0; i < ocap; i++) {
            if (old[i] != nullptr) {
                uint32_t k = wset_slot(c, old[i]);
                while (c->wset[k] != nullptr) {
                    k = (k + 1u) & (c->wcap - 1u);
                }
                c->wset[k] = old[i];
            }
        }
        embi_free(old, ocap * sizeof *old);
    }
    uint32_t k = wset_slot(c, r);
    for (; c->wset[k] != nullptr; k = (k + 1u) & (c->wcap - 1u)) {
        if (c->wset[k] == r) {
            return false;
        }
    }
    c->wset[k] = r;
    c->wlen++;
    return true;
}

/* ------------------------------------------------------------------ clean trees
 *
 * A tree that is not gc-rooted (a detached tree, or the tree of a document made by script) whose wrappers (of this
 * context) were all old when a minor collection walked it has no young wrapper to mark, and gets none until something
 * changes it: a node goes in or out of it (the DOM's touch hook, which covers both kinds of tree), a node of it gets a
 * wrapper, or a template of it starts or stops being connected (which moves its contents to another tree). Its
 * root is in ctx->cset, and the old records of its nodes in ctx->sclean, not ctx->sdet: minor collections skip it. The
 * changes above take the root out of cset and the records back to sdet (clean_touch). A major collection empties both.
 * The roots of cset are also set in ctx->touch_filter, which the DOM reads before it calls the touch hook: most trees
 * that change are not clean, and the DOM tells so without a call, from the bit of their root. Only a tree whose document
 * reads this filter (set_doc_ctx: the context's document, its documents made by script and their template owners) can
 * be clean: the changes of any other tree would not be reported here. A tree that moves to another document is touched
 * before it moves (adopt_subtree in tree.c), while its old document still reports it. */

static uint32_t cset_slot(const embi_bind_ctx *c, const embi_node *r)
{
    uint64_t h = ((uint64_t)(uintptr_t)r >> 6) * 0x9E3779B97F4A7C15ull;
    return (uint32_t)(h >> 32) & (c->ccap - 1u);
}

/* Makes the touch filter anew from cset once 64 more roots were added to it since it was last made than cset holds:
 * the roots that left cset since then would otherwise fill it. */
static void filter_refresh(embi_bind_ctx *c)
{
    if (++c->filter_adds <= c->clen + 64u) {
        return;
    }
    c->touch_filter = (embi_dom_touch_filter){0};
    for (uint32_t i = 0; i < c->ccap; i++) {
        if (c->cset[i] != nullptr) {
            embi_dom_touch_filter_add(&c->touch_filter, c->cset[i]);
        }
    }
    c->filter_adds = c->clen;
    c->filter_remakes++;
}

static void cset_add(embi_bind_ctx *c, embi_node *r)
{
    if (2u * (c->clen + 1u) > c->ccap) {
        embi_node **old = c->cset;
        const uint32_t ocap = c->ccap;
        c->ccap = ocap ? ocap * 2u : 64u;
        c->cset = embi_calloc(c->ccap, sizeof *c->cset);
        for (uint32_t i = 0; i < ocap; i++) {
            if (old[i] != nullptr) {
                uint32_t k = cset_slot(c, old[i]);
                while (c->cset[k] != nullptr) {
                    k = (k + 1u) & (c->ccap - 1u);
                }
                c->cset[k] = old[i];
            }
        }
        embi_free(old, ocap * sizeof *old);
    }
    uint32_t k = cset_slot(c, r);
    for (; c->cset[k] != nullptr; k = (k + 1u) & (c->ccap - 1u)) {
        if (c->cset[k] == r) {
            return;
        }
    }
    c->cset[k] = r;
    c->clen++;
    embi_dom_touch_filter_add(&c->touch_filter, r);
    filter_refresh(c);
}

/* Removes r (linear probing: the entries after it move back into the hole). False when it was not there. */
static bool cset_remove(embi_bind_ctx *c, const embi_node *r)
{
    if (c->clen == 0) {
        return false;
    }
    const uint32_t mask = c->ccap - 1u;
    uint32_t k = cset_slot(c, r);
    while (c->cset[k] != r) {
        if (c->cset[k] == nullptr) {
            return false;
        }
        k = (k + 1u) & mask;
    }
    uint32_t hole = k;
    for (uint32_t j = (hole + 1u) & mask; c->cset[j] != nullptr; j = (j + 1u) & mask) {
        const uint32_t home = cset_slot(c, c->cset[j]);
        /* the entry at j may fill the hole when its home slot is not cyclically in (hole, j] */
        if (((j - home) & mask) >= ((j - hole) & mask)) {
            c->cset[hole] = c->cset[j];
            hole = j;
        }
    }
    c->cset[hole] = nullptr;
    c->clen--;
    return true;
}

static void cset_clear(embi_bind_ctx *c)
{
    if (c->clen != 0) {
        SDL_memset(c->cset, 0, c->ccap * sizeof *c->cset);
        c->clen = 0;
    }
    c->touch_filter = (embi_dom_touch_filter){0};
    c->filter_adds = 0;
}

/* Every clean tree stops being clean: its root leaves cset, and its records go back to sdet. */
static void cset_dirty_all(embi_bind_ctx *c)
{
    for (uint32_t i = 0; i < c->ccap && c->clen != 0; i++) {
        if (c->cset[i] != nullptr) {
            clean_move(c, c->cset[i], RL_SCLEAN, RL_SDET);
        }
    }
    cset_clear(c);
}

/* Moves the records of this context in the tree of root r (template contents included) that are in the list `from`
 * to the list `to` (RL_SDET, RL_SCLEAN). */
static void clean_move(embi_bind_ctx *c, embi_node *r, uint32_t from, uint32_t to)
{
    for (embi_node *x = r; x; x = embi_next_in_tree(r, x)) {
        embi_bind_obj *w = x->wrapper;
        if (w != nullptr && w->ctx == c && (w->lidx & ~LIDX_INDEX) == from && w->lidx != 0) {
            rl_drop(c, w);
            rl_add(c, w, to);
        }
        if (x->type == EMBI_NODE_ELEMENT) {
            embi_element *el = (embi_element *)x;
            if (el->attrs && el->attrs->content) {
                clean_move(c, el->attrs->content, from, to);
            }
        }
    }
}

/* Something may change the tree of n, or give it a young wrapper: every tree n may belong to (its root, and for
 * template contents the trees of the templates) stops being clean. */
static void clean_touch(embi_bind_ctx *c, embi_node *n)
{
    for (embi_node *x = n; c->clen != 0;) {
        embi_node *r = x;
        while (r->parent) {
            r = r->parent;
        }
        if (embi_dom_touch_filter_has(&c->touch_filter, r) && cset_remove(c, r)) {
            clean_move(c, r, RL_SCLEAN, RL_SDET);
        }
        if (r->type != EMBI_NODE_FRAGMENT || ((embi_fragment *)r)->host == nullptr) {
            return;
        }
        x = ((embi_fragment *)r)->host;
    }
}

static embi_bind_ctx *ctx_of_node(const embi_node *n)
{
    return n->doc != nullptr ? n->doc->bind_ctx : nullptr;
}

/* The DOM's touch hook: a detached tree, or the tree of a document made by script, is about to change shape. */
static void on_touch(embi_node *n)
{
    embi_bind_ctx *c = ctx_of_node(n);
    if (c != nullptr && c->clen != 0) {
        clean_touch(c, n);
    }
}

/* The DOM's connect hook, for each wrapped node and each template that becomes connected or stops being connected. A
 * young record of a gc-rooted node is in ctx->rcon, an old one of a detached node in ctx->sdet (or ctx->sclean). The
 * contents of a template that stops being connected join the template's tree. */
static void on_connect(embi_node *n, bool connected)
{
    if (!connected && n->type == EMBI_NODE_ELEMENT && ((embi_element *)n)->attrs != nullptr &&
        ((embi_element *)n)->attrs->content != nullptr) {
        on_touch(((embi_element *)n)->attrs->content);
    }
    embi_bind_obj *bo = n->wrapper;
    embi_bind_ctx *c = bo != nullptr ? bo->ctx : nullptr;
    if (c == nullptr || bo->widx == UINT32_MAX) {
        return;
    }
    const bool old = bo->widx < c->young_from;
    if (connected) {
        if (old && (bo->lidx & LIDX_S) != 0 && gc_rooted(n)) {
            rl_drop(c, bo);
        } else if (!old && bo->lidx == 0 && gc_rooted(n)) {
            rl_add(c, bo, RL_RCON);
        }
    } else if (old && bo->lidx == 0) {
        rl_add(c, bo, RL_SDET);
    } else if (!old && bo->lidx != 0) {
        rl_drop(c, bo);
    }
}

/* Marks the wrappers of this context in the tree of root r (the nodes whose group_root is r: r's subtree and the
 * template contents in it), and sets *young when one of them is young (listed from young_from on). With a budget,
 * *budget counts down the nodes visited, and the walk stops, returning false, when it runs out. */
static bool mark_tree(embi_js_tracer *t, embi_bind_ctx *c, embi_node *r, uint32_t *budget, bool *young)
{
    for (embi_node *x = r; x; x = embi_next_in_tree(r, x)) {
        if (budget != nullptr) {
            if (*budget == 0) {
                return false;
            }
            (*budget)--;
        }
        embi_bind_obj *w = x->wrapper;
        if (w != nullptr && w->ctx == c) {
            if (!obj_marked(w)) {
                embi_js_mark_value(t, embi_js_from_object(w->obj));
            }
            *young = *young || w->widx >= c->young_from;
        }
        if (x->type == EMBI_NODE_ELEMENT) {
            embi_element *el = (embi_element *)x;
            if (el->attrs && el->attrs->content && !mark_tree(t, c, el->attrs->content, budget, young)) {
                return false;
            }
        }
    }
    return true;
}

/* The root pass of a minor collection. The records before young_from survived a collection, so their wrappers are old
 * and marked: a connected one needs nothing, and a detached one matters only to the young wrappers of its tree, which
 * the ephemeron rule keeps. So the pass reads two short lists, not every young record and not the trees they sit in:
 *  - the young records of gc-rooted nodes (ctx->rcon): their wrappers are roots;
 *  - the old records of detached nodes in trees that are not clean (ctx->sdet): the young wrappers in their trees are
 *    marked here. The pass walks those trees (a tree with no young wrapper becomes clean), or, when the walks would
 *    visit more nodes than the pass reads records otherwise, looks up the tree of each young record;
 * and the young wrappers of the other detached trees are marked when the marking reaches one of their tree: tracing it
 * marks the others (embi_bind_trace), once per tree. The result is the full pass's with the ephemeron rule (tree_mark),
 * which this collection does not need. */
static void root_young_wrapped(embi_js_tracer *t, embi_bind_ctx *c)
{
    const uint32_t from = c->young_from;
    wset_reset(c, c->sdet.len);
    c->ysurv.len = 0;
    const uint32_t young = c->nwrapped - from;
    /* The walks may visit as many nodes as the pass reads records otherwise (young ones, and old ones of detached
     * nodes): beyond that, looking up the tree of each young record costs less. */
    uint32_t budget = young + c->sdet.len + 256u;
    bool walked = true;
    /* From the end: an entry that a tree turned clean takes out is replaced by one the loop has read already. Neighbors
     * share a parent, and so a root. */
    const embi_node *last_parent = nullptr;
    embi_node *last_root = nullptr;
    for (uint32_t i = c->sdet.len; i-- > 0;) {
        if (i >= c->sdet.len) {
            continue;
        }
        embi_bind_obj *bo = c->sdet.data[i];
        embi_node *n = bo->ptr;
        if (n == nullptr || gc_rooted(n)) {
            rl_drop(c, bo);
            continue;
        }
        if (n->parent == nullptr || n->parent != last_parent) {
            last_parent = n->parent;
            last_root = group_root(n);
        }
        if (!wset_add(c, last_root) || !walked) {
            continue;
        }
        bool has_young = false;
        walked = mark_tree(t, c, last_root, &budget, &has_young);
        if (walked && !has_young && last_root->doc->touch_filter == &c->touch_filter) {
            cset_add(c, last_root);
            clean_move(c, last_root, RL_SDET, RL_SCLEAN);
        }
    }
    if (!walked) {
        c->young_fallbacks++;
    }
    for (uint32_t i = 0; i < c->rcon.len;) {
        embi_bind_obj *bo = c->rcon.data[i];
        if (bo->ptr == nullptr || !gc_rooted(bo->ptr)) {
            rl_drop(c, bo);
            continue;
        }
        embi_js_mark_value(t, embi_js_from_object(bo->obj));
        i++;
    }
    if (!walked) {
        for (uint32_t i = from; i < c->nwrapped; i++) {
            embi_bind_obj *bo = c->wrapped[i];
            embi_node *n = bo->ptr;
            if (n != nullptr && !gc_rooted(n) && wset_has(c, group_root(n))) {
                embi_js_mark_value(t, embi_js_from_object(bo->obj));
            }
        }
    }
    c->young_hook = true;
}

static void bind_root(embi_js_tracer *t, void *user)
{
    embi_bind_ctx *c = user;
    for (int i = 0; i < EMBI_IF_COUNT; i++) {
        embi_js_mark_value(t, c->protos[i]);
    }
    for (uint32_t i = 0; i < c->npins; i++) {
        embi_js_mark_value(t, c->pins[i]);
    }
    embi_js_mark_value(t, c->iter_proto);
    embi_js_mark_value(t, c->mqls);
    embi_js_mark_value(t, c->win_name);
    for (uint32_t i = 0; i < c->nhist; i++) {
        embi_js_mark_value(t, c->hist[i].state);
    }
    /* Wrappers of connected nodes live as long as the document. The others are listed by the root of
     * their tree for tree_mark. */
    if (embi_js_tracer_verifying(t)) {
        /* The verifier's mark, after the marking of a minor collection and before its end (tree_clear): the lists and
         * counters stay as this collection's root pass left them. */
        for (uint32_t i = 0; i < c->nwrapped; i++) {
            embi_bind_obj *bo = c->wrapped[i];
            if (bo->ptr && gc_rooted(bo->ptr)) {
                embi_js_mark_value(t, embi_js_from_object(bo->obj));
            }
        }
        return;
    }
    c->epoch++;
    if (embi_js_tracer_partial(t)) {
        /* The pass that starts an incremental collection marks from the connected nodes' wrappers. The final pause
         * runs this pass again, and only that one lists the detached wrappers for tree_mark. */
        c->partial_passes++;
        for (uint32_t i = 0; i < c->nwrapped; i++) {
            embi_bind_obj *bo = c->wrapped[i];
            if (bo->ptr && gc_rooted(bo->ptr)) {
                embi_js_mark_value(t, embi_js_from_object(bo->obj));
            }
        }
        return;
    }
    c->ngroups = 0;
    c->groups_sorted = false;
    c->young_hook = false;
    if (embi_js_tracer_minor(t) && c->young_from <= c->nwrapped) {
        c->young_passes++;
        c->roots_listed_all = false;
        c->groups_sorted = true; /* nothing to group: tree_mark has no work */
        root_young_wrapped(t, c);
    } else {
        c->roots_listed_all = true;
        root_wrapped(t, c, 0, c->nwrapped);
    }
    if (c->nwrapped || c->nxdocs) {
        embi_js_trace_ephemeron(t, c, tree_mark, tree_clear);
    }
}

void embi_bind_trace(embi_js_object *o, embi_js_tracer *t)
{
    embi_bind_obj *bo = o->internal;
    if (!bo) {
        return;
    }
    for (uint32_t i = 0; i < bo->nsame; i++) {
        embi_js_mark_value(t, bo->same[i]);
    }
    embi_js_mark_value(t, bo->ref);
    embi_js_mark_value(t, bo->listeners);
    if (bo->owner && bo->owner->obj) {
        embi_js_mark_value(t, embi_js_from_object(bo->owner->obj));
    }
    /* The ephemeron rule in a minor collection's young pass (root_young_wrapped): the first wrapper of a detached tree
     * that the marking reaches marks the others. The verifier's mark (embi_js_tracer_verifying) is not a minor one, so
     * it changes nothing here. */
    embi_bind_ctx *c = bo->ctx;
    if (!bo->is_node || c == nullptr || !c->young_hook || !embi_js_tracer_minor(t)) {
        return;
    }
    if (bo->widx != UINT32_MAX && bo->widx >= c->young_from) {
        rl_push(&c->ysurv, bo);
    }
    if (bo->ptr != nullptr && !gc_rooted(bo->ptr)) {
        embi_node *r = group_root(bo->ptr);
        if (wset_add(c, r)) {
            bool young = false;
            (void)mark_tree(t, c, r, nullptr, &young);
        }
    }
}

/* Detaches the records of every wrapped node of the tree under n (template contents included)
 * from their nodes, ahead of freeing the tree. Returns true when a node of the tree (template contents not counted) is
 * held by a MutationObserver (EMBI_NF_HELD), which keeps the tree allocated. */
static bool release_tree_wrappers(embi_node *n)
{
    bool held = false;
    for (embi_node *x = n; x; x = embi_next_in_tree(n, x)) {
        held = held || (x->flags & EMBI_NF_HELD) != 0;
        if (x->wrapper) {
            embi_bind_obj *w = x->wrapper;
            w->ptr = nullptr;
            x->wrapper = nullptr;
        }
        if (x->type == EMBI_NODE_ELEMENT) {
            embi_element *el = (embi_element *)x;
            if (el->attrs && el->attrs->content) {
                (void)release_tree_wrappers(el->attrs->content);
            }
        }
    }
    return held;
}

void embi_bind_finalize(embi_js_object *o)
{
    embi_bind_obj *bo = o->internal;
    if (!bo) {
        return;
    }
    o->internal = nullptr;
    embi_bind_ctx *c = bo->ctx;
    if (bo->is_node && c) {
        unlist_wrapped(c, bo);
        if (bo->ptr) {
            embi_node *n = bo->ptr;
            bo->ptr = nullptr;
            if (n->wrapper == bo) {
                n->wrapper = nullptr;
            }
            embi_node *root = life_root(n);
            /* A detached tree whose last reachable wrapper died is owned by JS: free it. The
             * other wrappers of the tree died in the same collection (the ephemeron rule) and
             * stop referring to it first. */
            if (!node_rooted(root) && root->parent == nullptr &&
                root->type != EMBI_NODE_DOCUMENT) {
                if (c->clen != 0) {
                    (void)cset_remove(c, root); /* the address may serve a new node */
                }
                if (!release_tree_wrappers(root)) {
                    embi_destroy_detached_unheld(root);
                }
            }
        }
    }
    if (bo->release != nullptr && bo->owned != nullptr) {
        bo->release(bo->owned);
    }
    if (bo->owned) {
        embi_free(bo->owned, bo->owned_size);
    }
    if (bo->same) {
        embi_free(bo->same, bo->nsame * sizeof *bo->same);
    }
    if (!bo->in_cell) {
        embi_free(bo, sizeof *bo);
    }
}

/* ------------------------------------------------------------------ DOM mutation epoch */

static void pre_remove(void *ctx, embi_node *node)
{
    embi_impl_input_pre_remove(ctx, node); /* first: its listeners may still change the tree */
    embi_impl_trav_pre_remove(ctx, node);
}

static void obs_children(void *ctx, embi_node *parent, embi_node *fa, embi_node *la,
                         embi_node *fr, embi_node *lr)
{
    embi_bind_ctx *c = ctx;
    embi_impl_query_kept_children(c, parent, fa, la, fr, lr);
    c->mut_epoch++;
    c->tree_epoch++;
    if (c->active && fr && !(c->active->flags & EMBI_NF_CONNECTED)) {
        c->active = nullptr;
    }
}

static void obs_attr(void *ctx, embi_element *el, uint8_t ns, embi_atom ns_uri, embi_atom local,
                     embi_dstr old_value, bool had_old)
{
    embi_bind_ctx *c = ctx;
    c->mut_epoch++;
    embi_impl_query_kept_attr(c, el, local);
    embi_impl_attr_changed(c, el, ns, ns_uri, local, old_value, had_old);
    embi_impl_canvas_attr_changed(c, el, local);
}

static void obs_chardata(void *ctx, embi_node *node)
{
    (void)node;
    ((embi_bind_ctx *)ctx)->mut_epoch++;
}

/* ------------------------------------------------------------------ contexts */

/* X.prototype[@@unscopables] for the interfaces with [Unscopable] members (DOM: the ChildNode and ParentNode methods are
 * not found by a with statement, nor by an event handler's scope chain). Element has all of them; Document and
 * DocumentFragment only the ParentNode ones. */
static void install_unscopables_for(embi_bind_ctx *c, uint16_t iface, const char *const *names, size_t n)
{
    embi_js_runtime *rt = c->rt;
    if (!embi_js_is_object(c->protos[iface])) {
        return;
    }
    embi_js_object *u = embi_js_object_new(rt, EMBI_JS_NULL);
    const uint8_t wec = EMBI_JS_ATTR_WRITABLE | EMBI_JS_ATTR_ENUMERABLE | EMBI_JS_ATTR_CONFIGURABLE;
    for (size_t i = 0; i < n; i++) {
        embi_js_define_raw(rt, u, embi_js_key_c(rt, names[i]), embi_js_from_bool(true), wec);
    }
    embi_js_define_raw(rt, embi_js_as_object(c->protos[iface]), embi_js_wk_sym(rt, EMBI_JS_WK_UNSCOPABLES),
                       embi_js_from_object(u), EMBI_JS_ATTR_CONFIGURABLE);
}

static void install_unscopables(embi_bind_ctx *c)
{
    static const char *const element[] = {"after", "append", "before", "prepend", "remove", "replaceChildren",
                                          "replaceWith"};
    static const char *const parent[] = {"append", "prepend", "replaceChildren"};
    install_unscopables_for(c, EMBI_IF_Element, element, sizeof element / sizeof element[0]);
    install_unscopables_for(c, EMBI_IF_Document, parent, sizeof parent / sizeof parent[0]);
    install_unscopables_for(c, EMBI_IF_DocumentFragment, parent, sizeof parent / sizeof parent[0]);
}

static void install_global_names(embi_bind_ctx *c)
{
    embi_js_realm *r = c->realm;
    embi_js_runtime *rt = c->rt;
    for (int k = 0; k < EMBI_NS_COUNT; k++) {
        embi_js_object *ns = embi_bind_install_ns(c, k);
        embi_bind_finish_ns(c, ns, embi_bind_ns_names[k]);
        embi_js_define_raw(rt, r->global, embi_js_key_c(rt, embi_bind_ns_names[k]),
                           embi_js_from_object(ns),
                           EMBI_JS_ATTR_WRITABLE | EMBI_JS_ATTR_CONFIGURABLE);
    }
}

embi_bind_ctx *embi_bind_new_detached(embi_js_runtime *rt)
{
    embi_bind_ctx *c = embi_calloc(1, sizeof *c);
    c->rt = rt;
    /* The realm is built outside embi_js_enter: its stores go to this runtime's barrier (see embi_bind_enter). */
    embi_js_wb_activate(rt);
    c->protos = embi_calloc(EMBI_IF_COUNT, sizeof *c->protos);
    embi_arena_init(&c->arena, 4096);
    /* The first block stays for the context's life: a scope opened on an empty arena would free it again on leave,
     * so every call that needs scratch memory would allocate and free a block. */
    (void)embi_arena_alloc(&c->arena, 1, 1);
    embi_js_root_add(rt, bind_root, c);
    embi_dom_set_hooks(on_connect, on_touch);

    embi_bind_obj *gbo = bo_new(c, EMBI_IF_Window, c);
    c->gbo = gbo;
    c->realm = embi_js_realm_new_ex(rt, &embi_gen_class_Window, gbo);
    if (!c->realm) {
        embi_js_root_remove(rt, bind_root, c);
        embi_arena_free(&c->arena);
        embi_free(c->protos, EMBI_IF_COUNT * sizeof *c->protos);
        embi_free(gbo, sizeof *gbo);
        embi_free(c, sizeof *c);
        return nullptr;
    }
    gbo->obj = c->realm->global;
    for (int i = 0; i < EMBI_IF_COUNT; i++) {
        if (embi_bind_ifaces[i]) {
            (void)embi_bind_install_iface(c, i);
        }
    }
    embi_impl_window_install_named(c);
    embi_js_realm_set_global_proto(c->realm, embi_js_as_object(c->protos[EMBI_IF_Window]));
    embi_impl_html_install_image(c);
    if (embi_bind_ifaces[EMBI_IF_Window] && embi_bind_ifaces[EMBI_IF_Window]->nunforge) {
        embi_bind_install_members(c, c->realm->global, nullptr, embi_bind_ifaces[EMBI_IF_Window]->unforge,
                                  embi_bind_ifaces[EMBI_IF_Window]->nunforge);
    }
    install_global_names(c);
    install_unscopables(c);
    return c;
}

/* The context of the document's nodes and of its template contents' (ctx_of_node). */
static void set_doc_ctx(embi_document *doc, embi_bind_ctx *c)
{
    doc->bind_ctx = c;
    doc->touch_filter = c != nullptr ? &c->touch_filter : nullptr;
    if (doc->template_owner != nullptr) {
        doc->template_owner->bind_ctx = c;
        doc->template_owner->touch_filter = doc->touch_filter;
    }
}

void embi_bind_attach_doc(embi_bind_ctx *c, embi_document *doc)
{
    embi_impl_frag_cache_free(c); /* its fragments are nodes of the document it had */
    embi_impl_sel_cache_free(c);  /* so are the kept query results */
    if (c->doc != nullptr && c->doc != doc && c->doc->bind_ctx == c) {
        /* The document it had stops reporting to this context, which may be freed while that document lives on: its
         * trees stop being clean (their changes would no longer be reported). */
        set_doc_ctx(c->doc, nullptr);
        cset_dirty_all(c);
    }
    c->doc = doc;
    set_doc_ctx(doc, c);
    embi_bind_observe_doc(c, doc);
}

embi_bind_ctx *embi_bind_new(embi_js_runtime *rt, embi_document *doc)
{
    embi_bind_ctx *c = embi_bind_new_detached(rt);
    if (c != nullptr) {
        embi_bind_attach_doc(c, doc);
    }
    return c;
}

void embi_bind_observe_doc(embi_bind_ctx *c, embi_document *doc)
{
    embi_observer obs = {.ctx = c,
                         .children_changed = obs_children,
                         .attribute_changed = obs_attr,
                         .character_data_changed = obs_chardata,
                         .pre_remove = pre_remove};
    embi_document_observe(doc, &obs);
}

void embi_bind_add_xdoc(embi_bind_ctx *c, embi_document *doc)
{
    if (c->nxdocs == c->cap_xdocs) {
        uint32_t cap = c->cap_xdocs ? c->cap_xdocs * 2 : 8;
        c->xdocs = embi_realloc(c->xdocs, c->cap_xdocs * sizeof *c->xdocs, cap * sizeof *c->xdocs);
        c->cap_xdocs = cap;
    }
    c->xdocs[c->nxdocs++] = doc;
    doc->script_made = true;
    doc->xfresh = true;
    set_doc_ctx(doc, c);
    embi_bind_observe_doc(c, doc);
}

void embi_bind_expose_testing(embi_bind_ctx *c)
{
    if (c->testing) {
        return;
    }
    c->testing = true;
    embi_js_runtime *rt = c->rt;
    for (int i = 0; i < EMBI_IF_COUNT; i++) {
        if (embi_bind_testing[i] && embi_bind_ifaces[i]) {
            embi_js_value ctor = embi_js_obj_get(rt, embi_js_as_object(c->protos[i]),
                                                 embi_js_key_c(rt, "constructor"), c->protos[i]);
            embi_js_define_raw(rt, c->realm->global, embi_js_key_c(rt, embi_bind_names[i]), ctor,
                               EMBI_JS_ATTR_WRITABLE | EMBI_JS_ATTR_CONFIGURABLE);
        }
    }
}

void embi_bind_free(embi_bind_ctx *c)
{
    /* The loader state of this context goes first: it is keyed by the context's address, which a later context can reuse. */
    embi_loader_detach(c);
    embi_impl_frames_release(c); /* IF1: the remote window proxies */
    if (c->doc != nullptr) { /* the canvas and observer records hang off the document; a context never attached has none */
        embi_impl_canvas_release(c);
        embi_observers_release(c);
        embi_document_unobserve(c->doc, c);
        if (c->doc->bind_ctx == c) {
            set_doc_ctx(c->doc, nullptr);
        }
    }
    /* Every node wrapper becomes stale: it stops referring to its node and to this context. The
     * detached trees they own are freed with the document. */
    for (uint32_t i = 0; i < c->nwrapped; i++) {
        embi_bind_obj *bo = c->wrapped[i];
        if (bo->ptr) {
            embi_node *n = bo->ptr;
            if (n->wrapper == bo) {
                n->wrapper = nullptr;
            }
        }
        bo->ptr = nullptr;
        bo->ctx = nullptr;
        bo->widx = UINT32_MAX;
    }
    c->gbo->ptr = nullptr;
    c->gbo->ctx = nullptr;
    if (c->adopted != 0) {
        embi_js_persistent_free(c->rt, c->adopted - 1u);
        c->adopted = 0;
    }
    if (c->css_sheet_fn != 0) {
        embi_js_persistent_free(c->rt, c->css_sheet_fn - 1u);
        c->css_sheet_fn = 0;
    }
    if (c->anim_exports != 0) {
        embi_js_persistent_free(c->rt, c->anim_exports - 1u);
        c->anim_exports = 0;
    }
    embi_js_root_remove(c->rt, bind_root, c);
    embi_js_realm_free(c->realm);
    c->realm = nullptr;
    embi_impl_trav_detach_all(c);
    for (uint32_t i = 0; i < c->nxdocs; i++) {
        embi_document_unobserve(c->xdocs[i], c);
        embi_document_free(c->xdocs[i]);
    }
    embi_free(c->xdocs, c->cap_xdocs * sizeof *c->xdocs);
    for (uint32_t i = 0; i < c->ncounters; i++) {
        embi_free(c->counters[i].label, c->counters[i].len ? c->counters[i].len : 1);
    }
    embi_free(c->counters, c->cap_counters * sizeof *c->counters);
    embi_impl_style_cache_free(c);
    embi_impl_frag_cache_free(c);
    embi_impl_sel_cache_free(c);
    for (uint32_t i = 0; i < c->nhist; i++) {
        embi_free(c->hist[i].url, c->hist[i].url_len + 1u);
        embi_sb_free(&c->hist[i].bytes);
    }
    embi_free(c->hist, c->cap_hist * sizeof *c->hist);
    embi_arena_free(&c->arena);
    embi_free(c->wrapped, c->cap_wrapped * sizeof *c->wrapped);
    embi_free(c->groups, c->cap_groups * sizeof *c->groups);
    embi_free(c->group_scratch, c->group_scratch_bytes);
    rl_free(&c->sdet);
    rl_free(&c->sclean);
    rl_free(&c->rcon);
    rl_free(&c->ysurv);
    embi_free(c->cset, c->ccap * sizeof *c->cset);
    embi_free(c->wset, c->wcap * sizeof *c->wset);
    embi_free(c->pins, c->cap_pins * sizeof *c->pins);
    embi_free(c->protos, EMBI_IF_COUNT * sizeof *c->protos);
    embi_free(c, sizeof *c);
}

/* ------------------------------------------------------------------ console counters and timers */

/* One entry per label (count and timer share it), in a growable array. An entry is dropped when it
 * holds neither a count nor a running timer. */
static embi_bind_counter *counter_find(embi_bind_ctx *c, embi_str label, bool create)
{
    for (uint32_t i = 0; i < c->ncounters; i++) {
        embi_bind_counter *k = &c->counters[i];
        if (k->len == label.len &&
            (label.len == 0 || SDL_memcmp(k->label, label.ptr, label.len) == 0)) {
            return k;
        }
    }
    if (!create) {
        return nullptr;
    }
    if (c->ncounters == c->cap_counters) {
        uint32_t cap = c->cap_counters ? c->cap_counters * 2 : 8;
        c->counters = embi_realloc(c->counters, c->cap_counters * sizeof *c->counters, cap * sizeof *c->counters);
        c->cap_counters = cap;
    }
    embi_bind_counter *k = &c->counters[c->ncounters++];
    SDL_memset(k, 0, sizeof *k);
    k->label = embi_alloc(label.len ? label.len : 1);
    if (label.len) {
        SDL_memcpy(k->label, label.ptr, label.len);
    }
    k->len = label.len;
    return k;
}

static void counter_prune(embi_bind_ctx *c, embi_bind_counter *k)
{
    if (k->n != 0 || k->timing) {
        return;
    }
    embi_free(k->label, k->len ? k->len : 1);
    uint32_t i = (uint32_t)(k - c->counters);
    c->ncounters--;
    if (i != c->ncounters) {
        c->counters[i] = c->counters[c->ncounters];
    }
}

uint32_t embi_bind_console_count(embi_bind_ctx *c, embi_str label)
{
    embi_bind_counter *k = counter_find(c, label, true);
    return ++k->n;
}

bool embi_bind_console_count_reset(embi_bind_ctx *c, embi_str label)
{
    embi_bind_counter *k = counter_find(c, label, false);
    if (!k || k->n == 0) {
        return false;
    }
    k->n = 0;
    counter_prune(c, k);
    return true;
}

void embi_bind_timer_start(embi_bind_ctx *c, embi_str label)
{
    embi_bind_counter *k = counter_find(c, label, true);
    if (!k->timing) {
        k->timing = true;
        k->start = embi_bind_now_ms(c);
    } else if (k->n == 0) {
        counter_prune(c, k);
    }
}

double embi_bind_timer_end(embi_bind_ctx *c, embi_str label, bool stop)
{
    embi_bind_counter *k = counter_find(c, label, false);
    if (!k || !k->timing) {
        return -1;
    }
    double d = embi_bind_now_ms(c) - k->start;
    if (stop) {
        k->timing = false;
        counter_prune(c, k);
    }
    return d;
}

embi_js_value embi_bind_eval_asset(embi_bind_ctx *c, const unsigned char *data, size_t size, const char *name)
{
#ifdef EMBER_LZ_ASSETS
    size_t raw = 0;
    uint8_t *src = embi_lz_unpack(data, size, &raw);
    if (src == nullptr) {
        return embi_js_throw_range_error(c->rt, "embedded script %s is damaged", name);
    }
    embi_js_value fn = embi_js_eval(c->realm, (const char *)src, raw, name, 0);
    embi_free(src, raw + 1);
    return fn;
#else
    return embi_js_eval(c->realm, (const char *)data, size - 1, name, 0);
#endif
}
