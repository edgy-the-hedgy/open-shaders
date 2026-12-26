#pragma once

#include <DirectXTex.h>

namespace NativeTextures
{
	/** @brief Diffuse layouts with supported RGB and alpha channel semantics. */
	inline bool DiffuseFormatEligible(DXGI_FORMAT format)
	{
		switch (DirectX::MakeLinear(format)) {
		case DXGI_FORMAT_BC1_UNORM:
		case DXGI_FORMAT_BC2_UNORM:
		case DXGI_FORMAT_BC3_UNORM:
		case DXGI_FORMAT_BC7_UNORM:
		case DXGI_FORMAT_R8G8B8A8_UNORM:
		case DXGI_FORMAT_B8G8R8A8_UNORM:
		case DXGI_FORMAT_B8G8R8X8_UNORM:
			return true;
		default:
			return false;
		}
	}
}
