#ifndef NATIVE_RADIANCE_RECONSTRUCTION_HLSLI
#define NATIVE_RADIANCE_RECONSTRUCTION_HLSLI

// Four independently reconstructed lighting lobes and guides survive into history;
// material weights, optical transmission, emission and atmosphere remain current-frame.
struct NativeRadianceSample
{
    NativeRadiance lighting;
    uint2 identity;
    float distance;
    float2 motion;
    uint age;
    bool temporalEligible, isEffect;
};

uint PackHalf2(float2 v)
{
    return f32tof16(v.x) | (f32tof16(v.y) << 16u);
}

float2 UnpackHalf2(uint v)
{
    return float2(f16tof32(v & 65535u), f16tof32(v >> 16u));
}

uint PackNativeGuide(float3 normal, float roughness)
{
    const uint3 q = uint3(round(saturate(normal * 0.5f + 0.5f) * 255.0f));
    return q.x | (q.y << 8u) | (q.z << 16u) | (uint(round(saturate(roughness) * 255.0f)) << 24u);
}

float3 GetNativeSignal(NativeRadiance r, uint signal)
{
    if (signal == 0u) return r.direct;
    if (signal == 1u) return r.directSpecular;
    if (signal == 2u) return r.indirect;
    return r.reflected;
}

void SetNativeSignal(inout NativeRadiance r, uint signal, float3 value)
{
    if (signal == 0u) r.direct = value;
    else if (signal == 1u) r.directSpecular = value;
    else if (signal == 2u) r.indirect = value;
    else r.reflected = value;
}

uint NativeSampleState(NativeRadianceSample s)
{
    return (f32tof16(s.lighting.reflectionDistance) << 16u) | (s.lighting.sampleMask << 8u) | (s.temporalEligible ? 4096u : 0u) | (s.isEffect ? 8192u : 0u) | s.age;
}

void DecodeNativeGuide(inout NativeRadianceSample s, uint4 guide, uint state)
{
    s.lighting.normal = SafeNormal(float3(guide.x & 255u, (guide.x >> 8u) & 255u, (guide.x >> 16u) & 255u) / 127.5f - 1.0f, 0.0f);
    s.lighting.roughness = float(guide.x >> 24u) / 255.0f;
    s.identity = guide.yz;
    s.distance = asfloat(guide.w);
    s.age = state & 255u;
    s.temporalEligible = (state & 4096u) != 0u;
    s.isEffect = (state & 8192u) != 0u;
    s.lighting.sampleMask = (state >> 8u) & 15u;
    s.lighting.reflectionDistance = f16tof32(state >> 16u);
}

void StoreNativeHistory(RWByteAddressBuffer target, uint address, NativeRadianceSample s)
{
    target.Store4(address, uint4(PackRadiance(s.lighting.direct), PackRadiance(s.lighting.directSpecular),
        PackRadiance(s.lighting.indirect), PackRadiance(s.lighting.reflected)));
    target.Store4(address + 16u, uint4(PackNativeGuide(s.lighting.normal, s.lighting.roughness), s.identity, asuint(s.distance)));
    target.Store(address + 32u, NativeSampleState(s));
}

NativeRadianceSample LoadNativeHistory(RWByteAddressBuffer source, uint address)
{
    const uint4 a = source.Load4(address);
    NativeRadianceSample s = (NativeRadianceSample)0;
    [unroll] for (uint i = 0u; i < 4u; ++i) SetNativeSignal(s.lighting, i, UnpackRadiance(a[i]));
    DecodeNativeGuide(s, source.Load4(address + 16u), source.Load(address + 32u));
    return s;
}

uint NativeRadianceAddress(uint2 pixel)
{
    return (pixel.x + pixel.y * Size.x) * kNativeRawGuideBytes;
}

uint2 NativeSignalExtent(uint signal)
{
    uint2 extent = Size;
    const uint layout = NativeSignalLayout(signal);
    if ((layout & 2u) != 0u) extent = (extent + 1u) >> 1u;
    if ((layout & 1u) != 0u) extent.x = (extent.x + 1u) >> 1u;
    return extent;
}

