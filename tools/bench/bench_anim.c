/*
 * bench_anim (W6e): the frame cost of a page that animates, against the 60 fps budget. It prints PASS or
 * FAIL lines; the exit status is 0 whatever the numbers are (CI prints them) unless --strict is given.
 *
 *   bench_anim [--frames N] [--pages DIR] [--system-fonts] [--strict] [--budget MS]
 *
 * --frames N      frames measured per scenario (default 360, six seconds of the fake frame clock)
 * --pages DIR     the directory with anim-60fps.html and static-todomvc.html (default tests/pages)
 * --system-fonts  the runtime indexes and uses the machine's fonts (default off, so the numbers do not depend on them)
 * --strict        exit 1 when a line is FAIL
 * --budget MS     the steady-state budget of tools/bench/bench_budget.h: after the warm-up, p95 CPU (emb_view_stats.frame_cpu_ms)
 *                 and p95 GPU (submit to fence wait, one frame in flight) at most MS, and one draw for a frame without effects;
 *                 prints BUDGET PASS or BUDGET FAIL per scenario and exits 1 when one failed
 * --only NAME     runs one scenario (anim-60fps, anim-compose or todomvc-toggle)
 * --trace         one line per frame that took over 1 ms or restyled or laid out
 * --breakdown     a line per frame that changed the picture, with the stages (scripts and animation sampling, style and layout,
 *                 observers, display list, damage, record), how the display list was made (full build, patch, context rebuild,
 *                 compositor update) and the reasons the cheaper ways were refused; then a table of the frame types
 *
 * Scenarios (each a fresh runtime and view, the document's scripts run for real):
 *   anim-60fps     tests/pages/anim-60fps.html: 200 items with transform and opacity transitions that a script flips every
 *                  400 ms, plus one bar whose width animation changes layout every frame.
 *   anim-compose   the same page with the width animation removed: only transform and opacity change, so no layout may run
 *                  while the transitions play (the fragments are kept, the frame is a recomposite or a paint-only update).
 *   todomvc-toggle tests/pages/static-todomvc.html with 100 todos, opacity, transform and background transitions, and a
 *                  script that plays toggle-all (completes every todo, then clears them) every 500 ms.
 *
 * Frames. The frame clock is the fake clock (embi_clock_set_fake) stepped by 1000/60 ms per frame, so the animations,
 * transitions and the requestAnimationFrame timestamps advance exactly one frame per step whatever the speed of the host,
 * while the cost is measured with the real performance counter. The frame time is the host time of the whole frame: from just
 * before emb_view_render (the rAF callbacks, animation sampling, restyle, layout, observers, display list, damage, GPU record)
 * to just after the command buffer is submitted. The wait for the GPU to finish is not measured. The 95th percentile
 * must be under 16.6 ms. On a software Vulkan driver (llvmpipe) the GPU share is a worst case.
 *
 * Steady state. After a warm-up of 30 frames, the style engine's full passes, the layout engine's full tree builds and the
 * layout runs that were full (EMBI_LU_FULL) are counted over the measured frames; all must be zero: a transition or an
 * animation is a partial restyle and a surgery or a paint-only update, never a rebuild. For anim-compose and todomvc-toggle
 * (no layout-affecting animation) the frames that ran a layout surgery are counted too: transform and opacity must not relayout,
 * so the only surgeries allowed are those of the frames where the script changed a class (the flip frames).
 */
#include <ember/ember.h>

#include "base/base.h"
#include "bench_budget.h"
#include "base/clock.h"
#include "embed/doc.h"
#include "embed/embed_int.h"
#include "embed/script_int.h"
#include "layout/layout.h"
#include "paint/paint.h"
#include "style/style.h"

#include <inttypes.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <SDL3/SDL.h>

#define BUDGET_FRAME_MS 16.6
#define FRAME_NS (1000000000ULL / 60ULL)
#define WARMUP_FRAMES 30
#define MAX_FRAMES 4096

#define TODO_STYLE_TEXT \
    "<style>" \
    ".todo-list li{transition:opacity 300ms linear,transform 300ms ease-out,background-color 300ms linear}" \
    ".todo-list li.completed{opacity:.5;transform:translateX(12px);background-color:#eef}" \
    ".todo-list{max-height:none;overflow:visible}" \
    "</style>"
