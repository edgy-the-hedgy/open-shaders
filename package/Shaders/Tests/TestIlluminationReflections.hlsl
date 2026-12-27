#include "/Shaders/Common/RaytracedIllumination.hlsli"
#include "/Test/STF/ShaderTestFramework.hlsli"

/// @tags lighting, specular
[numthreads(1, 1, 1)]
void TestLegacyReflectance()
{
	const float3 tint = float3(1.0f, 0.5f, 0.0f);
	const float3 masked = RaytracedIllumination::LegacyF0(tint, 0.5f);
	ASSERT(IsTrue, all(abs(masked - float3(0.02f, 0.01f, 0.0f)) < EPSILON_DIVISION));
	ASSERT(IsTrue, all(RaytracedIllumination::LegacyF0(tint, 0.0f) == 0.0f));
	const float3 bright = RaytracedIllumination::LegacyF0(tint * 50.0f, 1.0f);
	ASSERT(IsTrue, all(abs(bright - 0.95f * tint) < EPSILON_DIVISION));
}

/// @tags lighting, specular
[numthreads(1, 1, 1)]
void TestReflectionReconstruction()
{
	const float3 wave = normalize(float3(0.08f, -0.06f, 1.0f));
	const float roughness = RaytracedIllumination::WaveRoughness(float4(wave.xy, 0.0f, 1.0f));
	ASSERT(IsTrue, abs(roughness - 0.06f) < EPSILON_DIVISION);
	ASSERT(IsTrue, RaytracedIllumination::ReflectionFilter(roughness) == 0.0f);
	ASSERT(IsTrue, abs(RaytracedIllumination::ReflectionFilter(0.35f) - 0.5f) < EPSILON_DIVISION);
	ASSERT(IsTrue, RaytracedIllumination::ReflectionFilter(1.0f) == 1.0f);
}
