#ifndef NATIVE_PROCEDURAL_MATERIALS_HLSLI
#define NATIVE_PROCEDURAL_MATERIALS_HLSLI

static const uint MaterialAuthoredSnow = 512u;
#include "NativeSnowMaterial.hlsli"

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

float NativeWaterHeight(float2 p)
{
    const int2 cell = int2(floor(p / 4096.0f) - WeatherWaterGrid.xy);
    if (any(cell < 0) || any(cell >= int(WeatherWaterGrid.z))) return WATER_HEIGHT_NO_TILE_SENTINEL;
    const uint index = uint(cell.y) * uint(WeatherWaterGrid.z) + uint(cell.x);
    return WeatherWaterHeights[index / 4u][index % 4u];
}

float NativeSnowMelt(float3 p)
{
    float melt = 0.0f;
    [loop] for (uint i = 0u; i < min(uint(WinterMelt.x), 8u); ++i)
    {
        const float3 delta = p - WinterFires[i].xyz;
        const float radius = WinterFires[i].w * WinterMelt.z;
        if (radius > 0.0f)
            melt = max(melt, 1.0f - smoothstep(0.25f * radius * radius, radius * radius, dot(delta, delta)));
    }
    return saturate(melt * WinterMelt.y);
}

float NativeExposureAtHit(float3 p, inout MaterialSample m)
{
    if (m.skyExposure < 0.0f)
        m.skyExposure = NativeWinterExposure(p, m.geometricNormal);
    return m.skyExposure;
}

float2 NativeProjectionPlane(float3 p, uint axis)
{
    return axis == 0u ? p.yz : (axis == 1u ? p.xz : p.xy);
}

