#ifndef NATIVE_WET_SURFACES_HLSLI
#define NATIVE_WET_SURFACES_HLSLI

// Screen-space changes in the barycentric coordinates of this hit.
// Ray cones cover secondary paths, where neighboring camera rays do not
// describe the visible face.
void NativeSurfaceGradients(float3 p, float3 e1, float3 e2, float distance, bool primary,
    out float3 worldDx, out float3 worldDy, out float2 bx, out float2 by)
{
    NativeUvTriangle basis;
    basis.e1 = e1;
    basis.e2 = e2;
    basis.uv1 = float2(1, 0);
    basis.uv2 = float2(0, 1);
    NativeUvFootprint(basis, p, primary, distance, bx, by);
    worldDx = e1 * bx.x + e2 * bx.y;
    worldDy = e1 * by.x + e2 * by.y;
}

float NativeHeightWidth(MaterialSample m, NativeGeometrySurface s, float2 dx, float2 dy)
{
    if (m.reliefIndex == 0xffffffffu || m.surfaceHeight.y <= 0.0f) return 0.01f;
    float4 a, b;
    if (!MaterialMapLevel(s, m.reliefIndex, m.reliefUv + dx, m.reliefMip, a) ||
        !MaterialMapLevel(s, m.reliefIndex, m.reliefUv + dy, m.reliefMip, b)) return 0.01f;
    const float2 heights = m.reliefAlpha != 0u ? float2(a.a, b.a) : float2(a.r, b.r);
    return dot(abs(heights - m.surfaceHeight.x), float2(1, 1));
}

// BindVertices is already retained with this BLAS. Its positions stay in
// model space while the skinning dispatch writes world-space positions.
bool NativeRainChart(PrimaryPayload hit, float2 bx, float2 by, out float3 model, out float3 mx, out float3 my)
{
    model = mx = my = 0.0f;
    if ((hit.surface & kPrimaryDynamicSurfaceBit) == 0u) return false;
    NativeDynamicPart part;
    if (!FindDynamicPart(hit.surface & ~kPrimaryDynamicSurfaceBit, hit.primitive, part) ||
        part.bindBuffer >= GeometryBufferCount || part.indexBuffer >= GeometryBufferCount) return false;
    const uint3 idx = GeometryBuffers[NonUniformResourceIndex(part.indexBuffer)].Load3(
        part.surface.indexOffset + (hit.primitive - part.firstPrimitive) * 12u);
    if (any(idx >= part.surface.vertexCount) || any(idx < part.firstVertex) ||
        any(idx - part.firstVertex >= part.surface.attributeVertexCount)) return false;
    const uint buffer = NonUniformResourceIndex(part.bindBuffer);
    const float3 a = asfloat(GeometryBuffers[buffer].Load3(idx.x * kCharacterBindStride));
    const float3 e1 = asfloat(GeometryBuffers[buffer].Load3(idx.y * kCharacterBindStride)) - a;
    const float3 e2 = asfloat(GeometryBuffers[buffer].Load3(idx.z * kCharacterBindStride)) - a;
    const float3 w = DecodeBarycentrics(hit.barycentrics);
    model = a + e1 * w.y + e2 * w.z;
    mx = e1 * bx.x + e2 * bx.y;
    my = e1 * by.x + e2 * by.y;
    return all(isfinite(model)) && all(isfinite(mx)) && all(isfinite(my));
}

