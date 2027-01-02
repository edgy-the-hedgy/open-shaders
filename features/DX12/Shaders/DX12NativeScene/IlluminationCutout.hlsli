#ifndef ILLUMINATION_CUTOUT_HLSLI
#define ILLUMINATION_CUTOUT_HLSLI
#include "Common/IlluminationMaterialFlags.hlsli"
#include "Common/NativeGeometryMasks.hlsli"

ByteAddressBuffer StaticAlpha : register(t2, space2);
ByteAddressBuffer MovingAlpha : register(t3, space2);
ByteAddressBuffer Geometry[kHitGeometrySlots] : register(t0, space1);

float2 UnpackUV(uint bits)
{
	return float2(f16tof32(bits), f16tof32(bits >> 16));
}

HitPart FindPart(ByteAddressBuffer directory, HitInstance instance, uint count, uint primitive)
{
	HitPart part = (HitPart)0;
	part.tint = 1;
	part.textureIndex = kHitNoResource;
	part.glowTexture = kHitNoResource;
	part.responseTexture = kHitNoResource;
	part.responseScales = kHitUnitScales;
	part.maskTexture = kHitNoResource;
	part.physicalOffset = kHitNoResource;
	part.firstLayer = kHitNoResource;
	uint lo = instance.firstPart;
	uint hi = lo + instance.partCount;
	[loop] while (lo < hi)
	{
		const uint mid = lo + (hi - lo) / 2;
		const HitPart candidate = directory.Load<HitPart>(count * sizeof(HitInstance) + mid * sizeof(HitPart));
		if (candidate.firstTriangle <= primitive) {
			part = candidate;
			lo = mid + 1;
		} else {
			hi = mid;
		}
	}
	return part;
}

float2 InterpolateUV(uint3 packedUV, float2 b)
{
	return (1 - b.x - b.y) * UnpackUV(packedUV.x) + b.x * UnpackUV(packedUV.y) + b.y * UnpackUV(packedUV.z);
}

uint3 MovingIndices(HitInstance instance, uint primitive)
{
	return Geometry[NonUniformResourceIndex(instance.geometry + 1)].Load3(12 * primitive);
}

bool LoadTriangleUV(bool moving, HitInstance instance, HitPart part, uint primitive, out uint3 packed, out uint3 indices)
{
	packed = 0;
	indices = 0;
	if (instance.geometry == kHitNoResource || !part.hasUV)
		return false;
	if (moving) {
		if (instance.offset == kHitNoResource)
			return false;
		indices = MovingIndices(instance, primitive);
		[unroll] for (uint i = 0; i < 3; ++i)
			packed[i] = MovingDirectory.Load(instance.offset + 4 * indices[i]);
	} else {
		packed = Geometry[NonUniformResourceIndex(instance.geometry)].Load4(16 * (instance.offset + primitive)).yzw;
	}
	return true;
}

/** @brief Interpolates the texture coordinates of a static or moving hit. Returns false when the surface has none. */
bool SurfaceUV(bool moving, HitInstance instance, HitPart part, uint primitive, float2 barycentrics, out float2 uv)
{
	uint3 packed, indices;
	const bool mapped = LoadTriangleUV(moving, instance, part, primitive, packed, indices);
	uv = mapped ? InterpolateUV(packed, barycentrics) : 0;
	return mapped;
}

float4 SurfaceVertex(bool moving, HitInstance instance, uint primitive, float2 barycentrics, uint3 indices, bool mapped, out float4 extra)
{
	extra = 0;
	const uint flags = instance.attributeFlags;
	if (instance.geometry == kHitNoResource || !(flags & (kHitHasColor | kHitHasWeights)))
		return float4(1, 1, 1, 1);
	const uint base = instance.attributes + primitive * HitAttributeStride(flags) + ((flags & kHitHasTangent) ? 4u : 0u);
	const float3 bary = float3(1 - barycentrics.x - barycentrics.y, barycentrics);
	if (moving && !mapped)
		indices = MovingIndices(instance, primitive);
	float4 result = 0;
	[unroll] for (uint i = 0; i < 3; ++i)
	{
		uint2 data = 0;
		if (moving) {
			data = MovingDirectory.Load2(instance.attributes + 8 * indices[i]);
		} else if (flags & kHitHasWeights) {
			data = Geometry[NonUniformResourceIndex(instance.geometry)].Load2(base + 8 * i);
		} else {
			data.x = Geometry[NonUniformResourceIndex(instance.geometry)].Load(base + 4 * i);
		}
		result += float4((data.x >> uint4(0, 8, 16, 24)) & 255) * (bary[i] / 255.0f);
		extra += float4((data.y >> uint4(0, 8, 16, 24)) & 255) * (bary[i] / 255.0f);
	}
	return result;
}

