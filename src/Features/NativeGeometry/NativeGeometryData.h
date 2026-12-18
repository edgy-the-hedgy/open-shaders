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
		uint32_t uv = Missing, normal = Missing, tangent = Missing, color = Missing, bitangentX = Missing, landWeights = Missing, eye = Missing;
		bool Present() const { return uv != Missing || normal != Missing || tangent != Missing || color != Missing || landWeights != Missing || eye != Missing; }
	};

	// Half UVs and packed UNORM normal/tangent/color; tangent high byte encodes handedness (0/255, 128 unavailable).
	struct VertexAttributes
	{
		uint32_t uv = 0, normal = 0, tangent = 0, color = 0;
	};
	static_assert(sizeof(VertexAttributes) == 16);
	// Six normalized layer weights occupy the first six bytes. The last two
	// bytes are engine auxiliary terrain data and are not material weights.
	constexpr bool ValidPackedLandscapeWeights(const std::array<uint32_t, 2>& w)
	{
		const auto sum = (w[0] & 255u) + ((w[0] >> 8u) & 255u) + ((w[0] >> 16u) & 255u) +
			(w[0] >> 24u) + (w[1] & 255u) + ((w[1] >> 8u) & 255u);
		return sum >= 240u && sum <= 270u;
	}

	struct AttributeMesh
	{
		uint32_t flags = 0;
		std::vector<VertexAttributes> vertices;
		std::vector<std::array<uint32_t, 2>> landWeights;
		uint64_t VertexBytes() const { return uint64_t(vertices.size()) * sizeof(VertexAttributes); }
		uint64_t Bytes() const { return VertexBytes() + uint64_t(landWeights.size()) * sizeof(landWeights.front()); }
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

	// Snapshot of render-thread-only fur inputs, laid out as fourteen 3x4
	// palette rows. CharacterSkinning reads this after the actual bone transforms.
	struct FurMotion
	{
		std::array<std::array<float, 12>, 14> palette{};
		// Subdivide the same growth interval at every LOD. The first three
		// layers sit at 1/2, 3/4 and 1/4. Admitting more layers only fills gaps.
		static constexpr float ShellHeight(uint32_t layer)
		{
			float height = 1.f;
			for (float step = 0.5f; layer; layer >>= 1, step *= 0.5f)
				if (layer & 1u)
					height -= step;
			return height;
		}
		float Layers() const { return palette[0][7]; }
		float Density() const { return palette[0][3]; }
		float Wetness() const { return palette[0][2]; }
	};

	struct MaterialSource
	{
		uint64_t identity = 0;
		std::string diffusePath, normalPath, propertiesPath, heightPath, emissionPath, featurePath, feature2Path;
		// Non-terrain slots for model-space gloss, FaceGen tint/detail and multilayer color.
		std::string glossPath, tintPath, detailPath, innerLayerPath;
		NativeMaterials::Kind kind = NativeMaterials::Kind::Legacy;
		uint32_t features = 0;
		uint32_t translucency = 0, translucencyAlpha = 255, blendCode = 0;
		bool ignoreVertexOpacity = false;
		bool weatherOccluder = false;
		std::array<float, 3> tint{ 1, 1, 1 };
		std::array<float, 4> emissive{}, specularTint{ 1, 1, 1, 0 };
		float roughness = 0.72f, specular = 0.04f;
		NativeMaterials::PbrParameters pbr;
		struct Fur
		{
			std::string path;
			std::array<float, 4> shape{}, color{}, fade{};
		};
		std::shared_ptr<const Fur> fur;
		struct Projection
		{
			std::array<float, 4> axisSpecular{}, tintRoughness{}, falloff{}, glint{};
			std::string diffuse, normal;
			uint32_t form = 0;
		};
		bool acceptsProjection = false;
		std::shared_ptr<const Projection> projection;
		struct Membrane
		{
			std::array<float, 4> fill{}, rim{}, uv{};
			float exponent = 1.f;
			std::string base, palette, mask;
			uint32_t flags = 0, clampMode = 0;
		};
		std::shared_ptr<const Membrane> membrane;
		struct LandscapeLayers
		{
			std::array<std::string, 5> diffuse, normal, properties, height;
			std::array<NativeMaterials::PbrParameters, 5> pbr;
		};
		std::shared_ptr<const LandscapeLayers> landscape;
		uint64_t Bytes() const {
			uint64_t bytes = diffusePath.size() + normalPath.size() + propertiesPath.size() + heightPath.size() + emissionPath.size() + featurePath.size() + feature2Path.size();
			if (projection)
				bytes += sizeof(Projection) + projection->diffuse.size() + projection->normal.size();
			if (fur)
				bytes += sizeof(Fur) + fur->path.size();
			if (membrane)
				bytes += sizeof(Membrane) + membrane->base.size() + membrane->palette.size() + membrane->mask.size();
			bytes += glossPath.size() + tintPath.size() + detailPath.size() + innerLayerPath.size();
			if (landscape) {
				bytes += sizeof(LandscapeLayers);
				for (size_t i = 0; i < landscape->diffuse.size(); ++i)
					bytes += landscape->diffuse[i].size() + landscape->normal[i].size() + landscape->properties[i].size() + landscape->height[i].size();
			}
			return bytes;
		}
		std::array<float, 4> uvTransform{ 1, 1, 0, 0 };
		uint32_t clampMode = 3;
	};
}
