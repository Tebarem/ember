#pragma once
/*
 * A recording: the command buffer that GPU work is recorded into, who owns it, and what it has cost.
 *
 * The Direct3D 12 backend of SDL_gpu gives each command buffer one sampler heap of 2048 descriptors and one view heap of
 * 65536, and writes into them at every draw (fragment sampler table, vertex and fragment storage buffer tables) without
 * checking the end. A command buffer that needs more is undefined behavior, so work that can be large is recorded through
 * a recording, which counts what the backend will write and continues in a new command buffer before the heaps are full.
 * Vulkan and Metal grow their pools and have no budget: there a recording never splits and costs two integer additions
 * per draw.
 *
 *     embi_rec rec;
 *     embi_rec_own(&rec, dev);                       // ours: command buffers are acquired and submitted here
 *     ... embi_frame_end_rec(f, &rec, target, true, 0); embi_fx_blur_rec(fx, &rec, ...); ...
 *     embi_rec_finish(&rec);                         // submits what is recorded
 *
 *     embi_rec_host(&rec, dev, cmd);                 // the caller's command buffer: never submitted here, never split
 *
 * Every SDL_GPUCommandBuffer * taken from a recording is stale after any call that can reserve (embi_rec_reserve and
 * everything that calls it): never keep one in a struct or across such a call; take it with embi_rec_cmd where it is used.
 * No render pass may be open when a recording reserves. Passes go through embi_rec_begin_render_pass and
 * embi_rec_end_render_pass so that the recording knows.
 *
 * The ledger counts, for the current command buffer, an upper bound of the descriptors the Direct3D 12 backend writes:
 * a draw writes the fragment sampler table (as many entries in the sampler heap as the bound pipeline has samplers, and as
 * many in the view heap) when a pipeline was bound or a sampler or texture of the table changed since the last draw, and
 * likewise the vertex and fragment storage buffer tables (view heap). A render pass forgets every binding, so the first
 * draw of a pass writes all its tables. A blit is a pass with a pipeline of one sampler. Copy passes and uniform data
 * write none.
 */

#include <SDL3/SDL_gpu.h>
#include <stdbool.h>
#include <stdint.h>

#include "gpu/gpu.h"

#define EMBI_REC_MAX_SAMPLERS 16u
#define EMBI_REC_MAX_BUFFERS 8u

typedef struct embi_rec {
    SDL_GPUDevice *dev;
    SDL_GPUCommandBuffer *cmd; /* nullptr: an owned recording that has not acquired one yet */
    bool owned;
    bool limited;       /* the device has a budget per command buffer */
    bool pass_open;     /* a render pass of this recording is open */
    uint32_t max_samplers; /* the budget, when limited */
    uint32_t max_views;
    uint32_t samplers; /* the ledger of the current command buffer */
    uint32_t views;
    /* The render pass being recorded: what the bound pipeline declares, what is bound, and which of its tables the next
     * draw writes. */
    struct {
        uint32_t ns, nvb, nfb;
        bool ds, dvb, dfb;
        SDL_GPUTextureSamplerBinding ts[EMBI_REC_MAX_SAMPLERS];
        SDL_GPUBuffer *vb[EMBI_REC_MAX_BUFFERS];
        SDL_GPUBuffer *fb[EMBI_REC_MAX_BUFFERS];
    } p;
} embi_rec;

/* The budget of a command buffer of dev, true when there is one: the Direct3D 12 driver (2048 - 16 sampler and 65536 - 64
 * view descriptors), or what the environment variable EMBER_GPU_CMD_BUDGET=samplers,views or embi_rec_test_budget says (for
 * every driver, so the split paths run on Vulkan and Metal too). Always false with -DEMBI_D3D12_HEAP_GUARD=0. */
bool embi_gpu_cmd_budget(SDL_GPUDevice *dev, uint32_t *samplers, uint32_t *views);

/* Sets the budget that recordings made afterwards take on every device (values below 39 and 81, one batch of the main pipeline in three passes, are raised to them);
 * (0, 0) goes back to the device's own. */
void embi_rec_test_budget(uint32_t samplers, uint32_t views);