void ApplyNativeCharacterRain(inout MaterialSample m, PrimaryPayload hit, float3 relative, float3 vertexNormal,
    float exposure, bool weapon, float3 worldDx, float3 worldDy, float2 bx, float2 by)
{
    if (weapon && !NativeWetness.EnableWeaponRainDrops) return;
    m.dropNormal = m.normal;
    float3 drop = 0.0f;
    const float range = CharacterRainSpots::SpotDrawDistance;
    if (exposure > 0.0f && dot(relative, relative) < range * range)
    {
        float3 model, mx, my;
        if (NativeRainChart(hit, bx, by, model, mx, my))
        {
            // Difference the same attached height field only on covered hits.
            // No neighbor ray or screen derivative is needed for either axis.
            float2 gradient = 0.0f;
            [loop] for (uint tap = 0u; tap < 3u; ++tap)
            {
                const float3 offset = tap == 0u ? 0.0f : (tap == 1u ? mx : my);
                const float3 value = CharacterRainSpots::Evaluate(model + offset, relative, vertexNormal, exposure,
                    weapon, 0u, mx, my, worldDx, worldDy);
                if (tap == 0u)
                {
                    drop = value;
                    if (drop.x <= 0.0f || NativeWetness.CharacterSpotNormalStrength <= 0.0f) break;
                }
                else if (tap == 1u) gradient.x = value.y - drop.y;
                else gradient.y = value.y - drop.y;
            }
            if (drop.x > 0.0f)
            {
                const float radius = NativeWetness.CharacterSpotRadius * (weapon ? CharacterRainSpots::WeaponRadiusScale : 1.0f);
                const float3 base = SafeNormal(lerp(m.normal, vertexNormal, CharacterRainSpots::CharacterNormalVertexBlend), m.normal);
                gradient *= radius * CharacterRainSpots::DropHeightScale * NativeWetness.CharacterSpotNormalStrength;
                const float3 normal = CharacterRainSpots::CalculateWorldNormalFromGradient(gradient, worldDx, worldDy, base);
                if (all(isfinite(normal)) && dot(normal, m.geometricNormal) > 0.0f) m.dropNormal = normal;
            }
        }
    }

    const float sheen = saturate(NativeWetness.CharacterRetainedWetness * NativeWetness.CharacterWetSheen);
    const float mask = max(drop.x, sheen) * (1.0f - m.snowCoverage);
    const float intensity = NativeWetness.CharacterCoatIntensity * (weapon ? CharacterRainSpots::WeaponCoatIntensityScale : 1.0f);
    m.dropWeight = CharacterRainSpots::GetCoatWeight(mask, intensity);
    m.dropRoughness = clamp(NativeWetness.CharacterSpotRoughness,
        CharacterRainSpots::MinimumWaterRoughness, CharacterRainSpots::MaximumWaterRoughness);
    if (mask > 0.0f)
    {
        const float absorption = CharacterRainSpots::SpotAbsorptionStrength * saturate(max(drop.z,
            drop.x * CharacterRainSpots::CoverageAbsorptionWeight + drop.y * CharacterRainSpots::HeightAbsorptionWeight));
        m.baseColor *= 1.0f - absorption * (1.0f - m.snowCoverage) *
            (m.kind == MaterialSkin ? CharacterRainSpots::SkinAbsorptionScale : 1.0f);
    }
}

