/*
 * Element (attributes, selectors, HTML fragments, adjacent insertion, geometry) behind the
 * generated glue in gen/dom.c.
 */
#include "bindings/impl.h"
#include "bindings/gen/dom.h"
#include "css/selector.h"
#include "html/parser.h"
#include "html/serializer.h"
#include "layout/layout.h"

static const embi_str k_no_str = {"", 0};

static embi_element *el_of(embi_node *n)
{
    return (embi_element *)n;
}

static embi_str ns_arg(embi_bind_ctx *c, embi_bind_nstr a)
{
    return (a.is_null || a.s.len == 0) ? k_no_str : embi_bind_utf8(c, a.s);
}

/* ------------------------------------------------------------------ names */

embi_js_value embi_impl_Element_get_namespaceURI(embi_bind_ctx *c, embi_node *self)
{
    embi_str ns = embi_el_namespace_uri(el_of(self));
    return ns.len ? embi_bind_utf8_value(c, ns) : EMBI_JS_NULL;
}

embi_js_value embi_impl_Element_get_prefix(embi_bind_ctx *c, embi_node *self)
{
    embi_element *e = el_of(self);
    return e->prefix ? embi_bind_utf8_value(c, embi_atom_str(e->prefix)) : EMBI_JS_NULL;
}

embi_dstr embi_impl_Element_get_localName(embi_bind_ctx *c, embi_node *self)
{
    return embi_bind_tmp_utf8(c, embi_atom_str(self->name));
}

embi_dstr embi_impl_Element_get_tagName(embi_bind_ctx *c, embi_node *self)
{
    embi_element *e = el_of(self);
    embi_str local = embi_atom_str(self->name);
    embi_str prefix = e->prefix ? embi_atom_str(e->prefix) : k_no_str;
    uint32_t n = prefix.len ? prefix.len + 1 + local.len : local.len;
    char *buf = embi_bind_alloc(c, (size_t)n + 1);
    uint32_t o = 0;
    if (prefix.len) {
        SDL_memcpy(buf, prefix.ptr, prefix.len);
        buf[prefix.len] = ':';
        o = prefix.len + 1;
    }
    if (local.len) {
        SDL_memcpy(buf + o, local.ptr, local.len);
    }
    if (self->extra == EMBI_NS_HTML && self->doc->is_html) {
        for (uint32_t i = 0; i < n; i++) {
            if (buf[i] >= 'a' && buf[i] <= 'z') {
                buf[i] = (char)(buf[i] - 'a' + 'A');
            }
        }
    }
    return embi_bind_tmp_utf8(c, (embi_str){buf, n});
}

embi_js_value embi_impl_Element_get_classList(embi_bind_ctx *c, embi_node *self)
{
    return embi_impl_tokenlist_new(c, embi_impl_node_rec(c, self), EMBI_STR("class"));
}

embi_js_value embi_impl_Element_get_attributes(embi_bind_ctx *c, embi_node *self)
{
    return embi_impl_attrmap_new(c, embi_impl_node_rec(c, self));
}

/* ------------------------------------------------------------------ attributes */

bool embi_impl_Element_hasAttributes(embi_bind_ctx *c, embi_node *self)
{
    (void)c;
    return embi_el_attr_count(el_of(self)) != 0;
}

embi_bind_seq embi_impl_Element_getAttributeNames(embi_bind_ctx *c, embi_node *self)
{
    embi_element *e = el_of(self);
    uint32_t n = embi_el_attr_count(e);
    embi_dstr *names = (embi_dstr *)embi_bind_alloc(c, (size_t)n * sizeof *names + 1);
    for (uint32_t i = 0; i < n; i++) {
        const embi_attr *a = embi_el_attr_at(e, i);
        embi_str local = embi_atom_str(a->name);
        if (a->prefix) {
            embi_str p = embi_atom_str(a->prefix);
            char *buf = embi_bind_alloc(c, (size_t)p.len + 1 + local.len + 1);
            SDL_memcpy(buf, p.ptr, p.len);
            buf[p.len] = ':';
            SDL_memcpy(buf + p.len + 1, local.ptr, local.len);
            names[i] = embi_bind_tmp_utf8(c, (embi_str){buf, p.len + 1 + local.len});
        } else {
            names[i] = embi_bind_tmp_utf8(c, local);
        }
    }
    return (embi_bind_seq){names, n};
}

embi_js_value embi_impl_Element_getAttribute(embi_bind_ctx *c, embi_node *self, embi_dstr a0)
{
    const embi_attr *a = embi_el_get_attribute(el_of(self), embi_bind_utf8(c, a0));
    return a ? embi_bind_dstr_value(c, a->value) : EMBI_JS_NULL;
}

embi_js_value embi_impl_Element_getAttributeNS(embi_bind_ctx *c, embi_node *self, embi_bind_nstr a0, embi_dstr a1)
{
    embi_str ns = ns_arg(c, a0);
    const embi_attr *a = embi_el_get_attribute_ns(el_of(self), ns.len != 0, ns, embi_bind_utf8(c, a1));
    return a ? embi_bind_dstr_value(c, a->value) : EMBI_JS_NULL;
}

