#pragma once
/*
 * The text contrast curve of the renderer in C, to compare the alpha of drawn text with an exact coverage
 * (coverage_ref.h). It mirrors textContrast in shaders/box.slang, with the stem darkening boost the text path packs into
 * the prim (render.c): the coverage grows by the boost, then a curve of exponent lerp(0.58, 0.9, luminance of the color)
 * fades in over the first half of the range.
 */

#include <stdint.h>

#include <SDL3/SDL_stdinc.h>

/* The boost of partial coverage for a darkening of darken_px (embi_frame_fill_text quantizes it to 1/512 px, 8 bits). */
static inline float covtone_boost(float darken_px)
{
    float dk = darken_px;
    dk = dk > 0.0f ? (dk < 0.49f ? dk : 0.49f) : 0.0f;
    return (float)(uint32_t)(dk * 512.0f + 0.5f) * (0.84f / 512.0f);
}

/* Luminance of an RGBA8 color (r in the low byte), as box.slang takes it. */
static inline float covtone_lum(uint32_t rgba)
{
    const float r = (float)(rgba & 255u) / 255.0f, g = (float)((rgba >> 8) & 255u) / 255.0f,
                b = (float)((rgba >> 16) & 255u) / 255.0f;
    return 0.2126f * r + 0.7152f * g + 0.0722f * b;
}

/* textContrast(cov, color, boost) for a color of luminance lum. */
static inline float covtone(float cov, float lum, float boost)
{
    float c = cov * (1.0f + boost);
    c = c < 0.0f ? 0.0f : (c > 1.0f ? 1.0f : c);
    const float l = lum < 0.0f ? 0.0f : (lum > 1.0f ? 1.0f : lum);
    const float k = 2.0f * c > 1.0f ? 1.0f : 2.0f * c;
    return c + (SDL_powf(c, 0.58f + (0.9f - 0.58f) * l) - c) * k;
}
