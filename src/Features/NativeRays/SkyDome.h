#pragma once

#include "../NativeGeometry/NativeVertexLayout.h"
#include "LightingInputs.h"
#include "RE/B/BSTriShape.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <ranges>

namespace NativeRays
{
	// Sky geometry is static in its rotating local frame. Bin directions in the
	// six faces of a unit cube once, then interpolate the authored triangle UVs
	// for any view, including off-screen rays. No scene pointers go to workers.
	class SkyDomeCache
	{
		using Point = std::array<float, 3>;
		using Words = std::vector<uint32_t>;
		static constexpr uint32_t side = 16, cells = 6 * side * side;
		static constexpr size_t maxTriangles = 4096, maxCandidates = 32;

		struct Key
		{
			uintptr_t vertices = 0, indices = 0;
			uint32_t count = 0, triangles = 0, stride = 0, uv = 0, color = 0;
			Point origin{};
			bool operator==(const Key&) const = default;
		};
		struct Entry
		{
			Key key;
			std::shared_ptr<const Words> mesh;
		};
		std::array<Entry, 33> entries{};
		unsigned builds = 0;

		struct Drift
		{
			double hours = -1.0;
			std::array<double, 2> phase{}, speed{};
		};
		std::array<Drift, 32> cloudMotion{};

		static Point Cross(const Point& a, const Point& b)
		{
			return { a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0] };
		}

		using Bins = std::array<std::vector<uint32_t>, cells>;
		static void Bin(Bins& bins, const std::array<Point, 3>& edges, uint32_t address,
			uint32_t face, uint32_t x, uint32_t y, uint32_t size)
		{
			const uint32_t axis = face / 2, u = (axis + 1) % 3, v = (axis + 2) % 3;
			const float halfWidth = float(size) / float(side);
			const float centerX = 2.f * float(x) / float(side) - 1.f + halfWidth;
			const float centerY = 2.f * float(y) / float(side) - 1.f + halfWidth;
			// A negative maximum for any edge plane excludes the entire tile.
			for (const auto& n : edges) {
				const float d = ((face & 1u) ? -n[axis] : n[axis]) + n[u] * centerX + n[v] * centerY;
				if (d + halfWidth * (std::abs(n[u]) + std::abs(n[v])) < -1e-6f)
					return;
			}
			if (size == 1) {
				auto& list = bins[face * side * side + y * side + x];
				if (list.size() < maxCandidates)
					list.push_back(address);
				return;
			}
			const uint32_t child = size / 2;
			for (uint32_t j = 0; j < 4; ++j)
				Bin(bins, edges, address, face, x + (j & 1u) * child, y + (j >> 1u) * child, child);
		}

		static std::shared_ptr<const Words> Build(const Key& key, const uint8_t* vertices, const auto* indices)
		{
			auto data = std::make_shared<Words>(2u * cells);
			auto bins = std::make_unique<Bins>();
			data->reserve(2u * cells + 14u * key.triangles);
			for (uint32_t t = 0; t < key.triangles; ++t) {
				std::array<Point, 3> p{};
				std::array<uint32_t, 3> uv{};
				uint32_t opacity = 0;
				for (uint32_t corner = 0; corner < 3; ++corner) {
					const auto index = uint32_t(indices[t * 3 + corner]);
					if (index >= key.count) return {};
					const auto* vertex = vertices + size_t(index) * key.stride;
					std::memcpy(p[corner].data(), vertex, sizeof(Point));
					std::memcpy(&uv[corner], vertex + key.uv, sizeof(uint32_t));
					// Reject NaNs and infinities in either packed half.
					if ((uv[corner] & 0x7c00u) == 0x7c00u || (uv[corner] & 0x7c000000u) == 0x7c000000u)
						return {};
					const auto a = key.color == NativeGeometry::AttributeLayout::Missing ? 255u : uint32_t(vertex[key.color + 3u]);
					opacity |= a << (8 * corner);
					for (size_t j = 0; j < 3; ++j) {
						p[corner][j] -= key.origin[j];
						if (!std::isfinite(p[corner][j])) return {};
					}
				}
				std::array<Point, 3> edges{ Cross(p[1], p[2]), Cross(p[2], p[0]), Cross(p[0], p[1]) };
				const float determinant = p[0][0] * edges[0][0] + p[0][1] * edges[0][1] + p[0][2] * edges[0][2];
				if (!std::isfinite(determinant) || std::abs(determinant) < 1e-10f) continue;
				float scale = 0.f;
				for (const auto& n : edges)
					for (float value : n)
						scale = std::max(scale, std::abs(value));
				if (!std::isfinite(scale) || scale < 1e-12f) continue;
				// Restore each corner from the other two normalized edge planes.
				// Retain the sign for meshes whose triangle winding faces inward.
				const float cornerScale = scale * (scale / determinant);
				if (!std::isfinite(cornerScale)) continue;
				const auto address = uint32_t(data->size() * sizeof(uint32_t));
				// One common factor preserves the perspective-correct barycentric weights.
				for (uint32_t i = 0; i < 3; ++i) {
					for (auto& value : edges[i]) {
						value /= std::copysign(scale, determinant);
						data->push_back(std::bit_cast<uint32_t>(value));
					}
					data->push_back(uv[i]);
				}
				data->push_back(opacity);
				data->push_back(std::bit_cast<uint32_t>(cornerScale));
				for (uint32_t face = 0; face < 6; ++face)
					Bin(*bins, edges, address, face, 0, 0, side);
			}
			if (data->size() == 2u * cells) return {};
			for (size_t i = 0; i < bins->size(); ++i) {
				const auto& list = (*bins)[i];
				(*data)[2 * i] = uint32_t(data->size() * sizeof(uint32_t));
				(*data)[2 * i + 1] = uint32_t(list.size());
				data->insert(data->end(), list.begin(), list.end());
			}
			return data;
		}

