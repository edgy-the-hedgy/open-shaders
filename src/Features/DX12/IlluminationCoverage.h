#pragma once

#include "../../../package/Shaders/Common/NativeGeometryMasks.hlsli"

#include <vector>

namespace DX12Native
{
	/** @brief Reason a geometry is rejected from native scene participation. */
	enum class GeometryRejection : uint8_t
	{
		None,
		Hidden,
		NonLighting,
		VisualEffect,
		Billboard,
		Blended,
		UnbakedAlpha,
		NonSolid,
		Count
	};
	/** @brief Records whether a geometry participates as a receiver or caster. */
	struct GeometryParticipation
	{
		bool receiver = false, caster = false;
		GeometryRejection rejection = GeometryRejection::None;
		bool illuminationOnly = false;
		/** @brief Reports whether the geometry participates in any role. */
		constexpr explicit operator bool() const { return receiver || caster || illuminationOnly; }
	};

	/** @brief One active range of an engine LOD mesh, in index units. */
	struct IlluminationSlice
	{
		uint32_t first, count;
	};

	/** @brief Preserve only enabled landscape and object-LOD segments within the original buffer. */
	[[nodiscard]] inline bool AddIlluminationSegment(std::vector<IlluminationSlice>& slices, uint32_t totalTriangles,
		bool enabled, bool whole, uint32_t index, uint32_t triangles)
	{
		if (!enabled)
			return true;
		if (whole) {
			index = 0;
			triangles = totalTriangles;
		}
		constexpr uint32_t indicesPerTriangle = 3;
		if (!triangles || totalTriangles > UINT16_MAX || index % indicesPerTriangle ||
			uint64_t(index) + uint64_t(triangles) * indicesPerTriangle > uint64_t(totalTriangles) * indicesPerTriangle)
			return false;
		const auto count = triangles * indicesPerTriangle;
		if (!slices.empty() && slices.back().first + slices.back().count == index)
			slices.back().count += count;
		else
			slices.push_back({ index, count });
		return true;
	}

	/** @brief Retain shadow roles exactly. Landscape alpha also carries texture weights. */
	[[nodiscard]] constexpr GeometryParticipation WithIlluminationCoverage(GeometryParticipation roles, bool terrain)
	{
		if (!roles && (roles.rejection == GeometryRejection::NonSolid ||
				(terrain && (roles.rejection == GeometryRejection::Blended || roles.rejection == GeometryRejection::UnbakedAlpha))))
			return { false, false, GeometryRejection::None, true };
		return roles;
	}

	/** @brief Secondary-only instances cannot occlude primary or shadow rays. */
	[[nodiscard]] constexpr uint32_t StaticGeometryMask(bool prepared, bool receiver, bool caster, bool illumination)
	{
		if (!receiver && !caster && illumination)
			return kIlluminationReceiver;
		return (receiver ? (prepared ? kPreparedReceiver : kRuntimeReceiver) : 0u) |
		       (caster ? (prepared ? kPreparedCaster : kRuntimeCaster) : 0u);
	}
}
