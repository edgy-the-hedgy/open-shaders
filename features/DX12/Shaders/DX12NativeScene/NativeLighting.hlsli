#ifndef NATIVE_RAYS_LIGHTING_HLSLI
#define NATIVE_RAYS_LIGHTING_HLSLI

static const float NativePi = 3.14159265f;
static const uint NativeLocalShadowBudget = 8u;

uint NativeSamples(uint signalIndex)
{
    const uint count = min((GuidePadding.y >> (4u * signalIndex)) & 15u, 8u);
    if (count != 0u && signalIndex == 1u && (GuidePadding.z & 32u) != 0u) return 1u;
    return count;
}
uint NativeSignalLayout(uint signal)
{
    return (GuidePadding.z >> (2u * signal)) & 3u;
}

bool NativeSignalActive(uint2 pixel, uint signal)
{
    const uint layout = NativeSignalLayout(signal);
    uint frame = GuidePadding.x;
    if ((layout & 2u) != 0u)
    {
        if (any((pixel & 1u) != uint2(frame & 1u, (frame >> 1u) & 1u))) return false;
        pixel >>= 1u;
        frame >>= 2u;
    }
    return (layout & 1u) == 0u || ((pixel.x + pixel.y + frame) & 1u) == 0u;
}

#define NativeRayBias (TransportTuning.x)
#define NativeSecondaryReach (max(RayTuning.x, 1.0f))

#ifdef NATIVE_LIGHTING_COMPUTE
// Disocclusion fallback uses unshadowed local lights and a secondary
// material footprint. No geometric queries are reachable in this stage.
float VisibilityToLight(float3 p, float3 geometric, float3 direction, float reach) { return 1.0f; }
#else
PrimaryPayload MergeDynamicVisibility(RayDesc ray, uint movingMask, bool shadow, PrimaryPayload hit, bool terminal = false)
{
    if ((SceneDomains & kPrimaryDynamicScene) != 0u && (!shadow || hit.distance < 0.0f))
    {
        if (hit.distance >= 0.0f)
            ray.TMax = min(ray.TMax, hit.distance);
        // The primitive field is unused until closest-hit or miss overwrites it.
        // On the terminal probe only, ask any-hit to pass through remaining sheets.
        PrimaryPayload moving = { kPrimaryMissSurface, terminal ? 1u : 0u, 0u, -1.0f };
        TraceRay(DynamicScene, shadow ? RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH : RAY_FLAG_NONE,
            movingMask, 0u, 0u, 0u, ray, moving);
        if (moving.distance >= 0.0f && (hit.distance < 0.0f || moving.distance < hit.distance))
        {
            if (moving.surface != kPrimaryUnavailableSurface)
                moving.surface |= kPrimaryDynamicSurfaceBit;
            hit = moving;
        }
    }
    return hit;
}

PrimaryPayload TraceNative(RayDesc ray, uint staticMask, uint movingMask, bool shadow, bool terminal = false)
{
    PrimaryPayload hit = { kPrimaryMissSurface, 0u, 0u, -1.0f };
    if ((SceneDomains & kPrimaryStaticScene) != 0u)
        TraceRay(Scene, RAY_FLAG_FORCE_OPAQUE | (shadow ? RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH : 0u),
            staticMask, 0u, 0u, 0u, ray, hit);
    return MergeDynamicVisibility(ray, movingMask, shadow, hit, terminal);
}

RayDesc SecondaryRay(float3 p, float3 geometric, float3 direction, float reach)
{
    RayDesc ray;
    ray.Origin = p + geometric * (dot(geometric, direction) >= 0.0f ? NativeRayBias : -NativeRayBias);
    ray.Direction = direction;
    ray.TMin = NativeRayBias;
    ray.TMax = max(reach - NativeRayBias, NativeRayBias);
    return ray;
}

float VisibilityToLight(float3 p, float3 geometric, float3 direction, float reach)
{
    if (reach <= NativeRayBias * 2.0f)
        return 1.0f;
    const PrimaryPayload hit = TraceNative(SecondaryRay(p, geometric, direction, reach), kStaticCasters, kDynamicCaster, true);
    return hit.distance < 0.0f ? 1.0f : 0.0f;
}
#endif

float3 Fresnel(float3 f0, float cosine)
{
    return BRDF::F_Schlick(f0, saturate(cosine));
}

float3 NativeMaterialFresnel(MaterialSample m, float cosine)
{
    const float3 f0 = lerp(m.specular * m.specularTint, m.baseColor, m.metallic);
    return any(f0 > 0.0f) ? Fresnel(f0, cosine) : 0.0f;
}

float NativeReflectionRoughness(MaterialSample m)
{
    return m.skinProfile ? lerp(m.roughness, m.skinSecondaryRoughness, m.skinSecondaryWeight) : m.roughness;
}

float3 NativeReflectionNormal(MaterialSample m)
{
    const float3 normal = m.film.roughness < 1.0f ? m.film.normal : m.normal;
    return SafeNormal(lerp(normal, m.dropNormal, m.dropWeight), normal);
}

// The environment lobe integrates roughness over the reflected hemisphere.
// A single Schlick sample at N.V makes rough snow mirror the sky at grazing angles.
float3 NativeIndirectSpecular(MaterialSample m, float3 view)
{
    const float nv = saturate(dot(m.normal, view));
    if (m.ior > 1.0f)
        return NativeMaterialFresnel(m, nv);
    const float rough = NativeReflectionRoughness(m);
    const float3 f0 = lerp(m.specular * m.specularTint, m.baseColor, m.metallic);
    const float2 ab = BRDF::EnvBRDF(rough, nv);
    float3 reflected = any(f0 > 0.0f) ? saturate(f0 * ab.x + ab.y) : 0.0f;
    if (m.skinProfile)
    {
        const float horizon = saturate(1.0f + dot(reflect(-view, m.normal), m.geometricNormal));
        const float occlusion = SpecularAOLagarde(nv, m.ao, rough);
        reflected *= (1.0f + f0 * (rcp(max(ab.x + ab.y, 1e-5f)) - 1.0f)) *
            (horizon * horizon * MultiBounceAO(f0, occlusion).y);
    }
    else
    {
        if (m.coat > 0.0f)
        {
            const float2 coatAB = BRDF::EnvBRDF(m.coatRoughness, saturate(dot(m.coatNormal, view)));
            const float coat = saturate((m.coatSpecular * coatAB.x + coatAB.y) * m.coat);
            reflected = lerp(reflected, 1.0f, coat);
        }
        reflected *= SpecularOcclusion(nv, rough * rough, m.ao) * (1.0f - m.fuzzSpecularLoss);
        if (m.thinSurface) reflected *= m.thinSpecular;
    }
    // The path throughput already uses (1 - reflected) for diffuse.
    float3 unused = 0.0f;
    const float3 wet = WetnessEffects::ApplySurfaceWetnessIndirectLobeWeights(unused, reflected, m.film, view);
    if (m.dropWeight > 0.0f)
        reflected += m.dropWeight * PBR::GetWetnessIndirectSpecularLobeWeight(m.dropNormal, view, m.dropRoughness);
    return saturate(reflected + wet);
}

// Skin::SkinDirectLightInput evaluated along the sampled light direction.
// Both distributions share the visibility of the blended roughness.
float3 NativeSkinBRDF(MaterialSample m, float3 view, float3 light, out float3 diffuseLobe)
{
    const float nv = max(saturate(dot(m.normal, view)), 1e-4f);
    const float cosine = dot(m.normal, light);
    const float nl = saturate(cosine);
    const float3 h = SafeNormal(view + light, m.normal);
    const float nh = saturate(dot(m.normal, h));
    const float vh = saturate(dot(view, h));
    const float rough = NativeReflectionRoughness(m);
    const float distribution = lerp(BRDF::D_GGX(m.roughness, nh),
        BRDF::D_GGX(m.skinSecondaryRoughness, nh), m.skinSecondaryWeight);
    const float visibility = BRDF::Vis_SmithJointApprox(rough, nv, nl);
    const float3 f = NativeMaterialFresnel(m, vh);
    diffuseLobe = m.baseColor * (1.0f - f) * BRDF::Diffuse_Burley(rough, nv, nl, vh) * nl;
    float3 specular = distribution * visibility * f * nl * BRDF::GGXEnergyCompensation(rough, nv, m.specular.xxx);
    if (m.fuzz > 0.0f && nl > 0.0f)
    {
        const float3 fuzzF = Fresnel(m.fuzzColor, vh);
        const float charlie = BRDF::D_Charlie(max(m.fuzzRoughness, 0.02f), nh);
        const float neubelt = BRDF::Vis_Neubelt(nv, nl);
        const float3 retained = 1.0f - saturate(fuzzF * m.fuzz);
        const float2 ab = BRDF::EnvBRDFApproxLazarov(m.fuzzRoughness, nv);
        const float3 compensation = 1.0f + m.fuzzColor * (rcp(max(ab.x + ab.y, 1e-5f)) - 1.0f);
        diffuseLobe *= retained;
        specular = specular * retained + charlie * neubelt * fuzzF * nl * compensation * m.fuzz;
    }
    diffuseLobe += min(1.0f, m.scatterColor * saturate(0.3f - cosine));
    return diffuseLobe + specular;
}

float NativeLongitudinal(float theta, float center, float width)
{
    return PBR::HairGaussian(max(width, 0.025f), theta - center);
}