// A per-reference single-pass material uses world-space projection. The
// underlying mesh and texture set can be shared by differently painted statics.
void ApplyNativeProjection(inout MaterialSample m, NativeGeometrySurface s, float3 p, float vertexAlpha, float distance, bool primary,
    float3 vertexNormal, float3 edge1, float3 edge2)
{
    const float4 axisSpec = asfloat(uint4(s.landNormal[0], s.landNormal[1], s.landNormal[2], s.landNormal[3]));
    const float4 falloff = asfloat(uint4(s.landHeight[0], s.landHeight[1], s.landHeight[2], s.landHeight[3]));
    const float4 tint = s.landPbrScales[4];
    const float3 axis = SafeNormal(axisSpec.xyz, float3(0, 0, 1));
    const float coverage = smoothstep(-0.1f, 0.1f, dot(m.normal, axis) * vertexAlpha -
        falloff.x * NativeMaterialNoise(p * (0.01f * falloff.z)) - falloff.y);
    if (coverage <= 0.0f) return;
    const float scale = 0.01f * falloff.w;
    const float3 coord = p * scale;
    // Common/Triplanar.hlsli selects eligible axes from the face and blends
    // them with the smooth mesh normal before sampling any normal map.
    const float3 face = abs(m.geometricNormal);
    const float3 smooth2 = vertexNormal * vertexNormal;
    float3 weights = smooth2 * smooth2 * smooth2 * step(0.4f, face);
    if (dot(weights, 1.0f.xxx) < 1e-8f)
        weights = face * step(0.4f, face);
    weights /= max(weights.x + weights.y + weights.z, 1e-8f);

    // Reconstruct the screen-to-barycentric differential once. World-space
    // projection is independent of the source mesh's texture parameterization.
    NativeUvTriangle basis;
    basis.e1 = edge1;
    basis.e2 = edge2;
    basis.uv1 = float2(1, 0);
    basis.uv2 = float2(0, 1);
    float2 bx = 0.0f, by = 0.0f;
    const bool preciseFootprint = primary && NativeParallaxFootprint(basis, p, bx, by);
    const float3 worldDx = (edge1 * bx.x + edge2 * bx.y) * scale;
    const float3 worldDy = (edge1 * by.x + edge2 * by.y) * scale;
    const float cone = max(1e-6f, scale * distance * 2.0f / max(float(Size.y), 1.0f));
    const uint colorMap = s.landProperties[4], normalMap = s.landNormal[4];
    float3 color = 0.0f, gradient = 0.0f;
    s.clampMode = 3u;
    [loop] for (uint i = 0u; i < 3u; ++i)
    {
        if (weights[i] <= 0.0f) continue;
        const float2 uv = NativeProjectionPlane(coord, i);
        const float2 dx = preciseFootprint ? NativeProjectionPlane(worldDx, i) : float2(cone, 0);
        const float2 dy = preciseFootprint ? NativeProjectionPlane(worldDy, i) : float2(0, cone);
        const float colorMip = NativeMapMip(colorMap, dx, dy);
        const float normalMip = NativeMapMip(normalMap, dx, dy);
        float4 texel;
        color += weights[i] * (MaterialMapLevel(s, colorMap, uv, colorMip, texel) ? texel.rgb : 1.0f);
        if (MaterialMapLevel(s, normalMap, uv, normalMip, texel))
        {
            const float2 n = texel.xy * 2.0f - 1.0f;
            gradient += weights[i] * (i == 0u ? float3(0, n) : (i == 1u ? float3(n.x, 0, n.y) : float3(n, 0)));
        }
    }
    const float3 perturbed = NativeProceduralNormal(m.normal, -gradient);
    if (dot(perturbed, m.geometricNormal) > 0.0f)
        m.normal = SafeNormal(lerp(m.normal, perturbed, coverage), m.normal);
    m.baseColor = lerp(m.baseColor, color * pow(max(tint.rgb, 0.0f), 2.2f), coverage);
    m.roughness = lerp(m.roughness, tint.w, coverage);
    m.specular = lerp(m.specular, axisSpec.w, coverage);
    m.metallic *= 1.0f - coverage;
    m.coat *= 1.0f - coverage;
    m.fuzz *= 1.0f - coverage;
    m.transmission *= 1.0f - coverage;
    m.subsurfaceShare *= 1.0f - coverage;
    m.treeWeight *= 1.0f - coverage;
    const float4 glints = asfloat(uint4(s.landProperties[0], s.landProperties[1], s.landProperties[2], s.landProperties[3]));
    LayerNativeGlints(glints, coverage, coverage, m);
}

