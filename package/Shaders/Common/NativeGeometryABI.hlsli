#ifndef NATIVE_GEOMETRY_ABI_HLSLI
#define NATIVE_GEOMETRY_ABI_HLSLI

#ifdef __cplusplus
#include <array>
#include <cstddef>
#include <cstdint>
namespace NativeGeometry
{
	inline constexpr uint32_t kCharacterBindStride = 44u, kGeometryCharacterRain = 131072u, kGeometryHeldWeapon = 262144u;
	inline constexpr uint32_t kGeometryHasTriangles = 1u;
	inline constexpr uint32_t kGeometryHasProjection = 4096u;
	inline constexpr uint32_t kGeometryFurShell = 8192u, kGeometryFurRoot = 16384u, kGeometryModelPalette = 32768u, kGeometryHasEye = 65536u;
	inline constexpr uint32_t kGeometryAlphaBaked = 2u;
	inline constexpr uint32_t kGeometryHasUV = 4u, kGeometryHasNormal = 8u, kGeometryHasTangent = 16u, kGeometryHasColor = 32u, kGeometryHasHandedness = 64u, kGeometryHasPreviousTransform = 128u, kGeometryPosedAttributes = 256u, kGeometryRigidMover = 512u, kGeometryHasPreviousPositions = 1024u, kGeometryHasLandWeights = 2048u;
	struct SurfaceRecord
	{
		uint32_t bufferIndex = 0, vertexOffset = 0, indexOffset = 0, triangleCount = 0;
		uint32_t vertexCount = 0, flags = 0, stableIdentityLow = 0, stableIdentityHigh = 0;
		std::array<float, 12> transform{};
		uint32_t attributeBuffer = 0, attributeOffset = 0, materialIndex = UINT32_MAX, clampMode = 3;
		std::array<float, 4> uvTransform{ 1, 1, 0, 0 };
		std::array<float, 12> previousTransform{};
		uint32_t materialIdentityLow = 0, materialIdentityHigh = 0;
		// Static alpha-baked geometry and animated actor positions are mutually exclusive.
		union {
			uint32_t alphaProvenanceOffset = 0;
			uint32_t previousFirstVertex;
		};
		uint32_t attributeVertexCount = 0;
		uint32_t normalIndex = UINT32_MAX, propertiesIndex = UINT32_MAX, heightIndex = UINT32_MAX, emissionIndex = UINT32_MAX;
		uint32_t materialKind = 0, featureIndex = UINT32_MAX, feature2Index = UINT32_MAX, materialFeatures = 0;
		uint32_t previousPositionBuffer = UINT32_MAX, landWeightOffset = UINT32_MAX, translucency = 0, translucencyAlpha = 255;
		std::array<uint32_t, 5> landDiffuse{ UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX };
		std::array<uint32_t, 5> landNormal{ UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX };
		uint32_t materialTint = 0xffffffffu, materialGloss = 0x0a3db851u;
		std::array<float, 4> pbrScales{ 1.f, 0.04f, 1.f, 0.04f }, pbrSubsurface{ 1.f, 1.f, 1.f, 0.f }, pbrCoat{ 1.f, 1.f, 1.f, 1.f }, pbrFuzz{ 1.f, 1.f, 1.f, 0.f }, pbrExtra{ 1.f, -1.f, 0.75f, 0.f };
		std::array<uint32_t, 5> landProperties{ UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX };
		std::array<uint32_t, 5> landHeight{ UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX };
		std::array<std::array<float, 4>, 5> landPbrScales{};
	};
	static_assert(sizeof(SurfaceRecord) == 472 && offsetof(SurfaceRecord, transform) == 32);
	// Sorted by TLAS instance then BLAS primitive range. A part's attributes
	// are local to firstVertex; intersection indices still address the whole BLAS.
	struct DynamicPartRecord
	{
		SurfaceRecord surface;
		uint32_t instance = 0, firstPrimitive = 0, firstVertex = 0, indexBuffer = 0;
		uint32_t alphaTest = 0, vertexAlpha = 0;
		float alphaThreshold = 0, materialAlpha = 1;
		uint32_t bindBuffer = UINT32_MAX; // Same global vertex order as the skinned BLAS.
	};
	static_assert(sizeof(DynamicPartRecord) == 508 && offsetof(DynamicPartRecord, bindBuffer) == 504 && offsetof(DynamicPartRecord, instance) == 472 && offsetof(DynamicPartRecord, alphaTest) == 488);
	constexpr bool ValidDynamicRange(uint32_t first, uint32_t count, uint32_t total)
	{
		return count != 0 && first <= total && count <= total - first;
	}
}
#else
static const uint kCharacterBindStride = 44u, kGeometryCharacterRain = 131072u, kGeometryHeldWeapon = 262144u;
static const uint kGeometryHasTriangles = 1u;
static const uint kGeometryHasProjection = 4096u;
static const uint kGeometryFurShell = 8192u, kGeometryFurRoot = 16384u, kGeometryModelPalette = 32768u, kGeometryHasEye = 65536u;
static const uint kGeometryAlphaBaked = 2u;
static const uint kGeometryHasUV = 4u, kGeometryHasNormal = 8u, kGeometryHasTangent = 16u, kGeometryHasColor = 32u, kGeometryHasHandedness = 64u, kGeometryHasPreviousTransform = 128u, kGeometryPosedAttributes = 256u, kGeometryRigidMover = 512u, kGeometryHasPreviousPositions = 1024u, kGeometryHasLandWeights = 2048u;
struct NativeGeometrySurface
{
	uint bufferIndex, vertexOffset, indexOffset, triangleCount;
	uint vertexCount, flags, stableIdentityLow, stableIdentityHigh;
	float4 row0, row1, row2;
	uint attributeBuffer, attributeOffset, materialIndex, clampMode;
	float4 uvTransform;
	float4 previousRow0, previousRow1, previousRow2;
	uint materialIdentityLow, materialIdentityHigh;
	uint alphaProvenanceOffset, attributeVertexCount; // previousFirstVertex on non-rigid animated parts
	uint normalIndex, propertiesIndex, heightIndex, emissionIndex;
	uint materialKind, featureIndex, feature2Index, materialFeatures;
	uint previousPositionBuffer, landWeightOffset; uint translucency, translucencyAlpha;
	uint landDiffuse[5];
	uint landNormal[5];
	uint materialTint, materialGloss;
	float4 pbrScales, pbrSubsurface, pbrCoat, pbrFuzz, pbrExtra;
	uint landProperties[5];
	uint landHeight[5];
	float4 landPbrScales[5];
};
struct NativeDynamicPart
{
	NativeGeometrySurface surface;
	uint instance, firstPrimitive, firstVertex, indexBuffer;
	uint alphaTest, vertexAlpha;
	float alphaThreshold, materialAlpha;
	uint bindBuffer;
};
#endif

#endif