// Strand-local reflective / transmission / internally reflected lobes.
// No screen-space light vectors or raster derivatives are required.
float3 NativeHairBRDF(MaterialSample m, float3 view, float3 light, out float3 diffuseLobe)
{
    const float3 t = SafeNormal(m.tangent - m.normal * dot(m.tangent, m.normal), m.tangent);
    const float3 h = SafeNormal(view + light, m.normal);
    const float sinV = clamp(dot(t, view), -0.999f, 0.999f);
    const float sinL = clamp(dot(t, light), -0.999f, 0.999f);
    const float theta = (asin(sinV) + asin(sinL)) * 0.5f;
    const float3 lv = SafeNormal(light - t * sinL, m.normal);
    const float3 vv = SafeNormal(view - t * sinV, m.normal);
    const float azimuth = dot(lv, vv);
    const float fiberCos = sqrt(saturate(1.0f - sinL * sinL));
    const float width = clamp(rsqrt(max(m.hairGloss, 1.0f)), 0.04f, 1.0f);
    float3 scattering;
    if (m.hairMode < 0.5f)
    {
        const float3 t1 = SafeNormal(t + m.normal * m.hairShift, t);
        const float3 t2 = SafeNormal(t + m.normal * m.hairShift2, t);
        const float r = pow(saturate(1.0f - pow(dot(t1, h), 2.0f)), m.hairGloss * 0.5f);
        const float r2 = pow(saturate(1.0f - pow(dot(t2, h), 2.0f)), m.hairGloss * 0.25f);
        const float3 scatterColor = sqrt(max(m.baseColor, 0.0f));
        const float cosine = dot(m.normal, light);
        const float nl = saturate(cosine);
        const float vn = saturate(dot(m.geometricNormal, view));
        const float3 f = Fresnel(m.specular.xxx, saturate(dot(h, light)));
        const float3 reflected = 0.25f * f * (r + r2 * scatterColor) * nl * float(vn > 0.0f);
        const float back = pow(saturate(dot(-view, light)), 9.0f) * pow(1.0f - vn * vn, 12.0f);
        const float3 transmitted = (back + pow(1.0f - vn, 20.0f) * scatterColor) * m.hairTransmission;
        diffuseLobe = m.baseColor * saturate(scatterColor + nl) * saturate(cosine + 0.5f) * (m.hairDiffuse / 1.5f);
        return diffuseLobe + (reflected + transmitted) * m.hairSpecular;
    }
    else
    {
        const float f = Fresnel(float3(0.0465f, 0.0465f, 0.0465f), saturate(dot(view, h))).x;
        const float r = NativeLongitudinal(theta, -0.08f + m.hairShift * 0.2f, width) * (0.25f + 0.75f * saturate(azimuth));
        const float tt = NativeLongitudinal(theta, 0.04f, width * 0.65f) * (0.25f + 0.75f * saturate(-azimuth));
        const float trt = NativeLongitudinal(theta, 0.12f + m.hairShift2 * 0.2f, width * 1.5f) * (0.5f + 0.5f * saturate(azimuth));
        const float3 absorption = exp(-m.hairAbsorption * 2.0f);
        scattering = (f * r + (1.0f - f) * (1.0f - f) * tt * absorption * m.hairTransmission +
            f * (1.0f - f) * (1.0f - f) * trt * absorption * absorption) / NativePi;
    }
    diffuseLobe = max(0.0f, m.baseColor * m.hairDiffuse * (1.0f - m.transmission) * 0.25f / NativePi * fiberCos);
    return max(0.0f, scattering * m.hairSpecular * fiberCos) + diffuseLobe;
}

float NativeGlintDistribution(MaterialSample m, float3 halfVector, float ggx, float peak)
{
    const float3 h = float3(dot(halfVector, m.tangent), dot(halfVector, m.glintBitangent), dot(halfVector, m.normal));
    const float4 p = m.glintProfile;
    const float ndf = Glints::SampleGlints2023NDF(m.glintNoise, p.y, p.z, p.w, m.glintCache, h, ggx, peak).x;
    return isfinite(ndf) && ndf >= 0.0f ? lerp(ggx, ndf, m.glintWeight) : ggx;
}

float3 NativeDiffuseAlbedo(MaterialSample m)
{
    float3 albedo = m.baseColor * (1.0f - m.metallic) * (1.0f - m.transmission);
    if (m.thinSurface)
        albedo = lerp(albedo, m.scatterColor, m.subsurfaceShare);
    else
        albedo += m.scatterColor * (m.subsurfaceShare / NativePi);
    if (m.coloredCoat) albedo += m.coatColor * m.coat;
    const float3 ao = MultiBounceAO(m.baseColor, m.ao);
    albedo = albedo * m.hairIndirect.x * (m.skinProfile ? ao.yyy : ao) + m.baseColor * (m.treeWeight * MaterialLighting.z);
    return lerp(albedo, m.fuzzColor * m.ao, m.fuzzAlbedo);
}

float3 NativeMaterialScattering(MaterialSample m, float3 view, float3 light, float3 f)
{
    const float cosine = dot(m.normal, light);
    const float forward = saturate(-dot(view, light));
    float3 scatter = 0.0f;
    if (m.subsurfaceShare > 0.0f)
    {
        if (m.thinSurface)
        {
            // PBRMath splits the incident energy into reflection, front
            // scattering and light exiting the back of the sheet.
            const float3 base = m.baseColor * (1.0f - m.metallic);
            float reflectionWeight;
            float3 front, back;
            PBR::GetThinSurfaceSubsurfaceAlbedos(base, m.scatterColor, 1.0f - m.subsurfaceShare,
                m.subsurfaceBalance, reflectionWeight, front, back);
            back = saturate(back + base * (1.0f - reflectionWeight));
            const float visibility = PBR::GetThinSurfaceBackTransmissionVisibility(m.geometricNormal, light);
            scatter = front * saturate(cosine) + back * (visibility * saturate(-cosine));
        }
        else
        {
            const float back = saturate(saturate(cosine) * (1.0f - m.subsurfaceShare) + m.subsurfaceShare) * 0.5f;
            scatter = m.scatterColor * lerp(back, 1.0f, exp2((forward - 1.0f) * 12.234f)) * m.subsurfaceShare;
        }
    }
    if (m.treeWeight > 0.0f && MaterialLighting.y > 0.0f)
    {
        const float d = 1.0f + forward * forward * (0.36f - 1.0f);
        const float wrapped = saturate(0.5f - cosine) / 2.25f;
        const float lobe = saturate(-cosine) + wrapped * 0.36f / (d * d);
        scatter += m.baseColor * (lobe * m.treeWeight);
    }
    return scatter * (1.0f - f) / NativePi;
}

float3 EvaluateDryBRDF(MaterialSample m, float3 view, float3 light, out float3 diffuseLobe)
{
    if (m.skinProfile)
        return NativeSkinBRDF(m, view, light, diffuseLobe);
    if (m.hair && m.hairGloss > 0.0f && dot(m.tangent, m.tangent) > 0.5f)
        return NativeHairBRDF(m, view, light, diffuseLobe);
    const float3 specNormal = m.thinSurface ? PBR::GetThinSurfaceNormal(m.normal, view) : m.normal;
    const float nv = clamp(abs(dot(specNormal, view)), EPSILON_DOT_CLAMP, 1.0f);
    const float nl = saturate(dot(m.normal, light));
    const float specNL = saturate(dot(specNormal, light));
    const float3 halfVector = SafeNormal(view + light, specNormal);
    const float nh = saturate(dot(specNormal, halfVector));
    const float vh = saturate(dot(view, halfVector));
    const float rough = clamp(m.roughness, PBR::Constants::MinRoughness, 1.0f);
    float distribution = BRDF::D_GGX(rough, nh);
    [branch] if (m.glintWeight > 0.0f && specNL > 0.0f)
        distribution = NativeGlintDistribution(m, halfVector, distribution, BRDF::D_GGX(rough, 1.0f));

    const float3 f0 = lerp(m.specular * m.specularTint, m.baseColor, m.metallic);
    const float3 f = NativeMaterialFresnel(m, vh);
    const float visibility = m.thinSurface ? BRDF::Vis_SmithJoint(rough, nv, max(specNL, EPSILON_DOT_CLAMP)) :
        BRDF::Vis_SmithJointApprox(rough, nv, specNL);
    float3 specular = distribution * visibility * f * specNL;
    float3 reflected = f;
    if (m.pbrSurface)
    {
        reflected = any(f0 > 0.0f) ? saturate(PBR::SpecularDirectionalAlbedo(f0, rough, nv)) : 0.0f;
        if (m.thinSurface)
        {
            reflected *= m.thinSpecular;
            specular *= m.thinSpecular;
        }
        else
            specular *= BRDF::GGXEnergyCompensation(rough, nv, f0);
    }
    const float reflectedShare = m.thinSurface ? 1.0f - m.subsurfaceShare : 1.0f;
    diffuseLobe = (1.0f - reflected) * (1.0f - m.metallic) * (1.0f - m.transmission) *
        reflectedShare * m.baseColor * BRDF::Diffuse_Lambert() * nl;
    diffuseLobe += NativeMaterialScattering(m, view, light, reflected);

    [branch] if (m.coat > 0.0f)
    {
        const float coatNv = clamp(abs(dot(m.coatNormal, view)), EPSILON_DOT_CLAMP, 1.0f);
        const float coatNl = saturate(dot(m.coatNormal, light));
        const float coatNh = saturate(dot(m.coatNormal, halfVector));
        float3 coatF;
        const float3 coat = PBR::SpecularMicrofacet(m.coatRoughness, m.coatSpecular.xxx,
            max(coatNl, EPSILON_DOT_CLAMP), coatNv, coatNh, vh, coatF);
        const float3 retained = 1.0f - coatF * m.coat;
        diffuseLobe *= retained;
        specular = specular * retained + coat * (coatNl * m.coat);
        if (m.coloredCoat)
            diffuseLobe += m.coatColor * (m.coat * coatNl * BRDF::Diffuse_Lambert());
    }

    specular *= 1.0f - m.fuzzSpecularLoss;
    [branch] if (m.fuzzAlbedo > 0.0f)
    {
        const PBR::FuzzLTC ltc = PBR::CreateFuzzLTC(view, PBR::GetThinSurfaceNormal(m.normal, view), nv, m.fuzzRoughness);
        float3 sheen = PBR::FuzzLobe(light, ltc);
        if (m.thinSurface && m.subsurfaceShare > 0.0f)
            sheen += m.scatterColor * (m.subsurfaceShare * m.subsurfaceBalance *
                PBR::GetThinSurfaceBackTransmissionVisibility(m.geometricNormal, light) * PBR::FuzzLobe(reflect(light, ltc.N), ltc));
        diffuseLobe *= 1.0f - m.fuzzAlbedo;
        specular += sheen * m.fuzzColor * m.fuzzAlbedo;
    }
    const float microShadow = m.pbrSurface ?
        lerp(1.0f, ApproximateDirectOcculusion(saturate(m.ao), nl), MaterialLighting.x) : 1.0f;
    diffuseLobe *= microShadow;
    return diffuseLobe + specular * microShadow;
}

