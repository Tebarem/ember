/*
 * Interning of computed values, style groups and styles (W2d). Values are canonicalized by their
 * serialization, so equal computed values share one pointer, and groups and styles are interned by
 * the pointers they hold. Groups, styles and custom property maps are reference counted; the arena that holds the values
 * lives as long as the engine. Animated values live in value blocks (vblock.c), which the groups pointing into them pin.
 */
#include "style_int.h"

#include <stdatomic.h>
#include <string.h>

/* ------------------------------------------------------------------ layout */

embi_layout embi_g_layout;
uint32_t embi_g_prop_at[EMBI_PROP_COUNT];
static_assert(offsetof(struct embi_style, groups) == EMBI_STYLE_GROUPS_AT, "embi_style_value reads the groups at this offset");
static_assert(offsetof(struct embi_style_group, vals) == EMBI_STYLE_GROUP_VALS_AT, "embi_style_value reads the values here");
bool embi_g_layout_built;

static uint32_t group_key_index(const char *name, bool inherited, const char **names,
                                bool *inh, uint32_t count)
{
    for (uint32_t g = 0; g < count; g++) {
        if (inh[g] == inherited && strcmp(names[g], name) == 0) {
            return g;
        }
    }
    return UINT32_MAX;
}

void embi_style_engine_init_layout(void)
{
    if (embi_g_layout_built) {
        return;
    }
    static const char *names[EMBI_STYLE_MAX_GROUPS];
    static bool inh[EMBI_STYLE_MAX_GROUPS];
    uint32_t count = 0;
    uint16_t counts[EMBI_STYLE_MAX_GROUPS] = {0};

    for (uint32_t p = 0; p < EMBI_PROP_COUNT; p++) {
        embi_g_layout.gid[p] = EMBI_STYLE_NO_GROUP;
        embi_g_layout.slot[p] = 0;
    }
    for (uint32_t p = 1; p < EMBI_PROP_COUNT; p++) {
        const embi_prop_info *pi = embi_prop_info_of((embi_prop_id)p);
        if (pi == nullptr || (pi->flags & EMBI_PF_SHORTHAND) != 0 || pi->group == nullptr ||
            embi_prop_is_logical((embi_prop_id)p)) {
            continue;
        }
        bool i = (pi->flags & EMBI_PF_INHERITED) != 0;
        uint32_t g = group_key_index(pi->group, i, names, inh, count);
        if (g == UINT32_MAX) {
            EMBI_ASSERT(count < EMBI_STYLE_MAX_GROUPS);
            names[count] = pi->group;
            inh[count] = i;
            g = count++;
        }
        embi_g_layout.gid[p] = (uint16_t)g;
        embi_g_layout.slot[p] = counts[g];
        counts[g]++;
    }
    embi_g_layout.ngroups = count;
    for (uint32_t g = 0; g < count; g++) {
        embi_g_layout.inherited[g] = inh[g];
        embi_g_layout.inherited_mask |= inh[g] ? 1ull << g : 0;
        embi_g_layout.n[g] = counts[g];
        embi_g_layout.props[g] = embi_calloc(counts[g], sizeof(uint16_t));
    }
    for (uint32_t p = 1; p < EMBI_PROP_COUNT; p++) {
        if (embi_g_layout.gid[p] != EMBI_STYLE_NO_GROUP) {
            embi_g_layout.props[embi_g_layout.gid[p]][embi_g_layout.slot[p]] = (uint16_t)p;
            embi_g_prop_at[p] = ((uint32_t)embi_g_layout.gid[p] + 1u) << 16 | embi_g_layout.slot[p];
        }
    }
    embi_g_layout_built = true;
}


/* ------------------------------------------------------------------ values */

static bool simple_value(const embi_value *v)
{
    switch (v->kind) {
    case EMBI_V_KEYWORD:
    case EMBI_V_NUMBER:
    case EMBI_V_INTEGER:
    case EMBI_V_PERCENT:
    case EMBI_V_LENGTH:
    case EMBI_V_ANGLE:
    case EMBI_V_TIME:
    case EMBI_V_RESOLUTION:
    case EMBI_V_COLOR:
    case EMBI_V_STRING:
    case EMBI_V_URL:
    case EMBI_V_IDENT:
    case EMBI_V_INITIAL:
    case EMBI_V_INHERIT:
    case EMBI_V_UNSET:
    case EMBI_V_REVERT:
    case EMBI_V_REVERT_LAYER:
        return true;
    case EMBI_V_LIST:
        for (uint32_t i = 0; i < v->list.n; i++) {
            const embi_value *it = &v->list.items[i];
            if (it->kind == EMBI_V_LIST || !simple_value(it)) {
                return false;
            }
        }
        return true;
    default:
        return false;
    }
}

