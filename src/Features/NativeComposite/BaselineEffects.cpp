#include "BaselineEffects.h"
#include "EffectBlend.h"
#include "NativeComposite.h"

#include "Features/DX12/DX12Control.h"
#include "Features/DX12/DX12NativeScene.h"
#include "Globals.h"
#include "GpuPass.h"
#include "State.h"
#include "Utils/D3D.h"
#include "Utils/TracyZones.h"

namespace NativeComposite
{
	ID3D11BlendState* BaselineEffects::CaptureBlend(ID3D11BlendState* original)
	{
		for (const auto& entry : blends)
			if (entry.capture && entry.original.get() == original)
				return entry.capture.get();

		D3D11_BLEND_DESC desc = CD3D11_BLEND_DESC(CD3D11_DEFAULT{});
		if (original)
			original->GetDesc(&desc);
		if (!(desc.RenderTarget[0].RenderTargetWriteMask & (D3D11_COLOR_WRITE_ENABLE_ALL ^ D3D11_COLOR_WRITE_ENABLE_ALPHA)))
			return nullptr;
		if (!desc.IndependentBlendEnable) {
			for (size_t i = 1; i < std::size(desc.RenderTarget); ++i)
				desc.RenderTarget[i] = desc.RenderTarget[0];
			desc.IndependentBlendEnable = TRUE;
		}
		desc.RenderTarget[0] = EffectBlend(desc.RenderTarget[0]);
		Blend next;
		next.original.copy_from(original);
		DX::ThrowIfFailed(globals::d3d::device->CreateBlendState(&desc, next.capture.put()));
		Util::SetResourceName(next.capture.get(), "NativeComposite::EffectBlend");
		auto& entry = blends[nextBlend++ % blends.size()];
		entry = std::move(next);
		return entry.capture.get();
	}

