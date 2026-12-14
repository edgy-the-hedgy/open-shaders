#ifndef NATIVE_GEOMETRY_ABI_HLSLI
#define NATIVE_GEOMETRY_ABI_HLSLI

#ifdef __cplusplus
#include <array>
#include <cstddef>
#include <cstdint>
namespace NativeGeometry
{
	inline constexpr uint32_t kGeometryHasTriangles = 1u;
	inline constexpr uint32_t kGeometryAlphaBaked = 2u;
	struct SurfaceRecord
	{
		uint32_t bufferIndex = 0, vertexOffset = 0, indexOffset = 0, triangleCount = 0;
		uint32_t vertexCount = 0, flags = 0, stableIdentityLow = 0, stableIdentityHigh = 0;
		std::array<float, 12> transform{};
	};
	static_assert(sizeof(SurfaceRecord) == 80 && offsetof(SurfaceRecord, transform) == 32);
}
#else
static const uint kGeometryHasTriangles = 1u;
static const uint kGeometryAlphaBaked = 2u;
struct NativeGeometrySurface
{
	uint bufferIndex, vertexOffset, indexOffset, triangleCount;
	uint vertexCount, flags, stableIdentityLow, stableIdentityHigh;
	float4 row0, row1, row2;
};
#endif

#endif
