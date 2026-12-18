#ifndef NATIVE_PROCEDURAL_MATERIALS_HLSLI
#define NATIVE_PROCEDURAL_MATERIALS_HLSLI

static const uint MaterialAuthoredSnow = 512u;
static const uint MaterialSnowSurface = 1024u;
static const uint MaterialIceSurface = 2048u;

float NativeMaterialNoise(float3 p)
{
    // Continuous world-space detail; no screen-space derivatives or texture atlas.
    return 0.5f + 0.5f * sin(dot(p, float3(1.37f, 2.11f, 0.83f)) +
        sin(dot(p, float3(-0.74f, 1.21f, 1.63f))));
}

float3 NativeProceduralNormal(float3 normal, float3 gradient)
{
    return SafeNormal(normal - (gradient - normal * dot(gradient, normal)), normal);
}

bool SampleWinterTexture(NativeGeometrySurface s, uint index, float2 uv, bool clampUV, out float4 texel)
{
    s.materialIndex = index;
    s.clampMode = clampUV ? 0u : 3u;
    return SampleSourceDiffuse(s, uv, texel);
}

float NativeWinterExposure(float3 p, float3 normal);

void ApplyNativeWinter(inout MaterialSample m, NativeGeometrySurface s, PrimaryPayload hit, float3 p, float vertexAlpha, bool primary)
{
    if (m.kind == MaterialWater || m.kind == MaterialSkin || m.kind == MaterialHair || m.kind == MaterialEye)
        return;
    const bool authored = (s.materialFeatures & MaterialAuthoredSnow) != 0u;
    const bool snow = (s.materialFeatures & MaterialSnowSurface) != 0u;
    const bool ice = (s.materialFeatures & MaterialIceSurface) != 0u;
    const bool exteriorStatic = SurfaceEnvironment.w > 0.5f && (hit.surface & kPrimaryDynamicSurfaceBit) == 0u;
    const bool weather = exteriorStatic && WinterOptions.w > 0.0f && SurfaceEnvironment.y > 0.0f;
    const bool seasonal = exteriorStatic && WinterOptions.z > 0.0f;
    if (!authored && !snow && !ice && !weather && !seasonal)
        return;

    // Original Snow Cover's weather accumulation, slope response and main/alt
    // material selection, evaluated on the DXR surface rather than raster derivatives.
    const float slope = saturate(m.geometricNormal.z);
    const float noise = NativeMaterialNoise(p * 0.018f);
    const float weatherRange = 1.0f - smoothstep(60000.0f, 150000.0f, hit.distance);
    const float amount = SurfaceEnvironment.y;
    const float accumulation = weather ? saturate(amount * amount * amount *
        max(500.0f, SurfaceEnvironment.z) / 500.0f * weatherRange * slope) : 0.0f;
    float environment = 0.0f;
    if (seasonal)
    {
        float4 map;
        const bool mapReady = SampleWinterTexture(s, WinterAltIndices.z, p.xy * WinterMap.xy + WinterMap.zw, true, map);
        if (mapReady || WinterAltIndices.z == 0xffffffffu)
            environment = saturate((p.z + WinterClimate.x + ((mapReady ? map.r : 0.5f) - 0.5f) * WinterClimate.z) /
                max(WinterClimate.y, 1.0f));
    }
    const float authoredCoverage = authored ? smoothstep(0.0f, 1.0f, 5.0f * (0.1f + slope * vertexAlpha - 0.35f - 0.2f * noise)) : 0.0f;
    float climateCoverage = max(environment, accumulation) * smoothstep(WinterAngles.x, WinterAngles.y, slope);
    if (primary && climateCoverage > authoredCoverage && !snow && !ice)
        climateCoverage *= NativeWinterExposure(p, m.geometricNormal);
    float coverage = max(authoredCoverage, climateCoverage);
    if (snow || ice)
        coverage = 1.0f;
    if (coverage <= 0.0f)
        return;

    const float materialNoise = sin(p.z * 0.01f + cos(p.x * p.y * 0.01f) * 0.025f) * 0.05f;
    const bool alternate = ice || (!snow && (1.0f - abs(slope - WinterAngles.w) + materialNoise > 1.0f - abs(slope - WinterAngles.z)));
    const float fine = NativeMaterialNoise(p * 0.21f);
    const float detailFade = 1.0f - smoothstep(1200.0f, 6000.0f, hit.distance);
    const float3 gradient = float3(cos(p.x * 0.21f + noise), cos(p.y * 0.19f - noise), sin(p.z * 0.17f));
    float3 winterNormal = NativeProceduralNormal(m.normal, gradient * detailFade * (alternate ? 0.035f : 0.12f));
    float3 color = alternate ? lerp(float3(0.38f, 0.56f, 0.68f), float3(0.74f, 0.83f, 0.89f), noise) :
        lerp(float3(0.62f, 0.70f, 0.77f), float3(0.92f, 0.95f, 0.98f), 0.6f * noise + 0.4f * fine);
    float roughness = alternate ? lerp(0.055f, 0.23f, noise) : lerp(0.6f, 0.85f, fine);
    float specular = alternate ? 0.035f : 0.02f;
    float ao = 1.0f, metallic = 0.0f;
    const uint3 indices = alternate ? uint3(WinterMainIndices.w, WinterAltIndices.xy) : WinterMainIndices.xyz;
    const float2 uv = frac(WinterClimate.w * p.xy / 100.0f);
    float4 texel;
    if (SampleWinterTexture(s, indices.x, uv, false, texel))
        color = texel.rgb;
    if (SampleWinterTexture(s, indices.y, uv, false, texel))
        winterNormal = NativeProceduralNormal(m.normal, float3(-texel.xy * 2.0f + 1.0f, 0.0f) * detailFade);
    if (SampleWinterTexture(s, indices.z, uv, false, texel))
    {
        roughness = clamp(texel.r, 0.045f, 1.0f);
        metallic = saturate(texel.g);
        ao = saturate(texel.b);
        specular = saturate(texel.a * (alternate ? WinterOptions.y : WinterOptions.x));
    }
    const float4 tint = alternate ? WinterAltTint : WinterMainTint;
    const float3 winterColor = snow || ice ? lerp(m.baseColor, color * tint.rgb, 0.35f) : color * tint.rgb;
    m.baseColor = lerp(m.baseColor, winterColor, coverage * tint.a);
    m.normal = SafeNormal(lerp(m.normal, winterNormal, coverage), m.normal);
    if (dot(m.normal, m.geometricNormal) <= 0.0f)
        m.normal = m.geometricNormal;
    m.roughness = lerp(m.roughness, roughness, coverage);
    m.specular = lerp(m.specular, specular, coverage);
    m.metallic = lerp(m.metallic, metallic, coverage);
    m.ao = lerp(m.ao, ao, 0.5f * coverage);
    m.coat *= 1.0f - coverage;
    m.transmission *= 1.0f - coverage;
    m.emission *= 1.0f - coverage;
}