void ApplyNativeWinter(inout MaterialSample m, NativeGeometrySurface s, PrimaryPayload hit, float3 p, float vertexAlpha, bool primary,
    float3 vertexNormal, float3 edge1, float3 edge2)
{
    if (m.kind == MaterialWater || m.kind == MaterialSkin || m.kind == MaterialHair || m.kind == MaterialEye)
        return;
    const bool projected = (s.flags & kGeometryHasProjection) != 0u;
    if (projected)
        ApplyNativeProjection(m, s, p, vertexAlpha, hit.distance, primary, vertexNormal, edge1, edge2);
    const bool authored = !projected && (s.materialFeatures & MaterialAuthoredSnow) != 0u;
    const bool terrain = m.kind == MaterialLandscape || m.kind == MaterialDistant;
    if (terrain || authored)
    {
        m.sheetOpacity = 1.0f;
        m.sheetRefraction = 0.0f;
        m.additiveEffect = false;
        m.blendCode = 0u;
        m.transmission = 0.0f;
    }
    const bool exteriorStatic = SurfaceEnvironment.w > 0.5f && (terrain || (hit.surface & kPrimaryDynamicSurfaceBit) == 0u);
    if (!terrain && !authored && (m.sheetOpacity < 1.0f || m.sheetRefraction > 0.0f || m.blendCode != 0u))
        return;
    const bool weather = exteriorStatic && WinterOptions.w > 0.0f && SurfaceEnvironment.y != 0.0f;
    const bool seasonal = exteriorStatic && WinterOptions.z > 0.0f;
    if (!authored && m.paintedSnow <= 0.0f && !weather && !seasonal)
        return;

    const float slope = saturate(m.normal.z);
    const float wobble = 1000.0f * sin(p.z * 0.001f + cos(p.x * p.y * 0.001f));
    // View distance is camera-relative even when the hit is a bounce.
    const float viewDistance = length(p - PositionAdjust.xyz);
    const float weatherRange = 1.0f - smoothstep(WinterFade.x, max(WinterFade.x + 1.0f, WinterFade.y + wobble), viewDistance);
    const float objectFade = terrain ? 1.0f : 1.0f - WinterRoof.w * smoothstep(WinterFade.z, WinterFade.w, viewDistance);
    const float disp = (m.surfaceHeight.x - 0.5f) * m.surfaceHeight.y;
    const float amount = SurfaceEnvironment.y;
    const float accumulation = weather ? clamp(amount * amount * amount *
        max(500.0f, SurfaceEnvironment.z) / 500.0f * weatherRange * max(WinterAngles.x, slope), -1.0f, 1.0f) : 0.0f;
    float environment = 0.0f;
    if (seasonal)
    {
        float4 map;
        const bool mapReady = SampleWinterTexture(s, WinterAltIndices.z, p.xy * WinterMap.xy + WinterMap.zw, true, map);
        float lift = 0.0f;
        if ((s.materialFeatures & (1u << 23u)) != 0u && WinterRoof.x > 0.0f)
        {
            const float3 relative = p - float3(s.row0.w, s.row1.w, s.row2.w);
            const float3 z = float3(s.row0.z, s.row1.z, s.row2.z);
            const float modelHeight = dot(relative, z) / max(dot(z, z), 1e-8f);
            lift = WinterRoof.x * smoothstep(0.5f * WinterRoof.y, WinterRoof.y, modelHeight) *
                smoothstep(WinterRoof.z, 1.0f, NativeExposureAtHit(p, m));
        }
        environment = (p.z + WinterClimate.x + lift + ((mapReady ? map.r : 0.5f) - 0.5f) * WinterClimate.z) /
            max(WinterClimate.y, 1.0f) + disp * 5.0f;
    }
    const float projection = authored ? smoothstep(-0.1f, 0.1f, slope * vertexAlpha - 0.35f - 0.2f * NativeMaterialNoise(p * 0.018f)) : 0.0f;
    const float painted = max(m.paintedSnow, projection);
    const float waterMask = smoothstep(-64.0f, 8.0f, NativeWaterHeight(p.xy) - p.z - disp);
    float climate = saturate(saturate(max(environment, accumulation)) - waterMask) *
        smoothstep(WinterAngles.x, WinterAngles.y, slope) * objectFade;
    if (climate > 0.0f && painted < 1.0f)
        climate *= NativeExposureAtHit(p, m) * (1.0f - NativeSnowMelt(p));
    // Seasonal accumulation covers only the exposed portion of the receiver.
    // The alternate world texture is a second snow recipe, never an ice switch.
    const float coverage = painted + (1.0f - painted) * saturate(climate);
    if (coverage <= 0.0f)
        return;

    NativeUvTriangle basis;
    basis.e1 = edge1;
    basis.e2 = edge2;
    basis.uv1 = float2(1, 0);
    basis.uv2 = float2(0, 1);
    float2 bx, by;
    NativeUvFootprint(basis, p, primary, hit.distance, bx, by);
    const float3 dx = edge1 * bx.x + edge2 * bx.y;
    const float3 dy = edge1 * by.x + edge2 * by.y;
    NativeSnowSurface snow;
    if (!NativeEvaluateSnowSurface(coverage, p, vertexNormal, NativeProceduralFootprint(dx, dy), primary, snow))
        return;

    m.snowCoverage = coverage;
    float3 color = snow.diffuseReflectance;
    float3 normal = snow.normal;
    float roughness = snow.roughness;
    float specular = snow.dielectricF0;
    float ao = 1.0f;
    if (climate > 0.0f && painted < 1.0f)
    {
        const float noise = sin(p.z * 0.01f + cos(p.x * p.y * 0.01f) * 0.025f) * 0.05f;
        const bool alternate = 1.0f - abs(slope - WinterAngles.w) + noise >
            1.0f - abs(slope - WinterAngles.z) + min(0.0f, accumulation) * WinterAngles.x;
        const uint3 indices = alternate ? uint3(WinterMainIndices.w, WinterAltIndices.xy) : WinterMainIndices.xyz;
        const float4 tint = alternate ? WinterAltTint : WinterMainTint;
        const float scale = WinterClimate.w / 100.0f;
        const float2 uv = (p.xy + m.normal.xy * (100.0f * disp)) * scale;
        const float2 du = dx.xy * scale, dv = dy.xy * scale;
        const float fraction = saturate((coverage - painted) / coverage);
        s.clampMode = 3u;
        float4 texel;
        if (MaterialMapLevel(s, indices.x, uv, NativeMapMip(indices.x, du, dv), texel))
            color = lerp(color, texel.rgb * tint.rgb, fraction * tint.a);
        if (MaterialMapLevel(s, indices.y, uv, NativeMapMip(indices.y, du, dv), texel))
            normal = NativeProceduralNormal(normal, float3(1.0f - texel.xy * 2.0f, 0.0f) * fraction);
        if (MaterialMapLevel(s, indices.z, uv, NativeMapMip(indices.z, du, dv), texel))
        {
            // Preserve authored variation without replacing the broad grain lobe with polished ice.
            roughness = lerp(roughness, max(snow.roughness, saturate(texel.r)), fraction);
            ao = lerp(1.0f, saturate(texel.b), 0.5f * fraction);
            specular = lerp(specular, saturate(texel.a * (alternate ? WinterOptions.y : WinterOptions.x)), fraction);
        }
    }
    m.baseColor = lerp(m.baseColor, color, coverage);
    m.normal = SafeNormal(lerp(m.normal, normal, coverage), m.normal);
    if (dot(m.normal, m.geometricNormal) <= 0.0f)
        m.normal = m.geometricNormal;
    m.roughness = lerp(m.roughness, roughness, coverage);
    m.specular = lerp(m.specular, specular, coverage);
    m.specularTint = lerp(m.specularTint, 1.0f, coverage);
    m.ao = lerp(m.ao, ao, coverage);
    m.metallic *= 1.0f - coverage;
    m.coat *= 1.0f - coverage;
    m.fuzz *= 1.0f - coverage;
    // Only the weather layer adds the world's glint profile. Preserve
    // the authored grain on painted snow, including dry weather.
    LayerNativeGlints(WinterGlint, coverage, coverage - painted, m);
    m.thinSpecular = lerp(m.thinSpecular, 1.0f, coverage);
    m.transmission *= 1.0f - coverage;
    m.subsurfaceShare *= 1.0f - coverage;
    m.treeWeight *= 1.0f - coverage;
    m.emission *= 1.0f - coverage;
    m.sheetOpacity = lerp(m.sheetOpacity, 1.0f, coverage);
    m.sheetRefraction *= 1.0f - coverage;
    if (coverage >= 1.0f)
    {
        m.blendCode = 0u;
        m.additiveEffect = false;
    }
}