float3 EvaluateBRDF(MaterialSample m, float3 view, float3 light, out float3 diffuseLobe)
{
    // Effect.hlsl uses half the incident local light, independent of the
    // orientation of the plane used to draw the volume.
    if (m.kind == MaterialEffect)
    {
        diffuseLobe = 0.5f;
        return diffuseLobe;
    }
    const float3 dry = EvaluateDryBRDF(m, view, light, diffuseLobe);
    if ((m.film.roughness >= 1.0f && m.dropWeight <= 0.0f) || dot(view + light, view + light) < 1e-8f)
        return dry;
    float3 specular = max(dry - diffuseLobe, 0.0f);
    float3 wet = 0.0f;
    WetnessEffects::ApplySurfaceWetnessDirectLighting(m.film, view, light, 1.0f.xxx, 1.0f,
        diffuseLobe, specular, wet);
    // The local bead highlight is independent of the substrate's specular mask.
    if (m.dropWeight > 0.0f)
        wet += m.dropWeight * PBR::GetWetnessDirectLightSpecularInput(m.dropNormal, view, light, 1.0f.xxx, m.dropRoughness);
    return diffuseLobe + specular + wet;
}

float3 EnvironmentIrradiance(float3 direction)
{
    const float3 value = Ambient.rgb + AmbientX.rgb * direction.x +
        AmbientY.rgb * direction.y + AmbientZ.rgb * direction.z;
    return all(isfinite(value)) ? max(value, 0.0f) : 0.0f;
}

// Match Sky.hlsl's mesh TEXCOORD0 and vertex opacity. Each bin contains
// offsets to oriented triangle edge planes and packed half-precision UVs.
// The determinant cancels when normalizing the three ray/plane weights.
bool NativeDomeUV(uint projector, float3 direction, bool horizonFade, out float3 mapped)
{
    mapped = 0.0f;
    if (projector == 0u) return false;
    const float3 d = float3(dot(asfloat(LightGrid.Load3(projector)), direction),
        dot(asfloat(LightGrid.Load3(projector + 12u)), direction),
        dot(asfloat(LightGrid.Load3(projector + 24u)), direction));
    const uint mesh = LightGrid.Load(projector + 36u);
    const float3 magnitude = abs(d);
    const uint axis = magnitude.x >= max(magnitude.y, magnitude.z) ? 0u : (magnitude.y >= magnitude.z ? 1u : 2u);
    if (magnitude[axis] < 1e-8f) return false;
    const uint face = axis * 2u + (d[axis] < 0.0f ? 1u : 0u);
    const float2 square = 0.5f + 0.5f * float2(d[(axis + 1u) % 3u], d[(axis + 2u) % 3u]) / magnitude[axis];
    const uint2 tile = min(uint2(saturate(square) * 16.0f), 15u);
    const uint2 span = LightGrid.Load2(mesh + (face * 256u + tile.y * 16u + tile.x) * 8u);
    [loop] for (uint i = 0u; i < min(span.y, 32u); ++i)
    {
        const uint address = mesh + LightGrid.Load(mesh + span.x + 4u * i);
        const uint4 a = LightGrid.Load4(address);
        const uint4 b = LightGrid.Load4(address + 16u);
        const uint4 c = LightGrid.Load4(address + 32u);
        float3 w = float3(dot(asfloat(a.xyz), d), dot(asfloat(b.xyz), d), dot(asfloat(c.xyz), d));
        if (any(w < -1e-6f)) continue;
        w = max(w, 0.0f);
        const float total = w.x + w.y + w.z;
        if (total < 1e-8f) continue;
        w /= total;
        mapped.xy = UnpackUV(a.w) * w.x + UnpackUV(b.w) * w.y + UnpackUV(c.w) * w.z;
        if (horizonFade)
        {
            // Sky.hlsl HORIZFADE clamps eye-relative height at each vertex
            // before interpolation. Reconstruct the corners in dome space
            // so changing the star rotation requires no mesh rebuild.
            const float3 up = asfloat(uint3(LightGrid.Load(projector + 8u), LightGrid.Load(projector + 20u),
                LightGrid.Load(projector + 32u)));
            const float scale = asfloat(LightGrid.Load(projector + 40u)) * asfloat(LightGrid.Load(address + 52u));
            const float3 height = float3(dot(cross(asfloat(b.xyz), asfloat(c.xyz)), up),
                dot(cross(asfloat(c.xyz), asfloat(a.xyz)), up), dot(cross(asfloat(a.xyz), asfloat(b.xyz)), up));
            mapped.z = dot(w, saturate(height * (scale / 17.0f)));
        }
        else
        {
            const uint packedAlpha = LightGrid.Load(address + 48u);
            mapped.z = dot(w, float3(packedAlpha & 255u, (packedAlpha >> 8u) & 255u, (packedAlpha >> 16u) & 255u)) / 255.0f;
        }
        return true;
    }
    return false;
}

bool SkyMap(uint index, float2 uv, bool repeatMap, out float4 texel)
{
    NativeGeometrySurface s = (NativeGeometrySurface)0;
    s.materialIndex = index;
    s.clampMode = repeatMap ? 3u : 0u;
    return SampleSourceDiffuse(s, uv, texel);
}

// The DDS alpha convention and the NiAlphaProperty operator are independent.
// Convert to straight linear RGB before blending two different weather maps.
float4 NativeSkyTexel(float4 texel, uint mode, uint state)
{
    if (mode == 2u || (mode == 0u && (state & 255u) == 0x71u))
        texel.rgb = texel.a > 0.0f ? texel.rgb / texel.a : 0.0f;
    if (mode == 3u) texel.a = 1.0f;
    return texel;
}

float3 BlendNativeSkyLayer(float3 sky, float4 texel, float4 tint, uint state, float coverage)
{
    const float alpha = saturate(texel.a * tint.a);
    if (coverage <= 0.0f || alpha <= 0.0f ||
        !NativeAlphaPass(alpha, float((state >> 8u) & 255u) / 255.0f, (state >> 16u) & 7u))
        return sky;
    uint blend = state & 255u;
    // Sky passes without explicit blending still need texture coverage.
    if (blend == 0u || blend == 0x11u) blend = 0x77u;
    float3 src = texel.rgb * tint.rgb;
    if (blend == 0x71u) src *= alpha; // ONE, INV_SRC_ALPHA
    else if (((blend - 1u) & 15u) == 0u) src *= tint.a; // emissive ONE
    return lerp(sky, NativeBlend(src, sky, alpha, blend), saturate(coverage));
}

// The same two extinction profiles as Effects11/SkyScattering. Remove the
// zenith optical depth because Skyrim has already exposed the source colors.
float3 NativeCelestialTransmittance(float elevation)
{
    const float2 heights = float2(8000.0f, 1200.0f);
    const float2 slope = sqrt(3185500.0f / heights);
    const float2 y = slope * saturate(elevation);
    const float2 depth = max(0.0f, 2.0f * slope * heights *
        (rcp(y + sqrt(y * y + 4.0f / NativePi)) - rcp(slope + sqrt(slope * slope + 4.0f / NativePi))));
    const float3 rayleigh = float3(6.6049e-6f, 12.345e-6f, 29.413e-6f) * depth.x;
    const float mie = 4.44e-5f * depth.y * SkyLayers.y * SkyTuning.y;
    return exp(-SkyTuning.x * (rayleigh + mie));
}

