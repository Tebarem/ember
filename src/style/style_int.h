#pragma once
/*
 * Private structures shared by the style translation units. Other modules see
 * style.h.
 */
#include "style/style.h"

#include "base/base.h"
#include "css/css.h"
#include "css/props.h"
#include "css/selector.h"
#include "dom/dom.h"

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define EMBI_STYLE_MAX_GROUPS 64u
#define EMBI_STYLE_NO_GROUP 0xFFFFu
#define EMBI_STYLE_CACHE_SLOTS 512u
/* The slots of the table that finds a style already in a document's grave (embi_docstate.grave_recent). */
#define EMBI_GRAVE_RECENT 256u
#define EMBI_STYLE_CACHE_WAYS 4u /* the sharing cache's slots per set */
#define EMBI_MCACHE_SLOTS 64u /* the matched-declarations cache */
#define EMBI_MCACHE_MAXC 16u  /* most candidates of an element it holds */
#define EMBI_SHARE_UENTS 4u   /* most position-dependent entries a sharing cache slot checks again */
#define EMBI_SHARE_PSEUDOS 2u /* most generated pseudo-elements a sharing cache slot keeps the styles of */

/* Origins, as cascade ranks (see embi_cand.oset). */
enum {
    EMBI_ORIGIN_UA = 0,
    EMBI_ORIGIN_USER = 1,
    EMBI_ORIGIN_AUTHOR = 2,
};

/* Layer keys. Unlayered styles beat every layer for normal declarations. For important
 * declarations the order is reversed: the key is EMBI_LAYER_UNLAYERED - rank. */
#define EMBI_LAYER_UNLAYERED 0xFFFFu

/* ------------------------------------------------------------------ layout */

typedef struct embi_layout {
    uint32_t ngroups;
    uint16_t gid[EMBI_PROP_COUNT];   /* group of a stored property, EMBI_STYLE_NO_GROUP otherwise */
    uint16_t slot[EMBI_PROP_COUNT];  /* slot of a stored property inside its group */
    bool inherited[EMBI_STYLE_MAX_GROUPS];
    uint64_t inherited_mask;         /* bit g: group g is inherited */
    uint16_t n[EMBI_STYLE_MAX_GROUPS];
    uint16_t *props[EMBI_STYLE_MAX_GROUPS]; /* prop ids of each group, in slot order */
} embi_layout;

extern embi_layout embi_g_layout;
extern bool embi_g_layout_built;
void embi_style_engine_init_layout(void);
/* The property to group table. Inline: embi_style_value reads it for every property access of the layout. */
static inline const embi_layout *embi_layout_get(void)
{
    if (!embi_g_layout_built) {
        embi_style_engine_init_layout();
    }
    return &embi_g_layout;
}

/* ------------------------------------------------------------------ declarations */

/* One longhand of a preparsed declaration. prop is the longhand as written (it may be logical);
 * the cascade maps it to its physical property. */
typedef struct embi_plh {
    uint16_t prop;
    const embi_value *val; /* canonical */
} embi_plh;

enum {
    EMBI_PD_IMPORTANT = 1u << 0,
    EMBI_PD_HAS_VAR = 1u << 1,
    EMBI_PD_CUSTOM = 1u << 2,
    EMBI_PD_ALL = 1u << 3, /* the `all` shorthand: lh[0].val is the CSS-wide keyword for every longhand but direction and unicode-bidi */
};

/* A preparsed declaration. A declaration with var() keeps its raw value and is parsed when it is
 * computed. A custom property keeps its raw value always. */
typedef struct embi_pdecl {
    embi_atom name;      /* custom property name (CUSTOM only) */
    uint16_t prop;       /* top-level property id (0 for custom) */
    uint8_t flags;       /* EMBI_PD_* */
    uint32_t nlh;
    uint32_t serial;     /* HAS_VAR: unique in the engine (the var() cache keys on it: a style attribute's declarations are
                          * freed, and a later one may take the same address) */
    const embi_plh *lh;  /* parsed longhands (not HAS_VAR, not CUSTOM) */
    embi_css_slice raw;  /* HAS_VAR and CUSTOM: the raw value */
} embi_pdecl;

/* A cached declaration list (style attributes and presentational hints). */
typedef struct embi_style_declrec {
    const embi_pdecl *d;
    uint32_t n;
    embi_str text;       /* the cache key text (verified on lookup, arena copy) */
} embi_style_declrec;

/* One flattened (rule, complex selector) pair. */
typedef struct embi_sentry {
    const embi_sel_complex *sel;
    const embi_pdecl *decls;
    uint32_t ndecls;
    uint64_t order;      /* sheet sequence and source offset */
    uint16_t layer;      /* layer key for normal declarations */
    uint8_t origin;      /* EMBI_ORIGIN_* */
    bool unsafe;         /* a candidate that depends on position or state: no style sharing */
    bool state;          /* the selector reads a user-action state of another element (embi_style_sel_anc_state) */
} embi_sentry;

/* @property registration. */
typedef struct embi_sreg {
    embi_atom name;
    embi_str syntax;
    bool inherits;
    bool has_initial;
    embi_css_slice initial;
} embi_sreg;

/* The flattened rules of one origin (the UA sheet, the user sheets, or a document's author
 * sheets). */
typedef struct embi_sset {
    embi_sentry *e;
    uint32_t n, cap;
    embi_sel_index index;  /* the entries whose subject is the element itself */
    embi_sel_index pindex; /* the entries whose subject is a pseudo-element: an element's own gather never visits them */
    uint32_t pe_mask;    /* bit (1 << pseudo) for each pseudo-element that some rule uses */
    embi_sreg *regs;
    uint32_t nregs, capregs;
    const embi_css_rule **cstyles; /* the @counter-style rules, in order (the sheets outlive the set) */
    uint32_t ncstyles, capcstyles;
    bool has_attrfn;     /* W6b: some declaration of the set uses attr() */
} embi_sset;

/* ------------------------------------------------------------------ interned values */

typedef struct embi_cust_entry {
    embi_atom name;
    embi_css_slice val;
} embi_cust_entry;

/* Computed custom properties, sorted by name. Interned (embi_style_custom_intern) and counted by the styles that hold it:
 * freed with the last of them, so a value that changes on every restyle (a splitter's --left during a drag) does not
 * grow the engine. The entries' token lists are canonical copies (cust_canon), heap blocks counted by the maps that hold
 * them and freed with the last. No value points into them: compute_var parses var() into scratch memory and deep-copies
 * the result into a value block (VARMEM, below). */
typedef struct embi_custom_map embi_custom_map;
struct embi_custom_map {
    uint32_t n;
    uint32_t refs;                /* the styles that hold the map (embi_style_custom_ref) */
    uint64_t sum;                 /* the sum of the entries' parts (embi_style_cust_part): the key of its interning */
    embi_custom_map *prev, *next; /* the engine's live maps (freed with the engine if a style outlives it) */
    embi_cust_entry e[];
};

