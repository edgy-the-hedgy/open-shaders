#include "NativeComposite.h"

#include "Globals.h"
#include "State.h"
#include "Utils/D3D.h"
#include "Utils/Game.h"
#include "Utils/RenderExtent.h"
#include "Utils/TracyZones.h"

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
		const auto& depth = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];
		const auto viewport = Util::ConvertToDynamic(state->screenSize, true);
		if (!std::isfinite(viewport.x) || !std::isfinite(viewport.y) || viewport.x <= 0.0f || viewport.y <= 0.0f)
			return std::nullopt;
		EngineInputs inputs{
			{ Describe(Util::AsReal(targets[RE::RENDER_TARGETS::kMAIN].texture)),
				Describe(Util::AsReal(depth.texture)),
				Describe(Util::AsReal(targets[RE::RENDER_TARGETS::kMOTION_VECTOR].texture)) },
			{ static_cast<uint32_t>(viewport.x), static_cast<uint32_t>(viewport.y) }
		};
		if (Util::IsMinimizedExtent(inputs.extent.width, inputs.extent.height))
			return std::nullopt;
		for (const auto& texture : inputs.textures)
			if (!texture.address || !texture.extent.Valid() || inputs.extent.width > texture.extent.width || inputs.extent.height > texture.extent.height)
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
		tracker.Invalidate();
		engineInputs.reset();
		frameContext.reset();
		preparedFrame.reset();
		stats.identity = { 0, tracker.Generation() };
		stats.extent = {};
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
		if (stats.stopped || stats.loading || !stats.resourcesReady || index >= outputs.size() ||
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

	void Composite::AcquireOutputs(FrameIdentity identity)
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
			// Foundation observes offers only; no GPU consumer acquires their contents.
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
		stats.resourcesReady = true;
		return true;
	}

	uint64_t Composite::PrepareFrame(FrameContext context)
	{
		std::scoped_lock lock(mutex);
		if (stats.stopped || stats.loading || !globals::game::graphicsState)
			return tracker.Generation();
		const auto frame = globals::game::graphicsState->GetFrameCount();
		if (ContextChanged(frameContext, context))
			InvalidateLocked();
		if (!preparedFrame || *preparedFrame != frame) {
			RefreshInputsLocked();
			preparedFrame = frame;
		}
		frameContext = context;
		return tracker.Generation();
	}

	void Composite::Execute()
	{
		ZoneScopedN("NativeComposite::Execute");
		std::scoped_lock lock(mutex);
		if (stats.stopped || stats.loading) {
			++stats.skipped;
			return;
		}
		if (!RefreshInputsLocked()) {
			++stats.skipped;
			return;
		}

		const auto frame = globals::game::graphicsState->GetFrameCount();
		if (!tracker.Enter(frame)) {
			++stats.duplicateBoundaries;
			return;
		}
		stats.identity = { frame, tracker.Generation() };
		++stats.executions;
		AcquireOutputs(stats.identity);
		// Existing DX11 targets remain authoritative; no bindings, dispatches or copies.
		++stats.skipped;
	}
}