embi_dom_err embi_impl_Element_setAttribute(embi_bind_ctx *c, embi_node *self, embi_dstr a0, embi_dstr a1)
{
    return embi_el_set_attribute(el_of(self), embi_bind_utf8(c, a0), a1);
}

embi_dom_err embi_impl_Element_setAttributeNS(embi_bind_ctx *c, embi_node *self, embi_bind_nstr a0,
                                              embi_dstr a1, embi_dstr a2)
{
    embi_str ns = ns_arg(c, a0);
    return embi_el_set_attribute_ns(el_of(self), ns.len != 0, ns, embi_bind_utf8(c, a1), a2);
}

void embi_impl_Element_removeAttribute(embi_bind_ctx *c, embi_node *self, embi_dstr a0)
{
    (void)embi_el_remove_attribute(el_of(self), embi_bind_utf8(c, a0));
}

void embi_impl_Element_removeAttributeNS(embi_bind_ctx *c, embi_node *self, embi_bind_nstr a0, embi_dstr a1)
{
    embi_str ns = ns_arg(c, a0);
    (void)embi_el_remove_attribute_ns(el_of(self), ns.len != 0, ns, embi_bind_utf8(c, a1));
}

embi_dom_err embi_impl_Element_toggleAttribute_0(embi_bind_ctx *c, embi_node *self, embi_dstr a0, bool *out)
{
    return embi_el_toggle_attribute(el_of(self), embi_bind_utf8(c, a0), false, false, out);
}

embi_dom_err embi_impl_Element_toggleAttribute_1(embi_bind_ctx *c, embi_node *self, embi_dstr a0, bool a1,
                                                 bool *out)
{
    return embi_el_toggle_attribute(el_of(self), embi_bind_utf8(c, a0), true, a1, out);
}

bool embi_impl_Element_hasAttribute(embi_bind_ctx *c, embi_node *self, embi_dstr a0)
{
    return embi_el_has_attribute(el_of(self), embi_bind_utf8(c, a0));
}

bool embi_impl_Element_hasAttributeNS(embi_bind_ctx *c, embi_node *self, embi_bind_nstr a0, embi_dstr a1)
{
    embi_str ns = ns_arg(c, a0);
    return embi_el_has_attribute_ns(el_of(self), ns.len != 0, ns, embi_bind_utf8(c, a1));
}

embi_node *embi_impl_Element_getAttributeNode(embi_bind_ctx *c, embi_node *self, embi_dstr a0)
{
    const embi_attr *a = embi_el_get_attribute(el_of(self), embi_bind_utf8(c, a0));
    return a ? &embi_impl_attr_for(c, embi_impl_node_rec(c, self), a)->base : nullptr;
}

embi_node *embi_impl_Element_getAttributeNodeNS(embi_bind_ctx *c, embi_node *self, embi_bind_nstr a0, embi_dstr a1)
{
    embi_str ns = ns_arg(c, a0);
    const embi_attr *a = embi_el_get_attribute_ns(el_of(self), ns.len != 0, ns, embi_bind_utf8(c, a1));
    return a ? &embi_impl_attr_for(c, embi_impl_node_rec(c, self), a)->base : nullptr;
}

embi_dom_err embi_impl_Element_setAttributeNode(embi_bind_ctx *c, embi_node *self, embi_node *a0, embi_node **out)
{
    return embi_impl_set_attr_node(c, self, a0, out);
}

embi_dom_err embi_impl_Element_setAttributeNodeNS(embi_bind_ctx *c, embi_node *self, embi_node *a0, embi_node **out)
{
    return embi_impl_set_attr_node(c, self, a0, out);
}

embi_dom_err embi_impl_Element_removeAttributeNode(embi_bind_ctx *c, embi_node *self, embi_node *a0, embi_node **out)
{
    (void)c;
    embi_attr_node *an = (embi_attr_node *)a0;
    embi_element *el = el_of(self);
    if (an->owner != el) {
        return EMBI_DOM_ERR_NOT_FOUND;
    }
    embi_str ln = embi_atom_str(an->local);
    if (an->ns == EMBI_NS_NULL) {
        (void)embi_el_remove_attribute_ns(el, false, EMBI_STR(""), ln);
    } else {
        (void)embi_el_remove_attribute_ns(el, true, embi_dom_ns_uri(an->ns, an->ns_uri), ln);
    }
    *out = a0;
    return EMBI_DOM_OK;
}

/* ------------------------------------------------------------------ selectors */

static const embi_sel_list *parse_selectors(embi_bind_ctx *c, embi_dstr s, embi_dom_err *err)
{
    embi_str text = embi_bind_utf8(c, s);
    const embi_sel_list *l = embi_sel_parse_text(&c->arena, text, nullptr);
    if (!l) {
        char *msg = embi_bind_alloc(c, (size_t)text.len + 48);
        SDL_snprintf(msg, (size_t)text.len + 48, "'%.*s' is not a valid selector.", (int)text.len, text.ptr);
        *err = embi_impl_throw(c, "SyntaxError", msg);
    }
    return l;
}

