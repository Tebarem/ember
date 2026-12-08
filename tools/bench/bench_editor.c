/*
 * bench_editor: the cost of the messages a game editor's host sends to its page. The page is the Falcon engine's editor (a
 * CSS grid and flex app shell of about 1,400 elements: a virtualized hierarchy list, an inspector, an asset grid), loaded
 * from file: into an offscreen view of 1600x900 CSS px at scale 1 in the dark scheme. The host's messages (one per line of
 * a JSONL file, each line the message text) are posted through the view's host channel ("falcon": the page's
 * window.falcon.onMessage) one at a time; after each, the view renders until it is idle (the page handles a message in a
 * setTimeout(0) task and re-renders its panels, reading layout in between: those reads force synchronous layouts).
 *
 *   bench_editor [--bundle DIR] [--messages FILE] [--rounds N] [--in-flight N] [--gpu-load N] [--hover N] [--caret N]
 *                [--scroll N] [--drag N] [--gpu-split] [--budget MS] [--system-fonts] [--quiet] [--verbose]
 *                [--frame-log FILE]
 *
 * --bundle DIR     the editor bundle (index.html and its scripts and styles; default ../falcon-editor-bundle)
 * --messages FILE  the messages (default ../editor_edit_messages.jsonl)
 * --rounds N       replay the messages N times (default 1; the rounds after the first are the steady state)
 * --in-flight N    frames in flight, as a host with a swapchain has them (default 0: each frame is waited for, so the GPU
 *                  is idle when the next one records; 2 is what Falcon has)
 * --gpu-load N     the GPU work of a game under each frame: N copies of a 64 MB texture, submitted before it (default 0)
 * --drag N         after the messages, drags the left splitter (the page sets its --left variable on #workspace on every
 *                  mousemove) over N moves of 3 px, one frame after each, as a host that sends one merged move per update:
 *                  the cost of each move (the hit test, the page's handlers, the layouts they force) and of each frame
 *                  (its style, layout and display list, the observers' layouts), averaged over the moves after the first
 * --gpu-split      with --drag: before the button is released, splits the GPU time of the last drag frame (fixed part, part per
 *                  pixel, one kind of item at a time, several rects; the method is above split_draw)
 * --hover N        after the messages: N mouse moves in a sweep along a line through the toolbar buttons, the tabs and the rows of
 *                   the hierarchy (the rules of editor.css that have a :hover), one move and one frame at a time
 * --caret N         after the messages: focuses the hierarchy's search field and renders N frames paced at 60 Hz. The caret
 *                   blinks on the real clock (SDL_GetTicks, every 500 ms), not the fake one, so the frames are paced in real
 *                   time and most of them are idle (counted apart); N 240 is four seconds
 * --scroll N        after the messages: N wheel events of 40 px over the first scrollable panel (the hierarchy, the inspector
 *                   or the asset list), one per frame, down for 16 and up for 16 so every one moves
 * --budget MS       the steady-state budget of bench_budget.h on --hover, --caret, --scroll and --drag: p95 CPU
 *                   (emb_view_stats.frame_cpu_ms) and p95 GPU (submit to fence wait; n/a with --in-flight) at most MS, and
 *                   one draw call for a frame without effects. Each of them first runs 30 moves, wheel events or frames that
 *                   are not measured. Prints BUDGET PASS or BUDGET FAIL per scenario; the exit status is 1 on a FAIL. Without
 *                   --budget the same scenarios print their numbers only. The cost of the input call (hit test, handlers) is
 *                   printed apart, as "input dispatch"
 * --system-fonts   the runtime indexes and uses the machine's fonts (default off, so the numbers do not depend on them)
 * --quiet          only the summary lines
 * --verbose        the view's stats of each message's last frame
 * --frame-log FILE one line per frame that recorded something (every message frame and scenario frame), written to FILE: the
 *                  frame's CPU time (emb_view_stats.frame_cpu_ms) split into the page's scripts (the update's script steps
 *                  without the layouts they forced: embi_view_split), style and layout (all the layouts of the frame,
 *                  embi_layout_prof), display list, damage and record (emb_view_stats), and the rest of the frame; the minor
 *                  and major collections the realm ran during the frame (it reports no GC time); the items, damage
 *                  area and draws; and the live heap (embi_mem_live) and the retained scene's live chunk bytes after
 *                  the frame, in KB. A line starting with # names the columns. The bench's own output is unchanged
 *
 * Per message: the wall time from the post to the idle view (all frames: the script, its forced layouts, the frame's own
 * style, layout and paint, the GPU recording; the wait for the GPU is not counted), the number of embi_layout_document calls
 * and their time (the frame's own layout is one of them; the rest are layouts the script forced), what each did (NONE,
 * PAINT, SURGERY over the kept tree, PART: a partial relayout, FULL) and the boxes they laid out, and the recording time of
 * its frames (emb_view_stats.gpu_ms: passes, draws and uploads into the command buffer): their sum and the largest. Then
 * totals by message type. EMBER_VERIFY_INCREMENTAL=1 checks every incremental layout against a full one (slow; the times then mean nothing).
 * Use a Release build for numbers.
 */
#include <ember/ember.h>
#include <ember/ember_script.h>

#include "base/base.h"
#include "bindings/bind.h"
#include "bench_budget.h"
#include "embed/doc.h"
#include "embed/embed_int.h"
#include "embed/gfx.h"
#include "embed/script_int.h"
#include "js/runtime.h"
#include "layout/layout.h"
#include "paint/paint.h"
#include "style/style.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <SDL3/SDL.h>

#define MAX_MSGS 4096
#define MAX_TYPES 64
#define IDLE_FRAMES 3
#define MAX_FRAMES_PER_MSG 240

static void quiet_log(void *user, emb_log_level level, const char *message)
{
    (void)user;
    if (level >= EMB_LOG_WARN) {
        fprintf(stderr, "bench_editor: %s\n", message);
    }
}

static uint32_t g_replies;
static void on_host_message(void *user, const char *message, size_t len)
{
    (void)user;
    (void)message;
    (void)len;
    g_replies++;
}

static double ticks_ms(uint64_t t)
{
    return (double)t * 1000.0 / (double)SDL_GetPerformanceFrequency();
}

typedef struct msg {
    const char *text;
    size_t len;
    char type[48];
} msg;

/* The "type" of a message: the value of its first "type" key. */
static void msg_type(msg *m)
{
    SDL_strlcpy(m->type, "?", sizeof m->type);
    const char *k = SDL_strstr(m->text, "\"type\"");
    if (k == nullptr) {
        return;
    }
    const char *q = SDL_strchr(k + 6, '"');
    if (q == nullptr) {
        return;
    }
    const char *e = SDL_strchr(q + 1, '"');
    if (e == nullptr) {
        return;
    }
    size_t n = (size_t)(e - q - 1);
    if (n >= sizeof m->type) {
        n = sizeof m->type - 1;
    }
    memcpy(m->type, q + 1, n);
    m->type[n] = '\0';
}

/* How frames reach the GPU. in_flight 0: each frame is waited for before the next (the GPU is idle when a frame records).
 * in_flight N: like a host with a swapchain, up to N frames are in flight, and the oldest is waited for only when a new
 * one would make N + 1, so a frame records while the GPU still runs the ones before it. gpu_load N: each frame first
 * submits N copies of a 64 MB texture (a game's own GPU work, in its own command buffer), so the GPU is busy. */
