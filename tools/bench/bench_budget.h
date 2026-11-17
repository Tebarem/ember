#pragma once
/*
 * The steady-state budget of the renderer benches (--budget MS): a frame of a page that is not changing much (hover, caret,
 * scroll, an animation, a small edit) costs at most MS ms of CPU and MS ms of GPU, and a frame that draws no effect is one
 * draw call. One scenario is a run of such frames; bb_add takes the numbers of each and bb_report prints and gates them.
 *
 * What is measured per frame:
 *   CPU  emb_view_stats.frame_cpu_ms (the whole emb_view_render: update, paint, damage, recording); bench_render: begin,
 *        record and end.
 *   GPU  the time from SDL_SubmitGPUCommandBufferAndAcquireFence to SDL_WaitForGPUFences returning, with no other frame in
 *        flight (each frame is waited for before the next one is recorded). An upper bound: it includes the submit. A bench
 *        that keeps frames in flight cannot measure it and says n/a; the GPU rule is then not checked.
 *   draws, render and copy passes, effects  from the GPU counters (emb_view_stats.gpu_draws and the others).
 *
 * The percentiles are over the frames that recorded something. A frame with no damage (emb_view_render returned false)
 * costs no GPU time and no draw, so counting it would hide the real cost: it is only counted ("idle frames: N").
 *
 * The gate: BUDGET PASS when
 *   1. p95 CPU <= MS,
 *   2. p95 GPU <= MS (skipped when GPU time was not measured),
 *   3. every frame with effects == false drew at most 1 + extra calls, where extra is 1 for a frame that redrew only a
 *      damage region (it starts with a draw that clears the region, a batch of its own) and 0 for a full redraw.
 * BUDGET FAIL names the rules that failed. The bench's exit status is 1 when any scenario failed. Frames with effects
 * (layers, filters, masks, backdrops, planes, canvas or iframe textures) may add passes and draws and are not checked by
 * rule 3, but their time counts in rules 1 and 2.
 */
#include <ember/ember.h>

#include <SDL3/SDL_gpu.h>
#include <SDL3/SDL_timer.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct bb_scn {
    const char *name;
    double *cpu, *gpu;      /* per recorded frame; gpu holds only the frames whose GPU time was measured */
    size_t n, ng, cap;
    uint32_t gpu_missing;   /* recorded frames whose fence did not come back: the GPU rule fails rather than skip them */
    uint32_t staged;        /* view frames that added stages below */
    double paint_sum, dl_sum, damage_sum, record_sum; /* view frames: emb_view_stats paint_ms, display_list_ms, damage_ms, record_ms */
    uint32_t idle;          /* frames that recorded nothing */
    bool gpu_measured;
    uint32_t max_draws, max_render_passes, max_copy_passes;
    uint32_t effect_frames;
    uint32_t over_draws;    /* effect-free frames over the draw limit */
    uint32_t first_over;    /* the draws of the first of them */
} bb_scn;

static inline void bb_init(bb_scn *s, const char *name, bool gpu_measured)
{
    memset(s, 0, sizeof *s);
    s->name = name;
    s->gpu_measured = gpu_measured;
}

static inline void bb_free(bb_scn *s)
{
    free(s->cpu);
    free(s->gpu);
    s->cpu = s->gpu = nullptr;
}

/* One measured frame. idle: it recorded nothing. extra: the draws allowed beyond the one (see the gate above). */
static inline void bb_add(bb_scn *s, bool idle, double cpu_ms, double gpu_ms, uint32_t draws, uint32_t render_passes,
                          uint32_t copy_passes, bool effects, uint32_t extra)
{
    if (idle) {
        s->idle++;
        return;
    }
    if (s->n == s->cap) {
        s->cap = s->cap != 0 ? s->cap * 2 : 256;
        s->cpu = realloc(s->cpu, s->cap * sizeof *s->cpu);
        s->gpu = realloc(s->gpu, s->cap * sizeof *s->gpu);
        if (s->cpu == nullptr || s->gpu == nullptr) {
            fprintf(stderr, "bench: out of memory\n");
            exit(2);
        }
    }
    s->cpu[s->n] = cpu_ms;
    s->n++;
    if (s->gpu_measured) {
        if (gpu_ms >= 0.0) {
            s->gpu[s->ng++] = gpu_ms;
        } else {
            s->gpu_missing++;
        }
    }
    s->max_draws = draws > s->max_draws ? draws : s->max_draws;
    s->max_render_passes = render_passes > s->max_render_passes ? render_passes : s->max_render_passes;
    s->max_copy_passes = copy_passes > s->max_copy_passes ? copy_passes : s->max_copy_passes;
    if (effects) {
        s->effect_frames++;
    } else if (draws > 1u + extra) {
        if (s->over_draws == 0) {
            s->first_over = draws;
        }
        s->over_draws++;
    }
}

