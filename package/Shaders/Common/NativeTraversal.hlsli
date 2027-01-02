#ifndef NATIVE_TRAVERSAL_HLSLI
#define NATIVE_TRAVERSAL_HLSLI
#ifdef __cplusplus
#	include <cstdint>
namespace DX12Native
{
#	define TRAVERSAL_INDEX inline constexpr uint32_t
#else
#	define TRAVERSAL_INDEX static const uint
#endif
	TRAVERSAL_INDEX kStaticHitLaunch = 0u, kMovingHitLaunch = 1u;
	TRAVERSAL_INDEX kStaticShadowLaunch = 2u, kMovingShadowLaunch = 3u;
	TRAVERSAL_INDEX kStaticGlassLaunch = 4u, kMovingGlassLaunch = 5u;
	TRAVERSAL_INDEX kFixtureLaunch = 6u, kFixtureRejected = 7u;
	TRAVERSAL_INDEX kReceiverRejected = 8u, kCasterRejected = 9u;
	TRAVERSAL_INDEX kStaticGlassRejected = 10u, kMovingGlassRejected = 11u;
	TRAVERSAL_INDEX kContactRejected = 12u, kTintRejected = 13u;
	TRAVERSAL_INDEX kLampReuse = 14u, kDirectTapRejected = 15u, kEmptyDirectTile = 16u;
	TRAVERSAL_INDEX kTraversalCount = kEmptyDirectTile + 1u, kIndirectTraversalBase = 33u;
	TRAVERSAL_INDEX kDiffuseRejectedTaps = kIndirectTraversalBase + kTraversalCount;
	TRAVERSAL_INDEX kReflectionRejectedTaps = kDiffuseRejectedTaps + 1u;
	TRAVERSAL_INDEX kEmptyDiffuseGroups = kDiffuseRejectedTaps + 2u, kEmptyReflectionGroups = kDiffuseRejectedTaps + 3u;
	TRAVERSAL_INDEX kSpreadPositionsSkipped = kDiffuseRejectedTaps + 4u, kDiffuseHistoryStateSkips = kDiffuseRejectedTaps + 5u;
#undef TRAVERSAL_INDEX
#ifdef __cplusplus
}
#elif defined(TRAVERSAL_ENABLED)
void CountTraversal(uint index, uint amount = 1u)
{
	[branch] if (TRAVERSAL_ENABLED) {
		const uint address = (TRAVERSAL_BASE + index) * 4u;
		const bool uniformIndex = WaveActiveAllEqual(index);
		const uint count = WaveActiveSum(amount);
		if (uniformIndex ? WaveIsFirstLane() && count != 0u : amount != 0u) {
			uint ignored;
			TRAVERSAL_BUFFER.InterlockedAdd(address, uniformIndex ? count : amount, ignored);
		}
	}
}
#	undef TRAVERSAL_ENABLED
#	undef TRAVERSAL_BUFFER
#	undef TRAVERSAL_BASE
#endif
#endif
