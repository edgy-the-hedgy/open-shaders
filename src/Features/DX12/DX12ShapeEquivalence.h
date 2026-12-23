#pragma once

#include "DX12Resources.h"
#include "GeometryEquivalencePolicy.h"

#include <memory>

namespace DX12
{
	/** @brief Reports whether two prepared shapes match by topology, transform and positions. */
	[[nodiscard]] inline bool EquivalentGeometry(const Shape& a, const Shape& b)
	{
		if (a.primaryReceiver != b.primaryReceiver || a.shadowCaster != b.shadowCaster ||
			a.positions.size() != b.positions.size() || a.indices.size() != b.indices.size())
			return false;
		for (size_t i = 0; i < a.transform.size(); ++i)
			if (!EquivalentGeometryComponent(a.transform[i], b.transform[i]))
				return false;
		if (a.indices != b.indices)
			return false;
		for (size_t i = 0; i < a.positions.size(); ++i) {
			const auto& x = a.positions[i];
			const auto& y = b.positions[i];
			if (!EquivalentGeometryComponent(x.x, y.x) ||
				!EquivalentGeometryComponent(x.y, y.y) || !EquivalentGeometryComponent(x.z, y.z))
				return false;
		}
		return true;
	}

	/** @brief Hashes a shape's index topology for prepared geometry lookup. */
	struct ShapeTopologyKey
	{
		/** @brief Hash function used for topology keys. */
		using Hash = MeshKeyHash;
		/** @brief Hashes a shape's index buffer. */
		Util::ContentHash::Hash128 operator()(const Shape& shape) const
		{
			return Util::ContentHash::HashBytes(shape.indices.data(), shape.indices.size() * sizeof(uint32_t));
		}
	};

	/** @brief Compares two prepared shapes for equivalence. */
	struct EquivalentShapes
	{
		/** @brief Reports whether two shapes are equivalent. */
		bool operator()(const Shape& a, const Shape& b) const { return EquivalentGeometry(a, b); }
	};

	/** @brief Indexes prepared shapes by topology for fast equivalence lookups. */
	class PreparedGeometryIndex : public PreparedShapeIndex<decltype(Grid::resident), ShapeTopologyKey, EquivalentShapes>
	{
		using Base = PreparedShapeIndex<decltype(Grid::resident), ShapeTopologyKey, EquivalentShapes>;
		decltype(Grid::resident) sourceTiles;
		mutable std::once_flag sourceInitialized;
		mutable std::unordered_multimap<uintptr_t, const DX12::Shape*> sources;

	public:
		/** @brief Indexes prepared shapes and retains the source tiles for live pose checks. */
		explicit PreparedGeometryIndex(const decltype(Grid::resident)& resident) : Base(resident), sourceTiles(resident) {}

		/** A captured rigid source at the same live pose already belongs to preparation. */
		bool HoldsNativeSource(const CasterSource& source, const std::array<float, 12>& transform) const noexcept
		{
			if (!source.ValidNativeSource())
				return false;
			try {
				std::call_once(sourceInitialized, [this] {
					std::unordered_multimap<uintptr_t, const DX12::Shape*> built;
					std::unordered_set<uint64_t> seen;
					for (const auto& tile : sourceTiles) {
						if (!tile)
							continue;
						for (const auto& shape : tile->shapes)
							if (shape && (!shape->identity || seen.insert(shape->identity).second) &&
								!shape->alphaBaked && shape->primaryReceiver && shape->casterSource.ValidNativeSource())
								built.emplace(shape->casterSource.geometry, shape.get());
					}
					sources = std::move(built);
				});
				const auto [begin, end] = sources.equal_range(source.geometry);
				for (auto it = begin; it != end; ++it)
					if (SameCasterSource(it->second->casterSource, source, it->second->transform, transform, true))
						return true;
			} catch (...) {}
			return false;
		}
	};

	/** @brief Reports whether the grid holds a prepared shape equivalent to the given shape. */
	[[nodiscard]] inline bool ContainsPreparedGeometry(const Grid& grid, const Shape& shape, std::weak_ptr<const Shape>* covering = nullptr)
	{
		if (grid.preparedGeometry) {
			if (const auto indexed = grid.preparedGeometry->Find(shape)) {
				if (covering)
					*covering = *indexed;
				return *indexed != nullptr;
			}
		}
		return CanonicalPreparedMatch(grid.resident, shape, EquivalentGeometry);
	}
}
