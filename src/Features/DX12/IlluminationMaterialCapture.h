#pragma once

#include "IlluminationCapture.h"
#include "IlluminationMaterialPolicy.h"
#include "../NativeGeometry/NativeVertexLayout.h"
#include "../NativeMaterials/MaterialPolicy.h"
#include "../NativeMaterials/Terrain.h"
#include "Globals.h"
#include "RE/B/BSLightingShaderMaterialBase.h"
#include "RE/B/BSLightingShaderMaterialFacegenTint.h"
#include "RE/B/BSLightingShaderMaterialHairTint.h"
#include "RE/B/BSLightingShaderProperty.h"
#include "RE/B/BSTextureSet.h"
#include "RE/N/NiSourceTexture.h"

namespace DX12
{
	/** @brief Copies diffuse parameters once from a live shadow caster, without retaining its game resources. */
	[[nodiscard]] inline IlluminationSource CaptureIlluminationSource(const RE::BSShaderProperty* property, RE::BSGraphics::VertexDesc desc)
	{
		IlluminationSource source;
		source.uvOffset = NativeGeometry::CaptureLayout(desc).uv;
		if (!property || !property->material || property->material->GetType() != RE::BSShaderMaterial::Type::kLighting)
			return source;
		const auto& lighting = *static_cast<const RE::BSLightingShaderMaterialBase*>(property->material);
		auto& part = source.material;
		if (const auto* path = lighting.diffuseTexture ? lighting.diffuseTexture->name.c_str() : nullptr)
			part.path = Util::NormalizeTexturePath(path);
		if (!Util::IsValidTexturePath(part.path)) {
			part.path.clear();
			if (const auto textures = lighting.GetTextureSet(); textures) {
				if (const auto* authored = textures->GetTexturePath(static_cast<RE::BSTextureSet::Texture>(0))) {
					auto path = Util::NormalizeTexturePath(authored);
					if (Util::IsValidTexturePath(path))
						part.path = std::move(path);
				}
			}
		}
		source.scale = { lighting.texCoordScale[0].x, lighting.texCoordScale[0].y };
		source.offset = { lighting.texCoordOffset[0].x, lighting.texCoordOffset[0].y };
		using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
		using Feature = RE::BSShaderMaterial::Feature;
		const auto feature = lighting.GetFeature();
		const auto tint = [](const auto& color) {
			const auto channel = [](float value) { return std::isfinite(value) ? std::clamp(value, 0.f, 1.f) : 1.f; };
			return float3{ channel(color.red), channel(color.green), channel(color.blue) };
		};
		if (feature == Feature::kFaceGenRGBTint)
			part.tint = tint(static_cast<const RE::BSLightingShaderMaterialFacegenTint&>(lighting).tintColor);
		else if (feature == Feature::kHairTint)
			part.tint = tint(static_cast<const RE::BSLightingShaderMaterialHairTint&>(lighting).tintColor);
		if (!property->flags.any(Flag::kSkinned, Flag::kFace, Flag::kFaceGenRGBTint, Flag::kMenuScreen)) {
			part.flags = IlluminationSurface(part.path);
			if (NativeMaterials::WinterMaterialFeatures(uint64_t(property->flags.underlying()), property->flags.any(Flag::kProjectedUV), false))
				part.flags |= kIlluminationProjectedSnow;
		}
		if (property->flags.any(Flag::kOwnEmit) && !NativeMaterials::IsTerrain(property) && property->GetRTTI() == globals::rtti::BSLightingShaderPropertyRTTI.get()) {
			const auto* shader = static_cast<const RE::BSLightingShaderProperty*>(property);
			if (const auto* color = shader->emissiveColor) {
				const auto channel = [&](float value) {
					constexpr float kMaxHalf = 65504.f;
					const float radiance = value * shader->emissiveMult;
					return std::isfinite(radiance) ? std::clamp(radiance, 0.f, kMaxHalf) : 0.f;
				};
				part.emission = { channel(color->red), channel(color->green), channel(color->blue) };
			}
		}
		return source;
	}
}