/* One entry's part of the key of a map (the parts are summed: a map that differs from another in a few entries has the
 * other's sum with their parts taken out and the new ones put in). The tokens of an interned map are canonical, so equal
 * entries are equal fields. */
static inline uint64_t embi_style_cust_part(const embi_cust_entry *c)
{
    uint64_t x = ((uint64_t)c->name * 0x9e3779b97f4a7c15ull) ^ ((uint64_t)c->val.n << 40) ^ (uint64_t)(uintptr_t)c->val.p;
    x ^= x >> 31;
    x *= 0xbf58476d1ce4e5b9ull;
    x ^= x >> 29;
    return x;
}

typedef struct embi_style_group embi_style_group;
struct embi_style_group {
    uint32_t refs;
    uint32_t hash;
    uint64_t xh;         /* XOR of embi_style_slot_mix over the slots */
    uint32_t gid;
    uint32_t n;
    const embi_value *vals[];
};

struct embi_style {
    uint32_t refs;
    uint32_t hash;
    const embi_custom_map *custom;
    uint32_t flags; /* EMBI_STYLEF_*: a part of the interned identity (two styles with other flags are two objects) */
    uint32_t serial; /* the low bits of the number of the style (embi_style_values_key, embi_style_serial_now) */
    uint64_t vrefs; /* with EMBI_STYLEF_CUSTOM_PASS: a bloom (embi_style_vbit) of the custom properties its var()s read; a
                     * part of the identity too */
    uint64_t ihash; /* a hash of what every child's cascade reads of it: the inherited groups and the custom map */
    uint64_t ghash; /* a hash of the groups (the identity hash is made from it, the custom map, flags and vrefs) */
    uint64_t ighash; /* a hash of the inherited groups (ihash is made from it and the custom map) */
    /* A style made from another one with only another custom map (embi_style_intern_swap) holds one reference on the style
     * that holds the references on its groups (src), instead of one on each group. nullptr: it holds them itself. */
    const embi_style *src;
    const embi_style_group *groups[];
};

/* EMBI_STYLEF_CUSTOM_PASS: the element declares no custom property and no registered property resets one (its custom map
 * is its parent's as it is), nothing but var() reads the map (no attr(), which makes a style unsafe), and vrefs holds the
 * names its var()s looked up. A restyle that changes only custom properties of the parent that none of them reads keeps
 * the element's values (embi_style_enter_custom_only). */
/* EMBI_STYLEF_CUSTOM_DECL: the element declares custom properties, no registered property resets one, and the map is its
 * parent's with those declarations computed over it; vrefs holds the names its var()s looked up (those of its custom
 * declarations too) and the names it declares. A restyle that changes only custom properties of the parent whose names are
 * not in vrefs keeps the element's values, and its map is the old one with the entries of the changed names taken from the
 * parent's new map (embi_style_enter_custom_only). */
enum {
    EMBI_STYLEF_CUSTOM_PASS = 1u,
    EMBI_STYLEF_OPACITY_ANIM = 2u, /* EMBI_OVERLAY_OPACITY_ANIM */
    /* a property that does not inherit takes its value from the parent through `inherit` (or `all: inherit`): the parent's value
     * of it is read by this style, so a change of it must restyle this element */
    EMBI_STYLEF_INHERIT_RESET = 4u,
    EMBI_STYLEF_TRANSFORM_ANIM = 8u, /* EMBI_OVERLAY_TRANSFORM_ANIM */
    EMBI_STYLEF_CUSTOM_DECL = 16u,
};

/* The custom map of a style s whose element's parent has the map pmap. A style with EMBI_STYLEF_CUSTOM_PASS has its parent's
 * map whatever its custom field holds: the cascade leaves the field empty (nullptr), so that the style stays the same object
 * when only the parent's custom properties change, and the element needs no restyle then. Code that reads the field of a
 * style it is given (the animation layer, embi_style_compute_under) gets a copy with the map in place (embi_style_intern_swap,
 * resolve.c twin_of). */
static inline const embi_custom_map *embi_style_map_of(const embi_style *s, const embi_custom_map *pmap)
{
    return s == nullptr ? nullptr : (s->flags & EMBI_STYLEF_CUSTOM_PASS) != 0 ? pmap : s->custom;
}
static inline uint64_t embi_style_vbit(embi_atom name)
{
    return 1ull << (((uint64_t)name * 0x9E3779B97F4A7C15ull) >> 58);
}

/* ------------------------------------------------------------------ cascade scratch */

typedef struct embi_cand {
    uint8_t oset;        /* importance and origin rank: normal UA 1, USER 2, AUTHOR 3; important
                          * AUTHOR 4, USER 5, UA 6 */
    bool important;
    uint8_t origin;      /* EMBI_ORIGIN_* */
    uint16_t layer;      /* layer key */
    bool attr;           /* element-attached (style attribute): beats every layer of its oset */
    embi_sel_spec spec;
    uint64_t order;
    const embi_pdecl *d;
} embi_cand;

typedef struct embi_win {
    int32_t cand;        /* index into the candidate list */
    uint16_t orig;       /* the longhand (as written) that the candidate sets */
} embi_win;

typedef struct embi_cust_win {
    embi_atom name;
    const embi_pdecl *d;
    uint32_t order;      /* candidate index of the winning declaration */
} embi_cust_win;

/* A restyle that changed only custom properties (embi_style_enter_custom_only): the style old takes under a parent whose
 * map is now pcustom. Both styles hold a reference while the entry is kept (one resolve pass). */
typedef struct embi_cswap_slot {
    const embi_style *old;
    const embi_custom_map *pcustom;
    const embi_style *nw;
} embi_cswap_slot;
#define EMBI_CSWAP_SLOTS 1024u

