#pragma once

#include <cstdint>

namespace NativeRays
{
	enum class RadianceCacheMode : uint32_t { Off, NativeSpatial, AmdFsr };

	constexpr RadianceCacheMode SanitizeCacheMode(uint32_t value)
	{
		return value <= uint32_t(RadianceCacheMode::AmdFsr) ? static_cast<RadianceCacheMode>(value) : RadianceCacheMode::NativeSpatial;
	}

	// Do not label the spatial hash cache as AMD's neural provider. Selecting an
	// unavailable provider leaves ray tracing operational without that cache.
	constexpr RadianceCacheMode EffectiveCacheMode(RadianceCacheMode requested, bool amdAvailable)
	{
		return requested == RadianceCacheMode::AmdFsr && !amdAvailable ? RadianceCacheMode::Off : requested;
	}
	inline constexpr bool kAmdRadianceCacheImplemented = true;
	inline constexpr uint32_t kAmdTrainingPeriod = 32;
	constexpr uint32_t AmdTrainingCapacity(uint32_t pixels, uint32_t period = kAmdTrainingPeriod) { period = period ? period : 1; return pixels / period + uint32_t(pixels % period != 0); }
	inline constexpr const char* CacheName(RadianceCacheMode mode)
	{
		switch (mode) {
		case RadianceCacheMode::NativeSpatial: return "Native spatial";
		case RadianceCacheMode::AmdFsr: return "AMD FSR";
		default: return "Off";
		}
	}
}