#define MAX_IN_FLIGHT 8
static int g_in_flight;
static int g_gpu_load;
static SDL_GPUFence *g_fences[MAX_IN_FLIGHT + 1];
static int g_nfences;
static SDL_GPUTexture *g_load_src, *g_load_dst;

/* The recording times of a message's frames (emb_view_stats.gpu_ms): their sum and the largest. */
static double g_gpu_sum, g_gpu_max;

/* --budget: the scenario frame() adds its frames to (nullptr: none), and the GPU time of the last frame (submit to the fence
 * wait returning; -1 when not measured: frames in flight). */
static double g_budget_ms;
static bool g_budget_failed;
static bb_scn *g_bb;
static double g_last_gpu_ms = -1.0;

/* --frame-log: the file (nullptr: none), the scenario the frames belong to ("msg" for the messages) and the frames written. */
static FILE *g_flog;
static const char *g_flog_scn = "msg";
static uint32_t g_flog_n;

/* The collections the realm of v's document has run so far (minor and major). */
static void gc_counts(emb_view *v, uint64_t *minor, uint64_t *major)
{
    *minor = *major = 0;
    embi_script *sc = v->doc != nullptr ? embi_doc_script(v->doc) : nullptr;
    embi_bind_ctx *bc = sc != nullptr ? embi_script_bind_if(sc) : nullptr;
    embi_js_runtime *rt = bc != nullptr ? embi_bind_runtime(bc) : nullptr;
    if (rt != nullptr) {
        embi_js_mem_stats ms;
        embi_js_get_mem_stats(rt, &ms);
        *minor = ms.minor_count;
        *major = ms.major_count;
    }
}

/* One line of the frame log: the frame that just recorded (vs its stats, l0 and l1 the layout counters around it, minor0 and
 * major0 the collections before it). */
static void flog_frame(emb_view *v, const emb_view_stats *vs, const embi_layout_prof *l0, const embi_layout_prof *l1,
                       uint64_t minor0, uint64_t major0)
{
    uint64_t minor1, major1;
    gc_counts(v, &minor1, &major1);
    const double style = ticks_ms(l1->style_ticks - l0->style_ticks);
    const double layout = ticks_ms(l1->ticks - l0->ticks) - style;
    double script = ticks_ms(v->split.steps_ticks) - ticks_ms(v->split.steps_lay_ticks);
    script = script > 0.0 ? script : 0.0;
    const double other = vs->frame_cpu_ms - script - style - layout - vs->display_list_ms - vs->damage_ms - vs->record_ms;
    const uint64_t scene_kb = v->gfx != nullptr ? embi_gfx_scene_live_bytes(v->gfx) / 1024u : 0u;
    if (g_flog_n == 0) {
        fprintf(g_flog, "# scenario frame measured cpu_ms script_ms layout_ms style_ms display_list_ms damage_ms record_ms "
                        "other_ms gc_minor gc_major layouts items damage_px draws heap_kb scene_kb\n");
    }
    fprintf(g_flog,
            "%s %u %d %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f %" PRIu64 " %" PRIu64 " %" PRIu64 " %u %" PRIu64 " %u %zu %" PRIu64 "\n",
            g_flog_scn, g_flog_n, g_bb != nullptr ? 1 : 0, vs->frame_cpu_ms, script, layout, style, vs->display_list_ms,
            vs->damage_ms, vs->record_ms, other, minor1 - minor0, major1 - major0, l1->calls - l0->calls, vs->items,
            vs->damage_area, vs->gpu_draws, embi_mem_live() / 1024u, scene_kb);
    g_flog_n++;
}

static void wait_oldest(SDL_GPUDevice *dev)
{
    SDL_WaitForGPUFences(dev, true, &g_fences[0], 1);
    SDL_ReleaseGPUFence(dev, g_fences[0]);
    for (int i = 1; i < g_nfences; i++) {
        g_fences[i - 1] = g_fences[i];
    }
    g_nfences--;
}

static void gpu_load(SDL_GPUDevice *dev)
{
    if (g_gpu_load <= 0) {
        return;
    }
    if (g_load_src == nullptr) {
        const SDL_GPUTextureCreateInfo ci = {
            .type = SDL_GPU_TEXTURETYPE_2D,
            .format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
            .usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET,
            .width = 4096,
            .height = 4096,
            .layer_count_or_depth = 1,
            .num_levels = 1,
        };
        g_load_src = SDL_CreateGPUTexture(dev, &ci);
        g_load_dst = SDL_CreateGPUTexture(dev, &ci);
        if (g_load_src == nullptr || g_load_dst == nullptr) {
            g_gpu_load = 0;
            return;
        }
    }
    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(dev);
    if (cmd == nullptr) {
        return;
    }
    SDL_GPUCopyPass *cp = SDL_BeginGPUCopyPass(cmd);
    for (int i = 0; i < g_gpu_load; i++) {
        const SDL_GPUTextureLocation a = {.texture = (i & 1) ? g_load_dst : g_load_src};
        const SDL_GPUTextureLocation b = {.texture = (i & 1) ? g_load_src : g_load_dst};
        SDL_CopyGPUTextureToTexture(cp, &a, &b, 4096, 4096, 1, false);
    }
    SDL_EndGPUCopyPass(cp);
    (void)SDL_SubmitGPUCommandBuffer(cmd);
}

/* One frame: render and submit (the waits for the GPU are not counted). Returns the render's answer; *ticks gets the host
 * time. */
static bool frame(SDL_GPUDevice *dev, emb_view *v, uint64_t *ticks)
{
    gpu_load(dev);
    g_last_gpu_ms = -1.0;
    embi_layout_prof l0;
    uint64_t minor0 = 0, major0 = 0;
    embi_layout_engine *le = g_flog != nullptr && v->doc != nullptr ? embi_doc_layout_engine(v->doc) : nullptr;
    if (le != nullptr) {
        embi_layout_prof_get(le, &l0);
        gc_counts(v, &minor0, &major0);
    }
    uint64_t t0 = SDL_GetPerformanceCounter();
    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(dev);
    if (cmd == nullptr) {
        return false;
    }
    bool changed = emb_view_render(v, cmd);
    const uint64_t ts = SDL_GetPerformanceCounter();
    SDL_GPUFence *f = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
    *ticks += SDL_GetPerformanceCounter() - t0;
    emb_view_stats vs;
    memset(&vs, 0, sizeof vs);
    vs.size = sizeof vs;
    emb_view_stats_get(v, &vs);
    g_gpu_sum += vs.gpu_ms;
    g_gpu_max = vs.gpu_ms > g_gpu_max ? vs.gpu_ms : g_gpu_max;
    if (f != nullptr) {
        g_fences[g_nfences++] = f;
        while (g_nfences > g_in_flight) {
            wait_oldest(dev);
        }
        if (g_in_flight == 0) {
            g_last_gpu_ms = ticks_ms(SDL_GetPerformanceCounter() - ts);
        }
    }
    if (g_bb != nullptr) {
        bb_add_view(g_bb, changed, g_last_gpu_ms, &vs);
    }
    if (le != nullptr && changed && v->doc != nullptr && embi_doc_layout_engine(v->doc) == le) {
        embi_layout_prof l1;
        embi_layout_prof_get(le, &l1);
        flog_frame(v, &vs, &l0, &l1, minor0, major0);
    }
    return changed;
}

