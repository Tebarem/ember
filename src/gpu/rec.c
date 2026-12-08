#include "gpu/rec.h"

#include <string.h>

#include <SDL3/SDL_stdinc.h>

#include "base/base.h"

/* The guard can be compiled out: no budget on any driver, and a recording never splits. */
#ifndef EMBI_D3D12_HEAP_GUARD
#define EMBI_D3D12_HEAP_GUARD 1
#endif

#if EMBI_D3D12_HEAP_GUARD
/* The heaps of one Direct3D 12 command buffer hold 2048 sampler and 65536 view descriptors; a margin stays unused. */
#define EMBI_BUDGET_SAMPLERS (2048u - 16u)
#define EMBI_BUDGET_VIEWS (65536u - 64u)
/* The smallest budget an override may set: one batch of the main pipeline drawn in its three LCD passes (3 x 13 samplers,
 * 3 x 27 views) must fit an empty command buffer, or a frame could never be recorded within it. */
#define EMBI_BUDGET_MIN_SAMPLERS 39u
#define EMBI_BUDGET_MIN_VIEWS 81u

static uint32_t embi_test_samplers_, embi_test_views_;
static bool embi_env_read_;
static uint32_t embi_env_samplers_, embi_env_views_;

static uint32_t embi_budget_clamp(uint64_t v, uint32_t lo)
{
    if (v < lo) {
        return lo;
    }
    return v > (uint64_t)INT32_MAX ? (uint32_t)INT32_MAX : (uint32_t)v;
}
#endif

void embi_rec_test_budget([[maybe_unused]] uint32_t samplers, [[maybe_unused]] uint32_t views)
{
#if EMBI_D3D12_HEAP_GUARD
    const bool on = samplers != 0 || views != 0;
    embi_test_samplers_ = on ? embi_budget_clamp(samplers, EMBI_BUDGET_MIN_SAMPLERS) : 0;
    embi_test_views_ = on ? embi_budget_clamp(views, EMBI_BUDGET_MIN_VIEWS) : 0;
#endif
}

bool embi_gpu_cmd_budget([[maybe_unused]] SDL_GPUDevice *dev, uint32_t *samplers, uint32_t *views)
{
#if EMBI_D3D12_HEAP_GUARD
    if (!embi_env_read_) {
        embi_env_read_ = true;
        const char *e = SDL_getenv("EMBER_GPU_CMD_BUDGET");
        if (e != nullptr) {
            char *end = nullptr;
            const long s = SDL_strtol(e, &end, 10);
            if (end != e && *end == ',' && s > 0) {
                const char *rest = end + 1;
                const long v = SDL_strtol(rest, &end, 10);
                if (end != rest && v > 0) {
                    embi_env_samplers_ = embi_budget_clamp((uint64_t)s, EMBI_BUDGET_MIN_SAMPLERS);
                    embi_env_views_ = embi_budget_clamp((uint64_t)v, EMBI_BUDGET_MIN_VIEWS);
                }
            }
        }
    }
    if (embi_test_samplers_ != 0) {
        *samplers = embi_test_samplers_;
        *views = embi_test_views_;
        return true;
    }
    if (embi_env_samplers_ != 0) {
        *samplers = embi_env_samplers_;
        *views = embi_env_views_;
        return true;
    }
    const char *driver = dev != nullptr ? SDL_GetGPUDeviceDriver(dev) : nullptr;
    if (driver != nullptr && SDL_strcmp(driver, "direct3d12") == 0) {
        *samplers = EMBI_BUDGET_SAMPLERS;
        *views = EMBI_BUDGET_VIEWS;
        return true;
    }
#else
    (void)samplers;
    (void)views;
#endif
    return false;
}

static void embi_rec_init(embi_rec *rec, SDL_GPUDevice *dev, SDL_GPUCommandBuffer *cmd, bool owned)
{
    memset(rec, 0, sizeof *rec);
    rec->dev = dev;
    rec->cmd = cmd;
    rec->owned = owned;
    rec->limited = embi_gpu_cmd_budget(dev, &rec->max_samplers, &rec->max_views);
}

void embi_rec_host(embi_rec *rec, SDL_GPUDevice *dev, SDL_GPUCommandBuffer *cmd)
{
    embi_rec_init(rec, dev, cmd, false);
}