typedef struct embi_sctx {
    embi_style_engine *eng;
    const embi_style *parent;       /* nullptr while the initial style is built */
    const embi_style *init;         /* nullptr while the initial style is built */
    const embi_custom_map *pcustom; /* the parent's custom properties (embi_style_map_of) */
    const embi_custom_map *ccustom; /* the element's custom properties (computed) */
    bool custom_ready;              /* ccustom is final: var() reads it */
    bool custom_passthrough;        /* build_custom took the parent's map as it is (nothing declared or reset) */
    bool custom_decl;               /* build_custom computed declarations over the parent's map, and reset nothing */
    uint32_t sflags;                /* EMBI_STYLEF_* of the style being built */
    bool inh_reset;                 /* the cascade took a non-inherited property from the parent (EMBI_STYLEF_INHERIT_RESET) */
    uint64_t vrefs;                 /* the custom properties var() looked up for it (embi_style_vbit) */
    uint64_t vval;                  /* ... by the values of its properties (not those of its custom properties) */
    bool attr_custom;               /* its style attribute declares custom properties, and nothing else */
    uint64_t pread;                 /* the groups of the parent whose values the cascade read (embi_style_parent_value) */
    double root_px;                 /* computed font size of the root element */
    bool is_root;
    uint32_t gen;
    uint64_t dirty;                 /* groups that differ from their source */
    const embi_value *ovr[EMBI_PROP_COUNT];
    uint32_t ovr_gen[EMBI_PROP_COUNT];
    embi_win win[EMBI_PROP_COUNT];
    uint32_t win_gen[EMBI_PROP_COUNT];
    uint16_t targets[EMBI_PROP_COUNT];
    uint32_t ntargets;
    embi_cand *cands;
    uint32_t ncands, capcands;
    embi_cust_win *cw;
    uint32_t ncw, capcw;
    bool unsafe;
    bool stateful;                  /* the gather looked at a rule that reads another element's user-action state (embi_sentry.state) */
    /* the position-dependent entries the element's own gather looked at (embi_sentry.unsafe) and whether each matched; uover: more
     * than EMBI_SHARE_UENTS, or one looked at by a pseudo-element's gather */
    const embi_sentry *uent[EMBI_SHARE_UENTS];
    bool umatch[EMBI_SHARE_UENTS];
    uint32_t nuent;
    bool uover;
    embi_element *el;               /* the element (the originating one for a pseudo-element), for attr() */
    bool dark;                      /* used color scheme of the element (light-dark) */
    uint16_t wm;                    /* writing-mode keyword of the element */
    uint16_t dir;                   /* direction keyword of the element */
    const embi_sset *sets[3];       /* the origins that apply: UA, user, author */
    uint32_t nsets;
} embi_sctx;

/* The matched-declarations cache: the style a cascade gave an element, found again by the declarations that matched it (in cascade
 * order, with what orders them), what the cascade read of the parent style and the tag, which decide everything the cascade reads
 * (an element whose values read its attributes or its place among its siblings is not stored). What it read of the parent is
 * the parent's inherited groups and custom map, which every cascade reads (finish_groups shares them), and the other groups in
 * pmask (embi_style_parent_value: `inherit` of a property that does not inherit, the parent's display): a parent that is
 * another style with the same of those gives the same result (embi_style_parent_equiv). The slot holds a reference on the style
 * and on the parent style, so that neither address is used by another style while the slot stands. */
typedef struct embi_mcache_slot {
    const embi_style *s;
    const embi_style *parent;
    const embi_custom_map *pcustom; /* the parent's map (its style may hold none: embi_style_map_of) */
    uint64_t pmask;
    uint64_t hash;
    uint64_t tag;
    uint8_t pe;   /* the pseudo-element the cascade was for (EMBI_PE_NONE: the element) */
    bool vread;   /* the cascade's values read custom properties (var()) */
    double root_px;
    uint32_t n;
    embi_cand c[EMBI_MCACHE_MAXC];
} embi_mcache_slot;

/* ------------------------------------------------------------------ documents */

/* W6b: what the selectors of a set of rules can see of a change (inval.c). names maps (kind << 32 | lowercase atom)
 * of an id, class or attribute name that occurs outside the subject compound of some selector to the EMBI_IVM_* bits
 * of the elements its change reaches. */
/* CF1: the user-action pseudo-classes the selector state hooks answer (embi_style_mark_user_state). */
enum { EMBI_USTATE_HOVER, EMBI_USTATE_ACTIVE, EMBI_USTATE_FOCUS, EMBI_USTATE_FOCUS_VISIBLE, EMBI_USTATE_FOCUS_WITHIN,
       EMBI_USTATE_COUNT };

/* CF1: the subjects that the rules reaching descendants (EMBI_IVM_DESC) select, as features an element must have to be one:
 * (1 << 32 | lowercase tag atom), (2 << 32 | lowercase class atom) or (3 << 32 | lowercase id atom), one per rule. all: some
 * rule's subject has none of them (every descendant can be one), or more than EMBI_IVFS_MAX different features were added
 * (fs_add then degrades the set to all, and a change restyles every descendant as before CF1). Lowercase comparison makes
 * the match a superset (quirks-mode classes, non-HTML type names). */
#define EMBI_IVFS_MAX 6
typedef struct embi_ivfs {
    bool all;
    uint8_t n;
    uint64_t f[EMBI_IVFS_MAX];
} embi_ivfs;

typedef struct embi_ivset {
    embi_hashmap names;
    embi_hashmap dfeat;              /* CF1: names key -> 1 + index in fs of the subjects of its EMBI_IVM_DESC rules */
    embi_hashmap attrs;              /* the attribute names (lowered atoms) a selector reads -> 1 when a compound without a type
                                        selector names it, 2 when one with a type selector does (both: 3) */
    EMBI_VEC(embi_ivfs) fs;          /* CF1 */
    uint32_t ufs[EMBI_USTATE_COUNT]; /* CF1: 1 + index in fs for the EMBI_IVM_DESC rules of ustate (0: none) */
    uint32_t flags;   /* EMBI_IVF_* */
    uint8_t anyattr;  /* EMBI_IVM_* bits that any attribute change reaches (state pseudo-classes outside the subject) */
    uint8_t ustate[EMBI_USTATE_COUNT]; /* CF1: EMBI_IVM_* bits that a flip of a user-action state of an element reaches */
    bool valid;
} embi_ivset;

/* One tracked style change of an element (see embi_style_delta): old holds a reference. */
typedef struct embi_style_chg {
    embi_element *el;
    const embi_style *old;
    uint8_t pseudo; /* a pseudo-element style of the element changed: the worst class (EMBI_SCH_*) of those changes */
} embi_style_chg;

/* What a docstate knows of the depth of its node tree (embi_style_document_deeper_than). */
enum { EMBI_DEPTH_UNKNOWN = 0, EMBI_DEPTH_WITHIN, EMBI_DEPTH_DEEPER };