/* Renders until IDLE_FRAMES frames in a row change nothing (and no layout ran in them). Returns the frames rendered. */
static uint32_t run_until_idle(SDL_GPUDevice *dev, emb_view *v, embi_layout_engine *le, uint64_t *ticks)
{
    uint32_t n = 0, quiet = 0;
    while (n < MAX_FRAMES_PER_MSG && quiet < IDLE_FRAMES) {
        embi_layout_prof p0;
        embi_layout_prof_get(le, &p0);
        bool changed = frame(dev, v, ticks);
        embi_layout_prof p1;
        embi_layout_prof_get(le, &p1);
        bool laid = p1.kinds[EMBI_LU_SURGERY] + p1.kinds[EMBI_LU_FULL] + p1.kinds[EMBI_LAYOUT_PROF_PARTIAL] !=
                    p0.kinds[EMBI_LU_SURGERY] + p0.kinds[EMBI_LU_FULL] + p0.kinds[EMBI_LAYOUT_PROF_PARTIAL];
        quiet = changed || laid ? 0 : quiet + 1;
        n++;
    }
    return n;
}

typedef struct tally {
    char type[48];
    uint32_t n;
    double wall, lay, plan, style, max_wall, gpu, max_gpu;
    uint64_t calls, kinds[EMBI_LAYOUT_PROF_KINDS], boxes, reused;
} tally;

static tally *tally_for(tally *t, uint32_t *nt, const char *type)
{
    for (uint32_t i = 0; i < *nt; i++) {
        if (strcmp(t[i].type, type) == 0) {
            return &t[i];
        }
    }
    if (*nt == MAX_TYPES) {
        return &t[MAX_TYPES - 1];
    }
    tally *x = &t[(*nt)++];
    memset(x, 0, sizeof *x);
    SDL_strlcpy(x->type, type, sizeof x->type);
    return x;
}

/* ---- the steady-state scenarios (--hover, --caret, --scroll, --drag): see bench_budget.h ---- */

#define SCN_WARM 30      /* steps run and not measured before each scenario's measured ones */
#define SCN_MAX 8192

/* The cost of each measured input call (the hit test, the page's handlers, the layouts they force), ms. */
static double g_ev_ms[SCN_MAX];
static size_t g_ev_n;

static void scn_begin(bb_scn *bs, const char *name)
{
    bb_init(bs, name, g_in_flight == 0);
    g_flog_scn = name;
    g_ev_n = 0;
    g_bb = nullptr;
}

static void scn_event(double ms)
{
    if (g_ev_n < SCN_MAX) {
        g_ev_ms[g_ev_n++] = ms;
    }
}

/* Ends a scenario: the input calls' time, then the budget verdict. */
static void scn_end(bb_scn *bs)
{
    g_bb = nullptr;
    g_flog_scn = "msg";
    if (g_ev_n > 0) {
        printf("budget %s: input dispatch (not in the frame CPU) p50/p95/max %.3f / %.3f / %.3f ms over %zu calls\n", bs->name,
               bb_quant(g_ev_ms, g_ev_n, 0.50), bb_quant(g_ev_ms, g_ev_n, 0.95), bb_quant(g_ev_ms, g_ev_n, 1.0), g_ev_n);
    }
    if (!bb_report(bs, g_budget_ms)) {
        g_budget_failed = true;
    }
    bb_free(bs);
}

typedef struct str_out {
    char *dst;
    size_t cap;
} str_out;

static void eval_cb(void *user, bool ok, const char *text, size_t len)
{
    str_out *o = user;
    size_t n = ok && len < o->cap ? len : 0;
    memcpy(o->dst, text, n);
    o->dst[n] = '\0';
}

/* Runs js in the page and returns its result as a string in buf ("" on failure). */
static const char *eval_str(emb_view *v, const char *js, char *buf, size_t cap)
{
    str_out o = {buf, cap};
    buf[0] = '\0';
    (void)embi_script_eval(embi_doc_script(v->doc), js, SDL_strlen(js), eval_cb, &o);
    return buf;
}

/* The centre (CSS px) of the element matching sel, or false. */
static bool center_of(emb_view *v, const char *sel, float *x, float *y)
{
    char js[512], buf[64];
    SDL_snprintf(js, sizeof js,
                 "(function(){var e=document.querySelector('%s');if(!e)return '';var r=e.getBoundingClientRect();"
                 "return (r.left+r.width/2)+','+(r.top+r.height/2)})()",
                 sel);
    return SDL_sscanf(eval_str(v, js, buf, sizeof buf), "%f,%f", x, y) == 2;
}

/* --hover N: a sweep along a polyline through the centres of the toolbar buttons, the tabs and the hierarchy's rows, N moves
 * (after SCN_WARM unmeasured ones) spread evenly along it, one frame after each. */
static void hover_bench(SDL_GPUDevice *dev, emb_view *v, embi_layout_engine *le, int n)
{
    static const char js[] =
        "(function(){var sel=['.menubar > button','.transport button','#scene-toolbar .tbtn','#dock-hierarchy .tbtn',"
        "'#dock-scene .tabs .tab','#dock-bottom .tabs .tab','#tree .row','.window-buttons button'];var out=[];"
        "sel.forEach(function(s){var q=document.querySelectorAll(s);for(var i=0;i<q.length&&i<10;i++){"
        "var r=q[i].getBoundingClientRect();if(r.width>0&&r.height>0&&r.left>=0&&r.top>=0)"
        "out.push((r.left+r.width/2)+','+(r.top+r.height/2))}});return out.join(';')})()";
    static char buf[8192];
    float px[128], py[128];
    int np = 0;
    for (const char *p = eval_str(v, js, buf, sizeof buf); *p != '\0' && np < 128;) {
        float a, b;
        if (SDL_sscanf(p, "%f,%f", &a, &b) != 2) {
            break;
        }
        px[np] = a;
        py[np] = b;
        np++;
        p = SDL_strchr(p, ';');
        if (p == nullptr) {
            break;
        }
        p++;
    }
    if (np < 2) {
        printf("\nhover: no hover targets found in the page\n");
        return;
    }
    float len = 0.0f, seg[128];
    seg[0] = 0.0f;
    for (int i = 1; i < np; i++) {
        seg[i] = SDL_sqrtf((px[i] - px[i - 1]) * (px[i] - px[i - 1]) + (py[i] - py[i - 1]) * (py[i] - py[i - 1]));
        len += seg[i];
    }
    const int total = SDL_min(n + SCN_WARM, SCN_MAX);
    uint64_t t = 0;
    bb_scn bs;
    scn_begin(&bs, "hover");
    emb_view_mouse_move(v, px[0], py[0], 0);
    (void)run_until_idle(dev, v, le, &t);
    for (int i = 0; i < total; i++) {
        float d = len * (float)i / (float)(total - 1), x = px[np - 1], y = py[np - 1];
        for (int k = 1; k < np; k++) {
            if (d <= seg[k] || k == np - 1) {
                const float f = seg[k] > 0.0f ? SDL_min(d / seg[k], 1.0f) : 1.0f;
                x = px[k - 1] + (px[k] - px[k - 1]) * f;
                y = py[k - 1] + (py[k] - py[k - 1]) * f;
                break;
            }
            d -= seg[k];
        }
        const uint64_t m0 = SDL_GetPerformanceCounter();
        emb_view_mouse_move(v, x, y, 0);
        const double ev = ticks_ms(SDL_GetPerformanceCounter() - m0);
        g_bb = i >= SCN_WARM ? &bs : nullptr;
        (void)frame(dev, v, &t);
        if (i >= SCN_WARM) {
            scn_event(ev);
        }
    }
    printf("\nhover: %d moves along %d targets (%.0f px)\n", total - SCN_WARM, np, (double)len);
    scn_end(&bs);
    emb_view_mouse_leave(v);
    (void)run_until_idle(dev, v, le, &t);
}

