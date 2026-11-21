#pragma once
/*
 * Internal structures of the animator (W6c): shared by animator.c (the document side: states, the style hook, the frame)
 * and anim_play.c (the play state machine of one animation). Times are in seconds here (the public API in frame.h uses
 * milliseconds), NaN is the unresolved time value.
 */
#include "anim/frame.h"


#include <string.h>

#define EMBI_AN_NO_PHASE 255u

typedef struct embi_css_aspec {
    embi_atom name;
    double dur, delay, iters;
    uint8_t dir, fill, comp;
    bool paused;
    const embi_easing *ease;
} embi_css_aspec;

struct embi_an {
    embi_animator *an;
    void *user;                 /* non-null while the host has a wrapper: the id as a pointer */
    uint32_t id;
    bool orphan;                /* the host's wrapper was collected while the animation still runs */
    uint8_t kind;               /* EMBI_AN_* */
    uint64_t seq;               /* creation order */
    uint32_t slot;              /* index in an->all (WEB and CSSA records), UINT32_MAX when not listed */
    bool retired;               /* removed from the element's lists, kept for the host's wrapper until destroy */
    bool has_effect;
    bool has_timeline;
    embi_element *target;
    embi_anim_timing timing;    /* the effect's timing; rate unused */
    uint8_t composite, iter_composite;
    /* keyframes: the specified entries and the set resolved for the element's base style */
    embi_arena ar;              /* the entries */
    embi_kf_input *kfin;
    uint32_t nkfin;
    embi_arena rar;             /* the resolved set */
    embi_arena ear;             /* the timing easing when the animator's memo is full (reset with each timing) */
    const embi_kf_set *kf;
    uint64_t kf_gen;            /* the base_gen of the element state the set was resolved for (0: none) */
    /* the play state, in timeline seconds */
    double start, hold, prev, rate, pending_rate;
    uint8_t pending_task;       /* 0 none, 1 play, 2 pause */
    bool ready_resolved, finished_resolved;
    uint8_t replace_state;
    bool retained;              /* the host was told EMBI_ANN_RETAIN */
    /* CSS animations */
    embi_css_aspec css;         /* the values the style last gave (to see what changed) */
    bool css_paused_applied;
    uint8_t last_phase;         /* EMBI_PH_* of the last frame (css events), EMBI_AN_NO_PHASE: idle */
    double last_iter;
    uint8_t applied_phase;      /* the phase the overlay was last sampled in */
    bool moving_hint;
    /* transition proxies */
    embi_prop_id trans_prop;
};

