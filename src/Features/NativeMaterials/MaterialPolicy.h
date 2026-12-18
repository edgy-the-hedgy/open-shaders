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
	inline constexpr uint32_t kFaceMaps = 1u << 19, kLegacyInnerLayer = 1u << 20;
	inline constexpr uint32_t kCoatNormal = 4096u, kColoredCoat = 8192u, kInterlayer = 16384u, kFuzzRoughnessMap = 32768u;
	inline constexpr uint32_t kPbrFoliage = 65536u;
	inline constexpr uint32_t kSkinProfile = 131072u, kHairProfile = 262144u;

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
	inline constexpr uint32_t kAuthoredSnow = 512u, kSnowSurface = 1024u, kIceSurface = 2048u;
	inline constexpr uint64_t kSnowNifFlag = 1ull << 60;

	constexpr uint32_t WinterMaterialFeatures(std::string_view path, uint64_t flags, bool actor)
	{
		if (actor)
			return 0;
		const auto slash = path.find_last_of('\\');
		const auto name = slash == std::string_view::npos ? path : path.substr(slash + 1);
		if (name.starts_with("ice") || name.starts_with("glacier") ||
			path.find("\\ice\\") != std::string_view::npos || path.find("\\glaciers\\") != std::string_view::npos)
			return kIceSurface;
		if (name.starts_with("snow") || path.find("\\snow\\") != std::string_view::npos)
			return kSnowSurface;
		return (flags & kSnowNifFlag) != 0 ? kAuthoredSnow : 0u;
	}
	// NIF/TXST slots differ from shader register numbers and from TruePBR's repurposed layout.
	inline constexpr uint32_t kLegacyEnvironmentMaskSlot = 2, kLegacyGlowSlot = 3, kLegacyHeightSlot = 4;
	inline constexpr uint32_t kPbrEmissionSlot = 2, kPbrHeightSlot = 3, kPbrPropertiesSlot = 5;
	inline constexpr uint32_t kPbrFeature0Slot = 7, kPbrFeature1Slot = 6;

	constexpr bool PackedPbr(std::string_view path)
	{
		return path.ends_with("_rmaos.dds") || path.ends_with("_rma.dds");
	}

	constexpr bool HeightMap(std::string_view path)
	{
		return path.ends_with("_p.dds") || path.ends_with("_h.dds") || path.ends_with("_height.dds");
	}

	constexpr bool EmissionMap(std::string_view path)
	{
		return path.ends_with("_g.dds") || path.ends_with("_e.dds") || path.ends_with("_emissive.dds");
	}

	constexpr Kind Classify(std::string_view diffuse, std::string_view properties, std::string_view height)
	{
		if (diffuse.starts_with("textures\\water\\"))
			return Kind::Water;
		if (diffuse.starts_with("textures\\landscape\\lod\\") || diffuse.starts_with("textures\\terrain\\"))
			return Kind::Distant;
		if (diffuse.starts_with("textures\\landscape\\") && properties.empty() && height.empty())
			return Kind::Landscape;
		if (PackedPbr(properties))
			return Kind::PBR;
		if (properties.ends_with("_m.dds") || properties.ends_with("_cm.dds"))
			return Kind::Complex;
		if (HeightMap(height))
			return Kind::Parallax;
		if (diffuse.starts_with("textures\\actors\\character\\")) {
			if (diffuse.find("eyes\\") != std::string_view::npos)
				return Kind::Eye;
			if (diffuse.find("hair") != std::string_view::npos)
				return Kind::Hair;
			if (diffuse.find("body") != std::string_view::npos || diffuse.find("head") != std::string_view::npos ||
				diffuse.find("hands") != std::string_view::npos || diffuse.find("feet") != std::string_view::npos ||
				diffuse.find("facegen") != std::string_view::npos)
				return Kind::Skin;
		}
		if (diffuse.starts_with("textures\\plants\\") || diffuse.starts_with("textures\\grass\\"))
			return Kind::Foliage;
		return Kind::Legacy;
	}
}
