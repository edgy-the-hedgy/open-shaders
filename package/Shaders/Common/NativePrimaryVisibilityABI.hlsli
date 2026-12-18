#ifndef NATIVE_PRIMARY_VISIBILITY_ABI_HLSLI
#define NATIVE_PRIMARY_VISIBILITY_ABI_HLSLI

#ifdef __cplusplus
#include <cstdint>
namespace DX12Native
{
#define NATIVE_VISIBILITY_CONST inline constexpr uint32_t
#else
#define NATIVE_VISIBILITY_CONST static const uint
#endif
	NATIVE_VISIBILITY_CONST kPrimaryDiagnosticOff = 0u;
	NATIVE_VISIBILITY_CONST kPrimaryDiagnosticClear = 1u;
	NATIVE_VISIBILITY_CONST kPrimaryDiagnosticHit = 2u;
	NATIVE_VISIBILITY_CONST kPrimaryDiagnosticIdentity = 3u;
	NATIVE_VISIBILITY_CONST kPrimaryDiagnosticDistance = 4u;
	NATIVE_VISIBILITY_CONST kPrimaryDiagnosticDepth = 5u;
	NATIVE_VISIBILITY_CONST kPrimaryDiagnosticDomain = 6u;
	NATIVE_VISIBILITY_CONST kPrimaryDiagnosticNormals = 7u;
	NATIVE_VISIBILITY_CONST kPrimaryDiagnosticSmoothNormals = 8u;
	NATIVE_VISIBILITY_CONST kPrimaryDiagnosticUV = 9u;
	NATIVE_VISIBILITY_CONST kPrimaryDiagnosticVertexColor = 10u;
	NATIVE_VISIBILITY_CONST kPrimaryDiagnosticTextured = 11u;
	NATIVE_VISIBILITY_CONST kPrimaryDiagnosticMaterial = 12u;
	NATIVE_VISIBILITY_CONST kPrimaryDiagnosticHandedness = 13u;
	NATIVE_VISIBILITY_CONST kPrimaryDiagnosticTangents = 14u;
	NATIVE_VISIBILITY_CONST kPrimaryRendered = 15u;
	NATIVE_VISIBILITY_CONST kPrimaryDiagnosticOpacity = 16u;
	NATIVE_VISIBILITY_CONST kPrimaryDiagnosticDestination = 17u;
	NATIVE_VISIBILITY_CONST kPrimaryDiagnosticLayers = 18u;

	// Surface indices are local to their exact pinned static/dynamic TLAS publication.
	NATIVE_VISIBILITY_CONST kPrimaryStaticScene = 1u;
	NATIVE_VISIBILITY_CONST kPrimaryDynamicScene = 2u;
	NATIVE_VISIBILITY_CONST kPrimaryDynamicSurfaceBit = 0x80000000u;
	NATIVE_VISIBILITY_CONST kPrimaryMissSurface = 0xffffffffu;
	NATIVE_VISIBILITY_CONST kPrimaryUnavailableSurface = 0xfffffffeu;
	NATIVE_VISIBILITY_CONST kPrimaryMaxInstanceIndex = 0x00ffffffu;
	NATIVE_VISIBILITY_CONST kPrimaryVisibilityRecordBytes = 16u;
	NATIVE_VISIBILITY_CONST kNativeCompositionOffset = 48u;
	NATIVE_VISIBILITY_CONST kNativeRawGuideBytes = kNativeCompositionOffset + 4u;
	NATIVE_VISIBILITY_CONST kNativeRadianceRecordBytes = kNativeRawGuideBytes + 4u * 4u;
	NATIVE_VISIBILITY_CONST kNativeRadianceHistoryRecordBytes = 36u;
	NATIVE_VISIBILITY_CONST kNativeReconstruct = 4u;
	NATIVE_VISIBILITY_CONST kNativeRadianceHistoryValid = 8u;
	NATIVE_VISIBILITY_CONST kNativeCacheEnabled = 16u;
	NATIVE_VISIBILITY_CONST kNativeCachePreviousValid = 32u;
	NATIVE_VISIBILITY_CONST kNativeAmdCacheEnabled = 64u;
	NATIVE_VISIBILITY_CONST kNativeAmdCachePredict = 128u;
	NATIVE_VISIBILITY_CONST kNativeFilterEnabled = 256u;
	NATIVE_VISIBILITY_CONST kNativeCacheMeasure = 1024u;
	NATIVE_VISIBILITY_CONST kNativeAmdCacheTrain = 2048u;
	NATIVE_VISIBILITY_CONST kNativeCacheOverlay = 4096u;
	NATIVE_VISIBILITY_CONST kNativeCompositeLighting = 8192u;
	NATIVE_VISIBILITY_CONST kNativeStaticVisibilityReady = 16384u;
	NATIVE_VISIBILITY_CONST kNativeCacheLogShift = 16u;
	NATIVE_VISIBILITY_CONST kNativeCacheEntries = 65536u;
	NATIVE_VISIBILITY_CONST kNativeCacheRecordBytes = 32u;

#undef NATIVE_VISIBILITY_CONST
#ifdef __cplusplus
	struct PrimaryVisibilityRecord
	{
		uint32_t surface, primitive, barycentrics;
		float distance;
	};
	static_assert(sizeof(PrimaryVisibilityRecord) == kPrimaryVisibilityRecordBytes);
}
#endif
#endif
