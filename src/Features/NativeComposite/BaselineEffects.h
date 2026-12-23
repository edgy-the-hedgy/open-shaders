#pragma once

#include "GraphicsInterop.h"
#include "NativeCompositeTypes.h"

#include <array>
#include <memory>

struct GraphicsBackend;

namespace NativeComposite
{
	/** @brief Shared DX11 effect color, leased through completion of its DX12 read. */
	struct EffectLayer
	{
		FrameIdentity identity;
		Extent extent;
		std::unique_ptr<WrappedResource> color;
		SharedFence ready;
		uint64_t readyValue = 0;
	};

	/** @brief Render-thread capture of forward world effects on the original engine depth target. */
	class BaselineEffects
	{
	public:
		/** @brief Temporarily replaces the main color attachment for one effect draw. */
		class Draw
		{
		public:
			explicit Draw(ID3D11DeviceContext* context);
			~Draw();
			Draw(const Draw&) = delete;
			Draw& operator=(const Draw&) = delete;

		private:
			ID3D11DeviceContext* bound = nullptr;
			std::array<ID3D11RenderTargetView*, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> targets{};
			winrt::com_ptr<ID3D11DepthStencilView> depth;
			winrt::com_ptr<ID3D11BlendState> blend;
			float factors[4]{};
			UINT mask = 0, targetCount = 0;
		};

		/** @brief Signals an exact-frame layer once, after all baseline draws are queued. */
		std::shared_ptr<const EffectLayer> Finish(ID3D11DeviceContext4* context, FrameIdentity identity, Extent extent);
	private:
		struct Blend
		{
			winrt::com_ptr<ID3D11BlendState> original, capture;
		};
		ID3D11BlendState* CaptureBlend(ID3D11BlendState* original);
		EffectLayer* Begin(const GraphicsBackend& backend, FrameIdentity identity, Extent extent, ID3D11Texture2D* target);
		// Three visibility slots may still own their inputs when DX11 begins the next frame.
		std::array<std::shared_ptr<EffectLayer>, 4> layers;
		std::shared_ptr<EffectLayer> active;
		std::array<Blend, 32> blends;
		size_t nextBlend = 0;
		uint32_t draws = 0;
		std::optional<FrameIdentity> attempted;
		bool reportedFailure = false;
	};
}
