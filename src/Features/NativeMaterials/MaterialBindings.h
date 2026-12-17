#pragma once

#include "../NativeGeometry/NativeGeometryData.h"
#include "../../../package/Shaders/Common/NativeGeometryABI.hlsli"

#include <unordered_map>

namespace NativeMaterials
{
	struct TextureBindings
	{
		std::vector<std::string> paths;
		std::vector<uint8_t> linear;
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
			record.materialIndex = Add(material.diffusePath, false);
			record.normalIndex = Add(material.normalPath, true);
			record.propertiesIndex = Add(material.propertiesPath, true);
			record.heightIndex = Add(material.heightPath, true);
			record.emissionIndex = Add(material.emissionPath, false);
			record.materialKind = uint32_t(material.kind);
			record.featureIndex = Add(material.featurePath, true);
			record.feature2Index = Add(material.feature2Path, true);
			record.materialFeatures = material.features;
			record.uvTransform = material.uvTransform;
			record.clampMode = material.clampMode;
			if (material.landscape)
				for (size_t layer = 0; layer < material.landscape->diffuse.size(); ++layer) {
					record.landDiffuse[layer] = Add(material.landscape->diffuse[layer], false);
					record.landNormal[layer] = Add(material.landscape->normal[layer], true);
				}
		}

	private:
		static std::string Key(const std::string& path, bool data) { return (data ? "L:" : "C:") + path; }
	};
}