float2 AddressHitUV(float2 uv, uint flags, uint side)
{
	const float edge = 0.5f / side;
	float2 result = frac(uv);
	if (flags & kPhysicalClampU)
		result.x = clamp(uv.x, edge, 1 - edge);
	if (flags & kPhysicalClampV)
		result.y = clamp(uv.y, edge, 1 - edge);
	return result;
}

float CutoutTexel(ByteAddressBuffer tiles, uint offset, uint side, uint2 coord)
{
	const uint2 p = coord & (side - 1);
	const uint index = p.y * side + p.x;
	const uint word = tiles.Load(offset + (index & ~3u));
	return float((word >> (8u * (index & 3u))) & 255u);
}

bool CutoutSample(ByteAddressBuffer tiles, HitPart part, float2 uv, float fade)
{
	const uint mask = tiles.Load(4 * part.textureIndex);
	if (mask == kHitNoResource)
		return false;
	const uint side = tiles.Load(mask);
	const uint offset = mask + 4;
	const float2 xy = AddressHitUV(uv, part.addressFlags, side) * side - 0.5f;
	const float2 w = frac(xy);
	const uint2 p = uint2(int2(floor(xy)));
	const float alpha = lerp(lerp(CutoutTexel(tiles, offset, side, p), CutoutTexel(tiles, offset, side, p + uint2(1, 0)), w.x),
		lerp(CutoutTexel(tiles, offset, side, p + uint2(0, 1)), CutoutTexel(tiles, offset, side, p + 1), w.x), w.y);
	return alpha * fade >= part.alphaCutoff;
}

bool AcceptResolvedCutout(bool moving, HitInstance instance, HitPart part, uint primitive, float2 barycentrics, bool caster = true)
{
	if (!caster && (part.flags & kIlluminationCasterOnly))
		return false;
	// A single actor BLAS may contain both solid equipment and cutout hair.
	if (!part.alphaCutoff)
		return true;
	uint3 packed, indices;
	if (part.textureIndex == kHitNoResource || !LoadTriangleUV(moving, instance, part, primitive, packed, indices))
		return false;
	const float2 uv = InterpolateUV(packed, barycentrics);
	float fade = 1;
	// Fur shells thin out through vertex alpha, which the raster test includes.
	[branch] if ((part.addressFlags & kPhysicalVertexAlpha) && (instance.attributeFlags & kHitHasColor))
	{
		float4 extra;
		fade = SurfaceVertex(moving, instance, primitive, barycentrics, indices, true, extra).a;
	}
	if (moving)
		return CutoutSample(MovingAlpha, part, uv, fade);
	return CutoutSample(StaticAlpha, part, uv, fade);
}

bool AcceptCutout(bool moving, uint index, uint primitive, float2 barycentrics, bool caster = true)
{
	if (index >= (moving ? MovingCount : StaticCount))
		return false;
	const uint address = index * sizeof(HitInstance);
	HitInstance instance;
	HitPart part;
	if (moving) {
		instance = MovingDirectory.Load<HitInstance>(address);
		part = FindPart(MovingDirectory, instance, MovingCount, primitive);
	} else {
		instance = StaticDirectory.Load<HitInstance>(address);
		part = FindPart(StaticDirectory, instance, StaticCount, primitive);
	}
	return AcceptResolvedCutout(moving, instance, part, primitive, barycentrics, caster);
}

#if defined(RTI_PIPELINE)
bool AcceptCutout(uint movingMask, uint primitive, float2 barycentrics)
{
	const bool moving = movingMask != 0;
	return AcceptCutout(moving, moving ? InstanceIndex() : InstanceID(), primitive, barycentrics, (movingMask & kDynamicCaster) != 0);
}
#endif
#endif