/* --caret N: the hierarchy's search field has the focus; N frames paced at 60 Hz of the real clock (the caret blinks on it). */
static void caret_bench(SDL_GPUDevice *dev, emb_view *v, embi_layout_engine *le, int n)
{
    float x = 0, y = 0;
    if (!center_of(v, "#hier-search", &x, &y)) {
        printf("\ncaret: no #hier-search in the page\n");
        return;
    }
    uint64_t t = 0;
    emb_view_focus(v, true);
    emb_view_mouse_move(v, x, y, 0);
    emb_view_mouse_button(v, x, y, EMB_BUTTON_PRIMARY, true, 0);
    emb_view_mouse_button(v, x, y, EMB_BUTTON_PRIMARY, false, 0);
    (void)run_until_idle(dev, v, le, &t);
    const int total = SDL_min(n + SCN_WARM, SCN_MAX);
    bb_scn bs;
    scn_begin(&bs, "caret");
    const double period = 1000.0 / 60.0;
    const uint64_t start = SDL_GetPerformanceCounter();
    for (int i = 0; i < total; i++) {
        g_bb = i >= SCN_WARM ? &bs : nullptr;
        (void)frame(dev, v, &t);
        const double left = period * (double)(i + 1) - ticks_ms(SDL_GetPerformanceCounter() - start);
        if (left > 0.0) {
            SDL_DelayNS((Uint64)(left * 1e6));
        }
    }
    printf("\ncaret: %d frames paced at 60 Hz in the focused search field\n", total - SCN_WARM);
    scn_end(&bs);
}

/* --scroll N: wheel events of 40 px over the first scrollable panel, one per frame, 16 down then 16 up. */
static void scroll_bench(SDL_GPUDevice *dev, emb_view *v, embi_layout_engine *le, int n)
{
    static const char js[] =
        "(function(){var s=['#tree','.inspector','.as-content'];for(var i=0;i<s.length;i++){var e=document.querySelector(s[i]);"
        "if(e&&e.scrollHeight>e.clientHeight+80){var r=e.getBoundingClientRect();"
        "return (r.left+r.width/2)+','+(r.top+r.height/2)+','+s[i]}}return ''})()";
    char buf[128];
    float x = 0, y = 0;
    const char *r = eval_str(v, js, buf, sizeof buf);
    if (SDL_sscanf(r, "%f,%f", &x, &y) != 2) {
        printf("\nscroll: no scrollable panel found in the page\n");
        return;
    }
    const char *name = SDL_strrchr(r, ',') != nullptr ? SDL_strrchr(r, ',') + 1 : "?";
    uint64_t t = 0;
    emb_view_mouse_move(v, x, y, 0);
    (void)run_until_idle(dev, v, le, &t);
    const int total = SDL_min(n + SCN_WARM, SCN_MAX);
    bb_scn bs;
    scn_begin(&bs, "scroll");
    for (int i = 0; i < total; i++) {
        const uint64_t m0 = SDL_GetPerformanceCounter();
        emb_view_wheel(v, x, y, 0.0f, ((i / 16) & 1) ? -40.0f : 40.0f);
        const double ev = ticks_ms(SDL_GetPerformanceCounter() - m0);
        g_bb = i >= SCN_WARM ? &bs : nullptr;
        (void)frame(dev, v, &t);
        if (i >= SCN_WARM) {
            scn_event(ev);
        }
    }
    printf("\nscroll: %d wheel events of 40 px over %s\n", total - SCN_WARM, name);
    scn_end(&bs);
    (void)run_until_idle(dev, v, le, &t);
}

static const char *pm_name(uint32_t m)
{
    static const char *const names[] = {"none", "full-build", "patch", "ctx-rebuild", "compositor", "scroll"};
    return m < sizeof names / sizeof names[0] ? names[m] : "?";
}

static void why_text(uint32_t why, char *out, size_t cap)
{
    out[0] = 0;
    for (uint32_t i = 0; i < EMBI_PW_COUNT; i++) {
        if ((why & (1u << i)) != 0) {
            size_t n = SDL_strlen(out);
            SDL_snprintf(out + n, cap - n, "%s%s", n > 0 ? "," : "", embi_paint_why_name(i));
        }
    }
}

/* --gpu-split: where the GPU time of the drag's last frame goes (printed once, before the button is released). Each figure
 * is the fence time (submit to signal, nothing else in flight) of a draw of the view's current list straight through the
 * renderer over a damage of its own: 40 draws after 4 unmeasured ones, min / p50 / p95 / max. The damage and the list are
 * those of the last drag frame; the view's pixels stay what the list shows, because every draw repaints what it covers from
 * the same list. For one kind of item at a time, the list is copied with the other kinds made invisible (a fill with no
 * alpha). */
#define SPLIT_REPS 40

static double split_draw(SDL_GPUDevice *dev, emb_view *v, const embi_dl *dl, const embi_damage *dm, embi_gfx_stats *gs)
{
    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(dev);
    embi_gfx_target t = {0};
    t.tex = v->tex;
    t.w = v->dev_w;
    t.h = v->dev_h;
    t.scale = v->scale;
    t.clear_rgba = embi_doc_canvas_rgba(v->doc);
    memset(gs, 0, sizeof *gs);
    embi_rec rec;
    embi_rec_host(&rec, dev, cmd);
    (void)embi_gfx_draw(v->gfx, &rec, &t, dl, dm, embi_doc_group_mode, gs);
    const uint64_t ts = SDL_GetPerformanceCounter();
    SDL_GPUFence *f = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
    SDL_WaitForGPUFences(dev, true, &f, 1);
    const double ms = ticks_ms(SDL_GetPerformanceCounter() - ts);
    SDL_ReleaseGPUFence(dev, f);
    return ms;
}

static void split_report(SDL_GPUDevice *dev, emb_view *v, const char *name, const embi_dl *dl, const embi_damage *dm)
{
    double ms[SPLIT_REPS];
    embi_gfx_stats gs;
    for (int i = 0; i < 4; i++) {
        (void)split_draw(dev, v, dl, dm, &gs);
    }
    for (int i = 0; i < SPLIT_REPS; i++) {
        ms[i] = split_draw(dev, v, dl, dm, &gs);
    }
    const double mn = bb_quant(ms, SPLIT_REPS, 0.0001), p50 = bb_quant(ms, SPLIT_REPS, 0.5),
                 p95 = bb_quant(ms, SPLIT_REPS, 0.95), mx = bb_quant(ms, SPLIT_REPS, 1.0);
    printf("  %-34s area %8" PRIu64 "  min %.3f p50 %.3f p95 %.3f max %.3f ms  (recorded %u reused %u culled %u, draws %u)\n",
           name, dm->area, mn, p50, p95, mx, gs.items_recorded, gs.items_reused, gs.items_culled, gs.draw_calls);
}

/* A damage of the n device rects r (x0, y0, x1, y1, at most 8), at scale 1 (the bench view's). */
static void split_rects(embi_damage *d, const int (*r)[4], uint32_t n)
{
    float pr[8][4];
    for (uint32_t i = 0; i < n && i < 8; i++) {
        for (int k = 0; k < 4; k++) {
            pr[i][k] = (float)r[i][k];
        }
    }
    embi_damage_init(d);
    embi_damage_set_page_rects(d, pr, n, 1.0f, 0xFFFFu, 0xFFFFu);
}

