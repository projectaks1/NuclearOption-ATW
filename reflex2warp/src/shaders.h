#pragma once
// HLSL for the add-on's own small passes, compiled at start-up with d3dcompiler_47.dll (shader model 5.1,
// root signatures declared in the shaders).

namespace r2w::shaders {

#define R2W_CS_RS                                                                                          \
    "#define RS \"RootConstants(num32BitConstants=32, b0), DescriptorTable(SRV(t0, numDescriptors=4)), " \
    "DescriptorTable(UAV(u0, numDescriptors=4))\"\n"

#define R2W_CS_RS_5SRV                                                                                     \
    "#define RS \"RootConstants(num32BitConstants=32, b0), DescriptorTable(SRV(t0, numDescriptors=5)), " \
    "DescriptorTable(UAV(u0, numDescriptors=5))\"\n"

// Calibrate the layer while the input backbuffer and HUD-less scene still
// refer to the same pose. A later interpolated picture cannot be that pair.
constexpr const char* kFgHud = R2W_CS_RS R"hlsl(
cbuffer Params : register(b0) { uint2 size; uint separate_alpha; uint paired; };
Texture2D<float4> scene : register(t0);
Texture2D<float4> ui : register(t1);
Texture2D<float4> finished : register(t2);
RWTexture2D<float4> background : register(u0);
RWTexture2D<float4> layer_out : register(u1);
[RootSignature(RS)]
[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= size)) return;
    const int3 p = int3(id.xy, 0);
    const float4 h = scene.Load(p);
    const float4 tag = ui.Load(p);
    background[id.xy] = h;
    const float a = saturate(separate_alpha ? tag.r : tag.a);
    float3 ink = 0;
    [branch] if (paired && a > 0 && a < 1) {
        // A UI texture can have valid coverage but RGB from a different
        // colour space or processing stage. Measure the contribution in the
        // backbuffer's encoding. Never subtract the tag's RGB from a picture.
        const float3 m = finished.Load(p).rgb;
        ink = clamp(m - (1 - a) * h.rgb, 0, a);
    }
    layer_out[id.xy] = float4(ink, a);
}
)hlsl";

// The game's depth (any depth format DLSS accepts) -> R32_FLOAT, recorded right after DLSS. Copies the
// DLSS depth subrect (base, size) to the top-left corner of the copy.
constexpr const char* kDepthCopy = R2W_CS_RS R"hlsl(
cbuffer Params : register(b0) {
    uint2 size; uint2 base;
    uint2 mv_size; uint2 mv_base;
    float2 mv_scale;
};
Texture2D<float> src : register(t0);
Texture2D<float2> motion : register(t1);
RWTexture2D<float> dst : register(u0);
RWByteAddressBuffer samples : register(u1);
[RootSignature(RS)]
[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= size.x || id.y >= size.y) return;
    dst[id.xy] = src.Load(int3(id.xy + base, 0));
    // Consume the borrowed DLSS vectors on this list while the game still owns
    // the inputs. Only a sparse grid of current-to-previous UVs leaves this pass.
    [branch] if (mv_size.x && id.x < 16 && id.y < 10) {
        float2 uv = (id.xy + 0.5) / float2(16, 10);
        float2 delta = motion.Load(int3(mv_base + uint2(uv * mv_size), 0)) * mv_scale;
        float depth = src.Load(int3(base + uint2(uv * size), 0));
        samples.Store3(12 * (id.y * 16 + id.x), asuint(float3(delta, depth)));
    }
}
)hlsl";

// The game's depth (Streamline tag or DLSS copy, any resolution) -> the warp's depth texture: the depth
// the warp's own projection (near_o, far_o, standard Z) gives each pixel's view distance. The game's
// depth value d is at distance w = |lin_b / (d - lin_a)|. Nearest sample of the source area
// (base, extent) for every output pixel.
constexpr const char* kDepthConvert = R2W_CS_RS R"hlsl(
cbuffer Params : register(b0) { uint2 size; uint2 base; uint2 extent; float lin_a; float lin_b; float near_o; float far_o; uint probe; uint shoulders; float near_limit_d; uint3 pad; };
Texture2D<float> src : register(t0);
RWTexture2D<float> dst : register(u0);
RWByteAddressBuffer stats : register(u1);
[RootSignature(RS)]
[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= size.x || id.y >= size.y) return;
    const float2 uv = (float2(id.xy) + 0.5) / float2(size);
    const int2 p = int2(base) + min(int2(uv * float2(extent)), int2(extent) - 1);
    const float d = src.Load(int3(p, 0));
    float w = abs(lin_b / (d - lin_a));
    w = (w < far_o) ? max(w, near_o) : far_o;  // the far plane, infinity and NaN: far
    const float conv = far_o / (far_o - near_o) * (1.0 - near_o / w);
    dst[id.xy] = (near_limit_d > 0.0 && conv < near_limit_d) ? 1.0 : conv;
    // Concentrate samples around the centre where a narrow subject can pass between columns.
    // The first word belongs to HUD coverage.
    // Without a camera transform an over-the-shoulder character can fall
    // entirely between the central probes. Cover both sides at 2.5% intervals.
    uint columns = shoulders ? 25 : 13;
    [branch] if (probe && id.x < columns && id.y < 9) {
        const float xs[13] = {0.085, 0.18, 0.34, 0.41, 0.455, 0.478, 0.50, 0.522, 0.545, 0.59, 0.66, 0.82, 0.915};
        float x = xs[min(id.x,12u)];
        if (shoulders) {
            float t = abs(float(id.x) - 12);
            x = t >= 12 ? 0.085 : t >= 11 ? 0.18 : 0.5 - t * 0.025;
            if (id.x > 12) x = 1 - x;
        }
        float2 at = float2(x, 0.44 + 0.04 * id.y);
        int2 k = int2(base) + min(int2(at * extent), int2(extent) - 1);
        float z = abs(lin_b / (src.Load(int3(k, 0)) - lin_a));
        stats.Store(4 * (1 + id.y * columns + id.x), asuint(z > near_o && z < far_o ? z : far_o));
    }
}
)hlsl";

// v0.10.0: Clears half-res R32_UINT target-space depth seed buffer to 0x3F800000u (1.0f = sky).
constexpr const char* kClearSeedDepth = R2W_CS_RS R"hlsl(
cbuffer Params : register(b0) { uint2 size; uint value; uint pad; };
RWTexture2D<uint> dst : register(u0);
[RootSignature(RS)]
[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= size.x || id.y >= size.y) return;
    dst[id.xy] = value;
}
)hlsl";

// Fills a texture with one value (the warp's depth when the game's cannot be used: the far plane).
constexpr const char* kFill = R2W_CS_RS R"hlsl(
cbuffer Params : register(b0) { uint2 size; float value; uint unused; };
RWTexture2D<float> dst : register(u0);
[RootSignature(RS)]
[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= size.x || id.y >= size.y) return;
    dst[id.xy] = value;
}
)hlsl";

// HUD coverage. Keep the binary area test for menus even when the UI is translucent.
constexpr const char* kCoverage = R2W_CS_RS R"hlsl(
// 0: regular UI, 1: FG difference, 2/3: tagged colour/alpha or alpha, 4: paired SDR, 5: DLSS-G layer.
cbuffer Params : register(b0) { uint2 size; float threshold; uint radius; uint mode; uint3 unused; };
Texture2D<float4> frame : register(t0);
Texture2D<float4> hudless : register(t1);
Texture2D<float4> tagged_ui : register(t2);
RWTexture2D<float4> ui : register(u0);
RWByteAddressBuffer stats : register(u1);
RWTexture2D<float4> coverage : register(u2);
groupshared uint g_count;
groupshared uint g_any_diff;
groupshared uint g_diff[18][18];
// Given only before/after colours, alpha is ambiguous. Recover the smallest
// opacity that keeps the foreground in gamut. For dark shadows and white
// glyphs fit a common attenuation to avoid dividing by a nearly black channel.
float4 paired_ui(float3 c, float3 h)
{
    float3 d = c - h;
    float3 lower = max(-d / max(h, 1e-5), d / max(1 - h, 1e-5));
    float alpha = saturate(max(lower.x, max(lower.y, lower.z)));
    float dark = saturate(-dot(d, h) / max(dot(h, h), 1e-6));
    float light = saturate(dot(d, 1 - h) / max(dot(1 - h, 1 - h), 1e-6));
    if (dark > 0 && all(abs(d + h * dark) < 0.005)) alpha = dark;
    else if (light > 0 && all(abs(d - (1 - h) * light) < 0.005)) alpha = light;
    // A neighbouring letter may admit a weak antialiased edge, but it
    // cannot turn equal scene pixels into opaque copies of the old picture.
    return float4(clamp(d + h * alpha, 0, alpha), alpha);
}
[RootSignature(RS)]
[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID, uint3 gid : SV_GroupID, uint3 gt : SV_GroupThreadID, uint gi : SV_GroupIndex)
{
    if (gi == 0) { g_count = 0; g_any_diff = 0; }
    GroupMemoryBarrierWithGroupSync();
    const bool in_bounds = all(id.xy < size);
    const int2 hi = int2(size) - 1;
    [branch] if (mode == 5)
    {
        if (in_bounds)
        {
            // No binary threshold or neighbourhood expansion on native coverage.
            // Keep the area count separate for the existing menu detector.
            float4 v = tagged_ui.Load(int3(id.xy, 0));
            coverage[id.xy] = v;
            if (v.a > 0.01) InterlockedAdd(g_count, 1);
        }
    }
    else if ((mode == 0 || mode == 4) && radius <= 1)
    {
        // Fast groupshared tile path: cooperative 18x18 load (324 texels / 256 threads vs 9 loads/thread).
        // Pure empty tiles (~85% of screen) exit with zero dilation reads or paired_ui math.
        const int2 tile_base = int2(gid.xy) * 16 - 1;
        [unroll] for (uint idx = gi; idx < 324; idx += 256)
        {
            const uint sy = idx / 18;
            const uint sx = idx - sy * 18;
            const int2 p = clamp(tile_base + int2(sx, sy), int2(0, 0), hi);
            const float3 c = frame.Load(int3(p, 0)).rgb;
            const float3 h = hudless.Load(int3(p, 0)).rgb;
            const float3 d = abs(c - h);
            const float scale = max(1.0, max(h.r, max(h.g, h.b)));
            const uint hit = (max(d.r, max(d.g, d.b)) > threshold * scale) ? 1u : 0u;
            g_diff[sy][sx] = hit;
            if (hit != 0) g_any_diff = 1;
        }
        GroupMemoryBarrierWithGroupSync();
        if (in_bounds)
        {
            if (g_any_diff == 0)
            {
                ui[id.xy] = float4(0.0, 0.0, 0.0, 0.0);
            }
            else
            {
                uint hit = g_diff[gt.y + 1][gt.x + 1];
                if (radius == 1 && hit == 0)
                {
                    hit = g_diff[gt.y][gt.x] | g_diff[gt.y][gt.x + 1] | g_diff[gt.y][gt.x + 2] |
                          g_diff[gt.y + 1][gt.x] | g_diff[gt.y + 1][gt.x + 2] |
                          g_diff[gt.y + 2][gt.x] | g_diff[gt.y + 2][gt.x + 1] | g_diff[gt.y + 2][gt.x + 2];
                }
                if (hit != 0)
                {
                    const float3 c0 = frame.Load(int3(id.xy, 0)).rgb;
                    ui[id.xy] = (mode == 0) ? float4(c0, 1.0) : paired_ui(c0, hudless.Load(int3(id.xy, 0)).rgb);
                    InterlockedAdd(g_count, 1);
                }
                else
                {
                    ui[id.xy] = float4(0.0, 0.0, 0.0, 0.0);
                }
            }
        }
    }
    else if (in_bounds)
    {
        const int r = (int)radius;
        float a = 0;
        [loop] for (int y = -r; y <= r; ++y)
        {
            [loop] for (int x = -r; x <= r; ++x)
            {
                const int2 p = clamp(int2(id.xy) + int2(x, y), int2(0, 0), hi);
                [branch] if (mode == 2 || mode == 3) {
                    const float4 sample_ui = tagged_ui.Load(int3(p, 0));
                    if ((mode == 3 ? sample_ui.r : sample_ui.a) > 0.01) a = 1;
                } else {
                    const float3 c = frame.Load(int3(p, 0)).rgb;
                    const float3 h = hudless.Load(int3(p, 0)).rgb;
                    const float3 d = abs(c - h);
                    const float scale = max(1.0, max(h.r, max(h.g, h.b)));  // relative above 1 (scRGB HDR)
                    if (max(d.r, max(d.g, d.b)) > threshold * scale) a = 1;
                }
            }
        }
        if (mode == 0)
            ui[id.xy] = float4(frame.Load(int3(id.xy, 0)).rgb * a, a);
        else if (mode == 4)
            ui[id.xy] = a > 0 ? paired_ui(frame.Load(int3(id.xy, 0)).rgb, hudless.Load(int3(id.xy, 0)).rgb) : 0;
        else
            coverage[id.xy] = a;
        if (a > 0) InterlockedAdd(g_count, 1);
    }
    GroupMemoryBarrierWithGroupSync();
    if (gi == 0 && g_count) stats.InterlockedAdd(0, g_count);
}
)hlsl";

// First-person weapon mask from the game's depth: red = 1 where nearer than the threshold.
constexpr const char* kMask = R2W_CS_RS R"hlsl(
cbuffer Params : register(b0) { uint2 size; uint2 base; uint2 extent; float threshold; uint inverted; };
Texture2D<float> depth : register(t0);
RWTexture2D<float> mask : register(u0);
[RootSignature(RS)]
[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= size.x || id.y >= size.y) return;
    const float2 uv = (float2(id.xy) + 0.5) / float2(size);
    const int2 p = int2(base) + min(int2(uv * float2(extent)), int2(extent) - 1);
    const float d = depth.Load(int3(p, 0));
    const bool nearer = inverted ? (d > threshold) : (d < threshold);
    mask[id.xy] = nearer ? 1.0 : 0.0;
}
)hlsl";