void embi_rec_own(embi_rec *rec, SDL_GPUDevice *dev)
{
    embi_rec_init(rec, dev, nullptr, true);
}

SDL_GPUCommandBuffer *embi_rec_acquire_(embi_rec *rec)
{
    if (rec->owned && rec->dev != nullptr) {
        rec->cmd = SDL_AcquireGPUCommandBuffer(rec->dev);
        if (rec->cmd == nullptr) {
            embi_log_error("rec: SDL_AcquireGPUCommandBuffer failed: %s", SDL_GetError());
        }
    }
    return rec->cmd;
}

/* Submits the current command buffer of an owned recording; the next use acquires another. */
static void embi_rec_submit(embi_rec *rec)
{
    if (rec->cmd != nullptr) {
        if (!SDL_SubmitGPUCommandBuffer(rec->cmd)) {
            embi_log_error("rec: SDL_SubmitGPUCommandBuffer failed: %s", SDL_GetError());
        }
        embi_gpu_ctr_.cmds++;
        rec->cmd = nullptr;
    }
    rec->samplers = 0;
    rec->views = 0;
}

bool embi_rec_reserve(embi_rec *rec, uint32_t samplers, uint32_t views)
{
    if (embi_rec_fits(rec, samplers, views)) {
        return true;
    }
    if (rec->pass_open) {
        embi_log_error("rec: reserve with a render pass open; recording on");
        return false;
    }
    if (!rec->owned) {
        static bool warned;
        if (!warned) {
            warned = true;
            embi_log_warn("rec: a command buffer of the caller is past the descriptor budget of this device; "
                          "recording on in it");
        }
        return false;
    }
    if (samplers > rec->max_samplers || views > rec->max_views) {
        return false;
    }
    embi_rec_submit(rec);
    return true;
}

void embi_rec_finish(embi_rec *rec)
{
    if (rec->owned) {
        embi_rec_submit(rec);
    }
}

SDL_GPUFence *embi_rec_finish_fence(embi_rec *rec)
{
    SDL_GPUFence *fence = nullptr;
    if (rec->owned && rec->cmd != nullptr) {
        fence = SDL_SubmitGPUCommandBufferAndAcquireFence(rec->cmd);
        if (fence == nullptr) {
            embi_log_error("rec: SDL_SubmitGPUCommandBufferAndAcquireFence failed: %s", SDL_GetError());
        }
        embi_gpu_ctr_.cmds++;
        rec->cmd = nullptr;
        rec->samplers = 0;
        rec->views = 0;
    }
    return fence;
}

/* Adds what a draw or a blit wrote to the ledger of the command buffer and to the frame counters. */
static void embi_rec_charge(embi_rec *rec, uint32_t samplers, uint32_t views)
{
    rec->samplers += samplers;
    rec->views += views;
    embi_gpu_ctr_.sampler_descs += samplers;
    embi_gpu_ctr_.view_descs += views;
    if (rec->samplers > embi_gpu_ctr_.peak_sampler_descs) {
        embi_gpu_ctr_.peak_sampler_descs = rec->samplers;
    }
    if (rec->views > embi_gpu_ctr_.peak_view_descs) {
        embi_gpu_ctr_.peak_view_descs = rec->views;
    }
}

SDL_GPURenderPass *embi_rec_begin_render_pass(embi_rec *rec, const SDL_GPUColorTargetInfo *ct, uint32_t n,
                                              const SDL_GPUDepthStencilTargetInfo *ds)
{
    SDL_GPUCommandBuffer *cmd = embi_rec_cmd(rec);
    if (cmd == nullptr) {
        return nullptr;
    }
    SDL_GPURenderPass *pass = embi_gpu_begin_render_pass(cmd, ct, n, ds);
    if (pass != nullptr) {
        rec->pass_open = true;
        memset(&rec->p, 0, sizeof rec->p);
    }
    return pass;
}

void embi_rec_end_render_pass(embi_rec *rec, SDL_GPURenderPass *pass)
{
    SDL_EndGPURenderPass(pass);
    rec->pass_open = false;
}

