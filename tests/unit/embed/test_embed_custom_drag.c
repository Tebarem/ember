/*
 * A splitter drag through a custom property (a workspace whose style attribute sets --left, as an editor does on every
 * move): the input call's style pass takes its shortcuts (the workspace keeps its values with the new map, the elements
 * that only pass the map on follow), and what the page sees equals a full restyle: getComputedStyle of the readers and of
 * the descendants (their --left too), an animated element whose value reads --left, and a transition that a value read
 * through --left starts. Every resolve is compared with a full one (the engine's verification, counting). (Keyframes that
 * use var() are left out by the animation layer: an animation cannot read --left itself.)
 */
#include "input_rig.h"

#include "style/style.h"

#include <SDL3/SDL_timer.h>

static const char *k_page =
    "<style>body{margin:0} .ws{display:grid;grid-template-columns:minmax(0,1fr) 4px var(--right,100px);height:150px}"
    ".row{display:grid;grid-template-columns:var(--left,60px) 4px minmax(0,1fr)}"
    ".an{animation:grow 100s linear infinite;height:5px;width:calc(var(--left) + 10px)}"
    "@keyframes grow{from{margin-left:0}to{margin-left:100px}}"
    ".tw{width:var(--left);transition:width 100s linear;height:5px} .tc{transition:color 1s}</style>"
    "<main id=w class=ws style='--left: 60px; --right: 100px;'><div class=row id=row><div id=a><span class=tc id=tc>t</span>"
    "<input type=range id=r style='--pct:10%'></div><div id=sp></div><div id=b><div class=an id=an></div>"
    "<div class=tw id=tw></div><p id=deep><b id=leaf>x</b></p></div></div></main>";

static void frame_after(emb_view *v, uint32_t ms)
{
    SDL_Delay(ms);
    (void)embi_view_update(v);
}

static double px_of(emb_view *v, const char *js)
{
    return SDL_atof(run(v, js));
}

EMB_TEST(custom_property_drag_equals_a_full_restyle_for_what_the_page_reads)
{
    embi_incr_set_verify(2);
    const uint32_t f0 = embi_incr_verify_failures();
    emb_runtime *rt = emb_runtime_create(nullptr);
    EMB_REQUIRE(rt != nullptr);
    embi_gpu *g = nullptr;
    emb_view *v = nullptr;
    OPEN_HTML_OR_SKIP(v, rt, g, k_page);
    for (int i = 0; i < 4; i++) {
        frame_after(v, 3);
    }
    for (int i = 1; i <= 5; i++) {
        const int left = 60 + 7 * i;
        char js[160], want[32];
        SDL_snprintf(js, sizeof js, "document.getElementById('w').style.setProperty('--left', '%dpx'); true", left);
        EMB_CHECK_EQ_STR(run(v, js), "true");
        frame_after(v, 2);
        embi_style_restyle_stats rs;
        embi_style_restyle_stats_get(embi_doc_style_engine(v->doc), embi_doc_dom(v->doc), &rs);
        EMB_CHECK_EQ_INT(rs.last_own_custom, 1); /* the workspace: its old values with the new map */
        SDL_snprintf(want, sizeof want, "%dpx", left);
        EMB_CHECK_EQ_STR(run(v, "getComputedStyle(document.getElementById('leaf')).getPropertyValue('--left').trim()"),
                         want);
        EMB_CHECK_EQ_STR(run(v, "getComputedStyle(document.getElementById('r')).getPropertyValue('--left').trim()"), want);
        EMB_CHECK(SDL_strncmp(run(v, "getComputedStyle(document.getElementById('row')).gridTemplateColumns"), want,
                              strlen(want)) == 0);
        /* an animated element (its margin runs) whose width reads --left */
        const double an = px_of(v, "parseFloat(getComputedStyle(document.getElementById('an')).width)");
        EMB_CHECK(an > left + 9.5 && an < left + 10.5);
        const double am = px_of(v, "parseFloat(getComputedStyle(document.getElementById('an')).marginLeft)");
        EMB_CHECK(am >= 0.0 && am < 5.0);
        /* the width read through --left changed: a transition runs from where it was (100 s long: still near 60px) */
        const double tw = px_of(v, "parseFloat(getComputedStyle(document.getElementById('tw')).width)");
        EMB_CHECK(tw >= 59.5 && tw < left - 1.0);
        /* the column moved: the boxes of the second column moved with it */
        const double bx = px_of(v, "document.getElementById('b').getBoundingClientRect().left");
        EMB_CHECK(bx > left + 3.5 && bx < left + 4.5);
    }
    EMB_CHECK(embi_incr_verify_failures() == f0);
    embi_incr_set_verify(0);
    rig_close(v, g, rt);
}

RIG_MAIN()