typedef struct embi_docstate {
    embi_style_engine *eng;
    embi_document *doc;
    embi_css_sheet **sheets;
    uint32_t nsheets;
    embi_sset author;
    bool dirty;
    bool resolved;
    bool observed;
    uint64_t epoch;       /* counts the resolves that did work (embi_style_document_epoch) */
    /* Whether the node tree is nested deeper than depth_limit (embi_style_document_deeper_than): EMBI_DEPTH_* */
    uint8_t depth_state;
    uint32_t depth_limit;
    uint32_t depth_walks; /* the walks of the whole tree the answer took */
    double root_px;
    embi_hashmap pseudo;  /* (element << 4 | pseudo) -> embi_style* (or nullptr: not generated) */
    embi_hashmap pmatch;  /* element -> its pseudo-elements (1 << pe) that a custom property change alone could change, as
                            of its last cascade: the generated ones, and those whose values read var() (none: absent) */
    uint32_t pe_seen;     /* the pseudo-elements (1 << pe) a style was ever computed for: the only ones pseudo can hold */
    /* element -> the pseudo-elements (1 << pe) pseudo holds an entry of, for the elements with one: a restyle or a release
     * looks up the element once instead of each kind in pe_seen (an element without a style has none). */
    embi_hashmap pmask;
    /* element -> a bloom (embi_style_vbit) of the custom property names of its parent a change of which it does not follow
     * without a restyle (embi_style_custom_follows; all ones: any name), for the elements with a style where it is not 0
     * (EMBI_NF_CUSTOM_SENS). The partial restyle of a change of custom properties alone looks at these elements and their
     * ancestors only. */
    embi_hashmap csens;
    /* Moves on whenever an entry of csens whose bloom meets cover_masks comes, goes or changes (the cover memo below). */
    uint64_t csens_epoch;
    uint64_t cover_masks; /* the masks of the cover memos that are set */
    /* The elements the partial walk marked last below an element whose children see a change of the custom properties in a
     * bloom (mask) alone (inval_walk.c, cover_build): they follow from the entries of csens that meet the mask and from the
     * tree, and a removal from the tree releases the styles of the elements below it (their entries go), so they hold while
     * csens_epoch does. */
    struct embi_cover_memo {
        const embi_element *el;
        uint64_t mask;
        uint64_t epoch;
        embi_node **nodes;
        uint32_t n, cap;
        bool ok;  /* the cover could be made (else the walk looks at every child) */
        bool set;
    } cover_memo[2];
    uint32_t cover_next;  /* the memo the next miss replaces */
    /* element -> its embi_style_ownc (an embi_alloc'd record), for the elements whose style attribute declares custom
     * properties and nothing else, as of their last cascade (embi_style_enter_own_custom). */
    embi_hashmap ownc;  /* (freed with embi_style_ownc_free) */
    /* ---- W6b (inval.c, inval_walk.c): incremental restyle and change tracking ---- */
    bool full;                  /* the next resolve restyles every element */
    bool track;                 /* a layout engine consumes the change set (embi_style_track) */
    bool verifying;             /* the full pass of EMBER_VERIFY_INCREMENTAL: a changed style is a mismatch */
    bool pseudo_changed;        /* scratch of enter_element: a pseudo-element style of the element changed */
    uint8_t pseudo_cls;         /* CF1: and the worst class (EMBI_SCH_*) of those changes */
    bool pseudo_differs;        /* scratch of enter_element in the verifying pass: one of them differs by content */
    embi_ivset iv;              /* the invalidation info of the author sheets */
    embi_hashmap ancattr;       /* attribute atom (and, for one only typed compounds name, atom and element type) -> what it
                                   reaches (embi_inval_attr_reach), valid while anc_gen is the engine's iv_gen */
    uint32_t anc_gen;
    struct {
        embi_atom a; /* 0: empty */
        embi_atom t; /* the element's type (0: none given) */
        uint8_t r;   /* EMBI_REACH_* */
    } ancfront[64];             /* a front of ancattr by the atom and the type (cleared with it) */
    embi_hashmap dmap;          /* element -> EMBI_IVD_* bits: restyle needed, or something below needs it */
    embi_hashmap cmap;          /* element -> index + 1 in chg (the tracked changes) */
    EMBI_VEC(embi_style_chg) chg;
    embi_hashmap omap;          /* element -> EMBI_ORIG_* bits: the DOM changes layout must look at */
    EMBI_VEC(const embi_style *) grave;  /* old styles layout caches may be keyed by (references held) */
    /* The index + 1 in grave of a style put there lately, by a hash of its address (embi_style_grave_put): a style that is
     * there already is not put there again. An index is checked against grave before it is used, so the vector may shrink
     * and move its entries without this being cleared. */
    uint32_t grave_recent[EMBI_GRAVE_RECENT];
    uint64_t grave_dups;        /* styles not put in the grave because they were there (a count for the tests) */
    EMBI_VEC(embi_style_change) outc;  /* the last delta handed out */
    EMBI_VEC(embi_style_origin) outo;
    bool lost;                  /* tracking was dropped (too many changes, or a full restyle without a consumer) */
    uint64_t from_epoch;        /* the epoch at the last take */
    uint32_t restyled;          /* elements restyled by the last resolve */
    uint32_t restyled_custom;   /* ... of which by embi_style_enter_custom_only (their values kept) */
    uint32_t custom_followed;   /* (embi_style_restyle_stats.last_custom_followed) */
    uint32_t custom_skipped;    /* (embi_style_restyle_stats.last_custom_skipped) */
    uint32_t custom_widened;    /* (embi_style_restyle_stats.last_custom_widened) */
    uint32_t cover_hits, cover_builds; /* (embi_style_restyle_stats.last_cover_hits, last_cover_builds) */
    uint32_t restyled_own;      /* (embi_style_restyle_stats.last_own_custom) */
    uint32_t lit;               /* identities the last partial pass hashed (embi_style_restyle_stats.last_lit) */
    uint32_t swaps, swap_hits;  /* (embi_style_restyle_stats.last_swaps) */
    uint64_t total_restyled, partial_passes, full_passes, skipped_resolves;
    uint32_t cls_layout, cls_paint, cls_refresh;  /* classes of the last delta */
} embi_docstate;

/* The flattened form of one rule: its compiled selectors and preparsed declarations. Sheets are
 * immutable and retained by the engine, so a rule (and the nesting parent it was compiled against)
 * is parsed once per engine however often the sets are re-flattened. */
typedef struct embi_rcache_rec {
    const embi_css_rule *rule;
    const embi_sel_list *nest;
    const embi_sel_list *list;   /* nullptr: the selector list is invalid */
    const embi_pdecl *pds;
    uint32_t nd;
} embi_rcache_rec;

/* One entry of the style sharing cache. The entry holds one reference on its style and one on the parent style it was
 * computed under; another parent is the same input when embi_style_parent_equiv says so for pmask (the groups the cascade read
 * beyond the inherited ones). The key does not hold the user-action states of the ancestors: a slot whose gather looked at a
 * rule that reads one is taken only while no element is in one. */
typedef struct embi_share_slot {
    uint64_t key;
    const embi_style *s;
    const embi_style *parent;
    const embi_custom_map *pcustom; /* the parent's map (its style may hold none: embi_style_map_of) */
    uint64_t pmask;
    bool stateful; /* the gather looked at a rule that reads another element's user-action state: the slot is the same input
                    * only while no element is in one */
    bool sidle;    /* no element was in a user-action state when the slot was stored */
    uint64_t pass; /* the pass that stored the slot (e->pass_no) */
    /* the position-dependent entries the gather looked at, with their outcomes: a hit needs the same outcomes */
    uint32_t nuent;
    const embi_sentry *uent[EMBI_SHARE_UENTS];
    bool umatch[EMBI_SHARE_UENTS];
    /* The pseudo-elements of the element that stored the slot (resolve.c generate_pseudos): pel (only compared, never read)
     * got the final style pfinal (a reference) and generated the pseudo-elements in pgen (plive: its ds->pmatch bits), whose
     * styles are pst (references; npst of them, those of ppe); pok: they depended on nothing beyond what the key holds,
     * pcustom and pfinal, and there were at most EMBI_SHARE_PSEUDOS of them. */
    const embi_element *pel;
    const embi_style *pfinal;
    uint32_t pgen, plive;
    bool pok;
    uint8_t npst;
    uint8_t ppe[EMBI_SHARE_PSEUDOS];
    const embi_style *pst[EMBI_SHARE_PSEUDOS];
} embi_share_slot;

