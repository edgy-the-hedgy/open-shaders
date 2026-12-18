#pragma once

#include "../NativeGeometry/NativeGeometryData.h"
#include "../../../package/Shaders/Common/NativeGeometryABI.hlsli"

#include <bit>
#include <cmath>
#include <unordered_map>

namespace NativeMaterials
{
	struct TextureBindings
	{
		std::vector<std::string> paths;
		std::vector<uint8_t> linear;
		bool usesWaterFlow = false;
		std::unordered_map<std::string, uint32_t> indices;

		void IndexExisting()
		{
			for (uint32_t i = 0; i < paths.size(); ++i)
				indices.try_emplace(Key(paths[i], linear[i] != 0), i);
		}

		uint32_t Add(const std::string& path, bool data)
		{
			if (path.empty())
				return UINT32_MAX;
			const auto [found, inserted] = indices.try_emplace(Key(path, data), uint32_t(paths.size()));
			if (inserted) {
				paths.push_back(path);
				linear.push_back(data);
			}
			return found->second;
		}

		void Bind(NativeGeometry::SurfaceRecord& record, const NativeGeometry::MaterialSource& material)
		{
			record.materialIndex = Add(material.diffusePath, material.kind == Kind::Effect && material.features != 0u);
			record.normalIndex = Add(material.normalPath, true);
			record.propertiesIndex = Add(material.propertiesPath, true);
			record.heightIndex = Add(material.heightPath, true);
			record.emissionIndex = Add(material.emissionPath, false);
			record.materialKind = uint32_t(material.kind);
			// Feature 0 contains color + linear alpha (coat/subsurface). Feature 1
			// contains a linear coat normal/roughness or color + weight for fuzz.
			const bool pbr = material.kind == Kind::PBR;
			record.featureIndex = Add(material.featurePath, material.kind != Kind::Effect && (!pbr || !(material.features & (kSubsurface | kCoat))));
			record.feature2Index = Add(material.feature2Path, !pbr || !(material.features & kFuzz));
			record.pbrScales = material.pbr.scales;
			record.pbrSubsurface = material.pbr.subsurface;
			record.pbrCoat = material.pbr.coat;
			record.pbrFuzz = material.pbr.fuzz;
			record.pbrExtra = material.pbr.extra;
			usesWaterFlow |= material.kind == Kind::Water && (material.features & kWaterFlow) != 0u;
			const bool opaqueGround = material.kind == Kind::Landscape || material.kind == Kind::Distant ||
				((material.features & kAuthoredSnow) && material.kind != Kind::Effect && material.kind != Kind::Water);
			// The high byte stores sheet refraction. Terrain paint and snow
			// coverage must never request a destination ray.
			record.materialFeatures = opaqueGround ? (material.features & 0x00ffffffu) : material.features;
			record.translucency = opaqueGround ? 0u : material.translucency;
			record.translucencyAlpha = opaqueGround ? 255u : (material.translucencyAlpha & 255u) | (material.blendCode << 8u) |
				(material.ignoreVertexOpacity ? 0x10000u : 0u);
			const auto unorm = [](float value, uint32_t scale) {
				return uint32_t(std::clamp(std::isfinite(value) ? value : 0.0f, 0.0f, 1.0f) * float(scale) + 0.5f);
			};
			record.materialTint = unorm(material.tint[0], 255u) | (unorm(material.tint[1], 255u) << 8u) |
				(unorm(material.tint[2], 255u) << 16u) | 0xff000000u;
			record.materialGloss = unorm(material.roughness, 65535u) | (unorm(material.specular, 65535u) << 16u);
			record.uvTransform = material.uvTransform;
			record.clampMode = material.clampMode;
			// The layer constants are a tagged union. Non-terrain surfaces use
			// the first two float4s for HDR emission and normalized legacy F0.
			if (material.kind != Kind::Landscape) {
				// A static projection uses the same spare terrain lanes as an actor
				// membrane. The geometry flag selects the interpretation on the GPU.
				if (const auto& projected = material.projection; projected && pbr && !material.membrane && !material.fur) {
					record.flags |= NativeGeometry::kGeometryHasProjection;
					record.landPbrScales[4] = projected->tintRoughness;
					for (size_t j = 0; j < 4; ++j) {
						record.landHeight[j] = std::bit_cast<uint32_t>(projected->falloff[j]);
						record.landNormal[j] = std::bit_cast<uint32_t>(projected->axisSpecular[j]);
						record.landProperties[j] = std::bit_cast<uint32_t>(projected->glint[j]);
					}
					record.landProperties[4] = Add(projected->diffuse, false);
					record.landNormal[4] = Add(projected->normal, true);
				}
				if (const auto& layer = material.membrane) {
					// Remaining non-landscape slots carry the animated actor overlay.
					for (size_t j = 0; j < layer->fill.size(); ++j)
						record.landHeight[j] = std::bit_cast<uint32_t>(layer->fill[j]);
					record.landPbrScales[4] = layer->rim;
					for (size_t i = 0; i < layer->uv.size(); ++i)
						record.landNormal[i] = std::bit_cast<uint32_t>(layer->uv[i]);
					record.landNormal[4] = std::bit_cast<uint32_t>(layer->exponent);
					record.landProperties[0] = Add(layer->base, (layer->flags & 3u) != 0u);
					record.landProperties[1] = Add(layer->palette, false);
					record.landProperties[2] = Add(layer->mask, true);
					record.landProperties[3] = layer->flags;
					record.landProperties[4] = layer->clampMode;
				}
				record.landPbrScales[0] = material.emissive;
				record.landPbrScales[1] = material.specularTint;
				if (material.kind != Kind::Water && material.kind != Kind::Effect) {
					record.landPbrScales[2] = material.pbr.thin;
					if ((material.features & kSkinProfile) || (pbr && !(material.features & (kCoat | kHair | kFuzz))))
						record.landPbrScales[3] = material.pbr.glint;
					record.landDiffuse[0] = Add(material.glossPath, true);
					record.landDiffuse[1] = Add(material.tintPath, true);
					record.landDiffuse[2] = Add(material.detailPath, true);
					record.landDiffuse[3] = Add(material.innerLayerPath, false);
					// Actors have no terrain weights. Keep the four membrane UV and fill
					// components, opacity, blend code and ignore-vertex bit intact.
					if (const auto& fur = material.fur; fur && !(record.flags & NativeGeometry::kGeometryHasLandWeights)) {
						record.landDiffuse[4] = Add(fur->path, false);
						record.landHeight[4] = unorm(fur->shape[0] / 6.f, 255u) | (unorm(fur->shape[1] / 2.f, 255u) << 8u) |
							(unorm(fur->shape[2], 255u) << 16u) | (unorm(fur->shape[3], 255u) << 24u);
						record.landWeightOffset = unorm(fur->fade[0] / 8000.f, 2047u) | (unorm(fur->fade[1] / 8000.f, 2047u) << 11u) |
							((std::clamp(uint32_t(fur->color[3]), 1u, 32u) - 1u) << 22u) | (unorm(fur->color[2] / 16.f, 31u) << 27u);
						record.translucencyAlpha |= (unorm(fur->color[0], 127u) << 17u) | (unorm(fur->color[1], 255u) << 24u);
					}
				}
			}
			else if (material.landscape) {
				// Terrain has no coat F0. Its fourth scale carries an exactly
				// representable 24-bit integer for each of the six glint profiles.
				const auto pack = [&](const std::array<float, 4>& glint) {
					if (!(glint[1] > 1.1f)) return 0.f;
					return float(unorm((glint[0] - 1.f) / 2.f, 15u) |
						(unorm(glint[1] / 40.f, 255u) << 4u) |
						(unorm(glint[2] / 0.3f, 63u) << 12u) |
						(unorm(glint[3] / 5.f, 63u) << 18u));
				};
				record.pbrScales[3] = pack(material.pbr.glint);
				for (size_t layer = 0; layer < material.landscape->diffuse.size(); ++layer) {
					record.landDiffuse[layer] = Add(material.landscape->diffuse[layer], false);
					record.landNormal[layer] = Add(material.landscape->normal[layer], true);
					record.landProperties[layer] = Add(material.landscape->properties[layer], true);
					record.landHeight[layer] = Add(material.landscape->height[layer], true);
					record.landPbrScales[layer] = material.landscape->pbr[layer].scales;
					record.landPbrScales[layer][3] = pack(material.landscape->pbr[layer].glint);
				}
			}
		}

	private:
		static std::string Key(const std::string& path, bool data) { return (data ? "L:" : "C:") + path; }
	};
}