uint NativeSignalAddress(uint2 pixel, uint signal)
{
    uint address = Size.x * Size.y * kNativeRawGuideBytes;
    [unroll] for (uint i = 0u; i < 4u; ++i)
    {
        if (i >= signal) break;
        const uint2 extent = NativeSignalExtent(i);
        address += extent.x * extent.y * 4u;
    }
    const uint layout = NativeSignalLayout(signal);
    if ((layout & 2u) != 0u) pixel >>= 1u;
    if ((layout & 1u) != 0u) pixel.x >>= 1u;
    return address + 4u * (pixel.x + pixel.y * NativeSignalExtent(signal).x);
}

uint NativeHistoryAddress(uint2 pixel)
{
    return (pixel.x + pixel.y * Size.x) * kNativeRadianceHistoryRecordBytes;
}

NativeRadianceSample LoadNativeRaw(uint2 pixel)
{
    const uint address = NativeRadianceAddress(pixel);
    NativeRadianceSample s = (NativeRadianceSample)0;
    const uint4 a = RawRadiance.Load4(address + 16u);
    const uint4 b = RawRadiance.Load4(address + 32u);
    DecodeNativeGuide(s, RawRadiance.Load4(address), a.x);
    [unroll] for (uint i = 0u; i < 4u; ++i)
        if ((s.lighting.sampleMask & (1u << i)) != 0u)
            SetNativeSignal(s.lighting, i, UnpackRadiance(RawRadiance.Load(NativeSignalAddress(pixel, i))));
    const uint composition = RawRadiance.Load(address + kNativeCompositionOffset);
    DecodeNativeComposition(s.lighting, uint4(composition, a.yzw), b);
    // Only the current-frame record uses the skin tag. History retains
    // the same four unfiltered lobes and never stores diffusion output.
    if ((a.x & 0x4000u) != 0u)
    {
        s.lighting.skinGuide = a.y;
        s.lighting.skinDepth = asfloat(b.z);
        s.lighting.transmitted = 0.0f;
        s.lighting.transmittedWeight = 0.0f;
    }
    s.motion = UnpackHalf2(b.w);
    return s;
}

void StoreNativeRawRadiance(uint2 pixel, PrimaryPayload hit, NativeRadiance radiance, float3 guides, float viewDepth)
{
    NativeRadianceSample s = (NativeRadianceSample)0;
    s.lighting = radiance;
    s.distance = hit.distance;
    s.motion = guides.xy;
    NativeGeometrySurface surface;
    uint primitive, firstVertex, indexBuffer;
    if (hit.distance >= 0.0f &&
        ResolveSurface(hit, surface, primitive, firstVertex, indexBuffer) &&
        any(uint2(surface.stableIdentityLow, surface.stableIdentityHigh) != 0u))
    {
        s.identity = uint2(surface.stableIdentityLow, surface.stableIdentityHigh) ^
            (uint2(surface.materialIdentityLow, surface.materialIdentityHigh) * 0x9e3779b9u);
        s.age = 1u;
        s.isEffect = surface.materialKind == MaterialEffect;
        s.temporalEligible = !s.isEffect && guides.z < 0.5f;
    }
    const uint address = NativeRadianceAddress(pixel);
    RawRadiance.Store4(address, uint4(PackNativeGuide(radiance.normal, radiance.roughness), s.identity, asuint(s.distance)));
    // Opaque skin owns no destination ray. Its otherwise unused transmission
    // lanes carry RGB8, diffusion amount and profile, plus linear view depth.
    const bool skin = radiance.skinGuide != 0u && isfinite(viewDepth) && viewDepth > 0.0f;
    RawRadiance.Store4(address + 16u, uint4(NativeSampleState(s) | (skin ? 0x4000u : 0u),
        skin ? radiance.skinGuide : PackRadiance(radiance.transmitted), PackRadiance(radiance.emission), PackRadiance(radiance.atmosphere)));
    RawRadiance.Store4(address + 32u, uint4(PackRadiance(radiance.indirectWeight), PackRadiance(radiance.reflectedWeight),
        skin ? asuint(viewDepth) : PackRadiance(radiance.transmittedWeight), PackHalf2(s.motion)));
    RawRadiance.Store(address + kNativeCompositionOffset, f32tof16(radiance.transmittance) |
        (uint(round(saturate(radiance.blendOpacity) * 255.0f)) << 16u) | (radiance.blendCode << 24u));
    [unroll] for (uint i = 0u; i < 4u; ++i)
        if ((radiance.sampleMask & (1u << i)) != 0u)
            RawRadiance.Store(NativeSignalAddress(pixel, i), PackRadiance(GetNativeSignal(radiance, i)));
}

