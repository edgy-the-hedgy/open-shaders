#pragma once

#include "NativeGeometryData.h"
#include "../../../package/Shaders/Common/NativeGeometryABI.hlsli"
#include "RE/B/BSLightingShaderMaterialBase.h"
#include "RE/B/BSTextureSet.h"
#include "RE/V/VertexDesc.h"
#include "Utils/StringUtils.h"

#include <cmath>
#include <cstring>

namespace NativeGeometry
{
	inline AttributeLayout CaptureLayout(RE::BSGraphics::VertexDesc desc)
	{
		using V = RE::BSGraphics::Vertex;
		const auto offset = [&](auto flag, auto attribute) {
			if (!desc.HasFlag(flag) || desc.GetSize() < sizeof(uint32_t))
				return AttributeLayout::Missing;
			const uint32_t value = desc.GetAttributeOffset(attribute);
			return value <= desc.GetSize() - sizeof(uint32_t) ? value : AttributeLayout::Missing;
		};
		return { offset(V::VF_UV, V::VA_TEXCOORD0), offset(V::VF_NORMAL, V::VA_NORMAL),
			offset(V::VF_TANGENT, V::VA_BINORMAL), offset(V::VF_COLORS, V::VA_COLOR) };
	}

	inline std::shared_ptr<const AttributeMesh> DecodeAttributes(const uint8_t* vertices, uint32_t count,
		uint32_t stride, const AttributeLayout& layout)
	{
		if (!vertices || !count || stride < sizeof(uint32_t) || !layout.Present())
			return {};
		auto result = std::make_shared<AttributeMesh>();
		result->vertices.resize(count);
		const auto copy = [&](uint32_t offset, uint32_t flag, uint32_t VertexAttributes::*field) {
			if (offset == AttributeLayout::Missing || offset > stride - sizeof(uint32_t))
				return;
			result->flags |= flag;
			for (uint32_t i = 0; i < count; ++i)
				std::memcpy(&(result->vertices[i].*field), vertices + size_t(i) * stride + offset, sizeof(uint32_t));
		};
		copy(layout.uv, kGeometryHasUV, &VertexAttributes::uv);
		copy(layout.normal, kGeometryHasNormal, &VertexAttributes::normal);
		copy(layout.tangent, kGeometryHasTangent, &VertexAttributes::tangent);
		copy(layout.color, kGeometryHasColor, &VertexAttributes::color);
		return result->flags ? result : nullptr;
	}

	inline MaterialSource CaptureMaterial(const RE::BSShaderMaterial* material)
	{
		MaterialSource result;
		if (!material || material->GetType() != RE::BSShaderMaterial::Type::kLighting ||
			material->GetFeature() != RE::BSShaderMaterial::Feature::kDefault)
			return result;
		const auto& lighting = *static_cast<const RE::BSLightingShaderMaterialBase*>(material);
		if (const auto textures = lighting.GetTextureSet(); textures)
			if (const auto* path = textures->GetTexturePath(static_cast<RE::BSTextureSet::Texture>(0)))
				result.diffusePath = Util::NormalizeTexturePath(path);
		if (!Util::IsValidTexturePath(result.diffusePath))
			result.diffusePath.clear();
		result.uvTransform = { lighting.texCoordScale[0].x, lighting.texCoordScale[0].y,
			lighting.texCoordOffset[0].x, lighting.texCoordOffset[0].y };
		for (float value : result.uvTransform)
			if (!std::isfinite(value))
				result.diffusePath.clear();
		result.clampMode = uint32_t(lighting.textureClampMode) & 3u;
		return result;
	}
}
