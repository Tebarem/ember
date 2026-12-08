// Slug coverage for outline prims (glyphs and paths), shared by the box ubershader (box.slang).
// The CPU side (src/gpu/slug.c) builds the blob for each outline: its quadratic curves in em space,
// split into horizontal and vertical bands, with each band listing the curves that reach it.
//
// Coverage: for each pixel center, one horizontal and one vertical ray is cast in em space. Each
// curve in the band that the ray passes through contributes a signed crossing, clamped to the
// pixel footprint (so a crossing half a pixel away counts half). The class code 0x2E74 says which
// of the two roots of the curve's quadratic can lie in [0, 1] for each sign pattern of its three
// control values. The two rays give two coverages. They are blended with weights that favor the
// ray whose crossings are transverse to the outline and lie within the pixel, so a vertical edge
// is measured by the horizontal ray and a horizontal edge by the vertical one. Nonzero takes the
// clamped sum, even-odd the triangle wave of the sum.
//
// Blob layout (src/gpu/slug.c): header (16 bytes), band table (8 bytes per band: start, count;
// horizontal bands first), then the curves (24 bytes each). The band word of the prim is in
// extraBits.w: bits 0..4 horizontal band count, bits 5..9 vertical, bit 10 even-odd.

// Root classes. Bit 0 of the code is the root (b - s) / a, bit 1 the root (b + s) / a, with
// b = v0 - v1, s = sqrt(b^2 - a c), and the sign pattern taken from v > 0 at the three control
// points. The lookup is indexed by shift = 2 (v0 > 0) + 4 (v1 > 0) + 8 (v2 > 0).
static const uint SLUG_ROOT_CLASS = 0x2E74u;

// The class code alone decides whether a curve crosses the ray, and in which direction: a root that rounds to just outside
// [0, 1] is clamped, not dropped. A vertex of the outline can lie exactly on the ray (a stroke's turns along a pixel row, the
// extreme point of a bowl whose neighboring control points lie on its tangent), where a curve that ends there has its root at
// t = 1 and the one that starts there at t = 0, and the winding stays right only if each counts the crossing its signs say
// it has. There the discriminant and the derivative across the ray are differences of nearly equal values, so neither may
// decide: a single crossing the class code promises is counted even when the discriminant rounds below zero, and each root
// takes the direction of its class bit (v falls through the root (b - s) / a and rises through (b + s) / a, since
// a t - b = -s and +s there), not the sign of a derivative that rounding can flip or zero.

// Signed crossing and reliability weight of one curve at parameter t, crossing in direction sgn. q holds the along-ray
// coordinates of its three control points (relative to the pixel center), dv and du give the
// derivatives across and along the ray.
float2 slugCrossing(float t, float sgn, float a, float b, float au, float bu, float3 qa, float k)
{
    const float mt = 1.0 - t;
    const float along = mt * mt * qa.x + 2.0 * t * mt * qa.y + t * t * qa.z;
    const float dv = 2.0 * (a * t - b);
    const float du = 2.0 * (au * t - bu);
    const float len = sqrt(dv * dv + du * du);
    const float transverse = (len > 0.0) ? abs(dv) / len : 0.0;
    const float x = along * k;
    return float2(sgn * clamp(0.5 + x, 0.0, 1.0), transverse * saturate(1.0 - abs(x)));
}

struct SlugRay {
    float sum;      // signed clamped crossings
    float weight;   // reliability of this ray at the pixel
};

// Casts one ray through e. horiz: along +x, with the band list of the horizontal band that holds
// e.y. Otherwise along +y, with the vertical band list. k is the device-pixel footprint along the
// ray in em units. Band lists are sorted by descending maximum along the ray, so the loop stops at
// the first curve that lies entirely behind the pixel.
SlugRay slugCastRay(ByteAddressBuffer sb, uint blob, uint entry, uint curveBase, float2 e, float k,
                    bool horiz)
{
    SlugRay r;
    r.sum = 0.0;
    r.weight = 0.0;
    const uint start = sb.Load(blob + entry);
    const uint count = sb.Load(blob + entry + 4u);
    for (uint n = 0u; n < count; n++) {
        const uint ci = sb.Load(blob + start + 4u * n);
        const uint co = blob + curveBase + 24u * ci;
        float2 q0 = float2(asfloat(sb.Load(co)), asfloat(sb.Load(co + 4u))) - e;
        float2 q1 = float2(asfloat(sb.Load(co + 8u)), asfloat(sb.Load(co + 12u))) - e;
        float2 q2 = float2(asfloat(sb.Load(co + 16u)), asfloat(sb.Load(co + 20u))) - e;
        if (!horiz) {
            q0 = q0.yx;
            q1 = q1.yx;
            q2 = q2.yx;
        }
        // From here .x runs along the ray and .y across it.
        const float maxAlong = max(q0.x, max(q1.x, q2.x));
        if (maxAlong * k < -1.0) {
            break;
        }
        const float v0 = q0.y;
        const float v1 = q1.y;
        const float v2 = q2.y;
        const uint shift = (v0 > 0.0 ? 2u : 0u) | (v1 > 0.0 ? 4u : 0u) | (v2 > 0.0 ? 8u : 0u);
        const uint code = (SLUG_ROOT_CLASS >> shift) & 3u;
        if (code == 0u) {
            continue;
        }
        const float a = v0 - 2.0 * v1 + v2;
        const float b = v0 - v1;
        const float c = v0;
        const float au = q0.x - 2.0 * q1.x + q2.x;
        const float bu = q0.x - q1.x;
        const float3 qa = float3(q0.x, q1.x, q2.x);

        if (a == 0.0) {
            // Linear in t: one root, which exists whenever the class says there is a crossing (one bit: v is monotonic).
            if (b != 0.0) {
                const float2 cr = slugCrossing(saturate(c / (2.0 * b)), (code & 1u) != 0u ? -1.0 : 1.0, a, b, au, bu, qa, k);
                r.sum += cr.x;
                r.weight += cr.y;
            }
            continue;
        }
        float disc = b * b - a * c;
        if (disc < 0.0) {
            if (code == 3u) {
                continue; // v turns back without reaching the ray: neither root is real
            }
            disc = 0.0; // v changes sign once, so the root is real: the discriminant rounded below zero
        }
        // The stable form: qq = b + sign(b) s, so the two roots are qq / a and c / qq. With qq = 0 (b = s = 0) both are
        // the double root b / a = 0.
        const float s = sqrt(disc);
        const float qq = (b >= 0.0) ? (b + s) : (b - s);
        const float ra = (qq != 0.0) ? qq / a : 0.0;
        const float rb = (qq != 0.0) ? c / qq : 0.0;
        const float r1 = (b >= 0.0) ? rb : ra; // (b - s) / a, class bit 0: v falls through it
        const float r2 = (b >= 0.0) ? ra : rb; // (b + s) / a, class bit 1: v rises through it
        if ((code & 1u) != 0u) {
            const float2 cr = slugCrossing(saturate(r1), -1.0, a, b, au, bu, qa, k);
            r.sum += cr.x;
            r.weight += cr.y;
        }
        if ((code & 2u) != 0u) {
            const float2 cr = slugCrossing(saturate(r2), 1.0, a, b, au, bu, qa, k);
            r.sum += cr.x;
            r.weight += cr.y;
        }
    }
    return r;
}

