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
};

uint PackHalf2(float2 v)
{
    return f32tof16(v.x) | (f32tof16(v.y) << 16u);
}

float2 UnpackHalf2(uint v)
{
    return float2(f16tof32(v & 65535u), f16tof32(v >> 16u));
}

// RGB9E5 shared exponent, positive HDR signals without per-channel saturation.
uint PackRadiance(float3 v)
{
    v = min(FiniteRadiance(v), 65408.0f);
    const float peak = max(v.x, max(v.y, v.z));
    uint exponent = uint(clamp(floor(log2(max(peak, exp2(-16.0f)))) + 16.0f, 0.0f, 31.0f));
    float scale = exp2(24.0f - float(exponent));
    if (round(peak * scale) >= 512.0f && exponent < 31u)
    {
        ++exponent;
        scale *= 0.5f;
    }
    const uint3 q = uint3(min(round(v * scale), 511.0f));
    return q.x | (q.y << 9u) | (q.z << 18u) | (exponent << 27u);
}

float3 UnpackRadiance(uint v)
{
    return float3(v & 511u, (v >> 9u) & 511u, (v >> 18u) & 511u) *
        exp2(float(v >> 27u) - 24.0f);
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
    return (f32tof16(s.lighting.reflectionDistance) << 16u) | (s.lighting.sampleMask << 8u) | s.age;
}

void DecodeNativeGuide(inout NativeRadianceSample s, uint4 guide, uint state)
{
    s.lighting.normal = SafeNormal(float3(guide.x & 255u, (guide.x >> 8u) & 255u, (guide.x >> 16u) & 255u) / 127.5f - 1.0f, 0.0f);
    s.lighting.roughness = float(guide.x >> 24u) / 255.0f;
    s.identity = guide.yz;
    s.distance = asfloat(guide.w);
    s.age = state & 255u;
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
    return (pixel.x + pixel.y * Size.x) * 52u;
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
    uint address = Size.x * Size.y * 52u;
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
    s.lighting.transmitted = UnpackRadiance(a.y);
    s.lighting.emission = UnpackRadiance(a.z);
    s.lighting.atmosphere = UnpackRadiance(a.w);
    s.lighting.indirectWeight = UnpackRadiance(b.x);
    s.lighting.reflectedWeight = UnpackRadiance(b.y);
    s.lighting.transmittedWeight = UnpackRadiance(b.z);
    s.motion = UnpackHalf2(b.w);
    s.lighting.transmittance = asfloat(RawRadiance.Load(address + 48u));
    return s;
}