/* ------------------------------------------------------------------ engine */

/* ---- VARMEM: the memory of values that change with custom properties.
 *
 * A drag that sets a new value of a custom property on every move (the editor's splitter sets --left on the workspace) makes
 * new values on every move: the style attribute's declarations, the custom property maps and their token lists, the value
 * of each declaration that reads the property through var(), and what is computed from those (calc(), em). None of them may
 * live as long as the engine. They follow the lifetime rule of animated values (style.h, value blocks): each lives in a value
 * block that the style groups pointing into it pin, and goes with the last of them.
 * - A var() value (compute_var) is parsed into scratch memory and deep-copied into a block of its own, with its canonical
 *   record (embi_style_canon_vol): equal values are still one pointer. The cache record of its text (embi_varrec) goes with
 *   the block. A value computed from a block's value (finalize: calc(), em, relative colors) goes to a block too.
 * - A style attribute's declarations (embi_attrrec) live in a block that the record holds while it is cached; records that
 *   no restyle used for a while are dropped when their number doubles.
 * - Custom property maps and their token lists are counted by the styles that hold them (intern.c).
 * The permanent canonical values (style sheets, initial values) stay in the engine arena. When one of them is a value
 * that a block holds already, that block is kept for good (embi_style_canon): a permanent holder never points into memory
 * that goes.
 * Between the computation of a value and the group that holds it, the cascade holds its block (embi_style_vblock_hold); the
 * holds are let go when the element's style is built (embi_style_vblock_release_holds). */
enum { EMBI_VB_ANIM = 0, EMBI_VB_VAR = 1 };

typedef struct embi_canon_rec embi_canon_rec;
typedef struct embi_varrec embi_varrec;
typedef struct embi_vpiece embi_vpiece;

struct embi_style_vblock {
    embi_arena ar;
    uint32_t pins; /* groups that point into the block (and VARMEM holds) */
    bool held;     /* the animation layer has not dropped it yet (VARMEM: the attribute record, or the cascade, holds it) */
    bool sealed;   /* its pieces are in the page map */
    bool kept;     /* VARMEM: a permanent canonical value is in it: never freed before the engine */
    uint8_t kind;  /* EMBI_VB_* */
    embi_style_vblock *next; /* on the free list */
    embi_vpiece *pieces;     /* its pieces while sealed; the array is kept across reuse */
    uint32_t npieces, cappieces;
    const embi_arena_block *sealed_last; /* the arena at the seal, to check that it did not grow after it */
    size_t sealed_used;
    embi_canon_rec *canon;   /* VARMEM: the canonical records in its memory (they leave the engine's table with it) */
    embi_varrec *recs;       /* VARMEM: the var() cache records whose value is in it (freed with it) */
};

/* A value of a declaration with var() (compute.c compute_var), for one longhand and one substituted text. A heap block: it
 * goes with the value block of its value (VARMEM), or when the cache is cleared. */
struct embi_varrec {
    uint64_t key;           /* its key in the engine's vcache */
    uint32_t serial;        /* the declaration (embi_pdecl.serial) */
    uint32_t len;
    uint16_t orig;          /* the longhand */
    uint16_t prop;          /* the declared property (a shorthand gives other longhands from the same text) */
    const embi_value *v;    /* the canonical value, nullptr when the text is invalid for the longhand */
    embi_style_vblock *blk; /* the block v is in, nullptr when v outlives the record */
    embi_varrec *prev, *next; /* blk's records */
    char text[];            /* the text after substitution */
};

/* VARMEM: a cached style attribute (cascade.c embi_style_gather_attr). */
typedef struct embi_attrrec embi_attrrec;
struct embi_attrrec {
    embi_style_declrec r;   /* its declarations; the text and every part are in b */
    uint64_t key;           /* its key in the engine's attrs */
    uint64_t pass;          /* the last resolve pass that used it */
    embi_style_vblock *b;   /* its memory, held while the record is cached */
    EMBI_VEC(embi_style_vblock *) xp; /* the blocks of canonical values it took from elsewhere, pinned */
    embi_attrrec *prev, *next;
};

#define EMBI_STYLE_VCACHE_MAX 65536u
#define EMBI_STYLE_ATTR_SWEEP_MIN 32u