// Normalized Henyey-Greenstein phase. Optical depth controls the amount of
// scattered light while authored time-of-day colors retain hue and exposure.
float NativeSkyPhase(float cosine, float g)
{
    const float denom = max(1.0f + g * g - 2.0f * g * cosine, 0.001f);
    return (1.0f - g * g) * rsqrt(denom) / (4.0f * NativePi * denom);
}

float3 SkyRadiance(float3 direction)
{
    // Interior misses must not expose an exterior sky. DALC still supplies local ambient.
    if (Ambient.w < 0.5f)
        return EnvironmentIrradiance(direction);
    const float altitude = saturate(direction.z);
    const float3 horizon = EnvironmentIrradiance(SafeNormal(float3(direction.xy, 0), float3(1, 0, 0)));
    const float3 zenith = EnvironmentIrradiance(float3(0, 0, 1));
    float3 sky = lerp(horizon, zenith, sqrt(altitude));
    if (SkyUpper.w > 0.0f && all(isfinite(SkyUpper.rgb)) && all(isfinite(SkyHorizon.rgb)) && all(isfinite(SkyLower.rgb)))
        sky = direction.z >= 0.0f ? lerp(SkyHorizon.rgb, SkyUpper.rgb, sqrt(altitude)) :
            lerp(SkyHorizon.rgb, SkyLower.rgb, saturate(-direction.z));
    else if (direction.z < 0.0f)
        return EnvironmentIrradiance(direction);
    const float3 discSun = DiscDirections[0].w > 0.0f ? DiscDirections[0].xyz : SunDirection.xyz;
    const float3 solarAxis = SafeNormal(discSun, float3(0, 0, 1));
    const float solarAngle = clamp(dot(direction, solarAxis), -1.0f, 1.0f);
    const float sunCosine = saturate(solarAngle);
    const float3 transmission = NativeCelestialTransmittance(altitude);
    // Far terrain converges to the weather's fog color. Carry that boundary
    // onto the dome through the same optical column, without fogging it twice.
    if (FogFarColor.w > 0.0f && SubmergedColor.w <= 0.0f)
    {
        const float3 horizonTransmission = direction.z >= 0.0f ? transmission : NativeCelestialTransmittance(-direction.z);
        const float haze = 1.0f - dot(horizonTransmission, float3(0.2126f, 0.7152f, 0.0722f));
        sky = lerp(sky, FogFarColor.rgb, saturate(haze * FogParameters.w));
    }
    const float3 sunTint = max(0.0f, SkySunColor.rgb) * smoothstep(-0.15f, 0.04f, solarAxis.z);
    const float3 sunGlow = sunTint * max(SunGlare.rgb, 0.0f) * NativeSkyPhase(solarAngle, 0.76f);
    float3 moonGlow = 0.0f;
    [unroll] for (uint moon = 1u; moon <= 2u; ++moon)
    {
        if (DiscDirections[moon].w <= 0.0f) continue;
        const float cosine = clamp(dot(direction, DiscDirections[moon].xyz), -1.0f, 1.0f);
        const float3 tint = max(DiscColors[moon].rgb, 0.0f) * saturate(DiscColors[moon].a);
        moonGlow += tint * NativeSkyPhase(cosine, 0.9f);
    }
    moonGlow *= max(0.0f, MoonGlare.rgb) * saturate(SkyLayers.x);
    const float3 halo = transmission * SkyTuning.w * (0.16f * sunGlow + 0.025f * moonGlow);
    sky += halo;
    if (SkyLayers.x > 0.0f && altitude > 0.0f)
    {
        float4 stars;
        const float3 starDir = SafeNormal(float3(dot(StarBasis[0].xyz, direction), dot(StarBasis[1].xyz, direction),
            dot(StarBasis[2].xyz, direction)), direction);
        const float3 starTint = float3(StarBasis[0].w, StarBasis[1].w, StarBasis[2].w);
        float2 starUV = float2(atan2(starDir.y, starDir.x) / (2.0f * NativePi) + 0.5f,
            acos(clamp(starDir.z, -1.0f, 1.0f)) / NativePi);
        float3 starProjection;
        float fade = smoothstep(0.0f, 0.12f, altitude);
        if (NativeDomeUV(LightGrid.Load(60u), direction, true, starProjection))
        {
            starUV = starProjection.xy;
            fade = starProjection.z;
        }
        if (SkyMap(CelestialMaps.w, starUV, true, stars))
            sky += transmission * starTint * stars.rgb * stars.a * SkyLayers.x * fade;
    }
    // Only a missing sun asset needs an analytic disc. A ray outside the
    // authored quad must never switch to a second sun at its edge.
    if (DiscDirections[0].w > 0.0f && !NativeTextureReady(CelestialMaps.x))
        sky += transmission * sunTint * pow(sunCosine, 16384.0f);
    [loop] for (uint i = 0u; i < 3u; ++i)
    {
        const float4 axis = DiscDirections[i];
        const float depth = dot(axis.xyz, direction);
        if (axis.w <= 0.0f || depth <= 0.0f) continue;
        const float3 right = SafeNormal(cross(axis.xyz, float3(0, 0, 1)), float3(1, 0, 0));
        const float3 up = cross(right, axis.xyz);
        const float2 uv = 0.5f + float2(dot(direction, right), -dot(direction, up)) * (0.5f / (depth * axis.w));
        // The bounding sphere encloses a square. Reject its corners before
        // sampling, including for textures which have no authored alpha.
        const float radius = length(2.0f * uv - 1.0f);
        if (radius >= 1.0f) continue;
        float4 disc;
        if (!SkyMap(CelestialMaps[i], uv, false, disc)) continue;
        const uint state = DiscModes[i];
        const uint mode = (state >> 20u) & 7u;
        disc = NativeSkyTexel(disc, mode, state);
        const float pixelRadius = abs(InverseProjection[1][1]) * 2.0f / (max(float(Size.y), 1.0f) * axis.w);
        float edge = saturate((1.0f - radius) / max(pixelRadius, 1e-5f));
        // Legacy DDS files often have no alpha declaration. An opaque corner
        // identifies black-backed maps without suppressing a dark moon phase
        // inside an authored cutout. The threshold is one encoded 8-bit step.
        if (mode == 3u || (mode == 0u && disc.a >= 1.0f &&
            DiffuseTextures[NonUniformResourceIndex(CelestialMaps[i])].Load(int3(0, 0, 0)).a >= 1.0f))
            edge *= saturate(max(disc.r, max(disc.g, disc.b)) * (255.0f * 12.92f));
        disc.rgb *= transmission;
        sky = BlendNativeSkyLayer(sky, disc, DiscColors[i], state, edge);
    }
    // The projected cloud dome is shared by camera and reflected sky rays.
    if (altitude > 0.0f && SkyLayers.w > 0.0f)
    {
        const float2 dome = 0.5f + 0.5f * direction.xy / (1.0f + altitude);
        const float3 fallback = float3(dome, smoothstep(0.0f, 0.04f, altitude));
        float3 projected = fallback;
        uint lastProjector = 0u;
        const float3 relight = SkyTuning.z * (0.4f * sunGlow + 0.03f * moonGlow) * transmission;
        [loop] for (uint i = 0u; i < min(32u, uint(SkyLayers.w)); ++i)
        {
            const NativeCloudLayer layer = CloudLayers[i];
            if (lastProjector != layer.textures.w)
            {
                lastProjector = layer.textures.w;
                if (!NativeDomeUV(lastProjector, direction, false, projected)) projected = fallback;
            }
            const float2 uv = projected.xy + layer.uv.xy;
            float4 cloud, prior;
            const bool resident = SkyMap(layer.textures.x, uv, true, cloud);
            const uint modes = uint(layer.uv.w);
            cloud = NativeSkyTexel(cloud, modes & 7u, uint(layer.uv.z));
            const float blend = saturate(asfloat(layer.textures.z));
            if ((!resident || blend < 1.0f) && SkyMap(layer.textures.y, uv, true, prior))
            {
                prior = NativeSkyTexel(prior, (modes >> 3u) & 7u, uint(layer.uv.z));
                cloud = resident ? lerp(prior, cloud, blend) : prior;
            }
            else if (!resident) continue;
            const float opacity = saturate(layer.color.a * projected.z);
            const float alpha = saturate(opacity * cloud.a);
            const float luminance = saturate(dot(cloud.rgb, float3(0.2126f, 0.7152f, 0.0722f)));
            const float visibility = luminance * exp(-alpha * max(SkyLayers.y, 1.0f) * 2.0f);
            cloud.rgb = cloud.rgb * layer.color.rgb + relight * visibility;
            sky = BlendNativeSkyLayer(sky, cloud, float4(1, 1, 1, opacity), uint(layer.uv.z), 1.0f);
        }
    }
    return max(sky, 0.0f);
}

float NativeReliefVisibility(MaterialSample m, float3 light)
{
    if (m.reliefIndex == 0xffffffffu || m.reliefScale <= 0.0f || m.reliefHeight >= 0.999f)
        return 1.0f;
    const float facing = dot(light, m.geometricNormal);
    if (facing <= 0.0f)
        return 1.0f;
    const float2 travel = float2(dot(light, m.reliefTangent), dot(light, m.reliefBitangent)) *
        (0.1f * m.reliefScale / max(0.3f + facing * 0.7f, 0.01f));
    NativeGeometrySurface s = (NativeGeometrySurface)0;
    s.heightIndex = m.reliefIndex;
    s.clampMode = m.reliefClamp;
    float visibility = 1.0f;
    [loop] for (uint i = 1u; i <= 4u; ++i)
    {
        const float h = lerp(m.reliefHeight, 1.0f, float(i) * 0.25f);
        const float sampled = NativeMeshHeight(s, m.reliefUv + travel * (h - m.reliefHeight), m.reliefMip, m.reliefAlpha != 0u);
        if (isfinite(sampled))
            visibility = min(visibility, 1.0f - smoothstep(0.03f, 0.12f, sampled - h));
    }
    return visibility;
}