/* A copy of dl whose drawable items stay visible only where keep[kind] says so (the others become fills with no alpha). */
static embi_dl split_masked(const embi_dl *dl, const bool keep[32])
{
    embi_dl m = *dl;
    m.items.data = SDL_malloc((dl->items.len > 0 ? dl->items.len : 1u) * sizeof *m.items.data);
    m.items.cap = dl->items.len;
    memcpy(m.items.data, dl->items.data, (size_t)dl->items.len * sizeof *m.items.data);
    for (uint32_t i = 0; i < m.items.len; i++) {
        embi_ditem *it = &m.items.data[i];
        if (it->kind == EMBI_DI_LAYER_BEGIN || it->kind == EMBI_DI_LAYER_END || it->kind == EMBI_DI_BACKDROP ||
            keep[(uint32_t)it->kind & 31u]) {
            continue;
        }
        it->kind = EMBI_DI_FILL;
        it->colors[0] = 0;
    }
    return m;
}

static void split_bench(SDL_GPUDevice *dev, emb_view *v)
{
    const embi_dl *dl = &v->dl[v->cur];
    const embi_damage *dm = &v->damage;
    printf("\ngpu split of the last drag frame: %u items, damage %u rect(s), area %" PRIu64 " of %" PRIu64 "\n", dl->items.len,
           dm->rects.len, dm->area, (uint64_t)v->dev_w * v->dev_h);
    int bb[4] = {1 << 30, 1 << 30, -(1 << 30), -(1 << 30)};
    for (uint32_t k = 0; k < dm->rects.len; k++) {
        const embi_drect *q = &dm->rects.data[k];
        printf("  rect %u: %d,%d - %d,%d\n", k, q->x0, q->y0, q->x1, q->y1);
        bb[0] = SDL_min(bb[0], q->x0);
        bb[1] = SDL_min(bb[1], q->y0);
        bb[2] = SDL_max(bb[2], q->x1);
        bb[3] = SDL_max(bb[3], q->y1);
    }
    /* Items by kind; and the overdraw of those without a transform: their rects (page px, scale 1) inside the damage's box,
     * summed, over the box's area (a rough figure: a border or a text fills part of its rect only). */
    uint32_t cnt[32] = {0}, in[32] = {0}, moved[32] = {0};
    double covered[32] = {0};
    for (uint32_t i = 0; i < dl->items.len; i++) {
        const embi_ditem *it = &dl->items.data[i];
        const uint32_t kd = (uint32_t)it->kind & 31u;
        cnt[kd]++;
        if (it->xform != 0) {
            moved[kd]++;
            continue;
        }
        const float ix0 = SDL_max(it->rect[0], (float)bb[0]), iy0 = SDL_max(it->rect[1], (float)bb[1]);
        const float ix1 = SDL_min(it->rect[0] + it->rect[2], (float)bb[2]);
        const float iy1 = SDL_min(it->rect[1] + it->rect[3], (float)bb[3]);
        if (ix1 > ix0 && iy1 > iy0) {
            in[kd]++;
            covered[kd] += (double)(ix1 - ix0) * (double)(iy1 - iy0);
        }
    }
    const double barea = SDL_max((double)(bb[2] - bb[0]) * (double)(bb[3] - bb[1]), 1.0);
    for (uint32_t kd = 0; kd < 32; kd++) {
        if (cnt[kd] > 0) {
            printf("  items of kind %2u: %4u (%u with a transform), %u untransformed ones in the box cover %.2f x its area\n", kd,
                   cnt[kd], moved[kd], in[kd], covered[kd] / barea);
        }
    }

    printf("  the frame as it is, three times (the noise of the method):\n");
    for (int i = 0; i < 3; i++) {
        split_report(dev, v, "real damage", dl, dm);
    }
    {
        double ms[40];
        for (int i = 0; i < 44; i++) {
            SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(dev);
            const uint64_t ts = SDL_GetPerformanceCounter();
            SDL_GPUFence *f = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
            SDL_WaitForGPUFences(dev, true, &f, 1);
            if (i >= 4) {
                ms[i - 4] = ticks_ms(SDL_GetPerformanceCounter() - ts);
            }
            SDL_ReleaseGPUFence(dev, f);
        }
        printf("  %-34s p50 %.3f p95 %.3f ms\n", "empty command buffer", bb_quant(ms, 40, 0.5), bb_quant(ms, 40, 0.95));
    }
    printf("  the fixed part and the part per pixel (the same list):\n");
    embi_damage d;
    static const int one[1][4] = {{5, 5, 6, 6}};
    split_rects(&d, one, 1);
    split_report(dev, v, "1 px damage", dl, &d);
    embi_damage_free(&d);
    static const int small[1][4] = {{5, 5, 69, 69}};
    split_rects(&d, small, 1);
    split_report(dev, v, "64x64 damage", dl, &d);
    embi_damage_free(&d);
    static const int pcts[] = {100, 50, 25, 10};
    for (int i = 0; i < 4; i++) {
        char nm[48];
        const int r[1][4] = {{bb[0], bb[1], bb[0] + (bb[2] - bb[0]) * pcts[i] / 100, bb[3]}};
        SDL_snprintf(nm, sizeof nm, "box, %d%% of its width", pcts[i]);
        split_rects(&d, r, 1);
        split_report(dev, v, nm, dl, &d);
        embi_damage_free(&d);
    }
    for (int i = 1; i < 4; i++) {
        char nm[48];
        const int r[1][4] = {{bb[0], bb[1], bb[2], bb[1] + (bb[3] - bb[1]) * pcts[i] / 100}};
        SDL_snprintf(nm, sizeof nm, "box, %d%% of its height", pcts[i]);
        split_rects(&d, r, 1);
        split_report(dev, v, nm, dl, &d);
        embi_damage_free(&d);
    }
    embi_damage_init(&d);
    embi_damage_set_full(&d, v->dev_w, v->dev_h, 1);
    split_report(dev, v, "the whole view (full redraw)", dl, &d);
    embi_damage_free(&d);

    printf("  several rects (the renderer draws sparse ones one by one, in one pass):\n");
    {
        const int two[2][4] = {{10, 40, 210, 140}, {1000, 600, 1200, 700}};
        split_rects(&d, two, 2);
        split_report(dev, v, "2 rects of 200x100, far apart", dl, &d);
        embi_damage_free(&d);
        const int one_box[1][4] = {{10, 40, 1200, 700}};
        split_rects(&d, one_box, 1);
        split_report(dev, v, "their bounding box", dl, &d);
        embi_damage_free(&d);
    }

    /* One kind at a time, recorded item by item (the retained scene would draw its chunks as they are). */
    printf("  one kind of item at a time (real damage, retained scene off):\n");
    embi_gfx_set_retained(v->gfx, false, false);
    bool keep[32] = {false};
    embi_dl none = split_masked(dl, keep);
    split_report(dev, v, "no items (the clear and the frame)", &none, dm);
    SDL_free(none.items.data);
    for (uint32_t kd = 0; kd < 32; kd++) {
        if (cnt[kd] == 0 || kd == EMBI_DI_LAYER_BEGIN || kd == EMBI_DI_LAYER_END || kd == EMBI_DI_BACKDROP) {
            continue;
        }
        char nm[48];
        memset(keep, 0, sizeof keep);
        keep[kd] = true;
        embi_dl only = split_masked(dl, keep);
        SDL_snprintf(nm, sizeof nm, "only kind %u (%u items)", kd, cnt[kd]);
        split_report(dev, v, nm, &only, dm);
        SDL_free(only.items.data);
        for (uint32_t k = 0; k < 32; k++) {
            keep[k] = true;
        }
        keep[kd] = false;
        embi_dl without = split_masked(dl, keep);
        SDL_snprintf(nm, sizeof nm, "all but kind %u", kd);
        split_report(dev, v, nm, &without, dm);
        SDL_free(without.items.data);
    }
    split_report(dev, v, "all kinds (retained scene off)", dl, dm);
    embi_gfx_set_retained(v->gfx, true, false);
}

