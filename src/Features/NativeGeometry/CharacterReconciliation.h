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
		uint32_t missing = 0, removed = 0, missingRemoved = 0;
	};

	template <class Part, class Prefer>
	Reconciliation ReconcileParts(std::vector<Part>& parts, std::vector<uint32_t>& indices, Prefer prefer)
	{
		Reconciliation result;
		size_t expected = 0;
		for (const auto& part : parts) {
			if (part.firstPrimitive * 3ull != expected || part.primitiveCount * 3ull > indices.size() - expected)
				return {};
			expected += part.primitiveCount * 3ull;
			result.missing += part.material.diffusePath.empty();
		}
		if (expected != indices.size())
			return result;
		std::vector<bool> discard(parts.size());
		for (size_t i = 0; i < parts.size(); ++i) {
			const auto& part = parts[i];
			if (!part.objectIdentity || !part.primitiveCount)
				continue;
			discard[i] = std::ranges::any_of(parts, [&](const auto& other) {
				if (&part == &other || !prefer(part, other, i, size_t(&other - parts.data())) || part.bindPose != other.bindPose ||
					part.vertexCount != other.vertexCount || part.primitiveCount != other.primitiveCount)
					return false;
				for (size_t j = 0; j < part.primitiveCount * 3ull; ++j)
					if (indices[part.firstPrimitive * 3ull + j] - part.firstVertex != indices[other.firstPrimitive * 3ull + j] - other.firstVertex)
						return false;
				return true;
			});
			result.removed += discard[i];
			result.missingRemoved += discard[i] && part.material.diffusePath.empty();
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
	template <class Part, class SameSource>
	Reconciliation ReconcilePlayer(std::vector<Part>& parts, std::vector<uint32_t>& indices, SameSource sameSource)
	{
		return ReconcileParts(parts, indices, [&](const auto& a, const auto& b, size_t, size_t) {
			return a.material.diffusePath.empty() && !b.material.diffusePath.empty() && b.attributes && sameSource(a, b);
		});
	}

	// Current biped ownership wins over stale copies with the same actor/name/topology.
	// Distinct active geometry requires identical source and placement.
	template <class Part>
	Reconciliation ReconcileActorParts(std::vector<Part>& parts, std::vector<uint32_t>& indices)
	{
		return ReconcileParts(parts, indices, [](const auto& a, const auto& b, size_t i, size_t j) {
			if (!a.actorIdentity || a.actorIdentity != b.actorIdentity || !b.attributes)
				return false;
			if constexpr (requires { a.equipmentSlot; }) {
				if (a.activeEquipment && b.activeEquipment && a.equipmentSlot != b.equipmentSlot)
					return false;
				// A detached physics clone may have an independent transform and
				// vertex stream. Only collapse the missing-source copy in an active
				// slot, after the caller confirms identical relative connectivity.
				if (a.activeEquipment && b.activeEquipment && a.equipmentSlot != UINT32_MAX &&
					a.nameIdentity && a.nameIdentity == b.nameIdentity &&
					a.material.diffusePath.empty() && !b.material.diffusePath.empty())
					return true;
			}
			const bool samePlacement = a.nameIdentity && a.nameIdentity == b.nameIdentity &&
				a.sourceVertices && a.sourceVertices == b.sourceVertices && a.sourcePose == b.sourcePose &&
				(a.material.diffusePath == b.material.diffusePath || a.material.diffusePath.empty() || b.material.diffusePath.empty());
			if (a.objectIdentity == b.objectIdentity || samePlacement) {
				// For equivalent geometry, favor available authored data. Slot
				// ownership alone must not replace a textured mesh with a dud.
				if (!a.material.diffusePath.empty() && !b.material.diffusePath.empty() &&
					a.objectIdentity != b.objectIdentity && a.activeEquipment == b.activeEquipment) {
					if constexpr (requires { a.material.identity; })
						if (a.material.identity != b.material.identity)
							return false; // Preserve intentional layered materials.
				}
				const auto rank = [](const auto& p) { return unsigned(!p.material.diffusePath.empty()) * 4u +
					unsigned(bool(p.attributes)) * 2u + unsigned(p.activeEquipment); };
				return rank(a) < rank(b) || (rank(a) == rank(b) && j < i);
			}
			return !a.activeEquipment && b.activeEquipment && a.nameIdentity && a.nameIdentity == b.nameIdentity &&
				(a.material.diffusePath.empty() || a.material.diffusePath == b.material.diffusePath);
		});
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