struct embi_style_engine {
    embi_fontdb *fonts;
    embi_style_env env;
    embi_style_callbacks cb;
    embi_arena arena;
    embi_css_sheet *ua_sheet;     /* nullptr until the UA set is first flattened (embi_style_ua_ensure) */
    bool ua_ready;                /* e->ua is flattened for the current environment */
    bool ua_used;                 /* this engine counts as a user of the shared UA sheet */
    embi_sset ua;
    embi_sset user;
    embi_css_sheet **user_sheets;
    uint32_t nuser_sheets;
    embi_css_sheet **retained;   /* every sheet ever attached (one reference each): kept alive for slices */
    uint32_t nretained, capretained;
    embi_hashmap docs;           /* embi_document* -> embi_docstate* */
    embi_docstate *ds_last;      /* the state embi_style_ds_find found last (forgotten with its document) */
    embi_hashmap vtab;           /* text hash -> canonical value record */
    embi_hashmap gtab;           /* group hash -> group */
    embi_hashmap stab;           /* style hash -> style */
    embi_hashmap ctab;           /* CF1: content hash -> custom property map (embi_style_custom_intern) */
    embi_custom_map *custom_live; /* every live custom map (embi_custom_map.prev/next) */
    embi_hashmap cvtab;          /* token list hash -> its canonical copy (cust_canon), the value of map entries */
    embi_hashmap cvown;          /* the canonical copies' token arrays -> their records */
    size_t cv_bytes;             /* the canonical copies' bytes */
    embi_hashmap hints;          /* presentational hint cache: hash -> embi_style_declrec */
    embi_hashmap attrs;          /* VARMEM: style attribute cache: hash -> embi_attrrec */
    embi_attrrec *attr_list;     /* every cached style attribute */
    uint32_t nattrs, attr_sweep; /* their number, and the number at which the unused ones are dropped */
    size_t attr_bytes;           /* the records' bytes (their blocks are in vblock_bytes[EMBI_VB_VAR]) */
    uint32_t decl_serial;        /* the last embi_pdecl.serial given out */
    EMBI_VEC(embi_style_vblock *) vhold; /* VARMEM: the blocks the running cascade holds */
    embi_hashmap rcache;         /* flatten cache: rule/nest hash -> embi_rcache_rec (sheets are immutable) */
    const embi_value *w_med;     /* the used initial border/outline width (medium, 3px) */
    uint64_t cache_hits, cache_misses;
    uint64_t cache_xhits;        /* the hits of slots an earlier pass stored (embi_style_share_pass) */
    const void *share_ds;        /* the document state the sharing slots were stored for, and its root font size */
    double share_root_px;
    const embi_custom_map *mdiff_x, *mdiff_y; /* the last two maps compared by the sharing cache, and the names that differ */
    uint64_t mdiff;
    const embi_style *init;
    const embi_value *initial_raw[EMBI_PROP_COUNT];
    embi_sctx sc;
    embi_bloom bloom;
    embi_share_slot cache[EMBI_STYLE_CACHE_SLOTS];
    uint64_t cache_key[EMBI_STYLE_CACHE_SLOTS]; /* the key of each slot of cache that holds a style (0 for the others): a lookup
                                                 * reads one line for the ways of a set, not one line of each slot */
    embi_mcache_slot mcache[EMBI_MCACHE_SLOTS];
    uint64_t mcache_hits, mcache_misses;
    bool share_used, mcache_used;             /* some slot of cache or mcache may be filled */
    uint16_t share_filled[EMBI_STYLE_CACHE_SLOTS]; /* the slots of cache filled since the last clear (nshare_filled of them) */
    uint8_t share_next[EMBI_STYLE_CACHE_SLOTS / EMBI_STYLE_CACHE_WAYS]; /* the way of each set of cache a new key takes next */
    uint32_t nshare_filled;
    uint8_t mcache_filled[EMBI_MCACHE_SLOTS];      /* (the same for mcache) */
    uint32_t nmcache_filled;
    embi_cswap_slot cswap[EMBI_CSWAP_SLOTS]; /* (embi_style_enter_custom_only) */
    uint32_t ncswap;                          /* entries in use ... */
    uint16_t cswap_used[EMBI_CSWAP_SLOTS];    /* ... and their slots */
    /* Set by the partial walk while it runs: adds the ancestors of the element being restyled that the walk has not pushed
     * yet to the bloom (it pushes them only when some restyle below them matches selectors). */
    void (*bloom_fill)(void *user);
    void *bloom_fill_user;
    uint64_t pseudo_shared;       /* elements whose pseudo-element styles came from a sharing-cache slot */
    uint64_t uent_bloom_skips;    /* entries a slot need not check again: the ancestor filter turned them down (cascade.c) */
    embi_css_sheet **font_sheets; /* sheets whose @font-face rules are registered */
    uint32_t nfont_sheets, capfont_sheets;
    embi_hashmap face_done;       /* @font-face rules (by address) whose face is registered or failed for good */
    bool font_pending;            /* the load_font callback said a source is not there yet (embi_style_font_defer) */
    embi_str font_base;           /* base URL passed to load_font for sheets registered next */
    embi_sel_ctx selctx;
    embi_sel_hooks hooks;         /* the selector state hook (embi_style_set_sel_hooks); hooks.state nullptr when none */
    bool (*state_idle)(void *user); /* optional: true when no element is hovered, pressed or focused (embi_style_set_state_idle) */
    bool uses_state;              /* an author or user sheet has a :hover, :active or :focus* selector (never reset) */
    embi_sb sb;
    uint32_t nstyles, ngroups, ncustom;
    size_t style_bytes, group_bytes, custom_bytes;
    bool init_built;
    embi_ivset iv;                /* W6b: invalidation info of the UA and user sheets */
    uint32_t iv_gen;              /* counts the builds of the invalidation info (this one's and every document's) */
    bool attrfn_inline;           /* W6b: a style attribute or hint declaration used attr() (sticky) */
    embi_style_anim_hooks anim;   /* W6c: the animation layer (anim_hook.c) */
    bool keep_live;               /* a resolve leaves the elements sampled without a restyle as they are (embi_style_set_keep_live) */
    /* The values of declarations with var() (compute.c compute_var), keyed by the declaration, the longhand and the text after
     * substitution: a restyle that substitutes the same text (every frame of an animation) parses nothing into the engine
     * arena. The substitution itself goes to vscratch, which is rewound after each use. */
    embi_arena vscratch;
    embi_hashmap vcache;          /* key hash -> embi_varrec */
    embi_sb vsb;
    uint32_t nvcache;
    size_t vcache_bytes;
    /* WPTASAN (vblock.c): the value blocks of the animation layer. vpages maps a page of memory to the chain of the pieces of
     * sealed blocks on it (nvpieces of them in all); vpins maps a group that points into some block to the block (or, tagged with bit 0, to an embi_vpin_list
     * when it points into several). */
    embi_hashmap vpages;
    uint8_t *vfilter; /* a counting filter in front of vpages (vblock.c) */
    uint32_t nvpieces;
    embi_hashmap vpins;
    uint32_t nvblocks[2];         /* by kind (EMBI_VB_*): embi_style_vblock_count is the animation layer's */
    size_t vblock_bytes[2];
    embi_style_vblock *vfree; /* freed blocks kept for reuse (their arena reset to its first block) */
    uint32_t nvfree;
    /* WPTASAN: the restyle that apply runs in (embi_style_anim_pass, embi_style_anim_own_change) */
    uint64_t pass_no;             /* counts the resolve passes */
    uint8_t own_change;           /* EMBI_OWN_*: why the element being styled is restyled */
    /* The partial walk's hint: the parent of the element it enters contains no element in a user-action state (so neither
     * does the element: state_relevant), and what embi_style_enter_element found of the element it entered last. */
    bool state_out_parent;
    bool state_out_el;
    uint32_t debug_poison_reads;  /* WPTASAN test hook (embi_style_debug_poison_reads) */
    /* The frame stack of the partial walk (inval_walk.c), kept from pass to pass (nullptr while a pass holds it), and its
     * lists of marked nodes (kept with it) */
    void *pw_st;
    uint32_t pw_cap;
    void *pw_marked, *pw_under;
    uint32_t pw_capmarked, pw_capunder;
};

/* ------------------------------------------------------------------ intern.c */

/* Canonical copy of a value: simple values are deduplicated by their serialization. The result
 * lives as long as the engine (VARMEM: a value block it is found in is kept). */
const embi_value *embi_style_canon(embi_style_engine *e, const embi_value *v);
/* VARMEM: the canonical value equal to v, for a holder that pins blocks (a style group, through the cascade's hold, or an
 * attribute record). Found: that value, and *blk its block (nullptr when it is in the engine arena). Not found: v is copied
 * into the open block `into`, and canonical there when it is simple (it leaves the table with the block): a deep copy when
 * deep is set, else the struct alone (its parts are in the block already); *blk = into. With into nullptr a block is opened
 * for it, sealed and held by the running cascade (embi_style_vblock_hold), and *blk is that block. */
const embi_value *embi_style_canon_vol(embi_style_engine *e, const embi_value *v, embi_style_vblock *into, bool deep,
                                       embi_style_vblock **blk);