	EffectLayer* BaselineEffects::Begin(const GraphicsBackend& backend, FrameIdentity identity, Extent extent, ID3D11Texture2D* target)
	{
		if (attempted == identity)
			return active.get();
		attempted = identity;
		active.reset();
		draws = 0;
		D3D11_TEXTURE2D_DESC desc{};
		target->GetDesc(&desc);
		if (desc.SampleDesc.Count != 1 || desc.ArraySize != 1 || desc.Width < extent.width || desc.Height < extent.height)
			return nullptr;
		for (auto& slot : layers) {
			if (slot && slot.use_count() != 1)
				continue;
			if (slot) {
				const auto previous = slot->color->resource->GetDesc();
				if (previous.Width != desc.Width || previous.Height != desc.Height) {
					slot.reset();
				} else if (slot->identity.generation != identity.generation) {
					// Camera changes invalidate old pixels, but the allocation can survive the clear.
					winrt::com_ptr<ID3D11Device> owner11;
					winrt::com_ptr<ID3D12Device> owner12;
					slot->color->rtv->GetDevice(owner11.put());
					if (owner11.get() != backend.d3d11Device.get() ||
						FAILED(slot->color->resource->GetDevice(IID_PPV_ARGS(owner12.put()))) || owner12.get() != backend.d3d12Device.get())
						slot.reset();
				}
			}
			if (!slot) {
				auto layer = std::make_shared<EffectLayer>();
				const CD3D11_TEXTURE2D_DESC shared(DXGI_FORMAT_R16G16B16A16_FLOAT, desc.Width, desc.Height, 1, 1,
					D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
				layer->color = std::make_unique<WrappedResource>(shared, backend.d3d11Device.get(), backend.d3d12Device.get(),
					"NativeComposite::BaselineEffects");
				layer->ready.Create(backend.d3d12Device.get(), backend.d3d11Device.get(), "NativeComposite::EffectsReady");
				slot = std::move(layer);
			}
			active = slot;
			active->identity = identity;
			active->extent = extent;
			active->readyValue = 0;
			CS_GPU_PASS("NativeComposite::ClearBaselineEffects");
			constexpr float neutral[4]{ 1, 1, 1, 1 };
			backend.d3d11Context->ClearRenderTargetView(active->color->rtv, neutral);
			return active.get();
		}
		return nullptr;
	}

	BaselineEffects::Draw::Draw(ID3D11DeviceContext* context)
	{
		using Flags = State::ExtraShaderDescriptors;
		const auto flags = globals::state->permutationData.ExtraShaderDescriptor;
		if (!(flags & uint32_t(Flags::InWorld)) || (flags & uint32_t(Flags::IsReflections)) ||
			!globals::game::renderer || !globals::game::graphicsState)
			return;
		auto& control = globals::features::dx12Control;
		auto* composite = control.GetComposite();
		if (!composite)
			return;
		auto& capture = composite->effects;
		const auto frame = globals::game::graphicsState->GetFrameCount();
		const auto& main = globals::game::renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];
		if (!main.RTV || !main.texture)
			return;
		context->OMGetRenderTargets(UINT(targets.size()), targets.data(), depth.put());
		if (targets[0] != Util::AsReal(main.RTV))
			return;
		context->OMGetBlendState(blend.put(), factors, &mask);
		try {
			// Alpha-only and masked passes keep the original targets and need no shared layer.
			auto* captureBlend = capture.CaptureBlend(blend.get());
			if (!captureBlend)
				return;
			auto* layer = capture.active.get();
			if (!layer || layer->identity.frame != frame) {
				const auto* backend = control.Scene().EffectBackend();
				if (!backend)
					return;
				const auto stats = composite->GetStatistics();
				if (!stats.resourcesReady || stats.loading || stats.stopped || !stats.extent.Valid())
					return;
				layer = capture.Begin(*backend, { frame, stats.identity.generation }, stats.extent, Util::AsReal(main.texture));
			}
			if (!layer)
				return;
			targetCount = UINT(targets.size());
			while (targetCount > 1 && !targets[targetCount - 1])
				--targetCount;
			auto* previous = std::exchange(targets[0], layer->color->rtv);
			context->OMSetRenderTargetsAndUnorderedAccessViews(targetCount, targets.data(), depth.get(),
				targetCount, D3D11_KEEP_UNORDERED_ACCESS_VIEWS, nullptr, nullptr);
			targets[0] = previous;
			context->OMSetBlendState(captureBlend, factors, mask);
			bound = context;
			++capture.draws;
		} catch (...) {
			if (!std::exchange(capture.reportedFailure, true))
				logger::error("[DX12] Failed to capture baseline effects. Retaining engine draw targets.");
		}
	}

	BaselineEffects::Draw::~Draw()
	{
		if (bound) {
			bound->OMSetRenderTargetsAndUnorderedAccessViews(targetCount, targets.data(), depth.get(),
				targetCount, D3D11_KEEP_UNORDERED_ACCESS_VIEWS, nullptr, nullptr);
			bound->OMSetBlendState(blend.get(), factors, mask);
		}
		for (auto* target : targets)
			if (target)
				target->Release();
	}

	std::shared_ptr<const EffectLayer> BaselineEffects::Finish(ID3D11DeviceContext4* context, FrameIdentity identity, Extent extent)
	{
		auto layer = std::move(active);
		const auto count = std::exchange(draws, 0u);
		TracyPlot("NativeComposite.BaselineEffectDraws", int64_t(count));
		if (!layer || !count || layer->identity != identity || layer->extent != extent)
			return {};
		layer->readyValue = layer->ready.Next();
		if (FAILED(context->Signal(layer->ready.fence11.get(), layer->readyValue))) {
			if (!std::exchange(reportedFailure, true))
				logger::error("[DX12] Could not signal the baseline effect layer.");
			return {};
		}
		// The native queue can wait on this value before the engine's next Present.
		context->Flush();
		return layer;
	}
}
