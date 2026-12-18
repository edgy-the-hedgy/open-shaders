bool NativeTextureReady(uint index)
{
    if (index >= DiffuseCount)
        return false;
    return DiffuseReady.Load(index * 4u) != 0u;
}

bool NativeNormalOnly(uint index)
{
    if (index >= DiffuseCount)
        return false;
    return (DiffuseReady.Load(index * 4u) & 2u) != 0u;
}

// The same authored UV transform and clamp convention applies to color and cutout coverage.
bool SampleSourceDiffuseLevel(NativeGeometrySurface surface, float2 uv, float mip, out float4 sampleColor)
{
    sampleColor = 0.0f;
    if (!all(isfinite(uv)) || !NativeTextureReady(surface.materialIndex))
        return false;
    const uint material = NonUniformResourceIndex(surface.materialIndex);
    uint width, height;
    DiffuseTextures[material].GetDimensions(width, height);
    if (width == 0u || height == 0u)
        return false;
    if ((surface.clampMode & 2u) == 0u) uv.x = clamp(uv.x, 0.5f / width, 1.0f - 0.5f / width);
    if ((surface.clampMode & 1u) == 0u) uv.y = clamp(uv.y, 0.5f / height, 1.0f - 0.5f / height);
    sampleColor = DiffuseTextures[material].SampleLevel(DiffuseSampler, uv, mip);
    return true;
}

bool SampleSourceDiffuse(NativeGeometrySurface surface, float2 uv, out float4 sampleColor)
{
    return SampleSourceDiffuseLevel(surface, uv, 0.0f, sampleColor);
}

// Effect palette coordinates follow Effect.hlsl. A pending palette keeps
// the original texture visible until both native descriptors are resident.
float4 NativeEffectColor(float4 texel, float4 tint, uint palette, uint flags)
{
    float4 value = texel * tint;
    if (flags == 0u || palette >= DiffuseCount) return value;
    NativeGeometrySurface lookup = (NativeGeometrySurface)0;
    lookup.materialIndex = palette;
    float4 sampleValue;
    if ((flags & 1u) != 0u && SampleSourceDiffuse(lookup, float2(texel.g, tint.r), sampleValue))
        value.rgb = sampleValue.rgb;
    if ((flags & 2u) != 0u && SampleSourceDiffuse(lookup, float2(texel.a, tint.a), sampleValue))
        value.a = sampleValue.a;
    return value;
}

bool NativeAlphaPass(float a, float threshold, uint comparison)
{
    if (comparison == 0u) return true;
    if (comparison == 1u) return a < threshold;
    if (comparison == 2u) return a == threshold;
    if (comparison == 3u) return a <= threshold;
    if (comparison == 4u) return a > threshold;
    if (comparison == 5u) return a != threshold;
    return comparison == 6u && a >= threshold;
}

// Beer-style segment transmittance fitted to the engine's weather fog range.
float4 NativeAtmosphere(float distance, float vertical)
{
    if (SubmergedColor.w > 0.0f && distance > 0.0f)
    {
        const float path = vertical > 0.0f ? min(distance, SubmergedColor.w / vertical) : distance;
        const float f = saturate((path - SubmergedRange.x) / max(SubmergedRange.y - SubmergedRange.x, 1.0f));
        const float a = f * SubmergedRange.z;
        return float4(SubmergedColor.rgb * WaterMultiplier.rgb * a, 1.0f - a);
    }
    if (FogFarColor.w <= 0.0f || !all(isfinite(FogParameters)) ||
        FogParameters.y <= FogParameters.x || distance <= 0.0f)
        return float4(0, 0, 0, 1);
    const float t = saturate((distance - FogParameters.x) / (FogParameters.y - FogParameters.x));
    // Integrate an exponentially decreasing density along the exterior ray.
    const float h = clamp(distance * vertical / max(FogParameters.y, 1.0f), -2.0f, 2.0f);
    const float density = Ambient.w > 0.5f && abs(h) > 0.001f ?
        (1.0f - exp(-h)) / (h < 0.0f ? min(h, -0.001f) : max(h, 0.001f)) : 1.0f;
    const float opacity = (1.0f - pow(1.0f - pow(t, clamp(FogParameters.z, 0.1f, 8.0f)), density)) * saturate(FogParameters.w);
    const float3 fog = max(lerp(FogNearColor.rgb, FogFarColor.rgb, t), 0.0f);
    return float4(fog * opacity, 1.0f - opacity);
}

