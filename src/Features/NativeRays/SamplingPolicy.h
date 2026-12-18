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
		static constexpr std::array<const char*, 4> signalNames{ "DirectDiffuse", "DirectSpecular", "IndirectDiffuse", "IndirectSpecular" };
		static constexpr std::array<const char*, 4> signalLabels{ "Direct diffuse", "Direct specular", "Indirect diffuse", "Indirect specular" };
		std::array<bool, 4> checkerboard{}, quarter{};

		constexpr uint32_t PackLayout() const
		{
			uint32_t packed = 0;
			for (std::size_t i = 0; i < quarter.size(); ++i)
				packed |= (uint32_t(checkerboard[i]) | (uint32_t(quarter[i]) << 1)) << (2 * i);
			return packed;
		}

		constexpr uint64_t RawBytes(uint32_t width, uint32_t height) const
		{
			uint64_t bytes = uint64_t(width) * height * 52;
			for (std::size_t i = 0; i < quarter.size(); ++i) {
				uint64_t w = width, h = height;
				if (quarter[i]) { w = (w + 1) / 2; h = (h + 1) / 2; }
				if (checkerboard[i]) w = (w + 1) / 2;
				bytes += w * h * 4;
			}
			return bytes;
		}

		constexpr uint32_t Pack() const
		{
			uint32_t packed = 0;
			for (std::size_t i = 0; i < counts.size(); ++i)
				packed |= uint32_t(std::clamp(counts[i], minimum[i], maximum)) << (4 * i);
			return packed;
		}
	};
}
