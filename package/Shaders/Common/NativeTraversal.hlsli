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
	TRAVERSAL_INDEX kTraversalCount = 14u, kIndirectTraversalBase = 33u;
#undef TRAVERSAL_INDEX
#ifdef __cplusplus
}
#else
void CountTraversal(uint index)
{
	[branch] if (TRAVERSAL_ENABLED) {
		const uint address = (TRAVERSAL_BASE + index) * 4u;
		const bool uniformIndex = WaveActiveAllEqual(index);
		const uint count = WaveActiveCountBits(true);
		if (!uniformIndex || WaveIsFirstLane()) {
			uint ignored;
			TRAVERSAL_BUFFER.InterlockedAdd(address, uniformIndex ? count : 1u, ignored);
		}
	}
}
#	undef TRAVERSAL_ENABLED
#	undef TRAVERSAL_BUFFER
#	undef TRAVERSAL_BASE
#endif
#endif