// Integrate a finite emitter over its projected disc. Stable world-space
// samples avoid turning unfiltered secondary visibility into temporal noise.
float NativeEmitterVisibility(float3 p, float3 geometric, float4 ray, float radius, uint samples)
{
    if (samples <= 1u || radius <= NativeRayBias)
        return VisibilityToLight(p, geometric, ray.xyz, ray.w);
    const float3 axis = abs(ray.z) < 0.95f ? float3(0, 0, 1) : float3(0, 1, 0);
    const float3 tangent = normalize(cross(axis, ray.xyz));
    const float3 bitangent = cross(ray.xyz, tangent);
    const float extent = min(radius, 0.5f * ray.w);
    float visibility = 0.0f;
    [loop] for (uint i = 0u; i < samples; ++i)
    {
        const float radial = extent * sqrt((float(i) + 0.5f) / float(samples));
        const float angle = float(i) * 2.39996323f;
        const float3 delta = ray.xyz * ray.w + radial * (cos(angle) * tangent + sin(angle) * bitangent);
        const float distance = length(delta);
        visibility += VisibilityToLight(p, geometric, delta / distance, distance);
    }
    return visibility / float(samples);
}

float3 DirectLightingLobes(MaterialSample m, float3 p, float3 view, bool shadows, out float3 diffuseResult, uint activeLobes)
{
    diffuseResult = 0.0f;
    float3 result = 0.0f;
    if (any(SunColor.rgb > 0.0f))
    {
        const float3 l = SafeNormal(SunDirection.xyz, float3(0, 0, 1));
        float3 diffuse;
        const float3 total = EvaluateBRDF(m, view, l, diffuse);
        const float3 brdf = ((activeLobes & 1u) != 0u ? diffuse : 0.0f) + ((activeLobes & 2u) != 0u ? total - diffuse : 0.0f);
        if (any(brdf > 0.0f))
        {
            const float3 scale = SunColor.rgb * (shadows && TransportTuning.w >= 0.5f ? NativeReliefVisibility(m, l) * VisibilityToLight(p, m.geometricNormal, l, NativeSecondaryReach * 8.0f) : 1.0f);
            result += brdf * scale;
            if ((activeLobes & 1u) != 0u) diffuseResult += diffuse * scale;
        }
    }
    if (LightGrid.Load(12u) == 0u)
        return result;
    const float3 origin = asfloat(LightGrid.Load3(0u));
    const float3 inverseExtent = asfloat(LightGrid.Load3(16u));
    const uint3 dims = LightGrid.Load3(32u);
    const float3 cellFloat = floor((p - origin) * inverseExtent);
    if (any(cellFloat < 0.0f) || any(cellFloat >= float3(dims)))
        return result;
    const uint3 cell = uint3(cellFloat);
    const uint stride = LightGrid.Load(44u);
    const uint offset = LightGrid.Load(28u) + 4u * stride * (cell.x + dims.x * (cell.y + dims.y * cell.z));
    const uint count = min(LightGrid.Load(offset), stride - 1u);
    const float3 shadowPolicy = asfloat(LightGrid.Load3(48u));
    float strongest = 0.0f;
    const uint shadowBudget = shadows ? NativeSamples(0u) : 0u;
    float4 shadowRays[NativeLocalShadowBudget];
    float3 shadowContributions[NativeLocalShadowBudget], shadowDiffuse[NativeLocalShadowBudget];
    float shadowScores[NativeLocalShadowBudget], shadowRadius[NativeLocalShadowBudget];
    // Only the admitted prefix is live. Avoid clearing all eight candidates
    // for every receiver, particularly on secondary paths without shadows.
    uint selected = 0u;
    [loop] for (uint i = 0; i < count; ++i)
    {
        const uint rankedLight = LightGrid.Load(offset + 4u * (i + 1u));
        const uint light = rankedLight & 4095u;
        const uint address = 64u + light * 64u;
        const float4 pos = asfloat(LightGrid.Load4(address));
        const float4 color = asfloat(LightGrid.Load4(address + 16u));
        const float4 cone = asfloat(LightGrid.Load4(address + 32u));
        const float4 attenuation = asfloat(LightGrid.Load4(address + 48u));
        const float3 delta = pos.xyz - p;
        const float d2 = dot(delta, delta);
        if (d2 <= 1e-6f || d2 >= pos.w * pos.w)
            continue;
        const float distance = sqrt(d2);
        const float3 l = delta / distance;
        float falloff = pow(saturate(1.0f - d2 / (pos.w * pos.w)), attenuation.w);
        if (attenuation.z > 0.0f)
        {
            const float edge = saturate((pos.w - distance) * attenuation.x);
            falloff = attenuation.z * edge * edge * (3.0f - 2.0f * edge) / max(d2 + attenuation.y, 1e-6f);
        }
        if (cone.w > 0.0f)
        {
            const float cosine = saturate(dot(cone.xyz, -l));
            const float c2 = cosine * cosine;
            falloff *= cosine > 0.0f ? saturate(1.0f - (1.0f - c2) * cone.w / max(c2, 1e-6f)) : 0.0f;
        }
        if (falloff <= 0.0f) continue;
        float3 diffuse;
        const float3 total = EvaluateBRDF(m, view, l, diffuse);
        const float3 brdf = ((activeLobes & 1u) != 0u ? diffuse : 0.0f) + ((activeLobes & 2u) != 0u ? total - diffuse : 0.0f);
        if (!any(brdf > 0.0f))
            continue;
        const float3 contribution = brdf * color.rgb * color.w * falloff;
        result += contribution;
        const float3 diffuseContribution = (activeLobes & 1u) != 0u ? diffuse * color.rgb * color.w * falloff : 0.0f;
        diffuseResult += diffuseContribution;
        if (shadowBudget > 0u)
        {
            // Rank the complete BRDF so checkerboarding either lobe cannot
            // rotate the shadow budget between two identical surface samples.
            const float priority = float((rankedLight >> 12u) & 3u) * 0.5f;
            const float score = dot(total * color.rgb, float3(0.2126f, 0.7152f, 0.0722f)) *
                color.w * falloff * (1.0f + priority * shadowPolicy.y);
            if (!(score > 0.0f)) continue;
            strongest = max(strongest, score);
            uint target = selected;
            if (selected < shadowBudget)
                ++selected;
            else
            {
                target = 0u;
                [loop] for (uint slot = 1u; slot < selected; ++slot)
                    if (shadowScores[slot] < shadowScores[target])
                        target = slot;
                if (score <= shadowScores[target]) continue;
            }
            shadowScores[target] = score;
            shadowRadius[target] = asfloat(rankedLight & 0xffff0000u) * shadowPolicy.z;
            shadowRays[target] = float4(l, distance);
            shadowContributions[target] = contribution;
            shadowDiffuse[target] = diffuseContribution;
        }
    }
    // Preserve all light contributions, but spend traversal on the strongest local lobes.
    if (selected != 0u)
    {
        // Reserve one ray per admitted light. Spend spare rays on the
        // strongest angular emitter, never exceeding the user's budget.
        uint used = 0u, areaSlot = NativeLocalShadowBudget;
        float largest = 0.0f;
        [loop] for (uint slot = 0u; slot < selected; ++slot)
        {
            if (shadowScores[slot] < strongest * shadowPolicy.x) continue;
            ++used;
            if (shadowRadius[slot] <= NativeRayBias) continue;
            const float impact = shadowScores[slot] * saturate(shadowRadius[slot] / max(shadowRays[slot].w, 0.001f));
            if (impact > largest)
            {
                largest = impact;
                areaSlot = slot;
            }
        }
        [loop] for (uint slot = 0u; slot < selected; ++slot)
            if (shadowScores[slot] >= strongest * shadowPolicy.x)
            {
                const uint samples = 1u + (slot == areaSlot ? shadowBudget - used : 0u);
                const float occluded = 1.0f - NativeEmitterVisibility(p, m.geometricNormal, shadowRays[slot], shadowRadius[slot], samples);
                result -= shadowContributions[slot] * occluded;
                diffuseResult -= shadowDiffuse[slot] * occluded;
            }
    }
    diffuseResult = max(diffuseResult, 0.0f);
    return max(result, 0.0f);
}

#ifdef NATIVE_LIGHTING_COMPUTE
#include "NativeSpatialRadianceCache.hlsli"
#else
float3 DirectLighting(MaterialSample m, float3 p, float3 view, bool shadows)
{
    float3 diffuse;
    return DirectLightingLobes(m, p, view, shadows, diffuse, 3u);
}

float3 LitInteriorEffect(MaterialSample m, float3 direct)
{
    const float3 illumination = max(Ambient.rgb + direct, 0.0f);
    const float authored = NativeMultiplyBlend(m.blendCode) ? 1.0f : saturate(dot(illumination, float3(0.2126f, 0.7152f, 0.0722f)));
    return m.emission * lerp(authored.xxx, illumination, m.effectLighting);
}

