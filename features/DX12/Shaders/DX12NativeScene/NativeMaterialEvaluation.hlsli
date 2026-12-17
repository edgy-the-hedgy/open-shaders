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
    float coat, coatRoughness, fuzz, ior;
    float3 coatColor, scatterColor;
    uint kind;
};

bool MaterialMap(NativeGeometrySurface surface, uint index, float2 uv, out float4 texel)
{
    surface.materialIndex = index;
    return SampleSourceDiffuse(surface, uv, texel);
}

float3 SafeNormal(float3 v, float3 fallback)
{
    const float len = dot(v, v);
    return all(isfinite(v)) && len > 1e-12f ? v * rsqrt(len) : fallback;
}

static const uint MaterialHeightAlpha = 256u;
static const float NativeParallaxScale = 1.0f;
static const float NativeHeightMaskEpsilon = 4.0f / 255.0f;

float NativeMeshHeight(NativeGeometrySurface surface, float2 uv, float mip, bool alpha)
{
    surface.materialIndex = surface.heightIndex;
    float4 texel;
    if (!SampleSourceDiffuseLevel(surface, uv, mip, texel))
        return asfloat(0x7fc00000u);
    return saturate(alpha ? texel.a : texel.r);
}

#define NATIVE_MESH_MARCH_NAME NativeMeshMarch
#define NATIVE_MESH_MARCH_ARGUMENTS NativeGeometrySurface surface, bool alpha
#define NATIVE_MESH_MARCH_SAMPLE(UV,MIP) NativeMeshHeight(surface, UV, MIP, alpha)
#include "Common/NativeMeshParallaxMarch.hlsli"

float2 MaterialParallaxUV(NativeGeometrySurface surface, float2 uv, float3 tangentView)
{
    if (surface.heightIndex == 0xffffffffu || tangentView.z <= 0.0f || !all(isfinite(tangentView)))
        return uv;
    const bool alpha = (surface.materialFeatures & MaterialHeightAlpha) != 0u;
    NativeGeometrySurface heightSurface = surface;
    heightSurface.materialIndex = surface.heightIndex;
    float4 initial;
    const float mip = alpha ? 1.0f : 0.0f;
    if (!SampleSourceDiffuseLevel(heightSurface, uv, mip, initial))
        return uv;
    if (alpha)
    {
        float4 coarse;
        if (!SampleSourceDiffuseLevel(heightSurface, uv, 15.0f, coarse))
            return uv;
        const bool gray = abs(coarse.r - coarse.g) < NativeHeightMaskEpsilon &&
            abs(coarse.r - coarse.b) < NativeHeightMaskEpsilon;
        const bool heightOnly = all(coarse.rgb < NativeHeightMaskEpsilon) &&
            coarse.a > NativeHeightMaskEpsilon && coarse.a < 1.0f - NativeHeightMaskEpsilon;
        if (coarse.a >= 1.0f - NativeHeightMaskEpsilon || (gray && !heightOnly))
            return uv;
        if (initial.a <= NativeHeightMaskEpsilon || initial.a >= 1.0f - NativeHeightMaskEpsilon)
            return uv;
    }
    return NativeMeshMarch(uv, tangentView, NativeParallaxScale, mip, 0.0f, 1.0f, surface, alpha);
}

