#ifndef RTI_PRIMARY_MATERIAL
#define RTI_PRIMARY_MATERIAL
#include "Common/DirectLightingABI.hlsli"
#include "Common/IlluminationBins.hlsli"
#include "NativeLightFalloff.hlsli"

StructuredBuffer<HitLight> Lights : register(t8);
Texture2D<uint> Clusters : register(t9);
#include "PhysicalLighting.hlsli"

float2 PrimaryBarycentrics(uint3 record)
{
	return float2(record.z & kPrimaryBaryMax, record.z >> 16) / kPrimaryBaryMax;
}

bool Differential(uint2 p, uint2 axis, uint3 record, uint3 packedUV, SurfaceFrame f, out float2 deltaUV, out float3 deltaPosition)
{
	deltaUV = 0;
	deltaPosition = 0;
	[unroll] for (int signAxis = 1; signAxis >= -1; signAxis -= 2) {
		const int2 q = int2(p) + int2(axis) * signAxis;
		if (any(q < 0) || any(q >= int2(Size)))
			continue;
		const uint3 neighbor = PrimaryHit(uint2(q));
		if (any(neighbor.xy != record.xy))
			continue;
		const float2 uv = InterpolateUV(packedUV, PrimaryBarycentrics(neighbor));
		deltaUV = (uv - f.uv) * signAxis;
		deltaPosition = (ViewRay(uint2(q)) * abs(asfloat(PrimaryDepth[q])) + f.distanceToEye * f.v) * signAxis;
		return all(isfinite(deltaPosition)) && all(isfinite(deltaUV));
	}
	return false;
}

void BuildFrame(uint2 p, uint3 record, uint3 packedUV, inout SurfaceFrame f)
{
	float2 u, v;
	float3 x, y;
	const bool horizontal = Differential(p, uint2(1, 0), record, packedUV, f, u, x);
	const bool vertical = Differential(p, uint2(0, 1), record, packedUV, f, v, y);
	[branch] if (!horizontal || !vertical) {
		float2 diagonalUV;
		float3 diagonalPosition;
		if (horizontal == vertical || !Differential(p, uint2(1, 1), record, packedUV, f, diagonalUV, diagonalPosition))
			return;
		if (!horizontal) {
			u = diagonalUV - v;
			x = diagonalPosition - y;
		} else {
			v = diagonalUV - u;
			y = diagonalPosition - x;
		}
	}
	// The absolute UV area shrinks quadratically as the camera approaches a face.
	// Reject collinear derivatives using the squared sine of their angle instead.
	const float determinantUV = u.x * v.y - u.y * v.x;
	const float areaScale = dot(u, u) * dot(v, v);
	if (!(determinantUV * determinantUV > EPSILON_LENGTH_SQ_DEGENERATE * areaScale))
		return;
	const float3 n = SafeDirection(cross(SafeDirection(x, 0), SafeDirection(y, 0)), f.n);
	f.n = dot(n, f.v) < 0 ? -n : n;
	const float3 tangent = (x * v.y - y * u.y) / determinantUV;
	const float3 bitangent = (y * u.x - x * v.x) / determinantUV;
	f.t = SafeDirection(tangent - f.n * dot(tangent, f.n), 0);
	f.b = cross(f.n, f.t) * sign(dot(cross(f.n, f.t), bitangent));
	f.span = max(length(u), length(v));
	f.footprint = kHitSecondaryFootprint * saturate(f.span * kHitTextureSide);
}

/** @brief Rejects a traced surface that the raster did not draw, such as the tinted back of a fringe or its baked cutout edge. */
float RasterAgreement(float3 rasterBase, float3 expectedBase)
{
	static const float2 kTolerance = float2(1.25f, 1.6f);
	static const float kDarkFloor = 0.02f;
	const float drawn = RaytracedIllumination::PeakChannel(rasterBase) + kDarkFloor;
	const float traced = RaytracedIllumination::PeakChannel(expectedBase) + kDarkFloor;
	return 1 - smoothstep(kTolerance.x, kTolerance.y, max(drawn / traced, traced / drawn));
}

