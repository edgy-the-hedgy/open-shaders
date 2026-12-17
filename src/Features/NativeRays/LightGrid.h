#pragma once

#include "../DX12/NativeWorldClusterPolicy.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <vector>

namespace NativeRays
{
	inline constexpr uint32_t kMaxLights = 2048, kLightsPerCell = 16;
	struct LightRecord
	{
		std::array<float, 4> positionRadius, colorFade, cone, attenuation;
	};
	static_assert(sizeof(LightRecord) == 64);

	struct LightGrid
	{
		std::vector<uint32_t> words;
		uint32_t lights = 0, overflow = 0;
	};

	// World-space clustering uses immutable light inputs and a bounded list per cell.
	inline LightGrid BuildLightGrid(std::vector<LightRecord> lights)
	{
		using namespace DX12Native::WorldClusters;
		LightGrid output;
		std::erase_if(lights, [](const LightRecord& l) {
			return !Valid({ { l.positionRadius[0], l.positionRadius[1], l.positionRadius[2] }, l.positionRadius[3] }) ||
				!std::ranges::all_of(l.colorFade, [](float v) { return std::isfinite(v) && v >= 0; }) || l.colorFade[3] <= 0 ||
				!std::ranges::all_of(l.cone, [](float v) { return std::isfinite(v); }) ||
				!std::ranges::all_of(l.attenuation, [](float v) { return std::isfinite(v); });
		});
		const auto strength = [](const LightRecord& l) {
			return double(std::max({ l.colorFade[0], l.colorFade[1], l.colorFade[2] })) * l.colorFade[3];
		};
		std::stable_sort(lights.begin(), lights.end(), [&](const auto& a, const auto& b) { return strength(a) > strength(b); });
		if (lights.size() > kMaxLights) {
			output.overflow = uint32_t(lights.size() - kMaxLights);
			lights.resize(kMaxLights);
		}
		std::vector<Sphere> spheres;
		spheres.reserve(lights.size());
		for (const auto& l : lights)
			spheres.push_back({ { l.positionRadius[0], l.positionRadius[1], l.positionRadius[2] }, l.positionRadius[3] });
		const auto grid = MakeGrid(spheres);
		// 16 words: origin, inverse extent, dimensions, light count, cell base.
		constexpr uint32_t header = 16;
		output.words.resize(header);
		if (!grid)
			return output;
		for (uint32_t axis = 0; axis < 3; ++axis) {
			output.words[axis] = std::bit_cast<uint32_t>(grid->origin[axis]);
			output.words[4 + axis] = std::bit_cast<uint32_t>(1.0f / grid->extent[axis]);
			output.words[8 + axis] = grid->size[axis];
		}
		output.lights = uint32_t(lights.size());
		output.words[3] = output.lights;
		for (const auto& l : lights)
			for (const auto& row : { l.positionRadius, l.colorFade, l.cone, l.attenuation })
				for (float v : row)
					output.words.push_back(std::bit_cast<uint32_t>(v));
		const auto cellBase = uint32_t(output.words.size());
		output.words[7] = cellBase * sizeof(uint32_t);
		constexpr uint32_t stride = kLightsPerCell + 1;
		output.words.resize(cellBase + grid->Count() * stride);
		for (uint32_t i = 0; i < spheres.size(); ++i) {
			const auto& sphere = spheres[i];
			std::array<uint32_t, 3> lo{}, hi{};
			for (uint32_t axis = 0; axis < 3; ++axis) {
				const auto cell = [&](double position) {
					return uint32_t(std::clamp(std::floor((position - grid->origin[axis]) / grid->extent[axis]),
						0.0, double(grid->size[axis] - 1)));
				};
				lo[axis] = cell(double(sphere.center[axis]) - sphere.radius);
				hi[axis] = cell(double(sphere.center[axis]) + sphere.radius);
			}
			for (uint32_t z = lo[2]; z <= hi[2]; ++z)
				for (uint32_t y = lo[1]; y <= hi[1]; ++y)
					for (uint32_t x = lo[0]; x <= hi[0]; ++x) {
						const auto cell = cellBase + stride * (x + grid->size[0] * (y + grid->size[1] * z));
						auto& count = output.words[cell];
						if (count < kLightsPerCell)
							output.words[cell + 1 + count++] = i;
						else
							++output.overflow;
					}
		}
		return output;
	}
}
