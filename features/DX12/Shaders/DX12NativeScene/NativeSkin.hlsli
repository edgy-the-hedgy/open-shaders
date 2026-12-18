#ifndef NATIVE_SKIN_HLSLI
#define NATIVE_SKIN_HLSLI

#include "Common/SkinWetness.hlsli"

// Same diffusion profile as Skin::SSSSTransmittance. Evaluate the distance
// terms once per surface and apply the light-dependent wrap in NativeLighting.
float3 NativeSkinDiffusion(float thickness, float depth)
{
    const float d = 8.25f * abs(thickness) / max(depth, 1e-4f);
    const float dd = -d * d;
    return float3(0.233f, 0.455f, 0.649f) * exp(dd / 0.0064f) +
           float3(0.100f, 0.336f, 0.344f) * exp(dd / 0.0484f) +
           float3(0.118f, 0.198f, 0.000f) * exp(dd / 0.187f) +
           float3(0.113f, 0.007f, 0.007f) * exp(dd / 0.567f) +
           float3(0.358f, 0.004f, 0.000f) * exp(dd / 1.99f) +
           float3(0.078f, 0.000f, 0.000f) * exp(dd / 7.41f);
}

float NativeSkinWetness(NativeGeometrySurface s, float2 uv, float strength, float mask)
{
    // FaceGen uses the head UV directly. RGB-tinted skin uses the body scale.
    const float scale = (s.materialFeatures & 32u) != 0u ? s.landPbrScales[1].w : 1.0f;
    const float4 params = s.landPbrScales[3];
    return Skin::PerlinNoise(uv * scale, params.x, params.y, params.z, strength) * mask * s.pbrExtra.z;
}

