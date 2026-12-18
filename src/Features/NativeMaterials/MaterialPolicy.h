#pragma once

#include <cstdint>
#include <array>
#include <string_view>

namespace NativeMaterials
{
	enum class Kind : uint32_t { Legacy, PBR, Complex, Parallax, Skin, Hair, Eye, Foliage, Water, Landscape, Distant, Effect };
	inline constexpr uint32_t kSubsurface = 1u, kCoat = 2u, kFuzz = 4u, kThin = 8u, kHair = 16u, kFaceTint = 32u, kHairTint = 64u, kModelSpaceNormal = 128u;
	// Water owns a disjoint interpretation of the feature bits.
	inline constexpr uint32_t kWaterProfile = 1u, kWaterFlow = 2u, kWaterBlendNormals = 4u, kWaterVertexUV = 8u;
	inline constexpr uint32_t kHeightAlpha = 256u;
	inline constexpr uint32_t kVertexColor = 1024u, kHasSpecular = 2048u;
	inline constexpr uint32_t kFaceMaps = 1u << 19, kLegacyInnerLayer = 1u << 20, kTreeAnimation = 1u << 21;
	inline constexpr uint32_t kCoatNormal = 4096u, kColoredCoat = 8192u, kInterlayer = 16384u, kFuzzRoughnessMap = 32768u;
	inline constexpr uint32_t kPbrFoliage = 65536u;
	inline constexpr uint32_t kSkinProfile = 131072u, kHairProfile = 262144u;
	inline constexpr uint32_t kHumanDiffusion = 1u << 22, kRooftop = 1u << 23;

	struct PbrParameters
	{
		std::array<float, 4> scales{ 1.f, 0.04f, 1.f, 0.04f }; // roughness, dielectric F0, displacement, coat F0
		std::array<float, 4> subsurface{ 1.f, 1.f, 1.f, 0.f }; // color, thickness
		std::array<float, 4> coat{ 1.f, 1.f, 1.f, 1.f }; // color, weight
		std::array<float, 4> fuzz{ 1.f, 1.f, 1.f, 0.f }; // color, weight
		std::array<float, 4> glint{}; // footprint scale, log density, microfacet roughness, density variation
		std::array<float, 4> thin{ 0.5f, 0.5f, 1.f, 1.f }; // front/back specular weights, back roughness scale, vertex AO strength
		std::array<float, 4> extra{ 1.f, -1.f, 0.75f, 0.f }; // coat roughness, fuzz roughness, SSS balance
	};
	inline constexpr uint32_t kAuthoredSnow = 512u;
	inline constexpr uint64_t kSnowNifFlag = 1ull << 60;

	constexpr uint32_t WinterMaterialFeatures(uint64_t flags, bool projected, bool actor)
	{
		return projected && !actor && (flags & kSnowNifFlag) != 0 ? kAuthoredSnow : 0u;
	}

	// NIF/TXST slots differ from shader register numbers and from TruePBR's repurposed layout.
	inline constexpr uint32_t kLegacyEnvironmentMaskSlot = 2, kLegacyGlowSlot = 3, kLegacyHeightSlot = 4;
	inline constexpr uint32_t kPbrEmissionSlot = 2, kPbrHeightSlot = 3, kPbrPropertiesSlot = 5;
	inline constexpr uint32_t kPbrFeature0Slot = 7, kPbrFeature1Slot = 6;

	// Full Native sees the unconverted NIF flags. Texture names do not select a layout.
	constexpr bool UsePbrLayout(bool definition, bool marker, bool packedSlot)
	{
		return definition || (marker && packedSlot);
	}
}
