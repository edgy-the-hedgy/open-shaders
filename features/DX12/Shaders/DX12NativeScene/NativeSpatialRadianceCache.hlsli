#ifndef NATIVE_SPATIAL_RADIANCE_CACHE_HLSLI
#define NATIVE_SPATIAL_RADIANCE_CACHE_HLSLI

[shader("raygeneration")]
void ClearSpatialCacheRayGen()
{
    const uint2 pixel = DispatchRaysIndex().xy;
    const uint entry = pixel.x + pixel.y * DispatchRaysDimensions().x;
    if (entry >= kNativeCacheEntries)
        return;
    const uint address = entry * kNativeCacheRecordBytes;
    PreviousSpatialCache.Store4(address, uint4(0u, 0u, 0u, 0u));
    CurrentSpatialCache.Store4(address, uint4(0u, 0u, 0u, 0u));
}

uint NativeCacheHash(uint x)
{
    x ^= x >> 16u; x *= 0x7feb352du; x ^= x >> 15u;
    x *= 0x846ca68bu; return x ^ (x >> 16u);
}

bool NativeCacheKey(PrimaryPayload hit, MaterialSample m, float3 p, out uint2 key, out uint address)
{
    key = 0u;
    address = 0u;
    if ((GuideFlags & kNativeCacheEnabled) == 0u || GuidePadding.x == 0xffffffffu ||
        (hit.surface & kPrimaryDynamicSurfaceBit) != 0u || m.roughness < SpatialTuning.x ||
        m.metallic > SpatialTuning.y || m.transmission > SpatialTuning.z || !all(isfinite(p)))
        return false;
    NativeGeometrySurface s;
    uint primitive, firstVertex, buffer;
    if (!ResolveSurface(hit, s, primitive, firstVertex, buffer) ||
        !any(uint2(s.stableIdentityLow, s.stableIdentityHigh) != 0u))
        return false;
    // Small world cells plus surface, material and quantized shading normal
    // prevent unrelated surfaces from sharing an irradiance estimate.
    const uint3 cell = asuint(int3(floor(p / max(CacheTuning.x, 1.0f))));
    const uint3 n = uint3(round(saturate(m.normal * 0.5f + 0.5f) * 15.0f));
    const uint normal = n.x | (n.y << 4u) | (n.z << 8u);
    key.x = NativeCacheHash(cell.x ^ NativeCacheHash(cell.y) ^ s.stableIdentityLow ^ s.materialIdentityHigh);
    key.y = NativeCacheHash(cell.z ^ NativeCacheHash(normal) ^ s.stableIdentityHigh ^ s.materialIdentityLow);
    address = (NativeCacheHash(key.x ^ key.y) & (kNativeCacheEntries - 1u)) * kNativeCacheRecordBytes;
    return true;
}

float3 NativeCachedDiffuse(PrimaryPayload hit, MaterialSample m, float3 p, uint2 pixel, out uint sampled)
{
    uint2 key;
    uint address;
    sampled = 1u;
    // Rotate one of four 2x2 phases. Without reconstruction trace every pixel
    // that cannot reuse a cache value, preserving raw-mode lighting.
    const bool trace = AmdTuning.w < 0.5f || (GuideFlags & kNativeFilterEnabled) == 0u || (GuideFlags & kNativeCacheEnabled) == 0u ||
        ((pixel.x & 1u) | ((pixel.y & 1u) << 1u)) == (GuidePadding.x & 3u);
    if (!NativeCacheKey(hit, m, p, key, address))
    {
        if (trace)
            return SampleDiffuse(m, p, pixel);
        sampled = 0u;
        return EnvironmentIrradiance(m.normal);
    }
    const uint stamp = GuidePadding.x + 1u;
    float3 value = 0.0f;
    uint age = 0u;
    // Previous buffer is immutable for this entire dispatch. Refresh a
    // smaller fraction of requests; never propagate a sample more than 7 frames.
    const uint4 previous = (GuideFlags & kNativeCachePreviousValid) != 0u && stamp > 1u ?
        PreviousSpatialCache.Load4(address) : uint4(0u, 0u, 0u, 0u);
    const uint previousAge = previous.w & 255u;
    const uint previousSamples = min(previous.w >> 8u, 4u);
    const bool match = previous.x == stamp - 1u && stamp > 1u && all(previous.yz == key) && previousSamples > 0u;
    const float3 estimate = match ? asfloat(PreviousSpatialCache.Load3(address + 16u)) : 0.0f;
    const bool usable = match && all(isfinite(estimate));
    const bool reuse = usable && previousAge < uint(CacheTuning.y) &&
        (!trace || (NativeCacheHash(pixel.x ^ NativeCacheHash(pixel.y) ^ stamp) % max(uint(CacheTuning.z), 1u)) != 0u);
    uint samples = 1u;
    if (reuse)
    {
        value = estimate;
        age = previousAge + 1u;
        samples = previousSamples;
    }
    else
    {
        if (!trace)
        {
            sampled = 0u;
            return EnvironmentIrradiance(m.normal);
        }
        value = SampleDiffuse(m, p, pixel);
        if (usable && previousAge < uint(CacheTuning.y))
        {
            value = lerp(value, estimate, SpatialTuning.w);
            samples = min(previousSamples + 1u, 4u);
        }
    }
    if (!all(isfinite(value)))
        return 0.0f;
    uint old;
    CurrentSpatialCache.InterlockedExchange(address, stamp, old);
    if (old != stamp)
    {
        CurrentSpatialCache.Store3(address + 4u, uint3(key, age | (samples << 8u)));
        CurrentSpatialCache.Store4(address + 16u, uint4(asuint(max(value, 0.0f)), 0u));
    }
    return value;
}
#endif