bool CompatibleNativeSamples(NativeRadianceSample current, NativeRadianceSample candidate, float relativeDepth)
{
    return current.age != 0u && candidate.age != 0u &&
        all(current.identity == candidate.identity) &&
        dot(current.lighting.normal, candidate.lighting.normal) > 0.85f &&
        abs(current.lighting.roughness - candidate.lighting.roughness) < 0.15f &&
        abs(current.distance - candidate.distance) < max(2.0f, current.distance * relativeDepth);
}

bool CompatibleReflection(NativeRadianceSample a, NativeRadianceSample b)
{
    const float da = a.lighting.reflectionDistance, db = b.lighting.reflectionDistance;
    if (da < 0.0f || db < 0.0f)
        return da == -1.0f && db == -1.0f;
    return abs(da - db) < max(4.0f, da * 0.15f);
}

#ifdef NATIVE_AMD_APPLY
void RecoverAmdPixel(uint2 pixel)
{
    const uint4 visibility = Visibility[pixel.x + pixel.y * Size.x];
    PrimaryPayload hit = { visibility.x, visibility.y, visibility.z, asfloat(visibility.w) };
    RayDesc ray;
    float3 origin;
    if (hit.distance < 0.0f || !BuildNativePrimaryRay(pixel, Size, InverseProjection, InverseView,
        PositionAdjust, ProjectionMode, ray, origin)) return;
    const float3 p = ray.Origin + ray.Direction * hit.distance;
    const MaterialSample m = EvaluateMaterial(hit, -ray.Direction, p, true, true, pixel, (NativeRayDifferential)0);
    float distance;
    MarkCachePixel(pixel, float3(1.0f, 0.04f, 0.02f));
    RawRadiance.Store(NativeSignalAddress(pixel, 2u), PackRadiance(SampleDiffuse(m, p, pixel, distance, false)));
}

[shader("raygeneration")]
void ApplyAmdCacheRayGen()
{
    const uint2 pixel = DispatchRaysIndex().xy;
    if (any(pixel >= Size)) return;
    const uint address = (pixel.x + pixel.y * Size.x) * 20u;
    const uint4 mapping = AmdPixelMapping.Load4(address);
    if (mapping.x == 0xffffffffu) return;
    const bool hasPrediction = RRSignalMask != 0u && mapping.x < Size.x * Size.y;
    // Root word b1 contains prediction validity only during this pass.
    // Failed inference and a bad per-pixel estimate use one DXR recovery site.
    float3 estimate = 0.0f;
    const float3 original = asfloat(mapping.yzw);
    const float weight = asfloat(AmdPixelMapping.Load(address + 16u));
    [branch] if (hasPrediction)
        estimate = asfloat(AmdPredictionOutput.Load3(mapping.x * 12u));
    if (!hasPrediction || !all(isfinite(estimate)) || any(estimate < 0.0f) || !isfinite(weight))
    {
        RecoverAmdPixel(pixel);
        return;
    }
    const uint raw = NativeSignalAddress(pixel, 2u);
    const float3 current = UnpackRadiance(RawRadiance.Load(raw));
    // Replace just the queried secondary sample and keep its existing path throughput.
    const float3 delta = (min(estimate, AmdTuning.z) - original) * weight;
    MarkCachePixel(pixel, float3(0.05f, 0.9f, 0.12f));
    RawRadiance.Store(raw, PackRadiance(max(current + delta, 0.0f)));
}

#endif

uint RRGroup(uint signal) { return (NativeSignalLayout(signal) >> 1u) & 1u; }
uint2 RRPhase() { return uint2(GuidePadding.x & 1u, (GuidePadding.x >> 1u) & 1u); }

float2 RROctNormal(float3 normal)
{
    normal = SafeNormal(normal, float3(0, 0, 1));
    float2 oct = normal.xy / max(dot(abs(normal), 1.0f.xxx), 1e-6f);
    if (normal.z < 0.0f)
        oct = (1.0f - abs(oct.yx)) * float2(oct.x >= 0.0f ? 1.0f : -1.0f, oct.y >= 0.0f ? 1.0f : -1.0f);
    return oct * 0.5f + 0.5f;
}

uint2 RRInputPixel(uint2 pixel, uint signal)
{
    if (RRGroup(signal) != 0u) pixel >>= 1u;
    if ((NativeSignalLayout(signal) & 1u) != 0u) pixel.x >>= 1u;
    return pixel;
}