// Coverage from a signed crossing sum: clamped for nonzero, the triangle wave for even-odd.
float slugCover(float s, bool evenOdd)
{
    float m = abs(s);
    if (evenOdd) {
        m = m - 2.0 * floor(m * 0.5);
        return 1.0 - abs(m - 1.0);
    }
    return min(m, 1.0);
}

// Slug coverage of the outline whose blob is at byte offset blob of sb, at em point em, with foot the device px per em
// unit along em x and y. bands is the band word (bits 0..4 horizontal band count, 5..9 vertical, bit 10 even-odd) and
// box the blob's em box (x0, y0, x1, y1). Returns the coverage in [0, 1]. widthScale narrows the horizontal footprint of
// the pixel to 1 / widthScale px (the three LCD subpixels use 3). rays is the number of rays per axis: each horizontal ray
// is exact along itself but a point sample across, so rays horizontal rays at y offsets ((i + 0.5) / rays - 0.5) px (and
// as many vertical rays at the same x offsets) sample the pixel's extent across as well. Each ray picks its own band. The
// coverages and the weights are averaged per axis and the two axes mixed by weight; one ray is the pixel center alone.
// The box ubershader (box.slang) and the glyph coverage cache (glyph.slang) both call it, so a cached glyph holds the
// coverage the ubershader would compute.
float outlineCoverageBlobN(ByteAddressBuffer sb, uint blob, uint bands, float4 box, float2 em, float2 foot,
                           float widthScale, uint rays)
{
    const uint nh = bands & 31u;
    const uint nv = (bands >> 5) & 31u;
    const bool evenOdd = ((bands >> 10) & 1u) != 0u;
    const uint curveBase = 16u + 8u * (nh + nv);

    const float2 bmin = box.xy;
    const float2 ext = max(box.zw - box.xy, float2(1e-9, 1e-9));
    const float invRays = 1.0 / float(rays);
    float ch = 0.0;
    float cv = 0.0;
    float hw = 0.0;
    float vw = 0.0;
    for (uint i = 0u; i < rays; i++) {
        const float off = (float(i) + 0.5) * invRays - 0.5;
        const float2 eh = float2(em.x, em.y + off / foot.y);
        const float2 ev = float2(em.x + off / foot.x, em.y);
        const uint jh = (uint)clamp(floor((eh.y - bmin.y) / ext.y * float(nh)), 0.0, float(nh - 1u));
        const uint jv = (uint)clamp(floor((ev.x - bmin.x) / ext.x * float(nv)), 0.0, float(nv - 1u));
        const SlugRay h = slugCastRay(sb, blob, 16u + 8u * jh, curveBase, eh, foot.x * widthScale, true);
        const SlugRay v = slugCastRay(sb, blob, 16u + 8u * (nh + jv), curveBase, ev, foot.y, false);
        ch += slugCover(h.sum, evenOdd);
        cv += slugCover(v.sum, evenOdd);
        hw += h.weight;
        vw += v.weight;
    }
    ch *= invRays;
    cv *= invRays;
    hw *= invRays;
    vw *= invRays;
    const float wsum = hw + vw;
    return clamp((wsum > 1e-4) ? (hw * ch + vw * cv) / wsum : 0.5 * (ch + cv), 0.0, 1.0);
}

float outlineCoverageBlob(ByteAddressBuffer sb, uint blob, uint bands, float4 box, float2 em, float2 foot,
                          float widthScale)
{
    return outlineCoverageBlobN(sb, blob, bands, box, em, foot, widthScale, 1u);
}
