#ifndef NATIVE_MATERIAL_EVALUATION_HLSLI
#define NATIVE_MATERIAL_EVALUATION_HLSLI

#define PBR_NO_LIGHT_DISK
#include "Common/PBRMath.hlsli"
#undef PBR_NO_LIGHT_DISK
#include "Common/Shading.hlsli"
#define NATIVE_GLINT_TABLE
#include "Common/Glints/Glints2023.hlsli"
#undef NATIVE_GLINT_TABLE
#define NATIVE_WET_SURFACES
#include "WetnessEffects/WetnessEffects.hlsli"
#include "WetnessEffects/CharacterRainSpots.hlsli"
#include "WetnessEffects/CharacterRainLighting.hlsli"
#undef NATIVE_WET_SURFACES

// Matches NativeMaterials::Kind. The underlying authored maps remain immutable.
static const uint MaterialPBR = 1u;
static const uint MaterialComplex = 2u;
static const uint MaterialParallax = 3u;
static const uint MaterialSkin = 4u;
static const uint MaterialHair = 5u;
static const uint MaterialEye = 6u;
static const uint MaterialFoliage = 7u;
static const uint MaterialWater = 8u;
static const uint MaterialLandscape = 9u;
static const uint MaterialDistant = 10u;
static const uint MaterialEffect = 11u;

#include "NativeFootprints.hlsli"

struct MaterialSample
{
    NativeFootprint footprint;
    float3 baseColor, normal, geometricNormal, tangent, emission, specularTint;
    float roughness, metallic, ao, specular, transmission, sheetOpacity;
    float coat, coatRoughness, fuzz, ior, parallaxPixels;
    float3 coatColor, scatterColor, coatNormal, fuzzColor;
    float coatSpecular, fuzzRoughness, subsurfaceBalance, subsurfaceShare, treeWeight;
    bool thinSurface, pbrSurface, coloredCoat;
    float thinSpecular, fuzzAlbedo, fuzzSpecularLoss;
    float skinSecondaryRoughness, skinSecondaryWeight;
    float hairGloss, hairSpecular, hairDiffuse, hairMode, hairShift, hairShift2;
    float3 hairAbsorption;
    float3 waterShallow;
    float waterFogDistance, waterFoam, sheetRefraction, effectSoftDepth, paintedSnow;
    // Until the destination is known, a soft sheet stores the pre-fade
    // BaseColor alpha in sheetOpacity and defers the property and palette.
    float effectProperty, effectLighting;
    uint effectPaletteKey, effectAlphaTest;
    bool effectDiscard;
    float snowCoverage, skyExposure;
    float2 surfaceHeight;
    WetnessEffects::SurfaceWetnessState film;
    float skinWetness, skinResponse, environmentMask;
    float3 dropNormal;
    float dropWeight, dropRoughness;
    uint reliefIndex, reliefClamp, reliefAlpha;
    Glints::GlintCachedVars glintCache;
    float4 glintProfile;
    float3 glintBitangent;
    float glintNoise, glintWeight;
    float2 reliefUv;
    float reliefHeight, reliefScale, reliefMip;
    float3 reliefTangent, reliefBitangent;
    uint kind;
    bool hair, additiveEffect, skinProfile;
    float hairTransmission;
    float2 hairIndirect;
    uint blendCode, skinMask;
};

bool MaterialMapLevel(NativeGeometrySurface surface, uint index, float2 uv, float mip, out float4 texel)
{
    surface.materialIndex = index;
    return SampleSourceDiffuseLevel(surface, uv, mip, texel);
}

float3 UnpackPaletteAxis(uint packed)
{
    const float2 xy = float2(packed & 1023u, (packed >> 10u) & 1023u) * (2.0f / 1023.0f) - 1.0f;
    float3 n = float3(xy, 1.0f - abs(xy.x) - abs(xy.y));
    if (n.z < 0.0f)
        n.xy = (1.0f - abs(xy.yx)) * float2(xy.x < 0.0f ? -1.0f : 1.0f, xy.y < 0.0f ? -1.0f : 1.0f);
    return normalize(n);
}

float3 PoseModelNormal(uint2 basis, float3 localNormal)
{
    const float3 x = UnpackPaletteAxis(basis.x);
    const float3 y = UnpackPaletteAxis((basis.x >> 20u) | (basis.y << 12u));
    const float3 z = UnpackPaletteAxis(basis.y >> 8u);
    return localNormal.x * x + localNormal.y * y + localNormal.z * z;
}

float3 NativeTangentNormal(float3 sampleValue)
{
    return Math::ReconstructTwoChannelNormal(sampleValue) * 2.0f - 1.0f;
}

static const uint MaterialHeightAlpha = 256u;
#include "Common/NativeParallaxStability.hlsli"
static const float NativeHeightMaskEpsilon = 4.0f / 255.0f;

bool IsNativeComplexMask(float4 coarse)
{
    const bool gray = abs(coarse.r - coarse.g) < NativeHeightMaskEpsilon &&
        abs(coarse.r - coarse.b) < NativeHeightMaskEpsilon && abs(coarse.g - coarse.b) < NativeHeightMaskEpsilon;
    const bool onlyHeight = all(coarse.rgb < NativeHeightMaskEpsilon) &&
        coarse.a > NativeHeightMaskEpsilon && coarse.a < 1.0f - NativeHeightMaskEpsilon;
    return coarse.a < 1.0f - NativeHeightMaskEpsilon && (!gray || onlyHeight);
}

float NativeMeshHeight(NativeGeometrySurface surface, float2 uv, float mip, bool alpha)
{
    surface.materialIndex = surface.heightIndex;
    float4 texel;
    if (!SampleSourceDiffuseLevel(surface, uv, mip, texel))
        return asfloat(0x7fc00000u);
    return saturate(alpha ? texel.a : texel.r);
}

#define NATIVE_MESH_MARCH_NAME NativeMeshMarch
#define NATIVE_MESH_MARCH_CONTACT
#define NATIVE_MESH_MARCH_ARGUMENTS NativeGeometrySurface surface, bool alpha, float refHeight
#define NATIVE_MESH_MARCH_MIN_STEPS 12.0f
#define NATIVE_MESH_MARCH_REFERENCE refHeight
#define NATIVE_MESH_MARCH_SAMPLE(UV,MIP) NativeMeshHeight(surface, UV, MIP, alpha)
#include "Common/NativeMeshParallaxMarch.hlsli"

bool DeriveUvFrame(NativeUvTriangle uvTriangle, float3 normal, out float3 tangent, out float3 bitangent)
{
    tangent = bitangent = 0.0f;
    const float determinant = uvTriangle.uv1.x * uvTriangle.uv2.y - uvTriangle.uv1.y * uvTriangle.uv2.x;
    if (!isfinite(determinant) || abs(determinant) <= 1e-10f)
        return false;
    const float3 t = (uvTriangle.e1 * uvTriangle.uv2.y - uvTriangle.e2 * uvTriangle.uv1.y) * sign(determinant);
    const float3 bRaw = (uvTriangle.e2 * uvTriangle.uv1.x - uvTriangle.e1 * uvTriangle.uv2.x) * sign(determinant);
    tangent = SafeNormal(t - normal * dot(t, normal), 0.0f);
    if (dot(tangent, tangent) < 0.5f || !all(isfinite(bRaw)))
        return false;
    const float3 crossFrame = cross(normal, tangent);
    bitangent = crossFrame * (dot(crossFrame, bRaw) >= 0.0f ? 1.0f : -1.0f);
    return true;
}

float NativeParallaxMip(float2 dx, float2 dy, float2 dimensions)
{
    const float2 x = dx * dimensions, y = dy * dimensions;
    return max(0.0f, 0.5f * log2(max(1.0f, max(dot(x, x), dot(y, y)))));
}

float NativeMapMip(uint index, float2 dx, float2 dy)
{
    if (!NativeTextureReady(index)) return 0.0f;
    uint width, height;
    DiffuseTextures[NonUniformResourceIndex(index)].GetDimensions(width, height);
    return NativeParallaxMip(dx, dy, float2(width, height));
}

float3 NativeDecodeColor(float3 c)
{
    c = saturate(c);
    return lerp(c / 12.92f, pow((c + 0.055f) / 1.055f, 2.4f), step(0.04045f, c));
}