/* The part of the tree under root a query of l has to look at. When l is one selector and a compound of it joined to the
 * subject by descendant and child combinators only names an id that one element of the document bears (ids compare as
 * written outside quirks mode), every match is that element or in its subtree: the query looks there. *only: the subject
 * compound names the id, that element is the one candidate. Otherwise root itself (the whole subtree). */
static embi_node *query_scope(embi_bind_ctx *c, embi_node *root, const embi_sel_list *l, bool *only)
{
    *only = false;
    embi_document *doc = root->doc;
    if (l->n != 1 || doc->quirks != EMBI_QUIRKS_NONE) {
        return root;
    }
    const embi_sel_complex *x = &l->items[0];
    for (uint32_t k = x->nc; k-- > 0;) {
        const embi_sel_compound *cp = &x->comp[k];
        for (uint32_t i = 0; i < cp->n; i++) {
            if (cp->ss[i].kind != EMBI_SS_ID) {
                continue;
            }
            embi_element *s = embi_document_unique_id(doc, cp->ss[i].name);
            if (s == nullptr) {
                return root;
            }
            /* the element must be strictly below root (the query never returns root itself; a root out of the document never
             * has it below) */
            const embi_node *p = s->base.parent;
            while (p != nullptr && p != root) {
                p = p->parent;
            }
            if (p == nullptr) {
                return root;
            }
            c->query_scoped++;
            *only = k == x->nc - 1;
            return &s->base;
        }
        if (k == 0 || (x->comb[k] != EMBI_SC_DESC && x->comb[k] != EMBI_SC_CHILD)) {
            break;
        }
    }
    return root;
}

embi_dom_err embi_impl_query_first(embi_bind_ctx *c, embi_node *root, embi_element *scope,
                                   embi_dstr selectors, embi_node **out)
{
    embi_dom_err err = EMBI_DOM_OK;
    const embi_sel_list *l = parse_selectors(c, selectors, &err);
    if (!l) {
        return err;
    }
    embi_sel_ctx sc;
    embi_sel_ctx_init(&sc, scope, nullptr);
    *out = nullptr;
    bool only = false;
    embi_node *top = query_scope(c, root, l, &only);
    if (only) {
        if (embi_sel_match_list(l, (embi_element *)top, &sc)) {
            *out = top;
        }
        embi_sel_ctx_free(&sc);
        return EMBI_DOM_OK;
    }
    root = top;
    for (embi_node *n = embi_next_in_tree(root, root); n; n = embi_next_in_tree(root, n)) {
        if (n->type == EMBI_NODE_ELEMENT && embi_sel_match_list(l, (embi_element *)n, &sc)) {
            *out = n;
            break;
        }
    }
    embi_sel_ctx_free(&sc);
    return EMBI_DOM_OK;
}

embi_dom_err embi_impl_query_all(embi_bind_ctx *c, embi_node *root, embi_element *scope,
                                 embi_dstr selectors, embi_js_value *out)
{
    embi_dom_err err = EMBI_DOM_OK;
    const embi_sel_list *l = parse_selectors(c, selectors, &err);
    if (!l) {
        return err;
    }
    embi_sel_ctx sc;
    embi_sel_ctx_init(&sc, scope, nullptr);
    embi_node **found = nullptr;
    uint32_t n = 0, cap = 0;
    bool only = false;
    embi_node *top = query_scope(c, root, l, &only);
    /* only: the one candidate is top; else the subtree of top, which is root's or inside it */
    for (embi_node *k = only ? top : embi_next_in_tree(top, top); k; k = only ? nullptr : embi_next_in_tree(top, k)) {
        if (k->type == EMBI_NODE_ELEMENT && embi_sel_match_list(l, (embi_element *)k, &sc)) {
            if (n == cap) {
                uint32_t ncap = cap ? cap * 2 : 16;
                embi_node **nf = (embi_node **)embi_bind_alloc(c, (size_t)ncap * sizeof *nf);
                if (n) {
                    SDL_memcpy(nf, found, (size_t)n * sizeof *nf);
                }
                found = nf;
                cap = ncap;
            }
            found[n++] = k;
        }
    }
    embi_sel_ctx_free(&sc);
    *out = embi_impl_nodelist_static(c, found, n);
    return EMBI_DOM_OK;
}

embi_dom_err embi_impl_matches(embi_bind_ctx *c, embi_element *el, embi_dstr selectors, bool *out)
{
    embi_dom_err err = EMBI_DOM_OK;
    const embi_sel_list *l = parse_selectors(c, selectors, &err);
    if (!l) {
        return err;
    }
    embi_sel_ctx sc;
    embi_sel_ctx_init(&sc, el, nullptr);
    *out = embi_sel_match_list(l, el, &sc);
    embi_sel_ctx_free(&sc);
    return EMBI_DOM_OK;
}

