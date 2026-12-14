#pragma once

#include "NativeGeometryData.h"
#include "../NativeTextures/TextureSourcePolicy.h"
#include "../../../package/Shaders/Common/NativeGeometryABI.hlsli"
#include "RE/B/BSLightingShaderMaterialBase.h"
#include "RE/B/BSTextureSet.h"
#include "RE/N/NiSourceTexture.h"
#include "RE/V/VertexDesc.h"
#include "Utils/StringUtils.h"

#include <bit>
#include <cmath>
#include <cstring>
#include <string_view>

namespace NativeGeometry
{
	inline AttributeLayout CaptureLayout(RE::BSGraphics::VertexDesc desc)
	{
		using V = RE::BSGraphics::Vertex;
		const uint32_t minimum = desc.HasFlag(V::VF_VERTEX) ? 16u : 0u;
		const auto offset = [&](auto flag, auto attribute) {
			if (!desc.HasFlag(flag) || desc.GetSize() < sizeof(uint32_t))
				return AttributeLayout::Missing;
			const uint32_t value = desc.GetAttributeOffset(attribute);
			return value >= minimum && value <= desc.GetSize() - sizeof(uint32_t) ? value : AttributeLayout::Missing;
		};
		return { offset(V::VF_UV, V::VA_TEXCOORD0), offset(V::VF_NORMAL, V::VA_NORMAL),
			offset(V::VF_TANGENT, V::VA_BINORMAL), offset(V::VF_COLORS, V::VA_COLOR),
			minimum == 16u && desc.GetSize() >= 16u ? 12u : AttributeLayout::Missing };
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
		if ((result->flags & (kGeometryHasNormal | kGeometryHasTangent)) == (kGeometryHasNormal | kGeometryHasTangent)) {
			bool complete = true;
			const auto sn = [](uint32_t value, uint32_t shift) { return float((value >> shift) & 255u) * (2.0f / 255.0f) - 1.0f; };
			for (uint32_t i = 0; i < count; ++i) {
				auto& v = result->vertices[i];
				const float nx = sn(v.normal, 0), ny = sn(v.normal, 8), nz = sn(v.normal, 16);
				const float tx = sn(v.tangent, 0), ty = sn(v.tangent, 8), tz = sn(v.tangent, 16);
				const float cx = ny * tz - nz * ty, cy = nz * tx - nx * tz, cz = nx * ty - ny * tx;
				float orientation = cy * sn(v.normal, 24) + cz * sn(v.tangent, 24);
				if (layout.bitangentX != AttributeLayout::Missing && layout.bitangentX <= stride - sizeof(float)) {
					float bx;
					std::memcpy(&bx, vertices + size_t(i) * stride + layout.bitangentX, sizeof(float));
					orientation += cx * bx;
				}
				const bool valid = std::isfinite(orientation) && std::abs(orientation) > 1e-5f;
				complete &= valid;
				v.tangent = (v.tangent & 0x00ffffffu) | ((valid ? (orientation > 0 ? 255u : 0u) : 128u) << 24u);
			}
			if (complete)
				result->flags |= kGeometryHasHandedness;
		}
		return result->flags ? result : nullptr;
	}

	// Capture a representative source diffuse for every lighting material. Specialized
	// shading (parallax, multilayer, face tint, etc.) is evaluated separately.
	inline MaterialSource CaptureMaterial(const RE::BSShaderMaterial* material, std::string_view alphaDiffusePath = {})
	{
		MaterialSource result;
		if (!material || material->GetType() != RE::BSShaderMaterial::Type::kLighting)
			return result;
		const auto& lighting = *static_cast<const RE::BSLightingShaderMaterialBase*>(material);
		uint64_t hash = 14695981039346656037ull;
		const auto add = [&](uint8_t byte) { hash = (hash ^ byte) * 1099511628211ull; };
		if (const auto textures = lighting.GetTextureSet(); textures) {
			for (uint32_t slot = 0; slot < NativeTextures::kAuthoredSlots; ++slot) {
				std::string path;
				if (const auto* authored = textures->GetTexturePath(static_cast<RE::BSTextureSet::Texture>(slot)))
					path = Util::NormalizeTexturePath(authored);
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
		// Include the effective path even when it came from a live texture binding.
		add(0xff);
		for (const unsigned char byte : result.diffusePath)
			add(byte);
		add(0);
		if (material->GetFeature() != RE::BSShaderMaterial::Feature::kDefault) {
			const auto feature = uint32_t(material->GetFeature());
			for (uint32_t shift = 0; shift < 32; shift += 8)
				add(uint8_t(feature >> shift));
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
