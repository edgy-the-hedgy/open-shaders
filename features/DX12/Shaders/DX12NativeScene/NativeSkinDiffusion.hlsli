/**
 * Copyright (C) 2012 Jorge Jimenez (jorge@iryoku.com)
 * Copyright (C) 2012 Diego Gutierrez (diegog@unizar.es)
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are met:
 *
 *    1. Redistributions of source code must retain the above copyright notice,
 *       this list of conditions and the following disclaimer.
 *
 *    2. Redistributions in binary form must reproduce the following disclaimer
 *       in the documentation and/or other materials provided with the
 *       distribution:
 *
 *       "Uses Separable SSS. Copyright (C) 2012 by Jorge Jimenez and Diego
 *        Gutierrez."
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS ``AS
 * IS'' AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO,
 * THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL COPYRIGHT HOLDERS OR CONTRIBUTORS
 * BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 *
 * The views and conclusions contained in the software and documentation are
 * those of the authors and should not be interpreted as representing official
 * policies, either expressed or implied, of the copyright holders.
 */
#ifndef NATIVE_SKIN_DIFFUSION_HLSLI
#define NATIVE_SKIN_DIFFUSION_HLSLI
#include "Common/Game.hlsli"
#include "Common/Random.hlsli"

// The visibility buffer now holds diffuse, specular, view depth and
// RGB8/amount/profile for opaque skin. Other surfaces have only RR flags.
bool IsDiffuseSkin(uint4 record)
{
    return (record.w & 0x7f000000u) != 0u;
}

float SkinAmount(uint4 record) { return float((record.w >> 24u) & 127u) / 127.0f; }
bool SkinHuman(uint4 record) { return (record.w & 0x80000000u) != 0u; }
float3 SkinAlbedo(uint4 record)
{
    return float3(record.w & 255u, (record.w >> 8u) & 255u, (record.w >> 16u) & 255u) / 255.0f;
}

float3 SkinFactor(float3 albedo)
{
    return SkinScatterMode == 2u ? sqrt(albedo) : albedo;
}

float3 SkinParticipation(float3 albedo)
{
    return smoothstep(EPSILON_SSS_ALBEDO, 4.0f * EPSILON_SSS_ALBEDO, albedo);
}

float3 SkinIrradiance(uint4 record)
{
    const float3 diffuse = UnpackRadiance(record.x);
    if (SkinScatterMode == 0u) return diffuse;
    const float3 albedo = SkinAlbedo(record);
    return diffuse * SkinParticipation(albedo) / max(SkinFactor(albedo), EPSILON_DIVISION);
}

uint SkinAddress(uint2 pixel) { return (pixel.y * Size.x + pixel.x) * kNativeRawGuideBytes; }
uint SkinVisibilityAddress(uint2 pixel) { return (pixel.y * Size.x + pixel.x) * kPrimaryVisibilityRecordBytes; }

float2 SkinNDC(uint2 pixel)
{
    return (float2(pixel) + 0.5f) * float2(2, -2) / float2(Size) + float2(-1, 1);
}

uint4 CompactSkinRecord(uint2 pixel, out float3 view)
{
    view = 0.0f;
    const uint address = SkinVisibilityAddress(pixel);
    const uint guide = ReconstructedLighting.Load(address + 12u);
    if ((guide & 0x7f000000u) == 0u) return 0u;
    const float4 q = mul(InverseProjection, float4(SkinNDC(pixel), UpscaleDepth[pixel], 1));
    if (!all(isfinite(q)) || abs(q.w) < 1e-8f) return 0u;
    view = q.xyz / q.w;
    if (!all(isfinite(view)) || abs(view.z) <= 0.0f) return 0u;
    // Do not load word 2 here. Horizontal taps read adjacent records
    // concurrently with writes to that word by other threads.
    return uint4(ReconstructedLighting.Load2(address), asuint(abs(view.z)), guide);
}

uint4 SkinRecord(uint2 pixel)
{
    float3 view;
    [branch] if (CompactSkinPass()) return CompactSkinRecord(pixel, view);
    return ReconstructedLighting.Load4(SkinVisibilityAddress(pixel));
}