// First-person cameras: what is nearer than `limit` (game units) stays where it is (the hands, the weapon), from the
// warp's own depth (its projection: near_o, far_o, standard Z). (After chasmlol's reflex2-framewarp-reshade, MIT.)
constexpr const char* kNearMask = R2W_CS_RS R"hlsl(
cbuffer Params : register(b0) { uint2 size; float near_o; float far_o; float limit; uint3 unused; };
Texture2D<float> depth : register(t0);
RWTexture2D<float> mask : register(u0);
[RootSignature(RS)]
[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= size.x || id.y >= size.y) return;
    const float d = depth.Load(int3(id.xy, 0));
    const float k = 1.0 - d * (far_o - near_o) / far_o;
    const float w = k > 1e-6 ? near_o / k : far_o;
    mask[id.xy] = w < limit ? 1.0 : 0.0;
}
)hlsl";

// V7: Pixel-exact cockpit interior mask from cockpitCamRender's reversed-Z R32_FLOAT depth copy,
// dilated by `radius` pixels so dark canopy-frame edges never bleed into the warped sky.
constexpr const char* kCockpitMask = R2W_CS_RS R"hlsl(
cbuffer Params : register(b0) { uint2 size; float threshold; int radius; uint2 cp_size; uint2 unused; };
Texture2D<float> cockpitDepth : register(t0);
RWTexture2D<float> mask : register(u0);
[RootSignature(RS)]
[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= size.x || id.y >= size.y) return;
    const int2 p = int2(id.xy);
    const int2 hi = int2(size) - 1;
    const uint2 csz = (cp_size.x > 0 && cp_size.y > 0) ? cp_size : size;
    const float2 cscale = float2(csz) / float2(size);
    const int2 chi = int2(csz) - 1;
    float hit = 0.0;
    [loop] for (int dy = -radius; dy <= radius; ++dy) {
        [loop] for (int dx = -radius; dx <= radius; ++dx) {
            const int2 q = clamp(p + int2(dx, dy), int2(0, 0), hi);
            const int2 cq = clamp(int2((float2(q) + 0.5) * cscale), int2(0, 0), chi);
            const float d = cockpitDepth.Load(int3(cq, 0));
            if (d > threshold) { hit = 1.0; break; }
        }
        if (hit > 0.5) break;
    }
    mask[id.xy] = hit;
}
)hlsl";

// V8.4: 1-workgroup orientation, exposure & 16x16 spatial canopy glass tint fit between unoccluded outside world
// (native 2560x1600 UberPost-graded sRGB when world_is_sdr=1, or fallback raw HDR when world_is_sdr=0)
// and vanilla postProcessingRenderer PreHud sRGB across unoccluded open-window pixels (cockpitDepth <= 1e-5).
// Writes a 16x16 spatial tint grid to exposureOut[tx, ty] = float4(gain_rgb, orient), diffused from open-window
// cells into canopy-bar/dashboard cells so each cockpit bar inherits the exact local canopy glass tint right next to it!
constexpr const char* kExposureFit = R2W_CS_RS R"hlsl(
cbuffer Params : register(b0) { uint2 size; uint world_is_sdr; uint pad; uint2 cp_size; uint2 pad2; };
Texture2D<float4> preHud : register(t0);
Texture2D<float4> worldHdr : register(t1);
Texture2D<float> cockpitDepth : register(t2);
RWTexture2D<float4> exposureOut : register(u3);
groupshared float4 g_sumA[256];
groupshared float4 g_sumB[256];
groupshared float4 g_tintA[256];
groupshared float4 g_tintB[256];
groupshared float2 g_err[256];
float3 srgb_to_lin_e(float3 c) { return c <= 0.04045 ? c / 12.92 : pow((abs(c) + 0.055) / 1.055, 2.4); }
float3 invert_aces(float3 y)
{
    y = clamp(y, 0.0, 0.985);
    float3 a = max(2.51 - 2.43 * y, 1e-4);
    float3 b = 0.03 - 0.59 * y;
    float3 c = -0.14 * y;
    return max((-b + sqrt(max(b * b - 4.0 * a * c, 0.0))) / (2.0 * a), 0.0);
}
bool is_clear_px(int2 q, int2 hi)
{
    const uint2 csz = (cp_size.x > 0 && cp_size.y > 0) ? cp_size : size;
    const float2 cscale = float2(csz) / float2(size);
    const int2 chi = int2(csz) - 1;
    const int2 c0 = clamp(int2((float2(q) + 0.5) * cscale), int2(0, 0), chi);
    const int2 cL = clamp(int2((float2(clamp(q + int2(-3, 0), int2(0, 0), hi)) + 0.5) * cscale), int2(0, 0), chi);
    const int2 cR = clamp(int2((float2(clamp(q + int2( 3, 0), int2(0, 0), hi)) + 0.5) * cscale), int2(0, 0), chi);
    const int2 cU = clamp(int2((float2(clamp(q + int2( 0,-3), int2(0, 0), hi)) + 0.5) * cscale), int2(0, 0), chi);
    const int2 cD = clamp(int2((float2(clamp(q + int2( 0, 3), int2(0, 0), hi)) + 0.5) * cscale), int2(0, 0), chi);
    return cockpitDepth.Load(int3(c0, 0)) <= 1e-5 &&
           cockpitDepth.Load(int3(cL, 0)) <= 1e-5 &&
           cockpitDepth.Load(int3(cR, 0)) <= 1e-5 &&
           cockpitDepth.Load(int3(cU, 0)) <= 1e-5 &&
           cockpitDepth.Load(int3(cD, 0)) <= 1e-5;
}
[RootSignature(RS)]
[numthreads(16, 16, 1)]
void main(uint3 tid : SV_GroupThreadID, uint gi : SV_GroupIndex)
{
    int2 hi = int2(size) - 1;
    int2 p = clamp(int2((float2(tid.xy) + 0.5) / 16.0 * float2(size)), int2(0, 0), hi);
    int2 pf = int2(p.x, int(size.y) - 1 - p.y);
    bool clear = is_clear_px(p, hi);
    float4 accA = 0, accB = 0;
    float3 hdrA = 0, hdrB = 0;
    float3 sdr = 0;
    bool validA = false, validB = false;
    if (clear) {
        sdr = preHud.Load(int3(p, 0)).rgb;
        if (world_is_sdr != 0) {
            hdrA = worldHdr.Load(int3(p, 0)).rgb;
            hdrB = worldHdr.Load(int3(pf, 0)).rgb;
            accA = float4(1.0, 1.0, 1.0, 1.0);
            accB = float4(1.0, 1.0, 1.0, 1.0);
            validA = validB = true;
        } else {
            float ls = dot(sdr, float3(0.2126, 0.7152, 0.0722));
            if (ls > 0.03 && ls < 0.94) {
                float3 x_aces = invert_aces(srgb_to_lin_e(sdr));
                float lx = dot(x_aces, float3(0.2126, 0.7152, 0.0722));
                hdrA = max(worldHdr.Load(int3(p, 0)).rgb, 0.0);
                hdrB = max(worldHdr.Load(int3(pf, 0)).rgb, 0.0);
                float lhA = dot(hdrA, float3(0.2126, 0.7152, 0.0722));
                float lhB = dot(hdrB, float3(0.2126, 0.7152, 0.0722));
                if (lhA > 0.005 && lhA < 40.0) {
                    float rA = clamp(lx / lhA, 0.1, 6.0);
                    accA = float4(rA, rA, rA, 1.0);
                    validA = true;
                }
                if (lhB > 0.005 && lhB < 40.0) {
                    float rB = clamp(lx / lhB, 0.1, 6.0);
                    accB = float4(rB, rB, rB, 1.0);
                    validB = true;
                }
            }
        }
    }
    g_sumA[gi] = accA;
    g_sumB[gi] = accB;
    GroupMemoryBarrierWithGroupSync();
    for (uint s = 128; s > 0; s >>= 1) {
        if (gi < s) {
            g_sumA[gi] += g_sumA[gi + s];
            g_sumB[gi] += g_sumB[gi + s];
        }
        GroupMemoryBarrierWithGroupSync();
    }
    float3 meanA = g_sumA[0].w >= 1.0 ? (g_sumA[0].rgb / g_sumA[0].w) : float3(1, 1, 1);
    float3 meanB = g_sumB[0].w >= 1.0 ? (g_sumB[0].rgb / g_sumB[0].w) : float3(1, 1, 1);
    float cntA = g_sumA[0].w;
    float cntB = g_sumB[0].w;
    float eA = 0.0, eB = 0.0;
    if (world_is_sdr != 0) {
        if (validA) eA = dot(abs(hdrA - sdr), float3(0.3333, 0.3333, 0.3333));
        if (validB) eB = dot(abs(hdrB - sdr), float3(0.3333, 0.3333, 0.3333));
    } else {
        float3 target = validA || validB ? srgb_to_lin_e(sdr) : float3(0, 0, 0);
        if (validA) {
            float3 h = hdrA * meanA;
            float3 pred = saturate((h * (2.51 * h + 0.03)) / (h * (2.43 * h + 0.59) + 0.14));
            eA = dot(abs(pred - target), float3(0.3333, 0.3333, 0.3333));
        }
        if (validB) {
            float3 h = hdrB * meanB;
            float3 pred = saturate((h * (2.51 * h + 0.03)) / (h * (2.43 * h + 0.59) + 0.14));
            eB = dot(abs(pred - target), float3(0.3333, 0.3333, 0.3333));
        }
    }
    g_err[gi] = float2(eA, eB);
    GroupMemoryBarrierWithGroupSync();
    for (uint s2 = 128; s2 > 0; s2 >>= 1) {
        if (gi < s2) g_err[gi] += g_err[gi + s2];
        GroupMemoryBarrierWithGroupSync();
    }
    float maeA = cntA >= 1.0 ? (g_err[0].x / cntA) : 9.0;
    float maeB = cntB >= 1.0 ? (g_err[0].y / cntB) : 9.0;

    if (world_is_sdr != 0) {
        // V8.4: Per-cell 3x3 sub-sampled spatial canopy tint ratio (preHud / worldHdr) + diffusion into cockpit cells.
        // Per-channel validity (no bright-sky all(<0.94) rejection!) so daytime sky & strong canopy tints fit accurately.
        float orient = (maeA <= maeB) ? 1.0 : -1.0;
        float3 cell_w = 0.0;
        float3 cell_s = 0.0;
        float cell_n = 0.0;
        [unroll] for (int sy = 0; sy < 3; ++sy) {
            [unroll] for (int sx = 0; sx < 3; ++sx) {
                float2 uv = (float2(tid.xy) + (float2(sx, sy) + 0.5) / 3.0) / 16.0;
                int2 q = clamp(int2(uv * float2(size)), int2(0, 0), hi);
                if (is_clear_px(q, hi)) {
                    int2 qw = orient < 0.0 ? int2(q.x, int(size.y) - 1 - q.y) : q;
                    float3 sv = preHud.Load(int3(q, 0)).rgb;
                    float3 wv = worldHdr.Load(int3(qw, 0)).rgb;
                    float3 diff = abs(sv - wv);
                    // Accept any non-black, non-clipped channel within 0.45 delta (excludes extreme sun bloom spikes)
                    float3 ok = step(0.015, wv) * step(wv, 0.995) * step(0.005, sv) * step(sv, 0.995) * step(diff, 0.45);
                    if (ok.r + ok.g + ok.b >= 2.5) {
                        cell_w += wv * ok;
                        cell_s += sv * ok;
                        cell_n += 1.0;
                    }
                }
            }
        }
        GroupMemoryBarrierWithGroupSync();
        g_sumA[gi] = float4(cell_w, cell_n);
        g_sumB[gi] = float4(cell_s, 0.0);
        GroupMemoryBarrierWithGroupSync();
        for (uint s3 = 128; s3 > 0; s3 >>= 1) {
            if (gi < s3) {
                g_sumA[gi] += g_sumA[gi + s3];
                g_sumB[gi] += g_sumB[gi + s3];
            }
            GroupMemoryBarrierWithGroupSync();
        }
        float3 global_gain = float3(1.0, 1.0, 1.0);
        if (g_sumA[0].w >= 1.0) {
            float3 gw = g_sumA[0].rgb;
            float3 gs = g_sumB[0].rgb;
            global_gain = float3(
                gw.r > 0.05 ? clamp(gs.r / gw.r, 0.35, 1.35) : 1.0,
                gw.g > 0.05 ? clamp(gs.g / gw.g, 0.35, 1.35) : 1.0,
                gw.b > 0.05 ? clamp(gs.b / gw.b, 0.35, 1.35) : 1.0
            );
        }
        float3 local_gain = float3(
            cell_w.r > 0.04 ? clamp(cell_s.r / cell_w.r, 0.35, 1.35) : global_gain.r,
            cell_w.g > 0.04 ? clamp(cell_s.g / cell_w.g, 0.35, 1.35) : global_gain.g,
            cell_w.b > 0.04 ? clamp(cell_s.b / cell_w.b, 0.35, 1.35) : global_gain.b
        );
        float has_local = (cell_n >= 1.0) ? 1.0 : 0.0;
        g_tintA[gi] = has_local > 0.5 ? float4(local_gain, 1.0) : float4(0.0, 0.0, 0.0, 0.0);
        GroupMemoryBarrierWithGroupSync();

        // Diffuse valid open-window tint into adjacent canopy-bar / dashboard cells (6 hops = 6 cells = 37% of screen)
        int tx = int(tid.x), ty = int(tid.y);
        [unroll] for (int iter = 0; iter < 6; ++iter) {
            float4 cur = g_tintA[gi];
            if (cur.w < 0.5) {
                float3 acc = 0.0;
                float wsum = 0.0;
                if (tx > 0)  { float4 n4 = g_tintA[ty * 16 + (tx - 1)]; if (n4.w > 0.5) { acc += n4.rgb; wsum += 1.0; } }
                if (tx < 15) { float4 n4 = g_tintA[ty * 16 + (tx + 1)]; if (n4.w > 0.5) { acc += n4.rgb; wsum += 1.0; } }
                if (ty > 0)  { float4 n4 = g_tintA[(ty - 1) * 16 + tx]; if (n4.w > 0.5) { acc += n4.rgb; wsum += 1.0; } }
                if (ty < 15) { float4 n4 = g_tintA[(ty + 1) * 16 + tx]; if (n4.w > 0.5) { acc += n4.rgb; wsum += 1.0; } }
                if (wsum > 0.5) cur = float4(acc / wsum, 1.0);
            }
            g_tintB[gi] = cur;
            GroupMemoryBarrierWithGroupSync();
            g_tintA[gi] = g_tintB[gi];
            GroupMemoryBarrierWithGroupSync();
        }
        // Final fallback + gentle 3x3 spatial smoothing to prevent any coarse-cell stepping
        float3 filled = g_tintA[gi].w > 0.5 ? g_tintA[gi].rgb : global_gain;
        g_tintB[gi] = float4(filled, 1.0);
        GroupMemoryBarrierWithGroupSync();
        float3 smooth_g = g_tintB[gi].rgb * 4.0;
        float sw = 4.0;
        if (tx > 0)  { smooth_g += g_tintB[ty * 16 + (tx - 1)].rgb; sw += 1.0; }
        if (tx < 15) { smooth_g += g_tintB[ty * 16 + (tx + 1)].rgb; sw += 1.0; }
        if (ty > 0)  { smooth_g += g_tintB[(ty - 1) * 16 + tx].rgb; sw += 1.0; }
        if (ty < 15) { smooth_g += g_tintB[(ty + 1) * 16 + tx].rgb; sw += 1.0; }
        exposureOut[tid.xy] = float4(smooth_g / sw, orient);
    } else {
        float4 out4;
        if (maeA <= maeB && cntA >= 1.0) {
            out4 = float4(meanA, maeA < 0.35 ? 1.0 : 0.25);
        } else if (maeB < maeA && cntB >= 1.0) {
            out4 = float4(meanB, maeB < 0.35 ? -1.0 : -0.25);
        } else {
            out4 = float4(1.0, 1.0, 1.0, 0.0);
        }
        exposureOut[tid.xy] = out4;
    }
}
)hlsl";

