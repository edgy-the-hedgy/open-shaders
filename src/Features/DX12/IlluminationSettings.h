#pragma once

#include "Utils/MathUtils.h"
#include "../../../package/Shaders/Common/IlluminationHit.hlsli"

#include <nlohmann/json.hpp>

namespace DX12
{
	/** @brief Independent secondary traversal and reconstruction choices for a lighting signal. */
	struct IlluminationTrace
	{
		bool pipeline = false;
		bool checkerboard = false;
		bool rayRegeneration = false;
		bool operator==(const IlluminationTrace&) const = default;
	};

	NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_ONLY_SERIALIZE(IlluminationTrace, pipeline, checkerboard, rayRegeneration)

	inline void from_json(const nlohmann::json& input, IlluminationTrace& values)
	{
		const auto enabled = [&](const char* key) {
			const auto entry = input.find(key);
			return entry != input.end() && entry->is_boolean() && entry->get<bool>();
		};
		values = { enabled("pipeline"), enabled("checkerboard"), enabled("rayRegeneration") };
	}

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
		IlluminationTrace giTrace, reflectionTrace, waterTrace;
		bool operator==(const IlluminationSettings&) const = default;
	};

	NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_ONLY_SERIALIZE(
		IlluminationSettings, enableGI, enableReflections, waterReflections, offscreenGI, offscreenReflections,
		secondaryShadows, giStrength, reflectionStrength, giDistance, reflectionDistance, maxRoughness, giTrace, reflectionTrace, waterTrace)

	/** @brief Load valid overrides individually, falling back to defaults for missing or malformed values. */
	inline void from_json(const nlohmann::json& input, IlluminationSettings& values)
	{
		values = {};
		if (!input.is_object())
			return;
		values.giTrace = input.value("giTrace", IlluminationTrace{});
		values.reflectionTrace = input.value("reflectionTrace", IlluminationTrace{});
		values.waterTrace = input.value("waterTrace", IlluminationTrace{});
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

	/** @brief Assign each output to one dispatch, including clears for inactive signals. */
	struct IlluminationPlan
	{
		uint32_t active = 0, pipeline = 0, checker = 0, regeneration = 0;

		explicit IlluminationPlan(const IlluminationSettings& settings)
		{
			using namespace DX12Native;
			const auto add = [&](uint32_t signal, const IlluminationTrace& options) {
				active |= signal;
				if (options.pipeline)
					pipeline |= signal;
				if (options.checkerboard)
					checker |= signal;
				if (options.rayRegeneration)
					regeneration |= signal;
			};
			if (settings.enableGI && settings.giStrength > 0)
				add(kHitGI, settings.giTrace);
			if (settings.enableReflections && settings.reflectionStrength > 0) {
				add(kHitReflection, settings.reflectionTrace);
				if (settings.waterReflections)
					add(kHitWater, settings.waterTrace);
			}
		}

		uint32_t PipelineOutputs() const { return pipeline && active == pipeline ? DX12Native::kHitSignals : pipeline; }
		uint32_t InlineOutputs() const { return DX12Native::kHitSignals & ~PipelineOutputs(); }
	};
}
