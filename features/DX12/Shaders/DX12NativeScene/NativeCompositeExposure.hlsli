#ifndef NATIVE_COMPOSITE_EXPOSURE_HLSLI
#define NATIVE_COMPOSITE_EXPOSURE_HLSLI

// One workgroup meters the finished linear image. Each thread covers nine
// stratified positions. Trim both tails in log space before adapting.
groupshared uint Histogram[128];
[numthreads(16, 16, 1)]
void MeterNativeExposure(uint index : SV_GroupIndex)
{
    if (index < 128u) Histogram[index] = 0u;
    GroupMemoryBarrierWithGroupSync();
    const uint2 meter = min(Size, uint2(64, 36));
    const uint count = meter.x * meter.y;
    [loop] for (uint i = index; i < count; i += 256u)
    {
        const float2 uv = (float2(i % meter.x, i / meter.x) + 0.5f) / float2(meter);
        const uint2 p = min(uint2(uv * float2(Size)), Size - 1u);
        const float l = dot(max(Diagnostic[p].rgb, 0.0f), float3(0.2126f, 0.7152f, 0.0722f));
        const float ev = log2(clamp(isfinite(l) ? l : 0.18f, 0.0001f, 65504.0f));
        InterlockedAdd(Histogram[min(127u, uint((ev + 16.0f) * 4.0f))], 1u);
    }
    GroupMemoryBarrierWithGroupSync();
    if (index != 0u) return;
    const uint trim = uint(float(count) * clamp(ExposureTemporal.w, 0.0f, 0.4f));
    float sum = 0.0f;
    uint prefix = 0u;
    [loop] for (uint bin = 0u; bin < 128u; ++bin)
    {
        const uint next = prefix + Histogram[bin];
        const uint begin = max(prefix, trim);
        const uint end = min(next, count - trim);
        if (end > begin) sum += float(end - begin) * ((float(bin) + 0.5f) * 0.25f - 16.0f);
        prefix = next;
    }
    const float sceneLuminance = exp2(sum / max(float(count - 2u * trim), 1.0f));
    const float lo = min(ExposureSettings.y, ExposureSettings.z);
    const float hi = max(ExposureSettings.y, ExposureSettings.z);
    const float target = clamp(0.18f * exp2(ExposureSettings.x) / max(sceneLuminance, 0.0001f), lo, hi);
    float previous = target;
    if (ExposureTemporal.z > 0.5f)
        previous = asfloat(NativeExposure.Load(0u));
    if (!isfinite(previous)) previous = target;
    const float speed = target > previous ? ExposureSettings.w : ExposureTemporal.x;
    const float value = lerp(previous, target, 1.0f - exp(-speed * ExposureTemporal.y));
    NativeExposure.Store(0u, asuint(clamp(value, lo, hi)));
}
[numthreads(8, 8, 1)]
void ApplyNativeExposure(uint3 threadID : SV_DispatchThreadID)
{
    const uint2 p = threadID.xy;
    if (any(p >= Size)) return;
    float4 color = Diagnostic[p];
    color.rgb = min(FiniteRadiance(color.rgb) * asfloat(NativeExposure.Load(0u)), 65504.0f);
    Diagnostic[p] = color;
}
#endif