// A straight continuation must keep the original pixel ray. A normal offset
// shifts the background laterally at grazing angles, especially through hair.
float NextLayerT(float t)
{
    // T is absolute on a fixed ray. A world-space shadow bias can skip
    // adjacent clothing and hair cards. Step one representable distance.
    return asfloat(asuint(t) + 1u);
}

float2 PixelRandom(uint2 pixel, uint sampleIndex)
{
    uint h = pixel.x * 0x9e3779b9u ^ pixel.y * 0x85ebca6bu ^ sampleIndex * 0x27d4eb2du;
    if ((GuideFlags & (kNativeReconstruct | kNativeCacheEnabled)) != 0u)
        h ^= GuidePadding.x * 0xc2b2ae35u;
    h ^= h >> 16u; h *= 0x7feb352du; h ^= h >> 15u;
    return float2(h & 65535u, h >> 16u) / 65536.0f;
}

float3 Hemisphere(float3 n, float2 u)
{
    const float radius = sqrt(u.x);
    const float angle = 2.0f * NativePi * u.y;
    const float3 tangent = SafeNormal(cross(abs(n.z) < 0.99f ? float3(0, 0, 1) : float3(1, 0, 0), n), float3(1, 0, 0));
    return SafeNormal(tangent * (radius * cos(angle)) + cross(n, tangent) * (radius * sin(angle)) + n * sqrt(1.0f - u.x), n);
}

// The pinned AMD SDK uses normalized spherical directions with an elevation
// remapping, and 44-byte structured records. Bounds remain fixed over model epochs.
// The cache overlay writes the native display UAV only. Reconstruction
// still consumes unmodified transport and continues warming its histories.
void MarkCachePixel(uint2 pixel, float3 color)
{
    if ((GuideFlags & kNativeCacheOverlay) != 0u)
        Diagnostic[pixel] = float4(color, 1.0f);
}

float2 AmdCacheDirection(float3 d)
{
    d = SafeNormal(d, float3(0, 0, 1));
    float theta = acos(clamp(d.z, -1.0f, 1.0f)) / (NativePi * 0.5f);
    theta = theta < 1.0f ? sqrt(theta) : 2.0f - sqrt(max(2.0f - theta, 0.0f));
    return float2(theta * 0.5f, atan2(d.y, d.x) / (2.0f * NativePi) + 0.5f);
}

void StoreAmdInput(RWByteAddressBuffer buffer, uint slot, float3 position, MaterialSample m, float3 view)
{
    const uint address = slot * 44u;
    buffer.Store3(address, asuint(position));
    buffer.Store2(address + 12u, asuint(AmdCacheDirection(m.normal)));
    buffer.Store2(address + 20u, asuint(AmdCacheDirection(view)));
    buffer.Store3(address + 28u, asuint(saturate(m.baseColor)));
    buffer.Store(address + 40u, asuint(saturate(m.roughness)));
}

// Only sparse AMD training needs one more diffuse bounce. Keep its pending
// throughput in the invocation instead of recursing or issuing a second pass.
struct DiffuseTraining
{
    NativeRayDifferential bouncePath;
    float3 position, normal, geometric, throughput, light;
    float4 fog;
    uint slot;
    bool pending;
};

bool QueueAmdSample(PrimaryPayload hit, MaterialSample m, float3 q, float3 direction,
    uint2 pixel, float3 local, inout DiffuseTraining training)
{
    const float3 position = (q - AmdCacheOrigin.xyz) * AmdCacheOrigin.w + 0.5f;
    if ((hit.surface & kPrimaryDynamicSurfaceBit) != 0u || !all(position >= 0.0f) || !all(position <= 1.0f) ||
        m.roughness < AmdTuning.x || m.metallic > AmdTuning.y || m.ior > 1.0f || m.hair ||
        any(m.emission > 0.0f) || !all(isfinite(local)))
        return false;
    const uint pixelIndex = pixel.x + pixel.y * Size.x;
    uint slot;
    if ((GuideFlags & kNativeAmdCacheTrain) != 0u &&
        (pixelIndex % max(uint(CacheTuning.w), 1u)) == (GuidePadding.x % max(uint(CacheTuning.w), 1u)))
    {
        MarkCachePixel(pixel, float3(0.06f, 0.35f, 1.0f));
        AmdSampleCounters.InterlockedAdd(4u, 1u, slot);
        StoreAmdInput(AmdTrainInput, slot, position, m, -direction);
        training.slot = slot;
        training.position = q;
        training.normal = m.normal;
        training.geometric = m.geometricNormal;
        training.fog = NativeAtmosphere(hit.distance, direction.z);
        training.throughput = NativeDiffuseAlbedo(m) *
            (1.0f - NativeIndirectSpecular(m, -direction));
        training.pending = true;
        return false;
    }
    if ((GuideFlags & kNativeAmdCachePredict) == 0u) return false;
    AmdSampleCounters.InterlockedAdd(0u, 1u, slot);
    StoreAmdInput(AmdPredictionInput, slot, position, m, -direction);
    const uint address = pixelIndex * 20u;
    const float4 atmosphere = NativeAtmosphere(hit.distance, direction.z);
    AmdPixelMapping.Store4(address, uint4(slot, asuint(local)));
    AmdPixelMapping.Store(address + 16u, asuint(atmosphere.w / float(max(NativeSamples(1u), 1u))));
    return true;
}

// T is absolute along the original normalized ray. Project the separation
// onto view depth, as the raster soft-effect shader does with scene depth.
float NativeEffectFade(float softDepth, float t, float opaqueT, float3 direction)
{
    if (softDepth <= 0.0f || opaqueT < 0.0f) return 1.0f;
    const float viewScale = abs(mul(ViewProjection, float4(direction, 0.0f)).w);
    return saturate((opaqueT - t) * (viewScale > 1e-6f ? viewScale : 1.0f) / softDepth);
}

// Effect.hlsl fades and clips the base mask before applying the live
// property and indexing the grayscale palette. Scaling the palette output
// instead can leave a bright card at the intersection with opaque geometry.
void ResolveSoftEffect(float fade, bool clipBase, float propertyAlpha, uint paletteKey, uint alphaTest,
    inout float3 source, inout float opacity, inout uint blend)
{
    opacity *= fade;
    bool clipped = clipBase && opacity < 0.003f;
    if (!clipped)
    {
        opacity *= propertyAlpha;
        if (paletteKey != 0u)
            opacity = NativeEffectPaletteAlpha(paletteKey & 0xfffffu, float((paletteKey >> 20u) & 2047u) / 2047.0f, opacity);
        clipped = !NativeAlphaPass(opacity, float(alphaTest & 255u) / 255.0f, (alphaTest >> 8u) & 7u);
    }
    if (clipped)
    {
        // Even ONE/ONE or ONE/ZERO must leave the entire destination intact.
        source = 0.0f;
        opacity = 0.0f;
        blend = 0x77u;
        return;
    }
    if (blend == 1u) source *= fade;
}

