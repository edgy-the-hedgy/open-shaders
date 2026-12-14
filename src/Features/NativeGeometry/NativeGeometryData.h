#pragma once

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

	struct MaterialSource
	{
		uint64_t identity = 0;
		std::string diffusePath, normalPath;
		uint64_t Bytes() const { return diffusePath.size() + normalPath.size(); }
		std::array<float, 4> uvTransform{ 1, 1, 0, 0 };
		uint32_t clampMode = 3;
	};
}