float2 MaterialParallaxUV(NativeGeometrySurface surface, NativeUvTriangle uvTriangle, float2 uv,
    float3 view, float3 geometricNormal, float3 smoothNormal, NativeFootprint footprint, out float materialMip, out float parallaxPixels, out float2 contact)
{
    materialMip = parallaxPixels = 0.0f;
    contact = 0.0f;
    if (!NativeTextureReady(surface.heightIndex))
        return uv;
    float2 dx, dy;
    NativeUvFootprint(uvTriangle, footprint, dx, dy);
    uint width, height, levels;
    const uint heightIndex = NonUniformResourceIndex(surface.heightIndex);
    DiffuseTextures[heightIndex].GetDimensions(0u, width, height, levels);
    if (width == 0u || height == 0u || levels == 0u)
        return uv;
    materialMip = NativeParallaxMip(dx, dy, float2(width, height));
    const float facing = saturate(dot(view, geometricNormal));
    float scale = NativeParallax::Strength(facing, materialMip);
    if (surface.materialKind == MaterialPBR || surface.materialKind == MaterialLandscape)
        scale *= surface.pbrScales.z;
    // Avoid sweeping a clamped texture's border across its visible surface.
    if ((surface.clampMode & 2u) == 0u)
        scale *= smoothstep(0.0f, 0.04f, min(uv.x, 1.0f - uv.x));
    if ((surface.clampMode & 1u) == 0u)
        scale *= smoothstep(0.0f, 0.04f, min(uv.y, 1.0f - uv.y));
    if (scale <= 0.0f)
        return uv;

    // Relief must follow the actual UV triangle, not a smoothed or mirrored vertex tangent.
    float3 tangent, bitangent;
    if (!DeriveUvFrame(uvTriangle, geometricNormal, tangent, bitangent))
        return uv;
    const float3 tangentView = float3(dot(view, tangent), dot(view, bitangent), facing);
    const float bend = saturate(1.0f - dot(smoothNormal, geometricNormal));
    const float flatten = (MaterialOptions.w & 4u) != 0u ? NativeParallax::Flatten(facing, bend) : 0.0f;
    const bool alpha = (surface.materialFeatures & MaterialHeightAlpha) != 0u;
    NativeGeometrySurface heightSurface = surface;
    heightSurface.materialIndex = surface.heightIndex;
    float4 coarse;
    if (!SampleSourceDiffuseLevel(heightSurface, uv, float(levels - 1u), coarse) || !all(isfinite(coarse)))
        return uv;
    if (alpha)
    {
        float4 local;
        if (!IsNativeComplexMask(coarse) || !SampleSourceDiffuseLevel(heightSurface, uv, materialMip, local) ||
            local.a <= NativeHeightMaskEpsilon || local.a >= 1.0f - NativeHeightMaskEpsilon)
            return uv;
    }
    const float mip = min(max(materialMip, alpha ? 1.0f : 0.0f), float(levels - 1u));
    // Center at the authored mean when the mip chain reaches 1x1; a flat map then cannot slide.
    const bool completeMips = (max(width, height) >> min(levels - 1u, 31u)) <= 1u;
    const float referenceHeight = saturate((completeMips ? (alpha ? coarse.a : coarse.r) : 0.5f) +
        ((surface.materialFeatures & 16384u) != 0u ? surface.pbrExtra.w : 0.0f));
    const float2 displaced = NativeMeshMarch(uv, tangentView, scale, mip, flatten, 1.0f, surface, alpha, referenceHeight, contact);
    contact.y = contact.y > 0.0f ? scale : 0.0f;
    const float uvPerPixel = max(length(dx), length(dy));
    parallaxPixels = length(displaced - uv) / max(uvPerPixel, 1e-6f);
    return displaced;
}

// Native capture already stores physical log density. The inverse encoding
// used by the raster constant buffer must not be applied a second time.
void SetNativeGlints(float4 profile, float weight, inout MaterialSample m)
{
    if (profile.y <= 1.1f || weight <= 0.0f || !all(isfinite(profile))) return;
    m.glintProfile = float4(max(1.0f, profile.x),
        clamp(profile.y, PBR::Constants::MinGlintDensity, PBR::Constants::MaxGlintDensity),
        clamp(profile.z, PBR::Constants::MinGlintRoughness, PBR::Constants::MaxGlintRoughness),
        clamp(profile.w, PBR::Constants::MinGlintDensityRandomization, PBR::Constants::MaxGlintDensityRandomization));
    m.glintWeight = saturate(weight);
}

// Combine only the portions that actually have glints. A non-glinting
// overlay still removes the covered fraction of the underlying material.
void LayerNativeGlints(float4 profile, float coverage, float glintCoverage, inout MaterialSample m)
{
    const float base = m.glintWeight * (1.0f - saturate(coverage));
    const float layer = min(saturate(coverage), saturate(glintCoverage));
    m.glintWeight = base;
    if (layer <= 0.0f || profile.y <= 1.1f || !all(isfinite(profile))) return;
    const float4 blended = lerp(m.glintProfile, profile, layer / (base + layer));
    SetNativeGlints(blended, base + layer, m);
}

void PrepareNativeGlints(uint2 pixel, float2 uv, float2 dx, float2 dy, float3 bitangent, inout MaterialSample m)
{
    // Reject singular charts before the ellipse calculation inverts the
    // Jacobian. A failed footprint leaves the ordinary GGX distribution.
    const float area = abs(dx.x * dy.y - dx.y * dy.x);
    // Bound determinant / trace for the inverse ellipse's smaller eigenvalue.
    const float footprintTrace = dot(dx, dx) + dot(dy, dy);
    if (!all(isfinite(float4(dx, dy))) || !all(isfinite(uv)) ||
        area <= max(1e-14f, footprintTrace * 1e-3f) || dot(m.tangent, m.tangent) < 0.5f || dot(bitangent, bitangent) < 0.5f)
    {
        m.glintWeight = 0.0f;
        return;
    }
    const float seed = float(Random::pcg2d(pixel).x) / 4294967296.0f;
    const float rnd = Random::R1Modified(float(GuidePadding.x), seed);
    Glints::PrecomputeGlints(rnd, uv, dx, dy, m.glintProfile.x, m.glintCache);
    if (!all(isfinite(m.glintCache.uv)) || !isfinite(m.glintCache.footprintArea) || m.glintCache.footprintArea <= 0.0f)
        m.glintWeight = 0.0f;
    m.glintNoise = Random::InterleavedGradientNoise(float2(pixel) + 0.5f, GuidePadding.x);
    m.glintBitangent = bitangent;
}

