#pragma once

#include "NativeGeometryData.h"
#include "../NativeMaterials/MaterialCapture.h"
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
		const auto land = offset(V::VF_LANDDATA, V::VA_LANDDATA);
		// Admit only the packed two-UNORM4 layout at the end of the stream.
		// Unknown layouts deliberately retain the base layer instead of reading past a vertex.
		const auto packedLand = land != AttributeLayout::Missing && desc.GetSize() - land == 8u ? land : AttributeLayout::Missing;
		return { offset(V::VF_UV, V::VA_TEXCOORD0), offset(V::VF_NORMAL, V::VA_NORMAL),
			offset(V::VF_TANGENT, V::VA_BINORMAL), offset(V::VF_COLORS, V::VA_COLOR),
			minimum == 16u && desc.GetSize() >= 16u ? 12u : AttributeLayout::Missing, packedLand };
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
		if (layout.landWeights != AttributeLayout::Missing && stride >= 8u && layout.landWeights <= stride - 8u) {
			result->landWeights.resize(count);
			bool valid = true;
			for (uint32_t i = 0; i < count; ++i) {
				auto& w = result->landWeights[i];
				std::memcpy(w.data(), vertices + size_t(i) * stride + layout.landWeights, sizeof(w));
				valid &= ValidPackedLandscapeWeights(w);
			}
			if (valid)
				result->flags |= kGeometryHasLandWeights;
			else
				result->landWeights.clear();
		}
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

	using NativeMaterials::CaptureMaterial;
}