struct embi_canon_rec {
    const char *text;
    uint32_t len;
    const embi_value *v;
    uint64_t key;              /* its key in the engine's vtab */
    embi_style_vblock *blk;    /* VARMEM: the value block it is in, nullptr for the engine arena */
    embi_canon_rec *next;      /* the other records of blk */
};

/* Serializes the simple value v and looks it up: the record, or nullptr (*key: its vtab key, *taken: another text holds the
 * key). */
static const embi_canon_rec *canon_lookup(embi_style_engine *e, const embi_value *v, uint64_t *key, bool *taken)
{
    embi_sb_clear(&e->sb);
    embi_value_serialize(&e->sb, v);
    embi_str text = {e->sb.data, e->sb.len};
    uint64_t h = embi_hash_bytes(text.ptr, text.len, 0x5157u);
    uint64_t found = 0;
    *key = h;
    *taken = false;
    if (embi_hashmap_get(&e->vtab, h, &found)) {
        const embi_canon_rec *rec = (const embi_canon_rec *)(uintptr_t)found;
        if (rec->len == text.len && memcmp(rec->text, text.ptr, text.len) == 0) {
            return rec;
        }
        *taken = true; /* a hash collision: the value stays uncanonical. Practically unreachable. */
    }
    return nullptr;
}

/* A record for the text in e->sb (canon_lookup's) and nv, in arena a. */
static embi_canon_rec *canon_add(embi_style_engine *e, embi_arena *a, const embi_value *nv, uint64_t key,
                                 embi_style_vblock *blk)
{
    embi_canon_rec *rec = embi_arena_alloc(a, sizeof *rec, 8);
    rec->text = embi_style_copy_str(a, (embi_str){e->sb.data, e->sb.len}).ptr;
    rec->len = e->sb.len;
    rec->v = nv;
    rec->key = key;
    rec->blk = blk;
    rec->next = nullptr;
    embi_hashmap_put(&e->vtab, key, (uint64_t)(uintptr_t)rec);
    return rec;
}

const embi_value *embi_style_canon(embi_style_engine *e, const embi_value *v)
{
    if (!simple_value(v)) {
        embi_value *nv = embi_arena_alloc(&e->arena, sizeof *nv, 8);
        *nv = *v;
        return nv;
    }
    uint64_t h = 0;
    bool taken = false;
    const embi_canon_rec *found = canon_lookup(e, v, &h, &taken);
    if (found != nullptr) {
        if (found->blk != nullptr) {
            embi_style_vblock_keep(found->blk); /* VARMEM: a permanent holder now points into the block */
        }
        return found->v;
    }
    embi_value *nv = embi_arena_alloc(&e->arena, sizeof *nv, 8);
    *nv = *v;
    if (!taken) {
        (void)canon_add(e, &e->arena, nv, h, nullptr);
    }
    return nv;
}

const embi_value *embi_style_canon_vol(embi_style_engine *e, const embi_value *v, embi_style_vblock *into, bool deep,
                                       embi_style_vblock **blk)
{
    bool simple = simple_value(v);
    uint64_t h = 0;
    bool taken = false;
    if (simple) {
        const embi_canon_rec *found = canon_lookup(e, v, &h, &taken);
        if (found != nullptr) {
            *blk = found->blk;
            return found->v;
        }
    }
    embi_style_vblock *b = into != nullptr ? into : embi_style_vblock_open_var(e, 256);
    embi_arena *a = embi_style_vblock_arena(b);
    embi_value *nv = embi_arena_alloc(a, sizeof *nv, 8);
    if (deep) {
        embi_value_copy(a, v, nv);
    } else {
        *nv = *v;
    }
    if (simple && !taken) {
        /* e->sb still holds the text: embi_value_copy does not serialize */
        embi_canon_rec *rec = canon_add(e, a, nv, h, b);
        rec->next = b->canon;
        b->canon = rec;
    }
    if (into == nullptr) {
        /* the running cascade holds the new block instead of the caller: it goes with the cascade's holds unless a group
         * pins it by then */
        embi_style_vblock_seal(e, b);
        embi_style_vblock_hold(e, b);
        embi_style_vblock_drop(e, b);
    }
    *blk = b;
    return nv;
}

