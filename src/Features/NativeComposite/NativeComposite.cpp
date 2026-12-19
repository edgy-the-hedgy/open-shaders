#include "NativeComposite.h"
#include "Features/DX12/DX12GpuRetirement.h"
#include "Features/Upscaling.h"

#include "Globals.h"
#include "State.h"
#include "Utils/D3D.h"
#include "Utils/Game.h"
#include "Utils/RenderExtent.h"
#include "Utils/TracyZones.h"

#include <DirectXTex.h>
#include <cmath>
#include <type_traits>
#include <utility>

namespace NativeComposite
{
	namespace
	{
		bool HasResource(const Resource& resource)
		{
			return std::visit([](const auto& ptr) { return ptr.get() != nullptr; }, resource);
		}

		bool HasFence(const Fence& fence)
		{
			return std::visit([](const auto& ptr) {
				if constexpr (std::is_same_v<std::decay_t<decltype(ptr)>, std::monostate>)
					return false;
				else
					return ptr.get() != nullptr;
			}, fence);
		}

		uint64_t CompletedValue(const Fence& fence)
		{
			return std::visit([](const auto& ptr) -> uint64_t {
				if constexpr (std::is_same_v<std::decay_t<decltype(ptr)>, std::monostate>)
					return 0;
				else
					return ptr ? ptr->GetCompletedValue() : UINT64_MAX;
			}, fence);
		}
	}

	Composite::TextureIdentity Composite::Describe(ID3D11Texture2D* texture)
	{
		if (!texture)
			return {};
		D3D11_TEXTURE2D_DESC desc{};
		texture->GetDesc(&desc);
		return { reinterpret_cast<uintptr_t>(texture), { desc.Width, desc.Height }, desc.Format };
	}

	std::optional<Composite::EngineInputs> Composite::ReadEngineInputs()
	{
		const auto* state = globals::state;
		auto* renderer = globals::game::renderer;
		if (!state || !renderer || !globals::game::graphicsState || !globals::d3d::device || !globals::d3d::context ||
			state->IsMainOrLoadingMenuOpen())
			return std::nullopt;

		const auto& targets = renderer->GetRuntimeData().renderTargets;
		const auto viewport = Util::ConvertToDynamic(state->screenSize, true);
		if (!std::isfinite(viewport.x) || !std::isfinite(viewport.y) || viewport.x <= 0.0f || viewport.y <= 0.0f)
			return std::nullopt;
		EngineInputs inputs{
			Describe(Util::AsReal(targets[RE::RENDER_TARGETS::kMAIN].texture)),
			{ static_cast<uint32_t>(viewport.x), static_cast<uint32_t>(viewport.y) }
		};
		if (Util::IsMinimizedExtent(inputs.extent.width, inputs.extent.height))
			return std::nullopt;
		const auto& color = inputs.color;
		if (!color.address || !color.extent.Valid() || inputs.extent.width > color.extent.width || inputs.extent.height > color.extent.height)
			return std::nullopt;
		return inputs;
	}

	void Composite::InvalidateLocked()
	{
		for (auto& output : outputs) {
			if (output)
				++stats.invalidated;
			output.reset();
		}
		upscaleFrame.reset();
		frameGenerationFrame.reset();
		tracker.Invalidate();
		engineInputs.reset();
		frameContext.reset();
		preparedFrame.reset();
		stats.identity = { 0, tracker.Generation() };
		stats.extent = {};
		stats.colorFormat = DXGI_FORMAT_UNKNOWN;
		stats.resourcesReady = false;
		stats.readyOutputs = stats.pendingOutputs = 0;
	}

	void Composite::Invalidate()
	{
		std::scoped_lock lock(mutex);
		if (!stats.stopped)
			InvalidateLocked();
	}

	void Composite::SetLoading(bool opening)
	{
		std::scoped_lock lock(mutex);
		if (!stats.stopped && stats.loading != opening) {
			stats.loading = opening;
			InvalidateLocked();
		}
	}

	bool Composite::SetCompatibility(bool active)
	{
		std::scoped_lock lock(mutex);
		if (stats.stopped || compatibility == active)
			return false;
		compatibility = active;
		InvalidateLocked();
		return true;
	}

