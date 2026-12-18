#ifndef NATIVE_RADIANCE_RECONSTRUCTION_HLSLI
#define NATIVE_RADIANCE_RECONSTRUCTION_HLSLI

// Only the temporal signals and guides survive into history; current-frame
// material weights, direct light and atmosphere never accumulate temporally.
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

void StoreNativeHistory(RWByteAddressBuffer target, uint address, NativeRadianceSample s)
{
    target.Store4(address, uint4(PackRadiance(s.lighting.indirect), PackRadiance(s.lighting.reflected),
        PackRadiance(s.lighting.transmitted), PackNativeGuide(s.lighting.normal, s.lighting.roughness)));
    target.Store4(address + 16u, uint4(s.identity, asuint(s.distance), (f32tof16(s.lighting.reflectionDistance) << 16u) | (s.lighting.indirectSampled << 8u) | s.age));
}

NativeRadianceSample LoadNativeHistory(RWByteAddressBuffer source, uint address)
{
    const uint4 a = source.Load4(address);
    const uint4 b = source.Load4(address + 16u);
    NativeRadianceSample s = (NativeRadianceSample)0;
    s.lighting.indirect = UnpackRadiance(a.x);
    s.lighting.reflected = UnpackRadiance(a.y);
    s.lighting.transmitted = UnpackRadiance(a.z);
    s.lighting.normal = SafeNormal(float3(a.w & 255u, (a.w >> 8u) & 255u, (a.w >> 16u) & 255u) / 127.5f - 1.0f, 0.0f);
    s.lighting.roughness = float(a.w >> 24u) / 255.0f;
    s.identity = b.xy;
    s.distance = asfloat(b.z);
    s.age = b.w & 255u;
    s.lighting.indirectSampled = (b.w >> 8u) & 1u;
    s.lighting.reflectionDistance = f16tof32(b.w >> 16u);
    return s;
}

uint NativeRadianceAddress(uint2 pixel)
{
    return (pixel.x + pixel.y * Size.x) * kNativeRadianceRecordBytes;
}

uint NativeHistoryAddress(uint2 pixel)
{
    return (pixel.x + pixel.y * Size.x) * kNativeRadianceHistoryRecordBytes;
}

NativeRadianceSample LoadNativeRaw(uint2 pixel)
{
    const uint address = NativeRadianceAddress(pixel);
    NativeRadianceSample s = LoadNativeHistory(RawRadiance, address);
    const uint4 a = RawRadiance.Load4(address + 32u);
    const uint4 b = RawRadiance.Load4(address + 48u);
    s.lighting.direct = UnpackRadiance(a.x);
    s.lighting.emission = UnpackRadiance(a.y);
    s.lighting.atmosphere = UnpackRadiance(a.z);
    s.lighting.indirectWeight = UnpackRadiance(a.w);
    s.lighting.reflectedWeight = UnpackRadiance(b.x);
    s.lighting.transmittedWeight = UnpackRadiance(b.y);
    s.motion = UnpackHalf2(b.z);
    s.lighting.transmittance = asfloat(b.w);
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
    StoreNativeHistory(RawRadiance, address, s);
    RawRadiance.Store4(address + 32u, uint4(PackRadiance(radiance.direct), PackRadiance(radiance.emission),
        PackRadiance(radiance.atmosphere), PackRadiance(radiance.indirectWeight)));
    RawRadiance.Store4(address + 48u, uint4(PackRadiance(radiance.reflectedWeight), PackRadiance(radiance.transmittedWeight),
        PackHalf2(s.motion), asuint(radiance.transmittance)));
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
    RawRadiance.Store(NativeRadianceAddress(pixel), PackRadiance(SampleDiffuse(m, p, pixel, false)));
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
    const uint raw = NativeRadianceAddress(pixel);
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
        float3 sumI = center.lighting.indirect, sumR = center.lighting.reflected;
        float3 minI = sumI, maxI = sumI, minR = sumR, maxR = sumR;
        float totalI = float(center.lighting.indirectSampled), totalR = 1.0f;
        sumI *= totalI;
        const float reflectionFilter = smoothstep(0.15f, 0.55f, center.lighting.roughness);
        const int2 offsets[8] = { int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1),
            int2(-1, -1), int2(1, -1), int2(-1, 1), int2(1, 1) };
        [unroll] for (uint i = 0u; i < 8u; ++i)
        {
            const int2 neighbor = int2(pixel) + offsets[i];
            if (any(neighbor < 0) || any(neighbor >= int2(Size)))
                continue;
            const NativeRadianceSample n = LoadNativeHistory(RawRadiance, NativeRadianceAddress(uint2(neighbor)));
            if (!CompatibleNativeSamples(center, n, 0.025f))
                continue;
            const float weight = 0.5f * saturate(dot(center.lighting.normal, n.lighting.normal));
            if (n.lighting.indirectSampled != 0u)
            {
                minI = totalI > 0.0f ? min(minI, n.lighting.indirect) : n.lighting.indirect;
                maxI = totalI > 0.0f ? max(maxI, n.lighting.indirect) : n.lighting.indirect;
                sumI += n.lighting.indirect * weight;
                totalI += weight;
            }
            if (i < 4u && CompatibleReflection(center, n))
            {
                sumR += n.lighting.reflected * weight * reflectionFilter;
                totalR += weight * reflectionFilter;
                minR = min(minR, n.lighting.reflected); maxR = max(maxR, n.lighting.reflected);
            }
        }
        if (totalI > 0.0f)
        {
            center.lighting.indirect = sumI / totalI;
            center.lighting.indirectSampled = 1u;
        }
        center.lighting.reflected = sumR / totalR;
        if ((GuideFlags & kNativeRadianceHistoryValid) != 0u && all(isfinite(center.motion)))
        {
            const float2 previousPixel = float2(pixel) + center.motion * float2(Size);
            if (all(previousPixel >= 0.0f) && all(previousPixel < float2(Size)))
            {
                const uint2 previous = min(uint2(previousPixel + 0.5f), Size - 1u);
                const NativeRadianceSample history = LoadNativeHistory(PreviousRadiance, NativeHistoryAddress(previous));
                if (CompatibleNativeSamples(center, history, 0.05f))
                {
                    center.age = min(history.age + 1u, 8u);
                    const float weight = float(center.age - 1u) / float(center.age);
                    const float3 padI = max((maxI - minI) * 0.25f, 0.02f);
                    const float3 padR = max((maxR - minR) * 0.25f, 0.02f);
                    if (history.lighting.indirectSampled != 0u)
                    {
                        center.lighting.indirect = totalI > 0.0f ? lerp(center.lighting.indirect,
                            clamp(history.lighting.indirect, max(minI - padI, 0.0f), maxI + padI), weight) : history.lighting.indirect;
                        center.lighting.indirectSampled = 1u;
                    }
                    if (CompatibleReflection(center, history))
                        center.lighting.reflected = lerp(center.lighting.reflected,
                            clamp(history.lighting.reflected, max(minR - padR, 0.0f), maxR + padR), weight * 0.65f * reflectionFilter);
                }
            }
        }
    }
    StoreNativeHistory(CurrentRadiance, NativeHistoryAddress(pixel), center);
    Diagnostic[pixel] = float4(CompositeNativeRadiance(center.lighting), 1.0f);
}
#endif