void embi_style_canon_forget(embi_style_engine *e, embi_style_vblock *b)
{
    for (embi_canon_rec *r = b->canon; r != nullptr; r = r->next) {
        (void)embi_hashmap_remove_if(&e->vtab, r->key, (uint64_t)(uintptr_t)r);
    }
    b->canon = nullptr;
}

/* The canonical copy of a token list (cust_canon, below), counted by the map entries that hold it. */
typedef struct embi_cvrec {
    uint32_t refs; /* map entries that hold it */
    uint32_t n;
    uint64_t key;  /* its key in cvtab */
    size_t bytes;
    embi_css_cv cv[];
} embi_cvrec;

static embi_cvrec *cvrec_of(const embi_style_engine *e, const embi_css_cv *p);
static void cvrec_free(embi_style_engine *e, embi_cvrec *r);

static size_t custom_size(uint32_t n)
{
    return sizeof(embi_custom_map) + (size_t)n * sizeof(embi_cust_entry);
}

/* The key in ctab of a map with n entries whose parts sum to sum. */
static uint64_t custom_key(uint64_t sum, uint32_t n)
{
    return embi_hash64(sum ^ (0x63757374ull << 32) ^ n);
}

static embi_custom_map *custom_alloc(embi_style_engine *e, uint32_t n, uint64_t sum)
{
    embi_custom_map *m = embi_alloc(custom_size(n));
    m->n = n;
    m->refs = 0;
    m->sum = sum;
    m->prev = nullptr;
    m->next = e->custom_live;
    if (m->next != nullptr) {
        m->next->prev = m;
    }
    e->custom_live = m;
    e->ncustom++;
    e->custom_bytes += custom_size(n);
    return m;
}

static void custom_free(embi_style_engine *e, embi_custom_map *m)
{
    (void)embi_hashmap_remove_if(&e->ctab, custom_key(m->sum, m->n), (uint64_t)(uintptr_t)m);
    if (e->mdiff_x == m || e->mdiff_y == m) {
        e->mdiff_x = e->mdiff_y = nullptr; /* (the sharing cache's last compare: the address may be another map's next) */
        e->mdiff = 0;
    }
    for (uint32_t i = 0; i < m->n; i++) {
        embi_cvrec *r = m->e[i].val.n > 0 ? cvrec_of(e, m->e[i].val.p) : nullptr;
        EMBI_ASSERT(m->e[i].val.n == 0 || (r != nullptr && r->refs > 0));
        if (r != nullptr && --r->refs == 0) {
            cvrec_free(e, r);
        }
    }
    if (m->prev != nullptr) {
        m->prev->next = m->next;
    } else {
        e->custom_live = m->next;
    }
    if (m->next != nullptr) {
        m->next->prev = m->prev;
    }
    e->ncustom--;
    e->custom_bytes -= custom_size(m->n);
    embi_free(m, custom_size(m->n));
}

void embi_style_custom_ref(const embi_custom_map *map)
{
    if (map != nullptr) {
        ((embi_custom_map *)map)->refs++;
    }
}

void embi_style_custom_unref(embi_style_engine *e, const embi_custom_map *map)
{
    embi_custom_map *m = (embi_custom_map *)map;
    if (m != nullptr) {
        EMBI_ASSERT(m->refs > 0);
        if (--m->refs == 0) {
            custom_free(e, m);
        }
    }
}

void embi_style_custom_release(embi_style_engine *e, const embi_custom_map *map)
{
    if (map != nullptr && map->refs == 0) {
        custom_free(e, (embi_custom_map *)map);
    }
}

void embi_style_custom_free_all(embi_style_engine *e)
{
    while (e->custom_live != nullptr) {
        custom_free(e, e->custom_live);
    }
    /* token lists no map took (none, unless a map was never made from them) */
    EMBI_VEC(embi_cvrec *) left = {0};
    embi_hashmap_iter it = embi_hashmap_iter_begin(&e->cvown);
    uint64_t k = 0, v = 0;
    while (embi_hashmap_iter_next(&it, &k, &v)) {
        embi_vec_push(&left, (embi_cvrec *)(uintptr_t)v);
    }
    for (uint32_t i = 0; i < left.len; i++) {
        cvrec_free(e, left.data[i]);
    }
    embi_vec_free(&left);
}

/* CF1: interning of custom property maps. Two token lists are equal when every field of every token is (the strings by
 * content), and so are their nested lists. */
