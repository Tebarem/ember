#pragma once
/*
 * The text tone curve of the renderer in C, to compare the alpha of drawn text with an exact coverage (coverage_ref.h). It
 * mirrors textTone in shaders/box.slang: the alpha that, blended in the target's gamma space, gives what a linear-light blend
 * of the text over the opposite luminance gives for a coverage, with a contrast term that fades out for light text.
 */

#include <stdint.h>

#include <SDL3/SDL_stdinc.h>

/* TEXT_GAMMA and TEXT_CONTRAST of box.slang. */
#define COVTONE_GAMMA 2.5f
#define COVTONE_CONTRAST 1.0f

/* Value (0..1) of one channel of an RGBA8 color (r in the low byte: channel 0). */
static inline float covtone_chan(uint32_t rgba, int chan)
{
    return (float)((rgba >> (8 * chan)) & 255u) / 255.0f;
}

/* Luminance of an RGBA8 color, as box.slang takes it for gray text. */
static inline float covtone_lum(uint32_t rgba)
{
    return 0.2126f * covtone_chan(rgba, 0) + 0.7152f * covtone_chan(rgba, 1) + 0.0722f * covtone_chan(rgba, 2);
}

/* textTone(cov, src) for gamma-encoded text value src. To linear light is x * x * sqrt(x), as in the shader. */
static inline float covtone(float cov, float src)
{
    const float s = src < 0.0f ? 0.0f : (src > 1.0f ? 1.0f : src);
    const float dst = 1.0f - s;
    const float lin_src = s * s * SDL_sqrtf(s);
    const float lin_dst = dst * dst * SDL_sqrtf(dst);
    const float a1 = cov + (1.0f - cov) * (COVTONE_CONTRAST * lin_dst) * cov;
    const float d = s - dst;
    float r = a1;
    if (SDL_fabsf(d) >= 1.0f / 256.0f) {
        const float lin = lin_src * a1 + lin_dst * (1.0f - a1);
        r = ((lin > 0.0f ? SDL_powf(lin, 1.0f / COVTONE_GAMMA) : 0.0f) - dst) / d;
    }
    if (cov <= 0.0f) {
        return 0.0f;
    }
    if (cov >= 1.0f) {
        return 1.0f;
    }
    return r < 0.0f ? 0.0f : (r > 1.0f ? 1.0f : r);
}
