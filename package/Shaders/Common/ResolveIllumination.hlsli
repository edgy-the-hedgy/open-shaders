#ifndef RESOLVE_ILLUMINATION_HLSLI
#define RESOLVE_ILLUMINATION_HLSLI
#include "Common/RaytracedIllumination.hlsli"

namespace RaytracedIllumination
{
	Texture2D<float4> Reflected : register(t6);
	Texture2D<float4> Bounced : register(t10);
	Texture2DArray<float4> Receivers : register(t11);

	struct Lighting
	{
		float3 diffuse;
		float occlusion;
		float4 specular;
	};

	Lighting Resolve(uint2 pixel, float3 position, float3 normal, float gloss)
	{
		Lighting result = (Lighting)0;
		const float3 eye = mul(FrameBuffer::CameraViewInverse[0], float4(0, 0, 0, 1)).xyz;
		const float distanceToEye = length(position - eye);
		const float2 origin = float2(pixel) / kIlluminationScale;
		const int2 center = int2(pixel / kIlluminationScale);
		static const float kRelativeDepth = 0.015f;
		static const float kMinDepthWidth = 1.0f;
		static const float kNormalPower = 12.0f;
		static const float kMirrorFalloff = 3.0f;
		static const float kGlossFalloff = 10.0f;
		const float depthWidth = max(kMinDepthWidth, distanceToEye * kRelativeDepth);
		float4 diffuse = 0, specular = 0;
		float weightSum = 0, specularSum = 0;
		[loop] for (int y = -1; y <= 1; ++y) {
			[unroll] for (int x = -1; x <= 1; ++x) {
				const int2 tap = center + int2(x, y);
				const float distanceToTap = Receivers.Load(int4(tap, kRadiance, 0)).a;
				const float4 surface = Receivers.Load(int4(tap, kSurface, 0));
				const float2 delta = origin - tap;
				const float r2 = dot(delta, delta);
				const float w = saturate(1.0f - abs(distanceToEye - distanceToTap) / depthWidth) *
				                pow(saturate(dot(normal, surface.xyz)), kNormalPower) * exp2(-r2);
				const float4 bounce = Bounced.Load(int3(tap, 0));
				const float4 reflection = Reflected.Load(int3(tap, 0));
				// Checkerboard holes carry negative alpha. Zero is a valid traced miss.
				const float d = bounce.a < 0 ? 0 : w;
				diffuse += d * bounce;
				weightSum += d;
				const float s = surface.w < 0 || reflection.a < 0 ? 0 : w * exp2(-kMirrorFalloff * gloss * r2 - kGlossFalloff * abs(gloss - surface.w));
				specular += s * reflection;
				specularSum += s;
			}
		}
		static const float kMinSupport = 0.25f;
		diffuse /= max(kMinSupport, weightSum);
		result.diffuse = diffuse.rgb;
		result.occlusion = diffuse.a;
		result.specular = specular / max(kMinSupport, specularSum);
		return result;
	}
}
#endif
