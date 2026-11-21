/* Owns the static atom name table (from atoms.inc). Everything else in the DOM uses the enum. */
#define EMBI_DOM_ATOM_TABLE 1
#include "dom/dom.h"
#include "dom/internal.h"

#include <stdatomic.h>

/* The base atom table interns the static names (src/base/static_atoms.inc, generated together with
 * atoms.inc) before anything else, so EMBI_ATOM_* ids hold in any init order. embi_dom_init is
 * optional: it only checks that the ids match. */
static bool atom_matches(uint32_t id)
{
    const char *s = embi_dom_atom_names[id];
    return embi_str_eq(embi_atom_str(id), (embi_str){s, (uint32_t)SDL_strlen(s)});
}

void embi_dom_init(void)
{
    /* Cheap assertion (called per document): the first and last static ids. The atoms test
     * verifies every id. A mismatch means atoms.inc and static_atoms.inc are out of sync. */
    if (!atom_matches(1) || !atom_matches(EMBI_ATOM_STATIC_COUNT - 1u)) {
        embi_log_error("dom: static atom ids do not match atoms.inc; regenerate with atomgen");
        abort();
    }
}

/* ------------------------------------------------------------------ atoms without the lock */

/* The 16-byte key of a name of 1..16 bytes: two overlapping loads (as the HTML parser's name cache), which differ for
 * different names of the same length. */
static inline void name_key(const char *p, uint32_t n, uint64_t *w0, uint64_t *w1)
{
    uint64_t a = 0;
    uint64_t b = 0;
    if (n >= 8) {
        SDL_memcpy(&a, p, 8);
        SDL_memcpy(&b, p + n - 8, 8);
    } else if (n >= 4) {
        uint32_t x;
        uint32_t y;
        SDL_memcpy(&x, p, 4);
        SDL_memcpy(&y, p + n - 4, 4);
        a = (uint64_t)x | ((uint64_t)y << 32);
    } else {
        a = (uint64_t)(unsigned char)p[0] | ((uint64_t)(unsigned char)p[n >> 1] << 8) |
            ((uint64_t)(unsigned char)p[n - 1] << 16);
    }
    *w0 = a;
    *w1 = b;
}

static inline uint64_t key_hash(uint64_t w0, uint64_t w1, uint32_t n)
{
    uint64_t h = (w0 * 0x9E3779B97F4A7C15ull) ^ (w1 * 0xC2B2AE3D27D4EB4Full) ^ n;
    return h * 0xFF51AFD7ED558CCDull;
}

/* The static names of 1..16 bytes by key: open addressing over slots that hold an atom id (0 for none), and the key of
 * each id. Built once, on first use; the names never change, so readers need no lock once it is published. */
#define STATIC_SLOTS 1024u
typedef struct static_key {
    uint64_t w0;
    uint64_t w1;
    uint32_t len; /* 0: a name longer than 16 bytes, not in the slots */
} static_key;
static uint16_t g_static_slot[STATIC_SLOTS];
static static_key g_static_key[EMBI_ATOM_STATIC_COUNT];
static uint8_t g_static_len[EMBI_ATOM_STATIC_COUNT];
static atomic_bool g_static_ready;
static SDL_InitState g_static_init;

static void static_build(void)
{
    if (!SDL_ShouldInit(&g_static_init)) {
        return; /* another thread built it (SDL_ShouldInit waits for it) */
    }
    for (uint32_t id = 1; id < EMBI_ATOM_STATIC_COUNT; id++) {
        const char *name = embi_dom_atom_names[id];
        const uint32_t len = (uint32_t)SDL_strlen(name);
        EMBI_ASSERT(len < 256u);
        g_static_len[id] = (uint8_t)len;
        if (len == 0 || len > 16u) {
            continue;
        }
        static_key *k = &g_static_key[id];
        name_key(name, len, &k->w0, &k->w1);
        k->len = len;
        uint32_t i = (uint32_t)(key_hash(k->w0, k->w1, len) >> 54) & (STATIC_SLOTS - 1u);
        while (g_static_slot[i] != 0) {
            i = (i + 1u) & (STATIC_SLOTS - 1u);
        }
        g_static_slot[i] = (uint16_t)id;
    }
    atomic_store_explicit(&g_static_ready, true, memory_order_release);
    SDL_SetInitialized(&g_static_init, true);
}

