#pragma once
#include "AlphaBakeData.h"
#include "../NativeTextures/TextureSourcePolicy.h"
#include "../NativeTextures/NativeTextures.h"
#include "RE/B/BSShaderProperty.h"
#include "Utils/StringUtils.h"
#include "RE/B/BSLightingShaderMaterialBase.h"
#include "RE/B/BSTextureSet.h"
#include "RE/N/NiAlphaProperty.h"
#include "RE/N/NiSourceTexture.h"
#include "RE/V/VertexDesc.h"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <optional>

namespace DX12
{
	inline std::optional<AlphaBakeMaterial> CaptureAlphaBakeMaterial(const RE::NiAlphaProperty& alpha,
		const RE::BSLightingShaderMaterialBase& material, RE::BSGraphics::VertexDesc desc, bool nativeComparison = false,
		const RE::BSShaderProperty* property = nullptr)
	{
		using Vertex = RE::BSGraphics::Vertex;
		if (!alpha.GetAlphaTesting() || !desc.HasFlag(Vertex::VF_UV))
			return std::nullopt;
		AlphaBakeMaterial result;
		if (const auto textures = material.GetTextureSet(); textures) {
			if (const auto* path = textures->GetTexturePath(static_cast<RE::BSTextureSet::Texture>(0)))
				result.path = path;
		}
		if (nativeComparison && material.diffuseTexture) {
			const auto* name = material.diffuseTexture->name.c_str();
			auto live = name ? Util::NormalizeTexturePath(name) : std::string{};
			if (!Util::IsValidTexturePath(live) || live.starts_with(NativeTextures::kDummyPrefix))
				live = NativeTextures::OriginalMaterialSource(material, material.diffuseTexture.get(), NativeTextures::kDiffuseSlot);
			if (Util::IsValidTexturePath(live) && !live.starts_with(NativeTextures::kDummyPrefix))
				result.path = std::move(live);
		}
		if (result.path.empty() && material.diffuseTexture && material.diffuseTexture->name.c_str())
			result.path = material.diffuseTexture->name.c_str();
		std::ranges::replace(result.path, '/', '\\');
		std::ranges::transform(result.path, result.path.begin(), [](unsigned char ch) { return char(std::tolower(ch)); });
		if (result.path.starts_with("data\\"))
			result.path.erase(0, 5);
		if (result.path.empty() || result.path.find("..") != std::string::npos ||
			result.path.find(':') != std::string::npos || result.path.front() == '\\')
			return std::nullopt;
		if (!result.path.starts_with("textures\\"))
			result.path.insert(0, "textures\\");
		// Never bake alpha from a pooled placeholder when no original path survived.
		if (result.path.starts_with(NativeTextures::kDummyPrefix))
			return std::nullopt;
		result.scaleU = material.texCoordScale[0].x;
		result.scaleV = material.texCoordScale[0].y;
		result.offsetU = material.texCoordOffset[0].x;
		result.offsetV = material.texCoordOffset[0].y;
		result.materialAlpha = material.materialAlpha;
		result.threshold = float(alpha.alphaThreshold) / 255.0f;
		// NIF test function occupies bits 10..12. Legacy shadow baking keeps its lighting cutoff.
		result.comparison = nativeComparison ? ((uint32_t(alpha.alphaFlags) >> 10u) & 7u) : 6u;
		result.clampMode = uint32_t(material.textureClampMode) & 3u;
		result.uvOffset = desc.GetAttributeOffset(Vertex::VA_TEXCOORD0);
		result.colorOffset = desc.GetAttributeOffset(Vertex::VA_COLOR);
		result.vertexAlpha = desc.HasFlag(Vertex::VF_COLORS);
		if (nativeComparison && property)
			result.vertexAlpha &= material.GetFeature() != RE::BSShaderMaterial::Feature::kTreeAnim &&
				property->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kVertexColors, RE::BSShaderProperty::EShaderPropertyFlag::kVertexAlpha);
		if (!std::isfinite(result.scaleU) || !std::isfinite(result.scaleV) || !std::isfinite(result.offsetU) ||
			!std::isfinite(result.offsetV) || !std::isfinite(result.materialAlpha) || result.materialAlpha < 0 ||
			desc.GetSize() < 4u || result.uvOffset > desc.GetSize() - 4u ||
			(result.vertexAlpha && result.colorOffset > desc.GetSize() - 4u))
			return std::nullopt;
		return result;
	}
}
