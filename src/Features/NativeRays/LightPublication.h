#pragma once

#include "LightGrid.h"
#include <optional>
#include "../NativeLLF/NativeLLF.h"
#include "Utils/PointLightFlags.h"
#include "../LightLimitFix/RadiusMath.h"

namespace NativeRays
{
	inline std::optional<LightRecord> PackLight(const NativeLLF::Source& source)
	{
		using namespace DX12Native::WorldClusters;
		const auto& l = source.light;
		if (l.flags & PointLightFlags::ToMask(PointLightFlags::Flags::Disabled))
			return {};
		const Sphere sphere{ { l.position.x, l.position.y, l.position.z }, l.radius };
		if (!Valid(sphere) || !std::isfinite(l.fade) || l.fade <= 0 ||
			!std::isfinite(l.color.x) || !std::isfinite(l.color.y) || !std::isfinite(l.color.z))
			return {};
		return LightRecord{ { l.position.x, l.position.y, l.position.z, l.radius },
			{ std::max(l.color.x, 0.0f), std::max(l.color.y, 0.0f), std::max(l.color.z, 0.0f), l.fade },
			{ l.nativeSpot.x, l.nativeSpot.y, l.nativeSpot.z, l.nativeSpot.w },
			{ source.attenuation.fadeZone, source.attenuation.sizeBias,
				(l.flags & PointLightFlags::ToMask(PointLightFlags::Flags::InverseSquare)) ? ISLMath::ScaledUnitsSq : 0.0f,
				(l.flags & PointLightFlags::ToMask(PointLightFlags::Flags::Particle)) ? 4.0f : std::max(l.falloffExponent, 1.0f) },
			source.authoredShadowCaster ? 2u : (source.activeGridShadowCaster || source.proximityShadowCaster ? 1u : 0u),
			l.emitterRadius };
	}

	// Compare the complete GPU input rather than the LLF publication counter,
	// which also changes for observations with identical native lighting.
	inline std::shared_ptr<const LightGrid> BuildLightPublication(const NativeLLF::Frame& frame, const NativeLLF::Frame* previous)
	{
		if (previous && previous->nativeGrid && previous->scope == frame.scope &&
			previous->contextEpoch == frame.contextEpoch && previous->settingsRevision == frame.settingsRevision &&
			std::ranges::equal(frame.sources, previous->sources, {}, PackLight, PackLight))
			return previous->nativeGrid;

		std::vector<LightRecord> lights;
		lights.reserve(frame.sources.size());
		for (const auto& source : frame.sources)
			if (const auto record = PackLight(source))
				lights.push_back(*record);
		return std::make_shared<const LightGrid>(BuildLightGrid(std::move(lights)));
	}
}
