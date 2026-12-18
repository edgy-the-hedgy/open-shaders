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

float2 NativeOctNormal(float3 normal)
{
    normal = SafeNormal(normal, float3(0, 0, 1));
    float2 oct = normal.xy / max(dot(abs(normal), 1.0f.xxx), 1e-6f);
    if (normal.z < 0.0f)
        oct = (1.0f - abs(oct.yx)) * float2(oct.x >= 0.0f ? 1.0f : -1.0f, oct.y >= 0.0f ? 1.0f : -1.0f);
    return oct * 0.5f + 0.5f;
}

// Share one 16-byte guide across the raw and both history buffers. Preserve
// all 64 identity bits so unrelated materials cannot share temporal samples.
uint4 PackNativeGuide(NativeRadianceSample s)
{
    const uint2 oct = uint2(round(saturate(NativeOctNormal(s.lighting.normal)) * 255.0f));
    const uint roughness = uint(round(saturate(s.lighting.roughness) * 63.0f));
    // Keep unavailable and sky distinct. Log distance supports long water
    // reflections beyond FP16 range while retaining sub-unit near precision.
    const float d = s.lighting.reflectionDistance;
    const uint reflected = d < 0.0f ? (d == -1.0f ? 1u : 0u) :
        2u + uint(round(saturate(log2(1.0f + max(d, 0.0f)) / 20.0f) * 1021.0f));
    const uint shape = oct.x | (oct.y << 8u) | (roughness << 16u) | (reflected << 22u);
    // Keep the sign, exponent and 11 high mantissa bits of primary distance.
    const uint flags = (asuint(s.distance) & 0xfffff000u) | min(s.age, 63u) |
        ((s.lighting.sampleMask & 15u) << 6u) | (s.temporalEligible ? 1024u : 0u) | (s.isEffect ? 2048u : 0u);
    return uint4(shape, s.identity, flags);
}

