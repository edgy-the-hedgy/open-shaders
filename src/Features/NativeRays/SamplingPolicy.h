#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstddef>

namespace NativeRays
{
	struct SamplingPolicy
	{
		// Primary visibility, emission and atmosphere are deterministic full-resolution inputs.
		// Direct samples are local shadow rays; the sun is always evaluated separately.
		static constexpr std::array<int, 4> defaults{ 4, 1, 1, 1 };
		static constexpr std::array<int, 4> minimum{ 0, 1, 1, 1 };
		static constexpr int maximum = 8;
		static constexpr std::array<const char*, 4> keys{
			"DirectShadowSamples", "IndirectSamples", "ReflectionSamples", "TransmissionSamples"
		};
		static constexpr std::array<const char*, 4> labels{
			"Direct local shadow rays", "Indirect rays per sampled pixel",
			"Reflection rays per pixel", "Transmission rays per rough interface"
		};
		std::array<int, 4> counts = defaults;

		constexpr uint32_t Pack() const
		{
			uint32_t packed = 0;
			for (std::size_t i = 0; i < counts.size(); ++i)
				packed |= uint32_t(std::clamp(counts[i], minimum[i], maximum)) << (4 * i);
			return packed;
		}
	};
}