embi_dom_err embi_impl_closest(embi_bind_ctx *c, embi_element *el, embi_dstr selectors, embi_node **out)
{
    embi_dom_err err = EMBI_DOM_OK;
    const embi_sel_list *l = parse_selectors(c, selectors, &err);
    if (!l) {
        return err;
    }
    embi_sel_ctx sc;
    embi_sel_ctx_init(&sc, el, nullptr);
    *out = nullptr;
    for (embi_node *n = &el->base; n && n->type == EMBI_NODE_ELEMENT; n = n->parent) {
        if (embi_sel_match_list(l, (embi_element *)n, &sc)) {
            *out = n;
            break;
        }
    }
    embi_sel_ctx_free(&sc);
    return EMBI_DOM_OK;
}

embi_dom_err embi_impl_Element_closest(embi_bind_ctx *c, embi_node *self, embi_dstr a0, embi_node **out)
{
    return embi_impl_closest(c, el_of(self), a0, out);
}

embi_dom_err embi_impl_Element_matches(embi_bind_ctx *c, embi_node *self, embi_dstr a0, bool *out)
{
    return embi_impl_matches(c, el_of(self), a0, out);
}

embi_dom_err embi_impl_Element_webkitMatchesSelector(embi_bind_ctx *c, embi_node *self, embi_dstr a0, bool *out)
{
    return embi_impl_matches(c, el_of(self), a0, out);
}

/* ------------------------------------------------------------------ collections */

embi_js_value embi_impl_Element_getElementsByTagName(embi_bind_ctx *c, embi_node *self, embi_dstr a0)
{
    return embi_impl_coll_new(c, EMBI_COLL_TAG, self, embi_bind_utf8(c, a0), k_no_str, false);
}

embi_js_value embi_impl_Element_getElementsByTagNameNS(embi_bind_ctx *c, embi_node *self, embi_bind_nstr a0,
                                                       embi_dstr a1)
{
    return embi_impl_coll_new(c, EMBI_COLL_TAG_NS, self, a0.is_null ? k_no_str : embi_bind_utf8(c, a0.s),
                              embi_bind_utf8(c, a1), !a0.is_null);
}

embi_js_value embi_impl_Element_getElementsByClassName(embi_bind_ctx *c, embi_node *self, embi_dstr a0)
{
    return embi_impl_coll_new(c, EMBI_COLL_CLASS, self, embi_bind_utf8(c, a0), k_no_str, false);
}

/* ------------------------------------------------------------------ HTML fragments */

/* The context element for parsing relative to node (a fragment parent or a missing element
 * uses a temporary body element, returned in *temp). */
static embi_element *fragment_context(embi_bind_ctx *c, embi_node *node, embi_node **temp)
{
    (void)c;
    *temp = nullptr;
    if (node->type == EMBI_NODE_ELEMENT &&
        !(node->doc->is_html && node->extra == EMBI_NS_HTML && node->name == EMBI_ATOM_html)) {
        return (embi_element *)node;
    }
    embi_element *body = nullptr;
    if (embi_dom_create_element(node->doc, EMBI_STR("body"), &body) != EMBI_DOM_OK) {
        return nullptr;
    }
    *temp = &body->base;
    return body;
}

static embi_node *parse_html(embi_bind_ctx *c, embi_element *context, embi_dstr html)
{
    embi_html_parser_config cfg = {.scripting = true};
    return embi_html_parse_fragment(context, embi_bind_utf8(c, html), &cfg);
}

/* The fragments of the markup innerHTML was set to lately. A page that builds the rows of a list sets the same few strings
 * again and again (the icons of the rows): the fragment of a string is parsed once and cloned after that. Only a fragment
 * whose parse a clone reproduces is kept: its context element parses as the body does (frag_context_plain), and it holds text,
 * comments and elements of a fixed list (frag_plain), none of which the parser treats in a way a copy does not (no script,
 * style, template, form-associated or custom element, no event handler or is attribute). Its nodes are the document's: the
 * cache holds the fragment, which never has a parent, and gives a deep copy of it. */
enum { FRAG_SLOTS = 16, FRAG_MAX_TEXT = 4096 };

typedef struct frag_slot {
    uint64_t hash;
    char *text;  /* the markup (UTF-8), nullptr when the slot is empty */
    uint32_t len;
    uint8_t ctx_ns;
    embi_atom ctx_name;
    embi_node *frag;
} frag_slot;

typedef struct frag_cache {
    frag_slot slot[FRAG_SLOTS];
    uint32_t next; /* the slot the next fragment kept replaces */
} frag_cache;

void embi_impl_frag_cache_free(embi_bind_ctx *c)
{
    frag_cache *fc = c->frag_cache;
    if (fc == nullptr) {
        return;
    }
    for (uint32_t i = 0; i < FRAG_SLOTS; i++) {
        if (fc->slot[i].text != nullptr) {
            embi_free(fc->slot[i].text, fc->slot[i].len + 1u);
        }
    }
    embi_free(fc, sizeof *fc);
    c->frag_cache = nullptr;
}