/* A frame of a view: its stats after emb_view_render (changed is its answer). gpu_ms < 0: not measured. */
static inline void bb_add_view(bb_scn *s, bool changed, double gpu_ms, const emb_view_stats *vs)
{
    const uint32_t extra = !vs->full_redraw && vs->damage_rects > 0 ? 1u : 0u;
    bb_add(s, !changed, vs->frame_cpu_ms, gpu_ms, vs->gpu_draws, vs->render_passes, vs->copy_passes, vs->effects, extra);
    if (changed) {
        s->staged++;
        s->paint_sum += vs->paint_ms;
        s->dl_sum += vs->display_list_ms;
        s->damage_sum += vs->damage_ms;
        s->record_sum += vs->record_ms;
    }
}

static inline int bb_cmp(const void *a, const void *b)
{
    const double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y ? 1 : 0;
}

/* The q-quantile (nearest rank) of the n values of v; sorts v. */
static inline double bb_quant(double *v, size_t n, double q)
{
    if (n == 0) {
        return 0.0;
    }
    qsort(v, n, sizeof *v, bb_cmp);
    size_t i = (size_t)ceil(q * (double)n);
    i = i > 0 ? i - 1 : 0;
    return v[i < n ? i : n - 1];
}

/* Prints the scenario's numbers and, with budget_ms > 0, the verdict. Returns false when the budget failed. */
static inline bool bb_report(bb_scn *s, double budget_ms)
{
    const double c50 = bb_quant(s->cpu, s->n, 0.50), c95 = bb_quant(s->cpu, s->n, 0.95), cmax = bb_quant(s->cpu, s->n, 1.0);
    const double g50 = bb_quant(s->gpu, s->ng, 0.50), g95 = bb_quant(s->gpu, s->ng, 0.95), gmax = bb_quant(s->gpu, s->ng, 1.0);
    char gbuf[96];
    if (s->gpu_measured) {
        snprintf(gbuf, sizeof gbuf, "%.3f / %.3f / %.3f ms", g50, g95, gmax);
    } else {
        snprintf(gbuf, sizeof gbuf, "n/a");
    }
    printf("budget %s: %zu frames recorded, idle frames: %u; CPU p50/p95/max %.3f / %.3f / %.3f ms; GPU p50/p95/max %s; "
           "max draws %u, max render passes %u, max copy passes %u, frames with effects %u\n",
           s->name, s->n, s->idle, c50, c95, cmax, gbuf, s->max_draws, s->max_render_passes, s->max_copy_passes,
           s->effect_frames);
    if (s->staged > 0) {
        /* Where the CPU time of a recorded frame goes. paint_ms is the whole update (timers, animations, style, layout,
         * display list, damage) and the rest of frame_cpu_ms is the recording; style, layout and scripts are what the update
         * spent besides the display list and the damage. */
        const double k = 1.0 / (double)s->staged;
        printf("budget %s: mean per recorded frame: style+layout+scripts %.3f ms, display list %.3f ms, damage %.3f ms, "
               "record %.3f ms\n",
               s->name, (s->paint_sum - s->dl_sum - s->damage_sum) * k, s->dl_sum * k, s->damage_sum * k, s->record_sum * k);
    }
    if (budget_ms <= 0.0) {
        return true;
    }
    char why[320];
    why[0] = '\0';
    size_t w = 0;
    if (s->n == 0) {
        /* Nothing was measured: a pass here would only say the scenario never drew. */
        w += (size_t)snprintf(why + w, sizeof why - w, "no frame recorded");
    }
    if (s->gpu_missing > 0 && w < sizeof why) {
        w += (size_t)snprintf(why + w, sizeof why - w, "%s%u frames without a GPU time (no fence)", w ? "; " : "",
                              s->gpu_missing);
    }
    if (c95 > budget_ms && w < sizeof why) {
        w += (size_t)snprintf(why + w, sizeof why - w, "%sp95 CPU %.3f ms > %.3f ms", w ? "; " : "", c95, budget_ms);
    }
    if (s->gpu_measured && g95 > budget_ms && w < sizeof why) {
        w += (size_t)snprintf(why + w, sizeof why - w, "%sp95 GPU %.3f ms > %.3f ms", w ? "; " : "", g95, budget_ms);
    }
    if (s->over_draws > 0 && w < sizeof why) {
        w += (size_t)snprintf(why + w, sizeof why - w, "%s%u effect-free frames over one draw (first: %u draws)",
                              w ? "; " : "", s->over_draws, s->first_over);
    }
    if (w == 0) {
        printf("BUDGET PASS %s (%.3f ms)\n", s->name, budget_ms);
        return true;
    }
    printf("BUDGET FAIL %s (%.3f ms): %s\n", s->name, budget_ms, why);
    return false;
}

/* The GPU time of a frame: submit (with a fence) to the wait returning. cmd is consumed. Returns -1 when no fence came. */
static inline double bb_submit_wait_ms(SDL_GPUDevice *dev, SDL_GPUCommandBuffer *cmd)
{
    const uint64_t t0 = SDL_GetPerformanceCounter();
    SDL_GPUFence *f = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
    if (f == nullptr) {
        return -1.0;
    }
    SDL_WaitForGPUFences(dev, true, &f, 1);
    const uint64_t t1 = SDL_GetPerformanceCounter();
    SDL_ReleaseGPUFence(dev, f);
    return (double)(t1 - t0) * 1000.0 / (double)SDL_GetPerformanceFrequency();
}