#ifndef NATIVE_LIGHTING_COMPUTE
void PublishRayRegenerationGuides(uint2 pixel, NativeRadiance r, float3 guides, float2 depth)
{
    uint groups = 0u;
    [unroll] for (uint signal = 0u; signal < 4u; ++signal)
        if ((RRSignalMask & (1u << signal)) != 0u) groups |= 1u << RRGroup(signal);
    [unroll] for (uint group = 0u; group < 2u; ++group)
    {
        if ((groups & (1u << group)) == 0u || (group != 0u && any((pixel & 1u) != RRPhase()))) continue;
        const uint2 p = pixel >> group;
        RRDepth[group][p] = depth.x;
        RRMotion[group][p] = float4(guides.xy, depth.y, 0.0f);
        RRNormals[group][p] = float4(RROctNormal(r.normal), r.roughness, float(r.rrMaterial) / 3.0f);
        RRSpecular[group][p] = float4(r.rrSpecularAlbedo, 1.0f);
        RRDiffuse[group][p] = float4(r.rrDiffuseAlbedo, 1.0f);
    }
    // Store hit distances even for known zero lighting. The actual RGB values
    // are published after the optional neural radiance-cache inference.
    [unroll] for (uint signal = 0u; signal < 4u; ++signal)
    {
        if ((RRSignalMask & (1u << signal)) == 0u || !NativeSignalActive(pixel, signal)) continue;
        const float d = signal == 2u ? r.diffuseDistance : r.reflectionDistance;
        RRInput[signal][RRInputPixel(pixel, signal)] = float4(0.0f, 0.0f, 0.0f,
            signal >= 2u ? (d >= 0.0f ? min(d, 65504.0f) : 65504.0f) : 0.0f);
    }
}

#else
[numthreads(8, 8, 1)]
void PackNativeRayRegeneration(uint3 id : SV_DispatchThreadID)
{
    const uint2 pixel = id.xy;
    if (any(pixel >= Size)) return;
    const NativeRadianceSample s = LoadNativeRaw(pixel);
    [unroll] for (uint signal = 0u; signal < 4u; ++signal)
    {
        if ((RRSignalMask & (1u << signal)) == 0u || !NativeSignalActive(pixel, signal)) continue;
        const uint2 p = RRInputPixel(pixel, signal);
        float3 value = GetNativeSignal(s.lighting, signal);
        if (signal == 2u) value *= s.lighting.indirectWeight;
        if (signal == 3u) value *= s.lighting.reflectedWeight;
        const float distance = RRInput[signal][p].a;
        RRInput[signal][p] = float4(min(FiniteRadiance(value), 65504.0f), distance);
    }
}

bool ReadRayRegeneration(uint2 pixel, NativeRadianceSample center, uint signal, out float3 result)
{
    result = 0.0f;
    if ((signal == 2u && NativeSamples(1u) == 0u) || (signal == 3u && NativeSamples(2u) == 0u)) return false;
    if (center.age == 0u || center.distance < 0.0f || (RRSignalMask & (1u << signal)) == 0u) return false;
    float3 value = 0.0f;
    float total = 0.0f;
    if (RRGroup(signal) == 0u)
    {
        value = RROutput[signal][pixel].rgb;
        total = all(isfinite(value)) && all(value >= 0.0f) ? 1.0f : 0.0f;
    }
    else
    {
        const int2 coarse = int2(pixel >> 1u);
        [loop] for (int y = -1; y <= 1; ++y)
        [loop] for (int x = -1; x <= 1; ++x)
        {
            const int2 q = coarse + int2(x, y);
            if (any(q < 0) || any(q >= int2(Size >> 1u))) continue;
            const uint2 representative = uint2(q) * 2u + RRPhase();
            const NativeRadianceSample n = LoadNativeRaw(representative);
            if (!CompatibleNativeSamples(center, n, RayTuning.y)) continue;
            const float3 candidate = RROutput[signal][uint2(q)].rgb;
            if (!all(isfinite(candidate)) || any(candidate < 0.0f)) continue;
            const float weight = saturate(dot(center.lighting.normal, n.lighting.normal)) /
                (1.0f + length(float2(representative) - float2(pixel)));
            value += candidate * weight;
            total += weight;
        }
    }
    if (total <= 0.0f) return false;
    result = value / total;
    return true;
}