static bool name_in(embi_atom a, const char *const *names)
{
    embi_str s = embi_atom_str(a);
    for (uint32_t i = 0; names[i] != nullptr; i++) {
        size_t n = SDL_strlen(names[i]);
        if (n == s.len && SDL_memcmp(names[i], s.ptr, n) == 0) {
            return true;
        }
    }
    return false;
}

/* HTML elements the parser makes as a clone does: no insertion mode of their own, no form owner, no special content model,
 * nothing done when they are created or inserted. */
static const char *const k_frag_html[] = {"div", "span", "p", "b", "i", "em", "strong", "small", "br", "code", "kbd", "u", "s",
                                          "sub", "sup", "mark", "abbr", "cite", "q", "dfn", "var", "samp", "wbr", nullptr};
/* SVG elements likewise (the shapes and their containers and paint servers). */
static const char *const k_frag_svg[] = {"svg", "g", "path", "circle", "ellipse", "rect", "line", "polyline", "polygon", "defs",
                                         "linearGradient", "radialGradient", "stop", "clipPath", "mask", "symbol", "title", "desc",
                                         "text", "tspan", nullptr};

/* A context element under which the markup parses as it does under the body (the insertion mode of the reset is "in body",
 * the tokenizer starts in the data state). */
static bool frag_context_plain(const embi_bind_ctx *c, const embi_element *el)
{
    static const char *const ctx[] = {"div", "span", "p", "li", "section", "article", "header", "footer", "nav", "aside",
                                      "main", "b", "i", "em", "strong", "small", "label", "code", nullptr};
    return el->base.doc == c->doc && el->base.doc->is_html && el->base.extra == EMBI_NS_HTML && name_in(el->base.name, ctx);
}

static bool frag_plain(const embi_node *frag)
{
    for (const embi_node *n = embi_next_in_tree(frag, frag); n != nullptr; n = embi_next_in_tree(frag, n)) {
        if (n->type == EMBI_NODE_TEXT || n->type == EMBI_NODE_COMMENT) {
            continue;
        }
        if (n->type != EMBI_NODE_ELEMENT) {
            return false;
        }
        const embi_element *el = (const embi_element *)n;
        if (el->prefix != 0 || !((n->extra == EMBI_NS_HTML && name_in(n->name, k_frag_html)) ||
                                 (n->extra == EMBI_NS_SVG && name_in(n->name, k_frag_svg)))) {
            return false;
        }
        uint32_t na = embi_el_attr_count(el);
        for (uint32_t i = 0; i < na; i++) {
            embi_str an = embi_atom_str(embi_el_attr_at(el, i)->name);
            bool handler = an.len >= 2 && (an.ptr[0] == 'o' || an.ptr[0] == 'O') && (an.ptr[1] == 'n' || an.ptr[1] == 'N');
            if (handler || (an.len == 2 && SDL_strncasecmp(an.ptr, "is", 2) == 0)) {
                return false;
            }
        }
    }
    return true;
}

/* The fragment of html under context: a copy of a kept one, or parsed (and kept when frag_plain). */
static embi_node *parse_html_kept(embi_bind_ctx *c, embi_element *context, embi_dstr html)
{
    embi_str text = embi_bind_utf8(c, html);
    embi_html_parser_config cfg = {.scripting = true};
    if (text.len > FRAG_MAX_TEXT || !frag_context_plain(c, context)) {
        return embi_html_parse_fragment(context, text, &cfg);
    }
    uint64_t h = embi_hash_bytes(text.ptr, text.len, ((uint64_t)context->base.name << 8) ^ context->base.extra);
    frag_cache *fc = c->frag_cache;
    if (fc != nullptr) {
        for (uint32_t i = 0; i < FRAG_SLOTS; i++) {
            const frag_slot *z = &fc->slot[i];
            if (z->text != nullptr && z->hash == h && z->len == text.len && z->ctx_name == context->base.name &&
                z->ctx_ns == context->base.extra &&
                SDL_memcmp(z->text, text.ptr, text.len) == 0) {
                c->frag_hits++;
                return embi_clone_node(z->frag, true);
            }
        }
    }
    embi_node *frag = embi_html_parse_fragment(context, text, &cfg);
    c->frag_misses++;
    if (frag == nullptr || !frag_plain(frag)) {
        return frag;
    }
    if (fc == nullptr) {
        fc = embi_calloc(1, sizeof *fc);
        c->frag_cache = fc;
    }
    frag_slot *z = &fc->slot[fc->next];
    fc->next = (fc->next + 1u) % FRAG_SLOTS;
    if (z->text != nullptr) {
        embi_free(z->text, z->len + 1u);
        embi_destroy_detached(z->frag);
    }
    z->text = embi_alloc(text.len + 1u);
    if (text.len > 0) {
        SDL_memcpy(z->text, text.ptr, text.len);
    }
    z->text[text.len] = '\0';
    z->len = (uint32_t)text.len;
    z->hash = h;
    z->ctx_name = context->base.name;
    z->ctx_ns = (uint8_t)context->base.extra;
    z->frag = embi_clone_node(frag, true);
    return frag;
}

