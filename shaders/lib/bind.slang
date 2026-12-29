// Resource bindings for the renderer ubershader (shaders/box.slang).
//
// SDL_gpu binding rules (SDL_CreateGPUShader docs), used here:
//   SPIR-V  vertex:   set 0, binding n = storage buffer n.   fragment: set 2, binding n.
//   DXIL    vertex:   space0, t<n>.                          fragment: space2, t<n>.
//   MSL     [[buffer(n)]]: uniform buffers first, then storage buffers, in slot order.
//           [[texture(n)]] and [[sampler(n)]] are separate index spaces.
//   WGSL    the groups are the SPIR-V sets, but a sampled texture takes two bindings: the texture
//           of slot k is binding 2k, its sampler 2k + 1, and the storage buffers follow.
//
// Vertex stage (no textures, no uniform buffers): storage buffers, SDL slot k = register k.
//   0 prims, 1 transforms, 2 frame params (one element), 3 texture lookup table (16 words:
//   the texture id of each bound slot, see EMBI_DRAW_TEXS, then the batch's run table: first run
//   and count), 4 borders (the VS reads the image records of EMBI_PRIM_IMAGE_REC prims to find
//   their texture id), 5 run tables (retained scene batches, see box.slang primOf).
//   SPIR-V set 0 binding k, DXIL t<k> space0, MSL buffer(k). The three targets agree.
//
// Fragment stage: SDL puts the sampled textures first (13 of them: the EMBI_DRAW_TEXS = 12 texture
// slots and the glyph coverage atlas, one shared sampler), then the storage buffers. The layout is:
//   sampled texture k (0..11: an atlas array, a solo image or a layer, each a 2D array; 12: the
//   glyph coverage atlas, a one-layer array), with its sampler (SDL binds the same sampler object
//   to all of them):
//       SPIR-V set 2 binding k (combined image sampler), DXIL t<k> and s<k> in space2, MSL
//       texture(k) and sampler(k).
//   storage buffers, SDL slot k = storage index k, bound at SDL slot 0 on every backend:
//       0 prims      SPIR-V binding 13, DXIL t13, MSL buffer(0)
//       1 transforms SPIR-V binding 14, DXIL t14, MSL buffer(1)
//       2 clips      SPIR-V binding 15, DXIL t15, MSL buffer(2)
//       3 borders    SPIR-V binding 16, DXIL t16, MSL buffer(3)
//       4 gradients  SPIR-V binding 17, DXIL t17, MSL buffer(4)
//       5 stops      SPIR-V binding 18, DXIL t18, MSL buffer(5)
//       6 slug blobs SPIR-V binding 19, DXIL t19, MSL buffer(6) (outline prims; bound in every batch)
//       7 channel    SPIR-V binding 20, DXIL t20, MSL buffer(7) (the subpixel offset of the LCD text
//                    pass; bound in every batch, read only by LCD text prims)
//   SPIR-V and DXIL count the sampled textures (and their samplers) before the storage buffers,
//   so the buffers start at 13. Metal numbers its buffers from 0 and SDL's Metal backend copies
//   the storage buffers from array[0..num_storage-1] into buffer(0..num_storage-1)
//   (SDL_gpu_metal.m, setFragmentBuffers with range {num_uniform, num_storage}). So on Metal the
//   buffers must be numbered 0..7, and SDL slot 0 maps to buffer(0).
//
//   Slang's Metal buffer index is the D3D register number, and it ignores [[vk::binding]]
//   (checked with Slang 2026.10.2: register(t5) -> buffer(5), register(t0) -> buffer(0), with a
//   vk::binding of 1 in both cases). Slang has no target macro, so the fragment buffers are
//   declared twice, once per numbering. The unused set is dropped from the output, so its binding
//   numbers never reach the shader (the same trick box.slang uses for the textures). The
//   EMB_FS_SSBO macro declares both sets, and fsPrims() and the other accessors pick one with
//   __target_switch. The macro arguments are: the name, the SPIR-V/DXIL register and binding n
//   (13..20 in box.slang), the WGSL binding (below), and the Metal buffer index m (n - 13 in box.slang). A
//   program with no sampled textures (glyph.slang) numbers its buffers from 0 on every target.
//
//   WGSL takes its bindings from [[vk::binding]], like SPIR-V, and has no combined image samplers,
//   so it uses the declarations SPIR-V does not: the separate textures and samplers and the Metal
//   buffer set. Their vk::binding numbers are therefore the WGSL ones (box.slang: textures 0..25,
//   buffers 26..33).
//
// Every storage buffer is a ByteAddressBuffer (read with the loaders in types.slang). Raw
// views are what SDL_gpu creates for storage buffers on D3D12, and Slang maps ByteAddressBuffer
// to a plain storage buffer on SPIR-V and to a device byte pointer on Metal.
//
// Verified with Slang 2026.10.2:
//   Sampler2DArray (combined) emits OpTypeSampledImage at set 2 binding k on SPIR-V. On DXIL it
//   puts the sampler in space0, which SDL does not read, so the combined form is used on SPIR-V
//   only (box.slang, __target_switch). Separate Texture2DArray and SamplerState with explicit
//   registers give t<k> space2 and s<k> space2 on DXIL, and texture(k) and sampler(k) on Metal.
//   Metal: [[buffer(m)]] follows the register number (see above). The fragment accessors compile
//   to buffer(0..7) on -target metal (checked by reading the generated MSL).
//   -target dxil: checked with dxc -dumpbin (Resource Bindings).
//   Metal is checked by compilation only (on this Windows box). A Metal device run is still to
//   come. The macOS CI job builds the msl blobs.

#define EMB_VS_SSBO(name, n) \
    [[vk::binding(n, 0)]] ByteAddressBuffer name : register(t##n, space0)

// n: SPIR-V binding and DXIL register number (13..20 in box.slang). wg: the WGSL binding (n plus the
// number of sampled textures). m: the Metal buffer index (n less the number of sampled textures).
#define EMB_FS_SSBO(name, n, wg, m) \
    [[vk::binding(n, 2)]] ByteAddressBuffer name##_vk : register(t##n, space2); \
    [[vk::binding(wg, 2)]] ByteAddressBuffer name##_msl : register(t##m, space7); \
    ByteAddressBuffer name() \
    { \
        __target_switch \
        { \
        case metal: \
        case wgsl: \
            return name##_msl; \
        default: \
            return name##_vk; \
        } \
    }