static uint64_t str_hash(embi_str s, uint64_t h)
{
    return s.len > 0 ? embi_hash_bytes(s.ptr, s.len, h) : embi_hash64(h ^ 0x5bd1e995u);
}

static uint64_t cvs_hash(const embi_css_cv *p, uint32_t n, uint64_t h)
{
    for (uint32_t i = 0; i < n; i++) {
        const embi_css_token *t = &p[i].tok;
        uint64_t num = 0;
        memcpy(&num, &t->num, sizeof num);
        h = embi_hash64(h ^ ((uint64_t)t->type | (uint64_t)t->flag << 8 | (uint64_t)p[i].nkids << 16));
        h = embi_hash64(h ^ num);
        h = embi_hash64(h ^ ((uint64_t)t->start << 32 | t->end));
        h = embi_hash64(h ^ ((uint64_t)t->cp << 32 | t->cp_end) ^ ((uint64_t)p[i].end << 7));
        h = str_hash(t->value, h);
        h = str_hash(t->repr, h);
        if (p[i].nkids > 0) {
            h = cvs_hash(p[i].kids, p[i].nkids, h);
        }
    }
    return h;
}

static bool str_same(embi_str a, embi_str b)
{
    return a.len == b.len && (a.len == 0 || memcmp(a.ptr, b.ptr, a.len) == 0);
}

static bool cvs_same(const embi_css_cv *a, const embi_css_cv *b, uint32_t n)
{
    if (a == b) {
        return true;
    }
    for (uint32_t i = 0; i < n; i++) {
        const embi_css_token *x = &a[i].tok, *y = &b[i].tok;
        if (x->type != y->type || x->flag != y->flag || x->start != y->start || x->end != y->end ||
            memcmp(&x->num, &y->num, sizeof x->num) != 0 || x->cp != y->cp || x->cp_end != y->cp_end ||
            a[i].nkids != b[i].nkids || a[i].end != b[i].end || !str_same(x->value, y->value) ||
            !str_same(x->repr, y->repr)) {
            return false;
        }
        if (a[i].nkids > 0 && !cvs_same(a[i].kids, b[i].kids, a[i].nkids)) {
            return false;
        }
    }
    return true;
}

/* The canonical copy of a token list (cust_canon): one heap block with the tokens, their nested lists and their strings,
 * counted by the custom property maps whose entries hold it and freed with the last of them. The values of a custom
 * property map point into the memory of the declaration they came from (a style sheet's arena, a style attribute's block,
 * the cascade's scratch memory for a substitution): the canonical copy owns its tokens instead. */

#define CV_ALIGN (alignof(embi_css_cv))

static size_t cvs_size(const embi_css_cv *p, uint32_t n)
{
    size_t z = sizeof(embi_css_cv) * n;
    for (uint32_t i = 0; i < n; i++) {
        z += p[i].tok.value.len + p[i].tok.repr.len;
        if (p[i].nkids > 0) {
            z += CV_ALIGN - 1 + cvs_size(p[i].kids, p[i].nkids);
        }
    }
    return z;
}

/* Copies a string to *cur onwards. */
static embi_str str_own(char **cur, embi_str s)
{
    if (s.len == 0) {
        return (embi_str){"", 0};
    }
    char *d = *cur;
    memcpy(d, s.ptr, s.len);
    *cur += s.len;
    return (embi_str){d, s.len};
}

/* Copies p[0..n) to d, and its nested lists and strings to *cur onwards (within cvs_size of p). */
static void cvs_own(char **cur, embi_css_cv *d, const embi_css_cv *p, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) {
        d[i] = p[i];
    }
    for (uint32_t i = 0; i < n; i++) {
        if (p[i].nkids > 0) {
            *cur = (char *)(((uintptr_t)*cur + CV_ALIGN - 1) & ~(uintptr_t)(CV_ALIGN - 1));
            embi_css_cv *k = (embi_css_cv *)(void *)*cur;
            *cur += sizeof(embi_css_cv) * p[i].nkids;
            cvs_own(cur, k, p[i].kids, p[i].nkids);
            d[i].kids = k;
        } else {
            d[i].kids = nullptr;
        }
    }
    for (uint32_t i = 0; i < n; i++) {
        d[i].tok.value = str_own(cur, p[i].tok.value);
        d[i].tok.repr = str_own(cur, p[i].tok.repr);
    }
}

