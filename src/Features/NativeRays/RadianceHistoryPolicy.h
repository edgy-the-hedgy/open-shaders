#pragma once

#include <cstdint>

namespace NativeRays
{
	inline constexpr uint64_t kMaxRadianceHistoryBytes = 512ull * 1024 * 1024;

	constexpr bool AdmitRadianceHistory(uint64_t rawBytes, uint64_t historyBytes, uint64_t tracked, uint64_t allowance)
	{
		if (!rawBytes || !historyBytes || tracked > allowance)
			return false;
		const auto remaining = allowance - tracked;
		return rawBytes <= kMaxRadianceHistoryBytes &&
			historyBytes <= (kMaxRadianceHistoryBytes - rawBytes) / 2 &&
			rawBytes <= remaining && historyBytes <= (remaining - rawBytes) / 2;
	}

	constexpr bool AdmitRadianceCache(uint64_t bytes, uint64_t tracked, uint64_t allowance)
	{
		return bytes && tracked <= allowance && bytes <= (allowance - tracked) / 2;
	}

	constexpr bool ConsecutiveRadianceFrame(uint32_t previous, uint64_t previousGeneration,
		uint32_t current, uint64_t generation, bool cameraHistoryValid)
	{
		return cameraHistoryValid && previousGeneration == generation && current - previous == 1u;
	}
}
