#pragma once

#include "../../../package/Shaders/Common/NativeShadowRT.hlsli"

#include <algorithm>
#include <array>
#include <cmath>
#include <string_view>

#include "Utils/BootSnapshot.h"

namespace DX12Native
{
	enum class RendererMode
	{
		Off,
		RTShadows,
		RaytracedIllumination,
		FullNative
	};

	inline constexpr char kIlluminationDefine[] = "RAYTRACED_ILLUMINATION";
	inline constexpr std::array<std::string_view, 2> kIlluminationReplacements{ "ScreenSpaceGI", "DynamicCubemaps" };

	constexpr std::string_view RendererModeName(RendererMode mode)
	{
		switch (mode) {
		case RendererMode::Off:
			return "off";
		case RendererMode::RaytracedIllumination:
			return "raytraced_illumination";
		case RendererMode::FullNative:
			return "full_native";
		default:
			return "rt_shadows";
		}
	}

	constexpr RendererMode PreferredRendererMode(std::string_view name)
	{
		for (auto mode : { RendererMode::RaytracedIllumination, RendererMode::FullNative })
			if (name == RendererModeName(mode))
				return mode;
		return RendererMode::RTShadows;
	}

	constexpr RendererMode ResolveRendererMode(bool enabled, RendererMode preference)
	{
		return enabled ? preference : RendererMode::Off;
	}

	constexpr bool SuppressesBaselineFeature(RendererMode mode, std::string_view feature)
	{
		if (mode == RendererMode::RaytracedIllumination)
			return std::ranges::contains(kIlluminationReplacements, feature);
		// HDR Display owns monitor settings and the engine's floating-point menu
		// input. It stays optional. The native presentation queue encodes HDR10.
		return mode == RendererMode::FullNative && feature != "DX12" && feature != "Upscaling" && feature != "HDRDisplay";
	}

	constexpr bool RequiresUpscaling(RendererMode mode, std::string_view feature)
	{
		return mode == RendererMode::FullNative && feature == "Upscaling";
	}

	struct RendererExecutionPolicy
	{
		bool nativeInfrastructure;
		bool nativeCamera;
		bool nativeGeometry;
		bool nativeLightSourcing;
		bool rasterLightDelivery;
		bool legacyShadows;
		bool raytracedIllumination;
		bool fullNative;
	};

	constexpr RendererExecutionPolicy RendererPolicy(RendererMode mode)
	{
		const bool native = mode != RendererMode::Off;
		const bool illumination = mode == RendererMode::RaytracedIllumination;
		const bool raster = mode == RendererMode::RTShadows || illumination;
		return { native, native, native, native, raster, raster, illumination, mode == RendererMode::FullNative };
	}

	struct RendererModeSettings
	{
		RendererMode mode = RendererMode::RTShadows;
	};

	inline constexpr Util::Settings::RestartTable<RendererModeSettings, 1> kRendererRestartFields{ {
		UTIL_RESTART_FIELD(RendererModeSettings, mode, "DX12 Mode"),
	} };

	/** @brief Controls which shadow sources the selected execution mode admits and its reach. */
	struct ShadowExecutionPolicy
	{
		bool authoredOnly;
		float reach;
		float proximityScale;

		/** @brief Reports whether the policy admits a shadow source with the given authored state. */
		constexpr bool AcceptsSource(bool authored) const { return !authoredOnly || authored; }
		/** @brief Reports whether an emitter is admitted for shadow tracing. */
		constexpr bool Admit(bool authored, bool spatiallyRelevant, bool dynamicallyRelevant) const
		{
			return AcceptsSource(authored) && (spatiallyRelevant || dynamicallyRelevant);
		}
	};

	/** @brief Builds the shadow execution policy for the overdrive toggle. */
	constexpr ShadowExecutionPolicy ExecutionPolicy(bool overdrive)
	{
		const float reach = overdrive ? kNativeSurfaceShadowReach : 1.0f;
		return { !overdrive, reach, 1.0f };
	}

	/** @brief Returns the static shadow reach for the overdrive toggle. */
	constexpr float StaticShadowReach(bool overdrive) { return ExecutionPolicy(overdrive).reach; }

	/** @brief Static guides are valid only for the full, unfiltered shadow scene. */
	constexpr bool UseStaticShadowGuides(uint32_t lightCount, bool enabled, uint32_t diagnosticGeometryMask)
	{
		constexpr uint32_t allGeometry = 0xffu;
		return lightCount != 0 && enabled && diagnosticGeometryMask == allGeometry;
	}

	/** @brief Reports whether an emitter is within the proximity shadow radius. */
	inline bool ProximityShadowEligible(double distanceSquared, double radius, const ShadowExecutionPolicy& policy)
	{
		if (!std::isfinite(distanceSquared) || distanceSquared < 0.0 || !std::isfinite(radius) || radius <= 0.0)
			return false;
		const double boundary = radius * policy.proximityScale;
		return distanceSquared <= boundary * boundary;
	}

	/** @brief Reports whether a shadow emitter's influence overlaps a spatial tile. */
	inline bool ShadowInfluenceIntersectsTile(double x, double y, double radius, double tileX, double tileY, double size)
	{
		if (!(size > 0.0) || !(radius > 0.0) || !std::isfinite(x) || !std::isfinite(y) || !std::isfinite(radius))
			return false;
		const double left = tileX * size, bottom = tileY * size;
		const double dx = x - std::clamp(x, left, left + size);
		const double dy = y - std::clamp(y, bottom, bottom + size);
		return dx * dx + dy * dy <= radius * radius;
	}

	static_assert(ExecutionPolicy(false).authoredOnly);
	static_assert(!ExecutionPolicy(true).authoredOnly);
	static_assert(ExecutionPolicy(false).reach == 1.0f);
}
