#pragma once

#include "NativeGeometryData.h"
#include "RE/V/VertexDesc.h"

namespace NativeGeometry
{
	inline AttributeLayout CaptureLayout(RE::BSGraphics::VertexDesc desc)
	{
		using V = RE::BSGraphics::Vertex;
		const uint32_t minimum = desc.HasFlag(V::VF_VERTEX) ? 16u : 0u;
		const auto offset = [&](auto flag, auto attribute) {
			if (!desc.HasFlag(flag) || desc.GetSize() < sizeof(uint32_t))
				return AttributeLayout::Missing;
			const uint32_t value = desc.GetAttributeOffset(attribute);
			return value >= minimum && value <= desc.GetSize() - sizeof(uint32_t) ? value : AttributeLayout::Missing;
		};
		const auto eye = [&]<class T>() {
			if constexpr (requires { T::VF_EYEDATA; T::VA_EYEDATA; })
				return offset(T::VF_EYEDATA, T::VA_EYEDATA);
			else if constexpr (requires { T::VF_EYE; T::VA_EYEDATA; })
				return offset(T::VF_EYE, T::VA_EYEDATA);
			else if constexpr (requires { T::VF_EYEDATA; T::VA_EYE; })
				return offset(T::VF_EYEDATA, T::VA_EYE);
			else if constexpr (requires { T::VF_EYE; T::VA_EYE; })
				return offset(T::VF_EYE, T::VA_EYE);
			else
				return AttributeLayout::Missing;
		};
		const auto land = offset(V::VF_LANDDATA, V::VA_LANDDATA);
		// Admit only the packed two-UNORM4 layout at the end of the stream.
		// Unknown layouts deliberately retain the base layer instead of reading past a vertex.
		const auto packedLand = land != AttributeLayout::Missing && desc.GetSize() - land == 8u ? land : AttributeLayout::Missing;
		return { offset(V::VF_UV, V::VA_TEXCOORD0), offset(V::VF_NORMAL, V::VA_NORMAL),
			offset(V::VF_TANGENT, V::VA_BINORMAL), offset(V::VF_COLORS, V::VA_COLOR),
			minimum == 16u && desc.GetSize() >= 16u ? 12u : AttributeLayout::Missing, packedLand, eye.operator()<V>() };
	}
}