#define EMBI_IMP_MAX 64
#define EMBI_EASING_MEMO_MAX 256u
#define EMBI_EASING_HASH 512u
typedef struct el_state el_state;
struct el_state {
    embi_element *el;
    const embi_style *base;     /* the last base style (a reference is held) */
    uint64_t base_gen;          /* changes when the base style changes in content */
    uint32_t ver;               /* bumped when an animation of the element changes */
    EMBI_VEC(embi_an *) anims;  /* CSS animations, then Web animations, in composite order */
    EMBI_VEC(embi_an *) tproxy; /* transition proxies (made on demand) */
    embi_transitions trans;
    embi_arena tar;             /* the values of trans (deep copies, reset when no transition runs) */
    /* The properties whose base value changed in the restyle pass dpass, when the element's own inputs changed in it
     * (EMBI_OWN_SELF); dcustom: its custom properties changed too. Its children's before-change check reads them. */
    EMBI_VEC(embi_prop_id) dprops;
    uint64_t dpass;
    bool dcustom;
    /* the !important cache: the first EMBI_IMP_MAX animated properties of the element are tracked; a property past that
     * is treated as not !important (an element animating more than 64 properties at once is not a case worth the cost) */
    uint64_t imp_gen;
    uint32_t imp_ver;
    embi_prop_id imp_props[EMBI_IMP_MAX];
    bool imp_flags[EMBI_IMP_MAX];
    uint32_t nimp;
    bool animating;             /* the last sample was time-varying */
    /* The compositor path: an element whose animations and transitions animate only transform and opacity is sampled each
     * frame without a restyle (comp_try). comp_ok is set by the restyle that last gave its style the animated values, with
     * the effects that restyle sampled (ceffs); anything that changes them (ver, base_gen) or ends a phase restyles. */
    bool comp_ok;
    uint8_t comp_mask;          /* EMBI_COMP_XF, EMBI_COMP_OP, EMBI_COMP_PAINT: what the effects and transitions animate */
    /* EMBI_COMP_PAINT: the effects and transitions animate colors. Each frame the element's slot gets the sampled colors from an
     * overlay of the slot, installed without a cascade: the layout sees a style change that only paints and the painter
     * repaints the element's records. A transform and an opacity that animate with them stay live values (EMBI_COMP_XF,
     * EMBI_COMP_OP), moved in place in the list. pn <= EMBI_COMP_PAINT_MAX. */
    uint8_t pn;
    embi_prop_id pp[12];
    const embi_node *kid_first, *kid_last; /* the children the paint set was checked against (a change restyles) */
    bool comp_xf_on;            /* the slot's style has a transform, translate, rotate or scale (not none) */
    bool comp_op_tr;            /* the slot's opacity is below 1 */
    bool comp_op_grp;           /* the slot's style has the opacity-animation group (EMBI_OVERLAY_OPACITY_ANIM) */
    bool comp_xf_grp;           /* the slot's style has the transform of a running transform animation (EMBI_OVERLAY_TRANSFORM_ANIM) */
    uint32_t comp_ver;          /* ver and base_gen when comp_ok was set */
    uint64_t comp_gen;
    EMBI_VEC(embi_anim_effect) ceffs;
    bool stale;                 /* cv_* are newer than the style slot (the element is in an->stale) */
    uint8_t cv_mask;            /* the properties cv_* holds */
    embi_value cv_xf, cv_op;    /* the sampled transform (deep copy in cvar) and opacity (a number) */
    embi_arena cvar;
    uint64_t tick_no;           /* the frame step that put the element in an->tick */
    uint8_t tick_flags;
};
#define EMBI_COMP_XF 1u
#define EMBI_COMP_OP 2u
#define EMBI_COMP_PAINT 4u
#define EMBI_COMP_PAINT_MAX 12u
#define EMBI_TICK_MOVE 1u       /* an animation or transition of the element moves */
#define EMBI_TICK_RESTYLE 2u    /* something changed that the restyle must see (a phase, an event, an end) */
#define EMBI_TICK_END 4u        /* a transition ended with the opacity group still in the slot */

typedef struct an_event {
    int kind;                   /* EMBI_CEV_*, or -1 for an animation event of a (EMBI_ANN_EV_*) */
    embi_element *el;
    embi_an *a;
    int what;                   /* EMBI_ANN_EV_* */
    embi_str name;
    double elapsed;
    double time_ms;
    embi_atom name_atom;
} an_event;

#define EMBI_OMEMO_MAX 16u