// RGB composite targets have opaque destination alpha. Factor ordering
// follows NiAlphaProperty::AlphaFunction, including premultiplied blends.
float3 NativeBlendFactor(uint mode, float3 src, float3 dst, float alpha)
{
    if (mode == 0u || mode == 8u) return 1.0f;
    if (mode == 2u) return saturate(src);
    if (mode == 3u) return 1.0f - saturate(src);
    if (mode == 4u) return saturate(dst);
    if (mode == 5u) return 1.0f - saturate(dst);
    if (mode == 6u) return alpha;
    if (mode == 7u) return 1.0f - alpha;
    return 0.0f;
}

float3 NativeBlend(float3 src, float3 dst, float alpha, uint code)
{
    if (code == 0u || code == 0x77u) return lerp(dst, src, alpha);
    const uint modes = code - 1u;
    return src * NativeBlendFactor(modes & 15u, src, dst, alpha) +
           dst * NativeBlendFactor(modes >> 4u, src, dst, alpha);
}

float3 FiniteRadiance(float3 value)
{
    return all(isfinite(value)) ? max(value, 0.0f) : 0.0f;
}

struct NativeRadiance
{
    float3 direct, directSpecular, indirect, reflected, transmitted, emission;
    float3 indirectWeight, reflectedWeight, transmittedWeight;
    float3 atmosphere, normal, rrDiffuseAlbedo, rrSpecularAlbedo;
    float transmittance, roughness, opticalTransmission, reflectionDistance, parallaxPixels;
    float diffuseDistance;
    uint indirectSampled, sampleMask, rrMaterial, blendCode;
    float blendOpacity;
    uint skinGuide;
    float skinDepth;
};

// Without reconstruction, primary visibility is dead after the last
// per-pixel hit read. Composite can reuse its 16 bytes without raw signals.
bool CompactSkinPass()
{
    return (GuideFlags & (kNativeReconstruct | kNativeCompositeLighting)) == kNativeCompositeLighting;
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

void DecodeNativeComposition(inout NativeRadiance r, uint4 a, uint4 b)
{
    r.transmitted = UnpackRadiance(a.y);
    r.emission = UnpackRadiance(a.z);
    r.atmosphere = UnpackRadiance(a.w);
    r.indirectWeight = UnpackRadiance(b.x);
    r.reflectedWeight = UnpackRadiance(b.y);
    r.transmittedWeight = UnpackRadiance(b.z);
    r.transmittance = f16tof32(a.x & 65535u);
    r.blendCode = a.x >> 24u;
    r.blendOpacity = float((a.x >> 16u) & 255u) / 255.0f;
}

float3 CompositeNativeRadiance(NativeRadiance r)
{
    const float3 front = FiniteRadiance(r.direct) + FiniteRadiance(r.directSpecular) + FiniteRadiance(r.indirect * r.indirectWeight) +
        FiniteRadiance(r.reflected * r.reflectedWeight) + FiniteRadiance(r.emission);
    const float3 surface = r.blendCode != 0u ? NativeBlend(front, FiniteRadiance(r.transmitted), r.blendOpacity, r.blendCode) :
        front + FiniteRadiance(r.transmitted * r.transmittedWeight);
    return surface * saturate(r.transmittance) + FiniteRadiance(r.atmosphere);
}