float4 CompactSkinAtmosphere(uint2 pixel, float3 view)
{
    const float nearDepth = (GuideFlags & 2u) != 0u ? 1.0f : 0.0f;
    const float4 q = mul(InverseProjection, float4(SkinNDC(pixel), nearDepth, 1));
    if (!all(isfinite(q)) || abs(q.w) < 1e-8f) return float4(0, 0, 0, 1);
    // Primary rays start at the near plane, including for reverse Z.
    const float3 segment = mul(InverseView, float4(view - q.xyz / q.w, 0)).xyz;
    const float distance = length(segment);
    return NativeAtmosphere(distance, segment.z / max(distance, 1e-6f));
}

uint2 SkinTap(uint2 pixel, float2 uvOffset)
{
    return uint2(clamp(float2(pixel) + 0.5f + uvOffset * float2(Size), 0.0f, float2(Size - 1u)));
}

bool SkinNeighbor(uint4 center, uint4 sampleRecord)
{
    return IsDiffuseSkin(sampleRecord) && SkinHuman(center) == SkinHuman(sampleRecord);
}

float SkinProjection()
{
    return rcp(max(abs(InverseProjection[0][0]), 1e-5f));
}

float3 SkinNormal(uint2 pixel)
{
    uint n;
    [branch] if (CompactSkinPass()) n = ReconstructedLighting.Load(SkinVisibilityAddress(pixel) + 8u);
    else n = RawRadiance.Load(SkinAddress(pixel));
    return normalize(float3(n & 255u, (n >> 8u) & 255u, (n >> 16u) & 255u) / 127.5f - 1.0f);
}

// During composition the previous pixel motion at +44 is dead. The
// compact path reuses the normal instead. Only Burley reads normals.
// Both layouts order horizontal and vertical dispatches with a UAV barrier.
float3 SkinSeparableInput(uint2 pixel, uint4 record, bool vertical)
{
    if (vertical)
    {
        [branch] if (CompactSkinPass())
            return UnpackRadiance(ReconstructedLighting.Load(SkinVisibilityAddress(pixel) + 8u));
        return UnpackRadiance(RawRadiance.Load(SkinAddress(pixel) + 44u));
    }
    return SkinIrradiance(record);
}

float3 SkinSeparable(uint2 pixel, uint4 center, bool vertical)
{
    const uint offset = SkinHuman(center) ? 21u : 0u;
    const float2 profile = SkinHuman(center) ? SkinHumanProfile.xy : SkinBaseProfile.xy;
    const float3 source = SkinSeparableInput(pixel, center, vertical);
    const float depth = asfloat(center.z);
    const float radius = SkinProjection() * SkinAmount(center) * clamp(profile.x, 0.0f, 3.0f) / max(depth, 1e-5f);
    if (radius <= 0.0f) return source;
    const float angle = Random::InterleavedGradientNoise(float2(pixel) + 0.5f, GuidePadding.x) * Math::TAU;
    const float2 axis = vertical ? float2(-sin(angle), cos(angle)) : float2(cos(angle), sin(angle));
    float3 sum = source * SkinKernel[offset].rgb;
    [loop] for (uint i = 1u; i < 21u; ++i)
    {
        const float4 tap = SkinKernel[offset + i];
        const uint2 sampleAt = SkinTap(pixel, axis * (radius * tap.w));
        const uint4 neighbor = SkinRecord(sampleAt);
        float3 value = source;
        if (SkinNeighbor(center, neighbor))
        {
            const float edge = saturate(profile.y * SkinProjection() * abs(depth - asfloat(neighbor.z)));
            value = lerp(SkinSeparableInput(sampleAt, neighbor, vertical), source, edge * edge);
        }
        sum += value * tap.rgb;
    }
    return sum;
}

[numthreads(8, 8, 1)]
void DiffuseNativeSkinHorizontal(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= Size)) return;
    const uint4 center = SkinRecord(id.xy);
    if (!IsDiffuseSkin(center)) return;
    const uint horizontal = PackRadiance(SkinSeparable(id.xy, center, false));
    [branch] if (CompactSkinPass())
        ReconstructedLighting.Store(SkinVisibilityAddress(id.xy) + 8u, horizontal);
    else
        RawRadiance.Store(SkinAddress(id.xy) + 44u, horizontal);
}