bool EvaluateLandscapeLayers(uint3 indices, float3 bary, NativeGeometrySurface s, float2 uv,
    float3 tangent, float3 bitangent, NativeUvTriangle layerTriangle, bool relief, float3 view, inout MaterialSample m)
{
    if ((s.flags & (kGeometryHasLandWeights | kGeometryAlphaBaked)) != kGeometryHasLandWeights ||
        s.landWeightOffset == 0xffffffffu)
        return false;
    // LoadAttributes already checked this unbaked triangle's local indices.
    const uint buffer = NonUniformResourceIndex(s.attributeBuffer);
    const uint2 a = GeometryBuffers[buffer].Load2(s.landWeightOffset + indices.x * 8u);
    const uint2 b = GeometryBuffers[buffer].Load2(s.landWeightOffset + indices.y * 8u);
    const uint2 c = GeometryBuffers[buffer].Load2(s.landWeightOffset + indices.z * 8u);
    const float4 first = UnpackRGBA(a.x) * bary.x + UnpackRGBA(b.x) * bary.y + UnpackRGBA(c.x) * bary.z;
    const float2 last = UnpackRGBA(a.y).xy * bary.x + UnpackRGBA(b.y).xy * bary.y + UnpackRGBA(c.y).xy * bary.z;
    const float weights[6] = { first.x, first.y, first.z, first.w, last.x, last.y };
    float2 layerDx, layerDy;
    NativeUvFootprint(layerTriangle, m.footprint, layerDx, layerDy);
    float3 diffuse = 0.0f, normal = 0.0f;
    float4 glints = 0.0f;
    float glintWeight = 0.0f;
    const uint snowMask = uint(s.pbrExtra.x) & 63u;
    float snowWeight = 0.0f, sampledHeight = 0.0f, heightWeight = 0.0f;
    float roughness = 0.0f, metallic = 0.0f, ao = 0.0f, specular = 0.0f, total = 0.0f, normalTotal = 0.0f;
    // Relief tracing and the full material stack are shared by every
    // active terrain layer. Keep the loop rolled across secondary hits.
    [loop] for (uint layer = 0u; layer < 6u; ++layer)
    {
        float weight = weights[layer];
        if (weight <= 0.001f)
            continue;
        const uint diffuseIndex = layer == 0u ? s.materialIndex : s.landDiffuse[max(layer, 1u) - 1u];
        const uint normalIndex = layer == 0u ? s.normalIndex : s.landNormal[max(layer, 1u) - 1u];
        const uint propertiesIndex = layer == 0u ? s.propertiesIndex : s.landProperties[max(layer, 1u) - 1u];
        const uint heightIndex = layer == 0u ? s.heightIndex : s.landHeight[max(layer, 1u) - 1u];
        const float4 scales = layer == 0u ? s.pbrScales : s.landPbrScales[max(layer, 1u) - 1u];
        // Native height-aware blend: retain the engine's six authored weights,
        // favour locally raised surfaces without displacing their primary rays.
        float2 layerUv = uv;
        float layerMip = NativeMapMip(heightIndex, layerDx, layerDy), offsetPixels = 0.0f;
        float2 contact;
        if (relief && heightIndex != 0xffffffffu)
        {
            NativeGeometrySurface layerSurface = s;
            layerSurface.heightIndex = heightIndex;
            layerSurface.pbrScales = scales;
            layerUv = MaterialParallaxUV(layerSurface, layerTriangle, uv, view, m.geometricNormal, m.normal, m.footprint, layerMip, offsetPixels, contact);
            m.parallaxPixels = max(m.parallaxPixels, offsetPixels);
        }
        float4 heightTexel = 0.0f;
        const bool hasHeight = heightIndex != 0xffffffffu && MaterialMapLevel(s, heightIndex, layerUv, layerMip, heightTexel);
        if (hasHeight && (MaterialOptions.w & 1u) != 0u)
            weight *= exp2(clamp((heightTexel.r - 0.5f) * scales.z * 2.0f, -2.0f, 2.0f));
        // A snow tile owns its authored weight even when its DDS is absent.
        // Evaluate the shared snow material only once, after normalizing the paint.
        if ((snowMask & (1u << layer)) != 0u)
        {
            snowWeight += weight;
            continue;
        }
        float4 color;
        if (!MaterialMapLevel(s, diffuseIndex, layerUv, NativeMapMip(diffuseIndex, layerDx, layerDy), color))
            continue;
        if (scales.w > 1.0f)
        {
            const uint packedGlint = uint(scales.w);
            glints += weight * float4(1.0f + float(packedGlint & 15u) * (2.0f / 15.0f),
                float((packedGlint >> 4u) & 255u) * (40.0f / 255.0f),
                float((packedGlint >> 12u) & 63u) * (0.3f / 63.0f),
                float(packedGlint >> 18u) * (5.0f / 63.0f));
            glintWeight += weight;
        }
        if (hasHeight)
        {
            sampledHeight += weight * saturate(heightTexel.r);
            heightWeight += weight;
        }
        diffuse += max(color.rgb, 0.0f) * weight;
        total += weight;
        // On vanilla tiles the alpha channel is a gloss mask, not a
        // standalone perceptual roughness. Mixed PBR tiles use 1 - gloss.
        const bool legacy = s.pbrExtra.y < 0.0f;
        const bool specularEnabled = (s.materialFeatures & 2048u) != 0u;
        float layerGloss = 0.0f;
        float layerRoughness = legacy && specularEnabled ? m.roughness : 1.0f;
        float4 normalTexel;
        if (MaterialMapLevel(s, normalIndex, layerUv, NativeMapMip(normalIndex, layerDx, layerDy), normalTexel))
        {
            normal += NativeTangentNormal(normalTexel.xyz) * weight;
            layerGloss = NativeNormalOnly(normalIndex) ? 0.0f : saturate(normalTexel.a);
            if (!legacy)
                layerRoughness = 1.0f - layerGloss;
            normalTotal += weight;
        }
        float4 packed;
        if (MaterialMapLevel(s, propertiesIndex, layerUv, NativeMapMip(propertiesIndex, layerDx, layerDy), packed))
        {
            roughness += clamp(packed.r * scales.x, 0.045f, 1.0f) * weight;
            metallic += saturate(packed.g) * weight;
            ao += saturate(packed.b) * weight;
            specular += saturate(packed.a * scales.y) * weight;
        }
        else
        {
            roughness += layerRoughness * weight;
            ao += weight;
            if (legacy && specularEnabled)
                specular += m.specular * layerGloss * weight;
        }
    }
    if (total + snowWeight <= 0.001f)
        return false;
    m.paintedSnow = saturate(snowWeight / (total + snowWeight));
    if (total <= 0.001f)
        return true;
    if (heightWeight > 0.001f)
        m.surfaceHeight = float2(sampledHeight / heightWeight, saturate(heightWeight / total));
    if (glintWeight > 0.001f)
        SetNativeGlints(glints / glintWeight, glintWeight / total, m);
    m.baseColor = diffuse / total;
    m.roughness = clamp(roughness / total, 0.045f, 1.0f);
    m.metallic = metallic / total;
    m.ao = ao / total;
    m.specular = specular / total;
    if (normalTotal > 0.001f)
    {
        if (dot(tangent, tangent) > 0.5f)
        {
            normal = SafeNormal(normal, float3(0, 0, 1));
            const float3 mapped = SafeNormal(tangent * normal.x + bitangent * normal.y + m.normal * normal.z, m.normal);
            if (dot(mapped, m.geometricNormal) > 0.0f)
                m.normal = mapped;
        }
    }
    return true;
}

#include "NativeProceduralMaterials.hlsli"

void EvaluateNativeEffect(inout MaterialSample m, NativeGeometrySurface s, float3 position, float falloff,
    float2 uv, float4 vertex, float2 dx, float2 dy)
{
    if ((s.materialFeatures & 3u) != 0u && !NativeTextureReady(s.featureIndex))
    {
        m.emission = 0.0f;
        m.sheetOpacity = 0.0f;
        m.blendCode = 0u;
        return;
    }
    if (s.pbrExtra.y > 0.5f)
    {
        const float3 relative = (position - s.pbrCoat.xyz) * s.pbrCoat.w;
        const bool planar = (s.flags & kGeometryHasNormal) != 0u;
        const float2 projected = NativeEffectProjection(relative, m.normal, planar);
        dx = (NativeEffectProjection(relative + m.footprint.dx * s.pbrCoat.w, m.normal, planar) - projected) * s.uvTransform.xy;
        dy = (NativeEffectProjection(relative + m.footprint.dy * s.pbrCoat.w, m.normal, planar) - projected) * s.uvTransform.xy;
        uv = projected * s.uvTransform.xy + s.uvTransform.zw;
    }
    float4 texel = 1.0f;
    if (s.pbrScales.y < 0.5f)
    {
        if (!SampleSourceDiffuseLevel(s, uv, NativeMapMip(s.materialIndex, dx, dy), texel))
        {
            m.sheetOpacity = 0.0f;
            m.blendCode = 0u;
            return;
        }
    }
    if (s.pbrExtra.z < 0.5f) vertex.rgb = 1.0f;
    const float base = NativeEffectBaseAlpha(s, texel.a, vertex.a, falloff);
    const float4 tint = float4(vertex.rgb * UnpackRGBA(s.materialTint).rgb, base * s.pbrScales.w);
    const float4 shaded = NativeEffectColor(texel, tint, s.featureIndex, s.materialFeatures & 1u);
    m.emission = max(shaded.rgb * s.pbrScales.x, 0.0f);
    if (m.blendCode == 1u) m.emission *= falloff;
    if (Ambient.w < 0.5f && s.pbrFuzz.x > 0.0f)
    {
        if (s.pbrFuzz.y > 0.5f)
            m.effectLighting = s.pbrFuzz.x;
        else if (s.pbrFuzz.z > 0.5f)
            m.emission *= lerp(1.0f.xxx, max(Ambient.rgb, 0.0f), s.pbrFuzz.x);
    }
    m.sheetOpacity = saturate(tint.a);
    m.effectSoftDepth = s.pbrScales.z;
    if (m.effectSoftDepth > 0.0f)
    {
        m.sheetOpacity = base;
        m.effectProperty = s.pbrScales.w;
        m.effectAlphaTest = s.translucencyAlpha >> 16u;
        m.effectDiscard = NativeSoftDiscardEnabled(s, m.blendCode);
        // A shader-visible texture index fits in 20 bits. Reserve zero for
        // regular opacity, leaving 11 bits for the grayscale coordinate.
        if ((s.materialFeatures & 2u) != 0u)
            m.effectPaletteKey = 0x80000000u | (uint(round(saturate(texel.a) * 2047.0f)) << 20u) | s.featureIndex;
    }
    else if ((s.materialFeatures & 2u) != 0u)
        m.sheetOpacity = NativeEffectPaletteAlpha(s.featureIndex, texel.a, m.sheetOpacity);
    m.additiveEffect = (s.translucency & 255u) == 5u;
    m.baseColor = 0.0f;
    m.specular = 0.0f;
}