static embi_dstr serialize(embi_bind_ctx *c, embi_node *n, bool children)
{
    embi_sb sb = {0};
    if (children) {
        embi_html_serialize_children(n, true, &sb);
    } else {
        embi_html_serialize_node(n, true, &sb);
    }
    embi_dstr d = embi_bind_tmp_utf8(c, (embi_str){sb.data ? sb.data : "", sb.len});
    embi_sb_free(&sb);
    return d;
}

embi_dom_err embi_impl_Element_get_innerHTML(embi_bind_ctx *c, embi_node *self, embi_dstr *out)
{
    *out = serialize(c, self, true);
    return EMBI_DOM_OK;
}

embi_dom_err embi_impl_Element_set_innerHTML(embi_bind_ctx *c, embi_node *self, embi_dstr a0)
{
    embi_node *target = self;
    if (self->extra == EMBI_NS_HTML && self->name == EMBI_ATOM_template) {
        target = embi_template_contents(el_of(self));
    }
    if (a0.len == 0) {
        return embi_replace_all(target, nullptr);
    }
    embi_node *frag = parse_html_kept(c, el_of(self), a0);
    if (!frag) {
        return embi_impl_throw(c, "SyntaxError", "The HTML could not be parsed.");
    }
    embi_dom_err e = embi_replace_all(target, frag);
    embi_destroy_detached(frag);
    return e;
}

embi_dom_err embi_impl_Element_get_outerHTML(embi_bind_ctx *c, embi_node *self, embi_dstr *out)
{
    *out = serialize(c, self, false);
    return EMBI_DOM_OK;
}

embi_dom_err embi_impl_Element_set_outerHTML(embi_bind_ctx *c, embi_node *self, embi_dstr a0)
{
    embi_node *parent = self->parent;
    if (!parent) {
        return EMBI_DOM_OK;
    }
    if (parent->type == EMBI_NODE_DOCUMENT) {
        return embi_impl_throw(c, "NoModificationAllowedError",
                               "Modifications are not allowed for this document.");
    }
    embi_node *temp;
    embi_element *ctx = fragment_context(c, parent, &temp);
    if (!ctx) {
        return EMBI_DOM_ERR_NOT_SUPPORTED;
    }
    embi_node *frag = parse_html(c, ctx, a0);
    if (!frag) {
        if (temp) {
            embi_destroy_detached(temp);
        }
        return embi_impl_throw(c, "SyntaxError", "The HTML could not be parsed.");
    }
    embi_dom_err e = embi_replace_child(parent, frag, self);
    embi_destroy_detached(frag);
    if (temp) {
        embi_destroy_detached(temp);
    }
    return e;
}

/* The insertion point of insertAdjacent*: false when there is none (beforebegin without a
 * parent). */
static embi_dom_err adjacent_point(embi_bind_ctx *c, embi_node *self, embi_dstr where, embi_node **parent,
                                   embi_node **before, bool *ok)
{
    embi_str w = embi_bind_utf8(c, where);
    *ok = true;
    if (embi_str_ieq(w, EMBI_STR("beforebegin"))) {
        *parent = self->parent;
        *before = self;
        *ok = *parent != nullptr;
    } else if (embi_str_ieq(w, EMBI_STR("afterbegin"))) {
        *parent = self;
        *before = self->first_child;
    } else if (embi_str_ieq(w, EMBI_STR("beforeend"))) {
        *parent = self;
        *before = nullptr;
    } else if (embi_str_ieq(w, EMBI_STR("afterend"))) {
        *parent = self->parent;
        *before = self->next;
        *ok = *parent != nullptr;
    } else {
        return embi_impl_throw(c, "SyntaxError",
                               "The value provided is not one of 'beforebegin', 'afterbegin', 'beforeend', or 'afterend'.");
    }
    return EMBI_DOM_OK;
}

embi_dom_err embi_impl_Element_insertAdjacentElement(embi_bind_ctx *c, embi_node *self, embi_dstr a0,
                                                     embi_node *a1, embi_node **out)
{
    embi_node *parent = nullptr, *before = nullptr;
    bool ok;
    embi_dom_err e = adjacent_point(c, self, a0, &parent, &before, &ok);
    if (e != EMBI_DOM_OK) {
        return e;
    }
    *out = nullptr;
    if (!ok) {
        return EMBI_DOM_OK;
    }
    e = embi_pre_insert(parent, a1, before);
    if (e == EMBI_DOM_OK) {
        *out = a1;
    }
    return e;
}

embi_dom_err embi_impl_Element_insertAdjacentText(embi_bind_ctx *c, embi_node *self, embi_dstr a0, embi_dstr a1)
{
    embi_node *parent = nullptr, *before = nullptr;
    bool ok;
    embi_dom_err e = adjacent_point(c, self, a0, &parent, &before, &ok);
    if (e != EMBI_DOM_OK || !ok) {
        return e;
    }
    embi_chardata *t = embi_new_text(self->doc, a1);
    e = embi_pre_insert(parent, &t->base, before);
    if (e != EMBI_DOM_OK) {
        embi_destroy_detached(&t->base);
    }
    return e;
}

