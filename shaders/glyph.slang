// Glyph coverage cache: renders the Slug coverage of new cells into the coverage atlas (src/gpu/glyph.h).
//
// One instance per cell, 6 vertices per instance (two triangles over the cell's texel rect in the atlas). The pipeline
// writes the coverage over the cell without blending, so every texel of the cell is set, the empty ones to zero.
//
// A cell is one glyph at one device scale, its origin on a whole px (along x, at offset 0 within the px). Its
// texels along x are GLYPH_SUBPX to a device px (lib/types.slang): texel j of a row holds the coverage of the device
// pixel whose center is j / GLYPH_SUBPX px right of the row's first center. The fragment shader maps its texel center
// back to em space (em = (pos - base) / scale, so scale.x is GLYPH_SUBPX times the device px per em unit) and evaluates
// the coverage function of the box ubershader (outlineCoverageBlobN, lib/outline.slang), with the same device px
// footprint and GLYPH_RAYS rays per axis. Centers outside the em box grown by half a device px are zero: the
// ubershader's quad of the glyph covers exactly that box, so it never draws them.
//
// Cell record (48 bytes + 16, see embi_glyph_cell_rec in src/gpu/glyph.c):
//   float4 dst    the cell's texel rect in the atlas (x, y, w, h)
//   float4 map    base.xy and scale.xy: em = (pos - base) / scale, pos the texel center in atlas texels
//   float4 box    the blob's em box (x0, y0, x1, y1)
//   uint4 words   the blob's byte offset in the slug buffer, its band word, and the atlas width and height (floats)
//
// Bindings (no sampled textures, so the storage buffers start at 0 on every target, see lib/bind.slang):
//   vertex   storage 0: the cell records
//   fragment storage 0: the cell records, storage 1: the slug blobs
//! vs: samplers=0 storage_textures=0 storage_buffers=1 uniform_buffers=0
//! fs: samplers=0 storage_textures=0 storage_buffers=2 uniform_buffers=0

#include "lib/bind.slang"
#include "lib/outline.slang"
#include "lib/types.slang"

EMB_VS_SSBO(gVsCells, 0);
EMB_FS_SSBO(fsCells, 0, 100, 0);
EMB_FS_SSBO(fsSlug, 1, 101, 1);

// Rays per axis of a cell's coverage (outlineCoverageBlobN): a cell is made once and drawn many times, so it takes
// the cost of sampling the pixel across as well as along.
static const uint GLYPH_RAYS = 4u;

struct VSOut {
    float4 pos : SV_Position;
    nointerpolation uint cell : TEXCOORD0;
};

[shader("vertex")]
VSOut vsMain(uint vid : SV_VertexID, uint iid : SV_InstanceID)
{
    const uint o = iid * 64u;
    const float4 dst = asfloat(gVsCells.Load4(o));
    const float2 size = asfloat(gVsCells.Load2(o + 56u));
    const uint c = vid % 6u;
    const float2 corner = float2((c == 1u || c == 4u || c == 5u) ? 1.0 : 0.0,
                                 (c == 2u || c == 3u || c == 5u) ? 1.0 : 0.0);
    const float2 p = dst.xy + dst.zw * corner;
    VSOut v;
    v.pos = float4(p.x / size.x * 2.0 - 1.0, 1.0 - p.y / size.y * 2.0, 0.0, 1.0);
    v.cell = iid;
    return v;
}

[shader("fragment")]
float4 fsMain(VSOut i) : SV_Target
{
    ByteAddressBuffer cells = fsCells();
    const uint o = i.cell * 64u;
    const float4 map = asfloat(cells.Load4(o + 16u));
    const float4 box = asfloat(cells.Load4(o + 32u));
    const uint2 words = cells.Load2(o + 48u);
    const float2 em = (i.pos.xy - map.xy) / map.zw;
    const float2 foot = abs(map.zw) / float2(float(GLYPH_SUBPX), 1.0);
    const float2 pad = 0.5 / foot;
    if (em.x < box.x - pad.x || em.x > box.z + pad.x || em.y < box.y - pad.y || em.y > box.w + pad.y) {
        return float4(0.0, 0.0, 0.0, 0.0);
    }
    const float cov = outlineCoverageBlobN(fsSlug(), words.x, words.y, box, em, foot, 1.0, GLYPH_RAYS);
    return float4(cov, cov, cov, cov);
}