/** @brief Moves the raster normal to the displaced texel without leaving the relief of the original texel behind. */
float3 DisplacedNormal(SurfaceFrame f, PhysicalSurface m, float3 rasterNormal, float agreement)
{
	// One minus the cosine of about 8 and 20 degrees.
	static const float2 kDisagreement = float2(0.01f, 0.06f);
	const float3 moved = SafeDirection(ReorientNormal(rasterNormal, m.normal, m.referenceNormal), rasterNormal);
	if (!m.sharpNormal)
		return moved;
	// On flat texels the difference is the smooth curvature of the mesh, which only the raster normal holds.
	const float slope = 1 - min(dot(m.referenceNormal, f.n), dot(m.normal, f.n));
	const float mismatch = 1 - dot(rasterNormal, m.referenceNormal);
	const float direct = smoothstep(kDisagreement.x, kDisagreement.y, slope) * smoothstep(kDisagreement.x, kDisagreement.y, mismatch);
	return SafeDirection(lerp(moved, m.normal, direct * agreement), moved);
}

void ComposeReceiver(SurfaceFrame f, HitPart part, float3 rasterNormal, float3 rasterBase, float gloss, float3 lobe, float overlay, inout PhysicalSurface m)
{
	const float3 atlasBase = m.base;
	const bool extended = overlay >= kIlluminationExtendedMask;
	const bool marked = overlay >= kIlluminationDryMask && !extended;
	const float agreement = m.shifted && marked ? RasterAgreement(rasterBase, m.expectedBase) : 1;
	if (marked || (m.flags & (kPhysicalSkin | kPhysicalHair | kPhysicalDecal | kPhysicalParallax | kPhysicalComplex)) || part.firstLayer != kHitNoResource) {
		// The raster holds finer detail than the atlas, and scaling it would leave that detail at the original texel.
		m.base = lerp(m.shifted ? rasterBase * m.reliefTint : rasterBase, atlasBase, m.shifted && m.sharpBase && marked ? agreement : 0);
	}
	const float mapOpenness = dot(m.normal, f.n);
	// Rotate from the original atlas normal toward the displaced one, preserving fine raster detail.
	m.normal = m.shifted && any(f.t) ? DisplacedNormal(f, m, rasterNormal, agreement) : rasterNormal;
	if (!(m.flags & kPhysicalCoatNormal))
		m.coatNormal = m.normal;
	ApplyClimate(f, part.flags, m);
	const uint bloodMask = extended ? kIlluminationExtendedBloodMask : kIlluminationBloodMask;
	const uint dryMask = extended ? kIlluminationExtendedMask : kIlluminationDryMask;
	const bool blood = overlay >= bloodMask;
	const float coverage = saturate(overlay - (blood ? bloodMask : dryMask));
	if (blood) {
		m.rmaos.rga = lerp(m.rmaos.rga, float3(1 - gloss, 0, kNeutralF0), coverage);
		m.coat *= 1 - coverage;
		m.fuzz *= 1 - coverage;
		m.thickness = lerp(m.thickness, 1, coverage);
		m.emission *= 1 - coverage;
	} else if (coverage > 0) {
		const float resistant = max(m.coat, m.rmaos.g);
		m.base = lerp(m.base, atlasBase, resistant * coverage);
		m.coatRoughness = lerp(m.coatRoughness, 1 - gloss, coverage);
		m.coatF0 = lerp(m.coatF0, max(NativeSnowF0, RaytracedIllumination::PeakChannel(lobe)), coverage);
		m.coat = max(m.coat, coverage);
		m.coatNormal = rasterNormal;
		m.normal = rasterNormal;
	}
	m.rmaos.r = max(m.rmaos.r, kMinimumRoughness);
	m.smoothing = max(0, mapOpenness - dot(m.normal, f.n));
	m.base = saturate(m.base);
}