void DecodeNativeGuide(inout NativeRadianceSample s, uint4 guide)
{
    const float2 xy = float2(guide.x & 255u, (guide.x >> 8u) & 255u) / 127.5f - 1.0f;
    float3 n = float3(xy, 1.0f - abs(xy.x) - abs(xy.y));
    if (n.z < 0.0f)
        n.xy = (1.0f - abs(n.yx)) * float2(xy.x >= 0.0f ? 1.0f : -1.0f, xy.y >= 0.0f ? 1.0f : -1.0f);
    s.lighting.normal = SafeNormal(n, float3(0, 0, 1));
    s.lighting.roughness = float((guide.x >> 16u) & 63u) / 63.0f;
    const uint reflected = guide.x >> 22u;
    s.lighting.reflectionDistance = reflected < 2u ? float(reflected) - 2.0f :
        exp2((float(reflected) - 2.0f) * (20.0f / 1021.0f)) - 1.0f;
    s.identity = guide.yz;
    s.distance = asfloat(guide.w & 0xfffff000u);
    s.age = guide.w & 63u;
    s.lighting.sampleMask = (guide.w >> 6u) & 15u;
    s.temporalEligible = (guide.w & 1024u) != 0u;
    s.isEffect = (guide.w & 2048u) != 0u;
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

void StoreNativeHistory(RWByteAddressBuffer target, uint address, NativeRadianceSample s)
{
    if ((GuideFlags & kNativeWriteHistory) == 0u) return;
    target.Store4(address, uint4(PackRadiance(s.lighting.direct), PackRadiance(s.lighting.directSpecular),
        PackRadiance(s.lighting.indirect), PackRadiance(s.lighting.reflected)));
    target.Store4(address + 16u, PackNativeGuide(s));
}

NativeRadianceSample LoadNativeHistory(RWByteAddressBuffer source, uint address)
{
    const uint4 a = source.Load4(address);
    NativeRadianceSample s = (NativeRadianceSample)0;
    [unroll] for (uint i = 0u; i < 4u; ++i) SetNativeSignal(s.lighting, i, UnpackRadiance(a[i]));
    DecodeNativeGuide(s, source.Load4(address + 16u));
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
    DecodeNativeGuide(s, RawRadiance.Load4(address));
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
    const uint composition = a.x;
    s.lighting.transmittance = f16tof32(composition & 65535u);
    s.lighting.blendCode = composition >> 24u;
    s.lighting.blendOpacity = float((composition >> 16u) & 255u) / 255.0f;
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
    RawRadiance.Store4(address, PackNativeGuide(s));
    const uint composition = f32tof16(radiance.transmittance) |
        (uint(round(saturate(radiance.blendOpacity) * 255.0f)) << 16u) | (radiance.blendCode << 24u);
    RawRadiance.Store4(address + 16u, uint4(composition, PackRadiance(radiance.transmitted), PackRadiance(radiance.emission), PackRadiance(radiance.atmosphere)));
    RawRadiance.Store4(address + 32u, uint4(PackRadiance(radiance.indirectWeight), PackRadiance(radiance.reflectedWeight),
        PackRadiance(radiance.transmittedWeight), PackHalf2(s.motion)));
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
    if (mapping.x == 0xffffffffu || mapping.x >= Size.x * Size.y) return;
    const float3 estimate = asfloat(AmdPredictionOutput.Load3(mapping.x * 12u));
    const float3 original = asfloat(mapping.yzw);
    const float weight = asfloat(AmdPixelMapping.Load(address + 16u));
    if (!all(isfinite(estimate)) || any(estimate < 0.0f) || !isfinite(weight)) { RecoverAmdPixel(pixel); return; }
    const uint raw = NativeSignalAddress(pixel, 2u);
    const float3 current = UnpackRadiance(RawRadiance.Load(raw));
    // Replace just the queried secondary sample and keep its existing path throughput.
    const float3 delta = (min(estimate, AmdTuning.z) - original) * weight;
    MarkCachePixel(pixel, float3(0.05f, 0.9f, 0.12f));
    RawRadiance.Store(raw, PackRadiance(max(current + delta, 0.0f)));
}

[shader("raygeneration")]
void RecoverAmdCacheRayGen()
{
    RecoverAmdPixel(DispatchRaysIndex().xy);
}

uint RRGroup(uint signal) { return (NativeSignalLayout(signal) >> 1u) & 1u; }
uint2 RRPhase() { return uint2(GuidePadding.x & 1u, (GuidePadding.x >> 1u) & 1u); }

uint2 RRInputPixel(uint2 pixel, uint signal)
{
    if (RRGroup(signal) != 0u) pixel >>= 1u;
    if ((NativeSignalLayout(signal) & 1u) != 0u) pixel.x >>= 1u;
    return pixel;
}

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
        RRNormals[group][p] = float4(NativeOctNormal(r.normal), r.roughness, float(r.rrMaterial) / 3.0f);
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

[shader("raygeneration")]
void PackRayRegenerationRayGen()
{
    const uint2 pixel = DispatchRaysIndex().xy;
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

float NativeLuminance(float3 color)
{
    return dot(color, float3(0.2126f, 0.7152f, 0.0722f));
}

// Use the same identity/depth gate for all lobes. Direct shadows and glossy
// highlights need tighter boundaries than noisy diffuse bounce lighting.
bool CompatibleLobe(NativeRadianceSample a, NativeRadianceSample b, uint signal, float depthLimit)
{
    if (!CompatibleNativeSamples(a, b, depthLimit) || a.temporalEligible != b.temporalEligible)
        return false;
    if (signal == 2u) return true;
    const float alignment = dot(a.lighting.normal, b.lighting.normal);
    if (signal == 0u) return alignment > 0.92f;
    const float rough = a.lighting.roughness;
    return alignment > lerp(0.998f, 0.90f, rough) &&
        abs(rough - b.lighting.roughness) <= lerp(0.025f, 0.12f, rough);
}

[shader("raygeneration")]
void ReconstructRayGen()
{
    const uint2 pixel = DispatchRaysIndex().xy;
    if (any(pixel >= Size))
        return;
    NativeRadianceSample center = LoadNativeRaw(pixel);
    if (center.isEffect || (GuideFlags & kNativeFilterEnabled) == 0u)
    {
        if (center.isEffect && (GuideFlags & kNativeFilterEnabled) != 0u)
            StoreNativeHistory(CurrentRadiance, NativeHistoryAddress(pixel), center);
        if ((GuideFlags & kNativeCacheOverlay) == 0u)
            Diagnostic[pixel] = float4(CompositeNativeRadiance(center.lighting), 1.0f);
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
            const bool direct = signal < 2u;
            const bool glossy = (signal & 1u) != 0u;
            const float rough = center.lighting.roughness;
            // Do not blur fully sampled mirror reflections or sharp specular peaks.
            if (sampled && glossy && rough < 0.10f) continue;
            if ((signal == 2u && NativeSamples(1u) == 0u) || (signal == 3u && NativeSamples(2u) == 0u)) continue;
            const float3 value = GetNativeSignal(center.lighting, signal);
            const float valueY = NativeLuminance(value);
            float3 sum = sampled ? value : 0.0f;
            float3 second = sum * sum;
            float sumY2 = sampled ? valueY * valueY : 0.0f;
            float total = sampled ? 1.0f : 0.0f;
            const int radius = layout == 3u ? 3 : ((layout & 2u) != 0u ? 2 : 1);
            [loop] for (int y = -radius; y <= radius; ++y)
            [loop] for (int x = -radius; x <= radius; ++x)
            {
                if ((x == 0 && y == 0) || (direct && layout == 0u && x != 0 && y != 0)) continue;
                const int2 pos = int2(pixel) + int2(x, y);
                if (any(pos < 0) || any(pos >= int2(Size))) continue;
                if (!NativeSignalActive(uint2(pos), signal)) continue;
                // Fetch only the 16-byte guide before accepting this tap. Other
                // signals, composition payload and motion never enter the kernel.
                NativeRadianceSample n = (NativeRadianceSample)0;
                DecodeNativeGuide(n, RawRadiance.Load4(NativeRadianceAddress(uint2(pos))));
                if ((n.lighting.sampleMask & bit) == 0u || !CompatibleLobe(center, n, signal, RayTuning.y)) continue;
                if (signal == 3u && total > 0.0f && !CompatibleReflection(center, n)) continue;
                if (signal == 3u && total == 0.0f) center.lighting.reflectionDistance = n.lighting.reflectionDistance;
                const float3 v = UnpackRadiance(RawRadiance.Load(NativeSignalAddress(uint2(pos), signal)));
                const float l = NativeLuminance(v);
                const float dz = abs(n.distance - center.distance) / max(2.0f, center.distance * RayTuning.y);
                const float agreement = saturate(dot(center.lighting.normal, n.lighting.normal));
                float weight = agreement * agreement * saturate(1.0f - dz) / (1.0f + float(x * x + y * y));
                if (direct && sampled)
                    weight *= 1.0f - saturate(abs(l - valueY) / max(0.015f, max(l, valueY)));
                if (weight <= 0.0f) continue;
                sum += v * weight;
                second += v * v * weight;
                sumY2 += l * l * weight;
                total += weight;
            }
            const float inv = rcp(max(total, 1e-6f));
            const float3 mean = sum * inv;
            const float meanY = NativeLuminance(mean);
            const float sigmaY = sqrt(max(0.0f, sumY2 * inv - meanY * meanY));
            const float relativeNoise = saturate(sigmaY / max(meanY, 0.015f));
            const float spread = glossy ? smoothstep(0.1f, 0.6f, rough) : 1.0f;
            // Direct contrast is often a real shadow edge. Diffuse bounce noise
            // benefits from a wider estimate at the same relative variance.
            const float spatial = direct ? 0.35f * (1.0f - relativeNoise) : lerp(0.35f, 1.0f, relativeNoise);
            if (total > 0.0f)
            {
                SetNativeSignal(center.lighting, signal, sampled ? lerp(value, mean, spatial * spread) : mean);
                center.lighting.sampleMask |= bit;
            }
            if (historyValid && center.age > 1u && (history.lighting.sampleMask & bit) != 0u &&
                CompatibleLobe(center, history, signal, RayTuning.z) &&
                (signal != 3u || total == 0.0f || CompatibleReflection(center, history)))
            {
                const float3 old = GetNativeSignal(history.lighting, signal);
                if (total > 0.0f)
                {
                    const float3 sigma = sqrt(max(0.0f, second * inv - mean * mean));
                    const float3 pad = sigma * (direct ? 1.0f : 1.75f) + max(0.005f, meanY * 0.025f);
                    const float3 clipped = clamp(old, max(mean - pad, 0.0f), mean + pad);
                    const float deviation = abs(NativeLuminance(old) - meanY);
                    const float tolerance = 2.0f * sigmaY + max(0.0125f, meanY * 0.15f);
                    const float confidence = 1.0f - smoothstep(tolerance, tolerance * 3.0f, deviation);
                    const float motionPixels = length(center.motion * float2(Size));
                    const float stability = rcp(1.0f + motionPixels * (glossy ? 0.05f : 0.01f));
                    const float ageWeight = float(center.age - 1u) / float(center.age);
                    const float cap = signal == 0u ? 0.65f : (signal == 1u ? 0.45f : (signal == 2u ? 0.95f : 0.80f));
                    const float historyWeight = min(ageWeight, cap) * confidence * stability * spread;
                    SetNativeSignal(center.lighting, signal, lerp(GetNativeSignal(center.lighting, signal), clipped, historyWeight));
                }
                else
                {
                    SetNativeSignal(center.lighting, signal, old);
                    if (signal == 3u) center.lighting.reflectionDistance = history.lighting.reflectionDistance;
                }
                center.lighting.sampleMask |= bit;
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
                if ((missing & 1u) != 0u) center.lighting.direct = diffuse;
                if ((missing & 2u) != 0u) center.lighting.directSpecular = max(total - diffuse, 0.0f);
            }
            if ((missing & 4u) != 0u) center.lighting.indirect = EnvironmentIrradiance(m.normal);
            if ((missing & 8u) != 0u) center.lighting.reflected = EnvironmentIrradiance(reflect(ray.Direction, m.normal));
        }
    }
    [unroll] for (uint signal = 0u; signal < 4u; ++signal)
        if ((rrResolved & (1u << signal)) != 0u)
        {
            SetNativeSignal(center.lighting, signal, rrResults[signal]);
            if (signal == 2u) center.lighting.indirectWeight = 1.0f;
            if (signal == 3u) center.lighting.reflectedWeight = 1.0f;
        }
    if ((GuideFlags & kNativeCacheOverlay) == 0u)
        Diagnostic[pixel] = float4(CompositeNativeRadiance(center.lighting), 1.0f);
}
#endif