// V8.2: Splits Nuclear Option's URP captures into 3 clean layers on the GPU:
//   u0 (Layer 1): 100% unoccluded outside world (exact vanilla PreHud outside the cockpit/airframe;
//                 exact native 2560x1600 UberPost-graded DLSS world behind canopy bars, dash & wings
//                 when world_is_sdr=1 — 0% discolouration, 0% white rim!)
//   u1 (Layer 2): Native 2560x1600 4x-MSAA anti-aliased Premultiplied Cockpit + Own Airframe (wings) RGBA
//                 OVER-composited with Aircraft-Locked Nose HUD (paired diff of postAircraftHud vs postWorldHud),
//                 so both cockpit/wings AND nose HUD move in lockstep via 3-DoF head-only to_drawn_head!
//   u2 (Layer 3): Premultiplied World-Locked Markers + Flight Path RGBA (paired diff of postWorldHud vs preHud,
//                 warped by 3-DoF world rotation to_drawn_hud)
constexpr const char* kSplitLayers = R2W_CS_RS_5SRV R"hlsl(
cbuffer Params : register(b0) { uint2 size; float hud_threshold; float depth_threshold; uint world_is_sdr; uint2 cp_size; float cp_near; float cp_far; uint3 pad2; };
Texture2D<float4> preHud : register(t0);
Texture2D<float4> worldHdr : register(t1);
Texture2D<float> cockpitDepth : register(t2);
Texture2D<float4> postWorldHud : register(t3);
Texture2D<float4> postAircraftHud : register(t4);
RWTexture2D<float4> worldOut : register(u0);
RWTexture2D<float4> cockpitOut : register(u1);
RWTexture2D<float4> worldHudOut : register(u2);
RWTexture2D<float4> exposureIn : register(u3);
RWTexture2D<float> cockpitDistOut : register(u4);
groupshared uint g_cp[22][22];
groupshared uint g_any_cp;
groupshared uint g_all_cp;
float3 lin_to_srgb_e(float3 c)
{
    c = saturate(c);
    return c <= 0.0031308 ? c * 12.92 : 1.055 * pow(c, 1.0 / 2.4) - 0.055;
}
float4 paired_whud(float3 c, float3 h)
{
    float3 d = c - h;
    float3 lower = max(-d / max(h, 1e-5), d / max(1.0 - h, 1e-5));
    float alpha = saturate(max(lower.x, max(lower.y, lower.z)));
    float dark = saturate(-dot(d, h) / max(dot(h, h), 1e-6));
    float light = saturate(dot(d, 1.0 - h) / max(dot(1.0 - h, 1.0 - h), 1e-6));
    if (dark > 0 && all(abs(d + h * dark) < 0.005)) alpha = dark;
    else if (light > 0 && all(abs(d - (1.0 - h) * light) < 0.005)) alpha = light;
    return float4(clamp(d + h * alpha, 0.0, alpha), alpha);
}
float4 sample_tint_grid(int2 q)
{
    float2 g = clamp((float2(q) + 0.5) / float2(size) * 16.0 - 0.5, 0.0, 15.0);
    int2 g0 = int2(floor(g));
    int2 g1 = min(g0 + 1, int2(15, 15));
    float2 f = g - float2(g0);
    float4 t00 = exposureIn[uint2(g0.x, g0.y)];
    float4 t10 = exposureIn[uint2(g1.x, g0.y)];
    float4 t01 = exposureIn[uint2(g0.x, g1.y)];
    float4 t11 = exposureIn[uint2(g1.x, g1.y)];
    return lerp(lerp(t00, t10, f.x), lerp(t01, t11, f.x), f.y);
}
float3 sample_world_rgb(int2 q, float4 exp4)
{
    int3 hq = exp4.a < 0.0 ? int3(q.x, int(size.y) - 1 - q.y, 0) : int3(q, 0);
    if (world_is_sdr != 0)
        return saturate(worldHdr.Load(hq).rgb * exp4.rgb);
    float3 raw = max(worldHdr.Load(hq).rgb, 0.0);
    float3 lin = 0.0;
    if (abs(exp4.a) > 0.5) {
        float3 h = raw * exp4.rgb;
        lin = saturate((h * (2.51 * h + 0.03)) / (h * (2.43 * h + 0.59) + 0.14));
    } else {
        lin = raw / (1.0 + raw);
    }
    return lin_to_srgb_e(lin);
}
[RootSignature(RS)]
[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID, uint3 gid : SV_GroupID, uint3 gt : SV_GroupThreadID, uint gi : SV_GroupIndex)
{
    if (gi == 0) { g_any_cp = 0; g_all_cp = 1; }
    GroupMemoryBarrierWithGroupSync();

    // Cooperative 22x22 cockpitDepth tile load (484 texels / 256 threads = 1..2 loads/thread vs 17 loads/thread).
    // Supports source-resolution cockpitDepth (e.g. 1707x1067 under DLSS Quality) identically to native upscaling.
    const int2 hi = int2(size) - 1;
    const uint2 csz = (cp_size.x > 0 && cp_size.y > 0) ? cp_size : size;
    const float2 cscale = float2(csz) / float2(size);
    const int2 chi = int2(csz) - 1;
    const int2 tile_base = int2(gid.xy) * 16 - 3;
    [unroll] for (uint idx = gi; idx < 484; idx += 256)
    {
        const uint sy = idx / 22;
        const uint sx = idx - sy * 22;
        const int2 q = clamp(tile_base + int2(sx, sy), int2(0, 0), hi);
        const int2 cq = clamp(int2((float2(q) + 0.5) * cscale), int2(0, 0), chi);
        const uint solid = (cockpitDepth.Load(int3(cq, 0)) > depth_threshold) ? 1u : 0u;
        g_cp[sy][sx] = solid;
        if (solid != 0) g_any_cp = 1;
        else g_all_cp = 0;
    }
    GroupMemoryBarrierWithGroupSync();

    if (any(id.xy >= size)) return;
    const int3 p = int3(id.xy, 0);
    const float3 pre = preHud.Load(p).rgb;

    // Fast core & +/-3px silhouette-band classification from groupshared L0 SRAM:
    //   g_any_cp == 0 -> pure open-sky tile (zero neighbor checks, zero worldHdr/tint reads!)
    //   g_all_cp != 0 -> deep solid cockpit interior tile (zero neighbor checks, zero MSAA edge pass!)
    bool exact_cockpit = false;
    bool in_core = false;
    bool near_cockpit = false;
    if (g_all_cp != 0) {
        exact_cockpit = true;
        in_core = true;
        near_cockpit = true;
    } else if (g_any_cp != 0) {
        const int lx = int(gt.x) + 3;
        const int ly = int(gt.y) + 3;
        exact_cockpit = (g_cp[ly][lx] != 0);
        near_cockpit = exact_cockpit;
        if (exact_cockpit) {
            in_core =
                (g_cp[ly][lx - 2] & g_cp[ly][lx + 2] & g_cp[ly - 2][lx] & g_cp[ly + 2][lx] &
                 g_cp[ly - 2][lx - 2] & g_cp[ly - 2][lx + 2] & g_cp[ly + 2][lx - 2] & g_cp[ly + 2][lx + 2]) != 0;
        } else {
            uint any_n =
                g_cp[ly][lx - 1] | g_cp[ly][lx + 1] | g_cp[ly - 1][lx] | g_cp[ly + 1][lx] |
                g_cp[ly][lx - 2] | g_cp[ly][lx + 2] | g_cp[ly - 2][lx] | g_cp[ly + 2][lx] |
                g_cp[ly - 2][lx - 2] | g_cp[ly - 2][lx + 2] | g_cp[ly + 2][lx - 2] | g_cp[ly + 2][lx + 2] |
                g_cp[ly][lx - 3] | g_cp[ly][lx + 3] | g_cp[ly - 3][lx] | g_cp[ly + 3][lx];
            near_cockpit = (any_n != 0);
        }
    }

    // Layer 3 (World-Locked Markers + Glow RGBA: diff of PostWorldHud vs PreHud)
    const float3 postW = postWorldHud.Load(p).rgb;
    const float3 diffW = abs(postW - pre);
    const float peakW = max(diffW.r, max(diffW.g, diffW.b));
    worldHudOut[id.xy] = peakW > hud_threshold ? paired_whud(postW, pre) : float4(0.0, 0.0, 0.0, 0.0);

    // Layer 1 & Layer 2:
    float4 exp4 = near_cockpit ? sample_tint_grid(p.xy) : float4(1.0, 1.0, 1.0, 1.0);
    float3 world_rgb = near_cockpit ? sample_world_rgb(p.xy, exp4) : pre;
    worldOut[id.xy] = float4(world_rgb, 1.0);

    float4 cp;
    if (in_core) {
        cp = float4(pre, 1.0);
    } else if (!near_cockpit) {
        cp = float4(0.0, 0.0, 0.0, 0.0);
    } else if (world_is_sdr != 0) {
        // V8.2 Native 2560x1600 4x-MSAA edge extraction: rejects 100% of 1707x1067 depth overshoot onto sky
        // (eliminating white outlines!) and recovers exact premultiplied MSAA coverage on the 1px boundary!
        const float edge_thr = 0.018;
        const float3 d0 = abs(pre - world_rgb);
        const float peak0 = max(d0.r, max(d0.g, d0.b));
        if (peak0 < edge_thr) {
            cp = float4(0.0, 0.0, 0.0, 0.0);
        } else {
            bool all_solid = true;
            static const int2 kN4[4] = { int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1) };
            [unroll] for (int ni = 0; ni < 4; ++ni) {
                int2 q = clamp(p.xy + kN4[ni], int2(0, 0), hi);
                float3 dq = abs(preHud.Load(int3(q, 0)).rgb - sample_world_rgb(q, exp4));
                if (max(dq.r, max(dq.g, dq.b)) < edge_thr) {
                    all_solid = false;
                    break;
                }
            }
            cp = all_solid ? float4(pre, 1.0) : paired_whud(pre, world_rgb);
        }
    } else {
        cp = exact_cockpit ? float4(pre, 1.0) : float4(0.0, 0.0, 0.0, 0.0);
    }

    // Merge Aircraft-Locked Nose HUD (Layer 2b = diff of PostAircraftHud vs PostWorldHud) OVER Layer 2 Cockpit/Wings!
    const float3 postA = postAircraftHud.Load(p).rgb;
    const float3 diffA = abs(postA - postW);
    const float peakA = max(diffA.r, max(diffA.g, diffA.b));
    if (peakA > hud_threshold) {
        const float4 ah = paired_whud(postA, postW);
        cp = float4(saturate(ah.rgb + (1.0 - ah.a) * cp.rgb), saturate(ah.a + (1.0 - ah.a) * cp.a));
    }
    cockpitOut[id.xy] = cp;

    // V9.3: Piggyback half-resolution linear cockpit distance (meters along camera +Z) for 3D cockpit_env parallax.
    // Zero extra passes and zero extra depth reads on pure open-sky tiles (g_any_cp == 0).
    if (((id.x | id.y) & 1) == 0) {
        float z_m = 0.0;
        if (exact_cockpit) {
            const int2 cq_self = clamp(int2((float2(id.xy) + 0.5) * cscale), int2(0, 0), chi);
            const float d_rev = cockpitDepth.Load(int3(cq_self, 0));
            if (d_rev > depth_threshold) {
                const float cn = max(cp_near, 1e-4);
                const float cf = max(cp_far, cn * 2.0);
                z_m = clamp((cn * cf) / max(cn + d_rev * (cf - cn), 1e-6), 0.05, 60.0);
            }
        }
        cockpitDistOut[id.xy >> 1] = z_m;
    }
}
)hlsl";