static embi_cvrec *cvrec_of(const embi_style_engine *e, const embi_css_cv *p)
{
    uint64_t found = 0;
    return embi_hashmap_get(&e->cvown, (uint64_t)(uintptr_t)p, &found) ? (embi_cvrec *)(uintptr_t)found : nullptr;
}

static void cvrec_free(embi_style_engine *e, embi_cvrec *r)
{
    (void)embi_hashmap_remove_if(&e->cvtab, r->key, (uint64_t)(uintptr_t)r);
    (void)embi_hashmap_remove(&e->cvown, (uint64_t)(uintptr_t)r->cv);
    e->cv_bytes -= r->bytes;
    embi_free(r, r->bytes);
}

/* The canonical copy of the token list v: one copy per content (a hash collision leaves a second copy, which only costs
 * the pointer compares below a miss). An entry a map passes on from its parent is canonical already and found by its
 * address, without hashing its tokens; so is the same value in the next map built from the same declarations. Equal
 * pointers then mean equal values, which lets maps (here, CF1) and restyles (embi_style_diff, the custom-only walk) compare
 * entries without serializing them. A new copy belongs to no one until a map holds it (custom_alloc). */
static embi_css_slice cust_canon(embi_style_engine *e, embi_css_slice v)
{
    if (v.n == 0) {
        return (embi_css_slice){nullptr, 0};
    }
    const embi_cvrec *own = cvrec_of(e, v.p);
    if (own != nullptr && own->n == v.n) {
        return v;
    }
    uint64_t h = cvs_hash(v.p, v.n, embi_hash64(0x6376u ^ v.n));
    uint64_t found = 0;
    if (embi_hashmap_get(&e->cvtab, h, &found)) {
        const embi_cvrec *c = (const embi_cvrec *)(uintptr_t)found;
        if (c->n == v.n && cvs_same(c->cv, v.p, v.n)) {
            return (embi_css_slice){c->cv, c->n};
        }
    }
    size_t bytes = sizeof(embi_cvrec) + cvs_size(v.p, v.n);
    embi_cvrec *c = embi_alloc(bytes);
    c->refs = 0;
    c->n = v.n;
    c->key = h;
    c->bytes = bytes;
    char *cur = (char *)(void *)(c->cv + v.n);
    cvs_own(&cur, c->cv, v.p, v.n);
    EMBI_ASSERT((size_t)(cur - (char *)c) <= bytes);
    if (found == 0) {
        embi_hashmap_put(&e->cvtab, h, (uint64_t)(uintptr_t)c);
    }
    embi_hashmap_put(&e->cvown, (uint64_t)(uintptr_t)c->cv, (uint64_t)(uintptr_t)c);
    e->cv_bytes += bytes;
    return (embi_css_slice){c->cv, c->n};
}

#ifndef NDEBUG
/* Whether v is a canonical token list (cust_canon gives it back as it is). */
static bool cust_is_canon(const embi_style_engine *e, embi_css_slice v)
{
    const embi_cvrec *own = v.n == 0 ? nullptr : cvrec_of(e, v.p);
    return v.n == 0 ? v.p == nullptr : own != nullptr && own->n == v.n;
}
#endif

/* ref: a map (interned, so its tokens are canonical) whose entries ents may hold as they are, sorted by name like ents; an
 * entry with ref's name and tokens needs no cust_canon. all_canon: every entry's tokens are canonical, and sum (when not all
 * ones) is the sum of their parts (embi_style_cust_part; a map whose sum is all ones has it computed again: the same). */