void StoreNativeRawRadiance(uint2 pixel, PrimaryPayload hit, NativeRadiance radiance, float3 guides)
{
    NativeRadianceSample s = (NativeRadianceSample)0;
    s.lighting = radiance;
    s.distance = hit.distance;
    s.motion = guides.xy;
    NativeGeometrySurface surface;
    uint primitive, firstVertex, indexBuffer;
    if (guides.z < 0.5f && hit.distance >= 0.0f &&
        ResolveSurface(hit, surface, primitive, firstVertex, indexBuffer) &&
        any(uint2(surface.stableIdentityLow, surface.stableIdentityHigh) != 0u))
    {
        s.identity = uint2(surface.stableIdentityLow, surface.stableIdentityHigh) ^
            (uint2(surface.materialIdentityLow, surface.materialIdentityHigh) * 0x9e3779b9u);
        s.age = 1u;
    }
    const uint address = NativeRadianceAddress(pixel);
    RawRadiance.Store4(address, uint4(PackNativeGuide(radiance.normal, radiance.roughness), s.identity, asuint(s.distance)));
    RawRadiance.Store4(address + 16u, uint4(NativeSampleState(s), PackRadiance(radiance.transmitted), PackRadiance(radiance.emission), PackRadiance(radiance.atmosphere)));
    RawRadiance.Store4(address + 32u, uint4(PackRadiance(radiance.indirectWeight), PackRadiance(radiance.reflectedWeight),
        PackRadiance(radiance.transmittedWeight), PackHalf2(s.motion)));
    RawRadiance.Store(address + 48u, asuint(radiance.transmittance));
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

[shader("raygeneration")]
void ClearAmdCacheRayGen()
{
    AmdSampleCounters.Store2(0u, uint2(0, 0));
}

void RecoverAmdPixel(uint2 pixel)
{
    if (any(pixel >= Size) || AmdPixelMapping.Load((pixel.x + pixel.y * Size.x) * 20u) == 0xffffffffu)
        return;
    const uint4 visibility = Visibility[pixel.x + pixel.y * Size.x];
    PrimaryPayload hit = { visibility.x, visibility.y, visibility.z, asfloat(visibility.w) };
    RayDesc ray;
    float3 origin;
    if (hit.distance < 0.0f || !BuildNativePrimaryRay(pixel, Size, InverseProjection, InverseView,
        PositionAdjust, ProjectionMode, ray, origin)) return;
    const float3 p = ray.Origin + ray.Direction * hit.distance;
    const MaterialSample m = EvaluateMaterial(hit, -ray.Direction, p, true, true);
    RawRadiance.Store(NativeSignalAddress(pixel, 2u), PackRadiance(SampleDiffuse(m, p, pixel, false)));
}

[shader("raygeneration")]
void ApplyAmdCacheRayGen()
{
    const uint2 pixel = DispatchRaysIndex().xy;
    if (any(pixel >= Size)) return;
    const uint address = (pixel.x + pixel.y * Size.x) * 20u;
    const uint4 mapping = AmdPixelMapping.Load4(address);
    if (mapping.x == 0xffffffffu || mapping.x >= Size.x * Size.y) return;
    const float3 estimate = asfloat(AmdPredictionOutput.Load3(mapping.x * 12u));
    const float3 original = asfloat(mapping.yzw);
    const float weight = asfloat(AmdPixelMapping.Load(address + 16u));
    if (!all(isfinite(estimate)) || any(estimate < 0.0f) || !isfinite(weight)) { RecoverAmdPixel(pixel); return; }
    const uint raw = NativeSignalAddress(pixel, 2u);
    const float3 current = UnpackRadiance(RawRadiance.Load(raw));
    // Replace just the queried secondary sample and keep its existing path throughput.
    const float3 delta = (min(estimate, 64.0f) - original) * weight;
    RawRadiance.Store(raw, PackRadiance(max(current + delta, 0.0f)));
}

[shader("raygeneration")]
void RecoverAmdCacheRayGen()
{
    RecoverAmdPixel(DispatchRaysIndex().xy);
}

[shader("raygeneration")]
void ReconstructRayGen()
{
    const uint2 pixel = DispatchRaysIndex().xy;
    if (any(pixel >= Size))
        return;
    NativeRadianceSample center = LoadNativeRaw(pixel);
    if (center.age != 0u)
    {
        NativeRadianceSample history = (NativeRadianceSample)0;
        bool historyValid = false;
        if ((GuideFlags & kNativeRadianceHistoryValid) != 0u && all(isfinite(center.motion)))
        {
            const float2 previousPixel = float2(pixel) + center.motion * float2(Size);
            if (all(previousPixel >= 0.0f) && all(previousPixel < float2(Size)))
            {
                history = LoadNativeHistory(PreviousRadiance, NativeHistoryAddress(min(uint2(previousPixel + 0.5f), Size - 1u)));
                historyValid = CompatibleNativeSamples(center, history, 0.05f);
                if (historyValid) center.age = min(history.age + 1u, 8u);
            }
        }
        [loop] for (uint signal = 0u; signal < 4u; ++signal)
        {
            const uint bit = 1u << signal;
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
                if ((n.lighting.sampleMask & bit) == 0u || !CompatibleNativeSamples(center, n, 0.025f)) continue;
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
            const MaterialSample m = EvaluateMaterial(hit, -ray.Direction, p, false, false);
            if ((missing & 3u) != 0u)
            {
                float3 diffuse;
                const float3 total = DirectLightingLobes(m, p, -ray.Direction, false, diffuse, missing & 3u);
                if ((missing & 1u) != 0u) center.lighting.direct = diffuse * m.sheetOpacity;
                if ((missing & 2u) != 0u) center.lighting.directSpecular = max(total - diffuse, 0.0f) * m.sheetOpacity;
            }
            if ((missing & 4u) != 0u) center.lighting.indirect = EnvironmentIrradiance(m.normal);
            if ((missing & 8u) != 0u) center.lighting.reflected = EnvironmentIrradiance(reflect(ray.Direction, m.normal));
        }
    }
    Diagnostic[pixel] = float4(CompositeNativeRadiance(center.lighting), 1.0f);
}
#endif
