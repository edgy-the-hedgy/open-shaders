#pragma once

#include "../NativeGeometry/NativeGeometryData.h"
#include "../NativeTextures/TextureSourcePolicy.h"
#include "RE/B/BSLightingShaderMaterialBase.h"
#include "RE/B/BSLightingShaderMaterialLandscape.h"
#include "RE/B/BSLightingShaderMaterialFacegenTint.h"
#include "RE/B/BSLightingShaderMaterialHairTint.h"
#include "RE/B/BSShaderProperty.h"
#include "RE/B/BSTextureSet.h"
#include "RE/N/NiSourceTexture.h"
#include "RE/N/NiRTTI.h"
#include "Utils/StringUtils.h"

#include <bit>
#include <cmath>

namespace NativeMaterials
{
	// Water uses a separate shader property, not BSLightingShaderMaterialBase.
	// Keep the RTTI check explicit instead of casting an unrelated material layout.
	inline bool IsWaterProperty(const RE::BSShaderProperty* property)
	{
		const auto* rtti = property ? property->GetRTTI() : nullptr;
		return rtti && rtti->GetName() && std::string_view(rtti->GetName()) == "BSWaterShaderProperty";
	}

	// Capture authored material inputs while the engine owns the shader property.
	inline NativeGeometry::MaterialSource CaptureMaterial(const RE::BSShaderMaterial* material, std::string_view alphaDiffusePath = {},
		const RE::BSShaderProperty* property = nullptr)
	{
		NativeGeometry::MaterialSource result;
		if (IsWaterProperty(property)) {
			result.kind = Kind::Water;
			// Optical defaults are independent of texture residency. The water property
			// is not layout-compatible with a lighting material or texture set.
			result.identity = 0x5741544552ull;
			return result;
		}
		if (!material || material->GetType() != RE::BSShaderMaterial::Type::kLighting)
			return result;
		const auto& lighting = *static_cast<const RE::BSLightingShaderMaterialBase*>(material);
		uint64_t hash = 14695981039346656037ull;
		const auto add = [&](uint8_t byte) { hash = (hash ^ byte) * 1099511628211ull; };
		std::array<std::string, NativeTextures::kAuthoredSlots> authoredPaths;
		if (const auto textures = lighting.GetTextureSet(); textures) {
			for (uint32_t slot = 0; slot < NativeTextures::kAuthoredSlots; ++slot) {
				std::string path;
				if (const auto* authored = textures->GetTexturePath(static_cast<RE::BSTextureSet::Texture>(slot)))
					path = Util::NormalizeTexturePath(authored);
				authoredPaths[slot] = path;
				add(uint8_t(slot));
				for (const unsigned char byte : path)
					add(byte);
				add(0);
				if (slot == 0)
					result.diffusePath = path;
				else if (slot == NativeTextures::kNormalSlot && Util::IsValidTexturePath(path))
					result.normalPath = path;
			}
		}
		const auto validSource = [](std::string_view path) {
			return Util::IsValidTexturePath(path) && !path.starts_with(NativeTextures::kDummyPrefix);
		};
		// Alpha-baked geometry must sample the same original diffuse as its coverage.
		const auto alphaSource = Util::NormalizeTexturePath(alphaDiffusePath);
		if (validSource(alphaSource))
			result.diffusePath = alphaSource;
		else if (!validSource(result.diffusePath) && lighting.diffuseTexture)
			result.diffusePath = Util::NormalizeTexturePath(lighting.diffuseTexture->name.c_str());
		if (!validSource(result.diffusePath))
			result.diffusePath.clear();
		if (!validSource(result.normalPath) && lighting.normalTexture)
			result.normalPath = Util::NormalizeTexturePath(lighting.normalTexture->name.c_str());
		if (!validSource(result.normalPath))
			result.normalPath.clear();
		for (const auto& path : authoredPaths) {
			if (!validSource(path))
				continue;
			if (NativeMaterials::PackedPbr(path))
				result.propertiesPath = path;
			else if (NativeMaterials::HeightMap(path))
				result.heightPath = path;
			else if (NativeMaterials::EmissionMap(path))
				result.emissionPath = path;
			else if (result.propertiesPath.empty() && (path.ends_with("_m.dds") || path.ends_with("_cm.dds")))
				result.propertiesPath = path;
		}
		result.kind = Classify(result.diffusePath, result.propertiesPath, result.heightPath);
		// Full Native leaves TruePBR's material replacement inactive, so this is
		// the original six-layer landscape layout (base plus five additional tiles).
		if (material->GetFeature() == RE::BSShaderMaterial::Feature::kMultiTexLandLODBlend) {
			const auto& landscape = *static_cast<const RE::BSLightingShaderMaterialLandscape*>(material);
			result.kind = Kind::Landscape;
			auto layers = std::make_shared<NativeGeometry::MaterialSource::LandscapeLayers>();
			for (size_t layer = 0; layer < layers->diffuse.size(); ++layer) {
				const auto path = [&](const auto& texture) {
					const auto name = texture ? Util::NormalizeTexturePath(texture->name.c_str()) : std::string{};
					return validSource(name) ? name : std::string{};
				};
				layers->diffuse[layer] = path(landscape.landscapeDiffuseTexture[layer]);
				layers->normal[layer] = path(landscape.landscapeNormalTexture[layer]);
			}
			result.landscape = std::move(layers);
		}
		using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
		// TruePBR uses the original NIF MenuScreen marker before converting the material.
		// Only interpret its slots on world geometry with a valid packed-map source.
		if (result.kind != Kind::Landscape && property && property->flags.any(Flag::kMenuScreen) && validSource(authoredPaths[5]))
			result.kind = Kind::PBR;
		if (result.kind == Kind::PBR) {
			if (validSource(authoredPaths[5])) result.propertiesPath = authoredPaths[5];
			if (validSource(authoredPaths[3])) result.heightPath = authoredPaths[3];
			if (validSource(authoredPaths[2])) result.emissionPath = authoredPaths[2];
			if (validSource(authoredPaths[7])) result.featurePath = authoredPaths[7];
			if (validSource(authoredPaths[6])) result.feature2Path = authoredPaths[6];
			if (property) {
				if (property->flags.any(Flag::kMultiLayerParallax)) result.features |= kCoat;
				else if (property->flags.any(Flag::kBackLighting)) result.features |= kHair;
				else {
					if (property->flags.any(Flag::kRimLighting)) result.features |= kSubsurface;
					if (property->flags.any(Flag::kSoftLighting)) result.features |= kFuzz;
					if (property->flags.any(Flag::kAnisotropicLighting, Flag::kEffectLighting)) result.features |= kThin;
				}
			}
		}
		using Feature = RE::BSShaderMaterial::Feature;
		const auto feature = material->GetFeature();
		if (result.kind != Kind::PBR && result.kind != Kind::Landscape &&
			(feature == Feature::kParallax || feature == Feature::kParallaxOcc) && validSource(authoredPaths[3])) {
			result.heightPath = authoredPaths[3];
			if (result.kind == Kind::Legacy)
				result.kind = Kind::Parallax;
		}
		if (result.kind == Kind::Complex && result.heightPath.empty() && validSource(result.propertiesPath)) {
			result.heightPath = result.propertiesPath;
			result.features |= kHeightAlpha;
		}
		if (result.kind != Kind::PBR) {
			if (feature == Feature::kFaceGen || feature == Feature::kFaceGenRGBTint)
				result.kind = Kind::Skin;
			else if (feature == Feature::kHairTint)
				result.kind = Kind::Hair;
			else if (feature == Feature::kEye)
				result.kind = Kind::Eye;
		}
		if (feature == Feature::kFaceGenRGBTint) {
			const auto& color = static_cast<const RE::BSLightingShaderMaterialFacegenTint*>(material)->tintColor;
			result.tint = { color.red, color.green, color.blue };
			result.features |= kFaceTint;
		} else if (feature == Feature::kHairTint) {
			const auto& color = static_cast<const RE::BSLightingShaderMaterialHairTint*>(material)->tintColor;
			result.tint = { color.red, color.green, color.blue };
			result.features |= kHairTint;
		}
		for (auto& value : result.tint)
			value = std::isfinite(value) ? std::clamp(value, 0.0f, 1.0f) : 1.0f;
		if (result.normalPath.ends_with("_msn.dds"))
			result.features |= kModelSpaceNormal;
		if (std::isfinite(lighting.specularPower) && lighting.specularPower > 0.0f)
			result.roughness = std::clamp(std::sqrt(2.0f / (lighting.specularPower + 2.0f)), 0.045f, 1.0f);
		if (std::isfinite(lighting.specularColorScale) && lighting.specularColorScale >= 0.0f) {
			const auto& color = lighting.specularColor;
			const float level = std::max({ color.red, color.green, color.blue });
			if (std::isfinite(level))
				result.specular = std::clamp(0.04f * level * lighting.specularColorScale, 0.0f, 0.95f);
		}
		// Include the effective path even when it came from a live texture binding.
		add(0xff);
		for (const auto* path : { &result.diffusePath, &result.normalPath, &result.propertiesPath, &result.heightPath, &result.emissionPath, &result.featurePath, &result.feature2Path }) {
			for (const unsigned char byte : *path)
				add(byte);
			add(0);
		}
		if (result.landscape)
			for (size_t layer = 0; layer < result.landscape->diffuse.size(); ++layer)
				for (const auto* path : { &result.landscape->diffuse[layer], &result.landscape->normal[layer] }) {
					for (const unsigned char byte : *path)
						add(byte);
					add(0);
				}
		add(uint8_t(result.kind));
		for (uint32_t shift = 0; shift < 32; shift += 8)
			add(uint8_t(result.features >> shift));
		const auto hashFloat = [&](float value) {
			const auto bits = std::bit_cast<uint32_t>(value);
			for (uint32_t shift = 0; shift < 32; shift += 8)
				add(uint8_t(bits >> shift));
		};
		for (float value : result.tint)
			hashFloat(value);
		hashFloat(result.roughness);
		hashFloat(result.specular);
		if (material->GetFeature() != RE::BSShaderMaterial::Feature::kDefault) {
			const auto featureValue = uint32_t(feature);
			for (uint32_t shift = 0; shift < 32; shift += 8)
				add(uint8_t(featureValue >> shift));
		}
		result.uvTransform = { lighting.texCoordScale[0].x, lighting.texCoordScale[0].y,
			lighting.texCoordOffset[0].x, lighting.texCoordOffset[0].y };
		for (float value : result.uvTransform)
			if (!std::isfinite(value))
				result.diffusePath.clear();
		result.clampMode = uint32_t(lighting.textureClampMode) & 3u;
		add(uint8_t(result.clampMode));
		for (const auto value : result.uvTransform) {
			const auto bits = std::bit_cast<uint32_t>(value);
			for (uint32_t shift = 0; shift < 32; shift += 8)
				add(uint8_t(bits >> shift));
		}
		if (!result.diffusePath.empty() || !result.normalPath.empty())
			result.identity = hash ? hash : 1;
		return result;
	}
}