float3 LayeredRadiance(RayDesc ray, NativeRayDifferential path, bool shadows, float startDistance, bool cameraContinuation, bool diffuseGather,
    uint2 pixel, bool cacheGather, out DiffuseTraining training, out float distance, out PrimaryPayload backdrop)
{
    backdrop.surface = kPrimaryUnavailableSurface;
    backdrop.primitive = 0u;
    backdrop.barycentrics = 0u;
    backdrop.distance = -1.0f;
    training = (DiffuseTraining)0;
    const float3 direction = ray.Direction;
    // Only transparent hits need deferred evaluation. RGB blend factors
    // can depend on the resolved destination, so evaluate from back to front.
    // Retain up to 17 layers and reserve one final trace for the opaque destination.
    uint4 layers[17];
    uint softPalettes[17];
    uint count = 0u;
    float remainingLight = 1.0f;
    float traveled = startDistance;
    float3 background = 0.0f;
    bool reachedSky = false;
    distance = -1.0f;
    // Reserve a terminal destination hit after the last stored sheet.
    const uint layerLimit = clamp(uint(TransportTuning.y), 1u, 16u);
    [loop] for (uint layer = 0u; layer <= layerLimit + 1u; ++layer)
    {
        const uint receiverMask = kDynamicReceiver | (cameraContinuation ? kDynamicViewModel : kDynamicWorldBody);
        const bool terminal = layer > layerLimit;
        const PrimaryPayload hit = TraceNative(ray, kStaticReceivers, receiverMask, false, terminal);
        if (layer == 0u) distance = hit.surface == kPrimaryUnavailableSurface ? -2.0f : hit.distance;
        if (hit.distance < 0.0f || hit.surface == kPrimaryUnavailableSurface)
        {
            backdrop = hit;
            reachedSky = hit.surface == kPrimaryMissSurface;
            break;
        }
        const float3 q = ray.Origin + direction * hit.distance;
        const MaterialSample m = EvaluateMaterial(hit, -direction, q, false, shadows, pixel, path);
        float3 local = m.emission;
        const bool meshEffect = m.kind == MaterialEffect;
        if (!meshEffect || m.effectLighting > 0.0f)
        {
            if (!meshEffect)
            {
                const float3 ambientNormal = m.treeWeight > 0.0f && MaterialLighting.w > 0.0f && dot(m.normal, -direction) < 0.0f ?
                    -m.normal : m.normal;
                local += NativeDiffuseAlbedo(m) * EnvironmentIrradiance(ambientNormal);
            }
            // Transparent first hits continue on this same ray. No repeat TLAS
            // lookup or repeated material decode when the cache is ineligible.
            bool query = false;
            if (!meshEffect && cacheGather && layer == 0u && m.blendCode == 0u && m.sheetOpacity >= 1.0f)
                query = QueueAmdSample(hit, m, q, direction, pixel, local, training);
            if (!query)
            {
                const float3 direct = DirectLighting(m, q, -direction, shadows || training.pending);
                if (training.pending)
                {
                    const float3 next = Hemisphere(m.normal, PixelRandom(pixel, 113u));
                    training.bouncePath = NativeDiffusePath(m.footprint, m.normal, next);
                    training.light = m.emission + direct;
                    return 0.0f;
                }
                local = meshEffect ? LitInteriorEffect(m, direct) : local + direct;
            }
        }
        traveled = hit.distance;
        const float opacity = saturate(m.sheetOpacity);
        const uint code = m.blendCode == 0u ? 0x77u : m.blendCode;
        if (m.effectSoftDepth <= 0.0f && (code == 0x11u || (code == 0x77u && opacity >= 1.0f)))
        {
            backdrop = hit;
            background = local;
            break;
        }
        // Only a confirmed miss may introduce sky radiance. Never store an
        // eighteenth layer or promote a remaining transparent card to opaque.
        if (terminal) break;
        const float3 rgb = clamp(local, 0.0f, 65504.0f);
        uint metadata = code;
        if (m.effectSoftDepth > 0.0f)
        {
            // Soft depth is non-negative. Its unused sign bit selects the clip rule.
            metadata |= (uint(round(m.effectProperty * 255.0f)) << 8u) |
                (max(1u, f32tof16(m.effectSoftDepth)) << 16u) | (m.effectDiscard ? 0x80000000u : 0u);
            softPalettes[count] = m.effectPaletteKey;
            // Use the composite HDR packing to fit the comparison and threshold
            // alongside opacity without growing the layer stack.
            layers[count++] = uint4(PackRadiance(rgb), m.effectAlphaTest | (f32tof16(opacity) << 16u),
                asuint(traveled), metadata);
        }
        else
            layers[count++] = uint4(f32tof16(rgb.x) | (f32tof16(rgb.y) << 16u),
                f32tof16(rgb.z) | (f32tof16(opacity) << 16u), asuint(traveled), metadata);
        if (code == 0x77u && m.effectSoftDepth <= 0.0f) remainingLight *= 1.0f - opacity;
        if (remainingLight <= TransportTuning.z) break;
        ray.TMin = NextLayerT(hit.distance);
        if (ray.TMin >= ray.TMax) break;
    }
    if (reachedSky) background = diffuseGather ? EnvironmentIrradiance(direction) : SkyRadiance(direction);
    float4 farFog = NativeAtmosphere(traveled, direction.z);
    [loop] while (count > 0u)
    {
        const uint4 data = layers[--count];
        const float4 nearFog = NativeAtmosphere(asfloat(data.z), direction.z);
        const float3 dst = (background * farFog.w + max(farFog.rgb - nearFog.rgb, 0.0f)) / max(nearFog.w, 1e-5f);
        float3 src = float3(f16tof32(data.x & 65535u), f16tof32(data.x >> 16u), f16tof32(data.y & 65535u));
        uint blend = data.w & 255u;
        float alpha = f16tof32(data.y >> 16u);
        if ((data.w >> 16u) != 0u)
        {
            src = UnpackRadiance(data.x);
            const float softDepth = f16tof32((data.w >> 16u) & 32767u);
            const float fade = NativeEffectFade(softDepth, asfloat(data.z), backdrop.distance, direction);
            ResolveSoftEffect(fade, (data.w & 0x80000000u) != 0u, float((data.w >> 8u) & 255u) / 255.0f,
                softPalettes[count], data.y & 65535u, src, alpha, blend);
        }
        background = NativeBlend(src, dst, alpha, blend);
        farFog = nearFog;
    }
    const float4 firstFog = NativeAtmosphere(startDistance, direction.z);
    return (background * farFog.w + max(farFog.rgb - firstFog.rgb, 0.0f)) / max(firstFog.w, 1e-5f);
}

bool NeedsDestination(MaterialSample m)
{
    // NiAlpha ONE/ZERO overwrites its destination. Default coverage and
    // SRC_ALPHA/INV_SRC_ALPHA overwrite only when fully opaque.
    if (m.effectSoftDepth > 0.0f) return true;
    if (m.blendCode == 0x11u) return false;
    if (m.blendCode == 0u || m.blendCode == 0x77u) return m.sheetOpacity < 1.0f;
    return true;
}

float3 SampleDiffuse(MaterialSample m, float3 p, uint2 pixel, out float hitDistance, bool allowAmd = true)
{
    hitDistance = -1.0f;
    const uint count = NativeSamples(1u);
    if (count == 0u) return 0.0f;
    const bool useAmd = allowAmd && (GuideFlags & kNativeAmdCacheEnabled) != 0u;
    float3 sum = 0.0f;
    DiffuseTraining training = (DiffuseTraining)0;
    uint i = 0u;
    // Only sample zero may request training, and its second bounce cannot
    // enqueue another. Both use the same surface/lighting call site.
    [loop] for (uint stepIndex = 0u; i < count && stepIndex <= count; ++stepIndex)
    {
        const bool second = training.pending;
        const float3 n = second ? training.normal : m.normal;
        const float3 geometric = second ? training.geometric : m.geometricNormal;
        const float3 bounce = Hemisphere(n, PixelRandom(pixel, second ? 113u : i));
        float3 value = 0.0f;
        if (dot(bounce, geometric) > 0.0f)
        {
            const RayDesc pathRay = SecondaryRay(second ? training.position : p, geometric, bounce, NativeSecondaryReach);
            DiffuseTraining request;
            PrimaryPayload unusedBackdrop;
            float distance;
            NativeRayDifferential differential = training.bouncePath;
            if (!second) differential = NativeDiffusePath(m.footprint, n, bounce);
            value = LayeredRadiance(pathRay, differential, second, 0.0f, false, true, pixel,
                useAmd && i == 0u && !second, request, distance, unusedBackdrop);
            if (!second && (i == 0u || hitDistance < 0.0f)) hitDistance = distance;
            if (request.pending)
            {
                training = request;
                continue;
            }
        }
        if (second)
        {
            const float3 target = training.light + value * training.throughput;
            AmdTrainTarget.Store3(training.slot * 12u, asuint(all(isfinite(target)) ? clamp(target, 0.0f, AmdTuning.z) : 0.0f));
            value = target * training.fog.w + training.fog.rgb;
            training.pending = false;
        }
        sum += value;
        ++i;
    }
    return sum / float(count);
}

#include "NativeSpatialRadianceCache.hlsli"

