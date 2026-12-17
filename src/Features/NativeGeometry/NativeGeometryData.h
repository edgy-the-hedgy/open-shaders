#pragma once

#include "../NativeMaterials/MaterialPolicy.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace NativeGeometry
{
	struct AttributeLayout
	{
		static constexpr uint32_t Missing = UINT32_MAX;
		uint32_t uv = Missing, normal = Missing, tangent = Missing, color = Missing, bitangentX = Missing;
		bool Present() const { return uv != Missing || normal != Missing || tangent != Missing || color != Missing; }
	};

	// Half UVs and packed UNORM normal/tangent/color; tangent high byte encodes handedness (0/255, 128 unavailable).
	struct VertexAttributes
	{
		uint32_t uv = 0, normal = 0, tangent = 0, color = 0;
	};
	static_assert(sizeof(VertexAttributes) == 16);
	struct AttributeMesh
	{
		uint32_t flags = 0;
		std::vector<VertexAttributes> vertices;
		uint64_t Bytes() const { return uint64_t(vertices.size()) * sizeof(VertexAttributes); }
	};

	// One entry per baked triangle, independent of position welding. Source indices
	// are 16-bit NIF indices; barycentrics refer to that original triangle.
	struct AlphaTriangleProvenance
	{
		uint32_t source01 = 0, source2 = 0;
		std::array<uint32_t, 3> barycentrics{};
	};
	static_assert(sizeof(AlphaTriangleProvenance) == 20);

	constexpr uint32_t PackAlphaBarycentrics(float u, float v)
	{
		const auto quantize = [](float x) { return uint32_t(std::clamp(x, 0.0f, 1.0f) * 65535.0f + 0.5f); };
		return quantize(u) | (quantize(v) << 16u);
	}

	constexpr AlphaTriangleProvenance MakeAlphaProvenance(const std::array<uint16_t, 3>& indices,
		const std::array<uint32_t, 3>& barycentrics)
	{
		return { uint32_t(indices[0]) | (uint32_t(indices[1]) << 16u), uint32_t(indices[2]), barycentrics };
	}

	struct AlphaProvenance
	{
		std::vector<AlphaTriangleProvenance> triangles;
		uint64_t Bytes() const { return uint64_t(triangles.size()) * sizeof(AlphaTriangleProvenance); }
	};

	struct MaterialSource
	{
		uint64_t identity = 0;
		std::string diffusePath, normalPath, propertiesPath, heightPath, emissionPath, featurePath, feature2Path;
		NativeMaterials::Kind kind = NativeMaterials::Kind::Legacy;
		uint32_t features = 0;
		uint64_t Bytes() const { return diffusePath.size() + normalPath.size() + propertiesPath.size() + heightPath.size() + emissionPath.size() + featurePath.size() + feature2Path.size(); }
		std::array<float, 4> uvTransform{ 1, 1, 0, 0 };
		uint32_t clampMode = 3;
	};
}
