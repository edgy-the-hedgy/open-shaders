#pragma once

#include <algorithm>
#include <cstdint>
#include <span>

namespace DX12
{
	// An empty watch is the initial inventory phase; all object changes invalidate it.
	inline bool CaptureAffected(std::span<const uint32_t> sortedReferences, uint32_t formID)
	{
		return formID && (sortedReferences.empty() || std::binary_search(sortedReferences.begin(), sortedReferences.end(), formID));
	}

	// Cold Full Native scene coverage takes precedence over transient frame rate.
	inline constexpr uint32_t kNativeAcquisitionBurstFrames = 60u;
	constexpr double NativeRuntimeCaptureSliceUs(bool warming)
	{
		return warming ? 8000.0 : 2000.0;
	}
	constexpr double NativeSceneCaptureSliceUs(bool loading, bool activeMissing)
	{
		return loading ? 20000.0 : activeMissing ? 12000.0 : 2000.0;
	}

	constexpr double EngineCaptureBudget(double requestedUs, double engineCpuFraction, bool shaderCompiling, unsigned requestedStage = 0)
	{
		const double cpuScale = 1.0 - 0.5 * std::clamp((engineCpuFraction - 0.70) / 0.20, 0.0, 1.0);
		const double stageScale = 1.0 - 0.5 * double(std::min(requestedStage, 8u)) / 8.0;
		return requestedUs * (shaderCompiling ? 0.5 : std::min(cpuScale, stageScale));
	}
}