static inline void static_ready(void)
{
    if (!atomic_load_explicit(&g_static_ready, memory_order_acquire)) {
        static_build();
    }
}

static embi_atom static_lookup(uint64_t w0, uint64_t w1, uint32_t len, uint64_t h)
{
    for (uint32_t i = (uint32_t)(h >> 54) & (STATIC_SLOTS - 1u);; i = (i + 1u) & (STATIC_SLOTS - 1u)) {
        const uint16_t id = g_static_slot[i];
        if (id == 0) {
            return 0;
        }
        const static_key *k = &g_static_key[id];
        if (k->w0 == w0 && k->w1 == w1 && k->len == len) {
            return id;
        }
    }
}

embi_atom embi_dom_static_atom(const char *p, uint32_t len)
{
    static_ready();
    if (len == 0 || len > 16u) {
        return 0;
    }
    uint64_t w0;
    uint64_t w1;
    name_key(p, len, &w0, &w1);
    return static_lookup(w0, w1, len, key_hash(w0, w1, len));
}

/* The other names of 1..16 bytes this thread looked up, two ways per slot as the HTML parser's name cache. Their atoms
 * are stable until embi_atom_shutdown, after which embi_dom_atom_cache_reset must run on each thread that used them. */
#define DYN_SLOTS 256u
typedef struct dyn_ent {
    uint64_t w0;
    uint64_t w1;
    embi_atom atom; /* 0: an empty entry */
    uint32_t len;
} dyn_ent;
static thread_local dyn_ent t_dyn[DYN_SLOTS];

void embi_dom_atom_cache_reset(void)
{
    SDL_memset(t_dyn, 0, sizeof t_dyn);
    embi_dom_attr_names_reset();
}

static embi_atom name_atom(const char *p, uint32_t len, bool create)
{
    static_ready();
    if (len == 0 || len > 16u) {
        return create ? embi_atom_intern(p, len) : embi_atom_find(p, len);
    }
    uint64_t w0;
    uint64_t w1;
    name_key(p, len, &w0, &w1);
    const uint64_t h = key_hash(w0, w1, len);
    const embi_atom id = static_lookup(w0, w1, len, h);
    if (id != 0) {
        return id;
    }
    const uint32_t slot = (uint32_t)(h >> 56) & (DYN_SLOTS - 1u);
    dyn_ent *e0 = &t_dyn[slot];
    if (e0->atom != 0 && e0->w0 == w0 && e0->w1 == w1 && e0->len == len) {
        return e0->atom;
    }
    dyn_ent *e1 = &t_dyn[slot ^ 1u];
    if (e1->atom != 0 && e1->w0 == w0 && e1->w1 == w1 && e1->len == len) {
        return e1->atom;
    }
    const embi_atom a = create ? embi_atom_intern(p, len) : embi_atom_find(p, len);
    if (a != 0) {
        /* an empty entry first; otherwise the second one, so the first keeps the name it got earlier */
        dyn_ent *e = e0->atom == 0 ? e0 : e1;
        *e = (dyn_ent){w0, w1, a, len};
    }
    return a;
}

embi_atom embi_dom_atom_intern(const char *p, uint32_t len)
{
    return name_atom(p, len, true);
}

embi_atom embi_dom_atom_find(const char *p, uint32_t len)
{
    return name_atom(p, len, false);
}

embi_str embi_dom_atom_str(embi_atom id)
{
    if (id != 0 && id < EMBI_ATOM_STATIC_COUNT) {
        static_ready();
        return (embi_str){embi_dom_atom_names[id], g_static_len[id]};
    }
    return embi_atom_str(id);
}