embi_dom_err embi_impl_Element_insertAdjacentHTML(embi_bind_ctx *c, embi_node *self, embi_dstr a0, embi_dstr a1)
{
    embi_node *parent = nullptr, *before = nullptr;
    bool ok;
    embi_dom_err e = adjacent_point(c, self, a0, &parent, &before, &ok);
    if (e != EMBI_DOM_OK) {
        return e;
    }
    if (!ok) {
        return embi_impl_throw(c, "NoModificationAllowedError", "The element has no parent.");
    }
    embi_node *context_node = (parent == self) ? self : parent;
    if (context_node->type == EMBI_NODE_DOCUMENT) {
        return embi_impl_throw(c, "NoModificationAllowedError",
                               "Modifications are not allowed for this document.");
    }
    embi_node *temp;
    embi_element *ctx = fragment_context(c, context_node, &temp);
    if (!ctx) {
        return EMBI_DOM_ERR_NOT_SUPPORTED;
    }
    embi_node *frag = parse_html(c, ctx, a1);
    if (!frag) {
        if (temp) {
            embi_destroy_detached(temp);
        }
        return embi_impl_throw(c, "SyntaxError", "The HTML could not be parsed.");
    }
    embi_node *dest = parent;
    if (dest->type == EMBI_NODE_ELEMENT && dest->extra == EMBI_NS_HTML && dest->name == EMBI_ATOM_template) {
        dest = embi_template_contents(el_of(dest));
        before = nullptr;
    }
    e = embi_pre_insert(dest, frag, before);
    embi_destroy_detached(frag);
    if (temp) {
        embi_destroy_detached(temp);
    }
    return e;
}

/* ------------------------------------------------------------------ geometry */

static embi_layout_engine *layout_ready(embi_bind_ctx *c)
{
    embi_layout_engine *e = embi_bind_layout(c);
    if (e && !embi_layout_document(e, c->doc)) {
        return nullptr;
    }
    return e;
}

embi_js_value embi_impl_Element_getClientRects(embi_bind_ctx *c, embi_node *self)
{
    embi_layout_engine *e = layout_ready(c);
    embi_rectf rects[64];
    uint32_t n = e ? embi_layout_painted_rects_xf(e, el_of(self), rects, 64) : 0;
    n = n < 64 ? n : 64;
    double sx = 0.0, sy = 0.0;
    embi_impl_root_offset(c, &sx, &sy);
    double sr[4];
    if (n == 0 && embi_impl_svg_client_bbox(c, self, sr)) {
        rects[0] = (embi_rectf){(float)(sr[0] + sx), (float)(sr[1] + sy), (float)(sr[2] - sr[0]), (float)(sr[3] - sr[1])};
        n = 1;
    }
    double *d = (double *)embi_bind_alloc(c, (size_t)n * 4 * sizeof *d + 8);
    for (uint32_t i = 0; i < n; i++) {
        d[i * 4 + 0] = (double)rects[i].x - sx;
        d[i * 4 + 1] = (double)rects[i].y - sy;
        d[i * 4 + 2] = (double)rects[i].w;
        d[i * 4 + 3] = (double)rects[i].h;
    }
    return embi_impl_rectlist_new(c, d, n);
}

embi_js_value embi_impl_Element_getBoundingClientRect(embi_bind_ctx *c, embi_node *self)
{
    embi_layout_engine *e = layout_ready(c);
    embi_rectf r = {0, 0, 0, 0};
    if (!e || !embi_layout_painted_box_xf(e, el_of(self), &r)) {
        double sr[4];
        if (embi_impl_svg_client_bbox(c, self, sr)) {
            return embi_impl_rect_new(c, sr[0], sr[1], sr[2] - sr[0], sr[3] - sr[1]);
        }
        r = (embi_rectf){0, 0, 0, 0};
        return embi_impl_rect_new(c, 0, 0, 0, 0);
    }
    double sx = 0.0, sy = 0.0;
    embi_impl_root_offset(c, &sx, &sy);
    return embi_impl_rect_new(c, (double)r.x - sx, (double)r.y - sy, (double)r.w, (double)r.h);
}

/* CSSOM View: scrollIntoView(arg). A boolean is block start (true) or end (false) with inline nearest; a dictionary gives
 * block (default start) and inline (default nearest); behavior is not animated (impl_scroll.c). */
void embi_impl_Element_scrollIntoView(embi_bind_ctx *c, embi_node *self, embi_bind_union a0)
{
    int block = EMBI_ENUM_ScrollLogicalPosition_start, inl = EMBI_ENUM_ScrollLogicalPosition_nearest;
    if (a0.kind == 1) {
        block = a0.u.b ? EMBI_ENUM_ScrollLogicalPosition_start : EMBI_ENUM_ScrollLogicalPosition_end;
    } else if (a0.kind == 2 && a0.u.ptr != nullptr) {
        const embi_dict_ScrollIntoViewOptions *o = a0.u.ptr;
        block = o->block;
        inl = o->inline_;
    }
    if (self == nullptr || self->type != EMBI_NODE_ELEMENT) {
        return;
    }
    embi_impl_scroll_into_view(c, el_of(self), block, inl);
}

