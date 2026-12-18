#pragma once

#include <cmath>
#include <cstdint>

namespace DX12Native
{
	// Modes 1/2 are finite normal/reversed, 3/4 infinite; pixel-dependent projections classify homogeneous endpoints in the kernel.
	template <class MatrixType>
	inline uint32_t ProjectionMode(const MatrixType& m)
	{
		if (m._31 != 0.0f || m._32 != 0.0f || m._41 != 0.0f || m._42 != 0.0f)
		return 0;
		const float z0 = m._34, w0 = m._44;
		const float z1 = m._33 + m._34, w1 = m._43 + m._44;
		const float order0 = std::abs(z0) * std::abs(w1), order1 = std::abs(z1) * std::abs(w0);
		if (!std::isfinite(order0) || !std::isfinite(order1))
		return 0;
		const bool reversed = order0 > order1;
		return ((reversed ? w0 : w1) == 0.0f ? 3u : 1u) + uint32_t(reversed);
	}
}
