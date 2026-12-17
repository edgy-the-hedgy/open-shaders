#ifndef NATIVE_RADIANCE_RECONSTRUCTION_HLSLI
#define NATIVE_RADIANCE_RECONSTRUCTION_HLSLI

// 48 bytes per pixel: unfiltered lighting, independent indirect/reflected
// signals, stable surface identity, normal, ray distance, motion, age.
struct NativeRadianceSample
{
    float3 base, indirect, reflected;
    uint2 identity;
    float3 normal;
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

uint2 PackRadiance(float3 v)
{
    v = min(FiniteRadiance(v), 65504.0f);
    return uint2(PackHalf2(v.xy), f32tof16(v.z));
}

float3 UnpackRadiance(uint2 v)
{
    return float3(UnpackHalf2(v.x), f16tof32(v.y & 65535u));
}

uint PackNativeNormal(float3 n)
{
    const uint3 q = uint3(round(saturate(n * 0.5f + 0.5f) * 1023.0f));
    return q.x | (q.y << 10u) | (q.z << 20u);
}

float3 UnpackNativeNormal(uint n)
{
    return SafeNormal(float3(n & 1023u, (n >> 10u) & 1023u, (n >> 20u) & 1023u) / 511.5f - 1.0f, 0.0f);
}

uint NativeRadianceAddress(uint2 pixel)
{
    return (pixel.x + pixel.y * Size.x) * kNativeRadianceRecordBytes;
}

void StoreNativeSample(RWByteAddressBuffer target, uint address, NativeRadianceSample s)
{
    target.Store4(address, uint4(PackRadiance(s.base), PackRadiance(s.indirect)));
    target.Store4(address + 16u, uint4(PackRadiance(s.reflected), s.identity));
    target.Store4(address + 32u, uint4(PackNativeNormal(s.normal), asuint(s.distance), PackHalf2(s.motion), s.age));
}

NativeRadianceSample LoadNativeSample(RWByteAddressBuffer source, uint address)
{
    const uint4 a = source.Load4(address);
    const uint4 b = source.Load4(address + 16u);
    const uint4 c = source.Load4(address + 32u);
    NativeRadianceSample s;
    s.base = UnpackRadiance(a.xy);
    s.indirect = UnpackRadiance(a.zw);
    s.reflected = UnpackRadiance(b.xy);
    s.identity = b.zw;
    s.normal = UnpackNativeNormal(c.x);
    s.distance = asfloat(c.y);
    s.motion = UnpackHalf2(c.z);
    s.age = c.w;
    return s;
}

void StoreNativeRawRadiance(uint2 pixel, PrimaryPayload hit, NativeRadiance radiance, float3 guides)
{
    NativeRadianceSample s = (NativeRadianceSample)0;
    s.base = FiniteRadiance(radiance.direct) + FiniteRadiance(radiance.emission) + FiniteRadiance(radiance.transmitted);
    s.indirect = radiance.indirect;
    s.reflected = radiance.reflected;
    s.distance = hit.distance;
    s.motion = guides.xy;
    NativeGeometrySurface surface;
    uint primitive, firstVertex, indexBuffer;
    float3 normal;
    if (guides.z < 0.5f && hit.distance >= 0.0f &&
        ResolveSurface(hit, surface, primitive, firstVertex, indexBuffer) && GeometricNormal(hit, normal))
    {
        s.identity = uint2(surface.stableIdentityLow, surface.stableIdentityHigh);
        s.normal = normal;
        s.age = any(s.identity != 0u) ? 1u : 0u;
    }
    StoreNativeSample(RawRadiance, NativeRadianceAddress(pixel), s);
}

bool CompatibleNativeSamples(NativeRadianceSample current, NativeRadianceSample candidate, float relativeDepth)
{
    return current.age != 0u && candidate.age != 0u &&
        all(current.identity == candidate.identity) &&
        dot(current.normal, candidate.normal) > 0.85f &&
        abs(current.distance - candidate.distance) < max(2.0f, current.distance * relativeDepth);
}

[shader("raygeneration")]
void ReconstructRayGen()
{
    const uint2 pixel = DispatchRaysIndex().xy;
    if (any(pixel >= Size))
        return;
    const uint address = NativeRadianceAddress(pixel);
    NativeRadianceSample center = LoadNativeSample(RawRadiance, address);
    if (center.age != 0u)
    {
        float3 sumI = center.indirect, sumR = center.reflected;
        float3 minI = center.indirect, maxI = center.indirect;
        float3 minR = center.reflected, maxR = center.reflected;
        float totalWeight = 1.0f;
        const int2 offsets[4] = { int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1) };
        [unroll] for (uint i = 0; i < 4u; ++i)
        {
            const int2 neighbor = int2(pixel) + offsets[i];
            if (any(neighbor < 0) || any(neighbor >= int2(Size)))
                continue;
            const NativeRadianceSample neighborSample = LoadNativeSample(RawRadiance, NativeRadianceAddress(uint2(neighbor)));
            if (!CompatibleNativeSamples(center, neighborSample, 0.025f))
                continue;
            const float weight = 0.5f * saturate(dot(center.normal, neighborSample.normal));
            sumI += neighborSample.indirect * weight;
            sumR += neighborSample.reflected * weight;
            totalWeight += weight;
            minI = min(minI, neighborSample.indirect); maxI = max(maxI, neighborSample.indirect);
            minR = min(minR, neighborSample.reflected); maxR = max(maxR, neighborSample.reflected);
        }
        center.indirect = sumI / totalWeight;
        center.reflected = sumR / totalWeight;
        if ((GuideFlags & kNativeRadianceHistoryValid) != 0u && all(isfinite(center.motion)))
        {
            const float2 previousPixel = float2(pixel) + center.motion * float2(Size);
            if (all(previousPixel >= 0.0f) && all(previousPixel < float2(Size)))
            {
                const uint2 previous = min(uint2(previousPixel + 0.5f), Size - 1u);
                const NativeRadianceSample history = LoadNativeSample(PreviousRadiance, NativeRadianceAddress(previous));
                if (CompatibleNativeSamples(center, history, 0.05f))
                {
                    center.age = min(history.age + 1u, 8u);
                    const float weight = float(center.age - 1u) / float(center.age);
                    const float3 padI = max((maxI - minI) * 0.25f, 0.02f);
                    const float3 padR = max((maxR - minR) * 0.25f, 0.02f);
                    center.indirect = lerp(center.indirect, clamp(history.indirect, max(minI - padI, 0.0f), maxI + padI), weight);
                    center.reflected = lerp(center.reflected, clamp(history.reflected, max(minR - padR, 0.0f), maxR + padR), weight * 0.65f);
                }
            }
        }
    }
    StoreNativeSample(CurrentRadiance, address, center);
    Diagnostic[pixel] = float4(FiniteRadiance(center.base + center.indirect + center.reflected), 1.0f);
}
#endif
