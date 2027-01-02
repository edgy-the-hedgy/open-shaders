#pragma once

#include "WindowSkyPolicy.h"

namespace DX12Native
{
	/** @brief Returns the sky region whose color an object takes, or null. */
	[[nodiscard]] const RE::TESRegion* SkySource(const RE::TESObjectREFR* ref);

	/** @brief Looks up the current sky region of every window, since placement and mods can add it late. Main thread only. */
	void RefreshWindowLinks(std::span<GlowEmitter> emitters);

	/** @brief Reports a texture that the optional window list names as window glass. */
	[[nodiscard]] bool IsListedWindow(const std::string& path);

	/** @brief Collects the windows that light the room now, with the current sky color in their intensity. Main thread only. */
	[[nodiscard]] std::vector<GlowEmitter> ObserveWindows(std::span<const GlowEmitter> emitters, const float3& viewer);
}