// Budget fallback for actors without an admitted extruded shell range.
void ApplyActorFur(inout MaterialSample m, NativeGeometrySurface s, NativeUvTriangle tri,
    float2 uv, float2 dx, float2 dy, float3 view, float rayDistance, bool primary)
{
    const uint index = s.landDiffuse[4];
    if (!NativeTextureReady(index)) return;
    const float4 shape = UnpackRGBA(s.landHeight[4]) * float4(6.0f, 2.0f, 1.0f, 1.0f);
    const uint params = s.landWeightOffset;
    const float start = float(params & 2047u) * (8000.0f / 2047.0f);
    const float end = float((params >> 11u) & 2047u) * (8000.0f / 2047.0f);
    const float minPixels = float(params >> 27u) * (16.0f / 31.0f);
    const float pixels = shape.x * float(Size.y) * 0.5f * length(UnjitteredViewProjection[1].xyz) / max(rayDistance, 1.0f);
    const float density = saturate((end - rayDistance) / max(end - start, 1.0f)) *
        (minPixels > 0.0f ? saturate(pixels / minPixels) : 1.0f);
    const float3 n = cross(tri.e1, tri.e2);
    const float area2 = dot(n, n);
    if (density <= 0.0f || !isfinite(area2) || area2 <= 1e-12f) return;
    const float3 dual1 = cross(tri.e2, n) / area2;
    const float3 dual2 = cross(n, tri.e1) / area2;
    const float root = float((s.translucencyAlpha >> 17u) & 127u) / 127.0f;
    const float color = float(s.translucencyAlpha >> 24u) / 255.0f;
    const uint budget = min(((params >> 22u) & 31u) + 1u, primary ? 32u : 2u);
    const float layers = clamp(pixels, 1.0f, float(budget));
    const uint count = uint(ceil(layers));
    const float mip = NativeMapMip(index, dx, dy);
    const float invCos = rcp(max(dot(view, m.geometricNormal), 0.15f));
    float3 accumulated = 0.0f;
    float remaining = 1.0f;
    [loop] for (uint i = 0u; i < count && remaining > 0.005f; ++i)
    {
        const float h = (float(count - i) - 0.5f) / float(count);
        float3 lift = m.geometricNormal * (shape.x * h);
        lift.z -= min(shape.y * h * h, shape.x * h);
        const float3 shift = view * (dot(lift, m.geometricNormal) * invCos) - lift;
        const float2 offset = dot(shift, dual1) * tri.uv1 + dot(shift, dual2) * tri.uv2;
        float4 shell;
        if (!all(isfinite(offset)) || !MaterialMapLevel(s, index, uv + offset, mip, shell)) return;
        const float threshold = lerp(shape.z, shape.w, h);
        const float alpha = smoothstep(threshold - 0.02f, threshold + 0.02f, shell.a) * saturate(shell.a * 255.0f);
        const float coverage = alpha * (i == 0u ? layers - float(count - 1u) : 1.0f);
        accumulated += remaining * coverage * lerp(m.baseColor, shell.rgb, color) * lerp(root, 1.0f, h);
        remaining *= 1.0f - coverage;
    }
    m.baseColor = lerp(m.baseColor, accumulated + remaining * m.baseColor, density);
    m.parallaxPixels = max(m.parallaxPixels, pixels * density * (1.0f - remaining));
}

float2 NativeMembraneUV(float3 normal, float3 view)
{
    const float3 right = SafeNormal(cross(view, float3(0, 0, 1)), float3(1, 0, 0));
    return 0.5f + 0.5f * float2(dot(normal, right), dot(normal, cross(view, right)));
}

void ApplyActorMembrane(inout MaterialSample m, NativeGeometrySurface s, float2 uv, float3 view,
    float2 dx, float2 dy, float3 p, NativeRayDifferential rayPath)
{
    const uint flags = s.landProperties[3];
    if (m.kind == MaterialLandscape || flags == 0xffffffffu) return;
    const float4 fill = asfloat(uint4(s.landHeight[0], s.landHeight[1], s.landHeight[2], s.landHeight[3])), rim = s.landPbrScales[4];
    if (fill.a <= 0.0f && rim.a <= 0.0f) return;
    const float4 transform = asfloat(uint4(s.landNormal[0], s.landNormal[1], s.landNormal[2], s.landNormal[3]));
    const float angle = saturate(abs(dot(m.normal, view)));
    float2 layerUV = uv, layerDx = dx, layerDy = dy;
    if ((flags & 8u) != 0u)
    {
        const float invRange = NativeCameraInvRange(p);
        const float3 vx = SafeNormal(view - (rayPath.secondary ? rayPath.directionX : m.footprint.dx * invRange), view);
        const float3 vy = SafeNormal(view - (rayPath.secondary ? rayPath.directionY : m.footprint.dy * invRange), view);
        layerUV = NativeMembraneUV(m.normal, view);
        layerDx = NativeMembraneUV(SafeNormal(m.normal + m.footprint.normalX, m.normal), vx) - layerUV;
        layerDy = NativeMembraneUV(SafeNormal(m.normal + m.footprint.normalY, m.normal), vy) - layerUV;
    }
    layerUV = layerUV * transform.xy + transform.zw;
    s.clampMode = s.landProperties[4];
    float4 mask = 1.0f;
    if (s.landProperties[2] != 0xffffffffu)
        if (!MaterialMapLevel(s, s.landProperties[2], uv, NativeMapMip(s.landProperties[2], dx, dy), mask)) return;
    float4 texel = 1.0f;
    if (s.landProperties[0] != 0xffffffffu)
        if (!MaterialMapLevel(s, s.landProperties[0], layerUV, NativeMapMip(s.landProperties[0], layerDx * transform.xy, layerDy * transform.xy), texel)) return;
    if ((flags & 4u) != 0u) texel.a = 1.0f;
    const float4 layer = NativeEffectColor(texel, fill, s.landProperties[1], flags & 3u);
    const float edge = pow(1.0f - angle, max(asfloat(s.landNormal[4]), 0.001f));
    m.emission += max(0.0f, layer.rgb * saturate(layer.a) + rim.rgb * rim.a * edge * edge) * saturate(mask.a);
}

#include "NativeSkin.hlsli"
#include "NativeWetSurfaces.hlsli"