/* VARMEM: takes the canonical records of a block that goes out of the engine's table. */
void embi_style_canon_forget(embi_style_engine *e, embi_style_vblock *b);
/* A group with the given values (one per slot, canonical), owned by the caller (one reference). */
const embi_style_group *embi_style_group_intern(embi_style_engine *e, uint32_t gid,
                                                const embi_value *const *vals);
/* A style over the groups and the custom map. Each group carries one reference for this call,
 * which the style takes over (or releases when an equal style already exists). The result is owned
 * by the caller. */
/* CF1: the custom property map with these n entries (sorted by name): an earlier live map with the same names and the
 * same tokens, else a new one. Equal maps are one object, so a restyle that computes the same custom properties again
 * gives the same style (and the descendants that inherit them are not restyled). The result belongs to no one until a
 * style holds it: pass it to embi_style_intern_flags or embi_style_intern_swap (each style made takes a reference, and
 * embi_style_unref drops it) before any style is released, or take a reference with embi_style_custom_ref. */
const embi_custom_map *embi_style_custom_intern(embi_style_engine *e, const embi_cust_entry *ents, uint32_t n);
/* The same, for entries of which those with the name and the tokens of an entry of ref (an interned map, sorted by name) are
 * canonical already: they are not looked up again (a map built over its parent's takes most of its entries from it). */
const embi_custom_map *embi_style_custom_intern_ref(embi_style_engine *e, const embi_cust_entry *ents, uint32_t n,
                                                    const embi_custom_map *ref);
/* The same, for entries that all come from interned maps (their tokens are canonical) and whose parts sum to sum (a merge
 * of maps, which has the sum from theirs). */
const embi_custom_map *embi_style_custom_intern_sum(embi_style_engine *e, const embi_cust_entry *ents, uint32_t n,
                                                    uint64_t sum);
embi_style *embi_style_intern_flags(embi_style_engine *e, const embi_style_group *const *groups,
                                    const embi_custom_map *custom, uint32_t flags, uint64_t vrefs);
/* The style with old's groups, flags and vrefs and the custom map custom, owned by the caller: the interned one when it exists,
 * else a new one that refers to old's groups through old (or the style old refers to them through). */
const embi_style *embi_style_intern_swap(embi_style_engine *e, const embi_style *old, const embi_custom_map *custom);
/* The same with the vrefs vrefs. */
const embi_style *embi_style_intern_swap_v(embi_style_engine *e, const embi_style *old, const embi_custom_map *custom,
                                           uint64_t vrefs);
embi_style *embi_style_intern(embi_style_engine *e, const embi_style_group *const *groups,
                              const embi_custom_map *custom);
void embi_style_ref(const embi_style *s);
void embi_style_unref(embi_style_engine *e, const embi_style *s);
/* A reference to a custom map held by something other than a style (nullptr: nothing); the last one frees it. */
void embi_style_custom_ref(const embi_custom_map *map);
void embi_style_custom_unref(embi_style_engine *e, const embi_custom_map *map);
/* Frees an interned map no style took (nothing else may hold it: an interning's result that is not used). */
void embi_style_custom_release(embi_style_engine *e, const embi_custom_map *map);
/* Frees the custom maps that are left (a style that outlived its engine). Called by the engine's destroy. */
void embi_style_custom_free_all(embi_style_engine *e);

/* Contribution of one slot to a group hash. A group hash is the XOR over its slots, so a group that
 * differs from a base group in a few slots is hashed from the base hash in O(changed slots). */
uint64_t embi_style_slot_mix(uint32_t slot, const embi_value *v);
/* Interns a group whose slot hash is xh (computed with embi_style_slot_mix). Takes a reference. */
const embi_style_group *embi_style_group_intern_xh(embi_style_engine *e, uint32_t gid,
                                                   const embi_value *const *vals, uint64_t xh);

/* ------------------------------------------------------------------ vblock.c (WPTASAN) */

/* A new group pins the value blocks its slots point into; a freed group unpins them (intern.c calls these). */
void embi_style_vpin_group(embi_style_engine *e, const embi_style_group *g);
void embi_style_vunpin_group(embi_style_engine *e, const embi_style_group *g);
/* Engine teardown: frees the blocks that are left. */
void embi_style_vblocks_free(embi_style_engine *e);
/* VARMEM: a new block of values computed from custom properties, held by the caller (drop it, or hold it for the cascade). */
embi_style_vblock *embi_style_vblock_open_var(embi_style_engine *e, size_t block_size);
/* VARMEM: the VAR block p lies in (a sealed one), or nullptr. */
embi_style_vblock *embi_style_vblock_var_of(const embi_style_engine *e, const void *p);
/* VARMEM: the running cascade holds b until embi_style_vblock_release_holds (the end of the element's cascade). */
void embi_style_vblock_hold(embi_style_engine *e, embi_style_vblock *b);
void embi_style_vblock_release_holds(embi_style_engine *e);
/* VARMEM: a pin of a holder other than a group (an attribute record), and its release. */
void embi_style_vblock_pin(embi_style_vblock *b);
void embi_style_vblock_unpin(embi_style_engine *e, embi_style_vblock *b);
/* VARMEM: b holds a permanent canonical value: it stays until the engine goes. */
void embi_style_vblock_keep(embi_style_vblock *b);
/* VARMEM (compute.c): frees the var() cache records of a block that goes; and every record (the cache starts over). */
void embi_style_varrecs_drop(embi_style_engine *e, embi_style_vblock *b);
void embi_style_vcache_clear(embi_style_engine *e);
/* VARMEM (cascade.c): drops every cached style attribute (engine teardown). */
void embi_style_attrs_free(embi_style_engine *e);

/* ------------------------------------------------------------------ flatten.c */

/* Flattens the rules of a sheet set. Clears the set first. */
void embi_style_flatten_sheets(embi_style_engine *e, embi_sset *set, embi_css_sheet *const *sheets,
                               uint32_t n, uint8_t origin, const embi_style_env *env);
void embi_style_sset_free(embi_sset *set);
/* Font faces of a sheet set (run when the set is attached). */
void embi_style_register_fonts(embi_style_engine *e, embi_css_sheet *const *sheets, uint32_t n,
                               const embi_style_env *env);
/* Whether a compiled selector depends on something style sharing cannot key on. */
bool embi_style_sel_unsafe(const embi_sel_complex *c);
/* Whether the selector reads a user-action state (:hover, :active, :focus, :focus-visible, :focus-within). */
bool embi_style_sel_state(const embi_sel_complex *c);
/* ... of an element other than its subject (an ancestor's, or any inside :is(), :where(), :not() or :has()). */
bool embi_style_sel_anc_state(const embi_sel_complex *c);
/* Preparses a declaration list into the engine arena. */
const embi_pdecl *embi_style_preparse(embi_style_engine *e, const embi_css_decl *decls, uint32_t n,
                                      uint32_t *count);
/* VARMEM: preparses a style attribute's declarations into the open block of its record r (the canonical values it takes
 * from other blocks are pinned in r->xp). */
