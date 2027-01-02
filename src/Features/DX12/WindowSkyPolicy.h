#pragma once

#include "GlowingSurfacePolicy.h"

namespace DX12Native
{
	/** @brief Windows that may light a room at once. */
	inline constexpr size_t kMaxWindows = 64;
	/** @brief Brightest sky light of a window in rain or snow, where 1 is a clear day. */
	inline constexpr float kStormSkyPeak = 0.5f;

	/** @brief Fade of a window patch. The sky outside is far brighter than the glass is drawn. */
	inline float WindowFade(const GlowEmitter& window, float strength)
	{
		constexpr float kSkyOverGlass = 6.0f;
		return GlowFade(window, strength * kSkyOverGlass);
	}

	/** @brief A lamp as seen by the windows of its room. */
	struct WindowLamp
	{
		float3 position{};
		/** @brief Form ID of the lamp or of the object that carries it. */
		uint32_t reference = 0;
		/** @brief Takes its color from the sky. */
		bool skyLinked = false;
		bool flickers = false, carried = false;
	};

	/** @brief Turns the authored sky color of a window into linear light and dims it in bad weather. */
	inline float3 SkyRadiance(const float3& authored, float storm)
	{
		constexpr float kAuthoredColorGamma = 2.2f;
		const auto decode = [](float value) { return std::isfinite(value) ? std::pow(std::max(value, 0.0f), kAuthoredColorGamma) : 0.0f; };
		const float3 sky{ decode(authored.x), decode(authored.y), decode(authored.z) };
		const float peak = PeakChannel(sky), limit = std::lerp(1.0f, kStormSkyPeak, std::clamp(storm, 0.0f, 1.0f));
		return storm > 0 && peak > limit ? sky * (limit / peak) : sky;
	}

	/** @brief Share of rain or snow while one weather fades into the next. */
	constexpr float StormShare(bool stormsNow, bool stormedBefore, float progress)
	{
		return (stormsNow ? progress : 0.0f) + (stormedBefore ? 1.0f - progress : 0.0f);
	}

	/** @brief Keeps the panes of a window at the full brightness of the sky. Glow maps range from white to nearly black, so they only tell panes from bars. */
	inline void KeepPanes(std::vector<GlowSample>& samples)
	{
		constexpr float kPaneRank = 0.9f, kDarkGlass = 0.002f, kBarShare = 0.1f;
		if (samples.empty())
			return;
		std::vector<float> peaks;
		peaks.reserve(samples.size());
		for (const auto& sample : samples)
			peaks.push_back(PeakChannel(sample.radiance));
		const auto rank = peaks.begin() + size_t(kPaneRank * (peaks.size() - 1));
		std::ranges::nth_element(peaks, rank);
		const float pane = *rank;
		if (!(pane > kDarkGlass) || !std::isfinite(pane)) {
			samples.clear();
			return;
		}
		std::erase_if(samples, [&](const GlowSample& sample) { return PeakChannel(sample.radiance) < pane * kBarShare; });
		for (auto& sample : samples)
			sample.radiance /= std::max(pane, PeakChannel(sample.radiance));
	}

	/** @brief Gives every window the sky region of its object. Listed glass without one borrows the region of the nearest window. */
	template <class RegionOf>
	void LinkWindows(std::span<GlowEmitter> emitters, RegionOf&& regionOf)
	{
		std::vector<std::pair<float3, uint32_t>> linked;
		for (auto& emitter : emitters) {
			emitter.region = emitter.reference ? regionOf(emitter.reference) : 0;
			if (emitter.region)
				linked.emplace_back(emitter.position, emitter.region);
		}
		if (linked.empty())
			return;
		for (auto& emitter : emitters)
			if (emitter.listed && !emitter.region)
				emitter.region = std::ranges::min_element(linked, {}, [&](const auto& other) {
					return float3::DistanceSquared(other.first, emitter.position);
				})->second;
	}

	/** @brief Picks the windows that matter most at a position, preserving input order. Their momentary brightness is ignored. */
	inline std::vector<uint32_t> SelectWindows(std::span<const GlowEmitter> emitters, const float3& viewer, size_t limit = kMaxWindows)
	{
		constexpr float kNearViewer = 256.0f;
		std::vector<std::pair<float, uint32_t>> candidates;
		for (uint32_t i = 0; i < emitters.size(); ++i)
			if (emitters[i].window && emitters[i].region)
				candidates.emplace_back(PeakChannel(emitters[i].intensity) /
											std::max(float3::DistanceSquared(emitters[i].position, viewer), kNearViewer * kNearViewer),
					i);
		return StrongestGlow(std::move(candidates), limit);
	}

	/** @brief Reports a lamp that only imitates the sky light of one of these windows. */
	inline bool WindowReplacesLamp(std::span<const GlowEmitter> windows, const WindowLamp& lamp)
	{
		constexpr float kBeside = 300.0f;
		if (lamp.flickers || lamp.carried)
			return false;
		return std::ranges::any_of(windows, [&](const GlowEmitter& window) {
			if (lamp.reference && lamp.reference == window.reference)
				return true;
			const float reach = kBeside + window.extent;
			return lamp.skyLinked && float3::DistanceSquared(window.position, lamp.position) < reach * reach;
		});
	}
}