static bool g_split;

/* --drag: the per-update cost of dragging the left splitter. Each update is one mousemove (the host merged the moves of its
 * frame) and one frame. Printed per move with --verbose; the averages skip the first move (the press's styles). */
static void drag_bench(SDL_GPUDevice *dev, emb_view *v, embi_layout_engine *le, int n, bool verbose)
{
    const float x0 = 262.0f, y = 450.0f; /* the left splitter: 4 px right of --left (260 px by default) */
    uint64_t t = 0;
    emb_view_mouse_move(v, x0, y, 0);
    (void)run_until_idle(dev, v, le, &t);
    emb_view_mouse_button(v, x0, y, EMB_BUTTON_PRIMARY, true, 0);
    (void)run_until_idle(dev, v, le, &t);
    bb_scn bs;
    scn_begin(&bs, "drag");
    v->dbg.on = verbose; /* the paint cache's mode and refusals of each frame */
    double sum_move = 0, sum_frame = 0, max_move = 0, max_frame = 0, sum_mlay = 0, sum_flay = 0;
    double sum_sty = 0, sum_lay = 0, sum_dl = 0, sum_paint = 0;
    uint64_t mcalls = 0, fcalls = 0, mboxes = 0, fboxes = 0, kinds[EMBI_LAYOUT_PROF_KINDS] = {0};
    static double upd_ms[SCN_MAX]; /* the whole update of each measured move: its input dispatch and the CPU of its frame */
    size_t nupd = 0;
    if (verbose) {
        printf("%4s %8s %5s %8s %7s %8s %5s %8s %7s %7s %7s %7s %7s\n", "move", "move_ms", "lays", "lay_ms", "boxes",
               "frame_ms", "lays", "lay_ms", "boxes", "sty_ms", "lo_ms", "dl_ms", "upd_ms");
    }
    for (int step = 0; step < n + SCN_WARM; step++) {
        const int i = step - SCN_WARM; /* the first SCN_WARM moves are warm-up: not in the numbers */
        const int k = (step + 1) % 100; /* out 150 px and back, so a long drag never reaches the splitter's limits */
        const float x = x0 + 3.0f * (float)(k < 50 ? k : 100 - k);
        embi_layout_prof p0, p1, p2;
        embi_layout_prof_get(le, &p0);
        uint64_t m0 = SDL_GetPerformanceCounter();
        emb_view_mouse_move(v, x, y, 0);
        const double move_ms = ticks_ms(SDL_GetPerformanceCounter() - m0);
        embi_layout_prof_get(le, &p1);
        embi_style_restyle_stats rs;
        embi_style_restyle_stats_get(embi_doc_style_engine(v->doc), embi_doc_dom(v->doc), &rs);
        uint64_t ft = 0;
        g_bb = i >= 0 ? &bs : nullptr;
        (void)frame(dev, v, &ft);
        g_bb = nullptr;
        embi_layout_prof_get(le, &p2);
        const double frame_ms = ticks_ms(ft);
        emb_view_stats vs;
        memset(&vs, 0, sizeof vs);
        vs.size = sizeof vs;
        emb_view_stats_get(v, &vs);
        if (verbose) {
            printf("%4d %8.2f %5" PRIu64 " %8.2f %7" PRIu64 " %8.2f %5" PRIu64 " %8.2f %7" PRIu64 " %7.2f %7.2f %7.2f %7.2f"
                   "  move restyled %u (custom only %u)",
                   step + 1 - SCN_WARM, move_ms, p1.calls - p0.calls, ticks_ms(p1.ticks - p0.ticks), p1.boxes - p0.boxes, frame_ms,
                   p2.calls - p1.calls, ticks_ms(p2.ticks - p1.ticks), p2.boxes - p1.boxes, vs.style_ms, vs.layout_ms,
                   vs.display_list_ms, vs.paint_ms, rs.last_restyled, rs.last_custom_only);
            char why[256];
            why_text(v->dbg.pwhy, why, sizeof why);
            printf("; paint %s (rebuilt %u, items %u)%s%s; items recorded %u, passes %u/%u draws %u, damage %" PRIu64 ", damage ms %.2f, upload %" PRIu64 " B, batches %u, culled %u%s; gpu %.3f ms, damage rects %u\n",
                   pm_name(v->dbg.pmode), v->dbg.prebuilt, v->dbg.pitems, why[0] != 0 ? ", refused: " : "", why,
                   vs.items_recorded, vs.render_passes, vs.copy_passes, vs.gpu_draws, vs.damage_area, vs.damage_ms,
                   vs.upload_bytes, vs.batches, vs.items_culled, vs.effects ? " fx" : "", g_last_gpu_ms, vs.damage_rects);
        }
        if (i < 0) {
            continue;
        }
        scn_event(move_ms);
        if (nupd < SCN_MAX) {
            upd_ms[nupd++] = move_ms + vs.frame_cpu_ms;
        }
        sum_move += move_ms;
        sum_frame += frame_ms;
        max_move = move_ms > max_move ? move_ms : max_move;
        max_frame = frame_ms > max_frame ? frame_ms : max_frame;
        sum_mlay += ticks_ms(p1.ticks - p0.ticks);
        sum_flay += ticks_ms(p2.ticks - p1.ticks);
        mcalls += p1.calls - p0.calls;
        fcalls += p2.calls - p1.calls;
        mboxes += p1.boxes - p0.boxes;
        fboxes += p2.boxes - p1.boxes;
        sum_sty += vs.style_ms;
        sum_lay += vs.layout_ms;
        sum_dl += vs.display_list_ms;
        sum_paint += vs.paint_ms;
        for (int j = 0; j < EMBI_LAYOUT_PROF_KINDS; j++) {
            kinds[j] += p2.kinds[j] - p0.kinds[j];
        }
    }
    if (g_split) {
        split_bench(dev, v);
    }
    emb_view_mouse_button(v, x0, y, EMB_BUTTON_PRIMARY, false, 0);
    (void)run_until_idle(dev, v, le, &t);
    const double m = n > 0 ? (double)n : 1.0;
    printf("\ndrag of the left splitter: %d moves (averages over the moves after %d unmeasured warm-up moves)\n", n,
           SCN_WARM);
    printf("  move:   %.2f ms (max %.2f), %.2f layouts %.2f ms, %.0f boxes\n", sum_move / m, max_move, (double)mcalls / m,
           sum_mlay / m, (double)mboxes / m);
    printf("  frame:  %.2f ms (max %.2f), %.2f layouts %.2f ms, %.0f boxes; last layout style %.2f layout %.2f, display "
           "list %.2f, update %.2f ms\n",
           sum_frame / m, max_frame, (double)fcalls / m, sum_flay / m, (double)fboxes / m, sum_sty / m, sum_lay / m,
           sum_dl / m, sum_paint / m);
    printf("  update: %.2f ms; layout kinds none/paint/surg/part/full %" PRIu64 "/%" PRIu64 "/%" PRIu64 "/%" PRIu64 "/%" PRIu64
           "\n",
           (sum_move + sum_frame) / m, kinds[EMBI_LU_NONE], kinds[EMBI_LU_PAINT], kinds[EMBI_LU_SURGERY],
           kinds[EMBI_LAYOUT_PROF_PARTIAL], kinds[EMBI_LU_FULL]);
    if (nupd > 0) {
        printf("budget drag: whole update (input dispatch + frame CPU) p50/p95/max %.3f / %.3f / %.3f ms over %zu updates\n",
               bb_quant(upd_ms, nupd, 0.50), bb_quant(upd_ms, nupd, 0.95), bb_quant(upd_ms, nupd, 1.0), nupd);
    }
    scn_end(&bs);
}

