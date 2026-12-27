#ifndef ILLUMINATION_TRACE_RAY_HLSLI
#define ILLUMINATION_TRACE_RAY_HLSLI

static const float kIlluminationMiss = -1.0f;

// WARP can fail during state creation with a matrix in a ray payload. Transport its rows explicitly.
struct IlluminationPayload
{
	float distance;
	uint instance, primitive;
	float2 barycentrics;
	float3 row0, row1, row2;
};

[shader("miss")]
void IlluminationMiss(inout IlluminationPayload hit)
{
	hit.distance = kIlluminationMiss;
}

[shader("closesthit")]
void IlluminationClosestHit(inout IlluminationPayload hit, BuiltInTriangleIntersectionAttributes attributes)
{
	hit.distance = RayTCurrent();
	hit.instance = InstanceIndex();
	hit.primitive = PrimitiveIndex();
	hit.barycentrics = attributes.barycentrics;
	const float3x4 transform = WorldToObject3x4();
	hit.row0 = transform[0].xyz;
	hit.row1 = transform[1].xyz;
	hit.row2 = transform[2].xyz;
}

void Closest(RaytracingAccelerationStructure scene, RayDesc ray, uint mask, bool moving, inout BounceHit hit)
{
	IlluminationPayload candidate = (IlluminationPayload)0;
	TraceRay(scene, RAY_FLAG_FORCE_OPAQUE, mask, 0, 0, 0, ray, candidate);
	if (candidate.distance != kIlluminationMiss && candidate.distance < hit.distance) {
		hit.distance = candidate.distance;
		hit.instance = candidate.instance;
		hit.primitive = candidate.primitive;
		hit.barycentrics = candidate.barycentrics;
		hit.worldToObject = float3x3(candidate.row0, candidate.row1, candidate.row2);
		hit.moving = moving;
	}
}

bool IlluminationOccluder(RaytracingAccelerationStructure scene, RayDesc ray, uint mask)
{
	IlluminationPayload hit = (IlluminationPayload)0;
	TraceRay(scene, RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_CLOSEST_HIT_SHADER,
		mask, 0, 0, 0, ray, hit);
	return hit.distance != kIlluminationMiss;
}
#endif
