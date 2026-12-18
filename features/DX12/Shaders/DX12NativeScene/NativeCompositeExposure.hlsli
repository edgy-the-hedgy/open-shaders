#ifndef NATIVE_COMPOSITE_EXPOSURE_HLSLI
#define NATIVE_COMPOSITE_EXPOSURE_HLSLI
// Meter the final native image before upscaling. The ordered DX12 queue owns
// the scalar history; no readback or baseline exposure textures are required.
[shader("raygeneration")]
void MeterNativeExposureRayGen()
{
    float sum = 0.0f;
    const uint2 meter = min(Size, uint2(32u, 18u));
    [loop] for (uint y = 0u; y < meter.y; ++y)
    [loop] for (uint x = 0u; x < meter.x; ++x)
    {
        const uint2 p = min(uint2((float2(x,y) + 0.5f) * float2(Size) / float2(meter)), Size - 1u);
        const float3 rgb = max(Diagnostic[p].rgb, 0.0f);
        const float l = dot(rgb, float3(0.2126f, 0.7152f, 0.0722f));
        sum += log2(clamp(isfinite(l) ? l : 0.18f, 0.0001f, 65504.0f));
    }
    const float sceneLuminance = exp2(sum / max(float(meter.x * meter.y), 1.0f));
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
[shader("raygeneration")]
void ApplyNativeExposureRayGen()
{
    const uint2 p = DispatchRaysIndex().xy;
    if (any(p >= Size)) return;
    float4 color = Diagnostic[p];
    color.rgb *= asfloat(NativeExposure.Load(0u));
    Diagnostic[p] = color;
}
#endif