	public:
		void BeginFrame() { builds = 0; }

		// TEXLERP uses one TexCoordOff for both maps. Integrate changes in
		// weather velocity without changing the UV origin when a map swaps.
		std::array<float, 4> CloudOffset(size_t slot, double hours, const std::array<double, 2>& velocity)
		{
			if (slot >= cloudMotion.size() || !std::isfinite(hours) || hours < 0.0)
				return {};
			auto& drift = cloudMotion[slot];
			const bool restart = drift.hours < 0.0 || hours < drift.hours;
			for (size_t axis = 0; axis < 2; ++axis) {
				const double displacement = restart ? hours * velocity[axis] :
					(hours - drift.hours) * 0.5 * (velocity[axis] + drift.speed[axis]);
				drift.phase[axis] = std::fmod((restart ? 0.0 : drift.phase[axis]) + displacement / 1024.0, 1.0);
			}
			drift.hours = hours;
			drift.speed = velocity;
			return { float(drift.phase[0]), float(drift.phase[1]), 0.f, 0.f };
		}

		SkyDome Capture(size_t slot, RE::BSGeometry& geometry, const RE::NiPoint3& center)
		{
			SkyDome result;
			auto* tri = geometry.AsTriShape();
			const auto& runtime = geometry.GetGeometryRuntimeData();
			const auto& stream = runtime.rendererData;
			if (slot >= entries.size() || !tri || geometry.AsDynamicTriShape() || !stream ||
				geometry.GetType() == RE::BSGeometry::Type::kMeshLODTriShape ||
				!stream->rawVertexData || !stream->rawIndexData || runtime.skinInstance)
				return result;
			const auto counts = tri->GetTrishapeRuntimeData();
			auto desc = runtime.vertexDesc;
			const auto layout = NativeGeometry::CaptureLayout(desc);
			const uint32_t stride = desc.GetSize();
			if (!counts.vertexCount || !counts.triangleCount || counts.triangleCount > maxTriangles ||
				!desc.HasFlag(RE::BSGraphics::Vertex::VF_VERTEX) || stride < 16 || stride > 256 ||
				layout.uv == NativeGeometry::AttributeLayout::Missing)
				return result;
			const auto& world = geometry.world;
			if (!(world.scale > 0.f) || !std::isfinite(world.scale)) return result;
			const auto delta = center - world.translate;
			Key key{ reinterpret_cast<uintptr_t>(stream->rawVertexData), reinterpret_cast<uintptr_t>(stream->rawIndexData),
				uint32_t(counts.vertexCount), uint32_t(counts.triangleCount), uint32_t(stride), layout.uv, layout.color };
			for (size_t i = 0; i < 3; ++i) {
				const auto& r = world.rotate.entry;
				result.axes[i] = { r[0][i], r[1][i], r[2][i] };
				const float value = (delta.x * r[0][i] + delta.y * r[1][i] + delta.z * r[2][i]) / world.scale;
				if (!std::isfinite(value) || std::abs(value) > 1e7f) return {};
				key.origin[i] = std::round(value * 64.f) / 64.f;
			}
			auto& entry = entries[slot];
			if (entry.key != key) {
				const auto found = std::ranges::find(entries, key, &Entry::key);
				if (found != entries.end()) {
					entry = *found;
				} else {
					// Avoid burst work on weather transitions and bound persistent storage.
					if (builds >= 2) return {};
					++builds;
					entry = { key, Build(key, stream->rawVertexData, stream->rawIndexData) };
					if (entry.mesh) {
						for (const auto& other : entries) {
							if (other.mesh && other.mesh != entry.mesh && *entry.mesh == *other.mesh) {
								entry.mesh = other.mesh;
								break;
							}
						}
					}
				}
			}
			result.mesh = entry.mesh;
			result.scale = world.scale;
			return result;
		}
	};
}
