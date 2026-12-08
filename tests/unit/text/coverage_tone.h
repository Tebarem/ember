#pragma once
/*
 * The text tone curve of the renderer in C, to compare the alpha of drawn text with an exact coverage (coverage_ref.h). It
 * mirrors textTone in shaders/box.slang: the alpha that, blended in the target's gamma space, gives what a linear-light blend
 * of the text over the opposite luminance gives for a coverage, with a contrast term that fades out for light text.
 */

#include <stdint.h>

#include <SDL3/SDL_stdinc.h>

/* TEXT_GAMMA, TEXT_CONTRAST, LCD_GAMMA and LCD_CONTRAST of box.slang. */
#define COVTONE_GAMMA 2.5f
#define COVTONE_CONTRAST 1.0f
#define COVTONE_LCD_GAMMA 1.8f
#define COVTONE_LCD_CONTRAST 0.25f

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

/* textToneOf of box.slang: lin_src and lin_dst are src and 1 - src in linear light. */
static inline float covtone_of(float cov, float s, float lin_src, float lin_dst, float contrast, float inv_gamma)
{
    const float dst = 1.0f - s;
    const float a1 = cov + (1.0f - cov) * (contrast * lin_dst) * cov;
    const float d = s - dst;
    float r = a1;
    if (SDL_fabsf(d) >= 1.0f / 256.0f) {
        const float lin = lin_src * a1 + lin_dst * (1.0f - a1);
        r = ((lin > 0.0f ? SDL_powf(lin, inv_gamma) : 0.0f) - dst) / d;
    }
    if (cov <= 0.0f) {
        return 0.0f;
    }
    if (cov >= 1.0f) {
        return 1.0f;
    }
    return r < 0.0f ? 0.0f : (r > 1.0f ? 1.0f : r);
}

/* textTone(cov, src) for gamma-encoded text value src: gray text. To linear light is x * x * sqrt(x), as in the shader. */
static inline float covtone(float cov, float src)
{
    const float s = src < 0.0f ? 0.0f : (src > 1.0f ? 1.0f : src);
    const float dst = 1.0f - s;
    return covtone_of(cov, s, s * s * SDL_sqrtf(s), dst * dst * SDL_sqrtf(dst), COVTONE_CONTRAST, 1.0f / COVTONE_GAMMA);
}

/* textToneLcd(cov, src): one color channel of LCD text, whose value is src. */
static inline float covtone_lcd(float cov, float src)
{
    const float s = src < 0.0f ? 0.0f : (src > 1.0f ? 1.0f : src);
    const float dst = 1.0f - s;
    const float lin_src = s > 0.0f ? SDL_powf(s, COVTONE_LCD_GAMMA) : 0.0f;
    const float lin_dst = dst > 0.0f ? SDL_powf(dst, COVTONE_LCD_GAMMA) : 0.0f;
    return covtone_of(cov, s, lin_src, lin_dst, COVTONE_LCD_CONTRAST, 1.0f / COVTONE_LCD_GAMMA);
}
