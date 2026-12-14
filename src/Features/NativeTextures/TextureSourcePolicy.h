#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <string_view>
#include <utility>

namespace NativeTextures
{
	inline constexpr uint32_t kAuthoredSlots = 8;
	inline constexpr uint64_t kDDSMinimumHeaderBytes = 4 + 124;
	inline constexpr uint64_t kDDSMaximumHeaderBytes = kDDSMinimumHeaderBytes + 20;
	inline constexpr uint32_t kNormalSlot = 1;
	inline constexpr uint32_t kNormalRole = 1u << kNormalSlot;
	inline constexpr const char* kNormalDummyAsset = "textures\\communityshaders\\nativepbr\\dummy_normal.dds";
	inline constexpr std::string_view kDummyPrefix = "textures\\communityshaders\\nativepbr\\dummy_";

	/** @brief Initial substitution candidates are unshared normal maps of ordinary world materials. */
	constexpr bool NormalCandidate(std::string_view path, uint32_t roles, bool ordinaryMaterial)
	{
		if (!ordinaryMaterial || roles != kNormalRole || path.starts_with(kDummyPrefix))
			return false;
		constexpr std::array worldPrefixes{
			std::string_view{ "textures\\architecture\\" }, std::string_view{ "textures\\clutter\\" },
			std::string_view{ "textures\\dungeons\\" }, std::string_view{ "textures\\landscape\\" },
			std::string_view{ "textures\\terrain\\" }, std::string_view{ "textures\\furniture\\" }
		};
		for (const auto prefix : worldPrefixes)
			if (path.starts_with(prefix))
				return true;
		return false;
	}

	// Validate the full mip payload and a conservative copy footprint before
	// suppressing an engine allocation. Pitch is supplied by the actual format decoder.
	template <class Pitch>
	bool DDSMipChainFits(uint64_t width, uint64_t height, uint64_t mips, uint64_t sourceBytes,
		uint64_t sourceLimit, uint64_t stagingLimit, uint64_t rowAlignment, uint64_t placementAlignment, Pitch pitch)
	{
		if (!width || !height || !mips || sourceBytes < kDDSMinimumHeaderBytes || sourceBytes > sourceLimit ||
			!rowAlignment || !placementAlignment)
			return false;
		const auto align = [](uint64_t value, uint64_t alignment, uint64_t limit, uint64_t& aligned) {
			const auto padding = (alignment - value % alignment) % alignment;
			if (value > limit || padding > limit - value)
				return false;
			aligned = value + padding;
			return true;
		};
		uint64_t payload = kDDSMinimumHeaderBytes, staging = 0;
		for (uint64_t mip = 0; mip < mips; ++mip) {
			const auto [row, slice] = pitch(width, height);
			if (!row || !slice || slice % row || slice > sourceBytes - payload)
				return false;
			payload += slice;
			uint64_t alignedRow = 0, offset = 0;
			if (!align(row, rowAlignment, stagingLimit, alignedRow) ||
				!align(staging, placementAlignment, stagingLimit, offset) ||
				slice / row > (stagingLimit - offset) / alignedRow)
				return false;
			staging = offset + alignedRow * (slice / row);
			if (mip + 1 < mips && width == 1 && height == 1)
				return false;
			width = std::max<uint64_t>(1, width / 2);
			height = std::max<uint64_t>(1, height / 2);
		}
		return true;
	}

	/** @brief A DDS is eligible for a 2D normal-map substitute only with a nonempty single-surface mip chain. */
	constexpr bool NormalMetadataEligible(bool texture2D, bool cube, uint64_t arraySize, uint64_t width, uint64_t height, uint64_t mips)
	{
		return texture2D && !cube && arraySize == 1 && width > 0 && height > 0 && mips > 0;
	}
}