// V8.3: Fallback pass (only dispatched when nb_world_depth_res was not converted directly in kDepthConvert):
// Replaces cockpit/airframe depth in Layer 1's depth buffer (W.depth) wherever the +/-5px-dilated
// cockpit silhouette sits OR where depth is closer than near_limit_d (~1.5m).
constexpr const char* kClearCockpitDepth = R2W_CS_RS R"hlsl(
cbuffer Params : register(b0) {
    uint2 size;
    float depth_threshold;
    float near_limit_d;
    float lin_a;
    float lin_b;
    float near_o;
    float far_o;
    uint has_world_depth;
    uint2 cp_size;
    uint2 wd_size;
    uint3 pad;
};
Texture2D<float> cockpitDepth : register(t0);
Texture2D<float> worldDepth : register(t3);
RWTexture2D<float> warpDepth : register(u0);
groupshared uint g_hit[26][26];
groupshared uint g_any_hit;
[RootSignature(RS)]
[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID, uint3 gid : SV_GroupID, uint3 gt : SV_GroupThreadID, uint gi : SV_GroupIndex)
{
    if (gi == 0) g_any_hit = 0;
    GroupMemoryBarrierWithGroupSync();

    const int2 hi = int2(size) - 1;
    const uint2 csz = (cp_size.x > 0 && cp_size.y > 0) ? cp_size : size;
    const float2 cscale = float2(csz) / float2(size);
    const int2 chi = int2(csz) - 1;
    const int2 tile_base = int2(gid.xy) * 16 - 5;
    [unroll] for (uint idx = gi; idx < 676; idx += 256)
    {
        const uint sy = idx / 26;
        const uint sx = idx - sy * 26;
        const int2 q = clamp(tile_base + int2(sx, sy), int2(0, 0), hi);
        const int2 cq = clamp(int2((float2(q) + 0.5) * cscale), int2(0, 0), chi);
        const uint solid = (cockpitDepth.Load(int3(cq, 0)) > depth_threshold) ? 1u : 0u;
        g_hit[sy][sx] = solid;
        if (solid != 0) g_any_hit = 1;
    }
    GroupMemoryBarrierWithGroupSync();

    if (any(id.xy >= size)) return;
    const int2 p = int2(id.xy);
    bool hit = (warpDepth[id.xy] < near_limit_d);
    if (!hit && g_any_hit != 0) {
        const int lx = int(gt.x) + 5;
        const int ly = int(gt.y) + 5;
        uint any_n =
            g_hit[ly][lx] |
            g_hit[ly][lx - 1] | g_hit[ly][lx + 1] | g_hit[ly - 1][lx] | g_hit[ly + 1][lx] |
            g_hit[ly - 2][lx - 2] | g_hit[ly - 2][lx + 2] | g_hit[ly + 2][lx - 2] | g_hit[ly + 2][lx + 2] |
            g_hit[ly][lx - 3] | g_hit[ly][lx + 3] | g_hit[ly - 3][lx] | g_hit[ly + 3][lx] |
            g_hit[ly - 2][lx - 4] | g_hit[ly - 2][lx + 4] | g_hit[ly + 2][lx - 4] | g_hit[ly + 2][lx + 4] |
            g_hit[ly - 4][lx - 2] | g_hit[ly - 4][lx + 2] | g_hit[ly + 4][lx - 2] | g_hit[ly + 4][lx + 2] |
            g_hit[ly][lx - 5] | g_hit[ly][lx + 5] | g_hit[ly - 5][lx] | g_hit[ly + 5][lx];
        hit = (any_n != 0);
    }
    if (hit) {
        if (has_world_depth != 0) {
            const uint2 wsz = (wd_size.x > 0 && wd_size.y > 0) ? wd_size : size;
            const int2 wq = clamp(int2((float2(p) + 0.5) / float2(size) * float2(wsz)), int2(0, 0), int2(wsz) - 1);
            const float wd = worldDepth.Load(int3(wq, 0));
            float w = abs(lin_b / (wd - lin_a));
            w = (w < far_o) ? max(w, near_o) : far_o;
            const float conv = far_o / (far_o - near_o) * (1.0 - near_o / w);
            warpDepth[id.xy] = (conv < near_limit_d) ? 1.0 : conv;
        } else {
            warpDepth[id.xy] = 1.0;
        }
    }
}
)hlsl";

// A character carried along by a third-person camera does not have the motion of stationary scenery.
// Compare current-to-previous UV motion with that predicted by the camera. At rest or without vectors,
// look for a raised foreground silhouette. A floor or a flat wall at the pivot depth is not enough.
constexpr const char* kCharacterMask = R2W_CS_RS R"hlsl(
cbuffer Params : register(b0) {
    uint2 size; float near_o; float far_o;
    float pivot; float lin_a; float lin_b; uint radius;
    uint2 mv_size; float2 mv_scale;
    row_major float4x4 to_previous;
    uint depth_pivot;
};
Texture2D<float> depth : register(t0);
Texture2D<float2> motion : register(t1);
RWTexture2D<float> mask : register(u0);
float distance_at(int2 p)
{
    float d = depth.Load(int3(clamp(p, int2(0, 0), int2(size) - 1), 0));
    return near_o / max(1.0 - d * (1.0 - near_o / far_o), 1e-6);
}
float2 velocity(float2 uv)
{
    return motion.Load(int3(min(uint2(saturate(uv) * mv_size), mv_size - 1), 0)) * mv_scale;
}
bool foreground(int2 p, float z)
{
    float2 uv = (float2(p) + 0.5) / float2(size);

    // Probe both sides at several distances so that a narrow limb and a broad torso both qualify.
    int dx = max(1, int(size.y * 0.08));
    float left = max(distance_at(p - int2(dx, 0)), distance_at(p - int2(3 * dx, 0)));
    float right = max(distance_at(p + int2(dx, 0)), distance_at(p + int2(3 * dx, 0)));
    left = max(left, distance_at(p - int2(6 * dx, 0)));
    right = max(right, distance_at(p + int2(6 * dx, 0)));
    // A wide foreground can span both outer probes. Check the same side
    // columns used to confirm the depth estimate before ruling it out.
    [branch] if (depth_pivot && uv.x > 0.085 && uv.x < 0.915) {
        left = max(left, distance_at(int2(size.x * 0.085, p.y)));
        right = max(right, distance_at(int2(size.x * 0.915, p.y)));
    }
    bool silhouette = min(left, right) > z * 1.09;
    [branch] if (mv_size.x != 0) {
        float4 prev = mul(float4(uv * float2(2,-2) + float2(-1,1), lin_a + lin_b / z, 1), to_previous);
        float2 sample_uv = velocity(uv);
        if (prev.w > 1e-5 && all(abs(sample_uv) <= 1.0)) {
            float2 expected = (prev.xy / prev.w * float2(0.5,-0.5) + 0.5 - uv) * size;
            float2 actual = sample_uv * size;
            float speed = length(expected);
            float residual = length(actual - expected);
            float noise = max(2.5, size.y * 0.0025);
            if (speed > noise && residual < max(noise * 0.6, speed * 0.12)) silhouette = false;
            else if (!silhouette && residual > max(noise, speed * 0.24)) {
                // A zero-filled vector texture must not turn the entire floor into a stationary foreground.
                float2 offset = float2(3 * dx, 0) / size;
                float2 a = velocity(uv - offset), b = velocity(uv + offset);
                bool neighbours = (all(abs(a) <= 1) && length((a - sample_uv) * size) > noise) ||
                                  (all(abs(b) <= 1) && length((b - sample_uv) * size) > noise);
                silhouette = neighbours && (length(actual) < speed * 0.8 || max(left, right) > z * 1.05);
            }
        }
    }
    return silhouette;
}
uint classify(int2 p)
{
    float2 offset = (float2(p) + 0.5 - float2(size) * 0.5) / size.y;
    float z = distance_at(p);
    bool keep = false;
    [branch] if (abs(offset.x) <= 0.67 && offset.y >= -0.42 && z >= pivot * 0.25 && z <= pivot * 1.40 && z < far_o * 0.99)
        keep = foreground(p, z);
    return keep ? 1 : 0;
}
// Cover fine edges lost when upscaling depth. Include adjacent tiles so no seams appear at group boundaries.
groupshared uint tile[20][20];
[RootSignature(RS)]
[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID, uint3 group : SV_GroupID, uint3 tid : SV_GroupThreadID, uint gi : SV_GroupIndex)
{
    for (uint i = gi; i < 400; i += 256) {
        int2 k = int2(i % 20, i / 20);
        int2 p = clamp(int2(group.xy * 16) + k - 2, int2(0, 0), int2(size) - 1);
        tile[k.y][k.x] = classify(p);
    }
    GroupMemoryBarrierWithGroupSync();
    if (any(id.xy >= size)) return;
    uint keep = 0;
    for (uint y = 2 - radius; y <= 2 + radius; ++y)
        for (uint x = 2 - radius; x <= 2 + radius; ++x)
            keep |= tile[tid.y + y][tid.x + x];
    mask[id.xy] = keep ? 1.0 : 0.0;
}
)hlsl";

// V9: Updates the persistent 360x180 equirectangular cockpit RGBA sphere (1536x768 RGBA16F) in aircraft-local
// coordinates from Layer 2 (cockpit_src). Texels inside Frame N's inset viewport overwrite directly so sun angle,
// shadows & MFDs stay 100% live; unvisited texels hold alpha = -1.0 so ps_main cleanly falls back to border extension.
constexpr const char* kCockpitEnvUpdate = R2W_CS_RS R"hlsl(
cbuffer Params : register(b0) {
    uint2 env_size;
    uint2 src_size;
    float2 tan_half;
    uint reset_env;
    uint offset_x;
    float4 col_x;
    float4 col_y;
    float4 col_z;
    float4 head_offset; // V9.3: xyz = drawn eye offset from cameraPivot in aircraft-local meters, w = valid (1/0)
    uint2 dist_size;
    uint offset_y;
    uint pad2;
};
Texture2D<float4> cockpit_src : register(t0);
Texture2D<float> cockpit_dist : register(t1);
RWTexture2D<float4> cockpit_env : register(u0);
RWTexture2D<float> cockpit_env_dist : register(u1);
float sample_src_dist(float2 uv)
{
    const int2 dq = clamp(int2(uv * float2(dist_size)), int2(0, 0), int2(dist_size) - 1);
    return cockpit_dist.Load(int3(dq, 0));
}
float4 sample_src_color(float2 uv)
{
    const float2 fp = uv * float2(src_size) - 0.5;
    const int2 p0 = clamp(int2(floor(fp)), int2(0, 0), int2(src_size) - 1);
    const int2 p1 = min(p0 + 1, int2(src_size) - 1);
    const float2 f = saturate(fp - float2(p0));
    const float4 c00 = cockpit_src.Load(int3(p0.x, p0.y, 0));
    const float4 c10 = cockpit_src.Load(int3(p1.x, p0.y, 0));
    const float4 c01 = cockpit_src.Load(int3(p0.x, p1.y, 0));
    const float4 c11 = cockpit_src.Load(int3(p1.x, p1.y, 0));
    return lerp(lerp(c00, c10, f.x), lerp(c01, c11, f.x), f.y);
}
bool probe_env_r(float r_guess, float3 d_pivot, float3 O_n, float2 margin,
                 out float2 out_uv, out float out_z_cam, out float out_r_hit, out float out_align)
{
    out_uv = 0.0;
    out_z_cam = 0.0;
    out_r_hit = 60.0;
    out_align = 0.0;
    const float3 v_ac = r_guess * d_pivot - O_n;
    const float3 v_cam = v_ac.x * col_x.xyz + v_ac.y * col_y.xyz + v_ac.z * col_z.xyz;
    if (v_cam.z <= 0.05) return false;
    const float2 ndc = float2(v_cam.x / (v_cam.z * tan_half.x), v_cam.y / (v_cam.z * tan_half.y));
    const float2 uv = ndc * float2(0.5, -0.5) + 0.5;
    if (any(uv < margin) || any(uv > 1.0 - margin)) return false;
    out_uv = uv;
    const float z_cam = sample_src_dist(uv);
    out_z_cam = z_cam;
    if (z_cam > 0.02) {
        const float3 p_hit = O_n + (z_cam / v_cam.z) * v_ac;
        const float len_p = length(p_hit);
        out_r_hit = clamp(len_p, 0.12, 60.0);
        out_align = dot(p_hit / max(len_p, 1e-4), d_pivot);
    } else {
        const float3 p_hit = O_n + (60.0 / max(length(v_ac), 1e-4)) * v_ac;
        out_r_hit = 60.0;
        out_align = dot(normalize(p_hit), d_pivot);
    }
    return true;
}
[RootSignature(RS)]
[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    const uint py = id.y + offset_y;
    if (env_size.x == 0 || py >= env_size.y || id.x >= env_size.x) return;
    const uint px = (id.x + offset_x) % env_size.x;
    const uint2 dst = uint2(px, py);
    const float kPi = 3.14159265359;
    const float az = ((float(px) + 0.5) / float(env_size.x) - 0.5) * (2.0 * kPi);
    const float el = (0.5 - (float(py) + 0.5) / float(env_size.y)) * kPi;
    const float ce = cos(el);
    const float3 d_pivot = float3(ce * sin(az), sin(el), ce * cos(az));
    const float2 margin = 1.5 / float2(src_size);
    const float3 O_n = (head_offset.w > 0.5) ? head_offset.xyz : float3(0.0, 0.0, 0.0);
    const bool has_dist = (dist_size.x > 0 && dist_size.y > 0);
    const bool use_parallax = has_dist && (dot(O_n, O_n) >= 4e-6);

    float2 final_uv = 0.0;
    float final_r = 60.0;
    bool hit_ok = false;

    if (!use_parallax) {
        const float3 d_cam = d_pivot.x * col_x.xyz + d_pivot.y * col_y.xyz + d_pivot.z * col_z.xyz;
        if (d_cam.z > 0.05) {
            const float2 ndc = float2(d_cam.x / (d_cam.z * tan_half.x), d_cam.y / (d_cam.z * tan_half.y));
            const float2 uv = ndc * float2(0.5, -0.5) + 0.5;
            if (all(uv >= margin) && all(uv <= 1.0 - margin)) {
                final_uv = uv;
                if (has_dist) {
                    const float z_cam = sample_src_dist(uv);
                    final_r = (z_cam > 0.02) ? clamp(z_cam / max(d_cam.z, 0.05), 0.12, 60.0) : 60.0;
                }
                hit_ok = true;
            }
        }
    } else {
        // V9.3: Un-project drawn camera (at O_n) into canonical cameraPivot-centered 3D sphere (d_pivot, r_pivot)
        // so snapshots taken at any head-lean angle align seamlessly in 3D space!
        const float prev_r = reset_env ? 0.0 : cockpit_env_dist[dst];
        float r_cur = (prev_r > 0.10 && prev_r < 55.0) ? prev_r : 0.75;
        float2 uv_c = 0.0;
        float z_c = 0.0, r_h = 60.0, al = 0.0;
        bool ok = probe_env_r(r_cur, d_pivot, O_n, margin, uv_c, z_c, r_h, al);
        if (!ok || z_c <= 0.02) {
            // Probe close canopy bar (0.40m) and distant wing/nose (1.80m) before accepting open sky.
            float2 uv_a = 0.0; float z_a = 0.0, r_a = 60.0, al_a = 0.0;
            if (probe_env_r(0.40, d_pivot, O_n, margin, uv_a, z_a, r_a, al_a) && z_a > 0.02) {
                ok = true; uv_c = uv_a; z_c = z_a; r_h = r_a; al = al_a;
            } else if (probe_env_r(1.80, d_pivot, O_n, margin, uv_a, z_a, r_a, al_a) && z_a > 0.02) {
                ok = true; uv_c = uv_a; z_c = z_a; r_h = r_a; al = al_a;
            }
        }
        if (ok && z_c > 0.02) {
            r_cur = r_h;
            [unroll] for (int it = 0; it < 2; ++it) {
                float2 uv_n = 0.0; float z_n = 0.0, r_n = 60.0, al_n = 0.0;
                if (probe_env_r(r_cur, d_pivot, O_n, margin, uv_n, z_n, r_n, al_n) && z_n > 0.02) {
                    uv_c = uv_n; z_c = z_n; r_h = r_n; al = al_n;
                    r_cur = r_n;
                } else {
                    break;
                }
            }
            if (al > 0.9985) {
                final_uv = uv_c;
                final_r = r_h;
                hit_ok = true;
            }
        } else {
            // Sky or collimated HUD at infinity (zero parallax).
            float2 uv_s = 0.0; float z_s = 0.0, r_s = 60.0, al_s = 0.0;
            if (probe_env_r(60.0, d_pivot, O_n, margin, uv_s, z_s, r_s, al_s) && z_s <= 0.02) {
                final_uv = uv_s;
                final_r = 60.0;
                hit_ok = true;
            }
        }
    }

    if (hit_ok) {
        const float4 cur = sample_src_color(final_uv);
        const float edge_px = min(min(final_uv.x, 1.0 - final_uv.x) * float(src_size.x),
                                  min(final_uv.y, 1.0 - final_uv.y) * float(src_size.y));
        const float4 prev = reset_env ? float4(0.0, 0.0, 0.0, -1.0) : cockpit_env[dst];
        const float prev_r = reset_env ? 0.0 : cockpit_env_dist[dst];
        if (prev.a >= 0.0 && edge_px < 8.0) {
            const float w = smoothstep(1.5, 8.0, edge_px);
            cockpit_env[dst] = lerp(prev, cur, w);
            if (prev_r > 0.10 && abs(final_r - prev_r) <= 0.25 * max(final_r, prev_r))
                cockpit_env_dist[dst] = lerp(prev_r, final_r, w);
            else
                cockpit_env_dist[dst] = (w >= 0.5 || prev_r <= 0.10) ? final_r : prev_r;
        } else {
            cockpit_env[dst] = cur;
            cockpit_env_dist[dst] = final_r;
        }
        return;
    }
    if (reset_env) {
        cockpit_env[dst] = float4(0.0, 0.0, 0.0, -1.0);
        cockpit_env_dist[dst] = 0.0;
    }
}
)hlsl";