/* A recording over the caller's command buffer: never submitted here and never split. Its ledger starts at zero, what the
 * command buffer already holds is not known. */
void embi_rec_host(embi_rec *rec, SDL_GPUDevice *dev, SDL_GPUCommandBuffer *cmd);
/* A recording that owns its command buffers: acquired on first use, submitted when the budget asks and by embi_rec_finish. */
void embi_rec_own(embi_rec *rec, SDL_GPUDevice *dev);

SDL_GPUCommandBuffer *embi_rec_acquire_(embi_rec *rec);
/* The command buffer to record into now; an owned recording acquires one on first use. nullptr when it could not. */
static inline SDL_GPUCommandBuffer *embi_rec_cmd(embi_rec *rec)
{
    return rec->cmd != nullptr ? rec->cmd : embi_rec_acquire_(rec);
}

static inline bool embi_rec_limited(const embi_rec *rec)
{
    return rec->limited;
}
/* True when the budget (always, without one) holds samplers and views more descriptors in the current command buffer. */
static inline bool embi_rec_fits(const embi_rec *rec, uint32_t samplers, uint32_t views)
{
    return !rec->limited || ((uint64_t)rec->samplers + samplers <= rec->max_samplers &&
                             (uint64_t)rec->views + views <= rec->max_views);
}
/* True when a recording may submit its command buffer and go on in a new one (owned and limited). */
static inline bool embi_rec_can_split(const embi_rec *rec)
{
    return rec->limited && rec->owned;
}
/* Call it with no pass open before recording work that writes up to samplers and views descriptors. True when the current
 * command buffer holds it (always without a budget). When it does not and the recording is owned, the work fits an empty
 * command buffer: the current one is submitted and the ledger starts again (true, and every command buffer taken earlier is
 * stale). Otherwise false: a host recording records on (once per process a warning says that a host command buffer is past
 * the budget), an owned one is asked for more than a command buffer holds and the caller works in pieces. */
bool embi_rec_reserve(embi_rec *rec, uint32_t samplers, uint32_t views);
/* Owned: submits what is recorded; the recording is empty and usable again. Host: nothing. */
void embi_rec_finish(embi_rec *rec);
/* As embi_rec_finish, and gives a fence of the last command buffer (release it with SDL_ReleaseGPUFence), nullptr for none. */
SDL_GPUFence *embi_rec_finish_fence(embi_rec *rec);

/* The render pass calls: the recording counts what the draws will cost. */
SDL_GPURenderPass *embi_rec_begin_render_pass(embi_rec *rec, const SDL_GPUColorTargetInfo *ct, uint32_t n,
                                              const SDL_GPUDepthStencilTargetInfo *ds);
void embi_rec_end_render_pass(embi_rec *rec, SDL_GPURenderPass *pass);
void embi_rec_bind_pipeline(embi_rec *rec, SDL_GPURenderPass *pass, SDL_GPUGraphicsPipeline *pl, uint32_t samplers,
                            uint32_t vertex_buffers, uint32_t fragment_buffers);
void embi_rec_bind_fragment_samplers(embi_rec *rec, SDL_GPURenderPass *pass, const SDL_GPUTextureSamplerBinding *ts,
                                     uint32_t n);
void embi_rec_bind_vertex_buffers(embi_rec *rec, SDL_GPURenderPass *pass, SDL_GPUBuffer *const *bufs, uint32_t n);
void embi_rec_bind_fragment_buffers(embi_rec *rec, SDL_GPURenderPass *pass, SDL_GPUBuffer *const *bufs, uint32_t n);
void embi_rec_draw(embi_rec *rec, SDL_GPURenderPass *pass, uint32_t nverts, uint32_t ninst, uint32_t first_v,
                   uint32_t first_i);
/* A blit (a pass of one sampler): reserves (1, 1) itself. No pass of the recording may be open. */
void embi_rec_blit(embi_rec *rec, const SDL_GPUBlitInfo *info);
/* SDL_GenerateMipmapsForGPUTexture of a 2D texture of one layer and `levels` levels: a blit per level after the first;
 * reserves their cost itself. */
void embi_rec_mipmaps(embi_rec *rec, SDL_GPUTexture *tex, uint32_t levels);