void embi_rec_bind_pipeline(embi_rec *rec, SDL_GPURenderPass *pass, SDL_GPUGraphicsPipeline *pl, uint32_t samplers,
                            uint32_t vertex_buffers, uint32_t fragment_buffers)
{
    SDL_BindGPUGraphicsPipeline(pass, pl);
    embi_gpu_ctr_.pipeline_binds++;
    rec->p.ns = samplers;
    rec->p.nvb = vertex_buffers;
    rec->p.nfb = fragment_buffers;
    rec->p.ds = rec->p.dvb = rec->p.dfb = true;
}

void embi_rec_bind_fragment_samplers(embi_rec *rec, SDL_GPURenderPass *pass, const SDL_GPUTextureSamplerBinding *ts,
                                     uint32_t n)
{
    SDL_BindGPUFragmentSamplers(pass, 0, ts, n);
    for (uint32_t i = 0; i < n && i < EMBI_REC_MAX_SAMPLERS; i++) {
        if (rec->p.ts[i].texture != ts[i].texture || rec->p.ts[i].sampler != ts[i].sampler) {
            rec->p.ts[i] = ts[i];
            rec->p.ds = true;
        }
    }
}

void embi_rec_bind_vertex_buffers(embi_rec *rec, SDL_GPURenderPass *pass, SDL_GPUBuffer *const *bufs, uint32_t n)
{
    SDL_BindGPUVertexStorageBuffers(pass, 0, bufs, n);
    for (uint32_t i = 0; i < n && i < EMBI_REC_MAX_BUFFERS; i++) {
        if (rec->p.vb[i] != bufs[i]) {
            rec->p.vb[i] = bufs[i];
            rec->p.dvb = true;
        }
    }
}

void embi_rec_bind_fragment_buffers(embi_rec *rec, SDL_GPURenderPass *pass, SDL_GPUBuffer *const *bufs, uint32_t n)
{
    SDL_BindGPUFragmentStorageBuffers(pass, 0, bufs, n);
    for (uint32_t i = 0; i < n && i < EMBI_REC_MAX_BUFFERS; i++) {
        if (rec->p.fb[i] != bufs[i]) {
            rec->p.fb[i] = bufs[i];
            rec->p.dfb = true;
        }
    }
}

void embi_rec_draw(embi_rec *rec, SDL_GPURenderPass *pass, uint32_t nverts, uint32_t ninst, uint32_t first_v,
                   uint32_t first_i)
{
    if (rec->p.ds | rec->p.dvb | rec->p.dfb) {
        uint32_t samplers = 0;
        uint32_t views = 0;
        if (rec->p.ds) {
            samplers = rec->p.ns;
            views = rec->p.ns;
            embi_gpu_ctr_.sampler_tables += samplers > 0;
        }
        if (rec->p.dvb) {
            views += rec->p.nvb;
        }
        if (rec->p.dfb) {
            views += rec->p.nfb;
        }
        rec->p.ds = rec->p.dvb = rec->p.dfb = false;
        embi_rec_charge(rec, samplers, views);
    }
    embi_gpu_draw(pass, nverts, ninst, first_v, first_i);
}

void embi_rec_blit(embi_rec *rec, const SDL_GPUBlitInfo *info)
{
    (void)embi_rec_reserve(rec, 1, 1);
    SDL_GPUCommandBuffer *cmd = embi_rec_cmd(rec);
    if (cmd == nullptr) {
        return;
    }
    SDL_BlitGPUTexture(cmd, info);
    embi_gpu_ctr_.blits++;
    embi_gpu_ctr_.pipeline_binds++;
    embi_gpu_ctr_.sampler_tables++;
    embi_rec_charge(rec, 1, 1);
}

void embi_rec_mipmaps(embi_rec *rec, SDL_GPUTexture *tex, uint32_t levels)
{
    const uint32_t blits = levels > 1 ? levels - 1 : 0;
    (void)embi_rec_reserve(rec, blits, blits);
    SDL_GPUCommandBuffer *cmd = embi_rec_cmd(rec);
    if (cmd == nullptr) {
        return;
    }
    SDL_GenerateMipmapsForGPUTexture(cmd, tex);
    embi_gpu_ctr_.pipeline_binds += blits;
    embi_gpu_ctr_.sampler_tables += blits;
    embi_rec_charge(rec, blits, blits);
}