// Writes the warped picture into a back buffer (the game's, or the overlay's; any format), optionally
// tinting the HUD coverage (magenta) or the no-warp mask (green). `convert` turns the game's encoding into
// the overlay's when the overlay could not use the game's colour space: 1 = HDR10 (PQ, BT.2020) to scRGB,
// 2 = sRGB to scRGB.
constexpr const char* kBlit = R"hlsl(
#define RS "RootConstants(num32BitConstants=8, b0), CBV(b1, flags = DATA_VOLATILE), DescriptorTable(SRV(t0, numDescriptors=13), visibility=SHADER_VISIBILITY_PIXEL), StaticSampler(s0, filter=FILTER_MIN_MAG_LINEAR_MIP_POINT, addressU=TEXTURE_ADDRESS_CLAMP, addressV=TEXTURE_ADDRESS_CLAMP, visibility=SHADER_VISIBILITY_PIXEL), StaticSampler(s1, filter=FILTER_MIN_MAG_MIP_POINT, addressU=TEXTURE_ADDRESS_CLAMP, addressV=TEXTURE_ADDRESS_CLAMP, visibility=SHADER_VISIBILITY_PIXEL)"
cbuffer Params : register(b0) { uint debug_view; uint convert; float2 size; float strength; uint max_hud_pixels; uint mask_slot; uint mask_flags; };
// Latewarp's matrix buffer of this warp (row vectors, 512 bytes):
//   to_drawn / from_drawn           : Layer 1 (6-DoF Outside World, Frame N)
//   to_drawn_head                   : Layer 2 (3-DoF head-only homography for Cockpit RGBA)
//   to_drawn_hud                    : Layer 3 (3-DoF world-only homography for World-Locked Flight HUD RGBA)
//   to_prev_drawn / from_prev_drawn : V8.3/V8.4 Two-frame world fill (6-DoF target <-> Frame prev)
//   prev_params                     : x = z_near_check (~10m in warp Z), y = has_prev (1 or 0)
//   horizon_params                  : V9 xyz = Frame N camera-local world-Up unit vector, w = has_up
//   proj_params                     : V9 x = tan(hfov/2), y = tan(vfov/2), z = has_curr_color, w = has_cockpit_env
//   head_basis_x/y/z                : V9 target camera -> aircraft-local 3x3 basis for cockpit_env sphere lookup
//   head_offset                     : V9.3 xyz = Frame N eye offset from cameraPivot (aircraft-local meters), w = valid
cbuffer Cameras : register(b1) {
    row_major float4x4 to_drawn;
    row_major float4x4 from_drawn;
    row_major float4x4 to_drawn_head;
    row_major float4x4 to_drawn_hud;
    row_major float4x4 to_prev_drawn;
    row_major float4x4 from_prev_drawn;
    float4 prev_params;
    float4 horizon_params;
    float4 proj_params;
    float4 head_basis_x;
    float4 head_basis_y;
    float4 head_basis_z;
    float4 head_offset;
};
Texture2D<float4> warped : register(t0);
Texture2D<float4> ui : register(t1);
Texture2D<float4> mask : register(t2);
Buffer<uint> mask_count : register(t3);
Texture2D<float> previous_mask : register(t4);
Texture2D<float4> cockpit_layer : register(t5);
Texture2D<float4> world_hud_layer : register(t6);
Texture2D<float4> prev_color : register(t7);
Texture2D<float> prev_depth : register(t8);
Texture2D<float4> prev_cockpit : register(t9);
Texture2D<float4> curr_color : register(t10);
Texture2D<float4> cockpit_env : register(t11);
Texture2D<float> cockpit_env_dist : register(t12);
SamplerState s_linear : register(s0);
SamplerState s_point : register(s1);
struct V { float4 pos : SV_Position; };
[RootSignature(RS)]
V vs_main(uint id : SV_VertexID)
{
    V o;
    const float2 uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
float3 pq_to_nits(float3 n)
{
    const float m1 = 0.1593017578125, m2 = 78.84375, c1 = 0.8359375, c2 = 18.8515625, c3 = 18.6875;
    const float3 p = pow(saturate(n), 1.0 / m2);
    return 10000.0 * pow(max(p - c1, 0.0) / (c2 - c3 * p), 1.0 / m1);
}
float3 srgb_to_linear(float3 c)
{
    return c <= 0.04045 ? c / 12.92 : pow((abs(c) + 0.055) / 1.055, 2.4);
}
// Reflect uncovered pixels across the original picture's border, then map them back into the
// warped image. Filtering only the reflected area avoids dragging stale border pixels inward.
bool scene_pixel(int3 p)
{
    // In the paired path the warped texture is still entirely HUD-less.
    return ((mask_flags & 4) || ui.Load(p).a <= 0.001) && mask.Load(p).r < 0.5;
}
float3 edge_smear(int2 p, float3 here)
{
    float3 result = here;
    const float2 at = float2(p) + 0.5;
    const float2 ndc = at / size * float2(2, -2) + float2(-1, 1);
    const float4 from = mul(float4(ndc, 0.99999, 1.0), to_drawn);
    [branch] if (strength > 0.01 && from.w > 1e-6 && any(abs(from.xy) > from.w))
    {
        // A one-pixel inset keeps rounded taps on the valid side of both edges at a corner.
        const float2 limit = (1.0 - 2.0 / size) * from.w;
        // Only reuse a thin strip of scenery. A wide reflection can copy the
        // player into the exposed edge. Also keep the blur inside that strip.
        const float2 border = clamp(from.xy, -limit, limit);
        const float2 reach = max(8.0 / size, 0.035) * from.w;
        const float2 reflected = border + clamp(border - from.xy, -reach, reach);
        const float4 back = mul(float4(reflected, from.zw), from_drawn);
        const float2 centre = clamp((back.xy / max(back.w, 1e-6) * float2(0.5, -0.5) + 0.5) * size, 0.5, size - 0.5);
        const float2 delta = centre - at;
        const float spanLimit = clamp(min(size.x, size.y) * 0.008, 1.0, 32.0);
        const float2 span = delta * min(0.2 * strength, spanLimit / max(length(delta), 1.0));
        float3 sum = 0.0;
        float weight = 0.0;
        [unroll] for (int i = 0; i < 8; ++i)
        {
            const float2 q = centre + span * ((i + 0.5) * 0.25 - 1.0);
            const int3 k = int3(clamp(q, 0.0, size - 1.0), 0);
            const float w = all(q >= 0.0) && all(q < size) && scene_pixel(k) ? 1.0 : 0.0;
            sum += warped.Load(k).rgb * w;
            weight += w;
        }
        // A short reflection can land entirely on the HUD. Look a little further inward.
        [branch] if (weight == 0.0)
        {
            const int3 k = int3(clamp(centre + 2.0 * delta / max(length(delta), 1.0), 0.0, size - 1.0), 0);
            weight = scene_pixel(k) ? 1.0 : 0.0;
            sum = warped.Load(k).rgb;
        }
        if (back.w > 1e-6 && weight > 0.0 && scene_pixel(int3(p, 0)))
            result = sum / weight;
    }
    return result;
}

// V9: Clean source-sampled, inset-feathered, world-horizon-aligned Layer 1 border infill.
// Fixes:
//  1) White/bright seam bars & diagonal '+' crosses: samples clean unwarped curr_color directly with a 4 px inset
//     (never reading Latewarp's bright border halo) and feathers smoothly over the inner 1.5..5.5 px seam.
//  2) Tilted-horizon kink when banked: solves the exact closed-form intersection of the constant-world-elevation
//     circle (rotation around Frame N's camera-local world-Up vector) with Frame N's inset frustum, keeping the
//     horizon line, sky gradient, haze & cloud decks straight across the infill boundary.
float3 sample_curr_clamped(float2 ndc_f, float2 lim)
{
    const float2 c = clamp(ndc_f, -lim, lim);
    const float2 uv = c * float2(0.5, -0.5) + 0.5;
    return curr_color.SampleLevel(s_linear, uv, 0).rgb;
}

float3 world_edge_infill(float4 from, float3 fallback_here)
{
    float3 out_col = fallback_here;
    if (from.w <= 1e-6) return out_col;
    const float2 p0 = from.xy / from.w;
    const float2 lim = 1.0 - (8.0 / size);  // 4-pixel inset on all 4 borders
    if (all(abs(p0) <= lim)) {
        out_col = sample_curr_clamped(p0, lim);
        return out_col;
    }

    const float2 border = clamp(p0, -lim, lim);
    const float2 diff = border - p0;
    const float diff_len = length(diff);
    const float2 reach = max(12.0 / size, 0.030);
    const float2 refl = border + clamp(diff, -reach, reach);
    const float2 refl_dir = (diff_len > 1e-6) ? (diff / diff_len) : float2(0.0, 0.0);
    const float2 blur_step = refl_dir * min(diff_len * 0.12 * strength, 14.0 / min(size.x, size.y));
    float3 fallback_col = 0.0;
    [unroll] for (int fi = -2; fi <= 2; ++fi) {
        fallback_col += sample_curr_clamped(refl + blur_step * float(fi), lim);
    }
    fallback_col *= 0.2;
    out_col = fallback_col;

    const float2 tan_h = proj_params.xy;
    if (horizon_params.w > 0.5 && tan_h.x > 0.05 && tan_h.y > 0.05) {
        const float3 u = horizon_params.xyz;
        const float3 d = normalize(float3(p0.x * tan_h.x, p0.y * tan_h.y, 1.0));
        const float du = dot(d, u);
        const float3 d_par = du * u;
        const float3 d_perp = d - d_par;
        const float r_perp = length(d_perp);

        if (r_perp > 0.22) {
            const float3 t_vec = cross(u, d_perp);
            const float lx = lim.x * tan_h.x;
            const float ly = lim.y * tan_h.y;
            const float3 planes[4] = {
                float3( 1.0,  0.0, -lx),
                float3(-1.0,  0.0, -lx),
                float3( 0.0,  1.0, -ly),
                float3( 0.0, -1.0, -ly)
            };

            float best_abs = 999.0;
            float best_theta = 0.0;
            bool found = false;
            const float kPi = 3.14159265359;

            [unroll] for (int k = 0; k < 4; ++k) {
                const float3 n = planes[k];
                const float A = dot(d_perp, n);
                const float B = dot(t_vec, n);
                const float C = -dot(d_par, n);
                const float R = sqrt(A * A + B * B);
                if (R > 1e-6 && abs(C) <= R) {
                    const float phi = atan2(B, A);
                    const float delta = acos(clamp(C / R, -1.0, 1.0));
                    [unroll] for (int si = 0; si < 2; ++si) {
                        float th = phi + (si == 0 ? delta : -delta);
                        if (th >  kPi) th -= 2.0 * kPi;
                        if (th < -kPi) th += 2.0 * kPi;
                        const float ath = abs(th);
                        if (ath < best_abs && ath <= 0.72) {
                            const float3 dr = d_par + cos(th) * d_perp + sin(th) * t_vec;
                            if (dr.z > 0.05) {
                                const float2 rn = float2(dr.x / (dr.z * tan_h.x), dr.y / (dr.z * tan_h.y));
                                if (all(abs(rn) <= lim + 0.002)) {
                                    best_abs = ath;
                                    best_theta = th;
                                    found = true;
                                }
                            }
                        }
                    }
                }
            }

            if (found) {
                const float s = best_theta >= 0.0 ? 1.0 : -1.0;
                const float refl_ang = min(best_abs, 0.028);
                const float span_ang = min(best_abs * 0.14 * strength, 0.016);
                float3 h_sum = 0.0;
                float h_w = 0.0;
                [unroll] for (int ti = 0; ti < 5; ++ti) {
                    const float frac = float(ti) * 0.25;
                    const float th = best_theta + s * (0.002 + refl_ang * 0.35 + span_ang * frac);
                    const float3 dr = d_par + cos(th) * d_perp + sin(th) * t_vec;
                    if (dr.z > 0.05) {
                        const float2 rn = float2(dr.x / (dr.z * tan_h.x), dr.y / (dr.z * tan_h.y));
                        if (all(abs(rn) <= lim + 0.004)) {
                            h_sum += sample_curr_clamped(rn, lim);
                            h_w += 1.0;
                        }
                    }
                }
                if (h_w < 0.5) {
                    const float3 dr0 = d_par + cos(best_theta) * d_perp + sin(best_theta) * t_vec;
                    const float2 rn0 = float2(dr0.x / (max(dr0.z, 0.05) * tan_h.x), dr0.y / (max(dr0.z, 0.05) * tan_h.y));
                    h_sum = sample_curr_clamped(rn0, lim);
                    h_w = 1.0;
                }
                const float3 horiz_col = h_sum / h_w;
                const float w_h = smoothstep(0.22, 0.40, r_perp) * (1.0 - smoothstep(0.45, 0.72, best_abs));
                out_col = lerp(fallback_col, horiz_col, w_h);
            }
        }
    }
    return out_col;
}

// V9.3: Point sample of canonical pivot-centered cockpit distance sphere (meters from cameraPivot).
float sample_env_dist_at(float3 d_pivot)
{
    const float kPi = 3.14159265359;
    const float3 dn = normalize(d_pivot);
    const float az = atan2(dn.x, dn.z);
    const float el = asin(clamp(dn.y, -1.0, 1.0));
    const float2 env_uv = float2(az / (2.0 * kPi) + 0.5, 0.5 - el / kPi);
    uint ew, eh;
    cockpit_env_dist.GetDimensions(ew, eh);
    const int iew = max(int(ew), 1);
    const int ieh = max(int(eh), 1);
    int x = int(floor(env_uv.x * float(iew)));
    x = (x < 0) ? (x + iew) : ((x >= iew) ? (x - iew) : x);
    int y = clamp(int(floor(env_uv.y * float(ieh))), 0, ieh - 1);
    return cockpit_env_dist.Load(int3(x, y, 0));
}

// V9: Seamless 360x180 equirectangular cockpit RGBA lookup (manual 2x2 valid-weighted bilinear, wrapping X cleanly).
float4 sample_cockpit_env(float3 d_ac, out float valid_w)
{
    const float kPi = 3.14159265359;
    const float3 dn = normalize(d_ac);
    const float az = atan2(dn.x, dn.z);
    const float el = asin(clamp(dn.y, -1.0, 1.0));
    const float2 env_uv = float2(az / (2.0 * kPi) + 0.5, 0.5 - el / kPi);
    uint ew, eh;
    cockpit_env.GetDimensions(ew, eh);
    const int iew = max(int(ew), 1);
    const int ieh = max(int(eh), 1);
    const float2 fp = env_uv * float2(float(iew), float(ieh)) - 0.5;
    const int2 p0 = int2(floor(fp));
    const float2 f = fp - float2(p0);
    const int x0 = (p0.x < 0) ? (p0.x + iew) : ((p0.x >= iew) ? (p0.x - iew) : p0.x);
    const int x1 = (x0 + 1 >= iew) ? 0 : (x0 + 1);
    const int y0 = clamp(p0.y, 0, ieh - 1);
    const int y1 = clamp(p0.y + 1, 0, ieh - 1);
    const float4 c00 = cockpit_env.Load(int3(x0, y0, 0));
    const float4 c10 = cockpit_env.Load(int3(x1, y0, 0));
    const float4 c01 = cockpit_env.Load(int3(x0, y1, 0));
    const float4 c11 = cockpit_env.Load(int3(x1, y1, 0));
    const float w00 = (c00.a >= 0.0) ? ((1.0 - f.x) * (1.0 - f.y)) : 0.0;
    const float w10 = (c10.a >= 0.0) ? (f.x * (1.0 - f.y)) : 0.0;
    const float w01 = (c01.a >= 0.0) ? ((1.0 - f.x) * f.y) : 0.0;
    const float w11 = (c11.a >= 0.0) ? (f.x * f.y) : 0.0;
    valid_w = w00 + w10 + w01 + w11;
    float4 out_env = float4(0.0, 0.0, 0.0, 0.0);
    if (valid_w > 1e-4) {
        out_env = (c00 * w00 + c10 * w10 + c01 * w01 + c11 * w11) / valid_w;
    } else {
        // V9.1: Small-radius nearest-valid probe in cockpit_env to bridge narrow unvisited fringes cleanly.
        static const int2 kRing[8] = {
            int2( 3,  0), int2(-3,  0), int2( 0,  3), int2( 0, -3),
            int2( 6,  3), int2(-6,  3), int2( 6, -3), int2(-6, -3)
        };
        float4 rsum = 0.0;
        float rw = 0.0;
        [unroll] for (int ri = 0; ri < 8; ++ri) {
            int rx = p0.x + kRing[ri].x;
            rx = (rx < 0) ? (rx + iew) : ((rx >= iew) ? (rx - iew) : rx);
            int ry = clamp(p0.y + kRing[ri].y, 0, ieh - 1);
            float4 rc = cockpit_env.Load(int3(rx, ry, 0));
            if (rc.a >= 0.0) {
                float wt = (ri < 4) ? 1.0 : 0.5;
                rsum += rc * wt;
                rw += wt;
            }
        }
        if (rw > 0.0) {
            out_env = rsum / rw;
            valid_w = 0.65;
        }
    }
    return out_env;
}
// Check the mask on the GPU before applying it, even to the first picture of a group.
// A mismatch must never replace an interpolated scene with a rendered one.
struct Composed { float4 color : SV_Target0; float4 ui : SV_Target1; };
[RootSignature(RS)]
Composed ps_compose(V i)
{
    const int3 p = int3(i.pos.xy, 0);
    const float4 m = warped.Load(p);
    [branch] if (mask_flags & 4) {
        const float4 layer = mask.Load(p);
        const float a = layer.a;
        Composed split;
        split.color = float4(m.rgb, 1);
        split.ui = 0;
        if (a == 0) return split;
        // Recover the background from the current picture, not the pose of
        // the rendered frame. Near opaque letters division amplifies 8-bit
        // quantization, so use the clean scene to fill just those holes.
        const float3 scene = ui.Load(p).rgb;
        float t = 1 - a;
        float3 background = scene;
        [branch] if (a < 0.98) {
            const float3 ink = (mask_flags & 8) ? layer.rgb : clamp(m.rgb - t * scene, 0, a);
            const float3 recovered = (m.rgb - ink) / t;
            // If the current UI changed, clipping individual channels to
            // black or white would send a coloured silhouette into the warp.
            // Reject that estimate as a whole and fill from the clean scene.
            const float3 excess = max(-recovered, recovered - 1);
            const float miss = max(excess.r, max(excess.g, excess.b));
            const float fill = max(smoothstep(0.80, 0.98, a), smoothstep(0.01, 0.04, miss));
            background = lerp(saturate(recovered), scene, fill);
            // A hole filled from another pose cannot supply the colour
            // behind a glyph. Keep just that fraction of this pixel fixed.
            t *= 1 - fill;
        } else t = 0;
        split.color.rgb = background;
        // Recompose to the current picture exactly at zero displacement.
        split.ui = float4(m.rgb - t * background, 1 - t);
        return split;
    }
    float a = 0;
    [branch] if (mask_count[mask_slot] <= max_hud_pixels)
        a = mask.Load(p).r;
    else if ((mask_flags & 1) && mask_count[mask_slot ^ 1] <= max_hud_pixels)
        a = previous_mask.Load(p);
    else if (mask_flags & 2) {
        // Both candidates failed. Keep this picture stationary for every repeat.
        // Neither the mismatched scene nor the previous frame should be visible.
        Composed original;
        original.color = original.ui = float4(m.rgb, 1.0);
        return original;
    }
    const float3 under = ui.Load(p).rgb;
    Composed o;
    o.color = float4(lerp(m.rgb, under, a), 1.0);
    o.ui = float4(m.rgb * a, a);
    return o;
}
[RootSignature(RS)]
float4 ps_main(V i) : SV_Target
{
    const int3 p = int3(i.pos.xy, 0);
    float4 c = warped.Load(p);
    const float2 ndc = (float2(p.xy) + 0.5) / size * float2(2.0, -2.0) + float2(-1.0, 1.0);
    const float2 px_step = 1.0 / size;

    // V9.1: Evaluate Layer 2 (Cockpit RGBA) first so opaque cockpit pixels skip all Layer 1 prev-fill / edge-infill work.
    // Smoothly feathers Frame N's inner 1.5..5.5 px border into the persistent 2048x1024 aircraft-local cockpit sphere,
    // and uses distance-softened opaque border extension only for genuinely unvisited angles.
    float4 cp_layer = float4(0.0, 0.0, 0.0, 0.0);
    [branch] if (mask_flags & 16) {
        const float4 fh = mul(float4(ndc, 0.5, 1.0), to_drawn_head);
        if (fh.w > 1e-6) {
            const float2 uv_h = (fh.xy / fh.w) * float2(0.5, -0.5) + 0.5;
            const float edge_h = min(min(uv_h.x, 1.0 - uv_h.x) * size.x, min(uv_h.y, 1.0 - uv_h.y) * size.y);
            if (edge_h >= 5.5) {
                cp_layer = cockpit_layer.SampleLevel(s_linear, uv_h, 0);
            } else {
                const bool in_bounds = (edge_h >= 0.0);
                const float4 cp_cur = in_bounds ? cockpit_layer.SampleLevel(s_linear, uv_h, 0) : float4(0.0, 0.0, 0.0, 0.0);

                float4 cp_fallback = float4(0.0, 0.0, 0.0, 0.0);
                if (!in_bounds) {
                    const float2 uv_c = clamp(uv_h, 1.5 * px_step, 1.0 - 1.5 * px_step);
                    const float4 cp0 = cockpit_layer.SampleLevel(s_linear, uv_c, 0);
                    // Only extend genuinely solid opaque cockpit interior (never semi-transparent HUD glyphs or 1px edges).
                    if (cp0.a >= 0.85) {
                        const float2 inward_v = uv_c - uv_h;
                        const float out_px = length(inward_v * size);
                        const float in_len = length(inward_v);
                        const float2 inward = (in_len > 1e-5) ? (inward_v / in_len) * px_step : float2(0.0, 0.0);
                        const float2 tangent = float2(-inward.y, inward.x);
                        // Softly widen inward + tangent filter with off-screen distance so fast pans never draw sharp barcode stripes.
                        const float blur_r = clamp(2.0 + out_px * 0.14, 2.0, 18.0);
                        float3 rgb_sum = cp0.rgb / max(cp0.a, 1e-4);
                        float wsum = 1.0;
                        const float2 taps[8] = {
                            uv_c + inward * (blur_r * 0.5) + tangent * (blur_r * 0.5),
                            uv_c + inward * (blur_r * 0.5) - tangent * (blur_r * 0.5),
                            uv_c + inward * (blur_r * 1.0) + tangent * (blur_r * 1.0),
                            uv_c + inward * (blur_r * 1.0) - tangent * (blur_r * 1.0),
                            uv_c + inward * (blur_r * 1.5) + tangent * (blur_r * 0.5),
                            uv_c + inward * (blur_r * 1.5) - tangent * (blur_r * 0.5),
                            uv_c + inward * (blur_r * 2.0),
                            uv_c + inward * (blur_r * 0.75)
                        };
                        [unroll] for (int ti = 0; ti < 8; ++ti) {
                            float4 ct = cockpit_layer.SampleLevel(s_linear, clamp(taps[ti], 0.5 * px_step, 1.0 - 0.5 * px_step), 0);
                            if (ct.a >= 0.85) {
                                rgb_sum += ct.rgb / max(ct.a, 1e-4);
                                wsum += 1.0;
                            }
                        }
                        cp_fallback = float4(saturate(rgb_sum / wsum), 1.0);
                    }
                }

                float4 cp_ext = cp_fallback;
                float env_valid = 0.0;
                if (proj_params.w > 0.5 && proj_params.x > 0.05 && proj_params.y > 0.05) {
                    const float3 d_t = normalize(float3(ndc.x * proj_params.x, ndc.y * proj_params.y, 1.0));
                    const float3 d_ac = d_t.x * head_basis_x.xyz + d_t.y * head_basis_y.xyz + d_t.z * head_basis_z.xyz;
                    float3 d_lookup = d_ac;
                    // V9.3: 3D parallax ray-sphere reprojection from Frame N's aircraft-local eye offset (O = head_offset.xyz)
                    // onto the canonical cameraPivot-centered cockpit_env + cockpit_env_dist sphere!
                    // Aligns past snapshots taken at any head-lean angle seamlessly to Frame N's border with 0 px parallax error.
                    if (head_offset.w > 0.5 && dot(head_offset.xyz, head_offset.xyz) > 4e-6) {
                        const float3 O = head_offset.xyz;
                        const float3 dn = normalize(d_ac);
                        const float b = dot(O, dn);
                        const float oo = dot(O, O);
                        float t = 0.75;
                        bool got_r = false;
                        [unroll] for (int it = 0; it < 3; ++it) {
                            float R = sample_env_dist_at(O + t * dn);
                            if (it == 0 && (R <= 0.10 || R >= 55.0)) {
                                // Check for a close canopy bar/dash along the ray before settling on sky.
                                const float R_near = sample_env_dist_at(O + 0.45 * dn);
                                if (R_near > 0.10 && R_near < 1.5) R = R_near;
                            }
                            if (R > 0.10) {
                                got_r = true;
                                if (R >= 55.0) { t = 60.0; break; }
                                const float disc = b * b - (oo - R * R);
                                t = (disc > 0.0) ? max(0.08, -b + sqrt(disc)) : max(0.08, R - b);
                            } else {
                                break;
                            }
                        }
                        if (got_r) d_lookup = O + t * dn;
                    }
                    const float4 env_cp = sample_cockpit_env(d_lookup, env_valid);
                    const float w_env = smoothstep(0.0, 0.25, env_valid);
                    cp_ext = lerp(cp_fallback, env_cp, w_env);
                }

                if (in_bounds) {
                    const float w_seam = (1.0 - smoothstep(1.5, 5.5, edge_h)) * smoothstep(0.25, 0.75, env_valid);
                    cp_layer = lerp(cp_cur, cp_ext, w_seam);
                } else {
                    cp_layer = cp_ext;
                }
            }
        }
    }

    // V8.4: Two-frame Layer 1 world fill from bracketing Frame prev (t_prev <= play_qpc <= t_curr).
    // Replaces BOTH leaving screen edges AND pixels pulled out from behind Frame N's canopy bars/dashboard/wings
    // (where Frame N had to use worldHdr) with 100% real natively-tinted preHud pixels from Frame prev!
    [branch] if (cp_layer.a < 0.999) {
        float prev_fill = 0.0;
        [branch] if ((mask_flags & 16) && prev_params.y > 0.5) {
            const float4 fc_far  = mul(float4(ndc, 0.99999, 1.0), to_drawn);
            const float4 fc_near = mul(float4(ndc, prev_params.x, 1.0), to_drawn);
            const float2 uv_far  = (fc_far.xy  / max(fc_far.w,  1e-6)) * float2(0.5, -0.5) + 0.5;
            const float2 uv_near = (fc_near.xy / max(fc_near.w, 1e-6)) * float2(0.5, -0.5) + 0.5;
            const float2 uv_scr_p = (float2(p.xy) + 0.5) / size;
            const float e_far  = min(min(uv_far.x,  1.0 - uv_far.x)  * size.x, min(uv_far.y,  1.0 - uv_far.y)  * size.y);
            const float e_near = min(min(uv_near.x, 1.0 - uv_near.x) * size.x, min(uv_near.y, 1.0 - uv_near.y) * size.y);
            const float max_shift_px = max(length((uv_far - uv_scr_p) * size), length((uv_near - uv_scr_p) * size));
            bool maybe_need_prev = (fc_far.w <= 1e-6 || fc_near.w <= 1e-6 || min(e_far, e_near) < 8.0);
            if (!maybe_need_prev && max_shift_px >= 0.65) {
                // Fast check whether Frame N's source point (along the depth ray) touched a canopy bar / cockpit edge
                // (skipped on < 0.65 px steady-flight shifts where nothing was pulled out from behind a canopy bar):
                const float ray_px = length((uv_near - uv_far) * size);
                float hit_a = cockpit_layer.SampleLevel(s_linear, uv_far, 0).a;
                if (hit_a <= 0.005 && ray_px > 1.5) {
                    const float2 uv_mid = 0.5 * (uv_far + uv_near);
                    hit_a = max(cockpit_layer.SampleLevel(s_linear, uv_near, 0).a,
                                cockpit_layer.SampleLevel(s_linear, uv_mid, 0).a);
                }
                if (hit_a <= 0.005) {
                    const float2 h4 = 4.0 * px_step;
                    hit_a = max(max(cockpit_layer.SampleLevel(s_linear, uv_far + float2( h4.x, 0), 0).a,
                                    cockpit_layer.SampleLevel(s_linear, uv_far + float2(-h4.x, 0), 0).a),
                                max(cockpit_layer.SampleLevel(s_linear, uv_far + float2(0,  h4.y), 0).a,
                                    cockpit_layer.SampleLevel(s_linear, uv_far + float2(0, -h4.y), 0).a));
                }
                maybe_need_prev = hit_a > 0.005;
            }
            [branch] if (maybe_need_prev) {
                float z_est = 0.99999;
                float2 uvp = float2(-1.0, -1.0);
                bool uvp_ok = false;
                float reproj_err = 999.0;
                [unroll] for (int it = 0; it < 3; ++it) {
                    float4 fp = mul(float4(ndc, z_est, 1.0), to_prev_drawn);
                    if (fp.w <= 1e-6) { uvp_ok = false; break; }
                    float2 pndc = fp.xy / fp.w;
                    uvp = pndc * float2(0.5, -0.5) + 0.5;
                    if (any(uvp < 0.0) || any(uvp > 1.0)) { uvp_ok = false; break; }
                    uvp_ok = true;
                    float dp = prev_depth.SampleLevel(s_point, uvp, 0);
                    float4 pt = mul(float4(pndc, dp, 1.0), from_prev_drawn);
                    if (pt.w > 1e-6) {
                        z_est = saturate(pt.z / pt.w);
                        reproj_err = length((pt.xy / pt.w - ndc) * 0.5 * size);
                    }
                }
                if (!uvp_ok || reproj_err > 6.0) {
                    float4 fp0 = mul(float4(ndc, 0.99999, 1.0), to_prev_drawn);
                    if (fp0.w > 1e-6) {
                        uvp = (fp0.xy / fp0.w) * float2(0.5, -0.5) + 0.5;
                        uvp_ok = all(uvp >= 0.0) && all(uvp <= 1.0);
                        z_est = 0.99999;
                    } else {
                        uvp_ok = false;
                    }
                }
                if (uvp_ok) {
                    float4 fc = mul(float4(ndc, z_est, 1.0), to_drawn);
                    float edge_c = -100.0;
                    float2 uvc = float2(-1.0, -1.0);
                    if (fc.w > 1e-6) {
                        uvc = (fc.xy / fc.w) * float2(0.5, -0.5) + 0.5;
                        edge_c = min(min(uvc.x, 1.0 - uvc.x) * size.x, min(uvc.y, 1.0 - uvc.y) * size.y);
                    }
                    const float w_edge = 1.0 - smoothstep(1.5, 5.5, edge_c);
                    float w_occ = 0.0;
                    if (edge_c >= 0.0) {
                        // Detect Frame N's +/-3px near_cockpit halo where worldOut used worldHdr instead of tinted preHud:
                        const float2 r3 = 3.5 * px_step;
                        const float2 r2 = 2.5 * px_step;
                        float c_occ = cockpit_layer.SampleLevel(s_linear, uvc, 0).a;
                        c_occ = max(c_occ, cockpit_layer.SampleLevel(s_linear, uvc + float2( r3.x,  0.0), 0).a);
                        c_occ = max(c_occ, cockpit_layer.SampleLevel(s_linear, uvc + float2(-r3.x,  0.0), 0).a);
                        c_occ = max(c_occ, cockpit_layer.SampleLevel(s_linear, uvc + float2( 0.0,  r3.y), 0).a);
                        c_occ = max(c_occ, cockpit_layer.SampleLevel(s_linear, uvc + float2( 0.0, -r3.y), 0).a);
                        c_occ = max(c_occ, cockpit_layer.SampleLevel(s_linear, uvc + float2( r2.x,  r2.y), 0).a);
                        c_occ = max(c_occ, cockpit_layer.SampleLevel(s_linear, uvc + float2(-r2.x,  r2.y), 0).a);
                        c_occ = max(c_occ, cockpit_layer.SampleLevel(s_linear, uvc + float2( r2.x, -r2.y), 0).a);
                        c_occ = max(c_occ, cockpit_layer.SampleLevel(s_linear, uvc + float2(-r2.x, -r2.y), 0).a);
                        w_occ = smoothstep(0.01, 0.25, c_occ);
                    }
                    if (max(w_edge, w_occ) > 0.001) {
                        const float edge_p = min(min(uvp.x, 1.0 - uvp.x) * size.x, min(uvp.y, 1.0 - uvp.y) * size.y);
                        const float w_prev_in = smoothstep(0.0, 2.0, edge_p);
                        float w_prev_clear = 1.0;
                        if (w_occ > w_edge) {
                            const float2 r3 = 3.5 * px_step;
                            float p_occ = prev_cockpit.SampleLevel(s_linear, uvp, 0).a;
                            p_occ = max(p_occ, prev_cockpit.SampleLevel(s_linear, uvp + float2( r3.x,  0.0), 0).a);
                            p_occ = max(p_occ, prev_cockpit.SampleLevel(s_linear, uvp + float2(-r3.x,  0.0), 0).a);
                            p_occ = max(p_occ, prev_cockpit.SampleLevel(s_linear, uvp + float2( 0.0,  r3.y), 0).a);
                            p_occ = max(p_occ, prev_cockpit.SampleLevel(s_linear, uvp + float2( 0.0, -r3.y), 0).a);
                            w_prev_clear = 1.0 - smoothstep(0.02, 0.30, p_occ);
                        }
                        prev_fill = max(w_edge * w_prev_in, w_occ * w_prev_in * w_prev_clear);
                        if (prev_fill > 0.001) {
                            const float3 pc = prev_color.SampleLevel(s_linear, uvp, 0).rgb;
                            c.rgb = lerp(c.rgb, pc, prev_fill);
                        }
                    }
                }
            }
        }
        if (prev_fill < 0.99) {
            [branch] if ((mask_flags & 16) && proj_params.z > 0.5 && strength > 0.01) {
                const float4 fc0 = mul(float4(ndc, 0.99999, 1.0), to_drawn);
                if (fc0.w > 1e-6) {
                    const float2 uv0 = (fc0.xy / fc0.w) * float2(0.5, -0.5) + 0.5;
                    const float2 uv_scr = (float2(p.xy) + 0.5) / size;
                    const float e0 = min(min(uv0.x, 1.0 - uv0.x) * size.x, min(uv0.y, 1.0 - uv0.y) * size.y);
                    const float shift_px = length((uv0 - uv_scr) * size);
                    // Feather cleanly over Latewarp's inner 1.5..5.5 px border halo ONLY on borders shifted by warping.
                    float w_edge_infill = (e0 <= 0.0) ? 1.0 : ((1.0 - smoothstep(1.5, 5.5, e0)) * smoothstep(1.0, 3.0, shift_px));
                    w_edge_infill *= (1.0 - prev_fill);
                    [branch] if (w_edge_infill > 0.001) {
                        const float3 inf = world_edge_infill(fc0, c.rgb);
                        c.rgb = lerp(c.rgb, inf, w_edge_infill);
                    }
                }
            } else {
                const float3 smeared = edge_smear(p.xy, c.rgb);
                c.rgb = lerp(smeared, c.rgb, prev_fill);
            }
        }
    }

    // V8: 4-Layer XR Compositor (bit 16 in mask_flags):
    [branch] if (mask_flags & 16) {
        c.rgb = saturate(cp_layer.rgb + (1.0 - cp_layer.a) * c.rgb);
        const float4 fw = mul(float4(ndc, 0.5, 1.0), to_drawn_hud);
        if (fw.w > 1e-6) {
            const float2 uv_w = (fw.xy / fw.w) * float2(0.5, -0.5) + 0.5;
            if (all(uv_w >= 0.0) && all(uv_w <= 1.0)) {
                const float4 wh = world_hud_layer.SampleLevel(s_linear, uv_w, 0);
                c.rgb = saturate(wh.rgb + (1.0 - wh.a) * c.rgb);
            }
        }
    }
    if (mask_flags & 4) {
        float4 layer = ui.Load(p);
        c.rgb = saturate(layer.rgb + (1 - layer.a) * c.rgb);
    }
    const float peak = max(1.0, max(c.r, max(c.g, c.b)));
    if (debug_view == 1) c.rgb = lerp(c.rgb, float3(1, 0, 1) * peak, 0.6 * ui.Load(p).a);
    else if (debug_view == 2) c.rgb = lerp(c.rgb, float3(0, 1, 0) * peak, 0.6 * mask.Load(p).r);
    if (convert == 1)
    {
        const float3x3 bt2020_to_bt709 = float3x3(1.6605, -0.5876, -0.0728, -0.1246, 1.1329, -0.0083, -0.0182, -0.1006, 1.1187);
        c.rgb = mul(bt2020_to_bt709, pq_to_nits(c.rgb)) / 80.0;
    }
    else if (convert == 2)
    {
        c.rgb = srgb_to_linear(c.rgb);
    }
    return float4(c.rgb, 1.0);
}
)hlsl";

