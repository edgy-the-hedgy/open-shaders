#pragma once

#include "NativeVertexLayout.h"
#include "../NativeMaterials/MaterialCapture.h"
#include "../NativeTextures/TextureSourcePolicy.h"
#include "../../../package/Shaders/Common/NativeGeometryABI.hlsli"
#include "RE/B/BSLightingShaderMaterialBase.h"
#include "RE/B/BSTextureSet.h"
#include "RE/N/NiSourceTexture.h"
#include "Utils/StringUtils.h"

#include <bit>
#include <cmath>
#include <cstring>
#include <string_view>

namespace NativeGeometry
{
	inline std::shared_ptr<const AttributeMesh> DecodeAttributes(const uint8_t* vertices, uint32_t count,
		uint32_t stride, const AttributeLayout& layout, const uint8_t* dynamicPositions = nullptr)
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
		if (layout.landWeights != AttributeLayout::Missing && stride >= 8u && layout.landWeights <= stride - 8u) {
			result->landWeights.resize(count);
			bool anyWeights = false;
			for (uint32_t i = 0; i < count; ++i) {
				auto& w = result->landWeights[i];
				std::memcpy(w.data(), vertices + size_t(i) * stride + layout.landWeights, sizeof(w));
				// A degenerate or unused vertex must not discard the snow
				// weights on every other triangle in this quadrant.
				if (ValidPackedLandscapeWeights(w))
					anyWeights = true;
				else
					w = { 255u, 0u };
			}
			if (anyWeights)
				result->flags |= kGeometryHasLandWeights;
			else
				result->landWeights.clear();
		}
		if ((result->flags & (kGeometryHasNormal | kGeometryHasTangent)) == (kGeometryHasNormal | kGeometryHasTangent)) {
			bool anyTangent = false;
			const auto sn = [](uint32_t value, uint32_t shift) { return float((value >> shift) & 255u) * (2.0f / 255.0f) - 1.0f; };
			for (uint32_t i = 0; i < count; ++i) {
				auto& v = result->vertices[i];
				const float nx = sn(v.normal, 0), ny = sn(v.normal, 8), nz = sn(v.normal, 16);
				// Lighting.hlsl stores tangent X across the three W components.
				// VA_BINORMAL.xyz supplies the second axis, not the first.
				const float bx = sn(v.tangent, 0), by = sn(v.tangent, 8), bz = sn(v.tangent, 16);
				float tx = 0.f;
				const bool available = dynamicPositions || layout.bitangentX <= stride - sizeof(float);
				if (dynamicPositions)
					std::memcpy(&tx, dynamicPositions + size_t(i) * 16u + 12u, sizeof(tx));
				else if (available)
					std::memcpy(&tx, vertices + size_t(i) * stride + layout.bitangentX, sizeof(tx));
				const float ty = sn(v.normal, 24), tz = sn(v.tangent, 24);
				const float handedness = (ny * tz - nz * ty) * bx + (nz * tx - nx * tz) * by + (nx * ty - ny * tx) * bz;
				if (!available || !std::isfinite(handedness) || std::abs(handedness) < 1e-5f) {
					v.tangent = 128u << 24u;
					continue;
				}
				anyTangent = true;
				v.tangent = uint32_t(std::clamp(tx * 0.5f + 0.5f, 0.f, 1.f) * 255.f + 0.5f) |
					((v.normal >> 24u) << 8u) | ((v.tangent >> 24u) << 16u) | (handedness > 0.f ? 0xff000000u : 0u);
			}
			if (anyTangent)
				result->flags |= kGeometryHasHandedness;
		}
		// Once the split tangent is unpacked, normal.w can hold EyeParameter.
		// Only publish the selector if the complete stream is well formed.
		if (layout.eye <= stride - sizeof(float)) {
			bool valid = true;
			for (uint32_t i = 0; i < count; ++i) {
				float selector;
				std::memcpy(&selector, vertices + size_t(i) * stride + layout.eye, sizeof(selector));
				if (!std::isfinite(selector) || selector < 0.f || selector > 1.f) {
					valid = false;
					break;
				}
				auto& normal = result->vertices[i].normal;
				normal = (normal & 0x00ffffffu) | (uint32_t(selector * 255.f + 0.5f) << 24u);
			}
			if (valid)
				result->flags |= kGeometryHasEye;
		}
		return result->flags ? result : nullptr;
	}

	using NativeMaterials::CaptureMaterial;
}
