#pragma once

#include "Utils/MathUtils.h"

#include <nlohmann/json.hpp>

namespace DX12
{
	/** @brief Live secondary ray settings for the raster renderer. */
	struct IlluminationSettings
	{
		static constexpr Util::Range kStrength{ 0.0f, 3.0f };
		static constexpr Util::Range kDistance{ 128.0f, 32768.0f };
		static constexpr Util::Range kRoughness{ 0.0f, 1.0f };
		static constexpr float kDefaultDistance = 8192.0f;

		bool enableGI = true;
		bool enableReflections = true;
		bool waterReflections = true;
		bool offscreenGI = true;
		bool offscreenReflections = true;
		bool secondaryShadows = true;
		float giStrength = 1.0f;
		float reflectionStrength = 1.0f;
		float giDistance = kDefaultDistance;
		float reflectionDistance = kDefaultDistance;
		float maxRoughness = kRoughness.maximum;
	};

	NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_ONLY_SERIALIZE(
		IlluminationSettings, enableGI, enableReflections, waterReflections, offscreenGI, offscreenReflections,
		secondaryShadows, giStrength, reflectionStrength, giDistance, reflectionDistance, maxRoughness)

	/** @brief Load valid overrides individually, falling back to defaults for missing or malformed values. */
	inline void from_json(const nlohmann::json& input, IlluminationSettings& values)
	{
		values = {};
		const auto toggle = [&](const char* key, bool& value) {
			if (const auto it = input.find(key); it != input.end() && it->is_boolean())
				value = it->get<bool>();
		};
		const auto slider = [&](const char* key, float& value, Util::Range range) {
			if (const auto it = input.find(key); it != input.end() && it->is_number())
				value = Util::ClampFinite(it->get<float>(), range.minimum, range.maximum, value);
		};
		toggle("enableGI", values.enableGI);
		toggle("enableReflections", values.enableReflections);
		toggle("waterReflections", values.waterReflections);
		toggle("offscreenGI", values.offscreenGI);
		toggle("offscreenReflections", values.offscreenReflections);
		toggle("secondaryShadows", values.secondaryShadows);
		slider("giStrength", values.giStrength, values.kStrength);
		slider("reflectionStrength", values.reflectionStrength, values.kStrength);
		slider("giDistance", values.giDistance, values.kDistance);
		slider("reflectionDistance", values.reflectionDistance, values.kDistance);
		slider("maxRoughness", values.maxRoughness, values.kRoughness);
	}
}