// Christensen and Burley normalized diffusion in the native linear space.
// Match Burley.hlsli's center footprint, spiral and depth units.
float3 SkinBurleyCDF(float3 distanceScale, float radius)
{
    const float3 x = -radius / max(distanceScale, 1e-8f);
    return 1.0f - 0.25f * exp(x) - 0.75f * exp(x / 3.0f);
}

float3 SkinBurley(uint2 pixel, uint4 center)
{
    const float amount = SkinAmount(center);
    const float depth = asfloat(center.z);
    const float4 path = max(SkinHuman(center) ? SkinHumanPath : SkinBasePath, 1e-5f) * amount;
    const float3 albedo = SkinAlbedo(center);
    const float3 scale = 3.5f + 100.0f * pow(abs(albedo - 0.33f), 4.0f);
    const float3 lengths = max(path.rgb / scale, 1e-8f);
    const float sampleLength = path.w / (3.5f + 100.0f * pow(0.67f, 4.0f));
    const float uvScale = GAME_UNIT_TO_CM * 0.05f * SkinProjection() / max(depth, 1e-5f);
    const float centerRadius = 0.5f * (rcp(float(Size.x)) + rcp(float(Size.y))) / uvScale;
    const float3 source = SkinIrradiance(center);
    const float3 centerWeight = saturate(SkinBurleyCDF(lengths * path.w, centerRadius));
    if (all(centerWeight >= 0.99999f)) return source;
    const float start = saturate(SkinBurleyCDF(sampleLength.xxx, centerRadius).x);
    const float3 normal = SkinNormal(pixel);
    uint seed = Random::pcg3d(uint3(pixel, GuidePadding.x)).x;
    const float jitter = Random::f1(seed);
    const float rotation = Random::f1(seed);
    float3 sum = 0.0f, weights = 0.0f;
    [loop] for (uint i = 0u; i < SkinSamples; ++i)
    {
        const float u = min(lerp(start, 1.0f, (float(i) + jitter) / float(SkinSamples)), 0.999999f);
        const float radius = max(sampleLength * (-0.5715f * u - 2.0f) * log(1.0f - u), 1e-5f);
        const float theta = Math::TAU * Random::R1Sequence(float(i), rotation);
        const uint2 sampleAt = SkinTap(pixel, float2(cos(theta), sin(theta)) * (uvScale * radius));
        const uint4 neighbor = SkinRecord(sampleAt);
        if (!SkinNeighbor(center, neighbor)) continue;
        const float delta = (asfloat(neighbor.z) - depth) * (10.0f / GAME_UNIT_TO_CM);
        const float3 x = -length(float2(radius, delta)) / lengths;
        const float3 profile = (exp(x) + exp(x / 3.0f)) / (lengths * (8.0f * Math::PI));
        const float pdf = max(0.25f * (exp(-radius / sampleLength) + exp(-radius / (3.0f * sampleLength))) / sampleLength, 1e-5f);
        const float orientation = sqrt(saturate(0.5f + 0.5f * dot(normal, SkinNormal(sampleAt))));
        const float3 weight = profile * (orientation * SkinAmount(neighbor) / pdf);
        sum += weight * SkinIrradiance(neighbor) * SkinAmount(neighbor);
        weights += weight;
    }
    const float3 mean = (sum + source * 1e-12f) / (weights + 1e-12f);
    return lerp(mean, source, centerWeight);
}

float3 DiffuseNativeSkin(uint2 pixel, uint4 center)
{
    float3 light;
    [branch] if (SkinDiffusionMode == 1u)
        light = SkinSeparable(pixel, center, true);
    else
        light = SkinBurley(pixel, center);
    const float3 original = UnpackRadiance(center.x);
    if (!all(isfinite(light))) return original;
    if (SkinScatterMode == 0u) return light;
    const float3 a = SkinAlbedo(center);
    const float3 p = SkinParticipation(a);
    return light * SkinFactor(a) * p + original * (1.0f - p * p);
}
#endif
