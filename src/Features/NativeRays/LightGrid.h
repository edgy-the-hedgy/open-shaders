#pragma once

#include "../DX12/NativeWorldClusterPolicy.h"

#include <algorithm>
#include <array>
#include <functional>
#include <bit>
#include <cmath>
#include <cstdint>
#include <vector>

namespace NativeRays
{
	inline constexpr uint32_t kMaxLights = 2048, kLightsPerCell = 32;
	static_assert(kMaxLights <= 4096);
	struct LightRecord
	{
		std::array<float, 4> positionRadius, colorFade, cone, attenuation;
		// Metadata travels with each cell index. The GPU light payload remains four float4s.
		uint32_t shadowPriority = 0;
		float emitterRadius = 0.0f;
		bool operator==(const LightRecord&) const = default;
	};

	struct LightGrid
	{
		std::vector<uint32_t> words;
		uint32_t lights = 0, overflow = 0, overfullCells = 0, replacements = 0;
	};

	// Conservative box membership followed by a local influence estimate. Keep
	// positive IEEE float high bits as a monotonic rank so the cell list itself
	// can serve as a min heap on overflow, with no second array of scores.
	inline uint32_t RankCellLight(const LightRecord& l, const DX12Native::WorldClusters::Grid& grid,
		std::array<uint32_t, 3> cell, uint32_t index, double intensity)
	{
		double nearestSq = 0.0, centerSq = 0.0, projected = 0.0;
		for (size_t axis = 0; axis < 3; ++axis) {
			const double half = 0.5 * grid.extent[axis];
			const double d = double(grid.origin[axis]) + double(cell[axis]) * grid.extent[axis] + half - l.positionRadius[axis];
			const double gap = std::max(std::abs(d) - half, 0.0);
			nearestSq += gap * gap;
			centerSq += d * d;
			projected += d * l.cone[axis];
		}
		const double radiusSq = double(l.positionRadius[3]) * l.positionRadius[3];
		if (nearestSq >= radiusSq)
			return 0;
		const double range = 1.0 - nearestSq / radiusSq;
		double weight = range / (1.0 + centerSq / radiusSq);
		if (l.attenuation[2] > 0.f)
			weight *= l.attenuation[2] / std::max(nearestSq + l.attenuation[1], 1.0);
		else
			weight *= range;
		if (l.cone[3] > 0.f && centerSq > 0.0) {
			const double cosineSq = projected > 0.0 ? std::min(projected * projected / centerSq, 1.0) : 0.0;
			// A cone missing the center can still intersect a corner of the cell.
			weight *= 0.25 + 0.75 * std::clamp(1.0 - (1.0 - cosineSq) * l.cone[3] / std::max(cosineSq, 1e-6), 0.0, 1.0);
		}
		const float score = float(std::clamp(intensity * weight, 1e-30, 1e30));
		return (std::bit_cast<uint32_t>(score) & 0xffffc000u) | ((l.shadowPriority & 3u) << 12u) | index;
	}

	// World-space clustering uses immutable light inputs and a bounded list per cell.
	inline LightGrid BuildLightGrid(std::vector<LightRecord> lights)
	{
		using namespace DX12Native::WorldClusters;
		LightGrid output;
		std::erase_if(lights, [](const LightRecord& l) {
			return !Valid({ { l.positionRadius[0], l.positionRadius[1], l.positionRadius[2] }, l.positionRadius[3] }) ||
				!std::ranges::all_of(l.colorFade, [](float v) { return std::isfinite(v) && v >= 0; }) || l.colorFade[3] <= 0 ||
				std::max({ l.colorFade[0], l.colorFade[1], l.colorFade[2] }) == 0.f ||
				!std::ranges::all_of(l.cone, [](float v) { return std::isfinite(v); }) ||
				!std::ranges::all_of(l.attenuation, [](float v) { return std::isfinite(v); });
		});
		const auto strength = [](const LightRecord& l) {
			return double(std::max({ l.colorFade[0], l.colorFade[1], l.colorFade[2] })) * l.colorFade[3];
		};
		std::stable_sort(lights.begin(), lights.end(), [&](const auto& a, const auto& b) {
			if (strength(a) != strength(b)) return strength(a) > strength(b);
			if (a.shadowPriority != b.shadowPriority) return a.shadowPriority > b.shadowPriority;
			return a.positionRadius < b.positionRadius;
		});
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
		output.words[11] = stride;
		output.words.resize(cellBase + grid->Count() * stride);
		std::vector<uint8_t> heapified(grid->Count());
		for (uint32_t i = 0; i < spheres.size(); ++i) {
			const auto& sphere = spheres[i];
			const auto intensity = strength(lights[i]);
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
						const auto ranked = RankCellLight(lights[i], *grid, { x, y, z }, i, intensity);
						if (!ranked) continue;
						const auto id = x + grid->size[0] * (y + grid->size[1] * z);
						const auto cell = cellBase + stride * id;
						auto& count = output.words[cell];
						auto* first = output.words.data() + cell + 1;
						if (count < kLightsPerCell) {
							first[count++] = ranked;
							continue;
						}
						++output.overflow;
						auto* end = first + count;
						if (!heapified[id]) {
							heapified[id] = 1;
							++output.overfullCells;
							std::make_heap(first, end, std::greater<uint32_t>{});
						}
						if ((ranked >> 12u) <= (*first >> 12u)) continue;
						std::pop_heap(first, end, std::greater<uint32_t>{});
						end[-1] = ranked;
						std::push_heap(first, end, std::greater<uint32_t>{});
						++output.replacements;
					}
		}
		// Once selection is complete the rank is dead. Reuse its high bits
		// for a positive bfloat16 source radius without changing attenuation.
		for (size_t cell = cellBase; cell < output.words.size(); cell += stride) {
			for (uint32_t slot = 1; slot <= output.words[cell]; ++slot) {
				auto& packed = output.words[cell + slot];
				const auto& light = lights[packed & 4095u];
				const float radius = std::isfinite(light.emitterRadius) && light.emitterRadius > 0.0f ?
					std::min(light.emitterRadius, light.positionRadius[3]) : 0.0f;
				packed = (packed & 0x3fffu) | (std::bit_cast<uint32_t>(radius) & 0xffff0000u);
			}
		}
		return output;
	}
}