bool DeriveUvFrame(PrimaryPayload hit, NativeGeometrySurface surface, uint4 a, uint4 b, uint4 c,
    float3 normal, out float3 tangent, out float3 bitangent)
{
    tangent = bitangent = 0.0f;
    if ((surface.flags & kGeometryAlphaBaked) != 0u)
        return false;
    const float2 uv1 = (UnpackUV(b.x) - UnpackUV(a.x)) * surface.uvTransform.xy;
    const float2 uv2 = (UnpackUV(c.x) - UnpackUV(a.x)) * surface.uvTransform.xy;
    const float determinant = uv1.x * uv2.y - uv1.y * uv2.x;
    if (!isfinite(determinant) || abs(determinant) <= 1e-10f)
        return false;
    NativeGeometrySurface triangleSurface;
    uint3 indices;
    uint firstVertex;
    if (!ReadTriangle(hit, 0u, triangleSurface, indices, firstVertex))
        return false;
    const uint buffer = NonUniformResourceIndex(triangleSurface.bufferIndex);
    const float3 p0 = asfloat(GeometryBuffers[buffer].Load3(triangleSurface.vertexOffset + indices.x * 12u));
    const float3 p1 = asfloat(GeometryBuffers[buffer].Load3(triangleSurface.vertexOffset + indices.y * 12u));
    const float3 p2 = asfloat(GeometryBuffers[buffer].Load3(triangleSurface.vertexOffset + indices.z * 12u));
    const float3 e1 = TransformEdge(triangleSurface, p1 - p0);
    const float3 e2 = TransformEdge(triangleSurface, p2 - p0);
    const float3 t = (e1 * uv2.y - e2 * uv1.y) * sign(determinant);
    const float3 bRaw = (e2 * uv1.x - e1 * uv2.x) * sign(determinant);
    tangent = SafeNormal(t - normal * dot(t, normal), 0.0f);
    if (dot(tangent, tangent) < 0.5f || !all(isfinite(bRaw)))
        return false;
    const float3 crossFrame = cross(normal, tangent);
    bitangent = crossFrame * (dot(crossFrame, bRaw) >= 0.0f ? 1.0f : -1.0f);
    return true;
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
    float roughness = 0.0f, total = 0.0f, normalTotal = 0.0f;
    [unroll] for (uint layer = 0u; layer < 6u; ++layer)
    {
        const float weight = weights[layer];
        if (weight <= 0.001f)
            continue;
        const uint diffuseIndex = layer == 0u ? s.materialIndex : s.landDiffuse[max(layer, 1u) - 1u];
        const uint normalIndex = layer == 0u ? s.normalIndex : s.landNormal[max(layer, 1u) - 1u];
        float4 color;
        if (!MaterialMap(s, diffuseIndex, uv, color))
            continue;
        diffuse += max(color.rgb, 0.0f) * weight;
        total += weight;
        float4 normalTexel;
        if (MaterialMap(s, normalIndex, uv, normalTexel))
        {
            const float2 xy = normalTexel.xy * 2.0f - 1.0f;
            normal += float3(xy, sqrt(saturate(1.0f - dot(xy, xy)))) * weight;
            roughness += clamp(1.0f - normalTexel.a, 0.15f, 0.95f) * weight;
            normalTotal += weight;
        }
    }
    if (total <= 0.001f)
        return false;
    m.baseColor = diffuse / total;
    if (normalTotal > 0.001f)
    {
        m.roughness = roughness / normalTotal;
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

MaterialSample EvaluateMaterial(PrimaryPayload hit, float3 view, float3 worldPosition, bool primary)
{
    MaterialSample m = (MaterialSample)0;
    m.baseColor = 0.5f;
    m.roughness = 0.72f;
    m.ao = 1.0f;
    m.specular = 0.04f;
    m.ior = 1.0f;
    m.coatRoughness = 0.25f;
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
    if (dot(tangent, tangent) < 0.5f && (s.heightIndex != 0xffffffffu || s.normalIndex != 0xffffffffu || m.kind == MaterialLandscape))
    {
        if (!DeriveUvFrame(hit, s, a, b, c, m.normal, tangent, bitangent))
            tangent = bitangent = 0.0f;
    }
    m.tangent = tangent;
    if (dot(tangent, tangent) > 0.5f)
        uv = MaterialParallaxUV(s, uv, float3(dot(view, tangent), dot(view, bitangent), dot(view, m.normal)));
    float4 texel;
    const bool landscape = m.kind == MaterialLandscape && EvaluateLandscapeLayers(hit, s, uv, tangent, bitangent, m);
    if (!landscape && SampleSourceDiffuse(s, uv, texel))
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
    if (!landscape && modelSpace && (s.flags & kGeometryPosedAttributes) == 0u && MaterialMap(s, s.normalIndex, uv, texel))
    {
        const float3 mapped = SafeNormal(TransformEdge(s, texel.xyz * 2.0f - 1.0f), m.normal);
        if (dot(mapped, m.geometricNormal) > 0.0f)
            m.normal = mapped;
    }
    else if (!landscape && !modelSpace && dot(tangent, tangent) > 0.5f && MaterialMap(s, s.normalIndex, uv, texel))
    {
        const float2 xy = texel.xy * 2.0f - 1.0f;
        const float3 tn = float3(xy, sqrt(saturate(1.0f - dot(xy, xy))));
        const float3 mapped = SafeNormal(tangent * tn.x + bitangent * tn.y + m.normal * tn.z, m.normal);
        if (dot(mapped, m.geometricNormal) > 0.0f)
            m.normal = mapped;
        if (m.kind != MaterialPBR && texel.a < 0.999f)
            m.roughness = clamp(lerp(m.roughness, 0.95f, 1.0f - texel.a), 0.045f, 0.95f);
    }
    if (MaterialMap(s, s.propertiesIndex, uv, texel))
    {
        if (m.kind == MaterialPBR)
        {
            m.roughness = clamp(texel.r, 0.045f, 1.0f);
            m.metallic = saturate(texel.g);
            m.ao = saturate(texel.b);
            m.specular = saturate(texel.a);
        }
        else if (m.kind == MaterialComplex)
        {
            // Legacy environment masks carry reflective strength. Do not equate it with metalness.
            m.specular = lerp(0.04f, 0.45f, saturate(texel.r));
        }
    }
    if (MaterialMap(s, s.emissionIndex, uv, texel))
        m.emission = max(texel.rgb, 0.0f);
    m.scatterColor = m.baseColor;
    if (m.kind == MaterialPBR)
    {
        const uint flags = s.materialFeatures;
        if ((flags & 1u) != 0u && MaterialMap(s, s.featureIndex, uv, texel))
        {
            m.scatterColor = max(texel.rgb, 0.0f);
            m.transmission = 0.35f * (1.0f - saturate(texel.a));
        }
        if ((flags & 2u) != 0u && MaterialMap(s, s.featureIndex, uv, texel))
        {
            m.coatColor = saturate(texel.rgb);
            m.coat = saturate(texel.a);
            if (MaterialMap(s, s.feature2Index, uv, texel))
                m.coatRoughness = clamp(texel.a, 0.06f, 1.0f);
        }
        if ((flags & 4u) != 0u && MaterialMap(s, s.feature2Index, uv, texel))
            m.fuzz = saturate(texel.a);
        if ((flags & 8u) != 0u)
            m.transmission = max(m.transmission, 0.3f);
        if ((flags & 16u) != 0u)
            m.fuzz = max(m.fuzz, 0.2f);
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
    else if (m.kind == MaterialLandscape || m.kind == MaterialDistant)
        m.roughness = max(m.roughness, 0.5f);
    if (m.kind == MaterialPBR && (s.materialFeatures & 8u) != 0u)
        m.ior = 1.5f;
    const float vertexAlpha = (s.flags & kGeometryHasColor) != 0u ?
        dot(float3(UnpackRGBA(a.w).a, UnpackRGBA(b.w).a, UnpackRGBA(c.w).a), w) : 1.0f;
    ApplyNativeWinter(m, s, hit, worldPosition, vertexAlpha, primary);
    return m;
}
#endif