#define TODO_SCRIPT_TEXT \
    "<script>" \
    "var list=document.querySelector('.todo-list'),first=list.firstElementChild;" \
    "for(var i=0;i<100;i++){var c=first.cloneNode(true);c.className='';list.appendChild(c)}" \
    "window.__flips=0;var last=0,all=false;" \
    "function tick(t){if(t-last>=500){last=t;all=!all;window.__flips++;" \
    "var lis=list.children;for(var i=0;i<lis.length;i++)lis[i].classList.toggle('completed',all)}" \
    "requestAnimationFrame(tick)}requestAnimationFrame(tick);" \
    "</script>"

static void quiet_log(void *user, emb_log_level level, const char *message)
{
    (void)user;
    if (level >= EMB_LOG_WARN) {
        fprintf(stderr, "bench_anim: %s\n", message);
    }
}

static double ms_between(uint64_t t0, uint64_t t1)
{
    return (double)(t1 - t0) * 1000.0 / (double)SDL_GetPerformanceFrequency();
}

static int cmp_double(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

/* Replaces the first occurrence of from in text with to. Returns a new SDL_malloc'd NUL-terminated string. */
static char *replace_first(const char *text, size_t len, const char *from, const char *to, size_t *out_len)
{
    const char *at = SDL_strstr(text, from);
    size_t fl = SDL_strlen(from), tl = SDL_strlen(to);
    size_t before = at != nullptr ? (size_t)(at - text) : len;
    size_t n = at != nullptr ? len - fl + tl : len;
    char *out = SDL_malloc(n + 1);
    memcpy(out, text, before);
    if (at != nullptr) {
        memcpy(out + before, to, tl);
        memcpy(out + before + tl, at + fl, len - before - fl);
    }
    out[n] = '\0';
    *out_len = n;
    return out;
}

static char *load_page(const char *dir, const char *name, size_t *len)
{
    char path[1024];
    SDL_snprintf(path, sizeof path, "%s/%s", dir, name);
    size_t n = 0;
    void *data = SDL_LoadFile(path, &n);
    if (data == nullptr) {
        printf("bench_anim: cannot read %s: %s\n", path, SDL_GetError());
        return nullptr;
    }
    char *s = SDL_malloc(n + 1);
    memcpy(s, data, n);
    s[n] = '\0';
    SDL_free(data);
    *len = n;
    return s;
}

typedef struct totals {
    uint32_t frames;
    double ft[MAX_FRAMES];       /* host time of each frame, ms */
    double style_sum, layout_sum, dl_sum, gpu_sum;
    double style_max, layout_max, dl_max, gpu_max;
    uint64_t restyled_sum;
    uint32_t restyled_max;
    uint32_t restyle_frames;     /* frames that restyled something */
    uint32_t surgery_frames;     /* frames whose layout ran a surgery */
    uint32_t paint_only_frames;  /* frames whose update was a paint-only one */
    uint32_t idle_frames;        /* frames that changed nothing */
    uint32_t laid_out_max;
    uint64_t full_passes;        /* style engine: full restyles in the window */
    uint64_t full_layouts;       /* layout engine: full box tree builds (EMBI_LU_FULL runs) in the window */
    uint32_t tree_builds;        /* layout engine: tree builds in the window */
    uint32_t changed_frames;     /* frames whose picture changed */
    uint32_t full_redraws;
    uint64_t damage_sum;
    double flips0, flips1;       /* window.__flips before and after */
    uint32_t surgery_unexplained; /* surgery frames that are not the frame of a class change (see scenario flags) */
} totals;

static void eval_cb(void *user, bool ok, const char *text, size_t len)
{
    char *dst = user;
    size_t n = ok && len < 63 ? len : 0;
    memcpy(dst, text, n);
    dst[n] = '\0';
}

static double eval_num(emb_view *v, const char *expr)
{
    char src[160];
    SDL_snprintf(src, sizeof src, "String(%s)", expr);
    char res[64] = "";
    if (v->doc == nullptr || !embi_script_eval(embi_doc_script(v->doc), src, SDL_strlen(src), eval_cb, res)) {
        return -1.0;
    }
    return SDL_atof(res);
}

static double g_budget_ms;    /* --budget: 0 is off */
static bool g_budget_failed;
static bool g_trace; /* --trace: one line per frame that took over 1 ms */
static bool g_breakdown; /* --breakdown: the stages of every frame that changed the picture, and a table of the frame types */

static double percentile(const double *sorted, uint32_t n, double p);

/* The frame types of the breakdown table: what the display list did, and whether the frame restyled. */
enum { BK_MAX = 24 };
typedef struct bk_row {
    char name[48];
    uint32_t n;
    double cpu, cpu_max, script, update, obs, dl, damage, record;
    double ft[MAX_FRAMES];
} bk_row;
typedef struct bk_table {
    bk_row row[BK_MAX];
    uint32_t n;
    uint32_t why[EMBI_PW_COUNT]; /* frames that met each refusal */
} bk_table;

static const char *pm_name(uint32_t m)
{
    static const char *const names[] = {"none", "full-build", "patch", "ctx-rebuild", "compositor", "scroll"};
    return m < sizeof names / sizeof names[0] ? names[m] : "?";
}

static void why_text(uint32_t why, char *out, size_t cap)
{
    out[0] = '\0';
    for (uint32_t i = 0; i < EMBI_PW_COUNT; i++) {
        if ((why & (1u << i)) != 0) {
            size_t n = SDL_strlen(out);
            SDL_snprintf(out + n, cap - n, "%s%s", n > 0 ? "," : "", embi_paint_why_name(i));
        }
    }
}

static void bk_add(bk_table *t, const char *name, double cpu, const emb_view *v, const emb_view_stats *st)
{
    bk_row *r = nullptr;
    for (uint32_t i = 0; i < t->n; i++) {
        if (strcmp(t->row[i].name, name) == 0) {
            r = &t->row[i];
        }
    }
    if (r == nullptr) {
        if (t->n >= BK_MAX) {
            return;
        }
        r = &t->row[t->n++];
        memset(r, 0, offsetof(bk_row, ft));
        SDL_strlcpy(r->name, name, sizeof r->name);
    }
    r->ft[r->n++] = cpu;
    r->cpu += cpu;
    r->cpu_max = cpu > r->cpu_max ? cpu : r->cpu_max;
    r->script += v->dbg.frame_ms;
    r->update += v->dbg.update_ms;
    r->obs += v->dbg.obs_ms;
    r->dl += v->dbg.paint_ms;
    r->damage += st->damage_ms;
    r->record += st->record_ms;
}

static void bk_print(const bk_table *t)
{
    printf("  frame types (ms; means over the frames of the type; scripts = timers, animation sampling and rAF callbacks)\n");
    printf("    %-34s %5s %6s %6s %6s %6s %6s %6s %6s %6s %6s\n", "type", "n", "cpu", "p95", "max", "script", "style+lay", "obs",
           "dl", "damage", "record");
    for (uint32_t i = 0; i < t->n; i++) {
        const bk_row *r = &t->row[i];
        double k = (double)r->n;
        double sorted[MAX_FRAMES];
        memcpy(sorted, r->ft, r->n * sizeof sorted[0]);
        qsort(sorted, r->n, sizeof sorted[0], cmp_double);
        printf("    %-34s %5u %6.3f %6.3f %6.3f %6.3f %6.3f %6.3f %6.3f %6.3f %6.3f\n", r->name, r->n, r->cpu / k,
               percentile(sorted, r->n, 0.95), r->cpu_max, r->script / k, r->update / k, r->obs / k, r->dl / k, r->damage / k,
               r->record / k);
    }
    printf("  refusals (frames that met each reason a cheaper display list was not possible):");
    bool any = false;
    for (uint32_t i = 0; i < EMBI_PW_COUNT; i++) {
        if (t->why[i] > 0) {
            printf(" %s=%u", embi_paint_why_name(i), t->why[i]);
            any = true;
        }
    }
    printf("%s\n", any ? "" : " none");
}

/* One frame: the clock moves a frame, the view renders and the command buffer is submitted. Returns the host time in ms.
 * *gpu_ms gets the time from the submit to the fence wait returning (-1 when none); *changed the answer of the render. */
static double run_frame(SDL_GPUDevice *dev, emb_view *v, double *gpu_ms, bool *changed)
{
    *gpu_ms = -1.0;
    *changed = false;
    embi_clock_advance_fake(FRAME_NS);
    uint64_t t0 = SDL_GetPerformanceCounter();
    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(dev);
    if (cmd == nullptr) {
        return 0.0;
    }
    *changed = emb_view_render(v, cmd);
    uint64_t ts = SDL_GetPerformanceCounter();
    SDL_GPUFence *f = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
    uint64_t t1 = SDL_GetPerformanceCounter();
    if (f != nullptr) {
        SDL_WaitForGPUFences(dev, true, &f, 1);
        *gpu_ms = ms_between(ts, SDL_GetPerformanceCounter());
        SDL_ReleaseGPUFence(dev, f);
    }
    return ms_between(t0, t1);
}

static double percentile(const double *sorted, uint32_t n, double p)
{
    if (n == 0) {
        return 0.0;
    }
    uint32_t i = (uint32_t)(p * (double)n + 0.999999);
    if (i < 1) {
        i = 1;
    }
    if (i > n) {
        i = n;
    }
    return sorted[i - 1];
}

/* Runs one scenario and prints its lines. Returns the number of FAIL lines. */
static int scenario(SDL_GPUDevice *dev, const char *name, const char *html, size_t html_len, int frames, bool system_fonts,
                    bool layout_free)
{
    int fails = 0;
    emb_runtime_desc rd;
    memset(&rd, 0, sizeof rd);
    rd.size = sizeof rd;
    rd.log = quiet_log;
    rd.flags = system_fonts ? 0u : EMB_RUNTIME_NO_SYSTEM_FONTS;
    embi_clock_set_fake(true, 5000000000ULL);
    emb_runtime *rt = emb_runtime_create(&rd);
    emb_view_desc vd;
    memset(&vd, 0, sizeof vd);
    vd.size = sizeof vd;
    vd.mode = EMB_VIEW_OFFSCREEN;
    vd.width = 800;
    vd.height = 600;
    vd.scale = 1.0f;
    vd.device = dev;
    emb_view *v = rt != nullptr ? emb_view_create(rt, &vd) : nullptr;
    if (v == nullptr || !emb_view_load_html(v, html, html_len, "http://bench.test/page.html")) {
        printf("FAIL %s: the page did not load\n", name);
        if (v != nullptr) {
            emb_view_destroy(v);
        }
        if (rt != nullptr) {
            emb_runtime_destroy(rt);
        }
        embi_clock_set_fake(false, 0);
        return 1;
    }
    double gms = 0.0;
    bool chg = false;
    v->dbg.on = g_breakdown;
    for (int i = 0; i < WARMUP_FRAMES; i++) {
        run_frame(dev, v, &gms, &chg);
    }
    bb_scn bs;
    bb_init(&bs, name, true);

    static bk_table bk; /* large: kept off the stack */
    bk.n = 0;
    memset(bk.why, 0, sizeof bk.why);
    static totals t; /* large: kept off the stack */
    memset(&t, 0, sizeof t);
    embi_style_engine *se = embi_doc_style_engine(v->doc);
    embi_layout_engine *le = embi_doc_layout_engine(v->doc);
    embi_document *dom = embi_doc_dom(v->doc);
    embi_style_restyle_stats rs0, rs;
    embi_layout_incr_stats li0, li;
    embi_style_restyle_stats_get(se, dom, &rs0);
    embi_layout_incr_stats_get(le, dom, &li0);
    t.flips0 = eval_num(v, "window.__flips");
    if (frames > MAX_FRAMES) {
        frames = MAX_FRAMES;
    }
    uint64_t prev_total = rs0.total_restyled;
    uint64_t prev_surgery = li0.n_surgery, prev_full = li0.n_full, prev_paint = li0.n_paint;
    for (int i = 0; i < frames; i++) {
        double ms = run_frame(dev, v, &gms, &chg);
        t.ft[t.frames++] = ms;
        emb_view_stats st;
        memset(&st, 0, sizeof st);
        st.size = sizeof st;
        emb_view_stats_get(v, &st);
        bb_add_view(&bs, chg, gms, &st);
        embi_style_restyle_stats_get(se, dom, &rs);
        embi_layout_incr_stats_get(le, dom, &li);
        uint32_t restyled = (uint32_t)(rs.total_restyled - prev_total);
        prev_total = rs.total_restyled;
        bool surgery = li.n_surgery > prev_surgery || li.n_full > prev_full;
        bool paint_only = li.n_paint > prev_paint;
        prev_surgery = li.n_surgery;
        prev_full = li.n_full;
        prev_paint = li.n_paint;
        if (g_trace && (ms > 1.0 || restyled > 0 || surgery)) {
            printf("  frame %3d: %.2f ms, restyled %u, %s%s, style %.2f layout %.2f dl %.2f damage %.2f record %.2f\n", i, ms,
                   restyled, surgery ? "surgery" : "no-surgery", paint_only ? "+paint-only" : "", st.style_ms, st.layout_ms,
                   st.display_list_ms, st.damage_ms, st.gpu_ms);
        }
        if (g_breakdown && (st.damage_area > 0 || st.full_redraw || restyled > 0 || v->dbg.pmode != 0)) {
            char why[256];
            why_text(v->dbg.pwhy, why, sizeof why);
            char type[64];
            SDL_snprintf(type, sizeof type, "%s%s", restyled > 0 ? "restyle+" : "", pm_name(v->dbg.pmode));
            double cpu = st.frame_cpu_ms;
            printf("  frame %3d: cpu %.3f = script %.3f + style/layout %.3f (%u) + obs %.3f + dl %.3f [%s, rebuilt %u, items %u] + "
                   "damage %.3f + record %.3f (%u items), restyled %u%s%s\n",
                   i, cpu, v->dbg.frame_ms, v->dbg.update_ms, v->dbg.layouts, v->dbg.obs_ms, v->dbg.paint_ms,
                   pm_name(v->dbg.pmode), v->dbg.prebuilt, v->dbg.pitems, st.damage_ms, st.record_ms, st.items_recorded, restyled,
                   why[0] != '\0' ? ", refused: " : "", why);
            bk_add(&bk, type, cpu, v, &st);
            for (uint32_t w = 0; w < EMBI_PW_COUNT; w++) {
                bk.why[w] += (v->dbg.pwhy >> w) & 1u;
            }
        }
        t.restyled_sum += restyled;
        if (restyled > t.restyled_max) {
            t.restyled_max = restyled;
        }
        t.restyle_frames += restyled > 0;
        t.surgery_frames += surgery;
        t.paint_only_frames += paint_only;
        if (surgery && layout_free && restyled == 0) {
            t.surgery_unexplained++;
        }
        if (li.boxes_laid_out > t.laid_out_max && surgery) {
            t.laid_out_max = li.boxes_laid_out;
        }
        /* The stage times are those of the latest update that ran the stage; a frame that ran none keeps the old value, so
         * they are counted only on the frames that did the work. */
        if (restyled > 0 || surgery) {
            t.style_sum += st.style_ms;
            t.layout_sum += st.layout_ms;
            t.style_max = st.style_ms > t.style_max ? st.style_ms : t.style_max;
            t.layout_max = st.layout_ms > t.layout_max ? st.layout_ms : t.layout_max;
        }
        if (st.damage_area > 0 || st.full_redraw) {
            t.changed_frames++;
            t.dl_sum += st.display_list_ms;
            t.gpu_sum += st.gpu_ms;
            t.dl_max = st.display_list_ms > t.dl_max ? st.display_list_ms : t.dl_max;
            t.gpu_max = st.gpu_ms > t.gpu_max ? st.gpu_ms : t.gpu_max;
            t.damage_sum += st.damage_area;
        } else {
            t.idle_frames++;
        }
        t.full_redraws += st.full_redraw;
    }
    t.flips1 = eval_num(v, "window.__flips");
    t.full_passes = rs.full_passes - rs0.full_passes;
    t.full_layouts = li.n_full - li0.n_full;
    t.tree_builds = li.tree_builds - li0.tree_builds;

    double sorted[MAX_FRAMES];
    memcpy(sorted, t.ft, t.frames * sizeof sorted[0]);
    qsort(sorted, t.frames, sizeof sorted[0], cmp_double);
    double sum = 0.0;
    for (uint32_t i = 0; i < t.frames; i++) {
        sum += t.ft[i];
    }
    double p50 = percentile(sorted, t.frames, 0.50), p95 = percentile(sorted, t.frames, 0.95);
    double p99 = percentile(sorted, t.frames, 0.99), mx = sorted[t.frames - 1];
    uint32_t cf = t.changed_frames > 0 ? t.changed_frames : 1;
    uint32_t sf = t.restyle_frames + t.surgery_frames > 0 ? t.restyle_frames + t.surgery_frames : 1;
    printf("%s: %u frames, %u flips of the script\n", name, t.frames, (unsigned)(t.flips1 - t.flips0));
    printf("  frame time ms     avg %.2f  p50 %.2f  p95 %.2f  p99 %.2f  max %.2f\n", sum / (double)t.frames, p50, p95, p99, mx);
    printf("  style ms          avg %.3f  max %.3f  (over the %u frames that restyled or laid out)\n", t.style_sum / (double)sf,
           t.style_max, sf);
    printf("  layout ms         avg %.3f  max %.3f  (same frames)\n", t.layout_sum / (double)sf, t.layout_max);
    printf("  display list ms   avg %.3f  max %.3f  (over the %u frames that changed the picture)\n", t.dl_sum / (double)cf,
           t.dl_max, t.changed_frames);
    printf("  GPU record ms     avg %.3f  max %.3f  (same frames)\n", t.gpu_sum / (double)cf, t.gpu_max);
    printf("  restyled elements per frame: avg %.1f  max %u  (%u frames restyled)\n",
           (double)t.restyled_sum / (double)t.frames, t.restyled_max, t.restyle_frames);
    printf("  layout: %u surgery frames (most boxes laid out in one: %u), %u paint-only, %u frames with no layout work\n",
           t.surgery_frames, t.laid_out_max, t.paint_only_frames, t.frames - t.surgery_frames - t.paint_only_frames);
    printf("  paint: %u of %u frames changed the picture, %u full redraws, damage avg %.0f px\n", t.changed_frames, t.frames,
           t.full_redraws, (double)t.damage_sum / (double)cf);

    if (g_breakdown) {
        bk_print(&bk);
    }
    bool ok95 = p95 < BUDGET_FRAME_MS;
    printf("%s %s: frame p95 %.2f ms (budget %.1f ms, 60 fps)\n", ok95 ? "PASS" : "FAIL", name, p95, BUDGET_FRAME_MS);
    fails += !ok95;
    bool steady = t.full_passes == 0 && t.full_layouts == 0 && t.tree_builds == 0;
    printf("%s %s: steady state, %" PRIu64 " full restyles, %" PRIu64 " full layouts, %u box tree builds\n",
           steady ? "PASS" : "FAIL", name, t.full_passes, t.full_layouts, t.tree_builds);
    fails += !steady;
    if (layout_free) {
        bool nolayout = t.surgery_unexplained == 0;
        printf("%s %s: no relayout for transform and opacity (%u layout surgeries on frames without a restyle)\n",
               nolayout ? "PASS" : "FAIL", name, t.surgery_unexplained);
        fails += !nolayout;
    }
    bool animated = t.flips1 - t.flips0 >= 1.0 && t.changed_frames > t.frames / 2;
    printf("%s %s: the page animates (%u of %u frames changed the picture)\n", animated ? "PASS" : "FAIL", name, t.changed_frames,
           t.frames);
    fails += !animated;
    if (!bb_report(&bs, g_budget_ms)) {
        fails++;
        g_budget_failed = true;
    }
    bb_free(&bs);
    printf("\n");

    emb_view_destroy(v);
    emb_runtime_destroy(rt);
    embi_clock_set_fake(false, 0);
    return fails;
}

int main(int argc, char **argv)
{
    int frames = 360;
    const char *dir = "tests/pages";
    bool system_fonts = false, strict = false;
    const char *only = nullptr;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--frames") == 0 && i + 1 < argc) {
            frames = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--pages") == 0 && i + 1 < argc) {
            dir = argv[++i];
        } else if (strcmp(argv[i], "--system-fonts") == 0) {
            system_fonts = true;
        } else if (strcmp(argv[i], "--budget") == 0 && i + 1 < argc) {
            g_budget_ms = atof(argv[++i]);
        } else if (strcmp(argv[i], "--only") == 0 && i + 1 < argc) {
            only = argv[++i];
        } else if (strcmp(argv[i], "--breakdown") == 0) {
            g_breakdown = true;
            setvbuf(stdout, nullptr, _IONBF, 0);
        } else if (strcmp(argv[i], "--trace") == 0) {
            g_trace = true;
            setvbuf(stdout, nullptr, _IONBF, 0);
        } else if (strcmp(argv[i], "--strict") == 0) {
            strict = true;
        } else {
            fprintf(stderr, "usage: %s [--frames N] [--pages DIR] [--system-fonts] [--strict] [--budget MS] [--only NAME] [--trace] [--breakdown]\n", argv[0]);
            return 0;
        }
    }
    if (frames < 60) {
        frames = 60;
    }
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        printf("bench_anim: SDL_Init failed: %s\n", SDL_GetError());
        return 0;
    }
    SDL_GPUDevice *dev = SDL_CreateGPUDevice(
        SDL_GPU_SHADERFORMAT_SPIRV | SDL_GPU_SHADERFORMAT_DXIL | SDL_GPU_SHADERFORMAT_MSL, false, nullptr);
    if (dev == nullptr) {
        printf("bench_anim: no GPU device (%s); nothing measured\n", SDL_GetError());
        SDL_Quit();
        return 0;
    }
    const char *driver = SDL_GetGPUDeviceDriver(dev);
    printf("bench_anim: GPU driver %s, %d frames per scenario at 60 fps of the fake frame clock\n", driver, frames);
    if (SDL_strcmp(driver, "vulkan") == 0) {
        printf("bench_anim: note: software Vulkan (llvmpipe) on a host without a GPU, so the GPU share is a worst case\n");
    }
    printf("\n");

    int fails = 0;
    size_t len = 0;
    char *page = load_page(dir, "anim-60fps.html", &len);
    if (page != nullptr) {
        if (only == nullptr || strcmp(only, "anim-60fps") == 0) {
            fails += scenario(dev, "anim-60fps", page, len, frames, system_fonts, false);
        }
        size_t len2 = 0;
        char *compose = replace_first(page, len, "animation: grow 1.6s ease-in-out infinite alternate;", "animation: none;", &len2);
        if (only == nullptr || strcmp(only, "anim-compose") == 0) {
            fails += scenario(dev, "anim-compose", compose, len2, frames, system_fonts, true);
        }
        SDL_free(compose);
        SDL_free(page);
    } else {
        fails++;
    }
    page = load_page(dir, "static-todomvc.html", &len);
    if (page != nullptr) {
        size_t l1 = 0, l2 = 0;
        char *a = replace_first(page, len, "</head>", TODO_STYLE_TEXT "</head>", &l1);
        char *b = replace_first(a, l1, "</body>", TODO_SCRIPT_TEXT "</body>", &l2);
        if (only == nullptr || strcmp(only, "todomvc-toggle") == 0) {
            fails += scenario(dev, "todomvc-toggle", b, l2, frames, system_fonts, true);
        }
        SDL_free(a);
        SDL_free(b);
        SDL_free(page);
    } else {
        fails++;
    }
    printf("bench_anim: %d line(s) FAIL\n", fails);
    SDL_DestroyGPUDevice(dev);
    SDL_Quit();
    return (strict && fails > 0) || g_budget_failed ? 1 : 0;
}