static bool is_scrolling_element(embi_bind_ctx *c, embi_node *self)
{
    embi_element *root = embi_document_element(c->doc);
    return root && (&root->base == self);
}

/* The scroll offsets of a scroll container element other than the viewport's (the host reads them from its fragment). The
 * layout is brought up to date first, so an offset set right after a style change lands on the new fragment. */
static bool el_scroll(embi_bind_ctx *c, embi_node *self, bool set, double *x, double *y)
{
    if (self == nullptr || self->type != EMBI_NODE_ELEMENT || c->host.scroll_el == nullptr || layout_ready(c) == nullptr) {
        return false;
    }
    return c->host.scroll_el(c->host.user, (embi_element *)self, set, x, y);
}

double embi_impl_Element_get_scrollTop(embi_bind_ctx *c, embi_node *self)
{
    double x = 0.0, y = 0.0;
    if (is_scrolling_element(c, self)) {
        embi_impl_root_offset(c, &x, &y);
        return y;
    }
    if (el_scroll(c, self, false, &x, &y)) {
        return y;
    }
    return 0.0;
}

void embi_impl_Element_set_scrollTop(embi_bind_ctx *c, embi_node *self, double a0)
{
    double x = 0.0, y = 0.0;
    if (is_scrolling_element(c, self)) {
        embi_impl_root_offset(c, &x, &y);
        embi_impl_scroll_root_to(c, x, a0);
        return;
    }
    if (el_scroll(c, self, false, &x, &y)) {
        y = (a0 != a0 || a0 < 0) ? 0 : a0;
        (void)el_scroll(c, self, true, &x, &y);
    }
}

double embi_impl_Element_get_scrollLeft(embi_bind_ctx *c, embi_node *self)
{
    double x = 0.0, y = 0.0;
    if (is_scrolling_element(c, self)) {
        embi_impl_root_offset(c, &x, &y);
        return x;
    }
    if (el_scroll(c, self, false, &x, &y)) {
        return x;
    }
    return 0.0;
}

void embi_impl_Element_set_scrollLeft(embi_bind_ctx *c, embi_node *self, double a0)
{
    double x = 0.0, y = 0.0;
    if (is_scrolling_element(c, self)) {
        embi_impl_root_offset(c, &x, &y);
        embi_impl_scroll_root_to(c, a0, y);
        return;
    }
    if (el_scroll(c, self, false, &x, &y)) {
        x = (a0 != a0 || a0 < 0) ? 0 : a0;
        (void)el_scroll(c, self, true, &x, &y);
    }
}

int32_t embi_impl_Element_get_scrollWidth(embi_bind_ctx *c, embi_node *self)
{
    embi_layout_engine *e = layout_ready(c);
    float w = 0, h = 0;
    if (e && embi_layout_scroll_size(e, el_of(self), &w, &h)) {
        return (int32_t)(w + 0.5f);
    }
    return 0;
}

int32_t embi_impl_Element_get_scrollHeight(embi_bind_ctx *c, embi_node *self)
{
    embi_layout_engine *e = layout_ready(c);
    float w = 0, h = 0;
    if (e && embi_layout_scroll_size(e, el_of(self), &w, &h)) {
        return (int32_t)(h + 0.5f);
    }
    return 0;
}

int32_t embi_impl_Element_get_clientTop(embi_bind_ctx *c, embi_node *self)
{
    embi_layout_engine *e = layout_ready(c);
    float b[4] = {0}, p[4] = {0}, m[4] = {0};
    if (e && embi_layout_box_edges(e, el_of(self), b, p, m)) {
        return (int32_t)(b[1] + 0.5f);
    }
    return 0;
}

int32_t embi_impl_Element_get_clientLeft(embi_bind_ctx *c, embi_node *self)
{
    embi_layout_engine *e = layout_ready(c);
    float b[4] = {0}, p[4] = {0}, m[4] = {0};
    if (e && embi_layout_box_edges(e, el_of(self), b, p, m)) {
        return (int32_t)(b[0] + 0.5f);
    }
    return 0;
}

int32_t embi_impl_Element_get_clientWidth(embi_bind_ctx *c, embi_node *self)
{
    embi_layout_engine *e = layout_ready(c);
    float w = 0, h = 0;
    if (e && embi_layout_client_size(e, el_of(self), &w, &h)) {
        return (int32_t)(w + 0.5f);
    }
    return 0;
}

int32_t embi_impl_Element_get_clientHeight(embi_bind_ctx *c, embi_node *self)
{
    embi_layout_engine *e = layout_ready(c);
    float w = 0, h = 0;
    if (e && embi_layout_client_size(e, el_of(self), &w, &h)) {
        return (int32_t)(h + 0.5f);
    }
    return 0;
}
