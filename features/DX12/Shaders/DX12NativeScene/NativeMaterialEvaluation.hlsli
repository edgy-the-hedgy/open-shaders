#ifndef NATIVE_MATERIAL_EVALUATION_HLSLI
#define NATIVE_MATERIAL_EVALUATION_HLSLI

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

struct MaterialSample
{
    float3 baseColor, normal, geometricNormal, tangent, emission;
    float roughness, metallic, ao, specular, transmission;
    float coat, coatRoughness, fuzz, ior, parallaxPixels;
    float3 coatColor, scatterColor, coatNormal, fuzzColor;
    float coatSpecular, fuzzRoughness, subsurfaceBalance;
    uint kind;
    bool hair;
};

bool MaterialMapLevel(NativeGeometrySurface surface, uint index, float2 uv, float mip, out float4 texel)
{
    surface.materialIndex = index;
    return SampleSourceDiffuseLevel(surface, uv, mip, texel);
}

bool MaterialMap(NativeGeometrySurface surface, uint index, float2 uv, out float4 texel)
{
    return MaterialMapLevel(surface, index, uv, 0.0f, texel);
}

float3 SafeNormal(float3 v, float3 fallback)
{
    const float len = dot(v, v);
    return all(isfinite(v)) && len > 1e-12f ? v * rsqrt(len) : fallback;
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
#define NATIVE_MESH_MARCH_ARGUMENTS NativeGeometrySurface surface, bool alpha, float refHeight
#define NATIVE_MESH_MARCH_MIN_STEPS 12.0f
#define NATIVE_MESH_MARCH_REFERENCE refHeight
#define NATIVE_MESH_MARCH_SAMPLE(UV,MIP) NativeMeshHeight(surface, UV, MIP, alpha)
#include "Common/NativeMeshParallaxMarch.hlsli"

struct NativeUvTriangle
{
    float2 uv1, uv2;
    float3 e1, e2;
};

bool ReadUvTriangle(PrimaryPayload hit, NativeGeometrySurface surface, uint4 a, uint4 b, uint4 c,
    out NativeUvTriangle uvTriangle)
{
    uvTriangle = (NativeUvTriangle)0;
    if ((surface.flags & kGeometryAlphaBaked) != 0u)
        return false;
    uvTriangle.uv1 = (UnpackUV(b.x) - UnpackUV(a.x)) * surface.uvTransform.xy;
    uvTriangle.uv2 = (UnpackUV(c.x) - UnpackUV(a.x)) * surface.uvTransform.xy;
    NativeGeometrySurface triangleSurface;
    uint3 indices;
    uint firstVertex;
    if (!ReadTriangle(hit, 0u, triangleSurface, indices, firstVertex))
        return false;
    const uint buffer = NonUniformResourceIndex(triangleSurface.bufferIndex);
    const float3 p0 = asfloat(GeometryBuffers[buffer].Load3(triangleSurface.vertexOffset + indices.x * 12u));
    const float3 p1 = asfloat(GeometryBuffers[buffer].Load3(triangleSurface.vertexOffset + indices.y * 12u));
    const float3 p2 = asfloat(GeometryBuffers[buffer].Load3(triangleSurface.vertexOffset + indices.z * 12u));
    uvTriangle.e1 = TransformEdge(triangleSurface, p1 - p0);
    uvTriangle.e2 = TransformEdge(triangleSurface, p2 - p0);
    return all(isfinite(uvTriangle.e1)) && all(isfinite(uvTriangle.e2)) &&
        all(isfinite(uvTriangle.uv1)) && all(isfinite(uvTriangle.uv2));
}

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

bool NativeParallaxFootprint(NativeUvTriangle uvTriangle, float3 position, out float2 dx, out float2 dy)
{
    dx = dy = 0.0f;
    const float4 clip = mul(UnjitteredViewProjection, float4(position - PositionAdjust.xyz, 1.0f));
    if (!all(isfinite(clip)) || clip.w <= 1e-6f)
        return false;
    const float2 ndc = clip.xy / clip.w;
    const float4 edge1 = mul(UnjitteredViewProjection, float4(uvTriangle.e1, 0.0f));
    const float4 edge2 = mul(UnjitteredViewProjection, float4(uvTriangle.e2, 0.0f));
    const float2 screenScale = float2(Size) * 0.5f / clip.w;
    const float2 p1 = (edge1.xy - ndc * edge1.w) * screenScale;
    const float2 p2 = (edge2.xy - ndc * edge2.w) * screenScale;
    const float determinant = p1.x * p2.y - p1.y * p2.x;
    if (!isfinite(determinant) || abs(determinant) <= 1e-8f)
        return false;
    dx = (uvTriangle.uv1 * p2.y - uvTriangle.uv2 * p1.y) / determinant;
    dy = (uvTriangle.uv2 * p1.x - uvTriangle.uv1 * p2.x) / determinant;
    return all(isfinite(dx)) && all(isfinite(dy));
}

float NativeParallaxMip(float2 dx, float2 dy, float2 dimensions)
{
    const float2 x = dx * dimensions, y = dy * dimensions;
    return max(0.0f, 0.5f * log2(max(1.0f, max(dot(x, x), dot(y, y)))));
}

float2 MaterialParallaxUV(NativeGeometrySurface surface, NativeUvTriangle uvTriangle, float2 uv,
    float3 view, float3 geometricNormal, float3 smoothNormal, float3 position, out float materialMip, out float parallaxPixels)
{
    materialMip = parallaxPixels = 0.0f;
    if (surface.heightIndex >= DiffuseCount || DiffuseReady.Load(surface.heightIndex * 4u) == 0u)
        return uv;
    float2 dx, dy;
    if (!NativeParallaxFootprint(uvTriangle, position, dx, dy))
        return uv;
    uint width, height, levels;
    const uint heightIndex = NonUniformResourceIndex(surface.heightIndex);
    DiffuseTextures[heightIndex].GetDimensions(0u, width, height, levels);
    if (width == 0u || height == 0u || levels == 0u)
        return uv;
    materialMip = NativeParallaxMip(dx, dy, float2(width, height));
    const float facing = saturate(dot(view, geometricNormal));
    float scale = NativeParallax::Strength(facing, materialMip);
    if (surface.materialKind == MaterialPBR)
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
    const float flatten = NativeParallax::Flatten(facing, bend);
    const bool alpha = (surface.materialFeatures & MaterialHeightAlpha) != 0u;
    NativeGeometrySurface heightSurface = surface;
    heightSurface.materialIndex = surface.heightIndex;
    float4 coarse;
    if (!SampleSourceDiffuseLevel(heightSurface, float2(0.5f, 0.5f), float(levels - 1u), coarse) || !all(isfinite(coarse)))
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
    const float referenceHeight = completeMips ? (alpha ? coarse.a : coarse.r) : 0.5f;
    const float2 displaced = NativeMeshMarch(uv, tangentView, scale, mip, flatten, 1.0f, surface, alpha, referenceHeight);
    const float uvPerPixel = max(length(dx), length(dy));
    parallaxPixels = length(displaced - uv) / max(uvPerPixel, 1e-6f);
    return displaced;
}

bool EvaluateLandscapeLayers(PrimaryPayload hit, NativeGeometrySurface s, float2 uv,
    float3 tangent, float3 bitangent, inout MaterialSample m)
{
    if ((s.flags & (kGeometryHasLandWeights | kGeometryAlphaBaked)) != kGeometryHasLandWeights ||
        s.landWeightOffset == 0xffffffffu)
        return false;
    NativeGeometrySurface surface;
    uint3 indices;
    uint firstVertex;
    if (!ReadTriangle(hit, kGeometryHasLandWeights, surface, indices, firstVertex) ||
        any(indices < firstVertex) || s.attributeBuffer >= GeometryBufferCount)
        return false;
    indices -= firstVertex;
    if (any(indices >= s.attributeVertexCount))
        return false;
    const uint buffer = NonUniformResourceIndex(s.attributeBuffer);
    const uint2 a = GeometryBuffers[buffer].Load2(s.landWeightOffset + indices.x * 8u);
    const uint2 b = GeometryBuffers[buffer].Load2(s.landWeightOffset + indices.y * 8u);
    const uint2 c = GeometryBuffers[buffer].Load2(s.landWeightOffset + indices.z * 8u);
    const float3 bary = DecodeBarycentrics(hit.barycentrics);
    const float4 first = UnpackRGBA(a.x) * bary.x + UnpackRGBA(b.x) * bary.y + UnpackRGBA(c.x) * bary.z;
    const float2 last = UnpackRGBA(a.y).xy * bary.x + UnpackRGBA(b.y).xy * bary.y + UnpackRGBA(c.y).xy * bary.z;
    const float weights[6] = { first.x, first.y, first.z, first.w, last.x, last.y };
    float3 diffuse = 0.0f, normal = 0.0f;
    float roughness = 0.0f, metallic = 0.0f, ao = 0.0f, specular = 0.0f, total = 0.0f, normalTotal = 0.0f;
    [unroll] for (uint layer = 0u; layer < 6u; ++layer)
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
        float4 heightTexel;
        if (MaterialMap(s, heightIndex, uv, heightTexel))
            weight *= exp2(clamp((heightTexel.r - 0.5f) * scales.z * 2.0f, -2.0f, 2.0f));
        float4 color;
        if (!MaterialMap(s, diffuseIndex, uv, color))
            continue;
        diffuse += max(color.rgb, 0.0f) * weight;
        total += weight;
        float layerRoughness = 0.72f;
        float4 normalTexel;
        if (MaterialMap(s, normalIndex, uv, normalTexel))
        {
            const float2 xy = normalTexel.xy * 2.0f - 1.0f;
            normal += float3(xy, sqrt(saturate(1.0f - dot(xy, xy)))) * weight;
            layerRoughness = clamp(1.0f - normalTexel.a, 0.5f, 0.95f);
            normalTotal += weight;
        }
        float4 packed;
        if (MaterialMap(s, propertiesIndex, uv, packed))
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
            specular += 0.04f * weight;
        }
    }
    if (total <= 0.001f)
        return false;
    m.baseColor = diffuse / total;
    m.roughness = roughness / total;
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