const embi_pdecl *embi_style_preparse_attr(embi_style_engine *e, embi_attrrec *r, const embi_css_decl *decls,
                                           uint32_t n, uint32_t *count);

/* ------------------------------------------------------------------ cascade.c */

/* Appends one candidate per declaration. layer is the normal layer key. */
void embi_style_push_decls(embi_sctx *sc, const embi_pdecl *decls, uint32_t n, uint8_t origin,
                           uint16_t layer, embi_sel_spec spec, uint64_t order, bool attr);
/* Matches el (or its pseudo-element pe) against the entries of a set. */
void embi_style_gather(embi_sctx *sc, const embi_sset *set, embi_element *el, embi_sel_pseudo pe,
                       const embi_bloom *anc, embi_sel_ctx *selctx);
void embi_style_cands_sort(embi_sctx *sc);
/* The style attribute, appended to the candidates. */
void embi_style_gather_attr(embi_style_engine *e, embi_sctx *sc, embi_element *el);
/* Copies an attribute value out as UTF-8 (free the buffer with embi_free). */
embi_str embi_style_attr_utf8(const embi_dstr *d, size_t *cap_out, char **buf_out);
/* Frees ds->ownc and its records (resolve.c). */
void embi_style_ownc_free(embi_docstate *ds);
/* Whether a style attribute value declares custom properties and nothing else (and at least one). */
bool embi_style_attr_custom_only(embi_style_engine *e, const embi_dstr *value);
/* Computes the element's values from the gathered candidates and returns its style (owned). */
embi_style *embi_style_cascade_finish(embi_style_engine *e, embi_sctx *sc);
/* The first steps of embi_style_cascade_finish alone: the custom properties of the gathered candidates (sc->ccustom,
 * sc->cw, sc->custom_decl, sc->custom_passthrough; sc->vrefs the names their var()s looked up). */
void embi_style_cascade_custom(embi_style_engine *e, embi_sctx *sc);
/* Builds a style from the computed values (dirty groups interned, clean groups shared). */
embi_style *embi_style_finish_groups(embi_style_engine *e, embi_sctx *sc);

/* ------------------------------------------------------------------ compute.c */

const embi_value *embi_style_initial_value(const embi_sctx *sc, uint16_t p);
const embi_value *embi_style_parent_value(const embi_sctx *sc, uint16_t p);
void embi_style_set_ovr(embi_sctx *sc, uint16_t p, const embi_value *v);
bool embi_style_touched(const embi_sctx *sc, uint16_t p);
const embi_value *embi_style_elem_value(const embi_sctx *sc, uint16_t p);
void embi_style_compute_target(embi_sctx *sc, uint16_t t);
uint32_t embi_style_origs(const embi_pdecl *d, uint16_t *out, uint32_t cap);
uint16_t embi_style_target(const embi_sctx *sc, uint16_t o);
bool embi_style_var_lookup(void *user, embi_str name, embi_css_slice *value);
void embi_style_fix_display(embi_sctx *sc);
void embi_style_fix_widths(embi_sctx *sc);
void embi_style_fix_text_align(embi_sctx *sc);
bool embi_style_scheme_dark(const embi_sctx *sc, const embi_value *scheme);
/* The element's used color scheme is dark (Color Adjust 1, section 2.2). */
const embi_value *embi_style_finalize_value(embi_sctx *sc, uint16_t p, const embi_value *v);

/* ------------------------------------------------------------------ resolve.c */

/* Drops every slot of the sharing (identity) cache. */
void embi_style_share_clear(embi_style_engine *e);
/* A restyle pass of ds starts: the sharing slots earlier passes of ds stored stay (they hold what decides their styles),
 * those of another document or root font size go. */
void embi_style_share_pass(embi_style_engine *e, const embi_docstate *ds);
/* Drops the answers kept by embi_style_enter_custom_only (and their references). */
void embi_style_cswap_clear(embi_style_engine *e);
/* Whether a cascade that read the groups in pmask of parent a, besides its inherited groups and custom map, reads the same of
 * parent b. */
bool embi_style_parent_equiv(const embi_style *a, const embi_style *b, uint64_t pmask);

/* pcustom: the parent's custom map (embi_style_map_of). */
void embi_style_sc_setup(embi_style_engine *e, const embi_docstate *ds, const embi_style *parent, const embi_custom_map *pcustom,
                         bool is_root);
/* The custom map of a styled element: its own, or the nearest ancestor's whose style holds one (embi_style_map_of). */
const embi_custom_map *embi_style_el_map(const embi_element *el);
/* The text of a custom property in a map (false: the map has no entry of that name). */
bool embi_style_map_text(const embi_custom_map *m, embi_atom name, embi_sb *sb);
void embi_style_gather_all(embi_style_engine *e, embi_sctx *sc, embi_element *el, embi_sel_pseudo pe, const embi_bloom *anc);
void embi_style_forget_document_walk(embi_style_engine *e, embi_document *doc);
/* Releases the styles of a detached subtree (its elements and their pseudo-elements). */
void embi_style_release_subtree(embi_style_engine *e, embi_docstate *ds, embi_node *root);
/* Drops every reference held by the sharing cache. */
void embi_style_cache_clear(embi_style_engine *e);
/* Drops the matched-declarations cache and the custom swaps (what embi_style_cache_clear drops but the sharing slots). */
void embi_style_match_cache_clear(embi_style_engine *e);
/* Empties a slot of the matched-declarations cache: its references, and the pins on the blocks of its candidates. */
void embi_style_mcache_slot_drop(embi_style_engine *e, embi_mcache_slot *m);
void embi_style_value_serialize(embi_sb *sb, const embi_value *v);

/* ------------------------------------------------------------------ fontface.c */

/* Registers one @font-face rule with the engine's font registry. base is the sheet's base URL
 * (passed to the embedder's load_font callback). */
void embi_style_font_face_rule(embi_style_engine *e, embi_str base, const embi_css_rule *r);

/* ------------------------------------------------------------------ hints.c */

/* Presentational hints of an element, appended to the candidates. */
void embi_style_gather_hints(embi_style_engine *e, embi_sctx *sc, embi_element *el);

/* ------------------------------------------------------------------ ua.c */

/* The shared UA sheet: see style.h (embi_style_ua_sheet and friends). The engine flattens it into e->ua on first
 * use: every reader of e->ua calls embi_style_ua_ensure first. */

/* ------------------------------------------------------------------ helpers */

static inline bool embi_str_is_custom(embi_str s)
{
    return s.len >= 2 && s.ptr[0] == '-' && s.ptr[1] == '-';
}

static inline embi_str embi_style_copy_str(embi_arena *a, embi_str s)
{
    char *p = embi_arena_alloc(a, s.len + 1, 1);
    if (s.len > 0) {
        memcpy(p, s.ptr, s.len);
    }
    p[s.len] = '\0';
    return (embi_str){p, s.len};
}
