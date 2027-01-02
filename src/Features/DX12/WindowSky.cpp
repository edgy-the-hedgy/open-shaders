#include "WindowSky.h"

#include "../InteriorSun.h"
#include "Globals.h"
#include "Utils/ExternalEmittance.h"

namespace DX12Native
{
	namespace
	{
		bool Storms(const RE::TESWeather* weather)
		{
			using Flag = RE::TESWeather::WeatherDataFlag;
			return weather && weather->data.flags.any(Flag::kRainy, Flag::kSnow);
		}

		/** @brief Rain or snow outside. Rooms that hide the sky only know the weather of the region itself. */
		float CurrentStorm(const RE::TESRegion& region)
		{
			const auto* cell = globals::game::tes ? globals::game::tes->interiorCell : nullptr;
			const auto* sky = globals::game::sky;
			const bool live = sky && ((cell && cell->cellFlags.any(RE::TESObjectCELL::Flag::kShowSky)) || region.currentWeather == sky->currentWeather);
			if (!live)
				return Storms(region.currentWeather) ? 1.0f : 0.0f;
			const float progress = sky->lastWeather && std::isfinite(sky->currentWeatherPct) ? std::clamp(sky->currentWeatherPct, 0.0f, 1.0f) : 1.0f;
			return StormShare(Storms(sky->currentWeather), Storms(sky->lastWeather), progress);
		}
	}

	const RE::TESRegion* SkySource(const RE::TESObjectREFR* ref)
	{
		const auto* extra = ExternalEmittance::GetEmittanceSource(ref);
		return extra && extra->source ? extra->source->As<RE::TESRegion>() : nullptr;
	}

	void RefreshWindowLinks(std::span<GlowEmitter> emitters)
	{
		std::unordered_map<uint32_t, uint32_t> regions;
		LinkWindows(emitters, [&](uint32_t reference) {
			const auto [entry, added] = regions.try_emplace(reference);
			if (added)
				if (const auto* region = SkySource(RE::TESForm::LookupByID<RE::TESObjectREFR>(reference)))
					entry->second = region->GetFormID();
			return entry->second;
		});
	}

	bool IsListedWindow(const std::string& path)
	{
		return globals::features::interiorSun.loaded && !InteriorSun::WindowMask(path).empty();
	}

	std::vector<GlowEmitter> ObserveWindows(std::span<const GlowEmitter> emitters, const float3& viewer)
	{
		const auto selected = SelectWindows(emitters, viewer);
		std::vector<GlowEmitter> windows;
		if (selected.empty())
			return windows;
		std::unordered_map<uint32_t, float3> skies;
		windows.reserve(selected.size());
		for (const auto index : selected) {
			auto& window = windows.emplace_back(emitters[index]);
			const auto [sky, added] = skies.try_emplace(window.region);
			if (added)
				if (const auto* region = RE::TESForm::LookupByID<RE::TESRegion>(window.region))
					sky->second = SkyRadiance({ region->emittanceColor.red, region->emittanceColor.green, region->emittanceColor.blue }, CurrentStorm(*region));
			window.intensity *= sky->second;
		}
		return windows;
	}
}