void PublishNativeLighting(uint2 pixel, NativeRadiance r, uint resolved)
{
    if ((GuideFlags & kNativeCacheOverlay) != 0u) return;
    if ((GuideFlags & kNativeCompositeLighting) == 0u)
    {
        Diagnostic[pixel] = float4(CompositeNativeRadiance(r), 1.0f);
        return;
    }
    // The last visibility consumer reads only its own pixel. Neighbor
    // reconstruction reads RawRadiance, which stays immutable throughout.
    // Reuse the now-dead 16-byte visibility record until composition.
    if (r.skinGuide != 0u)
    {
        // Resolve remodulation here, including any successful RR signals.
        // Ordinary pixels use just the low four bits of word w.
        Visibility[pixel.y * Size.x + pixel.x] = uint4(PackRadiance(r.direct + r.indirect * r.indirectWeight),
            PackRadiance(r.directSpecular + r.reflected * r.reflectedWeight), asuint(r.skinDepth), r.skinGuide);
        return;
    }
    Visibility[pixel.y * Size.x + pixel.x] = uint4(PackRadiance(r.direct + r.directSpecular),
        PackRadiance(r.indirect), PackRadiance(r.reflected), resolved);
}

[numthreads(8, 8, 1)]
void ReconstructNativeLighting(uint3 id : SV_DispatchThreadID)
{
    const uint2 pixel = id.xy;
    if (any(pixel >= Size))
        return;
    NativeRadianceSample center = LoadNativeRaw(pixel);
    if (center.isEffect || (GuideFlags & kNativeFilterEnabled) == 0u)
    {
        if (center.isEffect && (GuideFlags & kNativeFilterEnabled) != 0u)
            StoreNativeHistory(CurrentRadiance, NativeHistoryAddress(pixel), center);
        PublishNativeLighting(pixel, center.lighting, 0u);
        return;
    }
    float3 rrResults[4];
    uint rrResolved = 0u;
    if (center.age != 0u)
    {
        NativeRadianceSample history = (NativeRadianceSample)0;
        bool historyValid = false;
        if (center.temporalEligible && (GuideFlags & kNativeRadianceHistoryValid) != 0u && all(isfinite(center.motion)))
        {
            const float2 previousPixel = float2(pixel) + center.motion * float2(Size);
            if (all(previousPixel >= 0.0f) && all(previousPixel < float2(Size)))
            {
                // Prefer the nearest valid reprojection. At silhouettes the nearest
                // texel may belong to another actor, so inspect the rest of the footprint.
                const int2 nearest = int2(floor(previousPixel + 0.5f));
                const int2 stepDir = int2(previousPixel.x < nearest.x ? -1 : 1, previousPixel.y < nearest.y ? -1 : 1);
                const bool yFirst = abs(previousPixel.y - nearest.y) > abs(previousPixel.x - nearest.x);
                [loop] for (uint tap = 0u; tap < 4u; ++tap)
                {
                    const int2 offset = int2(tap & 1u, tap >> 1u);
                    const int2 coord = nearest + (yFirst ? offset.yx : offset) * stepDir;
                    if (any(coord < 0) || any(coord >= int2(Size))) continue;
                    history = LoadNativeHistory(PreviousRadiance, NativeHistoryAddress(uint2(coord)));
                    historyValid = history.temporalEligible && CompatibleNativeSamples(center, history, RayTuning.z);
                    if (historyValid) break;
                }
                if (historyValid) center.age = min(history.age + 1u, uint(RayTuning.w));
            }
        }
        [loop] for (uint signal = 0u; signal < 4u; ++signal)
        {
            const uint bit = 1u << signal;
            if (ReadRayRegeneration(pixel, center, signal, rrResults[signal]))
            {
                rrResolved |= bit;
                // Keep native-format history for a later provider failure,
                // but avoid running a redundant native filter on valid SDK outputs.
                const float3 weight = signal == 2u ? center.lighting.indirectWeight :
                    (signal == 3u ? center.lighting.reflectedWeight : 1.0f);
                SetNativeSignal(center.lighting, signal, rrResults[signal] / max(weight, 0.0001f));
                center.lighting.sampleMask |= bit;
                continue;
            }
            const bool sampled = (center.lighting.sampleMask & bit) != 0u;
            const uint layout = NativeSignalLayout(signal);
            if (layout == 0u && signal < 2u) continue;
            const float3 value = GetNativeSignal(center.lighting, signal);
            float3 sum = sampled ? value : 0.0f;
            float3 low = value, high = value;
            float total = sampled ? 1.0f : 0.0f;
            const int radius = layout == 3u ? 3 : ((layout & 2u) != 0u ? 2 : 1);
            const float filter = signal == 3u && sampled ? smoothstep(0.15f, 0.55f, center.lighting.roughness) : 1.0f;
            [loop] for (int y = -radius; y <= radius; ++y)
            [loop] for (int x = -radius; x <= radius; ++x)
            {
                if ((x == 0 && y == 0) || filter <= 0.0f) continue;
                const int2 pos = int2(pixel) + int2(x, y);
                if (any(pos < 0) || any(pos >= int2(Size))) continue;
                const NativeRadianceSample n = LoadNativeRaw(uint2(pos));
                if ((n.lighting.sampleMask & bit) == 0u || !CompatibleNativeSamples(center, n, RayTuning.y)) continue;
                if (signal == 3u && total > 0.0f && !CompatibleReflection(center, n)) continue;
                if (signal == 3u && total == 0.0f) center.lighting.reflectionDistance = n.lighting.reflectionDistance;
                const float3 v = GetNativeSignal(n.lighting, signal);
                low = total > 0.0f ? min(low, v) : v;
                high = total > 0.0f ? max(high, v) : v;
                const float weight = filter * 0.5f * saturate(dot(center.lighting.normal, n.lighting.normal)) / max(1.0f, length(float2(x,y)));
                sum += v * weight;
                total += weight;
            }
            if (total > 0.0f)
            {
                SetNativeSignal(center.lighting, signal, sum / total);
                center.lighting.sampleMask |= bit;
            }
            if (historyValid && (history.lighting.sampleMask & bit) != 0u &&
                (signal != 3u || total == 0.0f || CompatibleReflection(center, history)))
            {
                const float3 old = GetNativeSignal(history.lighting, signal);
                const float3 pad = max((high - low) * 0.25f, 0.02f);
                const float weight = float(center.age - 1u) / float(center.age) * filter;
                SetNativeSignal(center.lighting, signal, total > 0.0f ?
                    lerp(GetNativeSignal(center.lighting, signal), clamp(old, max(low - pad, 0.0f), high + pad), weight) : old);
                center.lighting.sampleMask |= bit;
                if (signal == 3u && total == 0.0f) center.lighting.reflectionDistance = history.lighting.reflectionDistance;
            }
        }
    }
    // Do not write estimates for disoccluded, unsampled surfaces into valid history.
    StoreNativeHistory(CurrentRadiance, NativeHistoryAddress(pixel), center);
    const uint missing = (~center.lighting.sampleMask) & 15u;
    if (missing != 0u && center.distance >= 0.0f)
    {
        const uint4 visibility = Visibility[pixel.x + pixel.y * Size.x];
        PrimaryPayload hit = { visibility.x, visibility.y, visibility.z, asfloat(visibility.w) };
        RayDesc ray;
        float3 origin;
        if (hit.surface != kPrimaryUnavailableSurface && BuildNativePrimaryRay(pixel, Size, InverseProjection, InverseView,
            PositionAdjust, ProjectionMode, ray, origin))
        {
            const float3 p = ray.Origin + ray.Direction * hit.distance;
            const MaterialSample m = EvaluateMaterial(hit, -ray.Direction, p, true, false, pixel, (NativeRayDifferential)0);
            if ((missing & 3u) != 0u)
            {
                float3 diffuse;
                const float3 total = DirectLightingLobes(m, p, -ray.Direction, false, diffuse, missing & 3u);
                if ((missing & 1u) != 0u) center.lighting.direct = diffuse;
                if ((missing & 2u) != 0u) center.lighting.directSpecular = max(total - diffuse, 0.0f);
            }
            if ((missing & 4u) != 0u) center.lighting.indirect = EnvironmentIrradiance(m.normal);
            if ((missing & 8u) != 0u) center.lighting.reflected = EnvironmentIrradiance(reflect(ray.Direction, NativeReflectionNormal(m)));
        }
    }
    [unroll] for (uint signal = 0u; signal < 4u; ++signal)
        if ((rrResolved & (1u << signal)) != 0u)
        {
            SetNativeSignal(center.lighting, signal, rrResults[signal]);
            if (signal == 2u) center.lighting.indirectWeight = 1.0f;
            if (signal == 3u) center.lighting.reflectedWeight = 1.0f;
        }
    PublishNativeLighting(pixel, center.lighting, rrResolved);
}
#endif
#endif
