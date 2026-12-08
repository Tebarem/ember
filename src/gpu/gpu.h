#pragma once
/*
 * GPU device wrapper over SDL_gpu. Picks the one shader format that the device and the
 * embedded blobs share (DXIL > SPIR-V > MSL) and builds shaders and pipelines from the blobs
 * that A1 generates (see src/emb_shader_blob.h).
 */

#include <SDL3/SDL_gpu.h>

#include "emb_shader_blob.h"

typedef struct embi_gpu embi_gpu;

/* external == nullptr: create our own device (debug validation when debug is true).
 * external != nullptr: wrap the host's device. embi_gpu_destroy never destroys it.
 * Returns nullptr on failure, after logging the reason. */
[[nodiscard]] embi_gpu *embi_gpu_create(SDL_GPUDevice *external, bool debug);
void embi_gpu_destroy(embi_gpu *g);
[[nodiscard]] SDL_GPUDevice *embi_gpu_device(embi_gpu *g);
/* The single shader format used on this device. Never SDL_GPU_SHADERFORMAT_INVALID. */
[[nodiscard]] SDL_GPUShaderFormat embi_gpu_format(embi_gpu *g);

/* The code of a blob as the driver takes it. Not packed: the blob's own bytes. Packed (EMBER_COMPRESS_ASSETS): an
 * expansion, owned until embi_gpu_blob_close. code is nullptr when the blob is empty or damaged. */
typedef struct embi_gpu_blob_view {
    const unsigned char *code;
    size_t size;
    unsigned char *owned;
    size_t owned_size;
} embi_gpu_blob_view;
embi_gpu_blob_view embi_gpu_blob_open(const embi_shader_blob *b);
void embi_gpu_blob_close(embi_gpu_blob_view *v);

[[nodiscard]] SDL_GPUShader *embi_gpu_make_shader(embi_gpu *g, const embi_shader_stage *s,
                                                  SDL_GPUShaderStage stage);
[[nodiscard]] SDL_GPUComputePipeline *embi_gpu_make_compute(embi_gpu *g,
                                                            const embi_compute_program *p);

/* Added beyond the M0 spec: a triangle-list pipeline with no vertex input, one color target
 * of color_format and no blending. Both shader stages are released after creation. */
[[nodiscard]] SDL_GPUGraphicsPipeline *embi_gpu_make_graphics(embi_gpu *g,
                                                              const embi_shader_program *p,
                                                              SDL_GPUTextureFormat color_format);

/* Counters of the GPU work recorded since the last reset: one per pass opened, draw issued, blit made and byte staged
 * for upload. They exist so the benches and emb_view_stats can say what a frame cost besides time (a frame without
 * effects should be one draw). Recording is single-threaded per device, so these are plain process globals: two devices
 * recording at once would mix their counts. A view resets them at the start of its frame and reads them at the end. */
typedef struct embi_gpu_counters {
    uint32_t render_passes;
    uint32_t copy_passes;
    uint32_t compute_passes;
    uint32_t draws;
    uint32_t blits;
    uint64_t upload_bytes; /* written into transfer buffers for upload */
    uint32_t pipeline_binds; /* graphics pipelines bound (the blit's included) */
    uint32_t sampler_tables; /* tables of fragment samplers a descriptor-heap backend writes for the draws */
    uint32_t sampler_descs;  /* descriptors those tables take in the sampler heap */
    uint32_t view_descs;     /* descriptors the draws take in the view heap (sampled textures and storage buffers) */
    uint32_t cmds;           /* command buffers a recording submitted on its own (see rec.h) */
    uint32_t peak_sampler_descs; /* the most sampler descriptors one command buffer took */
    uint32_t peak_view_descs;    /* the most view descriptors one command buffer took */
} embi_gpu_counters;

extern embi_gpu_counters embi_gpu_ctr_;

void embi_gpu_counters_reset(void);
void embi_gpu_counters_get(embi_gpu_counters *out);

/* Wrappers that count at the call site: a pass is counted only when SDL gave one. */
static inline SDL_GPURenderPass *embi_gpu_begin_render_pass(SDL_GPUCommandBuffer *cmd,
                                                            const SDL_GPUColorTargetInfo *ct, Uint32 n,
                                                            const SDL_GPUDepthStencilTargetInfo *ds)
{
    SDL_GPURenderPass *p = cmd != nullptr ? SDL_BeginGPURenderPass(cmd, ct, n, ds) : nullptr;
    embi_gpu_ctr_.render_passes += p != nullptr;
    return p;
}
static inline SDL_GPUCopyPass *embi_gpu_begin_copy_pass(SDL_GPUCommandBuffer *cmd)
{
    SDL_GPUCopyPass *p = cmd != nullptr ? SDL_BeginGPUCopyPass(cmd) : nullptr;
    embi_gpu_ctr_.copy_passes += p != nullptr;
    return p;
}
static inline SDL_GPUComputePass *embi_gpu_begin_compute_pass(SDL_GPUCommandBuffer *cmd,
                                                              const SDL_GPUStorageTextureReadWriteBinding *tb, Uint32 nt,
                                                              const SDL_GPUStorageBufferReadWriteBinding *bb, Uint32 nb)
{
    SDL_GPUComputePass *p = SDL_BeginGPUComputePass(cmd, tb, nt, bb, nb);
    embi_gpu_ctr_.compute_passes += p != nullptr;
    return p;
}
static inline void embi_gpu_draw(SDL_GPURenderPass *pass, Uint32 nverts, Uint32 ninst, Uint32 first_v, Uint32 first_i)
{
    SDL_DrawGPUPrimitives(pass, nverts, ninst, first_v, first_i);
    embi_gpu_ctr_.draws++;
}
static inline void embi_gpu_blit(SDL_GPUCommandBuffer *cmd, const SDL_GPUBlitInfo *info)
{
    SDL_BlitGPUTexture(cmd, info);
    embi_gpu_ctr_.blits++;
    embi_gpu_ctr_.pipeline_binds++;
    embi_gpu_ctr_.sampler_tables++;
    embi_gpu_ctr_.sampler_descs++;
    embi_gpu_ctr_.view_descs++;
}
static inline void embi_gpu_count_upload(size_t bytes)
{
    embi_gpu_ctr_.upload_bytes += bytes;
}