float2 NativeWaveSlope(float2 p, float2 direction, float frequency, float amplitude, float phase)
{
    return direction * (amplitude * frequency * cos(dot(p, direction) * frequency + phase));
}

// A cell contains 64x64 flow vectors. Decode each vector before filtering
// so opposing currents cannot cancel or make the UV footprint collapse.
// World Y grows north while DDS rows grow south.
bool NativeRiverSlope(NativeGeometrySurface s, float2 position, float distance, out float2 slope, out float strength, out float3 rainFlow)
{
    rainFlow = 0.0f;
    slope = 0.0f;
    strength = 0.0f;
    if (FlowGrid.z == 0.0f || (s.materialFeatures & 2u) == 0u || !all(isfinite(position)))
        return false;
    const uint normalMap = NativeTextureReady(s.feature2Index) ? s.feature2Index :
        (s.normalIndex < DiffuseCount && s.normalIndex == WaterNormalMaps.x ? WaterNormalMaps.w : 0xffffffffu);
    if (!NativeTextureReady(normalMap)) return false;
    const float2 cell = position / 4096.0f;
    const float2 grid = (cell - FlowGrid.xy) * 64.0f - 0.5f;
    if (any(grid < -1.0f) || any(grid >= FlowGrid.z * 64.0f)) return false;
    const int2 first = int2(floor(grid));
    const float2 fraction = frac(grid);
    const float4 rate = float4(8.0f, 8.48f, 10.64f, 9.92f);
    const float4 shift = float4(0.0f, 0.62f, 0.27f, 0.0f);
    const float2 scrollPosition = float2(cell.x, -cell.y) * 64.0f;
    const float footprint = max(1e-6f, distance / (32.0f * max(1.0f, float(Size.y))));
    const float mip = NativeMapMip(normalMap, float2(footprint, 0), float2(0, footprint));
    float total = 0.0f, energy = 0.0f;
    [loop] for (uint tap = 0u; tap < 4u; ++tap)
    {
        const int2 neighbor = int2(tap & 1u, tap >> 1u);
        const int2 pointXY = first + neighbor;
        if (any(pointXY < 0) || any(pointXY >= int(FlowGrid.z) * 64)) continue;
        const uint2 tile = uint2(pointXY) >> 6u;
        const uint offset = tile.y * uint(FlowGrid.z) + tile.x;
        const uint index = FlowCells[offset >> 2u][offset & 3u];
        if (!NativeTextureReady(index)) continue;
        const uint descriptor = NonUniformResourceIndex(index);
        uint width, height;
        DiffuseTextures[descriptor].GetDimensions(width, height);
        if (width != 64u || height != 64u) continue;
        const int2 pixel = int2(pointXY.x & 63, 63 - (pointXY.y & 63));
        const float4 flow = saturate(DiffuseTextures[descriptor].Load(int3(pixel, 0)));
        const float2 rotation = flow.xy * 2.0f - 1.0f;
        if (dot(rotation, rotation) < 1e-4f || !any(flow > 0.0f)) continue;
        const float frequency = sqrt(1.01f - flow.b);
        const float2 rotated = float2(dot(scrollPosition, float2(rotation.x, -rotation.y)),
            dot(scrollPosition, rotation.yx)) * frequency;
        // Anchor the phase to the texel, independent of which quad owns the hit.
        const uint phase = (uint(pixel.y & 1) << 1u) | uint(pixel.x & 1);
        const float2 uv = rotated + shift[phase] - float2(frac(rate[phase] * FlowGrid.w * flow.a), 0);
        const float2 blend = lerp(1.0f - fraction, fraction, float2(neighbor));
        const float weight = blend.x * blend.y;
        float4 texel;
        if (!MaterialMapLevel(s, normalMap, uv, max(0.0f, mip + log2(frequency)), texel)) continue;
        slope += weight * (0.5f - texel.xy);
        strength += weight * flow.b;
        // Match Water.hlsl's world-space flow direction. Alpha controls
        // travel speed, whereas blue scales the surface wave amplitude.
        rainFlow += weight * float3(-scrollPosition * frequency * rotation, flow.a);
        total += weight;
        energy += weight * weight;
    }
    if (total < 1e-4f) return false;
    slope /= max(sqrt(energy), 1e-4f);
    strength = saturate(strength / total);
    rainFlow /= total;
    return true;
}

