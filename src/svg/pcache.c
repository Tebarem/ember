/*
 * The parsed path data of the d attributes that were painted: an icon set repeats a handful of strings on every row and
 * every repaint, and the parse (numbers, arcs to quadratics) is most of what a path costs. The cache is per thread, holds the
 * parse of each string for the flattening tolerance it was made with, and hands out a copy, so a caller owns what it gets as it
 * does from svg_parse_path.
 */
#include "svg/svg_int.h"

#include "base/base.h"
#include "svg/geom.h"

#include <string.h>

enum { PC_SETS = 64, PC_WAYS = 4, PC_MAX_LEN = 4096 };

typedef struct pc_ent {
    uint64_t hash;
    float tol;
    uint32_t len;
    char *d;
    embi_path *path;
} pc_ent;

typedef struct pc_state {
    pc_ent ent[PC_SETS][PC_WAYS];
    uint8_t next[PC_SETS]; /* the way the set replaces next */
    svg_pcache_stats st;
} pc_state;

static thread_local pc_state g_pc;

embi_path *svg_parse_path_cached(const char *d, uint32_t len, float tol)
{
    bool err;
    if (len == 0 || len > PC_MAX_LEN) {
        return svg_parse_path(d, len, tol, nullptr, &err);
    }
    pc_state *s = &g_pc;
    uint32_t tb;
    memcpy(&tb, &tol, sizeof tb);
    const uint64_t h = embi_hash_bytes(d, len, 0x70617468ull ^ ((uint64_t)tb << 32));
    const uint32_t set = (uint32_t)(h % PC_SETS);
    for (uint32_t w = 0; w < PC_WAYS; w++) {
        const pc_ent *e = &s->ent[set][w];
        if (e->path != nullptr && e->hash == h && e->len == len && memcmp(&e->tol, &tol, sizeof tol) == 0 &&
            memcmp(e->d, d, len) == 0) {
            s->st.hits++;
            return svgp_clone(e->path);
        }
    }
    s->st.misses++;
    embi_path *p = svg_parse_path(d, len, tol, nullptr, &err);
    if (p == nullptr) {
        return nullptr;
    }
    pc_ent *e = &s->ent[set][s->next[set]];
    s->next[set] = (uint8_t)((s->next[set] + 1u) % PC_WAYS);
    if (e->path != nullptr) {
        svgp_free(e->path);
        embi_free(e->d, e->len);
    } else {
        s->st.entries++;
    }
    e->d = embi_alloc(len);
    memcpy(e->d, d, len);
    e->len = len;
    e->hash = h;
    e->tol = tol;
    e->path = svgp_clone(p);
    return p;
}

void svg_pcache_get(svg_pcache_stats *out)
{
    *out = g_pc.st;
}

void svg_pcache_clear(void)
{
    pc_state *s = &g_pc;
    for (uint32_t i = 0; i < PC_SETS; i++) {
        for (uint32_t w = 0; w < PC_WAYS; w++) {
            pc_ent *e = &s->ent[i][w];
            if (e->path != nullptr) {
                svgp_free(e->path);
                embi_free(e->d, e->len);
            }
        }
    }
    memset(s, 0, sizeof *s);
}

void embi_svg_pcache_free(void)
{
    svg_pcache_clear();
}
