#pragma once

#include <algorithm>
#include <cstdint>
#include <utility>
#include <string_view>
#include <array>
#include <cstddef>
#include <vector>

namespace NativeGeometry
{
	/** Suppress only missing-source naked torso shapes when worn body armor owns the slot. */
	constexpr bool HiddenNakedTorso(std::string_view name, bool torsoEquipped, bool missingDiffuse)
	{
		if (!torsoEquipped || !missingDiffuse)
			return false;
		std::array<char, 32> normalized{};
		size_t length = 0;
		for (char ch : name) {
			if (ch == ' ' || ch == '_' || ch == '-')
				continue;
			if (length == normalized.size())
				return false;
			normalized[length++] = ch >= 'A' && ch <= 'Z' ? char(ch + ('a' - 'A')) : ch;
		}
		std::string_view body(normalized.data(), length);
		if (!body.empty() && (body.back() == '0' || body.back() == '1'))
			body.remove_suffix(1);
		return body == "femalebody" || body == "malebody" || body == "nakedbody" ||
			body == "femalenakedbody" || body == "malenakedbody" || body == "nakedtorso" ||
			body == "cbbe" || body == "cbbebody" || body == "3ba" || body == "3babody" ||
			body == "3bbb" || body == "3bbbbody" || body == "cbbe3bbbbody" || body == "cbbe3babody" ||
			body == "unp" || body == "uunp";
	}

	struct Reconciliation
	{
		uint32_t missing = 0, removed = 0;
	};

	template <class Part, class SameSource>
	Reconciliation ReconcilePlayer(std::vector<Part>& parts, std::vector<uint32_t>& indices, SameSource sameSource)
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
				if (!sameSource(part, other) || part.bindPose != other.bindPose ||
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
	template <class Part>
	Reconciliation ReconcilePlayer(std::vector<Part>& parts, std::vector<uint32_t>& indices)
	{
		return ReconcilePlayer(parts, indices, [](const auto& a, const auto& b) { return a.objectIdentity == b.objectIdentity; });
	}

	/** Distinct clones may share a source mesh; only the active equipment owns it. */
	constexpr bool SameActorSource(uintptr_t aObject, uintptr_t bObject, uintptr_t aName, uintptr_t bName,
		uintptr_t aVertices, uintptr_t bVertices, bool aActive, bool bActive)
	{
		return aObject == bObject || (!aActive && bActive && aName && aName == bName &&
			aVertices && aVertices == bVertices);
	}

}