	std::optional<Output> Composite::TakeUpscaleFrame(uint32_t frame)
	{
		std::scoped_lock lock(mutex);
		auto result = std::exchange(upscaleFrame, std::nullopt);
		if (result && result->identity == FrameIdentity{ frame, tracker.Generation() })
			return result;
		return {};
	}

	std::optional<Output> Composite::TakeFrameGenerationFrame(uint32_t frame)
	{
		std::scoped_lock lock(mutex);
		auto result = std::exchange(frameGenerationFrame, std::nullopt);
		if (result && result->identity == FrameIdentity{ frame, tracker.Generation() })
			return result;
		return {};
	}

	bool Composite::RunRuntimeUpscaling(bool menu)
	{
		ZoneScopedN("NativeComposite::RunRuntimeUpscaling");
		auto& upscaling = globals::features::upscaling;
		if (!upscaling.ShouldUseNativeFsrInputRoute() || !globals::game::graphicsState || !globals::game::renderer || !globals::state)
			return false;
		auto native = menu ? std::optional<Output>{} : TakeUpscaleFrame(globals::game::graphicsState->GetFrameCount());
		// A clear/unavailable diagnostic image has already been published to the
		// engine target by NC. Use neutral DX12 guides, never raster guides.
		const bool direct = upscaling.dx12SwapChain.IsNativeSceneFramePending(globals::game::graphicsState->GetFrameCount());
		if (direct && !native)
			return false; // Raw DX12 color (or an explicit clear) is already scheduled.
		const bool neutral = menu || !native;
		const auto display = globals::state->screenSize;
		const auto render = Util::ConvertToDynamic(display, true);
		auto& main = globals::game::renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];
		auto* color = Util::AsReal(main.texture);
		if (!direct)
			globals::d3d::context->OMSetRenderTargets(0, nullptr, nullptr);
		if (upscaling.fidelityFX.UpscaleNativeFrame(native ? &*native : nullptr, color, color,
			uint32_t(render.x), uint32_t(render.y), uint32_t(display.x), uint32_t(display.y),
			upscaling.settings.sharpnessFSR, neutral))
			return menu || native.has_value();
		// Never submit baseline depth or motion to a host upscaler.
		// Preserve the native image on this frame and select full resolution next frame.
		if (native && !direct) {
			std::scoped_lock lock(mutex);
			if (!stats.stopped && !stats.loading && !compatibility && engineInputs && native->identity == stats.identity) {
				ClearUnavailableLocked();
				(void)ConsumeDiagnostic(*native, false);
			}
		}
		return false;
	}

	void Composite::Shutdown()
	{
		std::scoped_lock lock(mutex);
		if (!stats.stopped) {
			stats.stopped = true;
			InvalidateLocked();
		}
	}

	Statistics Composite::GetStatistics() const
	{
		std::scoped_lock lock(mutex);
		return stats;
	}

	bool Composite::Publish(Output output)
	{
		std::scoped_lock lock(mutex);
		const auto index = static_cast<size_t>(output.semantic);
		if (stats.stopped || stats.loading || compatibility || !stats.resourcesReady || index >= outputs.size() ||
			!tracker.CanPublish(output.identity) || !output.extent.Valid() || output.format == DXGI_FORMAT_UNKNOWN ||
			!HasResource(output.resource) || !output.lifetime ||
			(output.fence.index() != 0 && !HasFence(output.fence)) || (output.fenceValue != 0 && !HasFence(output.fence))) {
			++stats.invalidated;
			return false;
		}
		auto& slot = outputs[index];
		if (slot && FrameAfter(slot->identity.frame, output.identity.frame)) {
			++stats.invalidated;
			return false;
		}
		slot = std::move(output);
		return true;
	}

	bool Composite::ConsumeDiagnostic(Output& output, bool count)
	{
		if (!engineInputs || output.semantic != Semantic::SceneColor || output.composition != Composition::Replace ||
			output.extent != engineInputs->extent || output.format != engineInputs->color.format ||
			!output.consumerFence11 || !output.consumerFence12 || !output.consumerFenceValue)
			return false;
		const auto* source = std::get_if<winrt::com_ptr<ID3D11Texture2D>>(&output.resource);
		const auto* producer = std::get_if<winrt::com_ptr<ID3D11Fence>>(&output.fence);
		if (!source || !*source || !producer || !*producer || !output.fenceValue || output.fenceValue == UINT64_MAX || output.consumerFenceValue == UINT64_MAX)
			return false;
		auto* destination = reinterpret_cast<ID3D11Texture2D*>(engineInputs->color.address);
		D3D11_TEXTURE2D_DESC src{}, dst{};
		(*source)->GetDesc(&src);
		destination->GetDesc(&dst);
		if (source->get() == destination || src.Format != dst.Format || src.SampleDesc.Count != 1 || dst.SampleDesc.Count != 1 ||
			src.SampleDesc.Quality != dst.SampleDesc.Quality || src.Width != output.extent.width || src.Height != output.extent.height ||
			dst.Width < src.Width || dst.Height < src.Height || src.ArraySize != 1 || src.MipLevels != 1 || dst.ArraySize != 1)
			return false;
		winrt::com_ptr<ID3D11DeviceContext4> context;
		winrt::com_ptr<ID3D12Device> device;
		if (FAILED(globals::d3d::context->QueryInterface(IID_PPV_ARGS(context.put()))) ||
			FAILED(output.consumerFence12->GetDevice(IID_PPV_ARGS(device.put()))))
			return false;
		const auto completed = (*producer)->GetCompletedValue();
		if (completed == UINT64_MAX || (completed < output.fenceValue &&
			FAILED(context->Wait(producer->get(), output.fenceValue))))
			return false;
		// The producer has already submitted its queue signal; the wait is GPU-side only.
		const D3D11_BOX box{ 0, 0, 0, src.Width, src.Height, 1 };
		context->CopySubresourceRegion(destination, 0, 0, 0, 0, source->get(), 0, &box);
		if (completed < output.fenceValue)
			++stats.gpuWaits;
		const auto hr = context->Signal(output.consumerFence11.get(), output.consumerFenceValue);
		if (FAILED(hr))
			++stats.signalFailures;
		size_t rowPitch = 0, slicePitch = 0;
		if (SUCCEEDED(DirectX::ComputePitch(src.Format, src.Width, src.Height, rowPitch, slicePitch)))
			stats.interopLogicalBytes += slicePitch;
		const auto dependency = DX12Native::FencePoint(output.consumerFence12.get(), SUCCEEDED(hr) ? output.consumerFenceValue : UINT64_MAX);
		DX12Native::RetireAfterFences(std::move(output), std::move(device), { dependency });
		if (count)
			++stats.consumedOutputs;
		++stats.interopCopies;
		return true;
	}

	void Composite::AcquireOutputs(FrameIdentity identity, uint64_t cameraRevision, bool allowDiagnostic, bool preferNativeUpscale, bool captureFrameGeneration)
	{
		ZoneScopedN("NativeComposite::AcquireOutputs");
		stats.readyOutputs = stats.pendingOutputs = 0;
		for (auto& slot : outputs) {
			if (!slot)
				continue;
			if (slot->identity.generation == identity.generation && FrameAfter(slot->identity.frame, identity.frame))
				continue;
			const bool dependency = HasFence(slot->fence);
			const auto state = ClassifyOutput(slot->identity, identity, HasResource(slot->resource), dependency,
				dependency ? CompletedValue(slot->fence) : 0, slot->fenceValue);
			switch (state) {
			case OutputState::Ready:
				++stats.readyOutputs;
				break;
			case OutputState::Pending:
				++stats.pendingOutputs;
				break;
			case OutputState::Invalidated:
				++stats.invalidated;
				break;
			default:
				break;
			}
			if ((state == OutputState::Ready || state == OutputState::Pending) && allowDiagnostic &&
				slot->diagnosticOnly && cameraRevision && slot->cameraRevision == cameraRevision) {
				const bool nativeGuides = slot->upscale && slot->semantic == Semantic::SceneColor &&
					slot->extent == engineInputs->extent && slot->format == engineInputs->color.format;
				auto& swapChain = globals::features::upscaling.dx12SwapChain;
				if (swapChain.IsNativeSceneFramePending(identity.frame)) {
					// Retain the producer lease through presentation. The raw image is also
					// the fallback if the runtime upscaler rejects this frame.
					if (slot->semantic == Semantic::SceneColor && slot->composition == Composition::Replace &&
						slot->extent == engineInputs->extent && slot->format == engineInputs->color.format &&
						swapChain.PublishNativeScene(identity.frame, slot->nativeColor.get(), slot->nativeReady.get(),
						slot->fenceValue, slot->lifetime, nativeGuides)) {
						// A repeated world has no new motion/depth pair. Warm FSR with
						// the next actual image and suppress FG for that boundary.
						if (nativeGuides && swapChain.NativeWorldHistoryInterrupted())
							slot->upscale->resetHistory = true;
						if (captureFrameGeneration && nativeGuides)
							frameGenerationFrame = *slot;
						if (preferNativeUpscale && nativeGuides)
							upscaleFrame = std::move(*slot);
						++stats.consumedOutputs;
					} else {
						++stats.invalidated;
					}
					slot.reset();
					continue;
				}
				if (captureFrameGeneration && nativeGuides)
					frameGenerationFrame = *slot;
				if (preferNativeUpscale && nativeGuides) {
					// FSR is the first consumer of the native image. Do not copy it into
					// DX11 unless the direct runtime route fails.
					upscaleFrame = std::move(*slot);
					++stats.consumedOutputs;
				} else if (!ConsumeDiagnostic(*slot)) {
					if (nativeGuides)
						frameGenerationFrame.reset();
					++stats.invalidated;
				}
			}
			slot.reset();
		}
	}

	bool Composite::RefreshInputsLocked()
	{
		const auto inputs = ReadEngineInputs();
		if (!inputs) {
			if (engineInputs)
				InvalidateLocked();
			return false;
		}
		if (engineInputs && *engineInputs != *inputs)
			InvalidateLocked();
		engineInputs = inputs;
		stats.extent = inputs->extent;
		stats.colorFormat = inputs->color.format;
		stats.resourcesReady = true;
		return true;
	}

	uint64_t Composite::PrepareFrame(FrameContext context, bool refresh)
	{
		std::scoped_lock lock(mutex);
		if (stats.stopped || stats.loading || compatibility || !globals::game::graphicsState)
			return tracker.Generation();
		const auto frame = globals::game::graphicsState->GetFrameCount();
		if (ContextChanged(frameContext, context))
			InvalidateLocked();
		if (refresh || !preparedFrame || *preparedFrame != frame) {
			RefreshInputsLocked();
			preparedFrame = frame;
		}
		frameContext = context;
		return tracker.Generation();
	}

	bool Composite::NeedsFrame(FrameIdentity identity) const
	{
		std::scoped_lock lock(mutex);
		return !stats.stopped && !stats.loading && !compatibility && stats.resourcesReady && tracker.CanPublish(identity);
	}

	void Composite::ClearUnavailableLocked()
	{
		if (!engineInputs)
			return;
		auto* destination = reinterpret_cast<ID3D11Texture2D*>(engineInputs->color.address);
		winrt::com_ptr<ID3D11RenderTargetView> target;
		if (SUCCEEDED(globals::d3d::device->CreateRenderTargetView(destination, nullptr, target.put()))) {
			const float unavailable[]{ 1.0f, 0.0f, 1.0f, 1.0f };
			globals::d3d::context->ClearRenderTargetView(target.get(), unavailable);
		}
	}

	bool Composite::Execute(uint64_t cameraRevision, bool allowDiagnostic, bool preferNativeUpscale, bool captureFrameGeneration)
	{
		ZoneScopedN("NativeComposite::Execute");
		std::scoped_lock lock(mutex);
		if (stats.stopped || stats.loading || compatibility) {
			++stats.skipped;
			return false;
		}
		if (!RefreshInputsLocked()) {
			++stats.skipped;
			return false;
		}

		const auto frame = globals::game::graphicsState->GetFrameCount();
		if (!tracker.Enter(frame)) {
			++stats.duplicateBoundaries;
			return false;
		}
		stats.identity = { frame, tracker.Generation() };
		upscaleFrame.reset();
		frameGenerationFrame.reset();
		++stats.executions;
		const auto previous = stats.consumedOutputs;
		AcquireOutputs(stats.identity, cameraRevision, allowDiagnostic, preferNativeUpscale, captureFrameGeneration);
		if (stats.consumedOutputs == previous) {
			++stats.skipped;
			if (allowDiagnostic && !globals::features::upscaling.dx12SwapChain.IsNativeSceneFramePending(frame))
				ClearUnavailableLocked();
		}
		return true;
	}
}
