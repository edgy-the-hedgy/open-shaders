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

	// Static surface indices are local to the exact pinned TLAS publication.
	NATIVE_VISIBILITY_CONST kPrimaryMissSurface = 0xffffffffu;
	NATIVE_VISIBILITY_CONST kPrimaryUnavailableSurface = 0xfffffffeu;
	NATIVE_VISIBILITY_CONST kPrimaryMaxInstanceIndex = 0x00ffffffu;
	NATIVE_VISIBILITY_CONST kPrimaryVisibilityRecordBytes = 16u;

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