// v0.10.0 Phase 1: Owned vendor-agnostic HLSL Layer-1 6-DoF depth-guided warper (replaces NVIDIA Latewarp).
// O(1)-in-airspeed 2-pass architecture matching NVIDIA Latewarp's computational cost (~0.20-0.28 ms at 2560x1600):
//   Pass 5a (kLayer1Seed, half-res): forward-projects 2x2 min source depth into target-space R32_UINT Z-buffer
//            via InterlockedMin (zero sky writes, zero raymarching, O(1) independent of aircraft speed).
//   Pass 5b (kLayer1Warp, full-res): reads 2x2 min target depth seed, takes 1-tap bilinear on pure sky, or
//            2-tap exact inverse fixed-point refinement locked onto the front-most surface + background-preferring
//            disocclusion fallback + 5-tap clamped Catmull-Rom.
#define R2W_CS_SEED_RS                                                                                         \
    "#define RS \"RootConstants(num32BitConstants=8, b0), CBV(b1, flags = DATA_VOLATILE), "                    \
    "DescriptorTable(SRV(t0, numDescriptors=1)), DescriptorTable(UAV(u0, numDescriptors=1)), "                 \
    "StaticSampler(s0, filter=FILTER_MIN_MAG_MIP_POINT, addressU=TEXTURE_ADDRESS_CLAMP, "                      \
    "addressV=TEXTURE_ADDRESS_CLAMP)\"\n"