int main(int argc, char **argv)
{
    const char *bundle = "../falcon-editor-bundle", *msgs_path = "../editor_edit_messages.jsonl";
    int rounds = 1, drag = 0, hover = 0, caret = 0, scroll = 0;
    bool system_fonts = false, quiet = false, verbose = false;
    const char *flog_path = nullptr;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--bundle") == 0 && i + 1 < argc) {
            bundle = argv[++i];
        } else if (strcmp(argv[i], "--messages") == 0 && i + 1 < argc) {
            msgs_path = argv[++i];
        } else if (strcmp(argv[i], "--rounds") == 0 && i + 1 < argc) {
            rounds = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--drag") == 0 && i + 1 < argc) {
            const int n = atoi(argv[++i]);
            drag = SDL_max(n, 0);
        } else if (strcmp(argv[i], "--hover") == 0 && i + 1 < argc) {
            hover = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--caret") == 0 && i + 1 < argc) {
            caret = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--scroll") == 0 && i + 1 < argc) {
            scroll = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--budget") == 0 && i + 1 < argc) {
            g_budget_ms = atof(argv[++i]);
        } else if (strcmp(argv[i], "--system-fonts") == 0) {
            system_fonts = true;
        } else if (strcmp(argv[i], "--gpu-split") == 0) {
            g_split = true;
        } else if (strcmp(argv[i], "--quiet") == 0) {
            quiet = true;
        } else if (strcmp(argv[i], "--verbose") == 0) {
            verbose = true;
        } else if (strcmp(argv[i], "--frame-log") == 0 && i + 1 < argc) {
            flog_path = argv[++i];
        } else if (strcmp(argv[i], "--in-flight") == 0 && i + 1 < argc) {
            const int n = atoi(argv[++i]);
            g_in_flight = SDL_clamp(n, 0, MAX_IN_FLIGHT);
        } else if (strcmp(argv[i], "--gpu-load") == 0 && i + 1 < argc) {
            const int n = atoi(argv[++i]);
            g_gpu_load = SDL_max(n, 0);
        } else {
            fprintf(stderr, "usage: %s [--bundle DIR] [--messages FILE] [--rounds N] [--in-flight N] [--gpu-load N] [--hover N] [--caret N] "
                            "[--scroll N] [--drag N] [--gpu-split] [--budget MS] [--system-fonts] [--quiet] [--verbose] "
                            "[--frame-log FILE]\n", argv[0]);
            return 0;
        }
    }
    if (rounds < 1) {
        rounds = 1;
    }
    if (flog_path != nullptr) {
        g_flog = fopen(flog_path, "w");
        if (g_flog == nullptr) {
            printf("bench_editor: cannot write %s; no frame log\n", flog_path);
        }
    }
    size_t mlen = 0;
    char *mdata = SDL_LoadFile(msgs_path, &mlen);
    if (mdata == nullptr) {
        printf("bench_editor: cannot read %s: %s; nothing measured\n", msgs_path, SDL_GetError());
        return 0;
    }
    static msg msgs[MAX_MSGS];
    uint32_t nm = 0;
    for (char *p = mdata; p < mdata + mlen && nm < MAX_MSGS;) {
        char *e = memchr(p, '\n', (size_t)(mdata + mlen - p));
        char *end = e != nullptr ? e : mdata + mlen;
        char *t = end;
        while (t > p && (t[-1] == '\r' || t[-1] == ' ')) {
            t--;
        }
        if (t > p) {
            *t = '\0';
            msgs[nm].text = p;
            msgs[nm].len = (size_t)(t - p);
            msg_type(&msgs[nm]);
            nm++;
        }
        p = end + 1;
    }

    if (!SDL_Init(SDL_INIT_VIDEO)) {
        printf("bench_editor: SDL_Init failed: %s\n", SDL_GetError());
        return 0;
    }
    SDL_GPUDevice *dev = SDL_CreateGPUDevice(
        SDL_GPU_SHADERFORMAT_SPIRV | SDL_GPU_SHADERFORMAT_DXIL | SDL_GPU_SHADERFORMAT_MSL, false, nullptr);
    if (dev == nullptr) {
        printf("bench_editor: no GPU device (%s); nothing measured\n", SDL_GetError());
        SDL_Quit();
        return 0;
    }
    emb_runtime_desc rd;
    memset(&rd, 0, sizeof rd);
    rd.size = sizeof rd;
    rd.log = quiet_log;
    rd.flags = system_fonts ? 0u : EMB_RUNTIME_NO_SYSTEM_FONTS;
    emb_runtime *rt = emb_runtime_create(&rd);
    char *abs_bundle = SDL_malloc(4096);
    {
        /* emb_runtime_allow_path wants the directory as the loader sees the page's URL */
        char *cwd = SDL_GetCurrentDirectory();
        bool rel = !(bundle[0] == '/' || bundle[0] == '\\' || (bundle[0] != '\0' && bundle[1] == ':'));
        SDL_snprintf(abs_bundle, 4096, "%s%s", rel && cwd != nullptr ? cwd : "", bundle);
        SDL_free(cwd);
        for (char *c = abs_bundle; *c != '\0'; c++) {
            if (*c == '\\') {
                *c = '/';
            }
        }
    }
    if (rt == nullptr || !emb_runtime_allow_path(rt, abs_bundle)) {
        printf("bench_editor: the runtime could not be created or %s not allowed\n", abs_bundle);
        return 0;
    }
    emb_view_desc vd;
    memset(&vd, 0, sizeof vd);
    vd.size = sizeof vd;
    vd.mode = EMB_VIEW_OFFSCREEN;
    vd.width = 1600;
    vd.height = 900;
    vd.scale = 1.0f;
    vd.device = dev;
    vd.scheme = EMB_SCHEME_DARK;
    emb_view *v = emb_view_create(rt, &vd);
    if (v == nullptr || !emb_view_set_host_channel(v, "falcon", on_host_message, nullptr)) {
        printf("bench_editor: the view could not be created\n");
        return 0;
    }
    char url[4200];
    SDL_snprintf(url, sizeof url, "%s/index.html", abs_bundle);
    uint64_t load_ticks = 0;
    uint64_t lt0 = SDL_GetPerformanceCounter();
    if (!emb_view_load_url(v, url)) {
        printf("bench_editor: %s did not load\n", url);
        return 0;
    }
    load_ticks = SDL_GetPerformanceCounter() - lt0;
    embi_layout_engine *le = embi_doc_layout_engine(v->doc);
    uint64_t first_ticks = 0;
    uint32_t first_frames = run_until_idle(dev, v, le, &first_ticks);
    printf("bench_editor: GPU driver %s, %s, %u messages x %d round(s), %d frame(s) in flight, GPU load %d\n",
           SDL_GetGPUDeviceDriver(dev), url, nm, rounds, g_in_flight, g_gpu_load);
    printf("load %.1f ms, first frames until idle: %u in %.1f ms\n", ticks_ms(load_ticks), first_frames, ticks_ms(first_ticks));
    {
        uint32_t nboxes = 0, nfrags = 0;
        size_t bytes = 0;
        embi_layout_stats(le, embi_doc_dom(v->doc), &nboxes, &nfrags, &bytes);
        printf("boxes %u, fragments %u, layout arenas %zu KB\n", nboxes, nfrags, bytes / 1024u);
    }
    if (!quiet) {
        printf("%4s %-20s %6s %8s %7s %7s %4s %8s %7s %7s %-28s %7s %7s\n", "#", "type", "bytes", "wall_ms", "gpu_ms",
               "gpu_max", "lays", "lay_ms", "plan_ms", "sty_ms", "kinds none/paint/surg/part/full", "boxes", "reused");
    }

    static tally tl[MAX_TYPES];
    uint32_t nt = 0;
    tally all;
    memset(&all, 0, sizeof all);
    SDL_strlcpy(all.type, "all", sizeof all.type);
    for (int r = 0; r < rounds; r++) {
        for (uint32_t i = 0; i < nm; i++) {
            embi_layout_prof p0, p1;
            embi_layout_prof_get(le, &p0);
            uint64_t ticks = 0;
            g_gpu_sum = 0.0;
            g_gpu_max = 0.0;
            emb_view_post_host_message(v, msgs[i].text, msgs[i].len);
            uint32_t frames = run_until_idle(dev, v, le, &ticks);
            embi_layout_prof_get(le, &p1);
            double wall = ticks_ms(ticks), lay = ticks_ms(p1.ticks - p0.ticks);
            double plan = ticks_ms(p1.plan_ticks - p0.plan_ticks), sty = ticks_ms(p1.style_ticks - p0.style_ticks);
            uint64_t k[EMBI_LAYOUT_PROF_KINDS];
            for (int j = 0; j < EMBI_LAYOUT_PROF_KINDS; j++) {
                k[j] = p1.kinds[j] - p0.kinds[j];
            }
            uint64_t boxes = p1.boxes - p0.boxes, reused = p1.reused - p0.reused, calls = p1.calls - p0.calls;
            if (verbose) {
                emb_view_stats vs;
                memset(&vs, 0, sizeof vs);
                vs.size = sizeof vs;
                emb_view_stats_get(v, &vs);
                uint32_t nb = 0, nf = 0;
                size_t by = 0;
                embi_layout_stats(le, embi_doc_dom(v->doc), &nb, &nf, &by);
                printf("     last frame: style %.2f layout %.2f display list %.2f gpu %.2f ms, %u items; %u boxes %u fragments\n",
                       vs.style_ms, vs.layout_ms, vs.display_list_ms, vs.gpu_ms, vs.items, nb, nf);
            }
            if (!quiet) {
                char kinds[64];
                SDL_snprintf(kinds, sizeof kinds, "%" PRIu64 "/%" PRIu64 "/%" PRIu64 "/%" PRIu64 "/%" PRIu64, k[EMBI_LU_NONE],
                             k[EMBI_LU_PAINT], k[EMBI_LU_SURGERY], k[EMBI_LAYOUT_PROF_PARTIAL], k[EMBI_LU_FULL]);
                printf("%4u %-20s %6zu %8.2f %7.2f %7.2f %4" PRIu64 " %8.2f %7.2f %7.2f %-28s %7" PRIu64 " %7" PRIu64 "%s\n",
                       i + 1, msgs[i].type, msgs[i].len, wall, g_gpu_sum, g_gpu_max, calls, lay, plan, sty, kinds, boxes,
                       reused,
                       frames >= MAX_FRAMES_PER_MSG ? "  (never idle)" : "");
            }
            tally *ts[2] = {tally_for(tl, &nt, msgs[i].type), &all};
            for (int q = 0; q < 2; q++) {
                tally *t = ts[q];
                t->n++;
                t->wall += wall;
                t->lay += lay;
                t->plan += plan;
                t->style += sty;
                t->max_wall = wall > t->max_wall ? wall : t->max_wall;
                t->gpu += g_gpu_sum;
                t->max_gpu = g_gpu_max > t->max_gpu ? g_gpu_max : t->max_gpu;
                t->calls += calls;
                t->boxes += boxes;
                t->reused += reused;
                for (int j = 0; j < EMBI_LAYOUT_PROF_KINDS; j++) {
                    t->kinds[j] += k[j];
                }
            }
        }
    }
    printf("\nby type (averages per message; kinds and boxes are totals)\n");
    printf("%-20s %4s %8s %8s %7s %7s %6s %8s %7s %7s %-28s %8s %8s\n", "type", "n", "wall_ms", "max_ms", "gpu_ms",
           "gpu_max", "lays", "lay_ms", "plan_ms", "sty_ms", "kinds none/paint/surg/part/full", "boxes", "reused");
    for (uint32_t i = 0; i <= nt; i++) {
        const tally *t = i < nt ? &tl[i] : &all;
        double n = t->n > 0 ? (double)t->n : 1.0;
        char kinds[80];
        SDL_snprintf(kinds, sizeof kinds, "%" PRIu64 "/%" PRIu64 "/%" PRIu64 "/%" PRIu64 "/%" PRIu64, t->kinds[EMBI_LU_NONE],
                     t->kinds[EMBI_LU_PAINT], t->kinds[EMBI_LU_SURGERY], t->kinds[EMBI_LAYOUT_PROF_PARTIAL],
                     t->kinds[EMBI_LU_FULL]);
        printf("%-20s %4u %8.2f %8.2f %7.2f %7.2f %6.1f %8.2f %7.2f %7.2f %-28s %8" PRIu64 " %8" PRIu64 "\n", t->type,
               t->n, t->wall / n, t->max_wall, t->gpu / n, t->max_gpu, (double)t->calls / n, t->lay / n, t->plan / n,
               t->style / n, kinds, t->boxes, t->reused);
    }
    {
        uint32_t nboxes = 0, nfrags = 0;
        size_t bytes = 0;
        embi_layout_stats(le, embi_doc_dom(v->doc), &nboxes, &nfrags, &bytes);
        printf("at the end: boxes %u, fragments %u, layout arenas %zu KB\n", nboxes, nfrags, bytes / 1024u);
    }
    if (hover > 0) {
        hover_bench(dev, v, le, hover);
    }
    if (caret > 0) {
        caret_bench(dev, v, le, caret);
    }
    if (scroll > 0) {
        scroll_bench(dev, v, le, scroll);
    }
    if (drag > 0) {
        drag_bench(dev, v, le, drag, verbose);
    }
    printf("replies from the page: %u\n", g_replies);
    while (g_nfences > 0) {
        wait_oldest(dev);
    }
    if (g_load_src != nullptr) {
        SDL_ReleaseGPUTexture(dev, g_load_src);
    }
    if (g_load_dst != nullptr) {
        SDL_ReleaseGPUTexture(dev, g_load_dst);
    }
    emb_view_destroy(v);
    emb_runtime_destroy(rt);
    if (g_flog != nullptr) {
        fclose(g_flog);
    }
    SDL_free(abs_bundle);
    SDL_free(mdata);
    SDL_DestroyGPUDevice(dev);
    SDL_Quit();
    return g_budget_failed ? 1 : 0;
}