float2 NativeWaveSlope(float2 p, float2 direction, float frequency, float amplitude, float phase)
{
    return direction * (amplitude * frequency * cos(dot(p, direction) * frequency + phase));
}

void ApplyWaterMaterial(inout MaterialSample m, NativeGeometrySurface s, float3 p, float distance)
{
    const float t = SurfaceEnvironment.x;
    const float fade = 1.0f - smoothstep(1000.0f, 9000.0f, distance);
    float2 slope = NativeWaveSlope(p.xy, float2(0.8944f, 0.4472f), 0.018f, 1.35f, t) +
        NativeWaveSlope(p.xy, float2(-0.3162f, 0.9487f), 0.043f, 0.65f, -2.0f * t);
    slope += fade * (NativeWaveSlope(p.xy, float2(0.6f, -0.8f), 0.16f, 0.14f, 3.0f * t) +
        NativeWaveSlope(p.xy, float2(-0.8f, -0.6f), 0.31f, 0.045f, -4.0f * t));
    // Sample authored normals in world space so the animation stays continuous
    // across cell boundaries and meshes without UV streams.
    const uint3 maps = uint3(s.normalIndex, s.propertiesIndex, s.featureIndex);
    float2 detail = 0.0f;
    bool textured = false;
    s.clampMode = 3u;
    [unroll] for (uint layer = 0u; layer < 3u; ++layer)
    {
        if (maps[layer] >= DiffuseCount || s.pbrExtra[layer] <= 0.0f) continue;
        const float scale = clamp(s.pbrFuzz[layer], 0.01f, 256.0f);
        const float2 velocity = layer == 0u ? float2(1, 0) : (layer == 1u ? float2(-1, 1) : float2(0, -2));
        const float2 offset = maps[layer] == WaterNormalMaps[layer] ? WaterMotion[layer].xy : velocity * (t / 6.2831853f);
        const float2 uv = p.xy * scale / 4096.0f + offset;
        float4 texel;
        if (!MaterialMapLevel(s, maps[layer], uv, max(0.0f, log2(max(distance * scale, 1.0f) / 2048.0f)), texel))
            continue;
        detail += (texel.xy * 2.0f - 1.0f) * min(s.pbrExtra[layer], 1.0f);
        textured = true;
    }
    if (textured) slope = slope * 0.25f + clamp(detail, -0.5f, 0.5f) * lerp(0.25f, 1.0f, fade);
    // Keep foam local to an animated, matching river surface. Its final
    // coverage depends on the optical path to actual submerged geometry.
    if (textured && maps.x < DiffuseCount && maps.x == WaterNormalMaps.x && WaterMotion[0].z > 0.5f)
    {
        const float agitation = length(detail) * clamp(WaterMotion[0].w, 0.5f, 2.0f);
        m.waterFoam = fade * smoothstep(0.08f, 0.32f, agitation);
    }
    m.normal = NativeProceduralNormal(m.geometricNormal, float3(slope, 0.0f));
    m.ior = 1.333f;
    m.specular = 0.0204f;
    m.baseColor = float3(0.012f, 0.035f, 0.048f);
    m.roughness = lerp(0.045f, 0.075f, saturate(length(slope) * 5.0f));
    m.transmission = 1.0f;
    m.scatterColor = float3(0.76f, 0.90f, 0.96f);
    m.waterFogDistance = 768.0f;
    m.waterShallow = m.baseColor;
    if ((s.materialFeatures & 1u) != 0u)
    {
        m.waterShallow = s.pbrSubsurface.rgb * WaterMultiplier.rgb;
        m.baseColor = s.pbrCoat.rgb * WaterMultiplier.rgb;
        m.waterFogDistance = max(1.0f, s.pbrSubsurface.w);
        m.specular = saturate(m.specular * s.pbrCoat.w);
        m.roughness = clamp(sqrt(2.0f / (s.pbrScales.x + 2.0f)), 0.035f, 0.35f);
        m.ior = lerp(1.0001f, 1.333f, saturate(s.pbrScales.y));
        m.scatterColor = 1.0f;
    }
    m.metallic = 0.0f;
    m.ao = 1.0f;
    m.emission = 0.0f;
}
#endif
