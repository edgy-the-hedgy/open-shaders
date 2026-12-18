#pragma once

#include "RE/B/BSShaderMaterial.h"
#include "RE/B/BSShaderProperty.h"

namespace NativeMaterials
{
	inline bool IsLayeredTerrain(RE::BSShaderMaterial::Feature feature)
	{
		using Feature = RE::BSShaderMaterial::Feature;
		return feature == Feature::kMultiTexLand || feature == Feature::kMultiTexLandLODBlend;
	}

	// Landscape alpha channels control the paint and LOD transition, never visibility.
	inline bool IsTerrain(const RE::BSShaderProperty* property)
	{
		const auto* material = property ? property->material : nullptr;
		if (!material || material->GetType() != RE::BSShaderMaterial::Type::kLighting)
			return false;
		using Feature = RE::BSShaderMaterial::Feature;
		const auto feature = material->GetFeature();
		return IsLayeredTerrain(feature) || feature == Feature::kLODLand || feature == Feature::kLODLandNoise;
	}
}
