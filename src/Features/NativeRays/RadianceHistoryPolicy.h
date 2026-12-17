#pragma once

#include <cstdint>
#include <limits>

namespace NativeRays
{
	inline constexpr uint64_t kMaxRadianceHistoryBytes = 512ull * 1024 * 1024;

	constexpr bool AdmitRadianceHistory(uint64_t bufferBytes, uint64_t tracked, uint64_t allowance)
	{
		return bufferBytes && bufferBytes != std::numeric_limits<uint64_t>::max() &&
			bufferBytes <= kMaxRadianceHistoryBytes / 3 && tracked <= allowance &&
			bufferBytes <= (allowance - tracked) / 3;
	}

	constexpr bool ConsecutiveRadianceFrame(uint32_t previous, uint64_t previousGeneration,
		uint32_t current, uint64_t generation, bool cameraHistoryValid)
	{
		return cameraHistoryValid && previousGeneration == generation && current - previous == 1u;
	}
}
