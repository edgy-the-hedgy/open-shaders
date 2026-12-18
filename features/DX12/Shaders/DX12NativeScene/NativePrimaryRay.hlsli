#ifndef NATIVE_PRIMARY_RAY_HLSLI
#define NATIVE_PRIMARY_RAY_HLSLI

bool BuildNativePrimaryRay(uint2 packed, uint2 Size, float4x4 InverseProjection, float4x4 InverseView,
	float4 PositionAdjust, uint ProjectionMode, out RayDesc ray, out float3 origin)
{
	ray = (RayDesc)0;
	origin = 0;
	if (any(packed >= Size))
		return false;
	const uint2 p = packed;
	float2 clip = 2.0f * (float2(p) + 0.5f) / float2(Size) - 1.0f;
	clip.y = -clip.y;
	// Classify projections from the inverse matrix; pixel-dependent endpoints remain Reverse-Z independent.
	float4 nearView, directionView;
	bool infiniteFar;
	[branch] if (ProjectionMode != 0u)
	{
		const bool reversed = (ProjectionMode & 1u) == 0u;
		infiniteFar = ProjectionMode >= 3u;
		nearView = mul(InverseProjection, float4(clip, reversed ? 1.0f : 0.0f, 1.0f));
		directionView = mul(InverseProjection, float4(clip, infiniteFar ? 0.5f : (reversed ? 0.0f : 1.0f), 1.0f));
	}
	else
	{
		const float4 endpoint0 = mul(InverseProjection, float4(clip, 0.0f, 1.0f));
		const float4 endpoint1 = mul(InverseProjection, float4(clip, 1.0f, 1.0f));
		if (!all(isfinite(endpoint0)) || !all(isfinite(endpoint1)))
			return false;
		const bool reversed = abs(endpoint0.z) * abs(endpoint1.w) > abs(endpoint1.z) * abs(endpoint0.w);
		nearView = reversed ? endpoint1 : endpoint0;
		const float4 farView = reversed ? endpoint0 : endpoint1;
		infiniteFar = farView.w == 0.0f;
		directionView = infiniteFar ? mul(InverseProjection, float4(clip, 0.5f, 1.0f)) : farView;
	}
	if (!all(isfinite(nearView)))
		return false;
	if (abs(nearView.w) < 1e-8f)
		return false;
	const float4 nearWorld = mul(InverseView, float4(nearView.xyz / nearView.w, 1.0f));
	if (!all(isfinite(nearWorld)) || abs(nearWorld.w) < 1e-8f)
		return false;
	origin = nearWorld.xyz / nearWorld.w;
	// For an infinite far plane, derive direction from an interior point and use finite DXR extent.
	if (!all(isfinite(directionView)) || directionView.w == 0.0f)
		return false;
	const float4 directionWorld = mul(InverseView, float4(directionView.xyz / directionView.w, 1.0f));
	if (!all(isfinite(directionWorld)) || abs(directionWorld.w) < 1e-8f)
		return false;
	const float3 segment = directionWorld.xyz / directionWorld.w - origin;
	const float lengthSquared = dot(segment, segment);
	if (!isfinite(lengthSquared) || lengthSquared <= 1e-8f)
		return false;
	ray.Origin = origin + PositionAdjust.xyz;
	ray.Direction = segment * rsqrt(lengthSquared);
	ray.TMin = 0.0f;
	ray.TMax = infiniteFar ? 3.402823466e+38f : sqrt(lengthSquared);
	if (!all(isfinite(ray.Origin)))
		return false;
	return true;
}

#endif
