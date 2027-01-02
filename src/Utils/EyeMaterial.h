#pragma once

#include "StringUtils.h"

#include <string_view>

namespace Util
{
	/** @brief Recognizes eyes by their own material type, or by mesh name when they use a plain environment map. */
	[[nodiscard]] inline bool IsEyeMaterial(bool eyeFeature, bool environmentMapped, std::string_view geometryName)
	{
		return eyeFeature || (environmentMapped && IContains(geometryName, "eye"));
	}
}
