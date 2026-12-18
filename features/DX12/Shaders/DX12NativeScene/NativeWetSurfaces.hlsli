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

void ApplyNativeWetSurface(inout MaterialSample m, NativeGeometrySurface s, PrimaryPayload hit,
    float3 p, float3 vertexNormal, float3 e1, float3 e2, float2 offset, float2 dx, float2 dy, bool primary)
{
    if (!NativeWetness.EnableWetnessEffects || m.snowCoverage >= 1.0f ||
        m.kind == MaterialWater || m.kind == MaterialEye || m.kind == MaterialEffect ||
        m.additiveEffect || m.sheetRefraction > 0.0f || (s.flags & kGeometryFurShell) != 0u) return;

    const bool exterior = SurfaceEnvironment.w > 0.5f;
    const bool weather = exterior && max(NativeWetness.Raining, max(NativeWetness.Wetness, NativeWetness.PuddleWetness)) > 0.0f;
    const float water = NativeWaterHeight(p.xy);
    const bool shore = water > WATER_HEIGHT_NO_TILE_SENTINEL && p.z < water + NativeWetness.ShoreRange;
    if (!weather && !shore && m.skinWetness <= 0.0f) return;
    const float3 relative = p - PositionAdjust.xyz;
    const float viewDepth = abs(mul(ViewProjection, float4(relative, 1.0f)).w);
    const float nearFactor = 1.0f - smoothstep(0.0f, 10240.0f, viewDepth);
    if (nearFactor <= 0.0f && !shore && m.skinWetness <= 0.0f) return;
    const float exposure = weather ? NativeExposureAtHit(p, m) : 1.0f;
    if (exposure <= 0.0f && !shore && m.skinWetness <= 0.0f) return;
    const float uncovered = 1.0f - m.snowCoverage;

    if (m.treeWeight > 0.0f && m.kind == MaterialDistant)
    {
        const float wet = saturate(NativeWetness.Wetness * NativeWetness.MaxRainWetness) * exposure * uncovered;
        m.roughness = lerp(m.roughness, max(m.roughness * 0.85f, 0.04f), wet);
        m.baseColor *= 1.0f - 0.1f * wet;
        return;
    }

    const bool skinned = (s.flags & kGeometryPosedAttributes) != 0u;
    const bool hair = m.hair || m.kind == MaterialHair;
    const bool skin = m.kind == MaterialSkin;
    const bool puddles = !skinned && !skin && !hair && m.treeWeight <= 0.0f;
    const float overrideWet = hair ? NativeWetness.HairWetness * NativeWetness.Wetness : (skin ? 0.0f : -1.0f);
    const bool detail = primary && weather && viewDepth < NativeWetness.RaindropFxRange && NativeWetness.EnableRaindropFx;
    float3 worldDx, worldDy;
    float2 bx, by;
    NativeSurfaceGradients(p, e1, e2, hit.distance, primary, worldDx, worldDy, bx, by);
    const float2 parallax = WetnessEffects::GetParallaxSampleOffset(offset, dx, dy, m.surfaceHeight.y);
    const float edge = puddles ? NativeHeightWidth(m, s, dx, dy) : 0.01f;
    WetnessEffects::SurfaceWetnessState film = WetnessEffects::GetSurfaceWetnessState(
        relative, p, p, m.normal, vertexNormal, water - PositionAdjust.z, exposure, nearFactor,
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