static const embi_custom_map *custom_intern(embi_style_engine *e, const embi_cust_entry *ents, uint32_t n,
                                            const embi_custom_map *ref, bool all_canon, uint64_t sum)
{
    embi_cust_entry stack[64];
    embi_cust_entry *buf = nullptr;
    const embi_cust_entry *c = ents; /* (the canonical entries: ents itself when all of them are) */
    uint64_t acc = 0;
    if (all_canon) {
#ifndef NDEBUG
        for (uint32_t i = 0; i < n; i++) {
            EMBI_ASSERT(cust_is_canon(e, ents[i].val));
        }
#endif
        if (sum != ~0ull) {
            acc = sum;
#ifndef NDEBUG
            uint64_t chk = 0;
            for (uint32_t i = 0; i < n; i++) {
                chk += embi_style_cust_part(&ents[i]);
            }
            EMBI_ASSERT(chk == sum);
#endif
        } else {
            for (uint32_t i = 0; i < n; i++) {
                acc += embi_style_cust_part(&ents[i]);
            }
        }
    } else {
        buf = n <= 64 ? stack : embi_alloc(sizeof(embi_cust_entry) * n);
        uint32_t r = 0, nr = ref != nullptr ? ref->n : 0;
        for (uint32_t i = 0; i < n; i++) {
            buf[i].name = ents[i].name;
            while (r < nr && ref->e[r].name < ents[i].name) {
                r++;
            }
            if (r < nr && ref->e[r].name == ents[i].name && ref->e[r].val.p == ents[i].val.p && ref->e[r].val.n == ents[i].val.n) {
#ifndef NDEBUG
                EMBI_ASSERT(cust_is_canon(e, ents[i].val));
#endif
                buf[i].val = ents[i].val; /* (what cust_canon gives a canonical list back: itself) */
            } else {
                buf[i].val = cust_canon(e, ents[i].val);
            }
            acc += embi_style_cust_part(&buf[i]);
        }
        c = buf;
    }
    const uint64_t h = custom_key(acc, n);
    uint64_t found = 0;
    const embi_custom_map *res = nullptr;
    if (embi_hashmap_get(&e->ctab, h, &found)) {
        const embi_custom_map *m = (const embi_custom_map *)(uintptr_t)found;
        bool same = m->n == n;
        for (uint32_t i = 0; same && i < n; i++) {
            same = m->e[i].name == c[i].name && m->e[i].val.n == c[i].val.n && m->e[i].val.p == c[i].val.p;
        }
        if (same) {
            res = m;
        }
    }
    if (res == nullptr) {
        embi_custom_map *m = custom_alloc(e, n, acc);
        memcpy(m->e, c, sizeof(embi_cust_entry) * n);
        for (uint32_t i = 0; i < n; i++) {
            if (c[i].val.n > 0) {
                cvrec_of(e, c[i].val.p)->refs++; /* the map holds its token lists */
            }
        }
        if (found == 0) {
            embi_hashmap_put(&e->ctab, h, (uint64_t)(uintptr_t)m);
        }
        res = m;
    }
    if (buf != nullptr && buf != stack) {
        embi_free(buf, sizeof(embi_cust_entry) * n);
    }
    return res;
}

const embi_custom_map *embi_style_custom_intern(embi_style_engine *e, const embi_cust_entry *ents, uint32_t n)
{
    return custom_intern(e, ents, n, nullptr, false, ~0ull);
}

const embi_custom_map *embi_style_custom_intern_ref(embi_style_engine *e, const embi_cust_entry *ents, uint32_t n,
                                                    const embi_custom_map *ref)
{
    return custom_intern(e, ents, n, ref, false, ~0ull);
}

const embi_custom_map *embi_style_custom_intern_sum(embi_style_engine *e, const embi_cust_entry *ents, uint32_t n,
                                                    uint64_t sum)
{
    return custom_intern(e, ents, n, nullptr, true, sum);
}

/* ------------------------------------------------------------------ groups */

uint64_t embi_style_slot_mix(uint32_t slot, const embi_value *v)
{
    return embi_hash64(((uint64_t)slot << 48) ^ (uint64_t)(uintptr_t)v ^ 0x9e3779b97f4a7c15ull);
}

static uint64_t group_key(uint32_t gid, uint64_t xh)
{
    return embi_hash64(xh ^ (0x6772ull + gid));
}

const embi_style_group *embi_style_group_intern_xh(embi_style_engine *e, uint32_t gid,
                                                   const embi_value *const *vals, uint64_t xh)
{
    const embi_layout *L = embi_layout_get();
    uint32_t n = L->n[gid];
    uint64_t h = group_key(gid, xh);
    uint64_t found = 0;
    bool taken = embi_hashmap_get(&e->gtab, h, &found); /* a different group with the same key: the new one stays out of the table */
    if (taken) {
        embi_style_group *g = (embi_style_group *)(uintptr_t)found;
        if (g->gid == gid && g->n == n && g->xh == xh &&
            memcmp(g->vals, vals, sizeof(void *) * n) == 0) {
            g->refs++;
            return g;
        }
    }
    size_t sz = sizeof(embi_style_group) + (size_t)n * sizeof(const embi_value *);
    embi_style_group *g = embi_alloc(sz);
    g->refs = 1;
    g->hash = (uint32_t)(xh ^ (xh >> 32));
    g->xh = xh;
    g->gid = gid;
    g->n = n;
    memcpy((void *)g->vals, vals, sizeof(void *) * n);
    if (!taken) {
        embi_hashmap_insert_new(&e->gtab, h, (uint64_t)(uintptr_t)g);
    }
    e->ngroups++;
    e->group_bytes += sz;
    if (e->nvpieces > 0) {
        embi_style_vpin_group(e, g); /* WPTASAN: the group keeps the animated values it points at alive */
    }
    return g;
}

