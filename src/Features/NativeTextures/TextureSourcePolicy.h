#pragma once

#include <array>
#include <cstdint>
#include <string_view>

namespace NativeTextures
{
	inline constexpr uint32_t kAuthoredSlots = 8;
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

	/** @brief A DDS is eligible for a 2D normal-map substitute only with a nonempty single-surface mip chain. */
	constexpr bool NormalMetadataEligible(bool texture2D, bool cube, uint64_t arraySize, uint64_t width, uint64_t height, uint64_t mips)
	{
		return texture2D && !cube && arraySize == 1 && width > 0 && height > 0 && mips > 0;
	}
}