void ApplyNativeWetSurface(inout MaterialSample m, NativeGeometrySurface s, PrimaryPayload hit,
    float3 p, float3 vertexNormal, float3 e1, float3 e2, float2 offset, float2 dx, float2 dy, bool primary)
{
    if (!NativeWetness.EnableWetnessEffects || m.snowCoverage >= 1.0f ||
        m.kind == MaterialWater || m.kind == MaterialEye || m.kind == MaterialEffect ||
        m.additiveEffect || m.sheetRefraction > 0.0f) return;
    const bool character = (s.flags & kGeometryCharacterRain) != 0u && NativeWetness.EnableCharacterRainSpots != 0u;
    if ((s.flags & kGeometryFurShell) != 0u && !character) return;
    const bool coat = character && max(NativeWetness.CharacterImpactIntensity, NativeWetness.CharacterRetainedWetness) > 0.0f;

    const bool exterior = SurfaceEnvironment.w > 0.5f;
    const bool weather = exterior && max(NativeWetness.Raining, max(NativeWetness.Wetness, NativeWetness.PuddleWetness)) > 0.0f;
    const float water = NativeWaterHeight(p.xy);
    const bool shore = water > WATER_HEIGHT_NO_TILE_SENTINEL && p.z < water + NativeWetness.ShoreRange;
    if (!weather && !shore && !coat && m.skinWetness <= 0.0f) return;
    // TREE_ANIM takes the simple wetness path even on PBR tree materials.
    if ((s.materialFeatures & 2097152u) != 0u)
    {
        const float wet = saturate(NativeWetness.Wetness * NativeWetness.MaxRainWetness) * (1.0f - m.snowCoverage);
        m.roughness = lerp(m.roughness, max(m.roughness * 0.85f, 0.04f), wet);
        m.baseColor *= 1.0f - 0.1f * wet;
        return;
    }
    const float3 relative = p - PositionAdjust.xyz;
    const float viewDepth = abs(mul(ViewProjection, float4(relative, 1.0f)).w);
    const float nearFactor = 1.0f - smoothstep(0.0f, 10240.0f, viewDepth);
    if (nearFactor <= 0.0f && !shore && !coat && m.skinWetness <= 0.0f) return;
    const float exposure = exterior && (weather || coat) ? NativeExposureAtHit(p, m) : 1.0f;
    if (exposure <= 0.0f && !shore && !coat && m.skinWetness <= 0.0f) return;
    const float uncovered = 1.0f - m.snowCoverage;

    const bool skinned = (s.flags & kGeometryPosedAttributes) != 0u;
    const bool hair = m.hair || m.kind == MaterialHair;
    const bool skin = m.kind == MaterialSkin;
    const bool puddles = !skinned && !skin && !hair && m.treeWeight <= 0.0f;
    const float overrideWet = character || skin ? 0.0f : (hair ? NativeWetness.HairWetness * NativeWetness.Wetness : -1.0f);
    const bool detail = primary && weather && viewDepth < NativeWetness.RaindropFxRange && NativeWetness.EnableRaindropFx;
    float3 worldDx, worldDy;
    float2 bx, by;
    NativeSurfaceGradients(p, e1, e2, hit.distance, primary, worldDx, worldDy, bx, by);
    if (coat)
        ApplyNativeCharacterRain(m, hit, relative, vertexNormal, exterior ? exposure : 0.0f,
            (s.flags & kGeometryHeldWeapon) != 0u, worldDx, worldDy, bx, by);
    const float2 parallax = WetnessEffects::GetParallaxSampleOffset(offset, dx, dy, m.surfaceHeight.y);
    const float edge = puddles ? NativeHeightWidth(m, s, dx, dy) : 0.01f;
    const float3 baseNormal = m.skinWetness > 0.0f ? m.film.normal : m.normal;
    WetnessEffects::SurfaceWetnessState film = WetnessEffects::GetSurfaceWetnessState(
        relative, p, p, baseNormal, vertexNormal, water - PositionAdjust.z, exposure, nearFactor,
        overrideWet, 0.0f, puddles, detail && !skinned, worldDx, worldDy, worldDx, worldDy, edge,
        false, parallax, m.surfaceHeight, detail && !skinned);
    const float response = uncovered * m.skinResponse;
    film.glossinessAlbedo *= response;
    film.glossinessSpecular = saturate(max(film.glossinessSpecular * response, m.skinWetness));
    film.roughness = WetnessEffects::GetSurfaceWetnessRoughness(film.glossinessSpecular);
    film.normal = SafeNormal(lerp(m.normal, film.normal, response), m.normal);
    if (dot(film.normal, m.geometricNormal) <= 0.0f) film.normal = m.normal;
    if (!all(isfinite(float2(film.glossinessAlbedo, film.roughness)))) return;
    if (!skin)
    {
        float porosity = m.pbrSurface ? 1.0f - sqrt(saturate(m.metallic)) : 1.0f - sqrt(saturate(m.environmentMask));
        if (m.pbrSurface && (s.materialFeatures & 2u) != 0u && m.kind == MaterialPBR) porosity = 0.0f;
        WetnessEffects::ApplySurfaceWetnessAlbedo(m.baseColor, film, porosity);
    }
    m.film = film;
}
#endif