const embi_style_group *embi_style_group_intern(embi_style_engine *e, uint32_t gid,
                                                const embi_value *const *vals)
{
    uint32_t n = embi_layout_get()->n[gid];
    uint64_t xh = 0;
    for (uint32_t i = 0; i < n; i++) {
        xh ^= embi_style_slot_mix(i, vals[i]);
    }
    return embi_style_group_intern_xh(e, gid, vals, xh);
}

static void group_free(embi_style_engine *e, embi_style_group *g)
{
    uint64_t h = group_key(g->gid, g->xh);
    (void)embi_hashmap_remove_if(&e->gtab, h, (uint64_t)(uintptr_t)g);
    if (embi_hashmap_len(&e->vpins) > 0) {
        embi_style_vunpin_group(e, g);
    }
    size_t sz = sizeof(embi_style_group) + (size_t)g->n * sizeof(const embi_value *);
    e->ngroups--;
    e->group_bytes -= sz;
    embi_free(g, sz);
}

/* ------------------------------------------------------------------ styles */

/* The chain of the group pointers (embi_style.ghash). */
static uint64_t groups_hash(const embi_style_group *const *groups, uint32_t ng)
{
    uint64_t h = 0x67726f75u;
    for (uint32_t i = 0; i < ng; i++) {
        h = embi_hash64(h ^ (uint64_t)(uintptr_t)groups[i]);
    }
    return h;
}

static uint64_t style_hash(uint64_t ghash, const embi_custom_map *custom, uint32_t flags, uint64_t vrefs)
{
    return embi_hash64(ghash ^ embi_hash64(0x7374u ^ (uint64_t)(uintptr_t)custom ^ ((uint64_t)flags << 56) ^ embi_hash64(vrefs)));
}

/* embi_style.ighash */
static uint64_t inherited_groups_hash(const embi_style_group *const *groups)
{
    const embi_layout *L = embi_layout_get();
    uint64_t h = 0x696eu;
    for (uint64_t m = L->inherited_mask; m != 0; m &= m - 1) {
        h = embi_hash64(h ^ (uint64_t)(uintptr_t)groups[__builtin_ctzll(m)]);
    }
    return h;
}

/* embi_style.ihash */
static uint64_t inherited_hash(uint64_t ighash, const embi_custom_map *custom)
{
    return embi_hash64(ighash ^ embi_hash64((uint64_t)(uintptr_t)custom ^ 0x696eu));
}

embi_style *embi_style_intern(embi_style_engine *e, const embi_style_group *const *groups,
                              const embi_custom_map *custom)
{
    return embi_style_intern_flags(e, groups, custom, 0, 0);
}

/* The interned style with this identity, or nullptr (*taken: some style has the hash). */
static embi_style *style_find(embi_style_engine *e, uint64_t h, uint64_t ghash, const embi_style_group *const *groups,
                              uint32_t ng, const embi_custom_map *custom, uint32_t flags, uint64_t vrefs, bool *taken)
{
    uint64_t found = 0;
    *taken = embi_hashmap_get(&e->stab, h, &found);
    if (!*taken) {
        return nullptr;
    }
    embi_style *s = (embi_style *)(uintptr_t)found;
    bool same = s->ghash == ghash && s->custom == custom && s->flags == flags && s->vrefs == vrefs &&
                (s->groups == groups || memcmp(s->groups, groups, sizeof(void *) * ng) == 0);
    return same ? s : nullptr;
}

/* (atomic: documents may be styled on more than one thread) */
static _Atomic uint64_t g_style_serial;

static uint32_t next_serial(void)
{
    return (uint32_t)(atomic_fetch_add_explicit(&g_style_serial, 1u, memory_order_relaxed) + 1u);
}

uint64_t embi_style_serial_now(void)
{
    return atomic_load_explicit(&g_style_serial, memory_order_relaxed);
}