void ApplyWaterMaterial(inout MaterialSample m, NativeGeometrySurface s, float3 p, float distance,
    float2 meshUV, float3 tangent, float3 bitangent)
{
    const float t = FlowGrid.w;
    const bool objectUV = (s.materialFeatures & 8u) != 0u && (s.materialFeatures & 2u) == 0u &&
        dot(tangent, tangent) > 0.5f && all(isfinite(meshUV));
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
    [loop] for (uint layer = 0u; layer < 3u; ++layer)
    {
        if (maps[layer] >= DiffuseCount || s.pbrExtra[layer] <= 0.0f) continue;
        const float scale = clamp(s.pbrFuzz[layer], 0.01f, 256.0f);
        const float2 velocity = layer == 0u ? float2(1, 0) : (layer == 1u ? float2(-1, 1) : float2(0, -2));
        const float2 offset = maps[layer] == WaterNormalMaps[layer] ? WaterMotion[layer].xy : velocity * (t / 6.2831853f);
        const float2 uv = (objectUV ? meshUV * (1000.0f / 4096.0f) : p.xy / 4096.0f) * scale + offset;
        float4 texel;
        if (!MaterialMapLevel(s, maps[layer], uv, max(0.0f, log2(max(distance * scale, 1.0f) / 2048.0f)), texel))
            continue;
        detail += (texel.xy * 2.0f - 1.0f) * min(s.pbrExtra[layer], 1.0f);
        textured = true;
    }
    if (textured) slope = slope * 0.25f + clamp(detail, -0.5f, 0.5f) * lerp(0.25f, 1.0f, fade);
    float2 river;
    float current;
    float3 rainFlow = 0.0f;
    if (fade > 0.0f && NativeRiverSlope(s, p.xy, distance, river, current, rainFlow))
    {
        const float blend = (s.materialFeatures & 4u) != 0u ? current : 1.0f;
        slope = lerp(slope, river, fade * blend);
        m.waterFoam = fade * smoothstep(0.08f, 0.32f, length(river) * (1.0f + current) *
            clamp(s.pbrScales.z, 0.5f, 2.0f));
    }
    else if ((s.materialFeatures & 2u) != 0u && textured && maps.x == WaterNormalMaps.x && WaterMotion[0].z > 0.5f)
        m.waterFoam = fade * smoothstep(0.08f, 0.32f, length(detail) * clamp(WaterMotion[0].w, 0.5f, 2.0f));
    const float3 gradient = objectUV ? tangent * slope.x + bitangent * slope.y : float3(slope, 0.0f);
    m.normal = NativeProceduralNormal(m.geometricNormal, gradient);
    const float3 relative = p - PositionAdjust.xyz;
    const float rainDistance2 = dot(relative, relative);
    const float range2 = 3.0f * NativeWetness.RaindropFxRange * NativeWetness.RaindropFxRange;
    if (NativeWetness.EnableWetnessEffects && NativeWetness.EnableRaindropFx && NativeWetness.EnableRipples &&
        NativeWetness.Raining > 0.0f && SurfaceEnvironment.w > 0.5f && rainDistance2 < range2 && m.normal.z > 0.0f)
    {
        const float exposure = NativeExposureAtHit(p, m);
        if (exposure > 0.05f)
        {
            const float strength = exposure * exposure * saturate(3.0f * (1.0f - rainDistance2 / range2));
            const float2 offset = WetnessEffects::GetFlowAwareRippleOffset(rainFlow.xy, rainFlow.z, FlowGrid.w);
            // Splash intensity is a raster debug output. Only the ripple
            // normal contributes to the baseline water surface.
            const float4 drops = WetnessEffects::GetRainDrops(p + m.normal * 16.0f, NativeWetness.Time,
                m.normal, strength, offset, true, false);
            m.normal = SafeNormal(ReorientNormal(SafeNormal(drops.xyz, float3(0, 0, 1)), m.normal), m.normal);
        }
    }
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