MaterialSample EvaluateMaterial(PrimaryPayload hit, float3 view, float3 worldPosition, bool primary, bool allowParallax, uint2 pixel, NativeRayDifferential rayPath)
{
    MaterialSample m = (MaterialSample)0;
    m.baseColor = 0.5f;
    m.hairIndirect = 1.0f;
    m.specularTint = 1.0f;
    m.reliefIndex = 0xffffffffu;
    m.roughness = 0.72f;
    m.film = WetnessEffects::InitSurfaceWetnessState(float3(0, 0, 1), 1.0f);
    m.skinResponse = 1.0f;
    m.ao = 1.0f;
    m.specular = 0.04f;
    m.ior = 1.0f;
    m.thinSpecular = 1.0f;
    m.skyExposure = -1.0f;
    m.surfaceHeight = float2(0.5f, 0.0f);
    m.sheetOpacity = 1.0f;
    m.coatRoughness = 0.25f;
    m.coatSpecular = 0.04f;
    m.fuzzColor = 0.5f;
    m.fuzzRoughness = 0.72f;
    m.subsurfaceBalance = 1.0f;
    m.coatColor = 1.0f;
    m.scatterColor = 0.5f;
    // Position, attributes and terrain weights refer to the same hit. Resolve
    // the part and its index triplet once, even when no UVs are available.
    NativeGeometrySurface s;
    uint primitive, firstVertex, indexBuffer;
    uint3 indices = 0u;
    const bool resolved = ResolveSurface(hit, s, primitive, firstVertex, indexBuffer);
    bool indexed = false;
    if (resolved)
        indexed = LoadTriangleIndices(s, primitive, indexBuffer, 0u, indices);
    float3 geometric = 0.0f, edge1 = 0.0f, edge2 = 0.0f;
    bool validTriangle = false;
    if (indexed)
        validTriangle = GeometricFrame(s, indices, geometric, edge1, edge2);
    if (validTriangle)
        m.footprint = NativeHitFootprint(worldPosition, -view, hit.distance, edge1, edge2, rayPath);
    m.geometricNormal = validTriangle ? geometric : view;
    if (dot(m.geometricNormal, view) < 0.0f)
        m.geometricNormal = -m.geometricNormal;
    m.normal = m.geometricNormal;
    uint4 a, b, c;
    float3 w;
    float4 chart;
    bool hasAttributes = false;
    const bool generatedUV = s.materialKind == MaterialEffect && (s.pbrExtra.y > 0.5f || s.pbrScales.y > 0.5f);
    if (indexed && ((s.flags & kGeometryHasUV) != 0u || generatedUV))
        hasAttributes = LoadAttributes(hit, s, indices, firstVertex, a, b, c, w, chart);
    if (!hasAttributes)
    {
        if (resolved)
        {
            m.kind = s.materialKind;
            if (m.kind == MaterialLandscape)
                m.paintedSnow = float(uint(s.pbrExtra.x) & 1u);
            if (m.kind != MaterialLandscape && s.emissionIndex == 0xffffffffu && s.landPbrScales[0].w > 0.0f)
                m.emission = s.landPbrScales[0].rgb;
            if (m.kind == MaterialWater)
                ApplyWaterMaterial(m, s, worldPosition, hit.distance, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f);
            else if (m.kind == MaterialEffect)
            {
                m.blendCode = (s.translucencyAlpha >> 8u) & 255u;
                if (s.pbrExtra.y > 0.5f || s.pbrScales.y > 0.5f)
                {
                    const float mask = s.pbrExtra.x > 0.5f ?
                        NativeEffectAngularMask(s.pbrSubsurface, worldPosition - PositionAdjust.xyz, m.normal) : 1.0f;
                    EvaluateNativeEffect(m, s, worldPosition, mask, float2(0, 0), float4(1, 1, 1, 1), 0.0f, 0.0f);
                }
                else
                {
                    m.blendCode = 0u;
                    m.sheetOpacity = 0.0f;
                    m.emission = 0.0f;
                }
            }
            else
            {
                if ((s.translucency & 255u) == 6u)
                    m.sheetOpacity = float(s.translucencyAlpha & 255u) / 255.0f;
                m.sheetRefraction = float(s.materialFeatures >> 24u) / 255.0f;
                ApplyNativeWinter(m, s, hit, worldPosition, 1.0f, m.geometricNormal);
                m.glintWeight = 0.0f; // No usable UV chart.
                ApplyNativeWetSurface(m, s, hit, worldPosition, m.geometricNormal,
                    0.0f, 0.0f, 0.0f, primary);
            }
        }
        return m;
    }
    m.kind = s.materialKind;
    m.blendCode = (s.translucencyAlpha >> 8u) & 255u;
    const float2 raw1 = UnpackUV(b.x) - UnpackUV(a.x), raw2 = UnpackUV(c.x) - UnpackUV(a.x);
    NativeUvTriangle uvTriangle;
    uvTriangle.e1 = edge1;
    uvTriangle.e2 = edge2;
    uvTriangle.uv1 = NativeChartUV(raw1, raw2, chart.xy);
    uvTriangle.uv2 = NativeChartUV(raw1, raw2, chart.zw);
    float2 meshDx, meshDy;
    NativeUvFootprint(uvTriangle, m.footprint, meshDx, meshDy);
    if (m.kind == MaterialWater)
    {
        const float2 uv0 = UnpackUV(a.x), uv1 = UnpackUV(b.x), uv2 = UnpackUV(c.x);
        float3 waterT = 0.0f, waterB = 0.0f;
        if (validTriangle && (s.materialFeatures & 8u) != 0u &&
            !DeriveUvFrame(uvTriangle, m.geometricNormal, waterT, waterB)) waterT = waterB = 0.0f;
        ApplyWaterMaterial(m, s, worldPosition, hit.distance, uv0 * w.x + uv1 * w.y + uv2 * w.z, waterT, waterB, meshDx, meshDy);
        return m;
    }
    if (m.kind == MaterialPBR)
        m.specular = saturate(s.pbrScales.y);
    else
    {
        m.roughness = clamp(float(s.materialGloss & 65535u) / 65535.0f, 0.045f, 1.0f);
        m.specular = float(s.materialGloss >> 16u) / 65535.0f;
    }
    // For posed model-space maps y/z pack the three skinned basis axes,
    // not the interpolated mesh normal and UV tangent.
    const bool modelSpace = (s.materialFeatures & 128u) != 0u;
    const bool posedModel = modelSpace && (s.flags & kGeometryModelPalette) != 0u;
    float3 smoothNormal;
    if (!posedModel && (s.flags & kGeometryHasNormal) != 0u && InterpolatedNormal(s, a, b, c, w, smoothNormal))
    {
        m.normal = dot(smoothNormal, m.geometricNormal) < 0.0f ? -smoothNormal : smoothNormal;
        if (m.kind != MaterialEffect)
        {
            m.footprint.normalX = NativeNeighborNormal(s, a, b, c, w, NativeChartDelta(chart, m.footprint.bx), smoothNormal, m.normal);
            m.footprint.normalY = NativeNeighborNormal(s, a, b, c, w, NativeChartDelta(chart, m.footprint.by), smoothNormal, m.normal);
        }
    }
    const float3 projectionNormal = m.normal;
    float2 uv = (UnpackUV(a.x) * w.x + UnpackUV(b.x) * w.y + UnpackUV(c.x) * w.z) * s.uvTransform.xy + s.uvTransform.zw;
    if (m.kind == MaterialEffect)
    {
        const float4 vertex = (s.flags & kGeometryHasColor) != 0u ?
            UnpackRGBA(a.w) * w.x + UnpackRGBA(b.w) * w.y + UnpackRGBA(c.w) * w.z : 1.0f;
        const float mask = NativeEffectMask(s, a, b, c, w, worldPosition, m.geometricNormal, edge1, edge2);
        EvaluateNativeEffect(m, s, worldPosition, mask, uv, vertex, meshDx * s.uvTransform.xy, meshDy * s.uvTransform.xy);
        return m;
    }
    const bool tangentValid = !posedModel && (s.flags & (kGeometryHasTangent | kGeometryHasHandedness)) == (kGeometryHasTangent | kGeometryHasHandedness) &&
        all(((uint3(a.z, b.z, c.z) >> 24u) == 0u) | ((uint3(a.z, b.z, c.z) >> 24u) == 255u));
    float3 tangent = 0.0f, bitangent = 0.0f;
    if (tangentValid)
    {
        const float3 local = (UnpackRGBA(a.z).xyz * w.x + UnpackRGBA(b.z).xyz * w.y + UnpackRGBA(c.z).xyz * w.z) * 2.0f - 1.0f;
        const float3 world = TransformEdge(s, local);
        tangent = SafeNormal(world - m.normal * dot(world, m.normal), 0.0f);
        const float handedness = dot(float3(UnpackRGBA(a.z).w, UnpackRGBA(b.z).w, UnpackRGBA(c.z).w), w) > 0.5f ? 1.0f : -1.0f;
        const float transformSign = dot(s.row0.xyz, cross(s.row1.xyz, s.row2.xyz)) < 0.0f ? -1.0f : 1.0f;
        bitangent = cross(m.normal, tangent) * (handedness * transformSign);
    }
    const float2 originalUv = uv;
    const bool parallax = allowParallax && s.heightIndex != 0xffffffffu &&
        (m.kind == MaterialComplex ? MaterialOptions.x != 0u :
            (MaterialOptions.y != 0u && (m.kind == MaterialParallax || m.kind == MaterialPBR)));
    const bool missingFrame = dot(tangent, tangent) < 0.5f &&
        (s.normalIndex != 0xffffffffu || m.kind == MaterialLandscape || m.kind == MaterialHair || m.kind == MaterialSkin ||
         m.kind == MaterialPBR || (s.flags & kGeometryHasProjection) != 0u);
    float materialMip = 0.0f;
    const bool terrainRelief = allowParallax && m.kind == MaterialLandscape &&
        (s.pbrExtra.y >= 0.0f ? MaterialOptions.y != 0u : MaterialOptions.z != 0u);
    uvTriangle.uv1 *= s.uvTransform.xy;
    uvTriangle.uv2 *= s.uvTransform.xy;
    const bool hasTriangle = validTriangle &&
        all(isfinite(uvTriangle.uv1)) && all(isfinite(uvTriangle.uv2));
    const bool canDisplace = hasTriangle && m.footprint.valid && (s.flags & kGeometryAlphaBaked) == 0u;
    if (hasTriangle)
    {
        if (missingFrame && !DeriveUvFrame(uvTriangle, m.normal, tangent, bitangent))
            tangent = bitangent = 0.0f;
        if (parallax && canDisplace)
        {
            float3 reliefView = view;
            if (m.kind == MaterialPBR && (s.materialFeatures & 16384u) != 0u)
            {
                const float f = sqrt(saturate(s.pbrScales.w));
                float4 coatMask;
                float strength = s.pbrCoat.w;
                float2 coatDx, coatDy;
                NativeUvFootprint(uvTriangle, m.footprint, coatDx, coatDy);
                if (MaterialMapLevel(s, s.featureIndex, originalUv, NativeMapMip(s.featureIndex, coatDx, coatDy), coatMask))
                    strength *= coatMask.a;
                const float eta = lerp(1.0f, (1.0f - f) / (1.0f + f), saturate(strength));
                // The outer surface is sampled before the inner UV is displaced.
                const uint entryMap = (s.materialFeatures & 4096u) != 0u ? s.feature2Index : s.normalIndex;
                float3 entryNormal = m.normal;
                float4 entry;
                if (dot(tangent, tangent) > 0.5f &&
                    MaterialMapLevel(s, entryMap, originalUv, NativeMapMip(entryMap, coatDx, coatDy), entry))
                {
                    const float3 tn = NativeTangentNormal(entry.xyz);
                    entryNormal = SafeNormal(tangent * tn.x + bitangent * tn.y + m.normal * tn.z, m.normal);
                }
                reliefView = SafeNormal(-refract(-view, entryNormal, eta), view);
            }
            float2 contact;
            uv = MaterialParallaxUV(s, uvTriangle, uv, reliefView, m.geometricNormal, m.normal, m.footprint, materialMip, m.parallaxPixels, contact);
            if (contact.y > 0.0f) m.surfaceHeight = float2(saturate(contact.x), 1.0f);
            if ((MaterialOptions.w & 2u) != 0u && contact.y > 0.0f && DeriveUvFrame(uvTriangle, m.geometricNormal, m.reliefTangent, m.reliefBitangent))
            {
                m.reliefUv = uv;
                m.reliefHeight = contact.x;
                m.reliefScale = contact.y;
                m.reliefMip = materialMip;
                m.reliefIndex = s.heightIndex;
                m.reliefClamp = s.clampMode;
                m.reliefAlpha = s.materialFeatures & MaterialHeightAlpha;
            }
        }
    }
    // Derive the surface footprint from the same world edges as visibility.
    // The diffuse and height maps need not have the same resolution.
    float2 dx = 0.0f, dy = 0.0f;
    if (hasTriangle)
    {
        NativeUvFootprint(uvTriangle, m.footprint, dx, dy);
        materialMip = NativeMapMip(s.materialIndex, dx, dy);
    }
    m.tangent = (m.kind == MaterialHair || (m.kind == MaterialPBR && (s.materialFeatures & 16u) != 0u)) ? bitangent : tangent;
    float4 texel;
    m.treeWeight = (s.materialFeatures & 2097152u) != 0u ? 1.0f : 0.0f;
    m.pbrSurface = m.kind == MaterialPBR || (m.kind == MaterialLandscape && s.pbrExtra.y >= 0.0f);
    const bool landscape = m.kind == MaterialLandscape && EvaluateLandscapeLayers(indices - firstVertex, w, s, uv, tangent, bitangent, uvTriangle, terrainRelief && canDisplace, view, m);
    if (!landscape && m.kind == MaterialLandscape)
        m.paintedSnow = float(uint(s.pbrExtra.x) & 1u);
    float textureAlpha = 1.0f;
    if (!landscape && SampleSourceDiffuseLevel(s, uv, materialMip, texel))
    {
        m.baseColor = max(texel.rgb, 0.0f);
        textureAlpha = saturate(texel.a);
    }
    const bool furShell = (s.flags & kGeometryFurShell) != 0u;
    if (furShell)
    {
        // The any-hit shader already evaluated strand coverage and root cuts.
        // Apply the authored shell color before vertex, skin and material tint.
        const float3 layer = UnpackRGBA(s.landWeightOffset).xyz;
        const float2 shellUV = NativeFurUv(originalUv, layer.x, layer.z);
        float4 shell;
        const float contraction = 1.0f - saturate(layer.z * 0.7f * layer.x);
        if (MaterialMapLevel(s, s.landDiffuse[4], shellUV, NativeMapMip(s.landDiffuse[4], dx * contraction, dy * contraction), shell))
            m.baseColor = lerp(m.baseColor, max(shell.rgb, 0.0f), float(s.translucencyAlpha >> 24u) / 255.0f);
        const float root = float((s.translucencyAlpha >> 17u) & 127u) / 127.0f;
        const float facing = saturate(dot(view, m.normal));
        m.baseColor *= lerp(1.0f, lerp(root, 1.0f, layer.x), smoothstep(0.0f, 0.5f, facing)) * (1.0f - 0.5f * layer.z);
    }
    const bool useVertexColor = (s.materialFeatures & 1024u) != 0u && (s.flags & kGeometryHasColor) != 0u;
    const float3 vertexColor = useVertexColor ?
        UnpackRGBA(a.w).rgb * w.x + UnpackRGBA(b.w).rgb * w.y + UnpackRGBA(c.w).rgb * w.z : 1.0f;
    const float3 tint = UnpackRGBA(s.materialTint).rgb;
    float3 pbrTint = NativeDecodeColor(vertexColor);
    if (m.kind == MaterialLandscape && s.pbrExtra.y < 0.0f)
        pbrTint /= max(max(pbrTint.r, max(pbrTint.g, pbrTint.b)), 1e-6f);
    if (m.pbrSurface)
    {
        if (m.kind == MaterialPBR && s.landPbrScales[3].y > 1.1f)
            SetNativeGlints(s.landPbrScales[3], 1.0f, m);
        const float3 linearVertex = pow(abs(vertexColor), 2.2f);
        pbrTint = PBR::ApplyVertexAOStrength(linearVertex, saturate(m.kind == MaterialLandscape ? s.pbrExtra.y : s.landPbrScales[2].w));
    }
    if ((s.materialFeatures & 524288u) != 0u && m.kind == MaterialSkin)
    {
        // FaceGen's tint/detail equation runs on authored colors. Keep
        // the original albedo while each optional texture streams in.
        float3 authored = pow(abs(m.baseColor), 1.0f / 1.6f);
        if (MaterialMapLevel(s, s.landDiffuse[1], uv, NativeMapMip(s.landDiffuse[1], dx, dy), texel))
            authored *= lerp(texel.rgb * 2.0f, 1.0f, saturate(authored));
        if (MaterialMapLevel(s, s.landDiffuse[2], uv, NativeMapMip(s.landDiffuse[2], dx, dy), texel))
            authored *= (texel.rgb + float3(1, 0, 1) / 255.0f) * 3.984375f;
        m.baseColor = pow(abs(authored), 1.6f) * pbrTint;
    }
    else if ((s.materialFeatures & 32u) != 0u)
    {
        const float3 authored = pow(abs(m.baseColor), 1.0f / 1.6f);
        m.baseColor = pow(abs(authored * lerp(tint * 2.0f, 1.0f, saturate(authored)) * float3(1.01171875f, 0.99609375f, 1.01171875f)), 1.6f) * pbrTint;
    }
    else if ((s.materialFeatures & 64u) != 0u)
        m.baseColor *= lerp(1.0f, NativeDecodeColor(tint), vertexColor.g);
    else
        m.baseColor *= pbrTint;
    const bool hasSpecular = (s.materialFeatures & 2048u) != 0u;
    float nativeSpecularMask = 0.0f;
    if (!landscape && modelSpace && MaterialMapLevel(s, s.normalIndex, uv, NativeMapMip(s.normalIndex, dx, dy), texel))
    {
        // Model-space normals are stored XZY. Their gloss lives in a separate map.
        const float3 localNormal = texel.xzy * 2.0f - 1.0f;
        float3 mapped = localNormal;
        if (posedModel)
        {
            const bool valid = all((uint3(a.z, b.z, c.z) & 0x80000000u) != 0u);
            mapped = valid ? PoseModelNormal(a.yz, localNormal) * w.x + PoseModelNormal(b.yz, localNormal) * w.y +
                PoseModelNormal(c.yz, localNormal) * w.z : m.normal;
        }
        mapped = SafeNormal(mapped, m.normal);
        if (dot(mapped, m.geometricNormal) > 0.0f)
            m.normal = mapped;
        if (m.kind != MaterialLandscape && MaterialMapLevel(s, s.landDiffuse[0], uv, NativeMapMip(s.landDiffuse[0], dx, dy), texel))
            nativeSpecularMask = saturate(texel.r);
    }
    else if (!landscape && !modelSpace && dot(tangent, tangent) > 0.5f && MaterialMapLevel(s, s.normalIndex, uv, NativeMapMip(s.normalIndex, dx, dy), texel))
    {
        nativeSpecularMask = texel.a;
        const float3 tn = NativeTangentNormal(texel.xyz);
        const float3 mapped = SafeNormal(tangent * tn.x + bitangent * tn.y + m.normal * tn.z, m.normal);
        if (dot(mapped, m.geometricNormal) > 0.0f)
            m.normal = mapped;
    }
    const bool useFresnel = FresnelBase.x > 0.0f;
    if (m.kind != MaterialPBR && m.kind != MaterialLandscape)
    {
        const float gloss = hasSpecular ? saturate(nativeSpecularMask) : 0.0f;
        const float4 spec = s.landPbrScales[1];
        m.specularTint = spec.w > 0.0f ? saturate(spec.rgb) : 1.0f;
        if (!hasSpecular) m.roughness = 1.0f;
        if (useFresnel)
        {
            const float3 f0 = max(FresnelBase.y, saturate(gloss * spec.rgb * spec.w / 3.14159265f) * FresnelBase.z);
            m.specular = saturate(max(f0.r, max(f0.g, f0.b)));
            m.specularTint = saturate(f0 / max(m.specular, 1e-6f));
            if (hasSpecular)
                m.roughness = lerp(m.roughness, (1.0f - gloss) * (1.0f - gloss), saturate(FresnelBase.w * (1.0f - gloss)));
        }
        else
            m.specular *= gloss;
    }
    if (!landscape && m.kind == MaterialLandscape && !m.pbrSurface)
        m.specular *= hasSpecular ? nativeSpecularMask : 0.0f;
    if (!landscape && m.pbrSurface &&
        MaterialMapLevel(s, s.propertiesIndex, uv, NativeMapMip(s.propertiesIndex, dx, dy), texel))
    {
        m.roughness = clamp(texel.r * s.pbrScales.x, 0.045f, 1.0f);
        m.metallic = saturate(texel.g);
        m.ao = saturate(texel.b);
        m.specular = saturate(texel.a * s.pbrScales.y);
    }
    else if (m.kind == MaterialEye || m.kind == MaterialComplex)
    {
        // With no authored mask, Lighting.hlsl modulates the environment by gloss.
        const bool maskReady = MaterialMapLevel(s, s.propertiesIndex, uv, NativeMapMip(s.propertiesIndex, dx, dy), texel);
        const float mask = maskReady ? texel.r : nativeSpecularMask;
        if (m.kind == MaterialEye)
            nativeSpecularMask = saturate(mask);
        else
        {
            const float strength = saturate(mask * s.pbrExtra.x);
            m.environmentMask = strength;
            float4 coarse;
            const bool complexMask = MaterialOptions.x != 0u && maskReady && texel.g > NativeHeightMaskEpsilon &&
                MaterialMapLevel(s, s.propertiesIndex, uv, 15.0f, coarse) && IsNativeComplexMask(coarse);
            float environmentF0 = useFresnel ? FresnelEnvironment.y : 1.0f;
            if (complexMask)
            {
                m.roughness = 1.0f - saturate(texel.g);
                m.metallic = saturate(texel.b);
                environmentF0 = useFresnel ? FresnelEnvironment.z : 1.0f;
            }
            const float3 f0 = lerp(m.specular * m.specularTint, saturate(environmentF0.xxx), strength);
            m.specular = max(f0.r, max(f0.g, f0.b));
            m.specularTint = f0 / max(m.specular, 1e-6f);
        }
    }
    if ((s.materialFeatures & 1048576u) != 0u && dot(tangent, tangent) > 0.5f)
    {
        const uint innerLayer = s.landDiffuse[3];
        const float4 params = s.pbrCoat;
        float4 layer;
        if (MaterialMapLevel(s, innerLayer, uv, NativeMapMip(innerLayer, dx, dy), layer))
        {
            const float3 viewTS = float3(dot(view, tangent), dot(view, bitangent), dot(view, m.geometricNormal));
            const float3 mappedTS = float3(dot(m.normal, tangent), dot(m.normal, bitangent), dot(m.normal, m.geometricNormal));
            const float3 refractor = lerp(float3(0, 0, 1), mappedTS, params.y);
            const float3 projected = reflect(-viewTS, refractor);
            const float2 innerUv = uv * params.zw + projected.xy * (params.x * layer.a / (1024.0f * max(abs(projected.z), 0.001f)));
            if (MaterialMapLevel(s, innerLayer, innerUv, NativeMapMip(innerLayer, dx * params.zw, dy * params.zw), layer))
                m.baseColor = lerp(m.baseColor, layer.rgb, saturate(dot(view, m.normal)) * (1.0f - textureAlpha));
        }
    }
    const bool authoredEmission = m.kind != MaterialLandscape && s.landPbrScales[0].w > 0.0f;
    if (MaterialMapLevel(s, s.emissionIndex, uv, NativeMapMip(s.emissionIndex, dx, dy), texel))
        m.emission = max(texel.rgb, 0.0f) * (authoredEmission ? s.landPbrScales[0].rgb : 1.0f) *
            (m.kind == MaterialPBR ? pbrTint : 1.0f);
    else if (authoredEmission && s.emissionIndex == 0xffffffffu)
        m.emission = s.landPbrScales[0].rgb;
    m.scatterColor = m.baseColor;
    m.coatNormal = m.normal;
    m.fuzzColor = m.baseColor;
    m.fuzzRoughness = m.roughness;
    m.hair = m.kind == MaterialHair && (s.materialFeatures & 262144u) != 0u;
    if (m.kind == MaterialPBR)
    {
        const uint flags = s.materialFeatures;
        m.thinSurface = (flags & (8u | 65536u)) != 0u || (m.treeWeight > 0.0f && (flags & 1u) != 0u);
        if (m.thinSurface)
        {
            const float4 thin = s.landPbrScales[2];
            const bool backFace = validTriangle && dot(geometric, view) < 0.0f;
            m.thinSpecular = saturate(backFace ? thin.y : thin.x);
            if (backFace) m.roughness = clamp(m.roughness * thin.z, 0.045f, 1.0f);
        }
        if ((flags & 1u) != 0u)
        {
            m.scatterColor = s.pbrSubsurface.rgb;
            float thickness = s.pbrSubsurface.a;
            if (MaterialMapLevel(s, s.featureIndex, uv, NativeMapMip(s.featureIndex, dx, dy), texel))
            {
                m.scatterColor *= texel.rgb * pbrTint;
                thickness *= texel.a;
            }
            else if (m.thinSurface)
                m.scatterColor *= m.baseColor * (1.0f - m.metallic);
            m.subsurfaceShare = 1.0f - saturate(thickness);
            m.subsurfaceBalance = saturate(s.pbrExtra.z);
        }
        if ((flags & 2u) != 0u)
        {
            m.coatColor = s.pbrCoat.rgb;
            m.coat = s.pbrCoat.a;
            m.coatSpecular = s.pbrScales.w;
            m.coatRoughness = s.pbrExtra.x;
            if (MaterialMapLevel(s, s.featureIndex, originalUv, NativeMapMip(s.featureIndex, dx, dy), texel))
            {
                m.coatColor *= texel.rgb;
                m.coat *= texel.a;
            }
            m.coloredCoat = (flags & 8192u) != 0u;
            if (!m.coloredCoat)
                m.coatColor = 1.0f;
            const float2 coatUv = (flags & 16384u) != 0u ? originalUv : uv;
            if (MaterialMapLevel(s, s.feature2Index, coatUv, NativeMapMip(s.feature2Index, dx, dy), texel))
            {
                m.coatRoughness *= texel.a;
                if ((flags & 4096u) != 0u && dot(tangent, tangent) > 0.5f)
                {
                    const float3 tn = NativeTangentNormal(texel.xyz);
                    const float3 mapped = SafeNormal(tangent * tn.x + bitangent * tn.y + m.normal * tn.z, m.normal);
                    if (dot(mapped, m.geometricNormal) > 0.0f)
                        m.coatNormal = mapped;
                }
            }
            m.coatRoughness = clamp(m.coatRoughness, 0.045f, 1.0f);
        }
        if ((flags & 4u) != 0u)
        {
            m.fuzzColor = s.pbrFuzz.rgb;
            m.fuzz = s.pbrFuzz.a;
            m.fuzzRoughness = s.pbrExtra.y < 0.0f ? m.roughness : s.pbrExtra.y;
            if (MaterialMapLevel(s, s.feature2Index, uv, NativeMapMip(s.feature2Index, dx, dy), texel))
            {
                m.fuzzColor *= texel.rgb;
                m.fuzz *= texel.a;
            }
            if ((flags & 32768u) != 0u && MaterialMapLevel(s, s.heightIndex, uv, NativeMapMip(s.heightIndex, dx, dy), texel))
                m.fuzzRoughness = saturate(texel.g);
        }
        // Thin scattering is a lighting term. Visibility stays with alpha coverage.
        m.hair = (flags & 16u) != 0u;
        if (m.hair)
        {
            m.hairGloss = max(2.0f, 2.0f / max(pow(m.roughness, 4.0f), 1e-5f) - 2.0f);
            m.hairMode = m.hairSpecular = m.hairDiffuse = 1.0f;
            m.hairTransmission = 1.0f;
            m.hairAbsorption = -log(clamp(m.baseColor, 0.02f, 0.999f));
        }
    }
    if (m.kind == MaterialSkin && (s.materialFeatures & 131072u) != 0u)
        EvaluateNativeSkin(m, s, uv, dx, dy, tangent, bitangent, view, worldPosition.z, hasSpecular ? nativeSpecularMask : 0.0f);
    else if (m.kind == MaterialHair && m.hair)
    {
        m.hairGloss = s.pbrScales.x;
        m.hairSpecular = s.pbrScales.y;
        m.hairDiffuse = s.pbrScales.z;
        m.hairMode = s.pbrScales.w;
        m.hairIndirect = s.pbrCoat.zy;
        m.hairTransmission = s.pbrExtra.w;
        m.roughness = m.hairMode > 0.5f ? 1.0f : pow(2.0f / (2.0f + m.hairGloss * 0.75f), 0.25f);
        m.specular = 0.0465f;
        m.specularTint = 1.0f;
        const float luminance = dot(m.baseColor, float3(0.2126f, 0.7152f, 0.0722f));
        m.baseColor = max(lerp(luminance.xxx, m.baseColor, s.pbrExtra.z) * s.pbrCoat.x, 0.0f);
        if (MaterialMapLevel(s, s.feature2Index, uv, NativeMapMip(s.feature2Index, dx, dy), texel))
        {
            uint width, height;
            DiffuseTextures[NonUniformResourceIndex(s.feature2Index)].GetDimensions(width, height);
            if (width > 32u && height > 32u && any(texel.xy > 0.0f))
                m.tangent = SafeNormal(tangent * (2.0f * texel.x - 1.0f) + bitangent * (2.0f * texel.y - 1.0f), bitangent);
        }
        if (m.hairMode < 0.5f && MaterialMapLevel(s, s.featureIndex, uv, NativeMapMip(s.featureIndex, dx, dy), texel))
        {
            m.hairShift = s.pbrExtra.x + texel.r - 0.5f;
            m.hairShift2 = s.pbrExtra.y + texel.r - 0.5f;
        }
        m.hairAbsorption = -log(clamp(m.baseColor, 0.02f, 0.999f));
    }
    else if (m.kind == MaterialEye)
    {
        if ((s.flags & kGeometryHasEye) != 0u)
        {
            if ((s.flags & kGeometryPosedAttributes) != 0u)
                m.normal = projectionNormal;
            else if (hasTriangle && abs(chart.x * chart.w - chart.y * chart.z) > 1e-8f)
            {
                // Eye selectors and w belong to the original vertices. Undo
                // the alpha-bake subdivision before deriving their positions.
                const float invDet = rcp(chart.x * chart.w - chart.y * chart.z);
                const float3 source1 = (edge1 * chart.w - edge2 * chart.y) * invDet;
                const float3 source2 = (edge2 * chart.x - edge1 * chart.z) * invDet;
                const float3 left = float3(dot(s.row0, s.pbrSubsurface), dot(s.row1, s.pbrSubsurface), dot(s.row2, s.pbrSubsurface));
                const float3 right = float3(dot(s.row0, s.pbrCoat), dot(s.row1, s.pbrCoat), dot(s.row2, s.pbrCoat));
                const float3 selector = float3(uint3(a.y, b.y, c.y) >> 24u) / 255.0f;
                const float3 origin = worldPosition - w.y * source1 - w.z * source2;
                const float3 na = SafeNormal(origin - lerp(left, right, selector.x), m.normal);
                const float3 nb = SafeNormal(origin + source1 - lerp(left, right, selector.y), m.normal);
                const float3 nc = SafeNormal(origin + source2 - lerp(left, right, selector.z), m.normal);
                m.normal = SafeNormal(na * w.x + nb * w.y + nc * w.z, m.normal);
            }
        }
        m.roughness = 0.1f;
        m.specular = useFresnel && FresnelEnvironment.w > 0.0f ? 0.027f : saturate(0.08f * s.pbrScales.x * nativeSpecularMask);
        m.specularTint = 1.0f;
    }
    else if ((m.kind == MaterialLandscape && !landscape) || m.kind == MaterialDistant)
        m.roughness = max(m.roughness, 0.5f);
    if (!m.skinProfile && !m.hair && m.kind != MaterialLandscape && m.kind != MaterialPBR)
        m.roughness = clamp(m.roughness * (useFresnel ? FresnelEnvironment.x : 1.0f), 0.04f, 1.0f);
    const float vertexAlpha = (s.flags & kGeometryHasColor) != 0u ?
        dot(float3(UnpackRGBA(a.w).a, UnpackRGBA(b.w).a, UnpackRGBA(c.w).a), w) : 1.0f;
    m.sheetRefraction = float(s.materialFeatures >> 24u) / 255.0f;
    const uint model = s.translucency & 255u;
    m.additiveEffect = model == 5u;
    const float opacityVertex = (s.translucencyAlpha & 0x10000u) != 0u ? 1.0f : vertexAlpha;
    if (model == 6u)
        m.sheetOpacity = float(s.translucencyAlpha & 255u) / 255.0f;
    else if (model == 4u || model == 5u)
        m.sheetOpacity = saturate(textureAlpha * opacityVertex * (float(s.translucencyAlpha & 255u) / 255.0f));
    else if (model >= 1u && model <= 3u)
    {
        const float alpha = saturate(textureAlpha * opacityVertex * (float(s.translucencyAlpha & 255u) / 255.0f));
        const float reduction = float((s.translucency >> 8u) & 255u) / 255.0f;
        const float softness = float((s.translucency >> 16u) & 255u) / 255.0f;
        const float strength = float(s.translucency >> 24u) / 255.0f;
        const float coverage = alpha * (1.0f - reduction);
        const float normalView = max(abs(dot(view, m.normal)), 0.02f);
        float modeled = coverage;
        if (model == 1u)
            modeled = lerp(1.0f, coverage, pow(normalView, lerp(2.0f, 0.5f, softness)));
        else
        {
            float path = rcp(normalView);
            if (model == 3u && dot(tangent, tangent) > 0.5f && dot(bitangent, bitangent) > 0.5f)
            {
                const float surfaceView = max(abs(dot(view, m.geometricNormal)), 0.02f);
                path = (1.0f + abs(dot(view, tangent)) + abs(dot(view, bitangent))) / surfaceView;
            }
            modeled = 1.0f - pow(max(1.0f - coverage, 1e-5f), lerp(path, 1.0f, softness));
        }
        m.sheetOpacity = saturate(lerp(alpha, modeled, strength));
    }
    if (furShell)
    {
        // A surviving strand is an opaque cutout. Never trace a second
        // character through the underlying skin or an adjacent strand.
        m.sheetOpacity = 1.0f;
        m.sheetRefraction = 0.0f;
        m.transmission = m.subsurfaceShare = m.treeWeight = 0.0f;
        m.blendCode = 0u;
    }
    else if (hasTriangle && m.kind != MaterialLandscape && s.landDiffuse[4] != 0xffffffffu &&
        (s.flags & (kGeometryHasLandWeights | kGeometryFurRoot | kGeometryHasProjection)) == 0u)
        ApplyActorFur(m, s, uvTriangle, originalUv, dx, dy, view, hit.distance, primary);
    ApplyNativeWinter(m, s, hit, worldPosition, useVertexColor ? vertexAlpha : 1.0f, projectionNormal);
    if (m.kind != MaterialLandscape && (s.flags & kGeometryHasProjection) == 0u && s.landProperties[3] != 0xffffffffu)
        ApplyActorMembrane(m, s, UnpackUV(a.x) * w.x + UnpackUV(b.x) * w.y + UnpackUV(c.x) * w.z, view, meshDx, meshDy, worldPosition, rayPath);
    ApplyNativeWetSurface(m, s, hit, worldPosition, projectionNormal, uv - originalUv, dx, dy, primary);
    // The baseline uses the original, pre-displacement UV chart for glints
    // on all layers. Secondary rays transport the chart derivatives through their lobe.
    [branch] if (m.glintWeight > 0.0f)
        PrepareNativeGlints(pixel, originalUv, dx, dy, bitangent, m);
    if (SkinDiffusionMode != 0u && m.kind == MaterialSkin && !furShell && primary)
    {
        const uint amount = uint(round(saturate(textureAlpha * (m.skinProfile ? s.pbrFuzz.w : 1.0f)) * 127.0f));
        if (amount != 0u)
        {
            m.skinMask = (amount << 24u) |
                ((s.materialFeatures & (1u << 22u)) != 0u ? 0x80000000u : 0u);
        }
    }
    // Resolve the baseline fuzz layer once with the final normal and
    // coating weight. Legacy fuzz masks replace substrate specular.
    if (m.pbrSurface && !m.hair && m.fuzz > 0.0f)
    {
        m.fuzzRoughness = clamp(m.fuzzRoughness, 0.01f, 1.0f);
        m.fuzzColor = saturate(m.fuzzColor);
        const float nv = saturate(abs(dot(m.normal, view)));
        m.fuzzAlbedo = saturate(saturate(m.fuzz) * PBR::FuzzDirectionalAlbedo(nv, m.fuzzRoughness));
        m.fuzzSpecularLoss = s.pbrExtra.y < 0.0f && (s.materialFeatures & 32768u) == 0u ?
            saturate(m.fuzz) : m.fuzzAlbedo;
    }
    return m;
}
#endif
