#ifndef NATIVE_SPATIAL_RADIANCE_CACHE_HLSLI
#define NATIVE_SPATIAL_RADIANCE_CACHE_HLSLI

uint NativeCacheCapacity()
{
    return 1u << ((GuideFlags >> kNativeCacheLogShift) & 31u);
}

void CountCacheEvent(uint counter)
{
    if ((GuideFlags & kNativeCacheMeasure) != 0u)
    {
        uint ignored;
        CurrentSpatialCache.InterlockedAdd(NativeCacheCapacity() * kNativeCacheRecordBytes + counter * 4u, 1u, ignored);
    }
}

[shader("raygeneration")]
void ClearSpatialCacheRayGen()
{
    const uint2 pixel = DispatchRaysIndex().xy;
    const uint entry = pixel.x + pixel.y * DispatchRaysDimensions().x;
    if (entry == 0u && (GuideFlags & kNativeCacheMeasure) != 0u)
        CurrentSpatialCache.Store4(NativeCacheCapacity() * kNativeCacheRecordBytes, uint4(0u, 0u, 0u, 0u));
    if (entry >= NativeCacheCapacity() || DispatchRaysDimensions().x == 1u)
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
        m.blendCode != 0u || m.sheetOpacity < 1.0f || m.metallic > SpatialTuning.y || m.transmission > SpatialTuning.z || !all(isfinite(p)))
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
    address = (NativeCacheHash(key.x ^ key.y) & (NativeCacheCapacity() - 1u)) * kNativeCacheRecordBytes;
    return true;
}

// A 24-bit epoch and 8-bit fingerprint arbitrate writes. Reads validate
// the full 64-bit key and the remaining epoch byte, including at wrap.
bool ClaimCacheSlot(uint address, uint stamp, uint2 key)
{
    const uint token = (stamp << 8u) | max(1u, NativeCacheHash(key.x + key.y) & 255u);
    uint old;
    CurrentSpatialCache.InterlockedOr(address, 0u, old);
    if (old == 0u || (old >> 8u) != (stamp & 0x00ffffffu))
    {
        uint observed;
        CurrentSpatialCache.InterlockedCompareExchange(address, old, token, observed);
        if (observed == old)
        {
            CurrentSpatialCache.Store2(address + 4u, key);
            return true;
        }
    }
    return false;
}

bool CacheMatch(uint4 record, uint2 key, uint stamp)
{
    return (record.x >> 8u) == (stamp & 0x00ffffffu) && all(record.yz == key) &&
        (record.w >> 24u) == (stamp >> 24u) && (record.w & 0xff00u) != 0u;
}

float3 NativeCachedDiffuse(PrimaryPayload hit, MaterialSample m, float3 p, uint2 pixel, out uint sampled)
{
    uint2 key;
    uint address;
    sampled = 1u;
    // Rotate one of four 2x2 phases. Without reconstruction trace every pixel
    // that cannot reuse a cache value, preserving raw-mode lighting.
    // A sparse layout has already selected this pixel. Never subsample a second time.
    const bool trace = NativeSignalLayout(2u) != 0u || CacheTuning.y < 1.0f || AmdTuning.w < 0.5f || (GuideFlags & kNativeFilterEnabled) == 0u || (GuideFlags & kNativeCacheEnabled) == 0u ||
        ((pixel.x & 1u) | ((pixel.y & 1u) << 1u)) == (GuidePadding.x & 3u);
    if (!NativeCacheKey(hit, m, p, key, address))
    {
        // Ineligible surfaces, including actors, must not inherit the sparse cache phase.
        return SampleDiffuse(m, p, pixel);
    }
    const uint stamp = GuidePadding.x + 1u;
    float3 value = 0.0f;
    uint age = 0u;
    // Each aligned pair of records is a two-way set. Prefer the last slot
    // owned by this key, then try the neighboring record on contention.
    uint4 previous = 0u;
    if ((GuideFlags & kNativeCachePreviousValid) != 0u && stamp > 1u)
    {
        previous = PreviousSpatialCache.Load4(address);
        if (!CacheMatch(previous, key, stamp - 1u))
        {
            address ^= kNativeCacheRecordBytes;
            previous = PreviousSpatialCache.Load4(address);
            if (!CacheMatch(previous, key, stamp - 1u))
                address ^= kNativeCacheRecordBytes;
        }
    }
    const uint previousAge = previous.w & 255u;
    const uint previousSamples = min((previous.w >> 8u) & 255u, 4u);
    const bool match = stamp > 1u && CacheMatch(previous, key, stamp - 1u);
    const float3 estimate = match ? asfloat(PreviousSpatialCache.Load3(address + 16u)) : 0.0f;
    const bool usable = match && all(isfinite(estimate));
    const bool reuse = usable && previousAge < uint(CacheTuning.y) &&
        (!trace || (NativeCacheHash(pixel.x ^ NativeCacheHash(pixel.y) ^ stamp) % max(uint(CacheTuning.z), 1u)) != 0u);
    CountCacheEvent(reuse ? 0u : (usable && trace ? 2u : 1u));
    MarkCachePixel(pixel, reuse ? float3(0.05f, 0.9f, 0.12f) :
        (trace ? float3(0.06f, 0.35f, 1.0f) : float3(1.0f, 0.65f, 0.0f)));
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
    if (!ClaimCacheSlot(address, stamp, key))
    {
        uint owner;
        CurrentSpatialCache.InterlockedOr(address, 0u, owner);
        if ((owner & 255u) == max(1u, NativeCacheHash(key.x + key.y) & 255u)) return value;
        CountCacheEvent(3u);
        MarkCachePixel(pixel, float3(1.0f, 0.04f, 0.02f));
        address ^= kNativeCacheRecordBytes;
        if (!ClaimCacheSlot(address, stamp, key)) return value;
    }
    CurrentSpatialCache.Store(address + 12u, (stamp & 0xff000000u) | age | (samples << 8u));
    CurrentSpatialCache.Store4(address + 16u, uint4(asuint(max(value, 0.0f)), 0u));
    return value;
}
#endif