NativeRadiance EvaluateNativeRadiance(PrimaryPayload hit, RayDesc ray, uint2 pixel,
    out PrimaryPayload guideHit, out float effectCoverage)
{
    guideHit = hit;
    effectCoverage = -1.0f;
    NativeRadiance result = (NativeRadiance)0;
    result.transmittance = 1.0f;
    result.reflectionDistance = -2.0f;
    result.diffuseDistance = -1.0f;
    if (hit.surface == kPrimaryMissSurface)
    {
        result.emission = SkyRadiance(ray.Direction);
        if (SubmergedColor.w > 0.0f)
        {
            const float4 fog = NativeAtmosphere(ray.TMax, ray.Direction.z);
            result.emission = result.emission * fog.w + fog.rgb;
        }
        return result;
    }
    if (hit.surface == kPrimaryUnavailableSurface)
    {
        result.emission = float3(1, 0, 1);
        return result;
    }
    const float3 p = ray.Origin + ray.Direction * hit.distance;
    const float3 view = -ray.Direction;
    const MaterialSample m = EvaluateMaterial(hit, view, p, true, true, pixel, (NativeRayDifferential)0);
    result.emission = m.emission;
    result.normal = NativeReflectionNormal(m);
    const float rough = m.film.roughness < 1.0f ? m.film.roughness : NativeReflectionRoughness(m);
    result.roughness = lerp(rough, m.dropRoughness, m.dropWeight);
    result.rrDiffuseAlbedo = saturate(m.baseColor * (1.0f - m.metallic));
    const float3 specularFresnel = NativeIndirectSpecular(m, view);
    result.rrSpecularAlbedo = saturate(specularFresnel);
    result.rrMaterial = m.kind == MaterialSkin || m.kind == MaterialHair ? 1u : (m.kind == MaterialWater ? 2u : (m.sheetOpacity < 0.999f ? 3u : 0u));
    result.parallaxPixels = m.parallaxPixels;
    result.opticalTransmission = m.ior > 1.0f ? m.transmission : 0.0f;
    [unroll] for (uint signal = 0u; signal < 4u; ++signal)
        if (NativeSignalActive(pixel, signal)) result.sampleMask |= 1u << signal;
    const bool emissionOnly = m.kind == MaterialEffect;
    const bool optical = !emissionOnly && m.transmission > 0.0f && m.ior > 1.0f;
    const float eta = m.kind == MaterialWater && ray.Direction.z > 0.0f ? m.ior : rcp(max(m.ior, 1.0f));
    const float3 transmitted = optical ? refract(ray.Direction, m.normal, eta) : 0.0f;
    const bool totalInternalReflection = optical && dot(transmitted, transmitted) < 1e-6f;
    const float3 f = totalInternalReflection ? 1.0f : specularFresnel;
    const bool destination = !optical && NeedsDestination(m);
    if (emissionOnly)
        result.sampleMask = 0u;
    // Keep effect lighting in the blended foreground, outside opaque
    // reconstruction. Reuse the same cluster walk and shadow budget.
    const uint directLobes = m.effectLighting > 0.0f ? 1u : (result.sampleMask & 3u);
    if (directLobes != 0u)
    {
        float3 diffuse;
        const float3 total = DirectLightingLobes(m, p, view, true, diffuse, directLobes);
        if (emissionOnly)
            result.emission = LitInteriorEffect(m, total);
        else
        {
            result.direct = diffuse;
            result.directSpecular = max(total - diffuse, 0.0f);
        }
    }
    if (!emissionOnly)
    {
        result.indirectWeight = NativeDiffuseAlbedo(m) * (1.0f - f);
        // The raster SSS albedo includes vertex tint, AO and diffuse lobe
        // weighting. Capture it even when indirect ray sampling is disabled.
        if (m.skinMask != 0u && !destination && !optical && (GuideFlags & kNativeCompositeLighting) != 0u)
        {
            const uint3 rgb = uint3(round(saturate(result.indirectWeight) * 255.0f));
            result.skinGuide = m.skinMask | rgb.x | (rgb.y << 8u) | (rgb.z << 16u);
        }
        if (NativeSamples(1u) == 0u)
        {
            result.indirectWeight = 0.0f;
            result.indirectSampled = 1u;
            result.sampleMask |= 4u;
        }
        else if ((result.sampleMask & 4u) != 0u && any(result.indirectWeight > 0.0f))
        {
            if (NativeSamples(1u) <= 1u && dot(Hemisphere(m.normal, PixelRandom(pixel, 0u)), m.geometricNormal) <= 0.0f)
                result.indirectSampled = 1u; // Preserve the single-ray path's known zero contribution.
            else
                result.indirect = NativeCachedDiffuse(hit, m, p, pixel, result.indirectSampled, result.diffuseDistance);
        }
        if (any(result.indirectWeight > 0.0f) && result.indirectSampled == 0u) result.sampleMask &= ~4u;
        result.reflectedWeight = NativeSamples(2u) != 0u ? f * m.hairIndirect.y : 0.0f;
        if (NativeSamples(2u) == 0u) result.sampleMask |= 8u;
    }

    const bool reflectSurface = (result.sampleMask & 8u) != 0u && any(result.reflectedWeight > 0.0f);
    const uint reflectCount = reflectSurface ? ((NativeSignalLayout(3u) & 2u) != 0u ? 1u : NativeSamples(2u)) : 0u;
    const uint samples = NativeSamples(3u);
    const bool refractSheet = destination && !emissionOnly && m.sheetRefraction > 0.0f && samples != 0u && !m.additiveEffect;
    const bool straight = destination && !refractSheet;
    uint transmitCount = 0u;
    if (optical && !totalInternalReflection)
    {
        result.transmittedWeight = m.scatterColor * m.transmission * (1.0f - f);
        if (samples != 0u && any(result.transmittedWeight > 0.0f) && dot(transmitted, m.geometricNormal) < 0.0f)
            transmitCount = m.roughness <= 0.05f ? 1u : samples;
        else if (samples == 0u && m.kind == MaterialWater)
            // The infinite-depth limit of the same absorbing medium, without a ray.
            result.transmitted = m.baseColor * EnvironmentIrradiance(float3(0, 0, 1));
    }
    if (emissionOnly || destination)
    {
        result.blendCode = m.blendCode != 0u ? m.blendCode : 0x77u;
        result.blendOpacity = m.sheetOpacity;
        if (destination)
        {
            result.transmittedWeight = m.additiveEffect ? 1.0f : 1.0f - m.sheetOpacity;
            transmitCount = straight || m.roughness <= 0.05f ? 1u : samples;
            if (refractSheet) result.opticalTransmission = m.sheetRefraction;
        }
    }

    // Keep the lobe sample order and random sequences. One rolled call site
    // shares all destination traversal, surface evaluation and local lighting.
    [loop] for (uint path = 0u; path < reflectCount + transmitCount; ++path)
    {
        const bool reflection = path < reflectCount;
        const uint i = reflection ? path : path - reflectCount;
        const bool camera = !reflection && straight;
        const bool shadows = reflection ? m.kind == MaterialWater : !optical;
        RayDesc continuation;
        NativeRayDifferential differential = (NativeRayDifferential)0;
        if (camera)
        {
            continuation = ray;
            continuation.TMin = NextLayerT(hit.distance);
            if (continuation.TMin >= continuation.TMax)
            {
                result.transmitted = SkyRadiance(ray.Direction);
                continue;
            }
        }
        else
        {
            float3 direction;
            float3 scatter = 0.0f;
            float spread = 0.0f;
            float ratio = 0.0f;
            if (reflection)
            {
                scatter = Hemisphere(result.normal, frac(PixelRandom(pixel, i) + float2(0.37f, 0.61f)));
                spread = result.roughness * result.roughness;
                direction = SafeNormal(lerp(reflect(ray.Direction, result.normal), scatter, spread), result.normal);
                if (dot(direction, m.geometricNormal) <= 0.0f) continue;
            }
            else
            {
                ratio = optical ? eta : rcp(1.0f + 0.5f * m.sheetRefraction);
                const float3 ideal = optical ? normalize(transmitted) : refract(ray.Direction, m.normal, ratio);
                if (transmitCount > 1u)
                {
                    spread = m.roughness * m.roughness * (optical ? 1.0f : m.sheetRefraction);
                    scatter = Hemisphere(-m.normal, PixelRandom(pixel, i + 17u));
                }
                direction = transmitCount == 1u ? ideal : SafeNormal(lerp(ideal, scatter, spread), ideal);
                if (dot(direction, m.geometricNormal) >= 0.0f || dot(direction, direction) < 1e-6f)
                {
                    if (optical) continue;
                    direction = ray.Direction;
                    ratio = 0.0f;
                }
            }
            differential = NativeLobePath(m.footprint, p, ray.Direction, direction,
                reflection ? result.normal : m.normal, reflection, ratio, scatter, spread);
            const float reach = reflection && m.kind == MaterialWater ? NativeSecondaryReach * 8.0f : NativeSecondaryReach;
            continuation = SecondaryRay(p, m.geometricNormal, direction, reach);
        }

        float distance;
        DiffuseTraining unused;
        PrimaryPayload backdrop;
        float3 value = LayeredRadiance(continuation, differential, shadows, camera ? hit.distance : 0.0f,
            camera, false, pixel, false, unused, distance, backdrop);
        if (camera && emissionOnly)
        {
            if (m.effectSoftDepth > 0.0f)
            {
                const float fade = NativeEffectFade(m.effectSoftDepth, hit.distance, backdrop.distance, ray.Direction);
                ResolveSoftEffect(fade, m.effectDiscard, m.effectProperty, m.effectPaletteKey, m.effectAlphaTest,
                    result.emission, result.blendOpacity, result.blendCode);
                result.transmittedWeight = m.additiveEffect ? 1.0f : 1.0f - result.blendOpacity;
            }
            // Keep the actual hit for shading and history classification. The
            // upscaler follows the receiver visible through the effect sheet.
            if (backdrop.surface != kPrimaryUnavailableSurface && (m.additiveEffect || result.blendOpacity < 1.0f))
            {
                guideHit = backdrop;
                const float3 change = abs(NativeBlend(result.emission, value, result.blendOpacity, result.blendCode) - value);
                effectCoverage = saturate(max(change.r, max(change.g, change.b)));
            }
        }
        if (reflection)
        {
            result.reflected += value;
            if (i == 0u || result.reflectionDistance == -2.0f)
                result.reflectionDistance = distance;
            continue;
        }
        if (m.kind == MaterialWater && ray.Direction.z < 0.0f)
        {
            const float depth = distance >= 0.0f ? distance : NativeSecondaryReach;
            const float opticalDepth = depth / max(1.0f, m.waterFogDistance);
            const float3 attenuation = exp(-opticalDepth * float3(6.0f, 3.0f, 2.0f));
            const float3 medium = lerp(m.waterShallow, m.baseColor, saturate(opticalDepth));
            const float3 ambient = EnvironmentIrradiance(float3(0, 0, 1));
            value = value * attenuation + medium * ambient * (1.0f - attenuation);
            if (distance > 0.0f && m.waterFoam > 0.0f)
            {
                const float thickness = distance * abs(dot(continuation.Direction, m.geometricNormal));
                const float coverage = m.waterFoam * (1.0f - smoothstep(2.0f, 32.0f, thickness));
                value = lerp(value, 0.82f * ambient, coverage);
            }
        }
        result.transmitted += value;
    }
    if (reflectCount != 0u) result.reflected /= float(reflectCount);
    if (transmitCount != 0u) result.transmitted /= float(transmitCount);
    const float4 atmosphere = NativeAtmosphere(hit.distance, ray.Direction.z);
    result.transmittance = atmosphere.w;
    result.atmosphere = atmosphere.rgb;
    return result;
}

#endif
#endif