#define R2W_CS_WARP_RS                                                                                         \
    "#define RS \"RootConstants(num32BitConstants=8, b0), CBV(b1, flags = DATA_VOLATILE), "                    \
    "DescriptorTable(SRV(t0, numDescriptors=5)), DescriptorTable(UAV(u0, numDescriptors=1)), "                 \
    "StaticSampler(s0, filter=FILTER_MIN_MAG_LINEAR_MIP_POINT, addressU=TEXTURE_ADDRESS_CLAMP, "               \
    "addressV=TEXTURE_ADDRESS_CLAMP), "                                                                        \
    "StaticSampler(s1, filter=FILTER_MIN_MAG_MIP_POINT, addressU=TEXTURE_ADDRESS_CLAMP, "                      \
    "addressV=TEXTURE_ADDRESS_CLAMP)\"\n"

constexpr const char* kLayer1Seed = R2W_CS_SEED_RS R"hlsl(
cbuffer Params : register(b0) {
    uint2 full_size;
    float z_min_world;
    uint flags;
    uint2 seed_size;
    uint2 pad;
};
cbuffer Cameras : register(b1) {
    row_major float4x4 to_drawn;
    row_major float4x4 from_drawn;
};
Texture2D<float>  src_depth : register(t0);
RWTexture2D<uint> dst_seed  : register(u0);
SamplerState s_point : register(s0);