embi_style *embi_style_intern_flags(embi_style_engine *e, const embi_style_group *const *groups,
                                    const embi_custom_map *custom, uint32_t flags, uint64_t vrefs)
{
    uint32_t ng = embi_layout_get()->ngroups;
    uint64_t gh = groups_hash(groups, ng);
    uint64_t h = style_hash(gh, custom, flags, vrefs);
    bool taken = false;
    embi_style *s = style_find(e, h, gh, groups, ng, custom, flags, vrefs, &taken);
    if (s != nullptr) {
        s->refs++;
        for (uint32_t i = 0; i < ng; i++) {
            embi_style_group *g = (embi_style_group *)groups[i];
            /* The caller's reference to each group is not needed: the style has them. */
            g->refs--;
            if (g->refs == 0) {
                group_free(e, g);
            }
        }
        return s;
    }
    size_t sz = sizeof(embi_style) + (size_t)ng * sizeof(void *);
    s = embi_alloc(sz);
    s->refs = 1;
    s->serial = next_serial();
    s->hash = (uint32_t)(h ^ (h >> 32));
    s->custom = custom;
    s->flags = flags;
    s->vrefs = vrefs;
    s->ghash = gh;
    s->src = nullptr;
    for (uint32_t i = 0; i < ng; i++) {
        s->groups[i] = groups[i];
    }
    s->ighash = inherited_groups_hash(groups);
    s->ihash = inherited_hash(s->ighash, custom);
    if (!taken) {
        embi_hashmap_insert_new(&e->stab, h, (uint64_t)(uintptr_t)s);
    }
    embi_style_custom_ref(custom);
    e->nstyles++;
    e->style_bytes += sz;
    return s;
}

const embi_style *embi_style_values_key(const embi_style *s, uint32_t *serial)
{
    const embi_style *k = s->src != nullptr && s->src->flags == s->flags ? s->src : s;
    *serial = k->serial;
    return k;
}

const embi_style *embi_style_intern_swap(embi_style_engine *e, const embi_style *old, const embi_custom_map *custom)
{
    return embi_style_intern_swap_v(e, old, custom, old->vrefs);
}

const embi_style *embi_style_intern_swap_v(embi_style_engine *e, const embi_style *old, const embi_custom_map *custom,
                                           uint64_t vrefs)
{
    uint32_t ng = embi_layout_get()->ngroups;
    uint64_t h = style_hash(old->ghash, custom, old->flags, vrefs);
    bool taken = false;
    embi_style *s = style_find(e, h, old->ghash, old->groups, ng, custom, old->flags, vrefs, &taken);
    if (s != nullptr) {
        s->refs++;
        return s;
    }
    size_t sz = sizeof(embi_style) + (size_t)ng * sizeof(void *);
    s = embi_alloc(sz);
    s->refs = 1;
    s->serial = next_serial();
    s->hash = (uint32_t)(h ^ (h >> 32));
    s->custom = custom;
    s->flags = old->flags;
    s->vrefs = vrefs;
    s->ghash = old->ghash;
    s->ighash = old->ighash;
    s->ihash = inherited_hash(s->ighash, custom);
    s->src = old->src != nullptr ? old->src : old;
    embi_style_ref(s->src);
    memcpy(s->groups, old->groups, sizeof(void *) * ng);
    if (!taken) {
        embi_hashmap_insert_new(&e->stab, h, (uint64_t)(uintptr_t)s);
    }
    embi_style_custom_ref(custom);
    e->nstyles++;
    e->style_bytes += sz;
    return s;
}

void embi_style_ref(const embi_style *s)
{
    if (s != nullptr) {
        ((embi_style *)s)->refs++;
    }
}

void embi_style_unref(embi_style_engine *e, const embi_style *s)
{
    if (s == nullptr) {
        return;
    }
    embi_style *m = (embi_style *)s;
    EMBI_ASSERT(m->refs > 0);
    if (--m->refs != 0) {
        return;
    }
    uint32_t ng = embi_layout_get()->ngroups;
    uint64_t h = style_hash(s->ghash, s->custom, s->flags, s->vrefs);
    (void)embi_hashmap_remove_if(&e->stab, h, (uint64_t)(uintptr_t)s);
    const embi_style *src = s->src;
    if (src == nullptr) {
        for (uint32_t i = 0; i < ng; i++) {
            embi_style_group *g = (embi_style_group *)s->groups[i];
            if (--g->refs == 0) {
                group_free(e, g);
            }
        }
    }
    embi_style_custom_unref(e, s->custom);
    size_t sz = sizeof(embi_style) + (size_t)ng * sizeof(void *);
    e->nstyles--;
    e->style_bytes -= sz;
    embi_free(m, sz);
    embi_style_unref(e, src); /* (it holds the groups; it refers to no other style) */
}
