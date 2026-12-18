#pragma once

#include "../../../package/Shaders/Common/NativePrimaryVisibilityABI.hlsli"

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
		static constexpr std::array<int, 4> minimum{ 0, 0, 0, 0 };
		static constexpr int maximum = 8;
		static constexpr std::array<const char*, 4> keys{
			"DirectShadowSamples", "IndirectSamples", "ReflectionSamples", "TransmissionSamples"
		};
		static constexpr std::array<const char*, 4> labels{
			"Direct local shadow rays", "Indirect rays per sampled pixel",
			"Reflection rays per pixel", "Optical transmission rays per rough interface"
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

		struct RegenerationGroup
		{
			uint32_t width = 0, height = 0, signals = 0, checker = 0;
		};

		constexpr std::array<RegenerationGroup, 2> RegenerationGroups(uint32_t width, uint32_t height) const
		{
			std::array<RegenerationGroup, 2> groups{};
			for (std::size_t i = 0; i < quarter.size(); ++i) {
				auto& group = groups[quarter[i] ? 1 : 0];
				group.signals |= 1u << i;
				if (checkerboard[i]) group.checker |= 1u << i;
			}
			for (std::size_t i = 0; i < groups.size(); ++i) {
				auto& group = groups[i];
				group.width = width >> i;
				group.height = height >> i;
				// Exact SDK checkerboard dimensions and exact 2x2 quarter blocks.
				if (!group.width || !group.height || (group.checker && (group.width & 1u)) ||
					(i && ((width | height) & 1u)))
					group.signals = group.checker = 0;
			}
			return groups;
		}

		constexpr uint64_t RawBytes(uint32_t width, uint32_t height) const
		{
			// Keep the full-resolution 52-byte guide and composition payload even
			// when individual lighting planes use sparse sampling.
			uint64_t bytes = uint64_t(width) * height * DX12Native::kNativeRawGuideBytes;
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