void EvaluateNativeSkin(inout MaterialSample m, NativeGeometrySurface s, float2 uv, float2 dx, float2 dy,
    float3 tangent, float3 bitangent, float3 view, float z, float gloss)
{
    m.skinProfile = true;
    m.baseColor *= s.pbrSubsurface.w;
    m.roughness = saturate(s.pbrScales.x - s.pbrCoat.w * gloss);
    m.skinSecondaryRoughness = s.pbrScales.y;
    m.skinSecondaryWeight = saturate(s.pbrScales.w);
    m.specular = saturate(s.pbrScales.z);
    m.specularTint = 1.0f;
    m.fuzz = s.pbrFuzz.x;
    m.fuzzRoughness = s.pbrFuzz.y;
    m.fuzzColor = s.pbrFuzz.zzz;

    float4 texel;
    if (!NativeNormalOnly(s.propertiesIndex) &&
        MaterialMapLevel(s, s.propertiesIndex, uv, NativeMapMip(s.propertiesIndex, dx, dy), texel))
    {
        m.roughness = texel.r * s.pbrCoat.x;
        m.skinSecondaryRoughness = texel.r * s.pbrCoat.y;
        m.fuzz *= saturate(texel.g);
        m.ao = saturate(texel.b);
        m.specular = saturate(0.08f * texel.a * s.pbrCoat.z);
    }

    float thickness = 1.0f;
    if (MaterialMapLevel(s, s.heightIndex, uv, NativeMapMip(s.heightIndex, dx, dy), texel))
        thickness = 1.0f - saturate(texel.r);
    m.scatterColor = m.baseColor * s.pbrSubsurface.x * NativeSkinDiffusion(thickness, s.pbrSubsurface.y);
    m.transmission = 0.0f;

    // Model-space heads derive this frame from the hit triangle UVs.
    const float3 basisNormal = m.normal;
    const float3 t = SafeNormal(tangent - m.normal * dot(tangent, m.normal), 0.0f);
    const float3 b = cross(m.normal, t) * (dot(cross(m.normal, t), bitangent) < 0.0f ? -1.0f : 1.0f);
    if (NativeTextureReady(s.feature2Index) && dot(t, t) > 0.5f)
    {
        NativeGeometrySurface tile = s;
        tile.clampMode = 3u;
        const float scale = s.pbrExtra.y;
        if (MaterialMapLevel(tile, s.feature2Index, uv * scale, NativeMapMip(s.feature2Index, dx * scale, dy * scale), texel))
        {
            float3 detail = texel.xyz * 2.0f - 1.0f;
            float mask = 1.0f;
            if (NativeNormalOnly(s.feature2Index))
                detail.z = sqrt(saturate(1.0f - dot(detail.xy, detail.xy)));
            else if (MaterialMapLevel(s, s.feature2Index, uv, NativeMapMip(s.feature2Index, dx, dy), texel))
                mask = saturate(texel.a);
            const float3 mapped = SafeNormal(m.normal * max(detail.z, 1e-4f) +
                (t * detail.x + b * detail.y) * (s.pbrExtra.x * mask), m.normal);
            if (dot(mapped, m.geometricNormal) > 0.0f) m.normal = mapped;
        }
    }

    // The dry lobes and diffusion guide keep the detail normal. The film
    // has its own normal from the wetness field and authored wet mask.
    if (NativeWetness.EnableWetnessEffects)
    {
        const float4 dynamicWet = s.landPbrScales[2];
        const float waterLevel = dynamicWet.z + dynamicWet.w;
        const float water = dynamicWet.y * (1.0f - smoothstep(waterLevel - 2.5f, waterLevel + 2.5f, z));
        const float strength = clamp(dynamicWet.x + water + s.pbrExtra.w, 0.0f, 2.0f);
        const float mip = NativeMapMip(s.featureIndex, dx, dy);
        const bool hasMap = !NativeNormalOnly(s.featureIndex) && MaterialMapLevel(s, s.featureIndex, uv, mip, texel);
        const float mask = hasMap ? saturate(texel.a) : 1.0f;
        m.skinResponse = saturate(s.pbrExtra.z * mask);
        const float wet = NativeSkinWetness(s, uv, strength, mask);
        m.skinWetness = saturate(wet);
        m.film.normal = m.normal;
        if (wet > 0.0f && dot(t, t) > 0.5f)
        {
            float3 wetNormal = float3(0, 0, 1);
            const float heightScale = s.landPbrScales[3].w * 0.0005f;
            if (heightScale != 0.0f && abs(dx.x * dy.y - dx.y * dy.x) >= EPSILON_DIVISION)
            {
                float2 gradient;
                [loop] for (uint axis = 0u; axis < 2u; ++axis)
                {
                    const float2 tap = uv + (axis == 0u ? dx : dy);
                    float4 neighbor;
                    const float alpha = hasMap && MaterialMapLevel(s, s.featureIndex, tap, mip, neighbor) ?
                        saturate(neighbor.a) : mask;
                    gradient[axis] = NativeSkinWetness(s, tap, strength, alpha) - wet;
                }
                wetNormal = CalculateNormalFromHeightGradient(gradient.x, gradient.y, heightScale, dx, dy);
            }
            if (hasMap) wetNormal = ReorientNormal(texel.xyz * 2.0f - 1.0f, wetNormal);
            wetNormal = lerp(wetNormal, float3(0, 0, 1), saturate(s.pbrExtra.w - 1.0f));
            const float3 detail = float3(dot(m.normal, t), dot(m.normal, b), dot(m.normal, basisNormal));
            const float3 combined = ReorientNormal(detail, wetNormal);
            const float3 mapped = SafeNormal(t * combined.x + b * combined.y + basisNormal * combined.z, m.normal);
            if (dot(mapped, m.geometricNormal) > 0.0f)
                m.film.normal = SafeNormal(lerp(m.normal, mapped, m.skinWetness), m.normal);
        }
    }
    const float edge = (0.04f + 0.96f * pow(1.0f - saturate(dot(m.normal, view)), 5.0f)) * s.pbrSubsurface.z;
    m.roughness = clamp(m.roughness + edge, 0.02f, 1.0f);
    m.skinSecondaryRoughness = clamp(m.skinSecondaryRoughness + edge, 0.02f, 1.0f);
}

#endif