MaterialSample EvaluateMaterial(PrimaryPayload hit, float3 view, float3 worldPosition, bool primary, bool allowParallax)
{
    MaterialSample m = (MaterialSample)0;
    m.baseColor = 0.5f;
    m.roughness = 0.72f;
    m.ao = 1.0f;
    m.specular = 0.04f;
    m.ior = 1.0f;
    m.coatRoughness = 0.25f;
    m.coatSpecular = 0.04f;
    m.fuzzColor = 0.5f;
    m.fuzzRoughness = 0.72f;
    m.subsurfaceBalance = 1.0f;
    m.coatColor = 1.0f;
    m.scatterColor = 0.5f;
    float3 geometric;
    m.geometricNormal = GeometricNormal(hit, geometric) ? geometric : view;
    if (dot(m.geometricNormal, view) < 0.0f)
        m.geometricNormal = -m.geometricNormal;
    m.normal = m.geometricNormal;
    NativeGeometrySurface s;
    uint4 a, b, c;
    float3 w;
    if (!ReadAttributes(hit, kGeometryHasUV, s, a, b, c, w))
    {
        uint primitive, firstVertex, indexBuffer;
        if (ResolveSurface(hit, s, primitive, firstVertex, indexBuffer))
        {
            m.kind = s.materialKind;
            if (m.kind == MaterialWater)
                ApplyWaterMaterial(m, worldPosition, hit.distance);
            else
                ApplyNativeWinter(m, s, hit, worldPosition, 1.0f, primary);
        }
        return m;
    }
    m.kind = s.materialKind;
    if (m.kind == MaterialWater)
    {
        ApplyWaterMaterial(m, worldPosition, hit.distance);
        return m;
    }
    if (m.kind != MaterialPBR)
    {
        m.roughness = clamp(float(s.materialGloss & 65535u) / 65535.0f, 0.045f, 1.0f);
        m.specular = float(s.materialGloss >> 16u) / 65535.0f;
    }
    float3 smoothNormal;
    if ((s.flags & kGeometryHasNormal) != 0u && InterpolatedNormal(s, a, b, c, w, smoothNormal))
        m.normal = dot(smoothNormal, m.geometricNormal) < 0.0f ? -smoothNormal : smoothNormal;
    float2 uv = (UnpackUV(a.x) * w.x + UnpackUV(b.x) * w.y + UnpackUV(c.x) * w.z) * s.uvTransform.xy + s.uvTransform.zw;
    const bool tangentValid = (s.flags & (kGeometryHasTangent | kGeometryHasHandedness)) == (kGeometryHasTangent | kGeometryHasHandedness) &&
        all(((uint3(a.z, b.z, c.z) >> 24u) == 0u) | ((uint3(a.z, b.z, c.z) >> 24u) == 255u));
    float3 tangent = 0.0f, bitangent = 0.0f;
    if (tangentValid)
    {
        const float3 local = (UnpackRGBA(a.z).xyz * w.x + UnpackRGBA(b.z).xyz * w.y + UnpackRGBA(c.z).xyz * w.z) * 2.0f - 1.0f;
        const float3 world = TransformEdge(s, local);
        tangent = SafeNormal(world - m.normal * dot(world, m.normal), 0.0f);
        const float handedness = dot(float3(UnpackRGBA(a.z).w, UnpackRGBA(b.z).w, UnpackRGBA(c.z).w), w) > 0.5f ? 1.0f : -1.0f;
        bitangent = cross(m.normal, tangent) * handedness;
        tangent *= s.uvTransform.x < 0.0f ? -1.0f : 1.0f;
        bitangent *= s.uvTransform.y < 0.0f ? -1.0f : 1.0f;
    }
    const float2 originalUv = uv;
    const bool parallax = allowParallax && s.heightIndex != 0xffffffffu &&
        (m.kind == MaterialParallax || m.kind == MaterialComplex || m.kind == MaterialPBR);
    const bool missingFrame = dot(tangent, tangent) < 0.5f &&
        (s.normalIndex != 0xffffffffu || m.kind == MaterialLandscape);
    float materialMip = 0.0f;
    NativeUvTriangle uvTriangle;
    if ((parallax || missingFrame) && ReadUvTriangle(hit, s, a, b, c, uvTriangle))
    {
        if (missingFrame && !DeriveUvFrame(uvTriangle, m.normal, tangent, bitangent))
            tangent = bitangent = 0.0f;
        if (parallax)
        {
            float3 reliefView = view;
            if (m.kind == MaterialPBR && (s.materialFeatures & 16384u) != 0u)
            {
                const float f = sqrt(saturate(s.pbrScales.w));
                const float eta = (1.0f - f) / (1.0f + f);
                reliefView = SafeNormal(-refract(-view, m.normal, eta), view);
            }
            uv = MaterialParallaxUV(s, uvTriangle, uv, reliefView, m.geometricNormal, m.normal, worldPosition, materialMip, m.parallaxPixels);
        }
    }
    m.tangent = tangent;
    float4 texel;
    const bool landscape = m.kind == MaterialLandscape && EvaluateLandscapeLayers(hit, s, uv, tangent, bitangent, m);
    if (!landscape && SampleSourceDiffuseLevel(s, uv, materialMip, texel))
        m.baseColor = max(texel.rgb, 0.0f);
    const float3 vertexColor = (s.flags & kGeometryHasColor) != 0u ?
        UnpackRGBA(a.w).rgb * w.x + UnpackRGBA(b.w).rgb * w.y + UnpackRGBA(c.w).rgb * w.z : 1.0f;
    const float3 tint = UnpackRGBA(s.materialTint).rgb;
    if ((s.materialFeatures & 32u) != 0u)
        m.baseColor *= lerp(tint * 2.0f, 1.0f, saturate(m.baseColor));
    else if ((s.materialFeatures & 64u) != 0u)
        m.baseColor *= lerp(1.0f, tint, vertexColor.g);
    else
        m.baseColor *= vertexColor;
    const bool modelSpace = (s.materialFeatures & 128u) != 0u;
    if (!landscape && modelSpace && (s.flags & kGeometryPosedAttributes) == 0u && MaterialMapLevel(s, s.normalIndex, uv, materialMip, texel))
    {
        const float3 mapped = SafeNormal(TransformEdge(s, texel.xyz * 2.0f - 1.0f), m.normal);
        if (dot(mapped, m.geometricNormal) > 0.0f)
            m.normal = mapped;
    }
    else if (!landscape && !modelSpace && dot(tangent, tangent) > 0.5f && MaterialMapLevel(s, s.normalIndex, uv, materialMip, texel))
    {
        const float2 xy = texel.xy * 2.0f - 1.0f;
        const float3 tn = float3(xy, sqrt(saturate(1.0f - dot(xy, xy))));
        const float3 mapped = SafeNormal(tangent * tn.x + bitangent * tn.y + m.normal * tn.z, m.normal);
        if (dot(mapped, m.geometricNormal) > 0.0f)
            m.normal = mapped;
        if (m.kind != MaterialPBR && texel.a < 0.999f)
            m.roughness = clamp(lerp(m.roughness, 0.95f, 1.0f - texel.a), 0.045f, 0.95f);
    }
    if (!landscape && MaterialMapLevel(s, s.propertiesIndex, uv, materialMip, texel))
    {
        if (m.kind == MaterialPBR)
        {
            m.roughness = clamp(texel.r * s.pbrScales.x, 0.045f, 1.0f);
            m.metallic = saturate(texel.g);
            m.ao = saturate(texel.b);
            m.specular = saturate(texel.a * s.pbrScales.y);
        }
        else if (m.kind == MaterialComplex)
        {
            // Red is reflection strength. Green and blue are meaningful only
            // on a verified complex material, not on ordinary grayscale masks.
            m.specular = lerp(0.04f, 0.45f, saturate(texel.r));
            float4 coarse;
            if (MaterialMapLevel(s, s.propertiesIndex, uv, 15.0f, coarse) &&
                IsNativeComplexMask(coarse) && texel.g > NativeHeightMaskEpsilon)
            {
                const float shininess = max(0.0f, 2.0f / max(m.roughness * m.roughness, 1e-4f) - 2.0f);
                m.roughness = clamp(sqrt(2.0f / (2.0f + shininess * saturate(texel.g))), 0.045f, 1.0f);
                m.metallic = saturate(texel.b);
            }
        }
    }
    if (MaterialMapLevel(s, s.emissionIndex, uv, materialMip, texel))
        m.emission = max(texel.rgb, 0.0f);
    m.scatterColor = m.baseColor;
    m.coatNormal = m.normal;
    m.fuzzColor = m.baseColor;
    m.fuzzRoughness = m.roughness;
    m.hair = m.kind == MaterialHair;
    if (m.kind == MaterialPBR)
    {
        const uint flags = s.materialFeatures;
        if ((flags & 1u) != 0u)
        {
            m.scatterColor = s.pbrSubsurface.rgb;
            float thickness = s.pbrSubsurface.a;
            if (MaterialMapLevel(s, s.featureIndex, uv, materialMip, texel))
            {
                m.scatterColor *= texel.rgb;
                thickness *= texel.a;
            }
            else if ((flags & 8u) != 0u)
                m.scatterColor *= m.baseColor;
            m.transmission = 0.35f * (1.0f - saturate(thickness));
            m.subsurfaceBalance = saturate(s.pbrExtra.z);
        }
        if ((flags & 2u) != 0u)
        {
            m.coatColor = s.pbrCoat.rgb;
            m.coat = s.pbrCoat.a;
            m.coatSpecular = s.pbrScales.w;
            m.coatRoughness = s.pbrExtra.x;
            if (MaterialMapLevel(s, s.featureIndex, originalUv, materialMip, texel))
            {
                m.coatColor *= texel.rgb;
                m.coat *= texel.a;
            }
            const float2 coatUv = (flags & 16384u) != 0u ? originalUv : uv;
            if (MaterialMapLevel(s, s.feature2Index, coatUv, materialMip, texel))
            {
                m.coatRoughness *= texel.a;
                if ((flags & 4096u) != 0u && dot(tangent, tangent) > 0.5f)
                {
                    const float2 xy = texel.xy * 2.0f - 1.0f;
                    const float3 tn = float3(xy, sqrt(saturate(1.0f - dot(xy, xy))));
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
            if (MaterialMapLevel(s, s.feature2Index, uv, materialMip, texel))
            {
                m.fuzzColor *= texel.rgb;
                m.fuzz *= texel.a;
            }
            if ((flags & 32768u) != 0u && MaterialMapLevel(s, s.heightIndex, uv, materialMip, texel))
                m.fuzzRoughness = saturate(texel.g);
        }
        // TruePBR thin surfaces are sheets, not dielectric volumes. Keep
        // their scattering in the direct/indirect diffuse lobes, not refraction.
        m.hair = (flags & 16u) != 0u;
    }
    if (m.kind == MaterialSkin)
    {
        m.roughness = max(m.roughness, 0.35f);
        m.transmission = 0.12f;
    }
    else if (m.kind == MaterialHair)
    {
        m.roughness = max(m.roughness, 0.3f);
        m.transmission = 0.18f;
    }
    else if (m.kind == MaterialEye)
    {
        m.roughness = 0.1f;
        m.specular = 0.08f;
    }
    else if (m.kind == MaterialFoliage)
        m.transmission = 0.35f;
    else if ((m.kind == MaterialLandscape && !landscape) || m.kind == MaterialDistant)
        m.roughness = max(m.roughness, 0.5f);
    const float vertexAlpha = (s.flags & kGeometryHasColor) != 0u ?
        dot(float3(UnpackRGBA(a.w).a, UnpackRGBA(b.w).a, UnpackRGBA(c.w).a), w) : 1.0f;
    ApplyNativeWinter(m, s, hit, worldPosition, vertexAlpha, primary);
    return m;
}
#endif