struct embi_animator {
    embi_style_engine *se;
    embi_animator_host host;
    embi_hashmap states;        /* embi_element* -> el_state* */
    EMBI_VEC(embi_an *) all;    /* WEB and CSSA records that are listed */
    EMBI_VEC(an_event) events;
    EMBI_VEC(embi_anim_effect) effs;   /* scratch of the style hook */
    EMBI_VEC(embi_trans_spec) tspec;
    /* the values tspec was built from (transition-*, writing-mode, direction): values that are never animated live as long as
     * the style engine, so the same pointers are the same values; tspec_n of them are set */
    const void *tspec_key[7];
    uint32_t tspec_n;
    /* The overlay the style hook made last (a reference on it and on its base), in the restyle pass omemo_pass: an element of the
     * same pass whose base and sampled values are the same gets the same style (the rows of a list that start the same
     * transitions), without a value block and an intern of its own. */
    const embi_style *omemo_res, *omemo_base;
    uint64_t omemo_pass;
    uint32_t omemo_flags, omemo_n;
    uint64_t omemo_hits;
    uint64_t tspec_reused, plain_restyles; /* (embi_animator_counts) */
    embi_prop_id omemo_props[EMBI_OMEMO_MAX];
    embi_overlay ov;
    uint32_t capsheets;
    bool in_apply;              /* the style hook is running: changes do not mark the element */
    bool quiet;                 /* no marking (the frame end, element removal) */
    bool declared;              /* CF2: a resolved style declared a CSS animation or transition (embi_animator_declared) */
    const void *plain_anim;     /* CF2: the last animation property group seen without either (groups are interned) */
    uint64_t seq;
    bool replace_dirty;         /* something finished or changed: the replace pass runs at the next frame */
    uint32_t next_id;
    embi_hashmap ids;           /* id -> embi_an* */
    EMBI_VEC(uint32_t) zombies; /* ids of records whose wrapper was collected (swept at the frame) */
    struct {
        embi_str text;
        const embi_easing *easing;
        bool ok;
    } *easings;                 /* memo of parsed easing texts (at most EMBI_EASING_MEMO_MAX) */
    uint32_t neasings, capeasings;
    uint16_t easing_hash[EMBI_EASING_HASH]; /* open-addressing index into easings: index + 1, 0 = empty */
    uint64_t gen_counter;
    uint64_t frame_no;          /* counts the frame steps */
    /* The elements whose animations or transitions moved (or were changed) in this frame step or the one before: two
     * generations, the older one cleared at each frame step (embi_element* -> 0). */
    embi_hashmap motion[2];
    /* The elements whose own inputs may have changed in the restyle pass decl_pass (EMBI_OWN_SELF; embi_element* -> 0), and
     * the last pass that was a full resolve (EMBI_OWN_ALL: every element's inputs may have changed). */
    embi_hashmap decl;
    uint64_t decl_pass;
    /* ... the elements of decl_pass in the order they were noted; those from decl_ix on are not in decl yet (it is only read
     * when an element's transition asks, and most passes never do) */
    EMBI_VEC(const embi_element *) declv;
    uint32_t decl_ix;
    uint64_t decl_all_pass;
    embi_hashmap pstyle;        /* embi_element* -> the parent style (a reference) of its last restyle; elements that declare transitions */
    uint32_t debug_poison_reads; /* tests, poison mode: values in poisoned memory that restyles read (hook_apply) */
    double time;                /* seconds */
    double frame_ms;
    bool want;
    uint32_t marked;
    bool installed;             /* a frame's end installed a base style: the document must update */
    bool in_frame;
    /* The compositor path. tick: the elements whose animations moved in this frame step; stale: those whose live values are
     * newer than their style slot; upd: what the painter applies after a frame step that sampled. */
    EMBI_VEC(el_state *) tick;
    EMBI_VEC(el_state *) stale;
    EMBI_VEC(embi_style_live) upd;
    uint64_t comp_samples;      /* elements sampled without a restyle, in all */
    /* The scratch of one sample (reset once the overlay is built). The values an overlay puts in a style are deep copies in a
     * value block of the style engine, which lives as long as a style group points into it (style.h, value blocks). */
    embi_arena scratch;
    /* @keyframes */
    embi_css_sheet **sheets;
    uint32_t nsheets;
    embi_style_env env;
    bool kft_valid;
    embi_kf_table kft;
    embi_arena kfar;
    uint32_t live;              /* records alive */
};

/* anim_play.c */
void embi_an_init(embi_an *a, embi_animator *an, uint8_t kind, void *user);
void embi_an_release_mem(embi_an *a);
double embi_an_effect_end(const embi_an *a);
double embi_an_cur_time(const embi_an *a);            /* seconds, NaN unresolved */
int embi_an_state(const embi_an *a);
void embi_an_resolve_pending(embi_an *a, double ready_time);
void embi_an_update_finished(embi_an *a, bool did_seek, bool sync);
void embi_an_notify(embi_an *a, int what);
void embi_an_queue_event(embi_an *a, int what);
void embi_an_touch(embi_an *a);                       /* the element must restyle, the document needs a frame */
void embi_an_play_internal(embi_an *a, bool auto_rewind, const char **err, bool *ok);
void embi_an_pause_internal(embi_an *a, const char **err, bool *ok);
void embi_an_cancel_internal(embi_an *a);
void embi_an_effect_local(const embi_an *a, embi_anim_sample *s, bool *resolved);

/* animator.c */
void embi_animator_touch_el(embi_animator *an, embi_element *el);
void embi_animator_unlist(embi_an *a);
void embi_animator_list(embi_an *a);
void embi_animator_state_add(embi_an *a);
void embi_animator_state_remove(embi_an *a);
void embi_animator_queue(embi_animator *an, const an_event *ev);
void embi_an_sync_retain(embi_an *a, bool allow_release);
void embi_animator_trans_end(embi_an *p, bool finish);
double embi_an_trans_time(const embi_an *p);
bool embi_an_trans_info(const embi_an *p, double *delay_ms, double *duration_ms);