[RootSignature(RS)]
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= seed_size)) return;
    if ((flags & 4u) == 0u) return;

    // Uniform pure-rotation early-out (0 memory traffic when parked / eye == 0)
    const float2 fsize = float2(full_size);
    const float4 cf0 = mul(float4(0.5, 0.5, 0.99999, 1.0), to_drawn);
    const float4 cn0 = mul(float4(0.5, 0.5, clamp(z_min_world, 0.05, 0.999), 1.0), to_drawn);
    if (cf0.w > 1e-5 && cn0.w > 1e-5) {
        const float2 dpx = ((cn0.xy / cn0.w) - (cf0.xy / cf0.w)) * 0.5 * fsize;
        if (dot(dpx, dpx) < 0.04) return;
    }

    const float2 fseed = float2(seed_size);
    const float2 uv_src = (float2(id.xy) + 0.5) / fseed;
    const float4 d4 = src_depth.GatherRed(s_point, uv_src);
    const float d = min(min(d4.x, d4.y), min(d4.z, d4.w));
    if (d >= 0.99995) return;  // Sky: leave cleared at 1.0f with zero atomic writes

    const float2 ndc_src = uv_src * float2(2.0, -2.0) + float2(-1.0, 1.0);
    const float4 pt = mul(float4(ndc_src, d, 1.0), from_drawn);
    if (pt.w <= 1e-5) return;

    const float2 uv_tgt = (pt.xy / pt.w) * float2(0.5, -0.5) + 0.5;
    if (any(uv_tgt < 0.0) || any(uv_tgt >= 1.0)) return;

    const uint2 q = min(uint2(uv_tgt * fseed), seed_size - 1u);
    const uint zt_u = asuint(saturate(pt.z / pt.w));
    InterlockedMin(dst_seed[q], zt_u);
}
)hlsl";

constexpr const char* kLayer1Warp = R2W_CS_WARP_RS R"hlsl(
cbuffer Params : register(b0) {
    uint2 size;
    float z_min_world;
    uint flags;          // bit0=has_ui, bit1=has_mask, bit2=use_depth, bit3=has_seed
    uint2 seed_size;
    uint2 pad;
};
cbuffer Cameras : register(b1) {
    row_major float4x4 to_drawn;
    row_major float4x4 from_drawn;
};
Texture2D<float4> src_color : register(t0);
Texture2D<float>  src_depth : register(t1);
Texture2D<float4> src_ui    : register(t2);
Texture2D<float>  src_mask  : register(t3);
Texture2D<uint>   src_seed  : register(t4);
RWTexture2D<float4> dst_out : register(u0);
SamplerState s_linear : register(s0);
SamplerState s_point  : register(s1);

bool clip_ineq(float a, float b, inout float t0, inout float t1)
{
    if (abs(b) < 1e-8) return a >= 0.0;
    const float r = -a / b;
    if (b > 0.0) t0 = max(t0, r);
    else         t1 = min(t1, r);
    return t0 <= t1;
}

float3 sample_sharp_clamped(float2 uv, float2 fsize, int2 hi)
{
    const float2 inv_size = 1.0 / fsize;
    const float2 tex_pos = uv * fsize - 0.5;
    const float2 fl = floor(tex_pos);
    const float2 f = tex_pos - fl;
    if (max(abs(f.x), abs(f.y)) < 1e-3) {
        const int2 p = clamp(int2(fl), int2(0, 0), hi);
        return src_color.Load(int3(p, 0)).rgb;
    }

    const float2 tc1 = fl + 0.5;
    const float2 f2 = f * f;
    const float2 f3 = f2 * f;
    const float2 w0 = f2 - 0.5 * (f3 + f);
    const float2 w1 = 1.5 * f3 - 2.5 * f2 + 1.0;
    const float2 w3 = 0.5 * (f3 - f2);
    const float2 w2 = 1.0 - w0 - w1 - w3;

    const float2 s0 = w0;
    const float2 s1 = w1 + w2;
    const float2 s2 = w3;

    const float2 t0 = clamp((tc1 - 1.0) * inv_size, 0.5 * inv_size, 1.0 - 0.5 * inv_size);
    const float2 t1 = clamp((tc1 + w2 / max(s1, 1e-5)) * inv_size, 0.5 * inv_size, 1.0 - 0.5 * inv_size);
    const float2 t2 = clamp((tc1 + 2.0) * inv_size, 0.5 * inv_size, 1.0 - 0.5 * inv_size);

    const float w_top = s1.x * s0.y;
    const float w_lft = s0.x * s1.y;
    const float w_ctr = s1.x * s1.y;
    const float w_rgt = s2.x * s1.y;
    const float w_bot = s1.x * s2.y;
    const float w_sum = w_top + w_lft + w_ctr + w_rgt + w_bot;

    const float3 c_top = src_color.SampleLevel(s_linear, float2(t1.x, t0.y), 0).rgb;
    const float3 c_lft = src_color.SampleLevel(s_linear, float2(t0.x, t1.y), 0).rgb;
    const float3 c_ctr = src_color.SampleLevel(s_linear, float2(t1.x, t1.y), 0).rgb;
    const float3 c_rgt = src_color.SampleLevel(s_linear, float2(t2.x, t1.y), 0).rgb;
    const float3 c_bot = src_color.SampleLevel(s_linear, float2(t1.x, t2.y), 0).rgb;

    float3 cr = (c_top * w_top + c_lft * w_lft + c_ctr * w_ctr + c_rgt * w_rgt + c_bot * w_bot) / max(w_sum, 1e-5);
    const float3 c_min = min(c_ctr, min(min(c_top, c_bot), min(c_lft, c_rgt)));
    const float3 c_max = max(c_ctr, max(max(c_top, c_bot), max(c_lft, c_rgt)));
    return clamp(cr, c_min, c_max);
}

[RootSignature(RS)]
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= size)) return;
    const float2 fsize = float2(size);
    const int2 hi = int2(size) - 1;

    // Optional legacy no-warp mask (only active in non-4-layer / in-band mode)
    [branch] if ((flags & 2u) != 0u && src_mask.Load(int3(id.xy, 0)) >= 0.5) {
        float3 col = src_color.Load(int3(id.xy, 0)).rgb;
        if ((flags & 1u) != 0u) {
            const float4 u = src_ui.Load(int3(id.xy, 0));
            col = saturate(u.rgb + (1.0 - u.a) * col);
        }
        dst_out[id.xy] = float4(col, 1.0);
        return;
    }

    const float2 uv_scr = (float2(id.xy) + 0.5) / fsize;
    const float2 ndc = uv_scr * float2(2.0, -2.0) + float2(-1.0, 1.0);
    const float z_far = 0.99999;

    const float4 c_far = mul(float4(ndc, z_far, 1.0), to_drawn);
    if (c_far.w <= 1e-5) {
        dst_out[id.xy] = float4(src_color.Load(int3(id.xy, 0)).rgb, 1.0);
        return;
    }

    const float2 uv_far = (c_far.xy / c_far.w) * float2(0.5, -0.5) + 0.5;
    float2 best_uv = uv_far;
    bool is_sky = false;

    [branch] if ((flags & 4u) != 0u) {
        const float z_near = clamp(z_min_world, 0.05, 0.999);
        const float4 c_near_raw = mul(float4(ndc, z_near, 1.0), to_drawn);
        const float4 dc = c_near_raw - c_far;
        float t_max = 1.0;
        const float w_min = max(0.05, 0.05 * c_far.w);
        if (c_near_raw.w < w_min && dc.w < -1e-6) {
            t_max = saturate((w_min - c_far.w) / dc.w);
        }
        const float4 c_near = c_far + t_max * dc;
        const float2 uv_near = (c_near.xy / max(c_near.w, 1e-5)) * float2(0.5, -0.5) + 0.5;
        const float ray_px = length((uv_near - uv_far) * fsize);

        [branch] if (ray_px >= 0.25) {
            float z_seed = z_far;
            [branch] if ((flags & 8u) != 0u && all(seed_size > 0u)) {
                // 2x2 min lookup on half-res forward-splatted target depth (closes any 1-texel stretch gaps
                // and guarantees seeding on the front-most foreground occluder in O(1) time).
                const uint4 s4 = src_seed.GatherRed(s_point, uv_scr);
                const uint s_min = min(min(s4.x, s4.y), min(s4.z, s4.w));
                z_seed = asfloat(s_min);
            }

            [branch] if (z_seed >= 0.99995 && (flags & 8u) != 0u) {
                // Pure sky: zero foreground geometry landed anywhere within 4x4 full-res pixels!
                // Verify 1 tap at uv_far (handles any out-of-frame border sky cleanly).
                if (all(uv_far >= 0.0) && all(uv_far <= 1.0)) {
                    const float ds0 = src_depth.SampleLevel(s_point, uv_far, 0);
                    if (ds0 >= 0.9999) {
                        is_sky = true;
                        best_uv = uv_far;
                    } else {
                        // Rare border/disocclusion case where uv_far hit foreground: refine once from ds0
                        const float4 p0 = mul(float4(c_far.xy / c_far.w, ds0, 1.0), from_drawn);
                        if (p0.w > 1e-5) {
                            const float4 c1 = mul(float4(ndc, saturate(p0.z / p0.w), 1.0), to_drawn);
                            if (c1.w > 1e-5) {
                                const float2 uv1 = (c1.xy / c1.w) * float2(0.5, -0.5) + 0.5;
                                if (all(uv1 >= 0.0) && all(uv1 <= 1.0)) best_uv = uv1;
                            }
                        }
                    }
                }
            } else {
                // O(1) Guided Inverse Refinement: 2 fixed-point iterations seeded at front-most z_seed
                float best_err = 1e6;
                float best_zt = z_far;
                float z_cur = z_seed;
                [unroll] for (int it = 0; it < 3; ++it) {
                    const float4 cs = mul(float4(ndc, z_cur, 1.0), to_drawn);
                    if (cs.w <= 1e-5) break;
                    const float2 ns = cs.xy / cs.w;
                    const float2 uvs = ns * float2(0.5, -0.5) + 0.5;
                    if (any(uvs < 0.0) || any(uvs > 1.0)) break;
                    const float ds = src_depth.SampleLevel(s_point, uvs, 0);
                    if (ds >= 0.99995) {
                        // Seed came from a nearby silhouette neighbor; this exact pixel is actually sky!
                        if (best_err > 1.0) {
                            best_err = 0.0;
                            best_zt = z_far;
                            best_uv = uv_far;
                            is_sky = true;
                        }
                        break;
                    }
                    const float4 pt = mul(float4(ns, ds, 1.0), from_drawn);
                    if (pt.w <= 1e-5) break;
                    const float zt = saturate(pt.z / pt.w);
                    const float err = length((pt.xy / pt.w - ndc) * 0.5 * fsize);
                    if (err < best_err) {
                        best_err = err;
                        best_zt = zt;
                        best_uv = uvs;
                    }
                    z_cur = zt;
                    if (err < 0.05) break;
                }

                // If seeded refinement did not lock onto a surface (disoccluded strip behind foreground silhouette
                // or pixel just outside a foreground edge), check background at z_far and fallback to farthest depth.
                [branch] if (best_err > 1.75) {
                    is_sky = false;
                    if (all(uv_far >= 0.0) && all(uv_far <= 1.0)) {
                        const float dsf = src_depth.SampleLevel(s_point, uv_far, 0);
                        if (dsf >= 0.99995) {
                            best_err = 0.0;
                            best_uv = uv_far;
                            is_sky = true;
                        } else {
                            const float4 pf = mul(float4(c_far.xy / c_far.w, dsf, 1.0), from_drawn);
                            if (pf.w > 1e-5) {
                                const float ztf = saturate(pf.z / pf.w);
                                const float4 cf2 = mul(float4(ndc, ztf, 1.0), to_drawn);
                                if (cf2.w > 1e-5) {
                                    const float2 nf2 = cf2.xy / cf2.w;
                                    const float2 uvf2 = nf2 * float2(0.5, -0.5) + 0.5;
                                    if (all(uvf2 >= 0.0) && all(uvf2 <= 1.0)) {
                                        const float dsf2 = src_depth.SampleLevel(s_point, uvf2, 0);
                                        const float4 pf2 = mul(float4(nf2, dsf2, 1.0), from_drawn);
                                        if (pf2.w > 1e-5) {
                                            const float errf = length((pf2.xy / pf2.w - ndc) * 0.5 * fsize);
                                            if (errf < best_err) {
                                                best_err = errf;
                                                best_uv = uvf2;
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }

                    // Disocclusion guard (<0.3% of pixels): prefer farthest background depth along clipped ray
                    [branch] if (best_err > 2.0) {
                        float t_lo = 0.0;
                        float t_hi = t_max;
                        bool vis = true;
                        vis = vis && clip_ineq(c_far.w + c_far.x, dc.w + dc.x, t_lo, t_hi);
                        vis = vis && clip_ineq(c_far.w - c_far.x, dc.w - dc.x, t_lo, t_hi);
                        vis = vis && clip_ineq(c_far.w + c_far.y, dc.w + dc.y, t_lo, t_hi);
                        vis = vis && clip_ineq(c_far.w - c_far.y, dc.w - dc.y, t_lo, t_hi);
                        if (vis && t_lo <= t_hi) {
                            float max_d = -1.0;
                            float2 bg_uv = uv_far;
                            [unroll] for (int di = 0; di <= 4; ++di) {
                                const float td = lerp(t_lo, t_hi, float(di) * 0.25);
                                const float4 cd = c_far + td * dc;
                                const float2 uvd = (cd.xy / cd.w) * float2(0.5, -0.5) + 0.5;
                                const float dd = src_depth.SampleLevel(s_point, uvd, 0);
                                if (dd > max_d) {
                                    max_d = dd;
                                    bg_uv = uvd;
                                }
                            }
                            if (max_d > 0.0) {
                                const float4 cb = mul(float4(ndc, saturate(max_d), 1.0), to_drawn);
                                if (cb.w > 1e-5) {
                                    const float2 uvb = (cb.xy / cb.w) * float2(0.5, -0.5) + 0.5;
                                    best_uv = (all(uvb >= 0.0) && all(uvb <= 1.0)) ? uvb : bg_uv;
                                } else {
                                    best_uv = bg_uv;
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    const float2 uv_clamped = clamp(best_uv, 0.5 / fsize, 1.0 - 0.5 / fsize);
    float3 out_col = is_sky
        ? src_color.SampleLevel(s_linear, uv_clamped, 0).rgb
        : sample_sharp_clamped(uv_clamped, fsize, hi);

    [branch] if ((flags & 1u) != 0u) {
        const float4 u = src_ui.Load(int3(id.xy, 0));
        out_col = saturate(u.rgb + (1.0 - u.a) * out_col);
    }
    dst_out[id.xy] = float4(out_col, 1.0);
}
)hlsl";

#undef R2W_CS_RS
#undef R2W_CS_RS_5SRV
#undef R2W_CS_SEED_RS
#undef R2W_CS_WARP_RS

}  // namespace r2w::shaders