float3 PreviewMaterial(uint mode, PhysicalSurface m, bool moving)
{
	if (mode == kViewAlbedo) return m.base;
	if (mode == kViewMetallic) return m.rmaos.ggg;
	if (mode == kViewRoughness) return m.rmaos.rrr;
	if (mode == kViewAO) return m.rmaos.bbb;
	if (mode == kViewEmission) return m.emission;
	if (mode == kViewHeight) return m.height.xxx;
	if (m.map == kHitNoResource) return float3(0, 1, 1);
	const HitTexture tex = Textures[m.map + (moving ? StaticTextures : 0)];
	if (tex.averageAlpha < 0) return tex.mip == kHitMissingTexture ? float3(1, 0, 0) : float3(0.5f, 0, 1);
	if (tex.tile == kHitNoResource) return float3(1, 0.5f, 0);
	const float kPreviewMaxLevel = 10;
	if (mode == kViewMip) return saturate(tex.mip / kPreviewMaxLevel).xxx;
	if (mode == kViewResolution) return saturate(log2(max(1u, tex.side)) / kPreviewMaxLevel).xxx;
	return tex.detailTile == kHitNoResource ? float3(0, 0.35f, 1) : float3(0, 1, 0);
}

bool PrimaryMaterial(uint2 p, uint3 record, float3 position, float3 rasterNormal, bool moving, float distanceToEye,
	float3 rasterBase, float gloss, float3 lobe, float overlay, out SurfaceFrame f, out PhysicalSurface m, out float3 reason)
{
	f = (SurfaceFrame)0;
	m = (PhysicalSurface)0;
	reason = float3(1, 0, 1);
	const uint index = record.x & ~kPrimaryMoving;
	if (record.x == kHitNoResource || ((record.x & kPrimaryMoving) != 0) != moving ||
		index >= (moving ? MovingCount : StaticCount))
		return false;
	const uint address = index * sizeof(HitInstance);
	HitInstance instance;
	if (moving)
		instance = MovingDirectory.Load<HitInstance>(address);
	else
		instance = StaticDirectory.Load<HitInstance>(address);
	reason = overlay >= kIlluminationDryMask ? float3(1, 1, 0) : 0;
	if (!(instance.materialKey & kHitHasResponse) || !instance.partCount)
		return false;
	HitPart part;
	if (moving)
		part = FindPart(MovingDirectory, instance, MovingCount, record.y);
	else
		part = FindPart(StaticDirectory, instance, StaticCount, record.y);
	if ((part.flags & (kIlluminationTranslucent | kIlluminationGlass)) ||
		(part.physicalOffset == kHitNoResource && part.firstLayer == kHitNoResource && part.responseTexture == kHitNoResource))
		return false;
	f.primary = true;
	f.moving = moving;
	f.n = rasterNormal;
	f.world = position + CameraAdjust.xyz;
	f.v = -ViewRay(p);
	f.distanceToEye = distanceToEye;
	const float2 bary = PrimaryBarycentrics(record);
	uint3 packedUV, indices;
	f.mapped = LoadTriangleUV(moving, instance, part, record.y, packedUV, indices);
	f.uv = f.mapped ? InterpolateUV(packedUV, bary) : 0;
	f.span = rcp(float(kHitTextureSide));
	[branch] if (f.mapped && (part.physicalOffset != kHitNoResource || part.firstLayer != kHitNoResource))
		BuildFrame(p, record, packedUV, f);
	if (!ReadPhysicalSurface(f, instance, part, record.y, bary, indices, m)) {
		if (part.responseTexture != kHitNoResource) {
			const HitTexture map = Textures[part.responseTexture + (moving ? StaticTextures : 0)];
			reason = map.mip == kHitMissingTexture ? float3(1, 0, 0) : float3(0.5f, 0, 1);
		}
		return false;
	}
	// Do not displace a raster surface twice or attach an underlying material to a blended draw.
	if (((m.flags & (kPhysicalParallax | kPhysicalComplex)) != 0) != (overlay >= kIlluminationExtendedMask))
		return false;
	ComposeReceiver(f, part, rasterNormal, rasterBase, gloss, lobe, overlay, m);
	return all(isfinite(m.base)) && all(isfinite(m.normal)) && all(isfinite(m.rmaos));
}
#endif
