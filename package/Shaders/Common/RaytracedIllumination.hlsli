#ifndef RAYTRACED_ILLUMINATION_SHARED_HLSLI
#define RAYTRACED_ILLUMINATION_SHARED_HLSLI

#ifdef __cplusplus
namespace DX12Native
{
#	define RTI_CONST inline constexpr unsigned
#else
#	include "Common/Random.hlsli"
#	define RTI_CONST static const uint
#endif
	RTI_CONST kIlluminationScale = 2u;
	RTI_CONST kIlluminationGroup = 8u;
	RTI_CONST kIlluminationCacheSide = 512u;
	RTI_CONST kIlluminationCacheLayers = 4u;
	RTI_CONST kIlluminationInputLayers = 3u;
	RTI_CONST kIlluminationRRInputLayers = 7u;
	RTI_CONST kIlluminationRRGI = 1u;
	RTI_CONST kIlluminationRRSpecular = 2u;
#undef RTI_CONST
#ifdef __cplusplus
}
#else
namespace RaytracedIllumination
{
	static const uint kRadiance = 0u;
	static const uint kSurface = 1u;
	static const uint kWater = 2u;
	static const uint kDiffuseDepth = 3u;
	static const uint kSpecularDepthDelta = 4u;
	static const uint kMotion = 5u;
	static const uint kWaterMotionDepth = 6u;
	static const float kMaxDistance = 60000.0f;
	static const float kCacheCell = 12.0f;

	static const float kWaterHit = 2.0f;
	static const float kWaterHole = 3.0f;
	static const float kWaterMiss = 4.0f;
	static const float kWaterRoughness = 0.05f;

	float3 WaveNormal(float4 plane)
	{
		return float3(plane.xy, sqrt(saturate(1 - dot(plane.xy, plane.xy))));
	}

	uint CacheKey(float3 world)
	{
		return Random::murmur3(asuint(int3(floor(world / kCacheCell))));
	}

	uint2 CachePixel(uint key)
	{
		return uint2(key, key / kIlluminationCacheSide) & (kIlluminationCacheSide - 1u);
	}
}
#endif
#endif
