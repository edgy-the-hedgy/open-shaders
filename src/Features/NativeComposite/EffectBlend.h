#pragma once

#include <d3d11.h>

namespace NativeComposite
{
	/** @brief Keeps engine color blending and stores the surviving background weight in alpha. */
	constexpr D3D11_RENDER_TARGET_BLEND_DESC EffectBlend(D3D11_RENDER_TARGET_BLEND_DESC target)
	{
		constexpr UINT rgb = D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE;
		if (!(target.RenderTargetWriteMask & rgb)) {
			target.RenderTargetWriteMask = 0;
			return target;
		}
		if (!target.BlendEnable) {
			target.BlendEnable = TRUE;
			target.SrcBlend = D3D11_BLEND_ONE;
			target.DestBlend = D3D11_BLEND_ZERO;
			target.BlendOp = D3D11_BLEND_OP_ADD;
		}
		target.RenderTargetWriteMask |= D3D11_COLOR_WRITE_ENABLE_ALPHA;
		target.BlendOpAlpha = D3D11_BLEND_OP_ADD;
		target.SrcBlendAlpha = D3D11_BLEND_ZERO;
		// Multiplicative decals tint the white background in RGB without covering it.
		switch (target.DestBlend) {
		case D3D11_BLEND_ZERO:
			target.DestBlendAlpha = (target.SrcBlend == D3D11_BLEND_DEST_COLOR || target.SrcBlend == D3D11_BLEND_INV_DEST_COLOR) ?
			                            D3D11_BLEND_ONE : D3D11_BLEND_ZERO;
			break;
		case D3D11_BLEND_SRC_ALPHA:
		case D3D11_BLEND_INV_SRC_ALPHA:
		case D3D11_BLEND_BLEND_FACTOR:
		case D3D11_BLEND_INV_BLEND_FACTOR:
			target.DestBlendAlpha = target.DestBlend;
			break;
		default:
			target.DestBlendAlpha = D3D11_BLEND_ONE;
			break;
		}
		return target;
	}
}
