#pragma once

#include <algorithm>
#include <cstdint>
#include <utility>
#include <cstddef>
#include <vector>

namespace NativeGeometry
{
	struct Reconciliation
	{
		uint32_t missing = 0, removed = 0;
	};

	template <class Part>
	Reconciliation ReconcilePlayer(std::vector<Part>& parts, std::vector<uint32_t>& indices)
	{
		Reconciliation result;
		size_t expected = 0;
		for (const auto& part : parts) {
			if (part.firstPrimitive * 3ull != expected || part.primitiveCount * 3ull > indices.size() - expected)
				return {};
			expected += part.primitiveCount * 3ull;
			result.missing += part.material.diffusePath.empty();
		}
		if (expected != indices.size() || !result.missing || result.missing == parts.size())
			return result;
		std::vector<bool> discard(parts.size());
		for (size_t i = 0; i < parts.size(); ++i) {
			const auto& part = parts[i];
			if (!part.objectIdentity || !part.material.diffusePath.empty() || !part.primitiveCount)
				continue;
			discard[i] = std::ranges::any_of(parts, [&](const auto& other) {
				if (part.objectIdentity != other.objectIdentity || part.bindPose != other.bindPose ||
					part.vertexCount != other.vertexCount || part.primitiveCount != other.primitiveCount ||
					other.material.diffusePath.empty() || !other.attributes)
					return false;
				for (size_t j = 0; j < part.primitiveCount * 3ull; ++j)
					if (indices[part.firstPrimitive * 3ull + j] - part.firstVertex != indices[other.firstPrimitive * 3ull + j] - other.firstVertex)
						return false;
				return true;
			});
			result.removed += discard[i];
		}
		if (!result.removed)
			return result;
		size_t write = 0, kept = 0;
		for (size_t i = 0; i < parts.size(); ++i) {
			if (discard[i])
				continue;
			auto& part = parts[i];
			const size_t read = part.firstPrimitive * 3ull;
			part.firstPrimitive = uint32_t(write / 3);
			for (size_t j = 0; j < part.primitiveCount * 3ull; ++j)
				indices[write++] = indices[read + j];
			if (kept != i)
				parts[kept] = std::move(part);
			++kept;
		}
		indices.resize(write);
		parts.resize(kept);
		return result;
	}
}
